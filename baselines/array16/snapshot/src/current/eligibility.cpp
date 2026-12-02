#include "resource_sharing.h"

USING_YOSYS_NAMESPACE
namespace xls_share {

bool arithmetic_cell(const Cell *cell)
{
    return cell->type.in(ID($add), ID($sub), ID($mul), ID($macc), ID($macc_v2), ID($alu));
}

bool eligible(Cell *cell, Visibility &proof)
{
    auto &walker = proof.walker;
    if (cell->get_bool_attribute(ID::keep) || !arithmetic_cell(cell))
        return false;
    int width = GetSize(cell->getPort(ID::Y));
    for (const auto &[port, value] : cell->connections()) {
        if (!walker.ct.cell_input(cell->type, port))
            continue;
        auto bits = walker.sigmap(value);
        for (auto bit : bits)
            if (!bit.wire && bit != State::S0 && bit != State::S1)
                return false;
        // Raw arithmetic can propagate X from operand bits above the result width.
        if (!cell->type.in(ID($macc), ID($macc_v2)) && port.in(ID::A, ID::B))
            for (int i = width; i < GetSize(bits); ++i)
                if (!proof.defined_bit(bits[i]))
                    return false;
    }
    if (cell->type == ID($alu)) {
        auto ci = walker.sigmap(cell->getPort(ID::CI)), bi = walker.sigmap(cell->getPort(ID::BI));
        if (!ci.is_fully_def() || !bi.is_fully_def())
            return false;
        for (auto port : {ID::X, ID::CO})
            for (auto bit : walker.sigmap(cell->getPort(port)))
                if (walker.signal_outputs.count(bit) || walker.signal_consumers.count(bit))
                    return false;
    }
    return true;
}

SigSpec emit_guards(Module *patch, Visibility &proof, const std::vector<int> &guards)
{
    dict<int, SigBit> emitted;
    std::function<SigBit(int)> emit = [&](int expr) -> SigBit {
        if (expr == ezSAT::CONST_TRUE) return State::S1;
        if (expr == ezSAT::CONST_FALSE) return State::S0;
        if (proof.controls.count(expr)) return proof.controls.at(expr);
        if (emitted.count(expr)) return emitted.at(expr);
        ezSAT::OpId type;
        SigSpec inputs;
        for (int arg : proof.sat.ez->lookup_expression(expr, type))
            inputs.append(emit(arg));
        auto y = patch->addWire(patch_id(patch), 1);
        if (type == ezSAT::OpNot)
            patch->addNot(patch_id(patch), inputs, y);
        else if (type == ezSAT::OpAnd)
            patch->addReduceAnd(patch_id(patch), inputs, y);
        else
            patch->addReduceOr(patch_id(patch), inputs, y);
        return emitted[expr] = SigBit(y);
    };
    SigSpec result;
    for (int i = 1; i < GetSize(guards); ++i)
        result.append(emit(guards[i]));
    return result;
}

SigSpec resource_guards(Module *patch, Visibility &proof, const std::vector<Cell *> &ops)
{
    return emit_guards(patch, proof, proof.routing(ops));
}

} // namespace xls_share
