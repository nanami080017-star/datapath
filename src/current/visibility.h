#pragma once
#include "kernel/modtools.h"
#include "kernel/qcsat.h"

namespace xls_share {
struct Visibility {
    Yosys::ModWalker &walker;
    Yosys::QuickConeSat sat;
    Yosys::pool<Yosys::Cell *> boundaries;
    Yosys::dict<Yosys::SigBit, int> uses;
    Yosys::dict<Yosys::Cell *, int> cell_demand;
    Yosys::dict<int, Yosys::SigBit> controls;
    Yosys::dict<int, Yosys::pool<int>> required;

    Yosys::dict<Yosys::SigBit, std::optional<int>> defined_bits;
    bool undef_domain_valid = true;

    explicit Visibility(Yosys::ModWalker &walker, Yosys::pool<Yosys::Cell *> boundaries = {});
    std::optional<int> defined_bit(Yosys::SigBit bit);
    int of_bit(Yosys::SigBit bit);
    int on_edge(Yosys::Cell *cell, Yosys::IdString port, int offset);
    int of_cell(Yosys::Cell *cell);
    bool parallel_select(const Yosys::SigSpec &);
    bool disjoint(int a, int b);
    const Yosys::pool<int> &required_literals(int expression);
    std::vector<int> routing(const std::vector<Yosys::Cell *> &ops);
    Yosys::SigSpec support(int expression) const;
};
}
