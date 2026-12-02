#include "candidates.h"

#include <deque>
#include <set>
#include <tuple>

USING_YOSYS_NAMESPACE
namespace native_share {
using namespace xls_share;

namespace {

using Term = Macc::term_t;

OperandLane normalize_lane(const std::vector<Term> &terms, int width, bool product, bool subtract)
{
    // All observations are modulo their own result widths. Up to the
    // largest such width, a zero sign bit preserves each unsigned operand.
    bool sign = std::any_of(terms.begin(), terms.end(), [&](const Term &term) {
        return term.is_signed && (GetSize(term.in_a) < width ||
                                  (product && GetSize(term.in_b) < width));
    });
    OperandLane lane{{}, {}, sign, subtract};
    auto pack = [&](SigSpec Term::*operand, std::vector<SigSpec> &values) {
        int size = 0;
        for (const auto &term : terms) {
            const auto &word = term.*operand;
            if (!word.empty())
                size = std::max(size, GetSize(word) +
                    int(sign && !term.is_signed && word.back() != State::S0));
        }
        size = std::min(size, width);
        for (const auto &term : terms) {
            auto word = term.*operand;
            word.extend_u0(size, term.is_signed);
            values.push_back(std::move(word));
        }
    };
    pack(&Term::in_a, lane.a);
    pack(&Term::in_b, lane.b);
    return lane;
}

struct Decisions {
    std::vector<int> prefix, counts;

    int choose(int count) {
        int position = GetSize(counts);
        counts.push_back(count);
        return position < GetSize(prefix) ? prefix[position] : 0;
    }
};

struct Row {
    bool product, subtract;
    std::vector<Term> terms;
};

Binding macc_layout(const std::vector<Arithmetic> &choices, int width, Decisions &decisions)
{
    std::vector<Row> rows;
    for (int arm = 0; arm < GetSize(choices); ++arm)
        for (const auto &term : choices[arm].macc.terms) {
            bool product = !term.in_b.empty();
            struct Slot { int row, equal; bool flip; };
            std::vector<Slot> slots;
            for (int i = 0; i < GetSize(rows); ++i) {
                const auto &row = rows[i];
                if (row.product != product || row.subtract != term.do_subtract ||
                    !row.terms[arm].in_a.empty())
                    continue;
                for (int flip = 0; flip < (product && term.in_a != term.in_b ? 2 : 1); ++flip) {
                    const auto &a = flip ? term.in_b : term.in_a;
                    const auto &b = flip ? term.in_a : term.in_b;
                    int equal = 0;
                    for (int j = 0; j < arm; ++j)
                        equal += int(row.terms[j].in_a == a) +
                                 int(product && row.terms[j].in_b == b);
                    slots.push_back({i, equal, bool(flip)});
                }
            }
            std::stable_sort(slots.begin(), slots.end(), [](const Slot &a, const Slot &b) {
                return a.equal > b.equal;
            });
            slots.push_back({GetSize(rows), 0, false});
            auto slot = slots[decisions.choose(GetSize(slots))];
            if (slot.row == GetSize(rows))
                rows.push_back({product, term.do_subtract, std::vector<Term>(choices.size())});
            auto &assigned = rows[slot.row].terms[arm];
            assigned = term;
            if (slot.flip)
                std::swap(assigned.in_a, assigned.in_b);
        }
    Binding result{{width, {}}, {}};
    for (const auto &row : rows)
        result.arithmetic.lanes.push_back(normalize_lane(row.terms, width, row.product, row.subtract));
    return result;
}

std::vector<Term> alu_terms(const std::vector<Arithmetic> &choices)
{
    std::vector<Term> terms;
    bool add = false, sub = false;
    for (const auto &choice : choices) {
        const auto &lanes = choice.macc.terms;
        if (lanes.size() != 2 || !lanes[0].in_b.empty() || !lanes[1].in_b.empty() ||
            lanes[0].is_signed != lanes[1].is_signed ||
            (lanes[0].do_subtract && lanes[1].do_subtract))
            return {};
        bool swap = lanes[0].do_subtract;
        bool subtract = lanes[swap ? 0 : 1].do_subtract;
        add |= !subtract;
        sub |= subtract;
        terms.push_back({lanes[swap ? 1 : 0].in_a, lanes[swap ? 0 : 1].in_a,
                         lanes[0].is_signed, subtract});
    }
    if (!add || !sub)
        return {};
    return terms;
}

Binding alu_layout(std::vector<Term> terms, int width, Decisions &decisions)
{
    // The subtrahend fixes the port direction. Addition can follow either direction.
    const auto &fixed = *std::find_if(terms.begin(), terms.end(), [](const Term &term) {
        return term.do_subtract;
    });
    std::vector<SigSpec> subtract;
    for (auto &term : terms) {
        if (!term.do_subtract && term.in_a != term.in_b) {
            int same = int(term.in_a == fixed.in_a) + int(term.in_b == fixed.in_b);
            int crossed = int(term.in_b == fixed.in_a) + int(term.in_a == fixed.in_b);
            if (bool(crossed > same) != bool(decisions.choose(2)))
                std::swap(term.in_a, term.in_b);
        }
        subtract.emplace_back(term.do_subtract ? State::S1 : State::S0);
    }
    return {{width, {normalize_lane(terms, width, true, false)}}, std::move(subtract)};
}

bool same_layout(const Binding &a, const Binding &b)
{
    const auto &x = a.arithmetic.lanes, &y = b.arithmetic.lanes;
    return a.subtract == b.subtract && GetSize(x) == GetSize(y) &&
        std::equal(x.begin(), x.end(), y.begin(), [](const OperandLane &m, const OperandLane &n) {
            return m.sign == n.sign && m.subtract == n.subtract && m.a == n.a && m.b == n.b;
        });
}

} // namespace

PlanBit emit_resource_guard(Plan &plan, const Visibility &proof, dict<int, PlanBit> &emitted, int expr)
{
    if (expr == ezSAT::CONST_TRUE) return {SigBit(State::S1)};
    if (expr == ezSAT::CONST_FALSE) return {SigBit(State::S0)};
    if (proof.controls.count(expr)) return {proof.controls.at(expr)};
    if (auto it = emitted.find(expr); it != emitted.end()) return it->second;
    ezSAT::OpId type;
    Word args;
    for (int arg : proof.sat.ez->lookup_expression(expr, type))
        args.push_back(emit_resource_guard(plan, proof, emitted, arg));
    const auto op = type == ezSAT::OpNot ? ID($not) :
                    type == ezSAT::OpAnd ? ID($reduce_and) : ID($reduce_or);
    return emitted[expr] = plan.add({op, 1, std::move(args)}).front();
}

Word emit_resource_guards(Plan &plan, const Visibility &proof, const std::vector<int> &guards)
{
    dict<int, PlanBit> emitted;
    Word result;
    for (int i = 1; i < GetSize(guards); ++i)
        result.push_back(emit_resource_guard(plan, proof, emitted, guards[i]));
    return result;
}

template<class Signal>
static Word select(Plan &plan, const std::vector<Signal> &words, const Word &guards)
{
    const auto &fallback = words.front();
    auto to_word = [](const auto &signal) -> Word {
        if constexpr (std::is_same_v<Signal, Word>)
            return signal;
        else
            return word(signal);
    };
    dict<Signal, int> index;
    std::vector<int> values;
    std::vector<Word> conditions;
    for (int i = 0; i < GetSize(guards); ++i) {
        const auto &data = words[i+1];
        if (data == fallback || guards[i] == PlanBit{SigBit(State::S0)})
            continue;
        auto [it, fresh] = index.emplace(data, GetSize(values));
        if (fresh) {
            values.push_back(i+1);
            conditions.emplace_back();
        }
        conditions[it->second].push_back(guards[i]);
    }
    if (values.empty()) return to_word(fallback);
    Word data, selects;
    for (int i = 0; i < GetSize(values); ++i) {
        auto bits = to_word(words[values[i]]);
        data.insert(data.end(), bits.begin(), bits.end());
        const auto &condition = conditions[i];
        selects.push_back(condition.size() == 1 ? condition[0] :
                          plan.add({ID($reduce_or), 1, condition}).front());
    }
    return plan.add({selects.size() > 1 ? ID($pmux) : ID($mux), GetSize(fallback),
                     to_word(fallback), std::move(data), std::move(selects)});
}

Word select_words(Plan &plan, const std::vector<SigSpec> &words, const Word &guards)
{
    return select(plan, words, guards);
}

Word select_words(Plan &plan, const std::vector<Word> &words, const Word &guards)
{
    return select(plan, words, guards);
}

Word Binding::emit(Plan &plan, const Word &guards, const OperandRoute &route,
                   std::span<const native_share::Term> extra) const
{
    auto choose = [&](const std::vector<SigSpec> &words) {
        return route ? route(words) : select_words(plan, words, guards);
    };
    int width = arithmetic.width;
    if (subtract.empty()) {
        Node macc{ID($macc_v2), width};
        for (const auto &lane : arithmetic.lanes)
            macc.terms.push_back({choose(lane.a), choose(lane.b), lane.sign, lane.subtract});
        for (const auto &term : extra)
            macc.terms.push_back(term);
        return plan.add(std::move(macc));
    }
    const auto &lane = arithmetic.lanes.front();
    return plan.add({ID($alu), width, choose(lane.a), choose(lane.b), choose(subtract), lane.sign});
}

std::vector<Binding> operand_bindings(const std::vector<Arithmetic> &choices, int limit)
{
    int width = 0;
    for (const auto &arm : choices)
        width = std::max(width, arm.width);

    auto alu = alu_terms(choices);
    struct Recipe { bool alu; std::vector<int> prefix; };
    std::deque<Recipe> pending;
    if (!alu.empty())
        pending.push_back({true, {}});
    pending.push_back({false, {}});

    std::vector<Binding> result;
    while (!pending.empty() && GetSize(result) < limit) {
        auto recipe = std::move(pending.front());
        pending.pop_front();
        Decisions decisions{std::move(recipe.prefix), {}};
        auto layout = recipe.alu ? alu_layout(alu, width, decisions)
                                 : macc_layout(choices, width, decisions);
        if (std::none_of(result.begin(), result.end(), [&](const Binding &old) {
                return same_layout(old, layout);
            }))
            result.push_back(std::move(layout));

        // A prefix changes one more wiring decision from its default. Take
        // alternatives across decisions before extending the prefix again.
        for (int i = GetSize(decisions.prefix); i < GetSize(decisions.counts); ++i)
            for (int k = 1; k < decisions.counts[i] && GetSize(result) + GetSize(pending) < limit; ++k) {
                auto prefix = decisions.prefix;
                prefix.resize(i + 1);
                prefix[i] = k;
                pending.push_back({recipe.alu, std::move(prefix)});
            }
    }
    return result;
}

void bindings(const Operators &operators, Visibility &proof, const Downstream &downstream,
              const Offer &offer, std::vector<BindingSeed> *seeds)
{
    std::vector<Cell *> cells;
    for (const auto &[cell, arithmetic] : operators)
        if (proof.of_cell(cell) != ezSAT::CONST_FALSE)
            cells.push_back(cell);
    std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) {
        return a->name.str() < b->name.str();
    });
    int count = GetSize(cells);

    std::vector<int> demand;
    dict<Cell *, pool<int>> readers;
    const auto &walker = proof.walker;
    for (int i = 0; i < count; ++i) {
        auto cell = cells[i];
        demand.push_back(proof.of_cell(cell));
        auto inputs = proof.support(demand.back());
        auto ports = walker.cell_inputs.find(cell);
        if (ports != walker.cell_inputs.end())
            for (auto bit : ports->second)
                inputs.append(bit);
        for (auto bit : walker.sigmap(inputs)) {
            auto drivers = walker.signal_drivers.find(bit);
            if (drivers != walker.signal_drivers.end())
                for (auto driver : drivers->second)
                    readers[driver.cell].insert(i);
        }
    }

    // Eligibility makes the arithmetic Y the only observable output.
    // Look up the readers of each reachable driver once for each producer.
    std::vector<pool<int>> depends_on(count);
    for (int producer = 0; producer < count; ++producer)
        for (auto driver : downstream(cells[producer])) {
            auto found = readers.find(driver);
            if (found != readers.end())
                for (int reader : found->second)
                    depends_on[reader].insert(producer);
        }
    std::vector<std::vector<bool>> compatible(count, std::vector<bool>(count));
    for (int i = 0; i < count; ++i)
        for (int j = i+1; j < count; ++j)
            if (!depends_on[i].count(i) && !depends_on[j].count(j) &&
                !depends_on[i].count(j) && !depends_on[j].count(i) &&
                proof.disjoint(demand[i], demand[j]))
                compatible[i][j] = compatible[j][i] = true;

    for (int target = 0; target < count; ++target) {
        std::vector<int> neighbors;
        for (int other = 0; other < count; ++other)
            if (compatible[target][other])
                neighbors.push_back(other);
        std::set<std::vector<int>> seen;
        struct Group {
            std::vector<Cell *> cells;
            std::vector<Binding> layouts;
            std::optional<std::vector<int>> routing;
            bool seeded = false;
        };
        std::vector<Group> groups;
        auto add = [&](std::vector<int> members) {
            std::sort(members.begin()+1, members.end());
            if (!seen.insert(members).second)
                return;
            std::vector<Cell *> group;
            std::vector<Arithmetic> choices;
            for (int i : members) {
                group.push_back(cells[i]);
                choices.push_back(operators.at(cells[i]));
            }
            groups.push_back({std::move(group), operand_bindings(choices, candidate_limit), {}});
        };
        for (int seed : neighbors) {
            if (GetSize(groups) >= candidate_limit/2)
                break;
            std::vector<int> clique{target, seed};
            for (int neighbor : neighbors) {
                if (GetSize(clique) == source_limit+1)
                    break;
                if (std::all_of(clique.begin(), clique.end(), [&](int member) {
                        return compatible[member][neighbor];
                    }))
                    clique.push_back(neighbor);
            }
            add(std::move(clique));
            if (GetSize(groups) < candidate_limit/2)
                add({target, seed});
        }

        int offered = 0;
        for (int index = 0; index < candidate_limit && offered < candidate_limit; ++index)
            for (auto &group : groups) {
                if (offered == candidate_limit)
                    break;
                if (index >= GetSize(group.layouts))
                    continue;
                // SAT expressions are shared by the group. Guard nodes use each plan's indices.
                if (!group.routing)
                    group.routing.emplace(proof.routing(group.cells));
                auto rewrite = std::make_unique<Plan>("binding");
                rewrite->removed = group.cells;
                auto guards = emit_resource_guards(*rewrite, proof, *group.routing);
                auto shared = group.layouts[index].emit(*rewrite, guards);
                for (auto cell : group.cells) {
                    auto original = cell->getPort(ID::Y);
                    rewrite->original.append(original);
                    rewrite->replacement.insert(rewrite->replacement.end(), shared.begin(),
                                                shared.begin() + GetSize(original));
                }
                if (offer(std::move(rewrite)) && seeds && !group.seeded) {
                    seeds->push_back({group.cells, *group.routing});
                    group.seeded = true;
                }
                ++offered;
            }
    }
}

} // namespace native_share
