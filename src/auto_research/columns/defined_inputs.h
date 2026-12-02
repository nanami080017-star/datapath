#pragma once

#include "../../current/visibility.h"
#ifdef AUTO_MATRIX_GUARDS
#include "../../matrix_decomp/guards.h"
#endif

#include <bit>
#include <chrono>

namespace columns_defined {

USING_YOSYS_NAMESPACE

struct Stats {
    int structural_bits = 0, fallback_bits = 0, fallback_defined = 0;
    int structural_cells = 0, upstream_maccs = 0;
    int structural_macc = 0, fallback_macc = 0, rejected_inputs = 0;
    int depth_ge_2 = 0, depth_ge_3 = 0, max_depth = 0;
    double structural_s = 0, fallback_s = 0;
#ifdef AUTO_MATRIX_GUARDS
    int symbolic_pmux = 0, proved_pmux = 0;
    double symbolic_s = 0;
#endif
};

inline bool total_operator(IdString type)
{
    // The same two-state domain used by Booth and auto_multiply, excluding
    // operations whose well-defined inputs can still produce X or Z.
    return type.in(ID($buf), ID($not), ID($pos), ID($neg), ID($and), ID($or), ID($xor), ID($xnor),
                   ID($logic_not), ID($logic_and), ID($logic_or), ID($reduce_and), ID($reduce_or),
                   ID($reduce_xor), ID($reduce_xnor), ID($reduce_bool), ID($lt), ID($le), ID($eq),
                   ID($ne), ID($eqx), ID($nex), ID($ge), ID($gt), ID($shl), ID($shr), ID($sshl),
                   ID($sshr), ID($shift), ID($add), ID($sub), ID($mul), ID($macc), ID($macc_v2),
                   ID($alu), ID($fa), ID($lcu), ID($slice), ID($concat), ID($_BUF_), ID($_NOT_),
                   ID($_AND_), ID($_OR_), ID($_NAND_), ID($_NOR_), ID($_XOR_), ID($_XNOR_),
                   ID($_ANDNOT_), ID($_ORNOT_), ID($_AOI3_), ID($_OAI3_), ID($_AOI4_), ID($_OAI4_));
}

struct Proof {
    using Clock = std::chrono::steady_clock;
    ModWalker &graph;
    Stats &stats;
    xls_share::Visibility fallback;
    dict<Cell *, std::optional<int>> known;
#ifdef AUTO_MATRIX_GUARDS
    matrix::Guards guards{graph};
#endif
    int input_depth = 0;
    bool used_fallback = false;

    Proof(ModWalker &graph, Stats &stats) : graph(graph), stats(stats), fallback(graph) {}

    void begin_macc()
    {
        input_depth = 0;
        used_fallback = false;
    }

    void finish_macc(bool accepted)
    {
        if (!accepted) {
            ++stats.rejected_inputs;
        } else if (used_fallback) {
            ++stats.fallback_macc;
        } else {
            ++stats.structural_macc;
            const int depth = input_depth + 1;
            stats.depth_ge_2 += depth >= 2;
            stats.depth_ge_3 += depth >= 3;
            stats.max_depth = std::max(stats.max_depth, depth);
        }
    }

    bool defined_word(const SigSpec &word)
    {
        if (word.empty())
            return true;

        const auto start = Clock::now();
        auto fallback_time = Clock::duration::zero();
        bool valid = true;
        for (auto bit : word) {
            if (const auto result = depth(bit)) {
                ++stats.structural_bits;
                input_depth = std::max(input_depth, *result);
                continue;
            }
            used_fallback = true;
            ++stats.fallback_bits;
            const auto fallback_start = Clock::now();
            valid = fallback.defined_bit(bit).has_value();
            fallback_time += Clock::now() - fallback_start;
            stats.fallback_defined += valid;
            if (!valid)
                break;
        }
        stats.structural_s += std::chrono::duration<double>(Clock::now() - start - fallback_time).count();
        stats.fallback_s += std::chrono::duration<double>(fallback_time).count();
        return valid;
    }

private:
    std::optional<int> word_depth(const SigSpec &word)
    {
        int result = 0;
        for (auto bit : word) {
            const auto input = depth(bit);
            if (!input)
                return std::nullopt;
            result = std::max(result, *input);
        }
        return result;
    }

    auto predicate(SigBit bit) -> std::pair<SigSpec, Const>
    {
        const auto driver = graph.signal_drivers.find(bit);
        if (driver != graph.signal_drivers.end() && GetSize(driver->second) == 1) {
            Cell *cell = driver->second.begin()->cell;
            if (cell->type.in(ID($eq), ID($eqx), ID($logic_not), ID($_NOT_), ID($not)) &&
                GetSize(cell->getPort(ID::Y)) == 1) {
                auto a = graph.sigmap(cell->getPort(ID::A));
                if (cell->type == ID($logic_not) ||
                    (cell->type.in(ID($_NOT_), ID($not)) && GetSize(a) == 1))
                    return {a, Const(0, GetSize(a))};
                if (cell->type.in(ID($eq), ID($eqx))) {
                    auto b = graph.sigmap(cell->getPort(ID::B));
                    if (!b.is_fully_const())
                        std::swap(a, b);
                    if (b.is_fully_const() && b.is_fully_def()) {
                        const auto width = std::max(GetSize(a), GetSize(b));
                        const bool sign = cell->getParam(ID::A_SIGNED).as_bool() &&
                                          cell->getParam(ID::B_SIGNED).as_bool();
                        a.extend_u0(width, sign);
                        b.extend_u0(width, sign);
                        return {a, b.as_const()};
                    }
                }
            }
        }
        return {SigSpec(bit), Const(1, 1)};
    }

    bool simple_disjoint_controls(const SigSpec &select)
    {
        SigSpec common;
        pool<Const> cases;
        int active = 0;
        for (auto bit : select)
            active += bit != State::S0;
        if (active < 2)
            return true;
        for (auto bit : select) {
            if (bit == State::S0)
                continue;
            if (bit == State::S1)
                return false;
            auto [word, value] = predicate(bit);
            if (cases.empty())
                common = word;
            if (word != common || !cases.insert(value).second)
                return false;
        }
        return true;
    }

    bool disjoint_controls(const SigSpec &select)
    {
        if (simple_disjoint_controls(select))
            return true;
#ifdef AUTO_MATRIX_GUARDS
        // The BDD high mask is a superset of states possibly selecting this
        // arm. Pairwise-disjoint high masks suffice. cell_depth separately
        // requires defined selector bits and data, including the default.
        const auto start = Clock::now();
        ++stats.symbolic_pmux;
        int occupied = 0;
        for (auto bit : select) {
            const int high = guards.predicate(bit).second;
            if (guards.bdd.overlaps(occupied, high)) {
                stats.symbolic_s += std::chrono::duration<double>(Clock::now() - start).count();
                return false;
            }
            occupied = guards.bdd.either(occupied, high);
        }
        ++stats.proved_pmux;
        stats.symbolic_s += std::chrono::duration<double>(Clock::now() - start).count();
        return true;
#else
        return false;
#endif
    }

    std::optional<int> cell_depth(Cell *cell)
    {
        const auto type = cell->type;
        const bool mux = type.in(ID($mux), ID($_MUX_), ID($_NMUX_));
        const bool parallel = type == ID($pmux);
        const bool bitwise = type == ID($bwmux);
        const bool binary = type == ID($bmux);
        if (!mux && !parallel && !bitwise && !binary && !total_operator(type))
            return std::nullopt;

        if (mux || parallel || bitwise || binary) {
            const auto select = graph.sigmap(cell->getPort(ID::S));
            const int width = GetSize(cell->getPort(ID::Y));
            const int a_width = GetSize(cell->getPort(ID::A));
            if (width == 0)
                return std::nullopt;
            if (binary) {
                const unsigned rows = a_width / width;
                if (a_width % width != 0 || !std::has_single_bit(rows) ||
                    std::countr_zero(rows) != GetSize(select))
                    return std::nullopt;
            } else {
                const int b_width = GetSize(cell->getPort(ID::B));
                if (a_width != width || b_width != (parallel ? int64_t(width) * GetSize(select) : width))
                    return std::nullopt;
                if (mux) {
                    if (GetSize(select) != 1)
                        return std::nullopt;
                    // Only a proven constant select can omit a data branch.
                    if (select[0] == State::S0 || select[0] == State::S1)
                        return word_depth(graph.sigmap(cell->getPort(select[0] == State::S1 ? ID::B : ID::A)));
                }
                if (bitwise && GetSize(select) != width)
                    return std::nullopt;
                if (parallel && !disjoint_controls(select))
                    return std::nullopt;
            }
        }

        int result = 0;
        for (const auto &[name, value] : cell->connections()) {
            if (!cell->input(name))
                continue;
            const auto input = word_depth(graph.sigmap(value));
            if (!input)
                return std::nullopt;
            result = std::max(result, *input);
        }
        return result;
    }

    std::optional<int> depth(SigBit bit)
    {
        if (!bit.wire)
            return bit == State::S0 || bit == State::S1 ? std::optional<int>(0) : std::nullopt;

        const auto driver = graph.signal_drivers.find(bit);
        if (graph.signal_inputs.count(bit))
            return driver == graph.signal_drivers.end() ? std::optional<int>(0) : std::nullopt;
        if (driver == graph.signal_drivers.end() || GetSize(driver->second) != 1)
            return std::nullopt;

        Cell *cell = driver->second.begin()->cell;
        const auto [entry, fresh] = known.emplace(cell, std::nullopt);
        if (!fresh)
            return entry->second;
        // All recursive queries use the unchanged input DAG. Inserting the
        // pending result first also rules out cyclic structural proofs.
        auto result = cell_depth(cell);
        if (result) {
            ++stats.structural_cells;
            if (cell->type.in(ID($macc), ID($macc_v2))) {
                ++stats.upstream_maccs;
                ++*result;
            }
        }
        known[cell] = result;
        return result;
    }
};

} // namespace columns_defined
