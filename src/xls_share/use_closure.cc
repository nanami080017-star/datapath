#include "resource_sharing.h"
#include <chrono>
#include <map>
#include <tuple>
#include <queue>

USING_YOSYS_NAMESPACE
namespace xls_share {

struct SelectedTerm {
    bool is_signed, subtract;
    std::vector<SigSpec> a, b;
};

struct UseEdit {
    Cell *select;
    Cell *op;
    std::vector<Cell *> arms;
    dict<IdString, std::vector<SigSpec>> operands;
    std::vector<int> moved{};
    std::vector<SelectedTerm> terms{};
};

static bool same_template(Cell *a, Cell *b)
{
    return a && a->type == b->type && a->parameters == b->parameters &&
           (b->type != ID($alu) ||
            (a->getPort(ID::CI) == b->getPort(ID::CI) &&
             a->getPort(ID::BI) == b->getPort(ID::BI)));
}

static bool interchangeable_ports(Cell *op)
{
    bool commutative = op->type.in(ID($add), ID($mul)) ||
        (op->type == ID($alu) && !op->getPort(ID::BI).as_bool()) ||
        (op->type == ID($macc_v2) && op->getParam(ID::NPRODUCTS).as_int() == 1 &&
         op->getParam(ID::NADDENDS).as_int() == 0);
    return commutative &&
           GetSize(op->getPort(ID::A)) == GetSize(op->getPort(ID::B)) &&
           op->getParam(ID::A_SIGNED) == op->getParam(ID::B_SIGNED);
}

static bool align_common(UseEdit &edit, IdString port, const SigSpec &common, bool swap)
{
    auto other = port == ID::A ? ID::B : ID::A;
    auto &fixed = edit.operands.at(port);
    auto &varying = edit.operands.at(other);
    for (int i = 0; i < GetSize(fixed); ++i)
        if (fixed[i] != common && (!swap || varying[i] != common))
            return false;
    for (int i = 0; i < GetSize(fixed); ++i)
        if (fixed[i] != common)
            std::swap(fixed[i], varying[i]);
    return true;
}

static void bind_raw(UseEdit &edit, const std::vector<Cell *> &ops, const SigMap &map)
{
    auto base = edit.op;
    for (auto port : {ID::A, ID::B, ID::C})
        if (base->hasPort(port))
            for (auto op : ops)
                edit.operands[port].push_back(map(op->getPort(port)));
    bool swap = interchangeable_ports(base);
    if (!align_common(edit, ID::A, map(base->getPort(ID::A)), swap))
        align_common(edit, ID::B, map(base->getPort(ID::B)), swap);
}

static std::vector<SelectedTerm> bind_macc(const std::vector<Cell *> &ops, int width, const SigMap &map)
{
    using Terms = std::vector<Macc::term_t>;
    // Addition and subtraction are independent signed residue classes.
    // A missing term contributes zero in the original result width.
    std::map<std::tuple<bool, bool, bool>, std::vector<Terms>> classes;
    for (int i = 0; i < GetSize(ops); ++i) {
        for (auto term : raw_operation_macc(ops[i]).terms) {
            term.in_a = map(term.in_a.extract(0, std::min(width, GetSize(term.in_a))));
            term.in_b = map(term.in_b.extract(0, std::min(width, GetSize(term.in_b))));
            if (!term.in_b.empty() &&
                (GetSize(term.in_b) > GetSize(term.in_a) ||
                 (GetSize(term.in_b) == GetSize(term.in_a) && term.in_b < term.in_a)))
                std::swap(term.in_a, term.in_b);
            auto key = std::make_tuple(!term.in_b.empty(), term.is_signed, term.do_subtract);
            auto &rows = classes[key];
            rows.resize(ops.size());
            rows[i].push_back(std::move(term));
        }
    }

    std::vector<SelectedTerm> result;
    for (auto &entry : classes) {
        auto &rows = entry.second;
        int lanes = 0;
        for (auto &row : rows) {
            lanes = std::max(lanes, GetSize(row));
            std::sort(row.begin(), row.end(), [](const auto &a, const auto &b) {
                if (GetSize(a.in_a) != GetSize(b.in_a))
                    return GetSize(a.in_a) > GetSize(b.in_a);
                if (GetSize(a.in_b) != GetSize(b.in_b))
                    return GetSize(a.in_b) > GetSize(b.in_b);
                return std::tie(a.in_a, a.in_b) < std::tie(b.in_a, b.in_b);
            });
        }
        for (int lane = 0; lane < lanes; ++lane) {
            SelectedTerm term{std::get<1>(entry.first), std::get<2>(entry.first), {}, {}};
            int aw = 0, bw = 0;
            for (const auto &row : rows)
                if (lane < GetSize(row)) {
                    aw = std::max(aw, GetSize(row[lane].in_a));
                    bw = std::max(bw, GetSize(row[lane].in_b));
                }
            for (const auto &row : rows) {
                SigSpec a(State::S0, aw), b(State::S0, bw);
                if (lane < GetSize(row)) {
                    a = row[lane].in_a;
                    b = row[lane].in_b;
                    a.extend_u0(aw, term.is_signed);
                    b.extend_u0(bw, term.is_signed);
                }
                term.a.push_back(std::move(a));
                term.b.push_back(std::move(b));
            }
            result.push_back(std::move(term));
        }
    }
    return result;
}

static std::optional<UseEdit> match_edit(Design *design, Module *module,
                                        Cell *mux, Visibility &proof)
{
    auto &walker = proof.walker;
    const auto &map = walker.sigmap;
    int width = GetSize(mux->getPort(ID::Y));
    std::vector<SigSpec> values{map(mux->getPort(ID::A))};
    auto branches = map(mux->getPort(ID::B));
    for (int i = 0; i < GetSize(branches); i += width)
        values.push_back(branches.extract(i, width));

    std::vector<Cell *> arms;
    pool<Cell *> operators;
    for (const auto &value : values) {
        pool<ModWalker::PortBit> drivers;
        walker.get_drivers(drivers, value[0]);
        Cell *op = GetSize(drivers) == 1 ? drivers.begin()->cell : nullptr;
        if (op && (!design->selected(module, op) || !eligible(op, walker) ||
                   map(op->getPort(ID::Y)) != value))
            op = nullptr;
        arms.push_back(op);
        if (op)
            operators.insert(op);
    }
    if (operators.empty())
        return std::nullopt;

    std::optional<UseEdit> edit;
    auto first = *operators.begin();
    bool same = std::all_of(arms.begin(), arms.end(),
                           [&](Cell *op) { return same_template(op, first); });
    if (same) {
        if (operators.size() < 2)
            return std::nullopt;
        edit = UseEdit{mux, first, arms, {}};
        bind_raw(*edit, arms, map);
    } else {
        // A defined direct addend can also use the add/sub identity.
        for (auto base : operators) {
            bool add = base->type == ID($add) ||
                       (base->type == ID($alu) && !base->getPort(ID::BI).as_bool());
            bool sub = base->type == ID($sub) ||
                       (base->type == ID($alu) && base->getPort(ID::BI).as_bool());
            if (!add && !sub)
                continue;
            for (auto port : {ID::A, ID::B}) {
                if (sub && port == ID::B)
                    continue;
                auto other = port == ID::A ? ID::B : ID::A;
                auto common = map(base->getPort(port));
                auto identity = common;
                identity.extend_u0(width, base->getParam(ID::A_SIGNED).as_bool() &&
                                          base->getParam(ID::B_SIGNED).as_bool());
                UseEdit candidate{mux, base, arms, {}};
                bool swap = interchangeable_ports(base);
                bool bypass = false;
                for (int i = 0; i < GetSize(arms); ++i) {
                    auto op = arms[i];
                    if (values[i] == identity) {
                        candidate.operands[port].push_back(common);
                        candidate.operands[other].emplace_back(State::S0, GetSize(base->getPort(other)));
                        candidate.arms[i] = nullptr;
                        bypass = true;
                    } else if (same_template(op, base)) {
                        candidate.operands[port].push_back(map(op->getPort(port)));
                        candidate.operands[other].push_back(map(op->getPort(other)));
                    } else {
                        break;
                    }
                }
                auto &bound = candidate.operands[port];
                if (!bypass || bound.size() != arms.size() ||
                    !align_common(candidate, port, common, swap))
                    continue;
                if (!std::all_of(common.begin(), common.end(),
                                 [&](SigBit bit) { return proof.defined_bit(bit).has_value(); }))
                    continue;
                edit = std::move(candidate);
                break;
            }
            if (edit)
                break;
        }
    }
    if (!edit) {
        // The data outside the chosen arithmetic arms remains in the output selector.
        UseEdit candidate{mux, first, std::vector<Cell *>(arms.size(), nullptr), {}};
        std::vector<Cell *> ops;
        pool<Cell *> distinct;
        for (int i = 0; i < GetSize(arms); ++i) {
            auto op = arms[i];
            if (!op)
                continue;
            // ALU Y propagates undefined bits even above Y_WIDTH. MACC
            // truncates those operand bits by its defined RTLIL semantics.
            if (op->type != ID($macc_v2) &&
                (GetSize(op->getPort(ID::A)) > width || GetSize(op->getPort(ID::B)) > width))
                continue;
            ops.push_back(op);
            distinct.insert(op);
            candidate.moved.push_back(i);
            candidate.arms[i] = op;
        }
        if (distinct.size() < 2)
            return std::nullopt;
        candidate.op = ops.front();
        if (std::all_of(ops.begin(), ops.end(),
                        [&](Cell *op) { return same_template(op, candidate.op); })) {
            bind_raw(candidate, ops, map);
        } else {
            candidate.terms = bind_macc(ops, width, map);
        }
        if (candidate.moved.size() == arms.size())
            candidate.moved.clear();
        edit = std::move(candidate);
    }

    int active = ezSAT::CONST_FALSE;
    for (auto bit : map(mux->getPort(ID::S))) {
        auto guard = proof.defined_bit(bit);
        if (!guard || !proof.disjoint(active, *guard))
            return std::nullopt;
        active = proof.sat.ez->OR(active, *guard);
    }
    return edit;
}

static void emit_edit(Rewrite &rewrite, const UseEdit &edit)
{
    auto &patch = rewrite.patch;
    auto mux = edit.select;
    // The replaced root uniquely owns these names. Estimating an edit does not
    // consume the global automatic IDs of other candidates.
    std::string prefix = "$datapath$factor$" + mux->name.str();
    auto name = [&](const std::string &suffix) { return IdString(prefix + suffix); };
    auto control = mux->getPort(ID::S);
    SigSpec inner = control;
    if (!edit.moved.empty()) {
        inner = SigSpec();
        for (int i = 1; i < GetSize(edit.moved); ++i)
            inner.append(control[edit.moved[i]-1]);
    }
    auto select_word = [&](const std::vector<SigSpec> &data, const std::string &suffix) -> SigSpec {
        const auto &a = data.front();
        if (std::all_of(data.begin(), data.end(), [&](const SigSpec &sig) { return sig == a; }))
            return a;
        SigSpec b;
        for (int i = 1; i < GetSize(data); ++i)
            b.append(data[i]);
        auto y = patch.addWire(name("$input$" + suffix), GetSize(a));
        if (GetSize(inner) == 1)
            patch.addMux(name("$mux$" + suffix), a, b, inner, y);
        else
            patch.addPmux(name("$mux$" + suffix), a, b, inner, y);
        return y;
    };

    auto original = mux->getPort(ID::Y);
    auto value = patch.addWire(name("$value"), GetSize(original));
    if (edit.terms.empty()) {
        auto op = patch.addCell(name("$op"), edit.op);
        if (op->type == ID($alu))
            for (auto port : {ID::X, ID::CO})
                op->setPort(port, patch.addWire(name("$" + port.unescape()), GetSize(op->getPort(port))));
        for (const auto &entry : edit.operands)
            op->setPort(entry.first, select_word(entry.second, entry.first.unescape()));
        op->setPort(ID::Y, value);
    } else {
        Macc macc;
        for (int i = 0; i < GetSize(edit.terms); ++i) {
            const auto &term = edit.terms[i];
            auto suffix = std::to_string(i);
            macc.terms.push_back({select_word(term.a, "a" + suffix),
                                  select_word(term.b, "b" + suffix),
                                  term.is_signed, term.subtract});
        }
        auto op = patch.addCell(name("$op"), ID($macc_v2));
        op->setPort(ID::Y, value);
        op->setParam(ID::Y_WIDTH, GetSize(original));
        macc.to_cell(op);
    }

    SigSpec replacement(value);
    if (!edit.moved.empty()) {
        int width = GetSize(original);
        auto original_b = mux->getPort(ID::B);
        std::vector<bool> consumed(edit.arms.size());
        for (int arm : edit.moved)
            consumed[arm] = true;
        SigSpec a = consumed[0] ? SigSpec(value) : mux->getPort(ID::A);
        SigSpec b, select;
        for (int i = 0; i < GetSize(control); ++i)
            if (!consumed[i+1]) {
                select.append(control[i]);
                b.append(original_b.extract(i*width, width));
            }
        if (!consumed[0]) {
            SigSpec guards;
            for (int arm : edit.moved)
                guards.append(control[arm-1]);
            auto active = patch.addWire(name("$active"), 1);
            patch.addReduceOr(name("$active_or"), guards, active);
            select.append(active);
            b.append(value);
        }
        replacement = patch.addWire(name("$output"), width);
        if (GetSize(select) == 1)
            patch.addMux(name("$residual"), a, b, select, replacement);
        else
            patch.addPmux(name("$residual"), a, b, select, replacement);
    }
    rewrite.removed.push_back(mux);
    rewrite.original.append(original);
    rewrite.replacement.append(replacement);
}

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

struct Deletion {
    Cell *op;
    Area area;
    pool<int> uses;
};

void lift_candidates(Design *design, Module *module, Visibility &proof, RewriteSearch &search)
{
    auto start = std::chrono::steady_clock::now();
    auto &walker = proof.walker;
    std::vector<UseEdit> edits;
    dict<Cell *, int> index;
    pool<Cell *> operations;
    for (auto cell : module->selected_cells()) {
        if (!cell->type.in(ID($mux), ID($pmux)) || cell->get_bool_attribute(ID::keep))
            continue;
        auto edit = match_edit(design, module, cell, proof);
        if (!edit)
            continue;
        index[cell] = GetSize(edits);
        for (auto op : edit->arms)
            if (op)
                operations.insert(op);
        edits.push_back(std::move(*edit));
    }
    if (edits.empty())
        return;

    std::vector<Area> weights;
    for (const auto &edit : edits) {
        Rewrite local("lift");
        emit_edit(local, edit);
        weights.push_back(-local_area_change(local, walker));
    }

    std::vector<Deletion> deletions;
    for (auto op : operations) {
        auto bits = walker.sigmap(op->getPort(ID::Y));
        bool live = std::any_of(bits.begin(), bits.end(),
            [&](SigBit bit) { return walker.signal_outputs.count(bit); });
        if (live)
            continue;
        pool<ModWalker::PortBit> consumers;
        walker.get_consumers(consumers, bits);
        pool<int> required;
        for (auto use : consumers) {
            auto it = index.find(use.cell);
            if (it == index.end() || !use.port.in(ID::A, ID::B)) {
                live = true;
                break;
            }
            const auto &edit = edits[it->second];
            int arm = use.port == ID::A ? 0 : use.offset / GetSize(use.cell->getPort(ID::Y)) + 1;
            if (edit.arms[arm] != op) {
                live = true;
                break;
            }
            required.insert(it->second);
        }
        if (live || required.empty())
            continue;
        auto area = local_operator_area(op, walker);
        deletions.push_back({op, area, std::move(required)});
        weights.push_back(area);
    }

    std::vector<Area> singles(weights.begin(), weights.begin() + edits.size());
    for (const auto &deletion : deletions)
        if (deletion.uses.size() == 1)
            singles[*deletion.uses.begin()] += deletion.area;
    Area best_single_gain = *std::max_element(singles.begin(), singles.end());

    int source = GetSize(weights), sink = source + 1;
    ClosureFlow graph(sink + 1);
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
    int multi = 0;
    for (int j = 0; j < GetSize(deletions); ++j) {
        const auto &deletion = deletions[j];
        multi += deletion.uses.size() > 1;
        for (int i : deletion.uses)
            graph.add(GetSize(edits) + j, i, bound);
    }
    graph.cut(source, sink, bound);

    int selected = 0;
    for (int i = 0; i < GetSize(edits); ++i)
        selected += graph.selected(i);
    if (selected) {
        auto rewrite = std::make_unique<Rewrite>(selected == 1 ? "lift" : "joint_lift");
        for (int i = 0; i < GetSize(edits); ++i)
            if (graph.selected(i))
                emit_edit(*rewrite, edits[i]);
        for (const auto &deletion : deletions)
            if (std::all_of(deletion.uses.begin(), deletion.uses.end(),
                            [&](int i) { return graph.selected(i); }))
                rewrite->removed.push_back(deletion.op);
        search.offer(std::move(rewrite));
    }
    int normalized = 0, partial = 0, chosen_normalized = 0, chosen_partial = 0;
    for (int i = 0; i < GetSize(edits); ++i) {
        bool is_normalized = !edits[i].terms.empty(), is_partial = !edits[i].moved.empty();
        normalized += is_normalized;
        partial += is_partial;
        chosen_normalized += is_normalized && graph.selected(i);
        chosen_partial += is_partial && graph.selected(i);
    }
    if (normalized || partial)
        log("DP use templates: normalized=%d partial=%d chosen_normalized=%d chosen_partial=%d.\n",
            normalized, partial, chosen_normalized, chosen_partial);
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();
    log("DP use closure: edits=%d deletions=%d multi_use=%d selected=%d best_single_gain=%lld elapsed_us=%lld.\n",
        GetSize(edits), GetSize(deletions), multi, selected,
        static_cast<long long>(best_single_gain), static_cast<long long>(us));
}
}

