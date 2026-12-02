// Included inside choice_cover. Literal 2*i+b is true when observation i selects b.
namespace cut {

struct Factor {
    std::vector<int> literals;
    Area weight;
};

struct Model {
    Area constant = 0, total = 0;
    std::vector<int> roots;
    std::vector<Factor> factors;

    explicit Model(const Network &network)
    {
        std::vector<std::vector<int>> pins(network.nodes.size() * 2);
        std::vector<int> seen(pins.size(), -2);
        std::vector<Ref> todo;
        auto trace = [&](Ref root, int literal) {
            todo.push_back(root);
            while (!todo.empty()) {
                const auto ref = todo.back();
                todo.pop_back();
                if (ref == boundary || seen[ref] == -1 || seen[ref] == literal)
                    continue;
                seen[ref] = literal;
                if (literal >= 0)
                    pins[ref].push_back(literal);
                const auto &node = network.nodes[ref / 2];
                for (int i = 0; i < node.ninputs; ++i)
                    todo.push_back(node.deps[i]);
            }
        };
        for (auto ref : network.fixed)
            trace(ref, -1);
        for (const auto &root : network.roots)
            if (root.driver[0] == root.driver[1])
                trace(root.driver[0], -1);
        for (int i = 0; i < GetSize(network.roots); ++i) {
            const auto &root = network.roots[i];
            if (root.driver[0] != root.driver[1])
                for (int side = 0; side < 2; ++side)
                    trace(root.driver[side], 2 * i + side);
        }

        dict<std::vector<int>, Area> grouped;
        auto add = [&](Area price, bool forced, const std::vector<int> &literals) {
            if (price < 0)
                log_cmd_error("auto_columns_cut requires nonnegative joint and individual pin costs.\n");
            if (price == 0)
                return;
            const auto both_arms = [](int a, int b) { return a / 2 == b / 2; };
            if (forced || std::adjacent_find(literals.begin(), literals.end(), both_arms) != literals.end())
                constant += price;
            else if (!literals.empty())
                grouped[literals] += price;
        };

        std::vector<int> either;
        for (int i = 0; i < GetSize(network.nodes); ++i) {
            const auto &node = network.nodes[i];
            const int sum = 2 * i, carry = sum + 1;
            if (node.noutputs == 1) {
                add(node.price[1], seen[sum] == -1, pins[sum]);
                continue;
            }

            const auto s = node.price[1], c = node.price[2], joint = node.price[3];
            add(joint - c, seen[sum] == -1, pins[sum]);
            add(joint - s, seen[carry] == -1, pins[carry]);
            either.clear();
            std::set_union(pins[sum].begin(), pins[sum].end(), pins[carry].begin(), pins[carry].end(),
                           std::back_inserter(either));
            add(s + c - joint, seen[sum] == -1 || seen[carry] == -1, either);
        }

        std::vector<int> variable(network.roots.size(), -1);
        for (const auto &[literals, weight] : grouped) {
            Factor factor{{}, weight};
            factor.literals.reserve(literals.size());
            for (int literal : literals) {
                const int root = literal / 2;
                if (variable[root] < 0) {
                    variable[root] = GetSize(roots);
                    roots.push_back(root);
                }
                factor.literals.push_back(2 * variable[root] + (literal & 1));
            }
            total += weight;
            factors.push_back(std::move(factor));
        }
        std::sort(factors.begin(), factors.end(), [](const Factor &a, const Factor &b) {
            return a.weight > b.weight;
        });
    }

    Area evaluate(const std::vector<char> &sides) const
    {
        Area area = constant;
        for (const auto &factor : factors)
            if (std::any_of(factor.literals.begin(), factor.literals.end(), [&](int l) {
                    return sides[roots[l / 2]] == (l & 1);
                }))
                area += factor.weight;
        return area;
    }
};

struct Orientation {
    std::vector<int> parent, size;
    std::vector<char> parity, conflict;
    int components = 0, mixed_components = 0;

    std::pair<int, char> find(int variable)
    {
        if (parent[variable] == variable)
            return {variable, 0};
        const auto [root, from_parent] = find(parent[variable]);
        parity[variable] ^= from_parent;
        parent[variable] = root;
        return {root, parity[variable]};
    }

    void link(int a, int b, char difference)
    {
        auto [r, ar] = find(a);
        auto [s, bs] = find(b);
        const char link_parity = difference ^ ar ^ bs;
        if (r == s) {
            conflict[r] |= link_parity;
            return;
        }
        if (size[r] < size[s])
            std::swap(r, s);
        parent[s] = r;
        parity[s] = link_parity;
        size[r] += size[s];
        conflict[r] |= conflict[s];
    }

    explicit Orientation(const Model &model)
        : parent(model.roots.size()), size(parent.size(), 1), parity(parent.size()), conflict(parent.size())
    {
        for (int i = 0; i < GetSize(parent); ++i)
            parent[i] = i;
        // A factor can be single-polarity after flipping exactly when
        // flip_i xor flip_j = arm_i xor arm_j for all its literals.
        for (const auto &factor : model.factors) {
            const int first = factor.literals.front();
            for (int l : factor.literals)
                link(first / 2, l / 2, (first ^ l) & 1);
        }
        for (int i = 0; i < GetSize(parent); ++i) {
            const auto root = find(i).first;
            if (root == i) {
                ++components;
                mixed_components += conflict[i];
            }
        }
    }

    bool mixed(int variable) const { return conflict[parent[variable]]; }
};

struct Cuts {
    Area value;
    std::vector<char> minimum_source, maximum_source;
};

class Flow {
    using Traits = boost::adjacency_list_traits<boost::vecS, boost::vecS, boost::directedS>;
    using Edge = typename Traits::edge_descriptor;
    using Graph = boost::adjacency_list<boost::vecS, boost::vecS, boost::directedS, boost::no_property,
        boost::property<boost::edge_capacity_t, Area,
        boost::property<boost::edge_residual_capacity_t, Area,
        boost::property<boost::edge_reverse_t, Edge>>>>;

    static constexpr int source = 0, sink = 1;
    Graph graph{2};
    const Area hard;

    void arc(int from, int to, Area cap)
    {
        const auto forward = boost::add_edge(from, to, graph).first;
        const auto reverse = boost::add_edge(to, from, graph).first;
        auto capacity = boost::get(boost::edge_capacity, graph);
        auto opposite = boost::get(boost::edge_reverse, graph);
        capacity[forward] = cap;
        capacity[reverse] = 0;
        opposite[forward] = reverse;
        opposite[reverse] = forward;
    }

public:
    // Capacities are in half area units, preserving exact halves.
    explicit Flow(Area total) : hard(2 * total + 1) {}

    int point() { return boost::add_vertex(graph); }

    void add_or(const std::vector<int> &variables, bool source_active, Area cost)
    {
        if (variables.empty() || !cost)
            return;
        const bool singleton = GetSize(variables) == 1;
        const int auxiliary = singleton ? variables.front() : point();
        if (source_active)
            arc(auxiliary, sink, cost);
        else
            arc(source, auxiliary, cost);
        if (!singleton)
            for (int variable : variables)
                if (source_active)
                    arc(variable, auxiliary, hard);
                else
                    arc(auxiliary, variable, hard);
    }

    Cuts solve()
    {
        const Area answer = boost::push_relabel_max_flow(graph, source, sink);
        auto residual = boost::get(boost::edge_residual_capacity, graph);
        auto opposite = boost::get(boost::edge_reverse, graph);
        auto reachable = [&](int root, bool reverse) {
            std::vector<char> marked(boost::num_vertices(graph));
            std::vector<int> queue{root};
            marked[root] = 1;
            for (std::size_t i = 0; i < queue.size(); ++i) {
                auto [first, last] = boost::out_edges(queue[i], graph);
                for (auto it = first; it != last; ++it) {
                    const int next = boost::target(*it, graph);
                    if (!marked[next] && residual[reverse ? opposite[*it] : *it] > 0) {
                        marked[next] = 1;
                        queue.push_back(next);
                    }
                }
            }
            return marked;
        };
        auto in_source = reachable(source, false);
        auto out_of_source = reachable(sink, true);
        for (auto &bit : out_of_source)
            bit ^= 1;
        return {answer, std::move(in_source), std::move(out_of_source)};
    }
};

struct Bracket {
    Area lower;
    std::array<std::vector<char>, 2> selections;
};

Bracket select(const Model &model, const Orientation &orientation, const std::vector<char> &incumbent, bool lift)
{
    Flow flow(model.total);
    std::vector<std::array<int, 2>> points(model.roots.size());
    for (int i = 0; i < GetSize(points); ++i) {
        const int y = flow.point();
        points[i] = {y, lift && orientation.mixed(i) ? flow.point() : y};
    }
    std::array<std::vector<int>, 2> group;
    for (const auto &factor : model.factors) {
        group[0].clear();
        group[1].clear();
        if (lift && orientation.mixed(factor.literals.front() / 2)) {
            // On complementary labels the two ORs both equal the original.
            // Releasing complementarity is a lower bound and leaves two
            // ordinary single-polarity ORs.
            for (int literal : factor.literals) {
                const auto &vertex = points[literal / 2];
                const int side = literal & 1;
                group[0].push_back(vertex[1 - side]);
                group[1].push_back(vertex[side]);
            }
            flow.add_or(group[0], false, factor.weight);
            flow.add_or(group[1], true, factor.weight);
        } else {
            for (int literal : factor.literals) {
                const int i = literal / 2;
                group[(literal & 1) ^ orientation.parity[i]].push_back(points[i][0]);
            }
            const bool split = !group[0].empty() && !group[1].empty();
            // OR(A,B) >= (OR(A) + OR(B))/2 for mixed signs.
            const Area cost = factor.weight * (split ? 1 : 2);
            flow.add_or(group[0], false, cost);
            flow.add_or(group[1], true, cost);
        }
    }

    const auto cuts = flow.solve();
    Bracket result{model.constant + (cuts.value + 1) / 2, {incumbent, incumbent}};
    for (int which = 0; which < 2; ++which) {
        const auto &side = which ? cuts.maximum_source : cuts.minimum_source;
        auto &original = result.selections[which];
        for (int i = 0; i < GetSize(points); ++i) {
            const char first = side[points[i][0]];
            if (!lift || !orientation.mixed(i))
                original[model.roots[i]] = first ^ orientation.parity[i];
            else if (first != side[points[i][1]])
                original[model.roots[i]] = side[points[i][1]];
        }
    }
    return result;
}

Cover improve(const Cover &local, Counts &counts)
{
    const auto start = std::chrono::steady_clock::now();
    const auto &network = local.network;
    const Model model(network);
    const Orientation orientation(model);
    log_assert(model.evaluate(local.sides) == local.area);

    const auto split = select(model, orientation, local.sides, false);
    Area bound = split.lower;
    std::optional<Cover> projected;
    auto inspect = [&](const Bracket &bracket) {
        for (const auto &candidate : bracket.selections) {
            Cover actual(local);
            for (int root : model.roots)
                actual.set(root, candidate[root]);
            log_assert(model.evaluate(candidate) == actual.area);
            if (!projected || actual.area < projected->area)
                projected.emplace(std::move(actual));
        }
    };
    inspect(split);
    std::optional<Bracket> lifted;
    if (orientation.mixed_components && bound < local.area) {
        lifted.emplace(select(model, orientation, local.sides, true));
        bound = std::max(bound, lifted->lower);
        inspect(*lifted);
    }

    const Area projected_area = projected->area;
    Cover result = projected_area < local.area ? std::move(*projected) : local;
    log_assert(bound <= result.area);
    log_assert(orientation.mixed_components || bound == projected_area);
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    log("AUTO_COLUMNS_CUT_MODULE module=%s variables=%d factors=%d components=%d mixed_components=%d "
        "constant_u=%lld local_u=%lld split_lower_u=%lld lifted_lower_u=%lld lower_u=%lld "
        "cut_feasible_u=%lld final_u=%lld gap_u=%lld cut_s=%.9f\n",
        log_id(network.graph.module), GetSize(model.roots), GetSize(model.factors),
        orientation.components, orientation.mixed_components, static_cast<long long>(model.constant),
        static_cast<long long>(local.area), static_cast<long long>(split.lower),
        static_cast<long long>(lifted ? lifted->lower : -1), static_cast<long long>(bound),
        static_cast<long long>(projected_area), static_cast<long long>(result.area),
        static_cast<long long>(result.area - bound), elapsed);
    ++counts.cut_modules;
    counts.cut_proven += result.area == bound;
    counts.cut_local_u += local.area;
    counts.cut_lower_u += bound;
    counts.cut_feasible_u += projected_area;
    counts.cut_s += elapsed;
    return result;
}

} // namespace cut
