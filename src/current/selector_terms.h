#pragma once

#include "resource_sharing.h"
#include <map>

USING_YOSYS_NAMESPACE
namespace xls_share {

struct LiftGroup {
    int offset;
    std::vector<int> members;
    std::vector<std::pair<int, Arithmetic>> terms;
    std::vector<Cell *> producers;
};

struct LiftSegment {
    int start, end;
    std::vector<LiftGroup> groups;
};

inline std::vector<LiftSegment> lift_segments(const std::vector<SigSpec> &values,
                                              const Operators &ops, Visibility &proof,
                                              const pool<Cell *> *active)
{
    struct Source {
        Cell *op = nullptr;
        int offset = 0;
    };
    if (values.size() < 2 || values.front().empty() ||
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

    std::vector<LiftSegment> segments;
    bool any = false;
    for (int start = 0; start < width;) {
        int end = start+1;
        for (; end < width; ++end)
            if (!std::all_of(sources.begin(), sources.end(), [&](const auto &row) {
                    const auto &a = row[start], &b = row[end];
                    return a.op == b.op && (!a.op || b.offset == a.offset + end - start);
                }))
                break;

        int size = end-start;
        auto &segment = segments.emplace_back(LiftSegment{start, end, {}});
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
            std::sort(terms.begin(), terms.end(), [](const auto &a, const auto &b) {
                return a.first < b.first;
            });
            segment.groups.push_back({offset, members, std::move(terms),
                                      {distinct.begin(), distinct.end()}});
            any = true;
        }
        start = end;
    }
    if (!any) segments.clear();
    return segments;
}

} // namespace xls_share
