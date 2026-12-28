// The v4 voice kernel, sixteen frames per chunk on AVX-512 (AVX512F only).
#include "core/Kernel.h"

#include <immintrin.h>

namespace svms::core {
namespace avx512 {

constexpr int kW = 16;
constexpr float kUnit = 1.0f / 32768.0f;
using F = __m512;
inline F Set1(float x) { return _mm512_set1_ps(x); }
inline F Load(const float* p) { return _mm512_loadu_ps(p); }
inline void Store(float* p, F x) { _mm512_storeu_ps(p, x); }
inline F Add(F a, F b) { return _mm512_add_ps(a, b); }
inline F Mul(F a, F b) { return _mm512_mul_ps(a, b); }
inline F MulAdd(F a, F b, F c) { return _mm512_fmadd_ps(a, b, c); }
inline F Min(F a, F b) { return _mm512_min_ps(a, b); }
inline F Max(F a, F b) { return _mm512_max_ps(a, b); }
inline float First(F a) { return _mm512_cvtss_f32(a); }
template <int K> inline F Lane(F a) { return _mm512_permutexvar_ps(_mm512_set1_epi32(K), a); }

// Sixteen 32.32 positions -> sixteen indices and weights, as on AVX2, and per
// lane one 32-bit word with its sample and right neighbour.  When the chunk
// reads at most 32 neighbouring samples, one masked load holds them all (it
// reads one sample past the last at most: padding) and each word is put
// together from the two 32-bit halves it may straddle; otherwise a gather.
template <int N> inline void Fetch(const int16_t* const (&src)[N], uint64_t pos, const uint64_t* stepK, F (&out)[N]) {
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
    const bool dense = need <= 32u;
    const __mmask16 m = __mmask16((1u << ((need + 1u) / 2u & 31u)) - 1u);
    const __m512i rel = _mm512_sub_epi32(idx, _mm512_set1_epi32(int(i0)));
    const __m512i lo = _mm512_srli_epi32(rel, 1), hi = _mm512_add_epi32(lo, one);
    const __m512i down = _mm512_slli_epi32(_mm512_and_si512(rel, one), 4), up = _mm512_sub_epi32(_mm512_set1_epi32(32), down);
    for (int i = 0; i < N; ++i) {
        __m512i p;
        if (dense) {
            const __m512i t = _mm512_maskz_loadu_epi32(m, src[i] + i0);
            p = _mm512_or_si512(_mm512_srlv_epi32(_mm512_permutexvar_epi32(lo, t), down),
                                _mm512_sllv_epi32(_mm512_permutexvar_epi32(hi, t), up));   // (a shift by 32 gives 0)
        } else {
            p = _mm512_i32gather_epi32(idx, reinterpret_cast<const int*>(src[i]), 2);
        }
        const __m512 s0 = _mm512_cvtepi32_ps(_mm512_srai_epi32(_mm512_slli_epi32(p, 16), 16));
        const __m512 s1 = _mm512_cvtepi32_ps(_mm512_srai_epi32(p, 16));
        out[i] = _mm512_fmadd_ps(_mm512_sub_ps(s1, s0), w, s0);
    }
}

// The row filter's primitives (Kernel.inl).
#define SVMS_KERNEL_ROWS 1
inline F Quad(const float* const* p, uint32_t n) {
    F v = _mm512_castps128_ps512(_mm_loadu_ps(p[0] + n));
    v = _mm512_insertf32x4(v, _mm_loadu_ps(p[1] + n), 1);
    v = _mm512_insertf32x4(v, _mm_loadu_ps(p[2] + n), 2);
    return _mm512_insertf32x4(v, _mm_loadu_ps(p[3] + n), 3);
}
inline void Turn4(F (&v)[4]) {
    const F t0 = _mm512_unpacklo_ps(v[0], v[1]), t1 = _mm512_unpackhi_ps(v[0], v[1]);
    const F t2 = _mm512_unpacklo_ps(v[2], v[3]), t3 = _mm512_unpackhi_ps(v[2], v[3]);
    v[0] = _mm512_shuffle_ps(t0, t2, 0x44); v[1] = _mm512_shuffle_ps(t0, t2, 0xee);
    v[2] = _mm512_shuffle_ps(t1, t3, 0x44); v[3] = _mm512_shuffle_ps(t1, t3, 0xee);
}
inline void AddFold(float* dst, F v) {
    const __m128 a = _mm_add_ps(_mm512_castps512_ps128(v), _mm512_extractf32x4_ps(v, 1));
    const __m128 b = _mm_add_ps(_mm512_extractf32x4_ps(v, 2), _mm512_extractf32x4_ps(v, 3));
    _mm_storeu_ps(dst, _mm_add_ps(_mm_loadu_ps(dst), _mm_add_ps(a, b)));
}

#include "core/Kernel.inl"

}  // namespace avx512

RunFn Avx512Run() { return &avx512::Run; }
FilterRowsFn Avx512FilterRows() { return &avx512::FilterRows; }

}  // namespace svms::core
