#pragma once

#include "kernel/yosys.h"
#include <vector>

namespace native_share {

// A local edge references an earlier node's Y port. External edges keep their
// original SigBit, including constants, until the winning plan is committed.
struct PlanBit {
    Yosys::SigBit external;
    int node = -1, offset = 0;
    bool operator==(const PlanBit &) const = default;
    Yosys::Hasher hash_into(Yosys::Hasher hash) const {
        hash.eat(node);
        hash.eat(offset);
        hash.eat(external);
        return hash;
    }
};
using Word = std::vector<PlanBit>;

Word word(const Yosys::SigSpec &signal);

struct Term {
    Word a, b;
    bool sign = false, subtract = false;
};

struct Node {
    Yosys::IdString type;
    int width;
    Word a, b, s;
    bool sign = false;
    std::vector<Term> terms;
};

struct Plan {
    const char *kind;
    std::vector<Node> nodes;
    std::vector<Yosys::Cell *> removed;
    Yosys::SigSpec original;
    Word replacement;

    explicit Plan(const char *kind) : kind(kind) {}
    Word add(Node node);
    void append(const Plan &other);
    void apply(Yosys::Design *design, Yosys::Module *module, const char *label) const;
};

} // namespace native_share
