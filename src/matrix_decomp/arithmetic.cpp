#include "matrix_decomp.h"

#include "kernel/sigtools.h"
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <tuple>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

struct Shape {
    int width;
    bool sign;
};

struct Word {
    SigSpec bits;
    bool sign;

    Shape shape() const { return {GetSize(bits), sign}; }
};

static SigSpec extend(SigSpec bits, int width, bool sign)
{
    bits.extend_u0(width, sign);
    return bits;
}

static int minimum_width(const SigSpec &bits, bool sign)
{
    int width = GetSize(bits);
    while (width > 1 && bits[width - 1] == (sign ? bits[width - 2] : SigBit(State::S0)))
        --width;
    return width;
}

static Word compact(const SigSpec &residue)
{
    bool sign = residue.back() != State::S0 &&
                minimum_width(residue, true) < GetSize(residue);
    return {residue.extract(0, minimum_width(residue, sign)), sign};
}

static int signed_width(Shape value, bool sign, int modulus)
{
    return std::min(modulus, value.width + (sign && !value.sign));
}

static Word as_sign(Word value, bool sign, int modulus)
{
    return {extend(value.bits, signed_width(value.shape(), sign, modulus), value.sign), sign};
}

using Sum = std::tuple<IdString, SigSpec, SigSpec>;
using ExistingSums = dict<Sum, std::vector<std::pair<Cell *, Word>>>;

static Sum sum_key(IdString op, SigSpec a, SigSpec b)
{
    if (op == ID($add) && b < a)
        std::swap(a, b);
    return {op, std::move(a), std::move(b)};
}

static Shape sum_shape(const Sum &sum, int width)
{
    const auto &[op, a, b] = sum;
    auto av = compact(a).shape(), bv = compact(b).shape();
    bool sign = av.sign || bv.sign;
    int size = std::min(width, 1 + std::max(signed_width(av, sign, width),
                                           signed_width(bv, sign, width)));
    return {size, size < width && (sign || op == ID($sub))};
}

static Shape mux_shape(Shape a, Shape b, int width)
{
    bool sign = a.sign || b.sign;
    int size = std::max(signed_width(a, sign, width), signed_width(b, sign, width));
    return {size, size < width && sign};
}

// Word cost counts contributing partial-product positions and bit slices.
// It is a local ranking before any Liberty technology mapping.
static int64_t multiply_cost(Shape a, Shape b, int width)
{
    bool sign = a.sign || b.sign;
    int a_width = signed_width(a, sign, width);
    int b_width = signed_width(b, sign, width);
    int64_t cost = 0;
    for (int i = 0; i < a_width; ++i)
        cost += std::min(b_width, width - i);
    return cost;
}

struct Network {
    SigMap map;
    dict<SigBit, pool<Cell *>> drivers, users;
    dict<Cell *, pool<SigBit>> inputs;
    pool<SigBit> ports_in, observable;
    dict<Cell *, bool> defined_cache;
    dict<Cell *, pool<Cell *>> rewritten_inputs;
    dict<SigSpec, std::vector<Cell *>> muxes;
    std::vector<Cell *> sums;
    dict<int, ExistingSums> sums_at_width;

    explicit Network(Module *module) : map(module)
    {
        for (auto wire : module->wires()) {
            bool visible = wire->port_output || wire->get_bool_attribute(ID::keep);
            if (!wire->port_input && !visible)
                continue;
            for (auto bit : map(wire)) {
                if (wire->port_input)
                    ports_in.insert(bit);
                if (visible)
                    observable.insert(bit);
            }
        }

        for (auto cell : module->cells()) {
            if (cell->type.in(ID($add), ID($sub)))
                sums.push_back(cell);
            if (cell->type == ID($mux))
                muxes[map(cell->getPort(ID::S))].push_back(cell);

            bool known = cell->known();
            for (const auto &[port, signal] : cell->connections()) {
                bool reads = !known || cell->input(port);
                bool writes = !known || cell->output(port);
                for (auto bit : map(signal)) {
                    if (reads)
                        inputs[cell].insert(bit);
                    if (reads && bit.wire)
                        users[bit].insert(cell);
                    if (writes && bit.wire)
                        drivers[bit].insert(cell);
                }
            }
        }
    }

    Cell *driver(SigBit bit) const
    {
        auto found = drivers.find(bit);
        if (found == drivers.end() || GetSize(found->second) != 1 || ports_in.count(bit))
            return nullptr;
        return *found->second.begin();
    }

    bool unambiguous_output(Cell *cell, const SigSpec &bits) const
    {
        pool<SigBit> seen;
        for (auto bit : bits)
            if (driver(bit) != cell || !seen.insert(bit).second)
                return false;
        return true;
    }

    bool defined_inputs(Cell *cell)
    {
        const auto found = inputs.find(cell);
        return found == inputs.end() ||
               std::all_of(found->second.begin(), found->second.end(),
                           [&](SigBit operand) { return defined(operand); });
    }

    bool defined(SigBit bit)
    {
        if (!bit.wire)
            return bit == State::S0 || bit == State::S1;
        if (ports_in.count(bit))
            return true;
        auto cell = driver(bit);
        // These operators are total on defined operands.
        if (!cell || !cell->type.in(ID($mux), ID($add), ID($sub), ID($mul),
                ID($eq), ID($ne), ID($lt), ID($le), ID($gt), ID($ge),
                ID($logic_not), ID($logic_and), ID($logic_or),
                ID($and), ID($or), ID($xor), ID($xnor), ID($not),
                ID($reduce_and), ID($reduce_or), ID($reduce_xor), ID($reduce_xnor), ID($reduce_bool)))
            return false;
        auto [entry, inserted] = defined_cache.emplace(cell, false);
        if (!inserted)
            return entry->second;
        bool result = defined_inputs(cell);
        return defined_cache[cell] = result;
    }

    void add_drivers(pool<Cell *> &found, SigBit bit) const
    {
        auto it = drivers.find(bit);
        if (it != drivers.end())
            found.insert(it->second.begin(), it->second.end());
    }

    bool depends_on(Cell *root, pool<Cell *> frontier) const
    {
        std::vector<Cell *> pending(frontier.begin(), frontier.end());
        while (!pending.empty()) {
            auto cell = pending.back();
            pending.pop_back();
            if (cell == root)
                return true;

            auto enqueue = [&](Cell *source) {
                if (frontier.insert(source).second)
                    pending.push_back(source);
            };
            auto rewritten = rewritten_inputs.find(cell);
            if (rewritten != rewritten_inputs.end()) {
                for (auto source : rewritten->second)
                    enqueue(source);
            } else {
                auto found = inputs.find(cell);
                if (found != inputs.end())
                    for (auto bit : found->second) {
                        auto sources = drivers.find(bit);
                        if (sources != drivers.end())
                            for (auto source : sources->second)
                                enqueue(source);
                    }
            }
        }
        return false;
    }

    bool depends_on(Cell *root, const SigSpec &signal) const
    {
        pool<Cell *> sources;
        for (auto bit : signal)
            add_drivers(sources, bit);
        return depends_on(root, std::move(sources));
    }

    static bool signed_pair(Cell *cell)
    {
        return cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool();
    }

    Shape full_shape(Cell *cell) const
    {
        bool sign = signed_pair(cell);
        int a = minimum_width(map(cell->getPort(ID::A)), sign);
        int b = minimum_width(map(cell->getPort(ID::B)), sign);
        if (cell->type == ID($mul))
            return {a + b, sign};
        return {1 + std::max(a, b), sign || cell->type == ID($sub)};
    }

    SigSpec operand(Cell *cell, IdString port, int width) const
    {
        return extend(map(cell->getPort(port)), width, signed_pair(cell));
    }

    Sum key(Cell *cell, int width) const
    {
        return sum_key(cell->type, operand(cell, ID::A, width), operand(cell, ID::B, width));
    }

    // Low bits already lie in Z/(2^width). For an extension to cross this
    // boundary, the retained prefix must represent the exact integer result.
    bool represents(Cell *cell, const SigSpec &residue) const
    {
        auto y = map(cell->getPort(ID::Y));
        int limit = std::min(GetSize(y), GetSize(residue));
        int prefix = 0;
        while (prefix < limit && y[prefix] == residue[prefix])
            ++prefix;
        if (!unambiguous_output(cell, y.extract(0, prefix)))
            return false;
        if (prefix == GetSize(residue))
            return true;
        auto full = full_shape(cell);
        if (prefix < full.width)
            return false;
        return extend(y.extract(0, prefix), GetSize(residue), full.sign) == residue;
    }

    const ExistingSums &sum_index(int width)
    {
        auto [entry, inserted] = sums_at_width.emplace(width, ExistingSums{});
        if (!inserted)
            return entry->second;
        for (auto cell : sums) {
            auto y = map(cell->getPort(ID::Y));
            if (!unambiguous_output(cell, y))
                continue;
            if (GetSize(y) < width) {
                auto full = full_shape(cell);
                if (GetSize(y) < full.width)
                    continue;
                y.extend_u0(width, full.sign);
            }
            entry->second[key(cell, width)].emplace_back(cell, compact(extend(y, width, false)));
        }
        return entry->second;
    }
};

struct Factor {
    SigSpec common;
    Sum residual;
    pool<Cell *> prior;
};

struct Plan {
    Cell *root;
    SigSpec factor, select;
    std::optional<Word> shared;
    std::array<Sum, 2> sums;
    std::array<std::optional<Word>, 2> reused;
    pool<Cell *> closure, dead, retains;
    int64_t gain = 0;
    int removed_muls = 0;
};

struct FactorSearch {
    Network net;
    int matched = 0, conditional = 0, shared = 0, precision = 0;
    int unknown_select = 0, unknown_data = 0, unknown_reuse = 0;
    int dependency = 0, unprofitable = 0, external_use = 0, conflict = 0;
    std::vector<Plan> offers, joint_offers;

    explicit FactorSearch(Module *module) : net(module) {}

    std::vector<Factor> factors(Cell *sum, int width)
    {
        auto a = net.operand(sum, ID::A, width), b = net.operand(sum, ID::B, width);
        auto p = net.driver(a[0]), q = net.driver(b[0]);
        if (!p || !q || p->type != ID($mul) || q->type != ID($mul))
            return {};
        if (!net.represents(p, a) || !net.represents(q, b)) {
            ++precision;
            return {};
        }
        // The residue identity is over defined values. SAT and simulation can
        // propagate undefined bits from original ports above the residue width.
        if (!net.defined_inputs(sum)) {
            ++unknown_data;
            return {};
        }
        std::array<SigSpec, 2> p_args{net.operand(p, ID::A, width), net.operand(p, ID::B, width)};
        std::array<SigSpec, 2> q_args{net.operand(q, ID::A, width), net.operand(q, ID::B, width)};

        std::vector<Factor> choices;
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j)
                if (p_args[i] == q_args[j])
                    choices.push_back({p_args[i], sum_key(sum->type, p_args[1-i], q_args[1-j]),
                                       {sum, p, q}});
        return choices;
    }

    std::optional<Word> reusable_sum(Cell *root, const Sum &sum, int width)
    {
        const auto &index = net.sum_index(width);
        auto group = index.find(sum);
        if (group != index.end())
            for (const auto &[source, word] : group->second) {
                if (!net.defined_inputs(source)) {
                    ++unknown_reuse;
                    continue;
                }
                if (!net.depends_on(root, word.bits))
                    return word;
                ++dependency;
            }
        return {};
    }

    std::optional<Word> reusable_mux(const Plan &plan, int width)
    {
        for (auto cell : net.muxes.at(plan.select)) {
            auto y = net.map(cell->getPort(ID::Y));
            if (cell == plan.root || !net.unambiguous_output(cell, y))
                continue;
            for (bool sign : {false, true}) {
                std::array<Cell *, 2> sources;
                bool match = true;
                for (int arm = 0; arm < 2 && match; ++arm) {
                    auto branch = extend(net.map(cell->getPort(arm ? ID::B : ID::A)), width, sign);
                    auto source = net.driver(branch[0]);
                    sources[arm] = source;
                    match = source && source->type.in(ID($add), ID($sub)) &&
                            net.key(source, width) == plan.sums[arm] && net.represents(source, branch);
                }
                if (!match)
                    continue;
                if (!net.defined_inputs(sources[0]) || !net.defined_inputs(sources[1])) {
                    ++unknown_reuse;
                    continue;
                }
                auto word = compact(extend(y, width, sign));
                if (!net.depends_on(plan.root, word.bits))
                    return word;
                ++dependency;
            }
        }
        return {};
    }

    int64_t old_cost(Cell *cell)
    {
        int width = GetSize(cell->getPort(ID::Y));
        if (cell->type == ID($mul))
            return multiply_cost(compact(net.operand(cell, ID::A, width)).shape(),
                                 compact(net.operand(cell, ID::B, width)).shape(), width);
        return width;
    }

    bool unused(Cell *cell, const pool<Cell *> &dead, const pool<SigBit> &retained)
    {
        if (cell->get_bool_attribute(ID::keep))
            return false;
        for (auto bit : net.map(cell->getPort(ID::Y))) {
            if (net.driver(bit) != cell || net.observable.count(bit) || retained.count(bit))
                return false;
            auto users = net.users.find(bit);
            if (users != net.users.end() &&
                std::any_of(users->second.begin(), users->second.end(),
                            [&](Cell *user) { return !dead.count(user); }))
                return false;
        }
        return true;
    }

    void evaluate(Plan plan)
    {
        ++matched;
        int width = GetSize(plan.root->getPort(ID::Y));
        const bool mux = !plan.select.empty();
        if (mux)
            plan.shared = reusable_mux(plan, width);

        std::vector<SigSpec> signals{plan.factor};
        int64_t cost = 0;
        Shape shape[2];
        if (plan.shared) {
            signals.push_back(plan.shared->bits);
            shape[0] = plan.shared->shape();
        } else {
            if (mux)
                signals.push_back(plan.select);
            for (int i = 0; i < (mux ? 2 : 1); ++i) {
                if (i && plan.sums[0] == plan.sums[1]) {
                    shape[i] = shape[0];
                    continue;
                }
                plan.reused[i] = reusable_sum(plan.root, plan.sums[i], width);
                if (plan.reused[i]) {
                    signals.push_back(plan.reused[i]->bits);
                    shape[i] = plan.reused[i]->shape();
                } else {
                    const auto &[op, a, b] = plan.sums[i];
                    signals.insert(signals.end(), {a, b});
                    shape[i] = sum_shape(plan.sums[i], width);
                    cost += shape[i].width;
                }
            }
            if (mux && plan.sums[0] != plan.sums[1]) {
                shape[0] = mux_shape(shape[0], shape[1], width);
                cost += shape[0].width;
            }
        }
        cost += multiply_cost(compact(plan.factor).shape(), shape[0], width);

        pool<SigBit> retained;
        for (const auto &signal : signals)
            for (auto bit : signal) {
                retained.insert(bit);
                net.add_drivers(plan.retains, bit);
            }
        if (net.depends_on(plan.root, plan.retains)) {
            ++dependency;
            return;
        }

        plan.dead.insert(plan.root);
        int previous;
        do {
            previous = GetSize(plan.dead);
            for (auto cell : plan.closure)
                if (!plan.dead.count(cell) && unused(cell, plan.dead, retained))
                    plan.dead.insert(cell);
        } while (previous != GetSize(plan.dead));

        plan.gain = -cost;
        for (auto cell : plan.dead) {
            plan.gain += old_cost(cell);
            plan.removed_muls += cell->type == ID($mul);
        }
        if (plan.gain > 0) {
            offers.push_back(std::move(plan));
            return;
        }
        ++unprofitable;
        for (auto cell : plan.closure)
            if (cell->type == ID($mul) && !plan.dead.count(cell) && !unused(cell, plan.dead, {})) {
                ++external_use;
                joint_offers.push_back(std::move(plan));
                break;
            }
    }

    void plain(Cell *root, int width)
    {
        for (auto &choice : factors(root, width)) {
            Plan plan{};
            plan.root = root;
            plan.factor = choice.common;
            plan.sums[0] = choice.residual;
            plan.closure = std::move(choice.prior);
            evaluate(std::move(plan));
        }
    }

    void muxed(Cell *root, int width)
    {
        std::array<Cell *, 2> branches;
        for (int i = 0; i < 2; ++i) {
            auto arm = net.map(root->getPort(i ? ID::B : ID::A));
            auto branch = net.driver(arm[0]);
            if (!branch || !branch->type.in(ID($add), ID($sub)) || !net.represents(branch, arm))
                return;
            branches[i] = branch;
        }
        auto lows = factors(branches[0], width), highs = factors(branches[1], width);
        auto select = net.map(root->getPort(ID::S));
        for (const auto &low : lows)
            for (const auto &high : highs) {
                if (low.common != high.common)
                    continue;
                if (!net.defined(select[0])) {
                    ++unknown_select;
                    continue;
                }
                Plan plan{};
                plan.root = root;
                plan.factor = low.common;
                plan.select = select;
                plan.sums = {low.residual, high.residual};
                plan.closure = low.prior;
                plan.closure.insert(high.prior.begin(), high.prior.end());
                evaluate(std::move(plan));
            }
    }
    void discover(Module *module)
    {
        for (auto cell : module->cells()) {
            if (!cell->type.in(ID($add), ID($sub), ID($mux)) || cell->get_bool_attribute(ID::keep))
                continue;
            auto y = net.map(cell->getPort(ID::Y));
            if (!net.unambiguous_output(cell, y))
                continue;
            if (cell->type == ID($mux))
                muxed(cell, GetSize(y));
            else
                plain(cell, GetSize(y));
        }
    }
};

static Word emit_sum(Module *module, const Sum &sum, int width, const std::string &stem)
{
    const auto &[op, a, b] = sum;
    auto av = compact(a), bv = compact(b);
    bool sign = av.sign || bv.sign;
    auto shape = sum_shape(sum, width);
    auto y = module->addWire(module->uniquify(stem + "$y"), shape.width);
    auto name = module->uniquify(stem);
    if (op == ID($add))
        module->addAdd(name, as_sign(av, sign, width).bits, as_sign(bv, sign, width).bits, y, sign);
    else
        module->addSub(name, as_sign(av, sign, width).bits, as_sign(bv, sign, width).bits, y, sign);
    return {y, shape.sign};
}

using Mux = std::tuple<SigSpec, SigSpec, SigSpec>;

struct Materializer {
    Module *module;
    dict<Sum, Word> sums;
    dict<Mux, SigSpec> muxes;

    int64_t apply(const Plan &plan)
    {
        auto y = plan.root->getPort(ID::Y);
        int width = GetSize(y);
        const std::string stem = "$matrix_factor$" + plan.root->name.str();
        int64_t saved = 0;
        auto value = [&](int arm) {
            if (plan.reused[arm])
                return *plan.reused[arm];
            const auto &sum = plan.sums[arm];
            auto cached = sums.find(sum);
            if (cached != sums.end()) {
                saved += GetSize(cached->second.bits);
                return cached->second;
            }
            auto made = emit_sum(module, sum, width, stem + "$sum" + std::to_string(arm));
            sums.emplace(sum, made);
            return made;
        };

        auto residual = plan.shared ? *plan.shared : value(0);
        if (!plan.shared && !plan.select.empty() && plan.sums[0] != plan.sums[1]) {
            auto high = value(1);
            auto shape = mux_shape(residual.shape(), high.shape(), width);
            auto low_bits = extend(residual.bits, shape.width, residual.sign);
            auto high_bits = extend(high.bits, shape.width, high.sign);
            Mux key{plan.select, low_bits, high_bits};
            auto cached = muxes.find(key);
            if (cached != muxes.end()) {
                residual = {cached->second, shape.sign};
                saved += shape.width;
            } else {
                SigSpec out = module->addWire(module->uniquify(stem + "$select$y"), shape.width);
                module->addMux(module->uniquify(stem + "$select"), low_bits, high_bits, plan.select, out);
                muxes.emplace(std::move(key), out);
                residual = {out, shape.sign};
            }
        }

        auto factor = compact(plan.factor);
        bool sign = factor.sign || residual.sign;
        auto replacement = module->addMul(module->uniquify(stem + "$product"),
                                          as_sign(factor, sign, width).bits,
                                          as_sign(residual, sign, width).bits, y, sign);
        replacement->attributes = plan.root->attributes;
        module->remove(plan.root);
        return saved;
    }
};

static bool intersects(const pool<Cell *> &a, const pool<Cell *> &b)
{
    return std::any_of(a.begin(), a.end(), [&](Cell *cell) { return b.count(cell); });
}

// Trials keep the parent design for cell directions and edit only a detached module clone.
static std::unique_ptr<Module> trial_module(Module *module)
{
    auto clone = std::unique_ptr<Module>(module->clone());
    clone->design = module->design;
    return clone;
}

static SigSpec remap(const SigSpec &signal, Module *module)
{
    SigSpec mapped;
    for (SigBit bit : signal) {
        if (bit.wire)
            bit.wire = module->wire(bit.wire->name);
        mapped.append(bit);
    }
    return mapped;
}

static bool reused_value(const Plan &plan)
{
    return plan.shared || plan.reused[0] || plan.reused[1];
}

static void apply_trial_plan(Module *clone, const Plan &original)
{
    Plan plan{};
    plan.root = clone->cell(original.root->name);
    plan.factor = remap(original.factor, clone);
    plan.select = remap(original.select, clone);
    if (original.shared)
        plan.shared = Word{remap(original.shared->bits, clone), original.shared->sign};
    for (int arm = 0; arm < (plan.select.empty() ? 1 : 2); ++arm) {
        const auto &[op, a, b] = original.sums[arm];
        plan.sums[arm] = {op, remap(a, clone), remap(b, clone)};
        if (original.reused[arm]) {
            auto word = *original.reused[arm];
            plan.reused[arm] = Word{remap(word.bits, clone), word.sign};
        }
    }
    Materializer materialize{clone, {}, {}};
    materialize.apply(plan);
    for (auto cell : original.dead)
        if (cell != original.root)
            clone->remove(clone->cell(cell->name));
}

struct JointSearch {
    int trials = 0, accepted = 0, no_binding = 0, cost_reject = 0;
    int64_t gain = 0;

    const Plan *choose(Module *module, const std::vector<Plan> &offers)
    {
        auto baseline = trial_module(module);
        matrix_bind(baseline.get(), true);
        int64_t before = matrix_word_cost(baseline.get());
        int64_t best_cost = before;
        const Plan *winner = nullptr;
        for (const auto &plan : offers) {
            ++trials;
            auto trial = trial_module(module);
            apply_trial_plan(trial.get(), plan);
            auto bound = matrix_bind(trial.get(), true);
            if (!bound.removed_ops) {
                ++no_binding;
                continue;
            }
            int64_t after = matrix_word_cost(trial.get());
            if (after >= before) {
                ++cost_reject;
                continue;
            }
            if (after < best_cost || (after == best_cost && winner && plan.root->name < winner->root->name)) {
                winner = &plan;
                best_cost = after;
            }
        }
        if (winner) {
            ++accepted;
            gain += before - best_cost;
            log("MATRIX_FACTOR_JOINT module=%s root=%s cost_before=%lld cost_after=%lld gain=%lld\n",
                log_id(module), log_id(winner->root), static_cast<long long>(before),
                static_cast<long long>(best_cost), static_cast<long long>(before - best_cost));
        }
        return winner;
    }
};

PRIVATE_NAMESPACE_END

int Yosys::matrix_factor(RTLIL::Module *module)
{
    FactorSearch search(module);
    search.discover(module);
    std::stable_sort(search.offers.begin(), search.offers.end(), [](const Plan &a, const Plan &b) {
        if (a.gain != b.gain)
            return a.gain > b.gain;
        if (a.removed_muls != b.removed_muls)
            return a.removed_muls > b.removed_muls;
        return a.root->name < b.root->name;
    });

    Materializer materialize{module, {}, {}};
    pool<Cell *> removed, retained;
    std::vector<Cell *> cleanup;
    int adopted = 0;
    int64_t gain = 0;
    for (const auto &plan : search.offers) {
        if (intersects(plan.dead, removed) || intersects(plan.dead, retained) ||
            intersects(plan.retains, removed)) {
            ++search.conflict;
            continue;
        }
        // Earlier rewrites can change dependencies through nonlocal reused values.
        if (search.net.depends_on(plan.root, plan.retains)) {
            ++search.dependency;
            continue;
        }
        search.net.rewritten_inputs.emplace(plan.root, plan.retains);
        removed.insert(plan.dead.begin(), plan.dead.end());
        retained.insert(plan.retains.begin(), plan.retains.end());
        bool mux = !plan.select.empty();
        search.conditional += mux;
        int64_t saved = materialize.apply(plan);
        search.shared += saved || reused_value(plan);
        for (auto cell : plan.dead)
            if (cell != plan.root)
                cleanup.push_back(cell);
        gain += plan.gain + saved;
        ++adopted;
    }
    for (auto cell : cleanup)
        module->remove(cell);

    JointSearch joint;
    auto *joint_offers = &search.joint_offers;
    std::unique_ptr<FactorSearch> current;
    if (adopted && !joint_offers->empty()) {
        current = std::make_unique<FactorSearch>(module);
        current->discover(module);
        joint_offers = &current->joint_offers;
    }
    while (!joint_offers->empty()) {
        auto plan = joint.choose(module, *joint_offers);
        if (!plan)
            break;
        // A new search after each commit recomputes fans, demands and dependencies.
        Materializer replay{module, {}, {}};
        replay.apply(*plan);
        for (auto cell : plan->dead)
            if (cell != plan->root)
                module->remove(cell);
        search.conditional += !plan->select.empty();
        search.shared += reused_value(*plan);
        current = std::make_unique<FactorSearch>(module);
        current->discover(module);
        joint_offers = &current->joint_offers;
    }

    log("MATRIX_FACTOR module=%s matched=%d adopted=%d conditional=%d shared=%d cost_gain=%lld "
        "skipped_precision=%d skipped_undefined_control=%d skipped_undefined_data=%d "
        "skipped_undefined_reuse=%d skipped_dependency=%d "
        "skipped_cost=%d skipped_external_use=%d skipped_conflict=%d "
        "joint_trials=%d joint_accepted=%d joint_cost_gain=%lld "
        "joint_skipped_no_binding=%d joint_skipped_cost=%d\n",
        log_id(module), search.matched, adopted + joint.accepted, search.conditional, search.shared,
        static_cast<long long>(gain), search.precision, search.unknown_select,
        search.unknown_data, search.unknown_reuse, search.dependency,
        search.unprofitable, search.external_use, search.conflict, joint.trials, joint.accepted,
        static_cast<long long>(joint.gain), joint.no_binding, joint.cost_reject);
    return adopted + joint.accepted;
}
