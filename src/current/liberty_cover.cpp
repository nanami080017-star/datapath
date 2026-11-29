#include "liberty_cover.h"

#include "passes/techmap/libparse.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <mutex>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace xls_share::liberty_cover {
namespace {

constexpr int max_support = 8;

struct Truth {
    std::array<std::uint64_t, 4> words{};

    bool operator==(const Truth &) const = default;
    bool operator<(const Truth &other) const
    {
        return std::lexicographical_compare(words.rbegin(), words.rend(),
                                            other.words.rbegin(), other.words.rend());
    }

    bool bit(int row) const { return (words[row / 64] >> (row % 64)) & 1; }
    void set(int row) { words[row / 64] |= std::uint64_t{1} << (row % 64); }

    friend Truth operator&(Truth a, const Truth &b)
    {
        for (int i = 0; i < 4; ++i) a.words[i] &= b.words[i];
        return a;
    }
    friend Truth operator|(Truth a, const Truth &b)
    {
        for (int i = 0; i < 4; ++i) a.words[i] |= b.words[i];
        return a;
    }
    friend Truth operator^(Truth a, const Truth &b)
    {
        for (int i = 0; i < 4; ++i) a.words[i] ^= b.words[i];
        return a;
    }
};

struct Leaves {
    std::array<int, max_support> ids{};
    int size = 0;

    bool operator==(const Leaves &) const = default;
    bool operator<(const Leaves &other) const { return ids < other.ids; }
    void push(int id) { ids[size++] = id; }
    int operator[](int i) const { return ids[i]; }
    auto begin() const { return ids.begin(); }
    auto end() const { return ids.begin() + size; }
};

Leaves singleton(int id)
{
    Leaves result;
    result.push(id);
    return result;
}

struct Function {
    Leaves leaves;
    Truth truth;

    bool operator==(const Function &) const = default;
    bool operator<(const Function &other) const
    {
        return std::tie(leaves, truth) < std::tie(other.leaves, other.truth);
    }
};

struct GateKey {
    Gate kind;
    std::array<int, 3> args;
    bool operator==(const GateKey &) const = default;
};

struct Hash {
    static std::size_t mix(std::size_t a, std::size_t b)
    {
        return a ^ (b + 0x9e3779b9 + (a << 6) + (a >> 2));
    }
    std::size_t operator()(const Truth &truth) const
    {
        std::size_t hash = 0;
        for (auto word : truth.words) hash = mix(hash, word);
        return hash;
    }
    std::size_t operator()(const Leaves &leaves) const
    {
        std::size_t hash = leaves.size;
        for (int leaf : leaves) hash = mix(hash, leaf);
        return hash;
    }
    std::size_t operator()(const Function &function) const
    {
        return mix((*this)(function.leaves), (*this)(function.truth));
    }
    std::size_t operator()(const GateKey &key) const
    {
        std::size_t hash = static_cast<int>(key.kind);
        for (int id : key.args) hash = mix(hash, id);
        return hash;
    }
};

struct Projection {
    std::vector<Truth> expand;
    std::vector<int> compact;
};

struct Tables {
    std::array<Truth, max_support + 1> full;
    std::array<std::array<Truth, max_support>, max_support + 1> bits;
    std::array<std::vector<Projection>, max_support + 1> projections;

    Tables()
    {
        for (int width = 0; width <= max_support; ++width) {
            const int rows = 1 << width;
            for (int row = 0; row < rows; ++row) {
                full[width].set(row);
                for (int bit = 0; bit < width; ++bit)
                    if ((row >> bit) & 1) bits[width][bit].set(row);
            }
            projections[width].resize(rows);
            for (int positions = 0; positions < rows; ++positions) {
                auto &projection = projections[width][positions];
                const int projected = 1 << std::popcount(unsigned(positions));
                projection.expand.resize(projected);
                projection.compact.resize(projected);
                for (int row = 0; row < rows; ++row) {
                    int reduced = 0, j = 0;
                    for (unsigned mask = positions; mask; mask &= mask - 1, ++j)
                        reduced |= ((row >> std::countr_zero(mask)) & 1) << j;
                    projection.expand[reduced].set(row);
                    if ((row & ~positions) == 0) projection.compact[reduced] = row;
                }
            }
        }
    }
};

const Tables tables;

Truth align(const Function &function, const Leaves &target)
{
    if (function.leaves == target) return function.truth;
    int positions = 0, i = 0;
    for (int leaf : function.leaves) {
        while (target[i] != leaf) ++i;
        positions |= 1 << i;
    }
    const auto &expand = tables.projections[target.size][positions].expand;
    Truth result;
    for (int block = 0; block < 4; ++block)
        for (auto word = function.truth.words[block]; word; word &= word - 1)
            result = result | expand[64 * block + std::countr_zero(word)];
    return result;
}

Function reduce(const Function &function)
{
    const auto &[leaves, truth] = function;
    int positions = 0;
    for (int bit = 0; bit < leaves.size; ++bit) {
        const int stride = 1 << bit;
        bool depends = false;
        if (stride < 64) {
            for (int i = 0; i < 4; ++i) {
                const auto low_rows = tables.full[leaves.size].words[i] ^ tables.bits[leaves.size][bit].words[i];
                depends |= ((truth.words[i] ^ (truth.words[i] >> stride)) & low_rows) != 0;
            }
        } else {
            const int blocks = stride / 64;
            for (int i = 0; i < 4; ++i)
                if (!(i & blocks)) depends |= truth.words[i] != truth.words[i + blocks];
        }
        positions |= int(depends) << bit;
    }
    if (positions == (1 << leaves.size) - 1) return function;

    Function result;
    for (int i = 0; i < leaves.size; ++i)
        if ((positions >> i) & 1) result.leaves.push(leaves[i]);
    const auto &compact = tables.projections[leaves.size][positions].compact;
    for (int row = 0; row < (1 << result.leaves.size); ++row)
        if (truth.bit(compact[row])) result.truth.set(row);
    return result;
}

bool merge(const Leaves &a, const Leaves &b, int limit, Leaves &result)
{
    result = {};
    auto x = a.begin(), y = b.begin();
    while (x != a.end() && y != b.end()) {
        if (result.size == limit) return false;
        result.push(std::min(*x, *y));
        if (*x == result.ids[result.size - 1]) ++x;
        if (*y == result.ids[result.size - 1]) ++y;
    }
    if (result.size + (a.end() - x) + (b.end() - y) > limit) return false;
    for (; x != a.end(); ++x) result.push(*x);
    for (; y != b.end(); ++y) result.push(*y);
    return true;
}

int arity(Gate kind) { return kind == Gate::Mux ? 3 : 2; }

Truth evaluate(Gate kind, const std::array<Truth, 3> &args, const Truth &full)
{
    const auto &[a, b, c] = args;
    switch (kind) {
    case Gate::Not: return full ^ a;
    case Gate::And: return a & b;
    case Gate::Or: return a | b;
    case Gate::Xor: return a ^ b;
    case Gate::Mux: return (a & b) | ((full ^ a) & c);
    }
    std::abort();
}

Truth evaluate(const Yosys::LibertyExpression &expr, const std::vector<std::string> &inputs,
               const std::array<Truth, max_support> &values, const Truth &full)
{
    using Kind = Yosys::LibertyExpression::Kind;
    switch (expr.kind) {
    case Kind::PIN:
        return values[std::find(inputs.begin(), inputs.end(), expr.name) - inputs.begin()];
    case Kind::AND:
        return evaluate(expr.children[0], inputs, values, full) & evaluate(expr.children[1], inputs, values, full);
    case Kind::OR:
        return evaluate(expr.children[0], inputs, values, full) | evaluate(expr.children[1], inputs, values, full);
    case Kind::XOR:
        return evaluate(expr.children[0], inputs, values, full) ^ evaluate(expr.children[1], inputs, values, full);
    case Kind::NOT:
        return full ^ evaluate(expr.children[0], inputs, values, full);
    case Kind::EMPTY:
        Yosys::log_error("Invalid Liberty cell function.\n");
    }
    std::abort();
}

struct Match {
    int phases;
    Area area;
};

} // namespace

class Library {
public:
    explicit Library(const std::string &path)
    {
        std::ifstream stream(path);
        if (!stream)
            Yosys::log_error("Cannot open Liberty file '%s'.\n", path.c_str());
        constexpr auto attributes = Yosys::merge_names(Yosys::liberty_common_names, Yosys::liberty_pin_names,
            Yosys::liberty_names({"function", "three_state", "ff", "ff_bank", "latch", "latch_bank", "statetable"}));
        Yosys::LibertyParser parser(stream, Yosys::LibertyFilter{attributes});
        Yosys::LibertyMergedCells cells;
        cells.merge(parser);
        for (const auto *cell : cells.cells) {
            const auto *area_attr = cell->find("area");
            if (!area_attr) continue;
            const Area area = std::llround(std::stold(area_attr->value) * scale);
            areas.emplace(cell->args[0], area);
            if (cell->find("ff") || cell->find("ff_bank") || cell->find("latch") ||
                cell->find("latch_bank") || cell->find("statetable"))
                continue;

            std::vector<std::string> inputs;
            const Yosys::LibertyAst *output = nullptr;
            int outputs = 0;
            for (const auto *pin : cell->children) {
                if (pin->id != "pin" || pin->args.size() != 1) continue;
                const auto *direction = pin->find("direction");
                if (!direction) continue;
                if (direction->value == "input") inputs.push_back(pin->args[0]);
                if (direction->value == "output") {
                    ++outputs;
                    output = pin;
                }
            }
            const int size = inputs.size();
            if (outputs != 1 || size == 0 || size > max_support || output->find("three_state")) continue;
            const auto *function = output->find("function");
            if (!function) continue;
            Yosys::LibertyExpression::Lexer lexer(function->value);
            auto expression = Yosys::LibertyExpression::parse(lexer);
            std::unordered_set<std::string> used;
            expression.get_pin_names(used);
            if (expression.kind == Yosys::LibertyExpression::EMPTY ||
                !std::all_of(used.begin(), used.end(), [&](const std::string &pin) {
                    return std::find(inputs.begin(), inputs.end(), pin) != inputs.end();
                }))
                continue;

            width = std::max(width, size);
            std::array<int, max_support> order{};
            std::iota(order.begin(), order.end(), 0);
            const Truth &full = tables.full[size];
            std::array<Truth, max_support> values{};
            std::unordered_set<Truth, Hash> permutations;
            do {
                for (int i = 0; i < size; ++i) values[i] = tables.bits[size][order[i]];
                const Truth base = evaluate(expression, inputs, values, full);
                if (!permutations.insert(base).second) continue;

                for (int phases = 0; phases < (1 << size); ++phases) {
                    for (unsigned changed = phases ? phases ^ (phases - 1) : 0; changed; changed &= changed - 1) {
                        const int index = std::countr_zero(changed);
                        const int pin = std::find(order.begin(), order.begin() + size, index) - order.begin();
                        values[pin] = values[pin] ^ full;
                    }
                    const Truth truth = phases ? evaluate(expression, inputs, values, full) : base;
                    auto &matches = by_function[size][truth];
                    auto item = std::find_if(matches.begin(), matches.end(),
                                             [&](const Match &m) { return m.phases == phases; });
                    if (item == matches.end()) matches.push_back({phases, area});
                    else item->area = std::min(item->area, area);
                }
            } while (std::next_permutation(order.begin(), order.begin() + size));
        }
        const auto &inv = by_function[1][tables.full[1] ^ tables.bits[1][0]];
        auto item = std::find_if(inv.begin(), inv.end(), [](const Match &m) { return m.phases == 0; });
        if (item == inv.end())
            Yosys::log_error("Liberty file '%s' has no inverter.\n", path.c_str());
        inverter = item->area;
    }

    std::unordered_map<std::string, Area> areas;
    std::array<std::unordered_map<Truth, std::vector<Match>, Hash>, max_support + 1> by_function;
    Area inverter;
    int width = 0;
};

const Library &library(const std::string &path)
{
    static std::mutex mutex;
    static std::unordered_map<std::string, Library> libraries;
    const std::lock_guard lock(mutex);
    return libraries.try_emplace(path, path).first->second;
}

Area cell_area(const Library &lib, const std::string &name)
{
    auto it = lib.areas.find(name);
    if (it == lib.areas.end()) Yosys::log_error("Liberty cell '%s' has no area.\n", name.c_str());
    return it->second;
}

namespace {

struct Node {
    int depth = 0;
    GateKey gate{};
    Function signature{};
};

struct Choice {
    Leaves deps;
    Area area;
};

void add_choice(std::vector<Choice> &options, const Leaves &deps, Area area)
{
    auto previous = std::find_if(options.begin(), options.end(), [&](const Choice &choice) {
        return choice.deps == deps;
    });
    if (previous == options.end()) options.push_back({deps, area});
    else previous->area = std::min(previous->area, area);
}

using SupportIndex = std::unordered_map<Leaves, std::vector<int>, Hash>;

std::vector<Function> dependency_cuts(const std::vector<Node> &nodes, int root, const SupportIndex &index)
{
    const auto &[leaves, target] = nodes[root].signature;
    const Truth full = tables.full[leaves.size];
    std::unordered_map<Truth, int, Hash> candidates;
    for (int mask = 1; mask < (1 << leaves.size); ++mask) {
        Leaves support;
        for (int i = 0; i < leaves.size; ++i)
            if ((mask >> i) & 1) support.push(leaves[i]);
        auto found = index.find(support);
        if (found == index.end()) continue;
        for (int divisor : found->second) {
            if (nodes[divisor].depth >= nodes[root].depth) continue;
            const Truth truth = align(nodes[divisor].signature, leaves);
            candidates[truth] = divisor << 1;
            candidates[full ^ truth] = (divisor << 1) | 1;
        }
    }

    std::vector<Function> cuts;
    auto add_cut = [&](int a, int b, Gate kind, bool invert) {
        if ((a >> 1) == (b >> 1)) return;
        if (a > b) std::swap(a, b);
        const Truth mask = tables.full[2];
        const Truth x = tables.bits[2][0] ^ ((a & 1) ? mask : Truth{});
        const Truth y = tables.bits[2][1] ^ ((b & 1) ? mask : Truth{});
        Function cut;
        cut.leaves.push(a >> 1);
        cut.leaves.push(b >> 1);
        cut.truth = evaluate(kind, {x, y, {}}, mask) ^ (invert ? mask : Truth{});
        cuts.push_back(cut);
    };

    for (const auto &[truth, signal] : candidates) {
        auto partner = candidates.find(truth ^ target);
        if (partner != candidates.end()) add_cut(signal, partner->second, Gate::Xor, false);
    }

    std::vector<const std::pair<const Truth, int> *> supersets;
    for (bool invert : {false, true}) {
        const Truth wanted = invert ? full ^ target : target;
        supersets.clear();
        for (const auto &candidate : candidates)
            if ((candidate.first & wanted) == wanted) supersets.push_back(&candidate);
        for (std::size_t i = 0; i < supersets.size(); ++i)
            for (std::size_t j = 0; j < i; ++j)
                if ((supersets[i]->first & supersets[j]->first) == wanted)
                    add_cut(supersets[i]->second, supersets[j]->second, Gate::And, invert);
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    return cuts;
}

std::vector<std::vector<Choice>> cut_choices(const std::vector<Node> &nodes, const std::vector<int> &order,
                                             const Library &lib)
{
    std::vector<std::vector<Choice>> choices(2 * nodes.size());
    choices[0].push_back({{}, 0});
    choices[1].push_back({{}, 0});
    std::vector<std::vector<Function>> cuts(nodes.size());
    cuts[0].push_back({{}, {}});
    SupportIndex support_index;
    for (std::size_t n = 1; n < nodes.size(); ++n)
        support_index[nodes[n].signature.leaves].push_back(n);

    for (int node : order) {
        const auto &[depth, gate, signature] = nodes[node];
        const int pos = node << 1;
        auto &options = cuts[node];
        if (depth == 0) {
            choices[pos].push_back({{}, 0});
        } else {
            // Keep product iteration order for ties during exact-area recovery.
            const int count = arity(gate.kind);
            std::array<const Function *, 3> terms;
            std::unordered_set<Leaves, Hash> seen;
            auto enumerate = [&](auto &visit, int port, const Leaves &leaves) -> void {
                if (port == count) {
                    if (!seen.insert(leaves).second) return;
                    const Truth mask = tables.full[leaves.size];
                    std::array<Truth, 3> values{};
                    for (int i = 0; i < count; ++i)
                        values[i] = align(*terms[i], leaves) ^ ((gate.args[i] & 1) ? mask : Truth{});
                    options.push_back({leaves, evaluate(gate.kind, values, mask)});
                    return;
                }
                Leaves joined;
                for (const auto &cut : cuts[gate.args[port] >> 1]) {
                    if (!merge(leaves, cut.leaves, lib.width, joined)) continue;
                    terms[port] = &cut;
                    visit(visit, port + 1, joined);
                }
            };
            enumerate(enumerate, 0, {});
            if (signature.leaves.size <= lib.width && seen.insert(signature.leaves).second)
                options.push_back(signature);

            auto match = [&](const Function &function) {
                const auto &[leaves, truth] = function;
                for (int phase : {0, 1}) {
                    const Truth wanted = truth ^ (phase ? tables.full[leaves.size] : Truth{});
                    auto &destination = choices[pos | phase];
                    if (leaves.size == 0) {
                        add_choice(destination, {}, 0);
                    } else if (leaves.size == 1) {
                        add_choice(destination, singleton((leaves[0] << 1) | wanted.bit(0)), 0);
                    } else {
                        const auto &index = lib.by_function[leaves.size];
                        auto cells = index.find(wanted);
                        if (cells == index.end()) continue;
                        for (const auto &[phases, area] : cells->second) {
                            Leaves deps;
                            for (int i = 0; i < leaves.size; ++i)
                                deps.push((leaves[i] << 1) | ((phases >> i) & 1));
                            add_choice(destination, deps, area);
                        }
                    }
                }
            };
            for (const auto &cut : options) match(reduce(cut));
            for (const auto &cut : dependency_cuts(nodes, node, support_index)) match(cut);
        }

        options.push_back({singleton(node), tables.bits[1][0]});
        choices[pos | 1].push_back({singleton(pos), lib.inverter});
        if (depth != 0) choices[pos].push_back({singleton(pos | 1), lib.inverter});
    }
    return choices;
}

} // namespace

struct Graph::Data {
    std::vector<Node> nodes{Node{}};
    std::unordered_map<GateKey, int, Hash> structural;
    std::unordered_map<Function, int, Hash> semantic;
};

Graph::Graph() : data_(std::make_unique<Data>()) {}
Graph::~Graph() = default;

int Graph::input()
{
    const int node = data_->nodes.size();
    data_->nodes.push_back({0, {}, {singleton(node), tables.bits[1][0]}});
    return node << 1;
}

int Graph::gate(Gate kind, int a, int b, int s)
{
    if (kind == Gate::Not) return a ^ 1;

    // The commutative sort and phase identity are part of structural interning.
    if (kind != Gate::Mux && a > b) std::swap(a, b);
    // Visit MUX ports in select, true, false order as in the offline estimator.
    const GateKey key{kind, kind == Gate::Mux ? std::array{s, b, a} : std::array{a, b, 0}};
    const auto previous = data_->structural.find(key);
    if (previous != data_->structural.end()) return previous->second;

    const int count = arity(kind);
    std::array<Function, 3> args{};
    Leaves leaves, joined;
    bool fits = true;
    int depth = 0;
    for (int i = 0; i < count; ++i) {
        const int signal = key.args[i];
        const auto &node = data_->nodes[signal >> 1];
        args[i] = node.signature;
        if (signal & 1) args[i].truth = args[i].truth ^ tables.full[args[i].leaves.size];
        fits = fits && merge(leaves, args[i].leaves, max_support, joined);
        if (fits) leaves = joined;
        depth = std::max(depth, node.depth);
    }
    if (!fits) {
        // Retain correlations within the bound using the direct fanins as a cut.
        leaves = {};
        for (int i = 0; i < count; ++i) {
            const int signal = key.args[i];
            if (signal < 2)
                args[i] = {{}, signal ? tables.full[0] : Truth{}};
            else
                args[i] = {singleton(signal >> 1), tables.bits[1][0] ^ ((signal & 1) ? tables.full[1] : Truth{})};
            merge(leaves, args[i].leaves, max_support, joined);
            leaves = joined;
        }
    }

    std::array<Truth, 3> values{};
    for (int i = 0; i < count; ++i) values[i] = align(args[i], leaves);
    const auto signature = reduce({leaves, evaluate(kind, values, tables.full[leaves.size])});
    const auto &[support, truth] = signature;
    int result;
    if (support.size == 0) {
        result = truth.bit(0);
    } else if (support.size == 1) {
        result = (support[0] << 1) | truth.bit(0);
    } else {
        const Truth inverse = truth ^ tables.full[support.size];
        const bool phase = inverse < truth;
        const int id = data_->nodes.size() << 1;
        auto [entry, inserted] = data_->semantic.try_emplace(Function{support, phase ? inverse : truth}, id ^ phase);
        if (inserted) data_->nodes.push_back({depth + 1, key, signature});
        result = entry->second ^ phase;
    }
    data_->structural.emplace(key, result);
    return result;
}

Area Graph::measure(const std::vector<int> &roots, const Library &lib)
{
    const auto &nodes = data_->nodes;
    std::vector<int> order(nodes.size() - 1);
    std::iota(order.begin(), order.end(), 1);
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return nodes[a].depth < nodes[b].depth; });
    const auto choices = cut_choices(nodes, order, lib);
    std::vector<int> fanout(nodes.size());
    for (int root : roots) ++fanout[root >> 1];
    for (int node : order) {
        if (nodes[node].depth == 0) continue;
        const auto &gate = nodes[node].gate;
        for (int i = 0; i < arity(gate.kind); ++i) ++fanout[gate.args[i] >> 1];
    }
    std::vector<const Choice *> best(choices.size());
    best[0] = &choices[0][0];
    best[1] = &choices[1][0];
    std::vector<double> flow(choices.size());
    for (int node : order) {
        const int pos = node << 1;
        for (int id : {pos, pos | 1}) {
            flow[id] = std::numeric_limits<double>::infinity();
            const Leaves alternate = singleton(id ^ 1);
            for (const auto &choice : choices[id]) {
                if (choice.deps == alternate) continue;
                double child_flow = 0;
                for (int child : choice.deps) child_flow += flow[child];
                const double total = choice.area + child_flow;
                if (!best[id] || std::tie(total, choice.area, choice.deps) <
                                     std::tie(flow[id], best[id]->area, best[id]->deps)) {
                    flow[id] = total;
                    best[id] = &choice;
                }
            }
        }
        for (int id : {pos, pos | 1}) {
            const auto &opposite = choices[id].back();
            if (opposite.deps == singleton(id ^ 1) && flow[id ^ 1] + opposite.area < flow[id]) {
                flow[id] = flow[id ^ 1] + opposite.area;
                best[id] = &opposite;
            }
        }
        for (int id : {pos, pos | 1}) {
            if (!best[id]) Yosys::log_error("Liberty cover has no implementation for node %d.\n", node);
            flow[id] /= std::max(1, fanout[node]);
        }
    }

    std::vector<int> refs(choices.size());
    auto reference = [&](auto &ref, int id, int change) -> Area {
        const bool active = refs[id] != 0;
        refs[id] += change;
        if (active == (refs[id] != 0)) return 0;
        Area amount = best[id]->area;
        for (int child : best[id]->deps) amount += ref(ref, child, change);
        return amount;
    };
    for (int root : roots) reference(reference, root, 1);

    for (auto node = order.rbegin(); node != order.rend(); ++node) {
        const int pos = *node << 1;
        for (int id : {pos, pos | 1}) {
            if (!refs[id] || choices[id].size() == 1) continue;
            for (int child : best[id]->deps) reference(reference, child, -1);

            auto price = [&](const Choice &choice) {
                Area amount = choice.area;
                for (int child : choice.deps) amount += reference(reference, child, 1);
                for (int child : choice.deps) reference(reference, child, -1);
                return amount;
            };
            const Choice *selected = best[id];
            Area minimum = price(*selected);
            for (const auto &choice : choices[id]) {
                if (&choice == best[id]) continue;
                if (choice.deps == singleton(id ^ 1) && best[id ^ 1]->deps == singleton(id)) continue;
                const Area amount = price(choice);
                if (amount < minimum) {
                    minimum = amount;
                    selected = &choice;
                }
            }
            best[id] = selected;
            for (int child : selected->deps) reference(reference, child, 1);
        }
    }

    Area area = 0;
    for (std::size_t id = 0; id < refs.size(); ++id)
        if (refs[id]) area += best[id]->area;
    return area;
}

} // namespace xls_share::liberty_cover
