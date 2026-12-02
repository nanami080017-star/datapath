#pragma once

#include "../shared/visibility.h"
#include "guards.h"

#include <bit>

namespace columns_defined {

USING_YOSYS_NAMESPACE

inline bool total_operator(IdString type)
{
    // Well-defined inputs must produce a well-defined output.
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
    ModWalker &graph;
    xls_share::Visibility fallback;
    matrix::Guards guards{graph};
    dict<Cell *, bool> known;

    explicit Proof(ModWalker &graph) : graph(graph), fallback(graph) {}

    bool defined_word(const SigSpec &word)
    {
        for (auto bit : word)
            if (!structurally_defined(bit) && !fallback.defined_bit(bit).has_value())
                return false;
        return true;
    }

private:
    bool structurally_defined(const SigSpec &word)
    {
        for (auto bit : word)
            if (!structurally_defined(bit))
                return false;
        return true;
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
        // The high masks bound all states in which each arm can be selected.
        // Cell definedness separately requires defined selectors and data.
        int occupied = 0;
        for (auto bit : select) {
            const int high = guards.predicate(bit).second;
            if (guards.bdd.overlaps(occupied, high))
                return false;
            occupied = guards.bdd.either(occupied, high);
        }
        return true;
    }

    bool structurally_defined(Cell *cell)
    {
        const auto type = cell->type;
        const bool mux = type.in(ID($mux), ID($_MUX_), ID($_NMUX_));
        const bool parallel = type == ID($pmux);
        const bool bitwise = type == ID($bwmux);
        const bool binary = type == ID($bmux);
        if (!mux && !parallel && !bitwise && !binary && !total_operator(type))
            return false;

        if (mux || parallel || bitwise || binary) {
            const auto select = graph.sigmap(cell->getPort(ID::S));
            const int width = GetSize(cell->getPort(ID::Y));
            const int a_width = GetSize(cell->getPort(ID::A));
            if (width == 0)
                return false;
            if (binary) {
                const unsigned rows = a_width / width;
                if (a_width % width != 0 || !std::has_single_bit(rows) ||
                    std::countr_zero(rows) != GetSize(select))
                    return false;
            } else {
                const int b_width = GetSize(cell->getPort(ID::B));
                if (a_width != width || b_width != (parallel ? int64_t(width) * GetSize(select) : width))
                    return false;
                if (mux) {
                    if (GetSize(select) != 1)
                        return false;
                    // Only a proven constant select can omit a data branch.
                    if (select[0] == State::S0 || select[0] == State::S1)
                        return structurally_defined(graph.sigmap(cell->getPort(select[0] == State::S1 ? ID::B : ID::A)));
                }
                if (bitwise && GetSize(select) != width)
                    return false;
                if (parallel && !disjoint_controls(select))
                    return false;
            }
        }

        for (const auto &[name, value] : cell->connections())
            if (cell->input(name) && !structurally_defined(graph.sigmap(value)))
                return false;
        return true;
    }

    bool structurally_defined(SigBit bit)
    {
        if (!bit.wire)
            return bit == State::S0 || bit == State::S1;

        const auto driver = graph.signal_drivers.find(bit);
        if (graph.signal_inputs.count(bit))
            return driver == graph.signal_drivers.end();
        if (driver == graph.signal_drivers.end() || GetSize(driver->second) != 1)
            return false;

        Cell *cell = driver->second.begin()->cell;
        const auto [entry, fresh] = known.emplace(cell, false);
        if (!fresh)
            return entry->second;
        // All recursive queries use the unchanged input DAG. The pending
        // entry also rules out cyclic structural proofs.
        const bool result = structurally_defined(cell);
        known[cell] = result;
        return result;
    }
};

} // namespace columns_defined
