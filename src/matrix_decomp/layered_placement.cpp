#include "layered_placement.h"

#include "binary_placement.h"
#include "guards.h"
#include "matrix_decomp.h"
#include <array>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <tuple>

YOSYS_NAMESPACE_BEGIN

namespace {

using matrix::PlacementCharge;
using matrix::PlacementNode;
using matrix::PlacementSolution;

using Shape = std::tuple<IdString, int, int, int, bool, bool>;
using Signature = std::tuple<Shape, std::optional<Shape>, std::optional<Shape>>;
using Tuple = std::vector<SigSpec>;

bool arithmetic(Cell *cell)
{
    return cell && cell->type.in(ID($add), ID($sub), ID($mul));
}

Shape shape(Cell *cell)
{
    return {cell->type, GetSize(cell->getPort(ID::A)), GetSize(cell->getPort(ID::B)),
            GetSize(cell->getPort(ID::Y)), cell->getParam(ID::A_SIGNED).as_bool(),
            cell->getParam(ID::B_SIGNED).as_bool()};
}

class Components {
public:
    explicit Components(int count) : parents(count)
    {
        std::iota(parents.begin(), parents.end(), 0);
    }

    int root(int n)
    {
        if (parents[n] != n)
            parents[n] = root(parents[n]);
        return parents[n];
    }

    void join(int a, int b)
    {
        parents[root(a)] = root(b);
    }

private:
    std::vector<int> parents;
};

struct Leaf {
    Signature signature;
    std::array<SigSpec, 2> operands;
    std::array<Cell *, 2> children;
};

class Network {
public:
    ModWalker walker;
    pool<SigBit> visible;
    dict<SigSpec, Cell *> drivers;
    std::vector<Cell *> selectors;
    dict<Cell *, int> selector_index;
    dict<Cell *, Leaf> mixed;

    explicit Network(Module *module) : walker(module->design, module), visible(walker.signal_outputs)
    {
        for (auto wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : walker.sigmap(SigSpec(wire)))
                    visible.insert(bit);

        matrix::Guards guards(walker);
        for (Cell *cell : module->cells()) {
            if ((cell->type != ID($mux) && !arithmetic(cell)) || cell->get_bool_attribute(ID::keep))
                continue;
            SigSpec output = port(cell, ID::Y);
            if (!owns(cell, output))
                continue;
            if (cell->type == ID($mux)) {
                if (!guards.definitely_defined(port(cell, ID::S)))
                    continue;
                selectors.push_back(cell);
            }
            drivers.emplace(output, cell);
        }
        std::sort(selectors.begin(), selectors.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        for (int i = 0; i < GetSize(selectors); ++i)
            selector_index.emplace(selectors[i], i);

        for (const auto &[word, top] : drivers) {
            if (!arithmetic(top))
                continue;
            Leaf leaf{{}, {port(top, ID::A), port(top, ID::B)}, {}};
            std::array<std::optional<Shape>, 2> inner;
            bool mul = top->type == ID($mul), sum = !mul;
            for (int side = 0; side < 2; ++side) {
                Cell *child = driver(leaf.operands[side]);
                if (!arithmetic(child))
                    continue;
                leaf.children[side] = child;
                inner[side] = shape(child);
                mul |= child->type == ID($mul);
                sum |= child->type != ID($mul);
            }
            if (!mul || !sum)
                continue;
            const Shape outer = shape(top);
            if (top->type != ID($sub) && GetSize(leaf.operands[0]) == GetSize(leaf.operands[1]) &&
                std::get<4>(outer) == std::get<5>(outer) && inner[1] < inner[0]) {
                std::swap(leaf.operands[0], leaf.operands[1]);
                std::swap(leaf.children[0], leaf.children[1]);
                std::swap(inner[0], inner[1]);
            }
            leaf.signature = {outer, inner[0], inner[1]};
            mixed.emplace(top, std::move(leaf));
        }
    }

    SigSpec port(Cell *cell, IdString input) const
    {
        return walker.sigmap(cell->getPort(input));
    }

    Cell *driver(const SigSpec &signal) const
    {
        return drivers.at(signal, nullptr);
    }

    std::vector<std::vector<Cell *>> components() const
    {
        Components sets(GetSize(selectors));
        dict<Cell *, int> source;
        std::map<std::pair<Signature, IdString>, int> inner;
        for (int i = 0; i < GetSize(selectors); ++i)
            for (IdString input : {ID::A, ID::B}) {
                Cell *from = driver(port(selectors[i], input));
                if (selector_index.count(from)) {
                    sets.join(i, selector_index.at(from));
                    continue;
                }
                auto leaf = mixed.find(from);
                if (leaf == mixed.end())
                    continue;
                auto [it, inserted] = source.emplace(from, i);
                if (!inserted)
                    sets.join(i, it->second);
                for (Cell *child : leaf->second.children)
                    if (child) {
                        auto [hit, added] = inner.emplace(std::make_pair(leaf->second.signature, child->name), i);
                        if (!added)
                            sets.join(i, hit->second);
                    }
            }
        std::map<int, std::vector<Cell *>> cells;
        for (int i = 0; i < GetSize(selectors); ++i)
            cells[sets.root(i)].push_back(selectors[i]);
        std::vector<std::vector<Cell *>> result;
        for (auto &[key, group] : cells)
            result.push_back(std::move(group));
        return result;
    }

    bool external(const SigSpec &signal, const pool<Cell *> &internal) const
    {
        for (SigBit bit : signal) {
            if (visible.count(bit))
                return true;
            auto it = walker.signal_consumers.find(bit);
            if (it != walker.signal_consumers.end())
                for (const auto &use : it->second)
                    if (!internal.count(use.cell) || !use.port.in(ID::A, ID::B) ||
                        port(use.cell, use.port) != signal)
                        return true;
        }
        return false;
    }

private:
    bool owns(Cell *cell, const SigSpec &output) const
    {
        pool<SigBit> bits;
        for (SigBit bit : output) {
            auto it = walker.signal_drivers.find(bit);
            if (!bit.wire || !bits.insert(bit).second || walker.signal_inputs.count(bit) ||
                it == walker.signal_drivers.end() || GetSize(it->second) != 1 ||
                it->second.begin()->cell != cell)
                return false;
        }
        return !output.empty();
    }
};

struct Step {
    Cell *prototype;
    int position;
};

struct Vertex {
    Cell *mux = nullptr;
    std::array<int, 2> from = {};
    std::vector<Tuple> existing;
    SigSpec output;
};

struct Plan {
    std::vector<Step> recipe;
    std::vector<Vertex> vertices;
    std::vector<PlacementNode> nodes;
    std::vector<PlacementCharge> resources;
    PlacementSolution cut;
    int selectors = 0, compatible = 0, bypass = 0, observers = 0, lowered = 0;
    int64_t baseline = 0, quote = 0;
};

Tuple reduce_tuple(Tuple tuple, int at, SigSpec result)
{
    tuple[at] = std::move(result);
    tuple.erase(tuple.begin() + at + 1);
    return tuple;
}

int64_t operator_cost(Module *host, Cell *prototype, const Network *network = nullptr)
{
    Module sample;
    sample.design = host->design;
    auto cell = sample.addCell(ID(op), prototype->type);
    cell->parameters = prototype->parameters;
    for (IdString id : {ID::A, ID::B}) {
        auto wire = sample.addWire(id, GetSize(prototype->getPort(id)));
        wire->port_input = true;
        SigSpec signal(wire);
        if (network) {
            const auto operand = network->port(prototype, id);
            for (int i = 0; i < GetSize(operand); ++i)
                if (!operand[i].wire)
                    signal[i] = operand[i];
        }
        cell->setPort(id, signal);
    }
    auto result = sample.addWire(ID::Y, GetSize(prototype->getPort(ID::Y)));
    result->port_output = true;
    cell->setPort(ID::Y, result);
    return matrix_word_cost(&sample);
}

std::vector<Cell *> ancestry(Cell *top, const Leaf &leaf)
{
    std::vector<Cell *> result;
    for (Cell *child : leaf.children)
        if (child)
            result.push_back(child);
    result.push_back(top);
    return result;
}

std::vector<Tuple> leaf_stages(const Network &network, const Plan &plan, Cell *top, const Leaf &leaf)
{
    Tuple raw;
    for (int i = 0; i < 2; ++i) {
        if (Cell *child = leaf.children[i]) {
            raw.push_back(network.port(child, ID::A));
            raw.push_back(network.port(child, ID::B));
        } else {
            raw.push_back(leaf.operands[i]);
        }
    }
    std::vector<Tuple> views = {std::move(raw)};
    const auto cells = ancestry(top, leaf);
    for (int j = 0; j < GetSize(cells); ++j)
        views.push_back(reduce_tuple(views.back(), plan.recipe[j].position, network.port(cells[j], ID::Y)));
    return views;
}

int64_t routing_cost(const Vertex &a, const Vertex &b, const std::vector<int> &widths, int stage)
{
    if (a.mux || b.mux)
        return std::accumulate(widths.begin(), widths.end(), int64_t(0));
    int64_t bits = 0;
    for (int p = 0; p < GetSize(widths); ++p)
        for (int i = 0; i < widths[p]; ++i)
            bits += a.existing[stage][p][i] != b.existing[stage][p][i];
    return bits;
}

bool is_dag(const Plan &plan)
{
    std::vector<int> degrees(GetSize(plan.nodes));
    std::vector<int> ready;
    for (const auto &node : plan.nodes)
        for (int user : node.users)
            ++degrees[user];
    for (int i = 0; i < GetSize(degrees); ++i)
        if (!degrees[i])
            ready.push_back(i);
    for (int i = 0; i < GetSize(ready); ++i)
        for (int user : plan.nodes[ready[i]].users)
            if (--degrees[user] == 0)
                ready.push_back(user);
    return GetSize(ready) == GetSize(degrees);
}

Plan model(Module *module, const Network &network, const std::vector<Cell *> &component,
           const std::vector<Cell *> &leaves)
{
    Plan plan;
    plan.selectors = GetSize(component);
    plan.compatible = GetSize(leaves);
    Cell *example = leaves.front();
    const auto &leaf = network.mixed.at(example);
    for (int side = 0; side < 2; ++side)
        if (Cell *child = leaf.children[side])
            plan.recipe.push_back({child, side});
    plan.recipe.push_back({example, 0});
    int last = GetSize(plan.recipe);

    dict<SigSpec, int> index;
    pool<Cell *> mux_set(component.begin(), component.end());
    pool<Cell *> leaf_set(leaves.begin(), leaves.end());
    std::vector<std::vector<int>> widths;
    for (const auto &stage : leaf_stages(network, plan, example, leaf)) {
        std::vector<int> row;
        for (const auto &word : stage)
            row.push_back(GetSize(word));
        widths.push_back(std::move(row));
    }
    for (Cell *cell : component) {
        SigSpec word = network.port(cell, ID::Y);
        index.emplace(word, GetSize(plan.vertices));
        plan.vertices.push_back({cell, {}, {}, word});
        plan.nodes.push_back({{}, false, network.external(word, mux_set), -1, 0,
                              std::vector<int64_t>(last + 1), {}});
        plan.observers += plan.nodes.back().external;
    }

    std::vector<int64_t> default_advance;
    for (const auto &op : plan.recipe)
        default_advance.push_back(operator_cost(module, op.prototype));

    for (int i = 0; i < plan.selectors; ++i)
        for (int side = 0; side < 2; ++side) {
            const auto word = network.port(plan.vertices[i].mux, side ? ID::B : ID::A);
            auto [it, added] = index.emplace(word, GetSize(plan.vertices));
            int from = it->second;
            if (added) {
                Cell *top = network.driver(word);
                Vertex vertex{nullptr, {}, std::vector<Tuple>(last + 1), word};
                PlacementNode node{{}, true, false, last, 0, std::vector<int64_t>(last + 1),
                                   std::vector<int64_t>(last)};
                if (leaf_set.count(top)) {
                    vertex.existing = leaf_stages(network, plan, top, network.mixed.at(top));
                    node.fixed = 0;
                    node.external = network.external(word, mux_set);
                } else {
                    vertex.existing[last] = {word};
                    ++plan.bypass;
                }
                plan.vertices.push_back(std::move(vertex));
                plan.nodes.push_back(std::move(node));
            }
            plan.vertices[i].from[side] = from;
            if (!side || plan.vertices[i].from[0] != from)
                plan.nodes[from].users.push_back(i);
        }

    for (int i = 0; i < plan.selectors; ++i) {
        auto &node = plan.nodes[i];
        node.advance = default_advance;
        const auto [low, high] = plan.vertices[i].from;
        if (low == high)
            continue;
        for (int j = std::max(plan.nodes[low].fixed, plan.nodes[high].fixed); j <= last; ++j)
            if (j >= 0)
                node.route[j] = routing_cost(plan.vertices[low], plan.vertices[high], widths[j], j);
    }

    // Charge a named source op once across all matching leaves and steps.
    // An externally needed word is live in both endpoint and cut, so its
    // cost is constant and excluded from both graph objectives.
    std::map<IdString, std::pair<Cell *, PlacementCharge>> charges;
    for (Cell *top : leaves) {
        int from = index.at(network.port(top, ID::Y));
        const auto source_cells = ancestry(top, network.mixed.at(top));
        for (int j = 0; j < last; ++j) {
            Cell *op = source_cells[j];
            const bool fixed = plan.nodes[from].external ||
                (j + 1 != last && network.external(network.port(op, ID::Y), leaf_set));
            auto [it, added] = charges.emplace(op->name, std::make_pair(op, PlacementCharge{{}, 0}));
            auto &charge = it->second.second;
            if (added)
                charge.cost = operator_cost(module, op, &network);
            if (fixed)
                charge.cost = 0;
            for (int user : plan.nodes[from].users)
                charge.demands.emplace_back(user, j + 1);
        }
    }
    for (auto &[name, resource] : charges) {
        auto &charge = resource.second;
        if (!charge.cost)
            continue;
        std::sort(charge.demands.begin(), charge.demands.end());
        charge.demands.erase(std::unique(charge.demands.begin(), charge.demands.end()), charge.demands.end());
        plan.baseline += charge.cost;
        plan.resources.push_back(std::move(charge));
    }
    for (int i = 0; i < plan.selectors; ++i)
        plan.baseline += plan.nodes[i].route[last];

    if (!is_dag(plan))
        return plan;
    plan.cut = matrix::minimum_placement(plan.nodes, plan.resources);
    if (plan.cut.feasible)
        for (int i = 0; i < plan.selectors; ++i)
            plan.lowered += plan.cut.stage[i] < last;
    return plan;
}

SigSpec remap(const SigSpec &word, Module *module)
{
    SigSpec result;
    for (SigBit bit : word)
        result.append(bit.wire ? SigBit(module->wire(bit.wire->name), bit.offset) : bit);
    return result;
}

SigSpec pack(const Tuple &tuple)
{
    SigSpec result;
    for (const auto &word : tuple)
        result.append(word);
    return result;
}

class Materializer {
public:
    Materializer(Module *module, const Network &network, const Plan &plan)
        : module(module), network(network), plan(plan)
    {
        for (const Vertex &v : plan.vertices) {
            views.push_back(v.existing);
            views.back().resize(GetSize(plan.recipe) + 1);
            for (auto &stage : views.back())
                for (auto &word : stage)
                    word = remap(word, module);
        }
    }

    void apply()
    {
        int last = GetSize(plan.recipe);
        std::vector<std::pair<SigSpec, SigSpec>> outputs;
        for (int i = 0; i < plan.selectors; ++i)
            if (plan.nodes[i].external)
                outputs.emplace_back(remap(plan.vertices[i].mux->getPort(ID::Y), module), value(i, last)[0]);
        for (int i = 0; i < plan.selectors; ++i)
            module->remove(module->cell(plan.vertices[i].mux->name));
        for (const auto &[before, after] : outputs)
            module->connect(before, after);
    }

private:
    Module *module;
    const Network &network;
    const Plan &plan;
    std::vector<std::vector<Tuple>> views;

    const Tuple &value(int node, int stage)
    {
        Tuple &cached = views[node][stage];
        if (!cached.empty())
            return cached;
        auto &vertex = plan.vertices[node];
        std::string prefix = "$matrix_layered$" + vertex.mux->name.str();
        if (stage == plan.cut.stage[node]) {
            const auto &a = value(vertex.from[0], stage);
            const auto &b = value(vertex.from[1], stage);
            SigSpec low = pack(a), high = pack(b);
            if (low == high) {
                cached = a;
            } else {
                Wire *out = module->addWire(module->uniquify(IdString(prefix + "$y")), GetSize(low));
                auto select = remap(network.port(vertex.mux, ID::S), module);
                module->addMux(module->uniquify(IdString(prefix + "$mux")), low, high, select, out);
                int offset = 0;
                for (const auto &word : a) {
                    cached.push_back(SigSpec(out, offset, GetSize(word)));
                    offset += GetSize(word);
                }
            }
        } else {
            const auto &step = plan.recipe[stage - 1];
            const auto &args = value(node, stage - 1);
            std::string name = prefix + "$step" + std::to_string(stage);
            auto cell = module->addCell(module->uniquify(IdString(name)), step.prototype->type);
            auto out = module->addWire(module->uniquify(IdString(name + "$y")),
                                       GetSize(step.prototype->getPort(ID::Y)));
            cell->parameters = step.prototype->parameters;
            cell->setPort(ID::A, args[step.position]);
            cell->setPort(ID::B, args[step.position + 1]);
            cell->setPort(ID::Y, out);
            cached = reduce_tuple(args, step.position, out);
        }
        return cached;
    }
};

} // namespace

int matrix_layered_placement(Module *module)
{
    Network network(module);
    int components = 0, compatible = 0, cuts = 0, adopted = 0, max_selectors = 0, max_observers = 0;
    int64_t original = 0;
    for (const auto &region : network.components()) {
        std::map<Signature, std::vector<Cell *>> groups;
        pool<Cell *> seen;
        for (Cell *cell : region)
            for (IdString id : {ID::A, ID::B}) {
                Cell *from = network.driver(network.port(cell, id));
                auto found = network.mixed.find(from);
                if (found != network.mixed.end() && seen.insert(from).second)
                    groups[found->second.signature].push_back(from);
            }
        std::optional<Plan> best;
        ++components;
        for (const auto &[signature, leaves] : groups) {
            if (GetSize(leaves) < 2)
                continue;
            Plan candidate = model(module, network, region, leaves);
            ++compatible;
            max_selectors = std::max(max_selectors, candidate.selectors);
            max_observers = std::max(max_observers, candidate.observers);
            if (!candidate.lowered)
                continue;
            ++cuts;
            if (!original)
                original = matrix_word_cost(module);
            auto trial = std::unique_ptr<Module>(module->clone());
            trial->design = module->design;
            Materializer(trial.get(), network, candidate).apply();
            candidate.quote = matrix_word_cost(trial.get());
            log("MATRIX_LAYERED_CUT module=%s region=%d muxes=%d outputs=%d sources=%d bypass=%d stages=%d "
                "lowered=%d shared_charges=%d model_before=%lld model_after=%lld word_before=%lld word_after=%lld\n",
                log_id(module), components, candidate.selectors, candidate.observers, candidate.compatible,
                candidate.bypass, GetSize(candidate.recipe), candidate.lowered, GetSize(candidate.resources),
                static_cast<long long>(candidate.baseline), static_cast<long long>(candidate.cut.cost),
                static_cast<long long>(original), static_cast<long long>(candidate.quote));
            if (candidate.quote < original && (!best || candidate.quote < best->quote))
                best = std::move(candidate);
        }
        if (!best)
            continue;
        for (int i = 0; i < best->selectors; ++i) {
            const auto &v = best->vertices[i];
            log("MATRIX_LAYERED_STAGE module=%s region=%d signal=%s stage=%d needed=%d original_result=%d\n",
                log_id(module), components, log_signal(v.output).c_str(), best->cut.stage[i], best->cut.needed[i],
                best->nodes[i].external);
        }
        Materializer(module, network, *best).apply();
        original = best->quote;
        ++adopted;
    }
    log("MATRIX_LAYERED module=%s components=%d compatible=%d cuts=%d adopted=%d max_muxes=%d max_outputs=%d\n",
        log_id(module), components, compatible, cuts, adopted, max_selectors, max_observers);
    return adopted;
}

YOSYS_NAMESPACE_END
