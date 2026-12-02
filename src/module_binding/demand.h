#pragma once

#include "../matrix_decomp/guards.h"
#include <deque>

YOSYS_NAMESPACE_BEGIN

namespace module_binding {

struct Resource {
    Cell *cell;
    SigSpec a, b, y;
    int guard = 0;
    pool<int> dependencies;
    pool<SigBit> outputs;
};

class Demand {
public:
    std::vector<Resource> resources;

    Demand(Module *module, const pool<Cell *> &selected)
        : walker(module->design, module), guards(walker)
    {
        std::vector<Cell *> cells(selected.begin(), selected.end());
        std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        for (Cell *cell : cells) {
            if (!cell->type.in(ID($add), ID($sub), ID($mul)) || cell->get_bool_attribute(ID::keep))
                continue;
            SigSpec y = walker.sigmap(cell->getPort(ID::Y));
            if (std::any_of(y.begin(), y.end(), [&](SigBit bit) {
                    return !bit.wire || walker.signal_inputs.count(bit) ||
                           walker.signal_drivers.at(bit).size() != 1;
                }))
                continue;
            resource_index[cell] = GetSize(resources);
            resources.push_back({cell, walker.sigmap(cell->getPort(ID::A)),
                walker.sigmap(cell->getPort(ID::B)), std::move(y), 0, {}, {}});
        }
        if (resources.empty())
            return;

        for (const auto &[bit, drivers] : walker.signal_drivers)
            demands.emplace(bit, Observation{});
        for (SigBit bit : walker.signal_outputs)
            observe(bit, 1, {bit});
        for (Wire *wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : walker.sigmap(wire))
                    observe(bit, 1, {});
        for (const auto &[cell, inputs] : walker.cell_inputs)
            if (!walker.ct.cell_evaluable(cell->type) || cell->get_bool_attribute(ID::keep))
                for (SigBit bit : inputs)
                    observe(bit, 1, {});

        // OR at each fanout and AND on conditional input edges. Starting at
        // observation roots gives the least fixed point if the input has cycles.
        while (!pending.empty() || !pending_cells.empty()) {
            while (!pending.empty()) {
                SigBit bit = pending.front();
                pending.pop_front();
                Observation &demand = demands.at(bit);
                demand.queued = false;
                for (const auto &driver : walker.signal_drivers.at(bit))
                    transfer(driver, demand);
            }
            for (Cell *cell : pending_cells) {
                const Observation &demand = cell_demands.at(cell);
                for (SigBit bit : walker.cell_inputs.at(cell))
                    observe(bit, demand.guard, demand.outputs);
            }
            pending_cells.clear();
        }

        for (auto &resource : resources) {
            for (SigBit bit : resource.y) {
                const auto &demand = demands.at(bit);
                resource.guard = bdd().either(resource.guard, demand.guard);
                resource.outputs.insert(demand.outputs.begin(), demand.outputs.end());
            }
            resource.dependencies = predecessors(resource.cell);
        }
    }

    matrix::Bdd &bdd() { return guards.bdd; }
    const ModWalker &graph() const { return walker; }

private:
    struct Observation {
        int guard = 0;
        bool queued = false;
        pool<SigBit> outputs;
    };

    ModWalker walker;
    matrix::Guards guards;
    dict<Cell *, int> resource_index;
    dict<SigBit, Observation> demands;
    dict<Cell *, Observation> cell_demands;
    dict<SigBit, bool> stable;
    dict<Cell *, std::vector<int>> select_guards;
    std::deque<SigBit> pending;
    pool<Cell *> pending_cells;

    bool merge(Observation &demand, int guard, const pool<SigBit> &outputs)
    {
        if (guard == 0)
            return false;
        int combined = bdd().either(demand.guard, guard);
        bool changed = combined != demand.guard;
        demand.guard = combined;
        if (&demand.outputs != &outputs) {
            int original = GetSize(demand.outputs);
            demand.outputs.insert(outputs.begin(), outputs.end());
            changed |= original != GetSize(demand.outputs);
        }
        return changed;
    }

    void observe(SigBit bit, int guard, const pool<SigBit> &outputs)
    {
        auto found = demands.find(bit);
        if (found == demands.end())
            return;
        Observation &demand = found->second;
        if (merge(demand, guard, outputs) && !demand.queued) {
            demand.queued = true;
            pending.push_back(bit);
        }
    }

    const std::vector<int> &branches(Cell *cell, const SigSpec &select)
    {
        auto cached = select_guards.find(cell);
        if (cached != select_guards.end())
            return cached->second;

        std::vector<int> prefix(GetSize(select) + 1, 1);
        std::vector<int> branch(GetSize(select) + 1);
        for (int i = 0; i < GetSize(select); ++i)
            prefix[i + 1] = bdd().both(prefix[i], stable_predicate(select[i]).first);
        branch[0] = prefix.back();

        // A parallel MUX gives X when more than one select is asserted.
        // Include both choices for undefined selects and for any select
        // that can depend on a replaced resource.
        int suffix = 1;
        for (int i = GetSize(select) - 1; i >= 0; --i) {
            auto [low, high] = stable_predicate(select[i]);
            branch[i + 1] = bdd().both(high, bdd().both(prefix[i], suffix));
            suffix = bdd().both(low, suffix);
        }
        return select_guards.emplace(cell, std::move(branch)).first->second;
    }

    void transfer(const ModWalker::PortBit &driver, const Observation &demand)
    {
        Cell *cell = driver.cell;
        auto type = cell->type;
        int lane = driver.offset;
        auto bit = [&](IdString port, int i) {
            return walker.sigmap(cell->getPort(port)[i]);
        };
        auto input = [&](SigBit source, int condition = 1) {
            observe(source, bdd().both(demand.guard, condition), demand.outputs);
        };

        if (type.in(ID($mux), ID($pmux), ID($_MUX_), ID($bwmux))) {
            if (type == ID($bwmux)) {
                SigBit select = bit(ID::S, lane);
                auto [low, high] = stable_predicate(select);
                input(select);
                input(bit(ID::A, lane), low);
                input(bit(ID::B, lane), high);
                return;
            }

            auto select = walker.sigmap(cell->getPort(ID::S));
            const auto &branch = branches(cell, select);
            int width = GetSize(cell->getPort(ID::Y));
            input(bit(ID::A, lane), branch[0]);
            for (int i = 0; i < GetSize(select); ++i) {
                input(select[i]);
                input(bit(ID::B, i * width + lane), branch[i + 1]);
            }
            return;
        }

        if (type == ID($slice)) {
            int offset = lane + cell->getParam(ID::OFFSET).as_int();
            if (offset < GetSize(cell->getPort(ID::A)))
                input(bit(ID::A, offset));
            return;
        }
        if (type == ID($concat)) {
            int width = GetSize(cell->getPort(ID::A));
            input(lane < width ? bit(ID::A, lane) : bit(ID::B, lane - width));
            return;
        }

        if (type.in(ID($buf), ID($_BUF_), ID($_NOT_), ID($pos), ID($not),
                    ID($and), ID($or), ID($xor), ID($xnor))) {
            auto port_bit = [&](IdString port, bool sign) -> SigBit {
                int width = GetSize(cell->getPort(port));
                if (lane < width)
                    return bit(port, lane);
                return sign && width ? bit(port, width - 1) : SigBit(State::S0);
            };
            bool sign = cell->hasParam(ID::A_SIGNED) && cell->getParam(ID::A_SIGNED).as_bool();
            if (type.in(ID($buf), ID($_BUF_), ID($_NOT_), ID($pos), ID($not))) {
                input(port_bit(ID::A, sign));
                return;
            }
            sign &= cell->getParam(ID::B_SIGNED).as_bool();
            SigBit a = port_bit(ID::A, sign);
            SigBit b = port_bit(ID::B, sign);
            if (type.in(ID($and), ID($or))) {
                // A mask is valid across a simultaneous replacement
                // only when it is independent of every resource.
                auto [alow, ahigh] = stable_predicate(a);
                auto [blow, bhigh] = stable_predicate(b);
                input(a, type == ID($and) ? bhigh : blow);
                input(b, type == ID($and) ? ahigh : alow);
            } else {
                input(a);
                input(b);
            }
            return;
        }

        // Arithmetic can propagate X from operand bits above an observed
        // result lane. Accumulate observations over all outputs before
        // transferring them to each input of arithmetic and opaque cells.
        if (walker.cell_inputs.count(cell) &&
            merge(cell_demands[cell], demand.guard, demand.outputs))
            pending_cells.insert(cell);
    }

    bool stable_control(SigBit bit)
    {
        if (!bit.wire)
            return bit == State::S0 || bit == State::S1;
        auto [known, inserted] = stable.emplace(bit, false);
        if (!inserted)
            return known->second;
        auto drivers = walker.signal_drivers.find(bit);
        if (drivers == walker.signal_drivers.end())
            return stable[bit] = walker.signal_inputs.count(bit);
        if (walker.signal_inputs.count(bit) || drivers->second.size() != 1)
            return false;
        Cell *cell = drivers->second.begin()->cell;
        if (!walker.ct.cell_evaluable(cell->type) || resource_index.count(cell))
            return false;
        auto inputs = walker.cell_inputs.find(cell);
        return stable[bit] = inputs == walker.cell_inputs.end() ||
            std::all_of(inputs->second.begin(), inputs->second.end(),
                [&](SigBit input) { return stable_control(input); });
    }

    matrix::Guards::Mask stable_predicate(SigBit bit)
    {
        return stable_control(bit) ? guards.predicate(bit) : matrix::Guards::Mask{1, 1};
    }

    pool<int> predecessors(Cell *root) const
    {
        pool<int> result;
        pool<Cell *> visited;
        std::vector<Cell *> work{root};
        while (!work.empty()) {
            Cell *cell = work.back();
            work.pop_back();
            auto inputs = walker.cell_inputs.find(cell);
            if (inputs == walker.cell_inputs.end())
                continue;
            for (SigBit bit : inputs->second) {
                auto drivers = walker.signal_drivers.find(bit);
                if (drivers == walker.signal_drivers.end())
                    continue;
                for (const auto &driver : drivers->second) {
                    auto resource = resource_index.find(driver.cell);
                    if (resource != resource_index.end())
                        result.insert(resource->second);
                    if (visited.insert(driver.cell).second)
                        work.push_back(driver.cell);
                }
            }
        }
        return result;
    }
};

} // namespace module_binding

YOSYS_NAMESPACE_END

