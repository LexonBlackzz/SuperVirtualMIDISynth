// The v4 voice kernel, eight frames per chunk on AVX2.
#include "core/Kernel.h"

#include <immintrin.h>

namespace svms::core {
namespace avx2 {

constexpr int kW = 8;
using F = __m256;
inline F Set1(float x) { return _mm256_set1_ps(x); }
inline F Load(const float* p) { return _mm256_loadu_ps(p); }
inline void Store(float* p, F x) { _mm256_storeu_ps(p, x); }
inline F Add(F a, F b) { return _mm256_add_ps(a, b); }
inline F Mul(F a, F b) { return _mm256_mul_ps(a, b); }
inline F MulAdd(F a, F b, F c) { return _mm256_fmadd_ps(a, b, c); }
inline F Min(F a, F b) { return _mm256_min_ps(a, b); }
inline F Max(F a, F b) { return _mm256_max_ps(a, b); }
inline float Last(F a) {
    const __m128 hi = _mm256_extractf128_ps(a, 1);
    return _mm_cvtss_f32(_mm_shuffle_ps(hi, hi, _MM_SHUFFLE(3, 3, 3, 3)));
}

// Eight 32.32 positions -> eight indices and weights, then one 32-bit gather
// per lane reads a sample and its right neighbour (the store's 8 frames of
// padding keep the last neighbour in bounds).
inline F Fetch(const int16_t* s, uint64_t pos, const uint64_t* stepK) {
    const __m256i base = _mm256_set1_epi64x(int64_t(pos));
    const __m256i p0 = _mm256_add_epi64(base, _mm256_load_si256(reinterpret_cast<const __m256i*>(stepK)));
    const __m256i p1 = _mm256_add_epi64(base, _mm256_load_si256(reinterpret_cast<const __m256i*>(stepK + 4)));
    const __m256i split = _mm256_setr_epi32(1, 3, 5, 7, 0, 2, 4, 6);
    const __m256i a = _mm256_permutevar8x32_epi32(p0, split), b = _mm256_permutevar8x32_epi32(p1, split);
    const __m256i idx = _mm256_permute2x128_si256(a, b, 0x20);
    const __m256i frac = _mm256_permute2x128_si256(a, b, 0x31);
    const __m256 w = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(frac, 8)), _mm256_set1_ps(1.0f / 16777216.0f));
    const __m256i words = _mm256_i32gather_epi32(reinterpret_cast<const int*>(s), idx, 2);
    const __m256 scale = _mm256_set1_ps(1.0f / 32768.0f);
    const __m256 s0 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srai_epi32(_mm256_slli_epi32(words, 16), 16)), scale);
    const __m256 s1 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srai_epi32(words, 16)), scale);
    return _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), w, s0);
}

#include "core/Kernel.inl"

}  // namespace avx2

RunFn Avx2Run() { return &avx2::Run; }

}  // namespace svms::core
