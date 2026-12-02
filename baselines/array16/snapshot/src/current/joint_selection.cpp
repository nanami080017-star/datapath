#include "joint_selection.h"
#include <numeric>
#include <set>
#include <string_view>

namespace xls_share::joint {

const Yosys::pool<Cell *> &JointSelection::reachable(int id)
{
    auto found = live.find(id);
    if (found == live.end())
        found = live.emplace(id, search.live_after(*pool[id].second)).first;
    return found->second;
}

// Disjoint bindings can affect only their own original member outputs.
bool JointSelection::unreachable(int id, int other)
{
    const auto &reached = reachable(other);
    const auto &removed = pool[id].second->removed;
    return std::none_of(removed.begin(), removed.end(),
                        [&](Cell *cell) { return reached.count(cell); });
}

std::optional<Area> JointSelection::sibling_quote(int id, int partner)
{
    auto other = siblings.find(id);
    if (other == siblings.end()) return {};
    int sibling = other->second;
    auto prior = quotes.find({std::min(sibling, partner), std::max(sibling, partner)});
    if (prior == quotes.end() && !unreachable(partner, sibling)) return {};

    // Only try the projection if the partner removes every original
    // arithmetic driver on which the sibling live cones differ.
    const auto &left = reachable(id), &right = reachable(sibling), &context = reachable(partner);
    bool differs = false;
    for (auto cell : deps.cells) {
        if (!arithmetic(cell) || left.count(cell) == right.count(cell)) continue;
        if (context.count(cell)) return {};
        differs = true;
    }
    if (!differs) return {};
    if (prior == quotes.end()) {
        Occupied used(GetSize(deps.cells), parts);
        if (!used.try_add(sibling) || !used.try_add(partner)) return {};
    }

    if (!search.same_binding_outputs(*pool[id].second, *pool[sibling].second,
                                     *pool[partner].second)) return {};
    return prior == quotes.end() ? pool[sibling].first : prior->second;
}

Area JointSelection::quote(Family atoms)
{
    if (atoms.empty()) return 0;
    if (atoms.size() == 1) return pool[atoms.front()].first;
    std::sort(atoms.begin(), atoms.end());
    auto prior = quotes.find(atoms);
    if (prior != quotes.end()) return prior->second;
    std::optional<Area> reused;
    if (atoms.size() == 2 && parts[atoms[0]].binding && parts[atoms[1]].binding) {
        int a = atoms[0], b = atoms[1];
        if (unreachable(a, b)) {
            reused = pool[b].first;
            ++dead_pairs;
        } else if (unreachable(b, a)) {
            reused = pool[a].first;
            ++dead_pairs;
        } else {
            reused = sibling_quote(a, b);
            if (!reused) reused = sibling_quote(b, a);
            if (reused) ++equivalent_pairs;
        }
    }
    Area change;
    if (reused) {
        change = *reused;
    } else {
        std::vector<const Rewrite *> edits;
        edits.reserve(atoms.size());
        for (int id : atoms) edits.push_back(pool[id].second.get());
        change = search.area_change(edits);
    }
    int index = search.count++;
    log("XLS joint proposal: index=%d delta_units=%lld atoms=", index, (long long)change);
    for (int id : atoms) log(" %d", id);
    log(".\n");
    if (change < std::min(Area(0), search.delta)) {
        search.delta = change;
        search.best_index = index;
        best_atoms = atoms;
    }
    quotes.emplace(std::move(atoms), change);
    return change;
}

// Recompute each removal on the common root DAG. A shared producer stays
// charged until its last use disappears; adding standalone deltas misses this.
Area JointSelection::prune(Family &atoms)
{
    Area change = quote(atoms);
    Family order = atoms;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return pool[a].first > pool[b].first;
    });
    for (int id : order) {
        if (atoms.size() < 2) break;
        Family smaller = atoms;
        smaller.erase(std::find(smaller.begin(), smaller.end(), id));
        Area next = quote(smaller);
        if (next <= change) {
            atoms = std::move(smaller);
            change = next;
        }
    }
    return change;
}

void JointSelection::run()
{
    // With the original demand controls fixed, a conditional arithmetic
    // replacement preserves every originally demanded bit in its fanout.
    std::map<int, Family> displaced;
    for (int id = 0; id < GetSize(pool); ++id) {
        auto &edit = *pool[id].second;
        std::string_view kind(edit.kind);
        bool conditional = kind == "share" || kind == "sum_group_binding" || kind == "multilevel_binding";
        if (conditional && std::any_of(edit.removed.begin(), edit.removed.end(),
                [&](Cell *c) { return deps.guard_cone[deps.index.at(c)]; })) continue;
        active.push_back(id);
        auto &w = parts[id] = footprint(edit, deps);
        if (pool[id].first < 0)
            choices.push_back({{id}, pool[id].first, GetSize(w.writes)});
        if (conditional) continue;

        // A producer occurring in an old root cone but absent from every
        // input of the new expression can lose uses across several roots.
        Yosys::pool<int> retained(w.reads.begin(), w.reads.end()), lost;
        for (int root : w.writes)
            for (int p : deps.cone(root))
                if (arithmetic(deps.cells[p]) && !retained.count(p)) lost.insert(p);
        for (int p : lost) displaced[p].push_back(id);
    }
    const auto remaining = remaining_families();
    if (search.delta < 0) best_atoms = {search.best_index};
    for (const auto &family : remaining) {
        Area change = quote(family);
        if (change < 0) {
            const int size = GetSize(parts[family[0]].writes) + GetSize(parts[family[1]].writes);
            choices.push_back({family, change, size});
        }
    }

    std::set<Family> bundles;
    for (auto &[p, edits] : displaced) {
        if (edits.size() < 2) continue;
        // Start from individual roots, so a pre-combined closure does not
        // consume the same writes before their alternative cover is quoted.
        std::stable_sort(edits.begin(), edits.end(), [&](int a, int b) {
            auto x = std::make_pair(parts[a].writes.size(), pool[a].first);
            auto y = std::make_pair(parts[b].writes.size(), pool[b].first);
            return x < y;
        });
        Occupied used(GetSize(deps.cells), parts);
        for (int id : edits) used.try_add(id);
        Family family = std::move(used.atoms);
        if (family.size() < 2) continue;
        Area change = prune(family);
        std::sort(family.begin(), family.end());
        if (family.size() > 1 && change < 0 && bundles.insert(family).second) {
            int size = 0;
            for (int id : family) size += GetSize(parts[id].writes);
            choices.push_back({std::move(family), change, size});
        }
    }

    // Weighted set-packing proposals by total saving and saving per
    // consumed cell. Only complete combined DAG quotes can win a round.
    for (bool density : {false, true}) {
        std::vector<int> order(choices.size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](int i, int j) {
            const auto &a = choices[i], &b = choices[j];
            if (density) {
                auto left = __int128(a.delta) * b.size, right = __int128(b.delta) * a.size;
                if (left != right) return left < right;
            }
            return a.delta < b.delta;
        });
        Occupied used(GetSize(deps.cells), parts);
        for (int i : order) used.try_add(choices[i].atoms);
        Family family = std::move(used.atoms);
        if (family.size() > 1) prune(family);
    }
    compare_solvers();
    if (best_atoms.size() > 1) {
        search.best = std::make_unique<Rewrite>("joint_selection");
        for (int id : best_atoms) search.best->append(*pool[id].second);
    }
    log("FRONTIER_PRUNING dag_evals=%d unreachable_pairs=%d equivalent_pairs=%d materialized_joint=%d.\n",
        GetSize(quotes) - dead_pairs - equivalent_pairs, dead_pairs, equivalent_pairs,
        int(best_atoms.size() > 1));
}

} // namespace xls_share::joint

namespace xls_share {

void joint_candidates(RewriteSearch &search, const Operators &ops, Visibility &proof)
{
    joint::JointSelection(search, ops, proof).run();
}
} // namespace xls_share
