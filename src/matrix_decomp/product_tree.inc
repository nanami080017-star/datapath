struct TypedProductDag {
    struct Node {
        int width, left, right;
        bool sign;
        int64_t cost;
        SigSpec value;
        int multipliers = 0, booth = 0;
    };

    ProductCost &cost;
    std::vector<Node> nodes;
    dict<std::tuple<int, int, int, bool, bool>, int> products;
    dict<std::tuple<int, int, bool>, SigSpec> anchors;

    explicit TypedProductDag(ProductCost &cost) : cost(cost) {}

    int leaf(int width, SigSpec value = {})
    {
        nodes.push_back({width, -1, -1, false, 0, std::move(value)});
        return GetSize(nodes) - 1;
    }

    int multiply(int a, int b, int width, bool sign, bool allow_anchor = true)
    {
        if (a > b)
            std::swap(a, b);
        width = std::min(width, nodes[a].width + nodes[b].width);
        auto anchor = anchors.find(std::make_tuple(a, b, sign));
        bool available = allow_anchor && anchor != anchors.end() && GetSize(anchor->second) >= width;
        auto [it, fresh] = products.emplace(std::make_tuple(a, b, width, sign, available), GetSize(nodes));
        if (fresh) {
            if (available)
                nodes.push_back({width, -1, -1, sign, 0, anchor->second.extract(0, width)});
            else {
                int wa = std::min(nodes[a].width, width), wb = std::min(nodes[b].width, width);
                nodes.push_back({width, a, b, sign, cost(wa, wb, width, sign), {},
                                 1, ProductCost::booth(wa, wb, width, sign)});
            }
        }
        return it->second;
    }

    std::vector<int> enumerate(const std::vector<int> &factors, int width, bool sign)
    {
        // Positions distinguish equal factors. Interning removes the symmetry
        // between equal factors and between the two sides of a split.
        unsigned end = 1u << GetSize(factors);
        std::vector<std::vector<int>> subsets(end);
        for (int i = 0; i < GetSize(factors); ++i)
            subsets[1u << i] = {factors[i]};
        for (unsigned set = 1; set < end; ++set) {
            if (!(set & (set - 1)))
                continue;
            unsigned first = set & (0u - set);
            auto &trees = subsets[set];
            for (unsigned left = (set - 1) & set; left; left = (left - 1) & set) {
                if (!(left & first))
                    continue;
                for (int a : subsets[left])
                    for (int b : subsets[set ^ left])
                        trees.push_back(multiply(a, b, width, sign));
            }
            std::sort(trees.begin(), trees.end());
            trees.erase(std::unique(trees.begin(), trees.end()), trees.end());
        }
        return std::move(subsets.back());
    }

    void collect(int node, pool<int> &used) const
    {
        const auto &item = nodes[node];
        if (item.cost && used.insert(node).second && item.left >= 0) {
            collect(item.left, used);
            collect(item.right, used);
        }
    }

    SigSpec emit(Module *module, int root)
    {
        auto &node = nodes[root];
        if (node.value.empty()) {
            auto left = emit(module, node.left);
            auto right = emit(module, node.right);
            node.value = module->addWire(NEW_ID, node.width);
            module->addMul(NEW_ID, left.extract(0, std::min(GetSize(left), node.width)),
                           right.extract(0, std::min(GetSize(right), node.width)), node.value, node.sign);
        }
        return node.value;
    }
};

struct ProductChoice {
    int root;
    std::vector<int> paid;
};

struct ProductSelection {
    TypedProductDag &dag;
    std::vector<std::vector<ProductChoice>> rows;
    bool has_original = true;

    ProductChoice choice(int root) const
    {
        pool<int> used;
        dag.collect(root, used);
        return {root, std::vector<int>(used.begin(), used.end())};
    }

    int64_t adjust(std::vector<int> &counts, const ProductChoice &choice, int delta) const
    {
        int64_t change = 0;
        for (int node : choice.paid) {
            int before = counts[node];
            counts[node] += delta;
            change += ((counts[node] > 0) - (before > 0)) * dag.nodes[node].cost;
        }
        return change;
    }

    int64_t objective(const std::vector<int> &options) const
    {
        std::vector<int> counts(GetSize(dag.nodes));
        int64_t cost = 0;
        for (int r = 0; r < GetSize(rows); ++r)
            cost += adjust(counts, rows[r][options[r]], 1);
        return cost;
    }

    std::pair<int, int> incremental_operators(const ProductChoice &choice, const std::vector<int> &counts) const
    {
        int multipliers = 0, booth = 0;
        for (int node : choice.paid) {
            if (counts[node])
                continue;
            multipliers += dag.nodes[node].multipliers;
            booth += dag.nodes[node].booth;
        }
        return {multipliers, booth};
    }

    bool preserves_booth(const ProductChoice &candidate, const ProductChoice &greedy,
                         const std::vector<int> &counts) const
    {
        auto [new_mul, new_booth] = incremental_operators(candidate, counts);
        auto [old_mul, old_booth] = incremental_operators(greedy, counts);
        // Under the same boundary and routing, do not trade a specialized
        // Booth node for generic multiplication on proxy area alone. Actual
        // sharing may still reduce the number of multipliers to realize.
        return new_booth >= old_booth || new_mul < old_mul;
    }

    std::pair<int, int> operators(const std::vector<int> &options) const
    {
        pool<int> nodes;
        for (int r = 0; r < GetSize(rows); ++r) {
            const auto &paid = rows[r][options[r]].paid;
            nodes.insert(paid.begin(), paid.end());
        }
        int multipliers = 0, booth = 0;
        for (int node : nodes) {
            multipliers += dag.nodes[node].multipliers;
            booth += dag.nodes[node].booth;
        }
        return {multipliers, booth};
    }

    bool admissible(const std::vector<int> &options) const
    {
        std::vector<int> counts(GetSize(dag.nodes));
        for (int r = 0; r < GetSize(rows); ++r)
            adjust(counts, rows[r][options[r]], 1);
        for (int r = 0; r < GetSize(rows); ++r) {
            if (!options[r])
                continue;
            const auto &chosen = rows[r][options[r]];
            adjust(counts, chosen, -1);
            bool valid = preserves_booth(chosen, rows[r][0], counts);
            if (!valid)
                return false;
            adjust(counts, chosen, 1);
        }
        return true;
    }

    std::pair<int64_t, std::vector<int>> improve(std::vector<int> options, bool preserve_booth,
                                                  int fixed = -1) const
    {
        std::vector<int> counts(GetSize(dag.nodes));
        int64_t cost = 0;
        for (int r = 0; r < GetSize(rows); ++r)
            cost += adjust(counts, rows[r][options[r]], 1);
        // Each accepted change strictly decreases the union objective.
        bool changed;
        do {
            changed = false;
            for (int r = 0; r < GetSize(rows); ++r) {
                if (r == fixed)
                    continue;
                const auto &row = rows[r];
                cost += adjust(counts, row[options[r]], -1);
                int best = options[r];
                auto marginal = [&](const ProductChoice &candidate) {
                    int64_t increase = 0;
                    for (int node : candidate.paid)
                        if (!counts[node])
                            increase += dag.nodes[node].cost;
                    return increase;
                };
                int64_t best_cost = marginal(row[best]);
                for (int j = 0; j < GetSize(row); ++j) {
                    auto value = marginal(row[j]);
                    if (value < best_cost &&
                        (!preserve_booth || preserves_booth(row[j], row.front(), counts))) {
                        best = j;
                        best_cost = value;
                    }
                }
                changed |= best != options[r];
                options[r] = best;
                cost += adjust(counts, row[best], 1);
            }
        } while (changed);
        return {cost, std::move(options)};
    }

    std::pair<int64_t, std::vector<int>> select(bool force, bool preserve_booth) const
    {
        std::vector<int> greedy(GetSize(rows)), original = greedy;
        for (int r = 0; r < GetSize(rows); ++r)
            if (has_original && GetSize(rows[r]) > 1)
                original[r] = 1;
        auto best = improve(greedy, preserve_booth);
        if (preserve_booth && !admissible(best.second))
            best = {objective(greedy), greedy};
        auto prior = improve(original, preserve_booth);
        if (prior.first < best.first && (!preserve_booth || admissible(prior.second)))
            best = std::move(prior);
        if (force || GetSize(rows) > 1) {
            // Seed an alternative jointly in every row where it exists. This
            // crosses the local barrier of paying for a common subproduct
            // before any second root uses it.
            std::map<int, std::map<int, int>> seeds;
            for (int r = 0; r < GetSize(rows); ++r)
                for (int j = 1 + has_original; j < GetSize(rows[r]); ++j)
                    for (int node : rows[r][j].paid)
                        seeds[node].emplace(r, j);
            bool forced = false;
            for (const auto &[node, uses] : seeds) {
                if (!force && GetSize(uses) < 2)
                    continue;
                auto seed = best.second;
                for (auto [r, j] : uses)
                    seed[r] = j;
                auto trial = improve(std::move(seed), preserve_booth, force ? uses.begin()->first : -1);
                if (((!forced && force) || trial.first < best.first) &&
                    (!preserve_booth || admissible(trial.second))) {
                    best = std::move(trial);
                    forced = true;
                }
            }
        }
        return best;
    }
};

static TypedProductDag::Node original_row_cost(Forest &forest, const Row &row, ProductCost &cost)
{
    TypedProductDag::Node result{0, -1, -1, false, 0, {}};
    result.multipliers = 1 + GetSize(row.internal);
    dict<Cell *, int> widths;
    auto account = [&](Cell *cell) {
        const auto &product = forest.products.at(cell);
        int width = GetSize(product.output);
        auto effective = [&](IdString port) {
            auto word = compact(forest.map(cell->getPort(port)), width, product.sign);
            auto driver = forest.driver(word[0]);
            auto known = widths.find(driver);
            if (known == widths.end())
                return GetSize(word);
            const auto &child = forest.products.at(driver);
            int retained = std::min(GetSize(word), GetSize(child.output));
            if (child.sign == product.sign &&
                resized(child.output.extract(0, retained), width, product.sign) ==
                resized(word, width, product.sign))
                return std::min(retained, known->second);
            return GetSize(word);
        };
        int a = effective(ID::A), b = effective(ID::B);
        widths[cell] = std::min(width, a + b);
        result.cost += cost(a, b, width, product.sign);
        result.booth += ProductCost::booth(a, b, widths[cell], product.sign);
    };
    for (auto it = row.internal.rbegin(); it != row.internal.rend(); ++it)
        account(*it);
    account(row.root);
    return result;
}

struct ForestTrees {
    Forest &forest;
    TypedProductDag dag;
    ProductSelection selection{dag, {}};
    std::vector<int> leaves;
    int alternatives = 0;
    int64_t best_cost;
    bool preserve_booth;

    ForestTrees(Forest &forest, ProductCost &cost, bool preserve_booth)
        : forest(forest), dag(cost), preserve_booth(preserve_booth)
    {
        pool<Cell *> covered;
        std::vector<std::vector<int>> original;
        for (const auto &row : forest.rows) {
            original.push_back(row.factors);
            covered.insert(row.root);
            covered.insert(row.internal.begin(), row.internal.end());
        }
        // A product whose complete output is externally observed already
        // pays for all its bits. Matching it by both typed input words lets
        // another tree read its low bits at zero additional multiplier cost.
        auto input = [&](int id) {
            while (GetSize(leaves) <= id)
                leaves.push_back(-1);
            if (leaves[id] < 0) {
                const auto &factor = forest.factors[id];
                leaves[id] = dag.leaf(factor.width, factor.value);
            }
            return leaves[id];
        };
        for (const auto &[cell, product] : forest.products) {
            if (covered.count(cell))
                continue;
            bool fully_visible = true;
            for (SigBit bit : product.output)
                fully_visible &= forest.visible.count(bit);
            if (!fully_visible)
                continue;
            int width = GetSize(product.output);
            int a = input(forest.atom(compact(forest.map(cell->getPort(ID::A)), width, product.sign)));
            int b = input(forest.atom(compact(forest.map(cell->getPort(ID::B)), width, product.sign)));
            if (a > b)
                std::swap(a, b);
            auto &available = dag.anchors[{a, b, product.sign}];
            if (GetSize(available) < width)
                available = product.output;
        }
        for (const auto &row : original)
            for (int factor : row)
                input(factor);

        int atoms = GetSize(forest.factors);
        forest.plan();
        std::vector<int> translated(GetSize(forest.factors), -1);
        std::function<int(int)> translate = [&](int id) {
            if (translated[id] >= 0)
                return translated[id];
            const auto &factor = forest.factors[id];
            if (factor.left < 0)
                return translated[id] = input(id);
            int a = translate(factor.left), b = translate(factor.right);
            return translated[id] = dag.multiply(a, b, factor.width, factor.sign, false);
        };
        for (int r = 0; r < GetSize(forest.rows); ++r) {
            auto &row = forest.rows[r];
            int greedy = translate(row.factors.front());
            row.factors = original[r];
            auto &options = selection.rows.emplace_back();
            options.push_back(selection.choice(greedy));
            // There are only 3 and 15 labelled binary trees on 3 and 4
            // factors. Longer trees retain the existing Forest plan.
            if (GetSize(row.factors) > 4)
                continue;
            int original_node = GetSize(dag.nodes);
            dag.nodes.push_back(original_row_cost(forest, row, cost));
            options.push_back(selection.choice(original_node));
            std::vector<int> operands;
            for (int factor : row.factors)
                operands.push_back(leaves[factor]);
            const auto &product = forest.products.at(row.root);
            for (int candidate : dag.enumerate(operands, GetSize(product.output), product.sign))
                if (candidate != greedy) {
                    ++alternatives;
                    options.push_back(selection.choice(candidate));
                }
        }
        forest.factors.resize(atoms);
        forest.combined.clear();
        best_cost = selection.select(false, preserve_booth).first;
    }

    int64_t removable_cost(const std::vector<int> &removed)
    {
        pool<int> members(removed.begin(), removed.end());
        ProductSelection remaining{dag, {}};
        for (int r = 0; r < GetSize(selection.rows); ++r)
            if (!members.count(r))
                remaining.rows.push_back(selection.rows[r]);
        return best_cost - remaining.select(false, preserve_booth).first;
    }

    int apply(int mode)
    {
        auto selected = selection.select(mode == 2, preserve_booth);
        std::vector<int> greedy(GetSize(forest.rows)), original = greedy;
        for (int r = 0; r < GetSize(original); ++r)
            if (GetSize(selection.rows[r]) > 1)
                original[r] = 1;
        int kept = 0, enumerated = 0;
        for (int option : selected.second) {
            kept += option == 1;
            enumerated += option >= 2;
        }
        auto chosen = selected.second;
        if (!kept && !enumerated) {
            forest.plan();
            forest.materialize();
        } else {
            for (int r = 0; r < GetSize(chosen); ++r) {
                if (chosen[r] == 1)
                    continue;
                const auto &row = forest.rows[r];
                const auto &product = forest.products.at(row.root);
                auto result = dag.emit(forest.module, selection.rows[r][chosen[r]].root);
                auto output = row.root->getPort(ID::Y);
                forest.module->remove(row.root);
                forest.module->connect(output, resized(result, GetSize(product.output), product.sign));
                for (auto cell : row.internal)
                    forest.module->remove(cell);
            }
        }
        auto [old_mul, old_booth] = selection.operators(greedy);
        auto [new_mul, new_booth] = selection.operators(chosen);
        log("MATRIX_PRODUCT_TREE module=%s alternatives=%d original_cost=%lld greedy_cost=%lld "
            "selected_cost=%lld original_rows=%d enumerated_rows=%d anchors=%d "
            "greedy_mul=%d selected_mul=%d greedy_booth=%d selected_booth=%d changed=%d\n",
            log_id(forest.module), alternatives, static_cast<long long>(selection.objective(original)),
            static_cast<long long>(selection.objective(greedy)), static_cast<long long>(selected.first),
            kept, enumerated, GetSize(dag.anchors), old_mul, new_mul, old_booth, new_booth, kept || enumerated);
        return kept == GetSize(forest.rows) ? 0 : GetSize(forest.rows) - kept;
    }
};
