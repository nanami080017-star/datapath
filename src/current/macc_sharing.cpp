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

static Macc read_terms(Cell *op)
{
    Macc macc;
    if (op->type == ID($macc_v2)) {
        macc.from_cell(op);
    } else {
        bool sign = op->getParam(ID::A_SIGNED).as_bool() && op->getParam(ID::B_SIGNED).as_bool();
        if (op->type == ID($mul)) {
            macc.terms.push_back({op->getPort(ID::A), op->getPort(ID::B), sign, false});
        } else {
            bool sub = op->type == ID($sub) || (op->type == ID($alu) && op->getPort(ID::BI).as_bool());
            macc.terms.push_back({op->getPort(ID::A), {}, sign, false});
            macc.terms.push_back({op->getPort(ID::B), {}, sign, sub});
        }
    }
    return macc;
}

Macc operation_macc(Cell *op, const SigMap &map)
{
    auto macc = read_terms(op);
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

using Lane = OperandLane;

static std::optional<bool> common_sign(const Lane &lane, const Macc::term_t &term, int wa, int wb)
{
    const auto &a = lane.a.front(), &b = lane.b.front();
    if (lane.subtract != term.do_subtract || b.empty() != term.in_b.empty())
        return std::nullopt;
    bool left = GetSize(a) < wa || (!b.empty() && GetSize(b) < wa);
    bool right = GetSize(term.in_a) < wb || (!term.in_b.empty() && GetSize(term.in_b) < wb);
    if (left && right && lane.sign != term.is_signed)
        return std::nullopt;
    return (left && lane.sign) || (right && term.is_signed);
}

static void append_operand(std::vector<SigSpec> &values, SigSpec next, bool before_sign, bool next_sign)
{
    int width = std::max(GetSize(values.front()), GetSize(next));
    for (auto &value : values)
        value.extend_u0(width, before_sign);
    next.extend_u0(width, next_sign);
    values.push_back(std::move(next));
}

static Lane append_term(Lane lane, const Macc::term_t &term, bool sign)
{
    append_operand(lane.a, term.in_a, lane.sign, term.is_signed);
    append_operand(lane.b, term.in_b, lane.sign, term.is_signed);
    lane.sign = sign;
    return lane;
}

static Macc::term_t select_lane(Module *patch, const Lane &lane, const SigSpec &guards)
{
    return {select_words(patch, lane.a, guards), select_words(patch, lane.b, guards),
            lane.sign, lane.subtract};
}

static SigSpec emit_macc(Module *patch, Macc macc, int width)
{
    macc.optimize(width);
    auto y = patch->addWire(patch_id(patch), width);
    auto cell = patch->addCell(patch_id(patch), ID($macc_v2));
    cell->setPort(ID::Y, y);
    cell->setParam(ID::Y_WIDTH, width);
    macc.to_cell(cell);
    return y;
}

static Area lanes_area(const std::vector<const Lane *> &lanes, const SigSpec &guards, int width,
                       dict<std::vector<int>, Area> &memo)
{
    // Bijective input renaming preserves cost; tokens retain bit equality.
    std::vector<int> key{width, GetSize(lanes)};
    dict<SigBit, int> variables;
    auto word = [&](const SigSpec &bits) {
        key.push_back(GetSize(bits));
        for (auto bit : bits) {
            if (bit.wire) {
                auto entry = variables.emplace(bit, GetSize(variables)+1);
                key.push_back(entry.first->second);
            } else {
                key.push_back(-int(bit.data)-1);
            }
        }
    };
    word(guards);
    for (auto lane : lanes) {
        key.push_back(lane->sign);
        key.push_back(lane->subtract);
        key.push_back(GetSize(lane->a));
        key.push_back(GetSize(lane->b));
        for (const auto &value : lane->a) word(value);
        for (const auto &value : lane->b) word(value);
    }
    auto found = memo.find(key);
    if (found != memo.end()) return found->second;

    Module patch;
    Macc macc;
    for (auto lane : lanes) macc.terms.push_back(select_lane(&patch, *lane, guards));
    auto y = emit_macc(&patch, std::move(macc), width);
    Area area = patch_area(patch, y);
    memo.emplace(std::move(key), area);
    return area;
}

// Rectangular shortest augmenting paths, adapted from KACTL (CC0):
// https://github.com/kth-competitive-programming/kactl/blob/fb67e471a878eb06ad9ed036c38c76b6c913847c/content/graph/WeightedMatching.h
static std::vector<int> minimum_assignment(const std::vector<std::vector<Area>> &costs)
{
    int rows = GetSize(costs), columns = rows ? GetSize(costs.front()) : 0;
    std::vector<Area> distance(columns), potential(columns);
    std::vector<int> assignment(rows), owner(columns, -1), order(columns), previous(columns);
    for (int row = rows-1; row >= 0; --row) {
        for (int j = 0; j < columns; ++j) {
            distance[j] = costs[row][j];
            order[j] = j;
            previous[j] = row;
        }
        int visited = 0, column, matched;
        Area minimum;
        while (true) {
            int next = visited;
            for (int j = visited+1; j < columns; ++j)
                if (distance[order[j]] - potential[order[j]] <
                    distance[order[next]] - potential[order[next]])
                    next = j;
            std::swap(order[visited], order[next]);
            column = order[visited++];
            minimum = distance[column] - potential[column];
            matched = owner[column];
            if (matched == -1) break;
            for (int j = 0; j < columns; ++j) {
                Area next_distance = costs[matched][j] - costs[matched][column] + distance[column];
                if (distance[j] > next_distance) {
                    distance[j] = next_distance;
                    previous[j] = matched;
                }
            }
        }
        while (visited--) {
            int j = order[visited];
            potential[j] = distance[j] - minimum;
        }
        for (; matched != row; std::swap(column, assignment[matched]))
            matched = owner[column] = previous[column];
    }
    return assignment;
}

ArithmeticBinding plan_arithmetic(const std::vector<Arithmetic> &choices, const SigSpec &guards)
{
    int width = choices.front().width;
    static dict<std::vector<int>, Area> memo;
    std::vector<Lane> lanes;
    for (const auto &term : choices.front().macc.terms)
        lanes.push_back({{term.in_a}, {term.in_b}, term.is_signed, term.do_subtract});

    for (int arm = 1; arm < GetSize(choices); ++arm) {
        const auto &choice = choices[arm];
        const auto &terms = choice.macc.terms;
        int left = GetSize(lanes), right = GetSize(terms);
        int merged_width = std::max(width, choice.width);
        auto active_guards = guards.extract(0, arm);
        std::vector<Lane> unmatched = lanes;
        for (auto &lane : unmatched) {
            lane.a.emplace_back(State::S0, GetSize(lane.a.front()));
            lane.b.emplace_back(State::S0, GetSize(lane.b.front()));
        }
        for (const auto &term : terms) {
            Lane lane{std::vector<SigSpec>(arm, SigSpec(State::S0, GetSize(term.in_a))),
                      std::vector<SigSpec>(arm, SigSpec(State::S0, GetSize(term.in_b))),
                      term.is_signed, term.do_subtract};
            lane.a.push_back(term.in_a);
            lane.b.push_back(term.in_b);
            unmatched.push_back(std::move(lane));
        }

        struct Match { Area cost; bool sign, flip; };
        std::vector<std::vector<std::optional<Match>>> matches(left,
            std::vector<std::optional<Match>>(right));
        std::vector<std::vector<Area>> costs(left, std::vector<Area>(right+left, 0));
        Area forbidden = 1;
        for (int i = 0; i < left; ++i) {
            Area row_lower_bound = 0;
            for (int j = 0; j < right; ++j) {
                auto &best = matches[i][j];
                auto sign = common_sign(lanes[i], terms[j], width, choice.width);
                if (!sign) continue;
                Area before = lanes_area({&unmatched[i], &unmatched[left+j]}, active_guards, merged_width, memo);
                for (int flip = 0; flip < (terms[j].in_b.empty() ? 1 : 2); ++flip) {
                    auto term = terms[j];
                    if (flip) std::swap(term.in_a, term.in_b);
                    auto lane = append_term(lanes[i], term, *sign);
                    Area area = lanes_area({&lane}, active_guards, merged_width, memo) - before;
                    if (!best || area < best->cost)
                        best = Match{area, *sign, bool(flip)};
                }
                if (best) {
                    costs[i][j] = best->cost;
                    row_lower_bound = std::min(row_lower_bound, best->cost);
                }
            }
            forbidden -= row_lower_bound;
        }
        // All dummy columns cost zero. The sum of row lower bounds bounds all
        // feasible savings, so one more excludes every incompatible pair.
        for (int i = 0; i < left; ++i)
            for (int j = 0; j < right; ++j)
                if (!matches[i][j]) costs[i][j] = forbidden;

        // Each marginal compares a two-lane arithmetic window with its merge.
        // The sum is a linear proposal; RewriteSearch measures the complete
        // candidate graph, including interactions with every other lane.
        auto assignment = minimum_assignment(costs);
        std::vector<bool> used(right);
        std::vector<Lane> merged;
        for (int i = 0; i < left; ++i) {
            int j = assignment[i];
            if (j < right) {
                const auto &match = *matches[i][j];
                auto term = terms[j];
                if (match.flip) std::swap(term.in_a, term.in_b);
                merged.push_back(append_term(std::move(lanes[i]), term, match.sign));
                used[j] = true;
            } else {
                merged.push_back(std::move(unmatched[i]));
            }
        }
        for (int j = 0; j < right; ++j)
            if (!used[j]) merged.push_back(std::move(unmatched[left+j]));
        lanes = std::move(merged);
        width = merged_width;
    }

    return {width, std::move(lanes)};
}

SigSpec ArithmeticBinding::emit(Module *patch, const SigSpec &guards, const OperandRoute &route) const
{
    Macc shared;
    for (const auto &lane : lanes)
        shared.terms.push_back(route ? Macc::term_t{route(lane.a), route(lane.b), lane.sign, lane.subtract}
                                    : select_lane(patch, lane, guards));
    return emit_macc(patch, std::move(shared), width);
}

SigSpec bind_arithmetic(Module *patch, std::vector<Arithmetic> choices, const SigSpec &guards,
                       const OperandRoute &route)
{
    return plan_arithmetic(choices, guards).emit(patch, guards, route);
}
}
