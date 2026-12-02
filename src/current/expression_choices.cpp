#include "resource_sharing.h"
#include <map>
#include <set>
#include <string_view>

USING_YOSYS_NAMESPACE
namespace xls_share {
namespace {

using Form = std::vector<int>; // A sorted multiset of signed atom identifiers.

Form opposite(const Form &f)
{
    Form result;
    for (auto it = f.rbegin(); it != f.rend(); ++it) result.push_back(-*it);
    return result;
}

Form intersection(const Form &a, const Form &b)
{
    Form c;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(c));
    return c;
}

Form residual(const Form &a, const Form &b)
{
    Form c;
    std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(c));
    return c;
}

bool contains(const Form &a, const Form &b)
{
    return std::includes(a.begin(), a.end(), b.begin(), b.end());
}

// This signed integer representation identifies equal sign/zero extensions at
// any result precision. The original MACC term is retained for emission.
SigSpec integer_key(SigSpec word, bool is_signed)
{
    if (word.empty()) return word;
    if (!is_signed) word.append(State::S0);
    int n = GetSize(word);
    while (n > 1 && word[n-1] == word[n-2]) --n;
    return word.extract(0, n);
}

struct Row {
    Cell *root;
    int width;
    Form terms;
    std::vector<Cell *> expanded;
};

struct SumMember {
    const Row *row;
    Form remaining;
    bool inverse;
};

struct SharedSum {
    Form terms;
    std::vector<SumMember> members;
    int width = 0;
};

struct Expressions {
    const Operators &ops;
    Visibility &proof;
    RewriteSearch &search;
    const ModWalker &walker;
    dict<SigBit, ModWalker::PortBit> drivers;
    dict<Cell *, Cell *> private_user;
    dict<Cell *, SigSpec> outputs;
    std::vector<Row> rows;
    dict<Cell *, int> row_of;
    std::map<std::pair<SigSpec, SigSpec>, int> atom_ids;
    std::vector<Macc::term_t> atoms;
    dict<Cell *, bool> binary, acyclic;

    Expressions(const Operators &ops, Visibility &proof, RewriteSearch &search)
        : ops(ops), proof(proof), search(search), walker(proof.walker)
    {
        std::vector<Cell *> cells;
        for (const auto &[cell, op] : ops) {
            auto word = walker.sigmap(cell->getPort(ID::Y));
            if (!std::all_of(word.begin(), word.end(), [&](SigBit b) {
                    return b.wire && walker.signal_drivers.at(b).size() == 1;
                })) continue;
            Cell *user = nullptr;
            bool single = true;
            for (auto b : word) {
                drivers.emplace(b, *walker.signal_drivers.at(b).begin());
                auto uses = walker.signal_consumers.find(b);
                if (walker.signal_outputs.count(b)) single = false;
                if (uses == walker.signal_consumers.end()) continue;
                auto consumer = uses->second.begin()->cell;
                if (uses->second.size() > 1 || (user && user != consumer)) single = false;
                user = consumer;
            }
            if (single && user) private_user[cell] = user;
            outputs.emplace(cell, std::move(word));
            cells.push_back(cell);
        }
        std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        pool<Cell *> internal;
        for (auto parent : cells)
            for (const auto &term : ops.at(parent).macc.terms)
                if (auto child = additive_child(parent, term, ops.at(parent).width)) internal.insert(child);
        for (auto cell : cells) {
            if (internal.count(cell)) continue;
            Row row{cell, ops.at(cell).width, {}, {}};
            expand(cell, false, row);
            std::sort(row.terms.begin(), row.terms.end());
            row_of[cell] = GetSize(rows);
            rows.push_back(std::move(row));
        }
    }

    Cell *additive_child(Cell *parent, const Macc::term_t &term, int width) const
    {
        if (!term.in_b.empty() || term.in_a.empty()) return nullptr;
        auto start = drivers.find(term.in_a[0]);
        if (start == drivers.end() || start->second.offset != 0) return nullptr;
        auto child = start->second.cell;
        auto user = private_user.find(child);
        if (user == private_user.end() || user->second != parent || ops.at(child).width < width) return nullptr;
        auto word = term.in_a;
        word.extend_u0(width, term.is_signed);
        // A narrower result re-extended by its consumer is an arithmetic boundary.
        return word == outputs.at(child).extract(0, width) ? child : nullptr;
    }

    void expand(Cell *cell, bool invert, Row &row)
    {
        row.expanded.push_back(cell);
        for (auto term : ops.at(cell).macc.terms) {
            bool negative = invert != term.do_subtract;
            if (auto child = additive_child(cell, term, row.width)) {
                expand(child, negative, row);
                continue;
            }
            auto a = integer_key(term.in_a, term.is_signed);
            auto b = integer_key(term.in_b, term.is_signed);
            if (!b.empty() && b < a) std::swap(a, b);
            auto id = atom_ids.emplace(std::make_pair(a, b), GetSize(atoms)+1);
            if (id.second) {
                term.do_subtract = false;
                atoms.push_back(std::move(term));
            }
            row.terms.push_back(negative ? -id.first->second : id.first->second);
        }
    }

    bool known_inputs(Cell *cell)
    {
        auto known = binary.find(cell);
        if (known != binary.end()) return known->second;
        binary[cell] = false;
        for (const auto &[port, sig] : cell->connections()) {
            if (!walker.ct.cell_input(cell->type, port)) continue;
            for (auto b : walker.sigmap(sig)) {
                if (b == State::S0 || b == State::S1 || walker.signal_inputs.count(b)) continue;
                auto src = drivers.find(b);
                if (src != drivers.end() && known_inputs(src->second.cell)) continue;
                if (!proof.defined_bit(b)) return false;
            }
        }
        return binary[cell] = true;
    }

    bool nonrecursive(Cell *root)
    {
        auto known = acyclic.find(root);
        if (known != acyclic.end()) return known->second;
        // The new function uses only this root's original transitive inputs.
        // Exclude word-level feedback, including bit-causal packed feedback.
        pool<Cell *> seen{root};
        std::vector<Cell *> todo{root};
        for (int i = 0; i < GetSize(todo); ++i) {
            auto inputs = walker.cell_inputs.find(todo[i]);
            if (inputs == walker.cell_inputs.end()) continue;
            for (auto b : inputs->second) {
                auto ds = walker.signal_drivers.find(b);
                if (ds == walker.signal_drivers.end()) continue;
                for (auto d : ds->second) {
                    if (d.cell == root) return acyclic[root] = false;
                    if (seen.insert(d.cell).second) todo.push_back(d.cell);
                }
            }
        }
        return acyclic[root] = true;
    }

    bool usable(int index)
    {
        auto &row = rows[index];
        return nonrecursive(row.root) && std::all_of(row.expanded.begin(), row.expanded.end(),
                    [&](Cell *op) { return known_inputs(op); });
    }

    bool has_operator(const Form &terms) const
    {
        return terms.size() > 1 || (terms.size() == 1 && !atoms[abs(terms[0])-1].in_b.empty());
    }

    Macc arithmetic(const Form &terms) const
    {
        Macc macc;
        for (int token : terms) {
            auto term = atoms[abs(token)-1];
            term.do_subtract = token < 0;
            macc.terms.push_back(std::move(term));
        }
        return macc;
    }

    SigSpec sum(Module *patch, const Form &terms, int width, SigSpec extra = {}, bool negate = false) const
    {
        auto macc = arithmetic(terms);
        if (!extra.empty()) macc.terms.push_back({extra, {}, false, negate});
        if (macc.terms.empty()) return SigSpec(State::S0, width);
        if (macc.terms.size() == 1 && macc.terms[0].in_b.empty() && !macc.terms[0].do_subtract) {
            auto word = macc.terms[0].in_a;
            word.extend_u0(width, macc.terms[0].is_signed);
            return word;
        }
        return bind_arithmetic(patch, {{std::move(macc), width}}, {});
    }

    void offer_sum(const SharedSum &common, const Group &group = {})
    {
        auto edit = std::make_unique<Rewrite>(group.empty() ? "expression_choices" : "sum_group_binding", true);
        auto shared = sum(&edit->patch, common.terms, common.width);
        auto replace = [&](Cell *cell, const SigSpec &value) {
            edit->removed.push_back(cell);
            edit->original.append(cell->getPort(ID::Y));
            edit->replacement.append(value);
        };

        if (!group.empty()) {
            std::vector<Cell *> cells;
            std::vector<Arithmetic> choices;
            int matched = 0;
            for (auto name : group) {
                auto cell = walker.module->cell(name);
                cells.push_back(cell);
                auto member = std::find_if(common.members.begin(), common.members.end(),
                                           [&](const auto &m) { return m.row->root == cell; });
                if (member == common.members.end()) {
                    choices.push_back(ops.at(cell));
                    continue;
                }
                ++matched;
                int w = member->row->width;
                auto macc = arithmetic(member->remaining);
                macc.terms.push_back({shared.extract(0, w), {}, false, member->inverse});
                choices.push_back({std::move(macc), w});
            }

            // Bind every original operation. The common value is one operand
            // in the matching choices and never needs an output-side adder.
            auto guards = resource_guards(&edit->patch, proof, cells);
            auto result = bind_arithmetic(&edit->patch, std::move(choices), guards);
            for (auto cell : cells)
                replace(cell, result.extract(0, ops.at(cell).width));
            log("XLS sum group: size=%d matched=%d outside=%d.\n",
                GetSize(group), matched, GetSize(common.members) - matched);
        }
        for (const auto &m : common.members) {
            if (std::binary_search(group.begin(), group.end(), m.row->root->name))
                continue;
            int w = m.row->width;
            replace(m.row->root, sum(&edit->patch, m.remaining, w, shared.extract(0, w), m.inverse));
        }
        search.offer(std::move(edit));
    }

    std::vector<SharedSum> shared_sums()
    {
        // Only roots containing the same atom can have a nonempty intersection.
        std::map<int, std::vector<int>> users;
        std::set<Form> common;
        for (int i = 0; i < GetSize(rows); ++i) {
            std::set<int> ids, peers;
            for (int t : rows[i].terms) ids.insert(abs(t));
            for (int id : ids) {
                const auto &earlier = users[id];
                peers.insert(earlier.begin(), earlier.end());
                users[id].push_back(i);
            }
            for (int j : peers) {
                for (const auto &other : {rows[j].terms, opposite(rows[j].terms)}) {
                    auto part = intersection(rows[i].terms, other);
                    if (!has_operator(part)) continue;
                    auto neg = opposite(part);
                    common.insert(std::max(part, neg));
                }
            }
        }
        std::vector<SharedSum> sums;
        for (const auto &part : common) {
            auto neg = opposite(part);
            SharedSum sum{part, {}};
            bool partial = false;
            for (int i : users.at(abs(part.front()))) {
                auto &row = rows[i];
                bool inverse = !contains(row.terms, part);
                if ((inverse && !contains(row.terms, neg)) || !usable(i)) continue;
                auto remaining = residual(row.terms, inverse ? neg : part);
                partial |= !remaining.empty();
                sum.members.push_back({&row, std::move(remaining), inverse});
                sum.width = std::max(sum.width, row.width);
            }
            if (sum.members.size() >= 2 && partial)
                sums.push_back(std::move(sum));
        }
        return sums;
    }

    void factor_mux(Cell *cell)
    {
        auto y = walker.sigmap(cell->getPort(ID::Y));
        auto s = walker.sigmap(cell->getPort(ID::S));
        auto b = walker.sigmap(cell->getPort(ID::B));
        std::vector<SigSpec> data{walker.sigmap(cell->getPort(ID::A))};
        for (int i = 0; i < GetSize(s); ++i) data.push_back(b.extract(i * GetSize(y), GetSize(y)));
        std::vector<int> sources;
        std::set<int> distinct;
        for (const auto &arm : data) {
            int source = -1;
            for (auto bit : arm) {
                auto d = drivers.find(bit);
                if (d == drivers.end() || !row_of.count(d->second.cell)) continue;
                int row = row_of.at(d->second.cell);
                if (source >= 0 && row != source) { source = -1; break; }
                source = row;
            }
            sources.push_back(source);
            if (source >= 0) distinct.insert(source);
        }
        if (distinct.size() < 2) return;
        std::set<Form> factors;
        for (auto i = distinct.begin(); i != distinct.end(); ++i)
            for (auto j = distinct.begin(); j != i; ++j) {
                auto f = intersection(rows[*i].terms, rows[*j].terms);
                if (!f.empty()) factors.insert(std::move(f));
            }
        bool checked = false;
        for (const auto &common : factors) {
            dict<int, Form> rests;
            int width = 0;
            bool arithmetic_residual = false;
            for (int i : distinct) {
                if (!contains(rows[i].terms, common) || !usable(i)) continue;
                auto rest = residual(rows[i].terms, common);
                arithmetic_residual |= has_operator(rest);
                rests.emplace(i, std::move(rest));
                width = std::max(width, rows[i].width);
            }
            // Common + mux(single addends) is already supplied by select lifting.
            if (rests.size() < 2 || !arithmetic_residual) continue;
            if (!checked) {
                if (!std::all_of(y.begin(), y.end(), [&](SigBit bit) {
                        return bit.wire && walker.signal_drivers.at(bit).size() == 1;
                    }) || !nonrecursive(cell) || !proof.parallel_select(s)) return;
                checked = true;
            }
            auto edit = std::make_unique<Rewrite>("expression_choices", true);
            dict<int, SigSpec> values;
            std::vector<SigSpec> alternatives;
            SigSpec controls;
            for (int k = 0; k < GetSize(data); ++k) {
                int i = sources[k];
                if (!rests.count(i)) continue;
                if (!values.count(i)) {
                    auto v = sum(&edit->patch, rests.at(i), rows[i].width);
                    v.extend_u0(width);
                    values[i] = v;
                }
                if (!alternatives.empty()) controls.append(s[k-1]);
                alternatives.push_back(values.at(i));
            }
            auto selected = select_words(&edit->patch, alternatives, controls);
            auto result = sum(&edit->patch, common, width, selected);
            auto arms = data;
            for (int k = 0; k < GetSize(arms); ++k) {
                if (!rests.count(sources[k])) continue;
                for (int j = 0; j < GetSize(arms[k]); ++j) {
                    auto src = drivers.find(arms[k][j]);
                    if (src != drivers.end() && src->second.cell == rows[sources[k]].root)
                        arms[k][j] = result[src->second.offset];
                }
            }
            edit->removed.push_back(cell);
            edit->original = cell->getPort(ID::Y);
            edit->replacement = select_words(&edit->patch, arms, s);
            search.offer(std::move(edit));
        }
    }
};

} // namespace

void expression_choices(Module *module, const Operators &ops, Visibility &proof, RewriteSearch &search,
                        bool refine_group)
{
    if (std::none_of(ops.begin(), ops.end(), [](const auto &entry) { return entry.second.macc.terms.size() > 1; }))
        return;
    Expressions expressions(ops, proof, search);
    auto sums = expressions.shared_sums();
    for (const auto &sum : sums)
        expressions.offer_sum(sum);
    for (auto cell : module->selected_cells())
        if (cell->type.in(ID($mux), ID($pmux), ID($_MUX_)) && !cell->get_bool_attribute(ID::keep))
            expressions.factor_mux(cell);
    // Price a common sum inside the best original compatible group touching it.
    // Other group members keep their original guards and operand choices.
    if (sums.empty()) return;
    dict<Cell *, int> best_group_for;
    auto &pool = search.joint_pool;
    for (int id = 0; id < GetSize(pool); ++id) {
        const Rewrite &edit = *pool[id].second;
        if (std::string_view(edit.kind) != "share") continue;
        for (Cell *cell : edit.removed) {
            auto known = best_group_for.find(cell);
            if (known == best_group_for.end() || pool[id].first < pool[known->second].first)
                best_group_for[cell] = id;
        }
    }
    for (const auto &sum : sums) {
        int best = -1;
        for (const auto &member : sum.members) {
            auto found = best_group_for.find(member.row->root);
            if (found != best_group_for.end() &&
                (best < 0 || std::make_pair(pool[found->second].first, found->second) <
                             std::make_pair(pool[best].first, best)))
                best = found->second;
        }
        if (best < 0) continue;
        Group group;
        for (auto cell : pool[best].second->removed) group.push_back(cell->name);
        std::sort(group.begin(), group.end());
        expressions.offer_sum(sum, group);
    }
}
} // namespace xls_share
