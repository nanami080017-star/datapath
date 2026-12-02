#include "kernel/macc.h"
#include "../../current/visibility.h"
#include "../../sixth_plugins/compressor_endpoints.h"
#if defined(AUTO_COLUMNS_CHOICES) || defined(AUTO_SIGNED_DIGITS)
#include "../../current/liberty_cover.h"
#endif
#ifdef AUTO_SIGNED_DIGITS
#include <deque>
#include <map>
#endif
#ifdef AUTO_COLUMNS_CUT
#include <boost/graph/adjacency_list.hpp>
#include <boost/graph/push_relabel_max_flow.hpp>
#include <iterator>
#endif
#ifdef AUTO_COLUMNS_DEFINED
#include "defined_inputs.h"
#endif

#ifdef AUTO_RECODED_COLUMNS
#include "../multiply/mixed_rows.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <set>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Pair = std::array<SigBit, 2>;
using Triple = std::array<SigBit, 3>;
using Dots = std::set<SigBit>;
#if defined(AUTO_RECODED_COLUMNS)
constexpr auto columns_command = "auto_recoded_columns";
constexpr auto marker = "AUTO_RECODED_COLUMNS";
#elif defined(AUTO_SIGNED_DIGITS)
constexpr auto columns_command = "auto_signed_digits";
constexpr auto marker = "AUTO_SIGNED_DIGITS";
#elif defined(AUTO_MATRIX_GUARDS)
constexpr auto columns_command = "auto_matrix_guards";
constexpr auto marker = "AUTO_MATRIX_GUARDS";
#elif defined(AUTO_COLUMNS_CUT)
constexpr auto columns_command = "auto_columns_cut";
constexpr auto marker = "AUTO_COLUMNS_CUT";
#elif defined(AUTO_COLUMNS_CHOICES)
constexpr auto columns_command = "auto_columns_choices";
constexpr auto marker = "AUTO_COLUMNS_CHOICES";
#elif defined(AUTO_COLUMNS_DEFINED) && defined(AUTO_COLUMNS_SIGNED)
constexpr auto columns_command = "auto_columns_signed_defined";
constexpr auto marker = "AUTO_COLUMNS_SIGNED_DEFINED";
#elif defined(AUTO_COLUMNS_DEFINED)
constexpr auto columns_command = "auto_columns_defined";
constexpr auto marker = "AUTO_COLUMNS_DEFINED";
#elif defined(AUTO_COLUMNS_SIGNED)
constexpr auto columns_command = "auto_columns_signed";
constexpr auto marker = "AUTO_COLUMNS_SIGNED";
#else
constexpr auto columns_command = "auto_columns";
constexpr auto marker = "AUTO_COLUMNS";
#endif

struct Counts {
    int macc = 0, accepted = 0, addends = 0, products = 0, bits = 0, truncated = 0;
    int full = 0, half = 0, folded = 0, max_height = 0, top_xor = 0;
    int fa_new = 0, ha_new = 0, fa_reuse = 0, ha_reuse = 0, literal = 0;
#ifdef AUTO_RECODED_COLUMNS
    int recoded_considered = 0, recoded_candidates = 0, recoded_job_candidates = 0;
    int recoded_jobs = 0, recoded_standalone = 0, recoded_fused = 0, recoded_fused_addends = 0;
    int recoded_products = 0, recoded_swapped = 0, recoded_booth = 0, recoded_bit_rows = 0;
    int recoded_shared_gates = 0, recoded_shared_reads = 0;
    xls_share::liberty_cover::Area recoded_base_u = 0, recoded_trial_u = 0, recoded_picked_u = 0;
    double recoded_s = 0;
#endif
#ifdef AUTO_COLUMNS_DEFINED
    columns_defined::Stats inputs;
#endif
#ifdef AUTO_COLUMNS_SIGNED
    int signed_jobs = 0, cancelled_dots = 0, negative_triples = 0, normalized_negative = 0;
#endif
#if defined(AUTO_COLUMNS_CHOICES) || defined(AUTO_SIGNED_DIGITS)
    int choice_bits = 0, choice_signed_bits = 0, choice_mixed_jobs = 0, choice_single_pin = 0;
    std::size_t choice_generated = 0, choice_kept = 0;
    xls_share::liberty_cover::Area choice_plain_u = 0, choice_signed_u = 0, choice_picked_u = 0;
    double choice_s = 0;
#endif
#ifdef AUTO_SIGNED_DIGITS
    int digits_candidates = 0, digits_selected = 0;
    xls_share::liberty_cover::Area digits_estimate_u = 0, digits_covered_u = 0;
    double digits_s = 0;
#endif
#ifdef AUTO_COLUMNS_CUT
    int cut_modules = 0, cut_proven = 0;
    xls_share::liberty_cover::Area cut_local_u = 0, cut_lower_u = 0, cut_feasible_u = 0;
    double cut_s = 0;
#endif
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
    Counts &counts;
    dict<SigBit, SigBit> nots;
    dict<Pair, SigBit> ands, xors, ors;
    dict<Triple, dadda::Endpoints> adders;
    dict<SigBit, std::vector<Triple>> full_by_first;
    std::vector<dadda::Endpoints> endpoints;

    Gates(const ModWalker &graph, Counts &counts) : module(graph.module), counts(counts)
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
        ++(half ? counts.half : counts.full);
        if (a == State::S1)
            std::swap(a, c);
        else if (b == State::S1)
            std::swap(b, c);
        if (c == State::S1) {
            ++counts.literal;
            const auto sum = parity(a, b);
            return {{invert(sum), half ? sum : either(a, b)}, false};
        }
        const auto k = key(a, b, c);
        const auto found = adders.find(k);
        if (found != adders.end()) {
            ++(half ? counts.ha_reuse : counts.fa_reuse);
            return {{found->second[dadda::SUM], found->second[dadda::CARRY]}, false};
        }
        const SigBit sum(module->addWire(NEW_ID)), carry(module->addWire(NEW_ID));
        module->addFa(NEW_ID, a, b, c, carry, sum);
        ++(half ? counts.ha_new : counts.fa_new);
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
            ++gates.counts.folded;
        }
    }

    void add_word(SigSpec bits, bool sign, bool subtract)
    {
        const int width = GetSize(heap);
        if (sign || subtract)
            bits.extend_u0(width, sign);
        if (subtract)
            add(State::S1, 0);
        const int end = std::min(width, GetSize(bits));
        for (int i = 0; i < end; ++i)
            add(subtract ? gates.invert(bits[i]) : bits[i], i);
    }

    void append(Macc::term_t term)
    {
        if (term.in_b.empty()) {
            ++gates.counts.addends;
            add_word(std::move(term.in_a), term.is_signed, term.do_subtract);
            return;
        }
        ++gates.counts.products;
        auto &a = term.in_a, &b = term.in_b;
        if (GetSize(a) < GetSize(b))
            std::swap(a, b);
        const int width = GetSize(heap);
        const int rows = std::min(width, GetSize(b));
        if (term.is_signed)
            a.extend_u0(width, true);
        // Preserve the partial-product row order and sign correction. The row
        // index supplies the shift and the observed width bounds its live dots.
        for (int i = 0; i < rows; ++i) {
            const auto factor = b[i];
            const int end = std::min(GetSize(a), width - i);
            const bool sign_row = term.is_signed && i + 1 == rows;
            if (sign_row)
                for (int j = 0; j < end; ++j)
                    a[j] = gates.invert(a[j]);
            if (term.do_subtract) {
                // Emit products before their inversions, including the
                // correction for the zero padding at either end of the row.
                SigSpec row(State::S0, i);
                for (int j = 0; j < end; ++j)
                    row.append(gates.product(a[j], factor));
                add_word(std::move(row), false, true);
            } else {
                for (int j = 0; j < end; ++j)
                    add(gates.product(a[j], factor), i + j);
            }
            if (sign_row)
                add_word({factor, SigSpec(0, i)}, false, term.do_subtract);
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

    void close(const Job &job, SigSpec *observations = nullptr)
    {
        const int width = GetSize(heap);
        for (int col = 0; col < width; ++col) {
            auto &dots = heap[col];
            gates.counts.max_height = std::max(gates.counts.max_height, GetSize(dots));
            SigBit sum = State::S0;
            if (col + 1 == width) {
                gates.counts.top_xor += std::max(0, GetSize(dots) - 1);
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
            if (job.observed[col]) {
                if (observations)
                    observations->append(sum);
                else
                    gates.module->connect(job.output[col], sum);
            }
        }
    }
};

#ifdef AUTO_COLUMNS_SIGNED
#include "signed_columns.h"
#endif
#if defined(AUTO_COLUMNS_CHOICES) || defined(AUTO_SIGNED_DIGITS)
#include "choices.h"
#endif
#ifdef AUTO_SIGNED_DIGITS
#include "signed_digits.h"
#endif
#ifdef AUTO_RECODED_COLUMNS
#include "recoded_columns.h"
#endif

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
#ifdef AUTO_COLUMNS_DEFINED
    columns_defined::Proof proof(graph, counts.inputs);
#else
    xls_share::Visibility proof(graph);
#endif
    auto prepare_input = [&](SigSpec &word) {
        graph.sigmap.apply(word);
#ifdef AUTO_COLUMNS_DEFINED
        return proof.defined_word(word);
#else
        return std::all_of(word.begin(), word.end(), [&](SigBit bit) {
            return proof.defined_bit(bit).has_value();
        });
#endif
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
#ifdef AUTO_COLUMNS_DEFINED
        proof.begin_macc();
#endif
        bool binary = true;
        for (auto &term : job.arithmetic.terms) {
            if (!prepare_input(term.in_a) || !prepare_input(term.in_b)) {
                binary = false;
                break;
            }
        }
#ifdef AUTO_COLUMNS_DEFINED
        proof.finish_macc(binary);
#endif
        if (binary)
            jobs.push_back(std::move(job));
    }
    if (jobs.empty())
        return;
#ifdef AUTO_RECODED_COLUMNS
    if (recoded_columns::select(design, graph, jobs, counts))
        return;
#elif defined(AUTO_SIGNED_DIGITS)
    if (signed_digits::select(design, graph, jobs, counts))
        return;
#elif defined(AUTO_COLUMNS_CHOICES)
    if (choose_columns(design, graph, jobs, counts))
        return;
#endif

    Gates gates(graph, counts);
    for (auto &job : jobs) {
        const int width = GetSize(job.observed);
        counts.bits += width;
        counts.truncated += GetSize(job.output) - width;
        ++counts.accepted;
        Columns columns(gates, width);
#ifdef AUTO_COLUMNS_SIGNED
        const auto &terms = job.arithmetic.terms;
        if (std::any_of(terms.begin(), terms.end(), [](const auto &term) { return term.do_subtract || term.is_signed; })) {
            ++counts.signed_jobs;
            SignedColumns signed_heap(columns);
            for (const auto &term : terms)
                signed_heap.append(term);
            signed_heap.close(job);
        } else
#endif
        {
            for (auto &term : job.arithmetic.terms)
                columns.append(std::move(term));
            columns.close(job);
        }
        module->remove(job.cell);
    }
    dadda::remember(design, module, gates.endpoints);
}

struct AutoColumns : Pass {
    AutoColumns() : Pass(columns_command, "compress independent residual MACCs directly to their binary output") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        const auto start = std::chrono::steady_clock::now();
        Counts counts;
        for (auto *module : design->selected_modules())
            process(design, module, counts);
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
        log("%s macc=%d accepted=%d addends=%d products=%d bits=%d truncated_bits=%d "
            "full=%d half=%d fa_new=%d ha_new=%d fa_reuse=%d ha_reuse=%d literal=%d "
            "folded=%d top_xor=%d max_height=%d runtime_s=%.9f peak_kib=%ld",
            marker, counts.macc, counts.accepted, counts.addends, counts.products, counts.bits, counts.truncated,
            counts.full, counts.half, counts.fa_new, counts.ha_new, counts.fa_reuse, counts.ha_reuse,
            counts.literal, counts.folded, counts.top_xor, counts.max_height, elapsed, usage.ru_maxrss);
#ifdef AUTO_COLUMNS_DEFINED
        const auto &p = counts.inputs;
        log(" structural_macc=%d fallback_macc=%d rejected_inputs=%d structural_bits=%d fallback_bits=%d "
            "fallback_defined=%d structural_cells=%d upstream_maccs=%d depth_ge_2=%d depth_ge_3=%d max_depth=%d "
            "structural_s=%.9f fallback_s=%.9f",
            p.structural_macc, p.fallback_macc, p.rejected_inputs, p.structural_bits, p.fallback_bits,
            p.fallback_defined, p.structural_cells, p.upstream_maccs, p.depth_ge_2, p.depth_ge_3, p.max_depth,
            p.structural_s, p.fallback_s);
#ifdef AUTO_MATRIX_GUARDS
        log(" symbolic_pmux=%d proved_pmux=%d symbolic_s=%.9f",
            p.symbolic_pmux, p.proved_pmux, p.symbolic_s);
#endif
#endif
#ifdef AUTO_COLUMNS_SIGNED
        log(" signed_jobs=%d cancelled_dots=%d negative_triples=%d normalized_negative=%d",
            counts.signed_jobs, counts.cancelled_dots, counts.negative_triples, counts.normalized_negative);
#endif
#ifdef AUTO_RECODED_COLUMNS
        log(" recoded_considered=%d recoded_candidates=%d recoded_job_candidates=%d "
            "recoded_jobs=%d recoded_standalone=%d recoded_fused=%d recoded_fused_addends=%d "
            "recoded_products=%d recoded_swapped=%d booth_digits=%d bit_rows=%d "
            "recoded_shared_gates=%d recoded_shared_reads=%d "
            "recoded_base_u=%lld recoded_trial_u=%lld recoded_picked_u=%lld recoded_s=%.9f",
            counts.recoded_considered, counts.recoded_candidates, counts.recoded_job_candidates,
            counts.recoded_jobs, counts.recoded_standalone, counts.recoded_fused, counts.recoded_fused_addends,
            counts.recoded_products, counts.recoded_swapped, counts.recoded_booth, counts.recoded_bit_rows,
            counts.recoded_shared_gates, counts.recoded_shared_reads,
            static_cast<long long>(counts.recoded_base_u), static_cast<long long>(counts.recoded_trial_u),
            static_cast<long long>(counts.recoded_picked_u), counts.recoded_s);
#elif defined(AUTO_SIGNED_DIGITS)
        log(" digits_candidates=%d digits_selected=%d digits_estimate_u=%lld digits_covered_u=%lld digits_s=%.9f",
            counts.digits_candidates, counts.digits_selected, static_cast<long long>(counts.digits_estimate_u),
            static_cast<long long>(counts.digits_covered_u), counts.digits_s);
#elif defined(AUTO_COLUMNS_CHOICES)
        log(" choice_bits=%d choice_signed_bits=%d choice_mixed_jobs=%d choice_single_pin=%d "
            "choice_generated=%zu choice_kept=%zu choice_plain_u=%lld choice_signed_u=%lld choice_picked_u=%lld "
            "choice_s=%.9f",
            counts.choice_bits, counts.choice_signed_bits, counts.choice_mixed_jobs, counts.choice_single_pin,
            counts.choice_generated, counts.choice_kept, static_cast<long long>(counts.choice_plain_u),
            static_cast<long long>(counts.choice_signed_u), static_cast<long long>(counts.choice_picked_u),
            counts.choice_s);
#endif
#ifdef AUTO_COLUMNS_CUT
        log(" cut_modules=%d cut_proven=%d cut_local_u=%lld cut_lower_u=%lld cut_feasible_u=%lld cut_s=%.9f",
            counts.cut_modules, counts.cut_proven, static_cast<long long>(counts.cut_local_u),
            static_cast<long long>(counts.cut_lower_u), static_cast<long long>(counts.cut_feasible_u), counts.cut_s);
#endif
        log("\n");
    }
} AutoColumns;

PRIVATE_NAMESPACE_END
