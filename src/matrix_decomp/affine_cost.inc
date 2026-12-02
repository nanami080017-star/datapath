// Same live-graph estimator for the original, guarded, shared, routed and
// explicit MAC alternatives. Cuts with fanout or a different result width
// carry an ordinary word into the next compression tree.
bool booth_product(const Macc::term_t &term, int width)
{
    if (term.do_subtract)
        return false;
    int a = GetSize(term.in_a), b = GetSize(term.in_b);
    return a == b && ((width == 64 && (a == 32 || (a == 33 && term.is_signed))) ||
                      (width == 32 && a == 16));
}

int64_t affine_compressor_cost(Macc sum, int width)
{
    sum.optimize(width);
    int64_t cost = 0;
    std::vector<int> height(width), literal(width);
    auto dot = [&](int column, SigBit a, SigBit b, bool negative) {
        if (a == State::S0 || b == State::S0)
            return;
        if (a == State::S1 && b == State::S1) {
            literal[column] += negative ? -1 : 1;
        } else {
            ++height[column];
            cost += a != State::S1 && b != State::S1;
            cost += negative;
            literal[column] -= negative;
        }
    };

    // Radix-8 places one partial row every three columns. Estimate the
    // occupied columns and recoder gates before counting the compressor tree.
    if (sum.terms.size() == 1 && booth_product(sum.terms.front(), width)) {
        const int bits = GetSize(sum.terms.front().in_a);
        const int groups = (bits + 2) / 3;
        for (int row = 0; row < groups; ++row) {
            int offset = 3 * row;
            for (int column = offset; column < std::min(width, offset + bits + 3); ++column)
                ++height[column];
            cost += 2 * std::min(width - offset, bits + 3) + 6;
        }
    } else {
        for (const auto &term : sum.terms) {
            auto a = term.in_a, b = term.in_b;
            int na = std::min(width, GetSize(a)), nb = std::min(width, GetSize(b));
            for (int i = 0; i < na; ++i) {
                bool an = term.do_subtract != (term.is_signed && i + 1 == GetSize(a));
                if (!nb)
                    dot(i, a[i], State::S1, an);
                for (int j = 0; j < nb && i + j < width; ++j)
                    dot(i + j, a[i], b[j], an != (term.is_signed && j + 1 == GetSize(b)));
            }
        }
    }

    int carry = 0, constant = 0;
    for (int i = 0; i < width; ++i) {
        constant += literal[i];
        const int fixed = constant & 1;
        constant = (constant - fixed) / 2;
        int n = height[i] + fixed + carry;
        // Reduce each column to one sum bit. A full/half counter charges for
        // carry only when its successor column survives the modulo cut.
        const int fa = std::max(0, (n - 1) / 2);
        const int ha = n > 0 && n % 2 == 0;
        const int active = i + 1 < width;
        cost += (2 + 2 * active) * fa + (1 + active) * ha;
        carry = fa + ha;
    }
    return cost;
}

int64_t affine_word_cost(Module *module)
{
    ModWalker walker(module->design, module);
    auto pure = [](Cell *cell) {
        return kind(cell) != Other || cell->type.in(ID($macc_v2), ID($not), ID($and), ID($or), ID($xor));
    };
    pool<Cell *> live;
    std::vector<Cell *> pending;
    auto mark = [&](Cell *cell) {
        if (live.insert(cell).second)
            pending.push_back(cell);
    };
    auto trace = [&](SigBit bit) {
        auto drivers = walker.signal_drivers.find(bit);
        if (drivers != walker.signal_drivers.end())
            for (const auto &driver : drivers->second)
                mark(driver.cell);
    };
    pool<SigBit> observed = walker.signal_outputs;
    for (auto wire : module->wires())
        if (wire->get_bool_attribute(ID::keep))
            for (SigBit bit : walker.sigmap(SigSpec(wire)))
                observed.insert(bit);
    for (SigBit bit : observed)
        trace(bit);
    for (auto cell : module->cells())
        if (!pure(cell) || cell->get_bool_attribute(ID::keep))
            mark(cell);
    const pool<SigBit> no_inputs;
    for (std::size_t i = 0; i < pending.size(); ++i)
        for (SigBit bit : walker.cell_inputs.at(pending[i], no_inputs))
            trace(bit);

    struct Word {
        SigSpec a, b, y;
        Kind kind;
        bool sign;
    };
    dict<Cell *, Word> words;
    dict<SigSpec, Cell *> mergeable;
    const pool<ModWalker::PortBit> no_users;
    for (auto cell : pending) {
        const auto type = kind(cell);
        if (type > Mul)
            continue;
        Word word{walker.sigmap(cell->getPort(ID::A)), walker.sigmap(cell->getPort(ID::B)),
                  walker.sigmap(cell->getPort(ID::Y)), type,
                  cell->getParam(ID::A_SIGNED).as_bool() && cell->getParam(ID::B_SIGNED).as_bool()};
        Cell *user = nullptr;
        IdString port;
        bool owned = !cell->get_bool_attribute(ID::keep);
        for (SigBit bit : word.y) {
            auto drivers = walker.signal_drivers.find(bit);
            if (observed.count(bit) || drivers == walker.signal_drivers.end() ||
                GetSize(drivers->second) != 1 || drivers->second.begin()->cell != cell)
                owned = false;
            for (const auto &use : walker.signal_consumers.at(bit, no_users)) {
                if (!live.count(use.cell))
                    continue;
                if (!user) {
                    user = use.cell;
                    port = use.port;
                } else if (user != use.cell || port != use.port) {
                    owned = false;
                }
            }
        }
        // Use the same-width, single-port subset of alumacc's merges.
        if (owned && user && kind(user) <= Sub && port.in(ID::A, ID::B) &&
            GetSize(user->getPort(ID::Y)) == GetSize(word.y) && walker.sigmap(user->getPort(port)) == word.y)
            mergeable[word.y] = cell;
        words.emplace(cell, std::move(word));
    }

    int64_t cost = 0;
    for (auto cell : pending) {
        auto raw = words.find(cell);
        if (raw != words.end()) {
            if (mergeable.at(raw->second.y, nullptr) == cell)
                continue;
            Macc sum;
            std::vector<std::pair<Cell *, bool>> todo{{cell, false}};
            pool<Cell *> expanded;
            for (std::size_t i = 0; i < todo.size(); ++i) {
                auto [source, negative] = todo[i];
                expanded.insert(source);
                const auto &word = words.at(source);
                if (word.kind == Mul) {
                    sum.terms.push_back({word.a, word.b, word.sign, negative});
                    continue;
                }
                auto term = [&](const SigSpec &operand, bool minus) {
                    auto nested = mergeable.at(operand, nullptr);
                    if (nested && !expanded.count(nested))
                        todo.emplace_back(nested, minus);
                    else
                        sum.terms.push_back({operand, {}, word.sign, minus});
                };
                term(word.a, negative);
                term(word.b, negative != (word.kind == Sub));
            }
            cost += affine_compressor_cost(std::move(sum), GetSize(raw->second.y));
        } else if (cell->type == ID($macc_v2)) {
            Macc sum;
            sum.from_cell(cell);
            for (auto &term : sum.terms) {
                term.in_a = walker.sigmap(term.in_a);
                term.in_b = walker.sigmap(term.in_b);
            }
            cost += affine_compressor_cost(std::move(sum), GetSize(cell->getPort(ID::Y)));
        } else if (pure(cell)) {
            const auto a = walker.sigmap(cell->getPort(ID::A));
            const auto b = cell->hasPort(ID::B) ? walker.sigmap(cell->getPort(ID::B)) : SigSpec{};
            if (cell->type == ID($mux)) {
                for (int i = 0; i < GetSize(a); ++i)
                    cost += a[i] != b[i];
            } else if (cell->type == ID($pmux)) {
                pool<SigSpec> arms;
                for (int i = 0; i < GetSize(b); i += GetSize(a))
                    arms.insert(b.extract(i, GetSize(a)));
                cost += GetSize(arms) * GetSize(a) + GetSize(cell->getPort(ID::S)) - GetSize(arms);
            } else {
                for (int i = 0; i < GetSize(cell->getPort(ID::Y)); ++i)
                    cost += cell->type == ID($not) ? !a.is_fully_const() :
                        (i < GetSize(a) && i < GetSize(b) && a[i].wire && b[i].wire && a[i] != b[i]);
            }
        }
    }
    return cost;
}
