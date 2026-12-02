#pragma once
#include "kernel/yosys.h"
#include <array>
#include <iomanip>
#include <sstream>

namespace dadda {

enum Pin { A, B, C, SUM, CARRY, PIN_COUNT };
using Endpoints = std::array<Yosys::SigBit, PIN_COUNT>;

// Carry the candidate through techmap and opt without adding any netlist users.
// Wires removed by those passes invalidate their records. The consumer checks
// the surviving endpoints against the actual scalar gates before pricing a cut.
inline std::string endpoints_key(const Yosys::Module *module)
{
	return "datapath.dadda." + module->name.str();
}

inline void remember(Yosys::Design *design, const Yosys::Module *module, const std::vector<Endpoints> &compressors)
{
	if (compressors.empty())
		return;
	const auto key = endpoints_key(module);
	std::ostringstream records;
	records << design->scratchpad_get_string(key);
	for (const auto &compressor : compressors) {
		for (const auto &bit : compressor) {
			if (bit.wire)
				records << std::quoted(bit.wire->name.str()) << ' ' << bit.offset << ' ';
			else
				records << std::quoted(std::string{}) << ' ' << int(bit.data) << ' ';
		}
		records << '\n';
	}
	design->scratchpad_set_string(key, records.str());
}

inline std::vector<Endpoints> take(Yosys::Design *design, Yosys::Module *module)
{
	const auto key = endpoints_key(module);
	std::istringstream records(design->scratchpad_get_string(key));
	design->scratchpad_unset(key);
	std::vector<Endpoints> compressors;
	std::string name;
	int offset;
	Endpoints compressor;
	int pin = 0;
	bool present = true;
	while (records >> std::quoted(name) >> offset) {
		if (name.empty()) {
			compressor[pin] = Yosys::State(offset);
		} else if (auto *wire = module->wire(Yosys::IdString(name)); wire && offset < wire->width) {
			compressor[pin] = Yosys::SigBit(wire, offset);
		} else {
			present = false;
		}
		if (++pin == PIN_COUNT) {
			if (present)
				compressors.push_back(compressor);
			pin = 0;
			present = true;
		}
	}
	return compressors;
}

} // namespace dadda
