#include "kernel/celltypes.h"
#include "kernel/sigtools.h"
#include "../current/liberty_cover.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Mask = std::uint64_t;
using Cut = std::vector<SigBit>;
using xls_share::liberty_cover::Area;
constexpr int cut_size = 6;
constexpr int observation_depth = 3;
constexpr Mask all = ~Mask(0);
constexpr std::array<Mask, cut_size> variables = {
    0xaaaaaaaaaaaaaaaaULL, 0xccccccccccccccccULL, 0xf0f0f0f0f0f0f0f0ULL,
    0xff00ff00ff00ff00ULL, 0xffff0000ffff0000ULL, 0xffffffff00000000ULL
};

struct Truth {
    Cut support;
    Mask bits;
};

Truth constant(Mask bits) { return {{}, bits}; }

Cut merge(const Cut &left, const Cut &right)
{
    Cut result;
    std::set_union(left.begin(), left.end(), right.begin(), right.end(), std::back_inserter(result));
    return result;
}

Mask lift(const Truth &value, const Cut &support)
{
    if (value.support.empty() || value.support == support)
        return value.bits;
    std::array<int, cut_size> positions;
    for (int i = 0; i < GetSize(value.support); ++i)
        positions[i] = std::lower_bound(support.begin(), support.end(), value.support[i]) - support.begin();
    if (value.support.size() == 1)
        return value.bits == variables[0] ? variables[positions[0]] : ~variables[positions[0]];

    Mask result = 0;
    for (int word = 0; word < 64; ++word) {
        int index = 0;
        for (int i = 0; i < GetSize(value.support); ++i)
            index |= ((word >> positions[i]) & 1) << i;
        result |= ((value.bits >> index) & 1) << word;
    }
    return result;
}

Truth truth(Cut support, Mask bits)
{
    if (bits == 0 || bits == all)
        return constant(bits);
    return {std::move(support), bits};
}

enum Gate { Buf, Not, And, Nand, Or, Nor, Xor, Xnor, Mux };
const std::array<IdString, 9> types = {
    ID($_BUF_), ID($_NOT_), ID($_AND_), ID($_NAND_), ID($_OR_), ID($_NOR_), ID($_XOR_), ID($_XNOR_), ID($_MUX_)
};
const std::array<const char *, 8> library_cells = {
    "BUFX2", "INVX1", "AND2X1", "NAND2X1", "OR2X1", "NOR2X1", "XOR2X1", "XNOR2X1"
};
// A predicate drives only MUX select pins. Its complement represents the same
// choice with all target arms swapped. Emit and price the positive member of
// each pair, matching the scalar basis tracked by adder_protect.
constexpr std::array<Gate, 3> binary_gates = {And, Or, Xor};
constexpr std::array<IdString, 3> input_ports = {ID::A, ID::B, ID::S};

Mask operate(Gate gate, Mask a, Mask b)
{
    switch (gate) {
    case Buf: return a;
    case Not: return ~a;
    case And: return a & b;
    case Nand: return ~(a & b);
    case Or: return a | b;
    case Nor: return ~(a | b);
    case Xor: return a ^ b;
    case Xnor: return ~(a ^ b);
    case Mux: log_abort();
    }
    log_abort();
}

struct Scalar {
    Gate gate;
    SigBit y;
    std::array<SigBit, 3> in;
    int arity() const { return gate == Mux ? 3 : gate <= Not ? 1 : 2; }
};

struct Reader {
    Cell *cell;
    IdString port;
};

struct Observation {
    Truth care;
    pool<SigBit> guards;
};

Observation unconditional() { return {constant(all), {}}; }

void unite(Observation &out, const Observation &path)
{
    Cut support = merge(out.care.support, path.care.support);
    if (GetSize(support) > cut_size) {
        out = unconditional();
        return;
    }
    const Mask bits = lift(out.care, support) | lift(path.care, support);
    out.care = truth(std::move(support), bits);
    if (bits == all)
        out.guards.clear();
    else
        for (SigBit bit : path.guards)
            out.guards.insert(bit);
}

struct Group {
    SigBit select;
    std::vector<Cell *> muxes;
    Truth value;
    Observation observation;
};

struct Predicate {
    SigBit a, b;
    std::optional<Gate> gate;
    Mask bits;
};

struct Quote {
    Area gain = 0;
    std::vector<Cell *> removed;
};

struct Target {
    int group;
    bool swap;
};

struct Edit {
    std::vector<Target> targets;
    Predicate predicate;
    Quote quote;
};

struct Fit {
    int group;
    Mask value, care;
};

struct Metrics {
    int controls = 0, eligible = 0, dont_care = 0, pairs = 0, compatible = 0, profitable = 0, commits = 0;
    int merged_groups = 0, max_groups = 0, rewired_muxes = 0, removed_gates = 0, added_gates = 0;
    Area estimated_gain = 0;
};

struct Net {
    Module *module;
    SigMap sigmap;
    const std::array<Area, 8> &prices;
    pool<SigBit> inputs, boundary, opaque;
    dict<SigBit, Cell *> drivers;
    dict<SigBit, std::vector<Reader>> readers;
    dict<Cell *, Scalar> gates;
    dict<SigBit, std::optional<Truth>> values;
    std::array<dict<SigBit, Observation>, observation_depth> observations;

    Net(Module *module, const CellTypes &celltypes, const std::array<Area, 8> &prices)
        : module(module), sigmap(module), prices(prices)
    {
        for (auto wire : module->wires()) {
            if (!wire->port_input && !wire->port_output && !wire->get_bool_attribute(ID::keep))
                continue;
            for (SigBit bit : sigmap(SigSpec(wire))) {
                if (wire->port_input)
                    inputs.insert(bit);
                if (wire->port_output || wire->get_bool_attribute(ID::keep))
                    boundary.insert(bit);
            }
        }
        for (auto cell : module->cells()) {
            const bool known = celltypes.cell_known(cell->type);
            for (const auto &port : cell->connections()) {
                const bool read = !known || celltypes.cell_input(cell->type, port.first);
                const bool write = celltypes.cell_output(cell->type, port.first);
                for (SigBit bit : sigmap(port.second)) {
                    if (!bit.wire)
                        continue;
                    if (read)
                        readers[bit].push_back({cell, port.first});
                    if (write) {
                        auto added = drivers.emplace(bit, cell);
                        if (!added.second)
                            added.first->second = nullptr;
                    }
                    if (!known)
                        opaque.insert(bit);
                }
            }
        }
        for (auto cell : module->cells()) {
            auto type = std::find(types.begin(), types.end(), cell->type);
            if (type == types.end())
                continue;
            const SigBit y = sigmap(cell->getPort(ID::Y))[0];
            auto driver = drivers.find(y);
            if (driver == drivers.end() || driver->second != cell || inputs.count(y) || opaque.count(y))
                continue;
            Scalar scalar{Gate(type - types.begin()), y, {}};
            for (int i = 0; i < scalar.arity(); ++i)
                scalar.in[i] = sigmap(cell->getPort(input_ports[i]))[0];
            gates.emplace(cell, scalar);
        }
    }

    const Scalar *driver(SigBit bit) const
    {
        auto it = drivers.find(bit);
        if (it == drivers.end())
            return nullptr;
        auto node = gates.find(it->second);
        return node == gates.end() ? nullptr : &node->second;
    }

    // Only primary-input Boolean cones are admitted. A new predicate cannot depend on an edited MUX.
    std::optional<Truth> value(SigBit bit)
    {
        if (!bit.wire) {
            if (bit.data == State::S0 || bit.data == State::S1)
                return constant(bit.data == State::S1 ? all : 0);
            return std::nullopt;
        }
        auto cached = values.emplace(bit, std::nullopt);
        if (!cached.second)
            return cached.first->second;
        if (opaque.count(bit))
            return std::nullopt;
        if (inputs.count(bit) && !drivers.count(bit))
            return values.at(bit) = Truth{{bit}, variables[0]};
        const Scalar *node = driver(bit);
        if (!node || node->gate == Mux)
            return std::nullopt;
        auto a = value(node->in[0]);
        if (!a)
            return std::nullopt;
        if (node->arity() == 1)
            return values.at(bit) = truth(a->support, operate(node->gate, a->bits, 0));
        auto b = value(node->in[1]);
        if (!b)
            return std::nullopt;
        Cut support = merge(a->support, b->support);
        if (GetSize(support) > cut_size)
            return std::nullopt;
        const Mask bits = operate(node->gate, lift(*a, support), lift(*b, support));
        return values.at(bit) = truth(std::move(support), bits);
    }

    // A cut point is considered observed under every assignment. Along data edges, a stable
    // control may mask the path. Every path is included, including external pins on intermediate nets.
    Observation observe(SigBit bit, int depth)
    {
        if (depth == 0 || boundary.count(bit))
            return unconditional();
        auto &cache = observations[depth - 1];
        auto cached = cache.find(bit);
        if (cached != cache.end())
            return cached->second;

        Observation out{constant(0), {}};
        auto consumers = readers.find(bit);
        if (consumers != readers.end())
            for (const Reader &use : consumers->second) {
                auto it = gates.find(use.cell);
                if (it == gates.end() || use.cell->get_bool_attribute(ID::keep) || use.port == ID::S) {
                    out = unconditional();
                    break;
                }
                const auto &node = it->second;
                Observation path = observe(node.y, depth - 1);
                std::optional<SigBit> guard;
                bool positive = true;
                const int arm = use.port == ID::B;
                if (node.gate == Mux && node.in[0] != node.in[1]) {
                    guard = node.in[2];
                    positive = arm;
                } else if ((node.gate == And || node.gate == Nand || node.gate == Or || node.gate == Nor)
                           && node.in[0] != node.in[1]) {
                    guard = node.in[1 - arm];
                    positive = node.gate == And || node.gate == Nand;
                }
                if (guard) {
                    auto mask = value(*guard);
                    if (mask) {
                        Cut support = merge(path.care.support, mask->support);
                        if (GetSize(support) <= cut_size) {
                            const Mask active = lift(*mask, support) ^ (positive ? 0 : all);
                            const Mask bits = lift(path.care, support) & active;
                            path.care = truth(std::move(support), bits);
                            if (node.gate == Mux && guard->wire)
                                path.guards.insert(*guard);
                        }
                    }
                }
                unite(out, path);
                if (out.care.bits == all)
                    break;
            }
        return cache.emplace(bit, std::move(out)).first->second;
    }

    std::vector<Group> groups(Metrics &metrics)
    {
        dict<SigBit, std::vector<Cell *>> by_select;
        for (auto cell : module->selected_cells()) {
            auto it = gates.find(cell);
            if (it == gates.end() || it->second.gate != Mux || cell->get_bool_attribute(ID::keep))
                continue;
            const SigBit select = it->second.in[2];
            if (select.wire)
                by_select[select].push_back(cell);
        }
        metrics.controls += GetSize(by_select);
        std::vector<Group> result;
        for (auto &entry : by_select) {
            auto function = value(entry.first);
            if (!function || function->bits == 0 || function->bits == all)
                continue;
            Observation observation{constant(0), {}};
            for (Cell *cell : entry.second) {
                const auto &node = gates.at(cell);
                if (node.in[0] != node.in[1])
                    unite(observation, observe(node.y, observation_depth));
                if (observation.care.bits == all)
                    break;
            }
            ++metrics.eligible;
            if (observation.care.bits != all)
                ++metrics.dont_care;
            if (observation.care.bits != 0)
                result.push_back({entry.first, std::move(entry.second), std::move(*function), std::move(observation)});
        }
        std::sort(result.begin(), result.end(), [](const Group &a, const Group &b) {
            return a.select < b.select;
        });
        return result;
    }

    // Quote the union of decoder cones that lose their last reader. Reused inputs of
    // the new predicate and every external fanout keep their drivers in the solution.
    Quote quote(const std::vector<Group> &groups, const std::vector<Target> &targets,
                const Predicate &predicate) const
    {
        dict<SigBit, int> delta;
        std::vector<SigBit> work;
        for (const Target &target : targets) {
            const auto &group = groups[target.group];
            if (!predicate.gate && group.select == predicate.a)
                continue;
            const int count = GetSize(group.muxes);
            delta[group.select] -= count;
            work.push_back(group.select);
            if (!predicate.gate)
                delta[predicate.a] += count;
        }
        Quote result;
        if (predicate.gate) {
            result.gain -= prices[*predicate.gate];
            ++delta[predicate.a];
            ++delta[predicate.b];
        }
        pool<SigBit> dead;
        while (!work.empty()) {
            const SigBit bit = work.back();
            work.pop_back();
            const auto *node = driver(bit);
            if (!node || node->gate == Mux || boundary.count(bit) || dead.count(bit))
                continue;
            auto sinks = readers.find(bit);
            const int count = sinks == readers.end() ? 0 : GetSize(sinks->second);
            Cell *cell = drivers.at(bit);
            if (count + delta.at(bit) != 0 || cell->get_bool_attribute(ID::keep))
                continue;
            dead.insert(bit);
            result.removed.push_back(cell);
            result.gain += prices[node->gate];
            for (int i = 0; i < node->arity(); ++i) {
                --delta[node->in[i]];
                work.push_back(node->in[i]);
            }
        }
        return result;
    }

    bool run(Metrics &metrics, bool first_round)
    {
        Metrics census;
        const std::vector<Group> group = groups(census);
        if (first_round) {
            metrics.controls += census.controls;
            metrics.eligible += census.eligible;
            metrics.dont_care += census.dont_care;
        }
        if (GetSize(group) < 2)
            return false;
        std::vector<Cut> group_support;
        for (const Group &g : group)
            group_support.push_back(merge(g.value.support, g.observation.care.support));
        std::vector<SigBit> available;
        for (const auto &entry : values)
            if (entry.second && entry.second->bits != 0 && entry.second->bits != all)
                available.push_back(entry.first);
        std::sort(available.begin(), available.end());
        std::optional<Edit> best;

        for (int i = 0; i < GetSize(group); ++i)
            for (int j = i + 1; j < GetSize(group); ++j) {
                const auto &a = group[i], &b = group[j];
                if ((!driver(a.select) && !driver(b.select))
                    || (a.observation.care.bits == all && b.observation.care.bits == all))
                    continue;
                const Cut support = merge(group_support[i], group_support[j]);
                if (GetSize(support) > cut_size)
                    continue;
                const Mask fa = lift(a.value, support), fb = lift(b.value, support);
                if ((fa ^ fb) == 0 || (fa ^ fb) == all)
                    continue;
                ++metrics.pairs;
                const Mask ca = lift(a.observation.care, support), cb = lift(b.observation.care, support);
                const Mask overlap = ca & cb, disagreement = (fa ^ fb) & overlap;
                if (disagreement != 0 && disagreement != overlap)
                    continue;

                std::vector<Fit> fits;
                for (int k = 0; k < GetSize(group); ++k)
                    if (k != i && k != j && std::includes(support.begin(), support.end(),
                                                         group_support[k].begin(), group_support[k].end()))
                        fits.push_back({k, lift(group[k].value, support), lift(group[k].observation.care, support)});

                bool compatible = false, profitable = false;
                auto offer = [&](const Predicate &predicate) {
                    if (predicate.bits == 0 || predicate.bits == all)
                        return;
                    std::vector<Target> targets;
                    pool<SigBit> changed;
                    pool<SigBit> guards;
                    auto append = [&](const Fit &fit) {
                        const Mask diff = (predicate.bits ^ fit.value) & fit.care;
                        if (diff != 0 && diff != fit.care)
                            return false;
                        const Group &g = group[fit.group];
                        const bool swap = diff != 0;
                        const bool rewired = predicate.gate || predicate.a != g.select || swap;
                        if (rewired) {
                            if (guards.count(g.select) || g.observation.guards.count(g.select))
                                return false;
                            for (SigBit bit : g.observation.guards)
                                if (changed.count(bit))
                                    return false;
                            changed.insert(g.select);
                            for (SigBit bit : g.observation.guards)
                                guards.insert(bit);
                        }
                        targets.push_back({fit.group, swap});
                        return true;
                    };
                    if (!append({i, fa, ca}) || !append({j, fb, cb}))
                        return;
                    for (const Fit &fit : fits)
                        append(fit);
                    compatible = true;
                    Quote q = quote(group, targets, predicate);
                    if (q.gain <= 0)
                        return;
                    profitable = true;
                    if (!best || q.gain > best->quote.gain
                        || (q.gain == best->quote.gain && targets.size() > best->targets.size()))
                        best = Edit{std::move(targets), predicate, std::move(q)};
                };

                std::vector<std::pair<SigBit, Mask>> pool;
                for (SigBit bit : available) {
                    const Truth &exact = *values.at(bit);
                    if (std::includes(support.begin(), support.end(), exact.support.begin(), exact.support.end())) {
                        const Mask bits = lift(exact, support);
                        pool.emplace_back(bit, bits);
                        offer({bit, {}, std::nullopt, bits});
                    }
                }
                for (int x = 0; x < GetSize(pool); ++x)
                    for (int y = x + 1; y < GetSize(pool); ++y)
                        for (Gate gate : binary_gates)
                            offer({pool[x].first, pool[y].first, gate, operate(gate, pool[x].second, pool[y].second)});
                metrics.compatible += compatible;
                metrics.profitable += profitable;
            }

        if (!best)
            return false;
        SigBit select = best->predicate.a;
        if (auto gate = best->predicate.gate) {
            select = SigBit(module->addWire(NEW_ID));
            Cell *decoder = module->addCell(NEW_ID, types[*gate]);
            decoder->setPort(ID::A, best->predicate.a);
            decoder->setPort(ID::B, best->predicate.b);
            decoder->setPort(ID::Y, select);
            ++metrics.added_gates;
        }
        for (const Target &target : best->targets) {
            const auto &g = group[target.group];
            if (g.select == select && !target.swap)
                continue;
            for (auto cell : g.muxes) {
                if (target.swap) {
                    const auto a = cell->getPort(ID::A);
                    cell->setPort(ID::A, cell->getPort(ID::B));
                    cell->setPort(ID::B, a);
                }
                cell->setPort(ID::S, select);
                ++metrics.rewired_muxes;
            }
        }
        for (auto cell : best->quote.removed)
            module->remove(cell);
        ++metrics.commits;
        metrics.merged_groups += GetSize(best->targets);
        metrics.max_groups = std::max(metrics.max_groups, GetSize(best->targets));
        metrics.removed_gates += GetSize(best->quote.removed);
        metrics.estimated_gain += best->quote.gain;
        return true;
    }
};

struct MuxJointTrialPass : Pass {
    MuxJointTrialPass() : Pass("mux_joint_trial", "share one selection predicate across observed MUX groups") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        const auto start = std::chrono::steady_clock::now();
        const auto &lib = xls_share::liberty_cover::library(design->scratchpad_get_string("datapath.liberty"));
        std::array<Area, 8> prices;
        for (int i = 0; i < GetSize(prices); ++i)
            prices[i] = xls_share::liberty_cover::cell_area(lib, library_cells[i]);
        Metrics metrics;
        CellTypes celltypes(design);
        for (auto module : design->selected_unboxed_whole_modules()) {
            bool first_round = true;
            // Rebuild after each merge. The active MUX control count and decoder area strictly decrease.
            while (Net(module, celltypes, prices).run(metrics, first_round))
                first_round = false;
        }

        log("MUX_JOINT_TRIAL controls=%d eligible=%d dont_care=%d pairs=%d compatible=%d profitable=%d "
            "commits=%d merged_groups=%d max_groups=%d rewired_muxes=%d removed_gates=%d added_gates=%d "
            "estimated_gain=%.6f runtime_s=%.9f\n",
            metrics.controls, metrics.eligible, metrics.dont_care, metrics.pairs, metrics.compatible,
            metrics.profitable, metrics.commits, metrics.merged_groups, metrics.max_groups,
            metrics.rewired_muxes, metrics.removed_gates, metrics.added_gates,
            double(metrics.estimated_gain) / xls_share::liberty_cover::scale,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    }
} MuxJointTrialPass;

PRIVATE_NAMESPACE_END
