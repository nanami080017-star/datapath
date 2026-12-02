#pragma once

#include "../../current/area_model.h"
#include "../../product_arithmetic/dadda_plan.h"
#include "kernel/yosys.h"

YOSYS_NAMESPACE_BEGIN

namespace mixed_rows {

using Area = std::int64_t;
using namespace xls_share::characterized;
constexpr Area nand2 = 1877200, aoi22 = 3285100, fa = 8916700, ha = 4693000;
constexpr int zero_index = -1;

struct Shape {
    int a, b, y;
    bool as, bs;
};

enum class Kind { Bit, NegBit, Pair, SignedTail, UnsignedTail };

struct Digit {
    Kind kind;
    int shift, bit, previous;

    bool encoded() const { return kind != Kind::Bit && kind != Kind::NegBit; }
    bool doubled() const { return kind != Kind::SignedTail; }
    bool can_negate() const { return kind != Kind::UnsignedTail; }
    int magnitude_width(const Shape &s) const { return s.a + int(doubled()); }
};

inline int index_at(const Shape &s, int offset)
{
    if (offset < 0)
        return zero_index;
    if (offset < s.a)
        return offset;
    return s.as ? s.a - 1 : zero_index;
}

struct Quote {
    Area area = 0;
    std::vector<int> height, constants;

    explicit Quote(int width) : height(width), constants(width) {}

    void dot(int col, Area cost, bool negative = false)
    {
        area += cost;
        ++height[col];
        constants[col] -= negative;
    }
};

template<typename Column>
void append_constants(Column &columns, std::vector<int> offset, const auto &put_one)
{
    const int width = GetSize(columns);
    for (int col = 0; col < width; ++col) {
        const bool odd = offset[col] % 2 != 0;
        if (odd)
            put_one(columns[col]);
        if (col + 1 < width)
            offset[col + 1] += (offset[col] - int(odd)) / 2;
    }
}

inline std::vector<int> level_limits(int height)
{
    std::vector<int> limits;
    for (int limit = 2; limit < height; limit += limit / 2)
        limits.push_back(limit);
    std::reverse(limits.begin(), limits.end());
    return limits;
}

inline Area compression_cost(Quote &quote)
{
    auto &height = quote.height;
    append_constants(height, std::move(quote.constants), [](int &col) { ++col; });
    Area area = quote.area;
    for (int limit : level_limits(*std::max_element(height.begin(), height.end()))) {
        int incoming = 0;
        for (int &column : height) {
            const auto plan = dadda::plan_column(column, incoming, limit);
            area += plan.full * fa + plan.half * ha;
            column = plan.spare + incoming + plan.full + plan.half;
            incoming = plan.full + plan.half;
        }
    }
    // Ripple-equivalent cost of the two final rows. Both trial quotes
    // use the same CPA model, independent of the downstream lowering.
    int carry = 0;
    for (int column : height) {
        const int n = column + carry;
        area += n == 3 ? fa : n == 2 ? ha : 0;
        carry = n >= 2;
    }
    return area;
}

Area quote_digit(const Shape &s, const Digit &d, const auto &dot)
{
    const int width = s.y - d.shift;
    if (!d.encoded()) {
        for (int i = 0; i < std::min(s.a, width); ++i) {
            const bool negative = (d.kind == Kind::NegBit) != (s.as && i == s.a - 1);
            dot(d.shift + i, negative ? nand2 : and2, negative);
        }
        return 0;
    }

    const Area encoder = d.kind == Kind::Pair ?
        inv + and2 + (d.previous != zero_index ? 2 * xor2 : 0) :
        xor2 + (d.kind == Kind::UnsignedTail ? and2 : 0);

    const bool sign = s.as || d.can_negate();
    const int n = d.magnitude_width(s);
    const int top = n - int(s.as);
    dot(d.shift, top == 0 ? nand2 : and2, top == 0);
    if (d.can_negate() && width > 1)
        dot(d.shift + 1, top == 0 ? and2 : inv + and2, false);
    for (int i = 1; i < std::min(width, top + int(sign)); ++i) {
        const int x = index_at(s, i);
        const int y = d.doubled() ? index_at(s, i - 1) : zero_index;
        const bool complemented = sign && i == top;
        Area cost;
        if (i == n) {
            // The unsigned magnitude contributes zero at this position.
            cost = inv;
        } else if (x == y) {
            cost = and2 + (d.can_negate() ? xor2 : 0);
        } else if (x == zero_index || y == zero_index) {
            cost = (d.can_negate() || !complemented ? and2 : nand2) + (d.can_negate() ? xor2 : 0);
        } else {
            // AOI22 followed by XNOR implements the two masked choices
            // and conditional complement without a separate inversion.
            cost = aoi22 + (d.can_negate() ? xor2 : complemented ? 0 : inv);
        }
        dot(d.shift + i, cost, complemented);
    }
    return encoder;
}

struct Plan {
    std::vector<Digit> digits;
    Area area = 0;
    Area array = 0;
};

inline Plan choose_digits(const Shape &s)
{
    auto single = [&](int column, int bit) {
        const bool negative = s.bs && bit == s.b - 1 && bit == column;
        return Digit{negative ? Kind::NegBit : Kind::Bit, column, bit, zero_index};
    };
    auto compound = [&](int column, bool prev) {
        const bool tail = column + 1 == s.b;
        return Digit{tail ? s.bs ? Kind::SignedTail : Kind::UnsignedTail : Kind::Pair,
                     column, tail ? column : column + 1, prev ? column - 1 : zero_index};
    };
    const auto carries = [&](int i, bool prev) { return prev && i < s.y && (i < s.b || !s.bs); };
    auto cost = [&](const Digit &d) {
        Area dots = 0;
        const Area encoder = quote_digit(s, d, [&](int, Area area, bool) { dots += area + fa; });
        return encoder + dots;
    };

    // State (i, prev) contains the deferred +b[i-1] at weight 2^i
    // when the preceding segment ended in a signed radix-4 digit.
    // A bit digit discharges it explicitly, while a Booth digit absorbs it.
    struct Choice { Area area = 0; bool pair = false; };
    std::vector<std::array<Choice, 2>> best(s.b + 1);
    if (carries(s.b, true))
        best[s.b][1].area = cost(single(s.b, s.b - 1));
    for (int i = s.b - 1; i >= 0; --i) {
        for (int prev = 0; prev <= 1; ++prev) {
            auto &entry = best[i][prev];
            entry.area = cost(single(i, i)) + best[i + 1][0].area;
            if (prev)
                entry.area += cost(single(i, i - 1));
            if (i + 1 < s.b || prev) {
                const bool tail = i + 1 == s.b;
                const Area pair_area = cost(compound(i, prev)) + (tail ? 0 : best[i + 2][1].area);
                if (pair_area < entry.area)
                    entry = {pair_area, true};
            }
        }
    }

    Quote array(s.y), trial(s.y);
    auto insert = [&](Quote &q, const Digit &d) {
        q.area += quote_digit(s, d, [&](int col, Area area, bool sign) { q.dot(col, area, sign); });
    };
    for (int i = 0; i < s.b; ++i)
        insert(array, single(i, i));
    Plan result;
    result.array = compression_cost(array);
    bool overlap = false;
    for (int i = 0; i < s.b;) {
        if (best[i][overlap].pair) {
            result.digits.push_back(compound(i, overlap));
            overlap = i + 1 < s.b;
            i += 2;
        } else {
            if (overlap)
                result.digits.push_back(single(i, i - 1));
            result.digits.push_back(single(i, i));
            overlap = false;
            ++i;
        }
    }
    if (carries(s.b, overlap))
        result.digits.push_back(single(s.b, s.b - 1));

    for (const auto &digit : result.digits)
        insert(trial, digit);
    result.area = compression_cost(trial);
    return result;
}

// A Booth digit inserts signed weighted bits, including its correction carry.
// The consumer owns sign normalization, constant folding and compression.
void append_digit(const Shape &s, const Digit &d, const SigSpec &a, const SigSpec &b,
                  auto &net, const auto &dot)
{
    const int width = s.y - d.shift;
    if (!d.encoded()) {
        for (int i = 0; i < std::min(s.a, width); ++i)
            dot(d.shift + i, net.and_(a[i], b[d.bit]), (d.kind == Kind::NegBit) != (s.as && i == s.a - 1));
        return;
    }

    const auto previous = d.previous == zero_index ? SigBit(State::S0) : b[d.previous];
    const auto middle = b[d.shift];
    const auto negative = d.can_negate() ? b[d.bit] : SigBit(State::S0);
    const auto one = net.xor_(middle, previous);
    SigBit two(State::S0);
    if (d.kind == Kind::Pair)
        two = d.previous == zero_index ? net.and_(net.neg(middle), negative) :
            net.and_(net.neg(one), net.xor_(middle, negative));
    else if (d.kind == Kind::UnsignedTail)
        two = net.and_(middle, previous);

    const bool sign = s.as || d.can_negate();
    const int top = d.magnitude_width(s) - int(s.as);

    // (m0 xor neg) + neg = m0 + 2*(neg & ~m0). A signed
    // one-bit magnitude instead uses -(m0 xor neg) + neg.
    const auto lsb = net.and_(one, a[0]);
    dot(d.shift, lsb, top == 0);
    if (d.can_negate() && width > 1)
        dot(d.shift + 1, net.and_(negative, top == 0 ? lsb : net.neg(lsb)));
    auto at = [&](int i) {
        const int index = index_at(s, i);
        return index == zero_index ? SigBit(State::S0) : a[index];
    };
    for (int i = 1; i < std::min(width, top + int(sign)); ++i) {
        const auto x = at(i);
        const auto y = d.doubled() ? at(i - 1) : SigBit(State::S0);
        const auto magnitude = x == y ? net.and_(x, net.or_(one, two)) :
            net.or_(net.and_(one, x), net.and_(two, y));
        dot(d.shift + i, net.xor_(magnitude, negative), sign && i == top);
    }
}

} // namespace mixed_rows

YOSYS_NAMESPACE_END
