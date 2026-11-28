#include "candidates.h"

#include <map>
#include <numeric>
#include <set>
#include <tuple>

USING_YOSYS_NAMESPACE
namespace native_share {
using namespace xls_share;

namespace {

struct Source {
    Cell *cell = nullptr;
    int offset = 0;
};

struct Arm {
    int index;
    Arithmetic arithmetic;
};

struct Group {
    int offset;
    std::vector<int> arms;
    std::vector<Binding> layouts;
};

struct Segment {
    std::vector<SigSpec> words;
    std::vector<Source> sources;
    std::vector<Group> groups;
    std::vector<int> primary;
};

struct Selector {
    Cell *cell;
    SigSpec controls;
    bool parallel, one_hot;
    std::vector<Segment> segments;
};

struct Move {
    int segment, group, variant;
    auto operator<=>(const Move &) const = default;
};

struct Edit {
    std::unique_ptr<Plan> rewrite;
    dict<Cell *, int> covered;
};

Source source_at(SigBit bit, const ModWalker &walker, const Operators &ops)
{
    auto drivers = walker.signal_drivers.find(bit);
    if (drivers != walker.signal_drivers.end() && drivers->second.size() == 1) {
        auto driver = *drivers->second.begin();
        if (driver.port == ID::Y && ops.count(driver.cell))
            return {driver.cell, driver.offset};
    }
    return {};
}

bool defined(const SigSpec &word, Visibility &proof)
{
    for (auto bit : word)
        if (!proof.defined_bit(bit))
            return false;
    return true;
}

std::vector<Arithmetic> identities(const SigSpec &word, const std::vector<Arm> &members,
                                   int offset, Visibility &proof)
{
    std::vector<Arithmetic> result;
    pool<std::tuple<SigSpec, bool, bool>> seen;
    for (const auto &member : members)
        for (const auto &term : member.arithmetic.macc.terms) {
            if (term.do_subtract)
                continue;
            bool product = !term.in_b.empty();
            for (const auto *factor : {&term.in_a, &term.in_b}) {
                if (factor->empty())
                    continue;
                auto extended = *factor;
                extended.extend_u0(offset + GetSize(word), term.is_signed);
                if (extended.extract(offset, GetSize(word)) != word ||
                    !seen.insert({*factor, term.is_signed, product}).second ||
                    !defined(*factor, proof))
                    continue;
                Macc macc;
                macc.terms.push_back({*factor, product ? SigSpec(Const(1, 2)) : SigSpec(),
                                      term.is_signed, false});
                result.push_back({std::move(macc), member.arithmetic.width});
            }
        }
    return result;
}

void align_segment(Segment &segment, const Operators &ops, Visibility &proof)
{
    std::map<int, std::vector<Arm>> aligned;
    for (int arm = 0; arm < GetSize(segment.sources); ++arm) {
        const auto &source = segment.sources[arm];
        if (source.cell)
            aligned[source.offset].push_back({arm, ops.at(source.cell)});
    }
    auto add = [&](int offset, std::vector<Arm> members) {
        if (GetSize(members) > source_limit+1)
            return;
        pool<Cell *> distinct;
        bool identity = false;
        std::sort(members.begin(), members.end(), [](const Arm &a, const Arm &b) {
            return a.index < b.index;
        });
        Group group{offset, {}, {}};
        std::vector<Arithmetic> choices;
        for (auto &member : members) {
            if (auto cell = segment.sources[member.index].cell)
                distinct.insert(cell);
            else
                identity = true;
            group.arms.push_back(member.index);
            choices.push_back(std::move(member.arithmetic));
        }
        if (distinct.size() < 2 && !(distinct.size() == 1 && identity))
            return;
        group.layouts = operand_bindings(choices, candidate_limit);
        segment.groups.push_back(std::move(group));
    };
    pool<int> used;
    for (const auto &[offset, all] : aligned)
        for (int start = 0; start < GetSize(all); start += source_limit+1) {
            int end = std::min(start+source_limit+1, GetSize(all));
            std::vector<Arm> arithmetic(all.begin()+start, all.begin()+end);
            auto combined = arithmetic;
            std::vector<std::pair<int, std::vector<Arithmetic>>> direct;
            for (int i = 0; i < GetSize(segment.words) && GetSize(combined) < source_limit+1; ++i)
                if (!segment.sources[i].cell) {
                    auto matches = identities(segment.words[i], arithmetic, offset, proof);
                    if (matches.empty())
                        continue;
                    if (!used.count(i))
                        combined.push_back({i, matches.front()});
                    direct.emplace_back(i, std::move(matches));
                }
            int before = GetSize(segment.groups);
            add(offset, combined);
            if (GetSize(segment.groups) != before) {
                segment.primary.push_back(before);
                for (const auto &member : combined)
                    used.insert(member.index);
            }
            if (combined.size() != arithmetic.size())
                add(offset, arithmetic);

            // Preserve the alternatives for both a direct factor and a
            // smaller arm subset. The complete selector is priced for each.
            for (const auto &[arm, matches] : direct)
                for (const auto &match : matches) {
                    auto next = combined;
                    auto found = std::find_if(next.begin(), next.end(), [&](const Arm &a) {
                        return a.index == arm;
                    });
                    if (found == next.end())
                        next.push_back({arm, match});
                    else if (&match != &matches.front())
                        found->arithmetic = match;
                    else
                        continue;
                    add(offset, std::move(next));
                }
            if (arithmetic.size() > 2)
                for (int i = 1; i < GetSize(arithmetic); ++i)
                    add(offset, {arithmetic[0], arithmetic[i]});
        }
}

Selector read_selector(Cell *cell, const Operators &ops, Visibility &proof)
{
    const auto &map = proof.walker.sigmap;
    auto controls = map(cell->getPort(ID::S));
    bool parallel = cell->type == ID($pmux);
    Selector result{cell, controls, parallel, !parallel, {}};
    int width = GetSize(cell->getPort(ID::Y));
    std::vector<SigSpec> words{map(cell->getPort(ID::A))};
    auto packed = map(cell->getPort(ID::B));
    for (int i = 0; i < GetSize(controls); ++i)
        words.push_back(packed.extract(i*width, width));

    std::vector<std::vector<Source>> sources;
    bool arithmetic = false;
    for (const auto &word : words) {
        auto &row = sources.emplace_back();
        for (auto bit : word) {
            auto source = source_at(bit, proof.walker, ops);
            arithmetic |= source.cell != nullptr;
            row.push_back(source);
        }
    }
    if (!arithmetic || !defined(controls, proof))
        return result;
    for (int start = 0; start < width;) {
        int end = start+1;
        for (; end < width; ++end)
            if (!std::all_of(sources.begin(), sources.end(), [&](const auto &row) {
                    const auto &a = row[start], &b = row[end];
                    return a.cell == b.cell && (!a.cell || b.offset == a.offset+end-start);
                }))
                break;
        auto &segment = result.segments.emplace_back();
        for (int arm = 0; arm < GetSize(words); ++arm) {
            segment.words.push_back(words[arm].extract(start, end-start));
            segment.sources.push_back(sources[arm][start]);
        }
        align_segment(segment, ops, proof);
        start = end;
    }
    if (parallel)
        result.one_hot = proof.parallel_select(controls);
    return result;
}

std::vector<Word> plan_words(const std::vector<SigSpec> &inputs)
{
    std::vector<Word> result;
    result.reserve(inputs.size());
    for (const auto &input : inputs) result.push_back(word(input));
    return result;
}

Word same_selector(Plan &plan, const std::vector<Word> &arms,
                   const Selector &selector, bool can_fold)
{
    const auto &fallback = arms.front();
    if (fallback.empty() ||
        (can_fold && std::all_of(arms.begin()+1, arms.end(), [&](const Word &arm) {
            return arm == fallback;
        })))
        return fallback;
    Word data;
    for (auto arm = arms.begin()+1; arm != arms.end(); ++arm)
        data.insert(data.end(), arm->begin(), arm->end());
    return plan.add({selector.parallel ? ID($pmux) : ID($mux), GetSize(fallback),
                     fallback, std::move(data), word(selector.controls)});
}

Edit build(const Selector &selector, const std::vector<Move> &moves)
{
    Edit edit{std::make_unique<Plan>("lift"), {}};
    auto &plan = *edit.rewrite;
    plan.removed.push_back(selector.cell);
    plan.original = selector.cell->getPort(ID::Y);
    for (int i = 0; i < GetSize(selector.segments); ++i) {
        const auto &segment = selector.segments[i];
        auto values = plan_words(segment.words);
        bool full = false;
        for (const auto &move : moves) {
            if (move.segment != i)
                continue;
            const auto &group = segment.groups[move.group];
            const auto &binding = group.layouts[move.variant];
            full = selector.one_hot && group.arms.size() == values.size();
            Word guards;
            for (int j = 1; j < GetSize(group.arms); ++j)
                guards.push_back({selector.controls[group.arms[j]-1]});
            dict<std::vector<SigSpec>, Word> shared_inputs;
            auto output = binding.emit(plan, guards, [&](const std::vector<SigSpec> &operands) {
                auto found = shared_inputs.find(operands);
                if (found != shared_inputs.end())
                    return found->second;
                auto routed = full ? same_selector(plan, plan_words(operands), selector, true)
                                   : select_words(plan, operands, guards);
                return shared_inputs[operands] = std::move(routed);
            });
            auto start = output.begin() + group.offset;
            Word shared(start, start + GetSize(values[0]));
            for (int arm : group.arms) {
                values[arm] = shared;
                if (auto producer = segment.sources[arm].cell)
                    edit.covered[producer] += GetSize(shared);
            }
        }
        auto result = full ? values.front() : same_selector(plan, values, selector, selector.one_hot);
        plan.replacement.insert(plan.replacement.end(), result.begin(), result.end());
    }
    return edit;
}

std::vector<Edit> edits(const Selector &selector)
{
    std::vector<Move> base;
    for (int i = 0; i < GetSize(selector.segments); ++i)
        for (int group : selector.segments[i].primary)
            base.push_back({i, group, 0});
    if (base.empty())
        return {};

    std::vector<std::vector<Move>> shapes{base};
    for (int i = 0; i < GetSize(selector.segments); ++i) {
        const auto &segment = selector.segments[i];
        for (int group = 0; group < GetSize(segment.groups) &&
                            GetSize(shapes) < candidate_limit; ++group) {
            if (std::find(segment.primary.begin(), segment.primary.end(), group) != segment.primary.end())
                continue;
            auto next = base;
            const auto &arms = segment.groups[group].arms;
            std::erase_if(next, [&](const Move &move) {
                if (move.segment != i)
                    return false;
                const auto &other = segment.groups[move.group].arms;
                return std::any_of(arms.begin(), arms.end(), [&](int arm) {
                    return std::binary_search(other.begin(), other.end(), arm);
                });
            });
            next.push_back({i, group, 0});
            shapes.push_back(std::move(next));
        }
    }

    std::vector<Edit> result;
    std::set<std::vector<Move>> seen;
    auto append = [&](std::vector<Move> moves) {
        if (GetSize(result) >= candidate_limit)
            return;
        std::sort(moves.begin(), moves.end());
        if (seen.insert(moves).second)
            result.push_back(build(selector, moves));
    };
    // Interleave different arm sets with alternative wirings of the same set.
    for (int level = 0; level < candidate_limit && GetSize(result) < candidate_limit; ++level)
        for (int shape = 0; shape < GetSize(shapes) && shape <= level; ++shape) {
            const auto &moves = shapes[shape];
            int variant = level-shape;
            if (!variant) {
                append(moves);
                continue;
            }
            for (int i = 0; i < GetSize(moves); ++i) {
                const auto &move = moves[i];
                if (variant >= GetSize(selector.segments[move.segment].groups[move.group].layouts))
                    continue;
                auto next = moves;
                next[i].variant = variant;
                append(std::move(next));
            }
        }
    return result;
}

} // namespace

void lifts(const Operators &ops, Visibility &proof, const Offer &offer)
{
    std::vector<Cell *> selectors;
    for (auto cell : proof.walker.module->selected_cells())
        if (cell->type.in(ID($mux), ID($pmux), ID($_MUX_)) &&
            !proof.boundaries.count(cell) && !cell->get_bool_attribute(ID::keep))
            selectors.push_back(cell);
    std::sort(selectors.begin(), selectors.end(), [](Cell *a, Cell *b) {
        return a->name.str() < b->name.str();
    });

    std::vector<std::vector<Edit>> all;
    std::map<std::string, std::pair<Cell *, std::vector<int>>> uses;
    for (auto cell : selectors) {
        auto options = edits(read_selector(cell, ops, proof));
        if (options.empty())
            continue;
        pool<Cell *> producers;
        for (const auto &option : options)
            for (const auto &[producer, bits] : option.covered)
                producers.insert(producer);
        for (auto producer : producers) {
            auto &use = uses[producer->name.str()];
            use.first = producer;
            use.second.push_back(GetSize(all));
        }
        all.push_back(std::move(options));
    }

    std::set<std::vector<std::pair<int, int>>> seen;
    auto joint = [&](const std::vector<std::pair<int, int>> &plan) {
        if (GetSize(plan) < 2 || !seen.insert(plan).second)
            return;
        auto rewrite = std::make_unique<Plan>("joint_lift");
        for (const auto &[selector, variant] : plan)
            rewrite->append(*all[selector][variant].rewrite);
        offer(std::move(rewrite), nullptr);
    };

    std::vector<int> parent(all.size());
    std::iota(parent.begin(), parent.end(), 0);
    auto find_root = [&](int i) {
        while (parent[i] != i) {
            parent[i] = parent[parent[i]];
            i = parent[i];
        }
        return i;
    };
    for (const auto &[name, use] : uses) {
        const auto &[producer, consumers] = use;
        if (GetSize(consumers) < 2)
            continue;
        std::vector<std::pair<int, int>> plan;
        std::vector<std::vector<int>> variants;
        for (int index : consumers) {
            parent[find_root(index)] = find_root(consumers.front());
            std::vector<int> ordered;
            for (int i = 0; i < GetSize(all[index]); ++i)
                if (all[index][i].covered.count(producer))
                    ordered.push_back(i);
            std::stable_sort(ordered.begin(), ordered.end(), [&](int a, int b) {
                return all[index][a].covered.at(producer) > all[index][b].covered.at(producer);
            });
            plan.emplace_back(index, ordered.front());
            variants.push_back(std::move(ordered));
        }
        joint(plan);
        int offered = 1;
        for (int variant = 1; variant < candidate_limit && offered < candidate_limit; ++variant)
            for (int i = 0; i < GetSize(plan) && offered < candidate_limit; ++i)
                if (variant < GetSize(variants[i])) {
                    auto next = plan;
                    next[i].second = variants[i][variant];
                    joint(next);
                    ++offered;
                }
    }

    std::map<int, std::vector<std::pair<int, int>>> components;
    for (int i = 0; i < GetSize(all); ++i)
        components[find_root(i)].emplace_back(i, 0);
    for (const auto &[root, plan] : components)
        joint(plan);
    for (auto &options : all)
        for (auto &option : options)
            offer(std::move(option.rewrite), nullptr);
}

} // namespace native_share
