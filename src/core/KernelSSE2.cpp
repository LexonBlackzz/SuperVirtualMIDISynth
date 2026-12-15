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

// No gather on SSE2: each lane reads its sample and right neighbour as one
// 32-bit word, built straight into registers.
inline F Fetch(const int16_t* s, uint64_t pos, const uint64_t* stepK) {
    uint32_t word[kW], frac[kW];
    for (int k = 0; k < kW; ++k) {
        const uint64_t p = pos + stepK[k];
        const int16_t* at = s + uint32_t(p >> 32);
        word[k] = uint32_t(uint16_t(at[0])) | uint32_t(uint16_t(at[1])) << 16;
        frac[k] = uint32_t(p) >> 8;
    }
    const __m128i words = _mm_set_epi32(int(word[3]), int(word[2]), int(word[1]), int(word[0]));
    const __m128 w = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set_epi32(int(frac[3]), int(frac[2]), int(frac[1]), int(frac[0]))),
                                _mm_set1_ps(1.0f / 16777216.0f));
    const __m128 scale = _mm_set1_ps(1.0f / 32768.0f);
    const __m128 s0 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_slli_epi32(words, 16), 16)), scale);
    const __m128 s1 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srai_epi32(words, 16)), scale);
    return _mm_add_ps(s0, _mm_mul_ps(_mm_sub_ps(s1, s0), w));
}

#include "core/Kernel.inl"

}  // namespace sse2

RunFn Sse2Run() { return &sse2::Run; }

}  // namespace svms::core
