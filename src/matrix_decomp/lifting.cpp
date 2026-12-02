#include "binding_graph.h"
#include "matrix_decomp.h"
#include "routes.h"
#include <memory>
#include <set>

YOSYS_NAMESPACE_BEGIN

namespace {

using namespace matrix;

struct Arm {
    int index;
    IdString producer;
};

struct Move {
    IdString selector;
    std::vector<Arm> arms;
};

struct Selector {
    const Row &row;
    std::vector<SigSpec> words;
    std::vector<int> guards;
    bool exclusive = true;

    Selector(Graph &graph, const Row &row) : row(row)
    {
        auto &bdd = graph.guards.bdd;
        int width = GetSize(row.y);
        words.push_back(row.a);
        guards.push_back(1);
        int active = 0;
        for (int i = 0; i < GetSize(row.select); ++i) {
            auto [low, high] = graph.guards.predicate(row.select[i]);
            if (bdd.both(low, high) || bdd.both(active, high)) {
                exclusive = false;
                return;
            }
            active = bdd.either(active, high);
            guards[0] = bdd.both(guards[0], low);
            words.push_back(row.b.extract(i * width, width));
            guards.push_back(high);
        }
    }
};

std::vector<Move> moves_for(Graph &graph)
{
    std::vector<Move> result;
    dict<SigSpec, int> sources;
    for (int i = 0; i < GetSize(graph.rows); ++i)
        if (graph.rows[i].kind <= Mul && graph.rows[i].demand)
            sources[graph.rows[i].y] = i;

    for (const auto &row : graph.rows) {
        if (row.kind <= Mul || !row.demand)
            continue;
        Selector selector(graph, row);
        if (!selector.exclusive)
            continue;
        std::map<std::tuple<Kind, int, bool>, std::vector<int>> groups;
        for (int i = 0; i < GetSize(selector.words); ++i) {
            auto found = sources.find(selector.words[i]);
            if (found == sources.end() || !selector.guards[i])
                continue;
            const auto &source = graph.rows[found->second];
            groups[{source.kind, GetSize(source.y), source.sign}].push_back(i);
        }

        auto &bdd = graph.guards.bdd;
        for (const auto &[signature, arms] : groups) {
            // Global binding already considers a class whose demands are
            // mutually exclusive at every use. Move only overlapping classes.
            bool overlap = false;
            pool<IdString> producers;
            for (int i : arms) {
                const auto &source = graph.rows[sources.at(selector.words[i])];
                if (producers.insert(source.cell->name).second)
                    for (int j : arms) {
                        const auto &other = graph.rows[sources.at(selector.words[j])];
                        if (source.cell != other.cell && bdd.both(source.demand, other.demand)) {
                            overlap = true;
                            break;
                        }
                    }
                if (overlap)
                    break;
            }
            if (!overlap)
                continue;
            Move move{row.cell->name, {}};
            for (int i : arms) {
                const auto &source = graph.rows[sources.at(selector.words[i])];
                move.arms.push_back({i, source.cell->name});
            }
            result.push_back(std::move(move));
        }
    }
    return result;
}

using Bundle = std::vector<int>;

std::set<Bundle> bundles(const std::vector<Move> &moves)
{
    dict<IdString, pool<int>> uses;
    for (int i = 0; i < GetSize(moves); ++i)
        for (const auto &arm : moves[i].arms)
            uses[arm.producer].insert(i);

    std::vector<int> parent(GetSize(moves));
    for (int i = 0; i < GetSize(parent); ++i)
        parent[i] = i;
    auto root = [&](int index) {
        while (parent[index] != index) {
            parent[index] = parent[parent[index]];
            index = parent[index];
        }
        return index;
    };

    std::set<Bundle> out;
    for (int i = 0; i < GetSize(moves); ++i)
        out.insert({i});
    for (const auto &[producer, consumers] : uses) {
        if (consumers.size() <= 1)
            continue;
        Bundle group(consumers.begin(), consumers.end());
        std::sort(group.begin(), group.end());
        out.insert(group);
        int first = root(group.front());
        for (int i : group)
            parent[root(i)] = first;
    }

    std::map<int, Bundle> components;
    for (int i = 0; i < GetSize(moves); ++i)
        components[root(i)].push_back(i);
    for (const auto &[root_id, group] : components)
        if (GetSize(group) > 1)
            out.insert(group);
    return out;
}

int distance(const SigSpec &a, const SigSpec &b, bool sign)
{
    SigSpec x = a, y = b;
    int width = std::max(GetSize(a), GetSize(b));
    x.extend_u0(width, sign);
    y.extend_u0(width, sign);
    int mismatch = 0;
    for (int i = 0; i < width; ++i)
        mismatch += x[i] != y[i];
    return mismatch;
}

struct Choice {
    SigSpec fallback, varying_fallback;
    std::vector<int> varying;
    std::vector<SigSpec> values, controls;

    int bits() const
    {
        int count = GetSize(varying) * GetSize(values);
        for (const auto &control : controls)
            count += GetSize(control) - 1;
        return count;
    }

    void add_inputs(pool<SigBit> &inputs) const
    {
        for (SigBit bit : fallback)
            inputs.insert(bit);
        for (const auto &word : values)
            for (SigBit bit : word)
                inputs.insert(bit);
        for (const auto &control : controls)
            for (SigBit bit : control)
                inputs.insert(bit);
    }

    SigSpec emit(Module *module, const std::string &name) const
    {
        if (values.empty())
            return fallback;
        SigSpec data, select;
        for (int i = 0; i < GetSize(values); ++i) {
            SigBit joined = controls[i][0];
            for (int j = 1; j < GetSize(controls[i]); ++j) {
                auto prefix = name + "$guard" + std::to_string(i) + "$" + std::to_string(j);
                auto y = module->addWire(module->uniquify(IdString(prefix + "$y")), 1);
                module->addMux(module->uniquify(IdString(prefix)), joined, State::S1, controls[i][j], y);
                joined = SigBit(y, 0);
            }
            data.append(values[i]);
            select.append(joined);
        }
        auto out = module->addWire(module->uniquify(IdString(name + "$out")), GetSize(varying));
        auto cell = module->uniquify(IdString(name + "$choose"));
        if (GetSize(select) == 1)
            module->addMux(cell, varying_fallback, data, select, out);
        else
            module->addPmux(cell, varying_fallback, data, select, out);
        auto result = fallback;
        for (int i = 0; i < GetSize(varying); ++i)
            result[varying[i]] = SigBit(out, i);
        return result;
    }
};

// Reuse the existing one-hot guards and pack only the varying bits.
Choice choose(const Selector &selector, const std::vector<int> &indices, const std::vector<SigSpec> &words)
{
    Choice result;
    result.fallback = words.front();
    for (int bit = 0; bit < GetSize(result.fallback); ++bit)
        if (std::any_of(words.begin() + 1, words.end(), [&](const SigSpec &w) { return w[bit] != result.fallback[bit]; })) {
            result.varying.push_back(bit);
            result.varying_fallback.append(result.fallback[bit]);
        }
    dict<SigSpec, int> groups;
    for (int i = 1; i < GetSize(words); ++i) {
        SigSpec reduced;
        for (int bit : result.varying)
            reduced.append(words[i][bit]);
        if (reduced == result.varying_fallback)
            continue;
        auto [it, inserted] = groups.emplace(reduced, GetSize(result.values));
        if (inserted) {
            result.values.push_back(reduced);
            result.controls.emplace_back();
        }
        result.controls[it->second].append(selector.row.select[indices[i] - 1]);
    }
    return result;
}

enum RouteMode { Invalid, ExistingGuards, Decision, Decoded };

struct Routing {
    std::unique_ptr<Routes> routes;
    Routes::Ports ports;
    std::array<Choice, 2> choices;
    RouteMode mode = Invalid;
    int bits = 0;
};

Routing route(Graph &graph, const Selector &selector, const Move &move, const Row &first)
{
    using Data = std::array<std::vector<SigSpec>, 2>;
    std::vector<int> demand, indices;
    Data original;
    for (const auto &arm : move.arms) {
        const auto &row = graph.rows[graph.row_for(graph.module->cell(arm.producer))];
        demand.push_back(selector.guards[arm.index]);
        indices.push_back(arm.index);
        original[0].push_back(graph.binding_operand(row.a, GetSize(row.y)));
        original[1].push_back(graph.binding_operand(row.b, GetSize(row.y)));
    }

    Routing best;
    for (bool align : {false, true}) {
        Data words = original;
        if (align && first.kind != Sub)
            for (int i = 1; i < GetSize(words[0]); ++i) {
                int current = 0, exchanged = 0;
                for (int j = 0; j < i; ++j) {
                    current += distance(words[0][i], words[0][j], first.sign) +
                               distance(words[1][i], words[1][j], first.sign);
                    exchanged += distance(words[0][i], words[1][j], first.sign) +
                                 distance(words[1][i], words[0][j], first.sign);
                }
                if (exchanged < current)
                    std::swap(words[0][i], words[1][i]);
            }
        else if (align)
            continue;

        for (auto &port : words) {
            int width = 0;
            for (const auto &word : port)
                width = std::max(width, GetSize(word));
            for (auto &word : port)
                word.extend_u0(width, first.sign);
        }
        Routing raw;
        raw.mode = ExistingGuards;
        pool<SigBit> inputs;
        for (int p = 0; p < 2; ++p) {
            raw.choices[p] = choose(selector, indices, words[p]);
            raw.bits += raw.choices[p].bits();
            raw.choices[p].add_inputs(inputs);
        }
        if ((best.mode == Invalid || raw.bits <= best.bits) &&
            graph.independent({{graph.row_for(selector.row.cell), false}}, inputs))
            best = std::move(raw);

        for (bool decoded : {false, true}) {
            Routing option;
            option.mode = decoded ? Decoded : Decision;
            option.routes = std::make_unique<Routes>(graph.guards.bdd, graph.projected);
            for (int p = 0; p < 2; ++p)
                option.ports[p] = option.routes->route_word(words[p], demand, decoded);
            option.bits = option.routes->mux_bits(option.ports);
            if ((best.mode == Invalid || option.bits < best.bits) &&
                graph.independent({{graph.row_for(selector.row.cell), false}},
                                  option.routes->inputs(option.ports)))
                best = std::move(option);
        }
    }
    return best;
}

struct Edit {
    Cell *cell;
    SigSpec old_y, new_y;
};

bool apply(Graph &graph, const std::vector<Move> &moves, const Bundle &bundle, bool report = false)
{
    auto module = graph.module;
    pool<Cell *> touched;
    std::vector<Edit> edits;
    for (int index : bundle) {
        const auto &move = moves[index];
        auto root = module->cell(move.selector);
        if (!touched.insert(root).second)
            return false;
        Selector selector(graph, graph.rows[graph.row_for(root)]);
        const auto &first = graph.rows[graph.row_for(module->cell(move.arms.front().producer))];
        auto routing = route(graph, selector, move, first);
        if (routing.mode == Invalid)
            return false;
        auto name = "$matrix_lift$" + root->name.str() + "$" + first.cell->type.str();
        SigSpec a, b;
        if (routing.mode == ExistingGuards) {
            a = routing.choices[0].emit(module, name + "$a");
            b = routing.choices[1].emit(module, name + "$b");
        } else {
            const auto bits = routing.routes->materialize(module, routing.ports, name);
            for (int node : routing.ports[0])
                a.append(bits[node]);
            for (int node : routing.ports[1])
                b.append(bits[node]);
        }
        if (report) {
            const char *form = routing.mode == ExistingGuards ? "existing_guards" :
                routing.mode == Decision ? "decision" : "decoded";
            log("MATRIX_LIFT_MOVE selector=%s type=%s arms=%d route_form=%s operand_mux_bits=%d\n",
                log_id(root), log_id(first.cell->type), GetSize(move.arms), form, routing.bits);
        }
        auto y = module->addWire(module->uniquify(IdString(name + "$y")), GetSize(first.y));
        auto resource = module->uniquify(IdString(name));
        if (first.kind == Add)
            module->addAdd(resource, a, b, y, first.sign);
        else if (first.kind == Sub)
            module->addSub(resource, a, b, y, first.sign);
        else
            module->addMul(resource, a, b, y, first.sign);

        auto words = selector.words;
        for (const auto &arm : move.arms)
            words[arm.index] = y;
        std::vector<int> live_arms;
        std::vector<SigSpec> live_words;
        for (int i = 0; i < GetSize(words); ++i)
            if (selector.guards[i]) {
                live_arms.push_back(i);
                live_words.push_back(words[i]);
            }
        auto replacement = choose(selector, live_arms, live_words).emit(module, name);
        edits.push_back({root, root->getPort(ID::Y), replacement});
    }
    for (const auto &edit : edits) {
        module->remove(edit.cell);
        module->connect(edit.old_y, edit.new_y);
    }
    return true;
}

std::unique_ptr<Module> clone(Module *module)
{
    auto result = std::unique_ptr<Module>(module->clone());
    result->design = module->design;
    return result;
}

} // namespace

int matrix_lift(Module *module)
{
    int candidates = 0, trials = 0, adopted = 0, selectors = 0;
    int64_t score_gain = 0;
    for (;;) {
        Graph graph(module);
        const auto moves = moves_for(graph);
        const auto options = bundles(moves);
        candidates += GetSize(options);
        if (options.empty())
            break;

        auto baseline = clone(module);
        matrix_bind(baseline.get(), true);
        int64_t old_cost = matrix_word_cost(baseline.get());
        int64_t best_cost = old_cost;
        Bundle best;
        for (const auto &option : options) {
            ++trials;
            auto trial = clone(module);
            Graph updated(trial.get());
            if (!apply(updated, moves, option))
                continue;
            matrix_bind(trial.get(), true);
            int64_t cost = matrix_word_cost(trial.get());
            if (cost < best_cost) {
                best_cost = cost;
                best = option;
            }
        }
        if (best.empty())
            break;

        log("MATRIX_LIFT_ACCEPT module=%s selectors=%d score_before=%lld score_after=%lld roots",
            log_id(module), GetSize(best), static_cast<long long>(old_cost), static_cast<long long>(best_cost));
        for (int index : best)
            log(" %s", log_id(moves[index].selector));
        log("\n");
        bool applied = apply(graph, moves, best, true);
        log_assert(applied);
        ++adopted;
        selectors += GetSize(best);
        score_gain += old_cost - best_cost;
    }
    log("MATRIX_LIFT module=%s candidates=%d trials=%d adopted=%d selectors=%d score_gain=%lld\n",
        log_id(module), candidates, trials, adopted, selectors, static_cast<long long>(score_gain));
    return adopted;
}

YOSYS_NAMESPACE_END
