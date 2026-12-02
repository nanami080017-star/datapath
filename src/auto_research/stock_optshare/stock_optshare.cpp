#include "kernel/yosys.h"

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

// Load this adapter before every native plugin. The standard opt -full loop
// dispatches through pass_register, so restoring this pointer also restores
// its normal iteration and change-detection behavior.
struct RestoreStockShare : Pass {
    Pass *original = nullptr;

    RestoreStockShare() : Pass("restore_stock_optshare", "restore the built-in opt_share for this research arm") {}

    void on_register() override { original = pass_register.at("opt_share"); }

    void execute(std::vector<std::string> args, Design *design) override {
        extra_args(args, 1, design);
        log_assert(original != pass_register.at("opt_share"));
        pass_register["opt_share"] = original;
        log("Restored built-in opt_share after loading native dependencies.\n");
    }
} RestoreStockShare;

PRIVATE_NAMESPACE_END
