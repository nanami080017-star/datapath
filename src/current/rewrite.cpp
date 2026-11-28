#include "resource_sharing.h"

USING_YOSYS_NAMESPACE
namespace xls_share {

SigSpec Rewrite::copy_to(Module *module)
{
    dict<Wire *, Wire *> wires;
    for (auto wire : patch.wires())
        wires[wire] = module->addWire(module->uniquify(wire->name), wire);
    auto translate = [&](SigSpec signal) {
        signal.rewrite_wires([&](Wire *&wire) {
            auto it = wires.find(wire);
            if (it != wires.end()) wire = it->second;
        });
        return signal;
    };
    for (auto cell : patch.cells()) {
        auto added = module->addCell(module->uniquify(cell->name), cell);
        for (const auto &port : cell->connections())
            added->setPort(port.first, translate(port.second));
    }
    return translate(replacement);
}

void Rewrite::append(Rewrite &other)
{
    has_expression |= other.has_expression;
    original.append(other.original);
    replacement.append(other.copy_to(&patch));
    removed.insert(removed.end(), other.removed.begin(), other.removed.end());
}

void Rewrite::apply(Design *design, Module *module, const char *label)
{
    auto output = copy_to(module);
    log("%s apply %s:", label, kind);
    for (auto cell : removed) {
        log(" %s", log_id(cell));
        module->remove(cell);
    }
    log("\n");
    module->connect(original, output);
    design->scratchpad_set_bool("opt.did_something", true);
}

} // namespace xls_share
