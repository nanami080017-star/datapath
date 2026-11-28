#include "candidates.h"
#include "../current/gate_cost.h"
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

struct Circuit {
    const ModWalker &walker;
    dict<Cell *, pool<Cell *>> inputs;
    pool<Cell *> boundaries;

    explicit Circuit(const ModWalker &walker) : walker(walker)
    {
        SigCellGraph graph;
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
            auto &parents = inputs[cell];
            for (auto bit : bits) {
                auto drivers = walker.signal_drivers.find(bit);
                if (drivers != walker.signal_drivers.end())
                    for (auto driver : drivers->second)
                        parents.insert(driver.cell);
            }
            for (auto parent : parents)
                graph.add_edge(cell, parent);
        }
        // The word graph can be cyclic even when its individual bits are not.
        TopoSortedSccs(graph, [&](int *first, int *last) {
            auto cell = graph.cell(*first);
            auto parents = inputs.find(cell);
            if (last - first > 1 || (parents != inputs.end() && parents->second.count(cell)))
                for (auto it = first; it != last; ++it)
                    boundaries.insert(graph.cell(*it));
        }).process_all();
    }

    bool legal(const Plan &edit) const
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

        // Every external operand and guard must remain independent of the outputs
        // written by the same plan, including through cells outside the cost model.
        pool<Cell *> seen;
        std::vector<Cell *> pending;
        auto trace_inputs = [&](const native_share::Word &word) {
            for (const auto &bit : word) {
                if (bit.node >= 0) continue;
                auto drivers = walker.signal_drivers.find(walker.sigmap(bit.external));
                if (drivers != walker.signal_drivers.end())
                    for (auto driver : drivers->second)
                        if (seen.insert(driver.cell).second)
                            pending.push_back(driver.cell);
            }
        };
        trace_inputs(edit.replacement);
        for (const auto &node : edit.nodes) {
            trace_inputs(node.a);
            trace_inputs(node.b);
            trace_inputs(node.s);
            for (const auto &term : node.terms) {
                trace_inputs(term.a);
                trace_inputs(term.b);
            }
        }
        for (std::size_t i = 0; i < pending.size(); ++i) {
            auto cell = pending[i];
            if (writes.count(cell)) return false;
            auto parents = inputs.find(cell);
            if (parents != inputs.end())
                for (auto parent : parents->second)
                    if (seen.insert(parent).second)
                        pending.push_back(parent);
        }
        return true;
    }
};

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
        std::unique_ptr<Plan> best;
        Area delta = 0;
        auto offer = [&](std::unique_ptr<Plan> candidate, native_share::BindingRegion *region) {
            ++proposals;
            if (!circuit.legal(*candidate)) {
                ++rejected;
                return;
            }
            if (!quote) quote.emplace(walker, circuit.boundaries);
            Area change = quote->change(*candidate, region);
            log_debug("NATIVE_SHARE quote kind=%s size=%d delta=%.9f\n", candidate->kind,
                      GetSize(candidate->removed), double(change) / xls_share::characterized::scale);
            if (change < delta) {
                delta = change;
                best = std::move(candidate);
            }
        };
        if (ops.size() > 1)
            native_share::bindings(ops, proof, offer);
        std::vector<Cell *> sum_binding;
        if (best && design->scratchpad_get_bool("native_share.sum_binding"))
            sum_binding = best->removed;
        if (!ops.empty())
            native_share::lifts(ops, proof, offer);
        if (ops.size() > 1 && design->scratchpad_get_bool("native_share.product_extract"))
            native_share::extract_products(ops, proof, offer);
        if (ops.size() > 1 && design->scratchpad_get_bool("native_share.sum_extract"))
            native_share::extract_sums(ops, proof, offer, sum_binding);
        if (best && std::string_view(best->kind).starts_with("binding") &&
            xls_share::routing_area_increases(walker, circuit.boundaries, *best)) {
            best.reset();
            delta = 0;
        }
        if (best) {
            log("NATIVE_SHARE accept kind=%s size=%d delta=%.9f\n", best->kind,
                GetSize(best->removed), double(delta) / xls_share::characterized::scale);
            best->apply(design, module, "NATIVE_SHARE");
        }
        if (quote) {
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
