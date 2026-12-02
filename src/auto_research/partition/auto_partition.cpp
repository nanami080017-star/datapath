#include "kernel/macc.h"
#include "kernel/sigtools.h"

#include <chrono>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

constexpr int minimum_width = 16;

struct Widths {
    int variable = 0;
    int wide = 0;

    void add(const SigSpec &bits, bool is_signed)
    {
        if (bits.is_fully_const())
            return;
        int width = GetSize(bits);
        if (bits[width - 1] == State::S0) {
            while (bits[width - 1] == State::S0)
                --width;
        } else if (is_signed) {
            while (width > 1 && bits[width - 1] == bits[width - 2])
                --width;
        }
        ++variable;
        wide += width >= minimum_width;
    }

    bool eligible() const
    {
        // More than half is equivalent to a wide lower median.
        return wide > variable / 2;
    }
};

pool<SigBit> observed_bits(Module *module, SigMap &sigmap)
{
    pool<SigBit> observed;
    for (auto wire : module->wires())
        if (wire->port_output || wire->get_bool_attribute(ID::keep))
            for (SigBit bit : sigmap(wire))
                observed.insert(bit);
    for (auto cell : module->cells())
        for (const auto &[port, bits] : cell->connections())
            if (cell->port_dir(port) != RTLIL::PD_OUTPUT)
                for (SigBit bit : sigmap(bits))
                    observed.insert(bit);
    return observed;
}

enum class Region { Local, Mul, MaccProduct, MaccSum, Alu, Simple };

Region classify(Cell *cell, SigMap &sigmap, const pool<SigBit> &observed)
{
    if (cell->type == ID($mul))
        return Region::Mul;

    Widths widths;
    if (cell->type.in(ID($macc), ID($macc_v2))) {
        Macc macc;
        macc.from_cell(cell);
        for (const auto &term : macc.terms) {
            if (!term.in_b.empty())
                return Region::MaccProduct;
            widths.add(sigmap(term.in_a), term.is_signed);
        }
        return widths.eligible() ? Region::MaccSum : Region::Local;
    }

    if (!cell->type.in(ID($add), ID($sub), ID($neg), ID($alu)))
        return Region::Local;

    bool alu = cell->type == ID($alu);
    if (alu) {
        auto live = [&](IdString port) {
            const SigSpec bits = sigmap(cell->getPort(port));
            pool<SigBit> used;
            for (SigBit bit : bits)
                if (bit.wire && observed.count(bit))
                    used.insert(bit);
            return GetSize(used);
        };
        // Alumacc also creates ALUs for comparisons. A comparison can read
        // X, CO, or the sign bit of Y. Keep these ALUs in the gate mapping.
        if (live(ID::Y) < 2 || live(ID::X) || live(ID::CO))
            return Region::Local;
    }

    widths.add(sigmap(cell->getPort(ID::A)), cell->getParam(ID::A_SIGNED).as_bool());
    if (cell->type != ID($neg))
        widths.add(sigmap(cell->getPort(ID::B)), cell->getParam(ID::B_SIGNED).as_bool());
    if (!widths.eligible())
        return Region::Local;
    return alu ? Region::Alu : Region::Simple;
}

struct MaskedCells {
    // An external identifier passes RTLIL's consistency checker during techmap
    // and has no matching cell in the standard library.
    IdString placeholder = ID(auto_partition_held);
    std::vector<std::pair<Cell *, IdString>> original;

    void add(Cell *cell)
    {
        original.emplace_back(cell, cell->type);
        cell->type = placeholder;
    }

    ~MaskedCells()
    {
        for (const auto &[cell, type] : original)
            cell->type = type;
    }
};

struct AutoPartitionPass : Pass {
    AutoPartitionPass() : Pass("auto_partition", "map control and narrow arithmetic, preserving wide arithmetic for DC") {}

    void help() override
    {
        log("    auto_partition [-native-carry | -native-carry-all | -before-booth]\n");
        log("\n");
        log("Replace the standard techmap call after specialized arithmetic lowering.\n");
        log("Preserve residual products and pure arithmetic with lower median input width >= 16.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        bool expand_macc = args.size() > 1 && args[1] == "-native-carry-all";
        bool carry_on_retained = expand_macc || (args.size() > 1 && args[1] == "-native-carry");
        bool before_booth = args.size() > 1 && args[1] == "-before-booth";
        extra_args(args, carry_on_retained || before_booth ? 2 : 1, design, false);
        const auto start = std::chrono::steady_clock::now();
        std::array<int, 6> counts{};
        double partition;
        {
            MaskedCells masked;
            for (auto module : design->modules()) {
                if (module->get_blackbox_attribute())
                    continue;
                SigMap sigmap(module);
                auto observed = observed_bits(module, sigmap);
                for (auto cell : module->cells()) {
                    Region region = classify(cell, sigmap, observed);
                    ++counts[static_cast<int>(region)];
                    if (region != Region::Local)
                        masked.add(cell);
                }
            }
            partition = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            // The masked arithmetic still drives its original wires and is
            // visible to fanout analysis. The carry pass sees only the other
            // operators, so the two architectures have disjoint write sets.
            RTLIL::Selection whole(true, false, design);
            if (before_booth)
                Pass::call_on_selection(design, whole, "booth_dadda -narrow");
            if (expand_macc)
                Pass::call_on_selection(design, whole, "maccmap");
            if (carry_on_retained)
                Pass::call_on_selection(design, whole, "auto_carry");
            Pass::call_on_selection(design, whole, "techmap");
        }
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        log("AUTO_PARTITION mul=%d macc_product=%d macc_sum=%d alu=%d simple=%d local=%d partition_s=%.9f runtime_s=%.9f peak_kib=%ld\n",
            counts[1], counts[2], counts[3], counts[4], counts[5], counts[0], partition, elapsed, usage.ru_maxrss);
    }
} AutoPartitionPass;

PRIVATE_NAMESPACE_END
