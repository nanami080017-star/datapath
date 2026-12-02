#include "candidates.h"

#include <array>
#include <map>

USING_YOSYS_NAMESPACE
namespace native_share {
namespace {

using xls_share::Arithmetic;
using xls_share::Operators;
using xls_share::Visibility;
using Triple = std::array<int, 3>;

struct Row {
    Cell *cell;
    std::map<int, int> positive_terms;
};

struct Match {
    Cell *cell;
    Triple indices;
};

std::vector<Word> shared_sum(Plan &plan, Word x, Word y, Word z, bool csa)
{
    int width = GetSize(x);
    if (!csa) {
        Node sum{ID($macc_v2), width};
        for (auto *value : {&x, &y, &z})
            sum.terms.push_back({std::move(*value), {}, false, false});
        return {plan.add(std::move(sum))};
    }

    auto propagate = plan.add({ID($xor), width, x, y});
    auto sum = plan.add({ID($xor), width, propagate, z});
    if (width == 1)
        return {std::move(sum)};

    // Each column satisfies x+y+z = sum + 2*carry. The high carry
    // falls outside the result modulus, so its logic has no consumer.
    for (auto *input : {&x, &y, &z, &propagate})
        input->resize(width - 1);
    auto generate = plan.add({ID($and), width - 1, std::move(x), std::move(y)});
    auto propagate_carry = plan.add({ID($and), width - 1, std::move(propagate), std::move(z)});
    auto carry = plan.add({ID($or), width - 1, std::move(generate), std::move(propagate_carry)});
    carry.insert(carry.begin(), {SigBit(State::S0)});
    return {std::move(sum), std::move(carry)};
}

Word rebuild_sum(Plan &plan, const Arithmetic &arithmetic, const Triple &indices,
                 const std::vector<Word> &common)
{
    Node sum{ID($macc_v2), arithmetic.width};
    for (int i = 0; i < GetSize(arithmetic.macc.terms); ++i) {
        if (std::find(indices.begin(), indices.end(), i) != indices.end())
            continue;
        const auto &term = arithmetic.macc.terms[i];
        sum.terms.push_back({word(term.in_a), word(term.in_b), term.is_signed, term.do_subtract});
    }
    for (const auto &value : common)
        sum.terms.push_back({value, {}, false, false});
    if (sum.terms.size() == 1)
        return std::move(sum.terms.front().a);
    return plan.add(std::move(sum));
}

void replace(Plan &plan, Cell *cell, std::span<const PlanBit> output)
{
    plan.removed.push_back(cell);
    plan.original.append(cell->getPort(ID::Y));
    plan.replacement.insert(plan.replacement.end(), output.begin(), output.end());
}

void offer_joint(const Operators &ops, const Visibility &proof, const Offer &offer,
                 const BindingSeed &binding, const std::vector<Match> &group,
                 const std::array<Word, 3> &inputs)
{
    dict<Cell *, Triple> matches;
    for (const auto &match : group)
        matches.emplace(match.cell, match.indices);

    std::vector<Arithmetic> residuals;
    std::vector<SigSpec> enables;
    for (auto cell : binding.cells) {
        auto &arithmetic = residuals.emplace_back(ops.at(cell));
        auto match = matches.find(cell);
        enables.emplace_back(match == matches.end() ? State::S0 : State::S1);
        if (match == matches.end())
            continue;
        auto indices = match->second;
        matches.erase(match);
        std::sort(indices.rbegin(), indices.rend());
        for (int index : indices)
            arithmetic.macc.terms.erase(arithmetic.macc.terms.begin() + index);
    }

    Plan prefix("binding_sum_value");
    auto common = shared_sum(prefix, inputs[0], inputs[1], inputs[2], false);
    auto guards = emit_resource_guards(prefix, proof, binding.routing);
    auto enable = select_words(prefix, enables, guards);
    // The common addend and residual must use the same exclusive routes,
    // including the binding's default arm.
    const auto &value = common.front();
    Word zero(value.size(), {SigBit(State::S0)});
    auto masked = prefix.add({ID($mux), GetSize(value), std::move(zero), value, enable});
    std::array<Term, 1> extra{{{std::move(masked), {}, false, false}}};

    for (const auto &layout : operand_bindings(residuals, candidate_limit)) {
        if (!layout.subtract.empty())
            continue;
        auto plan = std::make_unique<Plan>(prefix);
        auto joined = layout.emit(*plan, guards, {}, extra);
        for (auto cell : binding.cells)
            replace(*plan, cell, std::span(joined).first(GetSize(cell->getPort(ID::Y))));
        for (const auto &match : group)
            if (matches.count(match.cell)) {
                auto result = rebuild_sum(*plan, ops.at(match.cell), match.indices, common);
                replace(*plan, match.cell, result);
            }
        offer(std::move(plan));
    }
}

} // namespace

void extract_sums(const Operators &ops, Visibility &proof, const Offer &offer,
                  const std::vector<BindingSeed> &bindings)
{
    std::vector<Cell *> cells;
    for (const auto &[cell, arithmetic] : ops)
        if (arithmetic.macc.terms.size() >= 3)
            cells.push_back(cell);
    std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });

    dict<SigSpec, int> atom_ids;
    std::vector<SigSpec> atoms;
    std::vector<int> occurrences;
    std::vector<Row> rows;
    for (auto cell : cells) {
        const auto &arithmetic = ops.at(cell);
        Row row{cell, {}};
        for (int i = 0; i < GetSize(arithmetic.macc.terms); ++i) {
            const auto &term = arithmetic.macc.terms[i];
            if (term.do_subtract || !term.in_b.empty() || term.in_a.is_fully_const())
                continue;
            auto operand = term.in_a;
            operand.extend_u0(arithmetic.width, term.is_signed);
            auto [atom, inserted] = atom_ids.emplace(operand, GetSize(atoms));
            if (inserted) {
                atoms.push_back(std::move(operand));
                occurrences.push_back(0);
            }
            row.positive_terms.emplace(atom->second, i);
        }
        if (row.positive_terms.size() < 3)
            continue;
        for (const auto &[atom, index] : row.positive_terms)
            ++occurrences[atom];
        rows.push_back(std::move(row));
    }

    std::map<Triple, std::vector<Match>> matches;
    for (const auto &row : rows) {
        std::vector<std::pair<int, int>> common;
        for (const auto &[atom, index] : row.positive_terms)
            if (occurrences[atom] > 1)
                common.emplace_back(atom, index);
        for (int i = 0; i + 2 < GetSize(common); ++i)
            for (int j = i + 1; j + 1 < GetSize(common); ++j)
                for (int k = j + 1; k < GetSize(common); ++k)
                    matches[{common[i].first, common[j].first, common[k].first}].push_back(
                        {row.cell, {common[i].second, common[j].second, common[k].second}});
    }

    dict<Cell *, bool> defined;
    dict<Cell *, std::vector<int>> seeds_by_cell;
    for (int i = 0; i < GetSize(bindings); ++i)
        for (auto cell : bindings[i].cells)
            seeds_by_cell[cell].push_back(i);
    dict<std::vector<Cell *>, std::vector<int>> joint_seeds;
    for (const auto &[triple, members] : matches) {
        if (members.size() < 2) continue;
        std::vector<Match> group;
        for (const auto &matched : members) {
            auto found = defined.find(matched.cell);
            if (found == defined.end())
                found = defined.emplace(matched.cell, defined_operands(matched.cell, proof)).first;
            if (found->second)
                group.push_back(matched);
        }
        if (group.size() < 2) continue;

        const std::array<Word, 3> inputs{word(atoms[triple[0]]), word(atoms[triple[1]]),
                                         word(atoms[triple[2]])};
        for (bool csa : {false, true}) {
            auto plan = std::make_unique<Plan>(csa ? "sum_csa" : "sum_value");
            auto common = shared_sum(*plan, inputs[0], inputs[1], inputs[2], csa);
            for (const auto &matched : group) {
                auto output = rebuild_sum(*plan, ops.at(matched.cell), matched.indices, common);
                replace(*plan, matched.cell, output);
            }
            offer(std::move(plan));
        }
        if (bindings.empty())
            continue;
        std::vector<Cell *> participating;
        for (const auto &match : group)
            participating.push_back(match.cell);
        auto [seeds, fresh] = joint_seeds.emplace(std::move(participating), std::vector<int>{});
        if (fresh) {
            // Triples with the same defined rows visit the same incident
            // bindings. A joint plan must share the addend with an outside row.
            std::map<int, int> overlap;
            for (const auto &match : group) {
                auto found = seeds_by_cell.find(match.cell);
                if (found != seeds_by_cell.end())
                    for (int seed : found->second)
                        ++overlap[seed];
            }
            for (const auto &[seed, count] : overlap)
                if (count < GetSize(group))
                    seeds->second.push_back(seed);
        }
        for (int seed : seeds->second)
            offer_joint(ops, proof, offer, bindings[seed], group, inputs);
    }
}

} // namespace native_share
