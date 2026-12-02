/*
 * Adapted from Yosys passes/opt/share.cc (28ba3cb9), share_macc_ports/share_macc.
 * Copyright (C) 2012 Claire Xenia Wolf <claire@yosyshq.com>
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
#include "resource_sharing.h"

USING_YOSYS_NAMESPACE
namespace xls_share {

static Macc read_terms(Cell *op, const SigMap &map)
{
    Macc macc;
    if (op->type.in(ID($macc), ID($macc_v2))) {
        macc.from_cell(op);
    } else {
        bool sign = op->getParam(ID::A_SIGNED).as_bool() && op->getParam(ID::B_SIGNED).as_bool();
        if (op->type == ID($mul)) {
            macc.terms.push_back({op->getPort(ID::A), op->getPort(ID::B), sign, false});
        } else {
            bool alu = op->type == ID($alu);
            bool sub = op->type == ID($sub) || (alu && map(op->getPort(ID::BI)).as_bool());
            macc.terms.push_back({op->getPort(ID::A), {}, sign, false});
            macc.terms.push_back({op->getPort(ID::B), {}, sign, sub});
            if (alu && map(op->getPort(ID::CI)).as_bool() != sub)
                macc.terms.push_back({State::S1, {}, false, sub});
        }
    }
    return macc;
}

Macc operation_macc(Cell *op, const SigMap &map)
{
    auto macc = read_terms(op, map);
    macc.optimize(GetSize(op->getPort(ID::Y)));
    for (auto &term : macc.terms) {
        map.apply(term.in_a);
        map.apply(term.in_b);
    }
    return macc;
}

Arithmetic binding_terms(Cell *op, const SigMap &map)
{
    auto macc = operation_macc(op, map);
    int width = GetSize(op->getPort(ID::Y));
    for (auto &term : macc.terms)
        for (auto *operand : {&term.in_a, &term.in_b})
            *operand = operand->extract(0, std::min(width, GetSize(*operand)));
    return {std::move(macc), width};
}

IdString patch_id(Module *patch)
{
    return IdString("$share$" + std::to_string(GetSize(patch->wires()) + GetSize(patch->cells())));
}

SigSpec select_words(Module *patch, const std::vector<SigSpec> &words, const SigSpec &guards)
{
    const auto &fallback = words.front();
    dict<SigSpec, int> index;
    std::vector<SigSpec> values, conditions;
    for (int i = 0; i < GetSize(guards); ++i) {
        const auto &data = words[i+1];
        if (data == fallback || guards[i] == State::S0)
            continue;
        auto old = index.find(data);
        if (old != index.end()) {
            conditions[old->second].append(guards[i]);
        } else {
            index[data] = GetSize(values);
            values.push_back(data);
            conditions.emplace_back(guards[i]);
        }
    }
    if (values.empty())
        return fallback;

    SigSpec data, select;
    for (int i = 0; i < GetSize(values); ++i) {
        data.append(values[i]);
        auto &condition = conditions[i];
        if (GetSize(condition) == 1) {
            select.append(condition);
        } else {
            auto bit = patch->addWire(patch_id(patch), 1);
            patch->addReduceOr(patch_id(patch), condition, bit);
            select.append(bit);
        }
    }
    auto y = patch->addWire(patch_id(patch), GetSize(fallback));
    if (GetSize(select) == 1)
        patch->addMux(patch_id(patch), fallback, data, select, y);
    else
        patch->addPmux(patch_id(patch), fallback, data, select, y);
    return y;
}

Macc::term_t select_lane(Module *patch, const OperandLane &lane, const SigSpec &guards)
{
    return {select_words(patch, lane.a, guards), select_words(patch, lane.b, guards),
            lane.sign, lane.subtract};
}

SigSpec emit_macc(Module *patch, Macc macc, int width)
{
    macc.optimize(width);
    auto y = patch->addWire(patch_id(patch), width);
    auto cell = patch->addCell(patch_id(patch), ID($macc_v2));
    cell->setPort(ID::Y, y);
    cell->setParam(ID::Y_WIDTH, width);
    macc.to_cell(cell);
    return y;
}

SigSpec ArithmeticBinding::emit(Module *patch, const SigSpec &guards, const OperandRoute &route) const
{
    Macc shared;
    for (const auto &lane : lanes)
        shared.terms.push_back(route ? Macc::term_t{route(lane.a), route(lane.b), lane.sign, lane.subtract}
                                    : select_lane(patch, lane, guards));
    return emit_macc(patch, std::move(shared), width);
}

} // namespace xls_share
