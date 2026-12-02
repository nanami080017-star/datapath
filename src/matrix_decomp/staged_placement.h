#pragma once

#include "kernel/yosys.h"

YOSYS_NAMESPACE_BEGIN

int matrix_stage_placement(RTLIL::Module *module, const std::string &mode);

YOSYS_NAMESPACE_END
