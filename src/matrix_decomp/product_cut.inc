// Included after Forest so cut planning and reassociation use the same product rows.
struct RoutedWords {
    std::unique_ptr<matrix::Routes> routes;
    matrix::Routes::Ports ports;
    std::vector<std::vector<int>> words;

    explicit RoutedWords(Forest &forest)
        : routes(std::make_unique<matrix::Routes>(forest.guards.bdd, forest.projections))
    {
    }

    void append(std::vector<int> nodes)
    {
        ports[0].insert(ports[0].end(), nodes.begin(), nodes.end());
        words.push_back(std::move(nodes));
    }

    void route(const std::vector<SigSpec> &values, const std::vector<int> &guards, bool decoded)
    {
        append(routes->route_word(values, guards, decoded));
    }

    int cost() const { return routes->mux_bits(ports); }

    std::vector<SigSpec> emit(Module *module, const std::string &name,
                              const dict<SigBit, SigBit> &replacement = {}) const
    {
        auto bits = routes->materialize(module, ports, name, replacement);
        std::vector<SigSpec> result;
        for (const auto &nodes : words) {
            SigSpec word;
            for (int node : nodes)
                word.append(bits[node]);
            result.push_back(std::move(word));
        }
        return result;
    }
};

static RoutedWords route_words(Forest &forest, const std::vector<std::vector<SigSpec>> &columns,
                               const std::vector<int> &guards)
{
    RoutedWords decision(forest), decoded(forest);
    for (const auto &words : columns) {
        decision.route(words, guards, false);
        decoded.route(words, guards, true);
    }
    if (decision.cost() <= decoded.cost())
        return decision;
    return decoded;
}

struct RoutedProductTrees {
    std::unique_ptr<TypedProductDag> dag;
    std::vector<std::pair<int, int>> bindings;
    std::vector<int> roots;
    int64_t cost = 0;
    int64_t greedy_cost = 0;
    int alternatives = 0, changed = 0, multipliers = 0, greedy_booth = 0, selected_booth = 0;

    RoutedProductTrees(ProductCost &estimate, const RoutedWords &lanes, const std::vector<int> &offsets,
                       const std::vector<int> &widths, int arity, bool sign, bool force)
        : dag(std::make_unique<TypedProductDag>(estimate))
    {
        dict<std::vector<int>, int> inputs;
        ProductSelection candidates{*dag, {}, false};
        for (int o = 0; o < GetSize(offsets); ++o) {
            int offset = offsets[o];
            if (offset < 0)
                continue;
            std::vector<int> operands;
            for (int j = 0; j < arity; ++j) {
                int at = offset + j;
                const auto &word = lanes.words[at];
                auto [it, fresh] = inputs.emplace(word, GetSize(dag->nodes));
                if (fresh)
                    bindings.emplace_back(dag->leaf(GetSize(word)), at);
                operands.push_back(it->second);
            }
            auto greedy = operands;
            while (GetSize(greedy) > 1) {
                std::stable_sort(greedy.begin(), greedy.end(), [&](int a, int b) {
                    return dag->nodes[a].width > dag->nodes[b].width;
                });
                int a = greedy.back();
                greedy.pop_back();
                greedy.back() = dag->multiply(a, greedy.back(), widths[o], sign);
            }
            auto &choices = candidates.rows.emplace_back();
            choices.push_back(candidates.choice(greedy.front()));
            if (arity <= 4)
                for (int root : dag->enumerate(operands, widths[o], sign))
                    if (root != greedy.front()) {
                        choices.push_back(candidates.choice(root));
                        ++alternatives;
                    }
        }
        auto selected = candidates.select(force, !force);
        cost = selected.first;
        std::vector<int> greedy(GetSize(candidates.rows));
        greedy_cost = candidates.objective(greedy);
        greedy_booth = candidates.operators(greedy).second;
        std::tie(multipliers, selected_booth) = candidates.operators(selected.second);
        for (int o = 0, i = 0; o < GetSize(offsets); ++o) {
            int choice = offsets[o] < 0 ? -1 : selected.second[i];
            int root = choice < 0 ? -1 : candidates.rows[i++][choice].root;
            roots.push_back(root);
            if (root >= 0)
                changed += choice != 0;
        }
    }

    std::vector<SigSpec> emit(Module *module, const std::vector<SigSpec> &lanes) const
    {
        for (auto [leaf, lane] : bindings)
            dag->nodes[leaf].value = lanes[lane];
        std::vector<SigSpec> values;
        for (int root : roots)
            values.push_back(root < 0 ? SigSpec() : dag->emit(module, root));
        return values;
    }
};

static int64_t tree_cost(std::vector<int> widths, int width)
{
    int64_t cost = 0;
    while (GetSize(widths) > 1) {
        std::sort(widths.begin(), widths.end(), std::greater<int>());
        int a = widths.back();
        widths.pop_back();
        int b = widths.back();
        widths.back() = std::min(width, a + b);
        cost += Forest::partial_products(a, b, width);
    }
    return cost;
}

struct Cut {
    Forest &forest;
    dict<SigSpec, Cell *> &selectors;
    pool<Cell *> active, captured;
    std::vector<SigSpec> postorder;
    dict<SigSpec, int> leaves;

    std::vector<std::pair<SigSpec, int>> arms(Cell *cell)
    {
        auto &bdd = forest.guards.bdd;
        auto a = forest.map(cell->getPort(ID::A));
        auto b = forest.map(cell->getPort(ID::B));
        auto select = forest.map(cell->getPort(ID::S));
        std::vector<std::pair<SigSpec, int>> result;
        int inactive = 1, active = 0;
        for (int i = 0; i < GetSize(select); ++i) {
            auto [lo, hi] = forest.guards.predicate(select[i]);
            if (bdd.both(lo, hi) || bdd.both(active, hi))
                return {};
            result.emplace_back(b.extract(i * GetSize(a), GetSize(a)), hi);
            inactive = bdd.both(inactive, lo);
            active = bdd.either(active, hi);
        }
        result.insert(result.begin(), {std::move(a), inactive});
        return result;
    }

    bool visit(const SigSpec &word)
    {
        auto found = selectors.find(word);
        if (found == selectors.end())
            return true;
        auto cell = found->second;
        if (active.count(cell))
            return false;
        if (captured.count(cell))
            return true;
        auto inputs = arms(cell);
        if (inputs.empty())
            return true;
        active.insert(cell);
        for (const auto &[input, guard] : inputs)
            if (!visit(input))
                return false;
        active.erase(cell);
        captured.insert(cell);
        postorder.push_back(word);
        return true;
    }

    bool collect(const SigSpec &root)
    {
        if (!visit(root) || postorder.empty())
            return false;

        dict<SigSpec, int> masks{{root, 1}};
        auto &bdd = forest.guards.bdd;
        // Accumulate all paths to a selector before propagating to its arms.
        for (auto it = postorder.rbegin(); it != postorder.rend(); ++it) {
            auto cell = selectors.at(*it);
            int demand = masks.at(*it, 0);
            for (const auto &[child, guard] : arms(cell)) {
                int condition = bdd.both(demand, guard);
                if (condition) {
                    auto &mask = masks[child];
                    mask = bdd.either(mask, condition);
                }
            }
            masks.erase(*it);
        }
        leaves = std::move(masks);
        return true;
    }
};

struct CutPlan {
    bool sign;
    int64_t gain;
    int product_guard;
    std::vector<std::pair<SigSpec, int>> bypass;
    RoutedWords lanes;
    std::vector<int> members;
    std::unique_ptr<RoutedProductTrees> trees;
};

static std::vector<std::vector<SigSpec>> factor_columns(Forest &forest,
                                                        const std::vector<int> &members, bool sign, bool mixed = false)
{
    int arity = GetSize(forest.rows[members.front()].factors);
    std::vector<std::vector<int>> remaining, placed(GetSize(members), std::vector<int>(arity, -1));
    for (int member : members)
        remaining.push_back(forest.rows[member].factors);

    // Anchor one column at a time by the largest repeated word incidence.
    for (int lane = 0; lane < arity; ++lane) {
        std::map<int, int> count;
        for (const auto &row : remaining)
            for (int i = 0; i < GetSize(row); ++i)
                if (!i || row[i] != row[i - 1])
                    ++count[row[i]];
        int best = -1;
        int64_t benefit = 0;
        for (auto [factor, uses] : count) {
            int64_t reuse = int64_t(uses - 1) * forest.factors[factor].width;
            if (reuse > benefit) {
                best = factor;
                benefit = reuse;
            }
        }
        if (best < 0)
            break;
        for (int r = 0; r < GetSize(remaining); ++r) {
            auto &row = remaining[r];
            auto it = std::lower_bound(row.begin(), row.end(), best);
            if (it != row.end() && *it == best) {
                placed[r][lane] = best;
                row.erase(it);
            }
        }
    }
    for (int r = 0; r < GetSize(placed); ++r) {
        auto unused = remaining[r].begin();
        for (int &factor : placed[r])
            if (factor < 0)
                factor = *unused++;
    }

    std::vector<std::vector<SigSpec>> columns;
    for (int lane = 0; lane < arity; ++lane) {
        auto &column = columns.emplace_back();
        int size = 0;
        for (int r = 0; r < GetSize(placed); ++r) {
            const auto &factor = forest.factors[placed[r][lane]];
            bool source_sign = forest.products.at(forest.rows[members[r]].root).sign;
            column.push_back(factor.value);
            size = std::max(size, factor.width + (mixed && !source_sign));
        }
        for (int r = 0; r < GetSize(column); ++r) {
            bool source_sign = forest.products.at(forest.rows[members[r]].root).sign;
            column[r].extend_u0(size, mixed ? source_sign : sign);
        }
    }
    return columns;
}

static int64_t row_tree_cost(Forest &forest, int member)
{
    const auto &row = forest.rows[member];
    std::vector<int> widths;
    for (int factor : row.factors)
        widths.push_back(forest.factors[factor].width);
    return tree_cost(std::move(widths), GetSize(forest.products.at(row.root).output));
}

static bool independent_routes(Forest &forest, const pool<SigBit> &signals, const pool<Cell *> &targets);

static std::optional<CutPlan> assign_columns(Forest &forest, const Cut &cut, const std::vector<int> &members,
                                            int width, bool sign, bool mixed, ForestTrees *source, int mode)
{
    auto &bdd = forest.guards.bdd;
    std::vector<int> guards, widths;
    pool<SigSpec> product_words;
    int product_guard = 0;
    int64_t separate_cost = 0;
    for (int member : members) {
        const auto &word = forest.products.at(forest.rows[member].root).output;
        guards.push_back(cut.leaves.at(word));
        product_guard = bdd.either(product_guard, guards.back());
        product_words.insert(word);
        separate_cost += row_tree_cost(forest, member);
    }
    auto columns = factor_columns(forest, members, sign, mixed);
    for (const auto &column : columns)
        widths.push_back(GetSize(column.front()));

    std::vector<std::pair<SigSpec, int>> bypass;
    for (const auto &[word, guard] : cut.leaves)
        if (!product_words.count(word))
            bypass.emplace_back(word, guard);

    auto lanes = route_words(forest, columns, guards);
    int64_t route_bits = lanes.cost() + int64_t(width) * GetSize(bypass);
    std::unique_ptr<RoutedProductTrees> trees;
    int64_t gain;
    if (source) {
        auto targets = cut.captured;
        for (int member : members) {
            const auto &row = forest.rows[member];
            targets.insert(row.root);
            targets.insert(row.internal.begin(), row.internal.end());
        }
        auto dependencies = lanes.routes->inputs(lanes.ports);
        for (const auto &[word, guard] : bypass)
            for (SigBit bit : word)
                dependencies.insert(bit);
        pool<int> support, visited;
        bdd.support(product_guard, support, visited);
        for (const auto &[word, guard] : bypass)
            bdd.support(guard, support, visited);
        for (int variable : support)
            dependencies.insert(bdd.signal(variable));
        if (!independent_routes(forest, dependencies, targets))
            return std::nullopt;
        trees = std::make_unique<RoutedProductTrees>(source->dag.cost, lanes, std::vector<int>{0},
                                                    std::vector<int>{width}, GetSize(columns), sign, mode == 2);
        gain = source->removable_cost(members) - trees->cost - route_bits * ProductCost::mux;
    } else {
        gain = separate_cost - tree_cost(widths, width) - route_bits;
    }
    if (gain <= 0)
        return std::nullopt;
    return CutPlan{sign, gain, product_guard, std::move(bypass), std::move(lanes), members, std::move(trees)};
}

static SigSpec multiply_lanes(Module *module, std::vector<SigSpec> words, int width, bool sign)
{
    while (GetSize(words) > 1) {
        std::stable_sort(words.begin(), words.end(), [](const SigSpec &a, const SigSpec &b) {
            return GetSize(a) > GetSize(b);
        });
        auto a = words.back();
        words.pop_back();
        auto b = words.back();
        auto result = module->addWire(NEW_ID, std::min(width, GetSize(a) + GetSize(b)));
        module->addMul(NEW_ID, a, b, result, sign);
        words.back() = result;
    }
    return resized(words.front(), width, sign);
}

#include "product_joint.inc"

static int route_product_cuts(Forest &forest, bool pairs_only = false, ForestTrees *source = nullptr, int mode = 0)
{
    dict<SigSpec, Cell *> selectors;
    dict<SigSpec, int> products;
    pool<Cell *> all_selectors;
    for (auto cell : forest.module->cells()) {
        if (!(cell->type == ID($mux) || (source && cell->type == ID($pmux))) ||
            cell->get_bool_attribute(ID::keep))
            continue;
        auto output = forest.map(cell->getPort(ID::Y));
        if (forest.owns(cell, output)) {
            selectors[output] = cell;
            all_selectors.insert(cell);
        }
    }
    for (int i = 0; i < GetSize(forest.rows); ++i)
        products[forest.products.at(forest.rows[i].root).output] = i;

    std::vector<SelectorCut> cuts;
    for (const auto &[word, cell] : selectors) {
        if (forest.closed(word, all_selectors))
            continue;
        Cut cut{forest, selectors, {}, {}, {}, {}};
        if (cut.collect(word))
            cuts.push_back({word, cell, std::move(cut)});
    }

    pool<int> moved;
    std::vector<std::pair<Cell *, CutPlan>> plans;
    std::vector<JointProductPlan> joint_plans;
    for (const auto &group : cut_groups(cuts, products)) {
        int64_t single_gain = 0;
        pool<Cell *> changed;
        std::vector<std::pair<Cell *, CutPlan>> singles;
        if (!pairs_only) {
            for (int i : group) {
                const auto &candidate = cuts[i];
                const auto &cut = candidate.cut;
                if (std::any_of(cut.captured.begin(), cut.captured.end(),
                                [&](Cell *cell) { return changed.count(cell); }) ||
                    !cut_closed(forest, cut, {candidate.word}, cut.captured))
                    continue;
                auto cohorts = closed_product_cohorts(forest, {i}, cuts, products, cut.captured, source != nullptr);
                std::optional<CutPlan> best;
                for (const auto &[shape, members] : cohorts) {
                    if (GetSize(members) < 2)
                        continue;
                    auto plan = assign_columns(forest, cut, members, GetSize(candidate.word),
                                               shape.second != 0, shape.second == 2, source, mode);
                    if (plan && (!best || plan->gain > best->gain))
                        best = std::move(plan);
                }
                if (!best)
                    continue;
                single_gain += best->gain;
                changed.insert(cut.captured.begin(), cut.captured.end());
                singles.emplace_back(candidate.cell, std::move(*best));
            }
        }

        auto joint = joint_product_cuts(forest, cuts, group, products, single_gain, source, mode);
        if (joint) {
            moved.insert(joint->members.begin(), joint->members.end());
            joint_plans.push_back(std::move(*joint));
        } else {
            for (auto &item : singles) {
                auto &plan = item.second;
                moved.insert(plan.members.begin(), plan.members.end());
                plans.push_back(std::move(item));
            }
        }
    }

    int joint_cuts = 0;
    for (const auto &plan : joint_plans)
        joint_cuts += plan.apply(forest, cuts, pairs_only);
    if (pairs_only)
        return joint_cuts;
    for (const auto &[cell, plan] : plans) {
        auto y = cell->getPort(ID::Y);
        auto stem = "$matrix_product_cut$" + cell->name.str();
        auto lanes = plan.lanes.emit(forest.module, stem);
        auto value = plan.trees && plan.trees->changed
            ? resized(plan.trees->emit(forest.module, lanes).front(), GetSize(y), plan.sign)
            : multiply_lanes(forest.module, std::move(lanes), GetSize(y), plan.sign);
        if (plan.trees)
            log("MATRIX_PRODUCT_TREE_ROUTE module=%s alternatives=%d greedy_cost=%lld selected_cost=%lld "
                "greedy_booth=%d selected_booth=%d changed=%d\n",
                log_id(forest.module), plan.trees->alternatives, static_cast<long long>(plan.trees->greedy_cost),
                static_cast<long long>(plan.trees->cost), plan.trees->greedy_booth, plan.trees->selected_booth,
                plan.trees->changed);
        std::vector<std::vector<SigSpec>> words{{value}};
        std::vector<int> masks{plan.product_guard};
        for (const auto &[word, guard] : plan.bypass) {
            words.front().push_back(word);
            masks.push_back(guard);
        }
        auto output = route_words(forest, words, masks).emit(forest.module, stem + "$result");
        forest.module->remove(cell);
        forest.module->connect(y, output.front());
    }
    int replaced = GetSize(plans) + joint_cuts;
    if (!replaced)
        return 0;

    for (int i : moved) {
        auto &row = forest.rows[i];
        for (auto cell : row.internal)
            forest.interior.erase(cell);
        row.internal.clear();
    }
    forest.rows.erase(std::remove_if(forest.rows.begin(), forest.rows.end(),
                                     [](const Row &row) { return row.internal.empty(); }),
                       forest.rows.end());
    log("MATRIX_PRODUCT_CUT module=%s cuts=%d moved_products=%d\n",
        log_id(forest.module), replaced, GetSize(moved));
    return replaced;
}
