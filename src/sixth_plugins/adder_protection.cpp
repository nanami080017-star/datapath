#include "kernel/sigtools.h"
#include "backends/verilog/verilog_backend.h"
#include "liberty_cover.h"
#include "compressor_endpoints.h"

#include <array>
#include <bitset>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

namespace cover = xls_share::liberty_cover;
using cover::Area;
enum Role { A, B, C, S, M, P, U, V, ROLE_COUNT };
const IdString fax = ID(FAX1), hax = ID(HAX1);
#ifdef ADDER_PROTECT_DEFINED_XNOR
constexpr auto protection_command = "adder_protect_defined";
#else
constexpr auto protection_command = "adder_protect";
#endif
const std::array<IdString, 5> area_cells{ID(XOR2X1), ID(OR2X1), ID(AND2X1), fax, hax};

struct Areas {
	Area xor2, or2, and2, fa, ha;
};

Areas read_areas(Design *design)
{
	std::array<std::string, area_cells.size()> values;
	for (size_t i = 0; i < values.size(); ++i) {
		auto *cell = design->module(area_cells[i]);
		if (!cell || !cell->attributes.count(ID::area))
			log_cmd_error("Missing Liberty area for %s.\n", area_cells[i].unescape());
		values[i] = cell->attributes.at(ID::area).decode_string();
	}

	// A common decimal scale preserves the exact signs and ties of the area gains.
	std::array<size_t, area_cells.size()> fractions{};
	size_t precision = 0;
	for (size_t i = 0; i < values.size(); ++i) {
		auto dot = values[i].find('.');
		if (dot != std::string::npos) {
			fractions[i] = values[i].size() - dot - 1;
			values[i].erase(dot, 1);
			precision = std::max(precision, fractions[i]);
		}
	}
	std::array<Area, area_cells.size()> areas{};
	for (size_t i = 0; i < values.size(); ++i) {
		if (values[i].empty())
			log_cmd_error("Missing Liberty area for %s.\n", area_cells[i].unescape());
		values[i].append(precision - fractions[i], '0');
		const char *end = values[i].data() + values[i].size();
		auto parsed = std::from_chars(values[i].data(), end, areas[i]);
		if (parsed.ec != std::errc() || parsed.ptr != end || areas[i] < 0 ||
		    areas[i] > std::numeric_limits<Area>::max() / 5)
			log_cmd_error("Invalid Liberty area for %s.\n", area_cells[i].unescape());
	}
	return {areas[0], areas[1], areas[2], areas[3], areas[4]};
}

struct GateGraph {
	struct Pins {
		std::vector<SigBit> inputs, outputs;
	};
	SigMap canonical;
	pool<SigBit> inputs, outputs;
	dict<SigBit, std::vector<Cell *>> drivers, users;
	dict<Cell *, Pins> pins;

	explicit GateGraph(Module *module) : canonical(module)
	{
		for (auto port : module->ports) {
			auto *wire = module->wire(port);
			if (wire->port_input && !wire->port_output) {
				for (auto bit : canonical(wire))
					inputs.insert(bit);
			} else if (wire->port_output && !wire->port_input) {
				for (auto bit : canonical(wire))
					outputs.insert(bit);
			}
		}
		for (auto *cell : module->cells()) {
			auto &cell_pins = pins[cell];
			for (const auto &connection : cell->connections()) {
				auto direction = cell->port_dir(connection.first);
				if (direction == RTLIL::PD_INPUT) {
					for (auto bit : canonical(connection.second)) {
						cell_pins.inputs.push_back(bit);
						users[bit].push_back(cell);
					}
				} else if (direction == RTLIL::PD_OUTPUT) {
					for (auto bit : canonical(connection.second)) {
						if (!bit.wire)
							continue;
						cell_pins.outputs.push_back(bit);
						drivers[bit].push_back(cell);
					}
				}
			}
		}
	}

	bool unique_driver(SigBit bit, Cell *cell) const
	{
		auto it = drivers.find(bit);
		return it != drivers.end() && it->second.size() == 1 && it->second.front() == cell;
	}

	pool<SigBit> defined() const
	{
		// Every admitted operation maps binary inputs to binary outputs.
		static const pool<IdString> total{
			ID($_AND_), ID($_OR_), ID($_XOR_), ID($_NOT_), ID($_MUX_),
#ifdef ADDER_PROTECT_DEFINED_XNOR
			// XNOR is total on binary inputs. It need not be an adder-cut gate
			// to propagate the binary certificate to downstream adders.
			ID($_XNOR_),
#endif
			ID($not), ID($pos), ID($neg), ID($and), ID($or), ID($xor), ID($xnor),
			ID($logic_not), ID($logic_and), ID($logic_or), ID($reduce_and), ID($reduce_or),
			ID($reduce_xor), ID($reduce_xnor), ID($reduce_bool), ID($lt), ID($le), ID($eq),
			ID($ne), ID($eqx), ID($nex), ID($ge), ID($gt), ID($shl), ID($shr), ID($sshl),
			ID($sshr), ID($add), ID($sub), ID($mul), ID($macc), ID($macc_v2), ID($alu),
			ID($fa), ID($lcu), ID($mux), ID($bwmux), ID($bmux), ID($slice), ID($concat),
			fax, hax
		};
		pool<SigBit> known{State::S0, State::S1};
		for (auto bit : inputs)
			if (!drivers.count(bit))
				known.insert(bit);

		dict<Cell *, int> pending;
		dict<SigBit, std::vector<Cell *>> wake;
		std::vector<Cell *> ready;
		for (const auto &[cell, cell_pins] : pins) {
			if (!total.count(cell->type))
				continue;
			pool<SigBit> missing;
			auto needs = [&](SigBit bit) {
				if (!known.count(bit))
					missing.insert(bit);
			};
			SigSpec select;
			if (cell->type == ID($_MUX_) || cell->type == ID($mux))
				select = canonical(cell->getPort(ID::S));
			if (select == SigSpec(State::S0) || select == SigSpec(State::S1)) {
				auto branch = select[0] == State::S0 ? ID::A : ID::B;
				for (auto bit : canonical(cell->getPort(branch)))
					needs(bit);
			} else {
				for (auto bit : cell_pins.inputs)
					needs(bit);
			}
			pending[cell] = GetSize(missing);
			for (auto bit : missing)
				wake[bit].push_back(cell);
			if (missing.empty())
				ready.push_back(cell);
		}

		while (!ready.empty()) {
			auto *cell = ready.back();
			ready.pop_back();
			for (auto bit : pins.at(cell).outputs) {
				if (inputs.count(bit) || !unique_driver(bit, cell) || !known.insert(bit).second)
					continue;
				auto waiting = wake.find(bit);
				if (waiting != wake.end())
					for (auto *user : waiting->second)
						if (--pending.at(user) == 0)
							ready.push_back(user);
			}
		}
		return known;
	}

	pool<SigBit> live() const
	{
		pool<SigBit> bits = outputs;
		pool<Cell *> visited;
		std::vector<SigBit> todo(bits.begin(), bits.end());
		while (!todo.empty()) {
			auto nodes = drivers.find(todo.back());
			todo.pop_back();
			if (nodes == drivers.end())
				continue;
			for (auto *cell : nodes->second) {
				if (!visited.insert(cell).second)
					continue;
				for (auto bit : pins.at(cell).inputs)
					if (bits.insert(bit).second)
						todo.push_back(bit);
			}
		}
		return bits;
	}
};

struct VerilogNames {
	dict<IdString, int> private_wires;
	int offset = 0, digits = 1;

	explicit VerilogNames(Module *module)
	{
		// Match the scalar tokens and private-name order of write_verilog -noattr.
		module->sort();
		int count = 0;
		auto reserve = [&](IdString id) {
			auto name = id.str();
			if (name.size() < 3 || name[0] != '\\' || name[1] != '_')
				return;
			int number = 0;
			const char *end = name.data() + name.size();
			if (name.back() == '_')
				--end;
			const char *start = name.data() + 2;
			if (!std::all_of(start, end, [](char digit) { return digit >= '0' && digit <= '9'; }))
				return;
			auto result = std::from_chars(start, end, number);
			if (start == end || (result.ec == std::errc() && result.ptr == end))
				offset = std::max(offset, number + 1);
		};
		reserve(module->name);
		for (auto *wire : module->wires()) {
			reserve(wire->name);
			if (!wire->name.isPublic())
				private_wires[wire->name] = count++;
		}
		for (auto *cell : module->cells()) {
			reserve(cell->name);
			reserve(cell->type);
			if (!cell->name.isPublic())
				++count;
		}
		for (const auto &[name, process] : module->processes)
			reserve(name);
		for (std::int64_t power = 10; power < std::int64_t(offset) + count; power *= 10)
			++digits;
	}

	std::string operator()(SigBit bit) const
	{
		auto *wire = bit.wire;
		if (!wire)
			return {};
		auto hidden = private_wires.find(wire->name);
		std::string name = hidden == private_wires.end() ? wire->name.unescape() :
			stringf("_%0*d_", digits, offset + hidden->second);
		if (VERILOG_BACKEND::id_is_verilog_escaped(name))
			return {};
		if (wire->width == 1)
			return wire->start_offset == 0 ? name : "";
		int index = wire->start_offset + (wire->upto ? wire->width - bit.offset - 1 : bit.offset);
		return index < 0 ? "" : stringf("%s[%d]", name, index);
	}
};

using Pair = std::pair<SigBit, SigBit>;
using GateIndex = dict<Pair, std::vector<SigBit>>;

Pair unordered_pair(SigBit a, SigBit b)
{
	return b < a ? Pair{b, a} : Pair{a, b};
}

const std::vector<SigBit> &matches(const GateIndex &index, SigBit a, SigBit b)
{
	static const std::vector<SigBit> empty;
	auto it = index.find(unordered_pair(a, b));
	return it == index.end() ? empty : it->second;
}

struct Gate {
	Cell *cell;
	SigBit a, b;
};

struct Cut {
	std::array<SigBit, ROLE_COUNT> nets;
	std::bitset<ROLE_COUNT> removed;
	Area gain;
};

struct Candidates {
	std::vector<Cut> full, half;
};

struct Binding {
	Cut cut;
	IdString type;
	int ordinal;
	bool keep = true;
};

struct AdderProtection {
	Module *module;
	const GateGraph graph;
	const Areas area;
	const pool<SigBit> known, live;
	dict<SigBit, std::string> names;
	dict<SigBit, Gate> gates;
	dict<SigBit, SigBit> canonical_outputs;
	GateIndex and_raw, and_canonical, or_raw;
	pool<SigBit> occupied;

	AdderProtection(Module *module, Areas area, bool track_dadda)
		: module(module), graph(module), area(area), known(graph.defined()), live(graph.live())
	{
		const VerilogNames verilog_name(module);
		for (auto *cell : module->cells()) {
			if (cell->type != ID($_XOR_) && cell->type != ID($_AND_) && cell->type != ID($_OR_))
				continue;
			auto a = cell->getPort(ID::A).as_bit(), b = cell->getPort(ID::B).as_bit();
			auto y = cell->getPort(ID::Y).as_bit();
			auto bit = graph.canonical(y);
			if (a == b || graph.inputs.count(bit) || !graph.unique_driver(bit, cell))
				continue;
			for (auto signal : {a, b, y})
				if (!names.count(signal))
					names[signal] = verilog_name(signal);
			if (names.at(a).empty() || names.at(b).empty() || names.at(y).empty())
				continue;
			gates[y] = {cell, a, b};
			if (track_dadda)
				canonical_outputs[bit] = y;
			if (cell->type == ID($_AND_)) {
				and_raw[unordered_pair(a, b)].push_back(y);
				and_canonical[unordered_pair(graph.canonical(a), graph.canonical(b))].push_back(y);
			} else if (cell->type == ID($_OR_)) {
				or_raw[unordered_pair(a, b)].push_back(y);
			}
		}
	}

	void append(std::vector<Cut> &cuts, std::array<SigBit, ROLE_COUNT> signals, bool full) const
	{
		int last = full ? V : M;
		pool<SigBit> args, footprint;
		for (int role = A; role <= (full ? C : B); ++role) {
			auto bit = graph.canonical(signals[role]);
			if (!known.count(bit) || !args.insert(bit).second)
				return;
		}
		for (int role = S; role <= last; ++role)
			if (!footprint.insert(graph.canonical(signals[role])).second)
				return;
		if (!live.count(graph.canonical(signals[S])) || !live.count(graph.canonical(signals[M])))
			return;

		if (names.at(signals[B]) < names.at(signals[A]))
			std::swap(signals[A], signals[B]);
		Cut cut{signals, {}, area.xor2 + (full ? area.or2 - area.fa : area.and2 - area.ha)};
		cut.removed.set(S).set(M);
		if (full) {
			// A private intermediate is removable only after all of its original users are removed.
			pool<Cell *> deleted{gates.at(signals[S]).cell, gates.at(signals[M]).cell};
			for (Role role : {V, U, P}) {
				auto bit = graph.canonical(signals[role]);
				auto users = graph.users.find(bit);
				if (graph.outputs.count(bit) || (users != graph.users.end() &&
				    !std::all_of(users->second.begin(), users->second.end(),
				                 [&](Cell *cell) { return deleted.count(cell); })))
					continue;
				deleted.insert(gates.at(signals[role]).cell);
				cut.removed.set(role);
				cut.gain += role == P ? area.xor2 : area.and2;
			}
		}
		if (cut.gain > 0)
			cuts.push_back(cut);
	}

	Candidates candidates(const std::vector<dadda::Endpoints> &compressors) const
	{
		Candidates cuts;
		pool<Pair> known_full;
		pool<SigBit> known_half;
		auto canonical_pair = [&](SigBit a, SigBit b) {
			return unordered_pair(graph.canonical(a), graph.canonical(b));
		};
		for (const auto &ends : compressors) {
			auto sum_out = canonical_outputs.find(graph.canonical(ends[dadda::SUM]));
			auto carry_out = canonical_outputs.find(graph.canonical(ends[dadda::CARRY]));
			if (sum_out == canonical_outputs.end() || carry_out == canonical_outputs.end())
				continue;
			const auto s = sum_out->second, m = carry_out->second;
			const auto &sum = gates.at(s), &carry = gates.at(m);
			if (sum.cell->type != ID($_XOR_))
				continue;
			const auto ab = canonical_pair(ends[dadda::A], ends[dadda::B]);
			const auto third = graph.canonical(ends[dadda::C]);
			if (third == State::S0) {
				if (carry.cell->type == ID($_AND_) && canonical_pair(sum.a, sum.b) == ab &&
				    canonical_pair(carry.a, carry.b) == ab && and_canonical.at(ab).size() == 1 &&
				    known_half.insert(s).second)
					append(cuts.half, {sum.a, sum.b, {}, s, m, {}, {}, {}}, false);
				continue;
			}
			if (carry.cell->type != ID($_OR_))
				continue;
			for (auto p : {sum.a, sum.b}) {
				auto propagate = gates.find(p);
				const auto c = p == sum.a ? sum.b : sum.a;
				if (graph.canonical(c) != third || propagate == gates.end() ||
				    propagate->second.cell->type != ID($_XOR_))
					continue;
				const auto a = propagate->second.a, b = propagate->second.b;
				if (canonical_pair(a, b) != ab || c == a || c == b)
					continue;
				const auto &generate = matches(and_raw, a, b), &merge = matches(and_raw, p, c);
				if (generate.size() != 1 || merge.size() != 1)
					continue;
				const auto u = generate.front(), v = merge.front();
				if (unordered_pair(carry.a, carry.b) != unordered_pair(u, v) ||
				    or_raw.at(unordered_pair(u, v)).size() != 1 || !known_full.insert({s, p}).second)
					continue;
				append(cuts.full, {a, b, c, s, m, p, u, v}, true);
			}
		}
		log("ADDER_PROTECT_DADDA FAX1_CUTS=%d HAX1_CUTS=%d\n", GetSize(cuts.full), GetSize(cuts.half));

		// Only skip an orientation when its known carry is the unique one
		// found by the original gate indexes. Other cuts still compete.
		for (const auto &[s, sum] : gates) {
			if (sum.cell->type != ID($_XOR_))
				continue;
			if (!known_half.count(s))
				for (auto m : matches(and_canonical, graph.canonical(sum.a), graph.canonical(sum.b)))
					append(cuts.half, {sum.a, sum.b, {}, s, m, {}, {}, {}}, false);
			for (auto p : {sum.a, sum.b}) {
				if (known_full.count({s, p}))
					continue;
				auto propagate = gates.find(p);
				if (propagate == gates.end() || propagate->second.cell->type != ID($_XOR_))
					continue;
				auto a = propagate->second.a, b = propagate->second.b;
				auto c = p == sum.a ? sum.b : sum.a;
				if (c == a || c == b)
					continue;
				for (auto u : matches(and_raw, a, b))
					for (auto v : matches(and_raw, p, c))
						for (auto m : matches(or_raw, u, v))
							append(cuts.full, {a, b, c, s, m, p, u, v}, true);
			}
		}
		return cuts;
	}

	void select(bool full, std::vector<Cut> &cuts, std::vector<Binding> &bindings)
	{
		int last = full ? V : M;
		std::sort(cuts.begin(), cuts.end(), [&](const Cut &left, const Cut &right) {
			if (left.gain != right.gain)
				return left.gain > right.gain;
			for (int role = A; role <= last; ++role) {
				if (!full && role == C)
					continue;
				auto &a = names.at(left.nets[role]);
				auto &b = names.at(right.nets[role]);
				if (a != b)
					return a < b;
			}
			return false;
		});

		int count = 0;
		for (const auto &cut : cuts) {
			bool overlaps = false;
			for (int role = S; role <= last; ++role)
				overlaps |= occupied.count(graph.canonical(cut.nets[role])) != 0;
			if (overlaps)
				continue;

			bindings.push_back({cut, full ? fax : hax, count++});
			for (int role = S; role <= last; ++role)
				occupied.insert(graph.canonical(cut.nets[role]));
		}
	}

	pool<Cell *> deleted(const std::vector<Binding> &bindings) const
	{
		pool<Cell *> cells;
		for (const auto &binding : bindings)
			if (binding.keep)
				for (int role = S; role <= V; ++role)
					if (binding.cut.removed.test(role))
						cells.insert(gates.at(binding.cut.nets[role]).cell);
		return cells;
	}
};

struct QuoteNetlist {
	struct Node {
		IdString kind;
		std::vector<SigBit> inputs, outputs;
	};

	struct Group {
		pool<int> nodes;
		std::vector<int> adders;
		std::vector<SigBit> roots;
	};

	const VerilogNames &names;
	std::vector<Node> nodes;
	dict<SigBit, int> drivers;
	std::vector<SigBit> inputs, outputs;
	dict<int, size_t> tentative;

	QuoteNetlist(const AdderProtection &protection, const VerilogNames &names,
	             const std::vector<Binding> &bindings) : names(names)
	{
		const auto &graph = protection.graph;
		for (auto port : protection.module->ports) {
			auto *wire = protection.module->wire(port);
			auto bits = graph.canonical(wire);
			if (wire->port_input && !wire->port_output)
				inputs.insert(inputs.end(), bits.begin(), bits.end());
			if (wire->port_output && !wire->port_input)
				for (int offset = GetSize(bits) - 1; offset >= 0; --offset)
					outputs.push_back(bits[offset]);
		}
		sort_nets(inputs);
		const auto removed = protection.deleted(bindings);
		for (auto *cell : protection.module->cells()) {
			if (removed.count(cell))
				continue;
			Node node{cell->type, {}, graph.pins.at(cell).outputs};
			if (ordinary(node.kind) || node.kind == ID($_MUX_) || node.kind.in(fax, hax)) {
				// Match the expression evaluation and pin order used for the Liberty quote.
				auto append = [&](IdString port) { node.inputs.push_back(graph.canonical(cell->getPort(port).as_bit())); };
				if (node.kind == ID($_MUX_)) {
					append(ID::S);
					append(ID::B);
					append(ID::A);
				} else {
					append(ID::A);
					if (node.kind != ID($_NOT_))
						append(ID::B);
					if (node.kind == fax)
						append(ID::C);
				}
			} else {
				node.inputs = graph.pins.at(cell).inputs;
			}
			for (auto bit : node.outputs)
				if (graph.unique_driver(bit, cell) && !graph.inputs.count(bit))
					drivers[bit] = GetSize(nodes);
			nodes.push_back(std::move(node));
		}
		for (size_t i = 0; i < bindings.size(); ++i) {
			const auto &binding = bindings[i];
			if (!binding.keep)
				continue;
			const auto &nets = binding.cut.nets;
			Node node{binding.type, {graph.canonical(nets[A]), graph.canonical(nets[B])},
			          {graph.canonical(nets[S]), graph.canonical(nets[M])}};
			if (binding.type == fax)
				node.inputs.push_back(graph.canonical(nets[C]));
			else
				tentative[GetSize(nodes)] = i;
			for (auto bit : node.outputs)
				drivers[bit] = GetSize(nodes);
			nodes.push_back(std::move(node));
		}
	}

	static bool ordinary(IdString kind)
	{
		return kind.in(ID($_NOT_), ID($_AND_), ID($_OR_), ID($_XOR_));
	}

	void sort_nets(std::vector<SigBit> &bits) const
	{
		std::sort(bits.begin(), bits.end(), [&](SigBit a, SigBit b) {
			auto left = names(a), right = names(b);
			return left == right ? a < b : left < right;
		});
	}

	Area quote(const cover::Library &library, const Group *group = nullptr, bool unfold = false) const
	{
		cover::Graph graph;
		dict<SigBit, int> signals{{State::S0, 0}, {State::S1, 1}};
		auto leaf = [&](SigBit bit) {
			auto [entry, inserted] = signals.emplace(bit, 0);
			if (inserted)
				entry->second = graph.input();
			return entry->second;
		};
		std::vector<int> roots, fixed;
		if (group) {
			if (!unfold)
				fixed = group->adders;
		} else {
			for (auto bit : inputs)
				leaf(bit);
			for (int i = 0; i < GetSize(nodes); ++i)
				if (!ordinary(nodes[i].kind) && nodes[i].kind != ID($_MUX_)) {
					fixed.push_back(i);
					for (auto bit : nodes[i].outputs)
						leaf(bit);
				}
		}
		auto signal = [&](auto &&self, SigBit bit) -> int {
			auto found = signals.find(bit);
			if (found != signals.end())
				return found->second;
			auto producer = drivers.find(bit);
			if (producer == drivers.end() || (group && !group->nodes.count(producer->second)))
				return leaf(bit);
			const auto &node = nodes[producer->second];
			if (node.kind.in(fax, hax) && (!unfold || !tentative.count(producer->second)))
				return leaf(bit);
			auto a = self(self, node.inputs[0]);
			int result;
			if (node.kind == ID($_NOT_)) {
				result = graph.gate(cover::Gate::Not, a);
			} else {
				auto b = self(self, node.inputs[1]);
				if (node.kind == ID($_MUX_)) {
					auto c = self(self, node.inputs[2]);
					result = graph.gate(cover::Gate::Mux, c, b, a);
				} else if (node.kind == ID($_AND_) || (node.kind == hax && bit == node.outputs[1])) {
					result = graph.gate(cover::Gate::And, a, b);
				} else if (node.kind == ID($_OR_)) {
					result = graph.gate(cover::Gate::Or, a, b);
				} else {
					result = graph.gate(cover::Gate::Xor, a, b);
				}
			}
			signals[bit] = result;
			return result;
		};
		for (auto bit : group ? group->roots : outputs)
			roots.push_back(signal(signal, bit));
		Area area = 0;
		for (auto index : fixed) {
			const auto &node = nodes[index];
			if (node.kind.in(fax, hax))
				area += cover::cell_area(library, node.kind.unescape());
			for (auto bit : node.inputs)
				roots.push_back(signal(signal, bit));
		}
		return area + graph.measure(roots, library);
	}

	void select_groups(const cover::Library &library, std::vector<Binding> &bindings) const
	{
		if (tentative.empty())
			return;
		// An HA is one physical vertex with two outputs. FA, MUX and opaque
		// cells are cut boundaries, as are primary ports.
		mfp<int> components;
		pool<SigBit> required(outputs.begin(), outputs.end());
		auto inside = [&](int i) { return ordinary(nodes[i].kind) || tentative.count(i); };
		for (int i = 0; i < GetSize(nodes); ++i) {
			for (auto bit : nodes[i].inputs) {
				if (!inside(i)) {
					required.insert(bit);
					continue;
				}
				auto source = drivers.find(bit);
				if (source != drivers.end() && inside(source->second))
					components.merge(i, source->second);
			}
		}
		dict<int, Group> groups;
		for (const auto &[node, index] : tentative)
			groups[components.find(node)].adders.push_back(node);
		for (int i = 0; i < GetSize(nodes); ++i) {
			if (!inside(i))
				continue;
			auto group = groups.find(components.find(i));
			if (group == groups.end())
				continue;
			group->second.nodes.insert(i);
			for (auto bit : nodes[i].outputs) {
				auto origin = drivers.find(bit);
				if (origin != drivers.end() && origin->second == i && required.count(bit))
					group->second.roots.push_back(bit);
			}
		}
		int rejected_groups = 0, rejected_adders = 0;
		for (auto &[label, group] : groups) {
			sort_nets(group.roots);
			auto bare = quote(library, &group, true);
			auto fixed = quote(library, &group);
			if (fixed <= bare)
				continue;
			++rejected_groups;
			rejected_adders += GetSize(group.adders);
			for (auto node : group.adders)
				bindings[tentative.at(node)].keep = false;
		}
		log("ADDER_PROTECT_HA groups=%d rejected_groups=%d rejected_adders=%d\n",
		    GetSize(groups), rejected_groups, rejected_adders);
	}
};

struct AdderProtectPass : Pass {
	AdderProtectPass() : Pass(protection_command, "protect area-saving full and half adders") {}

	void help() override
	{
		log("    %s -manifest <manifest-file>\n", protection_command);
		log("\n");
		log("Replace disjoint scalar adder cuts in the current top module with FAX1 or\n");
		log("HAX1 cells, and write the protected instances for DC map-only. The library\n");
		log("cell declarations and areas must be imported using read_liberty -lib.\n");
		log("Set the input library path in the datapath.liberty scratchpad key.\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		log_header(design, "Executing ADDER_PROTECT pass.\n");
		std::string manifest_path;
		size_t index = 1;
		for (; index < args.size(); ++index) {
			if (args[index] == "-manifest" && index + 1 < args.size())
				manifest_path = args[++index];
			else
				break;
		}
		extra_args(args, index, design);
		rewrite_filename(manifest_path);
		auto *module = design->top_module();
		if (manifest_path.empty() || !module)
			log_cmd_error("adder_protect needs a top module and -manifest.\n");

		std::ofstream manifest(manifest_path);
		if (!manifest)
			log_cmd_error("Cannot open adder protection manifest %s.\n", manifest_path);
		const auto compressors = dadda::take(design, module);
		AdderProtection protection(module, read_areas(design), !compressors.empty());
		auto cuts = protection.candidates(compressors);
		std::vector<Binding> bindings;
		protection.select(true, cuts.full, bindings);
		protection.select(false, cuts.half, bindings);
		if (!bindings.empty()) {
			auto liberty_path = design->scratchpad_get_string("datapath.liberty");
			if (liberty_path.empty())
				log_cmd_error("adder_protect needs the datapath.liberty scratchpad path.\n");
			const auto &library = cover::library(liberty_path);
			const VerilogNames names(module);
			QuoteNetlist(protection, names, bindings).select_groups(library, bindings);
			if (std::any_of(bindings.begin(), bindings.end(), [](const Binding &binding) { return binding.keep; })) {
				auto raw = QuoteNetlist(protection, names, {}).quote(library);
				auto mixed = QuoteNetlist(protection, names, bindings).quote(library);
				log("ADDER_PROTECT_QUOTE raw_u=%lld mixed_u=%lld veto=%d\n",
				    static_cast<long long>(raw), static_cast<long long>(mixed), mixed > raw);
				if (mixed > raw)
					bindings.clear();
			}
		}
		int full = 0, half = 0;
		std::vector<std::string> instances;
		const auto removed = protection.deleted(bindings);
		for (const auto &binding : bindings) {
			if (!binding.keep)
				continue;
			const auto &nets = binding.cut.nets;
			bool is_full = binding.type == fax;
			auto name = stringf("protect_%s_%05d", is_full ? "fa" : "ha", binding.ordinal);
			auto *cell = module->addCell(RTLIL::escape_id(name), binding.type);
			cell->setPort(ID::A, nets[A]);
			cell->setPort(ID::B, nets[B]);
			if (is_full)
				cell->setPort(ID::C, nets[C]);
			cell->setPort(ID(YS), nets[S]);
			cell->setPort(ID(YC), nets[M]);
			instances.push_back(binding.type.unescape() + " " + name);
			++(is_full ? full : half);
		}
		std::sort(instances.begin(), instances.end());
		for (const auto &instance : instances)
			manifest << instance << '\n';
		for (auto *cell : removed)
			module->remove(cell);
		manifest.close();
		if (!manifest)
			log_cmd_error("Cannot write adder protection manifest %s.\n", manifest_path);
		log("ADDER_PROTECT FAX1=%d HAX1=%d removed=%d\n", full, half, GetSize(removed));
	}
} AdderProtectPass;

PRIVATE_NAMESPACE_END
