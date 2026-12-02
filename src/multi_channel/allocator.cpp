#include "network.h"
#include <array>
#include <map>
#include <memory>
#include <set>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN
using multichannel::Component;
using multichannel::Network;
using Word = std::vector<int>;
using Pair = std::pair<int, int>;
using Cost = int64_t;

struct Source {
    SigSpec y, a, b;
    Cell *cell;
    bool sign, eligible, retained;
    int kind; // 0 add, 1 subtract, 2 multiply
    Cost cost;
};
struct Use {
    int root, src, guard;
};
struct Lane {
    std::map<int, int> demand;
    std::vector<Use> uses;
};

int cls(SigBit b)
{
    return b == State::S0 ? 0 : b == State::S1 ? 1 : -1;
}

Cost arithmetic(int kind, int width, bool sign, const Word &a, const Word &b)
{
    if (kind == 2) {
        Cost partial = 0, variable = 0;
        for (int i = 0; i < GetSize(a) && i < width; ++i)
            for (int j = 0; j < GetSize(b) && i + j < width; ++j)
                if (a[i] != 0 && b[j] != 0) {
                    ++partial;
                    variable += a[i] < 0 && b[j] < 0;
                }
        return variable + 2 * std::max<Cost>(0, partial - width);
    }
    Cost total = 0;
    int carry = kind == 1;
    for (int i = 0; i < width; ++i) {
        int x = i < GetSize(a) ? a[i] : sign ? a.back() : 0;
        int y = i < GetSize(b) ? b[i] : sign ? b.back() : 0;
        if (kind == 1 && y >= 0)
            y ^= 1;
        int vars = (x < 0) + (y < 0) + (carry < 0);
        int ones = (x == 1) + (y == 1) + (carry == 1);
        total += std::max(0, vars - 1) + ((i + 1 < width && vars >= 2) ? vars - 1 : 0);
        carry = ones >= 2 ? 1 : ones + vars < 2 ? 0 : -1;
    }
    return total;
}

Word classes(const SigSpec &x)
{
    Word result;
    for (SigBit b : x)
        result.push_back(cls(b));
    return result;
}

struct Predicates {
    matrix::Bdd &bdd;
    const std::map<int, SigBit> &known;
    std::map<Pair, int> cached;
    std::map<int, int> complexity;

    void mark(int g, std::set<int> &live) const
    {
        if (g <= 1 || known.count(g))
            return;
        auto n = bdd[g];
        if ((n.low == 0 && n.high == 1) || !live.insert(g).second)
            return;
        mark(n.low, live);
        mark(n.high, live);
    }
    int size(int g)
    {
        auto it = complexity.find(g);
        if (it != complexity.end())
            return it->second;
        std::set<int> live;
        mark(g, live);
        return complexity[g] = GetSize(live);
    }

    // Select H on H, zero on L. On the complement of H|L either value is legal.
    int select(int h, int l)
    {
        auto key = Pair(h, l);
        auto it = cached.find(key);
        if (it != cached.end())
            return it->second;
        int result = h;
        auto try_value = [&](int g) {
            if (size(g) < size(result))
                result = g;
        };
        try_value(bdd.negate(l));
        while (size(result) && h > 1 && l > 1) {
            int v = std::min(bdd[h].var, bdd[l].var);
            auto h0 = bdd.branch(h, v, false), h1 = bdd.branch(h, v, true);
            auto l0 = bdd.branch(l, v, false), l1 = bdd.branch(l, v, true);
            if (bdd.overlaps(h0, l1) || bdd.overlaps(h1, l0))
                break;
            h = bdd.either(h0, h1);
            l = bdd.either(l0, l1);
            try_value(h);
            try_value(bdd.negate(l));
        }
        return cached[key] = result;
    }
};

struct Counts {
    int operand = 0, result = 0, multicast = 0, bypass = 0, split = 0, replaced = 0, expanded = 0,
        operand_multicast = 0;
    int dynamic_sources = 0, root_mux = 0, operand_mux = 0, result_mux = 0, control = 0;
    int existing_mux_ports = 0, dual_input_lanes = 0, opaque_channel_requests = 0;
    int add_lanes = 0, sub_lanes = 0, mul_lanes = 0;
};

struct Circuit {
    struct Bit {
        int lo, hi, guard, depth;
        SigBit input;
    };
    struct Op {
        int source;
        Word a, b, y;
    };
    Predicates &pred;
    const std::vector<Source> &src;
    dict<SigBit, int> inputs;
    dict<std::tuple<int, int, int>, int> decisions;
    std::vector<Bit> bits;
    std::vector<Op> ops;
    std::vector<Word> roots;
    Counts n;
    Cost score = 0;

    Circuit(Predicates &pred, const std::vector<Source> &src) : pred(pred), src(src) {}
    int bit(SigBit b)
    {
        auto [it, fresh] = inputs.emplace(b, GetSize(bits));
        if (fresh)
            bits.push_back({-1, -1, 0, 0, b});
        return it->second;
    }
    Word word(const SigSpec &s)
    {
        Word w;
        for (SigBit x : s)
            w.push_back(bit(x));
        return w;
    }
    Word fresh(int width)
    {
        Word w;
        for (int i = 0; i < width; ++i) {
            w.push_back(GetSize(bits));
            bits.push_back({-2, -2, 0, 0, State::Sx});
        }
        return w;
    }
    int mux(int g, int a, int b)
    {
        if (a == b || !g)
            return a;
        if (g == 1)
            return b;
        auto [it, fresh] = decisions.emplace(std::make_tuple(g, a, b), GetSize(bits));
        if (fresh)
            bits.push_back({a, b, g, 1 + std::max(bits[a].depth, bits[b].depth), State::Sx});
        return it->second;
    }
    using Signals = std::map<Word, int>;
    void append(Signals &m, const Word &w, int g)
    {
        if (g)
            m[w] = pred.bdd.either(m[w], g);
    }
    Word route(const Signals &m)
    {
        log_assert(!m.empty());
        if (m.size() == 1)
            return m.begin()->first;
        int use = 0;
        auto base = m.begin();
        for (auto i = m.begin(); i != m.end(); ++i) {
            use = pred.bdd.either(use, i->second);
            if (pred.size(i->second) > pred.size(base->second))
                base = i;
        }
        Word out = base->first;
        for (auto i = m.begin(); i != m.end(); ++i) {
            if (i == base)
                continue;
            int g = pred.select(i->second, pred.bdd.both(use, pred.bdd.negate(i->second)));
            for (int j = 0; j < GetSize(out); ++j)
                out[j] = mux(g, out[j], i->first[j]);
        }
        return out;
    }
    Word tags(const Word &w) const
    {
        Word out;
        for (int i : w)
            out.push_back(bits[i].lo == -1 ? cls(bits[i].input) : -1);
        return out;
    }
    SigBit emit_guard(int g, Module *module, std::map<int, SigBit> &emitted)
    {
        if (g <= 1)
            return SigBit(g ? State::S1 : State::S0);
        auto it = emitted.find(g);
        if (it != emitted.end())
            return it->second;
        auto node = pred.bdd[g];
        auto select = pred.bdd.signal(node.var);
        if (node.low == 0 && node.high == 1)
            return select;
        auto low = emit_guard(node.low, module, emitted), high = emit_guard(node.high, module, emitted);
        auto y = module->addWire(NEW_ID);
        module->addMux(NEW_ID, low, high, select, y);
        return emitted[g] = SigBit(y);
    }
    void finish()
    {
        std::set<int> ctrl;
        for (auto &b : bits)
            if (b.lo >= 0)
                pred.mark(b.guard, ctrl);
        n.control = GetSize(ctrl);
        score += GetSize(decisions) + n.control;
    }
    void emit(Module *module, const Component &component)
    {
        std::vector<SigBit> physical(bits.size());
        auto pack = [&](const Word &w) {
            SigSpec s;
            for (int i : w)
                s.append(physical[i]);
            return s;
        };
        for (auto &op : ops) {
            auto y = module->addWire(NEW_ID, GetSize(op.y));
            for (int i = 0; i < GetSize(op.y); ++i)
                physical[op.y[i]] = SigBit(y, i);
        }
        std::map<Pair, std::vector<int>> groups;
        for (int i = 0; i < GetSize(bits); ++i) {
            auto &b = bits[i];
            if (b.lo == -1)
                physical[i] = b.input;
            else if (b.lo >= 0)
                groups[{b.depth, b.guard}].push_back(i);
        }
        auto guards = pred.known;
        for (auto &[key, ids] : groups) {
            SigSpec a, b;
            for (int i : ids) {
                a.append(physical[bits[i].lo]);
                b.append(physical[bits[i].hi]);
            }
            auto y = module->addWire(NEW_ID, GetSize(ids));
            auto g = emit_guard(key.second, module, guards);
            module->addMux(NEW_ID, a, b, g, y);
            for (int j = 0; j < GetSize(ids); ++j)
                physical[ids[j]] = SigBit(y, j);
        }
        for (const auto &op : ops) {
            auto &s = src[op.source];
            auto a = pack(op.a), b = pack(op.b), y = pack(op.y);
            if (s.kind == 0)
                module->addAdd(NEW_ID, a, b, y, s.sign);
            else if (s.kind == 1)
                module->addSub(NEW_ID, a, b, y, s.sign);
            else
                module->addMul(NEW_ID, a, b, y, s.sign);
        }
        for (auto cell : component.muxes)
            module->remove(cell);
        for (int r = 0; r < GetSize(roots); ++r)
            module->connect(component.roots[r].output, pack(roots[r]));
    }
};

struct Scheduler {
    Network &net;
    const Component &cut;
    Predicates pred;
    std::vector<Source> sources;
    std::vector<Use> demand;
    std::vector<std::array<std::vector<multichannel::Request>, 2>> options;
    std::unique_ptr<Circuit> best;
    Cost original;
    int trials = 0, feasible = 0, best_pivot = 0, kept_requests = 0;
    std::vector<char> best_enabled;
    bool best_order = true;

    Scheduler(Network &net, const Component &c)
        : net(net), cut(c), pred{net.guards.bdd, c.control_wires, {}, {}}, original(c.original_mux_bits)
    {
        dict<SigSpec, int> ids;
        for (int r = 0; r < GetSize(c.roots); ++r) {
            for (auto &q : c.roots[r].requests) {
                auto [it, fresh] = ids.emplace(q.value, GetSize(sources));
                if (fresh) {
                    auto producer = net.arithmetic.find(q.value);
                    bool eligible = producer != net.arithmetic.end();
                    Cell *cell = net.result_producers.at(q.value, nullptr);
                    Source s{q.value, {}, {}, cell, false, eligible, false, -1, 0};
                    std::array<std::vector<multichannel::Request>, 2> ports;
                    if (eligible) {
                        const auto &function = producer->second;
                        s.kind = function.kind;
                        s.sign = function.sign;
                        s.retained = c.retained_arithmetic.count(function.cell);
                        s.a = function.a;
                        s.b = function.b;
                        s.cost = arithmetic(s.kind, GetSize(s.y), s.sign, classes(s.a), classes(s.b));
                        ports = {net.source_choices(s.a), net.source_choices(s.b)};
                        original += s.cost;
                    }
                    sources.push_back(std::move(s));
                    options.push_back(std::move(ports));
                }
                demand.push_back({r, it->second, q.guard});
            }
        }
    }

    bool compatible(int x, int y, bool operand) const
    {
        auto &a = sources[x], &b = sources[y];
        return GetSize(a.y) == GetSize(b.y) && (!operand || (a.kind == b.kind && a.sign == b.sign));
    }

    int choose_pivot()
    {
        // Prefer a mode that leaves some requests live in both regions and
        // distinguishes the simultaneous work in the two mode-specific schedules.
        int best = 0;
        int64_t best_rank = 0;
        for (auto [p, wire] : cut.control_wires) {
            if (p <= 1)
                continue;
            int only0 = 0, only1 = 0, both = 0;
            int low = pred.bdd.negate(p);
            for (auto &q : demand) {
                bool h = pred.bdd.overlaps(q.guard, p), l = pred.bdd.overlaps(q.guard, low);
                if (h && l)
                    ++both;
                else if (h)
                    ++only1;
                else if (l)
                    ++only0;
            }
            int64_t rank = int64_t(both) * std::min(only0, only1);
            if (rank > best_rank) {
                best = p;
                best_rank = rank;
            }
        }
        return best;
    }

    // Equal payloads can multicast even when two roots are active. Different
    // payloads never occupy the same channel under intersecting demand guards.
    std::vector<Lane> pack(const std::vector<Use> &uses, int pivot, bool operand, bool by_root)
    {
        std::vector<Lane> lanes;
        std::vector<int> order(uses.size());
        for (int i = 0; i < GetSize(uses); ++i)
            order[i] = i;
        if (!by_root)
            std::stable_sort(order.begin(), order.end(),
                             [&](int a, int b) { return uses[a].src < uses[b].src; });
        for (int region = 0; region < (pivot ? 2 : 1); ++region) {
            int mask = !pivot ? 1 : region ? pivot : pred.bdd.negate(pivot);
            if (region)
                std::reverse(order.begin(), order.end());
            for (int pos : order) {
                auto q = uses[pos];
                q.guard = pred.bdd.both(q.guard, mask);
                if (!q.guard)
                    continue;
                int best = -1, rank = -1;
                for (int i = 0; i < GetSize(lanes); ++i) {
                    auto &l = lanes[i];
                    if (!compatible(q.src, l.demand.begin()->first, operand))
                        continue;
                    bool conflict = false;
                    for (auto [s, g] : l.demand)
                        if (s != q.src && pred.bdd.overlaps(g, q.guard)) {
                            conflict = true;
                            break;
                        }
                    if (conflict)
                        continue;
                    // Prefer preserving a lane's value and reusing either input.
                    int score = 0;
                    if (l.demand.count(q.src))
                        score = 4;
                    else if (operand) {
                        auto &s = sources[q.src];
                        for (auto [other, g] : l.demand) {
                            auto &o = sources[other];
                            int match = (s.a == o.a) + (s.b == o.b);
                            if (s.kind != 1)
                                match = std::max(match, int(s.a == o.b) + int(s.b == o.a));
                            score = std::max(score, match);
                        }
                    }
                    if (score > rank) {
                        best = i;
                        rank = score;
                    }
                }
                if (best < 0) {
                    best = GetSize(lanes);
                    lanes.emplace_back();
                }
                auto &lane = lanes[best];
                lane.demand[q.src] = pred.bdd.either(lane.demand[q.src], q.guard);
                lane.uses.push_back(q);
            }
        }
        return lanes;
    }

    void quote(const std::vector<char> &enabled, int pivot, bool by_root, bool result_channels)
    {
        auto graph = std::make_unique<Circuit>(pred, sources);
        using Signals = Circuit::Signals;
        std::vector<Signals> outputs(cut.roots.size());
        std::vector<Use> dynamic, existing;
        std::vector<bool> retained(sources.size(), false);
        std::set<Pair> old_results, bypass, opaque_results;
        std::map<Pair, std::set<int>> supply;
        std::map<int, std::set<int>> source_lanes;
        int number = 0;
        auto deliver = [&](const Use &q, const Word &word, int route) {
            graph->append(outputs[q.root], word, q.guard);
            supply[{q.root, q.src}].insert(route);
            source_lanes[q.src].insert(route);
        };
        for (auto &q : demand)
            (enabled[q.src] ? dynamic : existing).push_back(q);
        for (auto &lane : pack(dynamic, pivot, true, by_root)) {
            // An unshared arithmetic lane is exactly its original result.
            if (lane.demand.size() < 2) {
                existing.insert(existing.end(), lane.uses.begin(), lane.uses.end());
                continue;
            }
            int proto = lane.demand.begin()->first;
            const auto &s = sources[proto];
            std::array<dict<SigSpec, int>, 2> frequency;
            std::map<int, bool> swapped;
            int width[2] = {0, 0};
            for (auto [j, g] : lane.demand) {
                const auto &x = sources[j];
                bool swap = s.kind != 1 && frequency[0].at(x.b, 0) + frequency[1].at(x.a, 0) >
                                               frequency[0].at(x.a, 0) + frequency[1].at(x.b, 0);
                swapped[j] = swap;
                const SigSpec &a = swap ? x.b : x.a, &b = swap ? x.a : x.b;
                ++frequency[0][a];
                ++frequency[1][b];
                width[0] = std::max(width[0], GetSize(a));
                width[1] = std::max(width[1], GetSize(b));
            }
            std::array<Signals, 2> signal;
            std::array<bool, 2> expands_side{false, false};
            for (auto [j, g] : lane.demand) {
                for (int k = 0; k < 2; ++k) {
                    const auto &choices = options[j][k ^ int(swapped[j])];
                    graph->n.existing_mux_ports += choices.size() > 1;
                    int active_choices = 0;
                    for (auto &choice : choices) {
                        int active = pred.bdd.both(g, choice.guard);
                        if (!active)
                            continue;
                        ++active_choices;
                        auto data = choice.value;
                        data.extend_u0(width[k], s.sign);
                        graph->append(signal[k], graph->word(data), active);
                    }
                    if (active_choices > 1) {
                        ++graph->n.expanded;
                        expands_side[k] = true;
                    }
                }
            }
            graph->n.dual_input_lanes += expands_side[0] && expands_side[1];
            graph->n.add_lanes += s.kind == 0;
            graph->n.sub_lanes += s.kind == 1;
            graph->n.mul_lanes += s.kind == 2;
            int starts = GetSize(graph->decisions);
            auto a = graph->route(signal[0]), b = graph->route(signal[1]);
            graph->n.operand_mux += GetSize(graph->decisions) - starts;
            auto y = graph->fresh(GetSize(s.y));
            graph->score += arithmetic(s.kind, GetSize(s.y), s.sign, graph->tags(a), graph->tags(b));
            graph->ops.push_back({proto, std::move(a), std::move(b), y});
            std::set<int> destinations;
            for (auto &q : lane.uses) {
                deliver(q, y, number);
                destinations.insert(q.root);
            }
            ++number;
            ++graph->n.operand;
            graph->n.operand_multicast += destinations.size() > 1;
        }

        auto direct = [&](const Use &q) {
            deliver(q, graph->word(sources[q.src].y), -q.src - 1);
            (sources[q.src].cell ? old_results : bypass).insert({q.root, q.src});
            retained[q.src] = true;
        };
        std::vector<Use> result_uses;
        for (auto &q : existing)
            if (result_channels && sources[q.src].cell)
                result_uses.push_back(q);
            else
                direct(q);
        for (auto &lane : pack(result_uses, pivot, false, by_root)) {
            std::set<int> destinations;
            for (auto &q : lane.uses)
                destinations.insert(q.root);
            if (destinations.size() < 2 || lane.demand.size() < 2) {
                for (auto &q : lane.uses)
                    direct(q);
                continue;
            }
            Signals values;
            for (auto [j, g] : lane.demand) {
                graph->append(values, graph->word(sources[j].y), g);
                retained[j] = true;
            }
            int starts = GetSize(graph->decisions);
            auto routed = graph->route(values);
            graph->n.result_mux += GetSize(graph->decisions) - starts;
            for (auto &q : lane.uses) {
                deliver(q, routed, number);
                if (!sources[q.src].eligible)
                    opaque_results.insert({q.root, q.src});
            }
            ++number;
            ++graph->n.result;
            // A channel visited by two roots need not deliver the same value
            // simultaneously; log multicast only for an actual overlapping guard.
            bool multicast = false;
            for (size_t i = 0; i < lane.uses.size() && !multicast; ++i)
                for (size_t j = 0; j < i && !multicast; ++j) {
                    auto a = lane.uses[i], b = lane.uses[j];
                    multicast = a.src == b.src && a.root != b.root && pred.bdd.overlaps(a.guard, b.guard);
                }
            graph->n.multicast += multicast;
        }
        if (!graph->n.operand && !graph->n.result)
            return;
        ++feasible;
        for (int s = 0; s < GetSize(sources); ++s) {
            if (!sources[s].eligible)
                continue;
            if (sources[s].retained || retained[s])
                graph->score += sources[s].cost;
            else
                ++graph->n.replaced;
        }
        int starts = GetSize(graph->decisions);
        for (auto &output : outputs)
            graph->roots.push_back(graph->route(output));
        graph->n.root_mux = GetSize(graph->decisions) - starts;
        graph->n.bypass = GetSize(bypass);
        graph->n.opaque_channel_requests = GetSize(opaque_results);
        for (auto &entry : supply)
            graph->n.split += entry.second.size() > 1;
        for (auto &entry : source_lanes)
            graph->n.dynamic_sources += entry.second.size() > 1;
        graph->finish();
        if (!best || graph->score < best->score) {
            best = std::move(graph);
            best_pivot = pivot;
            kept_requests = GetSize(old_results);
            best_enabled = enabled;
            best_order = by_root;
        }
    }

    void search()
    {
        // Distinguish keeping a typed family from using operand lanes. Joint
        // result-lane on/off and request/source packing are priced on the full DAG.
        std::set<std::vector<char>> selections;
        for (int mask = 0; mask < 8; ++mask)
            for (bool include_pinned : {false, true}) {
                std::vector<char> enabled;
                for (auto &s : sources)
                    enabled.push_back(s.eligible && (include_pinned || !s.retained) &&
                                      ((mask >> s.kind) & 1));
                selections.insert(std::move(enabled));
            }
        int pivot = choose_pivot();
        for (auto &enabled : selections)
            for (int split = 0; split < (pivot ? 2 : 1); ++split)
                for (bool order : {true, false})
                    for (bool results : {false, true}) {
                        ++trials;
                        quote(enabled, split ? pivot : 0, order, results);
                    }
        // Refine the chosen mixed solution one source at a time. All payment
        // for keeping the original operation and all root routing are rebuilt.
        if (!best)
            return;
        for (int j = 0; j < GetSize(sources); ++j) {
            if (!sources[j].eligible)
                continue;
            auto enabled = best_enabled;
            enabled[j] = !enabled[j];
            if (selections.count(enabled))
                continue;
            int mode = best_pivot;
            bool order = best_order;
            for (bool results : {false, true}) {
                ++trials;
                quote(enabled, mode, order, results);
            }
        }
        if (best->score >= original)
            best.reset();
    }
};

struct MultiChannelPass : Pass {
    MultiChannelPass()
        : Pass("multi_channel", "jointly allocate guarded arithmetic, result and bypass channels")
    {
    }

    void help() override
    {
        log("\n    multi_channel [selection]\n\n");
        log("Split output requests on one existing control mode and allocate compatible channels.\n");
        log("Run on whole modules after proc and before word-level muxes are lowered.\n");
    }
    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        for (auto module : design->selected_unboxed_whole_modules()) {
            if (!module->processes.empty())
                log_cmd_error("multi_channel requires proc.\n");
            Network net(design, module);
            std::vector<std::unique_ptr<Scheduler>> plans;
            int regions = 0, trials = 0, feasible = 0;
            for (int c = 0; c < GetSize(net.components); ++c) {
                auto &cut = net.components[c];
                if (!cut.safe || cut.muxes.empty() || cut.roots.empty())
                    continue;
                auto plan = std::make_unique<Scheduler>(net, cut);
                plan->search();
                ++regions;
                trials += plan->trials;
                feasible += plan->feasible;
                if (plan->best)
                    plans.push_back(std::move(plan));
            }
            for (auto &plan : plans) {
                auto &g = *plan->best;
                auto &n = g.n;
                log("MULTI_CHANNEL_CUT module=%s muxes=%d roots=%d requests=%d operand_lanes=%d "
                    "result_lanes=%d result_multicast=%d operand_multi_root=%d bypass_requests=%d "
                    "direct_result_requests=%d split_requests=%d multiple_lane_sources=%d expanded_ports=%d "
                    "existing_mux_ports=%d dual_input_lanes=%d add_lanes=%d sub_lanes=%d mul_lanes=%d "
                    "opaque_channel_requests=%d removed_ops=%d operand_mux=%d result_mux=%d output_mux=%d "
                    "control=%d before=%lld after=%lld\n",
                    log_id(module), GetSize(plan->cut.muxes), GetSize(plan->cut.roots), GetSize(plan->demand),
                    n.operand, n.result, n.multicast, n.operand_multicast, n.bypass, plan->kept_requests,
                    n.split, n.dynamic_sources, n.expanded, n.existing_mux_ports, n.dual_input_lanes,
                    n.add_lanes, n.sub_lanes, n.mul_lanes, n.opaque_channel_requests, n.replaced,
                    n.operand_mux, n.result_mux, n.root_mux, n.control, (long long)plan->original,
                    (long long)g.score);
                g.emit(module, plan->cut);
            }
            if (!plans.empty())
                Pass::call_on_module(design, module, "opt_clean");
            log("MULTI_CHANNEL module=%s components=%d trials=%d feasible=%d commits=%d\n", log_id(module),
                regions, trials, feasible, GetSize(plans));
        }
    }
} MultiChannelPass;
PRIVATE_NAMESPACE_END
