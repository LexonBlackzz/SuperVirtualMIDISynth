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
inline float First(F a) { return _mm256_cvtss_f32(a); }
template <int K> inline F Lane(F a) { return _mm256_permutevar8x32_ps(a, _mm256_set1_epi32(K)); }

// The read position of a run (Kernel.inl).  The eight positions live as separate
// index and fraction vectors, so moving on is an add with carry and nothing is
// shuffled.  Up to two samples per frame, each group of four frames reads at
// most eight neighbours: plain loads and in-lane shuffles fetch them, which
// efficiency cores run far faster than lane-crossing ones.  Steeper steps
// gather.  The store's 8 frames of padding keep every read in bounds: ChunkRun
// keeps idx7 + 1 < end, and a load runs at most 4 past idx7 + 1.
#define SVMS_KERNEL_CURSOR
struct Cursor {
    __m256i idx, frac, addIdx, addFrac;
    uint64_t pos, chunk, half, step;
    Cursor(uint64_t p, uint64_t s) : pos(p), chunk(s * 8u), half(s * 4u), step(s) {
        alignas(32) uint32_t i[kW], f[kW];
        for (int j = 0; j < kW; ++j) {
            const uint64_t at = p + s * uint64_t(j);
            i[j] = uint32_t(at >> 32);
            f[j] = uint32_t(at);
        }
        idx = _mm256_load_si256(reinterpret_cast<const __m256i*>(i));
        frac = _mm256_load_si256(reinterpret_cast<const __m256i*>(f));
        addIdx = _mm256_set1_epi32(int(uint32_t(chunk >> 32) + 1u));   // the carry takes the one back
        addFrac = _mm256_set1_epi32(int(uint32_t(chunk)));
    }
    void Next() {
        pos += chunk;
        frac = _mm256_add_epi32(frac, addFrac);
        const __m256i noCarry = _mm256_cmpeq_epi32(_mm256_max_epu32(frac, addFrac), frac);
        idx = _mm256_add_epi32(_mm256_add_epi32(idx, addIdx), noCarry);
    }
    static __m256 Load2(const float* a, const float* b) {
        return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(a)), _mm_loadu_ps(b), 1);
    }
    template <int N> void Read(const float* const (&src)[N], F (&out)[N]) const {
        const __m256 w = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(frac, 8)), _mm256_set1_ps(1.0f / 16777216.0f));
        if (step > (uint64_t(2u) << 32)) {
            for (int n = 0; n < N; ++n) {
                const __m256 s0 = _mm256_i32gather_ps(src[n], idx, 4);
                const __m256 s1 = _mm256_i32gather_ps(src[n] + 1, idx, 4);
                out[n] = _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), w, s0);
            }
            return;
        }
        const __m256i rel = _mm256_sub_epi32(idx, _mm256_shuffle_epi32(idx, 0));   // from the group's first index
        const uint32_t i0 = uint32_t(pos >> 32), i4 = uint32_t((pos + half) >> 32);
        if (step <= (uint64_t(1u) << 32)) {
            for (int n = 0; n < N; ++n) {
                const float* const a = src[n] + i0;
                const float* const b = src[n] + i4;
                const __m256 s0 = _mm256_permutevar_ps(Load2(a, b), rel);
                const __m256 s1 = _mm256_permutevar_ps(Load2(a + 1, b + 1), rel);
                out[n] = _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), w, s0);
            }
            return;
        }
        const __m256 upper = _mm256_castsi256_ps(_mm256_slli_epi32(rel, 29));        // sign = neighbour 4..7
        for (int n = 0; n < N; ++n) {
            const float* const a = src[n] + i0;
            const float* const b = src[n] + i4;
            const __m256 s0 = _mm256_blendv_ps(_mm256_permutevar_ps(Load2(a, b), rel),
                                               _mm256_permutevar_ps(Load2(a + 4, b + 4), rel), upper);
            const __m256 s1 = _mm256_blendv_ps(_mm256_permutevar_ps(Load2(a + 1, b + 1), rel),
                                               _mm256_permutevar_ps(Load2(a + 5, b + 5), rel), upper);
            out[n] = _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), w, s0);
        }
    }
};

#include "core/Kernel.inl"

}  // namespace avx2

RunFn Avx2Run() { return &avx2::Run; }

}  // namespace svms::core
