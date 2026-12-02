// Included after both column generators. Alternatives use the original MACC
// output bits as interfaces; the retained implementation has no choice cells.
namespace choice_cover {

using Area = xls_share::liberty_cover::Area;
using Ref = int;
using GateKey = std::pair<IdString, Triple>;
constexpr Ref boundary = -1;

struct Node {
    Cell *cell;
    Triple inputs;
    Pair outputs;
    int ninputs, noutputs;
    bool generated;
    std::array<Ref, 3> deps{};
    std::array<Area, 4> price{};
};

struct Root {
    SigBit output;
    Pair signals;
    int owner;
    std::array<Ref, 2> driver{};
};

struct Prices {
    Area inv, and2, or2, xor2, fa, ha, nand2;

    explicit Prices(const Design *design)
    {
        const auto path = design->scratchpad_get_string("datapath.liberty");
        if (path.empty())
            log_cmd_error("auto_columns_choices needs the datapath.liberty scratchpad path.\n");
        const auto &lib = xls_share::liberty_cover::library(path);
        auto area = [&](const char *name) { return xls_share::liberty_cover::cell_area(lib, name); };
        inv = area("INVX1");
        and2 = area("AND2X1");
        or2 = area("OR2X1");
        xor2 = area("XOR2X1");
        fa = area("FAX1");
        ha = area("HAX1");
        nand2 = area("NAND2X1");
    }

    std::array<Area, 4> operator()(const Node &node) const
    {
        const auto type = node.cell->type;
        if (type != ID($fa)) {
            const Area area = type == ID($_NOT_) ? inv : type == ID($_AND_) ? and2 : type == ID($_OR_) ? or2 : xor2;
            return {0, area, area, area};
        }
        if (node.inputs[2] == State::S0)
            return {0, std::min(xor2, ha), std::min(and2, ha), ha};
        // An unused terminal need not be covered; a complete cell is also
        // a possible single-pin implementation. ABC/DC may choose other cuts.
        return {0, std::min(2 * xor2, fa), std::min(or2 + 3 * nand2, fa), fa};
    }
};

struct Network {
    const ModWalker &graph;
    Prices prices;
    pool<Cell *> original, replaced, priced_original;
    std::vector<Node> nodes;
    dict<SigBit, Ref> drivers;
    dict<GateKey, int> physical;
    dict<SigBit, Cell *> pending;
    dict<SigBit, SigBit> representative;
    std::vector<Cell *> made;
    pool<Wire *> made_wires;
    std::vector<Ref> fixed;
    std::vector<Root> roots;

    Network(Design *design, const ModWalker &graph, const std::vector<Job> &jobs)
        : graph(graph), prices(design)
    {
        for (const auto &job : jobs)
            replaced.insert(job.cell);
        for (auto *cell : graph.module->cells()) {
            original.insert(cell);
            if (!eligible_original(cell))
                continue;
            const auto node = describe(cell, false);
            const auto index = add(node);
            physical.emplace(key(node), index);
            priced_original.insert(cell);
        }
        auto require = [&](SigBit bit) {
            const auto ref = driver(bit);
            if (ref != boundary)
                fixed.push_back(ref);
        };
        for (auto bit : graph.signal_outputs)
            require(bit);
        for (const auto &[bit, readers] : graph.signal_consumers)
            if (std::any_of(readers.begin(), readers.end(), [&](const auto &reader) {
                    return !replaced.count(reader.cell) && !priced_original.count(reader.cell);
                }))
                require(bit);
        for (const auto &node : nodes)
            if (node.cell->has_keep_attr())
                for (int pin = 0; pin < node.noutputs; ++pin)
                    require(node.outputs[pin]);
        for (auto *wire : graph.module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (auto bit : graph.sigmap(wire))
                    require(bit);
        std::sort(fixed.begin(), fixed.end());
        fixed.erase(std::unique(fixed.begin(), fixed.end()), fixed.end());
    }

    bool eligible_original(Cell *cell) const
    {
        const auto type = cell->type;
        if (!type.in(ID($_NOT_), ID($_AND_), ID($_OR_), ID($_XOR_), ID($_XNOR_), ID($fa)))
            return false;
        const auto y = graph.sigmap(cell->getPort(ID::Y));
        if (GetSize(y) != 1 || !unique_driver(graph, cell, ID::Y, 0, y[0]))
            return false;
        if (type != ID($fa))
            return true;
        const auto x = graph.sigmap(cell->getPort(ID::X));
        return GetSize(x) == 1 && unique_driver(graph, cell, ID::X, 0, x[0]);
    }

    Node describe(Cell *cell, bool generated) const
    {
        const auto type = cell->type;
        const int ninputs = type == ID($_NOT_) ? 1 : type == ID($fa) ? 3 : 2;
        const int noutputs = type == ID($fa) ? 2 : 1;
        Node node{cell, {}, {}, ninputs, noutputs, generated};
        const std::array<IdString, 3> pins{ID::A, ID::B, ID::C};
        auto signal = [&](IdString pin) {
            const SigBit bit = cell->getPort(pin).as_bit();
            return generated ? bit : graph.sigmap(bit);
        };
        for (int pin = 0; pin < ninputs; ++pin)
            node.inputs[pin] = signal(pins[pin]);
        node.outputs[0] = signal(ID::Y);
        if (noutputs == 2)
            node.outputs[1] = signal(ID::X);
        return node;
    }

    static GateKey key(const Node &node)
    {
        auto inputs = node.inputs;
        std::sort(inputs.begin(), inputs.begin() + node.ninputs);
        return {node.cell->type, inputs};
    }

    int add(Node node)
    {
        const int index = GetSize(nodes);
        node.price = prices(node);
        for (int pin = 0; pin < node.noutputs; ++pin)
            drivers.emplace(node.outputs[pin], 2 * index + pin);
        nodes.push_back(node);
        return index;
    }

    Ref driver(SigBit bit) const
    {
        const auto found = drivers.find(bit);
        return found == drivers.end() ? boundary : found->second;
    }

    SigBit intern(SigBit bit)
    {
        if (const auto it = representative.find(bit); it != representative.end())
            return it->second;
        const auto source = pending.find(bit);
        if (source == pending.end())
            return bit;

        auto node = describe(source->second, true);
        for (int pin = 0; pin < node.ninputs; ++pin)
            node.inputs[pin] = intern(node.inputs[pin]);
        const auto [position, fresh] = physical.emplace(key(node), GetSize(nodes));
        if (fresh)
            add(node);
        const auto &kept = nodes[position->second];
        for (int pin = 0; pin < node.noutputs; ++pin)
            representative.emplace(node.outputs[pin], kept.outputs[pin]);
        return representative.at(bit);
    }

    void build(const std::vector<Job> &jobs, const std::vector<std::array<SigSpec, 2>> &alternatives)
    {
        for (auto *cell : graph.module->cells()) {
            if (original.count(cell))
                continue;
            made.push_back(cell);
            const auto node = describe(cell, true);
            for (int pin = 0; pin < node.noutputs; ++pin) {
                pending.emplace(node.outputs[pin], cell);
                made_wires.insert(node.outputs[pin].wire);
            }
        }
        for (int job = 0; job < GetSize(jobs); ++job) {
            int pos = 0;
            for (int bit = 0; bit < GetSize(jobs[job].observed); ++bit) {
                if (!jobs[job].observed[bit])
                    continue;
                const Pair candidates{intern(alternatives[job][0][pos]), intern(alternatives[job][1][pos])};
                roots.push_back({jobs[job].output[bit], candidates, job,
                                 {driver(candidates[0]), driver(candidates[1])}});
                ++pos;
            }
        }
        for (auto &node : nodes)
            for (int pin = 0; pin < node.ninputs; ++pin)
                node.deps[pin] = driver(node.inputs[pin]);
    }
};

struct Cover {
    const Network &network;
    std::vector<std::array<int, 2>> uses;
    std::vector<char> sides;
    std::vector<Ref> pending;
    Area area = 0;

    Cover(const Network &network, char seed)
        : network(network), uses(network.nodes.size()), sides(network.roots.size(), seed)
    {
        for (auto ref : network.fixed)
            update(ref, 1);
        for (const auto &root : network.roots)
            update(root.driver[seed], 1);
    }

    int mask(int index) const
    {
        return (uses[index][0] != 0) | ((uses[index][1] != 0) << 1);
    }

    void update(Ref ref, int delta)
    {
        pending.push_back(ref);
        while (!pending.empty()) {
            const Ref current = pending.back();
            pending.pop_back();
            if (current == boundary)
                continue;
            const int index = current / 2, pin = current % 2;
            const auto &node = network.nodes[index];
            const int before = mask(index);
            uses[index][pin] += delta;
            const int after = mask(index);
            area += node.price[after] - node.price[before];
            // The two output pins share one cell and one set of input references.
            if ((!before) != (!after))
                for (int i = 0; i < node.ninputs; ++i)
                    pending.push_back(node.deps[i]);
        }
    }

    void set(int bit, char side)
    {
        if (sides[bit] == side)
            return;
        const auto &root = network.roots[bit];
        update(root.driver[side], 1);
        update(root.driver[sides[bit]], -1);
        sides[bit] = side;
    }

    bool vary(int start, int end, char side)
    {
        const Area before = area;
        for (int bit = start; bit < end; ++bit)
            set(bit, side);
        if (area < before)
            return true;
        return false;
    }

    void search(bool whole_words_only = false)
    {
        // Strict descent avoids cycling on equal-cost choices. Whole-word moves
        // can release shared carry cones before individual observations can move.
        bool progress;
        std::vector<char> saved;
        do {
            progress = false;
            for (int start = 0; start < GetSize(sides);) {
                int end = start + 1;
                while (end < GetSize(sides) && network.roots[end].owner == network.roots[start].owner)
                    ++end;
                if (end - start > 1) {
                    for (char side : {0, 1}) {
                        saved.assign(sides.begin() + start, sides.begin() + end);
                        if (vary(start, end, side)) {
                            progress = true;
                        } else {
                            for (int i = start; i < end; ++i)
                                set(i, saved[i - start]);
                        }
                    }
                }
                start = end;
            }
            if (!whole_words_only)
                for (int bit = 0; bit < GetSize(sides); ++bit) {
                    if (network.roots[bit].signals[0] == network.roots[bit].signals[1])
                        continue;
                    const auto previous = sides[bit];
                    if (vary(bit, bit + 1, !previous))
                        progress = true;
                    else
                        set(bit, previous);
                }
        } while (progress);
    }
};

#ifdef AUTO_COLUMNS_CUT
#include "cut.h"
#endif

void commit(Design *design, Network &network, const Cover &cover, const std::vector<Job> &jobs, Counts &counts)
{
    auto *module = network.graph.module;
    pool<Cell *> retained;
    std::vector<dadda::Endpoints> endpoints;
    std::vector<int> arms(jobs.size());
    const std::array<IdString, 3> input_pins{ID::A, ID::B, ID::C};
    for (int index = 0; index < GetSize(network.nodes); ++index) {
        const auto &node = network.nodes[index];
        const int mask = cover.mask(index);
        if (!node.generated || !mask)
            continue;
        retained.insert(node.cell);
        for (int pin = 0; pin < node.ninputs; ++pin)
            node.cell->setPort(input_pins[pin], node.inputs[pin]);
        for (int pin = 0; pin < node.noutputs; ++pin)
            network.made_wires.erase(node.outputs[pin].wire);
        if (node.noutputs == 2) {
            if (node.inputs[2] == State::S0)
                ++counts.ha_new;
            else
                ++counts.fa_new;
            if (mask == 3)
                endpoints.push_back({node.inputs[0], node.inputs[1], node.inputs[2], node.outputs[0], node.outputs[1]});
            else
                ++counts.choice_single_pin;
        }
    }
    for (auto *cell : network.made)
        if (!retained.count(cell))
            module->remove(cell);
    for (const auto &job : jobs)
        module->remove(job.cell);
    for (int i = 0; i < GetSize(network.roots); ++i) {
        const auto &root = network.roots[i];
        const auto side = cover.sides[i];
        module->connect(root.output, root.signals[side]);
        if (root.signals[0] != root.signals[1]) {
            ++counts.choice_bits;
            counts.choice_signed_bits += side;
            arms[root.owner] |= 1 << side;
        }
    }
    module->remove(network.made_wires);
    dadda::remember(design, module, endpoints);
    counts.choice_generated += network.made.size();
    counts.choice_kept += retained.size();
    counts.choice_mixed_jobs += std::count(arms.begin(), arms.end(), 3);
}

} // namespace choice_cover

bool has_signed_terms(const Job &job)
{
    const auto &terms = job.arithmetic.terms;
    return std::any_of(terms.begin(), terms.end(), [](const auto &term) { return term.do_subtract || term.is_signed; });
}

bool choose_columns(Design *design, const ModWalker &graph, std::vector<Job> &jobs, Counts &counts)
{
    if (std::none_of(jobs.begin(), jobs.end(), has_signed_terms))
        return false;

    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    choice_cover::Network network(design, graph, jobs);
    Counts alternative;
    Gates plain(graph, counts), signed_gates(graph, alternative);
    std::vector<std::array<SigSpec, 2>> candidates(jobs.size());
    const int prev_fa = counts.fa_new, prev_ha = counts.ha_new;
    for (int i = 0; i < GetSize(jobs); ++i) {
        auto &job = jobs[i];
        const int width = GetSize(job.observed);
        counts.bits += width;
        counts.truncated += GetSize(job.output) - width;
        ++counts.accepted;
        Columns columns(plain, width);
        for (const auto &term : job.arithmetic.terms)
            columns.append(term);
        columns.close(job, &candidates[i][0]);
        if (!has_signed_terms(job))
            candidates[i][1] = candidates[i][0];
    }
    for (int i = 0; i < GetSize(jobs); ++i) {
        const auto &job = jobs[i];
        if (!has_signed_terms(job))
            continue;
        ++counts.signed_jobs;
        Columns columns(signed_gates, GetSize(job.observed));
        SignedColumns heap(columns);
        for (const auto &term : job.arithmetic.terms)
            heap.append(term);
        heap.close(job, &candidates[i][1]);
    }
    counts.cancelled_dots += alternative.cancelled_dots;
    counts.negative_triples += alternative.negative_triples;
    counts.normalized_negative += alternative.normalized_negative;
    network.build(jobs, candidates);

    choice_cover::Cover first(network, 0), second(network, 1);
    const auto plain_area = first.area, signed_area = second.area;
    counts.choice_plain_u += plain_area;
    counts.choice_signed_u += signed_area;
    first.search();
    second.search();
    const auto &winner = first.area <= second.area ? first : second;
    counts.fa_new = prev_fa;
    counts.ha_new = prev_ha;
#ifdef AUTO_COLUMNS_CUT
    const choice_cover::Cover original(network, plain_area <= signed_area ? 0 : 1);
    const auto &local = winner.area < std::min(plain_area, signed_area) ? winner : original;
    auto picked = choice_cover::cut::improve(local, counts);
    counts.choice_picked_u += picked.area;
    choice_cover::commit(design, network, picked, jobs, counts);
#else
    if (winner.area < std::min(plain_area, signed_area)) {
        counts.choice_picked_u += winner.area;
        choice_cover::commit(design, network, winner, jobs, counts);
    } else {
        const choice_cover::Cover original(network, plain_area <= signed_area ? 0 : 1);
        counts.choice_picked_u += original.area;
        choice_cover::commit(design, network, original, jobs, counts);
    }
#endif
    counts.choice_s += std::chrono::duration<double>(Clock::now() - started).count();
    return true;
}
