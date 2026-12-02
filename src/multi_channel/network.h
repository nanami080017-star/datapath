#pragma once

#include "../matrix_decomp/guards.h"
#include <map>

YOSYS_NAMESPACE_BEGIN
namespace multichannel {

struct Request {
    SigSpec value;
    int guard;
};

struct Producer {
    Cell *cell;
    SigSpec a, b;
    int kind; // 0 add, 1 subtract, 2 multiply
    bool sign;
};

struct Root {
    SigSpec output;
    std::vector<Request> requests;
};

struct Component {
    std::vector<Cell *> muxes;
    std::vector<Root> roots;
    // A retained producer still drives a module output, a kept net, a non-Y
    // arithmetic result, or a consumer outside the rewritten whole-word arms.
    pool<Cell *> retained_arithmetic;
    std::map<int, SigBit> control_wires;
    int original_mux_bits = 0;
    bool safe = true;
};

class Network {
public:
    ModWalker walk;
    matrix::Guards guards;
    std::vector<Component> components;
    // A fused or dynamically controlled operator can forward its original Y.
    // Only exact binary-operator decodings may be rebuilt on operand lanes.
    dict<SigSpec, Cell *> result_producers;
    dict<SigSpec, Producer> arithmetic;
    Network(Design *design, Module *module);
    // Flatten whole-word selection on either side of arithmetic. The returned
    // guards are disjoint and exhaustive. Single-MUX operand projections keep
    // each bit position, including repetitions and hardwired extension bits.
    std::vector<Request> source_choices(const SigSpec &word) const;

private:
    dict<SigSpec, std::vector<Request>> choices;
};

} // namespace multichannel
YOSYS_NAMESPACE_END
