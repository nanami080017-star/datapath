#include "kernel/macc.h"
#include "kernel/sigtools.h"

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

// For a k-bit accumulator, (u+v mod 2^32) and u+v have the same low k bits when k<=32.
// A separate user of the binary product keeps its original closing adder.
struct ProductRowsPass : Pass {
    ProductRowsPass() : Pass("product_sum_rows", "accumulate redundant product rows in word sums") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        for (auto module : design->selected_modules()) {
            SigMap sigmap(module);
            dict<SigSpec, std::pair<SigSpec, SigSpec>> rows;
            for (auto cell : module->selected_cells())
                if (cell->type == ID($add) && cell->get_bool_attribute(ID(product_rows16)))
                    rows[sigmap(cell->getPort(ID::Y))] = {cell->getPort(ID::A), cell->getPort(ID::B)};

            int consumers = 0, substitutions = 0;
            for (auto cell : module->selected_cells()) {
                if (cell->type != ID($macc_v2) || cell->get_bool_attribute(ID::keep))
                    continue;
                if (GetSize(cell->getPort(ID::Y)) > 32) continue;
                Macc original, expanded;
                original.from_cell(cell);
                if (original.terms.size() < 2) continue;
                int count = 0;
                for (const auto &term : original.terms) {
                    auto it = rows.find(sigmap(term.in_a));
                    if (!term.in_b.empty() || it == rows.end()) {
                        expanded.terms.push_back(term);
                        continue;
                    }
                    for (const auto &row : {it->second.first, it->second.second})
                        expanded.terms.push_back({row, {}, false, term.do_subtract});
                    ++count;
                }
                if (count) {
                    expanded.to_cell(cell);
                    ++consumers;
                    substitutions += count;
                }
            }
            log("PRODUCT_SUM_ROWS module=%s accumulators=%d product_terms=%d\n",
                log_id(module), consumers, substitutions);
        }
    }
} ProductRowsPass;
PRIVATE_NAMESPACE_END
