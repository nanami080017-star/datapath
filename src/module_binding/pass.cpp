#include "routes.h"

#include <array>
#include <chrono>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using namespace module_binding;
using GroupKey = std::vector<int>;
using PartitionKey = std::vector<GroupKey>;

struct Source {
    const Resource *resource;
    int index;
    Shape shape;
    Word a, b;
};

struct Group {
    GroupKey members;
    int guard;
    Word a, b;
    std::vector<int> live;
    Area arithmetic;
};

struct Counts {
    long long guard_conflicts = 0, dependency_conflicts = 0, compatible = 0;
    int eligible = 0, participants = 0, groups = 0, groups_3plus = 0, cross_output_groups = 0;
    int new_mux_bits = 0, existing_mux_bits = 0;
    std::array<int, 3> saved{};
};

enum class Order { Cost, Scarcity, Arithmetic };

struct Partition {
    PartitionKey groups;
    Area proxy_delta;
};

int distance(const Word &a, const Word &b)
{
    int bits = 0;
    for (int i = 0; i < GetSize(a); ++i)
        bits += a[i] != b[i];
    return bits;
}

class Allocator {
    Demand &demand;
    Routes routes;
    std::vector<Source> sources;
    std::map<GroupKey, Group> quoted;
    std::vector<std::vector<bool>> original_paths;
    using Rank = std::tuple<Area, Area, Area, int, int>;

    const Group &group(const GroupKey &members)
    {
        auto found = quoted.find(members);
        if (found != quoted.end())
            return found->second;

        const auto &shape = sources[members.front()].shape;
        std::vector<Choice> left, right;
        int guard = 0;
        for (int member : members) {
            const auto &source = sources[member];
            const int demand_guard = source.resource->guard;
            bool swap_ports = false;
            if (shape.commutative() && shape.a == shape.b) {
                int straight = 0, crossed = 0;
                for (int i = 0; i < GetSize(left); ++i) {
                    straight += distance(source.a, left[i].word) + distance(source.b, right[i].word);
                    crossed += distance(source.b, left[i].word) + distance(source.a, right[i].word);
                }
                swap_ports = crossed < straight;
            }
            left.push_back({swap_ports ? source.b : source.a, demand_guard});
            right.push_back({swap_ports ? source.a : source.b, demand_guard});
            guard = demand.bdd().either(guard, demand_guard);
        }
        Word a = routes.route(left), b = routes.route(right);
        auto live = routes.footprint(a, b);
        Area arithmetic = operator_area(shape, a, b);
        return quoted.emplace(members, Group{members, guard, std::move(a), std::move(b),
                                             std::move(live), arithmetic}).first->second;
    }

    bool dependency(int from, int to) const
    {
        return sources[from].resource->dependencies.count(sources[to].index);
    }

public:
    Counts counts;

    Allocator(Demand &demand, const ModWalker &walk) : demand(demand), routes(demand.bdd(), walk)
    {
        std::map<Shape, std::vector<int>> buckets;
        for (int i = 0; i < GetSize(demand.resources); ++i) {
            const auto &resource = demand.resources[i];
            if (resource.guard <= 1 || resource.dependencies.count(i) ||
                resource.a.empty() || resource.b.empty() || resource.y.empty())
                continue;
            auto cell = resource.cell;
            Shape shape{cell->type,
                        {GetSize(resource.a), cell->getParam(ID::A_SIGNED).as_bool()},
                        {GetSize(resource.b), cell->getParam(ID::B_SIGNED).as_bool()},
                        GetSize(resource.y)};
            auto a = routes.word(resource.a), b = routes.word(resource.b);
            if (shape.commutative() && shape.b < shape.a) {
                std::swap(shape.a, shape.b);
                std::swap(a, b);
            }
            buckets[shape].push_back(GetSize(sources));
            sources.push_back({&resource, i, shape, std::move(a), std::move(b)});
        }
        counts.eligible = GetSize(sources);

        std::vector<bool> has_pair(sources.size());
        for (const auto &[shape, ids] : buckets)
            for (int i = 0; i < GetSize(ids); ++i)
                for (int j = i + 1; j < GetSize(ids); ++j) {
                    int a = ids[i], b = ids[j];
                    if (demand.bdd().overlaps(sources[a].resource->guard, sources[b].resource->guard))
                        ++counts.guard_conflicts;
                    else if (dependency(a, b) || dependency(b, a))
                        ++counts.dependency_conflicts;
                    else {
                        ++counts.compatible;
                        has_pair[a] = has_pair[b] = true;
                    }
                }

        // Dependencies are transitive in the original graph. Resources that
        // cannot join a group can therefore be dropped from the quotient.
        std::vector<Source> participants;
        for (int i = 0; i < GetSize(sources); ++i)
            if (has_pair[i])
                participants.push_back(std::move(sources[i]));
        sources = std::move(participants);
        counts.participants = GetSize(sources);
        original_paths.assign(sources.size(), std::vector<bool>(sources.size()));
        for (int i = 0; i < GetSize(sources); ++i)
            for (int j = 0; j < GetSize(sources); ++j)
                original_paths[i][j] = dependency(i, j);
    }

    Partition solve(Order order)
    {
        const int n = GetSize(sources);
        auto paths = original_paths;
        std::vector<const Group *> active(n);
        std::vector<int> references;
        auto update = [&](const Group &cluster, int step) {
            references.resize(routes.size());
            Area change = 0;
            for (int id : cluster.live) {
                int before = references[id];
                int after = (references[id] += step);
                change += ((after != 0) - (before != 0)) * routes.area(id);
            }
            return change;
        };
        for (int i = 0; i < n; ++i) {
            active[i] = &group({i});
            update(*active[i], 1);
        }

        Area proxy_delta = 0;
        for (;;) {
            std::vector<std::pair<int, int>> legal;
            std::vector<int> degrees(n);
            for (int i = 0; i < n; ++i) {
                if (!active[i])
                    continue;
                for (int j = i + 1; j < n; ++j) {
                    if (!active[j] || paths[i][j] || paths[j][i] ||
                        sources[i].shape != sources[j].shape ||
                        demand.bdd().overlaps(active[i]->guard, active[j]->guard))
                        continue;
                    legal.emplace_back(i, j);
                    ++degrees[i];
                    ++degrees[j];
                }
            }

            std::optional<Rank> best;
            const Group *joined = nullptr;
            Area best_delta = 0;
            for (auto [i, j] : legal) {
                const auto &a = *active[i], &b = *active[j];
                GroupKey members;
                std::set_union(a.members.begin(), a.members.end(), b.members.begin(), b.members.end(),
                               std::back_inserter(members));
                const auto &next = group(members);
                Area op_delta = next.arithmetic - a.arithmetic - b.arithmetic;
                Area delta = op_delta;
                delta += update(a, -1);
                delta += update(b, -1);
                delta += update(next, 1);
                update(next, -1);
                update(b, 1);
                update(a, 1);
                if (delta >= 0 && order != Order::Arithmetic)
                    continue;
                Rank rank{delta, op_delta, degrees[i] + degrees[j], i, j};
                if (order == Order::Scarcity)
                    rank = {degrees[i] + degrees[j], delta, op_delta, i, j};
                if (order == Order::Arithmetic)
                    rank = {op_delta, delta, degrees[i] + degrees[j], i, j};
                if (!best || rank < *best) {
                    best = rank;
                    joined = &next;
                    best_delta = delta;
                }
            }
            if (!best)
                break;

            const auto [rank_first, rank_second, rank_third, i, j] = *best;
            proxy_delta += best_delta;
            update(*active[i], -1);
            update(*active[j], -1);
            update(*joined, 1);
            active[i] = joined;
            active[j] = nullptr;

            // Only paths through the new quotient vertex are introduced.
            // Its inputs and users come from either merged vertex. The pair
            // was incomparable, so none of these paths closes a cycle.
            for (int k = 0; k < n; ++k)
                if (active[k] && k != i && (paths[k][i] || paths[k][j])) {
                    paths[k][i] = true;
                    for (int l = 0; l < n; ++l)
                        paths[k][l] = paths[k][l] || paths[i][l] || paths[j][l];
                }
            for (int k = 0; k < n; ++k)
                paths[i][k] = paths[i][k] || paths[j][k];
        }

        Partition result{{}, proxy_delta};
        for (auto cluster : active)
            if (cluster && cluster->members.size() > 1)
                result.groups.push_back(cluster->members);
        return result;
    }

    std::unique_ptr<xls_share::Rewrite> rewrite(const Partition &partition, Counts &result)
    {
        auto plan = std::make_unique<xls_share::Rewrite>("module resources");
        RouteConsumers consumers;
        for (int group = 0; group < GetSize(partition.groups); ++group) {
            const auto &cluster = quoted.at(partition.groups[group]);
            for (int id : cluster.live)
                consumers[id].push_back(group);
        }
        for (const auto &entry : consumers)
            if (routes.reused(entry.first))
                ++result.existing_mux_bits;
            else
                ++result.new_mux_bits;
        auto signals = routes.emit(plan->patch, consumers);
        auto signal = [&](const Word &word) {
            SigSpec value;
            for (int id : word)
                value.append(signals[id]);
            return value;
        };

        for (const auto &members : partition.groups) {
            const auto &cluster = quoted.at(members);
            const auto &source = sources[cluster.members.front()];
            const auto &shape = source.shape;
            ++result.groups;
            result.groups_3plus += cluster.members.size() > 2;
            result.saved[shape.type == ID($add) ? 0 : shape.type == ID($sub) ? 1 : 2] +=
                GetSize(cluster.members) - 1;

            // A cross-output group contains operations reaching distinct
            // nonempty, disjoint subsets of the original top-level outputs.
            bool cross_output = false;
            for (int i = 0; i < GetSize(members) && !cross_output; ++i)
                for (int j = i + 1; j < GetSize(members) && !cross_output; ++j) {
                    const auto &a = sources[members[i]].resource->outputs;
                    const auto &b = sources[members[j]].resource->outputs;
                    cross_output = !a.empty() && !b.empty() &&
                        std::none_of(a.begin(), a.end(), [&](SigBit bit) { return b.count(bit); });
                }
            result.cross_output_groups += cross_output;

            const auto name = "$module_binding$op$" + std::to_string(cluster.members.front());
            Wire *y = plan->patch.addWire(IdString(name + "$y"), shape.y);
            Cell *op = plan->patch.addCell(IdString(name), source.resource->cell);
            op->setPort(ID::A, signal(cluster.a));
            op->setPort(ID::B, signal(cluster.b));
            op->setPort(ID::Y, y);
            op->setParam(ID::A_WIDTH, shape.a.first);
            op->setParam(ID::B_WIDTH, shape.b.first);
            op->setParam(ID::A_SIGNED, shape.a.second);
            op->setParam(ID::B_SIGNED, shape.b.second);
            for (int member : cluster.members) {
                auto cell = sources[member].resource->cell;
                plan->removed.push_back(cell);
                plan->original.append(cell->getPort(ID::Y));
                plan->replacement.append(y);
            }
        }
        return plan;
    }
};

struct ModuleBindingPass : Pass {
    ModuleBindingPass() : Pass("module_binding", "allocate guarded arithmetic resources across a module") {}

    void help() override
    {
        log("\n    module_binding [selection]\n\n");
        log("Bind mutually exclusive $add, $sub and $mul operations using guard and\n");
        log("dependency analysis from every observable use. Compare complete allocations\n");
        log("and shared input routes with the original circuit's structural area.\n");
        log("Select whole modules after proc and before alumacc.\n\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        log_header(design, "Executing MODULE_BINDING pass.\n");
        auto started = std::chrono::steady_clock::now();
        extra_args(args, 1, design);
        for (auto module : design->selected_modules()) {
            if (!design->selected_whole_module(module) || !module->processes.empty())
                log_cmd_error("module_binding requires a whole module with processes lowered: %s\n", log_id(module));
            pool<Cell *> selected;
            int total_ops = 0;
            for (auto cell : module->selected_cells()) {
                selected.insert(cell);
                total_ops += cell->type.in(ID($add), ID($sub), ID($mul));
            }
            Demand demand(module, selected);
            const ModWalker &walk = demand.graph();
            Allocator allocator(demand, walk);
            Counts chosen = allocator.counts;
            int proposals = 0;
            Area baseline = 0, area_delta = 0, proxy_delta = 0;
            std::unique_ptr<xls_share::Rewrite> best;

            if (allocator.counts.compatible) {
                ModWalker area_walk = walk;
                for (auto wire : module->wires())
                    if (wire->get_bool_attribute(ID::keep))
                        for (SigBit bit : area_walk.sigmap(wire))
                            if (bit.wire)
                                area_walk.signal_outputs.insert(bit);
                pool<Cell *> boundaries;
                for (const auto &[bit, drivers] : area_walk.signal_drivers)
                    if (drivers.size() > 1 || area_walk.signal_inputs.count(bit))
                        for (const auto &driver : drivers)
                            boundaries.insert(driver.cell);
                xls_share::AreaQuote quote(area_walk, boundaries);
                baseline = quote.total();

                std::set<PartitionKey> visited;
                for (Order order : {Order::Cost, Order::Scarcity, Order::Arithmetic}) {
                    auto allocation = allocator.solve(order);
                    if (allocation.groups.empty() || !visited.insert(allocation.groups).second)
                        continue;
                    Counts counts = allocator.counts;
                    auto plan = allocator.rewrite(allocation, counts);
                    std::array<const xls_share::Rewrite *, 1> edits{plan.get()};
                    Area delta = quote.change(edits);
                    ++proposals;
                    log("MODULE_BINDING_PROPOSAL module=%s index=%d groups=%d saved_add=%d saved_sub=%d "
                        "saved_mul=%d proxy_delta=%.6f area_delta=%.6f\n", log_id(module), proposals,
                        counts.groups, counts.saved[0], counts.saved[1], counts.saved[2],
                        double(allocation.proxy_delta) / weights::scale, double(delta) / weights::scale);
                    if (delta < area_delta) {
                        area_delta = delta;
                        proxy_delta = allocation.proxy_delta;
                        chosen = counts;
                        best = std::move(plan);
                    }
                }
            }
            if (best)
                best->apply(design, module, "MODULE_BINDING");

            log("MODULE_BINDING module=%s total_ops=%d eligible=%d participants=%d guard_conflicts=%lld "
                "dependency_conflicts=%lld compatible=%lld proposals=%d groups=%d groups_3plus=%d "
                "cross_output_groups=%d saved_add=%d saved_sub=%d saved_mul=%d new_mux_bits=%d "
                "existing_mux_bits=%d proxy_delta=%.6f area_before=%.6f area_delta=%.6f\n",
                log_id(module), total_ops, chosen.eligible, chosen.participants, chosen.guard_conflicts,
                chosen.dependency_conflicts, chosen.compatible, proposals, chosen.groups, chosen.groups_3plus,
                chosen.cross_output_groups, chosen.saved[0], chosen.saved[1], chosen.saved[2],
                chosen.new_mux_bits, chosen.existing_mux_bits, double(proxy_delta) / weights::scale,
                double(baseline) / weights::scale, double(area_delta) / weights::scale);
        }
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        log("MODULE_BINDING_SECONDS %.9f MODULE_BINDING_PEAK_KIB %ld\n",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), usage.ru_maxrss);
    }
} ModuleBindingPass;

PRIVATE_NAMESPACE_END
