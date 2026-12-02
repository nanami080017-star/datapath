#include "mixed_rows.h"
#include "../../current/visibility.h"
#include "../../product_arithmetic/product_shape.h"
#include "../../sixth_plugins/compressor_endpoints.h"

#include <chrono>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using namespace mixed_rows;

struct Network {
    Module *module;
    dict<SigBit, SigBit> inverted;
    dict<std::pair<SigBit, SigBit>, SigBit> products;
    dict<std::pair<SigBit, SigBit>, SigBit> either;
    dict<std::pair<SigBit, SigBit>, SigBit> parity;
    std::vector<dadda::Endpoints> endpoints;

    explicit Network(Module *m) : module(m) {}

    SigBit neg(SigBit a)
    {
        if (!a.wire)
            return a == State::S0 ? State::S1 : State::S0;
        auto found = inverted.find(a);
        if (found != inverted.end())
            return found->second;
        SigBit b = module->NotGate(NEW_ID, a);
        inverted[a] = b;
        inverted[b] = a;
        return b;
    }

    SigBit gate(IdString type, SigBit a, SigBit b)
    {
        if (b < a)
            std::swap(a, b);
        if (type == ID($_AND_)) {
            if (a == b || b == State::S1)
                return a;
            if (a == State::S1)
                return b;
            if (a == State::S0 || b == State::S0)
                return State::S0;
        } else if (type == ID($_OR_)) {
            if (a == b || b == State::S0)
                return a;
            if (a == State::S0)
                return b;
            if (a == State::S1 || b == State::S1)
                return State::S1;
        } else {
            if (a == b)
                return State::S0;
            if (a == State::S0)
                return b;
            if (b == State::S0)
                return a;
            if (a == State::S1)
                return neg(b);
            if (b == State::S1)
                return neg(a);
        }
        auto &cache = type == ID($_AND_) ? products : type == ID($_OR_) ? either : parity;
        auto found = cache.find({a, b});
        if (found != cache.end())
            return found->second;
        SigBit y(module->addWire(NEW_ID));
        auto cell = module->addCell(NEW_ID, type);
        cell->setPort(ID::A, a);
        cell->setPort(ID::B, b);
        cell->setPort(ID::Y, y);
        cache[{a, b}] = y;
        return y;
    }

    SigBit and_(SigBit a, SigBit b) { return gate(ID($_AND_), a, b); }
    SigBit or_(SigBit a, SigBit b) { return gate(ID($_OR_), a, b); }
    SigBit xor_(SigBit a, SigBit b) { return gate(ID($_XOR_), a, b); }
};

struct Heap {
    Network &net;
    std::vector<std::vector<SigBit>> columns;
    std::vector<int> offset;

    Heap(Network &net, int width) : net(net), columns(width), offset(width) {}

    void dot(int col, SigBit value, bool negative = false)
    {
        if (negative) {
            value = net.neg(value);
            --offset[col];
        }
        if (value == State::S1)
            ++offset[col];
        else if (value != State::S0)
            columns[col].push_back(value);
    }

    void append(const Shape &s, const Digit &d, const SigSpec &a, const SigSpec &b)
    {
        append_digit(s, d, a, b, net, [this](int column, SigBit value, bool negative = false) {
            dot(column, value, negative);
        });
    }

    void close(const SigSpec &y, const std::string &src)
    {
        const int width = GetSize(columns);
        append_constants(columns, std::move(offset), [](auto &col) { col.push_back(State::S1); });
        int height = 0;
        for (auto &col : columns)
            height = std::max(height, GetSize(col));

        for (int limit : level_limits(height)) {
            std::vector<std::vector<SigBit>> next(width);
            for (int col = 0; col < width; ++col) {
                auto &input = columns[col];
                auto &output = next[col];
                const auto plan = dadda::plan_column(GetSize(input), GetSize(output), limit);
                for (int i = 0; i < plan.full + plan.half; ++i) {
                    const bool full = i < plan.full;
                    const int start = GetSize(input) - (full ? 3 : 2);
                    const auto a = input[start], b = input[start + 1];
                    const auto c = full ? input[start + 2] : SigBit(State::S0);
                    SigBit carry(net.module->addWire(NEW_ID)), sum(net.module->addWire(NEW_ID));
                    net.module->addFa(NEW_ID, a, b, c, carry, sum);
                    input.resize(start);
                    output.push_back(sum);
                    if (col + 1 < width) {
                        next[col + 1].push_back(carry);
                        net.endpoints.push_back({a, b, c, sum, carry});
                    }
                }
                output.insert(output.end(), input.begin(), input.end());
            }
            columns = std::move(next);
        }
        SigSpec a, b;
        for (auto &col : columns) {
            col.resize(2, State::S0);
            a.append(col[0]);
            b.append(col[1]);
        }
        if (b.is_fully_zero())
            net.module->connect(y, a);
        else
            net.module->addAdd(NEW_ID, a, b, y)->set_src_attribute(src);
    }
};

bool binary_total(IdString type)
{
    return type.in(ID($buf), ID($_BUF_), ID($not), ID($pos), ID($neg), ID($and), ID($or), ID($xor), ID($xnor),
                   ID($logic_not), ID($logic_and), ID($logic_or), ID($reduce_and), ID($reduce_or),
                   ID($reduce_xor), ID($reduce_xnor), ID($reduce_bool), ID($lt), ID($le), ID($eq), ID($ne),
                   ID($eqx), ID($nex), ID($ge), ID($gt), ID($shl), ID($shr), ID($sshl), ID($sshr),
                   ID($add), ID($sub), ID($mul), ID($macc), ID($macc_v2), ID($alu), ID($fa), ID($lcu),
                   ID($mux), ID($bwmux), ID($bmux), ID($slice), ID($concat),
                   ID($_AND_), ID($_OR_), ID($_XOR_), ID($_NOT_), ID($_XNOR_), ID($_MUX_));
}

struct BinaryProof {
    ModWalker &graph;
    xls_share::Visibility visibility;
    dict<Cell *, bool> cache;

    explicit BinaryProof(ModWalker &graph) : graph(graph), visibility(graph) {}

    bool bit(SigBit bit)
    {
        if (!bit.wire)
            return bit == State::S0 || bit == State::S1;
        const auto it = graph.signal_drivers.find(bit);
        if (graph.signal_inputs.count(bit))
            return it == graph.signal_drivers.end();
        if (it == graph.signal_drivers.end() || it->second.size() != 1)
            return false;
        Cell *cell = it->second.begin()->cell;
        if (!binary_total(cell->type) && cell->type != ID($pmux))
            return false;
        if (const auto found = cache.find(cell); found != cache.end())
            return found->second;
        cache[cell] = false;

        if (cell->type == ID($mux)) {
            const auto select = graph.sigmap(cell->getPort(ID::S))[0];
            if (select == State::S0 || select == State::S1)
                return cache[cell] = word(graph.sigmap(cell->getPort(select == State::S1 ? ID::B : ID::A)));
        }
        if (cell->type == ID($pmux) && !visibility.parallel_select(graph.sigmap(cell->getPort(ID::S))))
            return false;
        for (const auto &port : cell->connections())
            if (cell->input(port.first) && !word(graph.sigmap(port.second)))
                return false;
        return cache[cell] = true;
    }

    bool word(const SigSpec &sig)
    {
        for (auto input : sig)
            if (!bit(input))
                return false;
        return true;
    }
};

int demanded_width(const ModWalker &graph, Cell *cell, const SigSpec &output)
{
    int need = 0;
    for (int i = 0; i < GetSize(output); ++i) {
        const auto bit = output[i];
        const auto it = graph.signal_drivers.find(bit);
        if (!bit.wire || graph.signal_inputs.count(bit) || it == graph.signal_drivers.end() ||
            it->second.size() != 1 || !it->second.count(ModWalker::PortBit(cell, ID::Y, i)))
            return 0;
        if (graph.signal_outputs.count(bit) || graph.signal_consumers.count(bit))
            need = i + 1;
    }
    return need;
}

SigSpec operand(const SigSpec &original, int width, bool sign)
{
    int n = std::min(GetSize(original), width);
    while (n > 1 && original[n - 1] == (sign ? original[n - 2] : SigBit(State::S0)))
        --n;
    return original.extract(0, n);
}

struct Rewrite {
    Cell *cell;
    SigSpec a, b;
    Shape shape;
    Plan plan;
};

struct AutoMultiply : Pass {
    AutoMultiply() : Pass("auto_multiply", "lower residual products using mixed-radix modular partial products") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        const auto start = std::chrono::steady_clock::now();
        extra_args(args, 1, design);
        log_header(design, "Executing AUTO_MULTIPLY pass.\n");
        int candidates = 0, replaced = 0, encoded = 0;
        for (auto module : design->selected_modules()) {
            std::vector<Cell *> products;
            for (auto cell : module->selected_cells())
                if (product_arithmetic::standalone_product(cell) && !cell->has_keep_attr())
                    products.push_back(cell);
            if (products.empty())
                continue;
            std::sort(products.begin(), products.end(), [](Cell *a, Cell *b) { return a->name.str() < b->name.str(); });
            ModWalker graph(design, module);
            BinaryProof proof(graph);
            std::vector<Rewrite> rewrites;
            for (auto *cell : products) {
                const auto shape = product_arithmetic::standalone_product(cell).value();
                if (cell->type == ID($macc_v2) && shape.a_signed != shape.b_signed)
                    continue;
                const auto y = graph.sigmap(cell->getPort(ID::Y));
                const int need = demanded_width(graph, cell, y);
                if (need == 0)
                    continue;
                const auto aa = graph.sigmap(cell->getPort(ID::A)), bb = graph.sigmap(cell->getPort(ID::B));
                if (aa.empty() || bb.empty() || aa.is_fully_const() || bb.is_fully_const())
                    continue;
                const bool sign = shape.is_signed();
                auto a = operand(aa, need, sign), b = operand(bb, need, sign);
                // At the result width, changing either operand's sign
                // changes its integer value by a multiple of 2^need.
                const int aw = GetSize(a), bw = GetSize(b);
                Shape s{aw, bw, need, sign, sign || bw == need};
                const Shape swapped{bw, aw, need, sign, sign || aw == need};
                ++candidates;
                auto best = choose_digits(s);
                auto other = choose_digits(swapped);
                if (other.area < best.area) {
                    std::swap(a, b);
                    s = swapped;
                    best = std::move(other);
                }
                if (best.area >= best.array ||
                    std::none_of(best.digits.begin(), best.digits.end(), [](const Digit &d) { return d.encoded(); }))
                    continue;
                if (!proof.word(aa) || !proof.word(bb))
                    continue;
                rewrites.push_back({cell, std::move(a), std::move(b), s, std::move(best)});
            }

            Network network(module);
            for (const auto &r : rewrites) {
                Heap heap(network, r.shape.y);
                int booth = 0;
                for (const auto &digit : r.plan.digits) {
                    heap.append(r.shape, digit, r.a, r.b);
                    booth += digit.encoded();
                }
                const auto &old_y = r.cell->getPort(ID::Y);
                heap.close(old_y.extract(0, r.shape.y), r.cell->get_src_attribute());
                log("AUTO_MULTIPLY_REPLACE %s %s %dx%d->%d/%d %s booth_digits=%d bit_rows=%d estimate=%lld array=%lld\n",
                    log_id(module), log_id(r.cell), r.shape.a, r.shape.b, r.shape.y, GetSize(old_y), r.shape.as ? "signed" : "unsigned",
                    booth, GetSize(r.plan.digits) - booth, static_cast<long long>(r.plan.area), static_cast<long long>(r.plan.array));
                module->remove(r.cell);
                ++replaced;
                encoded += booth;
            }
            dadda::remember(design, module, network.endpoints);
        }
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        log("AUTO_MULTIPLY candidates=%d replaced=%d booth_digits=%d runtime_s=%.9f peak_kib=%ld\n",
            candidates, replaced, encoded, elapsed, usage.ru_maxrss);
    }
} AutoMultiply;

PRIVATE_NAMESPACE_END

