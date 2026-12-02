#include "output_network.h"
#ifdef NATIVE_OUTPUT_NETWORK
#include "selector_terms.h"
#include "../native_share/candidates.h"
#endif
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

#ifdef NATIVE_OUTPUT_NETWORK

using Edit = native_share::Plan;
using Value = native_share::Word;
using Bit = native_share::PlanBit;
using Route = std::function<Value(const std::vector<Value> &)>;

Value bits(const SigSpec &signal) { return native_share::word(signal); }
Bit bits_at(SigBit bit) { return {bit}; }
Value controls(const std::vector<Bit> &bits) { return bits; }

struct Emission {
    dict<int, Bit> guards;

    Bit guard_bit(Edit &edit, Visibility &proof, int expr)
    {
        return native_share::emit_resource_guard(edit, proof, guards, expr);
    }

    static Value select(Edit &edit, const std::vector<Value> &arms, const Value &controls)
    {
        return native_share::select_words(edit, arms, controls);
    }

    Value bind(Edit &edit, std::vector<Arithmetic> operations, const std::vector<Cell *> &choices,
               Network &net, bool lift, int &depth, const Route &route)
    {
        pool<Cell *> active(choices.begin(), choices.end());
        return emit_binding(edit, operations, net, active, lift, depth, route);
    }

    static void replace(Edit &edit, Cell *root, const Value &output)
    {
        edit.removed.push_back(root);
        edit.original.append(root->getPort(ID::Y));
        edit.replacement.insert(edit.replacement.end(), output.begin(), output.end());
    }

    struct Dependencies {
        const Edit &edit;
        std::vector<char> status;

        explicit Dependencies(const Edit &edit) : edit(edit), status(edit.nodes.size()) {}

        bool validate(const Value &value, const std::function<bool(SigBit)> &external)
        {
            for (const auto &bit : value) {
                if (bit.node < 0) {
                    if (!external(bit.external)) return false;
                    continue;
                }
                auto &state = status[bit.node];
                if (state == 1) return false;
                if (state == 2) continue;
                state = 1;
                const auto &node = edit.nodes[bit.node];
                if (!validate(node.a, external) || !validate(node.b, external) ||
                    !validate(node.s, external))
                    return false;
                for (const auto &term : node.terms)
                    if (!validate(term.a, external) || !validate(term.b, external))
                        return false;
                state = 2;
            }
            return true;
        }
    };

private:
    static Value emit_binding(Edit &edit, const std::vector<Arithmetic> &operations, Network &net,
                              pool<Cell *> &active, bool lift, int &depth, const Route &route)
    {
        auto layouts = native_share::operand_bindings(operations, 1);
        return layouts.front().emit(edit, {}, [&](const std::vector<SigSpec> &operands) {
            auto segments = lift ? lift_segments(operands, net.ops, net.proof, &active)
                                 : std::vector<LiftSegment>{};
            if (segments.empty()) {
                std::vector<Value> data;
                for (const auto &operand : operands) data.push_back(bits(operand));
                return route(data);
            }
            std::vector<std::vector<Value>> routed;
            for (auto &segment : segments) {
                auto &data = routed.emplace_back();
                const int size = segment.end - segment.start;
                for (const auto &operand : operands)
                    data.push_back(bits(operand.extract(segment.start, size)));
                for (auto &[offset, members, terms, producers] : segment.groups) {
                    std::vector<Arithmetic> choices;
                    for (auto &term : terms)
                        choices.push_back(std::move(term.second));
                    // The shared slice is observed only on these original arms.
                    auto child_route = [&](const std::vector<Value> &words) {
                        std::vector<Value> parent(operands.size(), words.front());
                        for (int i = 0; i < GetSize(terms); ++i)
                            parent[terms[i].first] = words[i];
                        return route(parent);
                    };
                    int child_depth = 0;
                    active.insert(producers.begin(), producers.end());
                    auto shared = emit_binding(edit, choices, net, active, true, child_depth, child_route);
                    for (auto producer : producers) active.erase(producer);
                    for (const auto &[arm, arithmetic] : terms)
                        data[arm] = Value(shared.begin() + offset, shared.begin() + offset + size);
                    depth = std::max(depth, child_depth + 1);
                }
            }
            Value result;
            for (const auto &data : routed) {
                auto selected = route(data);
                result.insert(result.end(), selected.begin(), selected.end());
            }
            return result;
        });
    }
};

#else

using Edit = Rewrite;
using Value = SigSpec;
using Bit = SigBit;
using Route = OperandRoute;

Value bits(const SigSpec &signal) { return signal; }
Bit bits_at(SigBit bit) { return bit; }
Value controls(const std::vector<Bit> &bits) { return SigSpec(bits); }

struct Emission {
    dict<int, Bit> emitted_guards;

    Bit guard_bit(Edit &edit, Visibility &proof, int expr)
    {
        if (expr == ezSAT::CONST_TRUE) return State::S1;
        if (expr == ezSAT::CONST_FALSE) return State::S0;
        if (proof.controls.count(expr)) return proof.controls.at(expr);
        auto known = emitted_guards.find(expr);
        if (known != emitted_guards.end()) return known->second;
        ezSAT::OpId op;
        SigSpec args;
        for (int arg : proof.sat.ez->lookup_expression(expr, op)) args.append(guard_bit(edit, proof, arg));
        auto &patch = edit.patch;
        auto y = patch.addWire(patch_id(&patch), 1);
        if (op == ezSAT::OpNot)
            patch.addNot(patch_id(&patch), args, y);
        else if (op == ezSAT::OpAnd)
            patch.addReduceAnd(patch_id(&patch), args, y);
        else
            patch.addReduceOr(patch_id(&patch), args, y);
        return emitted_guards[expr] = SigBit(y);
    }

    static Value select(Edit &edit, const std::vector<Value> &arms, const Value &controls)
    {
        return select_words(&edit.patch, arms, controls);
    }

    static Value bind(Edit &edit, std::vector<Arithmetic> operations, const std::vector<Cell *> &choices,
                      Network &net, bool lift, int &depth, const Route &route)
    {
        Module labels;
        auto tags = labels.addWire(ID($arms), GetSize(choices)-1);
        auto binding = plan_arithmetic(operations, tags);
        return lift ? bind_with_lifting(&edit.patch, binding, tags, net.ops, net.proof, depth, route, choices)
                    : binding.emit(&edit.patch, tags, route);
    }

    static void replace(Edit &edit, Cell *root, const Value &output)
    {
        edit.removed.push_back(root);
        edit.original.append(root->getPort(ID::Y));
        edit.replacement.append(output);
    }

    struct Dependencies {
        dict<SigBit, Cell *> drivers;
        dict<Cell *, bool> valid;

        explicit Dependencies(Edit &edit)
        {
            for (auto cell : edit.patch.cells())
                for (auto bit : cell->getPort(ID::Y))
                    drivers[bit] = cell;
        }

        bool validate(const Value &value, const std::function<bool(SigBit)> &external)
        {
            for (auto bit : value) {
                auto it = drivers.find(bit);
                if (it == drivers.end()) {
                    if (!external(bit)) return false;
                    continue;
                }
                auto cell = it->second;
                auto [state, added] = valid.emplace(cell, false);
                if (!added) {
                    if (!state->second) return false;
                    continue;
                }
                for (const auto &[port, data] : cell->connections())
                    if (cell->input(port) && !validate(data, external)) return false;
                valid[cell] = true;
            }
            return true;
        }
    };
};

#endif

struct Builder {
    Network &net;
    bool lift = false;
    int lift_depth = 0;
    std::unique_ptr<Edit> edit = std::make_unique<Edit>("output_network");
    Emission emit;
    dict<Cell *, dict<Cell *, int>> assigned;
    std::vector<Value> bound_units;
    dict<Cell *, Value> results;

    Bit guard_bit(int expr) { return emit.guard_bit(*edit, net.proof, expr); }

    // A bypass or an unassigned branch imposes no constraint on this operand.
    Value project(Cell *cell, const dict<Cell *, Value> &inputs, dict<Cell *, Value> &memo)
    {
        if (inputs.count(cell)) return inputs.at(cell);
        if (!net.muxes.count(cell)) return {};
        if (memo.count(cell)) return memo.at(cell);
        const auto &node = net.muxes.at(cell);
        std::vector<Value> arms;
        for (auto child : node.word_sources)
            arms.push_back(child ? project(child, inputs, memo) : Value());
        auto defined = std::find_if(arms.begin(), arms.end(), [](const Value &v) { return !v.empty(); });
        if (defined == arms.end()) return memo[cell] = Value();
        for (auto &arm : arms)
            if (arm.empty()) arm = *defined;
        return memo[cell] = emit.select(*edit, arms, bits(node.select));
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

        auto route = [&](const std::vector<Value> &data) {
            if (std::all_of(data.begin()+1, data.end(), [&](const Value &word) { return word == data[0]; }))
                return data[0];
            Value selected;
            for (int i = 0; i < GetSize(roots); ++i) {
                auto root = roots[i];
                const auto &row = rows.at(root);
                Value value;
                if (net.muxes.at(root).one_source) {
                    dict<Cell *, Value> inputs, memo;
                    for (auto req : row) inputs[req.op] = data[index.at(req.op)];
                    value = project(root, inputs, memo);
                } else {
                    // A concatenated arm can simultaneously request different operations.
                    // The unit contains only the subset proved mutually exclusive.
                    std::vector<Value> words;
                    std::vector<Bit> guards;
                    for (auto req : row) {
                        if (!words.empty()) guards.push_back(guard_bit(req.guard));
                        words.push_back(data[index.at(req.op)]);
                    }
                    value = emit.select(*edit, words, controls(guards));
                }
                if (i == 0) selected = value;
                else if (value != selected)
                    selected = emit.select(*edit, {selected, value}, {guard_bit(active[i])});
            }
            return selected;
        };
        int id = GetSize(bound_units);
        bound_units.push_back(emit.bind(*edit, std::move(operations), choices, net, lift, lift_depth, route));
        for (auto req : unit) assigned[req.root][req.op] = id;
    }

    Value rebuild(Cell *cell, const dict<Cell *, int> &bound, dict<Cell *, Value> &memo)
    {
        if (memo.count(cell)) return memo.at(cell);
        const auto &node = net.muxes.at(cell);
        std::vector<Value> arms;
        bool changed = false;
        for (const auto &signal : node.arms) arms.push_back(bits(signal));
        for (int index = 0; index < GetSize(arms); ++index) {
            auto &arm = arms[index];
            for (int bit = 0; bit < GetSize(arm); ++bit) {
                auto it = net.drivers.find(node.arms[index][bit]);
                if (it == net.drivers.end()) continue;
                auto src = it->second;
                if (bound.count(src.cell))
                    arm[bit] = bound_units[bound.at(src.cell)][src.offset];
                else if (net.muxes.count(src.cell))
                    arm[bit] = rebuild(src.cell, bound, memo)[src.offset];
                changed |= arm[bit] != bits_at(node.arms[index][bit]);
            }
        }
        if (!changed) return memo[cell] = bits(node.output);
        return memo[cell] = emit.select(*edit, arms, bits(node.select));
    }

    bool acyclic() const
    {
        Emission::Dependencies dependencies(*edit);
        pool<Cell *> active, done;
        std::function<bool(Cell *)> visit;
        std::function<bool(SigBit)> external = [&](SigBit bit) {
            auto producers = net.walker.signal_drivers.find(net.walker.sigmap(bit));
            if (producers != net.walker.signal_drivers.end())
                for (auto driver : producers->second)
                    if (!visit(driver.cell)) return false;
            return true;
        };
        visit = [&](Cell *cell) {
            cell = net.component.at(cell);
            if (done.count(cell)) return true;
            if (!active.insert(cell).second) return false;
            auto result = results.find(cell);
            if (result != results.end()) {
                if (!dependencies.validate(result->second, external)) return false;
            } else {
                for (auto parent : net.predecessors.at(cell))
                    if (!visit(parent)) return false;
            }
            active.erase(cell);
            done.insert(cell);
            return true;
        };
        for (const auto &[root, value] : results)
            if (!visit(root)) return false;
        return true;
    }

    bool shares_between_outputs() const
    {
        dict<Cell *, Cell *> original_owner;
        dict<int, Cell *> unit_owner;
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

    std::unique_ptr<Edit> build(const std::vector<Cell *> &roots, const std::vector<Unit> &units,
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
            dict<Cell *, Value> memo;
            auto output = rebuild(root, assigned.at(root), memo);
            if (output == bits(net.muxes.at(root).output)) continue;
            results[root] = output;
            emit.replace(*edit, root, output);
        }
        // A single-root patch reads only that root's original transitive inputs.
        // Its singleton SCC has no self-edge. Shared units across roots require
        // checking their new dependencies on the unchanged condensation graph.
        if (results.empty() || (coupled && !shares_between_outputs())) return {};
        if (roots.size() > 1 && !acyclic()) return {};
        // Interior muxes and producers with fanout outside these roots stay live.
        // Full-DAG costing and opt_clean account for their actual remaining uses.
        return std::move(edit);
    }
};

template<class Offer>
void search_network(Module *module, const Operators &ops, Visibility &proof, bool coupled, const Offer &accept)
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
            if (expanded) accept(std::move(expanded), nullptr);
            return;
        }
        auto direct = Builder{net}.build(roots, units, requires_coupling);
        if (expanded)
            log("XLS output network lifting: roots=%d lift_depth=%d.\n", GetSize(roots), builder.lift_depth);
        if (direct) accept(std::move(direct), std::move(expanded));
        else if (expanded) accept(std::move(expanded), nullptr);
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

} // namespace

#ifdef NATIVE_OUTPUT_NETWORK

void output_network_candidates(Module *module, const Operators &ops, Visibility &proof,
                               const OutputPlanOffer &offer, bool coupled)
{
    search_network(module, ops, proof, coupled, [&](std::unique_ptr<Edit> plan, std::unique_ptr<Edit> sibling) {
        offer(std::move(plan));
        if (sibling) offer(std::move(sibling));
    });
}

#else

void output_network_candidates(Module *module, const Operators &ops, Visibility &proof,
                               RewriteSearch &search, bool coupled)
{
    search_network(module, ops, proof, coupled, [&](std::unique_ptr<Edit> edit, std::unique_ptr<Edit> sibling) {
        search.offer(std::move(edit), std::move(sibling));
    });
}

#endif

} // namespace xls_share
