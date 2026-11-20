#include "resource_sharing.h"
#include <set>

USING_YOSYS_NAMESPACE
namespace xls_share {

bool eligible(Cell *cell, Visibility &proof)
{
    auto &walker = proof.walker;
    if (cell->get_bool_attribute(ID::keep) ||
        !cell->type.in(ID($add), ID($sub), ID($mul), ID($macc_v2), ID($alu)))
        return false;
    int width = GetSize(cell->getPort(ID::Y));
    for (const auto &[port, value] : cell->connections()) {
        if (!walker.ct.cell_input(cell->type, port))
            continue;
        auto bits = walker.sigmap(value);
        for (auto bit : bits)
            if (!bit.wire && bit != State::S0 && bit != State::S1)
                return false;
        // Raw arithmetic can propagate X from operand bits above the result width.
        if (cell->type != ID($macc_v2) && port.in(ID::A, ID::B))
            for (int i = width; i < GetSize(bits); ++i)
                if (!proof.defined_bit(bits[i]))
                    return false;
    }
    if (cell->type == ID($alu)) {
        auto ci = cell->getPort(ID::CI), bi = cell->getPort(ID::BI);
        if (!ci.is_fully_def() || ci != bi)
            return false;
        for (auto port : {ID::X, ID::CO})
            for (auto bit : walker.sigmap(cell->getPort(port)))
                if (walker.signal_outputs.count(bit) || walker.signal_consumers.count(bit))
                    return false;
    }
    return true;
}

// An operand or routing guard must not read an output replaced by its group.
static pool<Cell *> producer_dependencies(const ModWalker &walker, const Operators &ops, SigSpec inputs)
{
    pool<Cell *> dependencies, visited_cells;
    pool<SigBit> visited;
    auto pending = walker.sigmap(inputs).to_sigbit_vector();
    while (!pending.empty()) {
        auto bit = pending.back();
        pending.pop_back();
        if (!bit.wire || !visited.insert(bit).second)
            continue;
        auto drivers = walker.signal_drivers.find(bit);
        if (drivers == walker.signal_drivers.end())
            continue;
        for (auto driver : drivers->second) {
            auto cell = driver.cell;
            if (driver.port == ID::Y && ops.count(cell))
                dependencies.insert(cell);
            if (!visited_cells.insert(cell).second)
                continue;
            for (const auto &[port, value] : cell->connections())
                if (walker.ct.cell_input(cell->type, port))
                    for (auto input : walker.sigmap(value)) pending.push_back(input);
        }
    }
    return dependencies;
}

std::vector<Group> candidates(const Operators &eligible_ops, Visibility &proof, bool report)
{
    auto &walker = proof.walker;
    std::vector<Cell *> ops;
    for (const auto &entry : eligible_ops) ops.push_back(entry.first);
    std::sort(ops.begin(), ops.end(), [](Cell *a, Cell *b) {
        int aw = GetSize(a->getPort(ID::Y)), bw = GetSize(b->getPort(ID::Y));
        return aw != bw ? aw > bw : a->name < b->name;
    });

    std::vector<int> demands;
    std::vector<pool<Cell *>> dependencies;
    for (auto op : ops) {
        int demand = proof.of_cell(op);
        SigSpec support = proof.support(demand);
        for (const auto &[port, value] : op->connections())
            if (walker.ct.cell_input(op->type, port))
                support.append(value);
        demands.push_back(demand);
        dependencies.push_back(producer_dependencies(walker, eligible_ops, std::move(support)));
    }

    std::vector<std::vector<bool>> adjacent(ops.size(), std::vector<bool>(ops.size()));
    for (int i = 0; i < GetSize(ops); ++i)
        for (int j = i+1; j < GetSize(ops); ++j) {
            bool cycle = dependencies[i].count(ops[i]) || dependencies[i].count(ops[j]) ||
                         dependencies[j].count(ops[i]) || dependencies[j].count(ops[j]);
            const char *reason = cycle ? "dependency" :
                !proof.disjoint(demands[i], demands[j]) ? "simultaneous-use" : nullptr;
            adjacent[i][j] = adjacent[j][i] = reason == nullptr;
            if (report)
                log("XLS pair %s %s: %s\n", log_id(ops[i]), log_id(ops[j]), reason ? reason : "legal");
        }

    // First-fit batches follow XLS's n-ary folding construction.
    std::set<Group> unique;
    for (int i = 0; i < GetSize(ops); ++i) {
        std::vector<std::vector<int>> batches;
        for (int j = 0; j < GetSize(ops); ++j) {
            if (!adjacent[i][j])
                continue;
            Group pair{ops[i]->name, ops[j]->name};
            std::sort(pair.begin(), pair.end());
            unique.insert(std::move(pair));

            auto batch = std::find_if(batches.begin(), batches.end(), [&](const std::vector<int> &members) {
                return std::all_of(members.begin(), members.end(), [&](int k) { return adjacent[k][j]; });
            });
            if (batch == batches.end()) {
                batches.push_back({j});
                continue;
            }
            batch->push_back(j);
            Group group{ops[i]->name};
            for (int k : *batch)
                group.push_back(ops[k]->name);
            std::sort(group.begin(), group.end());
            unique.insert(std::move(group));
        }
    }
    return {unique.begin(), unique.end()};
}

static SigSpec materialize(Module *patch, Visibility &proof, const std::vector<int> &guards)
{
    dict<int, SigBit> emitted;
    std::function<SigBit(int)> emit = [&](int expr) -> SigBit {
        if (expr == ezSAT::CONST_TRUE) return State::S1;
        if (expr == ezSAT::CONST_FALSE) return State::S0;
        if (proof.controls.count(expr)) return proof.controls.at(expr);
        if (emitted.count(expr)) return emitted.at(expr);
        ezSAT::OpId type;
        SigSpec inputs;
        for (int arg : proof.sat.ez->lookup_expression(expr, type))
            inputs.append(emit(arg));
        auto y = patch->addWire(patch_id(patch), 1);
        if (type == ezSAT::OpNot)
            patch->addNot(patch_id(patch), inputs, y);
        else if (type == ezSAT::OpAnd)
            patch->addReduceAnd(patch_id(patch), inputs, y);
        else
            patch->addReduceOr(patch_id(patch), inputs, y);
        return emitted[expr] = SigBit(y);
    };
    SigSpec result;
    for (int i = 1; i < GetSize(guards); ++i)
        result.append(emit(guards[i]));
    return result;
}

std::unique_ptr<Rewrite> make_share(Module *module, const Operators &ops, Visibility &proof, const Group &group)
{
    auto rewrite = std::make_unique<Rewrite>("share");
    std::vector<Arithmetic> choices;
    for (auto name : group) {
        auto op = module->cell(name);
        rewrite->removed.push_back(op);
        choices.push_back(ops.at(op));
    }
    auto guards = materialize(&rewrite->patch, proof, proof.routing(rewrite->removed));
    auto shared = bind_arithmetic(&rewrite->patch, std::move(choices), guards);
    for (auto op : rewrite->removed) {
        const auto &y = op->getPort(ID::Y);
        rewrite->original.append(y);
        rewrite->replacement.append(shared.extract(0, GetSize(y)));
    }
    return rewrite;
}
}
