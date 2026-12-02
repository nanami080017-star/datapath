#include "plan.h"
#include "kernel/macc.h"

USING_YOSYS_NAMESPACE
namespace native_share {

Word word(const SigSpec &signal)
{
    Word bits;
    bits.reserve(GetSize(signal));
    for (auto bit : signal)
        bits.push_back({bit});
    return bits;
}

static SigSpec signal(const Word &bits, const std::vector<Wire *> &outputs)
{
    SigSpec result;
    for (const auto &bit : bits)
        result.append(bit.node < 0 ? bit.external : SigBit(outputs[bit.node], bit.offset));
    return result;
}

// Match Macc::optimize on local edges. Fully constant arithmetic can use the
// original Yosys implementation directly, including its signed extension rules.
static void normalize_terms(Node &node)
{
    auto constant = [](const Word &bits) {
        return std::all_of(bits.begin(), bits.end(), [](const PlanBit &bit) {
            return bit.node < 0 && !bit.external.wire;
        });
    };
    Macc constants;
    std::vector<Term> normalized;
    for (auto &term : node.terms) {
        if (term.a.size() < term.b.size())
            term.a.swap(term.b);
        if (constant(term.a) && constant(term.b)) {
            constants.terms.push_back({signal(term.a, {}), signal(term.b, {}), term.sign, term.subtract});
            continue;
        }
        for (Word *operand : {&term.a, &term.b}) {
            while (operand->size() > 1) {
                auto &last = operand->back();
                bool repeated = term.sign ? last == (*operand)[operand->size()-2]
                                          : last.node < 0 && last.external == State::S0;
                if (!repeated) break;
                operand->pop_back();
            }
        }
        normalized.push_back(std::move(term));
    }
    if (!constants.terms.empty()) {
        constants.optimize(node.width);
        for (const auto &term : constants.terms)
            normalized.push_back({word(term.in_a), {}, term.is_signed, term.do_subtract});
    }
    // The v2 ports serialize all products first and all addends second.
    std::stable_partition(normalized.begin(), normalized.end(), [](const Term &t) { return !t.b.empty(); });
    node.terms = std::move(normalized);
}

Word Plan::add(Node node)
{
    if (node.type == ID($macc_v2)) normalize_terms(node);
    const int id = GetSize(nodes);
    Word output(node.width);
    for (int i = 0; i < node.width; ++i)
        output[i] = {{}, id, i};
    nodes.push_back(std::move(node));
    return output;
}

void Plan::append(const Plan &other)
{
    const int base = GetSize(nodes);
    auto rebase = [base](Word &bits) {
        for (auto &bit : bits)
            if (bit.node >= 0) bit.node += base;
    };
    for (auto node : other.nodes) {
        for (auto *port : {&node.a, &node.b, &node.s}) rebase(*port);
        for (auto &term : node.terms) {
            rebase(term.a);
            rebase(term.b);
        }
        nodes.push_back(std::move(node));
    }
    Word outputs = other.replacement;
    rebase(outputs);
    replacement.insert(replacement.end(), outputs.begin(), outputs.end());
    original.append(other.original);
    removed.insert(removed.end(), other.removed.begin(), other.removed.end());
}

void Plan::apply(Design *design, Module *module, const char *label) const
{
    std::vector<Wire *> outputs(nodes.size());
    // NEW_ID decreases. Allocating Y wires backwards makes ascending node
    // indices match the physical signal order used by the MACC column model.
    for (int i = GetSize(nodes)-1; i >= 0; --i)
        outputs[i] = module->addWire(NEW_ID, nodes[i].width);

    for (int i = 0; i < GetSize(nodes); ++i) {
        const auto &node = nodes[i];
        SigSpec y = outputs[i];
        if (node.type == ID($macc_v2)) {
            Macc macc;
            for (const auto &term : node.terms)
                macc.terms.push_back({signal(term.a, outputs), signal(term.b, outputs), term.sign, term.subtract});
            auto cell = module->addCell(NEW_ID, node.type);
            cell->setPort(ID::Y, y);
            cell->setParam(ID::Y_WIDTH, node.width);
            macc.to_cell(cell);
            continue;
        }
        auto a = signal(node.a, outputs), b = signal(node.b, outputs), s = signal(node.s, outputs);
        if (node.type == ID($alu)) {
            auto cell = module->addCell(NEW_ID, node.type);
            cell->setPort(ID::A, a);
            cell->setPort(ID::B, b);
            cell->setPort(ID::BI, s);
            cell->setPort(ID::CI, s);
            cell->setPort(ID::Y, y);
            cell->setPort(ID::X, module->addWire(NEW_ID, node.width));
            cell->setPort(ID::CO, module->addWire(NEW_ID, node.width));
            cell->setParam(ID::A_SIGNED, node.sign);
            cell->setParam(ID::B_SIGNED, node.sign);
            cell->fixup_parameters();
        } else if (node.type == ID($mux))
            module->addMux(NEW_ID, a, b, s, y);
        else if (node.type == ID($pmux))
            module->addPmux(NEW_ID, a, b, s, y);
        else if (node.type == ID($not))
            module->addNot(NEW_ID, a, y);
        else if (node.type == ID($reduce_and))
            module->addReduceAnd(NEW_ID, a, y);
        else if (node.type == ID($reduce_or))
            module->addReduceOr(NEW_ID, a, y);
        else if (node.type == ID($xor))
            module->addXor(NEW_ID, a, b, y);
        else if (node.type == ID($and))
            module->addAnd(NEW_ID, a, b, y);
        else {
            log_assert(node.type == ID($or));
            module->addOr(NEW_ID, a, b, y);
        }
    }

    log("%s apply %s:", label, kind);
    for (auto cell : removed) {
        log(" %s", log_id(cell));
        module->remove(cell);
    }
    log("\n");
    module->connect(original, signal(replacement, outputs));
    design->scratchpad_set_bool("opt.did_something", true);
}

} // namespace native_share
