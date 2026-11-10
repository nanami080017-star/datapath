#include "resource_sharing.h"
#include "kernel/macc.h"

USING_YOSYS_NAMESPACE
namespace xls_share {

static bool has_output(const ModWalker &walker, const SigSpec &bits)
{
    for (auto bit : bits)
        if (walker.signal_outputs.count(bit))
            return true;
    return false;
}

bool eligible(Cell *cell, const ModWalker &walker)
{
    if (cell->get_bool_attribute(ID::keep) ||
        !cell->type.in(ID($add), ID($sub), ID($mul), ID($macc_v2), ID($alu)))
        return false;
    // maccmap can propagate an explicit X to the whole output before
    // expanding the operands. Keep that observable literal in place.
    for (const auto &port : cell->connections())
        if (walker.ct.cell_input(cell->type, port.first))
            for (auto bit : walker.sigmap(port.second))
                if (!bit.wire && bit != State::S0 && bit != State::S1)
                    return false;
    if (cell->type.in(ID($add), ID($sub), ID($mul), ID($macc_v2)))
        return true;
    if (cell->type == ID($alu)) {
        auto ci = cell->getPort(ID::CI), bi = cell->getPort(ID::BI);
        if (!ci.is_fully_def() || !bi.is_fully_def() || ci != bi)
            return false;
        for (auto port : {ID::X, ID::CO}) {
            auto bits = walker.sigmap(cell->getPort(port));
            pool<ModWalker::PortBit> consumers;
            if (has_output(walker, bits) || walker.get_consumers(consumers, bits))
                return false;
        }
        return true;
    }
    return false;
}

bool compatible(Cell *a, Cell *b)
{
    if (a->type == ID($macc_v2) && b->type == ID($macc_v2))
        return true;
    auto additive = [](Cell *c) {
        return c->type.in(ID($add), ID($sub), ID($alu)) ||
               (c->type == ID($macc_v2) && c->getParam(ID::NPRODUCTS).as_int() == 0);
    };
    auto product = [](Cell *c) {
        return c->type == ID($mul) ||
               (c->type == ID($macc_v2) && c->getParam(ID::NPRODUCTS).as_int() == 1 &&
                c->getParam(ID::NADDENDS).as_int() == 0);
    };
    return (additive(a) && additive(b)) || (product(a) && product(b));
}

bool depends_on(const ModWalker &walker, SigSpec signal, SigSpec ancestor)
{
    pool<SigBit> target, visited;
    for (auto bit : walker.sigmap(ancestor))
        if (bit.wire)
            target.insert(bit);
    std::vector<SigBit> pending = walker.sigmap(signal).to_sigbit_vector();
    while (!pending.empty()) {
        auto bit = pending.back();
        pending.pop_back();
        if (target.count(bit))
            return true;
        if (!bit.wire || !visited.insert(bit).second)
            continue;
        if (walker.signal_drivers.count(bit))
            for (auto driver : walker.signal_drivers.at(bit))
                for (auto &port : driver.cell->connections())
                    if (walker.ct.cell_input(driver.cell->type, port.first))
                        for (auto input : walker.sigmap(port.second))
                            pending.push_back(input);
    }
    return false;
}

void collapse_candidates(Design *design, Module *module, Visibility &proof, RewriteSearch &search)
{
    auto &walker = proof.walker;
    auto &map = walker.sigmap;
    auto &sat = proof.sat;

    auto chainable = [&](Cell *cell) {
        return cell->type.in(ID($mux), ID($pmux)) &&
               design->selected(module, cell) && !cell->get_bool_attribute(ID::keep);
    };
    auto child_at = [&](Cell *parent, IdString port) -> Cell * {
        auto value = map(parent->getPort(port));
        pool<ModWalker::PortBit> drivers;
        walker.get_drivers(drivers, value[0]);
        if (GetSize(drivers) != 1)
            return nullptr;
        auto child = drivers.begin()->cell;
        if (!chainable(child) || map(child->getPort(ID::Y)) != value)
            return nullptr;
        if (has_output(walker, value))
            return nullptr;
        pool<ModWalker::PortBit> consumers;
        walker.get_consumers(consumers, value);
        for (const auto &use : consumers)
            if (use.cell != parent || use.port != port)
                return nullptr;
        return child;
    };

    for (auto root : module->selected_cells()) {
        if (!chainable(root))
            continue;
        for (auto first_port : {ID::A, ID::B}) {
            if ((first_port == ID::B && root->type == ID($pmux)) ||
                !child_at(root, first_port))
                continue;

            SigSpec data, fallback;
            std::vector<int> guards;
            std::vector<Cell *> chain;
            int used = ezSAT::CONST_FALSE;
            auto cell = root;
            auto continuation = first_port;
            while (cell) {
                int prefix = used;
                std::vector<int> next_guards;
                auto bits = map(cell->getPort(ID::S));
                for (auto bit : bits) {
                    auto defined = proof.defined_bit(bit);
                    if (!defined)
                        break;
                    int guard = continuation == ID::B ? sat.ez->NOT(*defined) : *defined;
                    if (!proof.disjoint(prefix, guard))
                        break;
                    next_guards.push_back(guard);
                    prefix = sat.ez->OR(prefix, guard);
                }
                if (GetSize(next_guards) != GetSize(bits))
                    break;
                used = prefix;
                guards.insert(guards.end(), next_guards.begin(), next_guards.end());
                data.append(map(cell->getPort(continuation == ID::A ? ID::B : ID::A)));
                fallback = map(cell->getPort(continuation));
                chain.push_back(cell);
                cell = child_at(cell, continuation);
                continuation = ID::A;
                if (cell && cell->type == ID($mux) &&
                    !child_at(cell, ID::A) && child_at(cell, ID::B))
                    continuation = ID::B;
            }
            if (GetSize(chain) < 2)
                continue;

            auto rewrite = std::make_unique<Rewrite>("collapse");
            rewrite->removed = std::move(chain);
            rewrite->original = root->getPort(ID::Y);
            rewrite->replacement = rewrite->patch.addWire(NEW_ID, GetSize(fallback));
            SigSpec select;
            for (int guard : guards)
                select.append(proof.materialize(&rewrite->patch, guard));
            rewrite->patch.addPmux(NEW_ID, fallback, data, select, rewrite->replacement);
            proof.emitted.clear();
            search.offer(std::move(rewrite));
        }
    }
}

}
