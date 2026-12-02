#include "../handoff/emit_alu.h"
#include "kernel/macc.h"

#include <boost/multiprecision/cpp_int.hpp>

#include <array>
#include <chrono>
#include <optional>
#include <queue>
#include <tuple>
#include <variant>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Int = boost::multiprecision::cpp_int;
using handoff::resize;

struct Interval {
    Int lo = 0, hi = 0;

    void include_bit(const Int &weight)
    {
        if (weight < 0)
            lo += weight;
        else
            hi += weight;
    }

    bool is_signed() const { return lo < 0; }

    int width(int cap) const
    {
        auto magnitude = [](const Int &value) {
            return value > 0 ? int(boost::multiprecision::msb(value)) + 1 : 0;
        };
        const int positive = magnitude(hi);
        const int exact = is_signed() ? std::max(positive, magnitude(-lo - 1)) + 1 : positive;
        return std::min(cap, std::max(1, exact));
    }
};

Interval bounds(const SigSpec &value, bool sign)
{
    Interval range;
    dict<SigBit, Int> weights;
    Int place = 1;
    for (int i = 0; i < GetSize(value); ++i) {
        const auto bit = value[i];
        const Int weight = sign && i + 1 == GetSize(value) ? -place : place;
        if (bit.wire) {
            // Aliased bits have one value, including a replicated sign bit.
            weights[bit] += weight;
        } else if (bit == State::S1) {
            range.lo += weight;
            range.hi += weight;
        } else if (bit != State::S0) {
            range.include_bit(weight);
        }
        place <<= 1;
    }
    for (const auto &[bit, weight] : weights)
        range.include_bit(weight);
    return range;
}

Interval product_bounds(const Interval &a, const Interval &b)
{
    const std::array<Int, 4> corners{a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
    const auto [lo, hi] = std::minmax_element(corners.begin(), corners.end());
    return {*lo, *hi};
}

struct Product {
    SigSpec a, b;
    bool sign;
};

struct Binary {
    int a, b;
    bool subtract;
};

struct Node {
    Interval range;
    int width, depth;
    bool negate;
    std::variant<SigSpec, Product, Binary> recipe;
};

Node constant_node(const Int &value, int cap)
{
    const Interval range{value, value};
    const int width = range.width(cap);
    const Int residue = value < 0 ? value + (Int(1) << width) : value;
    std::vector<State> bits;
    bits.reserve(width);
    for (int i = 0; i < width; ++i)
        bits.push_back(boost::multiprecision::bit_test(residue, i) ? State::S1 : State::S0);
    return {range, width, 0, false, SigSpec(Const(bits))};
}

struct Cost {
    long long add_bits = 0, sub_bits = 0, mul_bits = 0;
    int operators = 0, depth = 0;

    auto key() const { return std::tuple{add_bits, sub_bits, depth}; }
};

struct Plan {
    std::vector<Node> nodes;
    int cap;
    Cost cost;

    int join(int ai, int bi)
    {
        const bool subtract = nodes[ai].negate != nodes[bi].negate;
        if (subtract && nodes[ai].negate)
            std::swap(ai, bi);
        const auto &a = nodes[ai], &b = nodes[bi];
        const auto range = subtract ? Interval{a.range.lo - b.range.hi, a.range.hi - b.range.lo}
                                    : Interval{a.range.lo + b.range.lo, a.range.hi + b.range.hi};
        const int width = range.width(cap);
        const int depth = std::max(a.depth, b.depth) + 1;
        // A pair of negative terms can be added without negating either.
        nodes.push_back({range, width, depth, a.negate, Binary{ai, bi, subtract}});
        cost.add_bits += width;
        if (subtract)
            cost.sub_bits += width;
        ++cost.operators;
        return GetSize(nodes) - 1;
    }

    int build(bool separate_signs)
    {
        auto order = [&](int a, int b) {
            const auto &x = nodes[a], &y = nodes[b];
            return std::tie(x.width, x.depth, a) > std::tie(y.width, y.depth, b);
        };
        using Queue = std::priority_queue<int, std::vector<int>, decltype(order)>;
        Queue positive(order), negative(order);
        for (int i = 0; i < GetSize(nodes); ++i)
            (separate_signs && nodes[i].negate ? negative : positive).push(i);
        auto reduce = [&](Queue &queue) -> std::optional<int> {
            if (queue.empty())
                return std::nullopt;
            while (queue.size() > 1) {
                const int a = queue.top();
                queue.pop();
                const int b = queue.top();
                queue.pop();
                queue.push(join(a, b));
            }
            return queue.top();
        };
        auto pos = reduce(positive), neg = reduce(negative);
        if (pos && neg)
            return join(*pos, *neg);
        auto root = pos ? pos : neg;
        if (root && !nodes[*root].negate)
            return *root;
        nodes.push_back(constant_node(0, cap));
        const int zero = GetSize(nodes) - 1;
        return root ? join(zero, *root) : zero;
    }

    void emit(Module *module, const SigSpec &output, int root) const
    {
        std::vector<SigSpec> signals;
        signals.reserve(nodes.size());
        for (const auto &node : nodes) {
            if (const auto *bits = std::get_if<SigSpec>(&node.recipe)) {
                signals.push_back(*bits);
                continue;
            }
            SigSpec result = module->addWire(NEW_ID, node.width);
            if (const auto *product = std::get_if<Product>(&node.recipe)) {
                module->addMul(NEW_ID, product->a, product->b, result, product->sign);
            } else {
                const auto op = std::get<Binary>(node.recipe);
                // Extend each operand independently. At this width the
                // unsigned operator computes the same residue as signed math.
                const auto a = resize(signals[op.a], node.width, nodes[op.a].range.is_signed());
                const auto b = resize(signals[op.b], node.width, nodes[op.b].range.is_signed());
                if (op.subtract)
                    module->addSub(NEW_ID, a, b, result);
                else
                    module->addAdd(NEW_ID, a, b, result);
            }
            signals.push_back(result);
        }
        module->connect(output, resize(signals[root], cap, nodes[root].range.is_signed()));
    }
};

struct Counts {
    int alus = 0, maccs = 0, products = 0, addends = 0, simple = 0, partitioned = 0;
    Cost left, tree;
};

void emit_macc(Module *module, Cell *cell, SigMap &canonical, Counts &counts)
{
    Macc form;
    form.from_cell(cell);
    const auto output = cell->getPort(ID::Y);
    const int cap = GetSize(output);
    std::vector<Node> leaves;
    long long product_bits = 0;
    bool left_zero = true, positive = false, negative = false;
    int left_depth = 0;
    Int offset = 0;

    for (const auto &term : form.terms) {
        const bool multiply = !term.in_b.empty();
        auto range = bounds(canonical(term.in_a), term.is_signed);
        if (multiply) {
            range = product_bounds(range, bounds(canonical(term.in_b), term.is_signed));
            counts.left.mul_bits += cap;
            ++counts.products;
        } else {
            ++counts.addends;
        }
        // Count the arithmetic actually emitted by the full-width left fold.
        if (!left_zero || term.do_subtract) {
            counts.left.add_bits += cap;
            if (term.do_subtract)
                counts.left.sub_bits += cap;
            ++counts.left.operators;
            ++left_depth;
            left_zero = false;
        } else {
            left_zero = !multiply && resize(term.in_a, cap, term.is_signed).is_fully_zero();
        }
        if (range.lo == range.hi) {
            offset += term.do_subtract ? -range.lo : range.lo;
            continue;
        }
        const int width = range.width(cap);
        if (multiply) {
            product_bits += width;
            leaves.push_back({std::move(range), width, 0, term.do_subtract,
                              Product{term.in_a, term.in_b, term.is_signed}});
        } else {
            leaves.push_back({std::move(range), width, 0, term.do_subtract,
                              resize(term.in_a, width, term.is_signed)});
        }
        (term.do_subtract ? negative : positive) = true;
    }
    counts.left.depth = std::max(counts.left.depth, left_depth);
    counts.tree.mul_bits += product_bits;

    // A constant in the original MACC may already be wrapped at the output
    // width. Use its centered residue so, for example, -1 stays one bit.
    const Int modulus = Int(1) << cap;
    offset %= modulus;
    if (offset < 0)
        offset += modulus;
    if (offset >= (modulus >> 1))
        offset -= modulus;
    if (offset != 0) {
        leaves.push_back(constant_node(offset, cap));
        positive = true;
    }

    Plan best{leaves, cap, {}};
    int root = best.build(false);
    best.cost.depth = best.nodes[root].depth;
    if (positive && negative) {
        Plan partition{std::move(leaves), cap, {}};
        const int other = partition.build(true);
        partition.cost.depth = partition.nodes[other].depth;
        if (partition.cost.key() < best.cost.key()) {
            best = std::move(partition);
            root = other;
            ++counts.partitioned;
        }
    }
    counts.tree.add_bits += best.cost.add_bits;
    counts.tree.sub_bits += best.cost.sub_bits;
    counts.tree.operators += best.cost.operators;
    counts.tree.depth = std::max(counts.tree.depth, best.cost.depth);
    best.emit(module, output, root);
}

struct SizedHandoff : Pass {
    SizedHandoff() : Pass("auto_sized", "export residual arithmetic with width-aware MACC trees") {}

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        const auto start = std::chrono::steady_clock::now();
        Counts counts;
        for (auto *module : design->selected_modules()) {
            SigMap canonical(module);
            for (auto *cell : module->selected_cells()) {
                if (cell->type == ID($alu)) {
                    handoff::emit_alu(module, cell);
                    ++counts.alus;
                } else if (cell->type.in(ID($macc), ID($macc_v2))) {
                    emit_macc(module, cell, canonical, counts);
                    ++counts.maccs;
                } else {
                    counts.simple += cell->type.in(ID($add), ID($sub), ID($mul), ID($neg));
                    continue;
                }
                module->remove(cell);
            }
        }
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        log("AUTO_SIZED alu=%d macc=%d products=%d addends=%d simple=%d sign_partitioned=%d "
            "left_ops=%d tree_ops=%d left_add_bits=%lld tree_add_bits=%lld saved_add_bits=%lld "
            "left_sub_bits=%lld tree_sub_bits=%lld left_mul_bits=%lld tree_mul_bits=%lld "
            "left_depth=%d tree_depth=%d runtime_s=%.9f\n",
            counts.alus, counts.maccs, counts.products, counts.addends, counts.simple, counts.partitioned,
            counts.left.operators, counts.tree.operators, counts.left.add_bits, counts.tree.add_bits,
            counts.left.add_bits - counts.tree.add_bits, counts.left.sub_bits, counts.tree.sub_bits,
            counts.left.mul_bits, counts.tree.mul_bits, counts.left.depth, counts.tree.depth, elapsed);
    }
} sized_handoff;

PRIVATE_NAMESPACE_END
