#pragma once
#include "kernel/yosys.h"
#include <algorithm>

namespace dadda {

struct CounterPlan {
	int full, half, spare;
};

inline CounterPlan plan_column(int height, int incoming, int target)
{
	// Incoming carries contribute to the height bound. Only old dots feed
	// the counters at this stage, reducing height by two or one per counter.
	const int excess = std::max(0, height + incoming - target);
	const int full = excess / 2, half = excess % 2;
	const int spare = height - 3 * full - 2 * half;
	log_assert(spare >= 0);
	return {full, half, spare};
}

} // namespace dadda
