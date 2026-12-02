// Reuse the mixed digit generator but price and emit only one compressor per MACC.
namespace recoded_columns {

struct Product {
    SigSpec a, b;
    mixed_rows::Shape shape;
    mixed_rows::Plan plan;
    bool swapped;
    int booth;
};

std::optional<Product> product(const Macc::term_t &term, int width)
{
    const bool sign = term.is_signed;
    const int na = std::min(width, SignedColumns::precision(term.in_a, sign));
    const int nb = std::min(width, SignedColumns::precision(term.in_b, sign));
    if (na == 0 || nb == 0)
        return std::nullopt;

    // Reinterpreting a truncated multiplier's sign changes only multiples of 2^width.
    const mixed_rows::Shape ab{na, nb, width, sign, sign || nb == width};
    const mixed_rows::Shape ba{nb, na, width, sign, sign || na == width};
    auto forward = mixed_rows::choose_digits(ab);
    auto reverse = mixed_rows::choose_digits(ba);
    auto encoded = [](const auto &plan) {
        return std::count_if(plan.digits.begin(), plan.digits.end(), [](const auto &d) { return d.encoded(); });
    };
    const int f = encoded(forward), r = encoded(reverse);
    if (f == 0 && r == 0)
        return std::nullopt;
    if (r != 0 && (f == 0 || reverse.area < forward.area))
        return Product{term.in_b.extract(0, nb), term.in_a.extract(0, na), ba, std::move(reverse), true, r};
    return Product{term.in_a.extract(0, na), term.in_b.extract(0, nb), ab, std::move(forward), false, f};
}

struct RowGates {
    Gates &gates;
    pool<SigBit> outputs;

    SigBit record(SigBit result, SigBit a, SigBit b)
    {
        if (result.wire && result != a && result != b)
            outputs.insert(result);
        return result;
    }

    SigBit and_(SigBit a, SigBit b) { return record(gates.product(a, b), a, b); }
    SigBit xor_(SigBit a, SigBit b) { return record(gates.parity(a, b), a, b); }
    SigBit neg(SigBit a) { return record(gates.invert(a), a, State::S0); }

    SigBit or_(SigBit a, SigBit b)
    {
        if (a == b || b == State::S0 || a == State::S1)
            return a;
        if (a == State::S0 || b == State::S1)
            return b;
        return record(gates.either(a, b), a, b);
    }
};

using Trials = std::vector<std::optional<Product>>;

void append(SignedColumns &heap, RowGates &net, const Macc::term_t &term, const Product &p)
{
    ++heap.counts.products;
    auto dot = [&](int column, SigBit value, bool negative = false) {
        heap.insert(value, column, negative != term.do_subtract);
    };
    for (const auto &digit : p.plan.digits)
        mixed_rows::append_digit(p.shape, digit, p.a, p.b, net, dot);
}

void measure_shared(const choice_cover::Network &network, const choice_cover::Cover &cover,
                    const pool<SigBit> &row_signals, Counts &counts)
{
    pool<int> rows;
    for (SigBit bit : row_signals) {
        const auto repr = network.representative.find(bit);
        const auto ref = network.driver(repr == network.representative.end() ? bit : repr->second);
        if (ref != choice_cover::boundary)
            rows.insert(ref / 2);
    }

    std::vector<int> last_owner(network.nodes.size(), -1), users(network.nodes.size());
    for (int i = 0; i < GetSize(network.roots); ++i) {
        const auto &root = network.roots[i];
        std::vector<int> todo{root.driver[cover.sides[i]]};
        while (!todo.empty()) {
            const int ref = todo.back();
            todo.pop_back();
            if (ref == choice_cover::boundary || last_owner[ref / 2] == root.owner)
                continue;
            const int index = ref / 2;
            last_owner[index] = root.owner;
            if (rows.count(index))
                ++users[index];
            const auto &node = network.nodes[index];
            for (int p = 0; p < node.ninputs; ++p)
                todo.push_back(node.deps[p]);
        }
    }
    for (int n : users)
        if (n > 1) {
            ++counts.recoded_shared_gates;
            counts.recoded_shared_reads += n - 1;
        }
}

void keep_original(Design *design, choice_cover::Network &network, const pool<Cell *> &original_trial,
                   const Gates &baseline, const std::vector<Job> &jobs,
                   const std::vector<std::array<SigSpec, 2>> &candidates)
{
    Module *module = network.graph.module;
    pool<Wire *> rejected_wires;
    for (auto *cell : network.made)
        if (!original_trial.count(cell)) {
            rejected_wires.insert(cell->getPort(ID::Y).as_bit().wire);
            if (cell->type == ID($fa))
                rejected_wires.insert(cell->getPort(ID::X).as_bit().wire);
            module->remove(cell);
        }
    module->remove(rejected_wires);
    for (int i = 0; i < GetSize(jobs); ++i) {
        const auto &job = jobs[i];
        int j = 0;
        for (int k = 0; k < GetSize(job.observed); ++k)
            if (job.observed[k])
                module->connect(job.output[k], candidates[i][0][j++]);
        module->remove(job.cell);
    }
    dadda::remember(design, module, baseline.endpoints);
}

bool select(Design *design, const ModWalker &graph, const std::vector<Job> &jobs, Counts &counts)
{
    const auto started = std::chrono::steady_clock::now();
    std::vector<Trials> plans(jobs.size());
    bool any = false;
    for (int i = 0; i < GetSize(jobs); ++i) {
        const auto &job = jobs[i];
        const auto &terms = job.arithmetic.terms;
        auto &trial = plans[i];
        trial.resize(terms.size());
        bool proposed = false;
        for (int t = 0; t < GetSize(terms); ++t) {
            if (terms[t].in_b.empty())
                continue;
            ++counts.recoded_considered;
            trial[t] = product(terms[t], GetSize(job.observed));
            if (trial[t]) {
                ++counts.recoded_candidates;
                proposed = true;
            }
        }
        if (proposed) {
            any = true;
            ++counts.recoded_job_candidates;
        } else {
            trial.clear();
        }
    }
    if (!any)
        return false;

    choice_cover::Network network(design, graph, jobs);
    const int old_fa = counts.fa_new, old_ha = counts.ha_new;
    Gates baseline(graph, counts);
    std::vector<std::array<SigSpec, 2>> candidates(jobs.size());
    for (int i = 0; i < GetSize(jobs); ++i) {
        const auto &job = jobs[i];
        const int width = GetSize(job.observed);
        ++counts.accepted;
        counts.bits += width;
        counts.truncated += GetSize(job.output) - width;
        Columns columns(baseline, width);
        if (has_signed_terms(job)) {
            ++counts.signed_jobs;
            SignedColumns heap(columns);
            for (const auto &term : job.arithmetic.terms)
                heap.append(term);
            heap.close(job, &candidates[i][0]);
        } else {
            for (const auto &term : job.arithmetic.terms)
                columns.append(term);
            columns.close(job, &candidates[i][0]);
        }
    }

    pool<Cell *> original_trial;
    for (auto *cell : graph.module->cells())
        if (!network.original.count(cell))
            original_trial.insert(cell);

    Counts trial_counts;
    Gates proposed(graph, trial_counts);
    std::vector<pool<SigBit>> row_signals(jobs.size());
    for (int i = 0; i < GetSize(jobs); ++i) {
        const auto &job = jobs[i];
        if (plans[i].empty()) {
            candidates[i][1] = candidates[i][0];
            continue;
        }
        Columns columns(proposed, GetSize(job.observed));
        SignedColumns heap(columns);
        RowGates net{proposed, {}};
        for (int t = 0; t < GetSize(plans[i]); ++t) {
            const auto &term = job.arithmetic.terms[t];
            if (const auto &p = plans[i][t])
                append(heap, net, term, *p);
            else
                heap.append(term);
        }
        heap.close(job, &candidates[i][1]);
        row_signals[i] = std::move(net.outputs);
    }
    network.build(jobs, candidates);

    // Pricing is on the union of live logic for all outputs; readers outside
    // the rewritten jobs participate in both covers through network.fixed.
    choice_cover::Cover base(network, 0), trial(network, 1);
    const auto base_area = base.area;
    counts.recoded_base_u += base_area;
    counts.recoded_trial_u += trial.area;
    base.search(true);
    trial.search(true);
    const auto &winner = base.area <= trial.area ? base : trial;
    counts.recoded_picked_u += winner.area;
    if (winner.area == base_area) {
        keep_original(design, network, original_trial, baseline, jobs, candidates);
    } else {
        std::vector<bool> chosen(jobs.size());
        for (int j = 0; j < GetSize(network.roots); ++j)
            if (winner.sides[j] && network.roots[j].signals[0] != network.roots[j].signals[1])
                chosen[network.roots[j].owner] = true;
        pool<SigBit> active_row_signals;
        for (int i = 0; i < GetSize(jobs); ++i) {
            if (!chosen[i])
                continue;
            for (const auto bit : row_signals[i])
                active_row_signals.insert(bit);
            const auto &terms = jobs[i].arithmetic.terms;
            ++counts.recoded_jobs;
            counts.recoded_standalone += GetSize(terms) == 1;
            counts.recoded_fused += GetSize(terms) > 1;
            counts.recoded_fused_addends += std::count_if(terms.begin(), terms.end(),
                [](const auto &t) { return t.in_b.empty(); });
            counts.signed_jobs += !has_signed_terms(jobs[i]);
            for (const auto &p : plans[i])
                if (p) {
                    ++counts.recoded_products;
                    counts.recoded_swapped += p->swapped;
                    counts.recoded_booth += p->booth;
                    counts.recoded_bit_rows += GetSize(p->plan.digits) - p->booth;
                }
        }
        measure_shared(network, winner, active_row_signals, counts);
        counts.fa_new = old_fa;
        counts.ha_new = old_ha;
        choice_cover::commit(design, network, winner, jobs, counts);
    }
    counts.recoded_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return true;
}

} // namespace recoded_columns
