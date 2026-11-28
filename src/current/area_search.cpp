#include "gate_cost.h"
#include <string_view>

namespace xls_share {

static double library_area(Area area) { return double(area) / characterized::scale; }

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
    : walker(w), area_model(w), combine(combine) {}
RewriteSearch::~RewriteSearch() = default;
Area RewriteSearch::area_change(std::span<const Rewrite *const> edits)
{
    return area_model.change(edits);
}

pool<Cell *> RewriteSearch::live_after(const Rewrite &rewrite) const
{
    return area_model.live_after(rewrite);
}

bool RewriteSearch::same_binding_outputs(const Rewrite &a, const Rewrite &b, const Rewrite &partner)
{
    return area_model.same_binding_outputs(a, b, partner);
}

void RewriteSearch::offer(std::unique_ptr<Rewrite> rewrite, std::unique_ptr<Rewrite> sibling)
{
    std::array<const Rewrite *, 1> edit{rewrite.get()};
    Area change = area_model.change(edit);
    record_candidate(std::move(rewrite), change);
    if (sibling) {
        edit.front() = sibling.get();
        change = area_model.change(edit);
        record_candidate(std::move(sibling), change);
    }
}

void RewriteSearch::record_candidate(std::unique_ptr<Rewrite> rewrite, Area change)
{
    log("XLS estimate candidate: index=%d size=%d before=%.9f after=%.9f delta=%.9f kind=%s.\n",
        count,GetSize(rewrite->removed),library_area(area_model.total()),
        library_area(area_model.total()+change),library_area(change),rewrite->kind);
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
