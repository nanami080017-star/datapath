#pragma once
#include "kernel/yosys.h"
#include <optional>

namespace product_arithmetic {

constexpr int operand_width = 16;
constexpr int width = 2 * operand_width;
constexpr int wide_booth_result_width = 64;

struct ProductShape {
	int a_width, b_width, result_width;
	bool a_signed, b_signed;

	constexpr bool is_signed() const { return a_signed && b_signed; }
	constexpr bool is_narrow() const { return a_width == operand_width && b_width == operand_width && result_width == width; }
	constexpr bool is_wide_booth() const
	{
		return a_width == b_width && a_signed == b_signed && result_width == wide_booth_result_width &&
		       (a_width == 32 || (a_width == 33 && is_signed()));
	}
};

inline bool parameter_is(const Yosys::Cell *cell, Yosys::IdString name, int value)
{
	using namespace Yosys;
	const auto param = cell->parameters.find(name);
	return param != cell->parameters.end() && param->second.as_int(false) == value &&
	       param->second == Const(value, GetSize(param->second));
}

inline std::optional<ProductShape> standalone_product(const Yosys::Cell *cell)
{
	using namespace Yosys;
	if (!cell->type.in(ID($mul), ID($macc_v2)) || cell->get_bool_attribute(ID::keep))
		return std::nullopt;
	const bool macc = cell->type == ID($macc_v2);
	if (GetSize(cell->connections()) != (macc ? 4 : 3) || !cell->hasPort(ID::A) ||
	    !cell->hasPort(ID::B) || !cell->hasPort(ID::Y) ||
	    !cell->input(ID::A) || !cell->input(ID::B) || !cell->output(ID::Y))
		return std::nullopt;
	const bool a_signed = parameter_is(cell, ID::A_SIGNED, 1);
	const bool b_signed = parameter_is(cell, ID::B_SIGNED, 1);
	const ProductShape shape{GetSize(cell->getPort(ID::A)), GetSize(cell->getPort(ID::B)),
	                         GetSize(cell->getPort(ID::Y)), a_signed, b_signed};
	if ((!a_signed && !parameter_is(cell, ID::A_SIGNED, 0)) ||
	    (!b_signed && !parameter_is(cell, ID::B_SIGNED, 0)) ||
	    !parameter_is(cell, ID::Y_WIDTH, shape.result_width))
		return std::nullopt;
	if (macc) {
		if (!cell->hasPort(ID::C) || !cell->input(ID::C) || !cell->getPort(ID::C).empty() ||
		    !parameter_is(cell, ID::NPRODUCTS, 1) || !parameter_is(cell, ID::NADDENDS, 0) ||
		    !parameter_is(cell, ID::PRODUCT_NEGATED, 0) ||
		    !parameter_is(cell, ID::A_WIDTHS, shape.a_width) || !parameter_is(cell, ID::B_WIDTHS, shape.b_width))
			return std::nullopt;
	} else if (!parameter_is(cell, ID::A_WIDTH, shape.a_width) || !parameter_is(cell, ID::B_WIDTH, shape.b_width)) {
		return std::nullopt;
	}
	return shape;
}

inline bool pure_product16(Yosys::Cell *cell)
{
	const auto shape = standalone_product(cell);
	return shape && shape->is_narrow();
}

} // namespace product_arithmetic
