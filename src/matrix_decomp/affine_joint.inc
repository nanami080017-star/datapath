enum AffineForm { Common, MuxBoundary, Mac, FormCount };

const char *const affine_forms[] = {"common", "mux", "mac"};
using Atom = std::pair<SigSpec, bool>;
using SumKey = std::pair<Atom, Atom>;

struct SumUse {
    int row, first, second;
    bool subtract;
};

std::pair<SumKey, bool> signed_pair(Atom a, Atom b)
{
    if (b < a)
        std::swap(a, b);
    const bool negate = a.second;
    b.second ^= negate;
    a.second = false;
    return {{std::move(a), std::move(b)}, negate};
}

struct AffineAlternative {
    AffineForm form = Common;
    std::optional<SumKey> shared;
    std::vector<SumUse> uses;
    std::vector<std::tuple<int, int, int>> muxes;
    int reuse = -1;
    int compressed = 0, fused = 0;
    int64_t gain = std::numeric_limits<int64_t>::min();
};

struct JointSearch {
    Graph &graph;
    const std::vector<AffineRow> &rows;
    const dict<SigSpec, int> &by_word;
    const std::vector<int> &roots;
    std::array<AffineAlternative, FormCount> best;
    std::array<int, FormCount> quoted{};
    int64_t initial_cost;
    pool<SigBit> observed;

    JointSearch(Graph &graph, const std::vector<AffineRow> &rows, const dict<SigSpec, int> &by_word,
                const std::vector<int> &roots, int64_t initial_cost)
        : graph(graph), rows(rows), by_word(by_word), roots(roots), initial_cost(initial_cost),
          observed(graph.walker.signal_outputs)
    {
        for (auto wire : graph.module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : graph.walker.sigmap(SigSpec(wire)))
                    observed.insert(bit);
    }

    int width(int row) const { return GetSize(graph.rows[row].y); }

    static Atom atom(const AffineTerm &term, int width)
    {
        return {term.signal.extract(0, width), term.negative};
    }

    std::vector<AffineTerm> residual(const SumUse &use) const
    {
        std::vector<AffineTerm> result;
        for (int i = 0; i < GetSize(rows[use.row].terms); ++i)
            if (i != use.first && i != use.second)
                result.push_back(rows[use.row].terms[i]);
        return result;
    }

    int product_source(const SigSpec &word) const
    {
        auto drivers = graph.walker.signal_drivers.find(word[0]);
        if (drivers == graph.walker.signal_drivers.end() || GetSize(drivers->second) != 1)
            return -1;
        const auto &driver = *drivers->second.begin();
        int producer = graph.row_for(driver.cell);
        if (producer < 0 || driver.offset != 0 || graph.rows[producer].kind != Mul)
            return -1;
        return producer;
    }

    std::optional<Macc::term_t> fused_term(const AffineTerm &term, int root) const
    {
        const int producer = by_word.at(term.signal, -1);
        if (producer < 0 || graph.rows[producer].kind != Mul)
            return std::nullopt;
        const auto &product = graph.rows[producer];
        const pool<ModWalker::PortBit> no_users;
        for (SigBit bit : product.y) {
            if (observed.count(bit))
                return std::nullopt;
            for (const auto &use : graph.walker.signal_consumers.at(bit, no_users))
                if (!rows[root].cells.count(use.cell))
                    return std::nullopt;
        }
        Macc::term_t result{product.a, product.b, product.sign, term.negative};
        Macc normalized;
        normalized.terms.push_back({product.a, product.b, product.sign, false});
        normalized.optimize(width(root));
        // Leave products eligible for the flow's Booth+Dadda kernel as words.
        if (!normalized.terms.empty() && booth_product(normalized.terms.front(), width(root)))
            return std::nullopt;
        return result;
    }

    bool mac_row(const SumUse &use, bool shared)
    {
        auto rest = residual(use);
        return GetSize(rest) + shared >= 2 &&
            std::any_of(rest.begin(), rest.end(), [&](const auto &term) { return product_source(term.signal) >= 0; }) &&
            std::all_of(rows[use.row].terms.begin(), rows[use.row].terms.end(),
                [&](const auto &term) { return graph.guards.definitely_defined(term.signal); });
    }

    bool valid(const AffineAlternative &plan)
    {
        pool<SigBit> inputs;
        std::vector<std::pair<int, bool>> targets;
        auto add = [&](const SigSpec &word) {
            for (SigBit bit : word)
                inputs.insert(bit);
        };
        if (plan.reuse >= 0) {
            add(graph.rows[plan.reuse].y);
        } else if (plan.shared) {
            add(plan.shared->first.first);
            add(plan.shared->second.first);
        }
        for (const auto &use : plan.uses) {
            if (use.row == plan.reuse)
                continue;
            targets.emplace_back(use.row, false);
            for (const auto &term : residual(use))
                add(term.signal);
        }
        for (auto [mux, low, high] : plan.muxes) {
            targets.emplace_back(mux, false);
            add(graph.rows[mux].select);
        }
        return graph.independent(targets, inputs);
    }

    void apply(Module *module, const AffineAlternative &plan)
    {
        auto remap = [&](const SigSpec &word) {
            SigSpec mapped;
            for (SigBit bit : word)
                mapped.append(bit.wire ? SigBit(module->wire(bit.wire->name), bit.offset) : bit);
            return mapped;
        };
        const std::string prefix = "$matrix_affine_" + std::string(affine_forms[plan.form]) + "$" +
                                   graph.rows[plan.uses.front().row].cell->name.str();
        auto wire = [&](const std::string &name, int width) {
            return SigSpec(module->addWire(module->uniquify(IdString(prefix + name + "$y")), width));
        };
        auto op = [&](const std::string &name) { return module->uniquify(IdString(prefix + name)); };
        auto arithmetic = [&](const SigSpec &a, const SigSpec &b, bool negative, int width, const std::string &name) {
            auto output = wire(name, width);
            if (negative)
                module->addSub(op(name), a, b, output);
            else
                module->addAdd(op(name), a, b, output);
            return output;
        };
        auto sum = [&](const std::vector<AffineTerm> &terms, int width, const std::string &name) {
            SigSpec result(State::S0, width);
            bool have = false;
            for (bool negative : {false, true})
                for (const auto &term : terms)
                    if (term.negative == negative) {
                        result = have || negative ? arithmetic(result, term.signal, negative, width, name) : term.signal;
                        have = true;
                    }
            return result;
        };
        std::vector<std::pair<int, SigSpec>> replacements;
        auto replace = [&](int row, const SigSpec &value) { replacements.emplace_back(row, value); };

        SigSpec shared;
        if (plan.reuse >= 0) {
            shared = remap(graph.rows[plan.reuse].y);
        } else if (plan.shared) {
            const auto &[a, b] = *plan.shared;
            shared = arithmetic(remap(a.first), remap(b.first), b.second, GetSize(a.first), "$sum");
        }

        std::vector<std::vector<AffineTerm>> rests;
        for (const auto &use : plan.uses) {
            auto rest = residual(use);
            for (auto &term : rest)
                term.signal = remap(term.signal);
            rests.push_back(std::move(rest));
        }
        for (int i = 0; i < GetSize(plan.uses); ++i) {
            const auto &use = plan.uses[i];
            if (use.row == plan.reuse)
                continue;
            const int w = width(use.row);
            std::string name = "$row" + std::to_string(i);
            auto terms = rests[i];
            if (plan.shared)
                terms.insert(terms.begin(), {shared.extract(0, w), use.subtract});
            if (plan.form != Mac || !mac_row(use, plan.shared.has_value())) {
                replace(use.row, sum(terms, w, name));
                continue;
            }
            // Keep a truncated or externally observed product as an addend.
            // A private exact product can enter the same carry-save tree.
            Macc acc;
            if (plan.shared)
                acc.terms.push_back({terms.front().signal, {}, false, use.subtract});
            for (const auto &term : residual(use)) {
                auto factor = fused_term(term, use.row);
                auto mapped = factor ? *factor : Macc::term_t{term.signal, {}, false, term.negative};
                mapped.in_a = remap(mapped.in_a);
                mapped.in_b = remap(mapped.in_b);
                acc.terms.push_back(std::move(mapped));
            }
            acc.optimize(w);
            auto output = wire(name, w);
            auto cell = module->addCell(op(name), ID($macc_v2));
            acc.to_cell(cell);
            cell->setParam(ID::Y_WIDTH, w);
            cell->setPort(ID::Y, output);
            replace(use.row, output);
        }
        for (auto [mux, low, high] : plan.muxes) {
            const int w = width(mux);
            const auto &row = graph.rows[mux];
            auto a = sum(rests[low], w, "$left");
            auto b = sum(rests[high], w, "$right");
            auto routed = wire("$route", w);
            module->addMux(op("$route"), a, b, remap(row.select), routed);
            replace(mux, arithmetic(routed, shared.extract(0, w), plan.uses[low].subtract, w, "$outer"));
        }
        for (auto &[row, value] : replacements) {
            auto cell = module->cell(graph.rows[row].cell->name);
            auto output = cell->getPort(ID::Y);
            module->remove(cell);
            module->connect(output, value);
        }
    }

    void quote(AffineAlternative plan)
    {
        if (!valid(plan))
            return;
        ++quoted[plan.form];
        std::unique_ptr<Module> trial(graph.module->clone());
        trial->design = graph.module->design;
        apply(trial.get(), plan);
        plan.gain = initial_cost - affine_word_cost(trial.get());
        if (plan.gain > best[plan.form].gain)
            best[plan.form] = std::move(plan);
    }

    void quote_mac(AffineAlternative plan)
    {
        plan.form = Mac;
        for (const auto &use : plan.uses) {
            if (use.row == plan.reuse || !mac_row(use, plan.shared.has_value()))
                continue;
            ++plan.compressed;
            for (const auto &term : residual(use))
                plan.fused += fused_term(term, use.row).has_value();
        }
        if (plan.compressed)
            quote(std::move(plan));
    }

    void scan()
    {
        std::map<int, std::map<SumKey, std::vector<SumUse>>> candidates;
        for (int root : roots) {
            const auto &terms = rows[root].terms;
            for (int i = 0; i < GetSize(terms); ++i)
                for (int j = i + 1; j < GetSize(terms); ++j) {
                    if (terms[i].signal.is_fully_zero() || terms[j].signal.is_fully_zero())
                        continue;
                    auto [key, negate] = signed_pair(atom(terms[i], width(root)), atom(terms[j], width(root)));
                    auto &uses = candidates[width(root)][std::move(key)];
                    // The first pair in a row represents equivalent copies.
                    if (uses.empty() || uses.back().row != root)
                        uses.push_back({root, i, j, negate});
                }
        }

        std::vector<int> selectors;
        for (int i = 0; i < GetSize(graph.rows); ++i) {
            const auto &row = graph.rows[i];
            if (row.kind == Mux && row.demand && graph.guards.definitely_defined(row.select) &&
                by_word.at(row.a, -1) >= 0 && by_word.at(row.b, -1) >= 0)
                selectors.push_back(i);
        }
        for (const auto &[width, partitions] : candidates)
            for (const auto &[key, uses] : partitions) {
                AffineAlternative plan;
                plan.shared = key;
                plan.uses = uses;
                for (auto it = candidates.begin(); it->first < width; ++it) {
                    int w = it->first;
                    auto [projection, negate] = signed_pair({key.first.first.extract(0, w), false},
                        {key.second.first.extract(0, w), key.second.second});
                    auto prior = it->second.find(projection);
                    if (prior != it->second.end())
                        for (auto use : prior->second) {
                            use.subtract ^= negate;
                            plan.uses.push_back(use);
                        }
                }
                if (GetSize(plan.uses) < 2)
                    continue;
                for (const auto &use : uses)
                    if (!use.subtract && GetSize(rows[use.row].terms) == 2) {
                        plan.reuse = use.row;
                        break;
                    }
                quote(plan);
                quote_mac(plan);
                dict<int, int> positions;
                for (int i = 0; i < GetSize(plan.uses); ++i)
                    positions[plan.uses[i].row] = i;
                for (int selector : selectors) {
                    const auto &mux = graph.rows[selector];
                    int a = positions.at(by_word.at(mux.a), -1);
                    int b = positions.at(by_word.at(mux.b), -1);
                    if (a >= 0 && b >= 0 && a != b && plan.uses[a].subtract == plan.uses[b].subtract)
                        plan.muxes.emplace_back(selector, a, b);
                }
                if (!plan.muxes.empty()) {
                    plan.form = MuxBoundary;
                    quote(std::move(plan));
                }
            }

        for (int root : roots) {
            // Two exact terms form the same MAC during coarse synthesis.
            // The explicit candidate offers a different tree for longer sums.
            if (GetSize(rows[root].terms) <= 2)
                continue;
            AffineAlternative plan;
            plan.uses.push_back({root, -1, -1, false});
            quote_mac(std::move(plan));
        }
    }
};
