#include "resource_sharing.h"
#include <chrono>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN
struct XlsSharePass : public Pass {
    XlsSharePass() : Pass("opt_share", "datapath_logic arithmetic sharing") {}
    bool replace_existing_pass() const override { return true; }

    void help() override {
        log("\n    opt_share [-estimate|-rewrite-test] [selection]\n\n");
        log("Share arithmetic using proven use conditions and local area estimates.\n");
        log("-estimate reports candidates; -rewrite-test applies the largest legal sharing group.\n");
    }

    static bool rewrite_once(Design *design, Module *module, bool estimate, bool force,
                             const std::string &strategy)
    {
        ModWalker walker(design, module);
        xls_share::Visibility proof(walker);
        xls_share::Operators ops;
        for (auto cell : module->selected_cells())
            if (xls_share::eligible(cell, proof))
                ops.emplace(cell, xls_share::binding_terms(cell, walker.sigmap));
        bool coupled = strategy == "coupled" || strategy == "coupled-expressions";
        bool both = strategy == "expression-graph" || strategy == "coupled-expressions";
        bool sums = strategy == "expression-sums" || both;
        bool products = strategy == "expression-products" || both;
        bool expanded = sums || products;
        bool outputs = coupled || expanded || strategy == "outputs" || strategy == "combined" || strategy == "outputs-only";
        bool joint = coupled || expanded || strategy == "joint" || strategy == "combined";
        auto groups = strategy == "outputs-only" && !force ? std::vector<xls_share::Group>{}
                         : xls_share::candidates(ops, proof, estimate || force);
        log("XLS resource candidates=%d.\n", GetSize(groups));
        if (force) {
            auto largest = std::max_element(groups.begin(), groups.end(),
                [](const auto &a, const auto &b) { return a.size() < b.size(); });
            if (largest == groups.end())
                return false;
            xls_share::make_share(module, ops, proof, *largest)->apply(design, module);
            return true;
        }

        xls_share::RewriteSearch search(walker, joint);
        if (strategy != "outputs-only")
            xls_share::lift_candidates(module, ops, proof, search);
        auto offer_binding = [&](const xls_share::Group &group) {
            std::unique_ptr<xls_share::Rewrite> lifted;
            auto plain = xls_share::make_share(module, ops, proof, group, &lifted);
            search.offer(std::move(plain), std::move(lifted));
        };
        for (const auto &group : groups) {
            if (estimate) {
                log("XLS estimate group %d:", search.count);
                for (auto name : group) log(" %s", log_id(name));
                log("\n");
            }
            offer_binding(group);
        }
        if (outputs)
            xls_share::output_network_candidates(module, ops, proof, search, coupled);
        if (sums)
            xls_share::expression_choices(module, ops, proof, search, strategy == "expression-sums" && !estimate);
        if (products)
            xls_share::expression_extract_candidates(module, ops, proof, search);
        if (search.combine) {
            const auto added = xls_share::linkage_groups(search.joint_pool, groups);
            log("XLS complete-linkage additional groups=%d.\n", GetSize(added));
            for (const auto &group : added) offer_binding(group);
        }
        return !estimate && search.apply(design, module, ops, proof, expanded && !coupled);
    }

    void execute(std::vector<std::string> args, Design *design) override {
        auto started = std::chrono::steady_clock::now();
        bool estimate = args.size() > 1 && args[1] == "-estimate";
        bool force = args.size() > 1 && args[1] == "-rewrite-test";
        extra_args(args, estimate || force ? 2 : 1, design);
        const auto strategy = design->scratchpad_get_string("datapath.share.strategy", "legacy");
        for (auto module : design->selected_modules()) {
            const std::string key = "datapath.window.snapshot." + module->name.str();
            if (design->scratchpad_get_bool(key, false)) continue;
            design->scratchpad_set_bool(key, true);
            bool changed = rewrite_once(design, module, estimate, force, strategy);
            if (changed)
                Pass::call_on_module(design, module, "opt_clean");
            log("WINDOW_SNAPSHOT module=%s commits=%d\n", log_id(module), int(changed));
        }
        log("XLS runtime_s=%.9f\n", std::chrono::duration<double>(
            std::chrono::steady_clock::now()-started).count());
    }
} XlsSharePass;
PRIVATE_NAMESPACE_END
