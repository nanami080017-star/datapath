#include "network.h"
#include "kernel/macc.h"
#include <algorithm>
#include <functional>
#include <numeric>
#include <optional>

YOSYS_NAMESPACE_BEGIN
namespace multichannel {
namespace {

struct Mux {
    Cell *cell;
    SigSpec output, select;
    std::vector<SigSpec> data;
    std::vector<int> guards;
    bool observed = false;
};

struct Groups {
    std::vector<int> parent;
    explicit Groups(int size) : parent(size) { std::iota(parent.begin(), parent.end(), 0); }
    int root(int i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    }
    void join(int i, int j) { parent[root(i)] = root(j); }
};

bool sole_output(const ModWalker &walk, Cell *cell, const SigSpec &word)
{
    for (int i = 0; i < GetSize(word); ++i) {
        auto drivers = walk.signal_drivers.find(word[i]);
        if (!word[i].wire || walk.signal_inputs.count(word[i]) || drivers == walk.signal_drivers.end() ||
            drivers->second.size() != 1 || !drivers->second.count({cell, ID::Y, i}))
            return false;
    }
    return true;
}

std::optional<Producer> decode_producer(Cell *cell, const SigMap &map)
{
    if (cell->type.in(ID($macc), ID($macc_v2))) {
        if (cell->type == ID($macc_v2)) {
            int np = cell->getParam(ID::NPRODUCTS).as_int();
            int na = cell->getParam(ID::NADDENDS).as_int();
            if (!((np == 1 && na == 0) || (np == 0 && na == 2)))
                return {};
            // The upstream MACC decoder requires matching product signedness.
            if (np && cell->getParam(ID::A_SIGNED)[0] != cell->getParam(ID::B_SIGNED)[0])
                return {};
        }
        Macc macc(cell);
        if (macc.is_simple_product()) {
            const auto &t = macc.terms.front();
            if (!t.in_a.empty())
                return Producer{cell, map(t.in_a), map(t.in_b), 2, t.is_signed};
        }
        if (macc.terms.size() != 2) return {};
        auto a = &macc.terms[0], b = &macc.terms[1];
        if (!a->in_b.empty() || !b->in_b.empty() || a->in_a.empty() || b->in_a.empty() ||
            a->is_signed != b->is_signed)
            return {};
        if (a->do_subtract) std::swap(a, b);
        if (a->do_subtract) return {};
        return Producer{cell, map(a->in_a), map(b->in_a), int(b->do_subtract), a->is_signed};
    }

    int kind = cell->type == ID($mul) ? 2 : int(cell->type == ID($sub));
    if (cell->type == ID($alu)) {
        SigSpec bi = map(cell->getPort(ID::BI)), ci = map(cell->getPort(ID::CI));
        if (bi != ci || (bi != State::S0 && bi != State::S1))
            return {};
        kind = int(bi == State::S1);
    }
    bool sign = cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool();
    return Producer{cell, map(cell->getPort(ID::A)), map(cell->getPort(ID::B)), kind, sign};
}

bool whole_arm(const Mux &node, const ModWalker::PortBit &use, const SigSpec &word)
{
    if (!use.port.in(ID::A, ID::B))
        return false;
    int index = use.port == ID::A ? 0 : 1 + use.offset / GetSize(node.output);
    return node.data[index] == word;
}

} // namespace

std::vector<Request> Network::source_choices(const SigSpec &word) const
{
    SigSpec canonical = walk.sigmap(word);
    auto found = choices.find(canonical);
    return found == choices.end() ? std::vector<Request>{{canonical, 1}} : found->second;
}

Network::Network(Design *design, Module *module) : walk(design, module), guards(walk)
{
    if (!module->processes.empty())
        log_cmd_error("multi_channel requires proc before rewriting %s.\n", log_id(module));
    std::vector<Cell *> ordered = module->selected_cells();
    std::sort(ordered.begin(), ordered.end(), [](auto a, auto b) { return a->name < b->name; });
    std::vector<Mux> muxes;
    dict<SigSpec, int> drivers;
    dict<Cell *, int> mux_id;
    auto &bdd = guards.bdd;
    for (Cell *cell : ordered) {
        bool mux = cell->type.in(ID($mux), ID($pmux));
        if ((!mux && !cell->type.in(ID($add), ID($sub), ID($mul), ID($alu), ID($macc), ID($macc_v2))) ||
            !cell->hasPort(ID::Y))
            continue;
        auto out = walk.sigmap(cell->getPort(ID::Y));
        if (out.empty() || !sole_output(walk, cell, out))
            continue;
        if (!mux) {
            result_producers.emplace(out, cell);
            if (!cell->get_bool_attribute(ID::keep))
                if (auto op = decode_producer(cell, walk.sigmap))
                    arithmetic.emplace(out, *op);
            continue;
        }
        if (cell->get_bool_attribute(ID::keep))
            continue;
        auto select = walk.sigmap(cell->getPort(ID::S));
        Mux node{cell, out, select, {walk.sigmap(cell->getPort(ID::A))}, {0}};
        auto data = walk.sigmap(cell->getPort(ID::B));
        int claimed = 0;
        bool legal = true;
        for (int i = 0; i < GetSize(select); ++i) {
            auto [low, high] = guards.predicate(select[i]);
            if (bdd.overlaps(low, high) || bdd.overlaps(high, claimed)) {
                legal = false;
                break;
            }
            claimed = bdd.either(claimed, high);
            node.guards.push_back(high);
            node.data.push_back(data.extract(i * GetSize(out), GetSize(out)));
        }
        if (!legal)
            continue;
        node.guards[0] = bdd.negate(claimed);
        drivers[out] = mux_id[cell] = GetSize(muxes);
        muxes.push_back(std::move(node));
    }

    // First form pure, whole-word MUX components. A slice, arithmetic use or
    // use as a selector crosses the boundary, even if its user is another MUX.
    Groups trees(GetSize(muxes));
    for (int i = 0; i < GetSize(muxes); ++i)
        for (auto &arm : muxes[i].data)
            if (drivers.count(arm))
                trees.join(i, drivers.at(arm));
    std::map<int, std::vector<int>> base;
    for (int i = 0; i < GetSize(muxes); ++i)
        base[trees.root(i)].push_back(i);

    pool<SigBit> preserved = walk.signal_outputs;
    for (Wire *wire : module->wires())
        if (wire->get_bool_attribute(ID::keep))
            for (SigBit bit : walk.sigmap(SigSpec(wire)))
                preserved.insert(bit);
    for (auto &mux : muxes) {
        for (auto bit : mux.output) {
            mux.observed |= preserved.count(bit);
            auto uses = walk.signal_consumers.find(bit);
            if (uses == walk.signal_consumers.end())
                continue;
            for (const auto &u : uses->second) {
                int user = mux_id.at(u.cell, -1);
                if (user < 0 || !whole_arm(muxes[user], u, mux.output))
                    mux.observed = true;
            }
        }
    }

    // Track all data and control paths through the arithmetic boundary. A
    // simultaneous rewrite may add any input-to-root dependence inside one
    // region. Only join different base components at the same strict DAG level.
    std::map<int, std::set<int>> dependencies;
    for (const auto &[id, members] : base) {
        std::vector<SigBit> frontier;
        for (int i : members) {
            auto &mux = muxes[i];
            frontier.insert(frontier.end(), mux.select.begin(), mux.select.end());
            for (auto &word : mux.data)
                if (!drivers.count(word))
                    frontier.insert(frontier.end(), word.begin(), word.end());
        }
        pool<Cell *> visited;
        for (size_t j = 0; j < frontier.size(); ++j) {
            auto source = walk.signal_drivers.find(frontier[j]);
            if (source == walk.signal_drivers.end()) continue;
            for (const auto &d : source->second) {
                int origin = mux_id.at(d.cell, -1);
                if (origin >= 0) {
                    dependencies[id].insert(trees.root(origin));
                } else if (visited.insert(d.cell).second) {
                    auto inputs = walk.cell_inputs.find(d.cell);
                    if (inputs != walk.cell_inputs.end())
                        frontier.insert(frontier.end(), inputs->second.begin(), inputs->second.end());
                }
            }
        }
    }
    std::map<int, int> levels;
    std::set<int> on_stack;
    std::function<int(int)> level = [&](int id) {
        if (levels.count(id)) return levels.at(id);
        if (!on_stack.insert(id).second) return -1;
        int result = 0;
        for (int parent : dependencies[id]) {
            int upstream = level(parent);
            if (upstream < 0) { result = -1; break; }
            result = std::max(result, upstream + 1);
        }
        on_stack.erase(id);
        return levels[id] = result;
    };
    for (const auto &[id, members] : base)
        level(id);

    // Propagate exact selected-word functions in the same BDD domain as the
    // operator lanes. A single expansion serves every root and operand port.
    std::set<int> expanding;
    std::function<bool(int)> expand = [&](int i) {
        auto &mux = muxes[i];
        if (choices.count(mux.output)) return true;
        if (!expanding.insert(i).second) return false;
        std::map<SigSpec, int> by_word;
        for (int k = 0; k < GetSize(mux.data); ++k) {
            int guard = mux.guards[k];
            if (!guard) continue;
            auto &arm = mux.data[k];
            if (drivers.count(arm)) {
                if (!expand(drivers.at(arm))) { expanding.erase(i); return false; }
                for (auto &choice : choices.at(arm)) {
                    auto condition = bdd.both(guard, choice.guard);
                    if (condition)
                        by_word[choice.value] = bdd.either(by_word[choice.value], condition);
                }
            } else {
                by_word[arm] = bdd.either(by_word[arm], guard);
            }
        }
        std::vector<Request> result;
        for (const auto &[word, condition] : by_word)
            result.push_back({word, condition});
        choices.emplace(mux.output, std::move(result));
        expanding.erase(i);
        return true;
    };
    for (const auto &[id, members] : base)
        for (int i : members)
            if (levels[id] >= 0 && !expand(i))
                levels[id] = -1;

    // wreduce/sign extension and packed MACC ports can present a projection
    // of one selected word: preserve all non-MUX bits and project every arm
    // through exactly the bit positions wired to this operand.
    auto project_operand = [&](const SigSpec &operand) {
        if (choices.count(operand)) return;
        int owner = -1;
        std::vector<std::pair<int, int>> positions;
        for (int i = 0; i < GetSize(operand); ++i) {
            auto d = walk.signal_drivers.find(operand[i]);
            if (d == walk.signal_drivers.end() || d->second.size() != 1) continue;
            const auto &pin = *d->second.begin();
            int node = mux_id.at(pin.cell, -1);
            if (node < 0) continue;
            if (owner >= 0 && owner != node) return;
            owner = node;
            positions.emplace_back(i, pin.offset);
        }
        if (owner < 0 || !choices.count(muxes[owner].output)) return;
        std::map<SigSpec, int> guards_by_value;
        for (const auto &arm : choices.at(muxes[owner].output)) {
            SigSpec value = operand;
            for (auto [index, offset] : positions) value[index] = arm.value[offset];
            guards_by_value[value] = bdd.either(guards_by_value[value], arm.guard);
        }
        auto &projected = choices[operand];
        for (const auto &[value, guard] : guards_by_value)
            projected.push_back({value, guard});
    };
    for (const auto &[y, op] : arithmetic) {
        project_operand(op.a);
        project_operand(op.b);
    }

    // Joint allocation can connect disjoint selector trees through a common
    // selected word, an arithmetic operand word, or the support of a guard.
    // Word widths stay explicit; arithmetic cell parameters retain signedness.
    Groups joint(GetSize(muxes));
    using Key = std::tuple<int, int, bool, SigSpec>;
    std::map<Key, int> owner;
    for (const auto &[id, members] : base) {
        if (levels[id] < 0) continue;
        int width = GetSize(muxes[members.front()].output);
        auto link = [&](const SigSpec &word, bool control) {
            if (word.is_fully_const()) return;
            auto [it, added] = owner.emplace(Key{levels[id], width, control, word}, id);
            if (!added) joint.join(it->second, id);
        };
        pool<int> controls, visited;
        for (int i : members) {
            auto &mux = muxes[i];
            if (!mux.observed) continue;
            for (const auto &choice : choices.at(mux.output)) {
                link(choice.value, false);
                bdd.support(choice.guard, controls, visited);
                auto ar = arithmetic.find(choice.value);
                if (ar == arithmetic.end()) continue;
                for (const SigSpec &operand : {ar->second.a, ar->second.b}) {
                    link(operand, false);
                    for (const auto &source : source_choices(operand))
                        link(source.value, false);
                }
            }
        }
        for (int v : controls)
            link(bdd.signal(v), true);
    }

    std::map<int, int> region;
    for (const auto &[id, members] : base) {
        auto [it, added] = region.emplace(joint.root(id), GetSize(components));
        if (added) components.emplace_back();
        auto &c = components[it->second];
        c.safe &= levels[id] >= 0;
        for (int i : members) {
            auto &mux = muxes[i];
            c.muxes.push_back(mux.cell);
            if (levels[id] < 0) continue;
            if (mux.observed)
                c.roots.push_back({mux.output, choices.at(mux.output)});
            for (int j = 0; j < GetSize(mux.select); ++j)
                c.control_wires.emplace(mux.guards[j+1], mux.select[j]);
            for (int bit = 0; bit < GetSize(mux.output); ++bit) {
                pool<SigBit> options;
                for (int j = 0; j < GetSize(mux.data); ++j)
                    if (mux.guards[j]) options.insert(mux.data[j][bit]);
                c.original_mux_bits += GetSize(options) - 1;
            }
        }
    }
    // A consumer below a region may route the leaves of an operand MUX
    // directly, e.g. read f1/f2 from (M1=f1/f2) -> f3.A. It may also
    // rebuild a guard from underlying BDD atoms instead of using the old
    // decoder. These are possible extra users absent from the original
    // graph. Do not credit a proposal with deleting any such producer.
    // This reservation affects the quote only; opt_clean uses actual fanout.
    pool<SigBit> boundary_reads;
    pool<int> control_vars, visited_guards;
    for (const auto &c : components) {
        if (!c.safe || c.roots.empty()) continue;
        for (const auto &[guard, wire] : c.control_wires) {
            boundary_reads.insert(wire);
            bdd.support(guard, control_vars, visited_guards);
        }
        dict<SigSpec, int> demands;
        for (const Root &r : c.roots)
            for (const Request &q : r.requests) {
                bdd.support(q.guard, control_vars, visited_guards);
                auto op = arithmetic.find(q.value);
                if (op != arithmetic.end())
                    demands[q.value] = bdd.either(demands[q.value], q.guard);
            }
        for (const auto &[y, demand] : demands)
            for (const SigSpec &operand : {arithmetic.at(y).a, arithmetic.at(y).b})
                for (const Request &source : source_choices(operand)) {
                    int active = bdd.both(demand, source.guard);
                    if (!active) continue;
                    for (auto bit : source.value)
                        if (bit.wire) boundary_reads.insert(bit);
                    bdd.support(active, control_vars, visited_guards);
                }
    }
    for (int var : control_vars)
        boundary_reads.insert(bdd.signal(var));
    for (auto &c : components) {
        pool<Cell *> producers, members(c.muxes.begin(), c.muxes.end());
        for (const auto &root : c.roots)
            for (const auto &choice : root.requests)
                if (arithmetic.count(choice.value)) producers.insert(arithmetic.at(choice.value).cell);
        for (Cell *producer : producers) {
            auto y = walk.sigmap(producer->getPort(ID::Y));
            bool external = false;
            if (producer->type == ID($alu))
                for (auto port : {ID::X, ID::CO}) {
                    if (!producer->hasPort(port)) continue;
                    for (auto bit : walk.sigmap(producer->getPort(port)))
                        if (preserved.count(bit) || boundary_reads.count(bit) || walk.signal_consumers.count(bit))
                            external = true;
                }
            for (auto bit : y) {
                external |= preserved.count(bit) || boundary_reads.count(bit);
                auto uses = walk.signal_consumers.find(bit);
                if (uses == walk.signal_consumers.end()) continue;
                for (const auto &use : uses->second)
                    if (!members.count(use.cell) || !whole_arm(muxes[mux_id.at(use.cell)], use, y))
                        external = true;
            }
            if (external) c.retained_arithmetic.insert(producer);
        }
    }
}

} // namespace multichannel
YOSYS_NAMESPACE_END
