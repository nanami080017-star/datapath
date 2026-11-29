#include "gate_cost.h"
#include <array>
#include <chrono>

USING_YOSYS_NAMESPACE

// Reuse the production native quote and the coupled-region generator.
// Select one strict area decrease so any mapped delta has one new rewrite.
namespace xls_share {
RewriteSearch::RewriteSearch(const ModWalker &walker, bool combine)
    : walker(walker), area_model(walker), combine(combine) {}

RewriteSearch::~RewriteSearch() = default;

void RewriteSearch::offer(std::unique_ptr<Rewrite> rewrite, std::unique_ptr<Rewrite> sibling)
{
    auto measure = [&](std::unique_ptr<Rewrite> candidate) {
        std::array<const Rewrite *, 1> edits{candidate.get()};
        Area change = area_model.change(edits);
        log("MUX_NETWORK_TRIAL quote roots=%d before=%.9f after=%.9f delta=%.9f\n",
            GetSize(candidate->removed), double(area_model.total()) / characterized::scale,
            double(area_model.total() + change) / characterized::scale,
            double(change) / characterized::scale);
        ++count;
        if (change < delta) {
            best = std::move(candidate);
            delta = change;
        }
    };
    measure(std::move(rewrite));
    if (sibling) measure(std::move(sibling));
}
}

PRIVATE_NAMESPACE_BEGIN
struct MuxNetworkTrialPass : Pass {
    MuxNetworkTrialPass() : Pass("mux_network_trial", "try one coupled output-network rewrite") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        auto start = std::chrono::steady_clock::now();
        int proposals = 0, commits = 0;
        for (auto module : design->selected_unboxed_whole_modules()) {
            ModWalker walker(design, module);
            xls_share::Visibility proof(walker);
            proof.sat.max_cell_complexity = 4;
            xls_share::Operators ops;
            for (auto cell : module->selected_cells())
                if (xls_share::eligible(cell, proof))
                    ops.emplace(cell, xls_share::binding_terms(cell, walker.sigmap));
            xls_share::RewriteSearch search(walker);
            xls_share::output_network_candidates(module, ops, proof, search, true);
            proposals += search.count;
            if (search.best) {
                search.best->apply(design, module, "MUX_NETWORK_TRIAL");
                ++commits;
            }
        }
        if (commits)
            Pass::call(design, "opt_clean");
        log("MUX_NETWORK_TRIAL proposals=%d commits=%d runtime_s=%.9f\n",
            proposals, commits, std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count());
    }
} MuxNetworkTrialPass;
PRIVATE_NAMESPACE_END
