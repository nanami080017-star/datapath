#pragma once

#include <set>
#include "../../product_arithmetic/product_shape.h"

namespace xls_share {

// The dedicated wide Booth cells have a different kernel. Keep their existing
// quote until actual wide Booth logic is available at this early word stage.
static bool keep_wide_booth_quote(int a, int b, int width, bool sign, bool negative)
{
    return !negative && product_arithmetic::ProductShape{a, b, width, sign, sign}.is_wide_booth();
}

template<class VisitTerms, class Input>
static std::vector<int> protected_columns(int width, BitCost &cost, VisitTerms visit, Input input)
{
    ++cost.protected_maccs;
    std::vector<std::set<int>> columns(width);
    std::vector<std::int64_t> constant(width);
    auto insert = [&](int bit, int weight) {
        for (auto it = columns.begin() + std::min(weight, width); bit && it != columns.end(); ++it) {
            auto [position, fresh] = it->insert(bit);
            if (fresh)
                break;
            // Two copies of x are one copy in the next column.
            it->erase(position);
        }
    };
    auto append = [&](int bit, int weight, bool negative) {
        if (bit == 0)
            return;
        if (bit == 1) {
            constant[weight] += negative ? -1 : 1;
            return;
        }
        // -x = ~x - 1. Normalize the signed column offset modulo 2^width.
        if (negative) {
            bit = cost.inv(bit);
            --constant[weight];
        }
        insert(bit, weight);
    };
    visit([&](const auto &a, const auto &b, bool sign, bool negative) {
        for (int i = 0; i < std::min(GetSize(a), width); ++i) {
            const bool sign_a = sign && i + 1 == GetSize(a);
            const int left = input(a[i]).second;
            if (b.empty()) {
                append(left, i, negative ^ sign_a);
                continue;
            }
            for (int j = 0; j < std::min(GetSize(b), width - i); ++j) {
                const bool sign_b = sign && j + 1 == GetSize(b);
                append(cost.both(left, input(b[j]).second), i + j, negative ^ sign_a ^ sign_b);
            }
        }
    });

    std::vector<int> output;
    output.reserve(width);
    for (int i = 0; i < width; ++i) {
        const int parity = (constant[i] % 2 + 2) % 2;
        if (i + 1 < width)
            constant[i + 1] += (constant[i] - parity) / 2;
        insert(parity, i);

        auto &dots = columns[i];
        auto take = [&] {
            const int bit = *dots.begin();
            dots.erase(dots.begin());
            return bit;
        };
        while (dots.size() > 1) {
            const int a = take();
            const int b = take();
            const int c = dots.empty() ? 0 : take();
            const auto [sum, carry] = cost.protected_counter(a, b, c);
            insert(sum, i);
            insert(carry, i + 1);
        }
        output.push_back(dots.empty() ? 0 : *dots.begin());
    }
    return output;
}

} // namespace xls_share
