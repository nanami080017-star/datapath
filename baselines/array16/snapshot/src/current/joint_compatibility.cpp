#include "joint_selection.h"
#include <string_view>

namespace xls_share::joint {

bool arithmetic(Cell *cell)
{
    return cell->type.in(ID($macc_v2), ID($alu), ID($mul), ID($add), ID($sub));
}

Dependencies::Dependencies(const ModWalker &w) : walker(w)
{
    for (auto cell : w.module->cells()) {
        index[cell] = GetSize(cells);
        cells.push_back(cell);
    }
    inputs.resize(cells.size());
    cones.resize(cells.size());
    guard_cone.resize(cells.size());
    pool<int> guard_drivers;
    for (auto cell : cells) {
        auto entry = w.cell_inputs.find(cell);
        if (entry != w.cell_inputs.end()) {
            pool<int> drivers;
            for (auto bit : entry->second) add_drivers(bit, drivers);
            inputs[index.at(cell)].assign(drivers.begin(), drivers.end());
        }
        // Visibility derives demand from selector pins and from uniform
        // AND/OR masks. Conditional shares in these cones stay individual.
        if (cell->type.in(ID($mux), ID($pmux), ID($_MUX_)))
            for (auto bit : w.sigmap(cell->getPort(ID::S))) add_drivers(bit, guard_drivers);
        if (cell->type.in(ID($and), ID($or)))
            for (IdString port : {ID::A, ID::B}) {
                auto word = w.sigmap(cell->getPort(port));
                if (!word.empty() && word[0].wire &&
                    std::all_of(word.begin(), word.end(), [&](SigBit bit) { return bit == word[0]; }))
                    add_drivers(word[0], guard_drivers);
            }
    }
    for (int driver : guard_drivers)
        for (int node : cone(driver)) guard_cone[node] = true;
}

void Dependencies::add_drivers(SigBit bit, pool<int> &out) const
{
    auto drivers = walker.signal_drivers.find(bit);
    if (drivers != walker.signal_drivers.end())
        for (const auto &driver : drivers->second) out.insert(index.at(driver.cell));
}

const std::vector<int> &Dependencies::cone(int start)
{
    auto &result = cones[start];
    if (!result.empty()) return result;
    std::vector<bool> seen(cells.size());
    seen[start] = true;
    result.push_back(start);
    for (int i = 0; i < GetSize(result); ++i)
        for (int p : inputs[result[i]])
            if (!seen[p]) {
                seen[p] = true;
                result.push_back(p);
            }
    return result;
}

Footprint footprint(Rewrite &edit, Dependencies &deps)
{
    Footprint result;
    for (auto c : edit.removed) result.writes.push_back(deps.index.at(c));
    std::sort(result.writes.begin(), result.writes.end());
    const std::string_view kind(edit.kind);
    result.binding = kind == "share" || kind == "multilevel_binding";

    pool<int> boundary, reads;
    auto external = [&](const SigSpec &word) {
        for (auto bit : word)
            if (bit.wire && bit.wire->module == deps.walker.module)
                deps.add_drivers(deps.walker.sigmap(bit), boundary);
    };
    external(edit.replacement);
    for (auto cell : edit.patch.cells())
        for (const auto &[port, signal] : cell->connections())
            if (cell->input(port)) external(signal);
    for (int driver : boundary) {
        const auto &cone = deps.cone(driver);
        reads.insert(cone.begin(), cone.end());
    }
    result.reads.assign(reads.begin(), reads.end());
    return result;
}

// The admitted atoms form a DAG. A cycle must reach the new atom by
// following predecessors from one of its inputs.
bool Occupied::closes_cycle(const Footprint &next) const
{
    const int added = GetSize(atoms);
    std::vector<int> pending{added};
    std::vector<bool> seen(added);
    for (int i = 0; i < GetSize(pending); ++i) {
        int node = pending[i];
        const auto &reads = node == added ? next.reads : parts[atoms[node]].reads;
        for (int cell : reads) {
            int pred = writers[cell];
            if (pred < 0 || pred == node) continue;
            if (pred == added) return true;
            if (!seen[pred]) {
                seen[pred] = true;
                pending.push_back(pred);
            }
        }
    }
    return false;
}

bool Occupied::try_add(int id)
{
    const auto &next = parts[id];
    bool feeds = false, consumes = false;
    for (int cell : next.writes) {
        if (writers[cell] >= 0 || hard_reads[cell]) return false;
        if (binding_reads[cell]) {
            if (!next.binding) return false;
            feeds = true;
        }
    }
    for (int cell : next.reads) {
        int writer = writers[cell];
        if (writer < 0) continue;
        if (!next.binding || !parts[atoms[writer]].binding) return false;
        consumes = true;
    }

    for (int cell : next.writes) writers[cell] = GetSize(atoms);
    if (feeds && consumes && closes_cycle(next)) {
        for (int cell : next.writes) writers[cell] = -1;
        return false;
    }
    auto &readers = next.binding ? binding_reads : hard_reads;
    for (int cell : next.reads) ++readers[cell];
    atoms.push_back(id);
    return true;
}

void Occupied::pop()
{
    const auto &part = parts[atoms.back()];
    for (int cell : part.writes) writers[cell] = -1;
    auto &readers = part.binding ? binding_reads : hard_reads;
    for (int cell : part.reads) --readers[cell];
    atoms.pop_back();
}

bool Occupied::try_add(const Family &option)
{
    const int before = GetSize(atoms);
    for (int id : option) {
        if (try_add(id)) continue;
        while (GetSize(atoms) > before) pop();
        return false;
    }
    return true;
}

} // namespace xls_share::joint
