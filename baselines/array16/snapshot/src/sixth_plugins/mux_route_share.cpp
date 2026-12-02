#include "current/area_model.h"
#include "current/mux_quote.h"
#include "kernel/utils.h"
#include "native_share/plan.h"
#include <array>
#include <chrono>
#include <map>
#include <set>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
using native_share::Plan;
using native_share::Word;
using native_share::word;
using xls_share::PostMuxCost;
using xls_share::Visibility;

PRIVATE_NAMESPACE_BEGIN

using Sources = std::pair<SigSpec, SigSpec>;
using Literal = std::pair<SigBit, bool>;
using Guards = std::pair<SigBit, SigBit>;

struct Predicate {
    std::vector<Literal> terms;
    bool invert = false;
    bool operator==(const Predicate &) const = default;
    bool operator<(const Predicate &other) const {
        return std::tie(terms, invert) < std::tie(other.terms, other.invert);
    }
};

enum Kind { Factor, Retarget, Anchored, Binary, Parallel, KindCount };
const char *const kind_name[] = {"factor", "retarget", "anchored", "binary", "parallel"};

struct Route {
    Cell *cell;
    SigSpec output, select;
    std::vector<SigSpec> data;
    std::optional<bool> defined;

    bool parallel() const { return cell->type == ID($pmux); }
};

struct ArmPair {
    Route *route;
    int zero, one;

    Literal selects(int arm) const {
        return route->parallel() ? Literal{route->select[arm-1], false}
                                 : Literal{route->select[0], arm == 0};
    }
};

struct Requirement {
    int zero, one;
    SigSpec support;
};

struct Quotation {
    int count = 0, best_index = 0;
    PostMuxCost best;
};

using Clock = std::chrono::steady_clock;

struct Search {
    int seeds = 0, proposals = 0, dependency_rejects = 0;
    int guard_rejects = 0, selector_tests = 0, conflict_rejects = 0;
    PostMuxCost winning_cost;
    int winning_index = 0;
    Module *module = nullptr;
    std::unique_ptr<Plan> winner;
    std::array<Quotation, KindCount> kinds;
};

static std::string predicate_name(const Predicate &predicate)
{
    if (predicate.terms.empty())
        return "-";
    std::string name;
    for (auto [bit, invert] : predicate.terms) {
        if (!name.empty())
            name += "|";
        if (invert)
            name += "!";
        if (!bit.wire) {
            name += log_signal(SigSpec(bit));
        } else {
            name += bit.wire->name.str();
            if (bit.wire->width > 1)
                name += "[" + std::to_string(bit.offset) + "]";
        }
    }
    return predicate.invert ? "!(" + name + ")" : name;
}

static bool state_cell(Cell *cell)
{
    return StaticCellTypes::categories.is_ff(cell->type) ||
           StaticCellTypes::categories.is_anyinit(cell->type);
}

static pool<Cell *> boundaries(const ModWalker &walker)
{
    pool<Cell *> cells;
    for (auto cell : walker.module->cells())
        if (!walker.ct.cell_evaluable(cell->type) || cell->get_bool_attribute(ID::keep))
            cells.insert(cell);
    return cells;
}

static bool combinational_dag(const ModWalker &walker)
{
    TopoSort<IdString> graph;
    for (const auto &[bit, drivers] : walker.signal_drivers) {
        auto uses = walker.signal_consumers.find(bit);
        if (uses == walker.signal_consumers.end())
            continue;
        for (const auto &driver : drivers)
            if (!state_cell(driver.cell))
                for (const auto &use : uses->second)
                    if (!state_cell(use.cell))
                        graph.edge(driver.cell->name, use.cell->name);
    }
    return graph.sort();
}

class Windows {
    ModWalker &walker;
    Visibility proof;
    Search &search;
    std::map<Guards, SigBit> unions;
    xls_share::PostMuxQuote area;
    dict<Cell *, pool<SigBit>> fanouts;

    bool uniquely_driven(SigBit bit) const
    {
        return bit.wire && !walker.signal_inputs.count(bit) &&
               walker.signal_drivers.at(bit).size() == 1;
    }

    bool defined(Route &route)
    {
        if (!route.defined)
            route.defined = proof.parallel_select(route.select);
        return *route.defined;
    }

    Requirement requirements(const ArmPair &pair)
    {
        auto care = [&](int arm) {
            std::vector<int> demand;
            IdString port = arm == 0 ? ID::A : ID::B;
            int width = GetSize(pair.route->output);
            int start = arm == 0 ? 0 : (arm-1)*width;
            for (int bit = 0; bit < width; ++bit)
                demand.push_back(proof.on_edge(pair.route->cell, port, start + bit));
            return proof.sat.ez->expression(ezSAT::OpOr, demand);
        };
        int zero = care(pair.zero), one = care(pair.one);
        SigSpec support = proof.support(zero);
        support.append(proof.support(one));
        return {zero, one, support};
    }

    const pool<SigBit> &fanout(Route &route)
    {
        auto [entry, added] = fanouts.emplace(route.cell, pool<SigBit>{});
        if (!added)
            return entry->second;
        auto &seen = entry->second;
        pool<Cell *> visited;
        std::vector<SigBit> pending = route.output;
        while (!pending.empty()) {
            auto bit = pending.back();
            pending.pop_back();
            if (!bit.wire || !seen.insert(bit).second)
                continue;
            auto uses = walker.signal_consumers.find(bit);
            if (uses == walker.signal_consumers.end())
                continue;
            for (const auto &use : uses->second) {
                auto cell = use.cell;
                if (state_cell(cell) || !visited.insert(cell).second)
                    continue;
                auto outputs = walker.cell_outputs.find(cell);
                if (outputs != walker.cell_outputs.end())
                    pending.insert(pending.end(), outputs->second.begin(), outputs->second.end());
            }
        }
        return seen;
    }

    static bool intersects(const pool<SigBit> &bits, const SigSpec &signal)
    {
        for (auto bit : signal)
            if (bits.count(bit))
                return true;
        return false;
    }

    static bool independent(const ArmPair &pair, const Requirement &requirement, const pool<SigBit> &changed)
    {
        if (intersects(changed, requirement.support) || intersects(changed, pair.route->select))
            return false;
        return std::none_of(pair.route->data.begin(), pair.route->data.end(),
                            [&](const SigSpec &data) { return intersects(changed, data); });
    }

    Predicate unite(Literal a, Literal b, bool invert = false)
    {
        if (a == b)
            return {{a}, invert};
        if (b < a)
            std::swap(a, b);
        if (!a.second && !b.second) {
            auto existing = unions.find({a.first, b.first});
            if (existing != unions.end())
                return {{{existing->second, false}}, invert};
        }
        return {{a, b}, invert};
    }

    std::vector<Predicate> selectors(const ArmPair &first, const ArmPair *second)
    {
        std::vector<Predicate> result;
        std::set<Predicate> emitted;
        auto add = [&](Predicate predicate) {
            if (predicate.terms.size() == 1 && predicate.invert) {
                predicate.terms[0].second = !predicate.terms[0].second;
                predicate.invert = false;
            }
            if (emitted.insert(predicate).second)
                result.push_back(std::move(predicate));
        };
        std::vector<SigBit> frontier;
        auto seed = [&](const ArmPair &pair) {
            add({{pair.selects(pair.one)}});
            for (int arm : {pair.zero, pair.one})
                if (arm != 0)
                    frontier.push_back(pair.route->select[arm-1]);
        };
        seed(first);
        if (second) {
            seed(*second);
            add(unite(first.selects(first.one), second->selects(second->one)));
            add(unite(first.selects(first.zero), second->selects(second->zero), true));
        }
        pool<SigBit> visited;
        // Stop expansion at arithmetic operands of a comparison.
        for (std::size_t i = 0; i < frontier.size(); ++i) {
            SigBit bit = frontier[i];
            if (!visited.insert(bit).second)
                continue;
            add({{{bit, false}}});
            add({{{bit, true}}});
            auto drivers = walker.signal_drivers.find(bit);
            if (drivers == walker.signal_drivers.end())
                continue;
            for (auto driver : drivers->second) {
                auto cell = driver.cell;
                if (!cell->type.in(ID($eq), ID($ne), ID($not), ID($and), ID($or),
                                   ID($reduce_and), ID($reduce_or), ID($reduce_bool),
                                   ID($logic_not), ID($logic_and), ID($logic_or)))
                    continue;
                for (IdString port : {ID::A, ID::B})
                    if (cell->hasPort(port))
                        for (auto input : walker.sigmap(cell->getPort(port)))
                            if (input.wire)
                                frontier.push_back(input);
            }
        }
        return result;
    }
    static bool stable(const Predicate &selector, const pool<SigBit> &changed)
    {
        return std::none_of(selector.terms.begin(), selector.terms.end(),
                            [&](Literal term) { return changed.count(term.first); });
    }

    bool legal(const Predicate &selector, const Requirement &requirement, const pool<SigBit> &changed)
    {
        ++search.selector_tests;
        if (!stable(selector, changed)) {
            ++search.dependency_rejects;
            return false;
        }
        int q = ezSAT::CONST_FALSE;
        for (auto [bit, invert] : selector.terms) {
            auto guard = proof.defined_bit(bit);
            if (!guard || !proof.undef_domain_valid) {
                ++search.guard_rejects;
                return false;
            }
            q = proof.sat.ez->OR(q, invert ? proof.sat.ez->NOT(*guard) : *guard);
        }
        if (selector.invert)
            q = proof.sat.ez->NOT(q);
        if (!proof.disjoint(requirement.one, proof.sat.ez->NOT(q)) ||
            !proof.disjoint(requirement.zero, q)) {
            ++search.conflict_rejects;
            return false;
        }
        return true;
    }

    static Word emit(Plan &plan, const Predicate &predicate)
    {
        Word signal;
        for (auto [bit, invert] : predicate.terms) {
            Word value = word(bit);
            if (invert)
                value = plan.add({ID($not), 1, value, {}, {}, false, {}});
            if (signal.empty())
                signal = std::move(value);
            else
                signal = plan.add({ID($or), 1, signal, value, {}, false, {}});
        }
        return signal;
    }

    static Word emit_pair(Plan &plan, const Sources &sources, Predicate selector)
    {
        auto a = word(sources.first), b = word(sources.second);
        if (selector.terms.size() == 1 && selector.terms[0].second) {
            selector.invert = !selector.invert;
            selector.terms[0].second = false;
        }
        if (selector.invert)
            std::swap(a, b);
        return plan.add({ID($mux), GetSize(a), a, b, emit(plan, selector), false, {}});
    }

    static void replace(Plan &plan, const ArmPair &pair, const Word &shared, const Predicate &enable)
    {
        auto &route = *pair.route;
        Word replacement = shared;
        if (route.parallel()) {
            int start = std::min(pair.zero, pair.one);
            int finish = std::max(pair.zero, pair.one);
            Word data, select, union_guard = emit(plan, enable);
            for (int arm = 1; arm < GetSize(route.data); ++arm) {
                if (arm == finish)
                    continue;
                Word branch = arm == start ? shared : word(route.data[arm]);
                data.insert(data.end(), branch.begin(), branch.end());
                select.push_back(arm == start ? union_guard[0]
                                             : native_share::PlanBit{route.select[arm-1]});
            }
            IdString type = select.size() == 1 ? ID($mux) : ID($pmux);
            replacement = plan.add({type, GetSize(route.output), word(route.data[0]), data, select, false, {}});
        }
        plan.original.append(route.output);
        plan.replacement.insert(plan.replacement.end(), replacement.begin(), replacement.end());
        plan.removed.push_back(route.cell);
    }

    Predicate enable(const ArmPair &pair)
    {
        if (!pair.route->parallel())
            return {};
        return unite(pair.selects(pair.zero), pair.selects(pair.one));
    }

    void quote(Kind kind, std::unique_ptr<Plan> plan, const ArmPair &first, const ArmPair *second,
               const Predicate &selector, const Predicate &gate_a, const Predicate &gate_b, bool fixed)
    {
        auto cost = area.quote(*plan);
        int index = ++search.proposals;
        auto &stat = search.kinds[kind];
        ++stat.count;
        if (!stat.best_index || cost.better_than(stat.best)) {
            stat.best_index = index;
            stat.best = cost;
        }
        log("MUX_ROUTE_SHARE quote proposal=%d kind=%s module=%s cell=%s peer=%s "
            "selector=%s enable=%s peer_enable=%s mode=%s before=%.9f after=%.9f delta=%.9f\n",
            index, kind_name[kind], log_id(walker.module), log_id(first.route->cell),
            second ? log_id(second->route->cell) : "-", predicate_name(selector).c_str(),
            predicate_name(gate_a).c_str(), predicate_name(gate_b).c_str(),
            fixed ? "existing" : "new", double(cost.before) / xls_share::characterized::scale,
            double(cost.before + cost.structural_delta) / xls_share::characterized::scale,
            double(cost.structural_delta) / xls_share::characterized::scale);
        cost.log_region("MUX_ROUTE_SHARE", index);
        if (cost.delta() < 0 && cost.better_than(search.winning_cost)) {
            search.winning_cost = cost;
            search.winning_index = index;
            search.winner = std::move(plan);
            search.module = walker.module;
        }
    }


    void window(const Sources &sources, const ArmPair &first, const ArmPair *second = nullptr)
    {
        ++search.seeds;
        if (!defined(*first.route) || (second && !defined(*second->route))) {
            ++search.guard_rejects;
            return;
        }
        auto a = requirements(first);
        auto gate_a = enable(first);
        auto &fanout_a = fanout(*first.route);
        if (!second) {
            if (!independent(first, a, fanout_a) || !stable(gate_a, fanout_a)) {
                ++search.dependency_rejects;
                return;
            }
            Kind kind = first.route->parallel() ? Factor : Retarget;
            Predicate original{{first.selects(first.one)}};
            for (const auto &selector : selectors(first, nullptr))
                if ((kind == Factor || selector != original) && legal(selector, a, fanout_a)) {
                    auto plan = std::make_unique<Plan>(kind_name[kind]);
                    auto shared = emit_pair(*plan, sources, selector);
                    replace(*plan, first, shared, gate_a);
                    quote(kind, std::move(plan), first, nullptr, selector, gate_a, {}, false);
                }
            return;
        }

        auto b = requirements(*second);
        auto gate_b = enable(*second);
        Kind kind = first.route->parallel() ? (second->route->parallel() ? Parallel : Anchored) : Binary;

        // The fixed binary peer already implements its original selector.
        Predicate anchor{{second->selects(second->one)}};
        bool fixed = kind == Anchored && independent(first, a, fanout_a) &&
                     stable(gate_a, fanout_a) && !intersects(fanout_a, second->route->output) &&
                     legal(anchor, a, fanout_a);
        if (fixed) {
            auto plan = std::make_unique<Plan>(kind_name[kind]);
            replace(*plan, first, word(second->route->output), gate_a);
            quote(kind, std::move(plan), first, second, anchor, gate_a, gate_b, true);
        }

        pool<SigBit> changed = fanout_a;
        const auto &fanout_b = fanout(*second->route);
        changed.insert(fanout_b.begin(), fanout_b.end());
        // Care predicates must be stable under both replacements, including
        // controls used only by the proof. The test also keeps the new DAG acyclic.
        if (!independent(first, a, changed) || !independent(*second, b, changed) ||
            !stable(gate_a, changed) || !stable(gate_b, changed)) {
            ++search.dependency_rejects;
            return;
        }
        Requirement combined{proof.sat.ez->OR(a.zero, b.zero), proof.sat.ez->OR(a.one, b.one), {}};
        for (const auto &selector : selectors(first, second))
            if ((!fixed || selector != anchor) && legal(selector, combined, changed)) {
                auto plan = std::make_unique<Plan>(kind_name[kind]);
                auto shared = emit_pair(*plan, sources, selector);
                replace(*plan, first, shared, gate_a);
                replace(*plan, *second, shared, gate_b);
                quote(kind, std::move(plan), first, second, selector, gate_a, gate_b, false);
            }
    }

public:
    Windows(ModWalker &walker, Search &search, const std::string &liberty_path)
        : walker(walker), proof(walker, boundaries(walker)), search(search), area(walker, liberty_path)
    {
        proof.sat.max_cell_complexity = 4;
        for (auto cell : walker.module->cells()) {
            if (!cell->type.in(ID($or), ID($reduce_or), ID($logic_or), ID($_OR_)))
                continue;
            auto inputs = walker.sigmap(cell->getPort(ID::A));
            if (cell->hasPort(ID::B))
                inputs.append(walker.sigmap(cell->getPort(ID::B)));
            auto output = walker.sigmap(cell->getPort(ID::Y));
            if (GetSize(inputs) == 2 && GetSize(output) == 1 && uniquely_driven(output[0])) {
                auto a = inputs[0], b = inputs[1];
                if (b < a)
                    std::swap(a, b);
                unions.try_emplace({a, b}, output[0]);
            }
        }
    }

    void run()
    {
        std::vector<Route> routes;
        for (auto cell : walker.module->selected_cells()) {
            if (!cell->type.in(ID($mux), ID($pmux)) || cell->get_bool_attribute(ID::keep))
                continue;
            Route route{cell, walker.sigmap(cell->getPort(ID::Y)), walker.sigmap(cell->getPort(ID::S)),
                        {walker.sigmap(cell->getPort(ID::A))}, {}};
            if (std::any_of(route.output.begin(), route.output.end(), [&](SigBit bit) {
                    return !uniquely_driven(bit);
                }))
                continue;
            auto b = walker.sigmap(cell->getPort(ID::B));
            int width = GetSize(route.output);
            for (int arm = 0; arm < GetSize(route.select); ++arm)
                route.data.push_back(b.extract(arm*width, width));
            routes.push_back(std::move(route));
        }
        std::sort(routes.begin(), routes.end(), [](const Route &a, const Route &b) {
            return a.cell->name < b.cell->name;
        });
        struct Group {
            std::vector<ArmPair> anchors, matches;
        };
        // Only an existing binary selection creates a key. A wide parallel
        // mux matches those keys through its arm index without making pairs.
        std::map<Sources, Group> index;
        pool<Cell *> anchored;
        for (auto &route : routes) {
            int first = route.parallel() ? 1 : 0, second = first + 1;
            if (route.parallel()) {
                if (GetSize(route.select) != 2)
                    continue;
                auto a = route.select[0], b = route.select[1];
                if (b < a)
                    std::swap(a, b);
                if (!unions.count({a, b}))
                    continue;
            }
            if (route.data[first] == route.data[second])
                continue;
            if (route.data[second] < route.data[first])
                std::swap(first, second);
            index[{route.data[first], route.data[second]}].anchors.push_back({&route, first, second});
            anchored.insert(route.cell);
        }

        std::map<SigSpec, std::vector<decltype(index)::iterator>> by_source;
        for (auto entry = index.begin(); entry != index.end(); ++entry)
            by_source[entry->first.first].push_back(entry);
        for (auto &route : routes) {
            if (!route.parallel() || anchored.count(route.cell))
                continue;
            std::map<SigSpec, std::vector<int>> positions;
            for (int arm = 1; arm < GetSize(route.data); ++arm)
                positions[route.data[arm]].push_back(arm);
            for (const auto &[source, zero] : positions) {
                auto groups = by_source.find(source);
                if (groups == by_source.end())
                    continue;
                for (auto entry : groups->second) {
                    auto one = positions.find(entry->first.second);
                    if (one != positions.end())
                        for (int a : zero)
                            for (int b : one->second)
                                entry->second.matches.push_back({&route, a, b});
                }
            }
        }
        auto share = [&](const Sources &sources, const ArmPair &a, const ArmPair &b) {
            if (b.route->parallel())
                window(sources, b, &a);
            else
                window(sources, a, &b);
        };
        for (const auto &[sources, group] : index)
            for (int i = 0; i < GetSize(group.anchors); ++i) {
                auto &anchor = group.anchors[i];
                window(sources, anchor);
                for (int j = i+1; j < GetSize(group.anchors); ++j)
                    share(sources, anchor, group.anchors[j]);
                for (const auto &match : group.matches)
                    share(sources, anchor, match);
            }
    }
};

struct MuxRouteSharePass : Pass {
    MuxRouteSharePass() : Pass("mux_route_share", "share a proved local word-level MUX route") {}

    void help() override
    {
        log("    mux_route_share [selection]\n");
        log("Use the least-area strictly improving proved candidate.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        Search search;
        // The historical -trial override belongs to the isolated route experiment.
        extra_args(args, 1, design);
        auto start = Clock::now();
        const auto liberty_path = design->scratchpad_get_string("datapath.liberty");
        auto modules = design->selected_unboxed_whole_modules();
        std::sort(modules.begin(), modules.end(), [](Module *a, Module *b) { return a->name < b->name; });
        for (auto module : modules) {
            ModWalker walker(design, module);
            if (combinational_dag(walker))
                Windows(walker, search, liberty_path).run();
            else
                log("MUX_ROUTE_SHARE skip module=%s reason=combinational_cycle\n", log_id(module));
        }
        if (search.winner) {
            log("MUX_ROUTE_SHARE select proposal=%d policy=strict delta=%.9f\n", search.winning_index,
                double(search.winning_cost.delta()) / xls_share::characterized::scale);
            search.winner->apply(design, search.module, "MUX_ROUTE_SHARE");
            Pass::call(design, "opt_clean");
        }
        for (int kind = 0; kind < KindCount; ++kind) {
            auto stat = search.kinds[kind];
            log("MUX_ROUTE_SHARE kind=%s proposals=%d best_proposal=%d best_delta=%.9f\n",
                kind_name[kind], stat.count, stat.best_index,
                double(stat.best.delta()) / xls_share::characterized::scale);
        }
        log("MUX_ROUTE_SHARE selector_tests=%d guard_rejects=%d dependency_rejects=%d "
            "conflict_rejects=%d\n", search.selector_tests, search.guard_rejects,
            search.dependency_rejects, search.conflict_rejects);
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
        log("MUX_ROUTE_SHARE seeds=%d proposals=%d commits=%d runtime_s=%.9f peak_kib=%ld\n",
            search.seeds, search.proposals, int(bool(search.winner)),
            std::chrono::duration<double>(Clock::now() - start).count(), usage.ru_maxrss);
    }
} MuxRouteSharePass;

PRIVATE_NAMESPACE_END
