#pragma once

#include "routes.h"

YOSYS_NAMESPACE_BEGIN

namespace matrix {

enum Kind { Add, Sub, Mul, Mux, PMux, Other };

inline Kind kind(Cell *cell)
{
    if (cell->type == ID($add)) return Add;
    if (cell->type == ID($sub)) return Sub;
    if (cell->type == ID($mul)) return Mul;
    if (cell->type == ID($mux)) return Mux;
    if (cell->type == ID($pmux)) return PMux;
    return Other;
}

struct Row {
    Cell *cell;
    Kind kind;
    SigSpec a, b, y, select;
    bool sign;
    dict<int, int> inputs;
    int consumers = 0;
    int demand = 0;
};

class Graph {
public:
    Module *module;
    ModWalker walker;
    matrix::Guards guards;
    Routes::Projections projected;
    std::vector<Row> rows;

    explicit Graph(Module *module) : module(module), walker(module->design, module), guards(walker)
    {
        std::vector<Cell *> cells;
        for (auto cell : module->cells())
            cells.push_back(cell);
        std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) {
            return a->name.str() < b->name.str();
        });

        for (auto cell : cells) {
            const Kind type = kind(cell);
            if (type == Other || cell->get_bool_attribute(ID::keep))
                continue;
            SigSpec y = walker.sigmap(cell->getPort(ID::Y));
            if (!unique_driver(cell, y))
                continue;
            SigSpec a = walker.sigmap(cell->getPort(ID::A));
            SigSpec b = walker.sigmap(cell->getPort(ID::B));
            const bool arithmetic = type <= Mul;
            bool sign = arithmetic && cell->getParam(ID::A_SIGNED).as_bool() &&
                cell->getParam(ID::B_SIGNED).as_bool();
            SigSpec select;
            if (!arithmetic)
                select = walker.sigmap(cell->getPort(ID::S));
            index[cell] = GetSize(rows);
            rows.push_back({cell, type, a, b, y, select, sign, {}});
        }
        // Unsupported cell ports, kept wires and module outputs are unconditional sinks.
        for (const auto &bit : walker.signal_outputs)
            seed(bit);
        for (auto wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : walker.sigmap(SigSpec(wire)))
                    seed(bit);
        for (const auto &[cell, inputs] : walker.cell_inputs)
            if (!index.count(cell))
                for (SigBit bit : inputs)
                    seed(bit);

        for (auto &row : rows)
            dependencies(row);
        for (const auto &row : rows)
            for (auto [source, mask] : row.inputs)
                ++rows[source].consumers;
        propagate();
    }

    int row_for(Cell *cell) const { return index.at(cell, -1); }

    SigSpec binding_operand(const SigSpec &word, int width)
    {
        // Numeric truncation preserves the low bits. RTLIL arithmetic still
        // propagates an undefined high operand bit to every output bit.
        if (GetSize(word) > width && guards.definitely_defined(word.extract(width, GetSize(word) - width)))
            return word.extract(0, width);
        return word;
    }

    bool independent(const std::vector<std::pair<int, bool>> &group, const pool<SigBit> &inputs) const
    {
        pool<Cell *> outputs;
        for (auto [row, swapped] : group)
            outputs.insert(rows[row].cell);

        std::vector<Cell *> pending;
        pool<Cell *> visited;
        auto add_drivers = [&](SigBit bit) {
            auto it = walker.signal_drivers.find(bit);
            if (it != walker.signal_drivers.end())
                for (const auto &driver : it->second)
                    if (visited.insert(driver.cell).second)
                        pending.push_back(driver.cell);
        };

        for (SigBit bit : inputs)
            add_drivers(bit);
        for (std::size_t i = 0; i < pending.size(); ++i) {
            Cell *cell = pending[i];
            if (outputs.count(cell))
                return false;
            auto it = walker.cell_inputs.find(cell);
            if (it != walker.cell_inputs.end())
                for (SigBit bit : it->second)
                    add_drivers(bit);
        }
        return true;
    }

private:
    dict<Cell *, int> index;

    bool unique_driver(Cell *cell, const SigSpec &word) const
    {
        for (SigBit bit : word) {
            auto it = walker.signal_drivers.find(bit);
            if (walker.signal_inputs.count(bit) || it == walker.signal_drivers.end() ||
                it->second.size() != 1 || it->second.begin()->cell != cell)
                return false;
        }
        return !word.empty();
    }

    int source_of(SigBit bit) const
    {
        auto drivers = walker.signal_drivers.find(bit);
        if (drivers == walker.signal_drivers.end() || drivers->second.size() != 1)
            return -1;
        return index.at(drivers->second.begin()->cell, -1);
    }

    void seed(SigBit bit)
    {
        int source = source_of(bit);
        if (source >= 0)
            rows[source].demand = 1;
    }

    void edge(Row &row, const SigSpec &word, int guard)
    {
        if (guard == 0)
            return;
        for (SigBit bit : word) {
            int source = source_of(bit);
            if (source >= 0) {
                int &condition = row.inputs[source];
                condition = guards.bdd.either(condition, guard);
            }
        }
    }

    void dependencies(Row &row)
    {
        if (row.kind <= Mul) {
            edge(row, row.a, 1);
            edge(row, row.b, 1);
            return;
        }

        edge(row, row.select, 1);
        int fallback = 1;
        int width = GetSize(row.y);
        for (int i = 0; i < GetSize(row.select); ++i) {
            auto [low, high] = guards.predicate(row.select[i]);
            edge(row, row.b.extract(i * width, width), high);
            fallback = guards.bdd.both(fallback, low);
        }
        edge(row, row.a, fallback);
    }

    void propagate()
    {
        std::vector<int> pending;
        for (int i = 0; i < GetSize(rows); ++i)
            if (rows[i].consumers == 0)
                pending.push_back(i);
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto &row = rows[pending[i]];
            for (auto [source, mask] : row.inputs) {
                auto &input = rows[source];
                input.demand = guards.bdd.either(input.demand, guards.bdd.both(row.demand, mask));
                if (--input.consumers == 0)
                    pending.push_back(source);
            }
        }
        // The unresolved region includes word cycles and everything they can read.
        for (auto &row : rows)
            if (row.consumers)
                row.demand = 1;
    }
};

} // namespace matrix

YOSYS_NAMESPACE_END
