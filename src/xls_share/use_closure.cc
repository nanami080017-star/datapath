#include "resource_sharing.h"
#include <chrono>
#include <queue>

USING_YOSYS_NAMESPACE
namespace xls_share {

struct UseEdit {
    Cell *select;
    Cell *op;
    std::vector<Cell *> arms;
    dict<IdString, std::vector<SigSpec>> operands;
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
        for (auto port : {ID::A, ID::B, ID::C})
            if (first->hasPort(port))
                for (auto op : arms)
                    edit->operands[port].push_back(map(op->getPort(port)));
        bool swap = interchangeable_ports(first);
        if (!align_common(*edit, ID::A, map(first->getPort(ID::A)), swap))
            align_common(*edit, ID::B, map(first->getPort(ID::B)), swap);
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
    if (!edit)
        return std::nullopt;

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
    auto op = patch.addCell(name("$op"), edit.op);
    if (op->type == ID($alu))
        for (auto port : {ID::X, ID::CO})
            op->setPort(port, patch.addWire(name("$" + port.unescape()), GetSize(op->getPort(port))));
    for (const auto &entry : edit.operands) {
        auto port = entry.first;
        const auto &data = entry.second;
        const auto &a = data.front();
        if (std::all_of(data.begin(), data.end(), [&](const SigSpec &sig) { return sig == a; })) {
            op->setPort(port, a);
            continue;
        }
        SigSpec b;
        for (int i = 1; i < GetSize(data); ++i)
            b.append(data[i]);
        auto y = patch.addWire(name("$input$" + port.unescape()), GetSize(a));
        auto select = mux->getPort(ID::S);
        auto mux_name = name("$mux$" + port.unescape());
        if (mux->type == ID($mux))
            patch.addMux(mux_name, a, b, select, y);
        else
            patch.addPmux(mux_name, a, b, select, y);
        op->setPort(port, y);
    }
    auto original = mux->getPort(ID::Y);
    auto replacement = patch.addWire(name("$output"), GetSize(original));
    op->setPort(ID::Y, replacement);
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
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();
    log("DP use closure: edits=%d deletions=%d multi_use=%d selected=%d best_single_gain=%lld elapsed_us=%lld.\n",
        GetSize(edits), GetSize(deletions), multi, selected,
        static_cast<long long>(best_single_gain), static_cast<long long>(us));
}
}

