#include "current/area_model.h"
#include "current/mux_quote.h"
#include "current/output_network.h"
#include "native_share/plan.h"
#include <chrono>

USING_YOSYS_NAMESPACE

PRIVATE_NAMESPACE_BEGIN
struct MuxNetworkTrialPass : Pass {
    MuxNetworkTrialPass() : Pass("mux_network_trial", "try one coupled output-network rewrite") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        auto start = std::chrono::steady_clock::now();
        int proposals = 0, commits = 0;
        const auto liberty_path = design->scratchpad_get_string("datapath.liberty");
        for (auto module : design->selected_unboxed_whole_modules()) {
            ModWalker walker(design, module);
            xls_share::Visibility proof(walker);
            proof.sat.max_cell_complexity = 4;
            xls_share::Operators ops;
            for (auto cell : module->selected_cells())
                if (xls_share::eligible(cell, proof))
                    ops.emplace(cell, xls_share::binding_terms(cell, walker.sigmap));
            xls_share::PostMuxQuote area(walker, liberty_path);
            xls_share::PostMuxCost winner_cost;
            int winner_index = 0;
            std::unique_ptr<native_share::Plan> winner;
            auto offer = [&](std::unique_ptr<native_share::Plan> plan) {
                auto cost = area.quote(*plan);
                int index = ++proposals;
                constexpr double scale = xls_share::characterized::scale;
                log("MUX_NETWORK_TRIAL quote roots=%d before=%.9f after=%.9f delta=%.9f\n",
                    GetSize(plan->removed), cost.before / scale,
                    (cost.before + cost.structural_delta) / scale, cost.structural_delta / scale);
                cost.log_region("MUX_NETWORK_TRIAL", index);
                if (cost.delta() < 0 && cost.better_than(winner_cost)) {
                    winner = std::move(plan);
                    winner_cost = cost;
                    winner_index = index;
                }
            };
            xls_share::output_network_candidates(module, ops, proof, offer, true);
            if (winner) {
                log("MUX_NETWORK_TRIAL select proposal=%d delta=%.9f\n", winner_index,
                    double(winner_cost.delta()) / xls_share::characterized::scale);
                winner->apply(design, module, "MUX_NETWORK_TRIAL");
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
