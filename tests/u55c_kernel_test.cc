#include <algorithm>
#include <cstddef>
#include <iostream>
#include <vector>

extern "C" void drex_matmul(const float *, const float *, float *, unsigned, unsigned, unsigned, unsigned);

namespace {
// The RTL co-simulation adapter uses bounded ports. The native version
// also checks the full provider limits without generating huge traces.
#ifdef DREX_RTL_TEST
constexpr unsigned kElements = 4096;
#else
constexpr unsigned kElements = 512 * 512;
#endif

bool Check(unsigned first, unsigned rows, unsigned inner, unsigned columns) {
    const auto end = first + rows;
    if (end * inner > kElements || inner * columns > kElements || end * columns > kElements) {
        return false;
    }
    std::vector<float> a(kElements), b(kElements), c(kElements, -999.0F);
    for (unsigned i = 0; i < end * inner; ++i) {
        a[i] = static_cast<float>((i * 13 + 3) % 17) - 8.0F;
    }
    for (unsigned i = 0; i < inner * columns; ++i) {
        b[i] = (static_cast<float>((i * 5 + 7) % 13) - 6.0F) * 0.125F;
    }
    drex_matmul(a.data(), b.data(), c.data(), first, rows, inner, columns);
    if (end > 512 || inner > 512 || columns > 512) {
        return std::all_of(c.begin(), c.end(), [](float f) { return f == -999.0F; });
    }
    for (unsigned i = first; i < end; ++i) {
        for (unsigned j = 0; j < columns; ++j) {
            float expected = 0;
            for (unsigned k = 0; k < inner; ++k) {
                expected += a[i * inner + k] * b[k * columns + j];
            }
            if (c[i * columns + j] != expected) {
                std::cerr << "wrong product at row " << i << " column " << j << '\n';
                return false;
            }
        }
    }
    const auto intact = [](float f) { return f == -999.0F; };
    const auto stride = static_cast<std::ptrdiff_t>(columns);
    return std::all_of(c.begin(), c.begin() + first * stride, intact) &&
           std::all_of(c.begin() + end * stride, c.end(), intact);
}

} // namespace

int main() {
    if (!Check(0, 1, 1, 1) || !Check(1, 2, 3, 2) || !Check(32, 1, 17, 7) ||
        !Check(3, 5, 11, 19) || !Check(1, 2, 8, 16) || !Check(33, 32, 49, 55) ||
        !Check(511, 1, 8, 8) || !Check(7, 1, 512, 8) || !Check(7, 1, 8, 512) ||
        !Check(0, 65, 17, 7) || !Check(0, 1, 512, 1)) {
        return 1;
    }
#ifndef DREX_RTL_TEST
    if (!Check(511, 1, 512, 512) || !Check(0, 32, 512, 511) || !Check(0, 512, 1, 512) ||
        !Check(0, 513, 1, 1) || !Check(512, 1, 1, 1) || !Check(0, 1, 513, 1) || !Check(0, 1, 1, 513)) {
        return 1;
    }
#endif
    std::cout << "DReX HLS: products, partial lanes and untouched rows verified\n";
    return 0;
}
