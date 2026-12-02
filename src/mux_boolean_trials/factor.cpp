#include "kernel/sigtools.h"

#include <array>
#include <chrono>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

enum class Op { And, Or, Xor };

struct Literal {
	SigBit bit;
	bool inverted = false;

	bool operator==(const Literal &other) const
	{
		return bit == other.bit && inverted == other.inverted;
	}

	Literal flipped(bool flip = true) const
	{
		if (!flip)
			return *this;
		if (bit == State::S0)
			return {State::S1};
		if (bit == State::S1)
			return {State::S0};
		if (!bit.wire)
			return {State::Sx};
		return {bit, !inverted};
	}
};

struct Arm {
	Op op;
	std::array<Literal, 2> inputs;
	bool inverted;
};

bool decode(IdString type, Arm &arm)
{
	if (type.in(ID($_AND_), ID($_NAND_), ID($_ANDNOT_)))
		arm.op = Op::And;
	else if (type.in(ID($_OR_), ID($_NOR_), ID($_ORNOT_)))
		arm.op = Op::Or;
	else if (type.in(ID($_XOR_), ID($_XNOR_)))
		arm.op = Op::Xor;
	else
		return false;
	arm.inverted ^= type.in(ID($_NAND_), ID($_NOR_), ID($_XNOR_));
	arm.inputs[1].inverted = type.in(ID($_ANDNOT_), ID($_ORNOT_));
	return true;
}

struct Choice {
	Op op;
	bool inverted;
	Literal factor, a, b;
	SigBit select;
};

struct Plan {
	Choice choice;
	std::vector<Cell *> removed;
	int added = 0;
	int saving = 0;
};

struct Counts {
	int muxes = 0, xor_commits = 0, and_or_commits = 0, removed = 0, added = 0;
};

struct Graph {
	struct Driver {
		Cell *cell = nullptr;
		int count = 0;
	};

	Design *design;
	Module *module;
	SigMap canonical;
	dict<SigBit, int> reads;
	dict<SigBit, Driver> drivers;
	dict<SigBit, pool<Cell *>> inverters;
	pool<SigBit> inputs;

	Graph(Design *design, Module *module)
		: design(design), module(module), canonical(module)
	{
		for (auto *wire : module->wires()) {
			bool keep = wire->get_bool_attribute(ID::keep);
			if (!wire->port_input && !wire->port_output && !keep)
				continue;
			for (auto bit : canonical(wire)) {
				if (!bit.wire)
					continue;
				if (wire->port_input)
					inputs.insert(bit);
				if (wire->port_output || keep)
					++reads[bit];
			}
		}
		for (auto *cell : module->cells())
			record(cell);
	}

	SigBit port(Cell *cell, IdString name) const
	{
		return canonical(cell->getPort(name).as_bit());
	}

	Cell *source(SigBit bit) const
	{
		auto it = drivers.find(bit);
		if (it == drivers.end() || it->second.count != 1 || inputs.count(bit))
			return nullptr;
		return it->second.cell;
	}

	void record(Cell *cell)
	{
		for (const auto &[name, signal] : cell->connections()) {
			auto direction = cell->port_dir(name);
			for (auto bit : canonical(signal)) {
				if (!bit.wire)
					continue;
				// Unknown or bidirectional ports can both observe and drive a net.
				if (direction != RTLIL::PD_OUTPUT)
					++reads[bit];
				if (direction != RTLIL::PD_INPUT) {
					auto &driver = drivers[bit];
					driver.cell = cell;
					++driver.count;
				}
			}
		}
		if (cell->type == ID($_NOT_))
			inverters[port(cell, ID::A)].insert(cell);
	}

	template<class Visit>
	void each_input(Cell *cell, Visit visit) const
	{
		visit(port(cell, ID::A));
		if (cell->type != ID($_NOT_))
			visit(port(cell, ID::B));
		if (cell->type.in(ID($_MUX_), ID($_NMUX_)))
			visit(port(cell, ID::S));
	}

	void remove(Cell *cell)
	{
		each_input(cell, [&](SigBit bit) {
			if (bit.wire)
				--reads.at(bit);
		});
		if (cell->type == ID($_NOT_))
			inverters.at(port(cell, ID::A)).erase(cell);
		drivers.erase(port(cell, ID::Y));
		module->remove(cell);
	}

	Literal peel(Literal literal, pool<Cell *> *window = nullptr) const
	{
		bool inverted = literal.inverted;
		pool<Cell *> visited;
		while (auto *cell = source(literal.bit)) {
			if (cell->type != ID($_NOT_) || !visited.insert(cell).second)
				break;
			if (window)
				window->insert(cell);
			literal.bit = port(cell, ID::A);
			inverted = !inverted;
		}
		literal.inverted = false;
		return literal.flipped(inverted);
	}

	bool arm(SigBit bit, Arm &arm, pool<Cell *> &window) const
	{
		auto output = peel({bit}, &window);
		arm.inverted = output.inverted;
		auto *cell = source(output.bit);
		if (!cell || !decode(cell->type, arm))
			return false;
		window.insert(cell);
		for (int index = 0; index < 2; ++index)
			arm.inputs[index] = peel({port(cell, index == 0 ? ID::A : ID::B),
			                          arm.inputs[index].inverted}, &window);
		return true;
	}

	Literal reuse_inverse(Literal literal) const
	{
		if (!literal.inverted)
			return literal;
		auto found = inverters.find(literal.bit);
		if (found != inverters.end())
			for (auto *inverter : found->second) {
				auto y = port(inverter, ID::Y);
				if (source(y) == inverter)
					return {y};
			}
		return literal;
	}

	void quote(Cell *mux, Choice choice, const pool<Cell *> &window, Plan &best) const
	{
		choice.factor = reuse_inverse(choice.factor);
		choice.a = reuse_inverse(choice.a);
		choice.b = reuse_inverse(choice.b);

		// Add the proposed fanout before releasing old reads. A gate is
		// releasable only when its output loses its last read in this window.
		dict<SigBit, int> delta;
		pool<SigBit> new_inverters;
		auto add_read = [&](Literal literal) {
			if (literal.bit.wire &&
			    (!literal.inverted || new_inverters.insert(literal.bit).second))
				++delta[literal.bit];
		};
		bool need_mux = !(choice.a == choice.b);
		add_read(choice.factor);
		add_read(choice.a);
		if (need_mux) {
			add_read(choice.b);
			add_read({choice.select});
		}
		int added = 1 + int(need_mux) + GetSize(new_inverters);

		std::vector<Cell *> removed{mux};
		for (size_t index = 0; index < removed.size(); ++index)
			each_input(removed[index], [&](SigBit bit) {
				if (!bit.wire || reads.at(bit) + --delta[bit] != 0)
					return;
				auto *driver = source(bit);
				if (driver && driver != mux && window.count(driver) &&
				    !driver->get_bool_attribute(ID::keep) && design->selected(module, driver))
					removed.push_back(driver);
			});
		int saving = GetSize(removed) - added;
		if (saving > best.saving)
			best = {choice, std::move(removed), added, saving};
	}

	void apply(const Plan &plan, SigBit y)
	{
		const auto &choice = plan.choice;
		dict<SigBit, SigBit> new_inverters;
		auto emit_literal = [&](Literal literal) {
			if (!literal.inverted)
				return literal.bit;
			auto [entry, inserted] = new_inverters.emplace(literal.bit, SigBit());
			if (inserted) {
				entry->second = module->addWire(NEW_ID);
				record(module->addNotGate(NEW_ID, literal.bit, entry->second));
			}
			return entry->second;
		};
		for (auto *cell : plan.removed)
			remove(cell);
		auto factor = emit_literal(choice.factor);
		auto a = emit_literal(choice.a), b = emit_literal(choice.b);
		auto selected = a;
		if (!(choice.a == choice.b)) {
			selected = module->addWire(NEW_ID);
			record(module->addMuxGate(NEW_ID, a, b, choice.select, selected));
		}
		Cell *outer;
		if (choice.op == Op::Xor)
			outer = choice.inverted ? module->addXnorGate(NEW_ID, factor, selected, y) :
			                          module->addXorGate(NEW_ID, factor, selected, y);
		else if (choice.op == Op::And)
			outer = choice.inverted ? module->addNandGate(NEW_ID, factor, selected, y) :
			                          module->addAndGate(NEW_ID, factor, selected, y);
		else
			outer = choice.inverted ? module->addNorGate(NEW_ID, factor, selected, y) :
			                          module->addOrGate(NEW_ID, factor, selected, y);
		record(outer);
	}

	void rewrite(Cell *mux, Counts &counts)
	{
		++counts.muxes;
		auto y = port(mux, ID::Y);
		if (source(y) != mux || mux->get_bool_attribute(ID::keep))
			return;
		Arm a{}, b{};
		pool<Cell *> window;
		if (!arm(port(mux, ID::A), a, window) ||
		    !arm(port(mux, ID::B), b, window) ||
		    ((a.op == Op::Xor) != (b.op == Op::Xor)))
			return;
		auto select = port(mux, ID::S);
		bool output_inverted = mux->type == ID($_NMUX_);
		Plan best;
		if (a.op == Op::Xor) {
			// Output parity and a shared input's phase can both be absorbed
			// into the selected residual; try both outer XOR phases.
			for (int i = 0; i < 2; ++i)
				for (int j = 0; j < 2; ++j) {
					if (a.inputs[i].bit != b.inputs[j].bit)
						continue;
					for (bool phase : {false, true})
						quote(mux, {Op::Xor, phase, {a.inputs[i].bit},
						    a.inputs[1-i].flipped(a.inverted ^ a.inputs[i].inverted ^ phase ^ output_inverted),
						    b.inputs[1-j].flipped(b.inverted ^ b.inputs[j].inverted ^ phase ^ output_inverted),
						    select}, window, best);
				}
		} else {
			// De Morgan provides equivalent AND and OR expressions. Both
			// arms must have the same factor phase and outer output phase.
			for (Op op : {Op::And, Op::Or}) {
				auto normalize = [&](Arm arm) {
					if (arm.op != op) {
						arm.inverted = !arm.inverted;
						for (auto &input : arm.inputs)
							input = input.flipped();
					}
					return arm;
				};
				auto left = normalize(a), right = normalize(b);
				if (left.inverted != right.inverted)
					continue;
				for (int i = 0; i < 2; ++i)
					for (int j = 0; j < 2; ++j)
						if (left.inputs[i] == right.inputs[j])
							quote(mux, {op, bool(left.inverted ^ output_inverted), left.inputs[i],
							    left.inputs[1-i], right.inputs[1-j], select}, window, best);
			}
		}
		if (!best.saving)
			return;
		apply(best, y);
		++(best.choice.op == Op::Xor ? counts.xor_commits : counts.and_or_commits);
		counts.removed += GetSize(best.removed);
		counts.added += best.added;
	}
};

struct MuxFactorTrial : Pass {
	MuxFactorTrial() : Pass("mux_factor_trial", "pull common data-arm logic through scalar MUXes") {}

	void help() override
	{
		log("    mux_factor_trial [selection]\n");
		log("\n");
		log("Factor common XOR/XNOR and AND/OR-family inputs out of scalar MUXes.\n");
		log("Commit only a strict reduction in scalar gates using full-module fanout.\n");
		log("Run on the bit-level netlist, after adder_protect when using that pass.\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		log_header(design, "Executing MUX_FACTOR_TRIAL pass.\n");
		extra_args(args, 1, design);
		const auto start = std::chrono::steady_clock::now();
		Counts counts;
		for (auto *module : design->selected_modules()) {
			if (module->has_processes())
				log_cmd_error("mux_factor_trial requires processes to be lowered.\n");
			std::vector<Cell *> muxes;
			for (auto *cell : module->selected_cells())
				if (cell->type.in(ID($_MUX_), ID($_NMUX_)))
					muxes.push_back(cell);
			if (muxes.empty())
				continue;
			Graph graph(design, module);
			for (auto *mux : muxes)
				graph.rewrite(mux, counts);
		}
		double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		struct rusage usage{};
		getrusage(RUSAGE_SELF, &usage);
		log("MUX_FACTOR_TRIAL muxes=%d commits=%d xor=%d and_or=%d removed=%d added=%d runtime_s=%.6f peak_kib=%ld\n",
		    counts.muxes, counts.xor_commits + counts.and_or_commits, counts.xor_commits,
		    counts.and_or_commits, counts.removed, counts.added, seconds, usage.ru_maxrss);
	}
} MuxFactorTrial;

PRIVATE_NAMESPACE_END
