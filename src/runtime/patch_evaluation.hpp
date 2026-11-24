#pragma once

#include <array>
#include <cstddef>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace nekomote::runtime::detail
{
struct PatchControl
{
    double x{0}, y{0};
};
using PreparedPatch = std::array<PatchControl, 16>;

inline std::array<double, 4> bernstein(double t) noexcept
{
    const double s = 1 - t;
    return {s * s * s, 3 * t * s * s, 3 * t * t * s, t * t * t};
}

// Keep the same row-major double accumulation for stored float controls and
// controls promoted once by scene evaluation. Reassociation changes saved bits.
template <typename Point>
std::array<double, 2> evaluate_precise(const std::array<Point, 16>& patch, double u,
                                       double v) noexcept
{
    const auto bx = bernstein(u), by = bernstein(v);
    std::array<double, 2> result{};
    for (std::size_t y = 0; y < 4; ++y)
        for (std::size_t x = 0; x < 4; ++x)
        {
            const double weight = bx[x] * by[y];
            result[0] += static_cast<double>(patch[y * 4 + x].x) * weight;
            result[1] += static_cast<double>(patch[y * 4 + x].y) * weight;
        }
    return result;
}

// 跨 4 个网格顶点 SoA 并行求解双三次 Bernstein 曲面：每条通道严格维持与标量 evaluate_precise 完全相同的行主序累加顺序，实现零重结合逐比特等价加速。
inline void evaluate_precise_4(const PreparedPatch& patch, const double u[4], const double v[4],
                               double out_x[4], double out_y[4]) noexcept
{
#if defined(__AVX2__)
    const __m256d one = _mm256_set1_pd(1.0);
    const __m256d three = _mm256_set1_pd(3.0);
    const __m256d u4 = _mm256_loadu_pd(u);
    const __m256d v4 = _mm256_loadu_pd(v);
    const __m256d su = _mm256_sub_pd(one, u4);
    const __m256d sv = _mm256_sub_pd(one, v4);

    const __m256d bx[4] = {
        _mm256_mul_pd(_mm256_mul_pd(su, su), su),
        _mm256_mul_pd(_mm256_mul_pd(_mm256_mul_pd(three, u4), su), su),
        _mm256_mul_pd(_mm256_mul_pd(_mm256_mul_pd(three, u4), u4), su),
        _mm256_mul_pd(_mm256_mul_pd(u4, u4), u4),
    };
    const __m256d by[4] = {
        _mm256_mul_pd(_mm256_mul_pd(sv, sv), sv),
        _mm256_mul_pd(_mm256_mul_pd(_mm256_mul_pd(three, v4), sv), sv),
        _mm256_mul_pd(_mm256_mul_pd(_mm256_mul_pd(three, v4), v4), sv),
        _mm256_mul_pd(_mm256_mul_pd(v4, v4), v4),
    };

    __m256d rx = _mm256_setzero_pd();
    __m256d ry = _mm256_setzero_pd();
    for (std::size_t y = 0; y < 4; ++y)
    {
        for (std::size_t x = 0; x < 4; ++x)
        {
            const __m256d w = _mm256_mul_pd(bx[x], by[y]);
            const __m256d px = _mm256_set1_pd(patch[y * 4 + x].x);
            const __m256d py = _mm256_set1_pd(patch[y * 4 + x].y);
#if defined(__FMA__)
            rx = _mm256_fmadd_pd(px, w, rx);
            ry = _mm256_fmadd_pd(py, w, ry);
#else
            rx = _mm256_add_pd(rx, _mm256_mul_pd(px, w));
            ry = _mm256_add_pd(ry, _mm256_mul_pd(py, w));
#endif
        }
    }
    _mm256_storeu_pd(out_x, rx);
    _mm256_storeu_pd(out_y, ry);
#else
    for (int k = 0; k < 4; ++k)
    {
        const auto r = evaluate_precise(patch, u[k], v[k]);
        out_x[k] = r[0];
        out_y[k] = r[1];
    }
#endif
}
} // namespace nekomote::runtime::detail
