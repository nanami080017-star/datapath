#include "product_shape.h"
#include "../current/visibility.h"
#include "array_rows.h"
#include "dadda_plan.h"
#include "../sixth_plugins/compressor_endpoints.h"
#include <chrono>
#include <cstdint>
#include <span>
USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using product_arithmetic::operand_width;
using product_arithmetic::width;
using product_arithmetic::Columns;

Columns booth_rows(Module *module, const SigSpec &a, const SigSpec &b, bool signed_product)
{
	Columns columns;
	uint32_t offset = 0;
	for (int shift = 0; shift < operand_width; shift += 2) {
		const SigBit low = shift ? b[shift - 1] : SigBit(State::S0);
		const SigBit middle = b[shift], negative = b[shift + 1];
		const auto one = module->XorGate(NEW_ID, middle, low);
		const auto edge = module->XorGate(NEW_ID, middle, negative);
		const auto two = module->AndGate(NEW_ID, module->NotGate(NEW_ID, one), edge);

		// The signed digit is low + middle - 2*negative. A negative digit
		// uses the ones' complement of the selected magnitude and a +1 dot.
		columns[shift].push_back(negative);
		const int sign_position = signed_product ? operand_width : operand_width + 1;
		for (int bit = 0; bit <= sign_position; ++bit) {
			auto extension = signed_product ? a[operand_width - 1] : SigBit(State::S0);
			auto single = bit < operand_width ? a[bit] : extension;
			auto twice = bit == 0 ? SigBit(State::S0) :
			             bit <= operand_width ? a[bit - 1] : extension;
			auto magnitude = module->OrGate(NEW_ID, module->AndGate(NEW_ID, one, single),
			                                module->AndGate(NEW_ID, two, twice));
			auto digit_bit = module->XorGate(NEW_ID, magnitude, negative);
			if (bit == sign_position)
				digit_bit = module->NotGate(NEW_ID, digit_bit);
			columns[shift + bit].push_back(digit_bit);
		}
		// -s*2^k = (~s)*2^k - 2^k, so the negative-weight sign dot
		// needs one complemented dot and a compile-time offset, not a sign row.
		offset -= uint32_t(1) << (shift + sign_position);
	}
	// The eight radix-4 digits encode signed(B). Unsigned B adds b[15]*2^16.
	if (!signed_product)
		for (int bit = 0; bit < operand_width; ++bit)
			columns[operand_width + bit].push_back(module->AndGate(NEW_ID, a[bit], b[operand_width - 1]));
	for (int col = 0; col < width; ++col)
		if ((offset >> col) & 1)
			columns[col].push_back(State::S1);
	return columns;
}

std::pair<SigSpec, SigSpec> dadda_rows(Module *module, Columns columns, bool use_array,
                                      std::vector<dadda::Endpoints> &endpoints)
{
	// Incoming carries count toward the destination height bound for this stage.
	constexpr int heights[] = {13, 9, 6, 4, 3, 2};
	for (int target : std::span(heights).subspan(use_array ? 0 : 1)) {
		Columns next;
		for (int col = 0; col < width; ++col) {
			auto &input = columns[col];
			const auto plan = dadda::plan_column(GetSize(input), GetSize(next[col]), target);
			for (int i = 0; i < plan.full + plan.half; ++i) {
				const int n = i < plan.full ? 3 : 2;
				const int start = GetSize(input) - n;
				const auto a = input[start], b = input[start + 1];
				const auto c = n == 3 ? input[start + 2] : SigBit(State::S0);
				SigBit carry(module->addWire(NEW_ID)), sum(module->addWire(NEW_ID));
				module->addFa(NEW_ID, a, b, c, carry, sum);
				input.resize(start);
				next[col].push_back(sum);
				if (col + 1 < width) {
					next[col + 1].push_back(carry);
					endpoints.push_back({a, b, c, sum, carry});
				}
			}
			next[col].insert(next[col].end(), input.begin(), input.end());
		}
		columns = std::move(next);
	}
	SigSpec row0, row1;
	for (auto &column : columns) {
		log_assert(GetSize(column) <= 2);
		column.resize(2, State::S0);
		row0.append(column[0]);
		row1.append(column[1]);
	}
	return {row0, row1};
}

struct ProductArithmeticPass : Pass {
	ProductArithmeticPass() : Pass("product_arithmetic", "lower 16x16 products to Dadda rows using radix-4 Booth or -array for a bit-product matrix") {}
	void execute(std::vector<std::string> args, Design *design) override
	{
		const auto start = std::chrono::steady_clock::now();
		const bool use_array = args.size() > 1 && args[1] == "-array";
		extra_args(args, use_array ? 2 : 1, design);
		log_header(design, "Executing PRODUCT_ARITHMETIC pass (%s).\n", use_array ? "array" : "radix-4");
		int count = 0;
		for (auto module : design->selected_modules()) {
			std::vector<std::pair<Cell *, product_arithmetic::ProductShape>> candidates;
			for (auto cell : module->selected_cells())
				if (auto shape = product_arithmetic::standalone_product(cell); shape && shape->is_narrow())
					candidates.emplace_back(cell, *shape);
			if (candidates.empty())
				continue;
			ModWalker walker(design, module);
			xls_share::Visibility proof(walker);
			std::vector<std::pair<Cell *, product_arithmetic::ProductShape>> accepted;
			for (const auto &[cell, shape] : candidates) {
				auto operands = cell->getPort(ID::A);
				operands.append(cell->getPort(ID::B));
				bool binary = true;
				for (auto bit : operands)
					if (!proof.defined_bit(bit)) {
						binary = false;
						break;
					}
				if (binary)
					accepted.emplace_back(cell, shape);
			}
			std::vector<dadda::Endpoints> endpoints;
			for (const auto &[cell, shape] : accepted) {
				const bool sign = shape.is_signed();
				auto heap = (use_array ? product_arithmetic::array_rows : booth_rows)(module, cell->getPort(ID::A), cell->getPort(ID::B), sign);
				auto [row0, row1] = dadda_rows(module, std::move(heap), use_array, endpoints);
				auto final_add = module->addAdd(NEW_ID, row0, row1, cell->getPort(ID::Y));
				final_add->set_bool_attribute(ID(product_rows16));
				log("PRODUCT_ARITHMETIC_REPLACE %s %s %s16\n", log_id(module), log_id(cell),
				    sign ? "s" : "u");
				module->remove(cell);
				++count;
			}
			dadda::remember(design, module, endpoints);
		}
		log("PRODUCT_ARITHMETIC_PRODUCTS %d\n", count);
		const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("PRODUCT_ARITHMETIC_SECONDS %.9f\n", elapsed);
	}
} ProductArithmeticPass;

PRIVATE_NAMESPACE_END
