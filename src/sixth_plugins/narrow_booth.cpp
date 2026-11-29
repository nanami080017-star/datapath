#include "kernel/yosys.h"

#include <chrono>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

constexpr int original_operand_width = 16;
constexpr int booth_operand_width = 32;
constexpr int original_result_width = 32;
constexpr int booth_result_width = 64;

bool param_is(const Cell *cell, IdString param, int expected)
{
	const auto found = cell->parameters.find(param);
	return found != cell->parameters.end() &&
	       found->second == Const(expected, GetSize(found->second)) &&
	       found->second.as_int(false) == expected;
}

bool fits(const Cell *cell)
{
	const bool macc = cell->type == ID($macc_v2);
	if (GetSize(cell->connections()) != (macc ? 4 : 3) ||
	    !cell->hasPort(ID::A) || !cell->hasPort(ID::B) || !cell->hasPort(ID::Y) ||
	    !cell->input(ID::A) || !cell->input(ID::B) || !cell->output(ID::Y))
		return false;
	if (GetSize(cell->getPort(ID::A)) != original_operand_width ||
	    GetSize(cell->getPort(ID::B)) != original_operand_width ||
	    GetSize(cell->getPort(ID::Y)) != original_result_width ||
	    !param_is(cell, ID::Y_WIDTH, original_result_width))
		return false;
	const bool signed_inputs = param_is(cell, ID::A_SIGNED, 1) && param_is(cell, ID::B_SIGNED, 1);
	if (!signed_inputs && !(param_is(cell, ID::A_SIGNED, 0) && param_is(cell, ID::B_SIGNED, 0)))
		return false;
	if (macc)
		return cell->hasPort(ID::C) && cell->input(ID::C) && cell->getPort(ID::C).empty() &&
		       param_is(cell, ID::NPRODUCTS, 1) && param_is(cell, ID::NADDENDS, 0) &&
		       param_is(cell, ID::PRODUCT_NEGATED, 0) &&
		       param_is(cell, ID::A_WIDTHS, original_operand_width) &&
		       param_is(cell, ID::B_WIDTHS, original_operand_width);
	return param_is(cell, ID::A_WIDTH, original_operand_width) &&
	       param_is(cell, ID::B_WIDTH, original_operand_width);
}

void set_widths(Cell *cell, int a, int y)
{
	const bool macc = cell->type == ID($macc_v2);
	auto aw = macc ? ID::A_WIDTHS : ID::A_WIDTH;
	auto bw = macc ? ID::B_WIDTHS : ID::B_WIDTH;
	cell->setParam(aw, Const(a, GetSize(cell->getParam(aw))));
	cell->setParam(bw, Const(a, GetSize(cell->getParam(bw))));
	cell->setParam(ID::Y_WIDTH, Const(y, GetSize(cell->getParam(ID::Y_WIDTH))));
}

void widen(Module *module, Cell *cell)
{
	const bool is_signed = param_is(cell, ID::A_SIGNED, 1);
	for (auto pin : {ID::A, ID::B}) {
		auto operand = cell->getPort(pin);
		const SigBit high = is_signed ? operand[original_operand_width - 1] : SigBit(State::S0);
		for (int bit = original_operand_width; bit < booth_operand_width; ++bit)
			operand.append(high);
		cell->setPort(pin, operand);
	}
	auto result = cell->getPort(ID::Y);
	result.append(module->addWire(module->uniquify("$narrow_booth_high"),
	                              booth_result_width - original_result_width));
	cell->setPort(ID::Y, result);
	set_widths(cell, booth_operand_width, booth_result_width);
	cell->set_bool_attribute(ID(narrow_booth_overlay));
	log("NARROW_BOOTH_CANDIDATE %s %s %s\n", log_id(module->name), log_id(cell->name),
	    is_signed ? "signed" : "unsigned");
}

void restore(Module *module, Cell *cell)
{
	// The existing Booth pass declined this cell. Restore the exact original cut.
	auto high = cell->getPort(ID::Y)[original_result_width].wire;
	for (auto pin : {ID::A, ID::B})
		cell->setPort(pin, cell->getPort(pin).extract(0, original_operand_width));
	cell->setPort(ID::Y, cell->getPort(ID::Y).extract(0, original_result_width));
	set_widths(cell, original_operand_width, original_result_width);
	cell->attributes.erase(ID(narrow_booth_overlay));
	module->remove(pool<Wire *>{high});
	log("NARROW_BOOTH_RESTORE %s %s\n", log_id(module->name), log_id(cell->name));
}

struct NarrowBoothPass : Pass {
	NarrowBoothPass() : Pass("narrow_booth", "expose standalone 16-bit products to Booth lowering") {}

	void execute(std::vector<std::string> args, Design *design) override
	{
		auto start = std::chrono::steady_clock::now();
		const bool prepare = args.size() == 2 && args[1] == "-prepare";
		const bool finish = args.size() == 2 && args[1] == "-finish";
		if (!prepare && !finish)
			log_cmd_error("Expected narrow_booth -prepare or narrow_booth -finish.\n");
		log_header(design, "Executing NARROW_BOOTH pass.\n");
		int candidates = 0, considered = 0, skipped_keep = 0;
		for (auto module : design->selected_modules()) {
			for (auto cell : module->selected_cells()) {
				if (prepare) {
					if (!cell->type.in(ID($mul), ID($macc_v2)))
						continue;
					++considered;
					if (cell->get_bool_attribute(ID::keep)) {
						++skipped_keep;
						continue;
					}
					if (!fits(cell))
						continue;
					widen(module, cell);
					++candidates;
				} else if (cell->get_bool_attribute(ID(narrow_booth_overlay))) {
					restore(module, cell);
					++candidates;
				}
			}
		}
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("NARROW_BOOTH_SECONDS %s %.9f considered=%d affected=%d kept=%d\n",
		    prepare ? "prepare" : "finish", seconds, considered, candidates, skipped_keep);
	}
} NarrowBoothPass;

PRIVATE_NAMESPACE_END
