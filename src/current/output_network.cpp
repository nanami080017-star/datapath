#include "resource_sharing.h"
#include "../../tools/yosys/kernel/topo_scc.h"

USING_YOSYS_NAMESPACE
namespace xls_share {
namespace {

struct Source {
    Cell *cell = nullptr;
    int offset = 0;
};

struct Selector {
    SigSpec output, select;
    std::vector<SigSpec> arms;
    std::vector<int> guards;
    std::vector<Cell *> word_sources;
    bool one_source = true;
};

struct Request {
    Cell *root, *op;
    int guard;
};
using Unit = std::vector<Request>;

struct Network {
    const Operators &ops;
    Visibility &proof;
    const ModWalker &walker;
    dict<Cell *, Selector> muxes;
    dict<SigBit, Source> drivers;
    std::vector<Cell *> order, roots;
    dict<Cell *, Cell *> component;
    dict<Cell *, pool<Cell *>> predecessors;
    dict<std::pair<int, int>, bool> exclusions;

    Network(Module *module, const Operators &ops, Visibility &proof)
        : ops(ops), proof(proof), walker(proof.walker)
    {
        for (auto &entry : ops) {
            auto cell = entry.first;
            auto bits = walker.sigmap(cell->getPort(ID::Y));
            // A directly observable result is still available as a bypass word.
            if (std::any_of(bits.begin(), bits.end(), [&](SigBit bit) {
                    return walker.signal_outputs.count(bit);
                }))
                continue;
            for (int i = 0; i < GetSize(bits); ++i)
                if (bits[i].wire && walker.signal_drivers.at(bits[i]).size() == 1)
                    drivers[bits[i]] = {cell, i};
        }
        for (auto cell : module->selected_cells()) {
            if (!cell->type.in(ID($mux), ID($pmux), ID($_MUX_)) || cell->get_bool_attribute(ID::keep))
                continue;
            auto output = walker.sigmap(cell->getPort(ID::Y));
            auto select = walker.sigmap(cell->getPort(ID::S));
            if (!std::all_of(output.begin(), output.end(), [&](SigBit bit) {
                    return bit.wire && walker.signal_drivers.at(bit).size() == 1;
                }) || !proof.parallel_select(select))
                continue;
            Selector node;
            node.output = output;
            node.select = select;
            node.arms.push_back(walker.sigmap(cell->getPort(ID::A)));
            auto branches = walker.sigmap(cell->getPort(ID::B));
            std::vector<int> arms;
            for (int i = 0; i < GetSize(select); ++i) {
                node.arms.push_back(branches.extract(i * GetSize(output), GetSize(output)));
                arms.push_back(*proof.defined_bit(select[i]));
            }
            node.guards.push_back(proof.sat.ez->NOT(proof.sat.ez->expression(ezSAT::OpOr, arms)));
            node.guards.insert(node.guards.end(), arms.begin(), arms.end());
            for (int i = 0; i < GetSize(output); ++i)
                drivers[output[i]] = {cell, i};
            muxes.emplace(cell, std::move(node));
        }
        // A bit-acyclic RTLIL word may read another bit of its own output.
        // Contract word-level SCCs over data, controls and arithmetic operands.
        SigCellGraph graph;
        for (auto cell : module->cells()) {
            graph.node(cell);
            pool<Cell *> parents;
            auto inputs = walker.cell_inputs.find(cell);
            if (inputs != walker.cell_inputs.end())
                for (auto bit : inputs->second) {
                    auto sources = walker.signal_drivers.find(bit);
                    if (sources != walker.signal_drivers.end())
                        for (auto source : sources->second) parents.insert(source.cell);
                }
            for (auto parent : parents) graph.add_edge(cell, parent);
        }
        TopoSortedSccs(graph, [&](int *begin, int *end) {
            auto rep = graph.cell(*begin);
            for (int *it = begin; it != end; ++it) component[graph.cell(*it)] = rep;
            auto &parents = predecessors[rep];
            bool cyclic = end - begin > 1;
            for (int *it = begin; it != end; ++it) {
                auto edges = graph.enumerate_successors(*it);
                while (!edges.finished()) {
                    auto parent = component.at(graph.cell(edges.next()));
                    if (parent == rep) cyclic = true;
                    else parents.insert(parent);
                }
            }
            if (cyclic) {
                for (int *it = begin; it != end; ++it) {
                    auto cell = graph.cell(*it);
                    auto found = muxes.find(cell);
                    if (found == muxes.end()) continue;
                    for (auto bit : found->second.output) drivers.erase(bit);
                    muxes.erase(cell);
                }
            } else if (muxes.count(rep)) {
                order.push_back(rep);
            }
        }).process_all();
        for (auto cell : order) {
            auto &node = muxes.at(cell);
            for (const auto &arm : node.arms) {
                Cell *word = nullptr;
                for (auto bit : arm) {
                    auto dep = drivers.find(bit);
                    if (dep == drivers.end()) continue;
                    auto child = dep->second.cell;
                    if (word && word != child) node.one_source = false;
                    word = child;
                    if (muxes.count(child)) node.one_source &= muxes.at(child).one_source;
                }
                node.word_sources.push_back(word);
            }
            for (auto bit : node.output) {
                bool boundary = walker.signal_outputs.count(bit);
                auto uses = walker.signal_consumers.find(bit);
                if (uses != walker.signal_consumers.end())
                    for (auto use : uses->second)
                        if (!muxes.count(use.cell) || !use.port.in(ID::A, ID::B))
                            boundary = true;
                if (boundary) {
                    roots.push_back(cell);
                    break;
                }
            }
        }
        std::sort(roots.begin(), roots.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
    }

    std::vector<Request> requests(Cell *root)
    {
        dict<SigBit, pool<int>> incoming;
        dict<Cell *, pool<int>> demands;
        for (auto bit : muxes.at(root).output) incoming[bit].insert(ezSAT::CONST_TRUE);
        // Every selector receives all demands from its parents before propagation.
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const auto &node = muxes.at(*it);
            for (int bit = 0; bit < GetSize(node.output); ++bit) {
                auto use = incoming.find(node.output[bit]);
                if (use == incoming.end()) continue;
                int live = proof.sat.ez->expression(ezSAT::OpOr, std::vector<int>(use->second.begin(), use->second.end()));
                for (int arm = 0; arm < GetSize(node.arms); ++arm) {
                    auto input = node.arms[arm][bit];
                    auto src = drivers.find(input);
                    if (src == drivers.end()) continue;
                    int guard = proof.sat.ez->AND(live, node.guards[arm]);
                    if (guard == ezSAT::CONST_FALSE) continue;
                    if (muxes.count(src->second.cell))
                        incoming[input].insert(guard);
                    else
                        demands[src->second.cell].insert(guard);
                }
            }
        }
        std::vector<Request> result;
        for (const auto &[op, guards] : demands)
            result.push_back({root, op, proof.sat.ez->expression(ezSAT::OpOr, std::vector<int>(guards.begin(), guards.end()))});
        std::sort(result.begin(), result.end(), [&](const Request &a, const Request &b) {
            int aw = ops.at(a.op).width, bw = ops.at(b.op).width;
            return aw != bw ? aw > bw : a.op->name < b.op->name;
        });
        return result;
    }

    bool compatible(const Unit &left, const Unit &right)
    {
        for (auto a : left)
            for (auto b : right) {
                if (a.op == b.op) continue; // Concurrent requests can broadcast the same word.
                auto pair = std::minmax(a.guard, b.guard);
                auto known = exclusions.find(pair);
                if (known == exclusions.end())
                    known = exclusions.emplace(pair, proof.disjoint(a.guard, b.guard)).first;
                if (!known->second) return false;
            }
        return true;
    }
};

struct Builder {
    Network &net;
    bool lift = false;
    int lift_depth = 0;
    std::unique_ptr<Rewrite> rewrite = std::make_unique<Rewrite>("output_network");
    dict<int, SigBit> emitted_guards;
    dict<Cell *, dict<Cell *, SigSpec>> assigned;
    dict<Cell *, SigSpec> results;

    SigBit guard_bit(int expr)
    {
        if (expr == ezSAT::CONST_TRUE) return State::S1;
        if (expr == ezSAT::CONST_FALSE) return State::S0;
        auto &proof = net.proof;
        if (proof.controls.count(expr)) return proof.controls.at(expr);
        auto known = emitted_guards.find(expr);
        if (known != emitted_guards.end()) return known->second;
        ezSAT::OpId op;
        SigSpec args;
        for (int arg : proof.sat.ez->lookup_expression(expr, op)) args.append(guard_bit(arg));
        auto &patch = rewrite->patch;
        auto y = patch.addWire(patch_id(&patch), 1);
        if (op == ezSAT::OpNot)
            patch.addNot(patch_id(&patch), args, y);
        else if (op == ezSAT::OpAnd)
            patch.addReduceAnd(patch_id(&patch), args, y);
        else
            patch.addReduceOr(patch_id(&patch), args, y);
        return emitted_guards[expr] = SigBit(y);
    }

    // A bypass or an unassigned branch imposes no constraint on this operand.
    SigSpec project(Cell *cell, const dict<Cell *, SigSpec> &inputs, dict<Cell *, SigSpec> &memo)
    {
        if (inputs.count(cell)) return inputs.at(cell);
        if (!net.muxes.count(cell)) return {};
        if (memo.count(cell)) return memo.at(cell);
        const auto &node = net.muxes.at(cell);
        std::vector<SigSpec> arms;
        for (auto child : node.word_sources)
            arms.push_back(child ? project(child, inputs, memo) : SigSpec());
        auto defined = std::find_if(arms.begin(), arms.end(), [](const SigSpec &v) { return !v.empty(); });
        if (defined == arms.end()) return memo[cell] = SigSpec();
        for (auto &arm : arms)
            if (arm.empty()) arm = *defined;
        return memo[cell] = select_words(&rewrite->patch, arms, node.select);
    }

    void bind(const Unit &unit)
    {
        std::vector<Cell *> choices, roots;
        dict<Cell *, int> index;
        dict<Cell *, Unit> rows;
        for (auto req : unit) {
            if (index.emplace(req.op, GetSize(choices)).second) choices.push_back(req.op);
            if (!rows.count(req.root)) roots.push_back(req.root);
            rows[req.root].push_back(req);
        }
        if (choices.size() < 2) return;
        std::vector<Arithmetic> operations;
        for (auto op : choices) operations.push_back(net.ops.at(op));
        std::vector<int> active;
        for (auto root : roots) {
            std::vector<int> guards;
            for (auto req : rows.at(root)) guards.push_back(req.guard);
            active.push_back(net.proof.sat.ez->expression(ezSAT::OpOr, guards));
        }

        auto route = [&](const std::vector<SigSpec> &data) {
            if (std::all_of(data.begin()+1, data.end(), [&](const SigSpec &word) { return word == data[0]; }))
                return data[0];
            SigSpec selected;
            for (int i = 0; i < GetSize(roots); ++i) {
                auto root = roots[i];
                const auto &row = rows.at(root);
                SigSpec value;
                if (net.muxes.at(root).one_source) {
                    dict<Cell *, SigSpec> inputs, memo;
                    for (auto req : row) inputs[req.op] = data[index.at(req.op)];
                    value = project(root, inputs, memo);
                } else {
                    // A concatenated arm can simultaneously request different operations.
                    // The unit contains only the subset proved mutually exclusive.
                    std::vector<SigSpec> words;
                    SigSpec guards;
                    for (auto req : row) {
                        if (!words.empty()) guards.append(guard_bit(req.guard));
                        words.push_back(data[index.at(req.op)]);
                    }
                    value = select_words(&rewrite->patch, words, guards);
                }
                if (i == 0) selected = value;
                else if (value != selected)
                    selected = select_words(&rewrite->patch, {selected, value}, guard_bit(active[i]));
            }
            return selected;
        };
        // Labels only identify arms for the operand-assignment cost.
        // The emitted operand network follows the original selector DAG above.
        Module labels;
        auto tags = labels.addWire(ID($arms), GetSize(choices)-1);
        auto binding = plan_arithmetic(operations, tags);
        auto result = lift ? bind_with_lifting(&rewrite->patch, binding, tags, net.ops, net.proof,
                                               lift_depth, route, choices)
                           : binding.emit(&rewrite->patch, tags, route);
        for (auto req : unit) assigned[req.root][req.op] = result;
    }

    SigSpec rebuild(Cell *cell, const dict<Cell *, SigSpec> &bound, dict<Cell *, SigSpec> &memo)
    {
        if (memo.count(cell)) return memo.at(cell);
        const auto &node = net.muxes.at(cell);
        auto arms = node.arms;
        for (auto &arm : arms)
            for (int bit = 0; bit < GetSize(arm); ++bit) {
                auto it = net.drivers.find(arm[bit]);
                if (it == net.drivers.end()) continue;
                auto src = it->second;
                if (bound.count(src.cell))
                    arm[bit] = bound.at(src.cell)[src.offset];
                else if (net.muxes.count(src.cell))
                    arm[bit] = rebuild(src.cell, bound, memo)[src.offset];
            }
        if (arms == node.arms) return memo[cell] = node.output;
        return memo[cell] = select_words(&rewrite->patch, arms, node.select);
    }

    bool acyclic() const
    {
        const auto &walker = net.walker;
        dict<SigBit, Cell *> added;
        for (auto cell : rewrite->patch.cells())
            for (auto bit : cell->getPort(ID::Y)) added[bit] = cell;
        pool<Cell *> active, done;
        std::function<bool(Cell *)> visit = [&](Cell *cell) {
            if (cell->module != &rewrite->patch) cell = net.component.at(cell);
            if (done.count(cell)) return true;
            if (!active.insert(cell).second) return false;
            auto inputs_ok = [&](const auto &inputs) {
                for (SigBit bit : inputs) {
                    if (added.count(bit)) {
                        if (!visit(added.at(bit))) return false;
                    } else {
                        auto producers = walker.signal_drivers.find(walker.sigmap(bit));
                        if (producers != walker.signal_drivers.end())
                            for (auto driver : producers->second)
                                if (!visit(driver.cell)) return false;
                    }
                }
                return true;
            };
            if (results.count(cell)) {
                if (!inputs_ok(results.at(cell))) return false;
            } else if (cell->module == &rewrite->patch) {
                for (const auto &[port, data] : cell->connections())
                    if (cell->input(port) && !inputs_ok(data)) return false;
            } else {
                for (auto parent : net.predecessors.at(cell))
                    if (!visit(parent)) return false;
            }
            active.erase(cell);
            done.insert(cell);
            return true;
        };
        for (const auto &entry : results)
            if (!visit(entry.first)) return false;
        return true;
    }

    bool shares_between_outputs() const
    {
        dict<Cell *, Cell *> original_owner;
        dict<SigSpec, Cell *> unit_owner;
        for (const auto &item : results) {
            auto root = item.first;
            for (const auto &[source, unit] : assigned.at(root)) {
                if (original_owner.emplace(source, root).first->second != root ||
                    unit_owner.emplace(unit, root).first->second != root)
                    return true;
            }
        }
        return false;
    }

    std::unique_ptr<Rewrite> build(const std::vector<Cell *> &roots, const std::vector<Unit> &units,
                                   bool coupled)
    {
        pool<Cell *> selected(roots.begin(), roots.end());
        for (const auto &unit : units) {
            Unit subset;
            for (auto req : unit)
                if (selected.count(req.root)) subset.push_back(req);
            if (!subset.empty()) bind(subset);
        }
        for (auto root : roots) {
            if (!assigned.count(root)) continue;
            dict<Cell *, SigSpec> memo;
            auto output = rebuild(root, assigned.at(root), memo);
            if (output == net.muxes.at(root).output) continue;
            results[root] = output;
            rewrite->removed.push_back(root);
            rewrite->original.append(root->getPort(ID::Y));
            rewrite->replacement.append(output);
        }
        // A single-root patch reads only that root's original transitive inputs.
        // Its singleton SCC has no self-edge. Shared units across roots require
        // checking their new dependencies on the unchanged condensation graph.
        if (results.empty() || (coupled && !shares_between_outputs())) return {};
        if (roots.size() > 1 && !acyclic()) return {};
        // Interior muxes and producers with fanout outside these roots stay live.
        // Full-DAG costing and opt_clean account for their actual remaining uses.
        return std::move(rewrite);
    }
};

} // namespace

void output_network_candidates(Module *module, const Operators &ops, Visibility &proof, RewriteSearch &search, bool coupled)
{
    if (ops.size() < 2) return;
    Network net(module, ops, proof);
    if (coupled && net.roots.size() < 2) return;
    std::vector<Unit> units;
    dict<Cell *, pool<Cell *>> neighbors;
    dict<Cell *, Cell *> first_user;
    auto connect = [&](Cell *a, Cell *b) {
        neighbors[a].insert(b);
        neighbors[b].insert(a);
    };
    for (auto root : net.roots) {
        std::vector<Unit> local;
        for (auto req : net.requests(root)) {
            auto owner = first_user.emplace(req.op, root);
            connect(root, owner.first->second);
            auto slot = std::find_if(local.begin(), local.end(), [&](const Unit &u) {
                return net.muxes.at(root).one_source || net.compatible(u, {req});
            });
            if (slot == local.end()) local.push_back({req});
            else slot->push_back(req);
        }
        for (auto &row : local) {
            auto slot = std::find_if(units.begin(), units.end(), [&](const Unit &u) {
                return net.compatible(u, row);
            });
            if (slot == units.end()) units.push_back(std::move(row));
            else {
                connect(root, slot->front().root);
                slot->insert(slot->end(), row.begin(), row.end());
            }
        }
    }
    auto offer = [&](const std::vector<Cell *> &roots, bool requires_coupling) {
        Builder builder{net, true};
        auto expanded = builder.build(roots, units, requires_coupling);
        if (!builder.lift_depth) {
            if (expanded) search.offer(std::move(expanded));
            return;
        }
        auto direct = Builder{net}.build(roots, units, requires_coupling);
        if (expanded)
            log("XLS output network lifting: roots=%d lift_depth=%d.\n", GetSize(roots), builder.lift_depth);
        if (direct) search.offer(std::move(direct), std::move(expanded));
        else if (expanded) search.offer(std::move(expanded));
    };
    pool<Cell *> visited;
    for (auto root : net.roots) {
        if (!neighbors.count(root) || !visited.insert(root).second) continue;
        std::vector<Cell *> component{root};
        for (int i = 0; i < GetSize(component); ++i)
            for (auto other : neighbors.at(component[i]))
                if (visited.insert(other).second) component.push_back(other);
        if (coupled && component.size() < 2) continue;
        if (!coupled && component.size() > 1)
            for (auto member : component)
                offer({member}, false);
        offer(component, coupled);
    }
}
} // namespace xls_share
