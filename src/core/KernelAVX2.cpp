// The v4 voice kernel, eight frames per chunk on AVX2.
#include "core/Kernel.h"

#include <immintrin.h>

namespace svms::core {
namespace avx2 {

constexpr int kW = 8;

inline void Fetch(const int16_t* s, const uint32_t* idx, const float* w, float* x) {
    // One 32-bit gather per lane reads a sample and its right neighbour; the
    // store's 8 frames of padding keep the last neighbour in bounds.
    const __m256i at = _mm256_load_si256(reinterpret_cast<const __m256i*>(idx));
    const __m256i words = _mm256_i32gather_epi32(reinterpret_cast<const int*>(s), at, 2);
    const __m256 scale = _mm256_set1_ps(1.0f / 32768.0f);
    const __m256 s0 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srai_epi32(_mm256_slli_epi32(words, 16), 16)), scale);
    const __m256 s1 = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srai_epi32(words, 16)), scale);
    _mm256_store_ps(x, _mm256_add_ps(s0, _mm256_mul_ps(_mm256_sub_ps(s1, s0), _mm256_load_ps(w))));
}

#include "core/Kernel.inl"

}  // namespace avx2

RunFn Avx2Run() { return &avx2::Run; }

}  // namespace svms::core
