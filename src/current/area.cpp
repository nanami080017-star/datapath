#include "gate_cost.h"
#include <string_view>

namespace xls_share {

static double library_area(Area area) { return double(area) / characterized::scale; }

// One immutable baseline gate DAG per search round. Candidate roots are changed
// transactionally; reference transitions count each retained gate exactly once.
struct AreaModel {
    const ModWalker &walker;
    BitCost graph;
    dict<SigBit,Cell *> drivers;
    pool<Cell *> cells;
    dict<SigBit,int> roots;
    struct Reference {
        int baseline = 0, trial = 0;
        std::uint32_t generation = 0;
    };
    std::vector<Reference> references;
    std::uint32_t generation = 0;
    Area total=0;

    struct Region {
        pool<Cell *> dirty, removed;
        pool<SigBit> affected;
    };

    struct Overlay {
        dict<SigBit, SigBit> aliases;
        dict<SigBit, Cell *> drivers;

        Overlay(std::span<const Rewrite *const> edits, const SigMap &map) {
            for (auto edit : edits) {
                auto old = map(edit->original), replacement = map(edit->replacement);
                for (int i = 0; i < GetSize(old); ++i)
                    if (old[i].wire) aliases[old[i]] = replacement[i];
                for (int i = 0; i < edit->patch.cells_size(); ++i) {
                    auto cell = edit->patch.cell_at(i);
                    for (const auto &port : cell->connections())
                        if (output_port(cell, port.first))
                            for (auto bit : map(port.second))
                                if (bit.wire) drivers[bit] = cell;
                }
            }
        }
    };

    struct Evaluation {
        AreaModel &model;
        const Region &region;
        const Overlay patch;
        dict<SigBit, int> values;
        pool<Cell *> emitted;
        ReadBit read;
        BindBit bind;

        Evaluation(AreaModel &model, const Region &region, std::span<const Rewrite *const> edits)
            : model(model), region(region), patch(edits, model.walker.sigmap),
              read([this](SigBit bit) { return value(bit); }),
              bind([this](SigBit bit, int id) { values[bit] = id; }) {}

        int value(SigBit bit) {
            auto alias = patch.aliases.find(bit);
            if (alias != patch.aliases.end()) return value(alias->second);
            auto cached = values.find(bit);
            if (cached != values.end()) return cached->second;
            Cell *cell = nullptr;
            auto fresh = patch.drivers.find(bit);
            if (fresh != patch.drivers.end()) cell = fresh->second;
            else {
                auto prior = model.drivers.find(bit);
                if (prior != model.drivers.end() && region.dirty.count(prior->second) &&
                    !region.removed.count(prior->second))
                    cell = prior->second;
            }
            if (cell && emitted.insert(cell).second)
                account_cell(cell, model.walker.sigmap, model.graph, read, bind);
            cached = values.find(bit);
            return cached == values.end() ? model.graph.input(bit) : cached->second;
        }
    };

    explicit AreaModel(const ModWalker &w):walker(w) {
        const auto &map=walker.sigmap;
        for (auto cell:walker.module->cells())
            if (modeled(cell)) {
                cells.insert(cell);
                for (const auto &port:cell->connections())
                    if (output_port(cell,port.first))
                        for (auto bit:map(port.second)) if (bit.wire) drivers[bit]=cell;
            }
        pool<Cell *> emitted;
        std::function<int(SigBit)> value=[&](SigBit bit) {
            auto found=drivers.find(bit);
            if (found!=drivers.end() && emitted.insert(found->second).second)
                account_cell(found->second,map,graph,value,[&](SigBit b,int id){graph.bind(b,id);});
            return graph.input(bit);
        };
        pool<SigBit> observed=walker.signal_outputs;
        for (auto cell:walker.module->cells())
            for (const auto &port:cell->connections())
                if (!cells.count(cell) && cell->input(port.first))
                    for (auto bit:map(port.second)) observed.insert(bit);
        for (auto cell:cells)
            if (cell->get_bool_attribute(ID::keep))
                for (const auto &port:cell->connections())
                    if (output_port(cell,port.first))
                        for (auto bit:map(port.second)) observed.insert(bit);
        for (auto bit:observed) roots[bit]=value(bit);
        references.resize(graph.nodes.size());
        auto baseline = [&](int id) -> int & { return references[id].baseline; };
        for (const auto &root:roots) update<1>(root.second,baseline,total);
    }

    template<int step, typename Count>
    void update(int id, Count &count, Area &area) {
        if (id < 2) return;
        auto &refs = count(id);
        if constexpr (step > 0) {
            if (refs++ != 0) return;
        } else {
            if (--refs != 0) return;
        }
        const auto &node = graph.nodes[id];
        area += step * node.area;
        if (node.op >= 0) {
            update<step>(node.a, count, area);
            update<step>(node.b, count, area);
            update<step>(node.s, count, area);
        }
    }

    Region region(std::span<const Rewrite *const> edits) const {
        const auto &map = walker.sigmap;
        Region region;
        pool<SigBit> seen;
        std::vector<SigBit> pending;
        // Preserve the order of original bits followed by removed outputs.
        for (auto edit : edits)
            for (auto bit : edit->original) pending.push_back(map(bit));
        for (auto edit : edits)
            for (auto cell : edit->removed) {
                region.removed.insert(cell);
                for (const auto &port : cell->connections())
                    if (output_port(cell, port.first))
                        for (auto bit : map(port.second)) pending.push_back(bit);
            }
        while (!pending.empty()) {
            auto bit = pending.back();
            pending.pop_back();
            if (!seen.insert(bit).second) continue;
            if (roots.count(bit)) region.affected.insert(bit);
            auto uses = walker.signal_consumers.find(bit);
            if (uses == walker.signal_consumers.end()) continue;
            for (auto use : uses->second)
                if (cells.count(use.cell) && region.dirty.insert(use.cell).second)
                    for (const auto &port : use.cell->connections())
                        if (output_port(use.cell, port.first))
                            for (auto out : map(port.second)) pending.push_back(out);
        }
        return region;
    }

    pool<Cell *> live_after(const Rewrite &rewrite) const {
        const auto &map = walker.sigmap;
        const Rewrite *edit = &rewrite;
        const Overlay patch({&edit, 1}, map);
        const pool<Cell *> removed(rewrite.removed.begin(), rewrite.removed.end());
        pool<Cell *> live, emitted;
        pool<SigBit> seen;
        std::vector<SigBit> pending;
        for (const auto &root : roots) pending.push_back(root.first);
        while (!pending.empty()) {
            auto bit = pending.back();
            pending.pop_back();
            if (!bit.wire || !seen.insert(bit).second) continue;
            auto alias = patch.aliases.find(bit);
            if (alias != patch.aliases.end()) {
                pending.push_back(alias->second);
                continue;
            }
            auto fresh = patch.drivers.find(bit);
            if (fresh != patch.drivers.end()) {
                auto cell = fresh->second;
                if (emitted.insert(cell).second)
                    for (const auto &[port, signal] : cell->connections())
                        if (!output_port(cell, port))
                            for (auto input : map(signal)) pending.push_back(input);
            } else {
                auto prior = drivers.find(bit);
                if (prior == drivers.end() || removed.count(prior->second) ||
                    !live.insert(prior->second).second) continue;
                auto inputs = walker.cell_inputs.find(prior->second);
                if (inputs != walker.cell_inputs.end())
                    pending.insert(pending.end(), inputs->second.begin(), inputs->second.end());
            }
        }
        return live;
    }

    bool same_binding_outputs(const Rewrite &a, const Rewrite &b, const Rewrite &partner) {
        if (a.original != b.original) return false;
        std::array<const Rewrite *, 2> left{&a, &partner}, right{&b, &partner};
        const auto affected = region(left);
        const auto mark = graph.mark();
        Evaluation lhs(*this, affected, left), rhs(*this, affected, right);
        const auto outputs = walker.sigmap(a.original);
        bool same = true;
        for (auto bit : outputs) {
            if (lhs.value(bit) == rhs.value(bit)) continue;
            same = false;
            break;
        }
        graph.restore(mark);
        return same;
    }

    Area change(std::span<const Rewrite *const> edits, const Region &region) {
        auto mark = graph.mark();
        Evaluation eval(*this, region, edits);
        std::vector<std::pair<int,int>> changes;
        for (auto bit:region.affected) {
            int before=roots.at(bit),after=eval.value(bit);
            if(before!=after) changes.emplace_back(before,after);
        }
        if (references.size() < graph.nodes.size()) references.resize(graph.nodes.size());
        ++generation;
        auto trial = [&](int id) -> int & {
            auto &ref = references[id];
            if (ref.generation != generation) {
                ref.trial = ref.baseline;
                ref.generation = generation;
            }
            return ref.trial;
        };
        Area delta = 0;
        // Retain incoming roots first so common gates stay live across both transitions.
        for (auto [before, after] : changes) update<1>(after, trial, delta);
        for (auto [before, after] : changes) update<-1>(before, trial, delta);
        graph.restore(mark);
        return delta;
    }
};

// The closure proposal deliberately treats other arithmetic as boundary inputs.
// Its separate deletion rewards must not be added to full-root AreaModel::change.
static std::pair<Area,Area> estimate(Rewrite &rewrite,const ModWalker &walker) {
    const auto &map=walker.sigmap;
    BitCost before,after;
    auto old=map(rewrite.original),replacement=map(rewrite.replacement);
    for(int i=0;i<GetSize(old);++i) if(old[i].wire) after.aliases[old[i]]=replacement[i];
    pool<Cell *> region(rewrite.removed.begin(),rewrite.removed.end());
    std::vector<Cell *> old_cells=rewrite.removed,new_cells;
    auto pending=old.to_sigbit_vector();
    while(!pending.empty()) {
        auto bit=pending.back();pending.pop_back();
        auto uses=walker.signal_consumers.find(bit);
        if(uses==walker.signal_consumers.end()) continue;
        for(auto use:uses->second) {
            auto cell=use.cell;
            if(!cell->type.in(ID($mux),ID($pmux),ID($_MUX_)) || !region.insert(cell).second) continue;
            old_cells.push_back(cell);new_cells.push_back(cell);
            for(auto out:map(cell->getPort(ID::Y))) pending.push_back(out);
        }
    }
    for(auto cell:rewrite.patch.cells()) new_cells.push_back(cell);
    pool<SigBit> roots;
    for(auto cell:old_cells)
        for(const auto &port:cell->connections())
            if(output_port(cell,port.first))
                for(auto bit:map(port.second)) {
                    if(walker.signal_outputs.count(bit)) roots.insert(bit);
                    auto uses=walker.signal_consumers.find(bit);
                    if(uses!=walker.signal_consumers.end())
                        for(auto use:uses->second) if(!region.count(use.cell)) roots.insert(bit);
                }
    return {network_area(old_cells,map,roots,before),network_area(new_cells,map,roots,after)};
}
Area local_area_change(Rewrite &rewrite,const ModWalker &walker) {
    auto [before,after]=estimate(rewrite,walker);return after-before;
}
Area local_operator_area(Cell *cell,const ModWalker &walker) {
    BitCost cost;auto output=walker.sigmap(cell->getPort(ID::Y));
    return network_area({cell},walker.sigmap,pool<SigBit>(output.begin(),output.end()),cost);
}

RewriteSearch::RewriteSearch(const ModWalker &w, bool combine)
    : walker(w), area_model(std::make_unique<AreaModel>(w)), combine(combine) {}
RewriteSearch::~RewriteSearch() = default;
Area RewriteSearch::area_change(std::span<const Rewrite *const> edits)
{
    return area_model->change(edits, area_model->region(edits));
}

pool<Cell *> RewriteSearch::live_after(const Rewrite &rewrite) const
{
    return area_model->live_after(rewrite);
}

bool RewriteSearch::same_binding_outputs(const Rewrite &a, const Rewrite &b, const Rewrite &partner)
{
    return area_model->same_binding_outputs(a, b, partner);
}

void RewriteSearch::offer(std::unique_ptr<Rewrite> rewrite, std::unique_ptr<Rewrite> sibling)
{
    std::array<const Rewrite *, 1> edit{rewrite.get()};
    const auto region = area_model->region(edit);
    Area change = area_model->change(edit, region);
    record_candidate(std::move(rewrite), change);
    if (sibling) {
        edit.front() = sibling.get();
        change = area_model->change(edit, region);
        record_candidate(std::move(sibling), change);
    }
}

void RewriteSearch::record_candidate(std::unique_ptr<Rewrite> rewrite, Area change)
{
    log("XLS estimate candidate: index=%d size=%d before=%.9f after=%.9f delta=%.9f kind=%s.\n",
        count,GetSize(rewrite->removed),library_area(area_model->total),
        library_area(area_model->total+change),library_area(change),rewrite->kind);
    if (count == 0 || change < delta) {
        delta = change;
        best_index = count;
        if (!combine)
            best = std::move(rewrite);
    }
    if (combine)
        joint_pool.emplace_back(change, std::move(rewrite));
    ++count;
}
void RewriteSearch::select(const Operators &ops, Visibility &proof)
{
    if (combine && count) {
        joint_candidates(*this, ops, proof);
        if (!best)
            best = std::move(joint_pool[best_index].second);
    }
    combine = false;
}

bool RewriteSearch::apply(Design *design, Module *module, const Operators &ops, Visibility &proof,
                          bool track_expression)
{
    select(ops, proof);
    if(!best) return false;
    log("XLS area selected=%d delta=%.9f kind=%s index=%d.\n",
        delta<0,library_area(delta),best->kind,best_index);
    if(delta>=0) return false;
    best->apply(design,module);
    const std::string_view kind(best->kind);
    bool added = track_expression ? best->has_expression
                                  : best->has_expression || kind == "output_network" || kind == "joint_selection" || kind == "selector_atom";
    if (added)
        design->scratchpad_set_bool("datapath.share.experimental_commit", true);
    return true;
}

} // namespace xls_share
