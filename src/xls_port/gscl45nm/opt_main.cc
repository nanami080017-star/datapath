#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "xls/common/exit_status.h"
#include "xls/common/file/filesystem.h"
#include "xls/common/init_xls.h"
#include "xls/common/status/status_macros.h"
#include "xls/estimators/area_model/area_estimator.h"
#include "xls/estimators/delay_model/delay_estimator.h"
#include "xls/estimators/estimator_model.pb.h"
#include "xls/tools/opt.h"
#include "xls/tools/opt_flags.h"

namespace {

absl::Status Run(std::string_view ir_path, std::string_view delay_path,
                 std::string_view area_path) {
  using xls::estimator_model::CompiledEstimatorModel;
  XLS_ASSIGN_OR_RETURN(auto delay_model,
                       xls::ParseTextProtoFile<CompiledEstimatorModel>(delay_path));
  XLS_ASSIGN_OR_RETURN(auto area_model,
                       xls::ParseTextProtoFile<CompiledEstimatorModel>(area_path));
  XLS_ASSIGN_OR_RETURN(auto delay,
                       xls::ProtoDelayEstimator::Create("gscl45nm", delay_model));
  XLS_ASSIGN_OR_RETURN(auto area,
                       xls::ProtoAreaEstimator::Create("gscl45nm", area_model));
  XLS_RETURN_IF_ERROR(xls::GetDelayEstimatorManagerSingleton().RegisterDelayEstimator(
      std::move(delay), xls::DelayEstimatorPrecedence::kMedium));
  XLS_RETURN_IF_ERROR(
      xls::GetAreaEstimatorManagerSingleton().AddAreaEstimator(std::move(area)));
  XLS_ASSIGN_OR_RETURN(auto flags, xls::GetOptFlags(ir_path));
  flags.set_delay_model("gscl45nm");
  flags.set_area_model("gscl45nm");
  XLS_ASSIGN_OR_RETURN(std::string ir, xls::GetFileContents(ir_path));
  XLS_ASSIGN_OR_RETURN(std::string result, xls::tools::OptimizeIrForTop(ir, flags));
  std::cout << result;
  return absl::OkStatus();
}

}  // namespace

int main(int argc, char** argv) {
  auto args = xls::InitXls("opt_main_gscl45nm <ir> <delay_model> <area_model>",
                           argc, argv);
  if (args.size() != 3) {
    return xls::ExitStatus(absl::InvalidArgumentError(
        "Expected IR, compiled delay model, and compiled area model"));
  }
  return xls::ExitStatus(Run(args[0], args[1], args[2]));
}
