#pragma once

#include "guards.h"
#include <array>
#include <map>
#include <optional>

YOSYS_NAMESPACE_BEGIN

namespace matrix {

// A route is a DAG of input bits and distinct (select, low, high) decisions.
// The same reachable decision nodes are used for cost, dependency and emission.
class Routes {
public:
    using Column = std::vector<std::pair<int, int>>;
    using Ports = std::array<std::vector<int>, 2>;
    using Projections = dict<Column, std::vector<int>>;

    Routes(Bdd &bdd, Projections &projected) : bdd(bdd), projected(projected) {}

    std::vector<int> route_word(const std::vector<SigSpec> &words, const std::vector<int> &demand, bool decoded)
    {
        if (decoded)
            return decoded_word(words, demand);
        std::vector<int> result;
        for (int bit = 0; bit < GetSize(words.front()); ++bit) {
            Column column;
            for (int i = 0; i < GetSize(words); ++i)
                column.emplace_back(demand[i], intern(words[i][bit]));
            result.push_back(root(column));
        }
        return result;
    }

    std::optional<std::vector<int>> bounded_direct_word(const std::vector<SigSpec> &words,
                                                        const std::vector<int> &demand, int limit)
    {
        // Direct routing uses variable selectors. Collapsing a parent keeps
        // its sole child, its shared child, or the selector between two
        // constants. Every created decision stays reachable.
        decision_limit = limit;
        try {
            return route_word(words, demand, false);
        } catch (const DecisionLimitExceeded &) {
            return std::nullopt;
        }
    }

    int constant(int node) const
    {
        const auto &n = nodes[node];
        if (n.select >= 0 || n.bit.wire)
            return -1;
        if (n.bit.data == State::S0)
            return 0;
        if (n.bit.data == State::S1)
            return 1;
        return -1;
    }

    int mux_bits(const Ports &ports) const
    {
        auto live = reachable(ports);
        return std::count_if(live.begin(), live.end(), [this](int i) { return nodes[i].select >= 0; });
    }

    pool<SigBit> inputs(const Ports &ports) const
    {
        pool<SigBit> result;
        for (int i : reachable(ports))
            if (nodes[i].select < 0)
                result.insert(nodes[i].bit);
        return result;
    }

    std::vector<SigBit> materialize(Module *module, const Ports &ports, const std::string &prefix,
                                    const dict<SigBit, SigBit> &replacement = {}) const
    {
        std::map<std::pair<int, int>, std::vector<int>> by_select;
        std::vector<SigBit> bits(GetSize(nodes));
        for (int i : reachable(ports)) {
            const auto &node = nodes[i];
            if (node.select < 0) {
                if (replacement.count(node.bit))
                    bits[i] = replacement.at(node.bit);
                else
                    bits[i] = node.bit.wire ? SigBit(module->wire(node.bit.wire->name), node.bit.offset) : node.bit;
            } else
                by_select[{node.depth, node.select}].push_back(i);
        }

        int index = 0;
        for (const auto &[key, group] : by_select) {
            SigSpec a, b;
            auto name = prefix + "$route" + std::to_string(index++);
            auto y = module->addWire(module->uniquify(IdString(name + "$y")), GetSize(group));
            for (int i = 0; i < GetSize(group); ++i) {
                const auto &node = nodes[group[i]];
                a.append(bits[node.low]);
                b.append(bits[node.high]);
                bits[group[i]] = SigBit(y, i);
            }
            module->addMux(module->uniquify(IdString(name)), a, b, bits[key.second], y);
        }
        return bits;
    }

private:
    struct Node {
        int select, low, high, depth;
        SigBit bit;
    };

    struct DecisionLimitExceeded {};

    int decision_limit = std::numeric_limits<int>::max();
    Bdd &bdd;
    Projections &projected;
    std::vector<Node> nodes;
    dict<SigBit, int> leaves;
    dict<Column, int> columns;
    dict<std::tuple<int, int, int>, int> decisions;

    void mark(int root, pool<int> &live) const
    {
        if (!live.insert(root).second)
            return;
        const auto &node = nodes[root];
        if (node.select >= 0) {
            mark(node.select, live);
            mark(node.low, live);
            mark(node.high, live);
        }
    }

    pool<int> reachable(const Ports &ports) const
    {
        pool<int> live;
        for (const auto &port : ports)
            for (int root : port)
                mark(root, live);
        return live;
    }

    int intern(SigBit bit)
    {
        auto [it, inserted] = leaves.emplace(bit, GetSize(nodes));
        if (inserted)
            nodes.push_back({-1, 0, 0, 0, bit});
        return it->second;
    }

    int decision(int select, int low, int high)
    {
        if (low == high)
            return low;
        if (constant(select) == 0)
            return low;
        if (constant(select) == 1)
            return high;
        if (constant(low) == 0 && constant(high) == 1)
            return select;
        auto [it, inserted] = decisions.emplace(std::make_tuple(select, low, high), GetSize(nodes));
        if (inserted) {
            if (GetSize(decisions) > decision_limit)
                throw DecisionLimitExceeded{};
            int depth = 1 + std::max({nodes[select].depth, nodes[low].depth, nodes[high].depth});
            nodes.push_back({select, low, high, depth, State::Sx});
        }
        return it->second;
    }

    int root(Column column)
    {
        const int first = column.front().second;
        if (std::all_of(column.begin(), column.end(), [first](auto pair) { return pair.second == first; }))
            return first;

        // The value equality pattern is shared across bits and candidate plans.
        Column pattern;
        dict<int, int> labels;
        for (auto [guard, value] : column) {
            int label = GetSize(labels);
            auto [it, inserted] = labels.emplace(value, label);
            pattern.emplace_back(guard, it->second);
        }
        auto [it, inserted] = projected.emplace(pattern, std::vector<int>());
        if (inserted)
            it->second = eliminate(pattern);
        for (int i = 0; i < GetSize(column); ++i)
            column[i].first = it->second[i];
        return build(column);
    }

    // Forget a control bit exactly when two different values cannot be required
    // for the same assignment of the remaining variables.
    std::vector<int> eliminate(const Column &pattern)
    {
        std::vector<int> guards;
        pool<int> variables, visited;
        for (auto [guard, label] : pattern) {
            guards.push_back(guard);
            bdd.support(guard, variables, visited);
        }
        std::vector<int> order(variables.begin(), variables.end());
        std::sort(order.rbegin(), order.rend());
        for (int var : order) {
            Bdd::OverlapMemo memo;
            bool conflict = false;
            for (int i = 0; i < GetSize(pattern) && !conflict; ++i)
                for (int j = 0; j < i && !conflict; ++j)
                    conflict = pattern[i].second != pattern[j].second &&
                               bdd.conflicts_after_projection(guards[i], guards[j], var, memo);
            if (!conflict)
                for (int &guard : guards)
                    guard = bdd.project(guard, var);
        }
        return guards;
    }

    int build(const Column &column)
    {
        const int first = column.front().second;
        if (std::all_of(column.begin(), column.end(), [first](auto pair) { return pair.second == first; }))
            return first;
        auto cached = columns.find(column);
        if (cached != columns.end())
            return cached->second;

        int var = std::numeric_limits<int>::max();
        for (auto [guard, value] : column)
            var = std::min(var, bdd[guard].var);

        Column sides[2];
        for (auto [guard, value] : column)
            for (int select = 0; select < 2; ++select) {
                int condition = bdd.branch(guard, var, select);
                if (condition)
                    sides[select].emplace_back(condition, value);
            }

        int result;
        if (sides[0].empty() || sides[1].empty()) {
            result = build(sides[sides[0].empty()]);
        } else {
            int low = build(sides[0]);
            int high = build(sides[1]);
            result = decision(intern(bdd.signal(var)), low, high);
        }
        columns.emplace(column, result);
        return result;
    }

    std::vector<int> decoded_word(const std::vector<SigSpec> &words, const std::vector<int> &demand)
    {
        dict<SigSpec, int> index;
        std::vector<SigSpec> sources;
        std::vector<int> guards;
        for (int i = 0; i < GetSize(words); ++i) {
            auto [it, inserted] = index.emplace(words[i], GetSize(sources));
            if (inserted) {
                sources.push_back(words[i]);
                guards.push_back(demand[i]);
            } else {
                guards[it->second] = bdd.either(guards[it->second], demand[i]);
            }
        }

        int count = GetSize(sources);
        std::vector<int> prefix(count + 1), suffix(count + 1);
        for (int i = 0; i < count; ++i) {
            prefix[i + 1] = bdd.either(prefix[i], guards[i]);
            suffix[count - i - 1] = bdd.either(suffix[count - i], guards[count - i - 1]);
        }
        std::vector<int> selects(count);
        std::vector<int> distances(count);
        int zero = intern(State::S0);
        int one = intern(State::S1);
        for (int i = 0; i < count; ++i) {
            int others = bdd.either(prefix[i], suffix[i + 1]);
            selects[i] = others ? root({{guards[i], one}, {others, zero}}) : one;
            pool<int> guard_nodes;
            mark(selects[i], guard_nodes);
            // A default source skips its own decoder. Similar words need fewer
            // distinct data decisions when placed next to the default.
            distances[i] = -std::count_if(guard_nodes.begin(), guard_nodes.end(),
                                           [this](int j) { return nodes[j].select >= 0; });
        }
        auto distance = [&](int a, int b) {
            int result = 0;
            for (int bit = 0; bit < GetSize(sources.front()); ++bit)
                result += sources[a][bit] != sources[b][bit];
            return result;
        };
        // Distinct contiguous wire slices disagree in every bit position. A
        // single constant word has the same distance to all such slices.
        // With two sources the distance sum is also the same on both rows.
        bool equidistant = true;
        if (count > 2) {
            bool has_constant = false;
            for (const auto &word : sources) {
                if (word.is_chunk() && word.as_chunk().wire)
                    continue;
                if (!has_constant && word.is_fully_const()) {
                    has_constant = true;
                    continue;
                }
                equidistant = false;
                break;
            }
        }
        if (!equidistant && count <= 5) {
            // At most two pair comparisons per source on average.
            for (int i = 0; i < count; ++i)
                for (int j = 0; j < i; ++j) {
                    int delta = distance(i, j);
                    distances[i] += delta;
                    distances[j] += delta;
                }
        } else if (!equidistant) {
            // In a bit column with entry x, exactly count - freq[x] other
            // rows disagree. Summing over columns gives every exact row sum
            // in expected O(count * width), preserving the fallback and ties.
            dict<SigBit, int> frequency;
            for (int bit = 0; bit < GetSize(sources.front()); ++bit) {
                frequency.clear();
                for (const auto &word : sources)
                    ++frequency[word[bit]];
                for (int i = 0; i < count; ++i)
                    distances[i] += count - frequency.at(sources[i][bit]);
            }
        }
        int fallback = std::min_element(distances.begin(), distances.end()) - distances.begin();
        std::vector<std::pair<int, int>> order;
        for (int i = 0; i < count; ++i)
            if (i != fallback)
                order.emplace_back(equidistant ? 0 : distance(i, fallback), i);
        std::sort(order.begin(), order.end());

        std::vector<int> result;
        for (SigBit bit : sources[fallback])
            result.push_back(intern(bit));
        for (auto [distance_to_default, i] : order)
            for (int bit = 0; bit < GetSize(result); ++bit)
                result[bit] = decision(selects[i], result[bit], intern(sources[i][bit]));
        return result;
    }
};

} // namespace matrix

YOSYS_NAMESPACE_END
