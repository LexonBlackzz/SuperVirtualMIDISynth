// The v4 voice kernel, eight frames per chunk on AVX2.
#include "core/Kernel.h"

#include <cstring>
#include <immintrin.h>

namespace svms::core {
namespace avx2 {

constexpr int kW = 8;
constexpr float kUnit = 1.0f / 2147483648.0f;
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
// most eight neighbours: one load, from which an in-lane shuffle (cheap on
// efficiency cores, unlike a lane-crossing one) takes each frame's sample and
// right neighbour as one 32-bit word.  Steeper steps load the words one by one
// (a gather is slower everywhere, several times on efficiency cores).  The
// store's 8 frames of padding keep every read in bounds: ChunkRun keeps
// idx7 + 1 < end, and a load runs at most 6 past idx7 + 1.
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
    // Which way Read() fetches: up to two samples per frame, or more.  Known
    // at compile time inside the chunk loop, so a voice's loop holds only the
    // fetch it uses.
    static constexpr int kReaches = 2;
    static int Reach(uint64_t step) { return step <= (uint64_t(2u) << 32) ? 0 : 1; }
    static __m128i Word(const int16_t* p) {
        int two;
        std::memcpy(&two, p, sizeof(two));   // GCC only has _mm_loadu_si32 from version 11 on
        return _mm_cvtsi32_si128(two);
    }
    static __m128i Words(const int16_t* q, const uint32_t* at) {
        return _mm_unpacklo_epi64(_mm_unpacklo_epi32(Word(q + at[0]), Word(q + at[1])),
                                  _mm_unpacklo_epi32(Word(q + at[2]), Word(q + at[3])));
    }
    static __m256i Halves(__m128i a, __m128i b) { return _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1); }
    template <int N, int Reach> void Read(const int16_t* const (&src)[N], F (&out)[N]) const {
        // The sample and its difference to the next come out at 2^16 times the
        // stored value (kUnit).
        const __m256 w = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(frac, 8)), _mm256_set1_ps(1.0f / 256.0f));
        __m256i pick;
        uint32_t at[kW];
        const uint32_t i0 = uint32_t(pos >> 32), i4 = uint32_t((pos + half) >> 32);
        if constexpr (Reach == 0) {
            const __m256i rel = _mm256_sub_epi32(idx, _mm256_shuffle_epi32(idx, 0));   // from the group's first index
            pick = _mm256_add_epi8(_mm256_shuffle_epi8(_mm256_add_epi32(rel, rel), _mm256_set_epi8(
                       12, 12, 12, 12, 8, 8, 8, 8, 4, 4, 4, 4, 0, 0, 0, 0, 12, 12, 12, 12, 8, 8, 8, 8, 4, 4, 4, 4, 0, 0, 0, 0)),
                   _mm256_set1_epi32(0x03020100));
        } else {
            uint64_t p = pos;
            for (int j = 0; j < kW; ++j, p += step) at[j] = uint32_t(p >> 32);
        }
        for (int n = 0; n < N; ++n) {
            const int16_t* const q = src[n];
            __m256i pairs;
            if constexpr (Reach == 0)
                pairs = _mm256_shuffle_epi8(Halves(_mm_loadu_si128(reinterpret_cast<const __m128i*>(q + i0)),
                                                   _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + i4))), pick);
            else
                pairs = Halves(Words(q, at), Words(q, at + 4));
            const __m256 s0 = _mm256_cvtepi32_ps(_mm256_slli_epi32(pairs, 16));
            const __m256 d = _mm256_cvtepi32_ps(_mm256_madd_epi16(pairs, _mm256_set1_epi32(0x0001ffff)));   // s1 - s0
            out[n] = _mm256_fmadd_ps(d, w, s0);
        }
    }
};

// The row filter's primitives (Kernel.inl).
#define SVMS_KERNEL_ROWS 1
inline F Quad(const float* const* p, uint32_t n) {
    return _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(p[0] + n)), _mm_loadu_ps(p[1] + n), 1);
}
inline void Turn4(F (&v)[4]) {
    const F t0 = _mm256_unpacklo_ps(v[0], v[1]), t1 = _mm256_unpackhi_ps(v[0], v[1]);
    const F t2 = _mm256_unpacklo_ps(v[2], v[3]), t3 = _mm256_unpackhi_ps(v[2], v[3]);
    v[0] = _mm256_shuffle_ps(t0, t2, 0x44); v[1] = _mm256_shuffle_ps(t0, t2, 0xee);
    v[2] = _mm256_shuffle_ps(t1, t3, 0x44); v[3] = _mm256_shuffle_ps(t1, t3, 0xee);
}
inline void AddFold(float* dst, F v) {
    const __m128 sum = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    _mm_storeu_ps(dst, _mm_add_ps(_mm_loadu_ps(dst), sum));
}

#include "core/Kernel.inl"

}  // namespace avx2

RunFn Avx2Run() { return &avx2::Run; }
FilterRowsFn Avx2FilterRows() { return &avx2::FilterRows; }

}  // namespace svms::core
