#include "rtlil_bridge.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>

#include "kernel/yosys.h"
#include "xls/common/file/filesystem.h"
#include "xls/estimators/area_model/area_estimators.h"
#include "xls/estimators/delay_model/delay_estimators.h"
#include "xls/estimators/estimator_model.pb.h"
#include "xls/passes/optimization_pass.h"

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

template <class T>
T GetOrReport(absl::StatusOr<T> result) {
    if (!result.ok())
        log_cmd_error("XLS: %s\n", result.status().ToString().c_str());
    return std::move(*result);
}

void CheckXls(absl::Status status) {
    if (!status.ok())
        log_cmd_error("XLS: %s\n", status.ToString().c_str());
}

xls::OptimizationPassOptions SharingOptions() {
    std::string model = "asap7";
    if (const char* model_dir = std::getenv("DATAPATH_XLS_MODELS")) {
        using xls::estimator_model::CompiledEstimatorModel;
        const std::filesystem::path models(model_dir);
        auto delay = GetOrReport(xls::ParseTextProtoFile<CompiledEstimatorModel>(
            models / "delay.compiled.textproto"));
        auto area = GetOrReport(xls::ParseTextProtoFile<CompiledEstimatorModel>(
            models / "area.compiled.textproto"));
        model = "gscl45nm";
        CheckXls(xls::GetDelayEstimatorManagerSingleton().RegisterDelayEstimator(
            GetOrReport(xls::ProtoDelayEstimator::Create(model, delay)),
            xls::DelayEstimatorPrecedence::kMedium));
        CheckXls(xls::GetAreaEstimatorManagerSingleton().AddAreaEstimator(
            GetOrReport(xls::ProtoAreaEstimator::Create(model, area))));
    }

    static const xls::delay_adapters::FilterNonSynth delay(
        *GetOrReport(xls::GetDelayEstimator(model)));
    static const xls::area_adapters::FilterNonSynth area(
        *GetOrReport(xls::GetAreaEstimator(model)));
    xls::OptimizationPassOptions options;
    options.enable_resource_sharing = true;
    options.delay_estimator = &delay;
    options.area_estimator = &area;
    return options;
}

struct XlsUpstreamSharePass : Pass {
    XlsUpstreamSharePass() : Pass("opt_share", "Google XLS upstream resource sharing") {}
    bool replace_existing_pass() const override { return true; }

    void help() override {
        log("\n    opt_share [selection]\n");
        log("Run the upstream XLS sharing passes on whole modules in this process.\n");
    }

    void execute(std::vector<std::string> args, RTLIL::Design* design) override {
        extra_args(args, 1, design);
        static const auto options = SharingOptions();
        for (auto* module : design->selected_unboxed_whole_modules()) {
            if (module->cells().size() == 0 || module->has_processes() || module->has_memories())
                continue;
            if (datapath_xls::OptimizeModule(module, options)) {
                log("Google XLS upstream rewrote %s.\n", log_id(module));
                design->scratchpad_set_bool("opt.did_something", true);
            }
        }
    }
} XlsUpstreamSharePass;

PRIVATE_NAMESPACE_END
