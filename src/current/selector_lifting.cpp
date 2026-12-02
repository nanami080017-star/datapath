#include "selector_lifting.h"
#include "selector_terms.h"

namespace xls_share {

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
    if (controls.empty()) return {};
    auto segments = lift_segments(values, ops, proof, active);
    LiftedSelection lifted;
    std::vector<std::vector<SigSpec>> routed;
    for (auto &segment : segments) {
        int size = segment.end - segment.start;
        std::vector<SigSpec> data;
        for (const auto &value : values)
            data.push_back(value.extract(segment.start, size));
        for (auto &[offset, members, terms, distinct] : segment.groups) {
            if (!lifted.depth && cover && !proof.parallel_select(controls))
                return {};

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
                for (int arm : members) {
                    auto driver = *proof.walker.signal_drivers.at(values[arm][segment.start]).begin();
                    cover(driver.cell, arm, segment.start, segment.end);
                }
            lifted.depth = std::max(lifted.depth, 1 + child_depth);
        }
        routed.push_back(std::move(data));
    }

    if (lifted.depth)
        for (const auto &data : routed)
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
