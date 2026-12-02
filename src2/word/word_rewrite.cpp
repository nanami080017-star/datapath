#include "kernel/yosys.h"
#include "kernel/modtools.h"
#include "area_model.h"
#include "product_arithmetic/product_cost.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <optional>
#include <tuple>
#include <set>
#include <numeric>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Area = int64_t;
using namespace xls_share::characterized;
using product_arithmetic::Kernel;

static SigSpec resized(SigSpec bits, int width, bool sign)
{
	bits.extend_u0(width, sign);
	return bits;
}

static SigSpec compact(SigSpec bits, int width, bool sign)
{
	int n = std::min(GetSize(bits), width);
	while (n > 1 && (sign ? bits[n - 1] == bits[n - 2] : bits[n - 1] == State::S0))
		--n;
	return bits.extract(0, n);
}

static bool signed_mul(const Cell *cell)
{
	return cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool();
}

static bool selector_type(const Cell *cell)
{
	return cell->type.in(ID($mux), ID($pmux));
}

struct Graph {
	ModWalker walk;
	pool<SigBit> observed;
	dict<SigBit, bool> binary_bits;
	dict<SigSpec, bool> disjoint_selects;

	explicit Graph(Module *module) : walk(module->design, module), observed(walk.signal_outputs)
	{
		for (Wire *wire : module->wires())
			if (wire->get_bool_attribute(ID::keep))
				for (SigBit bit : walk.sigmap(wire))
					observed.insert(bit);
	}

	const pool<ModWalker::PortBit> &drivers(SigBit bit) const
	{
		static const pool<ModWalker::PortBit> empty;
		auto it = walk.signal_drivers.find(bit);
		return it == walk.signal_drivers.end() ? empty : it->second;
	}

	const pool<ModWalker::PortBit> &readers(SigBit bit) const
	{
		static const pool<ModWalker::PortBit> empty;
		auto it = walk.signal_consumers.find(bit);
		return it == walk.signal_consumers.end() ? empty : it->second;
	}

	Cell *producer(SigBit bit, int offset) const
	{
		const auto &pins = drivers(bit);
		if (pins.size() != 1 || walk.signal_inputs.count(bit))
			return nullptr;
		const auto &pin = *pins.begin();
		return pin.port == ID::Y && pin.offset == offset ? pin.cell : nullptr;
	}

	Cell *whole_producer(const SigSpec &bits) const
	{
		if (bits.empty())
			return nullptr;
		Cell *cell = producer(bits[0], 0);
		if (!cell || GetSize(cell->getPort(ID::Y)) != GetSize(bits))
			return nullptr;
		for (int i = 0; i < GetSize(bits); ++i)
			if (producer(bits[i], i) != cell)
				return nullptr;
		return cell;
	}

	bool primary(const SigSpec &bits) const
	{
		for (SigBit bit : bits)
			if (!walk.signal_inputs.count(bit) || !drivers(bit).empty())
				return false;
		return true;
	}

	// Case decoders from proc compare the same word to disjoint constant
	// patterns. Inverted scalar guards are the one-bit instance of this test.
	bool onehot(const SigSpec &select)
	{
		auto found = disjoint_selects.find(select);
		if (found != disjoint_selects.end())
			return found->second;
		SigSpec bus;
		pool<SigSpec> values;
		bool valid = true;
		for (SigBit bit : select) {
			if (bit == State::S0)
				continue;
			Cell *cell = producer(bit, 0);
			SigSpec input = bit, value = State::S1;
			if (cell && (cell->type.in(ID($eq), ID($logic_not)) ||
			             (cell->type == ID($not) && GetSize(cell->getPort(ID::A)) == 1))) {
				input = walk.sigmap(cell->getPort(ID::A));
				if (cell->type == ID($eq)) {
					value = walk.sigmap(cell->getPort(ID::B));
					if (input.is_fully_const())
						std::swap(input, value);
				} else {
					value = SigSpec(State::S0, GetSize(input));
				}
			}
			if (!value.is_fully_const() || !value.is_fully_def() ||
			    GetSize(value) != GetSize(input) || (!bus.empty() && bus != input) ||
			    !values.insert(value).second) {
				valid = false;
				break;
			}
			bus = input;
		}
		disjoint_selects[select] = valid;
		return valid;
	}

	bool binary(SigBit bit)
	{
		if (!bit.wire)
			return bit == State::S0 || bit == State::S1;
		auto [it, fresh] = binary_bits.emplace(bit, false);
		if (!fresh)
			return it->second;
		const auto &pins = drivers(bit);
		if (pins.empty())
			return binary_bits.at(bit) = walk.signal_inputs.count(bit);
		if (pins.size() != 1 || walk.signal_inputs.count(bit))
			return false;
		Cell *cell = pins.begin()->cell;
		if (!cell->type.in(ID($mul), ID($add), ID($sub), ID($pos), ID($neg),
		                   ID($not), ID($and), ID($or), ID($xor), ID($xnor), ID($logic_not),
		                   ID($logic_and), ID($logic_or), ID($reduce_and), ID($reduce_or),
		                   ID($reduce_xor), ID($reduce_bool), ID($eq), ID($ne), ID($eqx),
		                   ID($nex), ID($mux), ID($pmux)))
			return false;
		if (cell->type == ID($pmux) && !onehot(walk.sigmap(cell->getPort(ID::S))))
			return false;
		auto inputs = walk.cell_inputs.find(cell);
		if (inputs != walk.cell_inputs.end())
			for (SigBit input : inputs->second)
				if (!binary(input))
					return false;
		// ModWalker contains only wire bits. Constants in the actual RTLIL
		// pins are also part of the definedness test.
		for (const auto &[port, raw] : cell->connections())
			if (cell->input(port))
				for (SigBit input : walk.sigmap(raw))
					if (!input.wire && input != State::S0 && input != State::S1)
						return false;
		auto y = walk.sigmap(cell->getPort(ID::Y));
		if (whole_producer(y) == cell)
			for (SigBit output : y)
				binary_bits[output] = true;
		return binary_bits.at(bit);
	}

	bool binary(const SigSpec &bits)
	{
		for (SigBit bit : bits)
			if (!binary(bit))
				return false;
		return true;
	}

	std::optional<pool<Cell *>> readers_before_fusion(const SigSpec &output) const
	{
		// A product can enter alumacc's additive chain when all remaining
		// readers are one complete additive operand.
		std::optional<std::pair<Cell *, IdString>> addend;
		for (const auto &use : readers(output[0])) {
			Cell *consumer = use.cell;
			if (!consumer->type.in(ID($pos), ID($neg), ID($add), ID($sub)) ||
			    use.offset != 0 || walk.sigmap(consumer->getPort(use.port)) != output ||
			    GetSize(consumer->getPort(ID::Y)) < GetSize(output))
				continue;
			if (addend)
				return std::nullopt;
			addend.emplace(consumer, use.port);
		}
		if (!addend)
			return std::nullopt;
		pool<Cell *> blockers;
		for (SigBit bit : output) {
			if (observed.count(bit))
				return std::nullopt;
			for (const auto &use : readers(bit))
				if (use.cell != addend->first || use.port != addend->second)
					blockers.insert(use.cell);
		}
		return blockers;
	}
};

struct Quote {
	Area area = 0;
	int products = 0, wide = 0, narrow = 0;

	Quote &operator+=(const Quote &rhs)
	{
		area += rhs.area;
		products += rhs.products;
		wide += rhs.wide;
		narrow += rhs.narrow;
		return *this;
	}
};

struct Prices {
	product_arithmetic::ProductPrices table;

	Quote product(int a, int b, int y, bool sign, bool pure)
	{
		auto [area, kernel] = table(a, b, y, sign, pure);
		bool wide = kernel == Kernel::WideRadix8;
		return {area, 1, wide, !wide && kernel != Kernel::Generic};
	}
};
struct Product {
	bool sign;
	std::vector<SigSpec> factors;
};

// Multiplication is associative modulo the observed result width. Before
// expanding an operand, require its retained bits or its exact product.
static bool factors(Graph &graph, Cell *cell, int width, bool sign,
                    std::vector<SigSpec> &out, pool<Cell *> &active, int &bound)
{
	if (!active.insert(cell).second)
		return false;
	bound = 0;
	for (IdString port : {ID::A, ID::B}) {
		auto operand = compact(graph.walk.sigmap(cell->getPort(port)), width, sign);
		Cell *child = graph.producer(operand[0], 0);
		if (child && child->type == ID($mul) && signed_mul(child) == sign && !child->has_keep_attr()) {
			auto y = graph.walk.sigmap(child->getPort(ID::Y));
			int n = std::min(GetSize(operand), GetSize(y));
			auto low = y.extract(0, n);
			if (graph.whole_producer(y) == child &&
			    resized(low, width, sign) == resized(operand, width, sign)) {
				int child_bound;
				if (!factors(graph, child, width, sign, out, active, child_bound) ||
				    n < std::min(width, child_bound))
					return false;
				bound += child_bound;
				continue;
			}
		}
		if (out.size() == 4 || operand.is_fully_const() || !graph.binary(operand))
			return false;
		bound += GetSize(operand);
		out.push_back(std::move(operand));
	}
	active.erase(cell);
	return true;
}

static std::optional<Product> product(Graph &graph, Cell *cell)
{
	Product result{signed_mul(cell), {}};
	pool<Cell *> active;
	int bound;
	if (factors(graph, cell, GetSize(cell->getPort(ID::Y)), result.sign, result.factors, active, bound))
		return result;
	return std::nullopt;
}

template <typename T>
static Area selector_area(const std::vector<T> &data, int width)
{
	pool<T> distinct;
	int entries = 0;
	for (auto it = data.begin() + 1; it != data.end(); ++it)
		if (*it != data.front()) {
			distinct.insert(*it);
			++entries;
		}
	return Area(width) * GetSize(distinct) * mux2 + (entries - GetSize(distinct)) * or2;
}

struct Word {
	IdString type;
	SigSpec bits;
	std::vector<int> inputs;
	int width;
	bool sign;
	Quote quote;
};

struct Words {
	Graph &graph;
	Prices &prices;
	std::vector<Word> nodes;
	std::map<std::tuple<IdString, SigSpec, std::vector<int>, int, bool, bool>, int> index;

	int add(IdString type, SigSpec bits, std::vector<int> inputs, int width, bool sign,
	        Quote quote = {}, bool pure = false)
	{
		auto [entry, fresh] = index.emplace(std::make_tuple(type, bits, inputs, width, sign, pure), GetSize(nodes));
		if (fresh)
			nodes.push_back({type, std::move(bits), std::move(inputs), width, sign, quote});
		return entry->second;
	}

	int leaf(const SigSpec &bits)
	{
		return add(IdString(), bits, {}, GetSize(bits), false);
	}

	int resize(int id, int width, bool sign)
	{
		const auto &node = nodes[id];
		if (node.width == width)
			return id;
		if (node.type.empty())
			return leaf(resized(node.bits, width, sign));
		return add(ID($pos), {}, {id}, width, sign);
	}

	int multiply(int a, int b, int width, bool sign, bool pure)
	{
		if (a > b)
			std::swap(a, b);
		int wa = std::min(nodes[a].width, width), wb = std::min(nodes[b].width, width);
		width = std::min(width, wa + wb);
		return add(ID($mul), {}, {a, b}, width, sign, prices.product(wa, wb, width, sign, pure), pure);
	}

	int select(IdString type, int guard, std::vector<int> data, int width, bool sign)
	{
		for (int &id : data)
			id = resize(id, width, sign);
		if (std::all_of(data.begin(), data.end(), [&](int id) { return id == data.front(); }))
			return data.front();
		const Word &s = nodes[guard];
		if (type == ID($mux) && s.type.empty() && s.bits.is_fully_const())
			return data[s.bits.as_const().as_bool()];

		// opt_reduce groups equal B words and drops those equal to A.
		// Keep the original control bits and data layout when emitting it.
		Area area = selector_area(data, width);
		if (type == ID($mux)) {
			auto constant = [&](int id) {
				return nodes[id].type.empty() && nodes[id].bits.is_fully_def();
			};
			bool a_constant = constant(data[0]), b_constant = constant(data[1]);
			if (a_constant || b_constant)
				area = Area(width) * and2;
			if (width == 1 && a_constant && b_constant)
				area = nodes[data[0]].bits[0] == State::S0 ? 0 : inv;
		}
		data.insert(data.begin(), guard);
		return add(type, {}, std::move(data), width, sign, {area});
	}

	std::vector<int> trees(const std::vector<int> &leaves, int width, bool sign, bool pure)
	{
		// At most four frontier factors. A fixed first position removes the
		// left/right split symmetry; interned words remove equal subtrees.
		int full = (1 << GetSize(leaves)) - 1;
		std::vector<std::vector<int>> subsets(full + 1);
		for (int i = 0; i < GetSize(leaves); ++i)
			subsets[1 << i] = {leaves[i]};
		for (int set = 1; set <= full; ++set) {
			if (!(set & (set - 1)))
				continue;
			int first = set & -set;
			auto &options = subsets[set];
			for (int left = (set - 1) & set; left; left = (left - 1) & set)
				if (left & first)
					for (int a : subsets[left])
						for (int b : subsets[set ^ left])
							options.push_back(multiply(a, b, width, sign, set != full || pure));
			std::sort(options.begin(), options.end());
			options.erase(std::unique(options.begin(), options.end()), options.end());
		}
		return std::move(subsets.back());
	}

	SigSpec emit(int id, std::vector<SigSpec> &values, const std::string &src) const
	{
		if (!values[id].empty())
			return values[id];
		const Word &node = nodes[id];
		if (node.type.empty())
			return values[id] = node.bits;
		std::vector<SigSpec> inputs;
		for (int child : node.inputs)
			inputs.push_back(emit(child, values, src));
		if (node.type == ID($pos))
			return values[id] = resized(inputs.front(), node.width, node.sign);
		Module *module = graph.walk.module;
		SigSpec y = module->addWire(NEW_ID, node.width);
		if (node.type == ID($mul)) {
			module->addMul(NEW_ID, resized(inputs[0], std::min(GetSize(inputs[0]), node.width), node.sign),
			               resized(inputs[1], std::min(GetSize(inputs[1]), node.width), node.sign),
			               y, node.sign, src);
		} else {
			SigSpec b;
			for (int i = 2; i < GetSize(inputs); ++i)
				b.append(inputs[i]);
			if (node.type == ID($mux))
				module->addMux(NEW_ID, inputs[1], b, inputs[0], y, src);
			else
				module->addPmux(NEW_ID, inputs[1], b, inputs[0], y, src);
		}
		return values[id] = y;
	}
};

struct Region {
	struct Node {
		SigSpec value, select;
		IdString type;
		std::vector<int> data;
	};
	Graph &graph;
	std::vector<Node> nodes;
	dict<SigSpec, int> visited;
	pool<SigSpec> active;

	explicit Region(Graph &graph) : graph(graph) {}

	int capture(const SigSpec &value)
	{
		auto found = visited.find(value);
		if (found != visited.end())
			return found->second;
		if (!active.insert(value).second)
			return -1;
		Node node{value, {}, {}, {}};
		Cell *cell = graph.whole_producer(value);
		if (cell && selector_type(cell) && !cell->has_keep_attr()) {
			auto select = graph.walk.sigmap(cell->getPort(ID::S));
			if (graph.binary(select) && (cell->type == ID($mux) || graph.onehot(select))) {
				node.type = cell->type;
				node.select = std::move(select);
				int width = GetSize(value);
				auto a = graph.walk.sigmap(cell->getPort(ID::A));
				auto b = graph.walk.sigmap(cell->getPort(ID::B));
				node.data.push_back(capture(a));
				for (int i = 0; i < GetSize(node.select); ++i)
					node.data.push_back(capture(b.extract(i * width, width)));
				if (std::count(node.data.begin(), node.data.end(), -1))
					return -1;
			}
		}
		active.erase(value);
		int id = GetSize(nodes);
		visited[value] = id;
		nodes.push_back(std::move(node));
		return id;
	}

	// Value IDs at boundary leaves. Missing entries can take any value in
	// the operand projection because the result network uses a bypass there.
	int route(Words &words, std::vector<int> values, int width, bool sign, bool project) const
	{
		for (int i = 0; i < GetSize(nodes); ++i) {
			const Node &node = nodes[i];
			if (node.data.empty())
				continue;
			auto &id = values[i];
			std::vector<int> data;
			bool changed = false;
			int present = -1;
			for (int input : node.data) {
				int v = values[input];
				if (v >= 0)
					present = v;
				changed |= v >= 0;
				data.push_back(v);
			}
			if (!changed)
				continue;
			for (int j = 0; j < GetSize(data); ++j)
				if (data[j] < 0)
					data[j] = project ? present : words.leaf(nodes[node.data[j]].value);
			id = words.select(node.type, words.leaf(node.select), std::move(data), width, sign);
		}
		return values.back();
	}
};

using Rows = std::vector<std::pair<int, const Product *>>;
using Placement = std::vector<std::vector<int>>;

static Placement align(Words &words, const Placement &rows)
{
	int slots = GetSize(rows.front());
	std::vector<pool<int>> sources(slots);
	std::vector<int> widths(slots);
	Placement result;
	for (auto data : rows) {
		// Charge the excess fan-in at the packed lane width. Enumerate
		// commutative row permutations, never combinations of control states.
		auto cost = [&](const std::vector<int> &row) {
			int cost = 0;
			for (int i = 0; i < slots; ++i)
				cost += std::max(widths[i], words.nodes[row[i]].width) *
				        (GetSize(sources[i]) - int(sources[i].count(row[i])));
			return cost;
		};
		auto best = data;
		int best_cost = cost(best);
		std::sort(data.begin(), data.end());
		do {
			int next = cost(data);
			if (next < best_cost) {
				best = data;
				best_cost = next;
			}
		} while (std::next_permutation(data.begin(), data.end()));
		for (int i = 0; i < slots; ++i) {
			sources[i].insert(best[i]);
			widths[i] = std::max(widths[i], words.nodes[best[i]].width);
		}
		result.push_back(std::move(best));
	}
	return result;
}

static std::vector<int> shared_products(const Region &region, Words &words, const Rows &rows,
                                        const Placement &placement, bool grouped, bool pure)
{
	bool sign = rows.front().second->sign;
	int slots = GetSize(placement.front()), width = GetSize(region.nodes.back().value);
	int size = GetSize(region.nodes);
	std::vector<int> lanes;
	for (int i = 0; i < slots; ++i) {
		std::vector<int> values(size, -1);
		dict<int, std::vector<int>> groups;
		int pack = 0;
		for (int r = 0; r < GetSize(rows); ++r) {
			int id = placement[r][i];
			int at = rows[r].first;
			groups[id].push_back(at);
			values[at] = id;
			pack = std::max(pack, words.nodes[id].width);
		}
		if (!grouped || GetSize(groups) == GetSize(rows) || GetSize(groups) == 1) {
			lanes.push_back(region.route(words, std::move(values), pack, sign, true));
			continue;
		}
		int lane = groups.begin()->first;
		const int zero = words.leaf(State::S0), one = words.leaf(State::S1);
		for (auto it = std::next(groups.begin()); it != groups.end(); ++it) {
			std::vector<int> predicate(size, -1);
			for (int r = 0; r < GetSize(rows); ++r)
				predicate[rows[r].first] = zero;
			for (int node : it->second)
				predicate[node] = one;
			int guard = region.route(words, std::move(predicate), 1, false, true);
			lane = words.select(ID($mux), guard, {lane, it->first}, pack, sign);
		}
		lanes.push_back(lane);
	}

	std::vector<int> alternatives;
	for (int root : words.trees(lanes, width, sign, pure)) {
		std::vector<int> values(size, -1);
		root = words.resize(root, width, sign);
		for (const auto &[at, row] : rows)
			values[at] = root;
		alternatives.push_back(region.route(words, std::move(values), width, false, false));
	}
	return alternatives;
}

using Choice = std::vector<std::optional<int>>;
enum RewriteKind { Mux2f, Mux3f, Mux4f, Tree16, Tree8, OtherTree, MixedDepth, RewriteKindCount };
using RewriteCounts = std::array<int, RewriteKindCount>;

struct Netlist {
	struct Original {
		Cell *cell;
		SigSpec output;
		Quote quote;
		std::vector<int> deps;
		std::vector<int> variants;
		dict<int, RewriteKind> variant_kinds;
		std::optional<std::vector<int>> fusion_blockers;
		std::optional<Quote> fused_quote;
	};

	Graph &graph;
	Words words;
	std::vector<Original> originals;
	dict<Cell *, int> ids;
	dict<Cell *, std::array<int, 3>> packed;
	std::vector<int> sinks;
	std::vector<std::pair<int, Region>> regions;
	std::vector<std::vector<int>> new_deps;
	std::map<std::pair<int, int>, std::map<int, int>> seeds;
	int mixed_regions = 0, mixed_rows = 0, mixed_offers = 0, mixed_direct = 0;

	Netlist(Graph &graph, Prices &prices) : graph(graph), words{graph, prices, {}, {}}
	{
		Module *module = graph.walk.module;
		for (Cell *cell : module->cells()) {
			if ((!selector_type(cell) && (cell->type != ID($mul) || !product_arithmetic::standalone_product(cell))) ||
			    cell->has_keep_attr())
				continue;
			auto output = graph.walk.sigmap(cell->getPort(ID::Y));
			if (graph.whole_producer(output) != cell)
				continue;
			ids[cell] = GetSize(originals);
			originals.push_back({cell, std::move(output), {}, {}, {}, {}, std::nullopt, {}});
		}
		pool<int> live;
		for (SigBit bit : graph.observed)
			for (const auto &driver : graph.drivers(bit))
				if (ids.count(driver.cell))
					live.insert(ids.at(driver.cell));
		for (Cell *cell : module->cells()) {
			auto input = graph.walk.cell_inputs.find(cell);
			auto dependencies = input == graph.walk.cell_inputs.end() ? std::vector<int>{} : deps(input->second);
			if (!ids.count(cell)) {
				live.insert(dependencies.begin(), dependencies.end());
				continue;
			}
			auto &old = originals[ids.at(cell)];
			old.deps = std::move(dependencies);
			old.fusion_blockers = fusion_blockers(old.output);
			if (cell->type == ID($mul)) {
				auto [a, b, y] = shape(cell);
				bool sign = signed_mul(cell);
				old.quote = prices.product(a, b, y, sign, graph.binary(old.output));
				if (old.fusion_blockers && (old.quote.wide || old.quote.narrow))
					old.fused_quote = prices.product(a, b, y, sign, false);
			} else {
				int width = GetSize(old.output);
				auto b = graph.walk.sigmap(cell->getPort(ID::B));
				std::vector<SigSpec> data{graph.walk.sigmap(cell->getPort(ID::A))};
				for (int i = 0; i < GetSize(cell->getPort(ID::S)); ++i)
					data.push_back(b.extract(i * width, width));
				old.quote = {selector_area(data, width)};
			}
		}
		sinks.assign(live.begin(), live.end());
	}

	template <typename Bits>
	std::vector<int> deps(const Bits &bits) const
	{
		pool<int> found;
		for (SigBit bit : bits)
			for (const auto &pin : graph.drivers(bit))
				if (ids.count(pin.cell))
					found.insert(ids.at(pin.cell));
		return {found.begin(), found.end()};
	}

	std::optional<std::vector<int>> fusion_blockers(const SigSpec &output) const
	{
		auto readers = graph.readers_before_fusion(output);
		if (!readers)
			return std::nullopt;
		std::vector<int> blockers;
		for (Cell *reader : *readers) {
			auto it = ids.find(reader);
			if (it == ids.end())
				return std::nullopt;
			blockers.push_back(it->second);
		}
		return blockers;
	}

	std::array<int, 3> shape(Cell *cell)
	{
		auto found = packed.find(cell);
		if (found != packed.end())
			return found->second;
		int width = GetSize(cell->getPort(ID::Y));
		auto a = compact(graph.walk.sigmap(cell->getPort(ID::A)), width, signed_mul(cell));
		auto b = compact(graph.walk.sigmap(cell->getPort(ID::B)), width, signed_mul(cell));
		packed[cell] = {GetSize(a), GetSize(b), width};
		auto effective = [&](const SigSpec &word) {
			int n = GetSize(word);
			Cell *producer = graph.whole_producer(word);
			if (producer && producer->type == ID($mul) && signed_mul(producer) == signed_mul(cell))
				n = std::min(n, shape(producer)[2]);
			return n;
		};
		int wa = effective(a), wb = effective(b);
		return packed[cell] = {wa, wb, std::min(width, wa + wb)};
	}

	bool region_root(const Original &item) const
	{
		for (SigBit bit : item.output) {
			if (graph.observed.count(bit))
				return true;
			for (const auto &pin : graph.readers(bit))
				if (!ids.count(pin.cell) || !selector_type(pin.cell) || pin.port == ID::S)
					return true;
		}
		return false;
	}

	bool offer(int old, int option, RewriteKind kind)
	{
		auto &original = originals[old];
		if (!original.variant_kinds.emplace(option, kind).second)
			return false;
		original.variants.push_back(option);
		return true;
	}

	void generate()
	{
		dict<Cell *, Product> products;
		for (const auto &old : originals)
			if (old.cell->type == ID($mul))
				if (auto row = product(graph, old.cell))
					products.emplace(old.cell, std::move(*row));

		for (int id = 0; id < GetSize(originals); ++id) {
			const auto &old = originals[id];
			int width = GetSize(old.output);
			bool pure = !old.fusion_blockers || !old.fusion_blockers->empty();
			auto row = products.find(old.cell);
			if (row != products.end() && GetSize(row->second.factors) == 4) {
				static constexpr int pairs[][4] = {{0, 1, 2, 3}, {0, 2, 1, 3}, {0, 3, 1, 2}};
				bool sign = row->second.sign;
				const auto &f = row->second.factors;
				int factor_width = GetSize(f.front());
				bool uniform = std::all_of(f.begin(), f.end(), [&](const SigSpec &factor) {
					return GetSize(factor) == factor_width;
				});
				RewriteKind kind = uniform && factor_width == 16 && width == 64 ? Tree16 :
				                   uniform && factor_width == 8 && width == 32 ? Tree8 : OtherTree;
				for (const auto &order : pairs) {
					int a = words.multiply(words.leaf(f[order[0]]), words.leaf(f[order[1]]), width, sign, true);
					int b = words.multiply(words.leaf(f[order[2]]), words.leaf(f[order[3]]), width, sign, true);
					int root = words.multiply(a, b, width, sign, pure);
					int option = words.resize(root, width, sign);
					offer(id, option, kind);
					seeds[{false, a}].emplace(id, option);
					seeds[{false, b}].emplace(id, option);
				}
			}
			if (!selector_type(old.cell) || !region_root(old))
				continue;
			Region region(graph);
			int root = region.capture(old.output);
			if (root < 0 || region.nodes[root].data.empty())
				continue;
			std::map<std::pair<int, bool>, Rows> families;
			for (int i = 0; i < GetSize(region.nodes); ++i) {
				const auto &leaf = region.nodes[i];
				if (!leaf.data.empty())
					continue;
				auto it = products.find(graph.whole_producer(leaf.value));
				if (it != products.end())
					families[{GetSize(it->second.factors), it->second.sign}].emplace_back(i, &it->second);
			}
			for (const auto &[key, rows] : families) {
				// An atomic product's two operands are already a binding
				// candidate after alumacc, with the full affine users visible.
				if (GetSize(rows) < 2 || key.first == 2)
					continue;
				RewriteKind kind = key.first == 3 ? Mux3f : Mux4f;
				Placement raw;
				for (const auto &[at, item] : rows) {
					auto &lane = raw.emplace_back();
					for (const SigSpec &factor : item->factors)
						lane.push_back(words.leaf(factor));
				}
				auto aligned = align(words, raw);
				int seed = -1;
				bool has_bypass = GetSize(rows) != std::count_if(region.nodes.begin(), region.nodes.end(),
					[](const Region::Node &node) { return node.data.empty(); });
				for (const auto &[placement, grouped] : std::array{
				         std::make_pair(&raw, false), std::make_pair(&aligned, false),
				         std::make_pair(&aligned, true)})
					for (int option : shared_products(region, words, rows, *placement, grouped, pure || has_bypass)) {
						offer(id, option, kind);
						if (seed < 0)
							seed = option;
					}
				// Several roots may need the same original product. Seeding
				// all of them can expose deletion that no local update sees.
				for (const auto &[at, item] : rows) {
					int original = ids.at(graph.whole_producer(region.nodes[at].value));
					seeds[{true, original}].emplace(id, seed);
				}
			}
			region.visited.clear();
			regions.emplace_back(id, std::move(region));
		}
		update_new_deps();
	}

	void update_new_deps()
	{
		const int first = GetSize(new_deps);
		new_deps.resize(words.nodes.size());
		for (int i = first; i < GetSize(words.nodes); ++i)
			if (words.nodes[i].type.empty())
				new_deps[i] = deps(words.nodes[i].bits);
	}

	void mixed_seed(int root, int option)
	{
		// Identical typed subtrees (including lane predicates) can be
		// shared between distinct observations after simultaneous moves.
		pool<int> seen;
		std::vector<int> pending{option};
		while (!pending.empty()) {
			int id = pending.back();
			pending.pop_back();
			if (!seen.insert(id).second)
				continue;
			auto &node = words.nodes[id];
			if (node.type == ID($mul))
				seeds[{3, id}].emplace(root, option);
			pending.insert(pending.end(), node.inputs.begin(), node.inputs.end());
		}
	}

	void generate_mixed();

	struct {
		std::vector<bool> original, added, new_readers;
		std::vector<int> retained_products, todo;
	} live;

	Quote measure(const Choice &choice)
	{
		Quote quote;
		auto &[original, added, new_readers, retained_products, todo] = live;
		original.assign(originals.size(), false);
		added.assign(words.nodes.size(), false);
		new_readers.assign(originals.size(), false);
		retained_products.clear();
		todo = sinks;
		while (!todo.empty()) {
			int id = todo.back();
			todo.pop_back();
			if (id >= 0) {
				if (original[id])
					continue;
				original[id] = true;
				if (choice[id]) {
					todo.push_back(~*choice[id]);
				} else {
					const auto &node = originals[id];
					if (node.fused_quote)
						retained_products.push_back(id);
					else
						quote += node.quote;
					todo.insert(todo.end(), node.deps.begin(), node.deps.end());
				}
			} else {
				id = ~id;
				if (added[id])
					continue;
				added[id] = true;
				const auto &node = words.nodes[id];
				quote += node.quote;
				for (int input : node.inputs)
					todo.push_back(~input);
				for (int dependency : new_deps[id]) {
					new_readers[dependency] = true;
					todo.push_back(dependency);
				}
			}
		}
		for (int id : retained_products) {
			const auto &old = originals[id];
			const auto &blockers = *old.fusion_blockers;
			bool fused = !new_readers[id] && std::none_of(blockers.begin(), blockers.end(), [&](int reader) {
				return original[reader] && !choice[reader];
			});
			quote += fused ? *old.fused_quote : old.quote;
		}
		return quote;
	}

	static bool improves(const Quote &trial, const Quote &base)
	{
		// With at least as many multipliers, do not lose an eligible wide
		// or narrow specialized implementation on approximate area alone.
		return trial.area < base.area &&
		       (trial.products < base.products ||
		        (trial.wide >= base.wide && trial.wide + trial.narrow >= base.wide + base.narrow));
	}

	struct Selected {
		Choice choice;
		Quote quote;
	};

	void select(Selected &best)
	{
		auto improve = [&](Choice choice, Quote current) {
			bool changed;
			do {
				changed = false;
				for (int i = 0; i < GetSize(originals); ++i) {
					const auto &options = originals[i].variants;
					if (options.empty())
						continue;
					auto old = choice[i], next = old;
					auto try_option = [&](std::optional<int> option) {
						if (option == old)
							return;
						choice[i] = option;
						Quote quote = measure(choice);
						if (improves(quote, current)) {
							current = quote;
							next = option;
						}
					};
					try_option(std::nullopt);
					for (int option : options)
						try_option(option);
					choice[i] = next;
					changed |= old != next;
				}
			} while (changed);
			if (improves(current, best.quote))
				best = {std::move(choice), current};
		};

		improve(best.choice, best.quote);
		for (const auto &[key, owners] : seeds) {
			if (owners.size() < 2)
				continue;
			auto seed = best.choice;
			for (const auto &[owner, option] : owners)
				seed[owner] = option;
			const auto quote = measure(seed);
			improve(std::move(seed), quote);
		}
	}

	RewriteCounts apply(const Choice &choice)
	{
		const auto quote = measure(choice);
		RewriteCounts counts{};
		std::vector<SigSpec> emitted(words.nodes.size());
		std::vector<std::pair<Cell *, SigSpec>> replacements;
		for (int i = 0; i < GetSize(originals); ++i) {
			if (!live.original[i] || !choice[i])
				continue;
			const auto &node = originals[i];
			int option = *choice[i];
			Cell *cell = node.cell;
			replacements.emplace_back(cell, words.emit(option, emitted, cell->get_string_attribute(ID::src)));
			++counts[node.variant_kinds.at(option)];
		}

		Module *module = graph.walk.module;
		for (const auto &[cell, value] : replacements) {
			auto output = cell->getPort(ID::Y);
			module->remove(cell);
			module->connect(output, value);
		}
		// Retained liveness includes every outside consumer of a selected
		// region. Only unreachable modeled cells can be removed.
		if (!replacements.empty())
			for (int i = 0; i < GetSize(originals); ++i)
				if (!live.original[i])
					module->remove(originals[i].cell);
		log("WORD_CHOICES module=%s regions=%d replacements=%d area=%.6f "
		    "products=%d wide=%d narrow=%d mux2f=%d mux3f=%d mux4f=%d "
		    "tree16=%d tree8=%d trees_other=%d\n",
		    log_id(module), counts[Mux2f] + counts[Mux3f] + counts[Mux4f] + counts[MixedDepth], GetSize(replacements),
		    double(quote.area) / scale, quote.products, quote.wide, quote.narrow,
		    counts[Mux2f], counts[Mux3f], counts[Mux4f], counts[Tree16], counts[Tree8], counts[OtherTree]);
		return counts;
	}
};

struct MixedRow {
	int leaf;
	Cell *cell;
	bool sign;
	std::vector<SigSpec> factors;
	std::vector<int> shape;
};

static bool mixed_mul(Graph &graph, Cell *cell, bool sign)
{
	return cell && cell->type == ID($mul) && product_arithmetic::standalone_product(cell) &&
	       signed_mul(cell) == sign && graph.whole_producer(graph.walk.sigmap(cell->getPort(ID::Y))) == cell;
}

// This returns the number of genuine retained bits precisely when the word
// is the corresponding low result or the correctly extended low prefix.
static int mixed_prefix(const SigSpec &value, const SigSpec &output, int width, bool sign)
{
	const auto use = resized(value, width, sign);
	int n = 0;
	while (n < std::min(width, GetSize(output)) && output[n] == use[n])
		++n;
	return n && resized(output.extract(0, n), width, sign) == use ? n : 0;
}

static std::optional<int> append_mixed_factors(Graph &graph, Cell *cell, int width, bool sign,
                                               pool<Cell *> &active, MixedRow &row)
{
	if (!active.insert(cell).second)
		return std::nullopt;
	row.shape.push_back(1);
	int bound = 0;
	for (IdString port : {ID::A, ID::B}) {
		auto value = compact(graph.walk.sigmap(cell->getPort(port)), width, sign);
		Cell *source = graph.producer(value[0], 0);
		if (mixed_mul(graph, source, sign)) {
			auto y = graph.walk.sigmap(source->getPort(ID::Y));
			int retained = mixed_prefix(value, y, width, sign);
			if (retained) {
				const auto factor_start = row.factors.size(), shape_start = row.shape.size();
				auto child = append_mixed_factors(graph, source, width, sign, active, row);
				if (child && retained >= *child) {
					bound = std::min(width, bound + *child);
					continue;
				}
				row.factors.resize(factor_start);
				row.shape.resize(shape_start);
			}
		}
		// An incompatible extension is an opaque word. Its original
		// producer remains a real input and is billed by the module.
		if (value.is_fully_const() || !graph.binary(value)) {
			active.erase(cell);
			return std::nullopt;
		}
		bound = std::min(width, bound + GetSize(value));
		row.factors.push_back(std::move(value));
		row.shape.push_back(0);
	}
	active.erase(cell);
	return bound;
}

static std::optional<MixedRow> mixed_row(const Region &region, int leaf, int width)
{
	auto &graph = region.graph;
	const auto &value = region.nodes[leaf].value;
	if (value.empty())
		return std::nullopt;
	Cell *cell = graph.producer(value[0], 0);
	if (!cell || cell->type != ID($mul))
		return std::nullopt;
	bool sign = signed_mul(cell);
	if (!mixed_mul(graph, cell, sign))
		return std::nullopt;
	auto y = graph.walk.sigmap(cell->getPort(ID::Y));
	int retained = mixed_prefix(value, y, width, sign);
	if (!retained)
		return std::nullopt;
	pool<Cell *> active;
	MixedRow row{leaf, cell, sign, {}, {}};
	auto bound = append_mixed_factors(graph, cell, width, sign, active, row);
	if (!bound || retained < *bound)
		return std::nullopt;
	return row;
}

struct MixedTree {
	struct Node {
		int left, right, first, slots;
	};
	std::vector<Node> nodes;
	int slots = 0;

	int read(const std::vector<int> &shape, int &at)
	{
		int id;
		if (shape.at(at++)) {
			int l = read(shape, at);
			int r = read(shape, at);
			id = GetSize(nodes);
			nodes.push_back({l, r, nodes[l].first, nodes[l].slots + nodes[r].slots});
		} else {
			id = GetSize(nodes);
			nodes.push_back({-1, -1, slots++, 1});
		}
		return id;
	}

	explicit MixedTree(const std::vector<int> &shape)
	{
		int at = 0;
		read(shape, at);
		log_assert(at == GetSize(shape));
	}
};

static void mixed_shape(std::vector<int> &out, int count, bool balanced)
{
	out.push_back(count > 1);
	if (count > 1) {
		int l = balanced ? (count + 1) / 2 : count - 1;
		mixed_shape(out, l, balanced);
		mixed_shape(out, count - l, balanced);
	}
}

// Choose a nonempty share of both legal children where possible. The
// alternate initial placement keeps all factors local to a subtree first.
static void mixed_slots(const MixedTree &tree, int at, int n, bool spread, std::vector<int> &out)
{
	if (!n)
		return;
	const auto &node = tree.nodes[at];
	if (node.slots == 1) {
		out.push_back(node.first);
		return;
	}
	const auto &l = tree.nodes[node.left];
	const auto &r = tree.nodes[node.right];
	int a = std::min(n, l.slots);
	if (spread && n > 1)
		a = std::clamp((n * l.slots + node.slots / 2) / node.slots,
		               std::max(1, n - r.slots), std::min(n - 1, l.slots));
	mixed_slots(tree, node.left, a, spread, out);
	mixed_slots(tree, node.right, n - a, spread, out);
}

using MixedRows = std::vector<const MixedRow *>;

using MixedPlacement = std::vector<std::vector<int>>;

static MixedPlacement mixed_place(const MixedPlacement &factors, const MixedTree &tree, bool spread)
{
	std::map<int, std::vector<int>> slots_by_arity;
	MixedPlacement result;
	for (const auto &values : factors) {
		int arity = GetSize(values);
		auto [entry, fresh] = slots_by_arity.try_emplace(arity);
		if (fresh)
			mixed_slots(tree, GetSize(tree.nodes) - 1, arity, spread, entry->second);
		const auto &slots = entry->second;
		auto &placement = result.emplace_back(tree.slots, -1);
		for (int i = 0; i < arity; ++i)
			placement[slots[i]] = values[i];
	}
	return result;
}

static void mixed_align(const Words &words, const std::vector<int> &order, MixedPlacement &layout)
{
	const int n = GetSize(layout.front());
	std::vector<pool<int>> seen(n);
	std::vector<int> lane_width(n);
	// An empty position has no new input wire. Allow factors
	// to relocate as well as exchange operand roles.
	auto cost = [&](int lane, int id) -> Area {
		int retained = GetSize(seen[lane]);
		int w = lane_width[lane];
		if (id >= 0) {
			retained += !seen[lane].count(id);
			w = std::max(w, words.nodes[id].width);
		}
		return Area(w) * std::max(0, retained - 1);
	};
	for (int row : order) {
		auto &placement = layout[row];
		bool changed;
		do {
			changed = false;
			for (int a = 0; a < n; ++a)
				for (int b = a + 1; b < n; ++b) {
					int x = placement[a], y = placement[b];
					if (cost(a, y) + cost(b, x) < cost(a, x) + cost(b, y)) {
						std::swap(placement[a], placement[b]);
						changed = true;
					}
				}
		} while (changed);
		for (int i = 0; i < n; ++i) {
			int id = placement[i];
			if (id >= 0) {
				seen[i].insert(id);
				lane_width[i] = std::max(lane_width[i], words.nodes[id].width);
			}
		}
	}
}

static int mixed_route(const Region &region, Words &words, std::vector<int> values,
                       int width, bool sign, bool grouped)
{
	dict<int, std::vector<int>> groups;
	if (grouped)
		for (int i = 0; i < GetSize(values); ++i)
			if (values[i] >= 0)
				groups[values[i]].push_back(i);
	if (GetSize(groups) < 2)
		return region.route(words, std::move(values), width, sign, true);
	int lane = groups.begin()->first;
	const int zero = words.leaf(State::S0), one = words.leaf(State::S1);
	for (auto group = std::next(groups.begin()); group != groups.end(); ++group) {
		std::vector<int> predicate(values.size(), -1);
		for (int i = 0; i < GetSize(values); ++i)
			if (values[i] >= 0)
				predicate[i] = zero;
		for (int i : group->second)
			predicate[i] = one;
		int guard = region.route(words, std::move(predicate), 1, false, true);
		lane = words.select(ID($mux), guard, {lane, group->first}, width, sign);
	}
	return lane;
}

struct MixedBranch {
	int value;
	std::vector<int> widths;
};

static int mixed_emit_plan(const Region &region, Words &words, const MixedTree &tree,
                           const MixedRows &rows, const MixedPlacement &layout, int observed_width,
                           bool sign, bool grouped, bool pure, bool output_bypass)
{
	std::vector<MixedBranch> branches;
	const int row_count = GetSize(rows), size = GetSize(region.nodes);
	for (const auto &node : tree.nodes) {
		std::vector<int> values(size, -1);
		std::vector<int> widths(row_count);
		if (node.slots == 1) {
			for (int r = 0; r < row_count; ++r) {
				int id = layout[r][node.first];
				if (id >= 0) {
					values[rows[r]->leaf] = id;
					widths[r] = words.nodes[id].width;
				}
			}
		} else {
			const auto &l = branches[node.left], &r = branches[node.right];
			int lw = 0, rw = 0;
			bool bypass = false;
			for (int i = 0; i < row_count; ++i) {
				int a = l.widths[i], b = r.widths[i];
				widths[i] = std::min(observed_width, a + b);
				if (a && b) {
					lw = std::max(lw, a);
					rw = std::max(rw, b);
				} else if (a || b) {
					bypass = true;
				}
			}
			// A longest row occupies every position, so each full tree
			// join is a real multiply in at least one observed state.
			bool pure_node = node.slots != tree.slots || pure || bypass || output_bypass;
			int product = words.multiply(words.resize(l.value, lw, sign), words.resize(r.value, rw, sign),
			                             observed_width, sign, pure_node);
			for (int i = 0; i < row_count; ++i) {
				const int a = l.widths[i], b = r.widths[i];
				if (a || b)
					values[rows[i]->leaf] = a && b ? product : a ? l.value : r.value;
			}
		}
		int width = *std::max_element(widths.begin(), widths.end());
		int lane = mixed_route(region, words, std::move(values), width, sign, grouped);
		branches.push_back({lane, std::move(widths)});
	}

	// Only complete participating leaves read the new word. All other
	// leaves remain in the original selector network at their full width.
	std::vector<int> values(size, -1);
	int lane = words.resize(branches.back().value, observed_width, sign);
	for (const auto *row : rows)
		values[row->leaf] = lane;
	return region.route(words, std::move(values), observed_width, false, false);
}

void Netlist::generate_mixed()
{
	std::map<std::vector<int>, MixedTree> trees;
	for (const auto &[id, region] : regions) {
		const auto &old = originals[id];
		const int width = GetSize(old.output);
		std::vector<MixedRow> extracted;
		int leaves = 0;
		for (int leaf = 0; leaf < GetSize(region.nodes); ++leaf) {
			if (!region.nodes[leaf].data.empty())
				continue;
			++leaves;
			if (auto row = mixed_row(region, leaf, width))
				extracted.push_back(std::move(*row));
		}
		std::array<MixedRows, 3> groups, residuals;
		for (const auto &row : extracted) {
			groups[row.sign].push_back(&row);
			groups[2].push_back(&row);
			auto product = graph.walk.sigmap(row.cell->getPort(ID::Y));
			if (std::any_of(product.begin(), product.end(), [&](SigBit bit) { return !graph.observed.count(bit); })) {
				residuals[row.sign].push_back(&row);
				residuals[2].push_back(&row);
			}
		}
		// A shared signed lane can also carry unsigned factors with
		// an explicit upper zero. Avoid repeating single-sign groups.
		const int group_count = groups[0].empty() || groups[1].empty() ? 2 : 3;
		const bool pure = !old.fusion_blockers || !old.fusion_blockers->empty();
		const int before = mixed_offers;
		for (int type = 0; type < group_count; ++type) {
			const bool sign = type != 0;
			for (bool residual : {false, true}) {
				const auto &rows = residual ? residuals[type] : groups[type];
				if (rows.size() < 2 || (residual && rows.size() == groups[type].size()))
					continue;
				auto [shortest, longest] = std::minmax_element(rows.begin(), rows.end(),
					[](const MixedRow *a, const MixedRow *b) { return a->factors.size() < b->factors.size(); });
				const int maximum = GetSize((*longest)->factors);
				if (GetSize((*shortest)->factors) == maximum)
					continue;
				std::set<std::vector<int>> shapes;
				for (const auto *row : rows)
					if (GetSize(row->factors) == maximum)
						shapes.insert(row->shape);
				for (bool balanced : {false, true}) {
					std::vector<int> shape;
					mixed_shape(shape, maximum, balanced);
					shapes.insert(std::move(shape));
				}

				MixedPlacement factors;
				for (const auto *row : rows) {
					auto &data = factors.emplace_back();
					for (auto factor : row->factors) {
						if (sign && !row->sign && GetSize(factor) < width)
							factor.append(State::S0);
						data.push_back(words.leaf(factor));
					}
				}
				std::vector<int> order(rows.size());
				std::iota(order.begin(), order.end(), 0);
				std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
					return factors[a].size() > factors[b].size();
				});

				for (const auto &shape : shapes) {
					const auto &tree = trees.try_emplace(shape, shape).first->second;
					std::array<std::set<MixedPlacement>, 2> tried;
					auto propose = [&](const MixedPlacement &placement, bool grouped) {
						// Layouts use the same leaf order even when alignment
						// visits wider rows first. An identical layout interns
						// exactly the same word nodes and final option.
						if (!tried[grouped].insert(placement).second)
							return;
						int value = mixed_emit_plan(region, words, tree, rows, placement, width, sign,
						                            grouped, pure, GetSize(rows) != leaves);
						if (!offer(id, value, MixedDepth))
							return;
						++mixed_offers;
						mixed_direct += residual;
						mixed_seed(id, value);
						for (const auto *row : rows) {
							auto old_product = ids.find(row->cell);
							if (old_product != ids.end())
								seeds[{2, old_product->second}].emplace(id, value);
						}
					};
					for (bool spread : {true, false}) {
						auto placement = mixed_place(factors, tree, spread);
						propose(placement, false);
						mixed_align(words, order, placement);
						propose(placement, false);
						propose(placement, true);
					}
				}
			}
		}
		if (mixed_offers != before) {
			++mixed_regions;
			mixed_rows += GetSize(extracted);
		}
	}
	update_new_deps();
}

static bool unobserved(Graph &graph, const SigSpec &bits)
{
	for (SigBit bit : bits)
		if (graph.observed.count(bit) || !graph.readers(bit).empty())
			return false;
	return true;
}

static int ripple_outputs(Graph &graph)
{
	Module *module = graph.walk.module;
	std::vector<Cell *> cuts;
	for (Cell *cell : module->cells()) {
		if (!cell->type.in(ID($add), ID($alu)) || cell->has_keep_attr())
			continue;
		auto y = graph.walk.sigmap(cell->getPort(ID::Y));
		auto a = graph.walk.sigmap(cell->getPort(ID::A));
		auto b = graph.walk.sigmap(cell->getPort(ID::B));
		int width = GetSize(y);
		// The default prefix has no distinct live carry group until the
		// carry of the fourth input position is used by the sum.
		if (width < 5 || GetSize(a) != width || GetSize(b) != width ||
		    graph.whole_producer(y) != cell || !graph.primary(a) || !graph.primary(b))
			continue;
		pool<SigBit> inputs(a.begin(), a.end());
		inputs.insert(b.begin(), b.end());
		if (GetSize(inputs) != 2 * width)
			continue;
		bool direct = true;
		for (SigBit bit : y)
			direct &= graph.walk.signal_outputs.count(bit) && graph.readers(bit).empty();
		if (!direct)
			continue;
		if (cell->type == ID($alu) &&
		    (graph.walk.sigmap(cell->getPort(ID::CI)) != SigSpec(State::S0) ||
		     graph.walk.sigmap(cell->getPort(ID::BI)) != SigSpec(State::S0) ||
		     !unobserved(graph, graph.walk.sigmap(cell->getPort(ID::X))) ||
		     !unobserved(graph, graph.walk.sigmap(cell->getPort(ID::CO)))))
			continue;
		cuts.push_back(cell);
	}

	for (Cell *cell : cuts) {
		SigSpec a = cell->getPort(ID::A), b = cell->getPort(ID::B), y = cell->getPort(ID::Y);
		std::string src = cell->get_string_attribute(ID::src);
		auto fresh = [&]() { return SigBit(module->addWire(NEW_ID)); };
		module->addXor(NEW_ID, a[0], b[0], y[0], false, src);
		SigBit carry = fresh();
		module->addAnd(NEW_ID, a[0], b[0], carry, false, src);
		for (int i = 1; i < GetSize(y); ++i) {
			SigBit prop = fresh();
			module->addXor(NEW_ID, a[i], b[i], prop, false, src);
			module->addXor(NEW_ID, prop, carry, y[i], false, src);
			if (i + 1 < GetSize(y)) {
				SigBit generate = fresh(), propagate = fresh(), next = fresh();
				module->addAnd(NEW_ID, a[i], b[i], generate, false, src);
				module->addAnd(NEW_ID, prop, carry, propagate, false, src);
				module->addOr(NEW_ID, generate, propagate, next, false, src);
				carry = next;
			}
		}
		module->remove(cell);
	}
	return GetSize(cuts);
}

struct MixedDepthPass : Pass {
	MixedDepthPass() : Pass("mixed_depth", "share different-depth products selected in one word region") {}

	void help() override
	{
		log("\n    mixed_depth\n");
		log("Choose among existing products, paired trees and shared operand lanes in tc.\n");
		log("Run after proc and before wreduce/alumacc. Quote narrow products using the array16 model.\n\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		auto start = std::chrono::steady_clock::now();
		extra_args(args, 1, design);
		RewriteCounts counts{};
		Prices prices;
		for (Module *module : design->selected_unboxed_whole_modules()) {
			if (module->name != ID(tc) || !module->processes.empty())
				continue;
			Graph graph(module);
			Netlist netlist(graph, prices);
			netlist.generate();
			Netlist::Selected selected{Choice(netlist.originals.size()), {}};
			selected.quote = netlist.measure(selected.choice);
			netlist.select(selected);
			const auto before = selected.quote;
			netlist.generate_mixed();
			// Candidates only append interned words and dependencies.
			// The first selection's live graph still has the same quote.
			if (netlist.mixed_offers)
				netlist.select(selected);
			const auto &after = selected.quote;
			counts = netlist.apply(selected.choice);
			log("MIXED_DEPTH module=%s regions=%d leaves=%d candidates=%d paid_bypass_candidates=%d "
			    "commits=%d quoted_before=%lld quoted_after=%lld products_before=%d products_after=%d "
			    "wide_before=%d wide_after=%d narrow_before=%d narrow_after=%d\n",
			    log_id(module), netlist.mixed_regions, netlist.mixed_rows, netlist.mixed_offers,
			    netlist.mixed_direct, counts[MixedDepth], static_cast<long long>(before.area),
			    static_cast<long long>(after.area), before.products, after.products,
			    before.wide, after.wide, before.narrow, after.narrow);
		}
		double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("WORD_REWRITE product_mux4=%d tree16=%d tree8=%d runtime_s=%.9f\n",
		    counts[Mux4f], counts[Tree16], counts[Tree8], seconds);
	}
} MixedDepthPass;

struct OutputRipplePass : Pass {
	OutputRipplePass() : Pass("output_ripple", "lower isolated direct output additions") {}

	void help() override
	{
		log("\n    output_ripple\n");
		log("Lower isolated direct output additions after the word-level sharing passes.\n\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		auto start = std::chrono::steady_clock::now();
		extra_args(args, 1, design);
		int ripple_count = 0;
		for (Module *module : design->selected_unboxed_whole_modules()) {
			if (module->name != ID(tc) || !module->processes.empty())
				continue;
			Graph graph(module);
			ripple_count += ripple_outputs(graph);
		}
		double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("OUTPUT_RIPPLE commits=%d runtime_s=%.9f\n", ripple_count, seconds);
	}
} OutputRipplePass;

PRIVATE_NAMESPACE_END
