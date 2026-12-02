// Included inside the frozen early word pass's namespace.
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
