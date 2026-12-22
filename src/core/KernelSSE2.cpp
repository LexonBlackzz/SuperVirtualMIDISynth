// The v4 voice kernel, four frames per chunk on SSE2.
#include "core/Kernel.h"

#include <emmintrin.h>

namespace svms::core {
namespace sse2 {

constexpr int kW = 4;
using F = __m128;
inline F Set1(float x) { return _mm_set1_ps(x); }
inline F Load(const float* p) { return _mm_loadu_ps(p); }
inline void Store(float* p, F x) { _mm_storeu_ps(p, x); }
inline F Add(F a, F b) { return _mm_add_ps(a, b); }
inline F Mul(F a, F b) { return _mm_mul_ps(a, b); }
inline F MulAdd(F a, F b, F c) { return _mm_add_ps(_mm_mul_ps(a, b), c); }
inline F Min(F a, F b) { return _mm_min_ps(a, b); }
inline F Max(F a, F b) { return _mm_max_ps(a, b); }
inline float Last(F a) { return _mm_cvtss_f32(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 3, 3, 3))); }
template <int K> inline F Lane(F a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(K, K, K, K)); }

// No gather on SSE2: each lane reads its sample and right neighbour as one
// 32-bit word, built straight into registers.
template <int N> inline void Fetch(const float* const (&src)[N], uint64_t pos, const uint64_t* stepK, F (&out)[N]) {
    uint32_t idx[kW], frac[kW];
    for (int k = 0; k < kW; ++k) {
        const uint64_t p = pos + stepK[k];
        idx[k] = uint32_t(p >> 32);
        frac[k] = uint32_t(p) >> 8;
    }
    const __m128 w = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set_epi32(int(frac[3]), int(frac[2]), int(frac[1]), int(frac[0]))),
                                _mm_set1_ps(1.0f / 16777216.0f));
    for (int i = 0; i < N; ++i) {
        float a0[kW], a1[kW];
        for (int k = 0; k < kW; ++k) {
            const float* at = src[i] + idx[k];
            a0[k] = at[0];
            a1[k] = at[1];
        }
        const __m128 s0 = _mm_loadu_ps(a0), s1 = _mm_loadu_ps(a1);
        out[i] = _mm_add_ps(s0, _mm_mul_ps(_mm_sub_ps(s1, s0), w));
    }
}

#include "core/Kernel.inl"

}  // namespace sse2

RunFn Sse2Run() { return &sse2::Run; }

}  // namespace svms::core
