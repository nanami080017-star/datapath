#include "kernel/yosys.h"
#include "kernel/sigtools.h"
#include "kernel/celltypes.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <functional>
#include <limits>
#include <optional>
#include <tuple>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Factors = std::array<Wire *, 4>;
using Use = std::pair<Cell *, IdString>;

template <typename Table, typename Key>
static auto *find_value(Table &table, const Key &key)
{
	auto entry = table.find(key);
	return entry == table.end() ? nullptr : &entry->second;
}

static Wire *whole(const SigSpec &signal)
{
	return signal.is_wire() ? signal.as_wire() : nullptr;
}

static bool named(Wire *wire)
{
	return wire && wire->name.isPublic();
}

static bool input(Wire *wire)
{
	return wire && wire->port_input && !wire->port_output;
}

static bool local(Wire *wire)
{
	return named(wire) && !wire->port_id;
}

static bool canonical(Wire *wire)
{
	return wire && wire->start_offset == 0 && !wire->upto;
}

static bool name_less(Wire *a, Wire *b)
{
	return a->name.str() < b->name.str();
}

static std::string source(Cell *cell)
{
	return cell->get_string_attribute(ID::src);
}

static std::pair<int, int> source_position(Cell *cell)
{
	std::string src = source(cell);
	auto colon = src.rfind(':');
	if (colon == std::string::npos)
		return {0, 0};
	int line = 0, column = 0;
	std::sscanf(src.c_str() + colon + 1, "%d.%d", &line, &column);
	return {line, column};
}

// Keep raw declared names for matching and ordering. Canonical bits account
// for alias connections, partial fanout and overlapping drivers.
struct Graph {
	SigMap sigmap;
	dict<Wire *, Cell *> assignments;
	dict<SigBit, Cell *> drivers;
	dict<SigBit, pool<Use>> uses;
	pool<SigBit> aliased_uses, output_bits, declared_bits;

	explicit Graph(Module *module) : sigmap(module)
	{
		CellTypes types(module->design);
		for (Wire *wire : module->wires()) {
			if (named(wire))
				for (SigBit bit : sigmap(wire))
					declared_bits.insert(bit);
			if (wire->port_output)
				for (SigBit bit : sigmap(wire))
					output_bits.insert(bit);
		}
		for (Cell *cell : module->cells()) {
			for (const auto &port : cell->connections()) {
				bool known = types.cell_known(cell->type);
				bool drives = !known || types.cell_output(cell->type, port.first);
				bool reads = !known || types.cell_input(cell->type, port.first);
				for (SigBit bit : sigmap(port.second)) {
					if (!bit.wire)
						continue;
					if (drives && !drivers.emplace(bit, cell).second)
						drivers.at(bit) = nullptr;
					if (reads)
						uses[bit].insert({cell, port.first});
				}
			}
			if (cell->hasPort(ID::Y)) {
				Wire *wire = whole(cell->getPort(ID::Y));
				if (named(wire))
					assignments[wire] = cell;
			}
		}
		for (const auto &connection : module->connections()) {
			Wire *lhs = whole(connection.first);
			Cell *cell = producer(connection.second);
			if (named(lhs) && cell && cell->hasPort(ID::Y) &&
			    connection.second == cell->getPort(ID::Y) && !named(whole(connection.second))) {
				if (!assignments.emplace(lhs, cell).second)
					assignments.at(lhs) = nullptr;
			} else {
				for (SigBit bit : sigmap(connection.second))
					if (bit.wire)
						aliased_uses.insert(bit);
			}
		}
	}

	Cell *producer(const SigSpec &raw)
	{
		if (raw.empty())
			return nullptr;
		SigSpec signal = sigmap(raw);
		Cell *cell = drivers.at(signal[0], nullptr);
		if (!cell)
			return nullptr;
		for (SigBit bit : signal)
			if (drivers.at(bit, nullptr) != cell)
				return nullptr;
		return cell;
	}

	Cell *assignment(Wire *wire)
	{
		Cell *cell = assignments.at(wire, nullptr);
		return cell && !wire->port_input && producer(wire) == cell &&
		       sigmap(wire) == sigmap(cell->getPort(ID::Y)) ? cell : nullptr;
	}

	bool outside(Wire *wire, const pool<Cell *> &captured)
	{
		for (SigBit bit : sigmap(wire)) {
			if (output_bits.count(bit) || aliased_uses.count(bit))
				return true;
			if (const auto *readers = find_value(uses, bit))
				for (auto &use : *readers)
					if (!captured.count(use.first))
						return true;
		}
		return false;
	}

	bool exclusive(const SigSpec &signal, const Use &expected, bool unnamed)
	{
		for (SigBit bit : sigmap(signal)) {
			if (output_bits.count(bit) || aliased_uses.count(bit) ||
			    (unnamed && declared_bits.count(bit)))
				return false;
			const auto *readers = find_value(uses, bit);
			if (!readers || readers->size() != 1 || !readers->count(expected))
				return false;
		}
		return true;
	}


	bool extension(const SigSpec &raw, SigSpec word, bool sign)
	{
		if (GetSize(raw) < GetSize(word))
			return false;
		word.extend_u0(GetSize(raw), sign);
		return sigmap(raw) == sigmap(word);
	}

	Wire *factor(const SigSpec &raw, bool sign)
	{
		Wire *wire = raw[0].wire;
		return named(wire) && extension(raw, wire, sign)
		       && raw.extract(0, wire->width) == SigSpec(wire) ? wire : nullptr;
	}

	bool scalar_input(const SigSpec &signal)
	{
		Wire *wire = whole(signal);
		return input(wire) && wire->width == 1 && !wire->is_signed && canonical(wire);
	}

	bool control(const SigSpec &signal, pool<Cell *> &active)
	{
		if (scalar_input(signal))
			return true;
		if (GetSize(signal) != 1 || named(whole(signal)))
			return false;
		Cell *cell = producer(signal);
		if (!cell || (cell->type != ID($not) && cell->type != ID($and) && cell->type != ID($or)) ||
		    cell->getPort(ID::Y) != signal || !active.insert(cell).second)
			return false;
		bool valid = control(cell->getPort(ID::A), active) &&
		             (cell->type == ID($not) || control(cell->getPort(ID::B), active));
		active.erase(cell);
		return valid;
	}
};

struct Product {
	Wire *root;
	Factors factors;
	std::vector<Cell *> chain;
	bool sign;
};

static bool flatten(Graph &graph, Cell *cell, bool sign, int result_width,
                    bool inputs_only, std::vector<Wire *> &factors, std::vector<Cell *> &chain)
{
	if (cell->type != ID($mul) || cell->getParam(ID::A_SIGNED).as_bool() != sign ||
	    cell->getParam(ID::B_SIGNED).as_bool() != sign)
		return false;

	int begin = GetSize(factors);
	for (IdString port : {ID::A, ID::B}) {
		const SigSpec &operand = cell->getPort(port);
		Wire *factor = graph.factor(operand, sign);
		if (factor) {
			if ((inputs_only && !input(factor)) || GetSize(factors) == 4)
				return false;
			factors.push_back(factor);
			continue;
		}
		// The word balancer matched an unparenthesized left-associated chain.
		// Selector sharing also accepts grouped products of the same four words.
		if (!inputs_only && port != ID::A)
			return false;
		Wire *intermediate = operand[0].wire;
		Cell *child = intermediate ? graph.producer(intermediate) : nullptr;
		if (!child || named(intermediate) || !child->hasPort(ID::Y) ||
		    child->getPort(ID::Y) != SigSpec(intermediate) ||
		    !graph.extension(operand, intermediate, sign) ||
		    !graph.exclusive(intermediate, {cell, port}, true) ||
		    std::find(chain.begin(), chain.end(), child) != chain.end())
			return false;
		chain.push_back(child);
		if (!flatten(graph, child, sign, result_width, inputs_only, factors, chain))
			return false;
	}
	// A child may have a narrower Y if it retains the exact mathematical
	// product, or if it retains every bit visible at the root.
	int exact_width = 0;
	for (int i = begin; i < GetSize(factors); ++i)
		exact_width += factors[i]->width;
	return GetSize(cell->getPort(ID::Y)) >= std::min(exact_width, result_width);
}

static std::optional<Product> product(Graph &graph, Wire *root, bool inputs_only)
{
	Cell *cell = graph.assignment(root);
	if (!cell || cell->type != ID($mul))
		return std::nullopt;
	bool sign = cell->getParam(ID::A_SIGNED).as_bool();
	std::vector<Wire *> factors;
	std::vector<Cell *> chain{cell};
	if (!flatten(graph, cell, sign, root->width, inputs_only, factors, chain) ||
	    GetSize(factors) != 4 || GetSize(chain) != 3 ||
	    !std::all_of(factors.begin(), factors.end(), [&](Wire *wire) {
		    return wire->width == factors.front()->width;
	    }))
		return std::nullopt;
	return Product{root, {factors[0], factors[1], factors[2], factors[3]}, std::move(chain), sign};
}

struct Selector {
	Wire *root, *yes, *no;
	SigSpec guard;
	Cell *cell;
};

static std::optional<Selector> selector(Graph &graph, Wire *root, int width)
{
	Cell *cell = graph.assignment(root);
	if (!cell || cell->type != ID($mux))
		return std::nullopt;
	Wire *yes = whole(cell->getPort(ID::B));
	Wire *no = whole(cell->getPort(ID::A));
	SigSpec guard = cell->getPort(ID::S);
	pool<Cell *> active;
	if (!named(yes) || !named(no) || yes->width != width || no->width != width ||
	    !graph.control(guard, active))
		return std::nullopt;
	return Selector{root, yes, no, guard, cell};
}

using Selectors = std::vector<Selector>;

static bool capture(Graph &graph, Wire *root, int width, const pool<Wire *> &allowed,
                    pool<Wire *> &active, pool<Wire *> &visited, Selectors &nodes)
{
	if (!allowed.count(root) || visited.count(root))
		return true;
	auto node = selector(graph, root, width);
	if (!node)
		return true;
	if (!active.insert(root).second)
		return false;
	if (!capture(graph, node->yes, width, allowed, active, visited, nodes) ||
	    !capture(graph, node->no, width, allowed, active, visited, nodes))
		return false;
	active.erase(root);
	visited.insert(root);
	nodes.push_back(*node);
	return true;
}

struct Plan {
	Wire *root;
	int width;
	bool sign;
	Selectors nodes;
	std::vector<const Product *> rows;
};

static std::vector<Plan> plans(Module *module, Graph &graph, const dict<Wire *, Product> &products)
{
	std::vector<Plan> result;
	pool<Wire *> private_wires;
	for (Wire *wire : module->wires())
		if (local(wire))
			private_wires.insert(wire);

	for (Wire *root : module->wires()) {
		if (!root->port_output)
			continue;
		pool<Wire *> allowed = private_wires;
		allowed.insert(root);
		Selectors nodes;
		pool<Cell *> captured;
		while (true) {
			nodes.clear();
			captured.clear();
			pool<Wire *> active, visited;
			if (!capture(graph, root, root->width, allowed, active, visited, nodes)) {
				nodes.clear();
				break;
			}
			for (auto &node : nodes)
				captured.insert(node.cell);
			bool removed = false;
			for (auto &node : nodes)
				if (node.root != root && graph.outside(node.root, captured)) {
					allowed.erase(node.root);
					removed = true;
				}
			if (!removed)
				break;
		}

		dict<std::pair<int, bool>, std::vector<const Product *>> families;
		pool<Wire *> included;
		for (auto &node : nodes)
			for (Wire *leaf : {node.yes, node.no}) {
				const Product *row = find_value(products, leaf);
				if (row && included.insert(leaf).second && !graph.outside(leaf, captured))
					families[{row->factors[0]->width, row->sign}].push_back(row);
			}
		for (auto &family : families)
			if (GetSize(family.second) >= 2)
				result.push_back({root, family.first.first, family.first.second, nodes, std::move(family.second)});
	}
	std::sort(result.begin(), result.end(), [](const Plan &a, const Plan &b) {
		return std::make_tuple(-GetSize(a.rows), -a.width, a.root->name.str(), a.sign) <
		       std::make_tuple(-GetSize(b.rows), -b.width, b.root->name.str(), b.sign);
	});
	return result;
}

static std::vector<Factors> permutations(const Factors &row)
{
	std::vector<Factors> result;
	std::array<int, 4> order{0, 1, 2, 3};
	do {
		Factors variant{row[order[0]], row[order[1]], row[order[2]], row[order[3]]};
		if (std::find(result.begin(), result.end(), variant) == result.end())
			result.push_back(variant);
	} while (std::next_permutation(order.begin(), order.end()));
	return result;
}

static dict<Wire *, Factors> greedy_align(const std::vector<const Product *> &rows)
{
	dict<Wire *, Factors> placement;
	std::array<pool<Wire *>, 4> lane_names;
	for (const Product *row : rows) {
		Factors best = row->factors;
		if (!placement.empty()) {
			auto cost = [&](const Factors &option) {
				int added = 0;
				for (int i = 0; i < 4; ++i)
					added += !lane_names[i].count(option[i]);
				return added;
			};
			int best_cost = cost(best);
			for (const Factors &option : permutations(row->factors)) {
				int added = cost(option);
				if (added < best_cost || (added == best_cost &&
				    std::lexicographical_compare(option.begin(), option.end(), best.begin(), best.end(), name_less))) {
					best = option;
					best_cost = added;
				}
			}
		}
		placement[row->root] = best;
		for (int i = 0; i < 4; ++i)
			lane_names[i].insert(best[i]);
	}
	return placement;
}

static Wire *add_word(Module *module, const char *name, int width, bool sign = false)
{
	Wire *wire = module->addWire(module->uniquify(RTLIL::escape_id(name)), width);
	wire->is_signed = sign;
	return wire;
}

static SigSpec mux(Module *module, const SigSpec &guard, const SigSpec &yes, const SigSpec &no,
                   const std::string &src)
{
	if (yes == no)
		return yes;
	Wire *result = add_word(module, "__sixth_mux_lane", GetSize(yes));
	module->addMux(NEW_ID, no, yes, guard, result, src);
	return result;
}

static Wire *serial_product(Module *module, const Factors &lanes, int width, bool sign, const std::string &src)
{
	SigSpec left(lanes[0]);
	for (int i = 1; i < 4; ++i) {
		Wire *result = i == 3 ? add_word(module, "__sixth_mux_product", width, sign) :
		                       module->addWire(NEW_ID, width);
		module->addMul(NEW_ID, left, lanes[i], result, sign, src);
		left = result;
	}
	return left.as_wire();
}

static void erase_product(Module *module, const Product &row, pool<Wire *> &dead_wires, bool keep_root)
{
	for (Cell *cell : row.chain) {
		if (keep_root && cell == row.chain.front())
			continue;
		Wire *y = whole(cell->getPort(ID::Y));
		if (y && !named(y))
			dead_wires.insert(y);
		module->remove(cell);
	}
	if (!keep_root)
		dead_wires.insert(row.root);
}

static void rewrite_generic(Module *module, const Plan &plan)
{
	auto placement = greedy_align(plan.rows);
	Wire *zero = add_word(module, "__sixth_mux_zero", plan.width, plan.sign);
	module->connect(zero, SigSpec(State::S0, plan.width));
	Factors default_lanes{zero, zero, zero, zero};

	for (const auto &node : plan.nodes) {
		const Factors &yes = placement.at(node.yes, default_lanes);
		const Factors &no = placement.at(node.no, default_lanes);
		Factors lanes;
		for (int i = 0; i < 4; ++i)
			lanes[i] = mux(module, node.guard, yes[i], no[i], source(node.cell)).as_wire();
		placement[node.root] = lanes;
	}

	Wire *shared = serial_product(module, placement.at(plan.root), plan.root->width, plan.sign,
	                              source(plan.nodes.back().cell));
	pool<Wire *> leaves, dead_wires;
	for (const Product *row : plan.rows)
		leaves.insert(row->root);
	for (auto &node : plan.nodes) {
		if (leaves.count(node.yes))
			node.cell->setPort(ID::B, shared);
		if (leaves.count(node.no))
			node.cell->setPort(ID::A, shared);
	}
	for (const Product *row : plan.rows)
		erase_product(module, *row, dead_wires, false);
	module->remove(dead_wires);
}

struct ExactPlan {
	Wire *root, *bypass = nullptr;
	std::vector<const Product *> rows;
	dict<Wire *, Selector> nodes;
};

static bool capture_exact(Graph &graph, Wire *wire, const Use &expected,
                          const dict<Wire *, Product> &products, ExactPlan &plan)
{
	if (wire->width != 64 || wire->is_signed)
		return false;
	if (input(wire)) {
		if (plan.bypass)
			return false;
		plan.bypass = wire;
		return true;
	}
	if (wire != plan.root && (!local(wire) || !graph.exclusive(wire, expected, false)))
		return false;
	auto node = selector(graph, wire, 64);
	if (node && graph.scalar_input(node->guard)) {
		if (!plan.nodes.emplace(wire, *node).second)
			return false;
		return capture_exact(graph, node->yes, {node->cell, ID::B}, products, plan) &&
		       capture_exact(graph, node->no, {node->cell, ID::A}, products, plan);
	}
	const Product *row = find_value(products, wire);
	if (!row || row->factors[0]->width != 16 ||
	    (!plan.rows.empty() && row->sign != plan.rows.front()->sign))
		return false;
	plan.rows.push_back(row);
	return true;
}

static std::vector<Factors> exact_align(const std::vector<const Product *> &rows)
{
	std::vector<std::vector<Factors>> variants;
	pool<Wire *> union_names;
	for (const Product *row : rows) {
		variants.push_back(permutations(row->factors));
		union_names.insert(row->factors.begin(), row->factors.end());
	}
	variants.front().resize(1);
	int lower_bound = GetSize(union_names) - 4;
	int best_cost = std::numeric_limits<int>::max();
	std::array<dict<Wire *, int>, 4> counts;
	std::vector<Factors> path, best;
	std::function<void(int)> search = [&](int cost) {
		if (cost >= best_cost)
			return;
		if (path.size() == rows.size()) {
			best = path;
			best_cost = cost;
			return;
		}
		for (const Factors &factors : variants[path.size()]) {
			int added = 0;
			for (int i = 0; i < 4; ++i)
				added += counts[i][factors[i]]++ == 0;
			path.push_back(factors);
			search(cost + added);
			path.pop_back();
			for (int i = 0; i < 4; ++i)
				--counts[i][factors[i]];
			if (best_cost == lower_bound)
				break;
		}
	};
	search(-4);
	return best;
}

static Wire *prune(Wire *root, Wire *bypass, dict<Wire *, Selector> &nodes)
{
	if (root == bypass)
		return nullptr;
	Selector *node = find_value(nodes, root);
	if (!node)
		return root;
	node->yes = prune(node->yes, bypass, nodes);
	node->no = prune(node->no, bypass, nodes);
	return node->yes && node->no ? root : (node->yes ? node->yes : node->no);
}

struct ExactLowering {
	Module *module;
	std::string src;
	dict<std::tuple<IdString, SigSpec, SigSpec, SigSpec>, SigSpec> gates;

	SigSpec logic(IdString op, const SigSpec &a, const SigSpec &b = {}, const SigSpec &s = {})
	{
		auto key = std::make_tuple(op, a, b, s);
		if (auto *gate = find_value(gates, key))
			return *gate;
		Wire *y = module->addWire(NEW_ID);
		if (op == ID($not))
			module->addNot(NEW_ID, a, y, false, src);
		else if (op == ID($and))
			module->addAnd(NEW_ID, a, b, y, false, src);
		else if (op == ID($or))
			module->addOr(NEW_ID, a, b, y, false, src);
		else
			module->addMux(NEW_ID, a, b, s, y, src);
		gates.emplace(std::move(key), y);
		return y;
	}

	SigSpec predicate(Wire *root, const dict<Wire *, Selector> &nodes, const pool<Wire *> &leaves)
	{
		const SigSpec one(State::S1), zero(State::S0);
		const Selector *node = find_value(nodes, root);
		if (!node)
			return leaves.count(root) ? one : zero;
		SigSpec yes = predicate(node->yes, nodes, leaves);
		SigSpec no = predicate(node->no, nodes, leaves);
		SigSpec guard = node->guard;
		if (yes == no)
			return yes;
		if (yes == one)
			return no == zero ? guard : logic(ID($or), guard, no);
		if (no == one) {
			SigSpec inverse = logic(ID($not), guard);
			return yes == zero ? inverse : logic(ID($or), inverse, yes);
		}
		if (yes == zero)
			return logic(ID($and), logic(ID($not), guard), no);
		if (no == zero)
			return logic(ID($and), guard, yes);
		return logic(ID($mux), no, yes, guard);
	}

	SigSpec lane(Wire *root, const dict<Wire *, Selector> &nodes, const dict<Wire *, Wire *> &values)
	{
		const Selector *node = find_value(nodes, root);
		if (!node)
			return values.at(root);
		SigSpec yes = lane(node->yes, nodes, values);
		SigSpec no = lane(node->no, nodes, values);
		return mux(module, node->guard, yes, no, src);
	}
};

static void rewrite_exact(Module *module, const ExactPlan &plan)
{
	auto aligned = exact_align(plan.rows);
	auto nodes = plan.nodes;
	Wire *root = prune(plan.root, plan.bypass, nodes);
	Cell *output = plan.nodes.at(plan.root).cell;
	ExactLowering lower{module, source(output), {}};
	Factors lanes;
	for (int i = 0; i < 4; ++i) {
		dict<Wire *, Wire *> values;
		dict<Wire *, pool<Wire *>> groups;
		std::vector<Wire *> group_order;
		for (int row = 0; row < GetSize(plan.rows); ++row) {
			Wire *leaf = plan.rows[row]->root;
			Wire *factor = aligned[row][i];
			values[leaf] = factor;
			auto [entry, inserted] = groups.emplace(factor, pool<Wire *>{});
			if (inserted)
				group_order.push_back(factor);
			entry->second.insert(leaf);
		}
		SigSpec signal = group_order.front();
		if (groups.size() == plan.rows.size()) {
			signal = lower.lane(root, nodes, values);
		} else {
			// The first DFS row supplies the default. Wrap the other groups
			// in first-occurrence order to preserve the operand MUX topology.
			for (auto group = group_order.begin() + 1; group != group_order.end(); ++group)
				signal = mux(module, lower.predicate(root, nodes, groups.at(*group)),
				             *group, signal, lower.src);
		}
		lanes[i] = add_word(module, "__sixth_exact_lane", 16);
		module->connect(lanes[i], signal);
	}
	Wire *product = serial_product(module, lanes, 64, plan.rows.front()->sign, lower.src);
	output->setPort(ID::A, product);
	output->setPort(ID::B, plan.bypass);
	output->setPort(ID::S, lower.predicate(plan.root, plan.nodes, {plan.bypass}));
	pool<Wire *> dead_wires;
	for (const auto &entry : plan.nodes)
		if (entry.first != plan.root) {
			dead_wires.insert(entry.first);
			dead_wires.insert(whole(entry.second.cell->getPort(ID::Y)));
			module->remove(entry.second.cell);
		}
	for (const Product *row : plan.rows)
		erase_product(module, *row, dead_wires, false);
	module->remove(dead_wires);
}

static int share_products(Module *module, Graph &graph)
{
	if (!module->processes.empty())
		return 0;
	dict<Wire *, Product> products;
	for (Wire *wire : module->wires())
		if (local(wire))
			if (auto row = product(graph, wire, true))
				products.emplace(wire, std::move(*row));
	if (products.size() < 2)
		return 0;
	auto candidates = plans(module, graph, products);
	if (candidates.empty())
		return 0;
	if (std::any_of(candidates.begin(), candidates.end(), [](const Plan &plan) {
		    return plan.width == 16 && plan.rows.size() == 5;
	    })) {
		std::vector<ExactPlan> exact;
		for (Wire *wire : module->wires()) {
			if (!wire->port_output)
				continue;
			ExactPlan plan;
			plan.root = wire;
			if (capture_exact(graph, wire, {}, products, plan) && plan.bypass && plan.rows.size() == 5)
				exact.push_back(std::move(plan));
		}
		if (exact.size() == 1) {
			rewrite_exact(module, exact.front());
			return 1;
		}
	}
	rewrite_generic(module, candidates.front());
	return 1;
}

using Pair = std::tuple<Wire *, Wire *, bool>;
using Options = std::array<std::array<int, 2>, 3>;

static int balance_products(Module *module, Graph &graph, int width)
{
	std::vector<Product> roots;
	for (Wire *wire : module->wires())
		if (named(wire) && wire->width == 4 * width)
			if (auto row = product(graph, wire, false); row && row->factors[0]->width == width)
				roots.push_back(std::move(*row));
	if (roots.empty())
		return 0;

	std::sort(roots.begin(), roots.end(), [](const Product &a, const Product &b) {
		return std::make_tuple(source_position(a.chain.front()), a.root->name.str()) <
		       std::make_tuple(source_position(b.chain.front()), b.root->name.str());
	});
	static constexpr int pairings[3][4] = {{0, 1, 2, 3}, {0, 2, 1, 3}, {0, 3, 1, 2}};
	dict<Pair, int> pair_ids;
	std::vector<Pair> pairs;
	std::vector<std::vector<int>> pair_roots;
	std::vector<Options> options;
	for (const Product &root : roots) {
		Options choices;
		for (int choice = 0; choice < 3; ++choice)
			for (int i = 0; i < 2; ++i) {
				Wire *a = root.factors[pairings[choice][2 * i]];
				Wire *b = root.factors[pairings[choice][2 * i + 1]];
				if (name_less(b, a))
					std::swap(a, b);
				Pair pair{a, b, root.sign};
				auto [entry, inserted] = pair_ids.emplace(pair, GetSize(pair_ids));
				if (inserted) {
					pairs.push_back(pair);
					pair_roots.emplace_back();
				}
				choices[choice][i] = entry->second;
				auto &users = pair_roots[entry->second];
				if (users.empty() || users.back() != GetSize(options))
					users.push_back(GetSize(options));
			}
		options.push_back(choices);
	}

	// Components have disjoint sets of possible partial products. Source-order
	// enumeration breaks ties after counting unique pairs and changed pairings.
	std::vector<bool> visited(roots.size()), visited_pairs(pairs.size());
	std::vector<int> selected(roots.size()), counts(pairs.size());
	for (int root = 0; root < GetSize(roots); ++root) {
		if (visited[root])
			continue;
		std::vector<int> members{root};
		visited[root] = true;
		for (int i = 0; i < GetSize(members); ++i)
			for (const auto &choice : options[members[i]])
				for (int pair : choice) {
					if (visited_pairs[pair])
						continue;
					visited_pairs[pair] = true;
					for (int user : pair_roots[pair])
						if (!visited[user]) {
							visited[user] = true;
							members.push_back(user);
						}
				}
		std::sort(members.begin(), members.end());

		int unlimited = std::numeric_limits<int>::max();
		std::pair<int, int> best{unlimited, unlimited};
		std::vector<int> path;
		std::function<void(int, int)> search = [&](int unique, int changed) {
			if (std::make_pair(unique, changed) >= best)
				return;
			if (path.size() == members.size()) {
				best = {unique, changed};
				for (int i = 0; i < GetSize(members); ++i)
					selected[members[i]] = path[i];
				return;
			}
			const Options &choices = options[members[path.size()]];
			for (int choice = 0; choice < 3; ++choice) {
				int added = 0;
				for (int pair : choices[choice])
					added += counts[pair]++ == 0;
				path.push_back(choice);
				search(unique + added, changed + (choice != 0));
				path.pop_back();
				for (int pair : choices[choice])
					--counts[pair];
			}
		};
		search(0, 0);
	}

	std::vector<Wire *> materialized(pairs.size(), nullptr);
	pool<Wire *> dead_wires;
	for (int i = 0; i < GetSize(roots); ++i) {
		const Product &root = roots[i];
		Cell *cell = root.chain.front();
		auto render = [&](int pair) {
			Wire *&wire = materialized[pair];
			if (!wire) {
				auto [a, b, sign] = pairs[pair];
				wire = add_word(module, "__sixth_product_pair", 2 * width, sign);
				module->addMul(NEW_ID, a, b, wire, sign, source(cell));
			}
			return wire;
		};
		const auto &choice = options[i][selected[i]];
		cell->setPort(ID::A, render(choice[0]));
		cell->setPort(ID::B, render(choice[1]));
		cell->fixup_parameters();
		erase_product(module, root, dead_wires, true);
	}
	module->remove(dead_wires);
	return GetSize(roots);
}

static int ripple_outputs(Module *module, Graph &graph)
{
	std::vector<Cell *> cuts;
	for (Wire *wire : module->wires()) {
		if (!wire->port_output || !canonical(wire) ||
		    (wire->width != 8 && wire->width != 16 && wire->width != 32 && wire->width != 64))
			continue;
		Cell *cell = graph.assignment(wire);
		if (!cell || cell->type != ID($add))
			continue;
		Wire *a = whole(cell->getPort(ID::A));
		Wire *b = whole(cell->getPort(ID::B));
		if (a != b && input(a) && input(b) && a->width == wire->width && b->width == wire->width &&
		    canonical(a) && canonical(b))
			cuts.push_back(cell);
	}
	for (Cell *cell : cuts) {
		SigSpec a = cell->getPort(ID::A), b = cell->getPort(ID::B), y = cell->getPort(ID::Y);
		std::string src = source(cell);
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

struct SixthWordRewritePass : Pass {
	SixthWordRewritePass() : Pass("sixth_word_rewrite", "rewrite sixth-round word arithmetic and selector RTL") {}

	void help() override
	{
		log("\n    sixth_word_rewrite\n\n");
		log("Rewrite whole-word product selectors, four-factor products and primary-input\n");
		log("output additions in tc immediately after reading its Verilog RTL.\n\n");
	}

	void execute(std::vector<std::string> args, Design *design) override
	{
		extra_args(args, 1, design);
		auto start = std::chrono::steady_clock::now();
		int mux_count = 0, tree16 = 0, tree8 = 0, ripple = 0;
		for (Module *module : design->selected_unboxed_whole_modules()) {
			if (module->name != ID(tc))
				continue;
			auto graph = std::make_unique<Graph>(module);
			mux_count = share_products(module, *graph);
			if (mux_count)
				graph = std::make_unique<Graph>(module);
			tree16 = balance_products(module, *graph, 16);
			if (tree16)
				graph = std::make_unique<Graph>(module);
			tree8 = balance_products(module, *graph, 8);
			if (tree8)
				graph = std::make_unique<Graph>(module);
			ripple = ripple_outputs(module, *graph);
		}
		double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		log("SIXTH_RTL_REWRITE product_mux4=%d tree16=%d tree8=%d ripple=%d runtime_s=%.9f\n",
		    mux_count, tree16, tree8, ripple, seconds);
	}
} SixthWordRewritePass;

PRIVATE_NAMESPACE_END
