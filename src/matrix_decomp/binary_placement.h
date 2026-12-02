#pragma once

#include "kernel/yosys.h"
#include <cstdint>
#include <utility>
#include <vector>

YOSYS_NAMESPACE_BEGIN

namespace matrix {

// The stage runs from 0 (all operands) to L (the final result). Route costs
// have L+1 entries. advance[j] pays once to reach stage j+1 at this node.
struct PlacementNode {
    std::vector<int> users;
    bool leaf = false, external = false;
    // fixed overrides the default entry stage (0 for a leaf, free otherwise).
    // An intermediate observable use requests at least observed_stage.
    int fixed = -1, observed_stage = 0;
    std::vector<int64_t> route, advance;
};

struct PlacementSolution {
    std::vector<int> stage, needed;
    bool feasible = true;
    int64_t cost = 0;
};

// A pre-existing source shared by several templates. Charge once when any
// (node, threshold) has stage[node] >= threshold, with thresholds 1 through L.
struct PlacementCharge {
    std::vector<std::pair<int, int>> demands;
    int64_t cost;
};

PlacementSolution minimum_placement(const std::vector<PlacementNode> &nodes,
                                    const std::vector<PlacementCharge> &extra = {});

} // namespace matrix

int matrix_binary_placement(RTLIL::Module *module);

YOSYS_NAMESPACE_END
