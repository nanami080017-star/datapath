#include "kernel/macc.h"
#include "emit_alu.h"

#include <chrono>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

// Preserve the integer operator boundaries across the Verilog handoff. The
// stock frontend already selected and generated its specialized multipliers.
using handoff::emit_alu;
using handoff::resize;

void emit_macc(Module *m, Cell *c, int &products, int &addends)
{
    Macc form;
    form.from_cell(c);
    SigSpec y = c->getPort(ID::Y);
    const int bits = GetSize(y);
    SigSpec sum = Const(0, bits);
    for (const auto &term : form.terms) {
        SigSpec value = term.in_a;
        if (!term.in_b.empty()) {
            SigSpec product = m->addWire(NEW_ID, bits);
            m->addMul(NEW_ID, value, term.in_b, product, term.is_signed);
            value = product;
            products++;
        } else {
            value = resize(value, bits, term.is_signed);
            addends++;
        }
        if (term.do_subtract) {
            auto next = m->addWire(NEW_ID, bits);
            m->addSub(NEW_ID, sum, value, next);
            sum = next;
        } else if (sum.is_fully_zero()) {
            sum = value;
        } else {
            auto next = m->addWire(NEW_ID, bits);
            m->addAdd(NEW_ID, sum, value, next);
            sum = next;
        }
    }
    m->connect(y, sum);
}

struct ArithmeticHandoff : Pass {
    ArithmeticHandoff() : Pass("auto_handoff", "export residual arithmetic as Verilog expressions for DC") {}
    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        auto start = std::chrono::steady_clock::now();
        int alus=0, maccs=0, products=0, addends=0, simple=0;
        for (auto mod : design->selected_modules()) {
            for (auto cell : mod->selected_cells()) {
                if (cell->type == ID($alu)) {
                    emit_alu(mod, cell);
                    alus++;
                } else if (cell->type.in(ID($macc), ID($macc_v2))) {
                    emit_macc(mod, cell, products, addends);
                    maccs++;
                } else {
                    simple += cell->type.in(ID($add), ID($sub), ID($mul), ID($neg));
                    continue;
                }
                mod->remove(cell);
            }
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        log("AUTO_HANDOFF alu=%d macc=%d products=%d addends=%d simple=%d runtime_s=%.6f\n",
            alus,maccs,products,addends,simple,elapsed.count());
    }
} arithmetic_handoff;

PRIVATE_NAMESPACE_END
