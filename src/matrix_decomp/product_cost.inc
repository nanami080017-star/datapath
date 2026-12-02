// Matrix routing uses its existing 1e-4 area unit. Only product prices
// come from the shared kernel quote.
struct ProductCost {
    static constexpr int mux = 37544;
    product_arithmetic::ProductPrices prices;

    int64_t operator()(int a, int b, int width, bool sign)
    {
        return prices(a, b, width, sign, product_arithmetic::Narrow::Radix8).area / 100;
    }

    static bool booth(int a, int b, int width, bool sign)
    {
        using namespace product_arithmetic;
        return product_kernel({a, b, width, sign, sign}, Narrow::Radix8) != Kernel::Generic;
    }
};
