#include "kernel/macc.h"
#include "kernel/modtools.h"
#include "kernel/qcsat.h"
#include "booth_kernels.h"
#include "compressor_endpoints.h"
#include "product_arithmetic/dadda_plan.h"
#include "product_arithmetic/product_shape.h"

#include <array>
#include <chrono>
#include <deque>
#include <sstream>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

constexpr int width = product_arithmetic::wide_booth_result_width;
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

using Columns = std::array<std::vector<SigBit>, width>;
using Schedule = std::array<std::array<dadda::CounterPlan, width>, targets.size()>;

Schedule plan_counters(const Columns &columns)
{
	std::array<int, width> heights;
	for (int col = 0; col < width; ++col)
		heights[col] = GetSize(columns[col]);

	Schedule schedule;
	for (int stage = 0; stage < GetSize(targets); ++stage) {
		int incoming = 0;
		for (int col = 0; col < width; ++col) {
			auto [full, half, spare] = dadda::plan_column(heights[col], incoming, targets[stage]);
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

std::vector<dadda::Endpoints> observe_arithmetic(Module *module)
{
	// Keep the same arithmetic outputs and observation cuts during techmap/opt.
	// Only the actual product cone is copied into the caller.
	const std::array<IdString, dadda::PIN_COUNT> pins{ID::A, ID::B, ID::C, ID::Y, ID::X};
	std::vector<dadda::Endpoints> compressors;
	int index = 0;
	for (auto cell : module->cells()) {
		if (!cell->type.in(ID($fa), ID($alu)))
			continue;
		dadda::Endpoints endpoints;
		for (const auto &port : cell->connections()) {
			auto name = stringf("\\proof_%03d_%s", index, log_id(port.first));
			auto wire = module->addWire(name, GetSize(port.second));
			wire->set_bool_attribute(ID::keep);
			module->connect(wire, port.second);
			if (cell->type == ID($fa))
				endpoints[std::find(pins.begin(), pins.end(), port.first) - pins.begin()] = SigBit(wire);
		}
		if (cell->type == ID($fa))
			compressors.push_back(endpoints);
		++index;
	}
	return compressors;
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

using product_arithmetic::ProductShape;

std::optional<Form> product_form(const ProductShape &shape, bool include_narrow)
{
	if (include_narrow && shape.is_narrow() && shape.a_signed == shape.b_signed)
		return shape.is_signed() ? Signed32 : Unsigned32;
	if (!shape.is_wide_booth())
		return std::nullopt;
	return shape.a_width == 33 ? Signed33 : shape.is_signed() ? Signed32 : Unsigned32;
}

struct Product {
	Cell *cell;
	ProductShape shape;
	Form form;
};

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

bool compressor_in_cone(const dadda::Endpoints &endpoints, const pool<SigBit> &bits)
{
	// Optimization can preserve a result as an alias while dropping an
	// original input. Only carry records whose full cut can be bound.
	return endpoints[dadda::SUM].wire && endpoints[dadda::CARRY].wire &&
	       std::all_of(endpoints.begin(), endpoints.end(), [&](SigBit bit) { return !bit.wire || bits.count(bit); });
}

struct Kernel {
	Design design;
	Module *module;
	std::array<SigSpec, 3> ports;
	std::vector<Cell *> cells;
	std::vector<SigBit> internal;
	std::vector<dadda::Endpoints> compressors;
	pool<Cell *> low_cells;
	pool<SigBit> low_bits;
	SigMap aliases;

	explicit Kernel(Form form, bool include_narrow)
	{
		auto spec = booth[form];
		std::istringstream source(spec.word);
		Frontend::frontend_call(&design, &source, "booth.il", "rtlil");
		module = design.module(spec.module);
		replace_accumulator(module);
		compressors = observe_arithmetic(module);
		Pass::call(&design, "techmap; opt; check -assert");

		ModWalker graph(&design, module);
		aliases = graph.sigmap;
		ports = {aliases(module->wire(ID(x))), aliases(module->wire(ID(b))), aliases(module->wire(ID(p)))};
		pool<SigBit> roots;
		for (auto bit : ports[2])
			roots.insert(bit);
		if (include_narrow && form != Signed33) {
			pool<SigBit> low_roots;
			for (auto bit : ports[2].extract(0, product_arithmetic::width))
				low_roots.insert(bit);
			low_bits = output_cone(graph, low_roots, low_cells);
		}
		pool<Cell *> live;
		const auto live_bits = output_cone(graph, roots, live);
		for (auto &compressor : compressors)
			for (auto &bit : compressor)
				bit = aliases(bit);
		compressors.erase(std::remove_if(compressors.begin(), compressors.end(), [&](const dadda::Endpoints &ends) {
			return !compressor_in_cone(ends, live_bits);
		}), compressors.end());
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

	void insert(Module *target, const Product &product, int index, std::vector<dadda::Endpoints> &endpoints) const
	{
		auto bank = stringf("$booth_dadda$%d$", index);
		auto wire = target->addWire(target->uniquify(bank), GetSize(internal));
		dict<SigBit, SigBit> binding;
		const std::array<IdString, 2> pins{ID::A, ID::B};
		for (int pin = 0; pin < GetSize(pins); ++pin) {
			auto port = product.cell->getPort(pins[pin]);
			port.extend_u0(GetSize(ports[pin]), product.shape.is_signed());
			for (int i = 0; i < GetSize(port); ++i)
				binding[ports[pin][i]] = port[i];
		}
		const auto &result = product.cell->getPort(ID::Y);
		for (int i = 0; i < GetSize(result); ++i)
			binding[ports[2][i]] = result[i];
		for (int i = 0; i < GetSize(internal); ++i)
			binding[internal[i]] = SigBit(wire, i);
		auto bound_bit = [&](SigBit bit) { return bit.wire ? binding.at(bit) : bit; };

		const bool narrow = product.shape.is_narrow();
		for (int i = 0; i < GetSize(cells); ++i) {
			auto source = cells[i];
			if (narrow && !low_cells.count(source))
				continue;
			auto cell = target->addCell(target->uniquify(bank + std::to_string(i)), source->type);
			for (const auto &port : source->connections()) {
				SigSpec bound;
				for (auto bit : aliases(port.second))
					bound.append(bound_bit(bit));
				cell->setPort(port.first, bound);
			}
		}
		for (auto compressor : compressors) {
			if (narrow && !compressor_in_cone(compressor, low_bits))
				continue;
			for (auto &bit : compressor)
				bit = bound_bit(bit);
			endpoints.push_back(compressor);
		}
		target->remove(product.cell);
	}
};

struct BoothDaddaPass : Pass {
	BoothDaddaPass() : Pass("booth_dadda", "lower pure wide products with radix-8 Booth and Dadda") {}

	void help() override
	{
		log("\n    booth_dadda [-narrow] [selection]\n\n");
		log("Replace selected, live pure products whose operands are provably binary\n");
		log("for binary module inputs. The limit is the 64-bit output modulo 2^64.\n");
		log("The default covers signed 32x32, unsigned 32x32 and signed 33x33.\n");
		log("-narrow also lowers 16x16 products to the low 32 bits of the 32x32 kernel.\n");
		log("Run on a procedural-free word-level design before techmap.\n\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		auto start = std::chrono::steady_clock::now();
		log_header(design, "Executing BOOTH_DADDA pass.\n");
		const bool include_narrow = args.size() > 1 && args[1] == "-narrow";
		extra_args(args, include_narrow ? 2 : 1, design);

		std::array<std::unique_ptr<Kernel>, booth.size()> kernels;
		int replaced = 0;
		for (auto module : design->selected_modules()) {
			if (module->has_processes() || module->has_memories())
				continue;
			std::vector<Product> candidates;
			for (auto cell : module->selected_cells()) {
				auto shape = product_arithmetic::standalone_product(cell);
				if (shape)
					if (auto form = product_form(*shape, include_narrow))
						candidates.push_back({cell, *shape, *form});
			}
			if (candidates.empty())
				continue;
			std::sort(candidates.begin(), candidates.end(), [](const Product &a, const Product &b) {
				return a.cell->name.str() < b.cell->name.str();
			});
			ModWalker graph(design, module);
			auto known = defined_bits(graph);
			pool<Cell *> cone;
			output_cone(graph, graph.signal_outputs, cone);
			std::vector<Product> accepted;
			for (const auto &product : candidates) {
				auto *cell = product.cell;
				if (!cone.count(cell) || !sole_output(graph, cell, ID::Y, cell->getPort(ID::Y)))
					continue;
				auto a = graph.sigmap(cell->getPort(ID::A));
				auto b = graph.sigmap(cell->getPort(ID::B));
				if (is_known(known, a) && is_known(known, b))
					accepted.push_back(product);
			}
			int index = 0;
			std::vector<dadda::Endpoints> endpoints;
			for (const auto &product : accepted) {
				const auto form = product.form;
				if (!kernels[form])
					kernels[form] = std::make_unique<Kernel>(form, include_narrow);
				const char *kind = product.shape.is_narrow() ? (product.shape.is_signed() ? "s16" : "u16") : booth[form].name;
				log("BOOTH_DADDA_REPLACE %s %s %s\n", log_id(module->name), log_id(product.cell->name), kind);
				kernels[form]->insert(module, product, index++, endpoints);
				++replaced;
			}
			dadda::remember(design, module, endpoints);
		}
		struct rusage usage;
		getrusage(RUSAGE_SELF, &usage);
		double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("BOOTH_DADDA_SECONDS %.6f BOOTH_DADDA_PEAK_KIB %ld PRODUCTS %d\n",
		    elapsed, usage.ru_maxrss, replaced);
	}
} BoothDaddaPass;

PRIVATE_NAMESPACE_END
