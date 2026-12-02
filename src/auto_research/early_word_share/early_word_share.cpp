#include "kernel/yosys.h"

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

struct EarlyWordShare : Pass {
    EarlyWordShare() : Pass("early_word_share", "settle native sharing on word operators before MACC extraction") {}

    void execute(std::vector<std::string> args, Design *design) override {
        extra_args(args, 1, design);
        const bool was_changed = design->scratchpad_get_bool("opt.did_something");
        int commits = 0;
        log("EARLY_WORD_SHARE_BEGIN\n");
        while (true) {
            design->scratchpad_set_bool("opt.did_something", false);
            Pass::call(design, "opt_share");
            if (!design->scratchpad_get_bool("opt.did_something"))
                break;
            ++commits;
            Pass::call(design, "opt_clean");
        }
        design->scratchpad_set_bool("opt.did_something", was_changed || commits > 0);
        log("EARLY_WORD_SHARE_END changed_rounds=%d\n", commits);
    }
} EarlyWordShare;

PRIVATE_NAMESPACE_END
