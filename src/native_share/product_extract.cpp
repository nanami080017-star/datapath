#include "candidates.h"
#include "../current/product_graph.h"

USING_YOSYS_NAMESPACE
namespace native_share {
namespace {

using namespace xls_share;
using namespace xls_share::product_expressions;

struct DefinedProducts {
    const Domain &domain;
    Visibility &proof;
    dict<int, bool> checked;

    bool of(int id)
    {
        auto found = checked.find(id);
        if (found != checked.end())
            return found->second;
        if (!defined_operands(domain.graph.nodes[id].cell, proof))
            return checked[id] = false;
        for (const auto &operand : domain.operands[id])
            if (operand.product && !of(operand.id))
                return checked[id] = false;
        return checked[id] = true;
    }
};

struct PlannedValue {
    Word bits;
    bool sign;
};

PlannedValue planned(Value value)
{
    return {word(value.bits), value.sign};
}

struct Materializer {
    const Domain &domain;
    const pool<Cell *> &affected;
    DefinedProducts &defined;
    Plan &plan;
    std::map<Factors, PlannedValue> made;

    PlannedValue multiply(PlannedValue a, PlannedValue b)
    {
        int width = std::min(domain.width, GetSize(a.bits) + GetSize(b.bits));
        bool sign = a.sign || b.sign;
        if (sign && !a.sign && GetSize(a.bits) < width)
            a.bits.push_back({SigBit(State::S0)});
        if (sign && !b.sign && GetSize(b.bits) < width)
            b.bits.push_back({SigBit(State::S0)});
        Node node{ID($macc_v2), width};
        node.terms.push_back({std::move(a.bits), std::move(b.bits), sign, false});
        return {plan.add(std::move(node)), sign};
    }

    std::optional<int> reusable(const std::vector<int> &sources)
    {
        for (int id : sources)
            if (!affected.count(domain.graph.nodes[id].cell) && defined.of(id))
                return id;
        return {};
    }

    PlannedValue build(const Factors &key)
    {
        if (key.size() == 1)
            return planned(domain.leaves[key.front()]);
        auto fresh = made.find(key);
        if (fresh != made.end())
            return fresh->second;
        auto old = domain.available.find(key);
        if (old != domain.available.end())
            if (auto id = reusable(old->second))
                return made[key] = planned(domain.old(*id));

        Factors part;
        for (const auto &[sub, value] : made)
            if (part.size() < sub.size() && sub.size() < key.size() && contains(key, sub))
                part = sub;
        for (const auto &[sub, sources] : domain.available)
            if (part.size() < sub.size() && sub.size() < key.size() &&
                contains(key, sub) && reusable(sources))
                part = sub;
        if (part.empty())
            part.assign(key.begin(), key.begin() + key.size()/2);
        auto a = build(part);
        auto b = build(difference(key, part));
        return made[key] = multiply(std::move(a), std::move(b));
    }
};

void ordered_factors(const Domain &domain, int id, Factors &output)
{
    for (const auto &operand : domain.operands[id])
        if (operand.product)
            ordered_factors(domain, operand.id, output);
        else
            output.push_back(operand.id);
}

void extract(Domain &domain, Visibility &proof, const Offer &offer)
{
    const auto &graph = domain.graph;
    std::map<std::pair<int, int>, std::vector<int>> pairs;
    for (int root : domain.roots) {
        const auto &items = domain.form(root);
        for (int i = 0; i + 1 < GetSize(items); ++i) {
            if (i && items[i] == items[i-1]) continue;
            for (int j = i + 1; j < GetSize(items); ++j) {
                if (j > i + 1 && items[j] == items[j-1]) continue;
                pairs[{items[i], items[j]}].push_back(root);
            }
        }
    }

    DefinedProducts defined{domain, proof, {}};
    dict<int, pool<Cell *>> closes;
    for (const auto &[pair, group] : pairs) {
        if (group.size() < 2) continue;
        const Factors key{pair.first, pair.second};
        std::vector<int> roots;
        pool<Cell *> affected;
        for (int id : group) {
            if (affected.count(graph.nodes[id].cell) || !defined.of(id))
                continue;
            auto found = closes.find(id);
            if (found == closes.end())
                found = closes.emplace(id, graph.downstream({id})).first;
            const auto &downstream = found->second;
            if (std::any_of(roots.begin(), roots.end(), [&](int old) {
                    return downstream.count(graph.nodes[old].cell);
                }))
                continue;
            roots.push_back(id);
            affected.insert(downstream.begin(), downstream.end());
        }
        if (roots.size() < 2) continue;

        const auto anchor = std::find_if(roots.begin(), roots.end(), [&](int id) {
            return domain.form(id) == key;
        });
        std::optional<int> existing_pair;
        if (anchor != roots.end()) {
            existing_pair = *anchor;
            roots.erase(anchor);
        }
        bool has_cascade = std::any_of(roots.begin(), roots.end(), [&](int id) {
            return domain.form(id).size() > 3;
        });
        for (bool cascade : {false, true}) {
            if (cascade && !has_cascade) break;
            auto plan = std::make_unique<Plan>("product_extract");
            Materializer make{domain, affected, defined, *plan, {}};
            // An already observable exact pair is the shared value.
            if (existing_pair)
                make.made.emplace(key, planned(domain.old(*existing_pair)));
            const auto shared = make.build(key);
            for (int id : roots) {
                const auto &form = domain.form(id);
                auto value = make.made.find(form);
                if (value == make.made.end()) {
                    auto output = shared;
                    if (cascade) {
                        Factors ordered;
                        ordered_factors(domain, id, ordered);
                        // Erase one occurrence of each factored value, retaining
                        // the original operand order of the remaining products.
                        for (int factor : key)
                            ordered.erase(std::find(ordered.begin(), ordered.end(), factor));
                        for (int factor : ordered)
                            output = make.multiply(std::move(output), planned(domain.leaves[factor]));
                    } else {
                        auto rest = make.build(difference(form, key));
                        output = make.multiply(std::move(output), std::move(rest));
                    }
                    value = make.made.emplace(form, std::move(output)).first;
                }
                const auto &output = value->second;
                const auto fill = output.sign ? output.bits.back() : PlanBit{SigBit(State::S0)};
                const auto cell = graph.nodes[id].cell;
                plan->removed.push_back(cell);
                plan->original.append(cell->getPort(ID::Y));
                plan->replacement.insert(plan->replacement.end(), output.bits.begin(), output.bits.end());
                plan->replacement.insert(plan->replacement.end(), domain.width - GetSize(output.bits), fill);
            }
            offer(std::move(plan), nullptr);
        }
    }
}

} // namespace

void extract_products(const xls_share::Operators &ops, xls_share::Visibility &proof, const Offer &offer)
{
    ProductGraph graph(ops, proof.walker);
    std::map<int, int> widths;
    for (const auto &product : graph.nodes)
        if (product.boundary)
            ++widths[GetSize(product.output)];
    for (const auto &[width, count] : widths) {
        if (count < 2) continue;
        Domain domain(graph, width);
        extract(domain, proof, offer);
    }
}

} // namespace native_share
