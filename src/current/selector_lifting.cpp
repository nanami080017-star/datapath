#include "selector_lifting.h"

namespace xls_share {

struct Source {
    Cell *op = nullptr;
    int offset = 0;
};

struct LiftedSelection {
    SigSpec result;
    int depth = 0;
};

using CoverUse = std::function<void(Cell *, int, int, int)>;

// Virtual selectors inherit the root binding's proved one-hot controls.
// Only original producers are matched, so their outside uses stay intact.
static LiftedSelection lift_selection(Module *patch, const std::vector<SigSpec> &values,
                                      const SigSpec &controls, const Operators &ops, Visibility &proof,
                                      pool<Cell *> *active, const OperandRoute &route = {},
                                      const CoverUse &cover = {})
{
    if (controls.empty() || values.front().empty() ||
        std::all_of(values.begin()+1, values.end(), [&](const auto &word) { return word == values[0]; }))
        return {};

    const auto &walker = proof.walker;
    int width = GetSize(values.front());
    std::vector<std::vector<Source>> sources;
    pool<Cell *> branch_ops;
    for (const auto &value : values) {
        std::vector<Source> row;
        for (auto bit : value) {
            Source source;
            auto drivers = walker.signal_drivers.find(bit);
            if (drivers != walker.signal_drivers.end() && drivers->second.size() == 1) {
                auto driver = *drivers->second.begin();
                if (driver.port == ID::Y && ops.count(driver.cell) &&
                    (!active || !active->count(driver.cell))) {
                    source = {driver.cell, driver.offset};
                    branch_ops.insert(driver.cell);
                }
            }
            row.push_back(source);
        }
        sources.push_back(std::move(row));
    }
    if (branch_ops.empty())
        return {};

    // Values already read by a bound expression form its input boundary.
    pool<SigSpec> operands;
    for (auto op : branch_ops)
        for (const auto &term : ops.at(op).macc.terms) {
            operands.insert(term.in_a);
            operands.insert(term.in_b);
        }
    for (int arm = 0; arm < GetSize(values); ++arm)
        if (operands.count(values[arm]))
            std::fill(sources[arm].begin(), sources[arm].end(), Source{});

    LiftedSelection lifted;
    std::vector<std::vector<SigSpec>> segments;
    for (int start = 0; start < width;) {
        int end = start+1;
        for (; end < width; ++end)
            if (!std::all_of(sources.begin(), sources.end(), [&](const auto &row) {
                    const auto &a = row[start], &b = row[end];
                    return a.op == b.op && (!a.op || b.offset == a.offset + end - start);
                }))
                break;

        int size = end-start;
        std::vector<SigSpec> data;
        std::map<int, std::vector<int>> groups;
        for (int arm = 0; arm < GetSize(values); ++arm) {
            data.push_back(values[arm].extract(start, size));
            auto source = sources[arm][start];
            if (source.op) groups[source.offset].push_back(arm);
        }

        for (const auto &[offset, members] : groups) {
            std::vector<std::pair<int, Arithmetic>> terms;
            pool<Cell *> distinct;
            pool<SigSpec> addends;
            for (int arm : members) {
                auto op = sources[arm][start].op;
                const auto &choice = ops.at(op);
                terms.emplace_back(arm, choice);
                distinct.insert(op);
                if (offset == 0)
                    for (const auto &term : choice.macc.terms)
                        if (!term.do_subtract && term.in_b.empty()) {
                            auto addend = term.in_a;
                            addend.extend_u0(size, term.is_signed);
                            addends.insert(std::move(addend));
                        }
            }

            // A direct branch can share an existing positive addend.
            for (int arm = 0; arm < GetSize(data); ++arm)
                if (!sources[arm][start].op && addends.count(data[arm]) &&
                    std::all_of(data[arm].begin(), data[arm].end(),
                                [&](SigBit bit) { return proof.defined_bit(bit).has_value(); })) {
                    Macc macc;
                    macc.terms.push_back({data[arm], {}, false, false});
                    terms.emplace_back(arm, Arithmetic{std::move(macc), size});
                }
            if (distinct.size() < 2 && terms.size() == members.size())
                continue;
            if (!lifted.depth && cover && !proof.parallel_select(controls))
                return {};

            std::sort(terms.begin(), terms.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            SigSpec guards;
            std::vector<Arithmetic> choices;
            for (auto &[arm, macc] : terms) {
                if (!choices.empty()) guards.append(controls[arm-1]);
                choices.push_back(std::move(macc));
            }
            OperandRoute child_route;
            if (route) {
                child_route = [&](const std::vector<SigSpec> &words) {
                    // Outside these arms the parent never consumes the shared slice.
                    std::vector<SigSpec> parent(values.size(), words.front());
                    for (int i = 0; i < GetSize(terms); ++i)
                        parent[terms[i].first] = words[i];
                    return route(parent);
                };
            }
            int child_depth = 0;
            SigSpec y;
            auto binding = plan_arithmetic(choices, guards);
            if (active) {
                // Word-level cycles can exist even when individual bits are acyclic.
                for (auto op : distinct) active->insert(op);
                y = binding.emit(patch, guards, [&](const std::vector<SigSpec> &words) {
                    auto child = lift_selection(patch, words, guards, ops, proof, active, child_route);
                    child_depth = std::max(child_depth, child.depth);
                    if (child.depth) return child.result;
                    return child_route ? child_route(words) : select_words(patch, words, guards);
                });
                for (auto op : distinct) active->erase(op);
            } else {
                y = binding.emit(patch, guards, child_route);
            }

            for (const auto &[arm, macc] : terms)
                data[arm] = y.extract(offset, size);
            if (cover)
                for (int arm : members) cover(sources[arm][start].op, arm, start, end);
            lifted.depth = std::max(lifted.depth, 1 + child_depth);
        }
        segments.push_back(std::move(data));
        start = end;
    }

    if (lifted.depth)
        for (const auto &data : segments)
            lifted.result.append(route ? route(data) : select_words(patch, data, controls));
    return lifted;
}

SigSpec bind_with_lifting(Module *patch, const ArithmeticBinding &binding, const SigSpec &guards,
                          const Operators &ops, Visibility &proof, int &lift_depth,
                          const OperandRoute &route, const std::vector<Cell *> &bound)
{
    pool<Cell *> active(bound.begin(), bound.end());
    return binding.emit(patch, guards, [&](const std::vector<SigSpec> &words) {
        auto lifted = lift_selection(patch, words, guards, ops, proof, &active, route);
        lift_depth = std::max(lift_depth, lifted.depth);
        if (lifted.depth) return lifted.result;
        return route ? route(words) : select_words(patch, words, guards);
    });
}

SelectorEdits selector_edits(Cell *mux, const Operators &ops, Visibility &proof,
                                    dict<Use, int> &covered, pool<Cell *> &producers, int edit)
{
    const auto &map = proof.walker.sigmap;
    auto controls = map(mux->getPort(ID::S));
    auto original = mux->getPort(ID::Y);
    int width = GetSize(original);
    std::vector<SigSpec> values{map(mux->getPort(ID::A))};
    auto branches = map(mux->getPort(ID::B));
    for (int i = 0; i < GetSize(controls); ++i)
        values.push_back(branches.extract(i*width, width));

    auto cover = [&](Cell *op, int arm, int start, int end) {
        producers.insert(op);
        auto port = arm == 0 ? ID::A : ID::B;
        int base = arm == 0 ? 0 : (arm-1)*width;
        for (int bit = start; bit < end; ++bit)
            covered[Use(mux, port, base+bit)] = edit;
    };
    auto make_edit = [&]() {
        auto rewrite = std::make_unique<Rewrite>("lift");
        rewrite->original = original;
        rewrite->removed.push_back(mux);
        return rewrite;
    };
    pool<Cell *> active;
    auto expanded = make_edit();
    auto lifted = lift_selection(&expanded->patch, values, controls, ops, proof, &active, {}, cover);
    if (!lifted.depth) return {};
    expanded->replacement = std::move(lifted.result);
    if (lifted.depth == 1) return {std::move(expanded), {}};

    auto direct = make_edit();
    direct->replacement = lift_selection(&direct->patch, values, controls, ops, proof, nullptr).result;
    return {std::move(direct), std::move(expanded)};
}

} // namespace xls_share
