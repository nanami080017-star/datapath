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

    static bool rewrite_once(Design *design, Module *module, bool estimate, bool force)
    {
        ModWalker walker(design, module);
        xls_share::Visibility proof(walker);
        xls_share::Operators ops;
        for (auto cell : module->selected_cells())
            if (xls_share::eligible(cell, proof))
                ops.emplace(cell, xls_share::binding_terms(cell, walker.sigmap));
        auto groups = xls_share::candidates(ops, proof, estimate || force);
        log("XLS resource candidates=%d.\n", GetSize(groups));
        if (force) {
            auto largest = std::max_element(groups.begin(), groups.end(),
                [](const auto &a, const auto &b) { return a.size() < b.size(); });
            if (largest == groups.end())
                return false;
            xls_share::make_share(module, ops, proof, *largest)->apply(design, module);
            return true;
        }

        xls_share::RewriteSearch search(walker);
        xls_share::lift_candidates(module, ops, proof, search);
        for (const auto &group : groups) {
            if (estimate) {
                log("XLS estimate group %d:", search.count);
                for (auto name : group) log(" %s", log_id(name));
                log("\n");
            }
            search.offer(xls_share::make_share(module, ops, proof, group));
        }
        return !estimate && search.apply(design, module);
    }

    void execute(std::vector<std::string> args, Design *design) override {
        auto started = std::chrono::steady_clock::now();
        bool estimate = args.size() > 1 && args[1] == "-estimate";
        bool force = args.size() > 1 && args[1] == "-rewrite-test";
        extra_args(args, estimate || force ? 2 : 1, design);
        for (auto module : design->selected_modules())
            while (rewrite_once(design, module, estimate, force)) {
                Pass::call_on_module(design, module, "opt_clean");
                if (force) break;
            }
        log("XLS runtime_s=%.9f\n", std::chrono::duration<double>(
            std::chrono::steady_clock::now()-started).count());
    }
} XlsSharePass;
PRIVATE_NAMESPACE_END
