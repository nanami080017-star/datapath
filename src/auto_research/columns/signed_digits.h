// Each raw dot contributes either x or -x. A phase change preserves this
// value by negating the coefficient, complementing x and updating the bias.
namespace signed_digits {

using Area = choice_cover::Area;
using Digits = std::array<int, 3>; // positive carries, negative carries, bias

struct Step {
    int prefix = 0;
    int phase = 0;
    int literal = 0;
};

struct Entry {
    Area area;
    Digits input;
    Step step;
};

using Layer = std::map<Digits, Entry>;

struct Plan {
    Area original = 0;
    Area chosen = 0;
    std::vector<Step> steps;
};

int triples(int height)
{
    return height > 0 ? (height - 1) / 2 : 0;
}

struct Cost {
    const choice_cover::Prices &prices;

    std::pair<Digits, Area> operator()(Digits input, Step step, bool observed) const
    {
        auto [p, n, k] = input;
        const int positive = step.prefix & 1 ? triples(p) : 0;
        const int negative = step.prefix & 2 ? triples(n) : 0;
        p -= 2 * positive;
        n -= 2 * negative;
        const int sign = step.phase ? -1 : 1;
        const int conversions = step.phase ? p : n;
        k -= sign * (conversions + step.literal);
        const int parity = k & 1;
        const int full = triples(p + n);
        const int tail = p + n - 2 * full;
        Area area = (positive + negative + full) * prices.fa + conversions * prices.inv;
        int carry = full;

        // t*r + K = (r xor parity) + 2*floor(K/2)
        // plus a signed copy of r exactly when parity and t disagree.
        const bool forward_sum = (parity != step.phase) && tail != 0;
        if (tail == 2) {
            ++carry;
            if (step.literal)
                area += (observed || forward_sum ? prices.xor2 : 0) + prices.or2;
            else if (observed || forward_sum)
                area += prices.ha + parity * observed * prices.inv;
            else
                area += prices.and2;
        } else if (tail == 1 && step.literal) {
            ++carry;
            if (forward_sum || (observed && !parity))
                area += prices.inv;
        } else if (tail == 1 && observed && parity) {
            area += prices.inv;
        }
        carry += forward_sum;
        return {{positive + (step.phase ? 0 : carry), negative + (step.phase ? carry : 0), (k - parity) / 2}, area};
    }

    Area top(Digits source) const
    {
        const int height = source[0] + source[1];
        return std::max(0, height - 1) * prices.xor2 + (height == 1 && (source[2] & 1) ? prices.inv : 0);
    }
};

Plan solve(const SignedColumns &heap, const Job &job, const choice_cover::Prices &prices)
{
    Plan plan;
    const int width = GetSize(heap.dots);
    const Cost cost{prices};
    std::vector<Layer> layers(width);
    Digits baseline{};
    const Layer seed{{{}, {0, {}, {}}}};
    for (int col = 0; col < width; ++col) {
        const auto source = [&](Digits state) {
            state[0] += GetSize(heap.dots[col][0]);
            state[1] += GetSize(heap.dots[col][1]);
            state[2] += heap.bias[col];
            return state;
        };
        const auto &previous = col ? layers[col - 1] : seed;
        auto &next = layers[col];
        const bool observed = job.observed[col];
        if (col + 1 == width) {
            plan.original += cost.top(source(baseline));
            for (const auto &[state, prev] : previous) {
                const Area total = prev.area + cost.top(source(state));
                auto [it, fresh] = next.try_emplace(Digits{}, Entry{total, state, {}});
                if (!fresh && total < it->second.area)
                    it->second = {total, state, {}};
            }
            break;
        }

        const auto orig = source(baseline);
        const int n = orig[1] - 2 * triples(orig[1]);
        const auto [carry, area] = cost(orig, {2, 0, (orig[2] - n) & 1}, observed);
        baseline = carry;
        plan.original += area;
        for (const auto &[state, prev] : previous) {
            const auto in = source(state);
            for (int prefix : {2, 0, 1, 3}) {
                if ((prefix & 1 && in[0] < 3) || (prefix & 2 && in[1] < 3))
                    continue;
                for (int phase : {0, 1})
                    for (int literal : {0, 1}) {
                        if (literal && !in[0] && !in[1])
                            continue;
                        const Step step{prefix, phase, literal};
                        const auto [dest, charge] = cost(in, step, observed);
                        const Area total = prev.area + charge;
                        auto [it, fresh] = next.try_emplace(dest, Entry{total, state, step});
                        if (!fresh && total < it->second.area)
                            it->second = {total, state, step};
                    }
            }
        }
    }

    Digits state{};
    plan.chosen = layers.back().at(state).area;
    if (plan.chosen >= plan.original)
        return plan;
    plan.steps.resize(width);
    for (int col = width - 1; col >= 0; --col) {
        const auto &entry = layers[col].at(state);
        plan.steps[col] = entry.step;
        state = entry.input;
    }
    return plan;
}

struct Emitter {
    Gates gates;
    dict<Pair, SigBit> xnors;

    Emitter(const ModWalker &graph, Counts &counts) : gates(graph, counts) {}

    SigBit flip(SigBit a)
    {
        const SigBit inverted = gates.invert(a);
        if (a.wire)
            gates.nots.emplace(inverted, a);
        return inverted;
    }

    SigBit parity(SigBit a, SigBit b, bool inverted)
    {
        if (!inverted)
            return gates.parity(a, b);
        if (!a.wire || !b.wire || a == b)
            return flip(gates.parity(a, b));
        const auto key = ordered_pair(a, b);
        const auto found = xnors.find(key);
        if (found != xnors.end())
            return found->second;
        return xnors[key] = gates.module->XnorGate(NEW_ID, a, b);
    }

    SigBit either(SigBit a, SigBit b)
    {
        if (a == State::S0 || b == State::S1 || a == b)
            return b;
        if (a == State::S1 || b == State::S0)
            return a;
        return gates.either(a, b);
    }

    Pair counter(SigBit a, SigBit b, SigBit c)
    {
        if (a == b || a == c)
            return {a == b ? c : b, a};
        if (b == c)
            return {a, b};
        if (!a.wire)
            std::swap(a, c);
        if (!b.wire)
            std::swap(b, c);
        if (c == State::S1)
            return {parity(a, b, true), either(a, b)};
        if (c == State::S0 && (!a.wire || !b.wire))
            return {gates.parity(a, b), gates.product(a, b)};
        return gates.compress(a, b, c).outputs;
    }

    SigBit take(std::deque<SigBit> &dots)
    {
        const SigBit bit = dots.front();
        dots.pop_front();
        return bit;
    }

    void reduce(std::deque<SigBit> &dots, std::deque<SigBit> &carry)
    {
        while (dots.size() >= 3) {
            const auto a = take(dots);
            const auto b = take(dots);
            const auto c = take(dots);
            const auto [sum, next] = counter(a, b, c);
            dots.push_back(sum);
            carry.push_back(next);
        }
    }

    void emit(const SignedColumns &heap, const Job &job, const Plan &plan, SigSpec &output)
    {
        std::array<std::deque<SigBit>, 2> carry;
        int bias = 0;
        for (int col = 0; col < GetSize(plan.steps); ++col) {
            auto dots = std::move(carry);
            carry = {};
            for (int side : {0, 1})
                dots[side].insert(dots[side].begin(), heap.dots[col][side].begin(), heap.dots[col][side].end());
            bias += heap.bias[col];
            SigBit output_bit = State::S0;
            if (col + 1 == GetSize(plan.steps)) {
                dots[0].insert(dots[0].end(), dots[1].begin(), dots[1].end());
                if (dots[0].empty()) {
                    output_bit = SigBit((bias & 1) ? State::S1 : State::S0);
                } else {
                    output_bit = take(dots[0]);
                    if (dots[0].empty())
                        output_bit = (bias & 1) ? flip(output_bit) : output_bit;
                    while (!dots[0].empty()) {
                        const auto bit = take(dots[0]);
                        output_bit = parity(output_bit, bit, dots[0].empty() && (bias & 1));
                    }
                }
            } else {
                const auto step = plan.steps[col];
                for (int side : {0, 1})
                    if (step.prefix & (1 << side))
                        reduce(dots[side], carry[side]);
                auto &active = dots[step.phase];
                const auto &opposite = dots[!step.phase];
                for (auto bit : opposite)
                    active.push_back(flip(bit));
                const int polarity = step.phase ? -1 : 1;
                bias -= polarity * (GetSize(opposite) + step.literal);
                const int low = bias & 1;
                bias = (bias - low) / 2;

                auto &next = carry[step.phase];
                reduce(active, next);
                const bool has_sum = !active.empty();
                SigBit raw = State::S0;
                if (active.size() == 2) {
                    const auto a = take(active);
                    const auto b = take(active);
                    if (step.literal && low && step.phase) {
                        // A terminal XNOR and its requested complement become XOR.
                        output_bit = gates.parity(a, b);
                        next.push_back(either(a, b));
                    } else {
                        const auto [sum, c] = counter(a, b, step.literal ? State::S1 : State::S0);
                        raw = sum;
                        next.push_back(c);
                        output_bit = low ? flip(raw) : raw;
                    }
                } else if (!active.empty()) {
                    const auto x = take(active);
                    if (step.literal)
                        next.push_back(x);
                    raw = step.literal ? flip(x) : x;
                    output_bit = low ? flip(raw) : raw;
                } else {
                    output_bit = low ? State::S1 : State::S0;
                }
                if (low != step.phase && has_sum)
                    next.push_back(raw);
            }
            if (job.observed[col])
                output.append(output_bit);
        }
    }
};

bool select(Design *design, const ModWalker &graph, std::vector<Job> &jobs, Counts &counts)
{
    if (std::none_of(jobs.begin(), jobs.end(), has_signed_terms))
        return false;

    choice_cover::Network network(design, graph, jobs);
    const auto before = std::chrono::steady_clock::now();
    const int previous_candidates = counts.digits_candidates;
    const int previous_fa = counts.fa_new, previous_ha = counts.ha_new;
    Gates original(graph, counts);
    Counts trial_counts;
    Emitter candidate(graph, trial_counts);
    std::vector<std::array<SigSpec, 2>> alternatives(jobs.size());
    for (int i = 0; i < GetSize(jobs); ++i) {
        auto &job = jobs[i];
        const int width = GetSize(job.observed);
        ++counts.accepted;
        counts.bits += width;
        counts.truncated += GetSize(job.output) - width;
        Columns columns(original, width);
        if (has_signed_terms(job)) {
            ++counts.signed_jobs;
            SignedColumns heap(columns);
            for (const auto &term : job.arithmetic.terms)
                heap.append(term);
            const auto plan = solve(heap, job, network.prices);
            if (!plan.steps.empty()) {
                candidate.emit(heap, job, plan, alternatives[i][1]);
                ++counts.digits_candidates;
                counts.digits_estimate_u += plan.original - plan.chosen;
            }
            heap.close(job, &alternatives[i][0]);
        } else {
            for (auto &term : job.arithmetic.terms)
                columns.append(std::move(term));
            columns.close(job, &alternatives[i][0]);
        }
        if (alternatives[i][1].empty())
            alternatives[i][1] = alternatives[i][0];
    }

    if (counts.digits_candidates == previous_candidates) {
        for (int i = 0; i < GetSize(jobs); ++i) {
            auto &job = jobs[i];
            int pos = 0;
            for (int col = 0; col < GetSize(job.observed); ++col)
                if (job.observed[col])
                    graph.module->connect(job.output[col], alternatives[i][0][pos++]);
            graph.module->remove(job.cell);
        }
        dadda::remember(design, graph.module, original.endpoints);
    } else {
        network.build(jobs, alternatives);
        choice_cover::Cover picked(network, 0);
        const Area starting = picked.area;
        picked.search(true);
        for (int i = 0; i < GetSize(picked.sides); ++i)
            counts.digits_selected += picked.sides[i] && (!i || network.roots[i - 1].owner != network.roots[i].owner);
        counts.digits_covered_u += starting - picked.area;
        counts.fa_new = previous_fa;
        counts.ha_new = previous_ha;
        choice_cover::commit(design, network, picked, jobs, counts);
    }
    counts.digits_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - before).count();
    return true;
}

} // namespace signed_digits
