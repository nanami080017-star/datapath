#ifndef DATAPATH_XLS_RTLIL_BRIDGE_H_
#define DATAPATH_XLS_RTLIL_BRIDGE_H_

namespace Yosys::RTLIL {
struct Module;
}

namespace xls {
struct OptimizationPassOptions;
}

namespace datapath_xls {
bool OptimizeModule(Yosys::RTLIL::Module* module, const xls::OptimizationPassOptions& options);
}

#endif
