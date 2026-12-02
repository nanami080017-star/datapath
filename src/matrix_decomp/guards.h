#pragma once

#include "kernel/modtools.h"
#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

YOSYS_NAMESPACE_BEGIN

namespace matrix {

class Bdd {
public:
    struct Node {
        int var, low, high;
    };

    int atom(SigBit bit)
    {
        auto it = atoms.find(bit);
        if (it != atoms.end())
            return make(it->second, 0, 1);
        int var = GetSize(signals);
        signals.push_back(bit);
        atoms[bit] = var;
        return make(var, 0, 1);
    }

    const Node &operator[](int root) const { return nodes[root]; }
    SigBit signal(int var) const { return signals[var]; }

    int negate(int root)
    {
        auto it = complements.find(root);
        if (it != complements.end())
            return it->second;
        auto [var, low, high] = nodes[root];
        int result = make(var, negate(low), negate(high));
        complements[root] = result;
        complements[result] = root;
        return result;
    }

    int both(int a, int b)
    {
        if (a > b)
            std::swap(a, b);
        if (a <= 1 || a == b)
            return a == 0 ? 0 : b;
        auto key = std::make_pair(a, b);
        auto it = intersections.find(key);
        if (it != intersections.end())
            return it->second;
        int var = std::min(nodes[a].var, nodes[b].var);
        int low = both(branch(a, var, false), branch(b, var, false));
        int high = both(branch(a, var, true), branch(b, var, true));
        int result = make(var, low, high);
        intersections.emplace(key, result);
        return result;
    }

    using OverlapMemo = dict<std::pair<int, int>, bool>;

    bool overlaps(int a, int b)
    {
        if (a > b)
            std::swap(a, b);
        if (a <= 1 || a == b)
            return a != 0;
        auto key = std::make_pair(a, b);
        auto known = intersections.find(key);
        if (known != intersections.end())
            return known->second != 0;
        auto cached = overlap_memo.find(key);
        if (cached != overlap_memo.end())
            return cached->second;
        int var = std::min(nodes[a].var, nodes[b].var);
        bool result = overlaps(branch(a, var, false), branch(b, var, false)) ||
                      overlaps(branch(a, var, true), branch(b, var, true));
        overlap_memo.emplace(key, result);
        return result;
    }

    // The differing-value guards are disjoint. At each retained prefix, only
    // opposite branches of the forgotten variable can create a new collision.
    bool conflicts_after_projection(int a, int b, int var, OverlapMemo &memo)
    {
        if (a <= 1 || b <= 1)
            return false;
        if (a > b)
            std::swap(a, b);
        int level = std::min(nodes[a].var, nodes[b].var);
        if (level > var)
            return false;
        auto key = std::make_pair(a, b);
        auto it = memo.find(key);
        if (it != memo.end())
            return it->second;
        bool result;
        if (level == var) {
            result = nodes[a].var == nodes[b].var &&
                     (overlaps(nodes[a].low, nodes[b].high) ||
                      overlaps(nodes[a].high, nodes[b].low));
        } else {
            result = conflicts_after_projection(branch(a, level, false), branch(b, level, false), var, memo) ||
                     conflicts_after_projection(branch(a, level, true), branch(b, level, true), var, memo);
        }
        memo.emplace(key, result);
        return result;
    }

    int either(int a, int b)
    {
        return negate(both(negate(a), negate(b)));
    }

    int project(int root, int var)
    {
        auto [current, low, high] = nodes[root];
        if (current > var)
            return root;
        auto key = std::make_pair(root, var);
        auto it = projections.find(key);
        if (it != projections.end())
            return it->second;
        int result = current == var ? either(low, high) : make(current, project(low, var), project(high, var));
        projections.emplace(key, result);
        return result;
    }

    void support(int root, pool<int> &variables, pool<int> &visited) const
    {
        if (root <= 1 || !visited.insert(root).second)
            return;
        const auto &node = nodes[root];
        variables.insert(node.var);
        support(node.low, variables, visited);
        support(node.high, variables, visited);
    }

    int branch(int root, int var, bool high) const
    {
        const auto &node = nodes[root];
        return node.var == var ? (high ? node.high : node.low) : root;
    }

private:
    dict<SigBit, int> atoms;
    std::vector<SigBit> signals;
    std::vector<Node> nodes = {
        {std::numeric_limits<int>::max(), 0, 0},
        {std::numeric_limits<int>::max(), 1, 1},
    };
    dict<std::tuple<int, int, int>, int> unique;
    dict<int, int> complements = {{0, 1}, {1, 0}};
    dict<std::pair<int, int>, int> intersections, projections;
    OverlapMemo overlap_memo;

    int make(int var, int low, int high)
    {
        if (low == high)
            return low;
        auto [it, inserted] = unique.emplace(std::make_tuple(var, low, high), GetSize(nodes));
        if (inserted)
            nodes.push_back({var, low, high});
        return it->second;
    }
};

class Guards {
public:
    using Mask = std::pair<int, int>;
    Bdd bdd;
    explicit Guards(const ModWalker &walker) : walker(walker) {}

    Mask predicate(SigBit bit)
    {
        if (!bit.wire) {
            if (bit.data == State::S0)
                return {1, 0};
            if (bit.data == State::S1)
                return {0, 1};
            return {1, 1};
        }
        auto it = cache.find(bit);
        if (it != cache.end())
            return it->second;
        if (!active.insert(bit).second)
            return {1, 1};

        Mask result = {1, 1};
        auto drivers = walker.signal_drivers.find(bit);
        if (drivers == walker.signal_drivers.end()) {
            if (walker.signal_inputs.count(bit))
                result = atom(bit, 1);
        } else if (!walker.signal_inputs.count(bit) && drivers->second.size() == 1) {
            const auto &driver = *drivers->second.begin();
            if (driver.port == ID::Y)
                result = decode(driver.cell, driver.offset, bit);
        }
        active.erase(bit);
        cache[bit] = result;
        return result;
    }

    bool definitely_defined(const SigSpec &word)
    {
        return defined(word) == 1;
    }

private:
    const ModWalker &walker;
    dict<SigBit, Mask> cache;
    pool<SigBit> active;

    Mask atom(SigBit bit, int defined)
    {
        if (defined == 0)
            return {1, 1};
        int high = bdd.atom(bit);
        int unknown = bdd.negate(defined);
        return {bdd.either(unknown, bdd.negate(high)), bdd.either(unknown, high)};
    }

    static Mask invert(Mask value) { return {value.second, value.first}; }

    Mask combine(Mask a, Mask b, bool is_and)
    {
        if (is_and)
            return {bdd.either(a.first, b.first), bdd.both(a.second, b.second)};
        return {bdd.both(a.first, b.first), bdd.either(a.second, b.second)};
    }

    Mask reduce(const SigSpec &word, bool is_and)
    {
        Mask result = is_and ? Mask{0, 1} : Mask{1, 0};
        for (SigBit bit : word)
            result = combine(result, predicate(bit), is_and);
        return result;
    }

    int defined(const SigSpec &word)
    {
        int result = 1;
        for (SigBit bit : word) {
            auto [low, high] = predicate(bit);
            result = bdd.both(result, bdd.negate(bdd.both(low, high)));
            if (result == 0)
                break;
        }
        return result;
    }

    Mask conditioned(Mask value, int condition)
    {
        return {bdd.both(value.first, condition), bdd.both(value.second, condition)};
    }

    Mask possibilities(Mask a, Mask b)
    {
        return {bdd.either(a.first, b.first), bdd.either(a.second, b.second)};
    }

    Mask select(Cell *cell, int offset)
    {
        SigSpec a = walker.sigmap(cell->getPort(ID::A));
        SigSpec b = walker.sigmap(cell->getPort(ID::B));
        SigSpec s = walker.sigmap(cell->getPort(ID::S));
        int fallback = 1, conflict = 0, has_active = 0;
        Mask result = {0, 0};
        for (int i = 0; i < GetSize(s); ++i) {
            auto [low, high] = predicate(s[i]);
            fallback = bdd.both(fallback, low);
            conflict = bdd.either(conflict, bdd.both(high, has_active));
            if (cell->type == ID($pmux))
                conflict = bdd.either(conflict, bdd.both(low, high));
            has_active = bdd.either(has_active, high);
            if (high)
                result = possibilities(result, conditioned(predicate(b[i * GetSize(a) + offset]), high));
        }
        result = possibilities(result, conditioned(predicate(a[offset]), fallback));
        return possibilities(result, {conflict, conflict});
    }

    static bool constant_binary(const SigSpec &word)
    {
        for (SigBit bit : word)
            if (bit.wire || (bit.data != State::S0 && bit.data != State::S1))
                return false;
        return true;
    }

    Mask decode(Cell *cell, int offset, SigBit output)
    {
        auto type = cell->type;
        if (type.in(ID($mux), ID($pmux)))
            return select(cell, offset);

        if (!type.in(ID($eq), ID($ne), ID($logic_not), ID($reduce_bool), ID($reduce_or),
                     ID($reduce_and), ID($logic_or), ID($logic_and), ID($and), ID($or), ID($not),
                     ID($xor), ID($xnor), ID($reduce_xor), ID($reduce_xnor),
                     ID($add), ID($sub), ID($mul), ID($lt), ID($le), ID($gt), ID($ge)))
            return {1, 1};

        SigSpec a = walker.sigmap(cell->getPort(ID::A));
        if (type.in(ID($logic_not), ID($reduce_bool), ID($reduce_or), ID($reduce_and))) {
            if (offset)
                return {1, 0};
            auto value = reduce(a, type == ID($reduce_and));
            return type == ID($logic_not) ? invert(value) : value;
        }
        if (type.in(ID($reduce_xor), ID($reduce_xnor)))
            return offset ? Mask{1, 0} : atom(output, defined(a));
        if (type == ID($not)) {
            if (offset >= GetSize(a))
                a.extend_u0(offset + 1, cell->getParam(ID::A_SIGNED).as_bool());
            return invert(predicate(a[offset]));
        }

        SigSpec b = walker.sigmap(cell->getPort(ID::B));
        if (type.in(ID($logic_and), ID($logic_or)))
            return offset ? Mask{1, 0} : combine(reduce(a, false), reduce(b, false), type == ID($logic_and));

        bool sign = cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool();
        if (type.in(ID($and), ID($or))) {
            if (offset >= GetSize(a))
                a.extend_u0(offset + 1, sign);
            if (offset >= GetSize(b))
                b.extend_u0(offset + 1, sign);
            return combine(predicate(a[offset]), predicate(b[offset]), type == ID($and));
        }
        if (type.in(ID($eq), ID($ne))) {
            if (offset)
                return {1, 0};
            if (!constant_binary(a) && !constant_binary(b))
                return atom(output, bdd.both(defined(a), defined(b)));
            int width = std::max(GetSize(a), GetSize(b));
            a.extend_u0(width, sign);
            b.extend_u0(width, sign);
            if (!constant_binary(b))
                std::swap(a, b);
            Mask equality = {0, 1};
            for (int i = 0; i < width; ++i) {
                Mask term = predicate(a[i]);
                equality = combine(equality, b[i].data == State::S1 ? term : invert(term), true);
            }
            return type == ID($eq) ? equality : invert(equality);
        }
        return atom(output, bdd.both(defined(a), defined(b)));
    }
};

} // namespace matrix

YOSYS_NAMESPACE_END
