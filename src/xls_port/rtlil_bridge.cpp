#include "rtlil_bridge.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "kernel/celltypes.h"
#include "kernel/macc.h"
#include "kernel/sigtools.h"
#include "kernel/yosys.h"
#include "xls/ir/bits.h"
#include "xls/ir/function_builder.h"
#include "xls/ir/nodes.h"
#include "xls/passes/dce_pass.h"
#include "xls/passes/optimization_pass.h"
#include "xls/passes/resource_sharing_pass.h"
#include "xls/passes/select_lifting_pass.h"
#include "xls/passes/verifier_checker.h"

namespace datapath_xls {
namespace {
USING_YOSYS_NAMESPACE
using xls::BValue;
using xls::Node;
using xls::Op;

const dict<IdString, Op> binary_ops = {
    {ID($add), Op::kAdd}, {ID($sub), Op::kSub}, {ID($and), Op::kAnd},
    {ID($or), Op::kOr}, {ID($xor), Op::kXor}, {ID($xnor), Op::kXor},
    {ID($eq), Op::kEq}, {ID($ne), Op::kNe}, {ID($lt), Op::kULt},
    {ID($le), Op::kULe}, {ID($gt), Op::kUGt}, {ID($ge), Op::kUGe},
};
const dict<IdString, Op> reductions = {
    {ID($reduce_and), Op::kAndReduce}, {ID($reduce_or), Op::kOrReduce},
    {ID($reduce_bool), Op::kOrReduce}, {ID($logic_not), Op::kOrReduce},
    {ID($reduce_xor), Op::kXorReduce}, {ID($reduce_xnor), Op::kXorReduce},
};

bool IsSupported(IdString type) {
    return binary_ops.count(type) || reductions.count(type) ||
           type.in(ID($not), ID($neg), ID($mul), ID($mux), ID($pmux),
                   ID($alu), ID($macc_v2));
}

template <typename Range>
auto Ordered(Range range) {
    using Object = std::decay_t<decltype(*range.begin())>;
    std::vector<Object> objects;
    for (auto* object : range)
        objects.push_back(object);
    std::sort(objects.begin(), objects.end(), [](auto* a, auto* b) {
        return std::strcmp(a->name.c_str(), b->name.c_str()) < 0;
    });
    return objects;
}

struct Observation {
    Wire* wire;
    Cell* cell;
    IdString port;
    SigSpec bits;
};

class Circuit {
public:
    explicit Circuit(Module* module) : module_(module), sigmap_(module),
        types_(module->design), package_("circuit"), builder_("circuit", &package_) {}

    bool Optimize(const xls::OptimizationPassOptions& options);

private:
    std::string Name() { return "n" + std::to_string(next_node_++); }
    void AddParameter(const SigSpec& bits);
    bool ImportBoundaries();
    std::pair<BValue, int> Source(SigBit bit);
    BValue Read(SigSpec bits);
    BValue ReadCell(Cell* cell);
    BValue ReadMacc(Cell* cell, int width);
    BValue Pad(BValue value, int width, bool sign = false);
    BValue Slice(BValue value, int offset, int width);
    BValue Concat(const std::vector<BValue>& words);
    BValue Literal(const SigSpec& bits);

    bool Unchanged(Node* node);
    SigSpec Write(Node* node);
    SigSpec Emit(Node* node);
    SigSpec WritePriority(Node* node, const SigSpec& select,
                          const std::vector<SigSpec>& cases, SigSpec fallback);
    SigSpec NewOp(IdString type, int width, const SigSpec& a,
                  std::optional<SigSpec> b = std::nullopt, bool sign = false);
    SigSpec Mux(int width, const SigSpec& a, const SigSpec& b, const SigSpec& s);
    void Reconnect(const Observation& observation, const SigSpec& bits);

    Module* module_;
    SigMap sigmap_;
    CellTypes types_;
    xls::Package package_;
    xls::FunctionBuilder builder_;
    int next_node_ = 0;
    int next_parameter_ = 0;
    std::vector<Observation> observations_;
    dict<SigBit, std::pair<BValue, int>> inputs_;
    dict<SigBit, std::pair<Cell*, int>> drivers_;
    dict<Cell*, BValue> imported_;
    dict<int64_t, SigSpec> original_signals_;
    dict<int64_t, Cell*> original_parallel_;
    dict<int64_t, std::string> original_nodes_;
    dict<Node*, bool> unchanged_;
    dict<Node*, SigSpec> written_;
    bool changed_ = false;
};

void Circuit::AddParameter(const SigSpec& bits) {
    auto value = builder_.Param("arg" + std::to_string(next_parameter_++),
                                package_.GetBitsType(GetSize(bits)));
    original_signals_[value.node()->id()] = bits;
    for (int i = 0; i < GetSize(bits); ++i)
        if (bits[i].wire)
            inputs_[bits[i]] = {value, i};
}

bool Circuit::ImportBoundaries() {
    const auto cells = Ordered(module_->cells());
    pool<SigBit> consumed;
    for (auto* cell : cells)
        for (auto& connection : cell->connections())
            if (types_.cell_input(cell->type, connection.first)) {
                auto bits = sigmap_(connection.second);
                consumed.insert(bits.begin(), bits.end());
            }

    for (auto name : module_->ports) {
        auto* wire = module_->wire(name);
        if (wire->port_input && wire->port_output)
            return false;
        auto bits = sigmap_(SigSpec(wire));
        if (wire->port_input) {
            AddParameter(bits);
        } else {
            observations_.push_back({wire, nullptr, {}, bits});
            consumed.insert(bits.begin(), bits.end());
        }
    }
    for (auto* cell : cells) {
        bool opaque = !IsSupported(cell->type) || cell->get_bool_attribute(ID::keep);
        if (cell->type == ID($alu)) {
            for (auto port : {ID::X, ID::CO})
                for (auto bit : sigmap_(cell->getPort(port)))
                    opaque |= consumed.count(bit) != 0;
        }
        if (opaque) {
            std::vector<IdString> ports;
            for (const auto& connection : cell->connections())
                ports.push_back(connection.first);
            std::sort(ports.begin(), ports.end(), [](IdString a, IdString b) {
                return std::strcmp(a.c_str(), b.c_str()) < 0;
            });
            for (auto name : ports) {
                auto bits = sigmap_(cell->getPort(name));
                if (types_.cell_output(cell->type, name) && !bits.empty())
                    AddParameter(bits);
                else if (types_.cell_input(cell->type, name))
                    observations_.push_back({nullptr, cell, name, bits});
            }
            continue;
        }

        auto bits = sigmap_(cell->getPort(ID::Y));
        for (int i = 0; i < GetSize(bits); ++i)
            if (bits[i].wire)
                drivers_[bits[i]] = {cell, i};
    }

    for (auto* wire : Ordered(module_->wires()))
        if (!wire->port_output && wire->get_bool_attribute(ID::keep))
            observations_.push_back({wire, nullptr, {}, sigmap_(SigSpec(wire))});
    return !observations_.empty();
}

BValue Circuit::Literal(const SigSpec& bits) {
    xls::BitsRope rope(GetSize(bits));
    for (auto bit : bits)
        rope.push_back(bit == State::S1);
    return builder_.Literal(rope.Build(), {}, Name());
}

BValue Circuit::Slice(BValue value, int offset, int width) {
    if (!offset && width == value.BitCountOrDie())
        return value;
    return builder_.BitSlice(value, offset, width, {}, Name());
}

BValue Circuit::Pad(BValue value, int width, bool sign) {
    if (width <= value.BitCountOrDie())
        return Slice(value, 0, width);
    return sign ? builder_.SignExtend(value, width, {}, Name())
                : builder_.ZeroExtend(value, width, {}, Name());
}

BValue Circuit::Concat(const std::vector<BValue>& words) {
    if (words.size() == 1)
        return words.front();
    return builder_.Concat(words, {}, Name());
}

std::pair<BValue, int> Circuit::Source(SigBit bit) {
    auto input = inputs_.find(bit);
    if (input != inputs_.end())
        return input->second;
    auto driver = drivers_.find(bit);
    if (driver == drivers_.end())
        log_cmd_error("XLS: wire bit %s has no input or supported driver.\n", log_signal(bit));
    auto [cell, offset] = driver->second;
    return {ReadCell(cell), offset};
}

BValue Circuit::Read(SigSpec bits) {
    bits = sigmap_(bits);
    std::vector<BValue> pieces;
    for (int i = 0; i < GetSize(bits);) {
        int j = i + 1;
        if (!bits[i].wire) {
            while (j < GetSize(bits) && !bits[j].wire)
                ++j;
            pieces.push_back(Literal(bits.extract(i, j - i)));
        } else {
            auto [source, offset] = Source(bits[i]);
            while (j < GetSize(bits) && bits[j].wire &&
                   Source(bits[j]) == std::make_pair(source, offset + j - i))
                ++j;
            pieces.push_back(Slice(source, offset, j - i));
        }
        i = j;
    }
    std::reverse(pieces.begin(), pieces.end());
    return Concat(pieces);
}

BValue Circuit::ReadMacc(Cell* cell, int width) {
    Macc macc;
    macc.from_cell(cell);
    std::vector<std::pair<BValue, bool>> terms;
    for (const auto& term : macc.terms) {
        auto a = Read(term.in_a);
        if (term.in_b.empty()) {
            terms.emplace_back(Pad(a, width, term.is_signed), term.do_subtract);
        } else {
            auto b = Read(term.in_b);
            auto op = term.is_signed ? Op::kSMul : Op::kUMul;
            terms.emplace_back(builder_.AddArithOp(op, a, b, width, {}, Name()),
                               term.do_subtract);
        }
    }

    if (terms.empty())
        return Literal(SigSpec(State::S0, width));
    auto result = terms.front().first;
    if (terms.front().second)
        result = builder_.Negate(result, {}, Name());
    for (size_t i = 1; i < terms.size(); ++i) {
        auto [term, negate] = terms[i];
        result = builder_.AddBinOp(negate ? Op::kSub : Op::kAdd,
                                  result, term, {}, Name());
    }
    return result;
}

BValue Circuit::ReadCell(Cell* cell) {
    auto prior = imported_.find(cell);
    if (prior != imported_.end())
        return prior->second;

    int width = GetSize(cell->getPort(ID::Y));
    auto type = cell->type;
    BValue value;
    if (type == ID($macc_v2)) {
        value = ReadMacc(cell, width);
    } else {
        auto a = Read(cell->getPort(ID::A));
        if (type.in(ID($mux), ID($pmux))) {
            auto sel = Read(cell->getPort(ID::S));
            auto bits = cell->getPort(ID::B);
            if (type == ID($mux)) {
                auto b = Read(bits);
                value = builder_.Select(sel, {a, b}, std::nullopt, {}, Name());
            } else {
                std::vector<BValue> cases;
                for (int offset = 0; offset < GetSize(bits); offset += width)
                    cases.push_back(Read(bits.extract(offset, width)));
                value = builder_.PrioritySelect(sel, cases, a, {}, Name());
                original_parallel_[value.node()->id()] = cell;
            }
        } else if (type == ID($mul)) {
            auto b = Read(cell->getPort(ID::B));
            auto op = cell->getParam(ID::A_SIGNED).as_bool() &&
                      cell->getParam(ID::B_SIGNED).as_bool() ? Op::kSMul : Op::kUMul;
            value = builder_.AddArithOp(op, a, b, width, {}, Name());
        } else if (type == ID($alu)) {
            auto b = Read(cell->getPort(ID::B));
            bool sign = cell->getParam(ID::A_SIGNED).as_bool() &&
                        cell->getParam(ID::B_SIGNED).as_bool();
            a = Pad(a, width, sign);
            b = Pad(b, width, sign);
            const auto ci_bits = sigmap_(cell->getPort(ID::CI));
            const auto bi_bits = sigmap_(cell->getPort(ID::BI));
            auto ci = Read(ci_bits);
            auto bi = Read(bi_bits);
            if (ci_bits == bi_bits && bi_bits.is_fully_def()) {
                auto op = bi_bits.as_bool() ? Op::kSub : Op::kAdd;
                value = builder_.AddBinOp(op, a, b, {}, Name());
            } else {
                auto inverted = builder_.Not(b, {}, Name());
                auto masked = builder_.Select(bi, {b, inverted}, std::nullopt, {}, Name());
                auto partial = builder_.Add(a, masked, {}, Name());
                auto carry = Pad(ci, width);
                value = builder_.Add(partial, carry, {}, Name());
            }
        } else if (binary_ops.count(type)) {
            auto b = Read(cell->getPort(ID::B));
            auto op = binary_ops.at(type);
            bool sign = cell->getParam(ID::A_SIGNED).as_bool() &&
                        cell->getParam(ID::B_SIGNED).as_bool();
            bool compare = type.in(ID($eq), ID($ne), ID($lt), ID($le), ID($gt), ID($ge));
            int operand_width = compare ? std::max(a.BitCountOrDie(), b.BitCountOrDie()) : width;
            a = Pad(a, operand_width, sign);
            b = Pad(b, operand_width, sign);
            if (compare) {
                if (sign) {
                    if (op == Op::kULt) op = Op::kSLt;
                    if (op == Op::kULe) op = Op::kSLe;
                    if (op == Op::kUGt) op = Op::kSGt;
                    if (op == Op::kUGe) op = Op::kSGe;
                }
                value = builder_.AddCompareOp(op, a, b, {}, Name());
            } else if (type.in(ID($add), ID($sub))) {
                value = builder_.AddBinOp(op, a, b, {}, Name());
            } else {
                value = builder_.AddNaryOp(op, {a, b}, {}, Name());
            }
            if (type == ID($xnor))
                value = builder_.Not(value, {}, Name());
            value = Pad(value, width);
        } else if (reductions.count(type)) {
            value = builder_.AddBitwiseReductionOp(reductions.at(type), a, {}, Name());
            if (type.in(ID($logic_not), ID($reduce_xnor)))
                value = builder_.Not(value, {}, Name());
            value = Pad(value, width);
        } else {
            a = Pad(a, width, cell->getParam(ID::A_SIGNED).as_bool());
            value = builder_.AddUnOp(type == ID($neg) ? Op::kNeg : Op::kNot, a, {}, Name());
        }
    }

    imported_[cell] = value;
    original_signals_.emplace(value.node()->id(), sigmap_(cell->getPort(ID::Y)));
    return value;
}

bool Circuit::Unchanged(Node* node) {
    auto cached = unchanged_.find(node);
    if (cached != unchanged_.end())
        return cached->second;
    auto original = original_nodes_.find(node->id());
    bool same = original != original_nodes_.end() && original->second == node->ToString() &&
        std::all_of(node->operands().begin(), node->operands().end(),
                    [this](Node* operand) { return Unchanged(operand); });
    unchanged_.emplace(node, same);
    return same;
}

SigSpec Circuit::NewOp(IdString type, int width, const SigSpec& a,
                       std::optional<SigSpec> b, bool sign) {
    auto* y = module_->addWire(NEW_ID, width);
    auto* cell = module_->addCell(NEW_ID, type);
    cell->setPort(ID::A, a);
    cell->setPort(ID::Y, y);
    cell->setParam(ID::A_WIDTH, GetSize(a));
    cell->setParam(ID::A_SIGNED, sign);
    cell->setParam(ID::Y_WIDTH, width);
    if (b) {
        cell->setPort(ID::B, *b);
        cell->setParam(ID::B_WIDTH, GetSize(*b));
        cell->setParam(ID::B_SIGNED, sign);
    }
    return y;
}

SigSpec Circuit::Mux(int width, const SigSpec& a, const SigSpec& b, const SigSpec& s) {
    auto* y = module_->addWire(NEW_ID, width);
    module_->addMux(NEW_ID, a, b, s, y);
    return y;
}

SigSpec Circuit::WritePriority(Node* node, const SigSpec& select,
                               const std::vector<SigSpec>& cases, SigSpec fallback) {
    auto original = original_parallel_.find(node->id());
    if (original != original_parallel_.end()) {
        auto* cell = original->second;
        if (sigmap_(cell->getPort(ID::S)) == select && GetSize(select) == GetSize(cases)) {
            SigSpec data;
            for (const auto& arm : cases)
                data.append(arm);
            if (sigmap_(cell->getPort(ID::A)) != fallback || sigmap_(cell->getPort(ID::B)) != data) {
                cell->setPort(ID::A, fallback);
                cell->setPort(ID::B, data);
                changed_ = true;
                log("XLS preserved parallel selector %s.\n", log_id(cell));
            }
            return sigmap_(cell->getPort(ID::Y));
        }
    }

    const int width = node->GetType()->GetFlatBitCount();
    for (int i = GetSize(cases) - 1; i >= 0; --i)
        fallback = Mux(width, fallback, cases[i], select[i]);
    return fallback;
}

SigSpec Circuit::Write(Node* node) {
    auto current = written_.find(node);
    if (current != written_.end())
        return current->second;
    auto original = original_signals_.find(node->id());
    SigSpec result = original != original_signals_.end() && Unchanged(node)
        ? original->second : Emit(node);
    written_.emplace(node, result);
    return result;
}

SigSpec Circuit::Emit(Node* node) {
    const int width = node->GetType()->GetFlatBitCount();
    auto operand = [&](int i) { return Write(node->operand(i)); };
    switch (node->op()) {
        case Op::kLiteral: {
            const auto& bits = node->As<xls::Literal>()->value().bits();
            SigSpec result;
            for (int i = 0; i < width; ++i)
                result.append(bits.Get(i) ? State::S1 : State::S0);
            return result;
        }
        case Op::kConcat: {
            SigSpec result;
            for (int i = node->operand_count() - 1; i >= 0; --i)
                result.append(operand(i));
            return result;
        }
        case Op::kBitSlice:
            return operand(0).extract(node->As<xls::BitSlice>()->start(), width);
        case Op::kIdentity:
            return operand(0);
        case Op::kZeroExt:
        case Op::kSignExt: {
            auto result = operand(0);
            result.extend_u0(width, node->op() == Op::kSignExt);
            return result;
        }
        case Op::kPrioritySel: {
            auto* sel = node->As<xls::PrioritySelect>();
            auto control = Write(sel->selector());
            std::vector<SigSpec> cases;
            for (auto* arm : sel->cases())
                cases.push_back(Write(arm));
            return WritePriority(node, control, cases, Write(sel->default_value()));
        }
        case Op::kSel: {
            auto* sel = node->As<xls::Select>();
            auto control = Write(sel->selector());
            std::vector<SigSpec> cases;
            for (auto* arm : sel->cases())
                cases.push_back(Write(arm));
            if (GetSize(control) == 1 && cases.size() == 2)
                return Mux(width, cases[0], cases[1], control);
            auto result = sel->default_value() ? Write(*sel->default_value()) : cases.front();
            for (int i = 0; i < GetSize(cases); ++i) {
                auto when = NewOp(ID($eq), 1, control, Const(i, GetSize(control)));
                result = Mux(width, result, cases[i], when);
            }
            return result;
        }
        case Op::kOneHotSel: {
            auto* sel = node->As<xls::OneHotSelect>();
            auto control = Write(sel->selector());
            SigSpec result(State::S0, width);
            for (int i = 0; i < GetSize(sel->cases()); ++i) {
                auto arm = NewOp(ID($and), width, SigSpec(control[i], width),
                                 Write(sel->get_case(i)));
                result = NewOp(ID($or), width, result, arm);
            }
            return result;
        }
        case Op::kGate:
            return Mux(width, SigSpec(State::S0, width), operand(1), operand(0));
        case Op::kAnd:
        case Op::kNand:
        case Op::kOr:
        case Op::kNor:
        case Op::kXor: {
            auto op = node->op();
            auto type = op == Op::kXor ? ID($xor) :
                        (op == Op::kAnd || op == Op::kNand) ? ID($and) : ID($or);
            auto result = operand(0);
            for (int i = 1; i < node->operand_count(); ++i)
                result = NewOp(type, width, result, operand(i));
            return (op == Op::kNand || op == Op::kNor) ? NewOp(ID($not), width, result) : result;
        }
        default:
            break;
    }

    IdString type;
    bool sign = false;
    switch (node->op()) {
        case Op::kAdd: type = ID($add); break;
        case Op::kSub: type = ID($sub); break;
        case Op::kSMul: sign = true; [[fallthrough]];
        case Op::kUMul: type = ID($mul); break;
        case Op::kEq: type = ID($eq); break;
        case Op::kNe: type = ID($ne); break;
        case Op::kSLt: sign = true; [[fallthrough]];
        case Op::kULt: type = ID($lt); break;
        case Op::kSLe: sign = true; [[fallthrough]];
        case Op::kULe: type = ID($le); break;
        case Op::kSGt: sign = true; [[fallthrough]];
        case Op::kUGt: type = ID($gt); break;
        case Op::kSGe: sign = true; [[fallthrough]];
        case Op::kUGe: type = ID($ge); break;
        case Op::kNeg: type = ID($neg); break;
        case Op::kNot: type = ID($not); break;
        case Op::kAndReduce: type = ID($reduce_and); break;
        case Op::kOrReduce: type = ID($reduce_or); break;
        case Op::kXorReduce: type = ID($reduce_xor); break;
        default:
            log_cmd_error("XLS: cannot write RTLIL for %s.\n", node->ToString().c_str());
    }

    auto a = operand(0);
    return NewOp(type, width, a, node->operand_count() == 2 ?
                 std::optional<SigSpec>(operand(1)) : std::nullopt, sign);
}

void Circuit::Reconnect(const Observation& observation, const SigSpec& bits) {
    if (bits == observation.bits)
        return;
    changed_ = true;
    if (observation.cell) {
        observation.cell->setPort(observation.port, bits);
        return;
    }

    // Keep the old driver's internal wire available to other original users.
    auto* old = observation.wire;
    auto name = old->name;
    module_->rename(old, NEW_ID);
    auto* replacement = module_->addWire(name, old);
    old->port_id = 0;
    old->port_output = false;
    old->attributes.erase(ID::keep);
    module_->connect(replacement, bits);
}

bool Circuit::Optimize(const xls::OptimizationPassOptions& options) {
    if (!ImportBoundaries())
        return false;
    std::vector<BValue> outputs;
    for (const auto& observation : observations_)
        outputs.push_back(Read(observation.bits));
    auto packed = Concat(outputs);
    auto result = builder_.BuildWithReturnValue(builder_.Identity(packed, {}, Name()));
    if (!result.ok())
        log_cmd_error("XLS: %s\n", result.status().ToString().c_str());
    auto* function = *result;
    bool has_select = false;
    for (auto* node : function->nodes()) {
        has_select |= node->OpIn({Op::kSel, Op::kPrioritySel});
        original_nodes_.emplace(node->id(), node->ToString());
    }
    if (!has_select)
        return false;
    auto status = package_.SetTop(function);
    if (!status.ok())
        log_cmd_error("XLS: %s\n", status.ToString().c_str());
    xls::OptimizationCompoundPass pipeline("xls_share", "XLS sharing");
    pipeline.Add<xls::SelectLiftingPass>();
    pipeline.Add<xls::DeadCodeEliminationPass>();
    pipeline.Add<xls::ResourceSharingPass>();
    pipeline.Add<xls::DeadCodeEliminationPass>();
    pipeline.AddWeakInvariantChecker<xls::VerifierChecker>();
    xls::OptimizationContext context;
    xls::PassResults results;
    auto optimized = pipeline.Run(&package_, options, &results, context);
    if (!optimized.ok())
        log_cmd_error("XLS: %s\n", optimized.status().ToString().c_str());

    auto* output = function->return_value();
    if (Unchanged(output))
        return false;
    auto bits = Write(output);
    int offset = 0;
    for (auto it = observations_.rbegin(); it != observations_.rend(); ++it) {
        int width = GetSize(it->bits);
        Reconnect(*it, bits.extract(offset, width));
        offset += width;
    }
    if (changed_)
        module_->fixup_ports();
    return changed_;
}
} // namespace

bool OptimizeModule(Yosys::RTLIL::Module* module, const xls::OptimizationPassOptions& options) {
    return Circuit(module).Optimize(options);
}
} // namespace datapath_xls
