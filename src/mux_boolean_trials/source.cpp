#include "kernel/modtools.h"
#include "kernel/utils.h"
#include "passes/techmap/libparse.h"

#include <chrono>
#include <cmath>
#include <fstream>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

enum class Gate { Input, Invert, And, Or, Mux };
using Area = int64_t;
constexpr Area area_scale = 1000000;

struct Costs {
    Area inverter, and2, or2, mux2;

    explicit Costs(const std::string &path)
    {
        std::ifstream file(path);
        if (!file)
            log_error("Cannot read datapath.liberty '%s'.\n", path.c_str());
        constexpr auto attrs = merge_names(liberty_common_names, liberty_names({"area"}));
        LibertyParser parser(file, LibertyFilter{attrs});
        LibertyMergedCells cells;
        cells.merge(parser);
        dict<std::string, Area> areas;
        for (auto cell : cells.cells)
            if (auto attribute = cell->find("area"))
                areas[cell->args.at(0)] = std::llround(std::stold(attribute->value) * area_scale);
        auto area = [&](const char *name) {
            if (!areas.count(name))
                log_error("Missing area for '%s' in datapath.liberty '%s'.\n", name, path.c_str());
            return areas.at(name);
        };
        inverter = area("INVX1");
        and2 = area("AND2X1");
        or2 = area("OR2X1");
        mux2 = area("MUX2X1");
    }

    Area operator[](Gate kind) const
    {
        switch (kind) {
        case Gate::Input: return 0;
        case Gate::Invert: return inverter;
        case Gate::And: return and2;
        case Gate::Or: return or2;
        case Gate::Mux: return mux2;
        }
        log_abort();
    }
};

struct DecodeNode {
    Gate kind;
    int a = 0, b = 0, s = 0;
    std::optional<SigBit> signal;
};

class Decoder {
    Module *module;
    const Costs &costs;
    std::vector<DecodeNode> nodes{
        {Gate::Input, 0, 0, 0, SigBit(State::S0)},
        {Gate::Input, 0, 0, 0, SigBit(State::S1)},
    };
    dict<SigBit, int> inputs;
    std::map<std::tuple<Gate, int, int, int>, int> index;

    int gate(Gate kind, int a, int b = 0, int s = 0)
    {
        if (kind == Gate::And || kind == Gate::Or) {
            if (a == b)
                return a;
            if ((nodes[a].kind == Gate::Invert && nodes[a].a == b) ||
                (nodes[b].kind == Gate::Invert && nodes[b].a == a))
                return kind == Gate::Or;
            if (b < a)
                std::swap(a, b);
        }
        auto [it, inserted] = index.try_emplace({kind, a, b, s}, GetSize(nodes));
        if (inserted)
            nodes.push_back({kind, a, b, s, std::nullopt});
        return it->second;
    }

    int invert(int id)
    {
        if (id <= 1)
            return 1 - id;
        if (nodes[id].kind == Gate::Invert)
            return nodes[id].a;
        return gate(Gate::Invert, id);
    }

    void footprint(int id, pool<int> &needed) const
    {
        const auto &node = nodes[id];
        if (node.signal || !needed.insert(id).second)
            return;
        footprint(node.a, needed);
        if (node.kind != Gate::Invert)
            footprint(node.b, needed);
        if (node.kind == Gate::Mux)
            footprint(node.s, needed);
    }

public:
    struct Quote {
        int default_source;
        Area area;
        int gates;
    };

    Decoder(Module *module, const Costs &costs) : module(module), costs(costs) {}

    int control(SigBit select)
    {
        auto [it, inserted] = inputs.emplace(select, GetSize(nodes));
        if (inserted)
            nodes.push_back({Gate::Input, 0, 0, 0, select});
        return it->second;
    }

    int choose(int s, int a, int b)
    {
        if (a == b)
            return a;
        if (a == 0 && b == 1)
            return s;
        if (a == 1 && b == 0)
            return invert(s);
        if (a == 0)
            return gate(Gate::And, s, b);
        if (b == 0)
            return gate(Gate::And, invert(s), a);
        if (a == 1)
            return gate(Gate::Or, invert(s), b);
        if (b == 1)
            return gate(Gate::Or, s, a);
        return gate(Gate::Mux, a, b, s);
    }

    std::pair<int, bool> selector(int id) const
    {
        // The data MUX absorbs predicate inversion by swapping its arms.
        if (nodes[id].kind == Gate::Invert)
            return {nodes[id].a, true};
        return {id, false};
    }

    Quote quote(const std::vector<int> &predicates, const std::vector<int> &sources) const
    {
        std::vector<pool<int>> cones;
        dict<int, int> uses;
        Area total = 0;
        for (int source : sources) {
            auto &cone = cones.emplace_back();
            footprint(selector(predicates[source]).first, cone);
            for (int id : cone)
                if (++uses[id] == 1)
                    total += costs[nodes[id].kind];
        }

        // Removing a default source saves exactly the gates exclusive to its predicate.
        Quote best{sources.front(), total, GetSize(uses)};
        for (int i = 0; i < GetSize(sources); ++i) {
            Quote candidate{sources[i], total, GetSize(uses)};
            for (int id : cones[i])
                if (uses.at(id) == 1) {
                    candidate.area -= costs[nodes[id].kind];
                    --candidate.gates;
                }
            if (std::tie(candidate.area, candidate.gates) < std::tie(best.area, best.gates))
                best = candidate;
        }
        return best;
    }

    SigBit emit(int id)
    {
        auto &node = nodes[id];
        if (node.signal)
            return *node.signal;
        SigBit a = emit(node.a);
        auto y = module->addWire(NEW_ID);
        if (node.kind == Gate::Invert)
            module->addNot(NEW_ID, a, y);
        else {
            SigBit b = emit(node.b);
            switch (node.kind) {
            case Gate::And: module->addAnd(NEW_ID, a, b, y); break;
            case Gate::Or: module->addOr(NEW_ID, a, b, y); break;
            case Gate::Mux: module->addMux(NEW_ID, a, b, emit(node.s), y); break;
            default: log_abort();
            }
        }
        node.signal = SigBit(y);
        return *node.signal;
    }
};

struct Stats {
    int proposals = 0, commits = 0, old_mux_bits = 0, new_mux_bits = 0, decoder_gates = 0;
    Area delta = 0;
};

struct Mux {
    Cell *cell;
    SigSpec output, low, high;
    SigBit select;
};

struct Driver {
    int mux, offset;
};

struct Decision {
    std::optional<SigBit> select;
    int low, high;
};

struct Window {
    std::vector<Decision> nodes;
    std::vector<SigSpec> sources;
    dict<SigSpec, int> by_signal;
    pool<int> muxes;
};

static bool primary_select_name(Wire *wire)
{
    const std::string name = wire->name.unescape();
    return wire->port_input && name.starts_with("sel_") && name.size() > 4 &&
           name.find_first_not_of("0123456789", 4) == std::string::npos;
}

class Rewrite {
    const ModWalker &walker;
    Module *module;
    const Costs &costs;
    Decoder decoder;
    Stats &stats;
    std::vector<Mux> muxes;
    dict<SigBit, Driver> drivers;
    dict<SigBit, int> live;
    std::vector<int> rank;

    void index_muxes()
    {
        pool<SigBit> controls, kept;
        for (auto wire : module->wires()) {
            if (primary_select_name(wire))
                for (auto bit : walker.sigmap(wire))
                    if (bit.wire && !walker.signal_drivers.count(bit))
                        controls.insert(bit);
            if (wire->get_bool_attribute(ID::keep))
                for (auto bit : walker.sigmap(wire))
                    kept.insert(bit);
        }

        auto cells = module->selected_cells();
        std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        for (auto cell : cells) {
            if (cell->type != ID($mux) || cell->get_bool_attribute(ID::keep))
                continue;
            auto select = walker.sigmap(cell->getPort(ID::S))[0];
            if (!controls.count(select))
                continue;
            auto output = walker.sigmap(cell->getPort(ID::Y));
            if (!std::all_of(output.begin(), output.end(), [&](SigBit bit) {
                    return bit.wire && !walker.signal_inputs.count(bit) &&
                           walker.signal_drivers.at(bit).size() == 1;
                }))
                continue;
            for (int i = 0; i < GetSize(output); ++i) {
                SigBit bit = output[i];
                drivers.emplace(bit, Driver{GetSize(muxes), i});
                auto consumers = walker.signal_consumers.find(bit);
                live[bit] = int(walker.signal_outputs.count(bit)) + int(kept.count(bit)) +
                            (consumers == walker.signal_consumers.end() ? 0 : GetSize(consumers->second));
            }
            muxes.push_back({cell, output, walker.sigmap(cell->getPort(ID::A)),
                             walker.sigmap(cell->getPort(ID::B)), select});
        }
    }

    // A projected signal follows one live MUX. Constants are carried through
    // either arm, and slices and repeated sign bits retain their input positions.
    std::optional<int> producer(const SigSpec &signal) const
    {
        std::optional<int> id;
        for (auto bit : signal) {
            if (!bit.wire)
                continue;
            auto it = drivers.find(bit);
            if (it == drivers.end() || !muxes[it->second.mux].cell ||
                (id && *id != it->second.mux))
                return std::nullopt;
            id = it->second.mux;
        }
        return id;
    }

    int visit(const SigSpec &signal, Window &window) const
    {
        if (auto it = window.by_signal.find(signal); it != window.by_signal.end())
            return it->second;

        if (auto id = producer(signal)) {
            const auto &mux = muxes[*id];
            window.muxes.insert(*id);
            std::vector<SigBit> low, high;
            low.reserve(signal.size());
            high.reserve(signal.size());
            for (auto bit : signal) {
                low.push_back(bit.wire ? mux.low[drivers.at(bit).offset] : bit);
                high.push_back(bit.wire ? mux.high[drivers.at(bit).offset] : bit);
            }
            int a = visit(SigSpec(std::move(low)), window);
            int b = visit(SigSpec(std::move(high)), window);
            window.nodes.push_back({mux.select, a, b});
        } else {
            window.nodes.push_back({std::nullopt, GetSize(window.sources), 0});
            window.sources.push_back(signal);
        }
        int result = GetSize(window.nodes) - 1;
        window.by_signal.emplace(signal, result);
        return result;
    }

    std::vector<int> predicates(const Window &window)
    {
        int n = GetSize(window.sources);
        std::vector<std::vector<int>> values;
        values.reserve(window.nodes.size());
        for (const auto &node : window.nodes) {
            auto &row = values.emplace_back(n, 0);
            if (node.select) {
                int s = decoder.control(*node.select);
                for (int i = 0; i < n; ++i)
                    row[i] = decoder.choose(s, values[node.low][i], values[node.high][i]);
            } else {
                row[node.low] = 1;
            }
        }
        return std::move(values.back());
    }

    void add_reads(dict<SigBit, int> &counts, const SigSpec &signal, int sign) const
    {
        for (auto bit : signal)
            if (drivers.count(bit))
                counts[bit] += sign;
    }

    bool has_reader(const SigSpec &signal, const dict<SigBit, int> &changes) const
    {
        for (auto bit : signal) {
            auto delta = changes.find(bit);
            if (live.at(bit) + (delta == changes.end() ? 0 : delta->second) > 0)
                return true;
        }
        return false;
    }

    void rewrite(int root)
    {
        const auto &output = muxes[root].output;
        int width = GetSize(output);
        if (!muxes[root].cell || width < 2 || !has_reader(output, {}))
            return;

        Window window;
        visit(output, window);
        if (GetSize(window.muxes) < 2)
            return;

        auto condition = predicates(window);
        std::vector<int> active;
        auto always = std::find(condition.begin(), condition.end(), 1);
        if (always != condition.end())
            active.push_back(always - condition.begin());
        else
            for (int i = 0; i < GetSize(condition); ++i)
                if (condition[i] != 0)
                    active.push_back(i);
        auto quote = decoder.quote(condition, active);
        int new_bits = width * (GetSize(active) - 1);

        // Keep any old driver with a live reader outside the removed set or
        // inside an opaque data word of the new chain. Handle all fan-in arcs of
        // a reconvergent node before testing its remaining references.
        dict<SigBit, int> changed_reads;
        for (int i : active)
            add_reads(changed_reads, window.sources[i], 1);
        std::vector<int> ordered(window.muxes.begin(), window.muxes.end()), removed;
        std::sort(ordered.begin(), ordered.end(), [&](int a, int b) { return rank[a] > rank[b]; });
        int old_bits = 0;
        for (int id : ordered) {
            const auto &mux = muxes[id];
            if (id != root && has_reader(mux.output, changed_reads))
                continue;
            removed.push_back(id);
            old_bits += GetSize(mux.output);
            add_reads(changed_reads, mux.low, -1);
            add_reads(changed_reads, mux.high, -1);
        }
        Area delta = (Area(new_bits) - old_bits) * costs.mux2 + quote.area;
        ++stats.proposals;
        if (delta >= 0)
            return;

        for (const auto &[bit, delta_reads] : changed_reads)
            live.at(bit) += delta_reads;
        auto source = muxes[root].cell->get_src_attribute();
        auto target = muxes[root].cell->getPort(ID::Y);
        for (int id : removed) {
            module->remove(muxes[id].cell);
            muxes[id].cell = nullptr;
        }

        SigSpec value = window.sources[quote.default_source];
        if (active.size() == 1)
            module->addBuf(NEW_ID, value, target, false, source);
        int remaining = GetSize(active) - 1;
        for (int i : active) {
            if (i == quote.default_source)
                continue;
            auto [literal, negate] = decoder.selector(condition[i]);
            auto data = window.sources[i];
            auto result = --remaining ? SigSpec(module->addWire(NEW_ID, width)) : target;
            if (negate)
                std::swap(value, data);
            module->addMux(NEW_ID, value, data, decoder.emit(literal), result, source);
            value = std::move(result);
        }
        ++stats.commits;
        stats.old_mux_bits += old_bits;
        stats.new_mux_bits += new_bits;
        stats.decoder_gates += quote.gates;
        stats.delta += delta;
    }

public:
    Rewrite(const ModWalker &walker, const Costs &costs, Stats &stats)
        : walker(walker), module(walker.module), costs(costs), decoder(module, costs), stats(stats) {}

    void run()
    {
        index_muxes();
        TopoSort<IdString> graph;
        dict<IdString, int> ids;
        for (int i = 0; i < GetSize(muxes); ++i) {
            const auto &mux = muxes[i];
            ids.emplace(mux.cell->name, i);
            graph.node(mux.cell->name);
            for (const auto *arm : {&mux.low, &mux.high})
                for (auto bit : *arm)
                    if (auto it = drivers.find(bit); it != drivers.end())
                        graph.edge(muxes[it->second.mux].cell->name, mux.cell->name);
        }
        if (!graph.sort()) {
            log("MUX_SOURCE_TRIAL skip module=%s reason=mux_cycle\n", log_id(module));
            return;
        }
        rank.resize(muxes.size());
        for (int i = 0; i < GetSize(graph.sorted); ++i)
            rank[ids.at(graph.sorted[i])] = i;
        for (auto it = graph.sorted.rbegin(); it != graph.sorted.rend(); ++it)
            rewrite(ids.at(*it));
    }
};

struct MuxSourceTrialPass : Pass {
    MuxSourceTrialPass() : Pass("mux_source_trial", "share source selection predicates in word MUX networks") {}

    void help() override
    {
        log("    mux_source_trial [selection]\n");
        log("\n");
        log("Use a shared source decoder for word MUX networks over Boolean primary sel_N bits.\n");
        log("Compare removable data MUX bits and new gates using the datapath.liberty scratchpad.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        auto start = std::chrono::steady_clock::now();
        auto modules = design->selected_unboxed_whole_modules();
        std::sort(modules.begin(), modules.end(), [](Module *a, Module *b) { return a->name < b->name; });
        const Costs costs(design->scratchpad_get_string("datapath.liberty"));
        Stats stats;
        for (auto module : modules)
            if (module->processes.empty()) {
                ModWalker walker(design, module);
                Rewrite(walker, costs, stats).run();
            }
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
        log("MUX_SOURCE_TRIAL proposals=%d commits=%d old_mux_bits=%d new_mux_bits=%d decoder_gates=%d "
            "quoted_delta=%.6f runtime_s=%.9f peak_kib=%ld\n",
            stats.proposals, stats.commits, stats.old_mux_bits, stats.new_mux_bits, stats.decoder_gates,
            double(stats.delta) / area_scale,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), usage.ru_maxrss);
    }
} MuxSourceTrialPass;

PRIVATE_NAMESPACE_END

