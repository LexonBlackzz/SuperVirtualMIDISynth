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
template <int K> inline F Lane(F a) { return _mm256_permutevar8x32_ps(a, _mm256_set1_epi32(K)); }

// Eight 32.32 positions -> eight indices and weights.  When the eight frames
// read at most 16 neighbouring samples (a step under about 2), plain loads and
// in-register shuffles fetch them; otherwise two gathers read each sample and
// its right neighbour.  Same samples, same arithmetic.  The halves of a stereo
// pair (N = 2) share the positions and weights.  The
// store's 8 frames of padding keep every read in bounds: ChunkRun keeps
// idx7 + 1 < end, and a load runs at most 7 past idx7 + 1.
template <int N> inline void Fetch(const float* const (&src)[N], uint64_t pos, const uint64_t* stepK, F (&out)[N]) {
    const __m256i base = _mm256_set1_epi64x(int64_t(pos));
    const __m256i p0 = _mm256_add_epi64(base, _mm256_load_si256(reinterpret_cast<const __m256i*>(stepK)));
    const __m256i p1 = _mm256_add_epi64(base, _mm256_load_si256(reinterpret_cast<const __m256i*>(stepK + 4)));
    const __m256i split = _mm256_setr_epi32(1, 3, 5, 7, 0, 2, 4, 6);
    const __m256i a = _mm256_permutevar8x32_epi32(p0, split), b = _mm256_permutevar8x32_epi32(p1, split);
    const __m256i idx = _mm256_permute2x128_si256(a, b, 0x20);
    const __m256i frac = _mm256_permute2x128_si256(a, b, 0x31);
    const __m256 w = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(frac, 8)), _mm256_set1_ps(1.0f / 16777216.0f));
    const uint32_t i0 = uint32_t(pos >> 32);
    const uint32_t span = uint32_t((pos + stepK[7]) >> 32) - i0 + 1u;   // idx7 + 1 - i0
    if (span < 16u) {
        const __m256i rel = _mm256_sub_epi32(idx, _mm256_set1_epi32(int(i0)));
        const __m256i rel1 = _mm256_add_epi32(rel, _mm256_set1_epi32(1));
        const __m256i seven = _mm256_set1_epi32(7);
        for (int i = 0; i < N; ++i) {
            const float* const s = src[i];
            const __m256 t0 = _mm256_loadu_ps(s + i0);
            __m256 s0, s1;
            if (span < 8u) {
                s0 = _mm256_permutevar8x32_ps(t0, rel);
                s1 = _mm256_permutevar8x32_ps(t0, rel1);
            } else {
                const __m256 t1 = _mm256_loadu_ps(s + i0 + 8u);
                s0 = _mm256_blendv_ps(_mm256_permutevar8x32_ps(t0, rel), _mm256_permutevar8x32_ps(t1, rel),
                                      _mm256_castsi256_ps(_mm256_cmpgt_epi32(rel, seven)));
                s1 = _mm256_blendv_ps(_mm256_permutevar8x32_ps(t0, rel1), _mm256_permutevar8x32_ps(t1, rel1),
                                      _mm256_castsi256_ps(_mm256_cmpgt_epi32(rel1, seven)));
            }
            out[i] = _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), w, s0);
        }
    } else {
        for (int i = 0; i < N; ++i) {
            const __m256 s0 = _mm256_i32gather_ps(src[i], idx, 4);
            const __m256 s1 = _mm256_i32gather_ps(src[i] + 1, idx, 4);
            out[i] = _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), w, s0);
        }
    }
}

#include "core/Kernel.inl"

}  // namespace avx2

RunFn Avx2Run() { return &avx2::Run; }

}  // namespace svms::core
