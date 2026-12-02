#pragma once
#include "product_shape.h"
#include <array>

namespace product_arithmetic {

using Columns = std::array<std::vector<Yosys::SigBit>, width>;

inline Columns array_rows(Yosys::Module *module, const Yosys::SigSpec &a,
                          const Yosys::SigSpec &b, bool signed_product)
{
	using namespace Yosys;
	Columns columns;
	for (int i = 0; i < operand_width; ++i)
		for (int j = 0; j < operand_width; ++j) {
			auto dot = module->AndGate(NEW_ID, a[i], b[j]);
			if (signed_product && ((i == operand_width - 1) != (j == operand_width - 1)))
				dot = module->NotGate(NEW_ID, dot);
			columns[i + j].push_back(dot);
		}
	if (signed_product) {
		// Only the two off-diagonal sign edges have negative weight.
		// Complementing their dots adds 2^31 - 2^16. Negating that offset
		// modulo 2^32 leaves one constant dot in each of columns 31 and 16.
		columns[operand_width].push_back(State::S1);
		columns[width - 1].push_back(State::S1);
	}
	return columns;
}

} // namespace product_arithmetic
