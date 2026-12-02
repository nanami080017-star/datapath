#include "kernel/macc.h"
#include "../protection/compressor_endpoints.h"
#include "defined_inputs.h"

#include <algorithm>
#include <array>
#include <optional>
#include <set>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Pair = std::array<SigBit, 2>;
using Triple = std::array<SigBit, 3>;
using Dots = std::set<SigBit>;

struct Counts {
    int macc = 0, accepted = 0, addends = 0, products = 0;
};

bool unique_driver(const ModWalker &graph, Cell *cell, IdString port, int offset, SigBit bit)
{
    const auto it = graph.signal_drivers.find(bit);
    return bit.wire && !graph.signal_inputs.count(bit) && it != graph.signal_drivers.end() &&
           GetSize(it->second) == 1 && it->second.count(ModWalker::PortBit(cell, port, offset));
}

Pair ordered_pair(SigBit a, SigBit b)
{
    if (b < a)
        std::swap(a, b);
    return {a, b};
}

struct Gates {
    Module *module;
    dict<SigBit, SigBit> nots;
    dict<Pair, SigBit> ands, xors, ors;
    dict<Triple, dadda::Endpoints> adders;
    dict<SigBit, std::vector<Triple>> full_by_first;
    std::vector<dadda::Endpoints> endpoints;

    explicit Gates(const ModWalker &graph) : module(graph.module)
    {
        for (auto *cell : module->cells()) {
            const auto type = cell->type;
            if (!type.in(ID($_NOT_), ID($_AND_), ID($_XOR_), ID($_OR_), ID($fa)))
                continue;
            const auto a = graph.sigmap(cell->getPort(ID::A));
            const auto y = graph.sigmap(cell->getPort(ID::Y));
            if (type == ID($_NOT_)) {
                if (unique_driver(graph, cell, ID::Y, 0, y[0]))
                    nots.emplace(a[0], y[0]);
                continue;
            }
            const auto b = graph.sigmap(cell->getPort(ID::B));
            if (type != ID($fa)) {
                if (unique_driver(graph, cell, ID::Y, 0, y[0])) {
                    auto &index = type == ID($_AND_) ? ands : type == ID($_XOR_) ? xors : ors;
                    index.emplace(ordered_pair(a[0], b[0]), y[0]);
                }
                continue;
            }
            const auto c = graph.sigmap(cell->getPort(ID::C));
            const auto carry = graph.sigmap(cell->getPort(ID::X));
            for (int i = 0; i < GetSize(y); ++i)
                if (unique_driver(graph, cell, ID::Y, i, y[i]) &&
                    unique_driver(graph, cell, ID::X, i, carry[i]))
                    remember(key(a[i], b[i], c[i]), {a[i], b[i], c[i], y[i], carry[i]});
        }
    }

    Triple key(SigBit a, SigBit b, SigBit c)
    {
        Triple inputs{a, b, c};
        std::sort(inputs.begin(), inputs.end());
        return inputs;
    }

    void remember(const Triple &inputs, const dadda::Endpoints &pins)
    {
        if (adders.emplace(inputs, pins).second &&
            std::all_of(inputs.begin(), inputs.end(), [](SigBit bit) { return bit.wire; }) &&
            std::adjacent_find(inputs.begin(), inputs.end()) == inputs.end())
            full_by_first[inputs.front()].push_back(inputs);
    }

    std::optional<Triple> shared_full(const Dots &dots)
    {
        for (auto bit : dots) {
            const auto it = full_by_first.find(bit);
            if (it != full_by_first.end())
                for (const auto &inputs : it->second)
                    if (dots.count(inputs[1]) && dots.count(inputs[2]))
                        return inputs;
        }
        return std::nullopt;
    }

    SigBit invert(SigBit a)
    {
        if (a == State::S0)
            return State::S1;
        if (a == State::S1)
            return State::S0;
        const auto it = nots.find(a);
        if (it != nots.end())
            return it->second;
        return nots[a] = module->NotGate(NEW_ID, a);
    }

    SigBit product(SigBit a, SigBit b)
    {
        if (a == State::S0 || b == State::S0)
            return State::S0;
        if (a == b || b == State::S1)
            return a;
        if (a == State::S1)
            return b;
        const auto k = ordered_pair(a, b);
        const auto it = ands.find(k);
        if (it != ands.end())
            return it->second;
        return ands[k] = module->AndGate(NEW_ID, a, b);
    }

    SigBit parity(SigBit a, SigBit b)
    {
        if (a == b)
            return State::S0;
        if (a == State::S0)
            return b;
        if (b == State::S0)
            return a;
        if (a == State::S1)
            return invert(b);
        if (b == State::S1)
            return invert(a);
        const auto k = ordered_pair(a, b);
        const auto it = xors.find(k);
        if (it != xors.end())
            return it->second;
        return xors[k] = module->XorGate(NEW_ID, a, b);
    }

    SigBit either(SigBit a, SigBit b)
    {
        const auto k = ordered_pair(a, b);
        const auto it = ors.find(k);
        if (it != ors.end())
            return it->second;
        return ors[k] = module->OrGate(NEW_ID, a, b);
    }

    struct Compression {
        Pair outputs;
        bool new_sum;
    };

    Compression compress(SigBit a, SigBit b, SigBit c)
    {
        const bool half = c == State::S0;
        if (a == State::S1)
            std::swap(a, c);
        else if (b == State::S1)
            std::swap(b, c);
        if (c == State::S1) {
            const auto sum = parity(a, b);
            return {{invert(sum), half ? sum : either(a, b)}, false};
        }
        const auto k = key(a, b, c);
        const auto found = adders.find(k);
        if (found != adders.end())
            return {{found->second[dadda::SUM], found->second[dadda::CARRY]}, false};
        const SigBit sum(module->addWire(NEW_ID)), carry(module->addWire(NEW_ID));
        module->addFa(NEW_ID, a, b, c, carry, sum);
        const dadda::Endpoints pins{a, b, c, sum, carry};
        remember(k, pins);
        endpoints.push_back(pins);
        return {{sum, carry}, true};
    }
};

struct Job {
    Cell *cell;
    Macc arithmetic;
    SigSpec output;
    std::vector<bool> observed;
};

struct Columns {
    Gates &gates;
    std::vector<Dots> heap;

    Columns(Gates &gates, int width) : gates(gates), heap(width) {}

    void add(SigBit bit, int col)
    {
        // A duplicate is already a carry at the next weight, including 1+1.
        while (col < GetSize(heap) && bit != State::S0) {
            auto [it, fresh] = heap[col].insert(bit);
            if (fresh)
                return;
            heap[col++].erase(it);
        }
    }

    void append(Macc::term_t term, Counts &counts)
    {
        const int width = GetSize(heap);
        if (term.in_b.empty()) {
            ++counts.addends;
            for (int i = 0; i < std::min(width, GetSize(term.in_a)); ++i)
                add(term.in_a[i], i);
            return;
        }
        ++counts.products;
        auto &a = term.in_a, &b = term.in_b;
        if (GetSize(a) < GetSize(b))
            std::swap(a, b);
        // Each row starts at its multiplier bit's weight.
        const int rows = std::min(width, GetSize(b));
        for (int i = 0; i < rows; ++i) {
            const auto factor = b[i];
            const int end = std::min(GetSize(a), width - i);
            for (int j = 0; j < end; ++j)
                add(gates.product(a[j], factor), i + j);
        }
    }

    Triple first_full(const Dots &dots)
    {
        // In an even-height column the mandatory HA can use the literal.
        const bool reserve_literal = dots.size() % 2 == 0;
        Triple picked;
        int n = 0;
        for (auto bit : dots) {
            if (reserve_literal && bit == State::S1)
                continue;
            picked[n++] = bit;
            if (n == GetSize(picked))
                break;
        }
        return picked;
    }

    Pair consume_full(Dots &dots, bool &search_reuse)
    {
        const auto reused = search_reuse ? gates.shared_full(dots) : std::nullopt;
        const auto [a, b, c] = reused ? *reused : first_full(dots);
        for (auto input : {a, b, c})
            dots.erase(input);
        const auto [outputs, new_sum] = gates.compress(a, b, c);
        // After a miss, a fresh sum cannot complete an existing triple.
        // The newly indexed triple uses the three dots just removed.
        search_reuse = reused.has_value() || (!new_sum && outputs[0].wire);
        return outputs;
    }

    void close(const Job &job)
    {
        const int width = GetSize(heap);
        for (int col = 0; col < width; ++col) {
            auto &dots = heap[col];
            SigBit sum = State::S0;
            if (col + 1 == width) {
                for (auto bit : dots)
                    sum = gates.parity(sum, bit);
            } else {
                // 2F+H=n-1. Full counters first minimize both F+H and
                // the number of inputs sent to the next column.
                bool search_reuse = true;
                while (GetSize(dots) >= 3) {
                    const auto [s, carry] = consume_full(dots, search_reuse);
                    add(s, col);
                    add(carry, col + 1);
                }
                if (GetSize(dots) == 2) {
                    const auto [s, carry] = gates.compress(*dots.begin(), *dots.rbegin(), State::S0).outputs;
                    sum = s;
                    add(carry, col + 1);
                } else if (!dots.empty()) {
                    sum = *dots.begin();
                }
            }
            if (job.observed[col])
                gates.module->connect(job.output[col], sum);
        }
    }
};

#include "signed_columns.h"

void process(Design *design, Module *module, Counts &counts)
{
    std::vector<Cell *> candidates;
    for (auto *cell : module->selected_cells())
        if (cell->type.in(ID($macc), ID($macc_v2))) {
            ++counts.macc;
            if (!cell->has_keep_attr())
                candidates.push_back(cell);
        }
    if (candidates.empty())
        return;

    ModWalker graph(design, module);
    columns_defined::Proof proof(graph);
    auto prepare_input = [&](SigSpec &word) {
        graph.sigmap.apply(word);
        return proof.defined_word(word);
    };
    std::vector<Job> jobs;
    for (auto *cell : candidates) {
        Job job{cell, {}, cell->getPort(ID::Y), {}};
        const auto canonical = graph.sigmap(job.output);
        bool sole = true;
        for (int i = 0; i < GetSize(canonical); ++i) {
            const auto bit = canonical[i];
            sole &= unique_driver(graph, cell, ID::Y, i, bit);
            job.observed.push_back(graph.signal_outputs.count(bit) || graph.signal_consumers.count(bit));
        }
        if (!sole)
            continue;
        while (!job.observed.empty() && !job.observed.back())
            job.observed.pop_back();
        if (job.observed.empty())
            continue;

        job.arithmetic.from_cell(cell);
        bool binary = true;
        for (auto &term : job.arithmetic.terms) {
            if (!prepare_input(term.in_a) || !prepare_input(term.in_b)) {
                binary = false;
                break;
            }
        }
        if (binary)
            jobs.push_back(std::move(job));
    }
    if (jobs.empty())
        return;

    Gates gates(graph);
    for (auto &job : jobs) {
        const int width = GetSize(job.observed);
        ++counts.accepted;
        Columns columns(gates, width);
        const auto &terms = job.arithmetic.terms;
        if (std::any_of(terms.begin(), terms.end(), [](const auto &term) { return term.do_subtract || term.is_signed; })) {
            SignedColumns signed_heap(columns);
            for (const auto &term : terms)
                signed_heap.append(term, counts);
            signed_heap.close(job);
        } else {
            for (auto &term : job.arithmetic.terms)
                columns.append(std::move(term), counts);
            columns.close(job);
        }
        module->remove(job.cell);
    }
    dadda::remember(design, module, gates.endpoints);
}

struct AutoColumns : Pass {
    AutoColumns() : Pass("auto_matrix_guards", "compress independent residual MACCs directly to their binary output") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        Counts counts;
        for (auto *module : design->selected_modules())
            process(design, module, counts);
        log("AUTO_MATRIX_GUARDS macc=%d accepted=%d addends=%d products=%d\n",
            counts.macc, counts.accepted, counts.addends, counts.products);
    }
} AutoColumns;

PRIVATE_NAMESPACE_END
