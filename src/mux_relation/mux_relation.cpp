#include "../matrix_decomp/guards.h"

#include <map>
#include <set>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Row = std::map<int, int>;  // selected data-word id -> demand BDD
using Pair = std::pair<int, int>;

struct Selector {
    Cell *cell;
    SigSpec output, select;
    std::vector<SigSpec> arms;
    std::vector<int> masks;
    bool root = false;
};

struct Component {
    std::vector<int> members, roots;
    pool<SigBit> operands;
    std::set<int> depends;
};
const pool<ModWalker::PortBit> no_consumers;
class Network {
public:
    ModWalker walk;
    matrix::Guards guards;
    std::vector<Selector> nodes;
    dict<SigSpec, int> drivers;
    std::vector<Component> components;
    std::vector<int> label;
    dict<Cell *, int> index;

    Network(Design *design, Module *module) : walk(design, module), guards(walk)
    {
        std::vector<Cell *> cells;
        for (auto cell : module->selected_cells())
            if (cell->type.in(ID($mux), ID($pmux)) && !cell->get_bool_attribute(ID::keep))
                cells.push_back(cell);
        std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        for (Cell *cell : cells)
            collect(cell);

        std::vector<int> group;
        for (int i = 0; i < GetSize(nodes); ++i)
            group.push_back(i);
        auto find = [&](int i) {
            while (group[i] != i) {
                group[i] = group[group[i]];
                i = group[i];
            }
            return i;
        };
        dict<SigSpec, int> owner;
        for (int i = 0; i < GetSize(nodes); ++i)
            for (auto &arm : nodes[i].arms) {
                if (arm.is_fully_const())
                    continue;
                int source = drivers.at(arm, -1);
                if (source < 0) {
                    auto [it, inserted] = owner.emplace(arm, i);
                    source = it->second;
                }
                group[find(i)] = find(source);
            }
        std::map<int, int> number;
        for (int i = 0; i < GetSize(nodes); ++i) {
            auto [it, added] = number.emplace(find(i), GetSize(components));
            if (added)
                components.emplace_back();
            label.push_back(it->second);
            components[it->second].members.push_back(i);
        }
        pool<SigBit> preserved = walk.signal_outputs;
        for (auto wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (auto bit : walk.sigmap(SigSpec(wire)))
                    preserved.insert(bit);
        for (int i = 0; i < GetSize(nodes); ++i) {
            auto &n = nodes[i];
            auto &c = components[label[i]];
            for (SigBit bit : n.output) {
                if (preserved.count(bit))
                    n.root = true;
                for (auto &use : walk.signal_consumers.at(bit, no_consumers)) {
                    int consumer = index.at(use.cell, -1);
                    bool internal = false;
                    if (consumer >= 0 && use.port.in(ID::A, ID::B)) {
                        auto &s = nodes[consumer];
                        int arm = use.port == ID::A ? 0 : 1 + use.offset / GetSize(s.output);
                        internal = s.arms[arm] == n.output;
                    }
                    if (!internal)
                        n.root = true;
                }
            }
            if (n.root)
                c.roots.push_back(i);
            for (SigBit bit : n.select)
                c.operands.insert(bit);
            for (auto &word : n.arms)
                if (!drivers.count(word))
                    for (SigBit bit : word)
                        c.operands.insert(bit);
        }
        for (auto &c : components) {
            // Contracting a whole jointly rewritten component can introduce dependencies
            // between its output roots. Reject cycles in this conservative component graph.
            std::vector<SigBit> pending(c.operands.begin(), c.operands.end());
            pool<Cell *> seen;
            for (size_t i = 0; i < pending.size(); ++i) {
                auto ds = walk.signal_drivers.find(pending[i]);
                if (ds == walk.signal_drivers.end()) continue;
                for (auto &d : ds->second) {
                    int n = index.at(d.cell, -1);
                    if (n >= 0) {
                        c.depends.insert(label[n]);
                    } else if (seen.insert(d.cell).second) {
                        auto uses = walk.cell_inputs.find(d.cell);
                        if (uses != walk.cell_inputs.end())
                            pending.insert(pending.end(), uses->second.begin(), uses->second.end());
                    }
                }
            }
        }
    }

    bool feedback(int id) const
    {
        std::vector<int> pending(components[id].depends.begin(), components[id].depends.end());
        std::set<int> seen;
        for (size_t i = 0; i < pending.size(); ++i) {
            int n = pending[i];
            if (n == id) return true;
            if (seen.insert(n).second)
                pending.insert(pending.end(), components[n].depends.begin(), components[n].depends.end());
        }
        return false;
    }

private:
    void collect(Cell *cell)
    {
        SigSpec y = walk.sigmap(cell->getPort(ID::Y));
        for (auto bit : y) {
            auto source = walk.signal_drivers.find(bit);
            if (!bit.wire || walk.signal_inputs.count(bit) || source == walk.signal_drivers.end() ||
                source->second.size() != 1 || source->second.begin()->cell != cell)
                return;
        }
        SigSpec s = walk.sigmap(cell->getPort(ID::S)), b = walk.sigmap(cell->getPort(ID::B));
        Selector node{cell, y, s, {walk.sigmap(cell->getPort(ID::A))}, {0}};
        auto &bdd = guards.bdd;
        int claimed = 0;
        for (int i = 0; i < GetSize(s); ++i) {
            auto [low, high] = guards.predicate(s[i]);
            if (bdd.overlaps(low, high) || bdd.overlaps(high, claimed))
                return;
            claimed = bdd.either(claimed, high);
            node.arms.push_back(b.extract(i * GetSize(y), GetSize(y)));
            node.masks.push_back(high);
        }
        node.masks[0] = bdd.negate(claimed);
        int id = GetSize(nodes);
        drivers[y] = index[cell] = id;
        nodes.push_back(std::move(node));
    }
};

struct WireWord {
    SigSpec leaf;
    int a = -1, b = -1, select = -1, width = 0;
};

class Synthesis {
    Network &net;
    const Component &component;
    matrix::Bdd &bdd;
    dict<SigSpec, int> leaves;
    std::map<int, Row> expanded;
    std::set<int> active;
    std::vector<Row> rows;
    std::vector<WireWord> words;
    std::map<int, SigBit> known;
    std::map<Pair, int> separators;
    std::map<int, int> control_cost;
    std::set<int> used_control;
    bool separate;
    int intern(const SigSpec &word)
    {
        auto [it, added] = leaves.emplace(word, GetSize(words));
        if (added)
            words.push_back({word, -1, -1, -1, GetSize(word)});
        return it->second;
    }

    bool expand(int id)
    {
        if (expanded.count(id)) return true;
        if (!active.insert(id).second) return false;
        const auto &n = net.nodes[id];
        Row row;
        for (int k = 0; k < GetSize(n.arms); ++k) {
            if (!n.masks[k]) continue;
            int child = net.drivers.at(n.arms[k], -1);
            if (child >= 0) {
                if (!expand(child)) return false;
                for (auto [word, guard] : expanded.at(child)) {
                    int active_mask = bdd.both(n.masks[k], guard);
                    if (active_mask)
                        row[word] = bdd.either(row[word], active_mask);
                }
            } else {
                int word = intern(n.arms[k]);
                row[word] = bdd.either(row[word], n.masks[k]);
            }
        }
        active.erase(id);
        expanded.emplace(id, std::move(row));
        return true;
    }

    void collect_control(int id, std::set<int> &seen) const
    {
        if (known.count(id) || id <= 1 || !seen.insert(id).second) return;
        auto n = bdd[id];
        if (n.low == 0 && n.high == 1) {
            seen.erase(id);
            return;
        }
        collect_control(n.low, seen);
        collect_control(n.high, seen);
    }

    int cost(int id)
    {
        auto it = control_cost.find(id);
        if (it != control_cost.end()) return it->second;
        std::set<int> live;
        collect_control(id, live);
        return control_cost[id] = GetSize(live);
    }

    int selector(int high, int low)
    {
        Pair key{high, low};
        auto found = separators.find(key);
        if (found != separators.end()) return found->second;
        // Either completion of the unspecified states is legal. First try existing
        // decodes, then project away variables that cannot distinguish high from low.
        int result = high;
        int alternate = bdd.negate(low);
        if (cost(alternate) < cost(result)) result = alternate;
        if (cost(result)) {
            pool<int> variables, visited;
            bdd.support(high, variables, visited);
            bdd.support(low, variables, visited);
            std::vector<int> order(variables.begin(), variables.end());
            std::sort(order.rbegin(), order.rend());
            for (int var : order) {
                matrix::Bdd::OverlapMemo memo;
                if (!bdd.conflicts_after_projection(high, low, var, memo)) {
                    high = bdd.project(high, var);
                    low = bdd.project(low, var);
                }
            }
            for (int candidate : {high, bdd.negate(low)})
                if (cost(candidate) < cost(result)) result = candidate;
        }
        return separators[key] = result;
    }

    struct Merge {
        Pair data;
        std::vector<int> roots;
        int select = 0;
        int saved = -1, select_cost = 0;
    };

    Merge next_merge()
    {
        std::map<Pair, std::vector<int>> pairs;
        for (int r = 0; r < GetSize(rows); ++r)
            for (auto a = rows[r].begin(); a != rows[r].end(); ++a)
                for (auto b = std::next(a); b != rows[r].end(); ++b)
                    pairs[{a->first, b->first}].push_back(r);
        Merge best;
        for (const auto &[data, users] : pairs) {
            auto [a, b] = data;
            // Try each seed. All added rows must admit one common routing function.
            for (int seed = 0; seed < GetSize(users); ++seed) {
                Merge proposal;
                proposal.data = data;
                int low = 0, high = 0;
                for (int offset = 0; offset < (separate ? 1 : GetSize(users)); ++offset) {
                    int r = users[(seed + offset) % users.size()];
                    int l = rows[r].at(a), h = rows[r].at(b);
                    if (bdd.overlaps(low, h) || bdd.overlaps(high, l)) continue;
                    low = bdd.either(low, l);
                    high = bdd.either(high, h);
                    proposal.roots.push_back(r);
                }
                proposal.saved = (GetSize(proposal.roots) - 1) * words[a].width;
                if (proposal.saved < best.saved) continue;
                proposal.select = selector(high, low);
                proposal.select_cost = cost(proposal.select);
                if (proposal.saved > best.saved || proposal.select_cost < best.select_cost)
                    best = std::move(proposal);
                if (low && high && best.saved >= (GetSize(users)-1)*words[a].width &&
                    GetSize(users) == 1) break;
            }
        }
        return best;
    }

    SigBit materialize_control(int id, Module *module)
    {
        auto it = known.find(id);
        if (it != known.end()) return it->second;
        if (id <= 1) return SigBit(id ? State::S1 : State::S0);
        auto n = bdd[id];
        auto sel = bdd.signal(n.var);
        if (n.low == 0 && n.high == 1) return sel;
        auto low = materialize_control(n.low, module);
        auto high = materialize_control(n.high, module);
        auto out = module->addWire(NEW_ID);
        module->addMux(NEW_ID, low, high, sel, out);
        return known[id] = SigBit(out);
    }

public:
    int before = 0, after = 0, merged = 0, shared = 0, max_roots = 0;
    Synthesis(Network &net, const Component &component, bool separate) :
        net(net), component(component), bdd(net.guards.bdd), separate(separate)
    {
        for (int id : component.members) {
            const auto &n = net.nodes[id];
            for (int i = 0; i < GetSize(n.select); ++i)
                known.emplace(n.masks[i+1], n.select[i]);
            // At bit granularity, k distinct sources need k-1 binary selections.
            for (int i = 0; i < GetSize(n.output); ++i) {
                pool<SigBit> choices;
                for (int k = 0; k < GetSize(n.arms); ++k)
                    if (n.masks[k]) choices.insert(n.arms[k][i]);
                before += GetSize(choices)-1;
            }
        }
    }

    bool build()
    {
        for (int root : component.roots) {
            if (!expand(root)) return false;
            rows.push_back(expanded.at(root));
        }
        for (;;) {
            Merge best = next_merge();
            if (best.saved < 0) break;
            auto [a, b] = best.data;
            int width = words[a].width;
            int id = GetSize(words);
            words.push_back({{}, a, b, best.select, width});
            for (int root : best.roots) {
                auto &row = rows[root];
                int guard = bdd.either(row.at(a), row.at(b));
                row.erase(a);
                row.erase(b);
                row.emplace(id, guard);
            }
            ++merged;
            shared += best.roots.size() > 1;
            max_roots = std::max(max_roots, GetSize(best.roots));
            // Costs for direct leaf operands can omit equal bit lanes.
            int bits = width;
            if (words[a].a < 0 && words[b].a < 0)
                for (int i = 0; i < width; ++i)
                    bits -= words[a].leaf[i] == words[b].leaf[i];
            after += bits;
            collect_control(best.select, used_control);
        }
        after += GetSize(used_control);
        return after < before;
    }

    void commit(Module *module)
    {
        std::vector<SigSpec> values;
        for (const auto &word : words) {
            if (word.a < 0) {
                values.push_back(word.leaf);
                continue;
            }
            auto y = module->addWire(NEW_ID, word.width);
            auto sel = materialize_control(word.select, module);
            module->addMux(NEW_ID, values[word.a], values[word.b], sel, y);
            values.emplace_back(y);
        }
        for (int id : component.members)
            module->remove(net.nodes[id].cell);
        for (int r = 0; r < GetSize(rows); ++r)
            module->connect(net.nodes[component.roots[r]].output, values[rows[r].begin()->first]);
    }
};

struct MuxRelationPass : Pass {
    MuxRelationPass() : Pass("mux_relation", "factor multi-output word selection relations") {}
    void help() override
    {
        log("\n    mux_relation [-separate] [selection]\n\n");
        log("Factor word-mux components jointly. Run after proc and before bit-level lowering.\n");
        log("    -separate    Give each new data MUX one destination root.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        bool separate = args.size() > 1 && args[1] == "-separate";
        extra_args(args, separate ? 2 : 1, design);
        for (auto module : design->selected_unboxed_whole_modules()) {
            if (!module->processes.empty())
                log_cmd_error("mux_relation requires proc before rewriting module %s.\n", log_id(module));
            Network net(design, module);
            int tried = 0, committed = 0, roots = 0, old_cells = 0;
            int before = 0, after = 0, shared = 0, max_roots = 0;
            for (int i = 0; i < GetSize(net.components); ++i) {
                auto &c = net.components[i];
                if (c.members.size() < 2 || c.roots.empty() || net.feedback(i)) continue;
                ++tried;
                Synthesis proposal(net, c, separate);
                if (!proposal.build()) continue;
                ++committed;
                roots += GetSize(c.roots);
                old_cells += GetSize(c.members);
                before += proposal.before;
                after += proposal.after;
                shared += proposal.shared;
                max_roots = std::max(max_roots, proposal.max_roots);
                proposal.commit(module);
            }
            log("MUX_RELATION module=%s components=%d commits=%d roots=%d old_muxes=%d "
                "before=%d after=%d shared_nodes=%d max_shared_roots=%d\n",
                log_id(module), tried, committed, roots, old_cells, before, after, shared, max_roots);
        }
    }
} MuxRelationPass;

PRIVATE_NAMESPACE_END

