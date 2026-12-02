#include "affine_rows.h"
#include "matrix_decomp.h"
#include "kernel/macc.h"
#include <array>
#include <map>
#include <memory>
#include <set>

YOSYS_NAMESPACE_BEGIN

namespace {

using namespace matrix;
using Demand = std::pair<int, int>;
using Group = std::vector<Demand>;
using Leaves = std::vector<std::pair<SigSpec, int>>;

#include "affine_cost.inc"
#include "affine_joint.inc"

struct Cut {
    int root;
    Leaves leaves;
    Group group;
};

struct Alignment {
    std::vector<std::vector<AffineTerm>> slots;
};

struct ParallelPort {
    SigSpec base, a, b;
    std::vector<int> varying, selects;

    SigSpec emit(Module *module, const std::vector<SigBit> &bits, const std::string &name) const
    {
        auto mapped = [&](const SigSpec &word) {
            SigSpec result;
            for (SigBit bit : word)
                result.append(bit.wire ? SigBit(module->wire(bit.wire->name), bit.offset) : bit);
            return result;
        };
        auto result = mapped(base);
        SigSpec select;
        for (int node : selects)
            select.append(bits[node]);
        auto y = module->addWire(module->uniquify(IdString(name + "$y")), GetSize(varying));
        module->addPmux(module->uniquify(IdString(name)), mapped(a), mapped(b), select, y);
        for (int i = 0; i < GetSize(varying); ++i)
            result[varying[i]] = SigBit(y, i);
        return result;
    }
};

ParallelPort parallel_port(Routes &route, Bdd &bdd, const std::vector<SigSpec> &words, const std::vector<int> &guards)
{
    dict<SigSpec, int> unique;
    std::vector<SigSpec> sources;
    std::vector<int> demand;
    int care = 0;
    for (int i = 0; i < GetSize(words); ++i) {
        auto [it, inserted] = unique.emplace(words[i], GetSize(sources));
        if (inserted) {
            sources.push_back(words[i]);
            demand.push_back(guards[i]);
        } else {
            demand[it->second] = bdd.either(demand[it->second], guards[i]);
        }
        care = bdd.either(care, guards[i]);
    }
    ParallelPort result;
    if (GetSize(sources) < 3)
        return result;

    for (int bit = 0; bit < GetSize(words.front()); ++bit)
        if (std::any_of(sources.begin() + 1, sources.end(), [&](const SigSpec &word) {
                return word[bit] != sources.front()[bit];
            }))
            result.varying.push_back(bit);

    // A zero default permits the mapped pmux to implement a one-hot OR.
    int fallback = 0;
    for (int i = 0; i < GetSize(sources); ++i)
        if (std::all_of(result.varying.begin(), result.varying.end(), [&](int bit) {
                return sources[i][bit] == State::S0;
            })) {
            fallback = i;
            break;
        }
    result.base = sources[fallback];
    for (int bit : result.varying)
        result.a.append(result.base[bit]);
    std::vector<SigSpec> flags{SigSpec(State::S1), SigSpec(State::S0)};
    for (int i = 0; i < GetSize(sources); ++i) {
        if (i == fallback)
            continue;
        for (int bit : result.varying)
            result.b.append(sources[i][bit]);
        int inactive = bdd.both(care, bdd.negate(demand[i]));
        result.selects.push_back(route.route_word(flags, {demand[i], inactive}, false).front());
    }
    return result;
}

struct Plan {
    Group group;
    Cut const *cut = nullptr;
    std::unique_ptr<Routes> route;
    Routes::Ports ports;
    std::vector<int> signs, offsets;
    std::vector<ParallelPort> parallel_ports;
    int width = 0, mux_bits = 0, dynamic_bits = 0;
    int64_t gain = 0;
};

int mismatch(const SigSpec &a, const SigSpec &b)
{
    int count = 0;
    for (int i = 0; i < GetSize(a); ++i)
        count += a[i] != b[i];
    return count;
}

std::vector<int> assignment(const std::vector<std::vector<int>> &cost)
{
    // Successive shortest augmenting paths for a square assignment matrix.
    int n = GetSize(cost);
    std::vector<int> u(n + 1), v(n + 1), match(n + 1), from(n + 1);
    for (int i = 1; i <= n; ++i) {
        match[0] = i;
        int j = 0;
        std::vector<int> distance(n + 1, std::numeric_limits<int>::max());
        std::vector<bool> seen(n + 1);
        do {
            seen[j] = true;
            int current = match[j], next = 0;
            int delta = std::numeric_limits<int>::max();
            for (int k = 1; k <= n; ++k) {
                if (seen[k])
                    continue;
                int d = cost[current - 1][k - 1] - u[current] - v[k];
                if (d < distance[k]) {
                    distance[k] = d;
                    from[k] = j;
                }
                if (distance[k] < delta) {
                    delta = distance[k];
                    next = k;
                }
            }
            for (int k = 0; k <= n; ++k)
                if (seen[k]) {
                    u[match[k]] += delta;
                    v[k] -= delta;
                } else {
                    distance[k] -= delta;
                }
            j = next;
        } while (match[j]);
        do {
            int prior = from[j];
            match[j] = match[prior];
            j = prior;
        } while (j);
    }
    std::vector<int> terms(n);
    for (int slot = 1; slot <= n; ++slot)
        terms[slot - 1] = match[slot] - 1;
    return terms;
}

void align_slots(Alignment &layout, const std::vector<int> &slots, std::vector<AffineTerm> terms,
                 const AffineTerm &padding, int width)
{
    int n = GetSize(slots);
    if (!n)
        return;
    terms.resize(n, padding);
    std::vector<std::vector<int>> cost(n, std::vector<int>(n));
    for (int term = 0; term < n; ++term)
        for (int slot = 0; slot < n; ++slot)
            for (const auto &prior : layout.slots[slots[slot]])
                cost[term][slot] += mismatch(terms[term].signal, prior.signal) +
                    (terms[term].negative != prior.negative ? width : 0);
    auto assigned = assignment(cost);
    for (int slot = 0; slot < n; ++slot)
        layout.slots[slots[slot]].push_back(terms[assigned[slot]]);
}

Alignment align(const std::vector<AffineRow> &rows, const Group &group, int width, bool dynamic)
{
    int positive = 0, negative = 0, terms = 0;
    for (auto [i, guard] : group) {
        int n = std::count_if(rows[i].terms.begin(), rows[i].terms.end(),
                              [](const AffineTerm &term) { return term.negative; });
        positive = std::max(positive, GetSize(rows[i].terms) - n);
        negative = std::max(negative, n);
        terms = std::max(terms, GetSize(rows[i].terms));
    }
    Alignment layout;
    layout.slots.resize(dynamic ? terms : positive + negative);
    std::vector<int> plus, minus;
    for (int i = 0; i < GetSize(layout.slots); ++i)
        (dynamic || i < positive ? plus : minus).push_back(i);
    SigSpec zero(State::S0, width);
    for (auto [i, guard] : group) {
        std::vector<AffineTerm> nonnegative, negative;
        for (auto term : rows[i].terms) {
            // Each original term is already normalized to its result width.
            // Widening now chooses any lift of that residue into the common ring.
            term.signal.extend_u0(width, false);
            (dynamic || !term.negative ? nonnegative : negative).push_back(term);
        }
        align_slots(layout, plus, std::move(nonnegative), {zero, false}, width);
        align_slots(layout, minus, std::move(negative), {zero, true}, width);
    }
    return layout;
}

struct Search {
    Graph graph;
    std::vector<AffineRow> rows;
    dict<SigSpec, int> by_word;
    dict<int, Leaves> frontiers;
    pool<int> active;
    std::vector<Cut> cuts;
    Group global;
    std::vector<int> roots;
    bool joint;
    int64_t initial_cost = 0;
    int quoted = 0, dependent = 0;

    explicit Search(Module *module, bool joint = false) : graph(module), rows(graph.rows.size()), joint(joint)
    {
        AffineRows extractor(graph);
        pool<Cell *> absorbed;
        for (int i = 0; i < GetSize(graph.rows); ++i) {
            const auto &row = graph.rows[i];
            if (!row.demand)
                continue;
            by_word[row.y] = i;
            if ((row.kind == Add || row.kind == Sub))
                rows[i] = extractor.extract(i);
            for (auto cell : rows[i].cells)
                if (cell != row.cell)
                    absorbed.insert(cell);
        }
        if (joint)
            for (int i = 0; i < GetSize(graph.rows); ++i)
                if (!rows[i].terms.empty() && !absorbed.count(graph.rows[i].cell))
                    roots.push_back(i);
        if (!joint && std::none_of(rows.begin(), rows.end(),
                [](const AffineRow &row) { return GetSize(row.cells) > 1; }))
            return;
        initial_cost = joint ? affine_word_cost(module) : matrix_word_cost(module);
        for (int i = 0; i < GetSize(graph.rows); ++i) {
            const auto &row = graph.rows[i];
            if (!rows[i].terms.empty() && row.demand > 1 && !absorbed.count(row.cell))
                global.emplace_back(i, row.demand);
            if (!row.demand || row.kind < Mux || !cut_root(row))
                continue;
            Cut cut{i, frontier(row.y), {}};
            for (const auto &[word, guard] : cut.leaves) {
                int producer = by_word.at(word, -1);
                if (producer >= 0 && !rows[producer].terms.empty())
                    cut.group.emplace_back(producer, guard);
            }
            if (GetSize(cut.group) > 1 &&
                std::none_of(cut.leaves.begin(), cut.leaves.end(), [&](const auto &leaf) { return leaf.first == row.y; }))
                cuts.push_back(std::move(cut));
        }
    }

    bool cut_root(const Row &row) const
    {
        for (SigBit bit : row.y) {
            if (graph.walker.signal_outputs.count(bit))
                return true;
            auto uses = graph.walker.signal_consumers.find(bit);
            if (uses != graph.walker.signal_consumers.end())
                for (const auto &use : uses->second)
                    if (!use.cell->type.in(ID($mux), ID($pmux)) || use.port == ID::S ||
                        graph.row_for(use.cell) < 0)
                        return true;
        }
        return false;
    }

    Leaves frontier(const SigSpec &word)
    {
        int i = by_word.at(word, -1);
        if (i < 0 || graph.rows[i].kind < Mux)
            return {{word, 1}};
        auto cached = frontiers.find(i);
        if (cached != frontiers.end())
            return cached->second;
        if (!active.insert(i).second)
            return {{word, 1}};

        auto &bdd = graph.guards.bdd;
        const auto &row = graph.rows[i];
        int fallback = 1, taken = 0;
        Leaves arms;
        for (int j = 0; j < GetSize(row.select); ++j) {
            auto [low, high] = graph.guards.predicate(row.select[j]);
            if (bdd.overlaps(low, high) || bdd.overlaps(taken, high)) {
                active.erase(i);
                return frontiers.emplace(i, Leaves{{word, 1}}).first->second;
            }
            taken = bdd.either(taken, high);
            fallback = bdd.both(fallback, low);
            if (high)
                arms.emplace_back(row.b.extract(j * GetSize(word), GetSize(word)), high);
        }
        if (fallback)
            arms.emplace_back(row.a, fallback);

        dict<SigSpec, int> index;
        Leaves result;
        for (const auto &[arm, guard] : arms)
            for (const auto &[leaf, mask] : frontier(arm)) {
                int condition = bdd.both(guard, mask);
                if (!condition)
                    continue;
                auto [it, inserted] = index.emplace(leaf, GetSize(result));
                if (inserted)
                    result.emplace_back(leaf, condition);
                else
                    result[it->second].second = bdd.either(result[it->second].second, condition);
            }
        active.erase(i);
        frontiers.emplace(i, result);
        return result;
    }

    bool worthwhile_family(const Group &group) const
    {
        return std::any_of(group.begin(), group.end(), [&](const Demand &member) {
            return GetSize(rows[member.first].cells) > 1;
        });
    }

    std::vector<std::pair<int, bool>> replaced(const Group &group, const Cut *cut) const
    {
        std::vector<std::pair<int, bool>> targets;
        if (cut)
            targets.emplace_back(cut->root, false);
        else
            for (auto [i, guard] : group)
                targets.emplace_back(i, false);
        return targets;
    }

    Plan routing(const Group &group, const Cut *cut)
    {
        Plan best;
        if (!worthwhile_family(group))
            return best;
        int width = 0;
        std::vector<int> guards;
        for (auto [i, guard] : group) {
            width = std::max(width, GetSize(graph.rows[i].y));
            guards.push_back(guard);
        }
        auto targets = replaced(group, cut);
        int best_cost = std::numeric_limits<int>::max();
        bool has_negative = false, differing_sign_counts = false;
        int previous = -1;
        for (auto [i, guard] : group) {
            int count = std::count_if(rows[i].terms.begin(), rows[i].terms.end(),
                                      [](const AffineTerm &term) { return term.negative; });
            has_negative |= count != 0;
            differing_sign_counts |= previous >= 0 && previous != count;
            previous = count;
        }
        for (bool dynamic : {false, true}) {
            if (dynamic && !(has_negative && differing_sign_counts))
                continue;
            auto aligned = align(rows, group, width, dynamic);
            const int forms = GetSize(group) > 2 ? 3 : 2;
            for (int form = 0; form < forms; ++form) {
                Plan plan;
                int parallel_bits = 0;
                pool<SigBit> parallel_inputs;
                plan.width = width;
                plan.route = std::make_unique<Routes>(graph.guards.bdd, graph.projected);
                int active_terms = 0;
                for (const auto &slot : aligned.slots) {
                    std::vector<SigSpec> words, signs;
                    for (const auto &term : slot) {
                        words.push_back(term.signal);
                        signs.emplace_back(term.negative ? State::S1 : State::S0);
                    }
                    auto parallel = form == 2 ? parallel_port(*plan.route, graph.guards.bdd, words, guards)
                                              : ParallelPort{};
                    bool data_active;
                    if (parallel.selects.empty()) {
                        auto data = plan.route->route_word(words, guards, form != 0);
                        plan.offsets.push_back(GetSize(plan.ports[0]));
                        plan.ports[0].insert(plan.ports[0].end(), data.begin(), data.end());
                        data_active = std::any_of(data.begin(), data.end(),
                            [&](int node) { return plan.route->constant(node) != 0; });
                    } else {
                        plan.offsets.push_back(-1);
                        plan.ports[0].insert(plan.ports[0].end(), parallel.selects.begin(), parallel.selects.end());
                        for (const auto *word : {&parallel.base, &parallel.b})
                            for (SigBit bit : *word)
                                parallel_inputs.insert(bit);
                        parallel_bits += GetSize(parallel.b);
                        data_active = true;
                    }
                    plan.parallel_ports.push_back(std::move(parallel));
                    auto sign = plan.route->route_word(signs, guards, form != 0).front();
                    plan.ports[1].push_back(sign);
                    plan.signs.push_back(plan.route->constant(sign));
                    active_terms += data_active;
                    if (plan.signs.back() < 0 && data_active) {
                        plan.dynamic_bits += width;
                        ++active_terms;
                    }
                }
                // Keep a real sum even for branches whose routed terms happen
                // to become zero: arithmetic spreads an undefined input bit.
                if (active_terms < 2)
                    continue;
                plan.mux_bits = plan.route->mux_bits(plan.ports) + parallel_bits;
                int price = (active_terms - 1) * 4 * width + plan.dynamic_bits + plan.mux_bits;
                // A parallel lane maps to decoded terms and a shared reduction.
                price -= parallel_bits / 5;
                if (price >= best_cost)
                    continue;
                auto inputs = plan.route->inputs(plan.ports);
                inputs.insert(parallel_inputs.begin(), parallel_inputs.end());
                if (!graph.independent(targets, inputs)) {
                    ++dependent;
                    continue;
                }
                best_cost = price;
                best = std::move(plan);
            }
        }
        if (best.route) {
            best.group = group;
            best.cut = cut;
        }
        return best;
    }

    bool apply(Module *module, const Plan &plan, bool report)
    {
        auto anchor = graph.rows[plan.cut ? plan.cut->root : plan.group.front().first].cell->name;
        auto prefix = "$matrix_affine$" + anchor.str();
        auto materialized = plan.route->materialize(module, plan.ports, prefix);
        auto fresh = [&](const std::string &suffix, int width) {
            return SigSpec(module->addWire(module->uniquify(IdString(prefix + suffix + "$y")), width));
        };
        SigSpec sum(State::S0, plan.width);
        bool have_term = false;
        std::vector<SigSpec> corrections;
        for (int slot = 0; slot < GetSize(plan.signs); ++slot) {
            SigSpec data;
            auto suffix = "$term" + std::to_string(slot);
            if (plan.offsets[slot] < 0)
                data = plan.parallel_ports[slot].emit(module, materialized, prefix + suffix + "$parallel");
            else
                for (int bit = 0; bit < plan.width; ++bit)
                    data.append(materialized[plan.ports[0][plan.offsets[slot] + bit]]);
            if (data.is_fully_zero())
                continue;
            if (plan.signs[slot] < 0) {
                SigBit sign = materialized[plan.ports[1][slot]];
                auto xored = fresh(suffix + "$xor", plan.width);
                SigSpec mask;
                for (int bit = 0; bit < plan.width; ++bit)
                    mask.append(sign);
                module->addXor(module->uniquify(IdString(prefix + suffix + "$xor")), data, mask, xored);
                corrections.emplace_back(sign);
                data = xored;
            }
            bool subtract = plan.signs[slot] == 1;
            if (!have_term && !subtract) {
                sum = data;
            } else {
                auto next = fresh(suffix, plan.width);
                auto id = module->uniquify(IdString(prefix + suffix));
                if (subtract)
                    module->addSub(id, sum, data, next);
                else
                    module->addAdd(id, sum, data, next);
                sum = next;
            }
            have_term = true;
        }
        for (int i = 0; i < GetSize(corrections); ++i) {
            auto suffix = "$carry" + std::to_string(i);
            auto next = fresh(suffix, plan.width);
            module->addAdd(module->uniquify(IdString(prefix + suffix)), sum, corrections[i], next);
            sum = next;
        }

        if (!plan.cut) {
            for (auto [i, guard] : plan.group) {
                auto cell = module->cell(graph.rows[i].cell->name);
                auto output = cell->getPort(ID::Y);
                module->remove(cell);
                module->connect(output, sum.extract(0, GetSize(output)));
            }
            return true;
        }

        pool<SigSpec> joined;
        for (auto [i, guard] : plan.group)
            joined.insert(graph.rows[i].y);
        const auto &placeholder = graph.rows[plan.cut->root].y;
        std::vector<SigSpec> words;
        std::vector<int> demand;
        for (const auto &[word, guard] : plan.cut->leaves) {
            words.push_back(joined.count(word) ? placeholder : word);
            demand.push_back(guard);
        }
        int best_bits = std::numeric_limits<int>::max();
        Routes::Ports best_roots;
        std::unique_ptr<Routes> best_route;
        for (bool decoded : {true, false}) {
            auto route = std::make_unique<Routes>(graph.guards.bdd, graph.projected);
            Routes::Ports roots;
            if (!decoded && best_route) {
                auto bounded = route->bounded_direct_word(words, demand, best_bits);
                if (!bounded)
                    continue;
                roots[0] = std::move(*bounded);
            } else
                roots[0] = route->route_word(words, demand, decoded);
            auto inputs = route->inputs(roots);
            for (SigBit bit : placeholder)
                inputs.erase(bit);
            int bits = route->mux_bits(roots);
            // Direct routing retains precedence when the costs tie.
            if (bits <= best_bits && graph.independent({{plan.cut->root, false}}, inputs)) {
                best_bits = bits;
                best_roots = std::move(roots);
                best_route = std::move(route);
            }
        }
        if (!best_route)
            return false;

        dict<SigBit, SigBit> replacement;
        for (int i = 0; i < GetSize(placeholder); ++i)
            replacement[placeholder[i]] = sum[i];
        auto bits = best_route->materialize(module, best_roots, prefix + "$out", replacement);
        SigSpec output;
        for (int node : best_roots[0])
            output.append(bits[node]);
        auto cell = module->cell(anchor);
        auto target = cell->getPort(ID::Y);
        module->remove(cell);
        module->connect(target, output);
        if (report)
            log("MATRIX_AFFINE_CUT selector=%s leaves=%d bypass_mux_bits=%d\n",
                log_id(anchor), GetSize(plan.cut->leaves), best_bits);
        return true;
    }

    Plan evaluate(const Group &group, const Cut *cut)
    {
        auto plan = routing(group, cut);
        if (!plan.route)
            return plan;
        ++quoted;
        std::unique_ptr<Module> trial(graph.module->clone());
        trial->design = graph.module->design;
        if (apply(trial.get(), plan, false))
            plan.gain = initial_cost - (joint ? affine_word_cost(trial.get()) :
                                        matrix_word_cost(trial.get()) + plan.dynamic_bits);
        return plan;
    }

    Plan best_in(const Group &candidates, const Cut *cut)
    {
        Plan best;
        auto &bdd = graph.guards.bdd;
        if (GetSize(candidates) < 2)
            return best;
        if (cut) {
            best = evaluate(candidates, cut);
            if (best.gain <= 0)
                best = {};
        }
        if (!cut) {
            std::set<std::vector<int>> tried;
            for (const auto &seed : candidates) {
                auto order = candidates;
                auto size = [&](Demand item) { return GetSize(rows[item.first].terms); };
                std::stable_sort(order.begin(), order.end(), [&](Demand a, Demand b) {
                    return std::abs(size(a) - size(seed)) < std::abs(size(b) - size(seed));
                });
                Group clique{seed};
                int guard = seed.second;
                for (auto item : order)
                    if (!bdd.overlaps(item.second, guard)) {
                        clique.push_back(item);
                        guard = bdd.either(guard, item.second);
                    }
                std::vector<int> key;
                for (auto item : clique)
                    key.push_back(item.first);
                std::sort(key.begin(), key.end());
                if (GetSize(clique) < 3 || !tried.insert(key).second)
                    continue;
                auto plan = evaluate(clique, cut);
                if (plan.gain > best.gain)
                    best = std::move(plan);
            }
        }
        for (int i = 0; i < GetSize(candidates); ++i)
            for (int j = i + 1; j < GetSize(candidates); ++j) {
                if (bdd.overlaps(candidates[i].second, candidates[j].second))
                    continue;
                auto plan = evaluate({candidates[i], candidates[j]}, cut);
                if (plan.gain > best.gain)
                    best = std::move(plan);
            }
        if (!best.gain)
            return best;
        for (;;) {
            Plan extension;
            int union_guard = 0;
            pool<int> included;
            for (auto [i, guard] : best.group) {
                included.insert(i);
                union_guard = bdd.either(union_guard, guard);
            }
            for (auto [i, guard] : candidates) {
                if (included.count(i) || bdd.overlaps(union_guard, guard))
                    continue;
                auto group = best.group;
                group.emplace_back(i, guard);
                auto plan = evaluate(group, cut);
                if (plan.gain > extension.gain)
                    extension = std::move(plan);
            }
            if (extension.gain <= best.gain)
                return best;
            best = std::move(extension);
        }
    }

    Plan best()
    {
        auto winner = best_in(global, nullptr);
        for (const auto &cut : cuts) {
            auto plan = best_in(cut.group, &cut);
            if (plan.gain > winner.gain)
                winner = std::move(plan);
        }
        return winner;
    }
};

} // namespace

int matrix_bind_affine(RTLIL::Module *module, const std::string &mode)
{
    int groups = 0, trials = 0, dependencies = 0;
    int64_t gain = 0;
    if (mode == "retain") {
        log("MATRIX_AFFINE module=%s groups=0 trials=0 skipped_dependency=0 objective_gain=0\n", log_id(module));
        return 0;
    }
    bool joint = mode != "legacy";
    int force = -1;
    for (int form = 0; form < FormCount; ++form)
        if (mode == affine_forms[form])
            force = form;
    for (;;) {
        Search search(module, joint);
        auto plan = search.best();
        trials += search.quoted;
        dependencies += search.dependent;
        if (joint) {
            JointSearch alternatives(search.graph, search.rows, search.by_word, search.roots, search.initial_cost);
            alternatives.scan();
            int winner = -1;
            int64_t best_gain = plan.gain;
            for (int form = 0; form < FormCount; ++form) {
                trials += alternatives.quoted[form];
                if ((form != Mac || mode != "no-mac") && alternatives.best[form].gain > best_gain) {
                    winner = form;
                    best_gain = alternatives.best[form].gain;
                }
            }
            const bool forced = force >= 0 && alternatives.quoted[force];
            if (forced)
                winner = force;
            force = -1;
            auto score = [&](int form) {
                return alternatives.quoted[form] ? std::to_string(alternatives.best[form].gain) : "-";
            };
            log("MATRIX_AFFINE_JOINT_ROUND module=%s round=%d chosen=%s forced=%d objective=%lld "
                "guarded_candidates=%d guarded_gain=%lld common_candidates=%d common_gain=%s "
                "mux_candidates=%d mux_gain=%s mac_candidates=%d mac_gain=%s\n", log_id(module), groups,
                winner < 0 ? (plan.gain > 0 ? "guarded" : "retain") : affine_forms[winner], forced,
                static_cast<long long>(search.initial_cost), search.quoted, static_cast<long long>(plan.gain),
                alternatives.quoted[Common], score(Common).c_str(), alternatives.quoted[MuxBoundary],
                score(MuxBoundary).c_str(), alternatives.quoted[Mac], score(Mac).c_str());
            if (winner >= 0) {
                const auto &selected = alternatives.best[winner];
                int width = selected.shared ? GetSize(selected.shared->first.first) : 0;
                log("MATRIX_AFFINE_JOINT module=%s form=%s rows=%d shared_width=%d reused=%d muxes=%d "
                    "compressed_rows=%d fused_products=%d objective_gain=%lld\n",
                    log_id(module), affine_forms[winner], GetSize(selected.uses), width, selected.reuse >= 0,
                    GetSize(selected.muxes), selected.compressed, selected.fused, static_cast<long long>(selected.gain));
                alternatives.apply(module, selected);
                gain += selected.gain;
                ++groups;
                continue;
            }
        }
        if (!plan.gain)
            break;
        int one_hot_ports = std::count_if(plan.parallel_ports.begin(), plan.parallel_ports.end(),
            [](const auto &port) { return !port.selects.empty(); });
        log("MATRIX_AFFINE_GROUP mode=%s width=%d rows=%d slots=%d route_mux_bits=%d one_hot_ports=%d "
            "dynamic_negation_bits=%d objective_before=%lld objective_after=%lld objective_gain=%lld\n",
            plan.cut ? "cut" : "global", plan.width, GetSize(plan.group), GetSize(plan.signs),
            plan.mux_bits, one_hot_ports, plan.dynamic_bits, static_cast<long long>(search.initial_cost),
            static_cast<long long>(search.initial_cost - plan.gain), static_cast<long long>(plan.gain));
        for (auto [i, guard] : plan.group) {
            const auto &row = search.graph.rows[i];
            const auto &affine = search.rows[i];
            int negative = std::count_if(affine.terms.begin(), affine.terms.end(),
                                         [](const AffineTerm &term) { return term.negative; });
            log("MATRIX_AFFINE_ROW root=%s width=%d terms=%d negative=%d source_cells=%d\n",
                log_id(row.cell), GetSize(row.y), GetSize(affine.terms), negative, GetSize(affine.cells));
        }
        bool valid = search.apply(module, plan, true);
        log_assert(valid);
        gain += plan.gain;
        ++groups;
    }
    log("MATRIX_AFFINE module=%s groups=%d trials=%d skipped_dependency=%d objective_gain=%lld\n",
        log_id(module), groups, trials, dependencies, static_cast<long long>(gain));
    return groups;
}

YOSYS_NAMESPACE_END
