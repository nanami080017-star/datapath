#include "resource_sharing.h"
#include <map>
#include <tuple>

USING_YOSYS_NAMESPACE
namespace xls_share {

struct CommonArm {
    int branch;
    Cell *op;
    IdString varying;
    bool negate;
};

static bool shift(Cell *op)
{
    return op->type.in(ID($shl), ID($shr), ID($sshl), ID($sshr), ID($shift), ID($shiftx));
}

static bool common_operand_type(Cell *op, const ModWalker &walker)
{
    if (op->type.in(ID($add), ID($sub), ID($mul), ID($alu)))
        return eligible(op, walker);
    return !op->get_bool_attribute(ID::keep) &&
        (shift(op) || op->type.in(ID($concat), ID($logic_and), ID($logic_or),
            ID($and), ID($or), ID($xor), ID($xnor), ID($_AND_), ID($_NAND_),
            ID($_OR_), ID($_NOR_), ID($_XOR_), ID($_XNOR_), ID($_ANDNOT_), ID($_ORNOT_),
            ID($lt), ID($le), ID($eq), ID($ne), ID($eqx), ID($nex), ID($ge), ID($gt),
            ID($div), ID($mod), ID($divfloor), ID($modfloor)));
}

static bool ordered_operands(Cell *op)
{
    return shift(op) || op->type.in(ID($concat), ID($lt), ID($le), ID($ge), ID($gt),
        ID($div), ID($mod), ID($divfloor), ID($modfloor), ID($_ANDNOT_), ID($_ORNOT_));
}

static bool signed_port(Cell *op, IdString port)
{
    auto param = port == ID::A ? ID::A_SIGNED : ID::B_SIGNED;
    return op->hasParam(param) && op->getParam(param).as_bool();
}

// Every used bit must reach exactly this slice. Unused high or low bits
// and the unused ALU carry outputs do not make the operation observable.
static bool single_use(const ModWalker &walker, const SigSpec &output, Cell *mux,
                       IdString port, int pos, int offset, int width)
{
    for (int i = 0; i < GetSize(output); ++i) {
        auto bit = output[i];
        auto drivers = walker.signal_drivers.find(bit);
        if (drivers == walker.signal_drivers.end() || drivers->second.size() != 1 ||
            walker.signal_outputs.count(bit) || walker.signal_inputs.count(bit))
            return false;
        auto uses = walker.signal_consumers.find(bit);
        if (i >= offset && i < offset + width) {
            if (uses == walker.signal_consumers.end() || uses->second.size() != 1 ||
                !uses->second.count(ModWalker::PortBit(mux, port, pos + i - offset)))
                return false;
        } else if (uses != walker.signal_consumers.end()) {
            return false;
        }
    }
    return true;
}

static void offer_common(Cell *mux, int mux_offset, int op_offset, int width,
                         const std::vector<CommonArm> &arms, const SigMap &map,
                         RewriteSearch &search)
{
    auto &first = arms.front();
    auto base = first.op;
    auto control = mux->getPort(ID::S);
    int out_width = 0, input_width = 0;
    bool mixed = false;
    for (auto arm : arms) {
        out_width = std::max(out_width, GetSize(arm.op->getPort(ID::Y)));
        input_width = std::max(input_width, GetSize(arm.op->getPort(arm.varying)));
        mixed |= arm.negate != first.negate;
    }

    auto rewrite = std::make_unique<Rewrite>("common_operand");
    auto &patch = rewrite->patch;
    auto name = [&](const std::string &suffix) {
        return IdString("$datapath$common$" + mux->name.str() + "$" + suffix);
    };
    SigSpec a, b, select, mode_a, mode_b;
    for (auto arm : arms) {
        auto input = map(arm.op->getPort(arm.varying));
        input.extend_u0(input_width, signed_port(arm.op, arm.varying));
        if (a.empty()) {
            // The first covered branch is the default inside the new
            // selector. The original selector still handles other branches.
            a = input;
            mode_a = Const(arm.negate, 1);
        } else {
            b.append(input);
            mode_b.append(Const(arm.negate, 1));
            select.append(control[arm.branch - 1]);
        }
        rewrite->removed.push_back(arm.op);
    }

    auto select_word = [&](const SigSpec &fallback, const SigSpec &data, const std::string &suffix) -> SigSpec {
        int width = GetSize(fallback);
        bool identical = true;
        for (int i = 0; i < GetSize(select); ++i)
            identical &= data.extract(i*width, width) == fallback;
        if (identical)
            return fallback;
        auto value = patch.addWire(name(suffix), width);
        if (GetSize(select) == 1)
            patch.addMux(name(suffix + "_mux"), fallback, data, select, value);
        else
            patch.addPmux(name(suffix + "_mux"), fallback, data, select, value);
        return value;
    };
    auto input = select_word(a, b, "input");
    auto y = patch.addWire(name("value"), out_width);
    auto op = mixed ? patch.addCell(name("operator"), ID($alu)) : patch.addCell(name("operator"), base);
    if (mixed) {
        // All mixed groups share a positive addend. Select the original
        // sign through the ALU's B inversion and carry-in together.
        auto fixed = first.varying == ID::A ? ID::B : ID::A;
        auto shared = base->getPort(fixed);
        auto mode = select_word(mode_a, mode_b, "subtract");
        op->setPort(ID::A, shared);
        op->setPort(ID::B, input);
        op->setPort(ID::BI, mode);
        op->setPort(ID::CI, mode);
        op->setParam(ID::A_WIDTH, GetSize(shared));
        op->setParam(ID::B_WIDTH, input_width);
        op->setParam(ID::A_SIGNED, signed_port(base, fixed));
        op->setParam(ID::B_SIGNED, signed_port(base, first.varying));
        op->setParam(ID::Y_WIDTH, out_width);
    } else {
        op->setPort(first.varying, input);
        auto input_param = first.varying == ID::A ? ID::A_WIDTH : ID::B_WIDTH;
        if (op->hasParam(input_param))
            op->setParam(input_param, input_width);
        if (op->hasParam(ID::Y_WIDTH))
            op->setParam(ID::Y_WIDTH, out_width);
    }
    op->setPort(ID::Y, y);
    if (op->type == ID($alu))
        for (auto port : {ID::X, ID::CO})
            op->setPort(port, patch.addWire(name(port.unescape()), out_width));

    auto shared = SigSpec(y, op_offset, width);
    rewrite->original = mux->getPort(ID::Y);
    rewrite->removed.push_back(mux);
    int mux_width = GetSize(rewrite->original);
    if (width == mux_width && GetSize(arms) == GetSize(control) + 1) {
        rewrite->replacement = shared;
    } else {
        auto residual = patch.addCell(name("residual"), mux);
        auto mux_a = mux->getPort(ID::A), mux_b = mux->getPort(ID::B);
        for (auto arm : arms)
            if (arm.branch == 0)
                mux_a.replace(mux_offset, shared);
            else
                mux_b.replace((arm.branch - 1)*mux_width + mux_offset, shared);
        rewrite->replacement = patch.addWire(name("output"), mux_width);
        residual->setPort(ID::A, mux_a);
        residual->setPort(ID::B, mux_b);
        residual->setPort(ID::Y, rewrite->replacement);
    }
    search.offer(std::move(rewrite));
}

void common_operand_candidates(Design *design, Module *module, Visibility &proof, RewriteSearch &search)
{
    const auto &walker = proof.walker;
    const auto &map = walker.sigmap;
    // Original opt_share matches equal output slices and one common input.
    // Index both input choices by operand semantics so different slices can
    // compete without mutating the live netlist during discovery.
    using Key = std::tuple<int, int, int, IdString, IdString, SigSpec, bool, bool, int, int>;
    for (auto mux : module->selected_cells()) {
        if (!mux->type.in(ID($mux), ID($pmux), ID($_MUX_)) || mux->get_bool_attribute(ID::keep))
            continue;
        auto control = mux->getPort(ID::S);
        int width = GetSize(mux->getPort(ID::Y));
        auto a = map(mux->getPort(ID::A)), b = map(mux->getPort(ID::B));
        std::map<Key, std::vector<CommonArm>> groups;
        for (int arm = 0; arm <= GetSize(control); ++arm) {
            IdString port = arm == 0 ? ID::A : ID::B;
            int begin = arm == 0 ? 0 : (arm - 1)*width;
            auto data = arm == 0 ? a : b.extract(begin, width);
            for (int i = 0; i < width; ++i) {
                auto driver = walker.signal_drivers.find(data[i]);
                if (driver == walker.signal_drivers.end() || driver->second.size() != 1)
                    continue;
                auto source = *driver->second.begin();
                auto op = source.cell;
                if (source.port != ID::Y || !design->selected(module, op) ||
                    !common_operand_type(op, walker))
                    continue;
                auto out = map(op->getPort(ID::Y));
                int n = 1;
                while (i + n < width && source.offset + n < GetSize(out) &&
                       data[i + n] == out[source.offset + n])
                    ++n;
                int start = i;
                i += n - 1;
                if (!single_use(walker, out, mux, port, begin + start, source.offset, n))
                    continue;

                auto type = op->type == ID($sub) ? ID($add) : op->type;
                bool sub = op->type == ID($sub) ||
                    (op->type == ID($alu) && op->getPort(ID::BI).as_bool());
                bool exact_width = shift(op) || op->type == ID($concat);
                for (auto fixed : {ID::A, ID::B}) {
                    auto varying = fixed == ID::A ? ID::B : ID::A;
                    auto role = ordered_operands(op) || (sub && fixed == ID::B) ? fixed : IdString();
                    auto key = Key{start, source.offset, n, type, role, map(op->getPort(fixed)),
                                   signed_port(op, fixed), signed_port(op, varying),
                                   exact_width ? GetSize(op->getPort(varying)) : 0,
                                   exact_width ? GetSize(out) : 0};
                    auto &group = groups[key];
                    if (group.empty() || group.back().branch != arm)
                        group.push_back({arm, op, varying, sub && varying == ID::B});
                }
            }
        }
        if (std::none_of(groups.begin(), groups.end(),
                         [](const auto &g) { return g.second.size() > 1; }) ||
            !proof.parallel_select(control))
            continue;
        for (const auto &entry : groups) {
            const auto &arms = entry.second;
            if (arms.size() > 1)
                offer_common(mux, std::get<0>(entry.first), std::get<1>(entry.first),
                             std::get<2>(entry.first), arms, map, search);
        }
    }
}

}
