#include "kernel/macc.h"
#include "kernel/modtools.h"
#include "kernel/qcsat.h"
#include "booth_kernels.h"

#include <array>
#include <chrono>
#include <deque>
#include <sstream>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

constexpr int width = 64;
constexpr std::array<int, 5> targets{9, 6, 4, 3, 2};
enum Form { Signed32, Unsigned32, Signed33 };

struct BoothSpec {
	const char *name;
	const char *word;
	const char *module;
};
constexpr std::array<BoothSpec, 3> booth{{
	{"s32", s32, "\\booth32"}, {"u32", u32, "\\booth32"}, {"s33", s33, "\\booth33"}
}};

struct CounterPlan {
	int full, half, spare;
};
using Columns = std::array<std::vector<SigBit>, width>;
using Schedule = std::array<std::array<CounterPlan, width>, targets.size()>;

Schedule plan_counters(const Columns &columns)
{
	std::array<int, width> heights;
	for (int col = 0; col < width; ++col)
		heights[col] = GetSize(columns[col]);

	Schedule schedule;
	for (int stage = 0; stage < GetSize(targets); ++stage) {
		int incoming = 0;
		for (int col = 0; col < width; ++col) {
			int height = heights[col];
			int excess = std::max(0, height + incoming - targets[stage]);
			int full = excess / 2, half = excess % 2;
			int spare = height - 3 * full - 2 * half;
			log_assert(spare >= 0);
			schedule[stage][col] = {full, half, spare};
			heights[col] = spare + incoming + full + half;
			incoming = full + half;
		}
	}
	return schedule;
}

struct LiteralRoute {
	int stage;
	bool half;
};

std::array<std::optional<LiteralRoute>, width> route_literals(const Columns &columns, const Schedule &schedule)
{
	std::array<std::optional<LiteralRoute>, width> routes;
	for (int col = 0; col < width; ++col) {
		const auto &dots = columns[col];
		if (std::find(dots.begin(), dots.end(), State::S1) == dots.end())
			continue;
		// Prefer the earliest half counter reachable while the literal can be spared.
		for (int stage = 0; stage < GetSize(schedule); ++stage) {
			const auto &plan = schedule[stage][col];
			if (plan.half) {
				routes[col] = LiteralRoute{stage, true};
				break;
			}
			if (plan.full && !routes[col])
				routes[col] = LiteralRoute{stage, false};
			if (!plan.spare)
				break;
		}
		log_assert(routes[col].has_value());
	}
	return routes;
}

void observe_arithmetic(Module *module)
{
	// Keep the same arithmetic outputs and observation cuts during techmap/opt.
	// Only the actual product cone is copied into the caller.
	int index = 0;
	for (auto cell : module->cells()) {
		if (!cell->type.in(ID($fa), ID($alu)))
			continue;
		for (const auto &port : cell->connections()) {
			auto name = stringf("\\proof_%03d_%s", index, log_id(port.first));
			auto wire = module->addWire(name, GetSize(port.second));
			wire->set_bool_attribute(ID::keep);
			module->connect(wire, port.second);
		}
		++index;
	}
}

void replace_accumulator(Module *module)
{
	SigSpec product = module->wire(ID(p));
	Cell *accumulator = nullptr;
	for (auto cell : module->cells())
		if (cell->type == ID($macc_v2) && cell->getPort(ID::Y) == product) {
			log_assert(!accumulator);
			accumulator = cell;
		}
	log_assert(accumulator);
	Macc macc;
	macc.from_cell(accumulator);
	module->remove(accumulator);

	Columns columns;
	for (const auto &term : macc.terms) {
		log_assert(term.in_b.empty() && !term.is_signed && !term.do_subtract && GetSize(term.in_a) <= width);
		for (int col = 0; col < GetSize(term.in_a); ++col)
			if (term.in_a[col] != State::S0)
				columns[col].push_back(term.in_a[col]);
	}
	auto schedule = plan_counters(columns);
	auto routes = route_literals(columns, schedule);

	for (int stage = 0; stage < GetSize(schedule); ++stage) {
		Columns next;
		for (int col = 0; col < width; ++col) {
			auto plan = schedule[stage][col];
			std::vector<SigBit> dots;
			int literals = 0, consumed = 0;
			for (auto bit : columns[col])
				if (bit == State::S1)
					++literals;
				else
					dots.push_back(bit);
			std::vector<SigBit> sums;
			for (bool half : {false, true}) {
				int count = half ? plan.half : plan.full;
				for (int index = 0; index < count; ++index) {
					bool use_literal = index == 0 && routes[col] &&
						routes[col]->stage == stage && routes[col]->half == half;
					int arity = half ? 2 : 3;
					int take = arity - use_literal;
					std::array<SigBit, 3> input{State::S0, State::S0, State::S0};
					log_assert(consumed + take <= GetSize(dots));
					for (int in = 0; in < take; ++in)
						input[in] = dots[consumed++];
					if (use_literal) {
						log_assert(literals > 0);
						input[take] = State::S1;
						--literals;
					}
					auto name = stringf("\\dadda_stage_%02d_col_%02d_%s_%02d", stage + 1,
									col, half ? "ha" : "fa", index);
					SigBit sum(module->addWire(name + "_sum"));
					SigBit carry(module->addWire(name + "_carry"));
					module->addFa(name, input[0], input[1], input[2], carry, sum);
					sums.push_back(sum);
					if (col + 1 < width)
						next[col + 1].push_back(carry);
				}
			}
			// A stage consumes only its old dots. The next level starts with
			// spare dots and sums, followed by the preceding column's carries.
			std::vector<SigBit> result(dots.begin() + consumed, dots.end());
			result.insert(result.end(), literals, State::S1);
			result.insert(result.end(), sums.begin(), sums.end());
			result.insert(result.end(), next[col].begin(), next[col].end());
			next[col] = std::move(result);
		}
		columns = std::move(next);
	}

	SigSpec a, b;
	for (auto &column : columns) {
		log_assert(GetSize(column) <= 2);
		column.resize(2, State::S0);
		a.append(column[0]);
		b.append(column[1]);
	}
	auto cpa = module->addCell(ID(dadda_cpa), ID($alu));
	cpa->setParam(ID::A_SIGNED, false);
	cpa->setParam(ID::B_SIGNED, false);
	cpa->setParam(ID::A_WIDTH, width);
	cpa->setParam(ID::B_WIDTH, width);
	cpa->setParam(ID::Y_WIDTH, width);
	cpa->setPort(ID::A, a);
	cpa->setPort(ID::B, b);
	cpa->setPort(ID::BI, State::S0);
	cpa->setPort(ID::CI, State::S0);
	cpa->setPort(ID::X, module->addWire(ID(dadda_cpa_x), width));
	cpa->setPort(ID::Y, product);
	cpa->setPort(ID::CO, module->addWire(ID(dadda_cpa_co), width));
}

bool value(const Cell *cell, IdString param, int expected)
{
	const auto found = cell->parameters.find(param);
	return found != cell->parameters.end() && found->second == Const(expected, GetSize(found->second))
		&& found->second.as_int(false) == expected;
}

std::optional<Form> product_form(Cell *cell)
{
	if (!cell->type.in(ID($mul), ID($macc_v2)) || cell->get_bool_attribute(ID::keep))
		return std::nullopt;
	const bool macc = cell->type == ID($macc_v2);
	if (GetSize(cell->connections()) != (macc ? 4 : 3) || !cell->hasPort(ID::A) ||
	    !cell->hasPort(ID::B) || !cell->hasPort(ID::Y) ||
	    !cell->input(ID::A) || !cell->input(ID::B) || !cell->output(ID::Y))
		return std::nullopt;
	const int a = GetSize(cell->getPort(ID::A)), b = GetSize(cell->getPort(ID::B));
	const bool sign = value(cell, ID::A_SIGNED, 1) && value(cell, ID::B_SIGNED, 1);
	if ((!sign && !(value(cell, ID::A_SIGNED, 0) && value(cell, ID::B_SIGNED, 0))) ||
	    a != b || !(a == 32 || (a == 33 && sign)) || GetSize(cell->getPort(ID::Y)) != width ||
	    !value(cell, ID::Y_WIDTH, width))
		return std::nullopt;
	if (macc) {
		if (!cell->hasPort(ID::C) || !cell->input(ID::C) || !cell->getPort(ID::C).empty() ||
		    !value(cell, ID::NPRODUCTS, 1) || !value(cell, ID::NADDENDS, 0) ||
		    !value(cell, ID::PRODUCT_NEGATED, 0) ||
		    !value(cell, ID::A_WIDTHS, a) || !value(cell, ID::B_WIDTHS, b))
			return std::nullopt;
	} else if (!value(cell, ID::A_WIDTH, a) || !value(cell, ID::B_WIDTH, b)) {
		return std::nullopt;
	}
	return a == 33 ? Signed33 : sign ? Signed32 : Unsigned32;
}

bool sole_output(const ModWalker &graph, Cell *cell, IdString pin, SigSpec bits)
{
	bits = graph.sigmap(bits);
	pool<SigBit> unique;
	for (int i = 0; i < GetSize(bits); ++i) {
		auto bit = bits[i];
		auto drivers = graph.signal_drivers.find(bit);
		if (!bit.wire || graph.signal_inputs.count(bit) || !unique.insert(bit).second ||
		    drivers == graph.signal_drivers.end() || GetSize(drivers->second) != 1 ||
		    !drivers->second.count(ModWalker::PortBit(cell, pin, i)))
			return false;
	}
	return true;
}

pool<SigBit> output_cone(const ModWalker &graph, const pool<SigBit> &roots, pool<Cell *> &cone)
{
	pool<SigBit> bits = roots;
	std::vector<SigBit> todo(roots.begin(), roots.end());
	while (!todo.empty()) {
		auto bit = todo.back();
		todo.pop_back();
		auto drivers = graph.signal_drivers.find(bit);
		if (drivers == graph.signal_drivers.end())
			continue;
		for (const auto &driver : drivers->second) {
			if (!cone.insert(driver.cell).second)
				continue;
			auto inputs = graph.cell_inputs.find(driver.cell);
			if (inputs != graph.cell_inputs.end())
				for (auto input : inputs->second)
					if (bits.insert(input).second)
						todo.push_back(input);
		}
	}
	return bits;
}

bool binary_total(IdString type)
{
	return type.in(ID($not), ID($pos), ID($neg), ID($and), ID($or), ID($xor), ID($xnor),
		ID($logic_not), ID($logic_and), ID($logic_or), ID($reduce_and), ID($reduce_or),
		ID($reduce_xor), ID($reduce_xnor), ID($reduce_bool), ID($lt), ID($le), ID($eq),
		ID($ne), ID($eqx), ID($nex), ID($ge), ID($gt), ID($shl), ID($shr), ID($sshl),
		ID($sshr), ID($add), ID($sub), ID($mul), ID($macc), ID($macc_v2), ID($alu),
		ID($fa), ID($lcu), ID($mux), ID($pmux), ID($bwmux), ID($bmux), ID($slice),
		ID($concat), ID($_AND_), ID($_OR_), ID($_XOR_), ID($_NOT_), ID($_MUX_));
}

bool disjoint_selects(ModWalker &graph, const pool<Cell *> &known_cells, SigSpec select)
{
	// Encode only proven two-state drivers in the select cone. A skipped
	// driver is a free variable. No RTLIL attribute supplies a SAT premise.
	ezSatPtr solver;
	SatGen sat(solver.get(), &graph.sigmap);
	pool<Cell *> imported;
	std::vector<SigBit> todo = select;
	while (!todo.empty()) {
		auto bit = todo.back();
		todo.pop_back();
		auto drivers = graph.signal_drivers.find(bit);
		if (drivers == graph.signal_drivers.end() || GetSize(drivers->second) != 1)
			continue;
		auto cell = drivers->second.begin()->cell;
		if (!known_cells.count(cell) || QuickConeSat::cell_complexity(cell) > 2 ||
		    !imported.insert(cell).second || !sat.importCell(cell))
			continue;
		auto inputs = graph.cell_inputs.find(cell);
		if (inputs != graph.cell_inputs.end())
			todo.insert(todo.end(), inputs->second.begin(), inputs->second.end());
	}
	int any = ezSAT::CONST_FALSE;
	for (int guard : sat.importSigSpec(select)) {
		if (solver->solve(solver->AND(any, guard)))
			return false;
		any = solver->OR(any, guard);
	}
	return true;
}

bool is_known(const pool<SigBit> &known, const SigSpec &bits)
{
	for (auto bit : bits)
		if (!known.count(bit))
			return false;
	return true;
}

pool<SigBit> defined_bits(ModWalker &graph)
{
	pool<SigBit> known{State::S0, State::S1};
	for (auto bit : graph.signal_inputs)
		if (!graph.signal_drivers.count(bit))
			known.insert(bit);

	dict<SigBit, std::vector<Cell *>> wake;
	dict<Cell *, int> waiting;
	std::deque<Cell *> ready;
	for (auto cell : graph.module->cells()) {
		if (!binary_total(cell->type))
			continue;
		pool<SigBit> missing;
		if (cell->type == ID($mux) &&
		    graph.sigmap(cell->getPort(ID::S)).is_fully_const() &&
		    graph.sigmap(cell->getPort(ID::S)).is_fully_def()) {
			auto select = graph.sigmap(cell->getPort(ID::S)).as_const().as_bool();
			for (auto bit : graph.sigmap(cell->getPort(select ? ID::B : ID::A)))
				if (!known.count(bit))
					missing.insert(bit);
		} else {
			for (const auto &port : cell->connections())
				if (cell->input(port.first))
					for (auto bit : graph.sigmap(port.second))
						if (!known.count(bit))
							missing.insert(bit);
		}
		if (missing.empty())
			ready.push_back(cell);
		waiting[cell] = GetSize(missing);
		for (auto bit : missing)
			wake[bit].push_back(cell);
	}

	pool<Cell *> known_cells;
	while (!ready.empty()) {
		auto cell = ready.front();
		ready.pop_front();
		if (cell->type == ID($pmux) &&
		    !disjoint_selects(graph, known_cells, graph.sigmap(cell->getPort(ID::S))))
			continue;
		bool all_unique = true;
		for (const auto &port : cell->connections())
			if (cell->output(port.first) && !sole_output(graph, cell, port.first, port.second))
				all_unique = false;
		if (!all_unique)
			continue;
		// A constant mux may bypass an undefined unused input. Keep it
		// out of the SAT model unless every actual input is already binary.
		bool all_inputs = true;
		for (const auto &port : cell->connections())
			if (cell->input(port.first) && !is_known(known, graph.sigmap(port.second)))
				all_inputs = false;
		if (all_inputs)
			known_cells.insert(cell);
		auto outputs = graph.cell_outputs.find(cell);
		if (outputs != graph.cell_outputs.end())
			for (auto bit : outputs->second)
				if (known.insert(bit).second && wake.count(bit))
					for (auto user : wake.at(bit))
						if (--waiting.at(user) == 0)
							ready.push_back(user);
	}
	return known;
}

struct Kernel {
	Design design;
	Module *module;
	std::array<SigSpec, 3> ports;
	std::vector<Cell *> cells;
	std::vector<SigBit> internal;
	SigMap aliases;

	Kernel(Form form, const std::string &dump_prefix)
	{
		auto spec = booth[form];
		std::istringstream source(spec.word);
		Frontend::frontend_call(&design, &source, "booth.il", "rtlil");
		module = design.module(spec.module);
		replace_accumulator(module);
		observe_arithmetic(module);
		if (!dump_prefix.empty())
			Pass::call(&design, {"write_json", dump_prefix + "_" + spec.name + "_word.json"});
		Pass::call(&design, "techmap; opt; check -assert");
		if (!dump_prefix.empty())
			Pass::call(&design, {"write_json", dump_prefix + "_" + spec.name + "_bits.json"});

		ModWalker graph(&design, module);
		aliases = graph.sigmap;
		ports = {aliases(module->wire(ID(x))), aliases(module->wire(ID(b))), aliases(module->wire(ID(p)))};
		pool<SigBit> roots;
		for (auto bit : ports[2])
			roots.insert(bit);
		pool<Cell *> live;
		output_cone(graph, roots, live);
		cells.assign(live.begin(), live.end());
		std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name.str() < b->name.str(); });
		for (auto cell : cells) {
			log_assert(cell->type.in(ID($_AND_), ID($_OR_), ID($_XOR_), ID($_NOT_)));
			auto out = aliases(cell->getPort(ID::Y));
			log_assert(GetSize(out) == 1 && sole_output(graph, cell, ID::Y, out));
			if (!roots.count(out[0]))
				internal.push_back(out[0]);
			else
				roots.erase(out[0]);
		}
		log_assert(roots.empty());
	}

	void insert(Module *target, Cell *product, int index) const
	{
		auto bank = stringf("$booth_dadda$%d$", index);
		auto wire = target->addWire(target->uniquify(bank), GetSize(internal));
		dict<SigBit, SigBit> binding;
		std::array<IdString, 3> pins{ID::A, ID::B, ID::Y};
		for (int pin = 0; pin < GetSize(pins); ++pin) {
			const auto &port = product->getPort(pins[pin]);
			for (int i = 0; i < GetSize(port); ++i)
				binding[ports[pin][i]] = port[i];
		}
		for (int i = 0; i < GetSize(internal); ++i)
			binding[internal[i]] = SigBit(wire, i);
		for (int i = 0; i < GetSize(cells); ++i) {
			auto source = cells[i];
			auto cell = target->addCell(target->uniquify(bank + std::to_string(i)), source->type);
			for (const auto &port : source->connections()) {
				SigSpec bound;
				for (auto bit : aliases(port.second))
					bound.append(bit.wire ? binding.at(bit) : bit);
				cell->setPort(port.first, bound);
			}
		}
		target->remove(product);
	}
};

struct BoothDaddaPass : Pass {
	BoothDaddaPass() : Pass("booth_dadda", "lower pure wide products with radix-8 Booth and Dadda") {}

	void help() override
	{
		log("\n    booth_dadda [-form s32|u32|s33] [selection]\n\n");
		log("Replace selected, live pure products whose operands are provably binary\n");
		log("for binary module inputs. The limit is the 64-bit output modulo 2^64.\n");
		log("The default covers signed 32x32, unsigned 32x32 and signed 33x33.\n");
		log("Run on a procedural-free word-level design before techmap.\n\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		auto start = std::chrono::steady_clock::now();
		log_header(design, "Executing BOOTH_DADDA pass.\n");
		std::optional<Form> only;
		std::string dump_prefix;
		size_t pos = 1;
		while (pos < args.size()) {
			if (args[pos] == "-form" && pos + 1 < args.size()) {
				const auto &name = args[++pos];
				for (int form = 0; form < GetSize(booth); ++form)
					if (name == booth[form].name)
						only = static_cast<Form>(form);
				if (!only || name != booth[*only].name)
					log_cmd_error("Unknown Booth product form: %s\n", name.c_str());
			} else if (args[pos] == "-dump-kernel" && pos + 1 < args.size()) {
				dump_prefix = args[++pos];
			} else {
				break;
			}
			++pos;
		}
		extra_args(args, pos, design);

		std::array<std::unique_ptr<Kernel>, booth.size()> kernels;
		int replaced = 0;
		for (auto module : design->selected_modules()) {
			if (module->has_processes() || module->has_memories())
				continue;
			std::vector<std::pair<Cell *, Form>> candidates;
			for (auto cell : module->selected_cells())
				if (auto form = product_form(cell); form && (!only || *form == *only))
					candidates.emplace_back(cell, *form);
			if (candidates.empty())
				continue;
			std::sort(candidates.begin(), candidates.end(), [](auto a, auto b) {
				return a.first->name.str() < b.first->name.str();
			});
			ModWalker graph(design, module);
			auto known = defined_bits(graph);
			pool<Cell *> cone;
			output_cone(graph, graph.signal_outputs, cone);
			std::vector<std::pair<Cell *, Form>> accepted;
			for (auto [cell, form] : candidates) {
				if (!cone.count(cell) || !sole_output(graph, cell, ID::Y, cell->getPort(ID::Y)))
					continue;
				auto a = graph.sigmap(cell->getPort(ID::A));
				auto b = graph.sigmap(cell->getPort(ID::B));
				if (is_known(known, a) && is_known(known, b))
					accepted.emplace_back(cell, form);
			}
			int index = 0;
			for (auto [cell, form] : accepted) {
				if (!kernels[form])
					kernels[form] = std::make_unique<Kernel>(form, dump_prefix);
				log("BOOTH_DADDA_REPLACE %s %s %s\n", log_id(module->name), log_id(cell->name),
				    booth[form].name);
				kernels[form]->insert(module, cell, index++);
				++replaced;
			}
		}
		struct rusage usage;
		getrusage(RUSAGE_SELF, &usage);
		double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("BOOTH_DADDA_SECONDS %.6f BOOTH_DADDA_PEAK_KIB %ld PRODUCTS %d\n",
		    elapsed, usage.ru_maxrss, replaced);
	}
} BoothDaddaPass;

PRIVATE_NAMESPACE_END
