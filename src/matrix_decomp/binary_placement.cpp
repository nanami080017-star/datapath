#include "binary_placement.h"
#include "guards.h"
#include <algorithm>
#include <array>
#include <queue>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

// Dinic's level graph also identifies the source side after the last search.
struct CutNetwork {
    struct Edge { int to, reverse; int64_t capacity; };
    std::vector<std::vector<Edge>> graph;
    std::vector<int> level, next;

    explicit CutNetwork(int n) : graph(n), level(n), next(n) {}

    void add(int from, int to, int64_t capacity)
    {
        if (capacity) {
            graph[from].push_back({to, GetSize(graph[to]), capacity});
            graph[to].push_back({from, GetSize(graph[from]) - 1, 0});
        }
    }

    int64_t push(int v, int sink, int64_t limit)
    {
        if (v == sink)
            return limit;
        for (int &i = next[v]; i < GetSize(graph[v]); ++i) {
            auto &edge = graph[v][i];
            if (!edge.capacity || level[edge.to] != level[v] + 1)
                continue;
            int64_t sent = push(edge.to, sink, std::min(limit, edge.capacity));
            if (sent) {
                edge.capacity -= sent;
                graph[edge.to][edge.reverse].capacity += sent;
                return sent;
            }
        }
        return 0;
    }

    void solve(int source, int sink, int64_t bound)
    {
        for (;;) {
            std::fill(level.begin(), level.end(), -1);
            std::queue<int> pending;
            pending.push(source);
            level[source] = 0;
            while (!pending.empty()) {
                int v = pending.front();
                pending.pop();
                for (const auto &edge : graph[v])
                    if (edge.capacity && level[edge.to] < 0) {
                        level[edge.to] = level[v] + 1;
                        pending.push(edge.to);
                    }
            }
            if (level[sink] < 0)
                return;
            std::fill(next.begin(), next.end(), 0);
            while (push(source, sink, bound)) {}
        }
    }
};

PRIVATE_NAMESPACE_END

YOSYS_NAMESPACE_BEGIN

matrix::PlacementSolution matrix::minimum_placement(
    const std::vector<PlacementNode> &nodes, const std::vector<PlacementCharge> &extra)
{
    PlacementSolution result;
    if (nodes.empty())
        return result;
    const int stages = GetSize(nodes.front().advance);
    const int count = GetSize(nodes) * stages;
    const int source = 2 * count + GetSize(extra), sink = source + 1;
    CutNetwork network(sink + 1);

    int64_t hard = 1;
    for (const auto &node : nodes)
        for (int j = 0; j < stages; ++j)
            hard += node.advance[j] + std::abs(node.route[j + 1] - node.route[j]);
    for (const auto &group : extra)
        hard += group.cost;

    // The sink side of (v,j) means stage[v] >= j+1. Marginal differences
    // encode any unary routing cost. A conversion auxiliary charges even
    // when many successors simultaneously require this prefix.
    for (int i = 0; i < GetSize(nodes); ++i) {
        const auto &v = nodes[i];
        const int fixed = v.fixed >= 0 ? v.fixed : (v.leaf ? 0 : -1);
        for (int j = 0; j < stages; ++j) {
            int x = i * stages + j, h = count + x;
            const int64_t diff = v.route[j + 1] - v.route[j];
            if (diff >= 0)
                network.add(source, x, diff);
            else
                network.add(x, sink, -diff);
            if (fixed >= 0) {
                if (j < fixed) network.add(x, sink, hard);
                else network.add(source, x, hard);
            }
            if (j + 1 < stages)
                network.add(x, x + 1, hard);
            network.add(x, h, v.advance[j]);
            if (v.external || v.observed_stage > j)
                network.add(h, sink, hard);
            for (int u : v.users) {
                network.add(u * stages + j, x, hard);
                network.add(h, u * stages + j, hard);
            }
        }
    }
    for (int g = 0; g < GetSize(extra); ++g) {
        const auto &group = extra[g];
        int aux = 2 * count + g;
        network.add(source, aux, group.cost);
        for (const auto &[u, threshold] : group.demands)
            network.add(aux, u * stages + threshold - 1, hard);
    }

    network.solve(source, sink, hard);
    result.stage.resize(nodes.size());
    for (int i = 0; i < GetSize(nodes); ++i)
        for (int j = 0; j < stages; ++j)
            result.stage[i] += network.level[i * stages + j] < 0;

    result.needed = result.stage;
    for (int i = 0; i < GetSize(nodes); ++i) {
        const auto &v = nodes[i];
        const int stage = result.stage[i];
        const int fixed = v.fixed >= 0 ? v.fixed : (v.leaf ? 0 : -1);
        result.feasible &= fixed < 0 || stage == fixed;
        int &needed = result.needed[i];
        needed = std::max(needed, v.external ? stages : v.observed_stage);
        for (int u : v.users) {
            result.feasible &= stage <= result.stage[u];
            needed = std::max(needed, result.stage[u]);
        }
        result.cost += v.route[stage];
        for (int j = stage; j < needed; ++j)
            result.cost += v.advance[j];
    }
    for (const auto &group : extra)
        if (std::any_of(group.demands.begin(), group.demands.end(), [&](auto demand) {
            return result.stage[demand.first] >= demand.second;
        }))
            result.cost += group.cost;
    return result;
}

YOSYS_NAMESPACE_END

PRIVATE_NAMESPACE_BEGIN

struct BinaryTemplate {
    IdString kind;
    dict<IdString, Const> parameters;
    int width;
};

struct MuxBit {
    int low, high, output;
};

struct BinaryNode {
    Cell *cell;
    SigSpec output;
    int type = -1, left = -1, right = -1;
    SigBit select;
    std::array<std::vector<int>, 2> tuple;
    std::vector<MuxBit> choices;
    std::vector<int> users;
    bool external = false;

    bool leaf() const { return left < 0; }
};

class BinaryNetwork {
    Module *module;
    ModWalker walker;
    matrix::Guards guards;
    std::vector<BinaryNode> nodes;
    std::vector<BinaryTemplate> types;
    using Signature = std::tuple<IdString, int, int, int, bool, bool>;
    dict<Signature, int> signatures;
    dict<SigSpec, Cell *> producers;
    dict<Cell *, int> known;
    dict<SigBit, int> atoms;
    std::vector<SigBit> bits;

    bool owns(Cell *cell, const SigSpec &output) const
    {
        for (int i = 0; i < GetSize(output); ++i) {
            SigBit bit = output[i];
            auto it = walker.signal_drivers.find(bit);
            if (walker.signal_inputs.count(bit) || it == walker.signal_drivers.end() ||
                GetSize(it->second) != 1 || it->second.begin()->cell != cell ||
                it->second.begin()->offset != i)
                return false;
        }
        return !output.empty();
    }

    int atom(SigBit bit)
    {
        auto [it, fresh] = atoms.emplace(bit, GetSize(bits));
        if (fresh)
            bits.push_back(bit);
        return it->second;
    }

    void read_leaf(BinaryNode &v)
    {
        auto cell = v.cell;
        auto a = walker.sigmap(cell->getPort(ID::A));
        auto b = walker.sigmap(cell->getPort(ID::B));
        const int width = GetSize(v.output);
        auto key = std::make_tuple(cell->type, GetSize(a), GetSize(b), width,
                                   cell->getParam(ID::A_SIGNED).as_bool(),
                                   cell->getParam(ID::B_SIGNED).as_bool());
        auto [it, fresh] = signatures.emplace(key, GetSize(types));
        if (fresh)
            types.push_back({cell->type, cell->parameters, width});
        v.type = it->second;
        for (auto bit : a) v.tuple[0].push_back(atom(bit));
        for (auto bit : b) v.tuple[1].push_back(atom(bit));
    }

    void read_mux(BinaryNode &v)
    {
        // The original port order and signedness are part of the template.
        // Equal lanes reuse a wire. A (low, high) pair is priced and emitted
        // once per selector, including repeated bits shared between operands.
        dict<std::pair<int, int>, int> local;
        for (int p = 0; p < 2; ++p) {
            const auto &lo = nodes[v.left].tuple[p], &hi = nodes[v.right].tuple[p];
            auto &out = v.tuple[p];
            for (int j = 0; j < GetSize(lo); ++j) {
                if (lo[j] == hi[j]) {
                    out.push_back(lo[j]);
                    continue;
                }
                auto key = std::make_pair(lo[j], hi[j]);
                auto [it, fresh] = local.emplace(key, GetSize(bits));
                if (fresh) {
                    v.choices.push_back({lo[j], hi[j], GetSize(bits)});
                    bits.emplace_back(State::Sx);
                }
                out.push_back(it->second);
            }
        }
    }

    int discover(Cell *cell)
    {
        auto seen = known.find(cell);
        if (seen != known.end())
            return seen->second;
        known[cell] = -1;
        BinaryNode v;
        v.cell = cell;
        v.output = walker.sigmap(cell->getPort(ID::Y));
        if (cell->type == ID($mux)) {
            auto low = producers.find(walker.sigmap(cell->getPort(ID::A)));
            auto high = producers.find(walker.sigmap(cell->getPort(ID::B)));
            if (low == producers.end() || high == producers.end())
                return -1;
            v.left = discover(low->second);
            v.right = discover(high->second);
            if (v.left < 0 || v.right < 0 || nodes[v.left].type != nodes[v.right].type)
                return -1;
            const auto select = walker.sigmap(cell->getPort(ID::S));
            // A defined selector is required for arithmetic to commute with
            // RTLIL's bitwise merging of the two branches of a mux.
            if (!guards.definitely_defined(select))
                return -1;
            v.type = nodes[v.left].type;
            v.select = select.as_bit();
            read_mux(v);
        } else {
            read_leaf(v);
        }

        int id = GetSize(nodes);
        if (!v.leaf()) {
            nodes[v.left].users.push_back(id);
            if (v.right != v.left)
                nodes[v.right].users.push_back(id);
        }
        nodes.push_back(std::move(v));
        known[cell] = id;
        return id;
    }

    void mark_external()
    {
        auto observed = walker.signal_outputs;
        for (auto wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (auto bit : walker.sigmap(wire))
                    observed.insert(bit);

        const pool<ModWalker::PortBit> no_users;
        for (int i = 0; i < GetSize(nodes); ++i) {
            auto &v = nodes[i];
            for (auto bit : v.output) {
                if (observed.count(bit))
                    v.external = true;
                for (auto use : walker.signal_consumers.at(bit, no_users)) {
                    int user = known.at(use.cell, -1);
                    if (user >= 0 && !nodes[user].leaf() &&
                        ((use.port == ID::A && nodes[user].left == i) ||
                         (use.port == ID::B && nodes[user].right == i)))
                        continue;
                    v.external = true;
                }
                if (v.external)
                    break;
            }
        }
    }

    void emit_tuple(BinaryNode &v)
    {
        if (v.choices.empty())
            return;
        SigSpec low, high;
        for (const auto &choice : v.choices) {
            low.append(bits[choice.low]);
            high.append(bits[choice.high]);
        }
        auto prefix = "$matrix_binary$" + v.cell->name.str();
        auto out = module->addWire(module->uniquify(IdString(prefix + "$tuple")), GetSize(low));
        module->addMux(module->uniquify(IdString(prefix + "$mux")), low, high, v.select, out);
        for (int i = 0; i < GetSize(v.choices); ++i)
            bits[v.choices[i].output] = SigBit(out, i);
    }

    void emit_result(const BinaryNode &v)
    {
        const auto &op = types[v.type];
        auto cell = module->addCell(module->uniquify(IdString("$matrix_binary$" + v.cell->name.str() + "$op")), op.kind);
        cell->parameters = op.parameters;
        cell->set_src_attribute(v.cell->get_src_attribute());
        for (int p = 0; p < 2; ++p) {
            SigSpec word;
            for (int bit : v.tuple[p])
                word.append(bits[bit]);
            cell->setPort(p == 0 ? ID::A : ID::B, word);
        }
        cell->setPort(ID::Y, v.cell->getPort(ID::Y));
    }

    bool place(const std::vector<int> &group, std::vector<int> &local)
    {
        std::vector<matrix::PlacementNode> model(group.size());
        for (int i = 0; i < GetSize(group); ++i)
            local[group[i]] = i;
        const auto &type = types[nodes[group.front()].type];
        const int64_t price = 4 * int64_t(type.width);
        int leaves = 0, exits = 0;
        int64_t before_routes = 0, exit_routes = 0;
        for (int i = 0; i < GetSize(group); ++i) {
            const auto &v = nodes[group[i]];
            auto &m = model[i];
            m.leaf = v.leaf();
            m.external = v.external;
            for (int u : v.users)
                m.users.push_back(local[u]);
            const int word_route = v.left == v.right ? 0 : type.width;
            m.route = {GetSize(v.choices), word_route};
            m.advance = {price};
            leaves += m.leaf;
            exits += m.external;
            before_routes += word_route;
            exit_routes += GetSize(v.choices);
        }
        if (!exits)
            return false;
        const int64_t before = price * leaves + before_routes;
        const int64_t at_exits = price * exits + exit_routes;
        auto cut = matrix::minimum_placement(model);
        if (cut.cost >= before)
            return false;

        int operations = 0, tuple_muxes = 0;
        std::string computed, tuple;
        // Discovery numbers are topological, so all tuple lanes of a moved
        // node already exist. Preserve original result wires for every
        // external use and every outgoing edge crossing the cut.
        for (int i = 0; i < GetSize(group); ++i) {
            auto &v = nodes[group[i]];
            if (cut.stage[i] == 1)
                continue;
            if (!v.leaf()) {
                tuple_muxes++;
                tuple += std::string(" ") + log_signal(v.output);
                emit_tuple(v);
            }
            if (cut.needed[i] == 1) {
                operations++;
                computed += std::string(" ") + log_signal(v.output);
                if (v.leaf())
                    continue;
                emit_result(v);
            }
            module->remove(v.cell);
        }
        log("MATRIX_PLACEMENT_CUT module=%s op=%s leaves=%d gates=%d exits=%d price=%lld "
            "all_leaves=%lld all_exits=%lld cut=%lld before_ops=%d after_ops=%d "
            "before_route_bits=%lld after_route_bits=%lld tuple_muxes=%d strict_both=%d\n",
            log_id(module), log_id(type.kind), leaves, GetSize(group) - leaves, exits,
            (long long)price, (long long)before, (long long)at_exits, (long long)cut.cost,
            leaves, operations, (long long)before_routes, (long long)(cut.cost - price * operations),
            tuple_muxes, int(cut.cost < at_exits));
        log("MATRIX_PLACEMENT_SITES module=%s compute=%s tuple=%s\n", log_id(module),
            computed.c_str(), tuple.c_str());
        return true;
    }

public:
    explicit BinaryNetwork(Module *mod) : module(mod), walker(mod->design, mod), guards(walker)
    {
        std::vector<Cell *> candidates;
        for (auto cell : mod->cells()) {
            if (!cell->type.in(ID($add), ID($sub), ID($mul), ID($mux)) ||
                cell->get_bool_attribute(ID::keep))
                continue;
            auto out = walker.sigmap(cell->getPort(ID::Y));
            if (owns(cell, out)) {
                producers[out] = cell;
                candidates.push_back(cell);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [](Cell *a, Cell *b) {
            return a->name.str() < b->name.str();
        });
        for (auto cell : candidates)
            discover(cell);
        mark_external();
    }

    int run()
    {
        std::vector<bool> seen(nodes.size(), false);
        std::vector<int> local(nodes.size());
        int changed = 0;
        for (int root = 0; root < GetSize(nodes); ++root) {
            if (seen[root] || (nodes[root].leaf() && nodes[root].users.empty()))
                continue;
            std::vector<int> group{root};
            seen[root] = true;
            auto append = [&](int v) {
                if (!seen[v]) {
                    seen[v] = true;
                    group.push_back(v);
                }
            };
            for (int i = 0; i < GetSize(group); ++i) {
                const auto &v = nodes[group[i]];
                if (!v.leaf()) {
                    append(v.left);
                    append(v.right);
                }
                for (int u : v.users)
                    append(u);
            }
            std::sort(group.begin(), group.end());
            changed += place(group, local);
        }
        return changed;
    }
};

PRIVATE_NAMESPACE_END

YOSYS_NAMESPACE_BEGIN

int matrix_binary_placement(RTLIL::Module *module)
{
    return BinaryNetwork(module).run();
}

YOSYS_NAMESPACE_END
