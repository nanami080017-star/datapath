#pragma once

#include "kernel/yosys.h"

YOSYS_NAMESPACE_BEGIN

struct MatrixBindings {
    int candidates[3] = {};
    int bindings[3] = {};
    int removed_ops = 0;
    int route_mux_bits = 0;
    int skipped_overlap = 0;
    int skipped_dependency = 0;
    int skipped_cost = 0;
};

int matrix_factor(RTLIL::Module *module);
int matrix_product_forest(RTLIL::Module *module, int tree_mode = 1);
int matrix_product_pairs(RTLIL::Module *module);
int matrix_bind_affine(RTLIL::Module *module, const std::string &mode = "auto");
int matrix_lift(RTLIL::Module *module);
MatrixBindings matrix_bind(RTLIL::Module *module, bool quiet = false, bool products_only = false);
int64_t matrix_word_cost(RTLIL::Module *module);

YOSYS_NAMESPACE_END
