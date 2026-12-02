#include "matrix_decomp.h"
#include "binary_placement.h"
#include "layered_placement.h"
#include "staged_placement.h"
#include <chrono>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

static int mux_bits(Module *module)
{
    int bits = 0;
    for (auto cell : module->cells())
        if (cell->type.in(ID($mux), ID($pmux)))
            bits += GetSize(cell->getPort(ID::B));
    return bits;
}

struct MatrixBindProductsPass : Pass {
    MatrixBindProductsPass() : Pass("matrix_bind_products", "share product trees and bind guarded multiplications") {}

    void help() override
    {
        log("\n    matrix_bind_products [-binding-only] [selection]\n\n");
        log("Reassociate product trees with the legacy common-subproduct policy, then bind\n");
        log("mutually exclusive multiplications. Run on whole modules after proc and before alumacc.\n");
        log("    -binding-only    Bind the existing multiplications without reassociating product trees.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        log_header(design, "Executing MATRIX_BIND_PRODUCTS pass.\n");
        bool binding_only = args.size() > 1 && args[1] == "-binding-only";
        extra_args(args, binding_only ? 2 : 1, design);
        for (auto module : design->selected_modules()) {
            if (!design->selected_whole_module(module) || !module->processes.empty())
                log_cmd_error("matrix_bind_products requires a whole module with processes lowered: %s\n",
                              log_id(module));
            int products = binding_only ? 0 : matrix_product_forest(module, 0);
            // Demand still propagates through all supported arithmetic and selector rows.
            auto bound = matrix_bind(module, false, true);
            if (products || bound.removed_ops)
                Pass::call_on_module(design, module, "opt_expr; opt_reduce; opt_clean");
            log("MATRIX_BIND_PRODUCTS module=%s forest=%d candidates=%d bindings=%d removed=%d route_mux_bits=%d\n",
                log_id(module), products, bound.candidates[2], bound.bindings[2], bound.removed_ops,
                bound.route_mux_bits);
        }
    }
} MatrixBindProductsPass;

struct MatrixDecompPass : Pass {
    MatrixDecompPass() : Pass("matrix_decomp", "factor and bind mutually exclusive word operators") {}

    void help() override
    {
        log("\n");
        log("    matrix_decomp [-placement mode] [-affine mode] [-product-tree mode] [-no-pair-joint] [selection]\n");
        log("\n");
        log("Bind guarded sums of typed terms, factor word arithmetic and share additions, subtractions,\n");
        log("and multiplications across the selected modules. Run after proc and before\n");
        log("operators are lowered by alumacc or techmap. Select whole modules.\n");
        log("\n");
        log("    -placement whole|staged|cut|layered|frontier|routed\n");
        log("        Place whole expressions, their typed intermediate results, or single operators on a binary MUX cut.\n");
        log("\n");
        log("    -affine auto|legacy|retain|common|mux|mac|no-mac\n");
        log("        Choose the affine extraction policy or a candidate for measurement.\n");
        log("    -product-tree auto|legacy|alternate\n");
        log("        Choose the product-tree extraction policy or a legal alternative.\n");
        log("\n");
        log("    -no-pair-joint\n");
        log("        Skip the final joint binding of two-factor products.\n");
        log("\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        log_header(design, "Executing MATRIX_DECOMP pass.\n");
        size_t argidx = 1;
        bool pair_joint = true;
        std::string placement;
        std::string affine_mode = "auto";
        int tree_mode = 1;
        for (; argidx < args.size(); ++argidx) {
            const auto &arg = args[argidx];
            if (arg == "-no-pair-joint") {
                pair_joint = false;
            } else if (arg == "-placement" && argidx + 1 < args.size()) {
                placement = args[++argidx];
                if (placement != "whole" && placement != "staged" && placement != "cut" && placement != "layered" &&
                    placement != "frontier" && placement != "routed")
                    log_cmd_error("Unknown placement policy '%s'.\n", placement.c_str());
            } else if (arg == "-affine" && argidx + 1 < args.size()) {
                affine_mode = args[++argidx];
                if (affine_mode != "auto" && affine_mode != "legacy" && affine_mode != "retain" &&
                    affine_mode != "common" && affine_mode != "mux" && affine_mode != "mac" && affine_mode != "no-mac")
                    log_cmd_error("Unknown affine policy '%s'.\n", affine_mode.c_str());
            } else if (arg == "-product-tree" && argidx + 1 < args.size()) {
                const auto &mode = args[++argidx];
                if (mode == "auto") tree_mode = 1;
                else if (mode == "legacy") tree_mode = 0;
                else if (mode == "alternate") tree_mode = 2;
                else log_cmd_error("Unknown product-tree policy '%s'.\n", mode.c_str());
            } else {
                break;
            }
        }
        extra_args(args, argidx, design);
        for (auto module : design->selected_modules()) {
            if (!design->selected_whole_module(module) || !module->processes.empty())
                log_cmd_error("matrix_decomp requires a whole module with processes lowered: %s\n",
                              log_id(module));
        }
        for (auto module : design->selected_modules()) {
            auto start = std::chrono::steady_clock::now();
            int before = mux_bits(module);
            int placements = 0;
            if (placement == "cut")
                placements = matrix_binary_placement(module);
            else if (placement == "layered")
                placements = matrix_layered_placement(module);
            else if (!placement.empty())
                placements = matrix_stage_placement(module, placement);
            if (placements)
                Pass::call_on_module(design, module, "opt_clean");
            int factors = matrix_factor(module);
            int products = matrix_product_forest(module, tree_mode);
            int affine_groups = matrix_bind_affine(module, affine_mode);
            int lifts = matrix_lift(module);
            auto bound = matrix_bind(module);
            if (factors || products || affine_groups || lifts || bound.removed_ops)
                Pass::call_on_module(design, module, "opt_expr; opt_reduce; opt_clean");
            if (pair_joint && matrix_product_pairs(module))
                Pass::call_on_module(design, module, "opt_expr; opt_reduce; opt_clean");
            struct rusage usage;
            getrusage(RUSAGE_SELF, &usage);
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            log("MATRIX_DECOMP module=%s factors=%d candidates_add=%d candidates_sub=%d candidates_mul=%d "
                "bindings_add=%d bindings_sub=%d bindings_mul=%d removed_ops=%d "
                "mux_bits_before=%d mux_bits_after=%d route_mux_bits=%d "
                "skipped_overlap=%d skipped_dependency=%d skipped_cost=%d affine_groups=%d placements=%d runtime_s=%.6f peak_kib=%ld\n",
                log_id(module), factors, bound.candidates[0], bound.candidates[1], bound.candidates[2],
                bound.bindings[0], bound.bindings[1], bound.bindings[2], bound.removed_ops,
                before, mux_bits(module), bound.route_mux_bits, bound.skipped_overlap,
                bound.skipped_dependency, bound.skipped_cost, affine_groups, placements, seconds, usage.ru_maxrss);
        }
    }
} MatrixDecompPass;

PRIVATE_NAMESPACE_END
