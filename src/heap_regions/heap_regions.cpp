#include "kernel/macc.h"
#include "../current/visibility.h"
#include "../product_arithmetic/dadda_plan.h"
#include "../sixth_plugins/compressor_endpoints.h"

#include <chrono>
#include <cstdint>
#include <optional>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

struct Counts {
    int maccs = 0, accepted = 0, regions = 0, fused_macc = 0, fused_rows = 0;
    int addends = 0, products = 0, signed_products = 0, mixed_width_products = 0;
    int intermediate_products = 0, and_reuse = 0, not_reuse = 0, fa_reuse = 0, ha_reuse = 0;
};

bool sole_driver(const ModWalker &graph, Cell *cell, IdString port, const SigSpec &output)
{
    for (int i = 0; i < GetSize(output); ++i) {
        const auto bit = output[i];
        const auto it = graph.signal_drivers.find(bit);
        if (!bit.wire || graph.signal_inputs.count(bit) || it == graph.signal_drivers.end() ||
            it->second.size() != 1 || !it->second.count(ModWalker::PortBit(cell, port, i)))
            return false;
    }
    return true;
}

struct Gates {
    Module *module;
    Counts &counts;
    dict<std::array<SigBit, 2>, SigBit> ands;
    dict<SigBit, SigBit> nots;
    dict<std::array<SigBit, 3>, dadda::Endpoints> adders;
    pool<SigBit> recorded;
    std::vector<dadda::Endpoints> endpoints;

    Gates(Module *module, const ModWalker &graph, Counts &counts) : module(module), counts(counts)
    {
        auto component = [&](Cell *cell, IdString port) {
            return graph.sigmap(cell->getPort(port));
        };
        for (auto cell : module->cells()) {
            if (!cell->type.in(ID($_AND_), ID($_NOT_), ID($fa)))
                continue;
            const auto y = component(cell, ID::Y);
            if (y.size() != 1 || !sole_driver(graph, cell, ID::Y, y))
                continue;
            const auto a = component(cell, ID::A)[0];
            if (cell->type == ID($_NOT_)) {
                nots.insert({a, y[0]});
                continue;
            }
            const auto b = component(cell, ID::B)[0];
            if (cell->type == ID($_AND_)) {
                const auto pins = std::minmax(a, b);
                ands.insert({{pins.first, pins.second}, y[0]});
                continue;
            }
            const auto x = component(cell, ID::X);
            if (sole_driver(graph, cell, ID::X, x)) {
                const auto c = component(cell, ID::C)[0];
                std::array<SigBit, 3> pins{a, b, c};
                std::sort(pins.begin(), pins.end());
                adders.insert({pins, {a, b, c, y[0], x[0]}});
            }
        }
    }

    SigBit product(SigBit a, SigBit b)
    {
        if (a == State::S0 || b == State::S0)
            return State::S0;
        if (a == b || b == State::S1)
            return a;
        if (a == State::S1)
            return b;
        const auto pins = std::minmax(a, b);
        const std::array<SigBit, 2> key{pins.first, pins.second};
        auto it = ands.find(key);
        if (it != ands.end()) {
            ++counts.and_reuse;
            return it->second;
        }
        return ands[key] = module->AndGate(NEW_ID, a, b);
    }

    SigBit invert(SigBit a)
    {
        auto it = nots.find(a);
        if (it != nots.end()) {
            ++counts.not_reuse;
            return it->second;
        }
        return nots[a] = module->NotGate(NEW_ID, a);
    }

    std::pair<SigBit, SigBit> compress(SigBit a, SigBit b, SigBit c)
    {
        std::array<SigBit, 3> key{a, b, c};
        std::sort(key.begin(), key.end());
        auto it = adders.find(key);
        if (it == adders.end()) {
            SigBit sum(module->addWire(NEW_ID)), carry(module->addWire(NEW_ID));
            module->addFa(NEW_ID, a, b, c, carry, sum);
            it = adders.insert({key, {a, b, c, sum, carry}}).first;
        } else {
            ++(c == State::S0 ? counts.ha_reuse : counts.fa_reuse);
        }
        const auto &pins = it->second;
        if (recorded.insert(pins[dadda::SUM]).second)
            endpoints.push_back(pins);
        return {pins[dadda::SUM], pins[dadda::CARRY]};
    }
};

int effective_width(const SigSpec &operand, bool sign)
{
    int width = GetSize(operand);
    while (width > 1 && operand[width - 1] == (sign ? operand[width - 2] : SigBit(State::S0)))
        --width;
    return width;
}

struct Heap {
    using Columns = std::vector<std::vector<SigBit>>;
    Gates &gates;
    Columns columns;
    std::vector<int64_t> constant;

    Heap(Gates &gates, int width) : gates(gates), columns(width), constant(width) {}

    void dot(SigBit bit, int column, bool negated)
    {
        if (bit == State::S0)
            return;
        if (bit == State::S1) {
            constant[column] += negated ? -1 : 1;
            return;
        }
        // -x 2^k = (~x) 2^k - 2^k. Normalize all offsets once modulo 2^W.
        if (negated) {
            bit = gates.invert(bit);
            --constant[column];
        }
        columns[column].push_back(bit);
    }

    void append(const Macc::term_t &term, bool negate, bool intermediate)
    {
        const int aw = effective_width(term.in_a, term.is_signed);
        const int bw = effective_width(term.in_b, term.is_signed);
        const int width = GetSize(columns);
        negate ^= term.do_subtract;
        if (bw == 0) {
            ++gates.counts.addends;
            for (int i = 0; i < aw && i < width; ++i)
                dot(term.in_a[i], i, negate ^ (term.is_signed && i == aw - 1));
            return;
        }
        ++gates.counts.products;
        gates.counts.signed_products += term.is_signed;
        gates.counts.mixed_width_products += std::min(aw, width) != std::min(bw, width);
        gates.counts.intermediate_products += intermediate;
        for (int i = 0; i < aw && i < width; ++i) {
            const bool negate_row = negate ^ (term.is_signed && i == aw - 1);
            for (int j = 0; j < bw && j < width - i; ++j)
                dot(gates.product(term.in_a[i], term.in_b[j]), i + j,
                    negate_row ^ (term.is_signed && j == bw - 1));
        }
    }

    void close(Cell *original)
    {
        const int width = GetSize(columns);
        int height = 0;
        for (int col = 0; col < width; ++col) {
            const bool odd = constant[col] % 2 != 0;
            if (odd)
                columns[col].push_back(State::S1);
            if (col + 1 < width)
                constant[col + 1] += (constant[col] - odd) / 2;
            height = std::max(height, GetSize(columns[col]));
        }
        std::vector<int> limits;
        for (int limit = 2; limit < height; limit += limit / 2)
            limits.push_back(limit);
        while (!limits.empty()) {
            const int limit = limits.back();
            limits.pop_back();
            Columns next(width);
            for (int col = 0; col < width; ++col) {
                auto &input = columns[col];
                const auto plan = dadda::plan_column(GetSize(input), GetSize(next[col]), limit);
                for (int i = 0; i < plan.full + plan.half; ++i) {
                    const int size = i < plan.full ? 3 : 2;
                    const int first = GetSize(input) - size;
                    const auto c = size == 3 ? input[first + 2] : SigBit(State::S0);
                    const auto [sum, carry] = gates.compress(input[first], input[first + 1], c);
                    input.resize(first);
                    next[col].push_back(sum);
                    if (col + 1 < width)
                        next[col + 1].push_back(carry);
                }
                next[col].insert(next[col].end(), input.begin(), input.end());
            }
            columns = std::move(next);
        }
        SigSpec a, b;
        for (auto &column : columns) {
            column.resize(2, State::S0);
            a.append(column[0]);
            b.append(column[1]);
        }
        const auto &y = original->getPort(ID::Y);
        if (b.is_fully_zero())
            gates.module->connect(y, a);
        else
            gates.module->addAdd(NEW_ID, a, b, y)->set_src_attribute(original->get_src_attribute());
    }
};

enum class Kind { Macc, ProductRows, Sum };

struct Term {
    Macc::term_t value;
    std::optional<size_t> source;
};

struct Word {
    Cell *cell;
    Kind kind;
    SigSpec output;
    std::vector<Term> terms;
    std::optional<size_t> consumer;
    size_t pending = 0;
    bool defined = false, absorbed = false;
};

bool observable(const ModWalker &graph, SigBit bit)
{
    return graph.signal_outputs.count(bit) || graph.signal_inputs.count(bit) || graph.signal_consumers.count(bit);
}

std::optional<Word> word_from_cell(const ModWalker &graph, Cell *cell, Counts &counts)
{
    const bool macc = cell->type.in(ID($macc), ID($macc_v2));
    counts.maccs += macc;
    if (!macc && !cell->type.in(ID($add), ID($sub), ID($alu)))
        return std::nullopt;
    if (cell->has_keep_attr())
        return std::nullopt;

    auto y = graph.sigmap(cell->getPort(ID::Y));
    if (y.empty() || !sole_driver(graph, cell, ID::Y, y))
        return std::nullopt;
    const bool product_rows = cell->type == ID($add) && cell->get_bool_attribute(ID(product_rows16));
    Word node{cell, macc ? Kind::Macc : product_rows ? Kind::ProductRows : Kind::Sum, y, {}, {}};
    if (macc) {
        Macc arithmetic(cell);
        for (auto &term : arithmetic.terms) {
            graph.sigmap.apply(term.in_a);
            graph.sigmap.apply(term.in_b);
            node.terms.push_back({std::move(term), {}});
        }
        return node;
    }

    bool sub = cell->type == ID($sub);
    const bool as = cell->getParam(ID::A_SIGNED).as_bool();
    const bool bs = cell->getParam(ID::B_SIGNED).as_bool();
    if (cell->type == ID($alu)) {
        // The ALU simulation model and techmap agree on sign extension
        // when the two sign flags match.
        if (as != bs)
            return std::nullopt;
        if (cell->hasPort(ID::X))
            for (auto bit : graph.sigmap(cell->getPort(ID::X)))
                if (observable(graph, bit))
                    return std::nullopt;
        if (cell->hasPort(ID::CO))
            for (auto bit : graph.sigmap(cell->getPort(ID::CO)))
                if (observable(graph, bit))
                    return std::nullopt;
        const auto bi = graph.sigmap(cell->getPort(ID::BI));
        const auto ci = graph.sigmap(cell->getPort(ID::CI));
        if (bi != ci || !bi.is_fully_const() || !bi.is_fully_def())
            return std::nullopt;
        sub = bi.as_const().as_bool();
    }
    const bool sign = as && bs;
    node.terms.push_back({{graph.sigmap(cell->getPort(ID::A)), {}, sign, false}, {}});
    node.terms.push_back({{graph.sigmap(cell->getPort(ID::B)), {}, sign, sub}, {}});
    return node;
}

bool compatible(const ModWalker &graph, const Word &source, const Word &sink, const SigSpec &term)
{
    const int width = GetSize(sink.output);
    if (source.cell == sink.cell || GetSize(source.output) < width ||
        term.extract(0, width) != source.output.extract(0, width))
        return false;

    dict<SigBit, size_t> occurrences;
    for (auto bit : term)
        ++occurrences[bit];
    for (auto bit : source.output) {
        if (graph.signal_outputs.count(bit))
            return false;
        const auto users = graph.signal_consumers.find(bit);
        if (users == graph.signal_consumers.end())
            continue;
        const auto count = occurrences.find(bit);
        if (count == occurrences.end() || users->second.size() != count->second)
            return false;
        for (const auto &user : users->second)
            if (user.cell != sink.cell)
                return false;
    }
    return true;
}

void lower_module(Design *design, Module *module, Counts &counts)
{
    ModWalker graph(design, module);
    // Visibility also puts keep-attributed wires in signal_outputs.
    xls_share::Visibility proof(graph);
    std::vector<Word> words;
    dict<SigBit, size_t> sources;
    for (auto cell : module->selected_cells())
        if (auto word = word_from_cell(graph, cell, counts)) {
            if (word->kind != Kind::Sum)
                sources[word->output[0]] = words.size();
            words.push_back(std::move(*word));
        }
    if (sources.empty())
        return;

    // Edges form a forest on combinational inputs: each producer has at
    // most one eligible consumer term and each edge preserves the low W bits.
    std::vector<size_t> ready;
    for (size_t i = 0; i < words.size(); ++i) {
        auto &word = words[i];
        if (word.kind != Kind::ProductRows)
            for (auto &term : word.terms) {
                const auto &a = term.value.in_a;
                if (!term.value.in_b.empty() || GetSize(a) < GetSize(word.output))
                    continue;
                auto found = sources.find(a[0]);
                if (found == sources.end())
                    continue;
                auto &source = words[found->second];
                if (source.consumer || !compatible(graph, source, word, a))
                    continue;
                term.source = found->second;
                source.consumer = i;
                ++word.pending;
            }
        if (word.pending == 0)
            ready.push_back(i);
    }

    pool<SigBit> binary_outputs;
    std::vector<size_t> roots;
    auto defined = [&](const SigSpec &input) {
        for (auto bit : input)
            if (!binary_outputs.count(bit) && !proof.defined_bit(bit))
                return false;
        return true;
    };
    for (size_t index = 0; index < ready.size(); ++index) {
        const size_t i = ready[index];
        auto &word = words[i];
        if (word.kind != Kind::Sum || std::any_of(word.terms.begin(), word.terms.end(),
                [](const Term &term) { return term.source.has_value(); })) {
            word.defined = std::all_of(word.terms.begin(), word.terms.end(), [&](const Term &term) {
                return defined(term.value.in_a) && defined(term.value.in_b);
            });
        }
        if (word.defined) {
            for (auto bit : word.output)
                binary_outputs.insert(bit);
            if (word.kind == Kind::Macc)
                roots.push_back(i);
            for (auto &term : word.terms)
                if (term.source && words[*term.source].defined) {
                    auto &source = words[*term.source];
                    source.absorbed = true;
                    counts.fused_macc += source.kind == Kind::Macc;
                    counts.fused_rows += source.kind == Kind::ProductRows;
                    if (word.kind == Kind::Sum && (roots.empty() || roots.back() != i))
                        roots.push_back(i);
                }
        }
        if (word.consumer && --words[*word.consumer].pending == 0)
            ready.push_back(*word.consumer);
    }

    if (roots.empty())
        return;

    auto is_product_result = [&](const SigSpec &operand, int width, bool sign) {
        if (operand.empty())
            return false;
        auto entry = sources.find(operand[0]);
        if (entry == sources.end())
            return false;
        const auto &source = words[entry->second];
        const int bits = std::min(effective_width(operand, sign), width);
        if (GetSize(source.output) < bits || operand.extract(0, bits) != source.output.extract(0, bits))
            return false;
        return source.kind == Kind::ProductRows ||
               std::any_of(source.terms.begin(), source.terms.end(), [](const Term &term) {
                   return !term.value.in_b.empty();
               });
    };
    Gates gates(module, graph, counts);
    for (const auto i : roots) {
        const auto &root = words[i];
        if (root.absorbed)
            continue;
        const int width = GetSize(root.output);
        Heap heap(gates, width);
        std::vector<std::pair<size_t, bool>> stack{{i, false}};
        while (!stack.empty()) {
            const auto [index, negate] = stack.back();
            stack.pop_back();
            const auto &word = words[index];
            for (const auto &term : word.terms) {
                if (term.source && words[*term.source].absorbed) {
                    stack.emplace_back(*term.source, negate ^ term.value.do_subtract);
                    continue;
                }
                const auto &v = term.value;
                const bool intermediate = !v.in_b.empty() &&
                    (is_product_result(v.in_a, width, v.is_signed) ||
                     is_product_result(v.in_b, width, v.is_signed));
                heap.append(v, negate, intermediate);
            }
        }
        heap.close(root.cell);
        ++counts.regions;
    }
    for (const auto &word : words)
        if (word.absorbed || (word.kind == Kind::Macc && word.defined))
            counts.accepted += word.kind == Kind::Macc;
    for (const auto i : roots)
        if (!words[i].absorbed)
            module->remove(words[i].cell);
    for (const auto &word : words)
        if (word.absorbed)
            module->remove(word.cell);
    dadda::remember(design, module, gates.endpoints);
}

struct HeapRegionsPass : Pass {
    HeapRegionsPass() : Pass("heap_regions", "lower compatible multiply-accumulate regions to shared Dadda bit heaps") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        log_header(design, "Executing HEAP_REGIONS pass.\n");
        const auto start = std::chrono::steady_clock::now();
        Counts counts;
        for (auto module : design->selected_modules())
            lower_module(design, module, counts);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        log("HEAP_REGIONS maccs=%d accepted=%d skipped=%d regions=%d fused_macc=%d fused_rows=%d "
            "addends=%d products=%d and_reuse=%d not_reuse=%d fa_reuse=%d ha_reuse=%d seconds=%.9f\n",
            counts.maccs, counts.accepted, counts.maccs - counts.accepted, counts.regions,
            counts.fused_macc, counts.fused_rows, counts.addends, counts.products,
            counts.and_reuse, counts.not_reuse, counts.fa_reuse, counts.ha_reuse, seconds);
        log("HEAP_REGION_SHAPES words=%d signed_products=%d mixed_width_products=%d intermediate_products=%d\n",
            counts.regions + counts.fused_macc + counts.fused_rows,
            counts.signed_products, counts.mixed_width_products, counts.intermediate_products);
    }
} HeapRegionsPass;

PRIVATE_NAMESPACE_END
