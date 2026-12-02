#include "kernel/sigtools.h"
#include "passes/techmap/libparse.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Area = std::int64_t;
constexpr int max_inputs = 3;
constexpr Area area_scale = 1000000;
using Leaves = std::array<int, max_inputs>;
using Cut = std::pair<Leaves, int>;
const Leaves no_leaves{-1, -1, -1};

bool protected_type(IdString type)
{
	return type.in(ID(FAX1), ID(HAX1));
}

int width(const Leaves &leaves)
{
	return std::find(leaves.begin(), leaves.end(), -1) - leaves.begin();
}

bool union_leaves(const Leaves &a, const Leaves &b, Leaves &result)
{
	auto x = a.begin(), y = b.begin();
	int i = 0;
	result = no_leaves;
	while (x != a.end() && *x >= 0 && y != b.end() && *y >= 0) {
		if (i == max_inputs)
			return false;
		const int bit = std::min(*x, *y);
		result[i++] = bit;
		if (*x == bit)
			++x;
		if (*y == bit)
			++y;
	}
	for (; x != a.end() && *x >= 0; ++x) {
		if (i == max_inputs)
			return false;
		result[i++] = *x;
	}
	for (; y != b.end() && *y >= 0; ++y) {
		if (i == max_inputs)
			return false;
		result[i++] = *y;
	}
	return true;
}

int apply_truth(int function, const Leaves &args, int arity, int rows)
{
	int truth = 0;
	for (int row = 0; row < rows; ++row) {
		int index = 0;
		for (int pin = 0; pin < arity; ++pin)
			index |= ((args[pin] >> row) & 1) << pin;
		truth |= ((function >> index) & 1) << row;
	}
	return truth;
}

int align(const Cut &cut, const Leaves &leaves, int size)
{
	if (cut.first == leaves)
		return cut.second;
	Leaves positions = no_leaves;
	const int count = width(cut.first);
	for (int i = 0, j = 0; i < count; ++i) {
		while (leaves[j] != cut.first[i])
			++j;
		positions[i] = j;
	}
	int truth = 0;
	for (int row = 0; row < (1 << size); ++row) {
		int index = 0;
		for (int pin = 0; pin < count; ++pin)
			index |= ((row >> positions[pin]) & 1) << pin;
		truth |= ((cut.second >> index) & 1) << row;
	}
	return truth;
}

struct Shape {
	IdString type;
	std::vector<IdString> inputs, outputs;
	Area area;
};

struct Binding {
	Shape shape;
	std::array<int, 2> truth;
	Leaves order;
};

struct Primitive {
	Shape shape;
	int truth;
};

struct Catalog {
	std::vector<Binding> adders;
	dict<IdString, Primitive> gates;
	std::array<std::array<bool, 256>, max_inputs + 1> output_matches{};

	Catalog(Design *design, const std::string &path)
	{
		std::ifstream stream(path);
		if (!stream)
			log_cmd_error("Cannot open Liberty file %s.\n", path);
		LibertyParser parser(stream, path, LibertyFilter{read_liberty_names});
		LibertyMergedCells cells;
		cells.merge(parser);
		std::array<std::array<Area, 256>, max_inputs + 1> prices{};

		for (const auto *cell : cells.cells) {
			const auto *area_attr = cell->find("area");
			if (!area_attr || cell->find("ff") || cell->find("ff_bank") ||
			    cell->find("latch") || cell->find("latch_bank") || cell->find("statetable") || cell->find("bus"))
				continue;
			Shape shape{RTLIL::escape_id(cell->args[0]), {}, {},
			            std::llround(std::stold(area_attr->value) * area_scale)};
			std::vector<std::string> inputs;
			std::vector<const LibertyAst *> functions;
			for (const auto *pin : cell->children) {
				if (pin->id != "pin" || pin->args.size() != 1)
					continue;
				const auto *direction = pin->find("direction");
				const IdString name = RTLIL::escape_id(pin->args[0]);
				if (direction && direction->value == "input") {
					inputs.push_back(pin->args[0]);
					shape.inputs.push_back(name);
				} else if (direction && direction->value == "output" && !pin->find("three_state")) {
					shape.outputs.push_back(name);
					functions.push_back(pin->find("function"));
				} else {
					functions.push_back(nullptr);
				}
			}
			const int size = GetSize(inputs);
			if (size == 0 || size > max_inputs || shape.area <= 0 || functions.empty() ||
			    functions.size() > 2 || (functions.size() == 2 && !protected_type(shape.type)))
				continue;
			std::vector<LibertyExpression> exprs;
			for (const auto *function : functions) {
				if (!function)
					break;
				LibertyExpression::Lexer lexer(function->value);
				auto expr = LibertyExpression::parse(lexer);
				std::unordered_set<std::string> used;
				expr.get_pin_names(used);
				if (expr.kind == LibertyExpression::EMPTY ||
				    !std::all_of(used.begin(), used.end(), [&](const auto &name) {
					    return std::find(inputs.begin(), inputs.end(), name) != inputs.end();
				    }))
					break;
				exprs.push_back(std::move(expr));
			}
			if (exprs.size() != functions.size())
				continue;

			Leaves order = no_leaves;
			for (int i = 0; i < size; ++i)
				order[i] = i;
			pool<std::array<int, 2>> signatures;
			do {
				std::array<int, 2> truth{};
				std::unordered_map<std::string, bool> values;
				for (int row = 0; row < (1 << size); ++row) {
					for (int i = 0; i < size; ++i)
						values[inputs[i]] = (row >> order[i]) & 1;
					for (int pin = 0; pin < GetSize(exprs); ++pin)
						truth[pin] |= int(exprs[pin].eval(values)) << row;
				}
				if (exprs.size() == 1) {
					auto &price = prices[size][truth[0]];
					if (!price || shape.area < price)
						price = shape.area;
				} else if (signatures.insert(truth).second) {
					// DC's protected-instance certificate admits just the two GSCL45nm types.
					const auto *declaration = design->module(shape.type);
					if (!declaration)
						log_cmd_error("Import %s with read_liberty -lib before block_cover.\n", shape.type.unescape());
					adders.push_back({shape, truth, order});
					for (int function : truth)
						output_matches[size][function] = true;
				}
			} while (std::next_permutation(order.begin(), order.begin() + size));
		}
		for (auto type : {ID(FAX1), ID(HAX1)})
			if (std::none_of(adders.begin(), adders.end(), [&](const Binding &entry) {
				    return entry.shape.type == type;
			    }))
				log_cmd_error("No binary two-output Liberty function for %s.\n", type.unescape());

		const auto gate = [&](IdString type, std::vector<IdString> pins, int truth) {
			const auto &direct = prices[pins.size()];
			const int mask = (1 << (1 << pins.size())) - 1;
			Area area = direct[truth];
			// GSCL45nm's MUX2X1 has a complemented output.
			if (direct[mask ^ truth] && prices[1][0x01]) {
				const Area inverted = direct[mask ^ truth] + prices[1][0x01];
				if (!area || inverted < area)
					area = inverted;
			}
			if (area)
				gates.emplace(type, Primitive{{type, std::move(pins), {ID::Y}, area}, truth});
		};
		gate(ID($_BUF_), {ID::A}, 0x02);
		gate(ID($_NOT_), {ID::A}, 0x01);
		gate(ID($_AND_), {ID::A, ID::B}, 0x08);
		gate(ID($_NAND_), {ID::A, ID::B}, 0x07);
		gate(ID($_OR_), {ID::A, ID::B}, 0x0e);
		gate(ID($_NOR_), {ID::A, ID::B}, 0x01);
		gate(ID($_XOR_), {ID::A, ID::B}, 0x06);
		gate(ID($_XNOR_), {ID::A, ID::B}, 0x09);
		gate(ID($_MUX_), {ID::A, ID::B, ID::S}, 0xca);
		gate(ID($_NMUX_), {ID::A, ID::B, ID::S}, 0x35);
		gate(ID($_AOI3_), {ID::A, ID::B, ID::C}, 0x07);
		gate(ID($_OAI3_), {ID::A, ID::B, ID::C}, 0x1f);
	}
};

struct Signal {
	SigBit source;
	int drivers = 0;
	int producer = -1;
	bool input = false;
	bool inout = false;
	bool ambiguous = false;
	bool sink = false;
	bool binary = false;
};

struct Gate {
	Cell *cell;
	const Primitive *kind;
	Leaves inputs;
	int output;
};

struct Subject {
	SigMap canonical;
	dict<SigBit, int> ids;
	std::vector<Signal> nets;
	std::vector<Gate> gates;

	int net_id(SigBit bit)
	{
		auto [it, inserted] = ids.emplace(canonical(bit), GetSize(nets));
		if (inserted)
			nets.emplace_back();
		return it->second;
	}

	Subject(Module *module, const Catalog &catalog) : canonical(module)
	{
		struct Pending {
			Cell *cell;
			const Primitive *gate;
			Leaves inputs;
			std::vector<int> outputs;
			int missing = 0;
		};
		net_id(State::S0);
		net_id(State::S1);
		dict<SigBit, std::vector<SigBit>> followers;
		pool<SigBit> assigned;
		for (const auto &[lhs, rhs] : module->connections())
			for (int i = 0; i < GetSize(lhs); ++i) {
				const auto to = lhs[i], from = rhs[i];
				if (to == from)
					continue;
				if (!assigned.insert(to).second)
					nets[net_id(to)].ambiguous = true;
				followers[from].push_back(to);
			}

		auto drive = [&](Signal &net, SigBit bit) {
			net.source = bit;
			++net.drivers;
			net.ambiguous |= assigned.count(bit) != 0;
		};
		for (auto port : module->ports) {
			auto *wire = module->wire(port);
			for (auto bit : SigSpec(wire)) {
				auto &net = nets[net_id(bit)];
				net.input |= wire->port_input;
				net.inout |= wire->port_input && wire->port_output;
				net.sink |= wire->port_output;
				if (wire->port_input)
					drive(net, bit);
			}
		}
		for (auto *cell : module->cells())
			for (const auto &[pin, signal] : cell->connections())
				if (cell->port_dir(pin) != RTLIL::PD_INPUT)
					for (auto bit : signal)
						drive(nets[net_id(bit)], bit);

		// SigMap provides identity for grouping, but an RTLIL assignment
		// carries a value only from its right side to its left side.
		std::vector<SigBit> todo;
		pool<SigBit> reached;
		for (int id = 0; id < GetSize(nets); ++id) {
			auto &net = nets[id];
			if (net.ambiguous)
				continue;
			if (id < 2 && net.drivers == 0) {
				net.source = id ? SigBit(State::S1) : SigBit(State::S0);
				net.binary = true;
				todo.push_back(net.source);
			} else if (id >= 2 && net.source.wire && canonical(net.source).wire && net.drivers == 1 && !net.inout) {
				net.binary = net.input;
				todo.push_back(net.source);
			}
		}
		while (!todo.empty()) {
			const auto bit = todo.back();
			todo.pop_back();
			if (!reached.insert(bit).second)
				continue;
			const auto children = followers.find(bit);
			if (children != followers.end())
				todo.insert(todo.end(), children->second.begin(), children->second.end());
		}

		auto opaque = [&](Cell *cell) {
			for (const auto &[pin, signal] : cell->connections())
				if (cell->port_dir(pin) != RTLIL::PD_OUTPUT)
					for (auto bit : signal)
						nets[net_id(bit)].sink = true;
		};

		std::vector<Pending> pending;
		for (auto *cell : module->cells()) {
			auto gate = catalog.gates.find(cell->type);
			const Primitive *primitive = gate != catalog.gates.end() ? &gate->second : nullptr;
			const Shape *shape = primitive ? &primitive->shape : nullptr;
			if (!shape && protected_type(cell->type))
				for (const auto &binding : catalog.adders)
					if (binding.shape.type == cell->type) {
						shape = &binding.shape;
						break;
					}
			if (!shape || !std::all_of(shape->inputs.begin(), shape->inputs.end(), [&](IdString pin) {
				    return cell->hasPort(pin) && GetSize(cell->getPort(pin)) == 1 &&
				           cell->port_dir(pin) == RTLIL::PD_INPUT;
			    }) ||
			    !std::all_of(shape->outputs.begin(), shape->outputs.end(), [&](IdString pin) {
				    return cell->hasPort(pin) && GetSize(cell->getPort(pin)) == 1 &&
				           cell->port_dir(pin) == RTLIL::PD_OUTPUT;
			    }) ||
			    cell->connections().size() != shape->inputs.size() + shape->outputs.size()) {
				opaque(cell);
				continue;
			}
			Pending entry{cell, primitive, no_leaves, {}};
			bool directed = true;
			for (int i = 0; i < GetSize(shape->inputs); ++i) {
				const auto bit = cell->getPort(shape->inputs[i]).as_bit();
				entry.inputs[i] = net_id(bit);
				directed &= reached.count(bit) && !nets[entry.inputs[i]].ambiguous;
			}
			for (auto pin : shape->outputs)
				entry.outputs.push_back(net_id(cell->getPort(pin).as_bit()));
			if (!directed || std::any_of(entry.outputs.begin(), entry.outputs.end(), [&](int id) {
				    const auto &net = nets[id];
				    return !net.source.wire || !canonical(net.source).wire ||
				           net.drivers != 1 || net.ambiguous;
			    })) {
				opaque(cell);
				continue;
			}
			pending.push_back(std::move(entry));
		}

		// Only binary constants and unambiguous input ports start the proof.
		// Opaque drivers, explicit X/Z, multiple drivers and feedback stop it.
		std::vector<std::vector<int>> waiters(nets.size());
		std::vector<int> ready;
		for (int i = 0; i < GetSize(pending); ++i) {
			auto &entry = pending[i];
			for (int input : entry.inputs)
				if (input >= 0 && !nets[input].binary) {
					waiters[input].push_back(i);
					++entry.missing;
				}
			if (!entry.missing)
				ready.push_back(i);
		}
		for (size_t i = 0; i < ready.size(); ++i) {
			auto &entry = pending[ready[i]];
			if (entry.gate) {
				const int output = entry.outputs[0];
				nets[output].producer = GetSize(gates);
				gates.push_back({entry.cell, entry.gate, entry.inputs, output});
			}
			for (int output : entry.outputs) {
				nets[output].binary = true;
				for (int waiter : waiters[output])
					if (--pending[waiter].missing == 0)
						ready.push_back(waiter);
			}
		}
		for (const auto &entry : pending)
			if (!entry.gate || entry.missing)
				opaque(entry.cell);

	}
};

struct Choice {
	const Binding *binding;
	std::array<int, 2> outputs;
	Leaves leaves;

	Leaves inputs() const
	{
		Leaves pins = no_leaves;
		for (int pin = 0; pin < GetSize(binding->shape.inputs); ++pin)
			pins[pin] = leaves[binding->order[pin]];
		return pins;
	}
};

struct Instance {
	Leaves inputs;
	Area area;
};

struct Cover {
	const Subject &subject;
	std::vector<int> refs, driver, used;
	std::vector<Instance> instances;
	std::vector<std::pair<int, int>> pending;
	std::vector<bool> selected;
	Area area = 0;
	int pair_moves = 0;

	explicit Cover(const Subject &subject)
		: subject(subject), refs(subject.nets.size()), driver(subject.nets.size(), -1)
	{
		for (const auto &gate : subject.gates) {
			driver[gate.output] = GetSize(instances);
			instances.push_back({gate.inputs, gate.kind->shape.area});
		}
		used.resize(instances.size());
		for (int id = 0; id < GetSize(subject.nets); ++id)
			if (subject.nets[id].sink)
				pending.emplace_back(id, 1);
		drain();
	}

	void adjust(int instance, int delta)
	{
		if (instance < 0)
			return;
		const bool was_live = used[instance] != 0;
		used[instance] += delta;
		if (was_live == (used[instance] != 0))
			return;
		const auto &implementation = instances[instance];
		area += delta * implementation.area;
		for (int input : implementation.inputs)
			if (input >= 0)
				pending.emplace_back(input, delta);
	}

	void drain()
	{
		while (!pending.empty()) {
			auto [signal, delta] = pending.back();
			pending.pop_back();
			const bool was_live = refs[signal] != 0;
			refs[signal] += delta;
			if (was_live != (refs[signal] != 0))
				adjust(driver[signal], delta);
		}
	}

	void set(const std::vector<Choice> &choices, int choice, bool on)
	{
		selected[choice] = on;
		for (int root : choices[choice].outputs) {
			const bool live = refs[root] != 0;
			if (live) {
				adjust(driver[root], -1);
				drain();
			}
			driver[root] = on ? GetSize(subject.gates) + choice : subject.nets[root].producer;
			if (live) {
				adjust(driver[root], 1);
				drain();
			}
		}
	}

	bool improve(const std::vector<Choice> &choices, int first, int second = -1)
	{
		const auto amount = area;
		if (second < 0 && selected[first]) {
			const bool unused = !used[GetSize(subject.gates) + first];
			set(choices, first, false);
			if (unused || area < amount)
				return true;
			set(choices, first, true);
			return false;
		}
		if (second >= 0) {
			if (selected[first] && selected[second])
				return false;
			for (int root : choices[first].outputs)
				for (int other : choices[second].outputs)
					if (root == other)
						return false;
		}
		std::vector<int> displaced, added;
		const int base = GetSize(subject.gates);
		for (int choice : {first, second}) {
			if (choice < 0 || selected[choice])
				continue;
			added.push_back(choice);
			for (int root : choices[choice].outputs) {
				const int old = driver[root] - base;
				if (old >= 0 && std::find(displaced.begin(), displaced.end(), old) == displaced.end())
					displaced.push_back(old);
			}
		}
		for (int old : displaced)
			set(choices, old, false);
		for (int choice : added)
			set(choices, choice, true);
		if (area < amount) {
			pair_moves += added.size() == 2;
			return true;
		}
		for (int choice : added)
			set(choices, choice, false);
		for (int old : displaced)
			set(choices, old, true);
		return false;
	}

	int select(const std::vector<Choice> &choices)
	{
		if (choices.empty())
			return 0;
		const int base = GetSize(subject.gates);
		for (const auto &choice : choices)
			instances.push_back({choice.inputs(), choice.binding->shape.area});
		used.resize(instances.size());
		selected.resize(choices.size());

		mfp<int> regions;
		for (int id = 0; id < base; ++id)
			for (int bit : subject.gates[id].inputs)
				if (bit >= 0 && subject.nets[bit].producer >= 0)
					regions.merge(id, subject.nets[bit].producer);
		for (const auto &choice : choices)
			regions.merge(subject.nets[choice.outputs[0]].producer, subject.nets[choice.outputs[1]].producer);
		dict<int, std::vector<int>> groups;
		std::vector<std::vector<int>> neighbors(choices.size()), owners(subject.nets.size());
		std::vector<int> visited(subject.nets.size(), -1);
		for (int i = 0; i < GetSize(choices); ++i) {
			const auto &choice = choices[i];
			groups[regions.find(subject.nets[choice.outputs[0]].producer)].push_back(i);
			pool<int> overlap;
			std::vector<int> todo(choice.outputs.begin(), choice.outputs.end());
			while (!todo.empty()) {
				const int bit = todo.back();
				todo.pop_back();
				const int gate = subject.nets[bit].producer;
				if (gate < 0 || visited[bit] == i)
					continue;
				visited[bit] = i;
				for (int other : owners[bit])
					overlap.insert(other);
				owners[bit].push_back(i);
				if (std::find(choice.leaves.begin(), choice.leaves.end(), bit) == choice.leaves.end())
					for (int child : subject.gates[gate].inputs)
						if (child >= 0)
							todo.push_back(child);
			}
			neighbors[i].assign(overlap.begin(), overlap.end());
		}

		std::vector<Area> estimates(choices.size());
		for (auto &[region, group] : groups) {
			const auto initial = area;
			for (int choice : group) {
				set(choices, choice, true);
				estimates[choice] = initial - area;
				set(choices, choice, false);
			}
			std::sort(group.begin(), group.end(), [&](int a, int b) {
				return estimates[a] != estimates[b] ? estimates[a] > estimates[b] : a < b;
			});
			// Each commit prices the live cover. A pair can release a shared
			// gate whose reader would block either change by itself.
			bool changed;
			do {
				changed = false;
				for (int choice : group)
					changed |= improve(choices, choice);
				for (int first : group)
					for (int second : neighbors[first])
						changed |= improve(choices, first, second);
			} while (changed);
		}
		return GetSize(groups);
	}
};

std::vector<Choice> match(const Subject &subject, const Catalog &catalog, const Cover &initial)
{
	using Cuts = std::vector<Cut>;
	std::vector<Cuts> cuts(subject.nets.size());
	std::vector<int> readers(subject.nets.size());
	for (const auto &gate : subject.gates)
		if (initial.refs[gate.output])
			for (int input : gate.inputs)
				if (input >= 0)
					++readers[input];
	for (int id = 0; id < GetSize(subject.nets); ++id)
		if (readers[id] && subject.nets[id].producer < 0)
			cuts[id].push_back(id < 2 ? Cut{no_leaves, id} : Cut{Leaves{id, -1, -1}, 2});

	dict<Cut, std::vector<int>> index;
	for (const auto &gate : subject.gates) {
		if (!initial.refs[gate.output])
			continue;
		const int arity = width(gate.inputs);
		std::array<const Cut *, max_inputs> parts{};
		pool<Cut> derived;
		auto combine = [&](auto &&self, int pin, const Leaves &leaves) -> void {
			if (pin == arity) {
				const int size = width(leaves);
				Leaves args = no_leaves;
				for (int i = 0; i < arity; ++i)
					args[i] = align(*parts[i], leaves, size);
				derived.insert({leaves, apply_truth(gate.kind->truth, args, arity, 1 << size)});
				return;
			}
			for (const Cut &cut : cuts[gate.inputs[pin]]) {
				Leaves merged;
				if (!union_leaves(leaves, cut.first, merged))
					continue;
				parts[pin] = &cut;
				self(self, pin + 1, merged);
			}
		};
		combine(combine, 0, no_leaves);
		for (const auto &cut : derived)
			if (catalog.output_matches[width(cut.first)][cut.second])
				index[cut].push_back(gate.output);
		if (readers[gate.output]) {
			auto &output = cuts[gate.output];
			output.assign(derived.begin(), derived.end());
			output.emplace_back(Leaves{gate.output, -1, -1}, 2);
		}
		for (int input : gate.inputs)
			if (input >= 0 && --readers[input] == 0)
				Cuts{}.swap(cuts[input]);
	}

	std::vector<Choice> choices;
	std::vector<int> epochs(subject.nets.size()), values(subject.nets.size());
	int epoch = 0;
	for (const auto &[cut, roots] : index) {
		const auto &leaves = cut.first;
		const int size = width(leaves);
		++epoch;
		for (int i = 0; i < size; ++i) {
			epochs[leaves[i]] = epoch;
			values[leaves[i]] = (std::array{0xaa, 0xcc, 0xf0}[i]) & ((1 << (1 << size)) - 1);
		}
		// Reconvergent cuts stop at a named leaf on every path, even if a
		// bottom-up combination expanded through it on only one branch.
		auto canonical_truth = [&](auto &&self, int bit) -> int {
			if (bit < 2)
				return bit ? (1 << (1 << size)) - 1 : 0;
			if (epochs[bit] == epoch)
				return values[bit];
			epochs[bit] = epoch;
			const int producer = subject.nets[bit].producer;
			if (producer < 0)
				return values[bit] = -1;
			const auto &gate = subject.gates[producer];
			const int arity = width(gate.inputs);
			Leaves args = no_leaves;
			for (int pin = 0; pin < arity; ++pin) {
				args[pin] = self(self, gate.inputs[pin]);
				if (args[pin] < 0)
					return values[bit] = -1;
			}
			return values[bit] = apply_truth(gate.kind->truth, args, arity, 1 << size);
		};
		for (const auto &binding : catalog.adders) {
			if (GetSize(binding.shape.inputs) != size || binding.truth[0] != cut.second)
				continue;
			const auto mate = index.find({leaves, binding.truth[1]});
			if (mate == index.end())
				continue;
			for (int first : roots) {
				if (canonical_truth(canonical_truth, first) != binding.truth[0])
					continue;
				for (int second : mate->second)
					if (first != second && canonical_truth(canonical_truth, second) == binding.truth[1])
						choices.push_back({&binding, {first, second}, leaves});
			}
		}
	}
	return choices;
}

struct BlockCoverPass : Pass {
	BlockCoverPass() : Pass("block_cover", "cover residual logic with compatible Liberty double-output cuts") {}

	void help() override
	{
		log("    block_cover -manifest <protected_instances.txt>\n\n");
		log("After adder_protect, match residual scalar cones to the FAX1/HAX1\n");
		log("functions in datapath.liberty and price the live cover. Update the\n");
		log("sorted DC protection certificate with the selected cells.\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		log_header(design, "Executing BLOCK_COVER pass.\n");
		const auto start = std::chrono::steady_clock::now();
		std::string manifest_path;
		size_t pos = 1;
		if (pos + 1 < args.size() && args[pos] == "-manifest") {
			manifest_path = args[pos + 1];
			pos += 2;
		}
		extra_args(args, pos, design);
		rewrite_filename(manifest_path);
		auto *module = design->top_module();
		const auto liberty_path = design->scratchpad_get_string("datapath.liberty");
		if (!module || !module->processes.empty() || manifest_path.empty() || liberty_path.empty())
			log_cmd_error("block_cover needs a process-free top, -manifest and datapath.liberty.\n");

		std::vector<std::string> certificate;
		for (auto *cell : module->cells())
			if (protected_type(cell->type))
				certificate.push_back(cell->type.unescape() + " " + cell->name.unescape());
		std::sort(certificate.begin(), certificate.end());
		std::ifstream old_manifest(manifest_path);
		std::vector<std::string> old_certificate;
		for (std::string line; std::getline(old_manifest, line);)
			old_certificate.push_back(line);
		if (old_manifest.bad() || !old_manifest.eof() || old_certificate != certificate)
			log_cmd_error("The existing adder instances differ from the certificate %s.\n", manifest_path);
		old_manifest.close();

		const Catalog catalog(design, liberty_path);
		const Subject subject(module, catalog);
		Cover cover(subject);
		const auto before = cover.area;
		const auto choices = match(subject, catalog, cover);
		const int components = cover.select(choices);
		int fax = 0, hax = 0, removed = 0;
		const int base = GetSize(subject.gates);
		for (int i = 0; i < GetSize(choices); ++i) {
			if (!cover.selected[i] || !cover.used[base + i])
				continue;
			const auto &choice = choices[i];
			const auto &shape = choice.binding->shape;
			const auto name = module->uniquify(RTLIL::escape_id(stringf("block_cover_%05d", fax + hax)));
			auto *cell = module->addCell(name, shape.type);
			const auto pins = choice.inputs();
			for (int pin = 0; pin < GetSize(shape.inputs); ++pin)
				cell->setPort(shape.inputs[pin], subject.nets[pins[pin]].source);
			for (int pin = 0; pin < GetSize(shape.outputs); ++pin) {
				const auto &root = subject.nets[choice.outputs[pin]];
				const auto *original = subject.gates[root.producer].cell;
				cell->setPort(shape.outputs[pin], original->getPort(ID::Y));
			}
			certificate.push_back(shape.type.unescape() + " " + name.unescape());
			fax += shape.type == ID(FAX1);
			hax += shape.type == ID(HAX1);
		}
		if (fax || hax) {
			for (int i = 0; i < base; ++i)
				if (!cover.used[i]) {
					module->remove(subject.gates[i].cell);
					++removed;
				}
			std::sort(certificate.begin(), certificate.end());
			std::ofstream manifest(manifest_path);
			for (const auto &entry : certificate)
				manifest << entry << '\n';
			manifest.close();
			if (!manifest)
				log_cmd_error("Cannot write adder protection certificate %s.\n", manifest_path);
		}
		log("BLOCK_COVER_SEARCH gates=%d candidates=%d components=%d pair_moves=%d before_u=%lld after_u=%lld wall_s=%.6f\n",
		    base, GetSize(choices), components, cover.pair_moves,
		    static_cast<long long>(before), static_cast<long long>(cover.area),
		    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
		log("BLOCK_COVER FAX1=%d HAX1=%d removed=%d\n", fax, hax, removed);
	}
} BlockCoverPass;

PRIVATE_NAMESPACE_END
