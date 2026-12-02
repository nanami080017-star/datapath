#pragma once

#include "resource_sharing.h"
#include <algorithm>
#include <array>
#include <map>

namespace xls_share::product_expressions {
USING_YOSYS_NAMESPACE

using Factors = std::vector<int>; // Sorted multiset; repeated factors remain repeated.

struct Value {
    SigSpec bits;
    bool sign;
};

inline SigSpec residue(SigSpec bits, int width, bool sign)
{
    bits.extend_u0(width, sign);
    return bits;
}

// The input here is already a residue modulo 2^W. Compress only an exact
// zero/sign extension; later uses observe at most the same W low bits.
inline Value compact(const SigSpec &bits)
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
    struct Operand { int id; bool product; };
    std::vector<std::array<Operand, 2>> operands;
    std::map<Factors, std::vector<int>> available;
    std::vector<int> roots;

    Domain(const ProductGraph &g, int w) : graph(g), width(w), forms(g.nodes.size()), operands(g.nodes.size())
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
        int port = 0;
        for (const auto *input : {&t.in_a, &t.in_b}) {
            auto arg = residue(*input, width, t.is_signed);
            int child = graph.producer(arg[0]);
            if (child >= 0 && !graph.nodes[child].boundary && can_expand(child, arg)) {
                operands[id][port++] = {child, true};
                const auto &sub = form(child);
                items.insert(items.end(), sub.begin(), sub.end());
            } else {
                auto [pos, added] = leaf_ids.emplace(arg, GetSize(leaves));
                if (added) leaves.push_back(compact(arg));
                items.push_back(pos->second);
                operands[id][port++] = {pos->second, false};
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

inline bool contains(const Factors &larger, const Factors &smaller)
{
    return std::includes(larger.begin(), larger.end(), smaller.begin(), smaller.end());
}

inline Factors difference(const Factors &a, const Factors &b)
{
    Factors rest;
    std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(rest));
    return rest;
}

} // namespace xls_share::product_expressions
