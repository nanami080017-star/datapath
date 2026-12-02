// Included beside Columns, which owns the final positive-weight compressor.
struct SignedColumns {
    Columns &positive;
    Counts &counts;
    std::vector<std::array<Dots, 2>> dots;
    std::vector<int> bias;

    explicit SignedColumns(Columns &positive)
        : positive(positive), counts(positive.gates.counts), dots(positive.heap.size()), bias(dots.size()) {}

    void insert(SigBit bit, int column, bool negative)
    {
        while (bit != State::S0 && column < GetSize(dots)) {
            if (bit == State::S1) {
                bias[column] += negative ? -1 : 1;
                return;
            }
            auto &opposite = dots[column][!negative];
            if (opposite.erase(bit)) {
                ++counts.cancelled_dots;
                return;
            }
            auto &side = dots[column][negative];
            const auto [it, fresh] = side.insert(bit);
            if (fresh)
                return;
            // Two copies of the same signed digit carry with its sign intact.
            side.erase(it);
            ++column;
            ++counts.folded;
        }
    }

    static int precision(const SigSpec &operand, bool is_signed)
    {
        int n = GetSize(operand);
        if (is_signed) {
            while (n > 1 && operand[n - 1] == operand[n - 2])
                --n;
        } else {
            while (n && operand[n - 1] == State::S0)
                --n;
        }
        return n;
    }

    void append(const Macc::term_t &term)
    {
        const int width = GetSize(dots);
        const int na = precision(term.in_a, term.is_signed);
        if (term.in_b.empty()) {
            ++counts.addends;
            for (int i = 0; i < std::min(na, width); ++i) {
                const bool negative = term.do_subtract ^ (term.is_signed && i + 1 == na);
                insert(term.in_a[i], i, negative);
            }
            return;
        }
        ++counts.products;
        const int nb = precision(term.in_b, term.is_signed);
        for (int i = 0; i < std::min(na, width); ++i)
            for (int j = 0; j < std::min(nb, width - i); ++j) {
                const bool sign_a = term.is_signed && i + 1 == na;
                const bool sign_b = term.is_signed && j + 1 == nb;
                const auto bit = positive.gates.product(term.in_a[i], term.in_b[j]);
                insert(bit, i + j, term.do_subtract ^ sign_a ^ sign_b);
            }
    }

    void close(const Job &job, SigSpec *observations = nullptr)
    {
        const int width = GetSize(dots);
        for (int i = 0; i < width; ++i) {
            auto &minus = dots[i][1];
            // -(a+b+c) = -sum - 2*carry. No input inversion is needed.
            bool search_reuse = true;
            while (i + 1 < width && GetSize(minus) >= 3) {
                const auto [sum, carry] = positive.consume_full(minus, search_reuse);
                ++counts.negative_triples;
                insert(sum, i, true);
                insert(carry, i + 1, true);
            }
            for (auto bit : dots[i][0])
                positive.add(bit, i);
            for (auto bit : minus) {
                if (i + 1 == width) {
                    // At the top observed weight, +x and -x coincide modulo 2^width.
                    positive.add(bit, i);
                } else {
                    // -x = ~x - 1; the correction is accumulated over the full block.
                    positive.add(positive.gates.invert(bit), i);
                    --bias[i];
                    ++counts.normalized_negative;
                }
            }
            const int parity = bias[i] % 2 != 0;
            if (parity)
                positive.add(State::S1, i);
            if (i + 1 < width)
                bias[i + 1] += (bias[i] - parity) / 2;
        }
        positive.close(job, observations);
    }
};
