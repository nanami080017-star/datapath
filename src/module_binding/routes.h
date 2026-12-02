#pragma once

#include "demand.h"
#include "../current/gate_cost.h"
#include <map>

YOSYS_NAMESPACE_BEGIN
namespace module_binding {

using Area = xls_share::Area;
using Word = std::vector<int>;
using MuxKey = std::tuple<int, int, int>;
using RouteConsumers = dict<int, std::vector<int>>;
namespace weights = xls_share::characterized;

struct Shape {
    IdString type;
    std::pair<int, bool> a, b;
    int y;

    bool commutative() const { return type != ID($sub); }
    bool operator==(const Shape &) const = default;
    bool operator<(const Shape &other) const
    {
        return std::tie(type, a, b, y) < std::tie(other.type, other.a, other.b, other.y);
    }
};

struct Choice {
    Word word;
    int guard;
};

class Routes {
    struct Node {
        SigBit bit;
        int low = 0, high = 0, select = -1, depth = 0;
        Area area = 0;
    };
    matrix::Bdd &bdd;
    std::vector<Node> nodes;
    dict<SigBit, int> inputs;
    dict<MuxKey, int> muxes, existing;
    dict<int, int> guards;
    dict<int, Area> guard_areas;
    dict<std::pair<int, int>, int> selectors;
    pool<int> mux_outputs;

    int input(SigBit bit)
    {
        auto [it, inserted] = inputs.emplace(bit, GetSize(nodes));
        if (inserted)
            nodes.push_back({bit});
        return it->second;
    }

    int mux(int low, int high, int select)
    {
        if (low == high || select == 0)
            return low;
        if (select == 1)
            return high;
        if (low == 0 && high == 1)
            return select;
        if (nodes[select].select >= 0 && nodes[select].low == 1 && nodes[select].high == 0) {
            std::swap(low, high);
            select = nodes[select].select;
        }
        MuxKey key{low, high, select};
        auto old = existing.find(key);
        if (old != existing.end())
            return old->second;
        auto [it, inserted] = muxes.emplace(key, GetSize(nodes));
        if (inserted) {
            Area area = weights::mux2;
            if (low < 2 && high < 2)
                area = weights::inv;
            else if (low < 2 || high < 2) {
                area = low == 1 || high == 1 ? weights::or2 : weights::and2;
                if (low == 1 || high == 0)
                    area += weights::inv;
            }
            int depth = 1 + std::max({nodes[low].depth, nodes[high].depth, nodes[select].depth});
            nodes.push_back({{}, low, high, select, depth, area});
        }
        return it->second;
    }

    int guard(int root)
    {
        if (root <= 1)
            return root;
        auto it = guards.find(root);
        if (it != guards.end())
            return it->second;
        auto [variable, low, high] = bdd[root];
        int a = guard(low), b = guard(high), select = input(bdd.signal(variable));
        return guards.emplace(root, mux(a, b, select)).first->second;
    }

    Area guard_area(int root)
    {
        auto it = guard_areas.find(root);
        if (it != guard_areas.end())
            return it->second;
        pool<int> live;
        footprint(guard(root), live);
        Area total = 0;
        for (int id : live)
            total += area(id);
        return guard_areas.emplace(root, total).first->second;
    }

    int selector(int high, int low)
    {
        auto key = std::make_pair(high, low);
        auto found = selectors.find(key);
        if (found != selectors.end())
            return found->second;

        // Outside high|low either data word can be selected. Dropping a BDD
        // variable is legal exactly when the projected sets remain disjoint.
        int best = high;
        for (;;) {
            int inverse_low = bdd.negate(low);
            for (int candidate : {high, inverse_low})
                if (std::tuple{guard_area(candidate), candidate} <
                    std::tuple{guard_area(best), best})
                    best = candidate;
            if (low <= 1 || high <= 1)
                break;
            int variable = std::min(bdd[high].var, bdd[low].var);
            int a = bdd.project(high, variable), b = bdd.project(low, variable);
            if (bdd.overlaps(a, b))
                break;
            high = a;
            low = b;
        }
        return selectors.emplace(key, guard(best)).first->second;
    }

    void footprint(int id, pool<int> &live) const
    {
        const auto &node = nodes[id];
        if ((node.select < 0 && !mux_outputs.count(id)) || !live.insert(id).second)
            return;
        if (node.select >= 0) {
            footprint(node.low, live);
            footprint(node.high, live);
            footprint(node.select, live);
        }
    }

public:
    Routes(matrix::Bdd &bdd, const ModWalker &walk) : bdd(bdd)
    {
        input(State::S0);
        input(State::S1);
        for (auto cell : walk.module->cells()) {
            if (!cell->type.in(ID($mux), ID($_MUX_), ID($bwmux)))
                continue;
            auto a = walk.sigmap(cell->getPort(ID::A));
            auto b = walk.sigmap(cell->getPort(ID::B));
            auto y = walk.sigmap(cell->getPort(ID::Y));
            auto s = walk.sigmap(cell->getPort(ID::S));
            for (int i = 0; i < GetSize(y); ++i) {
                auto driver = walk.signal_drivers.find(y[i]);
                if (driver == walk.signal_drivers.end() || driver->second.size() != 1 ||
                    walk.signal_inputs.count(y[i]))
                    continue;
                int result = input(y[i]);
                int select = cell->type == ID($bwmux) ? i : 0;
                auto [it, inserted] = existing.emplace(
                    MuxKey{input(a[i]), input(b[i]), input(s[select])}, result);
                if (!inserted && y[i] < nodes[it->second].bit)
                    it->second = result;
                mux_outputs.insert(result);
            }
        }
    }

    Word word(const SigSpec &signal)
    {
        Word result;
        result.reserve(GetSize(signal));
        for (SigBit bit : signal)
            result.push_back(input(bit));
        return result;
    }

    Word route(const std::vector<Choice> &input_choices)
    {
        std::vector<Choice> choices;
        dict<Word, int> positions;
        for (const auto &choice : input_choices) {
            auto [it, inserted] = positions.emplace(choice.word, GetSize(choices));
            if (inserted)
                choices.push_back(choice);
            else
                choices[it->second].guard = bdd.either(choices[it->second].guard, choice.guard);
        }

        // Make the largest guard the default. Only explicit choices require
        // their own selector, and the two ports can have different defaults.
        std::stable_sort(choices.begin(), choices.end(), [&](const Choice &a, const Choice &b) {
            return guard_area(a.guard) > guard_area(b.guard);
        });
        Word result = choices.front().word;
        int covered = choices.front().guard;
        for (int i = 1; i < GetSize(choices); ++i) {
            const auto &next = choices[i];
            int select = selector(next.guard, covered);
            for (int bit = 0; bit < GetSize(result); ++bit)
                result[bit] = mux(result[bit], next.word[bit], select);
            covered = bdd.either(covered, next.guard);
        }
        return result;
    }

    std::vector<int> footprint(const Word &a, const Word &b) const
    {
        pool<int> live;
        for (const Word *word : {&a, &b})
            for (int id : *word)
                footprint(id, live);
        std::vector<int> result(live.begin(), live.end());
        std::sort(result.begin(), result.end());
        return result;
    }

    Area area(int id) const { return nodes[id].area; }
    bool reused(int id) const { return mux_outputs.count(id); }
    int size() const { return GetSize(nodes); }

    std::vector<SigBit> emit(Module &patch, const RouteConsumers &consumers) const
    {
        std::vector<SigBit> signals(nodes.size());
        for (int id = 0; id < GetSize(nodes); ++id)
            signals[id] = nodes[id].bit;

        // The word-level dependency graph sees all inputs of a MUX cell.
        // Pack bits only if every one already feeds the same binding groups.
        // Equal depth keeps each dependency earlier in the emission order.
        std::map<std::tuple<int, int, std::vector<int>>, std::vector<int>> layers;
        for (const auto &[id, groups] : consumers) {
            const auto &node = nodes[id];
            if (node.select >= 0)
                layers[{node.depth, node.select, groups}].push_back(id);
        }
        for (auto &[layer, bits] : layers) {
            const auto select = signals[std::get<1>(layer)];
            std::sort(bits.begin(), bits.end());
            SigSpec low, high;
            for (int id : bits) {
                low.append(signals[nodes[id].low]);
                high.append(signals[nodes[id].high]);
            }
            const auto name = "$module_binding$route$" + std::to_string(bits.front());
            Wire *result = patch.addWire(IdString(name + "$y"), GetSize(bits));
            patch.addMux(IdString(name), low, high, select, result);
            for (int i = 0; i < GetSize(bits); ++i)
                signals[bits[i]] = SigBit(result, i);
        }
        return signals;
    }
};

inline Area operator_area(const Shape &shape, const Word &a, const Word &b)
{
    if (shape.type == ID($mul)) {
        // Count useful partial products and the reductions needed to leave
        // one term per occupied column. The whole-module quote fixes the rank.
        Area ands = 0, reductions = 0;
        std::vector<int> columns(shape.y);
        for (int i = 0; i < GetSize(a) && i < shape.y; ++i)
            if (a[i])
                for (int j = 0; j < GetSize(b) && i + j < shape.y; ++j)
                    if (b[j]) {
                        ands += a[i] > 1 && b[j] > 1 && a[i] != b[j];
                        reductions += columns[i + j]++ > 0;
                    }
        return ands * weights::and2 + reductions * (2 * weights::xor2 + 3 * weights::and2);
    }

    xls_share::BitCost cost;
    dict<int, int> bits;
    const bool is_signed = shape.a.second && shape.b.second;
    auto extend = [&](const Word &word) {
        std::vector<int> result;
        for (int i = 0; i < shape.y; ++i) {
            int bit = i < GetSize(word) ? word[i] : is_signed ? word.back() : 0;
            if (bit > 1) {
                auto [it, inserted] = bits.emplace(bit, GetSize(cost.nodes));
                if (inserted)
                    cost.nodes.emplace_back();
                bit = it->second;
            }
            result.push_back(bit);
        }
        return result;
    };
    auto x = extend(a), y = extend(b);
    bool subtract = shape.type == ID($sub);
    if (subtract)
        for (int &bit : y)
            bit = cost.inv(bit);
    return cost.measure(cost.adder(x, y, subtract).y);
}

} // namespace module_binding
YOSYS_NAMESPACE_END
