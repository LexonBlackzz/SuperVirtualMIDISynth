// The v4 voice kernel, four frames per chunk on ARM.  32-bit ARM has no fused
// multiply-add before the Cortex-A15, so there a product is rounded before the
// sum, as in the SSE2 kernel.
#include "core/Kernel.h"
#include "synth/ArmCompat.h"

#include <arm_neon.h>
#include <cstring>

namespace svms::core {
namespace neon {

constexpr int kW = 4;
constexpr float kUnit = 1.0f / 2147483648.0f;
using F = float32x4_t;
inline F Set1(float x) { return vdupq_n_f32(x); }
inline F Load(const float* p) { return vld1q_f32(p); }
inline void Store(float* p, F x) { vst1q_f32(p, x); }
inline F Add(F a, F b) { return vaddq_f32(a, b); }
inline F Mul(F a, F b) { return vmulq_f32(a, b); }
inline F Min(F a, F b) { return vminq_f32(a, b); }
inline F Max(F a, F b) { return vmaxq_f32(a, b); }
inline float First(F a) { return vgetq_lane_f32(a, 0); }
#if defined(__aarch64__)
inline F MulAdd(F a, F b, F c) { return vfmaq_f32(c, a, b); }
template <int K> inline F Lane(F a) { return vdupq_laneq_f32(a, K); }
inline uint8x16_t Pick(int16x8_t from, uint8x16_t at) { return vqtbl1q_u8(vreinterpretq_u8_s16(from), at); }
#else
inline F MulAdd(F a, F b, F c) { return vmlaq_f32(c, a, b); }
template <int K> inline F Lane(F a) { return vdupq_n_f32(vgetq_lane_f32(a, K)); }
inline uint8x16_t Pick(int16x8_t from, uint8x16_t at) {
    const uint8x16_t b = vreinterpretq_u8_s16(from);
    const uint8x8x2_t t = {{vget_low_u8(b), vget_high_u8(b)}};
    return vcombine_u8(vtbl2_u8(t, vget_low_u8(at)), vtbl2_u8(t, vget_high_u8(at)));
}
#endif

// The read position of a run (Kernel.inl), as separate index and fraction
// vectors like the AVX2 kernel's.  Up to two samples per frame, a chunk reads
// at most eight neighbours: one load, from which a table lookup takes each
// frame's sample and right neighbour as one 32-bit word.  Steeper steps load
// the words one by one.  The store's 8 frames of padding keep both in bounds.
#define SVMS_KERNEL_CURSOR
struct Cursor {
    uint32x4_t idx, frac, addIdx, addFrac;
    uint64_t pos, chunk, step;
    Cursor(uint64_t p, uint64_t s) : pos(p), chunk(s * 4u), step(s) {
        uint32_t i[kW], f[kW];
        for (int j = 0; j < kW; ++j) {
            const uint64_t at = p + s * uint64_t(j);
            i[j] = uint32_t(at >> 32);
            f[j] = uint32_t(at);
        }
        idx = vld1q_u32(i);
        frac = vld1q_u32(f);
        addIdx = vdupq_n_u32(uint32_t(chunk >> 32));
        addFrac = vdupq_n_u32(uint32_t(chunk));
    }
    void Next() {
        pos += chunk;
        frac = vaddq_u32(frac, addFrac);
        idx = vsubq_u32(vaddq_u32(idx, addIdx), vcltq_u32(frac, addFrac));   // a carry is all ones: -1
    }
    static constexpr int kReaches = 2;
    static int Reach(uint64_t step) { return step <= (uint64_t(2u) << 32) ? 0 : 1; }
    template <int N, int Reach> void Read(const int16_t* const (&src)[N], F (&out)[N]) const {
        // The sample and its difference to the next come out at 2^16 times the
        // stored value (kUnit).
        const float32x4_t w = vcvtq_n_f32_u32(vshrq_n_u32(frac, 8), 8);
        uint8x16_t pick;
        uint32_t at[kW];
        const uint32_t i0 = uint32_t(pos >> 32);
        if constexpr (Reach == 0) {
            const uint32x4_t rel = vsubq_u32(idx, vdupq_n_u32(vgetq_lane_u32(idx, 0)));
            pick = vreinterpretq_u8_u32(vmlaq_n_u32(vdupq_n_u32(0x03020100u), rel, 0x02020202u));
        } else {
            vst1q_u32(at, idx);
        }
        for (int n = 0; n < N; ++n) {
            const int16_t* const q = src[n];
            int32x4_t pairs;
            if constexpr (Reach == 0) {
                pairs = vreinterpretq_s32_u8(Pick(vld1q_s16(q + i0), pick));
            } else {
                int32_t word[kW];
                for (int k = 0; k < kW; ++k) std::memcpy(&word[k], q + at[k], sizeof(word[k]));
                pairs = vsetq_lane_s32(word[3], vsetq_lane_s32(word[2], vsetq_lane_s32(word[1], vdupq_n_s32(word[0]), 1), 2), 3);
            }
            const float32x4_t s0 = vcvtq_f32_s32(vshlq_n_s32(pairs, 16));
            const float32x4_t d = vcvtq_f32_s32(vsubl_s16(vshrn_n_s32(pairs, 16), vmovn_s32(pairs)));   // s1 - s0
            out[n] = MulAdd(d, w, s0);
        }
    }
};

// The row filter's primitives (Kernel.inl).
#define SVMS_KERNEL_ROWS 1
inline F Quad(const float* const* p, uint32_t n) { return vld1q_f32(p[0] + n); }
inline void Turn4(F (&v)[4]) {
    const float32x4x2_t a = vtrnq_f32(v[0], v[1]), b = vtrnq_f32(v[2], v[3]);
    for (int i = 0; i < 2; ++i) {
        v[i] = vcombine_f32(vget_low_f32(a.val[i]), vget_low_f32(b.val[i]));
        v[i + 2] = vcombine_f32(vget_high_f32(a.val[i]), vget_high_f32(b.val[i]));
    }
}
inline void AddFold(float* dst, F v) { vst1q_f32(dst, vaddq_f32(vld1q_f32(dst), v)); }

#include "core/Kernel.inl"

}  // namespace neon

RunFn NeonRun() { return &neon::Run; }
FilterRowsFn NeonFilterRows() { return &neon::FilterRows; }

}  // namespace svms::core
