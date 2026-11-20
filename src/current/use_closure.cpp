#include "selector_lifting.h"
#include <queue>

namespace xls_share {

struct ClosureFlow {
    struct Edge { int to, reverse; Area capacity; };
    std::vector<std::vector<Edge>> graph;
    std::vector<int> level, next;

    explicit ClosureFlow(int n) : graph(n), level(n), next(n) {}

    void add(int from, int to, Area capacity) {
        graph[from].push_back({to, GetSize(graph[to]), capacity});
        graph[to].push_back({from, GetSize(graph[from])-1, 0});
    }

    bool levels(int source, int sink) {
        std::fill(level.begin(), level.end(), -1);
        std::queue<int> pending;
        pending.push(source);
        level[source] = 0;
        while (!pending.empty()) {
            int v = pending.front();
            pending.pop();
            for (const auto &edge : graph[v])
                if (edge.capacity && level[edge.to] < 0) {
                    level[edge.to] = level[v] + 1;
                    pending.push(edge.to);
                }
        }
        return level[sink] >= 0;
    }

    Area push(int v, int sink, Area limit) {
        if (v == sink)
            return limit;
        for (int &i = next[v]; i < GetSize(graph[v]); ++i) {
            auto &edge = graph[v][i];
            if (edge.capacity == 0 || level[edge.to] != level[v] + 1)
                continue;
            Area flow = push(edge.to, sink, std::min(limit, edge.capacity));
            if (flow > 0) {
                edge.capacity -= flow;
                graph[edge.to][edge.reverse].capacity += flow;
                return flow;
            }
        }
        return 0;
    }

    void cut(int source, int sink, Area capacity) {
        while (levels(source, sink)) {
            std::fill(next.begin(), next.end(), 0);
            while (push(source, sink, capacity)) {}
        }
    }

    bool selected(int v) const { return level[v] >= 0; }
};

void lift_candidates(Module *module, const Operators &ops, Visibility &proof, RewriteSearch &search)
{
    const auto &walker = proof.walker;
    std::vector<SelectorEdits> edits;
    dict<Use, int> covered;
    pool<Cell *> producers;
    for (auto cell : module->selected_cells()) {
        if (!cell->type.in(ID($mux), ID($pmux), ID($_MUX_)) || cell->get_bool_attribute(ID::keep))
            continue;
        auto edit = selector_edits(cell, ops, proof, covered, producers, GetSize(edits));
        if (edit.direct)
            edits.push_back(std::move(edit));
    }
    if (edits.empty())
        return;

    // Producer outputs remain at the local boundary for these proposal weights.
    // Full-DAG deltas already include dead producers and cannot be added to the
    // isolated deletion rewards below.
    std::vector<Area> weights;
    for (auto &edit : edits)
        weights.push_back(-local_area_change(*edit.direct, walker));

    std::vector<pool<int>> deletions;
    for (auto op : producers) {
        auto bits = walker.sigmap(op->getPort(ID::Y));
        if (std::any_of(bits.begin(), bits.end(),
                        [&](SigBit bit) { return walker.signal_outputs.count(bit); }))
            continue;
        pool<Use> uses;
        walker.get_consumers(uses, bits);
        pool<int> required;
        if (uses.empty() || !std::all_of(uses.begin(), uses.end(), [&](Use use) {
                auto found = covered.find(use);
                if (found == covered.end()) return false;
                required.insert(found->second);
                return true;
            }))
            continue;
        // This isolated reward only proposes a set; shared gates are not additive.
        weights.push_back(local_operator_area(op, walker));
        deletions.push_back(std::move(required));
    }

    // Deletion earns area only if every edit that covers a use is selected.
    int source = GetSize(weights), sink = source+1;
    ClosureFlow graph(sink+1);
    Area bound = 1;
    for (int i = 0; i < GetSize(weights); ++i) {
        Area weight = weights[i];
        if (weight > 0) {
            graph.add(source, i, weight);
            bound += weight;
        } else if (weight < 0) {
            graph.add(i, sink, -weight);
        }
    }
    for (int i = 0; i < GetSize(deletions); ++i)
        for (int required : deletions[i])
            graph.add(GetSize(edits)+i, required, bound);
    graph.cut(source, sink, bound);

    std::vector<int> selected;
    for (int i = 0; i < GetSize(edits); ++i)
        if (graph.selected(i)) selected.push_back(i);
    if (selected.size() > 1) {
        Area proposal_gain = 0;
        for (int i = 0; i < GetSize(weights); ++i)
            if (graph.selected(i)) proposal_gain += weights[i];
        log("XLS closure proposal: edits=");
        for (int i : selected) log(" %d", i);
        log(" additive_gain_units=%lld.\n", static_cast<long long>(proposal_gain));

        auto direct = std::make_unique<Rewrite>("joint_lift");
        std::unique_ptr<Rewrite> expanded;
        if (std::any_of(selected.begin(), selected.end(), [&](int i) { return bool(edits[i].expanded); }))
            expanded = std::make_unique<Rewrite>("joint_lift");
        for (int i : selected) {
            const auto &edit = edits[i];
            direct->append(*edit.direct);
            if (expanded)
                expanded->append(*(edit.expanded ? edit.expanded : edit.direct));
        }
        // Only the selector outputs are rewired. The full DAG determines which
        // original producers remain live after combining the edits.
        search.offer(std::move(direct), std::move(expanded));
    }
    for (int i = 0; i < GetSize(edits); ++i) {
        auto &edit = edits[i];
        if (search.combine || (selected.size() == 1 && selected.front() == i)) {
            if (search.combine && (selected.size() != 1 || selected.front() != i)) {
                edit.direct->kind = "selector_atom";
                if (edit.expanded) edit.expanded->kind = "selector_atom";
            }
            search.offer(std::move(edit.direct), std::move(edit.expanded));
        } else if (edit.expanded) {
            search.offer(std::move(edit.expanded));
        }
    }
}

} // namespace xls_share
