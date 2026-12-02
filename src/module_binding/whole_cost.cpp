#include "kernel/sigtools.h"
#include "../current/liberty_cover.h"
#include <chrono>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN
namespace cover = xls_share::liberty_cover;

// Costs a fully lowered candidate using the same protected cell boundary handed
// to DC. A shared Boolean subgraph is covered once across all observable roots.
struct WholeCost {
    Module *module;
    SigMap signals;
    const cover::Library &library;
    cover::Graph graph;
    dict<SigBit,Cell *> drivers;
    dict<SigBit,int> values;
    pool<SigBit> active;
    std::vector<SigBit> roots;
    cover::Area fixed = 0;
    int fixed_count = 0;

    WholeCost(Module *module, const cover::Library &library)
        : module(module), signals(module), library(library)
    {
        for (auto *wire : module->wires())
            if (wire->port_output || wire->get_bool_attribute(ID::keep))
                for (auto bit : signals(wire))
                    roots.push_back(bit);
        for (auto *cell : module->cells()) {
            if (cell->type.in(ID(FAX1), ID(HAX1))) {
                fixed += cover::cell_area(library, cell->type.unescape());
                ++fixed_count;
                for (const auto &[port,sig] : cell->connections())
                    if (cell->port_dir(port) == RTLIL::PD_INPUT)
                        for (auto bit : signals(sig))
                            roots.push_back(bit);
                continue;
            }
            if (!cell->type.in(ID($_BUF_), ID($_NOT_), ID($_AND_), ID($_NAND_),
                               ID($_OR_), ID($_NOR_), ID($_XOR_), ID($_XNOR_),
                               ID($_MUX_), ID($_NMUX_), ID($_ANDNOT_), ID($_ORNOT_)))
                log_cmd_error("module_whole_cost cannot price cell %s (%s).\n", log_id(cell), log_id(cell->type));
            auto bit = signals(cell->getPort(ID::Y)).as_bit();
            if (!drivers.emplace(bit,cell).second)
                log_cmd_error("Multiple drivers in module_whole_cost on %s.\n", log_signal(bit));
        }
    }

    int signal(SigBit bit)
    {
        if (!bit.wire) {
            if (bit == State::S0 || bit == State::S1)
                return bit == State::S1;
            // Leave X/Z occurrences independent for the area estimate.
            return graph.input();
        }
        auto known = values.find(bit);
        if (known != values.end())
            return known->second;
        auto producer = drivers.find(bit);
        if (producer == drivers.end())
            return values[bit] = graph.input();
        if (!active.insert(bit).second)
            log_cmd_error("A combinational cycle reaches %s.\n", log_signal(bit));
        Cell *cell = producer->second;
        auto operand = [&](IdString port) { return signal(signals(cell->getPort(port)).as_bit()); };
        auto type = cell->type;
        int a = operand(ID::A), result = a;
        if (type == ID($_NOT_)) {
            result = graph.gate(cover::Gate::Not,a);
        } else if (type != ID($_BUF_)) {
            int b = operand(ID::B);
            if (type.in(ID($_ANDNOT_),ID($_ORNOT_)))
                b = graph.gate(cover::Gate::Not,b);
            if (type.in(ID($_AND_),ID($_NAND_),ID($_ANDNOT_)))
                result = graph.gate(cover::Gate::And,a,b);
            else if (type.in(ID($_OR_),ID($_NOR_),ID($_ORNOT_)))
                result = graph.gate(cover::Gate::Or,a,b);
            else if (type.in(ID($_XOR_),ID($_XNOR_)))
                result = graph.gate(cover::Gate::Xor,a,b);
            else
                result = graph.gate(cover::Gate::Mux,a,b,operand(ID::S));
            if (type.in(ID($_NAND_),ID($_NOR_),ID($_XNOR_),ID($_NMUX_)))
                result = graph.gate(cover::Gate::Not,result);
        }
        active.erase(bit);
        return values[bit] = result;
    }

    cover::Area logic_area()
    {
        std::sort(roots.begin(),roots.end());
        roots.erase(std::unique(roots.begin(),roots.end()),roots.end());
        std::vector<int> observable;
        for (SigBit bit : roots)
            observable.push_back(signal(bit));
        return graph.measure(observable,library);
    }
};

struct ModuleCostPass : Pass {
    ModuleCostPass() : Pass("module_whole_cost","price a protected circuit from its observable Boolean network") {}
    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args,1,design);
        auto start = std::chrono::steady_clock::now();
        auto &library = cover::library(design->scratchpad_get_string("datapath.liberty"));
        WholeCost cost(design->top_module(),library);
        auto logic = cost.logic_area();
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        log("MODULE_WHOLE_COST fixed_u=%lld logic_u=%lld total_u=%lld fixed_cells=%d runtime_s=%.6f\n",
            (long long)cost.fixed,(long long)logic,(long long)(cost.fixed+logic),cost.fixed_count,elapsed);
    }
} ModuleCostPass;
PRIVATE_NAMESPACE_END
