#include "../product_arithmetic/product_shape.h"
#include "../current/visibility.h"

#include <array>
#include <cstdint>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

struct Product {
    Cell *cell;
    int a, b;
};

// Each product needs either endpoint as its radix-4 recoder. For a chosen
// cover C, keep the original orientation exactly when B belongs to C.
// M*|C| + flips differs from sum_{v in C}(M - original_B_count[v])
// by a constant. M > number of products gives area proxy first, flips second.
struct Cover {
    using Cost = int64_t;
    std::vector<std::vector<int>> neighbors;
    std::vector<int> original_b_count, parent, visit_order;
    std::vector<char> forced, best, trial;
    std::vector<std::array<Cost, 2>> dp;
    std::vector<std::pair<int, int>> chords;
    Cost multiplier, incumbent;

    Cover(const std::vector<Product> &products, int size) :
        neighbors(size), original_b_count(size), parent(size, -2), forced(size),
        best(size), trial(size), dp(size), multiplier(products.size() + 1)
    {
        for (const Product &product : products) {
            ++original_b_count[product.b];
            best[product.b] = true;
            if (product.a == product.b) {
                forced[product.b] = true;
            } else {
                neighbors[product.a].push_back(product.b);
                neighbors[product.b].push_back(product.a);
            }
        }
        for (auto &row : neighbors) {
            std::sort(row.begin(), row.end());
            row.erase(std::unique(row.begin(), row.end()), row.end());
        }
    }

    Cost weight(int v) const { return multiplier - original_b_count[v]; }

    void build_component(int root)
    {
        visit_order = {root};
        chords.clear();
        parent[root] = -1;
        incumbent = 0;
        for (size_t i = 0; i < visit_order.size(); ++i) {
            int v = visit_order[i];
            if (best[v])
                incumbent += weight(v);
            for (int w : neighbors[v]) {
                if (parent[w] == -2) {
                    parent[w] = v;
                    visit_order.push_back(w);
                } else if (v < w && parent[w] != v && parent[v] != w) {
                    chords.emplace_back(v, w);
                }
            }
        }
    }

    void search()
    {
        // A cover of the spanning tree is a lower bound. Branching forces an
        // endpoint of a violated chord, so each chord is branched on at most
        // once per path. Trees need a single O(V+E) dynamic program.
        const int root = visit_order.front();
        for (auto it = visit_order.rbegin(); it != visit_order.rend(); ++it) {
            int v = *it;
            Cost off = 0, on = weight(v);
            for (int w : neighbors[v]) {
                if (parent[w] != v)
                    continue;
                off += dp[w][1];
                on += std::min(dp[w][0], dp[w][1]);
            }
            dp[v] = {forced[v] ? incumbent + 1 : off, on};
        }
        Cost cost = std::min(dp[root][0], dp[root][1]);
        if (cost >= incumbent)
            return;
        for (int v : visit_order) {
            bool parent_off = parent[v] >= 0 && !trial[parent[v]];
            trial[v] = parent_off || dp[v][1] < dp[v][0] ||
                       (dp[v][1] == dp[v][0] && original_b_count[v]);
        }
        for (auto [u, v] : chords) {
            if (trial[u] || trial[v])
                continue;
            forced[u] = true;
            search();
            forced[u] = false;
            forced[v] = true;
            search();
            forced[v] = false;
            return;
        }
        incumbent = cost;
        for (int v : visit_order)
            best[v] = trial[v];
    }

    void solve()
    {
        for (int root = 0; root < GetSize(parent); ++root) {
            if (parent[root] != -2)
                continue;
            build_component(root);
            search();
        }
    }
};

struct ProductOrientPass : Pass {
    ProductOrientPass() : Pass("product_orient16", "minimize distinct radix-4 recoder operands of 16x16 products") {}

    void help() override
    {
        log("\n    product_orient16 [selection]\n\n");
        log("Swap operands of eligible 16x16 -> 32 products to share recoders on port B.\n");
        log("Run immediately before product_arithmetic. Signed and unsigned products are grouped separately.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        for (auto module : design->selected_modules()) {
            std::vector<Cell *> cells;
            for (auto cell : module->selected_cells())
                if (product_arithmetic::pure_product16(cell))
                    cells.push_back(cell);
            std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });

            ModWalker walker(design, module);
            xls_share::Visibility proof(walker);
            dict<std::pair<bool, SigSpec>, int> vertices;
            std::vector<Product> products;
            auto vertex = [&](bool sign, const SigSpec &word) {
                auto key = std::make_pair(sign, walker.sigmap(word));
                if (!vertices.count(key)) {
                    int id = GetSize(vertices);
                    vertices[key] = id;
                }
                return vertices.at(key);
            };
            auto defined = [&](const SigSpec &word) {
                for (SigBit bit : word)
                    if (!proof.defined_bit(bit))
                        return false;
                return true;
            };
            for (Cell *cell : cells) {
                SigSpec a = cell->getPort(ID::A), b = cell->getPort(ID::B);
                if (!defined(a) || !defined(b))
                    continue;
                bool sign = cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool();
                products.push_back({cell, vertex(sign, a), vertex(sign, b)});
            }
            Cover cover(products, GetSize(vertices));
            int before = std::count(cover.best.begin(), cover.best.end(), true);
            cover.solve();
            int swaps = 0;
            pool<int> used;
            for (const Product &product : products) {
                if (cover.best[product.b]) {
                    used.insert(product.b);
                    continue;
                }
                Cell *cell = product.cell;
                SigSpec old_a = cell->getPort(ID::A);
                cell->setPort(ID::A, cell->getPort(ID::B));
                cell->setPort(ID::B, old_a);
                used.insert(product.a);
                ++swaps;
            }
            log("PRODUCT_ORIENT16 module=%s products=%d before=%d after=%d swaps=%d\n",
                log_id(module), GetSize(products), before, GetSize(used), swaps);
        }
    }
} ProductOrientPass;

PRIVATE_NAMESPACE_END
