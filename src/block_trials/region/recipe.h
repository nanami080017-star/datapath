#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstdint>
#include <map>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

namespace block_region {

using Truth = std::uint64_t;
using Area = std::int64_t;
constexpr Truth ones = ~Truth(0);
constexpr int max_inputs = 6;
constexpr std::array<Truth, max_inputs> variable{
    0xaaaaaaaaaaaaaaaaULL, 0xccccccccccccccccULL, 0xf0f0f0f0f0f0f0f0ULL,
    0xff00ff00ff00ff00ULL, 0xffff0000ffff0000ULL, 0xffffffff00000000ULL
};

enum Gate { Buf, Not, And, Nand, Or, Nor, Xor, Xnor, Mux, Opaque };
using Prices = std::array<Area, Opaque>;
constexpr std::array<int, Opaque> arity{1, 1, 2, 2, 2, 2, 2, 2, 3};

inline Truth evaluate(Gate gate, Truth a, Truth b, Truth s)
{
    switch (gate) {
    case Buf: return a;
    case Not: return ~a;
    case And: return a & b;
    case Nand: return ~(a & b);
    case Or: return a | b;
    case Nor: return ~(a | b);
    case Xor: return a ^ b;
    case Xnor: return ~(a ^ b);
    case Mux: return (a & ~s) | (b & s);
    case Opaque: std::abort();
    }
    std::abort();
}

constexpr std::array<Gate, Opaque> inverse{Not, Opaque, Nand, And, Nor, Or, Xnor, Xor, Opaque};

struct Term {
    Gate gate;
    std::array<int, 3> in;
    Truth bits;
    unsigned support;
    int refs = 0;
};

struct Circuit {
    std::vector<Term> terms;
    std::vector<int> roots;
    Area area = 0;
    int gates = 0;
    int shared = 0;
};

class Recipe {
    int first_gate;
    Circuit out;
    std::unordered_map<Truth, int> known;

    void reference(int term)
    {
        auto &node = out.terms[term];
        if (node.refs++ || term < first_gate)
            return;
        for (int i = 0; i < arity[node.gate]; ++i)
            reference(node.in[i]);
    }

    void mark(int term, unsigned root, std::vector<unsigned> &uses) const
    {
        if (term < first_gate || (uses[term] & root))
            return;
        uses[term] |= root;
        const auto &node = out.terms[term];
        for (int i = 0; i < arity[node.gate]; ++i)
            mark(node.in[i], root, uses);
    }

public:
    explicit Recipe(int inputs) : first_gate(2 + inputs)
    {
        known.reserve(32);
        out.terms.reserve(32);
        for (int i = 0; i < first_gate; ++i) {
            const Truth bits = i == 0 ? 0 : i == 1 ? ones : variable[i - 2];
            known.emplace(bits, i);
            out.terms.push_back({Opaque, {}, bits, i < 2 ? 0u : 1u << (i - 2)});
        }
    }

    int make(Gate gate, int a, int b = 0, int s = 0)
    {
        if (gate == Xor && (a == 1 || b == 1))
            return make(Not, a == 1 ? b : a);
        const Truth bits = evaluate(gate, out.terms[a].bits, out.terms[b].bits, out.terms[s].bits);
        auto [iter, added] = known.emplace(bits, int(out.terms.size()));
        if (added) {
            const unsigned support = out.terms[a].support | out.terms[b].support | out.terms[s].support;
            out.terms.push_back({gate, {a, b, s}, bits, support});
        }
        return iter->second;
    }

    int shannon(Truth bits, const std::vector<int> &order, int start = 0)
    {
        auto previous = known.find(bits);
        if (previous != known.end())
            return previous->second;
        const auto complement = known.find(~bits);
        if (complement != known.end())
            return make(Not, complement->second);
        for (int k = start; k < int(order.size()); ++k) {
            const int i = order[k];
            const int shift = 1 << i;
            const Truth sel = variable[i];
            const Truth lo = (bits & ~sel) | ((bits & ~sel) << shift);
            const Truth hi = (bits & sel) | ((bits & sel) >> shift);
            if (lo == hi)
                continue;
            const int s = 2 + i;
            const int a = shannon(lo, order, k + 1);
            if (lo == ~hi)
                return make(Xor, a, s);
            const int b = shannon(hi, order, k + 1);
            if (a == 0)
                return make(And, b, s);
            if (b == 0)
                return make(And, a, make(Not, s));
            if (a == 1)
                return make(Or, b, make(Not, s));
            if (b == 1)
                return make(Or, a, s);
            return make(Mux, a, b, s);
        }
        std::abort();
    }

    // Sparse algebraic normal form. Extract a common XOR in all rows that
    // contain the pair, then finish the remaining equations in this same DAG.
    bool parity(const std::vector<Truth> &outputs, int inputs)
    {
        const unsigned size = 1u << inputs;
        std::vector<std::vector<unsigned>> polynomials;
        for (Truth output : outputs) {
            Truth coeffs = output;
            for (int i = 0; i < inputs; ++i)
                coeffs ^= (coeffs & ~variable[i]) << (1 << i);
            auto &row = polynomials.emplace_back();
            for (unsigned i = 0; i < size; ++i)
                if ((coeffs >> i) & 1)
                    row.push_back(i);
            if (row.size() > unsigned(2 * inputs + 1))
                return false;
        }

        std::array<int, 1 << max_inputs> mono{};
        mono[0] = 1;
        for (unsigned i = 1; i < size; ++i)
            mono[i] = std::has_single_bit(i) ? 2 + std::countr_zero(i) : -1;
        auto monomial = [&](auto &self, unsigned term) -> int {
            if (mono[term] < 0) {
                const unsigned smaller = term & (term - 1);
                mono[term] = make(And, self(self, smaller), mono[term ^ smaller]);
            }
            return mono[term];
        };

        std::vector<std::vector<int>> rows;
        for (const auto &poly : polynomials) {
            auto &row = rows.emplace_back();
            for (unsigned term : poly)
                row.push_back(monomial(monomial, term));
            std::sort(row.begin(), row.end());
        }

        while (true) {
            std::map<std::pair<int, int>, int> freq;
            int weight = 1;
            std::pair<int, int> best{};
            for (const auto &row : rows)
                for (int i = 0; i < int(row.size()); ++i)
                    for (int j = i + 1; j < int(row.size()); ++j) {
                        auto key = std::pair{row[i], row[j]};
                        const int count = ++freq[key];
                        if (count > weight || (count == weight && count > 1 && key < best)) {
                            weight = count;
                            best = key;
                        }
                    }
            if (weight == 1)
                break;
            const auto [a, b] = best;
            const int combined = make(Xor, a, b);
            for (auto &row : rows) {
                if (!std::binary_search(row.begin(), row.end(), a)
                    || !std::binary_search(row.begin(), row.end(), b))
                    continue;
                row.erase(std::lower_bound(row.begin(), row.end(), a));
                row.erase(std::lower_bound(row.begin(), row.end(), b));
                auto pos = std::lower_bound(row.begin(), row.end(), combined);
                if (pos == row.end() || *pos != combined)
                    row.insert(pos, combined);
                else
                    row.erase(pos);
            }
        }

        for (const auto &row : rows) {
            int term = 0;
            for (int literal : row)
                term = make(Xor, term, literal);
            out.roots.push_back(term);
        }
        return true;
    }

    void root(int node) { out.roots.push_back(node); }

    void reverse_roots() { std::reverse(out.roots.begin(), out.roots.end()); }

    Circuit finish(const Prices &price)
    {
        for (int term : out.roots)
            reference(term);
        for (int i = int(out.terms.size()) - 1; i >= first_gate; --i) {
            auto &node = out.terms[i];
            if (!node.refs || node.gate != Not || node.in[0] < first_gate)
                continue;
            auto &child = out.terms[node.in[0]];
            const Gate complement = inverse[child.gate];
            if (child.refs != 1 || complement == Opaque || price[complement] > price[child.gate] + price[Not])
                continue;
            node.gate = complement;
            node.in = child.in;
            child.refs = 0;
        }
        std::vector<unsigned> uses(out.terms.size());
        for (int i = 0; i < int(out.roots.size()); ++i)
            mark(out.roots[i], 1u << i, uses);
        for (int i = first_gate; i < int(out.terms.size()); ++i)
            if (out.terms[i].refs) {
                out.area += price[out.terms[i].gate];
                ++out.gates;
                out.shared += !std::has_single_bit(uses[i]);
            }
        return std::move(out);
    }
};

} // namespace block_region
