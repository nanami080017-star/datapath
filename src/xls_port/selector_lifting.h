#pragma once

#include "resource_sharing.h"

USING_YOSYS_NAMESPACE
namespace xls_share {

using Use = ModWalker::PortBit;

std::unique_ptr<Rewrite> selector_edit(Cell *mux, const Operators &ops, Visibility &proof,
                                              dict<Use, int> &covered, pool<Cell *> &producers, int edit);

} // namespace xls_share
