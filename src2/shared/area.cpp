#include "gate_cost.h"
#include "liberty_cover.h"
#include "mux_quote.h"
#include "../native_share/plan.h"

namespace xls_share {

struct GateDelta {
    std::array<int, 5> operations{};
    int single_constant_mux = 0;
};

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
    dict<std::vector<int>, std::pair<Area, Area>> route_baselines;

    using Region = AreaQuote::Region;

    struct Evaluation {
        AreaModel &model;
        const Region &region;
        const native_share::Plan &plan;
        dict<SigBit, native_share::PlanBit> replacements;
        std::vector<std::vector<int>> planned;
        dict<SigBit, int> values;
        pool<Cell *> emitted;
        ReadBit read;
        BindBit bind;

        Evaluation(AreaModel &model, const Region &region, const native_share::Plan &plan)
            : model(model), region(region), plan(plan), planned(plan.nodes.size()),
              read([this](SigBit bit) { return value(bit); }),
              bind([this](SigBit bit, int id) { values[bit] = id; }) {
            const auto old = model.walker.sigmap(plan.original);
            for (int i = 0; i < GetSize(old); ++i)
                if (old[i].wire) replacements[old[i]] = plan.replacement[i];
        }

        int planned_value(const native_share::PlanBit &bit) {
            if (bit.node < 0) return value(model.walker.sigmap(bit.external));
            auto &word = planned[bit.node];
            if (word.empty())
                word = account_node(plan.nodes[bit.node], model.graph,
                    [&](const auto &input) { return planned_value(input); });
            return word[bit.offset];
        }

        int value(SigBit bit) {
            auto replacement = replacements.find(bit);
            if (replacement != replacements.end()) return planned_value(replacement->second);
            auto cached = values.find(bit);
            if (cached != values.end()) return cached->second;
            auto prior = model.drivers.find(bit);
            // A patch can read a cone that had no observed use before.
            if (prior != model.drivers.end() && !region.removed.count(prior->second) &&
                (region.dirty.count(prior->second) || !model.graph.inputs.count(bit)) &&
                emitted.insert(prior->second).second)
                account_cell(prior->second, model.walker.sigmap, model.graph, read, bind);
            cached = values.find(bit);
            return cached == values.end() ? model.graph.input(bit) : cached->second;
        }
    };

    AreaModel(const ModWalker &w, const pool<Cell *> &boundaries, bool preserve_routed_mux = false,
              bool classify_arithmetic = false)
        : walker(w) {
        graph.preserve_routed_mux = preserve_routed_mux;
        if (classify_arithmetic) graph.arithmetic_nodes.resize(graph.nodes.size());
        const auto &map=walker.sigmap;
        for (auto cell:walker.module->cells())
            if (modeled(cell) && !boundaries.count(cell)) {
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
        for (const auto &[cell, inputs] : walker.cell_inputs)
            if (!cells.count(cell))
                observed.insert(inputs.begin(), inputs.end());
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

    template<int step, bool track_gates = false, typename Count>
    void update(int id, Count &count, Area &area, GateDelta *gates = nullptr) {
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
            if constexpr (track_gates) {
                gates->operations[node.op] += step;
                if (node.op == 3 && (node.a < 2) != (node.b < 2))
                    gates->single_constant_mux += step;
            }
            update<step, track_gates>(node.a, count, area, gates);
            update<step, track_gates>(node.b, count, area, gates);
            update<step, track_gates>(node.s, count, area, gates);
        }
    }

    Region region(const native_share::Plan &plan) const {
        const auto &map = walker.sigmap;
        Region region;
        pool<SigBit> seen;
        std::vector<SigBit> pending;
        // Preserve the order of original bits followed by removed outputs.
        for (auto bit : plan.original) pending.push_back(map(bit));
        for (auto cell : plan.removed) {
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

    Area liberty_area(const std::vector<int> &outputs, const liberty_cover::Library &library) const {
        using liberty_cover::Gate;
        constexpr std::array gates{Gate::Not, Gate::And, Gate::Or, Gate::Mux, Gate::Xor};
        liberty_cover::Graph cover;
        std::vector<int> lowered(graph.nodes.size(), -1);
        lowered[0] = 0;
        lowered[1] = 1;
        auto value = [&](auto &self, int id) -> int {
            auto &mapped = lowered[id];
            if (mapped >= 0) return mapped;
            const auto &node = graph.nodes[id];
            if (node.op < 0)
                return mapped = cover.input();
            if (gates[node.op] == Gate::Mux) {
                int select = self(self, node.s);
                int when_set = self(self, node.b);
                int when_clear = self(self, node.a);
                return mapped = cover.gate(Gate::Mux, when_clear, when_set, select);
            }
            int a = self(self, node.a);
            int b = self(self, node.b);
            return mapped = cover.gate(gates[node.op], a, b);
        };
        std::vector<int> covered_roots;
        covered_roots.reserve(outputs.size());
        for (int id : outputs) covered_roots.push_back(value(value, id));
        return cover.measure(covered_roots, library);
    }

    std::pair<Area, Area> liberty_areas(const native_share::Plan &plan, const Region &region,
                                       const liberty_cover::Library &library,
                                       std::optional<Area> &baseline) {
        std::vector<int> outputs;
        outputs.reserve(roots.size());
        if (!baseline) {
            for (const auto &[bit, id] : roots) outputs.push_back(id);
            baseline = liberty_area(outputs, library);
            outputs.clear();
        }
        const auto mark = graph.mark();
        Evaluation eval(*this, region, plan);
        for (const auto &[bit, id] : roots)
            outputs.push_back(region.affected.count(bit) ? eval.value(bit) : id);
        const Area area = liberty_area(outputs, library);
        graph.restore(mark);
        return {*baseline, area};
    }

    std::vector<std::pair<int, int>> changed_roots(const native_share::Plan &plan, const Region &region)
    {
        Evaluation eval(*this, region, plan);
        std::vector<std::pair<int, int>> changes;
        for (auto bit : region.affected) {
            int before = roots.at(bit), after = eval.value(bit);
            if (before != after) changes.emplace_back(before, after);
        }
        if (references.size() < graph.nodes.size()) references.resize(graph.nodes.size());
        return changes;
    }

    int &trial_reference(int id)
    {
        auto &ref = references[id];
        if (ref.generation != generation) {
            ref.trial = ref.baseline;
            ref.generation = generation;
        }
        return ref.trial;
    }

    template<bool track_gates = false>
    Area live_delta(const std::vector<std::pair<int, int>> &changes, GateDelta *gates = nullptr)
    {
        ++generation;
        auto trial = [&](int id) -> int & { return trial_reference(id); };
        Area delta = 0;
        // Retain incoming roots first so common gates stay live across both transitions.
        for (auto [before, after] : changes) update<1, track_gates>(after, trial, delta, gates);
        for (auto [before, after] : changes) update<-1, track_gates>(before, trial, delta, gates);
        return delta;
    }

    template<bool track_gates = false>
    Area change(const native_share::Plan &plan, const Region &region, GateDelta *gates = nullptr) {
        const auto mark = graph.mark();
        auto changes = changed_roots(plan, region);
        Area delta = live_delta<track_gates>(changes, gates);
        graph.restore(mark);
        return delta;
    }

    // The exterior is the primitive DAG reached by observers whose signals
    // did not change. Its gates are available at the window interface. Within
    // the window, each arithmetic boundary contributes a routing input on its
    // output edge and a routing observer on each live input edge.
    std::pair<Area, Area> routing_window(const std::vector<int> &outputs,
                                        const liberty_cover::Library &library)
    {
        using liberty_cover::Gate;
        constexpr std::array gates{Gate::Not, Gate::And, Gate::Or, Gate::Mux, Gate::Xor};
        liberty_cover::Graph cover;
        Area structural = 0;
        dict<int, int> lowered;
        pool<int> seen;
        std::vector<int> observed;
        std::function<int(int)> lower;
        auto observe = [&](auto &self, int id) -> void {
            if (id < 2 || trial_reference(id) || !seen.insert(id).second) return;
            const auto &node = graph.nodes[id];
            if (node.op < 0) return;
            if (!graph.arithmetic_nodes[id]) {
                observed.push_back(lower(id));
                return;
            }
            self(self, node.a);
            self(self, node.b);
            self(self, node.s);
        };
        lower = [&](int id) -> int {
            if (id < 2) return id;
            auto cached = lowered.find(id);
            if (cached != lowered.end()) return cached->second;
            const auto &node = graph.nodes[id];
            if (node.op < 0 || trial_reference(id) || graph.arithmetic_nodes[id]) {
                auto boundary = cover.input();
                lowered[id] = boundary;
                observe(observe, id);
                return boundary;
            }
            structural += node.area;
            int mapped;
            if (gates[node.op] == Gate::Mux) {
                int select = lower(node.s);
                int when_set = lower(node.b);
                int when_clear = lower(node.a);
                mapped = cover.gate(Gate::Mux, when_clear, when_set, select);
            } else {
                int a = lower(node.a);
                int b = lower(node.b);
                mapped = cover.gate(gates[node.op], a, b);
            }
            return lowered[id] = mapped;
        };
        for (int id : outputs) observe(observe, id);
        return {structural, cover.measure(observed, library)};
    }

    PostMuxCost post_mux_cost(const native_share::Plan &plan, const Region &region,
                              const liberty_cover::Library *library)
    {
        const auto mark = graph.mark();
        auto changes = changed_roots(plan, region);
        PostMuxCost cost;
        cost.before = total;
        cost.structural_delta = live_delta(changes);
        if (library && cost.structural_delta <= 0 && !changes.empty()) {
            ++generation;
            auto external = [&](int id) -> int & { return trial_reference(id); };
            Area released = 0;
            std::vector<int> before, after;
            before.reserve(changes.size());
            after.reserve(changes.size());
            for (auto [old, replacement] : changes) {
                update<-1>(old, external, released);
                before.push_back(old);
                after.push_back(replacement);
            }
            std::sort(before.begin(), before.end());
            std::sort(after.begin(), after.end());
            auto old = route_baselines.find(before);
            if (old == route_baselines.end())
                old = route_baselines.emplace(before, routing_window(before, *library)).first;
            auto next = routing_window(after, *library);
            cost.route_delta = next.first - old->second.first;
            cost.liberty = {old->second.second, next.second};
        }
        graph.restore(mark);
        return cost;
    }
};

Area PostMuxCost::delta() const
{
    if (!liberty) return structural_delta;
    return structural_delta - route_delta + liberty->second - liberty->first;
}

bool PostMuxCost::better_than(const PostMuxCost &other) const
{
    return std::tuple{delta(), structural_delta} < std::tuple{other.delta(), other.structural_delta};
}

void PostMuxCost::log_region(const char *pass, int proposal) const
{
    if (!liberty) return;
    log("%s region proposal=%d routing_delta=%.9f liberty_before=%.9f liberty_after=%.9f "
        "rank_delta=%.9f\n", pass, proposal, double(route_delta) / characterized::scale,
        double(liberty->first) / liberty_cover::scale, double(liberty->second) / liberty_cover::scale,
        double(delta()) / characterized::scale);
}

PostMuxQuote::PostMuxQuote(const ModWalker &walker, std::string liberty_path)
    : walker(walker), liberty_path(std::move(liberty_path)) {}
PostMuxQuote::~PostMuxQuote() = default;

PostMuxCost PostMuxQuote::quote(const native_share::Plan &plan)
{
    if (!model) {
        if (!liberty_path.empty()) library = &liberty_cover::library(liberty_path);
        model = std::make_unique<AreaModel>(walker, pool<Cell *>{}, true, library != nullptr);
    }
    if (!region || plan.removed != removed || plan.original != original) {
        removed = plan.removed;
        original = plan.original;
        region = model->region(plan);
    }
    return model->post_mux_cost(plan, *region, library);
}

AreaQuote::AreaQuote(const ModWalker &walker, const pool<Cell *> &boundaries)
    : model(std::make_unique<AreaModel>(walker, boundaries)) {}
AreaQuote::~AreaQuote() = default;
Area AreaQuote::total() const { return model->total; }

Area AreaQuote::change(const native_share::Plan &plan, std::optional<Region> &region)
{
    if (!region)
        region.emplace(model->region(plan));
    return model->change(plan, *region);
}

static bool routing_area_increases(AreaModel &routed, const native_share::Plan &plan,
                                   const AreaQuote::Region &region, bool require_added_constant_mux)
{
    GateDelta gates;
    routed.change<true>(plan, region, &gates);
    if (require_added_constant_mux && gates.single_constant_mux <= 0) return false;

    // Frozen gate fit from single-binding cases 0001--0350 in
    // run/native_followthrough_20261127/scoring. BitCost IDs: INV, AND, OR, MUX, XOR.
    constexpr std::array<std::int64_t, 5> weights{
        241089700, 1778111866, 2016635747, 4135256921, 6833980233
    };
    // Weights and the GSCL45nm area quantum are in 10^-9 library area units.
    constexpr std::int64_t area_quantum = 469300000;
    __int128 score = 0;
    for (std::size_t op = 0; op < weights.size(); ++op)
        score += __int128(weights[op]) * gates.operations[op];
    // Round to the nearest area lattice point, directing a half-quantum tie to zero.
    const bool increases = 2 * score > area_quantum;
    const double area = double(score) / 1000000000.0;
    if (require_added_constant_mux)
        log("NATIVE_SHARE %s routing_area_delta=%.9f single_constant_mux_delta=%d veto=%d\n",
            plan.kind, area, gates.single_constant_mux, int(increases));
    else
        log("NATIVE_SHARE routing_area_delta=%.9f veto=%d\n", area, int(increases));
    return increases;
}

RoutingAreaQuote::RoutingAreaQuote(const ModWalker &walker, const pool<Cell *> &boundaries)
    : model(std::make_unique<AreaModel>(walker, boundaries, true)) {}
RoutingAreaQuote::~RoutingAreaQuote() = default;

bool RoutingAreaQuote::increases(const native_share::Plan &plan, const AreaQuote::Region &region,
                                 bool require_added_constant_mux)
{
    return routing_area_increases(*model, plan, region, require_added_constant_mux);
}

std::pair<Area, Area> RoutingAreaQuote::liberty_areas(const native_share::Plan &plan,
                                                  const AreaQuote::Region &region,
                                                  const std::string &liberty_path)
{
    return model->liberty_areas(plan, region, liberty_cover::library(liberty_path), liberty_baseline);
}

} // namespace xls_share
