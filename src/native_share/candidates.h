#pragma once

#include "../current/resource_sharing.h"
#include "plan.h"

namespace native_share {

using BindingRegion = std::optional<xls_share::AreaQuote::Region>;
using Offer = std::function<void(std::unique_ptr<Plan>, BindingRegion *)>;

void bindings(const xls_share::Operators &, xls_share::Visibility &, const Offer &);
void lifts(const xls_share::Operators &, xls_share::Visibility &, const Offer &);
void extract_products(const xls_share::Operators &, xls_share::Visibility &, const Offer &);
void extract_sums(const xls_share::Operators &, xls_share::Visibility &, const Offer &,
                  const std::vector<Yosys::Cell *> &binding);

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
Word emit_resource_guards(Plan &, const xls_share::Visibility &, const std::vector<int> &);

struct Binding {
    xls_share::ArithmeticBinding arithmetic;
    std::vector<Yosys::SigSpec> subtract;

    Word emit(Plan &, const Word &, const OperandRoute &route = {},
              std::span<const Term> extra = {}) const;
};

std::vector<Binding> operand_bindings(const std::vector<xls_share::Arithmetic> &, int limit);

} // namespace native_share
