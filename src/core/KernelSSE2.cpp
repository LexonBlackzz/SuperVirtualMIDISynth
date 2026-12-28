// The v4 voice kernel, four frames per chunk on SSE2.
#include "core/Kernel.h"

#include <cstring>
#include <emmintrin.h>

namespace svms::core {
namespace sse2 {

constexpr int kW = 4;
constexpr float kUnit = 1.0f / 2147483648.0f;
using F = __m128;
inline F Set1(float x) { return _mm_set1_ps(x); }
inline F Load(const float* p) { return _mm_loadu_ps(p); }
inline void Store(float* p, F x) { _mm_storeu_ps(p, x); }
inline F Add(F a, F b) { return _mm_add_ps(a, b); }
inline F Mul(F a, F b) { return _mm_mul_ps(a, b); }
inline F MulAdd(F a, F b, F c) { return _mm_add_ps(_mm_mul_ps(a, b), c); }
inline F Min(F a, F b) { return _mm_min_ps(a, b); }
inline F Max(F a, F b) { return _mm_max_ps(a, b); }
inline float First(F a) { return _mm_cvtss_f32(a); }
template <int K> inline F Lane(F a) { return _mm_shuffle_ps(a, a, _MM_SHUFFLE(K, K, K, K)); }

// No gather on SSE2: each lane reads its sample and right neighbour as one
// 32-bit word.  Their difference and the sample itself come out at 2^16 times
// the stored value (kUnit).
template <int N> inline void Fetch(const int16_t* const (&src)[N], uint64_t pos, const uint64_t* stepK, F (&out)[N]) {
    uint32_t idx[kW], frac[kW];
    for (int k = 0; k < kW; ++k) {
        const uint64_t p = pos + stepK[k];
        idx[k] = uint32_t(p >> 32);
        frac[k] = uint32_t(p) >> 8;
    }
    const __m128 w = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set_epi32(int(frac[3]), int(frac[2]), int(frac[1]), int(frac[0]))),
                                _mm_set1_ps(1.0f / 256.0f));
    for (int i = 0; i < N; ++i) {
        int pair[kW];
        for (int k = 0; k < kW; ++k) std::memcpy(&pair[k], src[i] + idx[k], sizeof(int));
        const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pair));
        const __m128 s0 = _mm_cvtepi32_ps(_mm_slli_epi32(p, 16));
        const __m128 d = _mm_cvtepi32_ps(_mm_madd_epi16(p, _mm_set1_epi32(0x0001ffff)));   // s1 - s0
        out[i] = _mm_add_ps(s0, _mm_mul_ps(d, w));
    }
}

// The row filter's primitives (Kernel.inl).
#define SVMS_KERNEL_ROWS 1
inline F Quad(const float* const* p, uint32_t n) { return _mm_loadu_ps(p[0] + n); }
inline void Turn4(F (&v)[4]) { _MM_TRANSPOSE4_PS(v[0], v[1], v[2], v[3]); }
inline void AddFold(float* dst, F v) { _mm_storeu_ps(dst, _mm_add_ps(_mm_loadu_ps(dst), v)); }

#include "core/Kernel.inl"

}  // namespace sse2

RunFn Sse2Run() { return &sse2::Run; }
FilterRowsFn Sse2FilterRows() { return &sse2::FilterRows; }

}  // namespace svms::core
