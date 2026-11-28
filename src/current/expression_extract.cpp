#include "product_graph.h"
#include <set>

USING_YOSYS_NAMESPACE
namespace xls_share {
namespace {

using namespace product_expressions;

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
