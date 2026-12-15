// The v4 voice kernel, four frames per chunk on SSE2.
#include "core/Kernel.h"

#include <emmintrin.h>

namespace svms::core {
namespace sse2 {

constexpr int kW = 4;

inline void Fetch(const int16_t* s, const uint32_t* idx, const float* w, float* x) {
    // No gather on SSE2: the two neighbours come in as one 32-bit word each.
    alignas(16) int32_t pair[kW];
    for (int k = 0; k < kW; ++k) {
        const int16_t* p = s + idx[k];
        const uint32_t word = uint32_t(uint16_t(p[0])) | uint32_t(uint16_t(p[1])) << 16;
        pair[k] = int32_t(word);
    }
    const __m128i words = _mm_load_si128(reinterpret_cast<const __m128i*>(pair));
    const __m128 scale = _mm_set1_ps(1.0f / 32768.0f);
    const __m128 s0 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srai_epi32(_mm_slli_epi32(words, 16), 16)), scale);
    const __m128 s1 = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srai_epi32(words, 16)), scale);
    _mm_store_ps(x, _mm_add_ps(s0, _mm_mul_ps(_mm_sub_ps(s1, s0), _mm_load_ps(w))));
}

#include "core/Kernel.inl"

}  // namespace sse2

RunFn Sse2Run() { return &sse2::Run; }

}  // namespace svms::core
