#include "kernel/sigtools.h"

#include <chrono>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

struct Counts {
    int alu = 0, add = 0, sub = 0, array = 0;
    int joint = 0, carry_only = 0, shared_propagate = 0;
};

struct Candidate {
    Cell *cell;
    std::vector<int> y, x, co;
};

std::vector<bool> observed_outputs(Module *module, const SigMap &canonical, const idict<SigBit> &outputs)
{
    std::vector<bool> observed(outputs.size());
    auto mark = [&](SigBit bit) {
        bit = canonical(bit);
        if (bit.wire) {
            const int index = outputs.lookup(bit);
            if (index >= 0)
                observed[index] = true;
        }
    };
    for (auto *wire : module->wires())
        if (wire->port_output || wire->get_bool_attribute(ID::keep))
            for (int i = 0; i < wire->width; ++i)
                mark(SigBit(wire, i));
    for (auto *cell : module->cells())
        for (const auto &[port, bits] : cell->connections())
            if (cell->port_dir(port) != RTLIL::PD_OUTPUT)
                for (auto bit : bits)
                    mark(bit);
    return observed;
}

void lower(Module *module, const Candidate &candidate, const SigMap &canonical,
           const std::vector<bool> &observed, Counts &counts)
{
    auto *cell = candidate.cell;
    const bool alu = cell->type == ID($alu);
    const bool sub = cell->type == ID($sub);
    const auto sum = cell->getPort(ID::Y);
    const auto x = alu ? cell->getPort(ID::X) : SigSpec();
    const auto co = alu ? cell->getPort(ID::CO) : SigSpec();
    const int width = GetSize(sum);
    auto used = [&](const std::vector<int> &bits, int i) {
        return i < GetSize(bits) && observed[bits[i]];
    };

    // Y[i] needs c[i], CO[i] needs c[i+1], and X[i] is independent of carry.
    int span = width;
    while (span > 0 && !used(candidate.co, span - 1) && !used(candidate.y, span))
        --span;
    // The first Brent-Kung carry using a separately computed group is c[4].
    if (span < 4)
        return;

    auto a = canonical(cell->getPort(ID::A));
    auto b = canonical(cell->getPort(ID::B));
    const bool as = cell->getParam(ID::A_SIGNED).as_bool();
    const bool bs = cell->getParam(ID::B_SIGNED).as_bool();
    a.extend_u0(width, as && (alu || bs));
    b.extend_u0(width, bs && (alu || as));
    const SigBit bi = alu ? canonical(cell->getPort(ID::BI)[0]) : SigBit(sub ? State::S1 : State::S0);
    SigBit carry = alu ? canonical(cell->getPort(ID::CI)[0]) : bi;
    bool inverted = false;
    const auto src = cell->get_src_attribute();

    auto bit_xor = [&](SigBit lhs, SigBit rhs) { return module->XorGate(NEW_ID, lhs, rhs); };
    auto bit_and = [&](SigBit lhs, SigBit rhs) { return module->AndGate(NEW_ID, lhs, rhs); };
    auto bit_or  = [&](SigBit lhs, SigBit rhs) { return module->OrGate(NEW_ID, lhs, rhs); };
    auto bit_not = [&](SigBit bit) { return module->NotGate(NEW_ID, bit); };

    for (int i = 0; i < width; ++i) {
        const bool use_y = used(candidate.y, i), use_x = used(candidate.x, i);
        const bool use_carry = i < span;
        if (!use_y && !use_x && !use_carry)
            continue;

        const auto aa = a[i], bb = bi == State::S0 ? b[i] : bit_xor(b[i], bi);
        if (use_y && use_carry && !use_x) {
            // The two live outputs form a candidate for the existing FA/HA cover.
            auto next = SigBit(module->addWire(NEW_ID));
            auto cin = inverted ? bit_not(carry) : carry;
            module->addFa(NEW_ID, aa, bb, cin, next, sum[i])->set_src_attribute(src);
            carry = next;
            inverted = false;
            ++counts.joint;
        } else {
            // Keep XOR propagation to match the upstream gate semantics on Xs.
            auto p = bit_xor(aa, bb);
            if (use_x)
                module->connect(x[i], p);
            if (use_y) {
                auto y = bit_xor(p, carry);
                module->connect(sum[i], inverted ? bit_not(y) : y);
            }
            if (use_carry) {
                // c' = g | (p & c). Store alternating polarity so each
                // carry-only stage can be covered by one AOI21 or OAI21.
                auto g = bit_and(aa, bb);
                if (inverted)
                    carry = bit_not(bit_and(bit_not(g), bit_or(bit_not(p), carry)));
                else
                    carry = bit_not(bit_or(g, bit_and(p, carry)));
                inverted = !inverted;
                if (use_x)
                    ++counts.shared_propagate;
                if (!use_y)
                    ++counts.carry_only;
            }
        }
        if (used(candidate.co, i))
            module->connect(co[i], inverted ? bit_not(carry) : carry);
    }

    if (alu)
        ++counts.alu;
    else if (sub)
        ++counts.sub;
    else
        ++counts.add;
    if (cell->get_bool_attribute(ID(product_rows16)))
        ++counts.array;
    module->remove(cell);
}

struct AutoCarryPass : Pass {
    AutoCarryPass() : Pass("auto_carry", "lower arithmetic with an area-oriented carry architecture") {}

    void help() override
    {
        log("\n    auto_carry [selection]\n");
        log("\nLower live ALU and add/subtract outputs after arithmetic sharing and compression.\n\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        const auto start = std::chrono::steady_clock::now();
        Counts counts;
        for (auto *module : design->selected_modules()) {
            std::vector<Candidate> candidates;
            for (auto *cell : module->selected_cells())
                if (cell->type.in(ID($alu), ID($add), ID($sub)) && !cell->has_keep_attr())
                    candidates.push_back({cell, {}, {}, {}});
            if (candidates.empty())
                continue;

            const SigMap canonical(module);
            idict<SigBit> outputs;
            auto index = [&](const SigSpec &bits, std::vector<int> &indices) {
                indices.reserve(GetSize(bits));
                for (auto bit : bits)
                    indices.push_back(outputs(canonical(bit)));
            };
            // Share one observation flag between aliased candidate outputs.
            for (auto &candidate : candidates) {
                index(candidate.cell->getPort(ID::Y), candidate.y);
                if (candidate.cell->type == ID($alu)) {
                    index(candidate.cell->getPort(ID::X), candidate.x);
                    index(candidate.cell->getPort(ID::CO), candidate.co);
                }
            }
            const auto observed = observed_outputs(module, canonical, outputs);
            for (const auto &candidate : candidates)
                lower(module, candidate, canonical, observed, counts);
        }
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        log("AUTO_CARRY ops=%d alu=%d add=%d sub=%d array=%d joint_bits=%d carry_only_bits=%d shared_propagate_bits=%d runtime_s=%.9f\n",
            counts.alu + counts.add + counts.sub, counts.alu, counts.add, counts.sub, counts.array,
            counts.joint, counts.carry_only, counts.shared_propagate, elapsed);
    }
} AutoCarryPass;

PRIVATE_NAMESPACE_END
