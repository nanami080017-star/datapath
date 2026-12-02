#include "joint_selection.h"
#include <cstdlib>
#include <iterator>
#include <numeric>
#include <random>
#include <set>

namespace xls_share::joint {

std::vector<Family> JointSelection::remaining_families()
{
    std::map<Family, Family> variants;
    std::vector<Family> by_member(deps.cells.size()), successors(deps.cells.size());
    Family ordinary;
    for (int id : active) {
        if (!parts[id].binding) continue;
        const auto &writes = parts[id].writes;
        variants[writes].push_back(id);
        if (std::string_view(pool[id].second->kind) != "share") continue;
        ordinary.push_back(id);
        for (int cell : writes) by_member[cell].push_back(id);
    }
    if (ordinary.size() < 2) return {};

    for (int cell = 0; cell < GetSize(by_member); ++cell)
        if (!by_member[cell].empty())
            for (int input : deps.cone(cell))
                if (input != cell && !by_member[input].empty())
                    successors[input].push_back(cell);

    struct Plan {
        int seed, source;
        Family remaining;
    };
    struct Remainder {
        int source;
        Family members;
    };
    std::vector<Plan> plans;
    std::set<std::pair<Family, Family>> emitted;
    int seeds = 0;
    for (int seed : ordinary) {
        const auto &writes = parts[seed].writes;
        int rarest = *std::min_element(writes.begin(), writes.end(), [&](int a, int b) {
            return by_member[a].size() < by_member[b].size();
        });
        if (std::any_of(by_member[rarest].begin(), by_member[rarest].end(), [&](int other) {
            const auto &larger = parts[other].writes;
            return larger.size() > writes.size() &&
                   std::includes(larger.begin(), larger.end(), writes.begin(), writes.end());
        })) continue;

        ++seeds;
        Yosys::pool<int> neighbors;
        dict<int, Family> upstream, downstream;
        for (int cell : writes) {
            neighbors.insert(by_member[cell].begin(), by_member[cell].end());
            for (int input : deps.cone(cell))
                if (input != cell && !by_member[input].empty())
                    upstream[input].push_back(cell);
            for (int output : successors[cell])
                downstream[output].push_back(cell);
        }

        // Each remainder member must serve one side of this seed's data
        // dependency boundary. The relation includes unbound intermediate cells.
        using Boundary = std::pair<bool, Family>;
        std::map<Boundary, Remainder> boundaries;
        for (int source : neighbors) {
            const auto &other = parts[source].writes;
            Family remaining;
            std::set_difference(other.begin(), other.end(), writes.begin(), writes.end(),
                                std::back_inserter(remaining));
            if (remaining.size() < 2) continue;
            Yosys::pool<int> served;
            int inputs = 0, outputs = 0;
            for (int cell : remaining) {
                auto in = upstream.find(cell);
                if (in != upstream.end()) {
                    ++inputs;
                    served.insert(in->second.begin(), in->second.end());
                }
                auto out = downstream.find(cell);
                if (out != downstream.end()) {
                    ++outputs;
                    served.insert(out->second.begin(), out->second.end());
                }
            }
            if ((inputs && outputs) || std::max(inputs, outputs) != GetSize(remaining))
                continue;
            Family boundary(served.begin(), served.end());
            std::sort(boundary.begin(), boundary.end());
            Boundary key{inputs != 0, std::move(boundary)};
            auto found = boundaries.find(key);
            auto rank = [&](int id, int size) {
                return std::make_tuple(-size, pool[id].first, id);
            };
            if (found == boundaries.end() ||
                rank(source, GetSize(remaining)) <
                rank(found->second.source, GetSize(found->second.members)))
                boundaries.insert_or_assign(std::move(key), Remainder{source, std::move(remaining)});
        }

        // Prefer covering more of the same boundary when the remainder
        // can bind at least as many operators. Area decides among full plans.
        for (const auto &[boundary, remainder] : boundaries) {
            const auto &[direction, served] = boundary;
            if (std::any_of(boundaries.begin(), boundaries.end(), [&](const auto &larger) {
                const auto &[other_direction, other_served] = larger.first;
                return other_direction == direction && other_served.size() > served.size() &&
                       larger.second.members.size() >= remainder.members.size() &&
                       std::includes(other_served.begin(), other_served.end(), served.begin(), served.end());
            })) continue;
            if (emitted.insert(std::minmax(writes, remainder.members)).second)
                plans.push_back({seed, remainder.source, remainder.members});
        }
    }

    int rebuilt = 0;
    for (const auto &plan : plans) {
        auto &ids = variants[plan.remaining];
        if (!ids.empty()) continue;
        Group group;
        for (int cell : plan.remaining) group.push_back(deps.cells[cell]->name);
        std::sort(group.begin(), group.end());
        std::unique_ptr<Rewrite> lifted;
        auto plain = make_share(deps.walker.module, ops, proof, group, &lifted);
        const int first = GetSize(pool);
        // Register unique atoms before joint quotes consume log indices.
        search.offer(std::move(plain), std::move(lifted));
        for (int id = first; id < GetSize(pool); ++id) {
            ids.push_back(id);
            parts.push_back(footprint(*pool[id].second, deps));
        }
        ++rebuilt;
    }

    for (const auto &[writes, ids] : variants)
        if (ids.size() == 2) {
            siblings.emplace(ids[0], ids[1]);
            siblings.emplace(ids[1], ids[0]);
        }

    Occupied used(GetSize(deps.cells), parts);
    std::vector<Family> families;
    for (const auto &plan : plans) {
        const auto &writes = parts[plan.seed].writes;
        const auto &remaining_ids = variants.at(plan.remaining);
        log("XLS remainder family: seed=%d source=%d seed_atoms=", plan.seed, plan.source);
        for (int id : variants.at(writes)) log(" %d", id);
        log(" remaining_atoms=");
        for (int id : remaining_ids) log(" %d", id);
        log(" seed_members=");
        for (auto cell : pool[plan.seed].second->removed) log(" %s", log_id(cell));
        log(" remaining_members=");
        for (auto cell : pool[remaining_ids.front()].second->removed) log(" %s", log_id(cell));
        log(".\n");
        for (int seed : variants.at(writes))
            for (int residual : remaining_ids) {
                Family family{seed, residual};
                if (!used.try_add(family)) continue;
                used.pop();
                used.pop();
                families.push_back(std::move(family));
            }
    }
    log("XLS remainder frontier: seeds=%d plans=%d rebuilt=%d legal_variants=%d.\n",
        seeds, GetSize(plans), rebuilt, GetSize(families));
    return families;
}

// Anchor memberships refer only to original writes and their direct drivers.
// A candidate can participate in several distinct neighborhoods.
std::vector<Family> JointSelection::structural_windows() const
{
    std::map<int, Family> anchors;
    for (int id : active) {
        auto insert = [&](int cell) {
            auto &members = anchors[cell];
            if (members.empty() || members.back() != id) members.push_back(id);
        };
        for (int root : parts[id].writes) {
            insert(root);
            for (int driver : deps.inputs[root]) insert(driver);
        }
    }
    std::set<Family> unique;
    std::vector<bool> in_group(pool.size());
    for (auto &[cell, members] : anchors)
        if (members.size() > 1) {
            for (int id : members) in_group[id] = true;
            unique.insert(std::move(members));
        }
    for (int id : active)
        if (!in_group[id]) unique.insert({id});
    return {unique.begin(), unique.end()};
}

// Keep a finite supply of unquoted legal families. The first 24 suffice to
// fill any unused budget; returning fewer proves the space is exhausted.
std::vector<Family> JointSelection::spare_families() const
{
    Family order = active;
    std::mt19937 rng(seed);
    std::shuffle(order.begin(), order.end(), rng);
    std::vector<Family> spare;
    Occupied used(GetSize(deps.cells), parts);
    std::function<void(int)> enumerate = [&](int first) {
        for (int i = first; i < GetSize(order) && GetSize(spare) < budget; ++i) {
            if (!used.try_add(order[i])) continue;
            if (used.atoms.size() > 1) {
                Family key = used.atoms;
                std::sort(key.begin(), key.end());
                if (!quotes.count(key)) spare.push_back(std::move(key));
            }
            if (i + 1 < GetSize(order) && GetSize(spare) < budget)
                enumerate(i + 1);
            used.pop();
        }
    };
    enumerate(0);
    return spare;
}

void JointSelection::compare_solvers()
{
    const char *setting = std::getenv("WINDOW_STUDY_SOLVER");
    std::string_view solver = setting ? setting : "greedy";
    if (solver != "greedy" && solver != "random" && solver != "evolution")
        log_cmd_error("Unknown WINDOW_STUDY_SOLVER '%s'.\n", solver.data());
    auto windows = structural_windows();
    std::vector<int> memberships(pool.size());
    for (const Family &window : windows)
        for (int id : window) ++memberships[id];
    int overlap = std::count_if(memberships.begin(), memberships.end(),
                                [](int n) { return n > 1; });
    Area greedy = std::min(Area(0), search.delta);
    int common = GetSize(quotes), attempts = 0, extra = 0, fills = 0, improvements = 0;
    if (solver != "greedy" && active.size() > 1) {
        auto spare = spare_families();
        std::mt19937 rng(seed);
        auto draw = [&](int n) { return std::uniform_int_distribution<int>(0, n - 1)(rng); };
        using Scored = std::pair<Area, Family>;
        std::vector<Scored> parents{{0, {}}};
        constexpr int elite_size = 4;
        auto keep_elites = [&]() {
            std::sort(parents.begin(), parents.end());
            if (GetSize(parents) > elite_size) parents.resize(elite_size);
        };
        // Both methods start with the same best previously quoted families.
        for (int id : active) {
            parents.emplace_back(pool[id].first, Family{id});
            keep_elites();
        }
        for (const auto &[family, score] : quotes) {
            parents.emplace_back(score, family);
            keep_elites();
        }
        int next_spare = 0;
        while (extra < GetSize(spare)) {
            int first = draw(GetSize(parents));
            int second = draw(GetSize(parents));
            const Family &window = windows[draw(GetSize(windows))];
            int mutation = window[draw(GetSize(window))];
            Family child = offspring(parents[first].second, parents[second].second,
                                     window, mutation);
            ++attempts;
            if (child.size() < 2 || quotes.count(child)) {
                do {
                    log_assert(next_spare < GetSize(spare));
                    child = spare[next_spare++];
                    ++attempts;
                } while (quotes.count(child));
                ++fills;
            }
            Area prior = std::min(Area(0), search.delta);
            Area score = quote(child);
            ++extra;
            if (score < prior) ++improvements;
            parents.emplace_back(score, std::move(child));
            if (solver == "evolution") keep_elites();
        }
    }
    std::map<std::string, int> kinds;
    for (int id : best_atoms) ++kinds[pool[id].second->kind];
    std::string types;
    for (const auto &[kind, n] : kinds) {
        if (!types.empty()) types += ",";
        types += kind + ":" + std::to_string(n);
    }
    log("WINDOW_STUDY solver=%s seed=%u atoms=%d eligible=%d windows=%d overlap=%d "
        "joint_evals=%d greedy_evals=%d extra_evals=%d attempts=%d fallback_evals=%d "
        "improvements=%d greedy_delta_units=%lld final_delta_units=%lld selected_types=%s\n",
        solver.data(), seed, GetSize(pool), GetSize(active), GetSize(windows), overlap,
        GetSize(quotes), common, extra, attempts, fills, improvements, (long long)greedy,
        (long long)std::min(Area(0), search.delta), types.empty() ? "none" : types.c_str());
}

} // namespace xls_share::joint
