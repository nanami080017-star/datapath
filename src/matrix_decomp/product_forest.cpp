#include "matrix_decomp.h"

#include "routes.h"
#include "../product_arithmetic/product_cost.h"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

static SigSpec compact(SigSpec bits, int width, bool sign)
{
    width = std::min(width, GetSize(bits));
    while (width > 1 && bits[width - 1] == (sign ? bits[width - 2] : SigBit(State::S0)))
        --width;
    return bits.extract(0, width);
}

static SigSpec resized(SigSpec bits, int width, bool sign)
{
    bits.extend_u0(width, sign);
    return bits;
}

struct Product {
    SigSpec output;
    bool sign;
    Cell *parent = nullptr;
};

struct Factor {
    SigSpec value;
    int width;
    int left = -1, right = -1;
    bool sign = false;
};

struct Row {
    Cell *root;
    std::vector<int> factors;
    std::vector<Cell *> internal;
};

struct Forest {
    Module *module;
    ModWalker walker;
    SigMap &map;
    matrix::Guards guards;
    matrix::Routes::Projections projections;
    pool<SigBit> visible;
    dict<Cell *, Product> products;
    pool<Cell *> scanned, interior;
    dict<SigSpec, int> atom_ids;
    std::vector<Factor> factors;
    std::vector<Row> rows;

    explicit Forest(Module *module, bool pairs_only = false)
        : module(module), walker(module->design, module), map(walker.sigmap), guards(walker)
    {
        visible = walker.signal_outputs;
        for (auto wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (auto bit : map(wire))
                    visible.insert(bit);

        std::vector<Cell *> ordered;
        for (auto cell : module->cells()) {
            if (cell->type != ID($mul) || cell->get_bool_attribute(ID::keep))
                continue;
            auto output = map(cell->getPort(ID::Y));
            if (!owns(cell, output))
                continue;
            auto product = Product{output, cell->getParam(ID::A_SIGNED).as_bool() &&
                                           cell->getParam(ID::B_SIGNED).as_bool()};
            if (!pairs_only) {
                std::pair<Cell *, IdString> parent;
                bool shared = false;
                for (auto bit : output) {
                    shared |= visible.count(bit);
                    auto it = walker.signal_consumers.find(bit);
                    if (it == walker.signal_consumers.end())
                        continue;
                    for (auto use : it->second) {
                        auto connection = std::make_pair(use.cell, use.port);
                        shared |= parent.first && parent != connection;
                        parent = connection;
                    }
                }
                if (!shared)
                    product.parent = parent.first;
            }
            products.emplace(cell, std::move(product));
            ordered.push_back(cell);
        }
        std::sort(ordered.begin(), ordered.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        for (auto cell : ordered) {
            if (pairs_only)
                scan_pair(cell);
            else
                scan(cell);
        }
    }

    Cell *driver(SigBit bit) const
    {
        auto it = walker.signal_drivers.find(bit);
        if (it == walker.signal_drivers.end() || GetSize(it->second) != 1 ||
            walker.signal_inputs.count(bit))
            return nullptr;
        return it->second.begin()->cell;
    }

    bool owns(Cell *cell, const SigSpec &output) const
    {
        pool<SigBit> seen;
        for (auto bit : output)
            if (driver(bit) != cell || !seen.insert(bit).second)
                return false;
        return true;
    }

    bool closed(const SigSpec &word, const pool<Cell *> &selectors) const
    {
        for (auto bit : word) {
            if (visible.count(bit))
                return false;
            auto it = walker.signal_consumers.find(bit);
            if (it == walker.signal_consumers.end())
                continue;
            for (auto use : it->second) {
                if (!selectors.count(use.cell) || !use.port.in(ID::A, ID::B))
                    return false;
                auto operand = map(use.cell->getPort(use.port));
                if (use.cell->type == ID($pmux) && use.port == ID::B) {
                    int width = GetSize(use.cell->getPort(ID::Y));
                    operand = operand.extract(width * (use.offset / width), width);
                }
                if (operand != word)
                    return false;
            }
        }
        return true;
    }

    int atom(const SigSpec &value)
    {
        auto [entry, fresh] = atom_ids.emplace(value, GetSize(factors));
        if (fresh)
            factors.push_back({value, GetSize(value)});
        return entry->second;
    }

    int flatten(Cell *owner, IdString port, int width, bool sign, Row &row, pool<Cell *> &active)
    {
        auto operand = compact(map(owner->getPort(port)), width, sign);
        auto child = driver(operand[0]);
        auto found = products.find(child);
        if (found != products.end() && found->second.parent == owner &&
            found->second.sign == sign && !interior.count(child) && !active.count(child)) {
            auto &product = found->second;
            int retained = std::min(GetSize(operand), GetSize(product.output));
            if (resized(product.output.extract(0, retained), width, sign) ==
                resized(operand, width, sign)) {
                int factor_start = GetSize(row.factors);
                int cell_start = GetSize(row.internal);
                row.internal.push_back(child);
                active.insert(child);
                int exact = flatten(child, ID::A, width, sign, row, active);
                exact += flatten(child, ID::B, width, sign, row, active);
                active.erase(child);
                if (retained >= std::min(width, exact))
                    return exact;
                row.factors.resize(factor_start);
                row.internal.resize(cell_start);
            }
        }
        row.factors.push_back(atom(operand));
        return GetSize(operand);
    }

    void scan(Cell *cell)
    {
        if (!scanned.insert(cell).second)
            return;
        auto &product = products.at(cell);
        if (products.count(product.parent))
            scan(product.parent);
        if (interior.count(cell))
            return;

        Row row{cell, {}, {}};
        pool<Cell *> active{cell};
        int width = GetSize(product.output);
        flatten(cell, ID::A, width, product.sign, row, active);
        flatten(cell, ID::B, width, product.sign, row, active);
        if (row.internal.empty() ||
            !guards.definitely_defined(map(cell->getPort(ID::A))) ||
            !guards.definitely_defined(map(cell->getPort(ID::B))))
            return;
        interior.insert(row.internal.begin(), row.internal.end());
        std::sort(row.factors.begin(), row.factors.end());
        rows.push_back(std::move(row));
    }

    void scan_pair(Cell *cell)
    {
        const auto &product = products.at(cell);
        SigSpec operands[2] = {map(cell->getPort(ID::A)), map(cell->getPort(ID::B))};
        for (auto &operand : operands) {
            if (!guards.definitely_defined(operand))
                return;
            operand = compact(operand, GetSize(product.output), product.sign);
            // Leave the multiplication stages of existing trees in place.
            for (auto bit : operand)
                if (auto source = driver(bit); source && source->type == ID($mul))
                    return;
        }
        Row row{cell, {atom(operands[0]), atom(operands[1])}, {}};
        std::sort(row.factors.begin(), row.factors.end());
        rows.push_back(std::move(row));
    }

    // The same retained product can be used by rows with different result widths.
    using Pair = std::tuple<int, int, int, bool>;

    Pair pair(int a, int b, int width, bool sign) const
    {
        return {a, b, std::min(width, factors[a].width + factors[b].width), sign};
    }

    static int64_t partial_products(int x, int y, int width)
    {
        x = std::min(x, width);
        y = std::min(y, width);
        int overlap = std::max(0, x + y - width - 1);
        return int64_t(x) * y - int64_t(overlap) * (overlap + 1) / 2;
    }

    int64_t cost(const Pair &key) const
    {
        auto [a, b, width, sign] = key;
        return partial_products(factors[a].width, factors[b].width, width);
    }

    int combine(const Pair &key, Row &row)
    {
        auto [a, b, width, sign] = key;
        auto erase = [&](int factor) {
            row.factors.erase(std::lower_bound(row.factors.begin(), row.factors.end(), factor));
        };
        erase(a);
        erase(b);
        auto [entry, fresh] = combined.emplace(key, GetSize(factors));
        if (fresh)
            factors.push_back({{}, width, a, b, sign});
        row.factors.insert(std::upper_bound(row.factors.begin(), row.factors.end(), entry->second),
                           entry->second);
        return fresh;
    }

    dict<Pair, int> combined;

    int plan()
    {
        int reused = 0;
        while (true) {
            std::map<Pair, std::vector<int>> support;
            for (int r = 0; r < GetSize(rows); ++r) {
                const Row &row = rows[r];
                const auto &product = products.at(row.root);
                for (int i = 0; i < GetSize(row.factors); ++i)
                    for (int j = i + 1; j < GetSize(row.factors); ++j) {
                        auto key = pair(row.factors[i], row.factors[j], GetSize(product.output), product.sign);
                        auto &uses = support[key];
                        if (uses.empty() || uses.back() != r)
                            uses.push_back(r);
                    }
            }
            auto best = support.end();
            int64_t best_gain = 0;
            for (auto it = support.begin(); it != support.end(); ++it) {
                int uses = GetSize(it->second);
                int64_t gain = (uses - !combined.count(it->first)) * cost(it->first);
                if (gain > best_gain) {
                    best = it;
                    best_gain = gain;
                }
            }
            if (best == support.end())
                break;
            for (int r : best->second)
                reused += !combine(best->first, rows[r]);
        }
        for (auto &row : rows) {
            const auto &product = products.at(row.root);
            while (GetSize(row.factors) > 1) {
                std::sort(row.factors.begin(), row.factors.end(), [&](int a, int b) {
                    return std::tie(factors[a].width, a) < std::tie(factors[b].width, b);
                });
                int a = row.factors[0], b = row.factors[1];
                if (a > b)
                    std::swap(a, b);
                std::sort(row.factors.begin(), row.factors.end());
                reused += !combine(pair(a, b, GetSize(product.output), product.sign), row);
            }
        }
        return reused;
    }

    SigSpec emit(int id)
    {
        auto &factor = factors[id];
        if (factor.value.empty()) {
            auto a = emit(factor.left);
            auto b = emit(factor.right);
            if (GetSize(a) > factor.width)
                a = a.extract(0, factor.width);
            if (GetSize(b) > factor.width)
                b = b.extract(0, factor.width);
            factor.value = module->addWire(NEW_ID, factor.width);
            module->addMul(NEW_ID, a, b, factor.value, factor.sign);
        }
        return factor.value;
    }

    void materialize()
    {
        for (auto &row : rows) {
            auto &product = products.at(row.root);
            auto result = resized(emit(row.factors.front()), GetSize(product.output), product.sign);
            auto output = row.root->getPort(ID::Y);
            module->remove(row.root);
            module->connect(output, result);
        }
        for (auto cell : interior)
            module->remove(cell);
    }
};

#include "product_cost.inc"
#include "product_tree.inc"
#include "product_cut.inc"

PRIVATE_NAMESPACE_END

int Yosys::matrix_product_forest(RTLIL::Module *module, int product_tree_mode)
{
    int multipliers = 0;
    for (auto cell : module->cells())
        multipliers += cell->type == ID($mul);
    if (multipliers < 2)
        return 0;
    Forest forest(module);
    if (forest.rows.empty())
        return 0;
    if (product_tree_mode) {
        ProductCost cost;
        ForestTrees source(forest, cost, product_tree_mode == 1);
        int cuts = route_product_cuts(forest, false, &source, product_tree_mode);
        int rewritten = !cuts ? source.apply(product_tree_mode) : forest.rows.empty() ? 0 :
                        ForestTrees(forest, cost, product_tree_mode == 1).apply(product_tree_mode);
        if (cuts)
            Pass::call_on_module(module->design, module, "opt_clean");
        return rewritten + cuts;
    }
    int cuts = route_product_cuts(forest);
    int reused = forest.plan();
    forest.materialize();
    log("MATRIX_PRODUCT_FOREST module=%s products=%d internal=%d reused=%d\n",
        log_id(module), GetSize(forest.rows), GetSize(forest.interior), reused);
    if (cuts)
        Pass::call_on_module(module->design, module, "opt_clean");
    return GetSize(forest.rows) + cuts;
}

int Yosys::matrix_product_pairs(RTLIL::Module *module)
{
    int multipliers = 0, selectors = 0;
    for (auto cell : module->cells()) {
        multipliers += cell->type == ID($mul);
        selectors += cell->type == ID($mux);
        if (multipliers >= 2 && selectors >= 2)
            break;
    }
    if (multipliers < 2 || selectors < 2)
        return 0;
    Forest forest(module, true);
    return GetSize(forest.rows) >= 2 ? route_product_cuts(forest, true) : 0;
}
