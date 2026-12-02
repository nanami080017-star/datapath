#include "../../matrix_decomp/affine_rows.h"
#include "kernel/utils.h"

#include <chrono>
#include <cstdint>
#include <map>
#include <numeric>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Coefficients = std::map<SigSpec, int>;

struct Form {
    Coefficients words;
    Const constant;
};

struct Term {
    SigSpec word;
    bool negative;
};

struct Row {
    matrix::AffineRow tree;
    Form form;
    SigSpec output;
    int cost;
};

struct Edge {
    int cost, a, b, sign;
    bool operator<(const Edge &that) const
    {
        return std::tie(cost, a, b, sign) < std::tie(that.cost, that.a, that.b, that.sign);
    }
};

Form combine(Form a, const Form &b, int sign, int width)
{
    for (const auto &[word, coefficient] : b.words) {
        auto it = a.words.try_emplace(word, 0).first;
        it->second += sign * coefficient;
        if (it->second == 0)
            a.words.erase(it);
    }
    a.constant = sign > 0 ? const_add(a.constant, b.constant, false, false, width)
                          : const_sub(a.constant, b.constant, false, false, width);
    return a;
}

Form form_of(const matrix::AffineRow &tree, int width)
{
    Form form{{}, Const(0, width)};
    for (const auto &term : tree.terms) {
        if (term.signal.is_fully_const()) {
            auto constant = term.signal.as_const();
            form.constant = term.negative
                ? const_sub(form.constant, constant, false, false, width)
                : const_add(form.constant, constant, false, false, width);
        } else {
            form.words[term.signal] += term.negative ? -1 : 1;
        }
    }
    std::erase_if(form.words, [](const auto &entry) { return entry.second == 0; });
    return form;
}

std::vector<Term> terms_of(const Form &form, int width)
{
    std::vector<Term> terms;
    for (const auto &[word, coefficient] : form.words) {
        unsigned magnitude = std::abs(coefficient);
        // Powers of two in a coefficient are wires after reduction modulo 2^width.
        for (int shift = 0; magnitude && shift < width; ++shift, magnitude >>= 1) {
            if (!(magnitude & 1))
                continue;
            SigSpec shifted(State::S0, shift);
            shifted.append(word.extract(0, width - shift));
            if (!shifted.is_fully_zero())
                terms.push_back({std::move(shifted), coefficient < 0});
        }
    }
    if (!form.constant.is_fully_zero())
        terms.push_back({SigSpec(form.constant), false});
    return terms;
}

int term_cost(const Form &form, int width)
{
    int cost = 0;
    for (const auto &term : terms_of(form, width)) {
        // Count active lanes, treating a sign inversion symmetrically.
        cost += term.word.is_fully_const()
            ? width
            : std::count_if(term.word.begin(), term.word.end(), [](SigBit bit) { return bit != State::S0; });
    }
    return cost;
}

bool simple_positive_triple(const Form &form)
{
    return form.words.size() == 3 &&
           std::all_of(form.words.begin(), form.words.end(), [](const auto &term) { return term.second == 1; });
}

dict<Cell *, int> levels(const matrix::Graph &graph, const pool<Cell *> &rows)
{
    auto cells = graph.module->cells().to_vector();
    std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
    dict<Cell *, int> ids;
    TopoSort<IdString> order;
    order.analyze_loops = false;
    for (int i = 0; i < GetSize(cells); ++i)
        ids[cells[i]] = order.node(cells[i]->name);

    for (const auto &[cell, inputs] : graph.walker.cell_inputs)
        for (SigBit bit : inputs) {
            auto sources = graph.walker.signal_drivers.find(bit);
            if (sources == graph.walker.signal_drivers.end())
                continue;
            for (const auto &driver : sources->second)
                order.edge(ids.at(driver.cell), ids.at(cell));
        }

    dict<Cell *, int> result;
    if (!order.sort())
        return result;
    for (IdString name : order.sorted) {
        int i = order.node_to_index.at(name);
        int layer = 0;
        for (int source : order.edges[i])
            layer = std::max(layer, result.at(cells[source]));
        result[cells[i]] = layer + rows.count(cells[i]);
    }
    return result;
}

void emit(Module *module, const Row &target, const Row &basis, int sign)
{
    int width = GetSize(target.output);
    auto residual = combine(target.form, basis.form, -sign, width);
    auto terms = terms_of(residual, width);
    terms.push_back({basis.output, sign < 0});
    auto positive = std::find_if(terms.begin(), terms.end(), [](const Term &term) { return !term.negative; });
    SigSpec sum(State::S0, width);
    if (positive != terms.end()) {
        sum = std::move(positive->word);
        terms.erase(positive);
    }

    // Keep ordinary $add/$sub cells here so the standard alumacc pass
    // can still absorb the target's privately used products and additions.
    for (int i = 0; i < GetSize(terms); ++i) {
        const auto &term = terms[i];
        auto y = i + 1 == GetSize(terms) ? target.output : SigSpec(module->addWire(NEW_ID, width));
        SigSpec operand = term.word;
        while (GetSize(operand) > 1 && operand[GetSize(operand) - 1] == State::S0)
            operand.remove(GetSize(operand) - 1);
        if (term.negative)
            module->addSub(NEW_ID, sum, operand, y);
        else
            module->addAdd(NEW_ID, sum, operand, y);
        sum = std::move(y);
    }
    if (terms.empty())
        module->connect(target.output, sum);
    for (auto cell : target.tree.cells)
        module->remove(cell);
}

struct Counts {
    int groups = 0, candidates = 0, commits = 0;
    long long lanes_saved = 0;
};

void solve(Module *module, const std::vector<Row> &rows, const std::vector<int> &group, Counts &counts)
{
    const int size = GetSize(group);
    const int width = GetSize(rows[group.front()].output);
    std::vector<Edge> edges;
    for (int i = 0; i < size; ++i) {
        const auto &a = rows[group[i]];
        edges.push_back({a.cost, -1, i, 1});
        for (int j = 0; j < i; ++j) {
            const auto &b = rows[group[j]];
            if (simple_positive_triple(a.form) && simple_positive_triple(b.form))
                continue;
            int difference = term_cost(combine(a.form, b.form, -1, width), width);
            int sum = term_cost(combine(a.form, b.form, 1, width), width);
            int cost = width + std::min(difference, sum);
            if (cost < std::max(a.cost, b.cost)) {
                edges.push_back({cost, j, i, difference <= sum ? 1 : -1});
                ++counts.candidates;
            }
        }
    }
    std::sort(edges.begin(), edges.end());

    // Costs for the two orientations are equal because |A-B| and |B-A|
    // have identical active lane counts. A virtual-root edge buys the
    // direct implementation, so Kruskal gives the minimum quoted cost.
    std::vector<int> representative(size + 1);
    std::iota(representative.begin(), representative.end(), 0);
    auto root = [&](int i) {
        while (representative[i] != i) {
            representative[i] = representative[representative[i]];
            i = representative[i];
        }
        return i;
    };

    std::vector<std::vector<std::pair<int, int>>> tree(size + 1);
    long long gain = 0;
    for (int i : group)
        gain += rows[i].cost;
    for (const auto &edge : edges) {
        int a = edge.a < 0 ? size : edge.a;
        int ra = root(a), rb = root(edge.b);
        if (ra == rb)
            continue;
        representative[ra] = rb;
        tree[a].emplace_back(edge.b, edge.sign);
        tree[edge.b].emplace_back(a, edge.sign);
        gain -= edge.cost;
    }
    if (gain <= 0)
        return;
    ++counts.groups;
    counts.lanes_saved += gain;

    // All original paths move to higher layers between retained rows.
    // New same-layer dependencies follow this oriented tree.
    std::vector<std::pair<int, int>> traversal{{size, -1}};
    for (int i = 0; i < GetSize(traversal); ++i) {
        auto [basis, prev] = traversal[i];
        for (auto [target, sign] : tree[basis]) {
            if (target == prev)
                continue;
            traversal.emplace_back(target, basis);
            if (basis != size) {
                emit(module, rows[group[target]], rows[group[basis]], sign);
                ++counts.commits;
            }
        }
    }
}

void optimize(Module *module, Counts &counts)
{
    matrix::Graph graph(module);
    matrix::AffineRows extractor(graph);
    std::vector<matrix::AffineRow> extracted;
    pool<Cell *> nested;
    for (int i = 0; i < GetSize(graph.rows); ++i) {
        const auto &row = graph.rows[i];
        if (row.kind > matrix::Sub || row.demand == 0)
            continue;
        auto tree = extractor.extract(i);
        if (tree.terms.empty())
            continue;
        for (auto cell : tree.cells)
            if (cell != row.cell)
                nested.insert(cell);
        extracted.push_back(std::move(tree));
    }

    pool<Cell *> boundary;
    for (const auto &tree : extracted) {
        auto cell = graph.rows[tree.root].cell;
        if (!nested.count(cell))
            boundary.insert(cell);
    }
    auto layer = levels(graph, boundary);
    if (layer.empty())
        return;

    std::vector<Row> rows;
    std::map<std::pair<int, int>, std::vector<int>> groups;
    for (auto &tree : extracted) {
        const auto &root = graph.rows[tree.root];
        if (!boundary.count(root.cell) || tree.terms.size() < 3)
            continue;
        int width = GetSize(root.y);
        auto form = form_of(tree, width);
        if (form.words.size() < 3)
            continue;
        bool defined = std::all_of(tree.cells.begin(), tree.cells.end(), [&](Cell *cell) {
            const auto &part = graph.rows[graph.row_for(cell)];
            return graph.guards.definitely_defined(part.a) && graph.guards.definitely_defined(part.b);
        });
        if (!defined)
            continue;
        int cost = term_cost(form, width);
        groups[{layer.at(root.cell), width}].push_back(GetSize(rows));
        rows.push_back({std::move(tree), std::move(form), root.cell->getPort(ID::Y), cost});
    }

    for (const auto &[key, group] : groups)
        if (group.size() > 1)
            solve(module, rows, group, counts);
}

struct AutoWordPass : Pass {
    AutoWordPass() : Pass("auto_word", "share retained affine words by a minimum spanning forest") {}

    void help() override
    {
        log("    auto_word\n");
        log("\n");
        log("Reuse complete side-by-side add/sub results over the same modular width.\n");
        log("Run after process lowering and before alumacc.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        const auto start = std::chrono::steady_clock::now();
        Counts counts;
        for (auto module : design->selected_unboxed_whole_modules())
            optimize(module, counts);
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        log("AUTO_WORD groups=%d candidates=%d commits=%d lanes_saved=%lld runtime_s=%.9f peak_kib=%ld\n",
            counts.groups, counts.candidates, counts.commits, counts.lanes_saved, elapsed, usage.ru_maxrss);
    }
} AutoWordPass;

PRIVATE_NAMESPACE_END
