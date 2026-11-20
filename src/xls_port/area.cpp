#include "gate_cost.h"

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
    std::vector<int> references;
    Area total=0;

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
        for (const auto &root:roots) retain(root.second);
    }
    void retain(int id) {
        if (id<2 || references[id]++!=0) return;
        const auto n=graph.nodes[id]; total+=n.area;
        if (n.op>=0) {retain(n.a);retain(n.b);retain(n.s);}
    }
    void release(int id) {
        if (id<2 || --references[id]!=0) return;
        const auto n=graph.nodes[id]; total-=n.area;
        if (n.op>=0) {release(n.a);release(n.b);release(n.s);}
    }
    Area change(Rewrite &rewrite) {
        const auto &map=walker.sigmap;
        auto mark=graph.mark();
        pool<Cell *> dirty,removed(rewrite.removed.begin(),rewrite.removed.end());
        pool<SigBit> affected,seen;
        auto pending=map(rewrite.original).to_sigbit_vector();
        for (auto cell:rewrite.removed)
            for (const auto &port:cell->connections())
                if (output_port(cell,port.first))
                    for (auto bit:map(port.second)) pending.push_back(bit);
        while (!pending.empty()) {
            auto bit=pending.back();pending.pop_back();
            if (!seen.insert(bit).second) continue;
            if (roots.count(bit)) affected.insert(bit);
            auto uses=walker.signal_consumers.find(bit);
            if (uses==walker.signal_consumers.end()) continue;
            for (auto use:uses->second)
                if (cells.count(use.cell) && dirty.insert(use.cell).second)
                    for (const auto &port:use.cell->connections())
                        if (output_port(use.cell,port.first))
                            for (auto out:map(port.second)) pending.push_back(out);
        }
        dict<SigBit,SigBit> aliases;
        auto old=map(rewrite.original),replacement=map(rewrite.replacement);
        for (int i=0;i<GetSize(old);++i) if(old[i].wire) aliases[old[i]]=replacement[i];
        dict<SigBit,Cell *> added;
        for (auto cell:rewrite.patch.cells())
            for (const auto &port:cell->connections())
                if (output_port(cell,port.first))
                    for (auto bit:map(port.second)) if(bit.wire) added[bit]=cell;
        dict<SigBit,int> values;
        pool<Cell *> emitted;
        std::function<int(SigBit)> value=[&](SigBit bit) {
            auto alias=aliases.find(bit);
            if (alias!=aliases.end()) return value(alias->second);
            auto cached=values.find(bit);
            if (cached!=values.end()) return cached->second;
            Cell *cell=nullptr;
            auto fresh=added.find(bit);
            if (fresh!=added.end()) cell=fresh->second;
            else {
                auto prior=drivers.find(bit);
                if (prior!=drivers.end() && dirty.count(prior->second) && !removed.count(prior->second)) cell=prior->second;
            }
            if (cell && emitted.insert(cell).second)
                account_cell(cell,map,graph,value,[&](SigBit b,int id){values[b]=id;});
            cached=values.find(bit);
            return cached==values.end()?graph.input(bit):cached->second;
        };
        std::vector<std::pair<int,int>> changes;
        for (auto bit:affected) {
            int before=roots.at(bit),after=value(bit);
            if(before!=after) changes.emplace_back(before,after);
        }
        references.resize(graph.nodes.size());
        Area before=total;
        for (auto [a,b]:changes) release(a);
        for (auto [a,b]:changes) retain(b);
        Area delta=total-before;
        for (auto it=changes.rbegin();it!=changes.rend();++it) release(it->second);
        for (auto it=changes.rbegin();it!=changes.rend();++it) retain(it->first);
        references.resize(mark.nodes);graph.restore(mark);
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

RewriteSearch::RewriteSearch(const ModWalker &w):walker(w),area_model(std::make_unique<AreaModel>(w)) {}
RewriteSearch::~RewriteSearch() = default;
Area RewriteSearch::area_change(Rewrite &rewrite) { return area_model->change(rewrite); }

void RewriteSearch::offer(std::unique_ptr<Rewrite> rewrite)
{
    Area change=area_change(*rewrite);
    log("XLS estimate candidate: index=%d size=%d before=%.9f after=%.9f delta=%.9f kind=%s.\n",
        count,GetSize(rewrite->removed),library_area(area_model->total),
        library_area(area_model->total+change),library_area(change),rewrite->kind);
    if(!best || change<delta) {
        delta=change;best_index=count;best=std::move(rewrite);
    }
    ++count;
}
bool RewriteSearch::apply(Design *design,Module *module)
{
    if(!best) return false;
    log("XLS area selected=%d delta=%.9f kind=%s index=%d.\n",
        delta<0,library_area(delta),best->kind,best_index);
    if(delta>=0) return false;
    best->apply(design,module);
    return true;
}

} // namespace xls_share
