#pragma once

#include "../shared/resource_sharing.h"
#include "plan.h"
#include <functional>
#include <span>

namespace native_share {

// True when the plan is legal on the current circuit. Price is a separate decision.
using Offer = std::function<bool(std::unique_ptr<Plan>)>;
using Downstream = std::function<const Yosys::pool<Yosys::Cell *> &(Yosys::Cell *)>;

struct BindingSeed {
    std::vector<Yosys::Cell *> cells;
    std::vector<int> routing;
};

void bindings(const xls_share::Operators &, xls_share::Visibility &, const Downstream &,
              const Offer &, std::vector<BindingSeed> &);
void lifts(const xls_share::Operators &, xls_share::Visibility &, const Offer &);
void extract_products(const xls_share::Operators &, xls_share::Visibility &, const Offer &);
void extract_sums(const xls_share::Operators &, xls_share::Visibility &, const Offer &,
                  const std::vector<BindingSeed> &bindings);

inline bool defined_operands(Yosys::Cell *cell, xls_share::Visibility &proof)
{
    // Arithmetic may propagate X from input bits above the result width.
    for (const auto &[port, bits] : cell->connections())
        if (proof.walker.ct.cell_input(cell->type, port))
            for (auto bit : bits)
                if (!proof.defined_bit(bit))
                    return false;
    return true;
}

constexpr int candidate_limit = 10;
constexpr int source_limit = 20;

using OperandRoute = std::function<Word(const std::vector<Yosys::SigSpec> &)>;
Word select_words(Plan &, const std::vector<Yosys::SigSpec> &, const Word &);
Word select_words(Plan &, const std::vector<Word> &, const Word &);
PlanBit emit_resource_guard(Plan &, const xls_share::Visibility &, Yosys::dict<int, PlanBit> &, int);
Word emit_resource_guards(Plan &, const xls_share::Visibility &, const std::vector<int> &);

struct Binding {
    xls_share::ArithmeticBinding arithmetic;
    std::vector<Yosys::SigSpec> subtract;

    Word emit(Plan &, const Word &, const OperandRoute &route = {},
              std::span<const Term> extra = {}) const;
};

std::vector<Binding> operand_bindings(const std::vector<xls_share::Arithmetic> &, int limit);

} // namespace native_share
