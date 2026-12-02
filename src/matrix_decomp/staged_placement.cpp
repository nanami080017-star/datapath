#include "staged_placement.h"

#include "matrix_decomp.h"
#include "routes.h"
#include <array>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <tuple>

YOSYS_NAMESPACE_BEGIN

namespace {

using matrix::Guards;
using matrix::Routes;

using Shape = std::tuple<IdString, int, int, int, bool, bool>;
using Template = std::tuple<Shape, std::optional<Shape>, std::optional<Shape>>;
using Arms = std::map<SigSpec, int>;

bool arithmetic(Cell *cell)
{
    return cell && cell->type.in(ID($add), ID($sub), ID($mul));
}

bool selector(Cell *cell)
{
    return cell && cell->type.in(ID($mux), ID($pmux));
}

Shape shape(Cell *cell)
{
    return {cell->type, GetSize(cell->getPort(ID::A)), GetSize(cell->getPort(ID::B)),
            GetSize(cell->getPort(ID::Y)), cell->getParam(ID::A_SIGNED).as_bool(),
            cell->getParam(ID::B_SIGNED).as_bool()};
}

struct Row {
    Cell *top;
    std::array<SigSpec, 2> args;
    std::array<Cell *, 2> inner;
    int guard;
};

class Network {
public:
    ModWalker walker;
    Guards guards;
    Routes::Projections projected;
    std::vector<Cell *> roots;

    explicit Network(Module *module) : walker(module->design, module), guards(walker)
    {
        for (auto cell : module->cells()) {
            if ((!arithmetic(cell) && !selector(cell)) || cell->get_bool_attribute(ID::keep))
                continue;
            SigSpec word = port(cell, ID::Y);
            pool<SigBit> bits;
            bool unique = !word.empty();
            for (SigBit bit : word) {
                auto it = walker.signal_drivers.find(bit);
                unique &= bit.wire && bits.insert(bit).second && !walker.signal_inputs.count(bit) &&
                          it != walker.signal_drivers.end() && GetSize(it->second) == 1 &&
                          it->second.begin()->cell == cell;
            }
            if (unique)
                drivers.emplace(word, cell);
        }

        pool<SigBit> visible = walker.signal_outputs;
        for (auto wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : walker.sigmap(SigSpec(wire)))
                    visible.insert(bit);
        for (const auto &[word, cell] : drivers) {
            if (!selector(cell))
                continue;
            bool observable = false;
            for (SigBit bit : word) {
                observable |= visible.count(bit);
                auto it = walker.signal_consumers.find(bit);
                if (it == walker.signal_consumers.end())
                    continue;
                for (const auto &use : it->second) {
                    bool data = use.port == ID::A || use.port == ID::B;
                    observable |= !data || !selector(use.cell) ||
                                  driver(port(use.cell, ID::Y)) != use.cell ||
                                  !full_arm(use.cell, use.port, word);
                }
            }
            if (observable)
                roots.push_back(cell);
        }
        std::sort(roots.begin(), roots.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
    }

    SigSpec port(Cell *cell, IdString name)
    {
        return walker.sigmap(cell->getPort(name));
    }

    Cell *driver(const SigSpec &word) const
    {
        return drivers.at(word, nullptr);
    }

    const Arms &leaves(const SigSpec &word)
    {
        auto saved = selection.find(word);
        if (saved != selection.end())
            return saved->second;

        Cell *cell = driver(word);
        Arms expanded;
        if (selector(cell) && active.insert(cell).second) {
            const auto controls = port(cell, ID::S);
            std::vector<int> conditions;
            int any = 0, none = 1;
            bool exclusive = true;
            for (SigBit bit : controls) {
                auto [low, high] = guards.predicate(bit);
                exclusive &= !guards.bdd.overlaps(low, high) && !guards.bdd.overlaps(any, high);
                any = guards.bdd.either(any, high);
                none = guards.bdd.both(none, low);
                conditions.push_back(high);
            }
            if (exclusive) {
                collect(expanded, port(cell, ID::A), none);
                const auto data = port(cell, ID::B);
                for (int i = 0; i < GetSize(controls); ++i)
                    collect(expanded, data.extract(i * GetSize(word), GetSize(word)), conditions[i]);
            }
            active.erase(cell);
        }
        if (expanded.empty())
            expanded.emplace(word, 1);
        return selection.emplace(word, std::move(expanded)).first->second;
    }

    std::map<Template, std::vector<Row>> groups(const Arms &arms, bool include_plain = false)
    {
        std::map<Template, std::vector<Row>> result;
        for (const auto &[word, guard] : arms) {
            Cell *top = driver(word);
            if (!arithmetic(top))
                continue;
            Row row{top, {port(top, ID::A), port(top, ID::B)}, {}, guard};
            std::array<std::optional<Shape>, 2> inner_shapes;
            bool mul = top->type == ID($mul), sum = !mul;
            for (int side = 0; side < 2; ++side) {
                Cell *child = driver(row.args[side]);
                if (!arithmetic(child))
                    continue;
                mul |= child->type == ID($mul);
                sum |= child->type != ID($mul);
                row.inner[side] = child;
                inner_shapes[side] = shape(child);
            }
            if ((!mul || !sum) && !include_plain)
                continue;
            const auto outer = shape(top);
            if (top->type != ID($sub) && GetSize(row.args[0]) == GetSize(row.args[1]) &&
                std::get<4>(outer) == std::get<5>(outer) && inner_shapes[1] < inner_shapes[0]) {
                std::swap(row.args[0], row.args[1]);
                std::swap(row.inner[0], row.inner[1]);
                std::swap(inner_shapes[0], inner_shapes[1]);
            }
            result[{outer, inner_shapes[0], inner_shapes[1]}].push_back(std::move(row));
        }
        return result;
    }

    bool independent(Cell *root, const pool<SigBit> &inputs) const
    {
        std::vector<Cell *> pending;
        pool<Cell *> seen;
        auto trace = [&](SigBit bit) {
            auto it = walker.signal_drivers.find(bit);
            if (it != walker.signal_drivers.end())
                for (const auto &source : it->second)
                    if (seen.insert(source.cell).second)
                        pending.push_back(source.cell);
        };
        for (SigBit bit : inputs)
            trace(bit);
        for (int i = 0; i < GetSize(pending); ++i) {
            Cell *cell = pending[i];
            if (cell == root)
                return false;
            auto it = walker.cell_inputs.find(cell);
            if (it != walker.cell_inputs.end())
                for (SigBit bit : it->second)
                    trace(bit);
        }
        return true;
    }

private:
    dict<SigSpec, Cell *> drivers;
    std::map<SigSpec, Arms> selection;
    pool<Cell *> active;

    bool full_arm(Cell *cell, IdString input, const SigSpec &word)
    {
        SigSpec signal = port(cell, input);
        if (input == ID::A)
            return signal == word;
        int width = GetSize(cell->getPort(ID::Y));
        if (width != GetSize(word))
            return false;
        for (int start = 0; start < GetSize(signal); start += width)
            if (signal.extract(start, width) == word)
                return true;
        return false;
    }

    void collect(Arms &result, const SigSpec &word, int condition)
    {
        if (!condition)
            return;
        for (const auto &[leaf, guard] : leaves(word)) {
            int covered = guards.bdd.both(condition, guard);
            if (covered)
                result[leaf] = guards.bdd.either(result[leaf], covered);
        }
    }
};

struct Expression {
    Cell *prototype = nullptr;
    std::array<int, 2> inputs = {};
    int offset = 0;
    int width = 0;
    int select = -1;
};

struct Plan {
    Cell *root;
    int mask;
    int rows;
    bool decoded = false;
    std::unique_ptr<Routes> routes;
    Routes::Ports ports;
    std::vector<Expression> expression;
    std::array<std::vector<SigSpec>, 2> retained;
    int64_t cost = 0;
    int templates = 0, mixed_templates = 0;
    std::array<int, 2> expanded = {};

    Plan(Network &network, Cell *root, int mask, int rows)
        : root(root), mask(mask), rows(rows),
          routes(std::make_unique<Routes>(network.guards.bdd, network.projected)) {}

    int operand(const std::vector<SigSpec> &words, const std::vector<int> &guards)
    {
        const auto route = routes->route_word(words, guards, decoded);
        int index = GetSize(expression);
        expression.push_back({nullptr, {}, GetSize(ports[0]), GetSize(route)});
        ports[0].insert(ports[0].end(), route.begin(), route.end());
        return index;
    }

    int operation(Cell *prototype, std::array<int, 2> inputs)
    {
        int index = GetSize(expression);
        expression.push_back({prototype, inputs, 0, 0});
        return index;
    }

    int select(int guard, int low, int high)
    {
        int index = GetSize(expression);
        expression.push_back({nullptr, {low, high}, 0, 0, guard});
        return index;
    }
};

bool same_child(const std::vector<Row> &rows, int side)
{
    Cell *first = rows.front().inner[side];
    return first && std::all_of(rows.begin(), rows.end(), [first, side](const Row &row) {
        return row.inner[side] == first;
    });
}

bool complete_output(Network &network, Cell *root, const Arms &arms,
                     const pool<Cell *> &chosen, int compute, Plan &plan)
{
    std::vector<SigSpec> bypass;
    std::vector<int> missing;
    for (const auto &[word, guard] : arms)
        if (!chosen.count(network.driver(word))) {
            bypass.push_back(word);
            missing.push_back(guard);
        }

    if (!bypass.empty()) {
        plan.ports[1] = plan.routes->route_word(bypass, missing, plan.decoded);
        auto guard = plan.routes->route_word({SigSpec(State::S0), SigSpec(State::S1)},
                                            {network.guards.bdd.negate(compute), compute}, false);
        plan.ports[1].push_back(guard.front());
    }

    return network.independent(root, plan.routes->inputs(plan.ports));
}

std::optional<Plan> make_plan(Network &network, Cell *root, const Arms &arms,
                              const std::vector<Row> &rows, int mask)
{
    Plan plan(network, root, mask, GetSize(rows));
    std::vector<int> guards;
    pool<Cell *> chosen;
    int compute = 0;
    for (const Row &row : rows) {
        guards.push_back(row.guard);
        chosen.insert(row.top);
        compute = network.guards.bdd.either(compute, row.guard);
    }
    std::array<int, 2> arguments;
    for (int side = 0; side < 2; ++side) {
        Cell *child = rows.front().inner[side];
        // An identical child at every leaf is common to all states. Keeping
        // its exact output implements the same expression as commoning it
        // after routing identical raw operands.
        if (!child || (mask & (1 << side)) || same_child(rows, side)) {
            std::vector<SigSpec> operands;
            for (const Row &row : rows)
                operands.push_back(row.args[side]);
            arguments[side] = plan.operand(operands, guards);
            if (mask & (1 << side))
                plan.retained[side] = std::move(operands);
        } else {
            std::array<int, 2> child_args;
            for (int arg = 0; arg < 2; ++arg) {
                std::vector<SigSpec> raw;
                for (const Row &row : rows)
                    raw.push_back(network.port(row.inner[side], arg ? ID::B : ID::A));
                child_args[arg] = plan.operand(raw, guards);
            }
            arguments[side] = plan.operation(child, child_args);
        }
    }
    plan.operation(rows.front().top, arguments);

    if (!complete_output(network, root, arms, chosen, compute, plan))
        return std::nullopt;
    return plan;
}

void materialize(Module *module, const Plan &plan)
{
    IdString target = plan.root->name;
    std::string prefix = (plan.mixed_templates ? "$matrix_frontier$" : "$matrix_stage$") + target.str();
    auto routed = plan.routes->materialize(module, plan.ports, prefix);
    std::vector<SigSpec> words;
    for (const auto &step : plan.expression) {
        if (step.select >= 0) {
            std::string name = prefix + "$arg" + std::to_string(GetSize(words));
            auto out = module->addWire(module->uniquify(IdString(name + "$y")),
                                       GetSize(words[step.inputs[0]]));
            module->addMux(module->uniquify(IdString(name)), words[step.inputs[0]],
                           words[step.inputs[1]], words[step.select], out);
            words.emplace_back(out);
            continue;
        }
        if (!step.prototype) {
            SigSpec word;
            for (int j = 0; j < step.width; ++j)
                word.append(routed[plan.ports[0][step.offset + j]]);
            words.push_back(std::move(word));
            continue;
        }

        std::string label = prefix + "$op" + std::to_string(GetSize(words));
        auto cell = module->addCell(module->uniquify(IdString(label)), step.prototype->type);
        cell->parameters = step.prototype->parameters;
        auto out = module->addWire(module->uniquify(IdString(label + "$y")),
                                   GetSize(step.prototype->getPort(ID::Y)));
        cell->setPort(ID::A, words[step.inputs[0]]);
        cell->setPort(ID::B, words[step.inputs[1]]);
        cell->setPort(ID::Y, out);
        words.emplace_back(out);
    }

    Cell *root = module->cell(target);
    SigSpec original = root->getPort(ID::Y);
    module->remove(root);
    if (plan.ports[1].empty()) {
        module->connect(original, words.back());
    } else {
        SigSpec bypass;
        for (int i = 0; i < GetSize(original); ++i)
            bypass.append(routed[plan.ports[1][i]]);
        SigBit compute = routed[plan.ports[1].back()];
        module->addMux(module->uniquify(IdString(prefix + "$result")), bypass, words.back(), compute, original);
    }
}

int64_t quote(Module *module, const Plan &plan)
{
    auto trial = std::unique_ptr<Module>(module->clone());
    trial->design = module->design;
    materialize(trial.get(), plan);
    return matrix_word_cost(trial.get());
}

struct Region {
    Cell *root;
    std::vector<Plan> whole, interior;
};

const Plan *best(const std::vector<Plan> &offers)
{
    if (offers.empty())
        return nullptr;
    return &*std::min_element(offers.begin(), offers.end(), [](const Plan &a, const Plan &b) {
        return a.cost < b.cost;
    });
}

struct FrontierGroup {
    std::vector<Row> rows;
    int templates = 0, mixed_templates = 0;
};

std::map<Shape, FrontierGroup> frontier_groups(Network &network, const Arms &arms)
{
    std::map<Shape, FrontierGroup> result;
    for (auto &[signature, rows] : network.groups(arms, true)) {
        auto &[outer, left, right] = signature;
        bool mul = std::get<0>(outer) == ID($mul), sum = !mul;
        for (const auto &inner : {left, right})
            if (inner) {
                mul |= std::get<0>(*inner) == ID($mul);
                sum |= std::get<0>(*inner) != ID($mul);
            }
        auto &group = result[outer];
        ++group.templates;
        group.mixed_templates += mul && sum;
        group.rows.insert(group.rows.end(), std::make_move_iterator(rows.begin()),
                          std::make_move_iterator(rows.end()));
    }
    return result;
}

// Index zero retains all original words. Each other choice expands one
// compatible child group; every other outer row keeps its own operand.
std::vector<std::vector<int>> input_cuts(const std::vector<Row> &rows, int side)
{
    std::map<Shape, std::vector<int>> by_shape;
    for (int i = 0; i < GetSize(rows); ++i)
        if (Cell *child = rows[i].inner[side])
            by_shape[shape(child)].push_back(i);
    std::vector<std::vector<int>> result(1);
    for (auto &[signature, matched] : by_shape) {
        Cell *first = rows[matched.front()].inner[side];
        if (std::any_of(matched.begin(), matched.end(), [&](int i) { return rows[i].inner[side] != first; }))
            result.push_back(std::move(matched));
    }
    return result;
}

int frontier_argument(Network &network, Plan &plan, const std::vector<Row> &rows,
                      int side, const std::vector<int> &expanded)
{
    std::vector<bool> expand(GetSize(rows));
    for (int i : expanded)
        expand[i] = true;

    std::vector<SigSpec> retained;
    std::vector<int> retained_guards, shared_guards;
    std::array<std::vector<SigSpec>, 2> raw;
    for (int i = 0; i < GetSize(rows); ++i) {
        const auto &row = rows[i];
        if (expand[i]) {
            shared_guards.push_back(row.guard);
            raw[0].push_back(network.port(row.inner[side], ID::A));
            raw[1].push_back(network.port(row.inner[side], ID::B));
        } else {
            retained_guards.push_back(row.guard);
            retained.push_back(row.args[side]);
        }
    }

    if (expanded.empty())
        return plan.operand(retained, retained_guards);

    std::array<int, 2> arguments;
    for (int i = 0; i < 2; ++i)
        arguments[i] = plan.operand(raw[i], shared_guards);
    int shared = plan.operation(rows[expanded.front()].inner[side], arguments);
    if (retained.empty())
        return shared;

    auto &bdd = network.guards.bdd;
    int share = 0, keep = 0;
    for (int guard : shared_guards)
        share = bdd.either(share, guard);
    for (int guard : retained_guards)
        keep = bdd.either(keep, guard);

    int original = plan.operand(retained, retained_guards);
    int gate = plan.operand({SigSpec(State::S0), SigSpec(State::S1)}, {keep, share});
    return plan.select(gate, original, shared);
}

std::optional<Plan> frontier_plan(Network &network, Cell *root, const Arms &arms,
                                  const FrontierGroup &group,
                                  const std::array<const std::vector<int> *, 2> &cuts, bool decoded)
{
    int mask = int(!cuts[0]->empty()) + 2 * int(!cuts[1]->empty());
    Plan plan(network, root, mask, GetSize(group.rows));
    plan.decoded = decoded;
    plan.templates = group.templates;
    plan.mixed_templates = group.mixed_templates;
    pool<Cell *> chosen;
    int compute = 0;
    for (const auto &row : group.rows) {
        chosen.insert(row.top);
        compute = network.guards.bdd.either(compute, row.guard);
    }

    std::array<int, 2> arguments;
    for (int side = 0; side < 2; ++side) {
        plan.expanded[side] = GetSize(*cuts[side]);
        arguments[side] = frontier_argument(network, plan, group.rows, side, *cuts[side]);
    }
    plan.operation(group.rows.front().top, arguments);
    if (!complete_output(network, root, arms, chosen, compute, plan))
        return std::nullopt;
    return plan;
}

int frontier(Module *module, Network &network, bool compare_routes)
{
    std::vector<Region> regions;
    for (Cell *root : network.roots) {
        const auto &arms = network.leaves(network.port(root, ID::Y));
        Region region{root, {}, {}};
        for (const auto &[signature, group] : frontier_groups(network, arms)) {
            if (!group.mixed_templates || GetSize(group.rows) < 2)
                continue;
            auto a = input_cuts(group.rows, 0), b = input_cuts(group.rows, 1);
            for (const auto &left : a)
                for (const auto &right : b) {
                    for (bool decoded : {false, true}) {
                        if (decoded && !compare_routes)
                            break;
                        auto plan = frontier_plan(network, root, arms, group, {&left, &right}, decoded);
                        if (plan)
                            region.whole.push_back(std::move(*plan));
                    }
                }
        }
        if (!region.whole.empty())
            regions.push_back(std::move(region));
    }

    int trials = 0, applied = 0, mixed_applied = 0, expanded_applied = 0;
    int64_t original = regions.empty() ? 0 : matrix_word_cost(module);
    for (auto &region : regions) {
        for (Plan &plan : region.whole)
            plan.cost = quote(module, plan);
        trials += GetSize(region.whole);
        const auto winner = best(region.whole);
        bool accept = winner->cost < original;
        log("MATRIX_FRONTIER_ROOT module=%s root=%s root_rows=%d templates=%d mixed_templates=%d "
            "mask=%d expanded_a=%d expanded_b=%d decoded=%d offers=%d original_cost=%lld candidate_cost=%lld applied=%d\n",
            log_id(module), log_signal(network.port(region.root, ID::Y)).c_str(), winner->rows,
            winner->templates, winner->mixed_templates, winner->mask, winner->expanded[0], winner->expanded[1], winner->decoded,
            GetSize(region.whole), static_cast<long long>(original), static_cast<long long>(winner->cost), accept);
        if (!accept)
            continue;
        original = winner->cost;
        mixed_applied += winner->templates > 1;
        expanded_applied += winner->mask != 0;
        materialize(module, *winner);
        ++applied;
    }
    log("MATRIX_FRONTIER module=%s roots=%d trials=%d applied=%d cross_template=%d expanded=%d\n",
        log_id(module), GetSize(regions), trials, applied, mixed_applied, expanded_applied);
    return applied;
}

} // namespace

int matrix_stage_placement(Module *module, const std::string &mode)
{
    Network network(module);
    if (mode == "frontier" || mode == "routed")
        return frontier(module, network, mode == "routed");
    const bool staged_mode = mode == "staged";
    std::vector<Region> regions;
    int whole_trials = 0, interior_trials = 0, staged_wins = 0, applied = 0;
    for (Cell *root : network.roots) {
        const auto &arms = network.leaves(network.port(root, ID::Y));
        Region region{root, {}, {}};
        for (const auto &[signature, rows] : network.groups(arms)) {
            if (GetSize(rows) < 2)
                continue;
            auto whole = make_plan(network, root, arms, rows, 0);
            if (!whole)
                continue;
            region.whole.push_back(std::move(*whole));
            if (!staged_mode)
                continue;

            int flexible = 0;
            for (int side = 0; side < 2; ++side)
                if (rows.front().inner[side] && !same_child(rows, side))
                    flexible |= 1 << side;
            // A staged cut independently retains the complete typed word of
            // either immediate child in the common two-level expression.
            for (int mask = flexible; mask; mask = (mask - 1) & flexible) {
                auto interior = make_plan(network, root, arms, rows, mask);
                if (interior)
                    region.interior.push_back(std::move(*interior));
            }
        }
        if (!region.whole.empty())
            regions.push_back(std::move(region));
    }

    if (!regions.empty()) {
        int64_t original = matrix_word_cost(module);
        for (auto &region : regions) {
            for (Plan &plan : region.whole)
                plan.cost = quote(module, plan);
            for (Plan &plan : region.interior)
                plan.cost = quote(module, plan);

            whole_trials += GetSize(region.whole);
            interior_trials += GetSize(region.interior);
            const auto whole = best(region.whole);
            const auto interior = best(region.interior);
            bool interior_wins = interior && interior->cost < whole->cost && interior->cost < original;
            staged_wins += interior_wins;
            const auto staged = interior_wins ? interior : whole;
            const auto candidate = staged_mode ? staged : whole;
            bool accept = candidate->cost < original;
            const auto signal = log_signal(network.port(region.root, ID::Y));
            log("MATRIX_STAGE_ROOT module=%s root=%s mode=%s original_cost=%lld raw_cost=%lld whole_cost=%lld "
                "interior_cost=%lld staged_cost=%lld whole_offers=%d interior_offers=%d "
                "staged_mask=%d selected_mask=%d rows=%d applied=%d\n",
                log_id(module), signal.c_str(), mode.c_str(), static_cast<long long>(original),
                static_cast<long long>(whole->cost), static_cast<long long>(std::min(original, whole->cost)),
                static_cast<long long>(interior ? interior->cost : -1),
                static_cast<long long>(staged_mode ? std::min(original, staged->cost) : -1),
                GetSize(region.whole),
                GetSize(region.interior), staged_mode && staged->cost < original ? staged->mask : -1,
                accept ? candidate->mask : -1, candidate->rows, accept);
            if (accept) {
                for (int side = 0; side < 2; ++side)
                    if (!candidate->retained[side].empty()) {
                        log("MATRIX_STAGE_KEEP module=%s root=%s port=%s words",
                            log_id(module), signal.c_str(), side ? "B" : "A");
                        for (const auto &word : candidate->retained[side])
                            log(" %s", log_signal(word).c_str());
                        log("\n");
                    }
                original = candidate->cost;
                materialize(module, *candidate);
                ++applied;
            }
        }
    }
    log("MATRIX_STAGE module=%s mode=%s roots=%d whole_trials=%d interior_trials=%d "
        "staged_wins=%d applied=%d\n", log_id(module), mode.c_str(), GetSize(regions),
        whole_trials, interior_trials, staged_wins, applied);
    return applied;
}

YOSYS_NAMESPACE_END
