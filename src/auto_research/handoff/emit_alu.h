#pragma once

#include "kernel/sigtools.h"

namespace handoff {

USING_YOSYS_NAMESPACE

inline SigSpec resize(SigSpec value, int width, bool sign = false)
{
    value.extend_u0(width, sign);
    return value;
}

inline void emit_alu(Module *m, Cell *c)
{
    const SigSpec y = c->getPort(ID::Y);
    const int n = GetSize(y);
    SigSpec a = resize(c->getPort(ID::A), n, c->getParam(ID::A_SIGNED).as_bool());
    SigSpec b = resize(c->getPort(ID::B), n, c->getParam(ID::B_SIGNED).as_bool());
    const SigSpec bi = c->getPort(ID::BI), ci = c->getPort(ID::CI);
    SigSpec mask(bi[0], n);
    const auto inv_b = m->Xor(NEW_ID, b, mask);
    const auto propagate = m->Xor(NEW_ID, a, inv_b);
    // Extended unsigned addition keeps the final carry even for signed inputs:
    // A and B were already sign-extended to the original ALU width above.
    Wire *partial = m->addWire(NEW_ID, n + 1);
    m->addAdd(NEW_ID, a, inv_b, partial);
    Wire *sum = m->addWire(NEW_ID, n + 1);
    m->addAdd(NEW_ID, partial, ci, sum);
    const SigSpec total(sum);
    const auto low = total.extract(0, n);
    SigSpec carries;
    if (n > 1)
        carries = m->Xor(NEW_ID, propagate.extract(1, n-1), low.extract(1, n-1));
    carries.append(total[n]);
    m->connect(c->getPort(ID::X), propagate);
    m->connect(y, low);
    m->connect(c->getPort(ID::CO), carries);
}

} // namespace handoff
