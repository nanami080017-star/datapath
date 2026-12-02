#include "candidates.h"
#include "../current/gate_cost.h"
#include "../current/liberty_cover.h"
#include "../../tools/yosys/kernel/topo_scc.h"
#include <chrono>
#include <cstring>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using xls_share::Area;
using xls_share::AreaQuote;
using xls_share::Operators;
using native_share::Plan;
using xls_share::Visibility;

struct CandidateRegion {
    bool writable;
    std::optional<AreaQuote::Region> quote;
    dict<SigBit, bool> readable;
};

struct Circuit {
    const ModWalker &walker;
    dict<Cell *, pool<Cell *>> users, reached;
    pool<Cell *> boundaries;
    dict<std::pair<std::vector<Cell *>, SigSpec>, CandidateRegion> regions;

    explicit Circuit(const ModWalker &walker) : walker(walker)
    {
        SigCellGraph graph;
        pool<Cell *> self_edges;
        for (auto cell : walker.module->cells()) {
            graph.node(cell);
            if (!xls_share::modeled(cell) || cell->get_bool_attribute(ID::keep))
                boundaries.insert(cell);
        }
        for (const auto &[bit, drivers] : walker.signal_drivers)
            if (drivers.size() != 1 || walker.signal_inputs.count(bit))
                for (auto driver : drivers)
                    boundaries.insert(driver.cell);
        for (const auto &[cell, bits] : walker.cell_inputs) {
            pool<Cell *> parents;
            for (auto bit : bits) {
                auto drivers = walker.signal_drivers.find(bit);
                if (drivers != walker.signal_drivers.end())
                    for (auto driver : drivers->second)
                        parents.insert(driver.cell);
            }
            for (auto parent : parents) {
                graph.add_edge(cell, parent);
                users[parent].insert(cell);
            }
            if (parents.count(cell))
                self_edges.insert(cell);
        }
        // The word graph can be cyclic even when its individual bits are not.
        TopoSortedSccs(graph, [&](int *first, int *last) {
            auto cell = graph.cell(*first);
            if (last - first > 1 || self_edges.count(cell))
                for (auto it = first; it != last; ++it)
                    boundaries.insert(graph.cell(*it));
        }).process_all();
    }

    const pool<Cell *> &downstream(Cell *cell)
    {
        auto [cached, fresh] = reached.emplace(cell, pool<Cell *>{});
        auto &result = cached->second;
        if (fresh) {
            std::vector<Cell *> pending{cell};
            result.insert(cell);
            for (std::size_t i = 0; i < pending.size(); ++i) {
                auto next = users.find(pending[i]);
                if (next != users.end())
                    for (auto user : next->second)
                        if (result.insert(user).second)
                            pending.push_back(user);
            }
        }
        return result;
    }

    bool writable(const Plan &edit) const
    {
        pool<Cell *> writes;
        for (auto cell : edit.removed)
            if (boundaries.count(cell) || !writes.insert(cell).second)
                return false;
        pool<SigBit> replaced;
        for (auto bit : walker.sigmap(edit.original)) {
            auto drivers = walker.signal_drivers.find(bit);
            if (!bit.wire || drivers == walker.signal_drivers.end() ||
                drivers->second.size() != 1 || !writes.count(drivers->second.begin()->cell) ||
                !replaced.insert(bit).second)
                return false;
        }
        for (auto cell : writes) {
            auto outputs = walker.cell_outputs.find(cell);
            if (outputs == walker.cell_outputs.end()) continue;
            for (auto bit : outputs->second) {
                if (replaced.count(bit)) continue;
                if (walker.signal_outputs.count(bit)) return false;
                auto uses = walker.signal_consumers.find(bit);
                if (uses != walker.signal_consumers.end())
                    for (auto use : uses->second)
                        if (!writes.count(use.cell)) return false;
            }
        }

        return true;
    }

    CandidateRegion &region(const Plan &edit)
    {
        // Exposure, removal, and affected roots depend on this old boundary.
        auto key = std::make_pair(edit.removed, edit.original);
        auto found = regions.find(key);
        if (found != regions.end())
            return found->second;
        return regions.emplace(std::move(key), CandidateRegion{writable(edit), {}, {}}).first->second;
    }

    bool legal(const Plan &edit, CandidateRegion &region)
    {
        if (!region.writable)
            return false;
        auto readable = [&](const native_share::PlanBit &bit) {
            if (bit.node >= 0 || !bit.external.wire)
                return true;
            auto found = region.readable.find(bit.external);
            if (found != region.readable.end())
                return found->second;
            // A new input may already depend on a removed cell, including
            // through consumers outside the area model.
            auto drivers = walker.signal_drivers.find(walker.sigmap(bit.external));
            if (drivers != walker.signal_drivers.end())
                for (auto driver : drivers->second)
                    for (auto cell : edit.removed)
                        if (downstream(cell).count(driver.cell))
                            return region.readable[bit.external] = false;
            return region.readable[bit.external] = true;
        };
        auto inputs_legal = [&](const native_share::Word &word) {
            return std::all_of(word.begin(), word.end(), readable);
        };
        if (!inputs_legal(edit.replacement))
            return false;
        for (const auto &node : edit.nodes) {
            if (!inputs_legal(node.a) || !inputs_legal(node.b) || !inputs_legal(node.s))
                return false;
            for (const auto &term : node.terms)
                if (!inputs_legal(term.a) || !inputs_legal(term.b))
                    return false;
        }
        return true;
    }
};

static void log_liberty_quote(const Plan &candidate, std::pair<Area, Area> areas, bool veto)
{
    auto [before, after] = areas;
    constexpr double scale = xls_share::liberty_cover::scale;
    log("NATIVE_SHARE liberty kind=%s size=%d before=%.6f after=%.6f delta=%.6f veto=%d\n",
        candidate.kind, GetSize(candidate.removed), before / scale, after / scale,
        (after - before) / scale, int(veto));
}

static void optimize_module(Design *design, Module *module)
{
    std::vector<Cell *> arithmetic;
    for (auto cell : module->cells())
        if (xls_share::arithmetic_cell(cell))
            arithmetic.push_back(cell);

    int proposals = 0, rejected = 0;
    if (!arithmetic.empty()) {
        ModWalker walker(design, module);
        Circuit circuit(walker);
        Visibility proof(walker, circuit.boundaries);
        proof.sat.max_cell_complexity = 4;
        Operators ops;
        for (auto cell : arithmetic)
            if (!circuit.boundaries.count(cell) && xls_share::eligible(cell, proof))
                ops.emplace(cell, xls_share::binding_terms(cell, walker.sigmap));
        std::optional<AreaQuote> quote;
        std::optional<xls_share::RoutingAreaQuote> routing_quote;
        std::unique_ptr<Plan> best;
        std::optional<std::pair<Area, Area>> best_liberty;
        const auto liberty_path = design->scratchpad_get_string("datapath.liberty");
        Area delta = 0;
        const bool sums = design->scratchpad_get_bool("native_share.sum_extract");
        const bool seed_sum = sums && design->scratchpad_get_bool("native_share.sum_binding");
        std::vector<native_share::BindingSeed> sum_bindings;
        auto offer = [&](std::unique_ptr<Plan> candidate) {
            ++proposals;
            auto &region = circuit.region(*candidate);
            if (!circuit.legal(*candidate, region)) {
                ++rejected;
                return false;
            }
            const std::string_view kind(candidate->kind);
            const bool lift = kind == "lift" || kind == "joint_lift";
            const bool binding = kind.starts_with("binding");
            if (!quote) quote.emplace(walker, circuit.boundaries);
            Area change = quote->change(*candidate, &region.quote);
            log_debug("NATIVE_SHARE quote kind=%s size=%d delta=%.9f\n", candidate->kind,
                      GetSize(candidate->removed), double(change) / xls_share::characterized::scale);
            if (change >= delta) return true;
            if (binding || lift) {
                if (!routing_quote) routing_quote.emplace(walker, circuit.boundaries);
                // A lift can introduce one-constant muxes the local quote folds away.
                if (routing_quote->increases(*candidate, *region.quote, lift)) return true;
            }
            std::optional<std::pair<Area, Area>> liberty;
            if (binding && !liberty_path.empty()) {
                liberty = routing_quote->liberty_areas(*candidate, *region.quote, liberty_path);
                if (liberty->second > liberty->first) {
                    log_liberty_quote(*candidate, *liberty, true);
                    return true;
                }
            }
            best_liberty = liberty;
            delta = change;
            best = std::move(candidate);
            return true;
        };
        if (ops.size() > 1)
            native_share::bindings(ops, proof, [&](Cell *cell) -> const pool<Cell *> & {
                return circuit.downstream(cell);
            }, offer, seed_sum ? &sum_bindings : nullptr);
        if (!ops.empty())
            native_share::lifts(ops, proof, offer);
        if (ops.size() > 1 && design->scratchpad_get_bool("native_share.product_extract"))
            native_share::extract_products(ops, proof, offer);
        if (ops.size() > 1 && sums)
            native_share::extract_sums(ops, proof, offer, sum_bindings);
        if (best) {
            if (best_liberty) log_liberty_quote(*best, *best_liberty, false);
            log("NATIVE_SHARE accept kind=%s size=%d delta=%.9f\n", best->kind,
                GetSize(best->removed), double(delta) / xls_share::characterized::scale);
            best->apply(design, module, "NATIVE_SHARE");
        }
        if (quote) {
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
            quote->log_protected_activity(proposals - rejected);
#endif
            const auto scale = xls_share::characterized::scale;
            log("NATIVE_SHARE module=%s proposals=%d rejected=%d commits=%d estimated_area_before=%.9f estimated_area_after=%.9f\n",
                log_id(module), proposals, rejected, int(bool(best)), double(quote->total()) / scale,
                double(quote->total() + delta) / scale);
            return;
        }
    }
    log("NATIVE_SHARE module=%s proposals=%d rejected=%d commits=0\n",
        log_id(module), proposals, rejected);
}

struct NativeSharePass : Pass {
    NativeSharePass() : Pass("opt_share", "area-based RTLIL arithmetic sharing") {}
    bool replace_existing_pass() const override { return true; }

    void help() override
    {
        log("\n    opt_share [selection]\n\n");
        log("Find arithmetic sharing and selector lifting in selected whole modules.\n");
        log("Apply at most one complete area-decreasing plan per module per call.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        const auto started = std::chrono::steady_clock::now();
        extra_args(args, 1, design);
        for (auto module : design->selected_unboxed_whole_modules())
            if (!module->has_processes())
                optimize_module(design, module);
        log("NATIVE_SHARE runtime_s=%.9f\n", std::chrono::duration<double>(
            std::chrono::steady_clock::now() - started).count());
    }
} NativeSharePass;

PRIVATE_NAMESPACE_END
