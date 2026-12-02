#include "truth.h"
#include "../../current/area_model.h"

#include "kernel/utils.h"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <set>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using namespace block_encode;
namespace area = xls_share::characterized;
using Area = std::int64_t;
using Site = std::pair<IdString, IdString>;
constexpr int bound_width = 3;

struct Stats {
    int routes = 0, roots = 0, blocks = 0, eligible = 0, assignments = 0, proposals = 0, commits = 0;
    int changed_roots = 0, destination_ports = 0, nonhomologous = 0, max_bound = 0, max_classes = 0;
    int code_bits = 0, shared_code_bits = 0, shared_word_bits = 0, old_cells = 0;
    int new_control_gates = 0, new_word_muxes = 0;
    Area gain = 0;
};

struct Route {
    Cell *cell;
    SigSpec y, select;
    std::vector<SigSpec> arms;
    Support support;
    std::vector<int> choose;
};

struct Projection {
    int route, offset;
};

struct Window {
    int root;
    Support support;
    pool<int> included;
    std::vector<SigSpec> table;
};

using Sites = std::set<Site>;

struct Net {
    const ModWalker &walk;
    ControlCone controls;
    std::vector<Route> routes;
    dict<SigBit, Projection> routes_at;
    dict<Cell *, int> route_ids;
    dict<SigBit, Sites> port_sites;
    dict<Cell *, Area> prices;
    std::map<Truth, SigBit> existing;

    explicit Net(const ModWalker &walk) : walk(walk), controls(walk)
    {
        auto modules_cells = walk.module->selected_cells();
        std::sort(modules_cells.begin(), modules_cells.end(),
                  [](Cell *a, Cell *b) { return a->name < b->name; });
        for (auto *cell : modules_cells)
            if (cell->type.in(ID($mux), ID($pmux)) && !cell->get_bool_attribute(ID::keep))
                if (auto route = make_route(cell)) {
                    int id = GetSize(routes);
                    route_ids.emplace(cell, id);
                    for (int i = 0; i < GetSize(route->y); ++i)
                        routes_at.emplace(route->y[i], Projection{id, i});
                    prices.emplace(cell, route_cost(*route));
                    routes.push_back(std::move(*route));
                }
        for (auto *wire : walk.module->wires())
            if (wire->port_output || wire->get_bool_attribute(ID::keep))
                for (auto bit : walk.sigmap(wire))
                    port_sites[bit].emplace(IdString(), wire->name);
        for (const auto &[bit, truth] : controls.decoded()) {
            if (!truth)
                continue;
            auto [it, added] = existing.emplace(*truth, bit);
            if (!added && bit < it->second)
                it->second = bit;
            Cell *cell = source(bit);
            if (cell && !cell->get_bool_attribute(ID::keep))
                prices.emplace(cell, control_cost(cell));
        }
    }

    Cell *source(SigBit bit) const
    {
        auto it = walk.signal_drivers.find(bit);
        if (it == walk.signal_drivers.end() || it->second.size() != 1)
            return nullptr;
        return it->second.begin()->cell;
    }

    Sites readers(const SigSpec &word, const pool<Cell *> &removed) const
    {
        Sites all;
        for (auto bit : word) {
            auto ports = port_sites.find(bit);
            if (ports != port_sites.end())
                all.insert(ports->second.begin(), ports->second.end());
            auto uses = walk.signal_consumers.find(bit);
            if (uses != walk.signal_consumers.end())
                for (const auto &use : uses->second)
                    if (!removed.count(use.cell))
                        all.emplace(use.cell->name, use.port);
        }
        return all;
    }

    bool is_root(const Route &route) const
    {
        auto sites = readers(route.y, {});
        if (sites.size() >= 2)
            return true;
        for (auto bit : route.y) {
            if (port_sites.count(bit))
                return true;
            auto uses = walk.signal_consumers.find(bit);
            if (uses != walk.signal_consumers.end())
                for (const auto &use : uses->second)
                    if (!route_ids.count(use.cell) || use.port == ID::S)
                        return true;
        }
        return false;
    }

    // A projected route carries constant padding, truncation and sign repeats
    // without merging different physical MUX drivers into one symbolic word.
    std::optional<int> route_of(const SigSpec &word) const
    {
        std::optional<int> id;
        for (auto bit : word) {
            if (!bit.wire)
                continue;
            auto it = routes_at.find(bit);
            if (it == routes_at.end() || (id && *id != it->second.route))
                return std::nullopt;
            id = it->second.route;
        }
        return id;
    }

    SigSpec arm_of(const SigSpec &word, const Route &route, int choice) const
    {
        const auto &arm = route.arms[choice];
        std::vector<SigBit> output;
        output.reserve(word.size());
        for (auto bit : word)
            output.push_back(bit.wire ? arm[routes_at.at(bit).offset] : bit);
        return SigSpec(std::move(output));
    }

    std::optional<Window> window(int root, const Support &preferred) const
    {
        Window out{root, routes[root].support, {root}, {}};
        dict<SigSpec, int> expanded;
        std::vector<std::pair<SigSpec, int>> pending{{routes[root].y, root}};
        if (!preferred.empty()) {
            auto bound = unite(preferred, out.support);
            if (GetSize(bound) > cut_width)
                return std::nullopt;
            out.support = std::move(bound);
        }
        for (size_t i = 0; i < pending.size(); ++i) {
            auto [word, id] = pending[i];
            if (expanded.count(word))
                continue;
            const auto &route = routes[id];
            auto input = unite(out.support, route.support);
            if (GetSize(input) > cut_width)
                continue;
            out.support = std::move(input);
            expanded.emplace(word, id);
            out.included.insert(id);
            pool<int> arms(route.choose.begin(), route.choose.end());
            for (int arm : arms) {
                auto data = arm_of(word, route, arm);
                if (auto child = route_of(data))
                    pending.emplace_back(std::move(data), *child);
            }
        }

        dict<int, std::vector<int>> position;
        for (int id : out.included)
            position.emplace(id, positions(routes[id].support, out.support));
        for (int r = 0; r < (1 << GetSize(out.support)); ++r) {
            SigSpec leaf = routes[root].y;
            while (expanded.count(leaf)) {
                int id = expanded.at(leaf);
                const auto &route = routes[id];
                leaf = arm_of(leaf, route, route.choose[project(r, position.at(id))]);
            }
            for (auto bit : leaf)
                if (!bit.wire && bit.data != State::S0 && bit.data != State::S1)
                    return std::nullopt;
            out.table.push_back(std::move(leaf));
        }

        Support used;
        std::vector<int> active;
        for (int i = 0; i < GetSize(out.support); ++i) {
            for (int row = 0; row < GetSize(out.table); ++row)
                if (!(row & (1 << i)) && out.table[row] != out.table[row | (1 << i)]) {
                    used.push_back(out.support[i]);
                    active.push_back(i);
                    break;
                }
        }
        if (used != out.support) {
            std::vector<SigSpec> table(1 << GetSize(used));
            for (int row = 0; row < GetSize(table); ++row) {
                int in = 0;
                for (int i = 0; i < GetSize(active); ++i)
                    in |= ((row >> i) & 1) << active[i];
                table[row] = std::move(out.table[in]);
            }
            out.support = std::move(used);
            out.table = std::move(table);
        }
        return out;
    }

    bool acyclic() const
    {
        auto combinational = [](Cell *cell) {
            return !StaticCellTypes::categories.is_ff(cell->type) &&
                   !StaticCellTypes::categories.is_anyinit(cell->type);
        };
        TopoSort<IdString> graph;
        for (const auto &[bit, drivers] : walk.signal_drivers) {
            auto uses = walk.signal_consumers.find(bit);
            if (uses == walk.signal_consumers.end())
                continue;
            for (const auto &driver : drivers)
                if (combinational(driver.cell))
                    for (const auto &use : uses->second)
                        if (combinational(use.cell))
                            graph.edge(driver.cell->name, use.cell->name);
        }
        return graph.sort();
    }

private:
    std::optional<Route> make_route(Cell *cell)
    {
        SigSpec y = walk.sigmap(cell->getPort(ID::Y));
        if (GetSize(y) < 2)
            return std::nullopt;
        pool<SigBit> seen;
        for (auto bit : y)
            if (!bit.wire || !seen.insert(bit).second || source(bit) != cell || walk.signal_inputs.count(bit))
                return std::nullopt;

        SigSpec select = walk.sigmap(cell->getPort(ID::S));
        Route route{cell, y, select, {walk.sigmap(cell->getPort(ID::A))}, {}, {}};
        std::vector<Truth> predicates;
        for (auto bit : select) {
            auto truth = controls.truth(bit);
            if (!truth)
                return std::nullopt;
            route.support = unite(route.support, truth->support);
            if (GetSize(route.support) > cut_width)
                return std::nullopt;
            predicates.push_back(std::move(*truth));
        }
        SigSpec b = walk.sigmap(cell->getPort(ID::B));
        for (int i = 0; i < GetSize(select); ++i)
            route.arms.push_back(b.extract(i * GetSize(y), GetSize(y)));

        route.choose.resize(1 << GetSize(route.support), 0);
        Mask seen_high = 0;
        for (int i = 0; i < GetSize(predicates); ++i) {
            Mask high = lift(predicates[i], route.support);
            // A parallel MUX with simultaneously active arms can yield X.
            if (high & seen_high)
                return std::nullopt;
            seen_high |= high;
            for (int r = 0; r < GetSize(route.choose); ++r)
                if ((high >> r) & 1)
                    route.choose[r] = i + 1;
        }
        return route;
    }

    Area route_cost(const Route &route) const
    {
        Area width = GetSize(route.y);
        if (route.cell->type == ID($mux))
            return width * area::mux2;
        int n = GetSize(route.select);
        Area terms = n * area::and2 + (n - 1) * area::or2;
        if (std::find(route.choose.begin(), route.choose.end(), 0) != route.choose.end())
            terms += area::mux2;
        return width * terms;
    }

    Area control_cost(Cell *cell) const
    {
        auto t = cell->type;
        int a = GetSize(cell->getPort(ID::A));
        if (t.in(ID($not), ID($logic_not)))
            return area::inv + (a - 1) * area::or2;
        if (t.in(ID($and), ID($logic_and), ID($reduce_and)))
            return std::max(1, a - 1) * area::and2;
        if (t.in(ID($or), ID($logic_or), ID($reduce_bool), ID($reduce_or)))
            return std::max(1, a - 1) * area::or2;
        if (t.in(ID($xor), ID($xnor), ID($reduce_xor), ID($reduce_xnor)))
            return std::max(1, a - 1) * area::xor2;
        if (t.in(ID($eq), ID($eqx), ID($ne), ID($nex)))
            return area::inv + std::max(0, a - 1) * area::and2;
        return area::mux2;
    }
};


enum class Gate { Wire, Not, And, Or, Xor, Mux };

struct Scalar {
    Gate gate;
    int a = 0, b = 0, s = 0;
    SigBit signal;
};

struct Word {
    SigSpec signal;
    int a, b, s, width;
};

struct Reach {
    pool<int> control, data;
};

struct Circuit {
    Module *module;
    const std::map<Truth, SigBit> &existing;
    std::vector<Scalar> control{
        {Gate::Wire, 0, 0, 0, State::S0},
        {Gate::Wire, 0, 0, 0, State::S1},
    };
    std::vector<Word> data;
    dict<SigBit, int> inputs{{State::S0, 0}, {State::S1, 1}};
    dict<std::tuple<Gate, int, int, int>, int> gates;
    std::map<Truth, int> predicates;
    dict<SigSpec, int> words;
    dict<std::tuple<int, int, int>, int> muxes;

    Circuit(const Net &net) : module(net.walk.module), existing(net.existing) {}

    int input(SigBit bit)
    {
        auto [it, inserted] = inputs.emplace(bit, GetSize(control));
        if (inserted)
            control.push_back({Gate::Wire, 0, 0, 0, bit});
        return it->second;
    }

    int gate(Gate type, int a, int b = 0, int s = 0)
    {
        if ((type == Gate::And || type == Gate::Or || type == Gate::Xor) && a > b)
            std::swap(a, b);
        auto [it, inserted] = gates.emplace(std::make_tuple(type, a, b, s), GetSize(control));
        if (inserted)
            control.push_back({type, a, b, s, {}});
        return it->second;
    }

    int invert(int x)
    {
        if (x <= 1)
            return 1 - x;
        if (control[x].gate == Gate::Not)
            return control[x].a;
        return gate(Gate::Not, x);
    }

    int scalar_mux(int s, int a, int b)
    {
        if (a == b)
            return a;
        if (a == 0 && b == 1)
            return s;
        if (a == 1 && b == 0)
            return invert(s);
        if (a == 0)
            return gate(Gate::And, s, b);
        if (b == 0)
            return gate(Gate::And, invert(s), a);
        if (a == 1)
            return gate(Gate::Or, invert(s), b);
        if (b == 1)
            return gate(Gate::Or, s, a);
        if ((control[a].gate == Gate::Not && control[a].a == b) ||
            (control[b].gate == Gate::Not && control[b].a == a))
            return gate(Gate::Xor, s, a);
        return gate(Gate::Mux, a, b, s);
    }

    int decode(const Truth &t)
    {
        if (t.support.empty())
            return t.bits != 0;
        if (auto old = existing.find(t); old != existing.end())
            return input(old->second);
        if (auto old = predicates.find(t); old != predicates.end())
            return old->second;

        Support sub = t.support;
        int bit = GetSize(sub) - 1;
        int stride = 1 << bit;
        auto select = input(sub.back());
        sub.pop_back();
        Mask zero = t.bits & ~variable[bit];
        Mask one = (t.bits & variable[bit]) >> stride;
        int a = decode(reduced(sub, zero | (zero << stride)));
        int b = decode(reduced(sub, one | (one << stride)));
        int result = scalar_mux(select, a, b);
        predicates.emplace(t, result);
        return result;
    }

    int word(const SigSpec &signal)
    {
        auto [it, inserted] = words.emplace(signal, GetSize(data));
        if (inserted)
            data.push_back({signal, -1, -1, -1, GetSize(signal)});
        return it->second;
    }

    int mux(int s, int a, int b)
    {
        if (a == b)
            return a;
        if (s <= 1)
            return s == 0 ? a : b;
        if (control[s].gate == Gate::Not) {
            s = control[s].a;
            std::swap(a, b);
        }
        auto [it, inserted] = muxes.emplace(std::make_tuple(s, a, b), GetSize(data));
        if (inserted)
            data.push_back({{}, a, b, s, data[a].width});
        return it->second;
    }

    void trace_control(int id, Reach &reach) const
    {
        if (!reach.control.insert(id).second)
            return;
        const auto &node = control[id];
        if (node.gate == Gate::Wire)
            return;
        trace_control(node.a, reach);
        if (node.gate != Gate::Not)
            trace_control(node.b, reach);
        if (node.gate == Gate::Mux)
            trace_control(node.s, reach);
    }

    void trace_data(int id, Reach &reach) const
    {
        if (!reach.data.insert(id).second)
            return;
        const auto &node = data[id];
        if (node.s < 0)
            return;
        trace_data(node.a, reach);
        trace_data(node.b, reach);
        trace_control(node.s, reach);
    }

    SigBit emit_control(int id)
    {
        auto &node = control[id];
        if (node.gate == Gate::Wire || node.signal.wire)
            return node.signal;
        SigBit y = module->addWire(NEW_ID);
        auto a = emit_control(node.a);
        switch (node.gate) {
        case Gate::Not: module->addNot(NEW_ID, a, y); break;
        case Gate::And: module->addAnd(NEW_ID, a, emit_control(node.b), y); break;
        case Gate::Or: module->addOr(NEW_ID, a, emit_control(node.b), y); break;
        case Gate::Xor: module->addXor(NEW_ID, a, emit_control(node.b), y); break;
        case Gate::Mux: module->addMux(NEW_ID, a, emit_control(node.b), emit_control(node.s), y); break;
        case Gate::Wire: log_abort();
        }
        return node.signal = y;
    }

    SigSpec emit_word(int id)
    {
        auto &node = data[id];
        if (!node.signal.empty())
            return node.signal;
        SigSpec a = emit_word(node.a);
        SigSpec b = emit_word(node.b);
        SigBit s = emit_control(node.s);
        node.signal = module->addWire(NEW_ID, node.width);
        module->addMux(NEW_ID, a, b, s, node.signal);
        return node.signal;
    }
};

struct Row {
    int root;
    Support free;
    std::vector<std::vector<SigSpec>> value;
};

struct Partition {
    const Support &bound;
    std::vector<Row> rows;
    std::vector<int> cls;
    int classes;
    bool nonhomologous = false;

    Partition(const Support &bound, const std::vector<const Window *> &windows) : bound(bound)
    {
        int count = 1 << GetSize(bound);
        for (const Window *w : windows) {
            Row row{w->root, {}, {}};
            std::set_difference(w->support.begin(), w->support.end(), bound.begin(), bound.end(),
                                std::back_inserter(row.free));
            auto bpos = positions(bound, w->support);
            auto fpos = positions(row.free, w->support);
            row.value.resize(count, std::vector<SigSpec>(1 << GetSize(row.free)));
            for (int i = 0; i < GetSize(w->table); ++i)
                row.value[project(i, bpos)][project(i, fpos)] = w->table[i];
            rows.push_back(std::move(row));
        }
        std::map<std::vector<std::vector<SigSpec>>, int> distinct;
        for (int i = 0; i < count; ++i) {
            std::vector<std::vector<SigSpec>> tuple;
            for (const auto &row : rows)
                tuple.push_back(row.value[i]);
            auto [it, inserted] = distinct.emplace(std::move(tuple), GetSize(distinct));
            cls.push_back(it->second);
        }
        classes = GetSize(distinct);
        auto sources = [](const Row &row) {
            pool<SigSpec> found;
            for (const auto &entry : row.value)
                for (const auto &word : entry)
                    found.insert(word);
            return found;
        };
        auto first = sources(rows.front());
        for (size_t i = 1; i < rows.size(); ++i)
            if (sources(rows[i]) != first)
                nonhomologous = true;
    }

    // Normalize class zero to code zero. Exhaustively assign up to four
    // classes, then search Gray and binary embeddings under the bound orders.
    std::set<std::vector<int>> assignments(int width) const
    {
        std::set<std::vector<int>> result;
        if (classes <= 4) {
            std::vector<int> labels((1 << width) - 1);
            std::iota(labels.begin(), labels.end(), 1);
            do {
                std::vector<int> code{0};
                code.insert(code.end(), labels.begin(), labels.begin() + classes - 1);
                result.insert(std::move(code));
            } while (std::next_permutation(labels.begin(), labels.end()));
            return result;
        }

        std::vector<int> order(bound.size());
        std::iota(order.begin(), order.end(), 0);
        do {
            std::vector<int> code(classes, -1);
            int index = 0;
            for (int b = 0; b < GetSize(cls); ++b) {
                int c = cls[project(b, order)];
                if (code[c] < 0)
                    code[c] = index++;
            }
            result.insert(code);
            for (int &value : code)
                value ^= value >> 1;
            result.insert(std::move(code));
        } while (std::next_permutation(order.begin(), order.end()));
        return result;
    }
};

// Unused codewords are the only don't-cares. A common cofactor can absorb
// both sides exactly when no two specified leaves differ.
int compose(Circuit &circuit, const std::vector<int> &table, const std::vector<int> &selectors, int depth)
{
    auto first = std::find_if(table.begin(), table.end(), [](int id) { return id >= 0; });
    if (std::all_of(first, table.end(), [&](int id) { return id < 0 || id == *first; }))
        return *first;

    std::vector<int> low, high, common;
    bool compatible = true;
    for (int i = 0; i < GetSize(table); i += 2) {
        int a = table[i], b = table[i + 1];
        low.push_back(a);
        high.push_back(b);
        common.push_back(a >= 0 ? a : b);
        if (a >= 0 && b >= 0 && a != b)
            compatible = false;
    }
    if (compatible)
        return compose(circuit, common, selectors, depth + 1);

    int a = compose(circuit, low, selectors, depth + 1);
    int b = compose(circuit, high, selectors, depth + 1);
    return circuit.mux(selectors[depth], a, b);
}

int residual(Circuit &circuit, const Partition &p, const Row &row, const std::vector<int> &assignment,
             const std::vector<int> &encoded, int order_kind)
{
    int k = GetSize(encoded), free = GetSize(row.free);
    std::vector<int> table(1 << (k + free), -1);
    for (int b = 0; b < GetSize(p.cls); ++b)
        for (int f = 0; f < (1 << free); ++f)
            table[(f << k) | assignment[p.cls[b]]] = circuit.word(row.value[b][f]);

    std::vector<int> order(k + free);
    std::iota(order.begin(), order.end(), 0);
    if (order_kind & 1)
        std::rotate(order.begin(), order.begin() + k, order.end());
    if (order_kind & 2)
        std::reverse(order.begin(), order.end());

    std::vector<int> selectors = encoded;
    for (SigBit bit : row.free)
        selectors.push_back(circuit.input(bit));
    std::vector<int> ordered_selectors;
    for (int i : order)
        ordered_selectors.push_back(selectors[i]);
    std::vector<int> permuted(table.size());
    for (int i = 0; i < GetSize(table); ++i) {
        int original = 0;
        for (int j = 0; j < GetSize(order); ++j)
            original |= ((i >> j) & 1) << order[j];
        permuted[i] = table[original];
    }
    return compose(circuit, permuted, ordered_selectors, 0);
}


struct Edit {
    Circuit circuit;
    std::vector<std::pair<int, int>> outputs;
    pool<Cell *> removed;
    Area gain = 0;
    int ports = 0, code_bits = 0, shared_codes = 0, shared_word_bits = 0;
    int new_control = 0, new_data = 0;
    int bound = 0, classes = 0;
    bool nonhomologous = false;

    explicit Edit(const Net &net) : circuit(net) {}
};

Area gate_cost(Gate type)
{
    switch (type) {
    case Gate::Not: return area::inv;
    case Gate::And: return area::and2;
    case Gate::Or: return area::or2;
    case Gate::Xor: return area::xor2;
    case Gate::Mux: return area::mux2;
    case Gate::Wire: return 0;
    }
    log_abort();
}

bool price(const Net &net, Edit &edit, const std::vector<std::pair<int, bool>> &encoding)
{
    Reach all;
    dict<int, int> control_readers, word_readers;
    dict<SigBit, int> delta;
    int encoded_roots = 0;
    for (const auto &[root, value] : edit.outputs) {
        Reach r;
        edit.circuit.trace_data(value, r);
        bool encoded = false;
        for (const auto &[id, computed] : encoding)
            if (r.control.count(id)) {
                ++control_readers[id];
                encoded |= computed;
            }
        encoded_roots += encoded;
        for (int id : r.data) {
            all.data.insert(id);
            ++word_readers[id];
        }
        for (int id : r.control)
            all.control.insert(id);
    }
    for (const auto &[id, computed] : encoding) {
        int uses = control_readers.at(id, 0);
        edit.code_bits += uses > 0;
        edit.shared_codes += computed && uses > 1;
    }
    for (int id : all.data) {
        const auto &node = edit.circuit.data[id];
        if (node.s < 0)
            continue;
        edit.shared_word_bits += word_readers.at(id) > 1 ? node.width : 0;
    }
    if (encoded_roots < 2 || (edit.shared_word_bits == 0 &&
                             (edit.code_bits < 2 || edit.shared_codes == 0)))
        return false;

    Area added = 0;
    auto use = [&](SigBit bit) {
        if (bit.wire)
            ++delta[bit];
    };
    for (int id : all.control) {
        const auto &node = edit.circuit.control[id];
        if (node.gate == Gate::Wire)
            use(node.signal);
        else {
            added += gate_cost(node.gate);
            ++edit.new_control;
        }
    }
    for (int id : all.data) {
        const auto &node = edit.circuit.data[id];
        if (node.s < 0) {
            for (auto bit : node.signal)
                use(bit);
        } else {
            added += Area(node.width) * area::mux2;
            ++edit.new_data;
        }
    }

    Area removed_area = 0;
    std::vector<Cell *> pending;
    auto remove = [&](Cell *cell) {
        edit.removed.insert(cell);
        removed_area += net.prices.at(cell);
        for (const auto &[port, signal] : cell->connections())
            if (net.walk.ct.cell_input(cell->type, port))
                for (auto bit : net.walk.sigmap(signal))
                    if (bit.wire) {
                        --delta[bit];
                        auto *driver = net.source(bit);
                        if (net.prices.count(driver) && !edit.removed.count(driver))
                            pending.push_back(driver);
                    }
    };
    // All replaced root Y wires survive. Other cells disappear only after
    // their last reader is removed, including readers on opaque boundaries.
    for (const auto &[root, value] : edit.outputs)
        remove(net.routes[root].cell);
    for (size_t i = 0; i < pending.size(); ++i) {
        Cell *cell = pending[i];
        if (edit.removed.count(cell))
            continue;
        bool live = false;
        for (auto bit : net.walk.cell_outputs.at(cell)) {
            auto old = net.walk.signal_consumers.find(bit);
            int refs = old == net.walk.signal_consumers.end() ? 0 : GetSize(old->second);
            if (refs + delta.at(bit, 0) > 0 || net.port_sites.count(bit)) {
                live = true;
                break;
            }
        }
        if (!live)
            remove(cell);
    }

    Sites destinations;
    for (const auto &[root, value] : edit.outputs) {
        auto readers = net.readers(net.routes[root].y, edit.removed);
        if (readers.empty())
            return false;
        destinations.insert(readers.begin(), readers.end());
    }
    edit.ports = GetSize(destinations);
    if (edit.ports < 2)
        return false;
    edit.gain = removed_area - added;
    return true;
}

void search_block(const Net &net, const std::vector<const Window *> &windows, const Support &bound,
                  Stats &stats, std::unique_ptr<Edit> &best)
{
    Partition p(bound, windows);
    ++stats.blocks;
    if (p.classes < 2)
        return;
    int width = 0;
    while ((1 << width) < p.classes)
        ++width;
    ++stats.eligible;
    for (const auto &assignment : p.assignments(width)) {
        ++stats.assignments;
        std::vector<Truth> bits;
        for (int i = 0; i < width; ++i) {
            Mask mask = 0;
            for (int b = 0; b < 64; ++b)
                mask |= Mask((assignment[p.cls[b & (GetSize(p.cls) - 1)]] >> i) & 1) << b;
            bits.push_back(reduced(bound, mask));
        }
        if (std::all_of(bits.begin(), bits.end(), [](const Truth &t) { return t.support.size() < 2; }))
            continue;
        for (int order = 0; order < 4; ++order) {
            auto edit = std::make_unique<Edit>(net);
            std::vector<int> encoded;
            std::vector<std::pair<int, bool>> encoding;
            for (const auto &bit : bits) {
                int signal = edit->circuit.decode(bit);
                encoded.push_back(signal);
                if (edit->circuit.control[signal].gate == Gate::Not)
                    signal = edit->circuit.control[signal].a;
                encoding.emplace_back(signal, bit.support.size() > 1);
            }
            for (const auto &row : p.rows)
                edit->outputs.emplace_back(row.root, residual(edit->circuit, p, row, assignment, encoded, order));
            if (!price(net, *edit, encoding))
                continue;
            ++stats.proposals;
            if (edit->gain <= 0 || (best && edit->gain <= best->gain))
                continue;
            edit->bound = GetSize(bound);
            edit->classes = p.classes;
            edit->nonhomologous = p.nonhomologous;
            best = std::move(edit);
        }
    }
}

std::unique_ptr<Edit> search(const Net &net, Stats &stats, bool first)
{
    std::vector<Window> windows;
    for (int i = 0; i < GetSize(net.routes); ++i)
        if (net.is_root(net.routes[i]))
            if (auto window = net.window(i, {}); window && window->support.size() >= 2)
                windows.push_back(std::move(*window));
    if (first) {
        stats.routes += GetSize(net.routes);
        stats.roots += GetSize(windows);
    }

    std::map<Support, std::vector<const Window *>> blocks;
    for (const auto &w : windows)
        for (int mask = 1; mask < (1 << GetSize(w.support)); ++mask) {
            int cardinality = __builtin_popcount(unsigned(mask));
            if (cardinality < 2 || cardinality > bound_width)
                continue;
            Support bound;
            for (int i = 0; i < GetSize(w.support); ++i)
                if (mask & (1 << i))
                    bound.push_back(w.support[i]);
            blocks[std::move(bound)].push_back(&w);
        }

    std::unique_ptr<Edit> best;
    for (const auto &[bound, group] : blocks) {
        if (group.size() < 2)
            continue;
        if (group.size() > 2)
            search_block(net, group, bound, stats, best);
        for (int i = 0; i < GetSize(group); ++i)
            for (int j = i + 1; j < GetSize(group); ++j)
                search_block(net, {group[i], group[j]}, bound, stats, best);
    }
    return best;
}

void run(Module *module, Design *design, Stats &stats)
{
    for (bool first = true; ; first = false) {
        ModWalker walk(design, module);
        Net net(walk);
        if (net.routes.empty() || (first && !net.acyclic()))
            return;
        auto edit = search(net, stats, first);
        if (!edit)
            return;

        std::vector<std::pair<SigSpec, SigSpec>> connections;
        for (const auto &[root, value] : edit->outputs)
            connections.emplace_back(net.routes[root].cell->getPort(ID::Y), edit->circuit.emit_word(value));
        for (auto *cell : edit->removed)
            module->remove(cell);
        for (const auto &[target, signal] : connections)
            module->connect(target, signal);
        ++stats.commits;
        stats.changed_roots += GetSize(edit->outputs);
        stats.destination_ports += edit->ports;
        stats.nonhomologous += edit->nonhomologous;
        stats.max_bound = std::max(stats.max_bound, edit->bound);
        stats.max_classes = std::max(stats.max_classes, edit->classes);
        stats.code_bits += edit->code_bits;
        stats.shared_code_bits += edit->shared_codes;
        stats.shared_word_bits += edit->shared_word_bits;
        stats.old_cells += GetSize(edit->removed);
        stats.new_control_gates += edit->new_control;
        stats.new_word_muxes += edit->new_data;
        stats.gain += edit->gain;

        log("BLOCK_ENCODE commit module=%s roots=%zu ports=%d bound=%d classes=%d code_bits=%d "
            "shared_code_bits=%d shared_word_bits=%d nonhomologous=%d quoted_gain=%.6f\n",
            log_id(module), edit->outputs.size(), edit->ports, edit->bound, edit->classes,
            edit->code_bits, edit->shared_codes, edit->shared_word_bits, edit->nonhomologous,
            double(edit->gain) / area::scale);
    }
}

struct BlockEncodePass : Pass {
    BlockEncodePass() : Pass("block_encode", "factor word MUX readers through a joint control code") {}

    void help() override
    {
        log("    block_encode [selection]\n");
        log("\n");
        log("Factor word MUX readers through a joint encoding of their bound cofactors.\n");
        log("Selectors must be fully defined functions of primary sel_N bits.\n");
        log("Search bound sets of two or three controls in six-control windows.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        auto start = std::chrono::steady_clock::now();
        auto modules = design->selected_unboxed_whole_modules();
        std::sort(modules.begin(), modules.end(), [](Module *a, Module *b) { return a->name < b->name; });
        Stats stats;
        for (auto *module : modules)
            if (module->processes.empty())
                run(module, design, stats);
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
        log("BLOCK_ENCODE routes=%d roots=%d blocks=%d eligible=%d assignments=%d proposals=%d commits=%d "
            "changed_roots=%d destination_ports=%d nonhomologous=%d max_bound=%d max_classes=%d "
            "code_bits=%d shared_code_bits=%d shared_word_bits=%d old_cells=%d "
            "new_control_gates=%d new_word_muxes=%d quoted_gain=%.6f runtime_s=%.9f peak_kib=%ld\n",
            stats.routes, stats.roots, stats.blocks, stats.eligible, stats.assignments, stats.proposals,
            stats.commits, stats.changed_roots, stats.destination_ports, stats.nonhomologous, stats.max_bound,
            stats.max_classes, stats.code_bits, stats.shared_code_bits, stats.shared_word_bits,
            stats.old_cells, stats.new_control_gates, stats.new_word_muxes, double(stats.gain) / area::scale,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), usage.ru_maxrss);
    }
} BlockEncodePass;

PRIVATE_NAMESPACE_END

