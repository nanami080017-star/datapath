struct SelectorCut {
    SigSpec word;
    Cell *cell;
    Cut cut;
};

using ProductShape = std::pair<int, int>;

static bool cut_closed(Forest &forest, const Cut &cut, const pool<SigSpec> &roots,
                       const pool<Cell *> &captured)
{
    return std::all_of(cut.postorder.begin(), cut.postorder.end(), [&](const SigSpec &word) {
        return roots.count(word) || forest.closed(word, captured);
    });
}

static std::vector<std::vector<int>> cut_groups(const std::vector<SelectorCut> &cuts,
                                                const dict<SigSpec, int> &products)
{
    std::vector<int> parent(GetSize(cuts));
    for (int i = 0; i < GetSize(parent); ++i)
        parent[i] = i;
    auto representative = [&](int i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    auto join = [&](auto &owners, const auto &key, int i) {
        auto [owner, fresh] = owners.emplace(key, i);
        if (!fresh)
            parent[representative(i)] = representative(owner->second);
    };

    dict<Cell *, int> selector_owners;
    dict<SigSpec, int> product_owners;
    for (int i = 0; i < GetSize(cuts); ++i) {
        for (Cell *cell : cuts[i].cut.captured)
            join(selector_owners, cell, i);
        for (const auto &[word, guard] : cuts[i].cut.leaves)
            if (products.count(word))
                join(product_owners, word, i);
    }

    dict<int, int> groups;
    std::vector<std::vector<int>> result;
    for (int i = 0; i < GetSize(cuts); ++i) {
        auto [entry, fresh] = groups.emplace(representative(i), GetSize(result));
        if (fresh)
            result.emplace_back();
        result[entry->second].push_back(i);
    }
    return result;
}

static std::map<ProductShape, std::vector<int>> closed_product_cohorts(
    Forest &forest, const std::vector<int> &group, const std::vector<SelectorCut> &cuts,
    const dict<SigSpec, int> &products, const pool<Cell *> &captured, bool mixed)
{
    std::map<ProductShape, std::vector<int>> cohorts;
    pool<int> seen;
    for (int i : group)
        for (const auto &[word, guard] : cuts[i].cut.leaves) {
            auto product = products.find(word);
            if (product == products.end() || !seen.insert(product->second).second ||
                !forest.closed(word, captured))
                continue;
            int member = product->second;
            const auto &row = forest.rows[member];
            bool sign = forest.products.at(row.root).sign;
            cohorts[{GetSize(row.factors), sign}].push_back(member);
            if (mixed)
                cohorts[{GetSize(row.factors), 2}].push_back(member);
        }
    for (auto it = cohorts.begin(); it != cohorts.end();) {
        auto [arity, kind] = it->first;
        if (kind == 2 && !(cohorts.count({arity, 0}) && cohorts.count({arity, 1})))
            it = cohorts.erase(it);
        else
            ++it;
    }
    return cohorts;
}

struct ProductTrees {
    struct Node {
        int width, input, left, right;
        bool sign;
    };

    dict<std::vector<int>, int> inputs;
    dict<std::tuple<int, int, int, bool>, int> pairs;
    std::vector<Node> nodes;
    int64_t cost = 0;

    int input(const RoutedWords &routes, int index)
    {
        const auto &word = routes.words[index];
        auto [entry, fresh] = inputs.emplace(word, GetSize(nodes));
        if (fresh)
            nodes.push_back({GetSize(word), index, -1, -1, false});
        return entry->second;
    }

    int multiply(std::vector<int> operands, int width, bool sign)
    {
        // Hash identical nodes across roots. Each root still has its own
        // operands whenever the same control assignment requests distinct rows.
        while (GetSize(operands) > 1) {
            std::stable_sort(operands.begin(), operands.end(), [&](int a, int b) {
                return nodes[a].width > nodes[b].width;
            });
            int a = operands.back();
            operands.pop_back();
            int b = operands.back();
            if (a > b)
                std::swap(a, b);
            int w = std::min(width, nodes[a].width + nodes[b].width);
            auto [entry, fresh] = pairs.emplace(std::make_tuple(a, b, w, sign), GetSize(nodes));
            if (fresh) {
                cost += Forest::partial_products(nodes[a].width, nodes[b].width, w);
                nodes.push_back({w, -1, a, b, sign});
            }
            operands.back() = entry->second;
        }
        return operands.front();
    }

    std::vector<SigSpec> emit(Module *module, const std::vector<SigSpec> &lanes) const
    {
        std::vector<SigSpec> values;
        for (const auto &node : nodes) {
            if (node.input >= 0) {
                values.push_back(lanes[node.input]);
            } else {
                auto result = module->addWire(NEW_ID, node.width);
                module->addMul(NEW_ID, values[node.left], values[node.right], result, node.sign);
                values.emplace_back(result);
            }
        }
        return values;
    }
};

static RoutedWords route_cut_output(Forest &forest, const std::vector<SigSpec> &words,
                                    const std::vector<int> &guards)
{
    RoutedWords decoded(forest), decision(forest);
    decoded.route(words, guards, true);
    auto direct = decision.routes->bounded_direct_word(words, guards, decoded.cost());
    if (direct) {
        decision.append(std::move(*direct));
        return decision;
    }
    return decoded;
}

static bool independent_routes(Forest &forest, const pool<SigBit> &signals, const pool<Cell *> &targets)
{
    std::vector<Cell *> pending;
    pool<Cell *> visited;
    auto add_drivers = [&](SigBit bit) {
        auto it = forest.walker.signal_drivers.find(bit);
        if (it != forest.walker.signal_drivers.end())
            for (const auto &driver : it->second)
                if (visited.insert(driver.cell).second)
                    pending.push_back(driver.cell);
    };

    for (SigBit bit : signals)
        add_drivers(bit);
    for (std::size_t i = 0; i < pending.size(); ++i) {
        auto cell = pending[i];
        if (targets.count(cell))
            return false;
        auto inputs = forest.walker.cell_inputs.find(cell);
        if (inputs != forest.walker.cell_inputs.end())
            for (SigBit bit : inputs->second)
                add_drivers(bit);
    }
    return true;
}

struct JointProductPlan {
    struct Output {
        int cut, result;
        RoutedWords route;
    };

    std::vector<int> members;
    int64_t gain;
    bool sign;
    std::vector<Output> outputs;
    RoutedWords lanes;
    ProductTrees trees;
    std::unique_ptr<RoutedProductTrees> typed_trees;

    int apply(Forest &forest, const std::vector<SelectorCut> &cuts, bool pairs_only) const
    {
        auto module = forest.module;
        auto prefix = (pairs_only ? "$matrix_product_pair_joint$" : "$matrix_product_joint$") +
                      cuts[outputs.front().cut].cell->name.str();
        auto input = lanes.emit(module, prefix);
        auto values = typed_trees && typed_trees->changed ? typed_trees->emit(module, input) : trees.emit(module, input);
        if (typed_trees)
            log("MATRIX_PRODUCT_TREE_ROUTE module=%s alternatives=%d greedy_cost=%lld selected_cost=%lld "
                "greedy_booth=%d selected_booth=%d changed=%d\n",
                log_id(module), typed_trees->alternatives, static_cast<long long>(typed_trees->greedy_cost),
                static_cast<long long>(typed_trees->cost), typed_trees->greedy_booth, typed_trees->selected_booth,
                typed_trees->changed);
        int output_bits = 0;
        for (const auto &output : outputs) {
            const auto &cut = cuts[output.cut];
            dict<SigBit, SigBit> replacement;
            if (output.result >= 0) {
                auto value = resized(values[output.result], GetSize(cut.word), sign);
                for (int bit = 0; bit < GetSize(value); ++bit)
                    replacement[cut.word[bit]] = value[bit];
            }
            auto y = cut.cell->getPort(ID::Y);
            auto data = output.route.emit(module, prefix + "$out" + std::to_string(output.cut), replacement);
            output_bits += output.route.cost();
            module->remove(cut.cell);
            module->connect(y, data.front());
        }
        log("%s module=%s cuts=%d moved_products=%d multipliers=%d "
            "lane_mux_bits=%d output_mux_bits=%d objective_gain=%lld\n",
            pairs_only ? "MATRIX_PRODUCT_PAIR_JOINT" : "MATRIX_PRODUCT_JOINT",
            log_id(module), GetSize(outputs), GetSize(members), typed_trees ? typed_trees->multipliers : GetSize(trees.pairs),
            lanes.cost(), output_bits, static_cast<long long>(gain));
        return GetSize(outputs);
    }
};

static std::optional<JointProductPlan> joint_product_cuts(Forest &forest, const std::vector<SelectorCut> &cuts,
    const std::vector<int> &group, const dict<SigSpec, int> &products, int64_t single_gain,
    ForestTrees *source, int mode)
{
    if (GetSize(group) < 2)
        return std::nullopt;

    pool<SigSpec> roots;
    pool<Cell *> selectors, captured;
    for (int i : group) {
        roots.insert(cuts[i].word);
        selectors.insert(cuts[i].cell);
        captured.insert(cuts[i].cut.captured.begin(), cuts[i].cut.captured.end());
    }
    for (int i : group)
        if (!cut_closed(forest, cuts[i].cut, roots, captured))
            return std::nullopt;

    auto &bdd = forest.guards.bdd;
    auto cohorts = closed_product_cohorts(forest, group, cuts, products, captured, source != nullptr);
    std::optional<JointProductPlan> best;
    int64_t best_gain = single_gain;
    for (const auto &[shape, members] : cohorts) {
        if (GetSize(members) < 2)
            continue;

        dict<SigSpec, int> selected;
        auto targets = selectors;
        int64_t separate_cost = 0;
        for (int member : members) {
            const auto &row = forest.rows[member];
            selected.emplace(forest.products.at(row.root).output, member);
            targets.insert(row.root);
            targets.insert(row.internal.begin(), row.internal.end());
            separate_cost += row_tree_cost(forest, member);
        }

        const auto [arity, kind] = shape;
        bool sign = kind != 0;
        std::vector<JointProductPlan::Output> outputs;
        std::vector<int> offsets, widths;
        RoutedWords decision(forest), decoded(forest);
        int output_bits = 0;
        for (int i : group) {
            const auto &cut = cuts[i];
            std::vector<SigSpec> output_words;
            std::vector<int> output_guards;
            std::vector<int> local_members, guards;
            int product_guard = 0;
            for (const auto &[word, guard] : cut.cut.leaves) {
                auto product = selected.find(word);
                if (product == selected.end()) {
                    output_words.push_back(word);
                    output_guards.push_back(guard);
                } else {
                    local_members.push_back(product->second);
                    guards.push_back(guard);
                    product_guard = bdd.either(product_guard, guard);
                }
            }

            offsets.push_back(-1);
            widths.push_back(GetSize(cut.word));
            if (!local_members.empty()) {
                offsets.back() = GetSize(decision.words);
                for (const auto &column : factor_columns(forest, local_members, sign, kind == 2)) {
                    decision.route(column, guards, false);
                    decoded.route(column, guards, true);
                }
                output_words.push_back(cut.word);
                output_guards.push_back(product_guard);
            }
            auto output = route_cut_output(forest, output_words, output_guards);
            output_bits += output.cost();
            outputs.push_back({i, -1, std::move(output)});
        }

        // Decoding a selector can expose an old product as a BDD atom.
        // The replacement may only consume values outside the removed rows.
        bool independent_outputs = true;
        for (int o = 0; o < GetSize(outputs) && independent_outputs; ++o) {
            const auto &output = outputs[o];
            auto signals = output.route.routes->inputs(output.route.ports);
            if (offsets[o] >= 0)
                for (SigBit bit : cuts[output.cut].word)
                    signals.erase(bit);
            independent_outputs = independent_routes(forest, signals, targets);
        }
        if (!independent_outputs)
            continue;

        RoutedWords *best_lanes = nullptr;
        ProductTrees best_trees;
        std::unique_ptr<RoutedProductTrees> best_typed_trees;
        std::vector<int> best_results;
        for (RoutedWords *lanes : {&decision, &decoded}) {
            ProductTrees trees;
            std::unique_ptr<RoutedProductTrees> typed_trees;
            std::vector<int> results;
            int64_t gain;
            if (source) {
                typed_trees = std::make_unique<RoutedProductTrees>(source->dag.cost, *lanes, offsets, widths,
                                                                  arity, sign, mode == 2);
                gain = source->removable_cost(members) - typed_trees->cost -
                       int64_t(lanes->cost() + output_bits) * ProductCost::mux;
            }
            if (typed_trees && typed_trees->changed) {
                for (int o = 0; o < GetSize(offsets); ++o)
                    results.push_back(offsets[o] < 0 ? -1 : o);
            } else {
                for (int o = 0; o < GetSize(outputs); ++o) {
                    int result = -1;
                    if (offsets[o] >= 0) {
                        std::vector<int> operands;
                        for (int j = 0; j < arity; ++j)
                            operands.push_back(trees.input(*lanes, offsets[o] + j));
                        result = trees.multiply(std::move(operands), widths[o], sign);
                    }
                    results.push_back(result);
                }
                if (!source)
                    gain = separate_cost - trees.cost - lanes->cost() - output_bits;
            }
            // Packed input muxes can depend on every output feeding their
            // inputs at word level, even if particular bits are independent.
            if (gain <= best_gain ||
                !independent_routes(forest, lanes->routes->inputs(lanes->ports), targets))
                continue;
            best_gain = gain;
            best_lanes = lanes;
            best_trees = std::move(trees);
            best_typed_trees = std::move(typed_trees);
            best_results = std::move(results);
        }
        if (best_lanes) {
            for (int i = 0; i < GetSize(outputs); ++i)
                outputs[i].result = best_results[i];
            best = JointProductPlan{members, best_gain, sign, std::move(outputs), std::move(*best_lanes),
                                    std::move(best_trees), std::move(best_typed_trees)};
        }
    }
    return best;
}
