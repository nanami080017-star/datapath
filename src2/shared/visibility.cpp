#include "visibility.h"

USING_YOSYS_NAMESPACE
namespace xls_share {
Visibility::Visibility(ModWalker &walker, pool<Cell *> boundaries)
    : walker(walker), sat(walker), boundaries(std::move(boundaries))
{
    for (auto cell : this->boundaries) {
        auto inputs = walker.cell_inputs.find(cell);
        if (inputs != walker.cell_inputs.end())
            walker.signal_outputs.insert(inputs->second.begin(), inputs->second.end());
    }
    for (auto wire : walker.module->wires())
        if (wire->get_bool_attribute(ID::keep))
            for (auto bit : walker.sigmap(wire))
                if (bit.wire)
                    walker.signal_outputs.insert(bit);
}

static void prepare_control(QuickConeSat &sat, SigBit bit)
{
    auto &walker = sat.modwalker;
    if (sat.max_cell_complexity < 4 || !walker.signal_drivers.count(bit)) {
        sat.prepare();
        return;
    }

    // The upstream level table omits $macc_v2, but SatGen can encode it.
    // Follow only the frontier reached by the normal cone importer.
    auto frontier = sat.bits_queue;
    while (!frontier.empty()) {
        const int previous = GetSize(sat.imported_cells);
        sat.prepare();
        const int added = GetSize(sat.imported_cells) - previous;
        for (int i = 0; i < added; ++i) {
            auto cell = *sat.imported_cells.element(i);
            const auto &inputs = walker.cell_inputs.at(cell);
            frontier.insert(inputs.begin(), inputs.end());
        }

        pool<ModWalker::PortBit> drivers;
        walker.get_drivers(drivers, frontier);
        for (const auto &driver : drivers) {
            auto cell = driver.cell;
            if (cell->type != ID($macc_v2) || !sat.imported_cells.insert(cell).second)
                continue;
            sat.satgen.importCell(cell);
            const auto &inputs = walker.cell_inputs[cell];
            sat.bits_queue.insert(inputs.begin(), inputs.end());
        }
        frontier = sat.bits_queue;
    }
}

// All demand guards share a 0/1/X proof domain with binary primary inputs.
std::optional<int> Visibility::defined_bit(SigBit bit)
{
    bit = walker.sigmap(bit);
    if (!bit.wire) {
        if (bit == State::S0 || bit == State::S1)
            return bit == State::S1 ? ezSAT::CONST_TRUE : ezSAT::CONST_FALSE;
        return std::nullopt;
    }
    if (!undef_domain_valid)
        return std::nullopt;
    auto cached = defined_bits.find(bit);
    if (cached != defined_bits.end())
        return cached->second;
    if (!sat.satgen.model_undef) {
        sat.satgen.model_undef = true;
        for (auto input : walker.signal_inputs)
            sat.ez->assume(sat.ez->NOT(sat.satgen.importUndefSigBit(input)));
    }
    int guard = sat.importSigBit(bit);
    int previous = GetSize(sat.imported_cells);
    prepare_control(sat, bit);
    int imported = GetSize(sat.imported_cells) - previous;
    // Other constant states are outside SatGen's undef domain.
    for (int i = 0; i < imported; ++i) {
        auto driver = *sat.imported_cells.element(i);
        for (const auto &port : driver->connections())
            if (driver->input(port.first))
                for (auto input : walker.sigmap(port.second))
                    if (!input.wire && input != State::S0 && input != State::S1 && input != State::Sx) {
                        undef_domain_valid = false;
                        return std::nullopt;
                    }
    }
    if (!walker.signal_inputs.count(bit) && sat.ez->solve(sat.satgen.importUndefSigBit(bit)))
        return defined_bits[bit] = std::nullopt;
    controls[guard] = bit;
    return defined_bits[bit] = guard;
}

int Visibility::of_bit(SigBit bit)
{
    bit = walker.sigmap(bit);
    if (!bit.wire)
        return ezSAT::CONST_FALSE;
    if (walker.signal_outputs.count(bit))
        return ezSAT::CONST_TRUE;
    if (uses.count(bit))
        return uses.at(bit);
    std::vector<int> edges;
    if (walker.signal_consumers.count(bit))
        for (auto use : walker.signal_consumers.at(bit))
            edges.push_back(on_edge(use.cell, use.port, use.offset));
    return uses[bit] = sat.ez->expression(ezSAT::OpOr, edges);
}

int Visibility::on_edge(Cell *cell, IdString port, int offset)
{
    if (cell->type.in(ID($mux), ID($pmux), ID($_MUX_)) && port.in(ID::A, ID::B)) {
        auto y = cell->getPort(ID::Y), select = cell->getPort(ID::S);
        int condition = of_bit(y[offset % GetSize(y)]);
        int selected;
        if (port == ID::A) {
            std::vector<int> bits;
            for (auto s : select)
                if (auto guard = defined_bit(s))
                    bits.push_back(*guard);
            selected = sat.ez->NOT(sat.ez->expression(ezSAT::OpOr, bits));
        } else {
            selected = defined_bit(select[offset / GetSize(y)]).value_or(ezSAT::CONST_TRUE);
        }
        return sat.ez->AND(condition, selected);
    }
    if (cell->type.in(ID($and), ID($or)) && port.in(ID::A, ID::B)) {
        auto y = cell->getPort(ID::Y);
        auto mask = walker.sigmap(cell->getPort(port == ID::A ? ID::B : ID::A));
        bool broadcast = std::all_of(mask.begin(), mask.end(), [&](SigBit bit) {
            return bit == mask[0];
        });
        bool sign = cell->getParam(ID::A_SIGNED).as_bool() &&
                    cell->getParam(ID::B_SIGNED).as_bool();
        mask.extend_u0(GetSize(y), sign);
        int end = offset + 1;
        if (sign && end == GetSize(cell->getPort(port)))
            end = GetSize(y);
        std::vector<int> positions;
        for (int pos = offset; pos < std::min(end, GetSize(y)); ++pos) {
            int observed = of_bit(y[pos]);
            // Recognize broadcast control masks and constant bits. A data word
            // from another arithmetic branch is kept as an ordinary consumer.
            if ((mask[pos].wire && broadcast) || mask[pos] == State::S0 || mask[pos] == State::S1)
                if (auto mask_bit = defined_bit(mask[pos]))
                    observed = sat.ez->AND(observed, cell->type == ID($or) ? sat.ez->NOT(*mask_bit) : *mask_bit);
            positions.push_back(observed);
        }
        return sat.ez->expression(ezSAT::OpOr, positions);
    }
    std::vector<int> outputs;
    auto cell_outputs = walker.cell_outputs.find(cell);
    if (cell_outputs == walker.cell_outputs.end())
        return ezSAT::CONST_TRUE;
    for (auto out : cell_outputs->second)
        outputs.push_back(of_bit(out));
    return sat.ez->expression(ezSAT::OpOr, outputs);
}

int Visibility::of_cell(Cell *cell)
{
    auto cached = cell_demand.find(cell);
    if (cached != cell_demand.end()) return cached->second;
    std::vector<int> bits;
    for (auto bit : cell->getPort(ID::Y))
        bits.push_back(of_bit(bit));
    return cell_demand[cell] = sat.ez->expression(ezSAT::OpOr, bits);
}

bool Visibility::parallel_select(const SigSpec &select)
{
    int active = ezSAT::CONST_FALSE;
    for (auto bit : select) {
        auto guard = defined_bit(bit);
        if (!guard || !disjoint(active, *guard))
            return false;
        active = sat.ez->OR(active, *guard);
    }
    return true;
}

bool Visibility::disjoint(int a, int b)
{
    int both = sat.ez->AND(a, b);
    if (both == ezSAT::CONST_FALSE)
        return true;
    return undef_domain_valid && !sat.ez->solve(both);
}

const pool<int> &Visibility::required_literals(int expression)
{
    if (required.count(expression))
        return required.at(expression);

    pool<int> result;
    if (expression != ezSAT::CONST_TRUE && expression != ezSAT::CONST_FALSE) {
        if (controls.count(expression)) {
            result.insert(expression);
        } else {
            ezSAT::OpId op;
            auto args = sat.ez->lookup_expression(expression, op);
            if (op == ezSAT::OpNot && controls.count(args[0])) {
                result.insert(expression);
            } else if (op == ezSAT::OpAnd || op == ezSAT::OpOr) {
                bool first = true;
                for (int arg : args) {
                    const auto &literals = required_literals(arg);
                    if (op == ezSAT::OpAnd) {
                        for (int literal : literals)
                            result.insert(literal);
                    } else if (first) {
                        result = literals;
                    } else {
                        pool<int> common;
                        for (int literal : result)
                            if (literals.count(literal)) common.insert(literal);
                        result.swap(common);
                    }
                    first = false;
                }
            }
        }
    }
    return required[expression] = std::move(result);
}

std::vector<int> Visibility::routing(const std::vector<Cell *> &ops)
{
    std::vector<int> chosen;
    for (auto op : ops)
        chosen.push_back(of_cell(op));
    std::vector<int> suffix(ops.size()+1, ezSAT::CONST_FALSE);
    for (int i = GetSize(ops)-1; i >= 0; --i)
        suffix[i] = sat.ez->OR(chosen[i], suffix[i+1]);

    int occupied = chosen[0]; // The first operation supplies the default data.
    for (int i = 1; i < GetSize(ops); ++i) {
        int used = chosen[i];
        int others = sat.ez->OR(occupied, suffix[i+1]);
        const auto &required = required_literals(used);
        std::vector<int> literals(required.begin(), required.end());
        std::sort(literals.begin(), literals.end(), [&](int a, int b) {
            return std::make_pair(!controls.count(a), a) < std::make_pair(!controls.count(b), b);
        });
        // A literal required by this use is safe when all other routes
        // require its negation. The already-proven demand is the default.
        const auto &excluded = required_literals(others);
        for (int literal : literals)
            if (literal != used &&
                (others == ezSAT::CONST_FALSE || excluded.count(sat.ez->NOT(literal)))) {
                chosen[i] = literal;
                break;
            }
        occupied = sat.ez->OR(occupied, chosen[i]);
    }
    return chosen;
}

SigSpec Visibility::support(int expression) const
{
    SigSpec result;
    pool<int> visited;
    std::vector<int> pending{expression};
    while (!pending.empty()) {
        int token = pending.back();
        pending.pop_back();
        if (!visited.insert(token).second)
            continue;
        if (controls.count(token)) {
            result.append(controls.at(token));
        } else if (token < 0) {
            ezSAT::OpId op;
            for (int arg : sat.ez->lookup_expression(token, op))
                pending.push_back(arg);
        }
    }
    return result;
}
}
