#pragma once

#include "product_shape.h"
#include "../current/area_model.h"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <vector>

namespace product_arithmetic {

using Area = std::int64_t;
enum class Narrow { Radix8, Radix4, Array };
enum class Kernel { Generic, NarrowRadix8, NarrowRadix4, NarrowArray, WideRadix8 };

inline Kernel product_kernel(const ProductShape &shape, Narrow narrow)
{
	if (shape.is_wide_booth())
		return Kernel::WideRadix8;
	if (shape.is_narrow())
		return narrow == Narrow::Array ? Kernel::NarrowArray :
		       narrow == Narrow::Radix4 ? Kernel::NarrowRadix4 : Kernel::NarrowRadix8;
	return Kernel::Generic;
}

struct ProductPrice {
	Area area;
	Kernel kernel;
};

// The physical quote uses 1e-6 GSCL45nm area units, including row selection,
// live compressed columns and a carry-propagate estimate. It predicts a
// feasible kernel from the packed shape and standalone status.
class ProductPrices {
	using Key = std::tuple<int, int, int, bool, Kernel>;
	Yosys::dict<Key, Area> table;

	static constexpr Area fa_area = 8916700, ha_area = 4693000;
	static constexpr Area aoi22_area = 3285100, nand2_area = 1877200;

public:
	ProductPrice operator()(int a, int b, int y, bool sign, Narrow narrow, bool standalone = true)
	{
		a = std::min(a, y);
		b = std::min(b, y);
		y = std::min(y, a + b);
		if (a > b)
			std::swap(a, b);
		const ProductShape packed{a, b, y, sign, sign};
		Kernel kernel = standalone ? product_kernel(packed, narrow) : Kernel::Generic;
		auto [entry, fresh] = table.emplace(Key{a, b, y, sign, kernel}, 0);
		if (fresh)
			entry->second = cost(a, b, y, sign, kernel);
		return {entry->second, kernel};
	}

private:
	static Area cost(int a, int b, int y, bool sign, Kernel kind)
	{
		using namespace xls_share::characterized;
		std::vector<int> heap(y);
		Area area = 0;
		std::uint64_t correction = 0;
		if (kind == Kernel::WideRadix8 || kind == Kernel::NarrowRadix8) {
			int digits = a + 2;
			area += a * fa_area;
			if (kind == Kernel::WideRadix8) {
				correction = sign ? UINT64_C(0x6db6db6e00000000) : UINT64_C(0xdb6db6dc00000000);
			} else {
				for (int shift = 0; shift < b; shift += 3)
					if (sign || shift + 2 < b)
						correction -= UINT64_C(1) << (shift + digits - sign);
			}
			for (int shift = 0; shift < b; shift += 3) {
				bool negative = sign || shift + 2 < b;
				int n = std::min(y - shift, digits + (!sign && negative));
				for (int i = 0; i < n; ++i)
					++heap[shift + i];
				if (negative)
					++heap[shift];
				// Two magnitude terms fit an AOI22 cut. Four fit two
				// AOI22 cuts followed by NAND2. This is the implemented
				// radix-8 row selector, not a tree of discrete AND/ORs.
				constexpr Area magnitude[] = {
					0, and2, aoi22_area + inv, aoi22_area + 2 * nand2_area,
					2 * aoi22_area + nand2_area,
				};
				area += 4 * xor2 + 7 * and2;
				for (int bit = 0; bit < std::min(n, digits); ++bit) {
					int terms = int(sign || bit < a) + int(bit > 0 && (sign || bit <= a))
					          + 1 + int(bit > 1);
					area += magnitude[terms] + (negative ? xor2 : 0);
				}
				if (negative && !sign && n > digits)
					area += inv;
			}
		} else if (kind == Kernel::NarrowRadix4) {
			for (int shift = 0; shift < b; shift += 2) {
				int high = a + !sign;
				++heap[shift];
				for (int j = 0; j <= high; ++j)
					++heap[shift + j];
				correction -= UINT64_C(1) << (shift + high);
				area += 2 * xor2 + inv + and2 + (and2 + xor2)
				        + high * (aoi22_area + inv + xor2) + inv;
			}
			if (!sign)
				for (int i = 0; i < a; ++i) {
					++heap[b + i];
					area += and2;
				}
		} else {
			for (int i = 0; i < a; ++i)
				for (int j = 0; j < b && i + j < y; ++j) {
					++heap[i + j];
					area += and2;
				}
			if (sign) {
				std::vector<int> offset(y + 1);
				for (int bit : {a - 1, b - 1, a + b - 1})
					if (bit < y)
						++offset[bit];
				for (int bit = 0; bit < y; ++bit) {
					heap[bit] += offset[bit] % 2;
					offset[bit + 1] += offset[bit] / 2;
				}
			}
		}
		if (correction != 0)
			for (int bit = 0; bit < y; ++bit)
				heap[bit] += (correction >> bit) & 1;

		std::vector<int> targets{2};
		while (targets.back() < *std::max_element(heap.begin(), heap.end()))
			targets.push_back(3 * targets.back() / 2);
		for (int stage = int(targets.size()) - 2; stage >= 0; --stage) {
			int carry = 0;
			for (int &dots : heap) {
				int excess = std::max(0, dots + carry - targets[stage]);
				int full = excess / 2, half = excess % 2;
				dots += carry - 2 * full - half;
				carry = full + half;
				area += full * fa_area + half * ha_area;
			}
		}
		bool carry = false;
		for (int dots : heap) {
			int inputs = dots + carry;
			area += inputs == 3 ? fa_area : inputs == 2 ? ha_area : 0;
			carry = inputs >= 2;
		}
		return area;
	}
};

} // namespace product_arithmetic
