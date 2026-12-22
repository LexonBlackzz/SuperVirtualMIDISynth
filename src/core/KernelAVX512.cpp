// The v4 voice kernel, sixteen frames per chunk on AVX-512 (AVX512F only).
#include "core/Kernel.h"

#include <immintrin.h>

namespace svms::core {
namespace avx512 {

constexpr int kW = 16;
using F = __m512;
inline F Set1(float x) { return _mm512_set1_ps(x); }
inline F Load(const float* p) { return _mm512_loadu_ps(p); }
inline void Store(float* p, F x) { _mm512_storeu_ps(p, x); }
inline F Add(F a, F b) { return _mm512_add_ps(a, b); }
inline F Mul(F a, F b) { return _mm512_mul_ps(a, b); }
inline F MulAdd(F a, F b, F c) { return _mm512_fmadd_ps(a, b, c); }
inline F Min(F a, F b) { return _mm512_min_ps(a, b); }
inline F Max(F a, F b) { return _mm512_max_ps(a, b); }
inline float Last(F a) {
    const __m128 hi = _mm512_extractf32x4_ps(a, 3);
    return _mm_cvtss_f32(_mm_shuffle_ps(hi, hi, _MM_SHUFFLE(3, 3, 3, 3)));
}
template <int K> inline F Lane(F a) { return _mm512_permutexvar_ps(_mm512_set1_epi32(K), a); }

// Sixteen 32.32 positions -> sixteen indices and weights, as on AVX2.  When
// the chunk reads at most 32 neighbouring samples, two masked loads (which
// read only the samples the chunk needs, so no padding is assumed) and
// two-register permutes fetch them; otherwise two gathers.
template <int N> inline void Fetch(const float* const (&src)[N], uint64_t pos, const uint64_t* stepK, F (&out)[N]) {
    const __m512i base = _mm512_set1_epi64(int64_t(pos));
    const __m512i p0 = _mm512_add_epi64(base, _mm512_loadu_si512(stepK));
    const __m512i p1 = _mm512_add_epi64(base, _mm512_loadu_si512(stepK + 8));
    const __m512i odd = _mm512_setr_epi32(1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31);
    const __m512i one = _mm512_set1_epi32(1);
    const __m512i idx = _mm512_permutex2var_epi32(p0, odd, p1);
    const __m512i frac = _mm512_permutex2var_epi32(p0, _mm512_sub_epi32(odd, one), p1);
    const __m512 w = _mm512_mul_ps(_mm512_cvtepi32_ps(_mm512_srli_epi32(frac, 8)), _mm512_set1_ps(1.0f / 16777216.0f));
    const uint32_t i0 = uint32_t(pos >> 32);
    const uint32_t need = uint32_t((pos + stepK[15]) >> 32) - i0 + 2u;   // samples i0 .. idx15 + 1
    if (need <= 32u) {
        const __mmask16 m0 = need >= 16u ? __mmask16(0xffffu) : __mmask16((1u << need) - 1u);
        const __mmask16 m1 = need > 16u ? __mmask16((1u << (need - 16u)) - 1u) : __mmask16(0u);
        const __m512i rel = _mm512_sub_epi32(idx, _mm512_set1_epi32(int(i0)));
        const __m512i rel1 = _mm512_add_epi32(rel, one);
        for (int i = 0; i < N; ++i) {
            const float* const s = src[i];
            const __m512 t0 = _mm512_maskz_loadu_ps(m0, s + i0), t1 = _mm512_maskz_loadu_ps(m1, s + i0 + 16u);
            const __m512 s0 = _mm512_permutex2var_ps(t0, rel, t1), s1 = _mm512_permutex2var_ps(t0, rel1, t1);
            out[i] = _mm512_fmadd_ps(_mm512_sub_ps(s1, s0), w, s0);
        }
    } else {
        for (int i = 0; i < N; ++i) {
            const __m512 s0 = _mm512_i32gather_ps(idx, src[i], 4), s1 = _mm512_i32gather_ps(idx, src[i] + 1, 4);
            out[i] = _mm512_fmadd_ps(_mm512_sub_ps(s1, s0), w, s0);
        }
    }
}

#include "core/Kernel.inl"

}  // namespace avx512

RunFn Avx512Run() { return &avx512::Run; }

}  // namespace svms::core
