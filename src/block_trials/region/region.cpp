#include "kernel/celltypes.h"
#include "kernel/sigtools.h"
#include "../../current/liberty_cover.h"
#include "recipe.h"

#include <chrono>
#include <optional>
#include <sys/resource.h>
#include <tuple>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using namespace block_region;
namespace cover = xls_share::liberty_cover;

constexpr int max_gates = 16;
constexpr int max_outputs = 6;
constexpr int max_seed_fanout = 4;
const std::array<IdString, Opaque> gate_types{
    ID($_BUF_), ID($_NOT_), ID($_AND_), ID($_NAND_), ID($_OR_), ID($_NOR_), ID($_XOR_), ID($_XNOR_), ID($_MUX_)
};
constexpr std::array<const char *, Opaque> price_names{
    "BUFX2", "INVX1", "AND2X1", "NAND2X1", "OR2X1", "NOR2X1", "XOR2X1", "XNOR2X1", "MUX2X1"
};
constexpr std::array<IdString, 3> pins{ID::A, ID::B, ID::S};

struct Signal {
    SigBit bit;
    std::vector<int> readers;
    int driver = -1, rank = -1;
    bool input = false, observed = false, blocked = false;
};

struct GateCell {
    Cell *cell;
    Gate gate;
    std::array<int, 3> in{};
    std::vector<int> readers, drivers;
    int out = -1;
    bool binary, mutable_cell;
    bool live = false, taken = false;
};

struct Window {
    std::vector<int> nodes, leaves, roots;
    Area old_area = 0;

    bool fits() const
    {
        return GetSize(leaves) <= max_inputs && GetSize(roots) >= 2 && GetSize(roots) <= max_outputs;
    }
};

struct Edit {
    Window window;
    Circuit circuit;
};

struct Metrics {
    int scalar = 0, binary = 0, candidates = 0, fork_seeds = 0, reconvergence_seeds = 0;
    int windows = 0, profitable = 0, commits = 0, roots_replaced = 0, max_roots = 0;
    int removed_gates = 0, added_gates = 0, shared_new_gates = 0;
    Area estimated_gain = 0;
};

class Network {
    Module *module;
    const Prices &price;
    Metrics &stats;

    SigMap sigmap;
    dict<SigBit, int> ids;
    std::vector<Signal> nets;
    std::vector<GateCell> cells;
    std::vector<Edit> edits;

    int lookup(SigBit bit)
    {
        if (!bit.wire)
            return bit.data == State::S0 ? 0 : bit.data == State::S1 ? 1 : 2;
        auto [entry, inserted] = ids.emplace(bit, GetSize(nets));
        if (inserted)
            nets.push_back({bit, {}});
        return entry->second;
    }

    static void unique(std::vector<int> &ids)
    {
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }

    void read(const CellTypes &types)
    {
        for (Wire *wire : module->wires()) {
            const bool observed = wire->port_output || wire->get_bool_attribute(ID::keep);
            if (!wire->port_input && !observed)
                continue;
            for (SigBit bit : sigmap(wire)) {
                const int id = lookup(bit);
                nets[id].input |= wire->port_input;
                nets[id].observed |= observed;
            }
        }

        for (Cell *cell : module->cells()) {
            const int index = GetSize(cells);
            const auto kind = std::find(gate_types.begin(), gate_types.end(), cell->type);
            const auto gate = Gate(kind - gate_types.begin());
            const bool scalar = gate != Opaque;
            const bool binary = scalar || cell->type == ID(FAX1) || cell->type == ID(HAX1);
            const bool movable = scalar && !cell->get_bool_attribute(ID::keep) && !cell->get_bool_attribute(ID(dont_touch));
            auto &node = cells.emplace_back(GateCell{cell, gate, {}, {}, {}, -1, binary, movable});
            for (const auto &[port, bits] : cell->connections()) {
                const bool input = types.cell_input(cell->type, port);
                const bool output = types.cell_output(cell->type, port);
                for (SigBit bit : sigmap(bits)) {
                    const int id = lookup(bit);
                    if (input)
                        node.readers.push_back(id);
                    if (id < 3)
                        continue;
                    if (output) {
                        node.drivers.push_back(id);
                        nets[id].blocked |= nets[id].driver >= 0;
                        nets[id].driver = index;
                    }
                    if (!input && !output)
                        nets[id].blocked = nets[id].observed = true;
                }
            }
            unique(node.readers);
            unique(node.drivers);
            for (int id : node.readers)
                nets[id].readers.push_back(index);
            if (scalar) {
                ++stats.scalar;
                node.out = lookup(sigmap(cell->getPort(ID::Y))[0]);
                for (int i = 0; i < arity[gate]; ++i)
                    node.in[i] = lookup(sigmap(cell->getPort(pins[i]))[0]);
            }
        }
    }

    // The rank exists only on the binary provenance DAG. Defined primary
    // inputs, supported gates and the two protected adders form its basis.
    void assign_ranks()
    {
        nets[0].rank = nets[1].rank = 0;
        for (auto &net : nets)
            if (net.input && net.driver < 0 && !net.blocked && net.bit.wire)
                net.rank = 0;

        std::vector<int> pending(cells.size());
        std::vector<int> ready;
        for (int i = 0; i < GetSize(cells); ++i) {
            auto &node = cells[i];
            if (!node.binary)
                continue;
            for (int bit : node.readers)
                pending[i] += nets[bit].rank < 0;
            if (pending[i] == 0)
                ready.push_back(i);
        }

        for (std::size_t next = 0; next < ready.size(); ++next) {
            const int i = ready[next];
            const auto &node = cells[i];
            int rank = 1;
            for (int bit : node.readers)
                rank = std::max(rank, nets[bit].rank + 1);
            for (int bit : node.drivers) {
                auto &net = nets[bit];
                if (net.blocked || net.input)
                    continue;
                net.rank = rank;
                for (int reader : net.readers)
                    if (cells[reader].binary && --pending[reader] == 0)
                        ready.push_back(reader);
            }
        }

        for (auto &node : cells)
            if (node.mutable_cell) {
                node.mutable_cell = node.out >= 3 && nets[node.out].rank >= 0;
                stats.binary += node.mutable_cell;
            }
    }

    void mark_live()
    {
        std::vector<int> stack;
        auto require = [&](int bit) {
            const int id = nets[bit].driver;
            if (id >= 0 && cells[id].mutable_cell && !cells[id].live) {
                cells[id].live = true;
                stack.push_back(id);
            }
        };
        for (int i = 3; i < GetSize(nets); ++i)
            if (nets[i].observed)
                require(i);
        for (const auto &node : cells)
            if (!node.mutable_cell)
                for (int bit : node.readers)
                    require(bit);
        for (std::size_t i = 0; i < stack.size(); ++i)
            for (int bit : cells[stack[i]].readers)
                require(bit);
    }

    bool available(int id) const
    {
        return id >= 0 && cells[id].live && !cells[id].taken;
    }

    static bool contains(const std::vector<int> &nodes, int id)
    {
        return std::binary_search(nodes.begin(), nodes.end(), id);
    }

    Window describe(std::vector<int> nodes) const
    {
        Window out{std::move(nodes), {}, {}, 0};
        unique(out.nodes);
        for (int id : out.nodes) {
            const auto &node = cells[id];
            for (int bit : node.readers)
                if (bit >= 3 && !contains(out.nodes, nets[bit].driver))
                    out.leaves.push_back(bit);
            const auto &pin = nets[node.out];
            if (pin.observed || std::any_of(pin.readers.begin(), pin.readers.end(), [&](int reader) {
                    return !contains(out.nodes, reader);
                }))
                out.roots.push_back(node.out);
            out.old_area += price[node.gate];
        }
        unique(out.leaves);
        return out;
    }

    Window grow(Window window) const
    {
        while (GetSize(window.nodes) < max_gates) {
            std::vector<int> expansion;
            for (int leaf : window.leaves)
                if (available(nets[leaf].driver))
                    expansion.push_back(nets[leaf].driver);
            for (int root : window.roots) {
                const auto &users = nets[root].readers;
                if (GetSize(users) > max_seed_fanout)
                    continue;
                for (int reader : users) {
                    if (!available(reader) || contains(window.nodes, reader))
                        continue;
                    const auto &inputs = cells[reader].readers;
                    // Follow reconvergence without growing the support.
                    if (std::all_of(inputs.begin(), inputs.end(), [&](int bit) {
                            return bit < 2 || contains(window.nodes, nets[bit].driver)
                                || contains(window.leaves, bit);
                        }))
                        expansion.push_back(reader);
                }
            }
            unique(expansion);
            std::optional<Window> best;
            auto score = [](const Window &item) {
                return std::tuple{item.leaves.size(), item.roots.size(), -item.old_area};
            };
            for (int id : expansion) {
                auto nodes = window.nodes;
                nodes.push_back(id);
                auto trial = describe(std::move(nodes));
                if (trial.fits() && (!best || score(trial) < score(*best)))
                    best = std::move(trial);
            }
            if (!best)
                break;
            window = std::move(*best);
        }
        return window;
    }

    std::vector<Truth> truth(const Window &window) const
    {
        auto topo = window.nodes;
        std::stable_sort(topo.begin(), topo.end(), [&](int a, int b) {
            return nets[cells[a].out].rank < nets[cells[b].out].rank;
        });
        dict<int, Truth> values{{0, 0}, {1, ones}};
        for (int i = 0; i < GetSize(window.leaves); ++i)
            values.emplace(window.leaves[i], variable[i]);
        for (int id : topo) {
            const auto &node = cells[id];
            values.emplace(node.out, evaluate(node.gate, values.at(node.in[0]), values.at(node.in[1]), values.at(node.in[2])));
        }
        std::vector<Truth> outputs;
        for (int root : window.roots)
            outputs.push_back(values.at(root));
        return outputs;
    }

    bool legal(const Circuit &circuit, const Window &window, const std::vector<Truth> &outputs) const
    {
        for (int output = 0; output < GetSize(window.roots); ++output) {
            const auto &term = circuit.terms[circuit.roots[output]];
            log_assert(term.bits == outputs[output]);
            const int rank = nets[window.roots[output]].rank;
            for (int i = 0; i < GetSize(window.leaves); ++i)
                if ((term.support & (1u << i)) && nets[window.leaves[i]].rank >= rank)
                    return false;
        }
        return true;
    }

    void quote(const Window &window, std::optional<Edit> &best)
    {
        if (!window.fits())
            return;
        ++stats.windows;
        const auto outputs = truth(window);
        const int inputs = GetSize(window.leaves);
        bool profitable = false;
        auto offer = [&](Recipe &recipe) {
            auto circuit = recipe.finish(price);
            const Area gain = window.old_area - circuit.area;
            if (gain <= 0 || !legal(circuit, window, outputs))
                return;
            profitable = true;
            if (!best || gain > best->window.old_area - best->circuit.area
                || (gain == best->window.old_area - best->circuit.area && circuit.gates < best->circuit.gates))
                best = Edit{window, std::move(circuit)};
        };
        std::vector<int> order(inputs);
        std::iota(order.begin(), order.end(), 0);
        if (inputs <= 3) {
            do {
                Recipe recipe(inputs);
                for (Truth output : outputs)
                    recipe.root(recipe.shannon(output, order));
                offer(recipe);
            } while (std::next_permutation(order.begin(), order.end()));
        } else {
            for (int i = 0; i < inputs; ++i) {
                Recipe recipe(inputs);
                for (Truth output : outputs)
                    recipe.root(recipe.shannon(output, order));
                offer(recipe);
                std::rotate(order.begin(), order.begin() + 1, order.end());
            }
            std::reverse(order.begin(), order.end());
            Recipe recipe(inputs);
            for (auto root = outputs.rbegin(); root != outputs.rend(); ++root)
                recipe.root(recipe.shannon(*root, order));
            // Preserve the output order while trying a second order of discovery.
            recipe.reverse_roots();
            offer(recipe);
        }

        Recipe polynomial(inputs);
        if (polynomial.parity(outputs, inputs))
            offer(polynomial);
        stats.profitable += profitable;
    }

    void try_seed(std::vector<int> nodes, bool reconvergence)
    {
        ++stats.candidates;
        ++(reconvergence ? stats.reconvergence_seeds : stats.fork_seeds);
        Window seed = describe(std::move(nodes));
        std::optional<Edit> best;
        quote(seed, best);
        Window grown = grow(seed);
        if (grown.nodes != seed.nodes)
            quote(grown, best);
        if (!best)
            return;
        for (int id : best->window.nodes)
            cells[id].taken = true;
        edits.push_back(std::move(*best));
    }

    void fork(int id)
    {
        const auto &fanout = nets[cells[id].out].readers;
        if (GetSize(fanout) < 2 || GetSize(fanout) > max_seed_fanout)
            return;
        std::vector<int> nodes{id};
        for (int reader : fanout)
            if (available(reader))
                nodes.push_back(reader);
        if (GetSize(nodes) >= 3)
            try_seed(std::move(nodes), false);
    }

    void reconvergence(int id)
    {
        const auto &input = cells[id].readers;
        for (std::size_t i = 0; i < input.size(); ++i) {
            const int a = nets[input[i]].driver;
            if (!available(a))
                continue;
            const auto &left = cells[a].readers;
            for (std::size_t j = i + 1; j < input.size(); ++j) {
                const int b = nets[input[j]].driver;
                if (!available(b))
                    continue;
                const auto &right = cells[b].readers;
                const bool common = contains(left, cells[b].out) || contains(right, cells[a].out)
                    || std::any_of(left.begin(), left.end(), [&](int bit) { return bit >= 3 && contains(right, bit); });
                if (common) {
                    try_seed({a, b, id}, true);
                    if (!available(id))
                        return;
                }
            }
        }
    }

    void apply(const Edit &edit)
    {
        const auto &[window, circuit] = edit;
        std::vector<SigBit> output_pins;
        // SigMap merges directional assignments. Keep driving each original Y
        // pin so its existing aliases retain their original assignment direction.
        for (int root : window.roots)
            output_pins.push_back(cells[nets[root].driver].cell->getPort(ID::Y)[0]);
        for (int id : window.nodes)
            module->remove(cells[id].cell);

        std::vector<SigBit> value(circuit.terms.size());
        value[0] = State::S0;
        value[1] = State::S1;
        for (int i = 0; i < GetSize(window.leaves); ++i)
            value[2 + i] = nets[window.leaves[i]].bit;
        for (int i = 2 + GetSize(window.leaves); i < GetSize(circuit.terms); ++i) {
            const auto &term = circuit.terms[i];
            if (!term.refs)
                continue;
            value[i] = SigBit(module->addWire(NEW_ID));
            auto *cell = module->addCell(NEW_ID, gate_types[term.gate]);
            for (int j = 0; j < arity[term.gate]; ++j)
                cell->setPort(pins[j], value[term.in[j]]);
            cell->setPort(ID::Y, value[i]);
        }
        for (int i = 0; i < GetSize(window.roots); ++i)
            module->connect(output_pins[i], value[circuit.roots[i]]);

        ++stats.commits;
        stats.roots_replaced += GetSize(window.roots);
        stats.max_roots = std::max(stats.max_roots, GetSize(window.roots));
        stats.removed_gates += GetSize(window.nodes);
        stats.added_gates += circuit.gates;
        stats.shared_new_gates += circuit.shared;
        stats.estimated_gain += window.old_area - circuit.area;
    }

public:
    Network(Module *module, const CellTypes &types, const Prices &price, Metrics &stats)
        : module(module), price(price), stats(stats), sigmap(module),
          nets{{State::S0, {}}, {State::S1, {}}, {State::Sx, {}}}
    {
        read(types);
        assign_ranks();
        mark_live();
    }

    void run()
    {
        std::vector<int> order;
        for (int i = 0; i < GetSize(cells); ++i)
            if (available(i))
                order.push_back(i);
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
            return nets[cells[a].out].rank > nets[cells[b].out].rank;
        });
        for (int id : order) {
            if (available(id))
                fork(id);
            if (available(id))
                reconvergence(id);
        }
        // The disjoint edits preserve every external reader of each window.
        // Every added leaf-to-root path follows the original binary ranks, so
        // edges added by distinct windows cannot combine to close a cycle.
        for (const auto &edit : edits)
            apply(edit);
    }
};

struct BlockRegionPass : Pass {
    BlockRegionPass() : Pass("block_region", "resynthesize multi-output scalar Boolean windows") {}

    void help() override
    {
        log("    block_region\n");
        log("\n");
        log("Replace profitable, bounded multi-output windows in the current top module.\n");
        log("Each boundary output has a completely specified Boolean function. Protected\n");
        log("adder instances are retained. The area proxy uses the datapath.liberty library.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        const auto start = std::chrono::steady_clock::now();
        const auto path = design->scratchpad_get_string("datapath.liberty");
        auto *module = design->top_module();
        if (!module || path.empty())
            log_cmd_error("block_region needs a top module and the datapath.liberty scratchpad path.\n");
        const auto &lib = cover::library(path);
        Prices price;
        for (int i = 0; i < Opaque; ++i)
            price[i] = cover::cell_area(lib, price_names[i]);
        // GSCL45nm MUX2X1 inverts its output. $_MUX_ needs one extra INVX1.
        price[Mux] += price[Not];
        Metrics stats;
        const CellTypes types(design);
        Network(module, types, price, stats).run();
        struct rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        log("BLOCK_REGION scalar=%d binary=%d candidates=%d fork_seeds=%d reconvergence_seeds=%d "
            "windows=%d profitable=%d commits=%d roots_replaced=%d max_roots=%d removed_gates=%d "
            "added_gates=%d shared_new_gates=%d estimated_gain=%.6f runtime_s=%.9f peak_kib=%ld\n",
            stats.scalar, stats.binary, stats.candidates, stats.fork_seeds, stats.reconvergence_seeds,
            stats.windows, stats.profitable, stats.commits, stats.roots_replaced, stats.max_roots,
            stats.removed_gates, stats.added_gates, stats.shared_new_gates,
            double(stats.estimated_gain) / cover::scale,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), usage.ru_maxrss);
    }
} BlockRegionPass;

PRIVATE_NAMESPACE_END
