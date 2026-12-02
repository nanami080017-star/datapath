#pragma once

#include "kernel/modtools.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>

YOSYS_NAMESPACE_BEGIN
namespace block_encode {

using Support = std::vector<SigBit>;
using Mask = std::uint64_t;
constexpr int cut_width = 6;
constexpr std::array<Mask, cut_width> variable = {
    0xaaaaaaaaaaaaaaaaULL, 0xccccccccccccccccULL, 0xf0f0f0f0f0f0f0f0ULL,
    0xff00ff00ff00ff00ULL, 0xffff0000ffff0000ULL, 0xffffffff00000000ULL
};

struct Truth {
    Support support;
    Mask bits;
    bool operator<(const Truth &t) const
    {
        return std::tie(support, bits) < std::tie(t.support, t.bits);
    }
};

inline Support unite(const Support &a, const Support &b)
{
    Support out;
    std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

inline int project(int input, const std::vector<int> &positions)
{
    int result = 0;
    for (int i = 0; i < GetSize(positions); ++i)
        result |= ((input >> positions[i]) & 1) << i;
    return result;
}

inline std::vector<int> positions(const Support &subset, const Support &support)
{
    std::vector<int> out;
    for (auto bit : subset)
        out.push_back(std::lower_bound(support.begin(), support.end(), bit) - support.begin());
    return out;
}

inline Mask lift(const Truth &value, const Support &support)
{
    if (value.support.empty() || value.support == support)
        return value.bits;
    auto into = positions(value.support, support);
    if (into.size() == 1)
        return value.bits == variable.front() ? variable[into.front()] : ~variable[into.front()];
    Mask out = 0;
    for (int i = 0; i < 64; ++i)
        out |= ((value.bits >> project(i, into)) & 1) << i;
    return out;
}

inline Truth reduced(const Support &support, Mask bits)
{
    Support used;
    std::vector<int> retained;
    for (int i = 0; i < GetSize(support); ++i)
        if ((bits ^ (bits >> (1 << i))) & ~variable[i]) {
            used.push_back(support[i]);
            retained.push_back(i);
        }
    if (used == support)
        return {support, bits};
    Mask out = 0;
    for (int i = 0; i < 64; ++i) {
        int index = 0;
        for (int j = 0; j < GetSize(retained); ++j)
            index |= ((i >> j) & 1) << retained[j];
        out |= ((bits >> index) & 1) << i;
    }
    return {std::move(used), out};
}

class ControlCone {
    const ModWalker &walk;
    pool<SigBit> primary;
    dict<SigBit, std::optional<Truth>> cache;

    std::optional<Truth> decode(SigBit bit)
    {
        auto producer = walk.signal_drivers.find(bit);
        if (producer == walk.signal_drivers.end() ||
            producer->second.size() != 1 || walk.signal_inputs.count(bit))
            return std::nullopt;
        auto pin = *producer->second.begin();
        auto *cell = pin.cell;
        if (pin.port != ID::Y || GetSize(cell->getPort(ID::Y)) != 1)
            return std::nullopt;
        auto type = cell->type;
        if (!type.in(ID($not), ID($logic_not), ID($and), ID($or), ID($xor), ID($xnor),
                     ID($logic_and), ID($logic_or), ID($reduce_bool), ID($reduce_and),
                     ID($reduce_or), ID($reduce_xor), ID($reduce_xnor), ID($eq), ID($ne),
                     ID($eqx), ID($nex), ID($mux)))
            return std::nullopt;

        constexpr std::array<IdString, 3> ports = {ID::A, ID::B, ID::S};
        std::array<std::vector<Truth>, 3> inputs;
        Support support;
        for (int i = 0; i < GetSize(ports); ++i)
            if (cell->hasPort(ports[i]))
                for (auto leaf : walk.sigmap(cell->getPort(ports[i]))) {
                    auto t = truth(leaf);
                    if (!t)
                        return std::nullopt;
                    support = unite(support, t->support);
                    if (GetSize(support) > cut_width)
                        return std::nullopt;
                    inputs[i].push_back(std::move(*t));
                }
        std::array<std::vector<Mask>, 3> masks;
        for (int i = 0; i < GetSize(ports); ++i)
            for (const auto &input : inputs[i])
                masks[i].push_back(lift(input, support));

        Mask result = 0;
        int rows = 1 << GetSize(support);
        for (int row = 0; row < rows; ++row) {
            std::array<Const, 3> arg;
            for (int i = 0; i < GetSize(ports); ++i) {
                std::vector<RTLIL::State> states;
                states.reserve(masks[i].size());
                for (Mask mask : masks[i])
                    states.push_back((mask >> row) & 1 ? State::S1 : State::S0);
                arg[i] = Const(std::move(states));
            }
            auto value = CellTypes::eval(cell, arg[0], arg[1], arg[2]);
            if (value[0] == State::S1)
                for (int i = row; i < 64; i += rows)
                    result |= Mask(1) << i;
            else if (value[0] != State::S0)
                return std::nullopt;
        }
        return reduced(support, result);
    }

public:
    explicit ControlCone(const ModWalker &walk) : walk(walk)
    {
        for (auto *wire : walk.module->wires()) {
            auto name = wire->name.unescape();
            if (!wire->port_input || !name.starts_with("sel_") || name.size() < 5 ||
                name.find_first_not_of("0123456789", 4) != std::string::npos)
                continue;
            for (auto bit : walk.sigmap(wire))
                if (bit.wire && !walk.signal_drivers.count(bit))
                    primary.insert(bit);
        }
    }

    std::optional<Truth> truth(SigBit bit)
    {
        if (!bit.wire) {
            if (bit.data == State::S0 || bit.data == State::S1)
                return Truth{{}, bit.data == State::S1 ? ~Mask(0) : Mask(0)};
            return std::nullopt;
        }
        if (primary.count(bit))
            return Truth{{bit}, variable.front()};
        if (auto it = cache.find(bit); it != cache.end())
            return it->second;
        cache.emplace(bit, std::nullopt);
        auto result = decode(bit);
        cache.at(bit) = result;
        return result;
    }

    const auto &decoded() const { return cache; }
};

} // namespace block_encode
YOSYS_NAMESPACE_END

