#pragma once

#include "resource_sharing.h"
#include <functional>

namespace xls_share {

using OutputPlanOffer = std::function<void(std::unique_ptr<native_share::Plan>)>;

void output_network_candidates(Yosys::Module *, const Operators &, Visibility &,
                               const OutputPlanOffer &);

} // namespace xls_share
