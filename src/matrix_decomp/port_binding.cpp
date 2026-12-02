#include "matrix_decomp.h"
#include "routes.h"
#include "binding_graph.h"
#include <array>
#include <memory>

YOSYS_NAMESPACE_BEGIN

namespace {

using namespace matrix;

int constant(SigBit bit)
{
    if (bit.wire)
        return -1;
    if (bit.data == State::S0)
        return 0;
    if (bit.data == State::S1)
        return 1;
    return -1;
}

// One unit is the cost of a 1-bit data selector. The arithmetic proxy counts
// variable partial products and their reductions, or active sum/carry columns.
int arithmetic_cost(Kind type, int width, bool sign, const std::vector<int> &a, const std::vector<int> &b)
{
    if (type == Mul) {
        int partials = 0;
        int products = 0;
        for (int i = 0; i < GetSize(a); ++i)
            for (int j = 0; j < GetSize(b) && i + j < width; ++j)
                if (a[i] != 0 && b[j] != 0) {
                    ++partials;
                    products += a[i] < 0 && b[j] < 0;
                }
        return products + 2 * std::max(0, partials - width);
    }

    int total = 0;
    int carry = type == Sub;
    for (int i = 0; i < width; ++i) {
        int x = i < GetSize(a) ? a[i] : (sign ? a.back() : 0);
        int y = i < GetSize(b) ? b[i] : (sign ? b.back() : 0);
        if (type == Sub && y >= 0)
            y ^= 1;
        int known_ones = (x == 1) + (y == 1) + (carry == 1);
        int variable = (x < 0) + (y < 0) + (carry < 0);
        total += std::max(0, variable - 1);
        if (i + 1 < width && variable >= 2)
            total += variable == 3 ? 2 : 1;
        carry = known_ones >= 2 ? 1 : known_ones + variable < 2 ? 0 : -1;
    }
    return total;
}

int original_cost(const Row &row)
{
    std::vector<int> a, b;
    for (SigBit bit : row.a)
        a.push_back(constant(bit));
    for (SigBit bit : row.b)
        b.push_back(constant(bit));
    return arithmetic_cost(row.kind, GetSize(row.y), row.sign, a, b);
}

using Group = std::vector<std::pair<int, bool>>;

struct Plan {
    Group group;
    std::unique_ptr<matrix::Routes> routes;
    matrix::Routes::Ports columns;
    bool decoded = false;
    int route_mux_bits = 0;
    int gain = 0;
    int original = 0, bound = 0, saved_mux = 0;
};

int mux_saving(const Graph &graph, const Group &group)
{
    const auto &first = graph.rows[group.front().first];
    dict<SigBit, SigBit> replacement;
    pool<Cell *> consumers;
    for (auto [index, swapped] : group) {
        auto &row = graph.rows[index];
        for (int i = 0; i < GetSize(row.y); ++i) {
            replacement[row.y[i]] = first.y[i];
            auto it = graph.walker.signal_consumers.find(row.y[i]);
            if (it != graph.walker.signal_consumers.end())
                for (const auto &consumer : it->second)
                    if (consumer.cell->type.in(ID($mux), ID($pmux)))
                        consumers.insert(consumer.cell);
        }
    }

    int saved = 0;
    for (auto cell : consumers) {
        SigSpec a = graph.walker.sigmap(cell->getPort(ID::A));
        SigSpec b = graph.walker.sigmap(cell->getPort(ID::B));
        int width = GetSize(a);
        if (cell->type == ID($mux)) {
            for (int i = 0; i < width; ++i)
                if (a[i] != b[i] && replacement.at(a[i], a[i]) == replacement.at(b[i], b[i]))
                    ++saved;
            continue;
        }
        pool<SigSpec> before, after;
        for (int offset = 0; offset < GetSize(b); offset += width) {
            SigSpec orig = b.extract(offset, width);
            SigSpec mapped;
            for (SigBit bit : orig)
                mapped.append(replacement.at(bit, bit));
            before.insert(orig);
            after.insert(mapped);
        }
        // Coalescing two parallel arms keeps one data word and adds one control OR.
        saved += (GetSize(before) - GetSize(after)) * (width - 1);
    }
    return saved;
}

Plan quote(Graph &graph, Group group, const std::vector<int> &costs, MatrixBindings &result)
{
    const auto &first = graph.rows[group.front().first];
    std::array<std::vector<SigSpec>, 2> words;
    std::vector<int> demand;
    int original = 0;
    for (auto [i, swapped] : group) {
        const auto &row = graph.rows[i];
        demand.push_back(row.demand);
        original += costs[i];
        words[0].push_back(graph.binding_operand(swapped ? row.b : row.a, GetSize(row.y)));
        words[1].push_back(graph.binding_operand(swapped ? row.a : row.b, GetSize(row.y)));
    }
    for (auto &port : words) {
        int width = 0;
        for (const auto &word : port)
            width = std::max(width, GetSize(word));
        for (auto &word : port)
            word.extend_u0(width, first.sign);
    }

    int saved = mux_saving(graph, group);
    Plan best;
    bool dependent = false;
    for (bool decoded : {false, true}) {
        Plan plan;
        plan.decoded = decoded;
        plan.routes = std::make_unique<Routes>(graph.guards.bdd, graph.projected);
        std::array<std::vector<int>, 2> classes;
        for (int port = 0; port < 2; ++port) {
            plan.columns[port] = plan.routes->route_word(words[port], demand, decoded);
            for (int root : plan.columns[port])
                classes[port].push_back(plan.routes->constant(root));
        }

        plan.original = original;
        plan.bound = arithmetic_cost(first.kind, GetSize(first.y), first.sign, classes[0], classes[1]);
        plan.saved_mux = saved;
        plan.route_mux_bits = plan.routes->mux_bits(plan.columns);
        plan.gain = plan.original - plan.bound + plan.saved_mux - plan.route_mux_bits;
        if (plan.gain <= best.gain)
            continue;
        if (!graph.independent(group, plan.routes->inputs(plan.columns))) {
            dependent = true;
            continue;
        }
        best = std::move(plan);
    }
    if (best.gain)
        best.group = std::move(group);
    else if (dependent)
        ++result.skipped_dependency;
    else
        ++result.skipped_cost;
    return best;
}

Plan best_group(Graph &graph, MatrixBindings &result, bool count_candidates, bool products_only)
{
    using Signature = std::tuple<Kind, int, bool>;
    std::map<Signature, std::vector<int>> classes;
    std::vector<int> costs(GetSize(graph.rows));
    auto &bdd = graph.guards.bdd;
    for (int i = 0; i < GetSize(graph.rows); ++i) {
        const auto &row = graph.rows[i];
        if (row.kind > Mul || row.demand <= 1 || (products_only && row.kind != Mul))
            continue;
        classes[{row.kind, GetSize(row.y), row.sign}].push_back(i);
        costs[i] = original_cost(row);
        if (count_candidates)
            ++result.candidates[row.kind];
    }

    Plan best;
    for (const auto &[signature, rows] : classes)
        for (int i = 0; i < GetSize(rows); ++i)
            for (int j = i + 1; j < GetSize(rows); ++j) {
                if (bdd.both(graph.rows[rows[i]].demand, graph.rows[rows[j]].demand)) {
                    ++result.skipped_overlap;
                    continue;
                }
                int orientations = std::get<0>(signature) == Sub ? 1 : 2;
                for (int swap = 0; swap < orientations; ++swap) {
                    auto proposal = quote(graph, {{rows[i], false}, {rows[j], bool(swap)}}, costs, result);
                    if (proposal.gain > best.gain)
                        best = std::move(proposal);
                }
            }
    if (!best.gain)
        return best;

    const auto &anchor = graph.rows[best.group.front().first];
    const auto &neighbors = classes.at({anchor.kind, GetSize(anchor.y), anchor.sign});
    int orientations = anchor.kind == Sub ? 1 : 2;
    int union_guard = 0;
    pool<int> included;
    for (auto [i, swapped] : best.group) {
        included.insert(i);
        union_guard = bdd.either(union_guard, graph.rows[i].demand);
    }

    for (;;) {
        Plan extension;
        for (int i : neighbors) {
            if (included.count(i) || bdd.both(union_guard, graph.rows[i].demand))
                continue;
            for (int swap = 0; swap < orientations; ++swap) {
                Group group = best.group;
                group.emplace_back(i, bool(swap));
                auto proposal = quote(graph, std::move(group), costs, result);
                if (proposal.gain > extension.gain)
                    extension = std::move(proposal);
            }
        }
        if (extension.gain <= best.gain)
            return best;
        int i = extension.group.back().first;
        included.insert(i);
        union_guard = bdd.either(union_guard, graph.rows[i].demand);
        best = std::move(extension);
    }
}

void commit(Graph &graph, const Plan &plan, MatrixBindings &result, bool quiet)
{
    auto module = graph.module;
    const auto &first = graph.rows[plan.group.front().first];
    auto name = "$matrix_bind$" + first.cell->name.str();
    auto bits = plan.routes->materialize(module, plan.columns, name);
    SigSpec a, b;
    for (int i : plan.columns[0])
        a.append(bits[i]);
    for (int i : plan.columns[1])
        b.append(bits[i]);
    auto y = module->addWire(module->uniquify(IdString(name + "$y")), GetSize(first.y));
    IdString resource = module->uniquify(IdString(name));
    if (first.kind == Add)
        module->addAdd(resource, a, b, y, first.sign);
    else if (first.kind == Sub)
        module->addSub(resource, a, b, y, first.sign);
    else
        module->addMul(resource, a, b, y, first.sign);

    if (!quiet)
        log("MATRIX_BIND type=%s rows=%d original_op_cost=%d bound_op_cost=%d route_mux_bits=%d "
            "saved_mux_bits=%d objective_gain=%d route_form=%s\n",
            log_id(first.cell->type), GetSize(plan.group), plan.original, plan.bound,
            plan.route_mux_bits, plan.saved_mux, plan.gain, plan.decoded ? "decoded" : "decision");
    for (auto [i, swapped] : plan.group) {
        const auto &row = graph.rows[i];
        SigSpec output = row.cell->getPort(ID::Y);
        module->remove(row.cell);
        module->connect(output, y);
    }
    ++result.bindings[first.kind];
    result.removed_ops += GetSize(plan.group) - 1;
    result.route_mux_bits += plan.route_mux_bits;
}

} // namespace

MatrixBindings matrix_bind(Module *module, bool quiet, bool products_only)
{
    MatrixBindings result;
    bool first = true;
    for (;;) {
        Graph graph(module);
        Plan plan = best_group(graph, result, first, products_only);
        if (!plan.gain)
            return result;
        commit(graph, plan, result, quiet);
        first = false;
    }
}

int64_t matrix_word_cost(Module *module)
{
    ModWalker walker(module->design, module);
    pool<Cell *> marked;
    std::vector<Cell *> live;
    auto mark = [&](Cell *cell) {
        if (marked.insert(cell).second)
            live.push_back(cell);
    };
    auto trace = [&](SigBit bit) {
        auto it = walker.signal_drivers.find(bit);
        if (it != walker.signal_drivers.end())
            for (const auto &driver : it->second)
                mark(driver.cell);
    };
    for (SigBit bit : walker.signal_outputs)
        trace(bit);
    for (auto wire : module->wires())
        if (wire->get_bool_attribute(ID::keep))
            for (SigBit bit : walker.sigmap(SigSpec(wire)))
                trace(bit);
    for (auto cell : module->cells())
        if (kind(cell) == Other || cell->get_bool_attribute(ID::keep))
            mark(cell);

    int64_t cost = 0;
    for (std::size_t i = 0; i < live.size(); ++i) {
        Cell *cell = live[i];
        const Kind type = kind(cell);
        auto inputs = walker.cell_inputs.find(cell);
        if (inputs != walker.cell_inputs.end())
            for (SigBit bit : inputs->second)
                trace(bit);
        if (type == Other)
            continue;
        SigSpec a = walker.sigmap(cell->getPort(ID::A));
        SigSpec b = walker.sigmap(cell->getPort(ID::B));
        SigSpec y = walker.sigmap(cell->getPort(ID::Y));
        if (type <= Mul) {
            bool sign = cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool();
            a = a.extract(0, std::min(GetSize(a), GetSize(y)));
            b = b.extract(0, std::min(GetSize(b), GetSize(y)));
            cost += original_cost({cell, type, a, b, y, {}, sign, {}});
        } else if (type == Mux) {
            for (int bit = 0; bit < GetSize(y); ++bit)
                cost += a[bit] != b[bit];
        } else if (!y.empty()) {
            pool<SigSpec> words;
            for (int offset = 0; offset < GetSize(b); offset += GetSize(y))
                words.insert(b.extract(offset, GetSize(y)));
            cost += GetSize(words) * GetSize(y);
            cost += GetSize(cell->getPort(ID::S)) - GetSize(words);
        }
    }
    return cost;
}

YOSYS_NAMESPACE_END
