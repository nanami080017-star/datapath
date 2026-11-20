#include "resource_sharing.h"
#include <algorithm>
#include <map>
#include <set>

USING_YOSYS_NAMESPACE
namespace xls_share {
namespace {

using Factors = std::vector<int>; // Sorted multiset; repeated factors remain repeated.

struct Value {
    SigSpec bits;
    bool sign;
};

SigSpec residue(SigSpec bits, int width, bool sign)
{
    bits.extend_u0(width, sign);
    return bits;
}

// The input here is already a residue modulo 2^W. Compress only an exact
// zero/sign extension; later uses observe at most the same W low bits.
Value compact(const SigSpec &bits)
{
    int size = GetSize(bits);
    bool sign = bits[size-1] != State::S0;
    while (size > 1 && (sign ? bits[size-1] == bits[size-2] : bits[size-1] == State::S0))
        --size;
    return {bits.extract(0, size), sign};
}

struct Product {
    Cell *cell;
    SigSpec output;
    const Macc::term_t *term;
    bool boundary;
};

struct ProductGraph {
    const ModWalker &walker;
    std::vector<Product> nodes;
    dict<Cell *, int> index;

    ProductGraph(const Operators &ops, const ModWalker &w) : walker(w)
    {
        for (const auto &[c, op] : ops) {
            if (op.macc.terms.size() != 1) continue;
            const auto &t = op.macc.terms.front();
            if (!t.in_b.empty() && !t.do_subtract)
                nodes.push_back({c, w.sigmap(c->getPort(ID::Y)), &t, false});
        }
        std::sort(nodes.begin(), nodes.end(), [](const Product &a, const Product &b) {
            return a.cell->name < b.cell->name;
        });
        for (int i = 0; i < GetSize(nodes); ++i) index[nodes[i].cell] = i;
        for (auto &p : nodes) {
            pool<std::pair<Cell *, IdString>> users;
            for (auto bit : p.output) {
                if (w.signal_outputs.count(bit)) p.boundary = true;
                auto found = w.signal_consumers.find(bit);
                if (found != w.signal_consumers.end())
                    for (auto use : found->second) {
                        users.insert({use.cell, use.port});
                        if (!index.count(use.cell)) p.boundary = true;
                    }
            }
            // A live fork is a named value. Expanding it separately in both
            // operands would make a repeated-squaring chain exponential.
            p.boundary |= users.size() > 1;
        }
    }

    int producer(SigBit low) const
    {
        auto drivers = walker.signal_drivers.find(low);
        if (drivers == walker.signal_drivers.end() || drivers->second.size() != 1) return -1;
        auto pin = *drivers->second.begin();
        auto id = index.find(pin.cell);
        return pin.port == ID::Y && pin.offset == 0 && id != index.end() ? id->second : -1;
    }

    pool<Cell *> downstream(const std::vector<int> &roots) const
    {
        pool<Cell *> visited;
        std::vector<Cell *> work;
        for (int r : roots) {
            visited.insert(nodes[r].cell);
            work.push_back(nodes[r].cell);
        }
        for (int n = 0; n < GetSize(work); ++n) {
            auto outputs = walker.cell_outputs.find(work[n]);
            if (outputs == walker.cell_outputs.end()) continue;
            for (auto bit : outputs->second) {
                auto uses = walker.signal_consumers.find(bit);
                if (uses != walker.signal_consumers.end())
                    for (auto use : uses->second)
                        if (visited.insert(use.cell).second) work.push_back(use.cell);
            }
        }
        return visited;
    }
};

struct Domain {
    const ProductGraph &graph;
    int width;
    dict<SigSpec, int> leaf_ids;
    std::vector<Value> leaves;
    std::vector<Factors> forms;
    std::map<Factors, std::vector<int>> available;
    std::vector<int> roots;

    Domain(const ProductGraph &g, int w) : graph(g), width(w), forms(g.nodes.size())
    {
        for (int id = 0; id < GetSize(g.nodes); ++id) {
            const auto &p = g.nodes[id];
            if (p.boundary && GetSize(p.output) == width) roots.push_back(id);
            if (GetSize(p.output) >= width || exact_width(p) <= GetSize(p.output))
                available[form(id)].push_back(id);
        }
    }

    static int exact_width(const Product &p)
    {
        return GetSize(p.term->in_a) + GetSize(p.term->in_b);
    }

    bool can_expand(int child, const SigSpec &arg) const
    {
        const auto &p = graph.nodes[child];
        int n = 0;
        while (n < std::min(width, GetSize(p.output)) && p.output[n] == arg[n]) ++n;
        if (n == width) return true;
        // A narrow truncated product widened later is an opaque factor.
        // For a full-precision value the consuming extension must agree.
        int bound = exact_width(p);
        if (n < bound) return false;
        auto low = p.output.extract(0, n);
        return arg == residue(low, width, p.term->is_signed) ||
            (!p.term->is_signed && bound < n && arg == residue(low, width, true));
    }

    const Factors &form(int id)
    {
        auto &items = forms[id];
        if (!items.empty()) return items;
        const auto &t = *graph.nodes[id].term;
        for (const auto *input : {&t.in_a, &t.in_b}) {
            auto arg = residue(*input, width, t.is_signed);
            int child = graph.producer(arg[0]);
            if (child >= 0 && !graph.nodes[child].boundary && can_expand(child, arg)) {
                const auto &sub = form(child);
                items.insert(items.end(), sub.begin(), sub.end());
            } else {
                auto [pos, added] = leaf_ids.emplace(arg, GetSize(leaves));
                if (added) leaves.push_back(compact(arg));
                items.push_back(pos->second);
            }
        }
        std::sort(items.begin(), items.end());
        return items;
    }

    Value old(int id) const
    {
        const auto &p = graph.nodes[id];
        return compact(residue(p.output, width, p.term->is_signed));
    }
};

bool contains(const Factors &larger, const Factors &smaller)
{
    return std::includes(larger.begin(), larger.end(), smaller.begin(), smaller.end());
}

Factors difference(const Factors &a, const Factors &b)
{
    Factors rest;
    std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(rest));
    return rest;
}

struct Materializer {
    Domain &domain;
    const pool<Cell *> &affected;
    std::unique_ptr<Rewrite> patch = std::make_unique<Rewrite>("expression_extract", true);
    std::map<Factors, Value> made;

    Value multiply(Value a, Value b)
    {
        int width = std::min(domain.width, GetSize(a.bits) + GetSize(b.bits));
        bool sign = a.sign || b.sign;
        if (sign && !a.sign && GetSize(a.bits) < width) a.bits.append(State::S0);
        if (sign && !b.sign && GetSize(b.bits) < width) b.bits.append(State::S0);
        auto &m = patch->patch;
        auto y = m.addWire(patch_id(&m), width);
        auto cell = m.addCell(patch_id(&m), ID($macc_v2));
        Macc expr;
        expr.terms.push_back({a.bits, b.bits, sign, false});
        expr.to_cell(cell);
        cell->setPort(ID::Y, y);
        cell->setParam(ID::Y_WIDTH, width);
        return {SigSpec(y), sign};
    }

    Value build(const Factors &key)
    {
        if (key.size() == 1) return domain.leaves[key[0]];
        auto known = made.find(key);
        if (known != made.end()) return known->second;
        auto old = domain.available.find(key);
        if (old != domain.available.end())
            for (int id : old->second)
                if (!affected.count(domain.graph.nodes[id].cell))
                    return made[key] = domain.old(id);
        // Reuse a computed or a live proper subproduct; the strict subset
        // reduces the multiset cardinality even when factor values repeat.
        Factors part;
        for (const auto &[sub, value] : made)
            if (sub.size() > part.size() && sub.size() < key.size() && contains(key, sub))
                part = sub;
        for (const auto &[sub, sources] : domain.available)
            if (sub.size() > part.size() && sub.size() < key.size() && contains(key, sub) &&
                std::any_of(sources.begin(), sources.end(), [&](int id) {
                    return !affected.count(domain.graph.nodes[id].cell);
                })) part = sub;
        if (part.empty()) part.assign(key.begin(), key.begin() + key.size()/2);
        auto a = build(part);
        auto b = build(difference(key, part));
        return made[key] = multiply(a, b);
    }
};

void extract(Domain &domain, RewriteSearch &search)
{
    const auto &g = domain.graph;
    std::set<Factors> common;
    for (int i = 0; i < GetSize(domain.roots); ++i) {
        const auto &a = domain.form(domain.roots[i]);
        for (int j = 0; j < i; ++j) {
            const auto &b = domain.form(domain.roots[j]);
            Factors overlap;
            std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(overlap));
            if (overlap.size() >= 2) common.insert(std::move(overlap));
        }
        // A subproduct of a different output width can already be observable.
        for (const auto &[sub, sources] : domain.available)
            if (sub.size() <= a.size() && contains(a, sub) &&
                std::any_of(sources.begin(), sources.end(), [&](int id) {
                    return g.nodes[id].boundary && id != domain.roots[i];
                })) common.insert(sub);
    }
    for (const auto &sub : common) {
        std::vector<int> consumers;
        for (int id : domain.roots)
            if (contains(domain.form(id), sub)) consumers.push_back(id);

        int anchor = -1;
        auto old = domain.available.find(sub);
        if (old != domain.available.end()) {
            // Keep an existing producer of exactly this class as a source.
            for (int id : old->second)
                if (anchor < 0 || (g.nodes[id].boundary && !g.nodes[anchor].boundary)) anchor = id;
        }
        if (anchor >= 0) {
            auto uses = g.downstream({anchor});
            consumers.erase(std::remove_if(consumers.begin(), consumers.end(), [&](int id) {
                return uses.count(g.nodes[id].cell);
            }), consumers.end());
        }
        if (consumers.empty() || (anchor < 0 && consumers.size() < 2)) continue;
        auto affected = g.downstream(consumers);
        if (anchor >= 0 && affected.count(g.nodes[anchor].cell)) continue;
        Materializer m{domain, affected};
        if (anchor >= 0) m.made[sub] = domain.old(anchor);
        auto shared = m.build(sub);
        for (int id : consumers) {
            const auto &key = domain.form(id);
            auto output = m.made.find(key);
            if (output == m.made.end()) {
                auto rest = m.build(difference(key, sub));
                output = m.made.emplace(key, m.multiply(shared, rest)).first;
            }
            const auto &p = g.nodes[id];
            m.patch->removed.push_back(p.cell);
            m.patch->original.append(p.cell->getPort(ID::Y));
            m.patch->replacement.append(residue(output->second.bits, domain.width, output->second.sign));
        }
        search.offer(std::move(m.patch));
    }
}

} // namespace

void expression_extract_candidates(Module *, const Operators &ops, Visibility &proof, RewriteSearch &search)
{
    ProductGraph graph(ops, proof.walker);
    std::set<int> widths;
    for (const auto &p : graph.nodes)
        if (p.boundary) widths.insert(GetSize(p.output));
    for (int width : widths) {
        Domain domain(graph, width);
        extract(domain, search);
    }
}
} // namespace xls_share
