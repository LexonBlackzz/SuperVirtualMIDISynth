// The AVX2 kernel intrinsics, built from SSE2 only.
//
// RenderKernelsSSE2.cpp compiles RenderKernelsAVX2.cpp a second time with this
// header in front of it, so CPUs without AVX2 run the same kernels four lanes
// at a time instead of falling back to one voice at a time. Every 256-bit
// value is a pair of 128-bit halves (lo = lanes 0-3) and every operation does
// on each half what the AVX2 instruction does on its lanes, so the results
// are the AVX2 results exactly (the kernels use no fused multiply-add).
// Gathers, masked loads and stores and the cross-lane permutes become
// per-element code. Only the intrinsics RenderKernelsAVX2.cpp uses are here:
// a kernel that starts using a new one fails to compile on this path.
//
// Include it after every header the kernel file includes (they must see the
// real intrinsics), right before including the kernel file.

#pragma once

#include <emmintrin.h>
#include <cstdint>
#include <cstring>

namespace svms {
namespace avx2emu {

struct m256 { __m128 lo, hi; };
struct m256i { __m128i lo, hi; };

#if defined(_MSC_VER)
#define SVMS_EMU_INLINE __forceinline
#else
#define SVMS_EMU_INLINE inline __attribute__((always_inline))
#endif

#define SVMS_EMU_PS2(name, op) \
    SVMS_EMU_INLINE m256 name(m256 a, m256 b) { return {op(a.lo, b.lo), op(a.hi, b.hi)}; }
#define SVMS_EMU_SI2(name, op) \
    SVMS_EMU_INLINE m256i name(m256i a, m256i b) { return {op(a.lo, b.lo), op(a.hi, b.hi)}; }

SVMS_EMU_PS2(add_ps, _mm_add_ps)
SVMS_EMU_PS2(sub_ps, _mm_sub_ps)
SVMS_EMU_PS2(mul_ps, _mm_mul_ps)
SVMS_EMU_PS2(div_ps, _mm_div_ps)
SVMS_EMU_PS2(min_ps, _mm_min_ps)
SVMS_EMU_PS2(max_ps, _mm_max_ps)
SVMS_EMU_PS2(andnot_ps, _mm_andnot_ps)
SVMS_EMU_PS2(unpacklo_ps, _mm_unpacklo_ps)
SVMS_EMU_PS2(unpackhi_ps, _mm_unpackhi_ps)
SVMS_EMU_SI2(add_epi32, _mm_add_epi32)
SVMS_EMU_SI2(sub_epi32, _mm_sub_epi32)
SVMS_EMU_SI2(add_epi64, _mm_add_epi64)
SVMS_EMU_SI2(cmpgt_epi32, _mm_cmpgt_epi32)
SVMS_EMU_SI2(cmpeq_epi32, _mm_cmpeq_epi32)
SVMS_EMU_SI2(and_si256, _mm_and_si128)
SVMS_EMU_SI2(andnot_si256, _mm_andnot_si128)
SVMS_EMU_SI2(or_si256, _mm_or_si128)
SVMS_EMU_SI2(xor_si256, _mm_xor_si128)
SVMS_EMU_SI2(unpacklo_epi32, _mm_unpacklo_epi32)
SVMS_EMU_SI2(unpackhi_epi32, _mm_unpackhi_epi32)

SVMS_EMU_INLINE m256 setzero_ps() { return {_mm_setzero_ps(), _mm_setzero_ps()}; }
SVMS_EMU_INLINE m256i setzero_si256() { return {_mm_setzero_si128(), _mm_setzero_si128()}; }
SVMS_EMU_INLINE m256 set1_ps(float x) { return {_mm_set1_ps(x), _mm_set1_ps(x)}; }
SVMS_EMU_INLINE m256i set1_epi32(int x) { return {_mm_set1_epi32(x), _mm_set1_epi32(x)}; }
SVMS_EMU_INLINE m256 setr_ps(float a, float b, float c, float d, float e, float f, float g, float h) {
    return {_mm_setr_ps(a, b, c, d), _mm_setr_ps(e, f, g, h)};
}
SVMS_EMU_INLINE m256i setr_epi32(int a, int b, int c, int d, int e, int f, int g, int h) {
    return {_mm_setr_epi32(a, b, c, d), _mm_setr_epi32(e, f, g, h)};
}
SVMS_EMU_INLINE __m128i Set64(long long hi, long long lo) {
    return _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(&lo)),
                              _mm_loadl_epi64(reinterpret_cast<const __m128i*>(&hi)));
}
SVMS_EMU_INLINE m256i set_epi64x(long long d, long long c, long long b, long long a) {
    return {Set64(b, a), Set64(d, c)};
}
SVMS_EMU_INLINE m256i set1_epi64x(long long a) { return {Set64(a, a), Set64(a, a)}; }

SVMS_EMU_INLINE m256 load_ps(const float* p) { return {_mm_loadu_ps(p), _mm_loadu_ps(p + 4)}; }
SVMS_EMU_INLINE void store_ps(float* p, m256 a) { _mm_storeu_ps(p, a.lo); _mm_storeu_ps(p + 4, a.hi); }
SVMS_EMU_INLINE m256i load_si256(const m256i* p) {
    const __m128i* q = reinterpret_cast<const __m128i*>(p);
    return {_mm_loadu_si128(q), _mm_loadu_si128(q + 1)};
}
SVMS_EMU_INLINE void store_si256(m256i* p, m256i a) {
    __m128i* q = reinterpret_cast<__m128i*>(p);
    _mm_storeu_si128(q, a.lo);
    _mm_storeu_si128(q + 1, a.hi);
}

SVMS_EMU_INLINE m256i castps_si256(m256 a) { return {_mm_castps_si128(a.lo), _mm_castps_si128(a.hi)}; }
SVMS_EMU_INLINE m256 castsi256_ps(m256i a) { return {_mm_castsi128_ps(a.lo), _mm_castsi128_ps(a.hi)}; }
SVMS_EMU_INLINE __m128i castsi256_si128(m256i a) { return a.lo; }
SVMS_EMU_INLINE m256 cvtepi32_ps(m256i a) { return {_mm_cvtepi32_ps(a.lo), _mm_cvtepi32_ps(a.hi)}; }

SVMS_EMU_INLINE m256i srai_epi32(m256i a, int n) { return {_mm_srai_epi32(a.lo, n), _mm_srai_epi32(a.hi, n)}; }
SVMS_EMU_INLINE m256i srli_epi32(m256i a, int n) { return {_mm_srli_epi32(a.lo, n), _mm_srli_epi32(a.hi, n)}; }
SVMS_EMU_INLINE m256i slli_epi32(m256i a, int n) { return {_mm_slli_epi32(a.lo, n), _mm_slli_epi32(a.hi, n)}; }

// Selects b where the mask's sign bit (per float, per byte) is set.
SVMS_EMU_INLINE __m128 Blend(__m128 a, __m128 b, __m128i mask) {
    const __m128 m = _mm_castsi128_ps(mask);
    return _mm_or_ps(_mm_and_ps(m, b), _mm_andnot_ps(m, a));
}
SVMS_EMU_INLINE m256 blendv_ps(m256 a, m256 b, m256 mask) {
    return {Blend(a.lo, b.lo, _mm_srai_epi32(_mm_castps_si128(mask.lo), 31)),
            Blend(a.hi, b.hi, _mm_srai_epi32(_mm_castps_si128(mask.hi), 31))};
}
SVMS_EMU_INLINE __m128i BlendBytes(__m128i a, __m128i b, __m128i mask) {
    const __m128i m = _mm_cmplt_epi8(mask, _mm_setzero_si128());
    return _mm_or_si128(_mm_and_si128(m, b), _mm_andnot_si128(m, a));
}
SVMS_EMU_INLINE m256i blendv_epi8(m256i a, m256i b, m256i mask) {
    return {BlendBytes(a.lo, b.lo, mask.lo), BlendBytes(a.hi, b.hi, mask.hi)};
}

SVMS_EMU_INLINE __m128i MinEpi32(__m128i a, __m128i b) {
    const __m128i gt = _mm_cmpgt_epi32(a, b);
    return _mm_or_si128(_mm_and_si128(gt, b), _mm_andnot_si128(gt, a));
}
SVMS_EMU_INLINE m256i min_epi32(m256i a, m256i b) { return {MinEpi32(a.lo, b.lo), MinEpi32(a.hi, b.hi)}; }
SVMS_EMU_INLINE __m128i MaxEpu32(__m128i a, __m128i b) {
    const __m128i bias = _mm_set1_epi32(int(0x80000000u));
    const __m128i gt = _mm_cmpgt_epi32(_mm_xor_si128(a, bias), _mm_xor_si128(b, bias));
    return _mm_or_si128(_mm_and_si128(gt, a), _mm_andnot_si128(gt, b));
}
SVMS_EMU_INLINE m256i max_epu32(m256i a, m256i b) { return {MaxEpu32(a.lo, b.lo), MaxEpu32(a.hi, b.hi)}; }

// 64-bit signed compare, per element (SSE2 has none).
SVMS_EMU_INLINE __m128i CmpGt64(__m128i a, __m128i b) {
    alignas(16) int64_t x[2], y[2], r[2];
    _mm_store_si128(reinterpret_cast<__m128i*>(x), a);
    _mm_store_si128(reinterpret_cast<__m128i*>(y), b);
    r[0] = x[0] > y[0] ? -1 : 0;
    r[1] = x[1] > y[1] ? -1 : 0;
    return _mm_load_si128(reinterpret_cast<const __m128i*>(r));
}
SVMS_EMU_INLINE m256i cmpgt_epi64(m256i a, m256i b) { return {CmpGt64(a.lo, b.lo), CmpGt64(a.hi, b.hi)}; }

// The kernels only compare for equality (_CMP_EQ_OQ); any other predicate fails to compile.
template <int Predicate>
SVMS_EMU_INLINE m256 cmp_ps(m256 a, m256 b) {
    static_assert(Predicate == 0, "only _CMP_EQ_OQ is emulated");
    return {_mm_cmpeq_ps(a.lo, b.lo), _mm_cmpeq_ps(a.hi, b.hi)};
}

SVMS_EMU_INLINE int movemask_ps(m256 a) { return _mm_movemask_ps(a.lo) | (_mm_movemask_ps(a.hi) << 4); }

// Per-128-bit-lane shuffle, as _mm256_shuffle_ps.
#define SVMS_EMU_SHUFFLE_PS(a, b, imm) \
    (::svms::avx2emu::m256{_mm_shuffle_ps((a).lo, (b).lo, (imm)), _mm_shuffle_ps((a).hi, (b).hi, (imm))})

SVMS_EMU_INLINE __m128 Half(m256 a, m256 b, int sel) {
    if (sel & 8) return _mm_setzero_ps();
    switch (sel & 3) {
    case 0: return a.lo;
    case 1: return a.hi;
    case 2: return b.lo;
    default: return b.hi;
    }
}
SVMS_EMU_INLINE m256 permute2f128_ps(m256 a, m256 b, int imm) {
    return {Half(a, b, imm & 15), Half(a, b, (imm >> 4) & 15)};
}
SVMS_EMU_INLINE m256i permute2x128_si256(m256i a, m256i b, int imm) {
    const m256 r = permute2f128_ps(castsi256_ps(a), castsi256_ps(b), imm);
    return castps_si256(r);
}

SVMS_EMU_INLINE void Store8(const m256i& a, int32_t* out) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), a.lo);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 4), a.hi);
}
SVMS_EMU_INLINE m256i Load8(const int32_t* in) {
    return {_mm_loadu_si128(reinterpret_cast<const __m128i*>(in)),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 4))};
}

SVMS_EMU_INLINE m256i permutevar8x32_epi32(m256i a, m256i idx) {
    int32_t x[8], i[8], r[8];
    Store8(a, x);
    Store8(idx, i);
    for (int k = 0; k < 8; ++k) r[k] = x[i[k] & 7];
    return Load8(r);
}

SVMS_EMU_INLINE __m128i extracti128_si256(m256i a, int imm) { return (imm & 1) ? a.hi : a.lo; }
SVMS_EMU_INLINE int extract_epi32(m256i a, int n) {
    int32_t x[8];
    Store8(a, x);
    return x[n & 7];
}

// Sign-extends eight int16 to eight int32.
SVMS_EMU_INLINE m256i cvtepi16_epi32(__m128i a) {
    return {_mm_srai_epi32(_mm_unpacklo_epi16(a, a), 16), _mm_srai_epi32(_mm_unpackhi_epi16(a, a), 16)};
}

SVMS_EMU_INLINE m256 i32gather_ps(const float* base, m256i index, int scale) {
    int32_t i[8];
    Store8(index, i);
    const char* b = reinterpret_cast<const char*>(base);
    float r[8];
    for (int k = 0; k < 8; ++k) std::memcpy(&r[k], b + intptr_t(i[k]) * scale, 4);
    return load_ps(r);
}
SVMS_EMU_INLINE m256i i32gather_epi32(const int* base, m256i index, int scale) {
    int32_t i[8], r[8];
    Store8(index, i);
    const char* b = reinterpret_cast<const char*>(base);
    for (int k = 0; k < 8; ++k) std::memcpy(&r[k], b + intptr_t(i[k]) * scale, 4);
    return Load8(r);
}

SVMS_EMU_INLINE m256 maskload_ps(const float* p, m256i mask) {
    int32_t m[8];
    Store8(mask, m);
    float r[8];
    for (int k = 0; k < 8; ++k) r[k] = m[k] < 0 ? p[k] : 0.0f;
    return load_ps(r);
}
SVMS_EMU_INLINE void maskstore_ps(float* p, m256i mask, m256 a) {
    int32_t m[8];
    Store8(mask, m);
    float x[8];
    store_ps(x, a);
    for (int k = 0; k < 8; ++k)
        if (m[k] < 0) p[k] = x[k];
}

// The two SSSE3/SSE4.1 intrinsics the gather helpers use.
SVMS_EMU_INLINE __m128i shuffle_epi8(__m128i a, __m128i control) {
    alignas(16) uint8_t x[16], c[16], r[16];
    _mm_store_si128(reinterpret_cast<__m128i*>(x), a);
    _mm_store_si128(reinterpret_cast<__m128i*>(c), control);
    for (int k = 0; k < 16; ++k) r[k] = (c[k] & 0x80u) ? 0u : x[c[k] & 15u];
    return _mm_load_si128(reinterpret_cast<const __m128i*>(r));
}
SVMS_EMU_INLINE __m128i packus_epi32(__m128i a, __m128i b) {
    alignas(16) int32_t x[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(x), a);
    _mm_store_si128(reinterpret_cast<__m128i*>(x + 4), b);
    alignas(16) uint16_t r[8];
    for (int k = 0; k < 8; ++k) r[k] = uint16_t(x[k] < 0 ? 0 : (x[k] > 65535 ? 65535 : x[k]));
    return _mm_load_si128(reinterpret_cast<const __m128i*>(r));
}

#undef SVMS_EMU_PS2
#undef SVMS_EMU_SI2

}  // namespace avx2emu
}  // namespace svms

#define __m256 ::svms::avx2emu::m256
#define __m256i ::svms::avx2emu::m256i
#define _mm256_add_ps ::svms::avx2emu::add_ps
#define _mm256_sub_ps ::svms::avx2emu::sub_ps
#define _mm256_mul_ps ::svms::avx2emu::mul_ps
#define _mm256_div_ps ::svms::avx2emu::div_ps
#define _mm256_min_ps ::svms::avx2emu::min_ps
#define _mm256_max_ps ::svms::avx2emu::max_ps
#define _mm256_andnot_ps ::svms::avx2emu::andnot_ps
#define _mm256_unpacklo_ps ::svms::avx2emu::unpacklo_ps
#define _mm256_unpackhi_ps ::svms::avx2emu::unpackhi_ps
#define _mm256_add_epi32 ::svms::avx2emu::add_epi32
#define _mm256_sub_epi32 ::svms::avx2emu::sub_epi32
#define _mm256_add_epi64 ::svms::avx2emu::add_epi64
#define _mm256_cmpgt_epi32 ::svms::avx2emu::cmpgt_epi32
#define _mm256_cmpeq_epi32 ::svms::avx2emu::cmpeq_epi32
#define _mm256_cmpgt_epi64 ::svms::avx2emu::cmpgt_epi64
#define _mm256_and_si256 ::svms::avx2emu::and_si256
#define _mm256_andnot_si256 ::svms::avx2emu::andnot_si256
#define _mm256_or_si256 ::svms::avx2emu::or_si256
#define _mm256_xor_si256 ::svms::avx2emu::xor_si256
#define _mm256_unpacklo_epi32 ::svms::avx2emu::unpacklo_epi32
#define _mm256_unpackhi_epi32 ::svms::avx2emu::unpackhi_epi32
#define _mm256_setzero_ps ::svms::avx2emu::setzero_ps
#define _mm256_setzero_si256 ::svms::avx2emu::setzero_si256
#define _mm256_set1_ps ::svms::avx2emu::set1_ps
#define _mm256_set1_epi32 ::svms::avx2emu::set1_epi32
#define _mm256_setr_ps ::svms::avx2emu::setr_ps
#define _mm256_setr_epi32 ::svms::avx2emu::setr_epi32
#define _mm256_set_epi64x ::svms::avx2emu::set_epi64x
#define _mm256_set1_epi64x ::svms::avx2emu::set1_epi64x
#define _mm256_load_ps ::svms::avx2emu::load_ps
#define _mm256_loadu_ps ::svms::avx2emu::load_ps
#define _mm256_store_ps ::svms::avx2emu::store_ps
#define _mm256_storeu_ps ::svms::avx2emu::store_ps
#define _mm256_load_si256 ::svms::avx2emu::load_si256
#define _mm256_loadu_si256 ::svms::avx2emu::load_si256
#define _mm256_store_si256 ::svms::avx2emu::store_si256
#define _mm256_storeu_si256 ::svms::avx2emu::store_si256
#define _mm256_castps_si256 ::svms::avx2emu::castps_si256
#define _mm256_castsi256_ps ::svms::avx2emu::castsi256_ps
#define _mm256_castsi256_si128 ::svms::avx2emu::castsi256_si128
#define _mm256_cvtepi32_ps ::svms::avx2emu::cvtepi32_ps
#define _mm256_srai_epi32 ::svms::avx2emu::srai_epi32
#define _mm256_srli_epi32 ::svms::avx2emu::srli_epi32
#define _mm256_slli_epi32 ::svms::avx2emu::slli_epi32
#define _mm256_blendv_ps ::svms::avx2emu::blendv_ps
#define _mm256_blendv_epi8 ::svms::avx2emu::blendv_epi8
#define _mm256_min_epi32 ::svms::avx2emu::min_epi32
#define _mm256_max_epu32 ::svms::avx2emu::max_epu32
#define _mm256_movemask_ps ::svms::avx2emu::movemask_ps
#define _mm256_shuffle_ps(a, b, imm) SVMS_EMU_SHUFFLE_PS(a, b, imm)
#define _mm256_permute2f128_ps ::svms::avx2emu::permute2f128_ps
#define _mm256_permute2x128_si256 ::svms::avx2emu::permute2x128_si256
#define _mm256_permutevar8x32_epi32 ::svms::avx2emu::permutevar8x32_epi32
#define _mm256_extracti128_si256 ::svms::avx2emu::extracti128_si256
#define _mm256_extract_epi32 ::svms::avx2emu::extract_epi32
#define _mm256_cvtepi16_epi32 ::svms::avx2emu::cvtepi16_epi32
#define _mm256_i32gather_ps ::svms::avx2emu::i32gather_ps
#define _mm256_i32gather_epi32 ::svms::avx2emu::i32gather_epi32
#define _mm256_maskload_ps ::svms::avx2emu::maskload_ps
#define _mm256_maskstore_ps ::svms::avx2emu::maskstore_ps
#define _mm256_cmp_ps(a, b, pred) ::svms::avx2emu::cmp_ps<(pred)>(a, b)
#define _mm256_zeroupper() ((void)0)
#define _mm_shuffle_epi8 ::svms::avx2emu::shuffle_epi8
#define _mm_packus_epi32 ::svms::avx2emu::packus_epi32
