#pragma once

#include "binding_graph.h"
#include <optional>

YOSYS_NAMESPACE_BEGIN

namespace matrix {

struct AffineTerm {
    SigSpec signal;
    bool negative;
};

struct AffineRow {
    int root;
    std::vector<AffineTerm> terms;
    pool<Cell *> cells;
};

class AffineRows {
public:
    explicit AffineRows(Graph &graph) : graph(graph), observed(graph.walker.signal_outputs)
    {
        for (auto wire : graph.module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : graph.walker.sigmap(SigSpec(wire)))
                    observed.insert(bit);
    }

    AffineRow extract(int root)
    {
        AffineRow result{root, {}, {}};
        const auto &row = graph.rows[root];
        int width = GetSize(row.y);
        auto inputs = operands(row, width);
        if (!inputs)
            return result;

        // Every absorbed cell has one operand use. The worklist traverses a
        // tree of sums in Z/(2^width), with signs carried down subtraction edges.
        std::vector<Pending> pending;
        auto expand = [&](const Row &source, Operands values, bool negative) {
            result.cells.insert(source.cell);
            pending.push_back({std::move(values.b), source.cell, ID::B, negative != (source.kind == Sub)});
            pending.push_back({std::move(values.a), source.cell, ID::A, negative});
        };
        expand(row, std::move(*inputs), false);
        while (!pending.empty()) {
            auto next = std::move(pending.back());
            pending.pop_back();
            if (next.value.source >= 0) {
                const auto &source = graph.rows[next.value.source];
                if (!result.cells.count(source.cell) && owned_by(source, next.consumer, next.port)) {
                    auto nested = operands(source, width);
                    if (nested) {
                        expand(source, std::move(*nested), next.negative);
                        continue;
                    }
                }
            }
            result.terms.push_back({std::move(next.value.signal), next.negative});
        }
        return result;
    }

private:
    struct Operand {
        SigSpec signal;
        int source;
    };

    struct Operands {
        Operand a, b;
    };

    struct Pending {
        Operand value;
        Cell *consumer;
        IdString port;
        bool negative;
    };

    Graph &graph;
    pool<SigBit> observed;

    int low_prefix_source(const SigSpec &signal) const
    {
        auto driver = graph.walker.signal_drivers.find(signal[0]);
        if (driver == graph.walker.signal_drivers.end() || GetSize(driver->second) != 1)
            return -1;
        const auto &port = *driver->second.begin();
        int source = graph.row_for(port.cell);
        if (source < 0 || port.port != ID::Y || port.offset != 0)
            return -1;
        const auto &row = graph.rows[source];
        if (row.kind > Sub || GetSize(row.y) < GetSize(signal) ||
            row.y.extract(0, GetSize(signal)) != signal)
            return -1;
        return source;
    }

    std::optional<Operand> operand(const SigSpec &word, int width, bool sign)
    {
        SigSpec signal = word;
        signal.extend_u0(width, sign && !word.empty());
        int source = GetSize(word) >= width ? low_prefix_source(signal) : -1;
        if (GetSize(word) > width) {
            const SigSpec *sum = source >= 0 ? &graph.rows[source].y : nullptr;
            pool<SigBit> retained;
            for (SigBit bit : signal)
                retained.insert(bit);
            SigSpec discarded;
            for (int i = width; i < GetSize(word); ++i) {
                // Add/sub yields an entirely undefined word when any input
                // bit is undefined. Its discarded high bits can only be
                // undefined when its retained low bits already are.
                if (sum && i < GetSize(*sum) && word[i] == (*sum)[i])
                    continue;
                if (!retained.count(word[i]))
                    discarded.append(word[i]);
            }
            if (!graph.guards.definitely_defined(discarded))
                return std::nullopt;
        }
        return Operand{std::move(signal), source};
    }

    std::optional<Operands> operands(const Row &row, int width)
    {
        auto a = operand(row.a, width, row.sign);
        auto b = operand(row.b, width, row.sign);
        if (!a || !b)
            return std::nullopt;
        return Operands{std::move(*a), std::move(*b)};
    }

    bool owned_by(const Row &source, Cell *consumer, IdString port) const
    {
        for (SigBit bit : source.y) {
            if (observed.count(bit))
                return false;
            auto users = graph.walker.signal_consumers.find(bit);
            if (users != graph.walker.signal_consumers.end())
                for (const auto &use : users->second)
                    if (use.cell != consumer || use.port != port)
                        return false;
        }
        return true;
    }
};

} // namespace matrix

YOSYS_NAMESPACE_END
