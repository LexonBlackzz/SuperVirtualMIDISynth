// CUDA kernels of the GPU render stage.  A line-for-line port of the GLSL in
// VoiceStageGLSL.h: the same row/state layouts (render/GpuBackend.h), the same
// per-frame operation order and the same warp butterfly reduction, so the two
// backends agree and both match the scalar renderer.  The scalar path's math is
// repeated step by step (cursor += step once per frame, the interior/edge
// classification), which needs no fused multiply-add: build with --fmad=false
// (CMake passes it) so nothing is contracted.  Only the cross-voice sum order
// differs from the CPU, so audio is tolerance-equal and cursor/filter state is
// bit-equal.  The cursor is 32.32 fixed point: an index word and a fraction word.
//
// One thread renders one voice, GROUP voices per block.  Each block writes one
// partial sum per frame and channel; svms_reduce adds the blocks of a part.

typedef unsigned int u32;

#define GROUP 128u
#define TILE 4u
#define ROWS (2u * TILE)
#define BATCH 8u
// The envelope kernel flushes every 32 tiles (its flush is outlined; each
// thread writes two sums): fewer barriers.  At 64 the shared buffer costs
// occupancy.
#define EBATCH 32u
#define WARPS (GROUP / 32u)
#define CHUNK_TILES 4u
#define CHUNK (CHUNK_TILES * TILE)

static __device__ __forceinline__ float Bf(u32 v) { return __uint_as_float(v); }
static __device__ __forceinline__ u32 Fb(float v) { return __float_as_uint(v); }
static __device__ __forceinline__ int Sx16(u32 v) { return static_cast<int>(v << 16) >> 16; }
static __device__ __forceinline__ float ShflXor(float v, int mask) {
    return __shfl_xor_sync(0xFFFFFFFFu, v, mask);
}

// out = keep + shuffle(send): the lane with the mask bit set keeps the high
// value, the other keeps the low one.
#define BUTTERFLY(LOW, HIGH, MASK, UP, OUT) { float send_ = (UP) ? (LOW) : (HIGH); float keep_ = (UP) ? (HIGH) : (LOW); OUT = keep_ + ShflXor(send_, MASK); }

// Adds the warps' sums of the batch ending at `tile` and writes them out.
template <u32 kBatch>
static __device__ __forceinline__ void FlushBatchBody(
    u32 tile, u32 inBatch, u32 buf, u32 t, u32 outGroup, u32 frames,
    float* partial, const float* shw) {
    __syncthreads();
    for (u32 o = t; o < (inBatch + 1u) * 8u; o += GROUP) {
        const u32 ti = o >> 3u;
        const u32 vi = o & 7u;
        float sum = 0.0f;
        for (u32 w = 0u; w < WARPS; ++w)
            sum += shw[((buf * kBatch + ti) * WARPS + w) * 8u + vi];
        const u32 n = (tile - inBatch + ti) * TILE + (vi >> 1u);
        if (n < frames)
            partial[(static_cast<size_t>(outGroup) * frames + n) * 2u + (vi & 1u)] = sum;
    }
}

// The same, not inlined, for the envelope kernel: it runs once per BATCH
// tiles, and inlined there its address math is hoisted into every tile.
static __device__ __noinline__ void FlushBatch(
    u32 tile, u32 inBatch, u32 buf, u32 t, u32 outGroup, u32 frames,
    float* partial, const float* shw) {
    FlushBatchBody<EBATCH>(tile, inBatch, buf, t, outGroup, frames, partial, shw);
}

// Reduce-scatter one tile (TILE frames x left/right = eight values per voice)
// over the warp, then over the warps of the block once per BATCH tiles.
// `idle` (warp-uniform) says the warp has nothing to add: its sums are zero.
// kOutlined: flush through the non-inlined FlushBatch.
template <bool kOutlined>
static __device__ __forceinline__ void ReduceTile(
    const float* ov, u32 tile, u32 tiles, u32 t, u32 outGroup, u32 frames,
    float* partial, float* shw, bool idle = false) {
    const u32 lane32 = t & 31u;
    const u32 warp = t >> 5u;
    float d = 0.0f;
    if (!idle) {
        const bool up = (lane32 & 16u) != 0u;
        float a0, a1, a2, a3;
        BUTTERFLY(ov[0], ov[4], 16, up, a0)
        BUTTERFLY(ov[1], ov[5], 16, up, a1)
        BUTTERFLY(ov[2], ov[6], 16, up, a2)
        BUTTERFLY(ov[3], ov[7], 16, up, a3)
        const bool up8 = (lane32 & 8u) != 0u;
        float c0, c1;
        BUTTERFLY(a0, a2, 8, up8, c0)
        BUTTERFLY(a1, a3, 8, up8, c1)
        const bool up4 = (lane32 & 4u) != 0u;
        BUTTERFLY(c0, c1, 4, up4, d)
        d += ShflXor(d, 2);
        d += ShflXor(d, 1);
    }
    // Lanes 0, 4, ..., 28 now hold the warp sums of values 0..7 of this tile.
    constexpr u32 kB = kOutlined ? EBATCH : BATCH;
    const u32 inBatch = tile & (kB - 1u);
    const u32 buf = (tile / kB) & 1u;
    if ((lane32 & 3u) == 0u)
        shw[((buf * kB + inBatch) * WARPS + warp) * 8u + (lane32 >> 2u)] = d;
    if (inBatch == kB - 1u || tile == tiles - 1u) {
        if (kOutlined) FlushBatch(tile, inBatch, buf, t, outGroup, frames, partial, shw);
        else FlushBatchBody<kB>(tile, inBatch, buf, t, outGroup, frames, partial, shw);
    }
}

// Signed 16-bit sample `i` of the store (two samples per 32-bit word).
static __device__ __forceinline__ int Sample16(const u32* store, u32 i) {
    return static_cast<int>(store[i >> 1u] << (16u - ((i & 1u) << 4u))) >> 16;
}

// Interpolation weight of a 32-bit fraction: its top 24 bits, exact in a float
// (the same value the scalar and AVX2 kernels use).
static __device__ __forceinline__ float FxWeight(u32 frac) {
    return static_cast<float>(frac >> 8u) * (1.0f / 16777216.0f);
}

// cursor += step in 32.32 (index word, fraction word).
#define FX_ADD(PI, PF, SI, SF) { const u32 nf_ = (PF) + (SF); const u32 c_ = nf_ < (SF) ? 1u : 0u; PF = nf_; PI += (SI) + c_; }

// Wraps an index past the loop end back into the loop (any number of loops);
// the loop end has no fraction, so the fraction word is untouched.
static __device__ __forceinline__ void FxWrap(u32& idx, u32 relLoopS, u32 relLoopE) {
    if (idx >= relLoopE) {
        u32 over = idx - relLoopE;
        const u32 len = relLoopE - relLoopS;
        if (len == 0u) {
            over = 0u;
        } else if (over >= len) {
            over = over % len;
        }
        idx = relLoopS + over;
    }
}

// Position of the next frame of a sustained-loop row: wrap, then interior
// (reads idx and idx + 1) or edge (reads idx and the loop start).  Advances the
// cursor exactly once, only for frames that exist.
static __device__ __forceinline__ void Classify(
    bool v, u32& pIdx, u32& pFrac, u32 sIdx, u32 sFrac, u32& first,
    float& frac, bool& edge, u32 sampleStart, u32 relLoopS, u32 relLoopE) {
    if (v) FxWrap(pIdx, relLoopS, relLoopE);
    u32 base = pIdx;
    edge = v && (pIdx + 1u >= relLoopE);
    if (edge) base = base < relLoopE - 1u ? base : relLoopE - 1u;
    first = sampleStart + base;
    frac = FxWeight(pFrac);
    if (v) FX_ADD(pIdx, pFrac, sIdx, sFrac)
}

// The samples at store positions i and i + 1 from the words (wa, wb) holding
// them: s0 and s1 - s1 as floats, both exact.  A funnel shift lines the pair
// up; each int16 v goes to the low mantissa of 2^23 biased by 32768 (one
// byte permute), so f1 - f0 is the exact float(s1 - s0) and f0 minus the bias
// the exact float(s0), with no integer converts.
static __device__ __forceinline__ void PairFloats(u32 wa, u32 wb, u32 i, float& s0,
                                                  float& d) {
    const u32 x = __funnelshift_r(wa, wb, (i & 1u) << 4u) ^ 0x80008000u;
    const float f0 = Bf(__byte_perm(x, 0x4B000000u, 0x7610u));
    const float f1 = Bf(__byte_perm(x, 0x4B000000u, 0x7632u));
    d = f1 - f0;
    s0 = f0 - 8421376.0f;
}

// Fast path: four interior frames (no clamp, no wrap): frame k reads (I, F) =
// (index, weight) of the cursor (PI, PF).
#define FAST_POS(I, F, PI, PF) { I = sampleStart + (PI); F = FxWeight(PF); }
// The two samples at positions i, i+1 as the halves of one 32-bit value,
// without a branch: shift the 64-bit window (wa, wb) right by 16 * (i & 1).
#define FAST_PAIR(I) u32 wa_ = store[(I) >> 1u]; u32 wb_ = store[((I) >> 1u) + 1u]; float s0f_, d_; PairFloats(wa_, wb_, (I), s0f_, d_); float m_ = d_ * f_; float u_ = s0f_ + m_;
#define FAST_OUT_PLAIN(K, I, F) { float f_ = (F); FAST_PAIR(I) ov[2u * (K)] = u_ * gainLs; ov[2u * (K) + 1u] = u_ * gainRs; }
#define FAST_OUT_FILT(K, I, F) { float f_ = (F); FAST_PAIR(I) float smp_ = u_ * kScale; float outv_ = smp_ * a0 + z1; float zin_ = smp_ * twoA0 + z2; float fb1_ = b1 * outv_; float nz1_ = zin_ - fb1_; float zin2_ = smp_ * a0; float fb2_ = b2 * outv_; z1 = nz1_; z2 = zin2_ - fb2_; ov[2u * (K)] = outv_ * gainL; ov[2u * (K) + 1u] = outv_ * gainR; }

extern "C" __global__ void __launch_bounds__(GROUP) svms_voice(
    const u32* __restrict__ store, const u32* __restrict__ rows,
    const u32* __restrict__ listv, uint4* __restrict__ dynv,
    u32* __restrict__ state, float* __restrict__ partial, u32 uCount,
    u32 uFrames, u32 uListBase, u32 uGroupBase,
    const u32* __restrict__ order, u32 uSorted) {
    __shared__ float shw[2u * BATCH * WARPS * 8u];
    const u32 t = threadIdx.x;
    const u32 g = blockIdx.x;
    const u32 idx = g * GROUP + t;
    const bool live = idx < uCount;
    // The list position this thread renders: its own, or the idx-th of the
    // part in key order (svms_sort_*), so voices that read the same sample
    // region share a warp.  Results go back to that list position.
    u32 pos = uListBase + idx;
    if (live && uSorted != 0u) pos = order[pos];

    u32 pIdx = 0u, pFrac = 0u, sIdx = 0u, sFrac = 0u;
    float z1 = 0.0f, z2 = 0.0f;
    u32 sampleStart = 0u, relLoopS = 0u, relLoopE = 1u;
    bool filt = false;
    float gainL = 0.0f, gainR = 0.0f, a0 = 0.0f, b1 = 0.0f, b2 = 0.0f;
    u32 handle = 0u;
    if (live) {
        handle = listv[pos];
        const size_t sb = static_cast<size_t>(handle) * 9u;
        const size_t b = static_cast<size_t>(handle) * 12u;
        const u32 w0 = rows[b];
        sampleStart = w0 & 0x7FFFFFFFu;
        filt = (w0 & 0x80000000u) != 0u;
        relLoopS = rows[b + 1u];
        relLoopE = rows[b + 2u];
        sIdx = rows[b + 3u];
        sFrac = rows[b + 4u];
        gainL = Bf(rows[b + 7u]);
        gainR = Bf(rows[b + 8u]);
        a0 = Bf(rows[b + 9u]);
        b1 = Bf(rows[b + 10u]);
        b2 = Bf(rows[b + 11u]);
        pIdx = state[sb];
        pFrac = state[sb + 8u];
        z1 = Bf(state[sb + 1u]);
        z2 = Bf(state[sb + 2u]);
    }
    const float twoA0 = 2.0f * a0;
    // Samples are fetched as integers; the 1/32768 conversion is a power of
    // two, so it commutes exactly with the interpolation and folds into the
    // gains (the filter, which needs the scaled sample, applies it itself).
    const float kScale = 1.0f / 32768.0f;
    const float gainLs = gainL * kScale;
    const float gainRs = gainR * kScale;
    const u32 tiles = (uFrames + TILE - 1u) / TILE;
    for (u32 tile = 0u; tile < tiles; ++tile) {
        float ov[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        // Fast path: four interior frames (almost every tile).  The cursor is
        // exact, so the last frame's index decides whether any of the four
        // wraps or touches the loop edge.
        u32 q1i = 0u, q1f = 0u, q2i = 0u, q2f = 0u, q3i = 0u, q3f = 0u;
        bool fast = live && (tile + 1u) * TILE <= uFrames;
        if (fast) {
            FxWrap(pIdx, relLoopS, relLoopE);
            q1i = pIdx; q1f = pFrac; FX_ADD(q1i, q1f, sIdx, sFrac)
            q2i = q1i; q2f = q1f; FX_ADD(q2i, q2f, sIdx, sFrac)
            q3i = q2i; q3f = q2f; FX_ADD(q3i, q3f, sIdx, sFrac)
            fast = q3i + 1u < relLoopE;
        }
        if (fast) {
            u32 i0, i1, i2, i3;
            float f0, f1, f2, f3;
            FAST_POS(i0, f0, pIdx, pFrac) FAST_POS(i1, f1, q1i, q1f)
            FAST_POS(i2, f2, q2i, q2f) FAST_POS(i3, f3, q3i, q3f)
            pIdx = q3i; pFrac = q3f; FX_ADD(pIdx, pFrac, sIdx, sFrac)
            if (filt) {
                FAST_OUT_FILT(0u, i0, f0) FAST_OUT_FILT(1u, i1, f1)
                FAST_OUT_FILT(2u, i2, f2) FAST_OUT_FILT(3u, i3, f3)
            } else {
                FAST_OUT_PLAIN(0u, i0, f0) FAST_OUT_PLAIN(1u, i1, f1)
                FAST_OUT_PLAIN(2u, i2, f2) FAST_OUT_PLAIN(3u, i3, f3)
            }
        } else {
            // General path (run starts, edge frames, the partial last tile,
            // dead lanes), software-pipelined by one frame.
            u32 cFirst, nFirst;
            float cFrac, nFrac;
            bool cEdge, nEdge, cValid, nValid;
            u32 cA, cB, nA, nB;
            cValid = live && (tile * TILE) < uFrames;
            Classify(cValid, pIdx, pFrac, sIdx, sFrac, cFirst, cFrac, cEdge,
                     sampleStart, relLoopS, relLoopE);
            cA = store[cFirst >> 1u];
            cB = store[(cFirst >> 1u) + 1u];
#pragma unroll
            for (u32 k = 0u; k < TILE; ++k) {
                nValid = false;
                nFirst = 0u; nFrac = 0.0f; nEdge = false; nA = 0u; nB = 0u;
                if (k + 1u < TILE) {
                    nValid = live && (tile * TILE + k + 1u) < uFrames;
                    Classify(nValid, pIdx, pFrac, sIdx, sFrac, nFirst, nFrac, nEdge,
                             sampleStart, relLoopS, relLoopE);
                    nA = store[nFirst >> 1u];
                    nB = store[(nFirst >> 1u) + 1u];
                }
                float oL = 0.0f;
                float oR = 0.0f;
                if (cValid) {
                    const u32 par = (cFirst & 1u) << 4u;
                    const int s0 = static_cast<int>(cA << (16u - par)) >> 16;
                    int s1;
                    if (cEdge)
                        s1 = Sample16(store, sampleStart + relLoopS);
                    else
                        s1 = par == 0u ? (static_cast<int>(cA) >> 16)
                                       : Sx16(cB);
                    const float d = static_cast<float>(s1 - s0);
                    const float m = d * cFrac;
                    const float u = static_cast<float>(s0) + m;
                    if (filt) {
                        const float smp = u * kScale;
                        const float outv = smp * a0 + z1;
                        const float zin = smp * twoA0 + z2;
                        const float fb1 = b1 * outv;
                        const float nz1 = zin - fb1;
                        const float zin2 = smp * a0;
                        const float fb2 = b2 * outv;
                        const float nz2 = zin2 - fb2;
                        z1 = nz1;
                        z2 = nz2;
                        oL = outv * gainL;
                        oR = outv * gainR;
                    } else {
                        oL = u * gainLs;
                        oR = u * gainRs;
                    }
                }
                ov[2u * k] = oL;
                ov[2u * k + 1u] = oR;
                cValid = nValid; cFirst = nFirst; cFrac = nFrac; cEdge = nEdge;
                cA = nA; cB = nB;
            }
        }
        ReduceTile<false>(ov, tile, tiles, t, uGroupBase + g, uFrames, partial, shw);
    }
    if (live) {
        dynv[pos] = make_uint4(pIdx, Fb(z1), Fb(z2), pFrac);
        const size_t sb = static_cast<size_t>(handle) * 9u;
        state[sb] = pIdx;
        state[sb + 8u] = pFrac;
        state[sb + 1u] = Fb(z1);
        state[sb + 2u] = Fb(z2);
    }
}

// Envelope rows: the scalar generic span machine (RenderPrimaryVoiceSpan) for a
// fully mixed, non-faded, unrotated voice -- release tails, attack and decay
// stages and one-shots.  One frame at a time, same operation order.

// One interior frame of an envelope row: the generic machine with the sample
// pair already loaded.  `pf` is the fraction word of the cursor the frame
// reads (the caller advances the cursor).
static __device__ __forceinline__ void EnvFastFrame(
    u32 wa, u32 wb, u32 b, u32 sampleStart, u32 pf, u32 n,
    u32& stage, bool filt, float a0, float b1, float b2, float twoA0, float mixL,
    float mixR, float releaseDecay, float retireThreshold,
    float& gain, u32& relRem, float& z1, float& z2, bool& alive, u32& retire,
    float& oL, float& oR, u32& atkRem, u32& decRem, float attackStep,
    float decaySlope, float targetGain, float sustainLevel) {
    oL = 0.0f;
    oR = 0.0f;
    if (!alive) return;
    const float kScale = 1.0f / 32768.0f;
    const float frac = FxWeight(pf);
    float s0, d;
    PairFloats(wa, wb, sampleStart + b, s0, d);
    const float m = d * frac;
    const float u = s0 + m;
    bool relFin = false;
    float g = gain;
    u32 rr = relRem;
    if (stage == 0u) {
        if (rr == 0u) {
            relFin = true;
        } else {
            g = g * releaseDecay;
            if (rr != 0xFFFFFFFFu) {
                --rr;
                relFin = rr == 0u;
            }
        }
    } else if (stage != 3u) {
        if (stage == 1u) {
            if (atkRem > 0u) {
                g += attackStep;
                --atkRem;
                if (g > targetGain) g = targetGain;
            } else {
                g = targetGain;
            }
            if (atkRem == 0u) stage = decRem > 0u ? 2u : 3u;
        }
        if (stage == 2u) {
            if (decRem > 0u) {
                g *= decaySlope;
                --decRem;
                if (g < sustainLevel) g = sustainLevel;
            } else {
                g = sustainLevel;
            }
            if (decRem == 0u) stage = 3u;
        }
    }
    gain = g;
    relRem = rr;
    float smp = u * kScale;
    if (filt) {
        const float outv = smp * a0 + z1;
        const float zin = smp * twoA0 + z2;
        const float fb1 = b1 * outv;
        const float nz1 = zin - fb1;
        const float zin2 = smp * a0;
        const float fb2 = b2 * outv;
        z1 = nz1;
        z2 = zin2 - fb2;
        smp = outv;
    }
    const float scaled = smp * g;
    oL = scaled * mixL;
    oR = scaled * mixR;
    if (relFin || (stage == 0u && rr == 0xFFFFFFFFu && g < retireThreshold)) {
        retire = n;
        alive = false;
    }
}

// EnvFastFrame for a released row (stage 0), without branches: the same
// operations in the same order, committed only while the row is alive.
static __device__ __forceinline__ void EnvReleaseFrame(
    u32 wa, u32 wb, u32 b, u32 sampleStart, u32 pf, u32 n, bool filt, float a0,
    float b1, float b2, float twoA0, float mixL, float mixR, float releaseDecay,
    float retireThreshold, float& gain, u32& relRem, float& z1, float& z2,
    bool& alive, u32& retire, float& oL, float& oR) {
    const float kScale = 1.0f / 32768.0f;
    const float frac = FxWeight(pf);
    float s0, d;
    PairFloats(wa, wb, sampleStart + b, s0, d);
    const float m = d * frac;
    const float u = s0 + m;
    const u32 rr = relRem;
    const bool done = rr == 0u;               // finished before this frame
    const bool counted = rr != 0xFFFFFFFFu;
    const float g = done ? gain : gain * releaseDecay;
    const u32 rr2 = counted && !done ? rr - 1u : rr;
    const bool relFin = done || (counted && rr2 == 0u);
    float smp = u * kScale;
    float nz1 = z1, nz2 = z2;
    if (filt) {
        const float outv = smp * a0 + z1;
        const float zin = smp * twoA0 + z2;
        const float fb1 = b1 * outv;
        nz1 = zin - fb1;
        const float zin2 = smp * a0;
        const float fb2 = b2 * outv;
        nz2 = zin2 - fb2;
        smp = outv;
    }
    const float scaled = smp * g;
    const bool a = alive;
    oL = a ? scaled * mixL : 0.0f;
    oR = a ? scaled * mixR : 0.0f;
    if (a) {
        gain = g;
        relRem = rr2;
        z1 = nz1;
        z2 = nz2;
        if (relFin || (!counted && g < retireThreshold)) {
            retire = n;
            alive = false;
        }
    }
}

// One frame of a steady tile (no row of the warp changes stage, finishes or
// retires inside it): EnvFastFrame's operations with the frame's gain g
// already known.
static __device__ __forceinline__ void SteadyFrame(
    u32 wa, u32 wb, u32 i, u32 pf, bool filt, float a0, float b1, float b2,
    float twoA0, float mixL, float mixR, float g, float& z1, float& z2, float& oL,
    float& oR) {
    const float frac = FxWeight(pf);
    float s0, d;
    PairFloats(wa, wb, i, s0, d);
    const float m = d * frac;
    const float u = s0 + m;
    float smp = u * (1.0f / 32768.0f);
    if (filt) {
        const float outv = smp * a0 + z1;
        const float zin = smp * twoA0 + z2;
        const float fb1 = b1 * outv;
        const float nz1 = zin - fb1;
        const float zin2 = smp * a0;
        const float fb2 = b2 * outv;
        z1 = nz1;
        z2 = zin2 - fb2;
        smp = outv;
    }
    const float scaled = smp * g;
    oL = scaled * mixL;
    oR = scaled * mixR;
}

// The gains of the next four frames of a row whose stage holds through them
// (EnvFastFrame's recurrence for that stage, frame by frame).
static __device__ __forceinline__ void SteadyGains(
    u32 stage, float gain, float releaseDecay, float attackStep, float targetGain,
    float decaySlope, float sustainLevel, float& g1, float& g2, float& g3, float& g4) {
    g1 = g2 = g3 = g4 = gain;   // stage 3
    if (stage == 0u) {
        g1 = gain * releaseDecay;
        g2 = g1 * releaseDecay;
        g3 = g2 * releaseDecay;
        g4 = g3 * releaseDecay;
    } else if (stage == 1u) {
        g1 = gain + attackStep;
        if (g1 > targetGain) g1 = targetGain;
        g2 = g1 + attackStep;
        if (g2 > targetGain) g2 = targetGain;
        g3 = g2 + attackStep;
        if (g3 > targetGain) g3 = targetGain;
        g4 = g3 + attackStep;
        if (g4 > targetGain) g4 = targetGain;
    } else if (stage == 2u) {
        g1 = gain * decaySlope;
        if (g1 < sustainLevel) g1 = sustainLevel;
        g2 = g1 * decaySlope;
        if (g2 < sustainLevel) g2 = sustainLevel;
        g3 = g2 * decaySlope;
        if (g3 < sustainLevel) g3 = sustainLevel;
        g4 = g3 * decaySlope;
        if (g4 < sustainLevel) g4 = sustainLevel;
    }
}

typedef unsigned long long u64;

// Four frames of a steady chunk (see svms_env): the cursor p is the 64-bit
// pair (index, fraction), so p += step is FX_ADD exactly.  Advances p and the
// gain past the four frames.
template <bool kFilt>
static __device__ __forceinline__ void SteadyGroup(
    const u32* __restrict__ store, u64& p, u64 step, u32 sampleStart, bool filt,
    u32 stage, float& gain, float releaseDecay, float attackStep, float targetGain,
    float decaySlope, float sustainLevel, float a0, float b1, float b2, float twoA0,
    float mixL, float mixR, float& z1, float& z2, float* ov) {
    float g1, g2, g3, g4;
    SteadyGains(stage, gain, releaseDecay, attackStep, targetGain, decaySlope,
                sustainLevel, g1, g2, g3, g4);
    gain = g4;
    const u64 q0 = p, q1 = q0 + step, q2 = q1 + step, q3 = q2 + step;
    p = q3 + step;
    const u32 i0 = sampleStart + static_cast<u32>(q0 >> 32);
    const u32 i1 = sampleStart + static_cast<u32>(q1 >> 32);
    const u32 i2 = sampleStart + static_cast<u32>(q2 >> 32);
    const u32 i3 = sampleStart + static_cast<u32>(q3 >> 32);
    const u32 wa0 = store[i0 >> 1u], wb0 = store[(i0 >> 1u) + 1u];
    const u32 wa1 = store[i1 >> 1u], wb1 = store[(i1 >> 1u) + 1u];
    const u32 wa2 = store[i2 >> 1u], wb2 = store[(i2 >> 1u) + 1u];
    const u32 wa3 = store[i3 >> 1u], wb3 = store[(i3 >> 1u) + 1u];
    const bool f = kFilt && filt;
    SteadyFrame(wa0, wb0, i0, static_cast<u32>(q0), f, a0, b1, b2, twoA0, mixL, mixR, g1,
                z1, z2, ov[0], ov[1]);
    SteadyFrame(wa1, wb1, i1, static_cast<u32>(q1), f, a0, b1, b2, twoA0, mixL, mixR, g2,
                z1, z2, ov[2], ov[3]);
    SteadyFrame(wa2, wb2, i2, static_cast<u32>(q2), f, a0, b1, b2, twoA0, mixL, mixR, g3,
                z1, z2, ov[4], ov[5]);
    SteadyFrame(wa3, wb3, i3, static_cast<u32>(q3), f, a0, b1, b2, twoA0, mixL, mixR, g4,
                z1, z2, ov[6], ov[7]);
}

// The timeline (tlh, one uint4 per handle: start frame, release frame, flags):
// a row with a start frame renders nothing, and advances nothing, before it;
// at its release frame it flips to the released machine (stage 0, looping off
// for SF2 sampleModes 3) exactly where the CPU flips state; a row that is held
// as a sustained loop until then (kTlPreSustained) runs the scalar sustained
// span's math up to the flip, which differs from the generic machine in its
// wrap bookkeeping.  A row without a timeline is {0, 0xFFFFFFFF, 0}.
#define TL_ACTIVE 0x80000000u
#define TL_PRE_SUSTAINED 1u
#define TL_CLEAR_LOOP 2u
#define TL_CUT 4u
#define TL_ONCE 8u
#define FLIPPED_BIT (1u << 28)
// A row that follows its channel's pitch bends (flags bit 2, channel in bits
// 8..11, base increment in word 7): at each bend of the block's table it takes
// the step phasefx::FromFloat(base * ratio), as the CPU rewrites phaseIncs.
#define ENV_FLAG_BEND 4u

// phasefx::FromFloat, bit for bit.
static __device__ __forceinline__ void StepFromFloat(float inc, u32& idx, u32& frac) {
    unsigned long long s = 0ull;
    if (inc > 0.0f) {
        const double scaled = __dmul_rn(static_cast<double>(inc), 4294967296.0);
        s = scaled < 9.0e18 ? __double2ull_rz(__dadd_rn(scaled, 0.5))
                            : 9000000000000000000ull;
    }
    idx = static_cast<u32>(s >> 32);
    frac = static_cast<u32>(s);
}

// Six blocks per SM: the register budget that still compiles without spills
// (seven spill), above the occupancy the compiler picks on its own.
extern "C" __global__ void __launch_bounds__(GROUP, 6) svms_env(
    const u32* __restrict__ store, u32* __restrict__ erows,
    const u32* __restrict__ elist, uint4* __restrict__ edyn,
    u32* __restrict__ state, float* __restrict__ partial, u32 uCount,
    u32 uFrames, u32 uListBase, u32 uGroupBase, u32 uRetireBits,
    uint4* __restrict__ tlh, u32* __restrict__ retiredBits,
    const u32* __restrict__ bends, const u32* __restrict__ order, u32 uSorted) {
    __shared__ float shw[2u * EBATCH * WARPS * 8u];
    const u32 t = threadIdx.x;
    const u32 g = blockIdx.x;
    const u32 idx = g * GROUP + t;
    const bool live = idx < uCount;
    u32 pos = uListBase + idx;   // as in svms_voice
    if (live && uSorted != 0u) pos = order[pos];

    u32 pIdx = 0u, pFrac = 0u, sIdx = 0u, sFrac = 0u;
    float z1 = 0.0f, z2 = 0.0f, gain = 0.0f;
    u32 stage = 3u, relRem = 0u, atkRem = 0u, decRem = 0u;
    u32 sampleStart = 0u, relEnd = 2u, relLoopS = 0u, relLoopE = 1u;
    bool filt = false, loop = false;
    float mixL = 0.0f, mixR = 0.0f, targetGain = 0.0f, sustainLevel = 0.0f;
    float attackStep = 0.0f, decaySlope = 1.0f, releaseDecay = 1.0f;
    float a0 = 0.0f, b1 = 0.0f, b2 = 0.0f, heldL = 0.0f, heldR = 0.0f;
    u32 tlStart = 0u, tlRelease = 0xFFFFFFFFu, tlFlags = 0u;
    u32 handle = 0u;
    // Bends: the row's next one in the table (opPos, at frame nextOp).
    u32 opPos = 0u, opEnd = 0u, nextOp = 0xFFFFFFFFu;
    float bendBase = 0.0f;
    bool bent = false;
    if (live) {
        handle = elist[pos];
        const size_t sb = static_cast<size_t>(handle) * 9u;
        const size_t r = static_cast<size_t>(handle) * 20u;
        pIdx = state[sb];
        pFrac = state[sb + 8u];
        z1 = Bf(state[sb + 1u]);
        z2 = Bf(state[sb + 2u]);
        gain = Bf(state[sb + 3u]);
        stage = state[sb + 4u];
        atkRem = state[sb + 5u];
        decRem = state[sb + 6u];
        relRem = state[sb + 7u];
        sampleStart = erows[r];
        const u32 flags = erows[r + 1u];
        filt = (flags & 1u) != 0u;
        loop = (flags & 2u) != 0u;
        relEnd = erows[r + 2u];
        relLoopS = erows[r + 3u];
        relLoopE = erows[r + 4u];
        sIdx = erows[r + 5u];
        sFrac = erows[r + 6u];
        mixL = Bf(erows[r + 8u]);
        mixR = Bf(erows[r + 9u]);
        targetGain = Bf(erows[r + 10u]);
        sustainLevel = Bf(erows[r + 11u]);
        attackStep = Bf(erows[r + 12u]);
        decaySlope = Bf(erows[r + 13u]);
        releaseDecay = Bf(erows[r + 14u]);
        a0 = Bf(erows[r + 15u]);
        b1 = Bf(erows[r + 16u]);
        b2 = Bf(erows[r + 17u]);
        heldL = Bf(erows[r + 18u]);
        heldR = Bf(erows[r + 19u]);
        const uint4 th = tlh[handle];
        tlStart = th.x;
        tlRelease = th.y;
        tlFlags = th.z;
        if ((flags & ENV_FLAG_BEND) != 0u) {
            // Table: 17 channel offsets, then (frame, ratio) pairs; th.w = the
            // channel's bends dispatched before the row started this block.
            const u32 ch = (flags >> 8u) & 15u;
            opPos = bends[ch] + th.w;
            opEnd = bends[ch + 1u];
            if (opPos < opEnd) nextOp = bends[17u + 2u * opPos];
            bendBase = Bf(erows[r + 7u]);
        }
    }
    const float twoA0 = 2.0f * a0;
    const float kScale = 1.0f / 32768.0f;
    const float retireThreshold = Bf(uRetireBits);
    const u32 kForever = 0xFFFFFFFFu;
    const bool clearLoop = (tlFlags & TL_CLEAR_LOOP) != 0u;
    bool preSustained = (tlFlags & TL_PRE_SUSTAINED) != 0u;
    bool flipped = false;
    u32 stageAtFlip = 0u;
    float gainAtFlip = 0.0f;
    // The held machine reads render gains.
    const float heldLs = heldL * kScale;
    const float heldRs = heldR * kScale;
    bool alive = live;
    u32 retire = 0xFFFFFFu;
    // Some row of the warp filters (filt never changes inside the block).
    const bool warpFilt = __any_sync(0xFFFFFFFFu, filt);
    const u32 tiles = (uFrames + TILE - 1u) / TILE;
    // Four-frame fast path: the four frames of the tile are all interior (same
    // sample pair, no wrap, no end of sample), so the loads can be issued up
    // front.  The envelope (any stage), filter and retirement still run frame
    // by frame in the generic machine's order.  A timeline row takes it on
    // tiles past its start frame that do not hold its release frame (the flip,
    // the only change of its loop flag, happens between tiles), unless it is
    // still held as a sustained loop.
    for (u32 tile = 0u; tile < tiles; ++tile) {
        const u32 n0 = tile * TILE;
        // A warp none of whose rows is alive and started by the tile's end
        // (retired rows, rows that start later) only adds its zeros.
        if (!__any_sync(0xFFFFFFFFu, alive && tlStart < n0 + TILE)) {
            ReduceTile<true>(nullptr, tile, tiles, t, uGroupBase + g, uFrames, partial, shw, true);
            continue;
        }
        const u32 interiorLimit = loop ? relLoopE : relEnd;
        // A steady chunk: CHUNK_TILES tiles (CHUNK frames) start here, and every
        // live row of the warp would take steady fast tiles through all of
        // them.  The chunk then runs as one: one check, the cursor as a 64-bit
        // add, and a streaming reduce-scatter of the CHUNK x 2 values that sums
        // every frame over the lanes in the same order as ReduceTile (lane bits
        // 4, 3, 2, 1, 0), into the same shared slots.
        if ((tile & (CHUNK_TILES - 1u)) == 0u && n0 + CHUNK <= uFrames) {
            bool batch = alive && !preSustained && n0 >= tlStart &&
                         (tlRelease < n0 || tlRelease - n0 >= CHUNK) &&
                         nextOp >= n0 + CHUNK;
            const u64 step64 = (static_cast<u64>(sIdx) << 32) | sFrac;
            u64 pos64 = (static_cast<u64>(pIdx) << 32) | pFrac;
            if (batch) {
                // The cursor only moves forward, so frame CHUNK - 1 is the
                // furthest one read.
                const u64 lastPos = pos64 + step64 * (CHUNK - 1u);
                batch = static_cast<u32>(lastPos >> 32) + 1u < interiorLimit &&
                        (!loop || static_cast<u32>((lastPos + step64) >> 32) < relLoopE);
            }
            if (batch) {
                if (stage == 0u) {
                    if (relRem != kForever) {
                        batch = relRem > CHUNK;
                    } else {
                        // A release gain never rises (0 <= decay <= 1), so the
                        // batch's last gain is its smallest.
                        float gl = gain;
#pragma unroll
                        for (u32 k = 0u; k < CHUNK; ++k) gl = gl * releaseDecay;
                        batch = gain >= 0.0f && releaseDecay >= 0.0f &&
                                releaseDecay <= 1.0f && !(gl < retireThreshold);
                    }
                } else if (stage == 1u) {
                    batch = atkRem > CHUNK;
                } else if (stage == 2u) {
                    batch = decRem > CHUNK;
                }
            }
            if (__all_sync(0xFFFFFFFFu, batch || !alive)) {
                const u32 lane32 = t & 31u;
                const bool up16 = (lane32 & 16u) != 0u, up8 = (lane32 & 8u) != 0u;
                const bool up4 = (lane32 & 4u) != 0u, up2 = (lane32 & 2u) != 0u;
                const bool up1 = (lane32 & 1u) != 0u;
                float qL[CHUNK_TILES], qR[CHUNK_TILES];
#pragma unroll
                for (u32 gi = 0u; gi < CHUNK_TILES; ++gi) {
                    float o[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
                    if (batch) {
                        if (warpFilt)
                            SteadyGroup<true>(store, pos64, step64, sampleStart, filt, stage,
                                              gain, releaseDecay, attackStep, targetGain,
                                              decaySlope, sustainLevel, a0, b1, b2, twoA0,
                                              mixL, mixR, z1, z2, o);
                        else
                            SteadyGroup<false>(store, pos64, step64, sampleStart, filt, stage,
                                               gain, releaseDecay, attackStep, targetGain,
                                               decaySlope, sustainLevel, a0, b1, b2, twoA0,
                                               mixL, mixR, z1, z2, o);
                    }
                    // Lane bit 4: frame bit 0; lane bit 3: frame bit 1.
                    float p0L, p0R, p1L, p1R;
                    BUTTERFLY(o[0], o[2], 16, up16, p0L)
                    BUTTERFLY(o[1], o[3], 16, up16, p0R)
                    BUTTERFLY(o[4], o[6], 16, up16, p1L)
                    BUTTERFLY(o[5], o[7], 16, up16, p1R)
                    BUTTERFLY(p0L, p1L, 8, up8, qL[gi])
                    BUTTERFLY(p0R, p1R, 8, up8, qR[gi])
                }
                // Lane bit 2: tile bit 0; lane bit 1: tile bit 1; lane bit 0:
                // the channel.
                float r0L, r0R, r1L, r1R, sL, sR, fin;
                BUTTERFLY(qL[0], qL[1], 4, up4, r0L)
                BUTTERFLY(qR[0], qR[1], 4, up4, r0R)
                BUTTERFLY(qL[2], qL[3], 4, up4, r1L)
                BUTTERFLY(qR[2], qR[3], 4, up4, r1R)
                BUTTERFLY(r0L, r1L, 2, up2, sL)
                BUTTERFLY(r0R, r1R, 2, up2, sR)
                BUTTERFLY(sL, sR, 1, up1, fin)
                if (batch) {
                    pIdx = static_cast<u32>(pos64 >> 32);
                    pFrac = static_cast<u32>(pos64);
                    if (stage == 0u) {
                        if (relRem != kForever) relRem -= CHUNK;
                    } else if (stage == 1u) {
                        atkRem -= CHUNK;
                    } else if (stage == 2u) {
                        decRem -= CHUNK;
                    }
                }
                const u32 inBatch = (tile & (EBATCH - 1u)) + ((lane32 >> 2u) & 1u) +
                                    (((lane32 >> 1u) & 1u) << 1u);
                const u32 vi = ((((lane32 >> 4u) & 1u) | (((lane32 >> 3u) & 1u) << 1u)) << 1u) |
                               (lane32 & 1u);
                const u32 buf = (tile / EBATCH) & 1u;
                shw[((buf * EBATCH + inBatch) * WARPS + (t >> 5u)) * 8u + vi] = fin;
                tile += CHUNK_TILES - 1u;
                if ((tile & (EBATCH - 1u)) == EBATCH - 1u || tile == tiles - 1u)
                    FlushBatch(tile, tile & (EBATCH - 1u), buf, t, uGroupBase + g, uFrames,
                               partial, shw);
                continue;
            }
        }
        float ov[8] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        // Every live row of the warp is released: the fast tile takes the
        // branch-free release frame (the stage cannot change inside a fast
        // tile, which holds no release frame).
        const bool released = __all_sync(0xFFFFFFFFu, !alive || stage == 0u);
        bool fast = alive && !preSustained && n0 + TILE <= uFrames && n0 >= tlStart &&
                    (tlRelease < n0 || tlRelease - n0 >= TILE) && nextOp >= n0 + TILE;
        // Cursor positions of frames 1..3 and the one after the tile (exact).
        u32 a1i = pIdx, a1f = pFrac, a2i = 0u, a2f = 0u, a3i = 0u, a3f = 0u;
        u32 a4i = 0u, a4f = 0u;
        if (fast) {
            FX_ADD(a1i, a1f, sIdx, sFrac)
            a2i = a1i; a2f = a1f; FX_ADD(a2i, a2f, sIdx, sFrac)
            a3i = a2i; a3f = a2f; FX_ADD(a3i, a3f, sIdx, sFrac)
            a4i = a3i; a4f = a3f; FX_ADD(a4i, a4f, sIdx, sFrac)
            fast = a3i + 1u < interiorLimit && (!loop || a4i < relLoopE);
        }
        // A steady tile: no fast row of the warp changes stage, finishes or
        // retires inside it, so its four gains are known up front (the same
        // recurrence, frame by frame) and the frames skip the bookkeeping.
        float g1 = gain, g2 = gain, g3 = gain, g4 = gain;
        bool quiet = true;
        if (fast) {
            SteadyGains(stage, gain, releaseDecay, attackStep, targetGain, decaySlope,
                        sustainLevel, g1, g2, g3, g4);
            if (stage == 0u) {
                quiet = relRem != kForever
                    ? relRem > TILE
                    : !(g1 < retireThreshold) && !(g2 < retireThreshold) &&
                          !(g3 < retireThreshold) && !(g4 < retireThreshold);
            } else if (stage == 1u) {
                quiet = atkRem > TILE;
            } else if (stage == 2u) {
                quiet = decRem > TILE;
            }
        }
        const bool steady = __all_sync(0xFFFFFFFFu, quiet);
        if (fast) {
            const u32 q0 = pIdx;
            const u32 q1 = a1i;
            const u32 q2 = a2i;
            const u32 q3 = a3i;
            const u32 i0 = (sampleStart + q0) >> 1u;
            const u32 i1 = (sampleStart + q1) >> 1u;
            const u32 i2 = (sampleStart + q2) >> 1u;
            const u32 i3 = (sampleStart + q3) >> 1u;
            const u32 wa0 = store[i0], wb0 = store[i0 + 1u];
            const u32 wa1 = store[i1], wb1 = store[i1 + 1u];
            const u32 wa2 = store[i2], wb2 = store[i2 + 1u];
            const u32 wa3 = store[i3], wb3 = store[i3 + 1u];
            // The cursor advances with every frame the row was alive for, the
            // retiring frame included (as in the scalar machine).
            if (steady) {
                // A warp without a filtered row runs the frames compiled
                // without the filter (predicated off, it still costs issue
                // slots).
#define STEADY_TILE(FILT)                                                                              SteadyFrame(wa0, wb0, sampleStart + q0, pFrac, FILT, a0, b1, b2, twoA0,                             mixL, mixR, g1, z1, z2, ov[0], ov[1]);                                     SteadyFrame(wa1, wb1, sampleStart + q1, a1f, FILT, a0, b1, b2, twoA0,                               mixL, mixR, g2, z1, z2, ov[2], ov[3]);                                     SteadyFrame(wa2, wb2, sampleStart + q2, a2f, FILT, a0, b1, b2, twoA0,                               mixL, mixR, g3, z1, z2, ov[4], ov[5]);                                     SteadyFrame(wa3, wb3, sampleStart + q3, a3f, FILT, a0, b1, b2, twoA0,                               mixL, mixR, g4, z1, z2, ov[6], ov[7]);
                if (warpFilt) {
                    STEADY_TILE(filt)
                } else {
                    STEADY_TILE(false)
                }
#undef STEADY_TILE
                gain = g4;
                if (stage == 0u) {
                    if (relRem != kForever) relRem -= TILE;
                } else if (stage == 1u) {
                    atkRem -= TILE;
                } else if (stage == 2u) {
                    decRem -= TILE;
                }
                pIdx = a4i;
                pFrac = a4f;
            } else if (released) {
                const bool live0 = alive;
                EnvReleaseFrame(wa0, wb0, q0, sampleStart, pFrac, n0, filt, a0, b1, b2,
                                twoA0, mixL, mixR, releaseDecay, retireThreshold, gain,
                                relRem, z1, z2, alive, retire, ov[0], ov[1]);
                const bool live1 = alive;
                EnvReleaseFrame(wa1, wb1, q1, sampleStart, a1f, n0 + 1u, filt, a0, b1,
                                b2, twoA0, mixL, mixR, releaseDecay, retireThreshold,
                                gain, relRem, z1, z2, alive, retire, ov[2], ov[3]);
                const bool live2 = alive;
                EnvReleaseFrame(wa2, wb2, q2, sampleStart, a2f, n0 + 2u, filt, a0, b1,
                                b2, twoA0, mixL, mixR, releaseDecay, retireThreshold,
                                gain, relRem, z1, z2, alive, retire, ov[4], ov[5]);
                const bool live3 = alive;
                EnvReleaseFrame(wa3, wb3, q3, sampleStart, a3f, n0 + 3u, filt, a0, b1,
                                b2, twoA0, mixL, mixR, releaseDecay, retireThreshold,
                                gain, relRem, z1, z2, alive, retire, ov[6], ov[7]);
                // The cursor stops after the frame the row retired on.
                pIdx = live3 ? a4i : live2 ? a3i : live1 ? a2i : live0 ? a1i : pIdx;
                pFrac = live3 ? a4f : live2 ? a3f : live1 ? a2f : live0 ? a1f : pFrac;
            } else {
                float oL, oR;
                const u32 q0f = pFrac;
                const bool live0 = alive;
                EnvFastFrame(wa0, wb0, q0, sampleStart, q0f, n0, stage, filt,
                             a0, b1, b2, twoA0, mixL, mixR, releaseDecay,
                             retireThreshold, gain, relRem, z1, z2, alive,
                             retire, oL, oR, atkRem, decRem, attackStep,
                             decaySlope, targetGain, sustainLevel);
                ov[0] = oL; ov[1] = oR;
                if (live0) { pIdx = a1i; pFrac = a1f; }
                const bool live1 = alive;
                EnvFastFrame(wa1, wb1, q1, sampleStart, a1f, n0 + 1u, stage, filt,
                             a0, b1, b2, twoA0, mixL, mixR, releaseDecay,
                             retireThreshold, gain, relRem, z1, z2, alive,
                             retire, oL, oR, atkRem, decRem, attackStep,
                             decaySlope, targetGain, sustainLevel);
                ov[2] = oL; ov[3] = oR;
                if (live1) { pIdx = a2i; pFrac = a2f; }
                const bool live2 = alive;
                EnvFastFrame(wa2, wb2, q2, sampleStart, a2f, n0 + 2u, stage, filt,
                             a0, b1, b2, twoA0, mixL, mixR, releaseDecay,
                             retireThreshold, gain, relRem, z1, z2, alive,
                             retire, oL, oR, atkRem, decRem, attackStep,
                             decaySlope, targetGain, sustainLevel);
                ov[4] = oL; ov[5] = oR;
                if (live2) { pIdx = a3i; pFrac = a3f; }
                const bool live3 = alive;
                EnvFastFrame(wa3, wb3, q3, sampleStart, a3f, n0 + 3u, stage, filt,
                             a0, b1, b2, twoA0, mixL, mixR, releaseDecay,
                             retireThreshold, gain, relRem, z1, z2, alive,
                             retire, oL, oR, atkRem, decRem, attackStep,
                             decaySlope, targetGain, sustainLevel);
                ov[6] = oL; ov[7] = oR;
                if (live3) { pIdx = a4i; pFrac = a4f; }
            }
        } else {
#pragma unroll
            for (u32 k = 0u; k < TILE; ++k) {
                const u32 n = tile * TILE + k;
                float oL = 0.0f;
                float oR = 0.0f;
                if (alive && n < uFrames && n >= tlStart) {
                    if (n == tlRelease) {
                        // The exact-frame release flip: what the CPU does when
                        // it sets the voice Releasing between two segments.
                        flipped = true;
                        stageAtFlip = stage;
                        gainAtFlip = gain;
                        stage = 0u;
                        if (clearLoop) loop = false;
                        preSustained = false;
                        if ((tlFlags & TL_CUT) != 0u) {
                            // A stolen row: a 64-frame fade to the retire
                            // floor from here instead of its own release.
                            releaseDecay = 0.871468f;   // 1.5e-4^(1/64)
                            relRem = 64u;
                        }
                    }
                    if (n >= nextOp) {
                        // The bends on this frame (the last one counts), before
                        // its sample, as the CPU cuts its span there.
                        float ratio;
                        do {
                            ratio = Bf(bends[17u + 2u * opPos + 1u]);
                            ++opPos;
                        } while (opPos < opEnd && bends[17u + 2u * opPos] <= n);
                        nextOp = opPos < opEnd ? bends[17u + 2u * opPos] : kForever;
                        StepFromFloat(__fmul_rn(bendBase, ratio), sIdx, sFrac);
                        bent = true;
                    }
                    if (preSustained) {
                        // The sustained span's frame (the sustained kernel's
                        // general path): interior or edge frame.
                        u32 first;
                        float frac;
                        bool edge;
                        Classify(true, pIdx, pFrac, sIdx, sFrac, first, frac,
                                 edge, sampleStart, relLoopS, relLoopE);
                        const int s0 = Sample16(store, first);
                        const int s1 = edge
                            ? Sample16(store, sampleStart + relLoopS)
                            : Sample16(store, first + 1u);
                        const float d = static_cast<float>(s1 - s0);
                        const float m = d * frac;
                        const float u = static_cast<float>(s0) + m;
                        if (filt) {
                            const float smp = u * kScale;
                            const float outv = smp * a0 + z1;
                            const float zin = smp * twoA0 + z2;
                            const float fb1 = b1 * outv;
                            const float nz1 = zin - fb1;
                            const float zin2 = smp * a0;
                            const float fb2 = b2 * outv;
                            z1 = nz1;
                            z2 = zin2 - fb2;
                            oL = outv * heldL;
                            oR = outv * heldR;
                        } else {
                            oL = u * heldLs;
                            oR = u * heldRs;
                        }
                    } else {
                        u32 base = pIdx;
                        bool ended = false;
                        if (base + 1u >= relEnd) {
                            if (!loop) {
                                ended = true;
                            } else {
                                pIdx = relLoopS;
                                pFrac = 0u;
                                base = relLoopS;
                            }
                        }
                        if (ended) {
                            retire = n;
                            alive = false;
                        } else {
                            u32 nextRel = base + 1u;
                            if (loop && nextRel >= relLoopE) nextRel = relLoopS;
                            if (nextRel >= relEnd) nextRel = relEnd - 1u;
                            const float frac = FxWeight(pFrac);
                            const int s0 = Sample16(store, sampleStart + base);
                            const int s1 = Sample16(store, sampleStart + nextRel);
                            const float d = static_cast<float>(s1 - s0);
                            const float m = d * frac;
                            const float u = static_cast<float>(s0) + m;
                            bool relFin = false;
                            if (stage == 0u) {
                                if (relRem == 0u) {
                                    relFin = true;
                                } else {
                                    gain *= releaseDecay;
                                    if (relRem != kForever) {
                                        --relRem;
                                        relFin = relRem == 0u;
                                    }
                                }
                            } else if (stage != 3u) {
                                if (stage == 1u) {
                                    if (atkRem > 0u) {
                                        gain += attackStep;
                                        --atkRem;
                                        if (gain > targetGain) gain = targetGain;
                                    } else {
                                        gain = targetGain;
                                    }
                                    if (atkRem == 0u) stage = decRem > 0u ? 2u : 3u;
                                }
                                if (stage == 2u) {
                                    if (decRem > 0u) {
                                        gain *= decaySlope;
                                        --decRem;
                                        if (gain < sustainLevel) gain = sustainLevel;
                                    } else {
                                        gain = sustainLevel;
                                    }
                                    if (decRem == 0u) stage = 3u;
                                }
                            }
                            FX_ADD(pIdx, pFrac, sIdx, sFrac)
                            if (loop) FxWrap(pIdx, relLoopS, relLoopE);
                            float smp = u * kScale;
                            if (filt) {
                                const float outv = smp * a0 + z1;
                                const float zin = smp * twoA0 + z2;
                                const float fb1 = b1 * outv;
                                const float nz1 = zin - fb1;
                                const float zin2 = smp * a0;
                                const float fb2 = b2 * outv;
                                z1 = nz1;
                                z2 = zin2 - fb2;
                                smp = outv;
                            }
                            const float scaled = smp * gain;
                            oL = scaled * mixL;
                            oR = scaled * mixR;
                            if (relFin || (stage == 0u && relRem == kForever &&
                                           gain < retireThreshold)) {
                                retire = n;
                                alive = false;
                            }
                        }
                    }
                }
                ov[2u * k] = oL;
                ov[2u * k + 1u] = oR;
            }
        }
        ReduceTile<true>(ov, tile, tiles, t, uGroupBase + g, uFrames, partial, shw);
    }
    if (live) {
        // A row that left its sustain stage at the flip reports its gain at the
        // flip in attackRem (the stage's counters are zero), for the CPU's
        // render-gain bake.
        const bool gainSlot = flipped && stageAtFlip == 3u;
        const u32 shownStage = flipped ? stageAtFlip : stage;
        edyn[static_cast<size_t>(pos) * 3u] =
            make_uint4(pIdx, Fb(z1), Fb(z2), Fb(gain));
        edyn[static_cast<size_t>(pos) * 3u + 2u] =
            make_uint4(pFrac, 0u, 0u, 0u);
        edyn[static_cast<size_t>(pos) * 3u + 1u] =
            make_uint4((shownStage << 24u) | (flipped ? FLIPPED_BIT : 0u) |
                           (retire & 0xFFFFFFu),
                       gainSlot ? Fb(gainAtFlip) : atkRem,
                       gainSlot ? 0u : decRem, relRem);
        const size_t sb = static_cast<size_t>(handle) * 9u;
        state[sb] = pIdx;
        state[sb + 8u] = pFrac;
        state[sb + 1u] = Fb(z1);
        state[sb + 2u] = Fb(z2);
        state[sb + 3u] = Fb(gain);
        state[sb + 4u] = stage;
        state[sb + 5u] = atkRem;
        state[sb + 6u] = decRem;
        state[sb + 7u] = relRem;
        if (bent) {
            // The step the bends left, for the blocks after.
            const size_t r = static_cast<size_t>(handle) * 20u;
            erows[r + 5u] = sIdx;
            erows[r + 6u] = sFrac;
        }
        if ((tlFlags & TL_ONCE) != 0u) {
            // The timeline was this block's: clear it, and keep what the flip
            // changed in the row's static words.
            tlh[handle] = make_uint4(0u, kForever, 0u, 0u);
            if (flipped) {
                const size_t r = static_cast<size_t>(handle) * 20u;
                if ((tlFlags & TL_CUT) != 0u) erows[r + 14u] = Fb(0.871468f);
                else if (clearLoop) erows[r + 1u] &= ~2u;
            }
        }
    }
    // One word per warp: which of its rows retired (warps start on multiples
    // of 32 in the list when the part's list does; unsorted parts only).
    const u32 retiredMask = __ballot_sync(0xFFFFFFFFu, live && retire != 0xFFFFFFu);
    if ((t & 31u) == 0u && live && (uListBase & 31u) == 0u)
        retiredBits[(uListBase + idx) >> 5] = retiredMask;
}

// Orders a part's list positions by a 24-bit key: a stable LSD radix sort
// with two 12-bit digits (the CPU's GpuStage::SortRows, so equal keys keep list
// order and the permutation is the same).  Per digit: svms_sort_hist counts
// the digits of each 1024-element tile, svms_sort_scan turns the
// digit-major tile counts into start offsets, svms_sort_scatter places each
// element (in order inside its tile).  Values are absolute list positions.
#define SORT_TILE 1024u
#define SORT_DIGITS 4096u

// The first pass (uFirst; the low digit's unless only the high digit
// varies) reads the keys from the host and keeps a device copy, indexed by
// list position, for the second.
extern "C" __global__ void __launch_bounds__(256) svms_sort_hist(
    const u32* __restrict__ keysHost, u32* __restrict__ keysDev,
    const u32* __restrict__ valsIn, u32* __restrict__ tileHist,
    u32 uCount, u32 uBase, u32 uShift, u32 uTiles,
    const u32* __restrict__ listHost, u32* __restrict__ listDev, u32 uFirst) {
    __shared__ u32 hist[SORT_DIGITS];
    const u32 t = threadIdx.x;
    for (u32 d = t; d < SORT_DIGITS; d += 256u) hist[d] = 0u;
    __syncthreads();
    const u32 tile = blockIdx.x;
    const u32 lane = t & 31u;
    for (u32 r = 0u; r < SORT_TILE / 256u; ++r) {
        const u32 j = tile * SORT_TILE + r * 256u + t;
        u32 d = 0xFFFFFFFFu;
        if (j < uCount) {
            u32 key;
            if (uFirst != 0u) {
                // The first pass also brings the list into device memory: the
                // render kernel reads it in key order, which over the bus
                // would be one transaction per row.
                key = keysHost[uBase + j];
                keysDev[uBase + j] = key;
                listDev[uBase + j] = listHost[uBase + j];
            } else {
                key = keysDev[valsIn[uBase + j]];
            }
            d = (key >> uShift) & (SORT_DIGITS - 1u);
        }
        // One add per digit and warp: keys share digits a lot (voices on the
        // same sample), and per-element atomics on one counter serialize.
        const u32 peers = __match_any_sync(0xFFFFFFFFu, d);
        if (d != 0xFFFFFFFFu && lane == static_cast<u32>(__ffs(peers)) - 1u)
            atomicAdd(&hist[d], static_cast<u32>(__popc(peers)));
    }
    __syncthreads();
    for (u32 d = t; d < SORT_DIGITS; d += 256u) tileHist[d * uTiles + tile] = hist[d];
}

// The tile counts are digit-major (digit d's tiles at d * uTiles): one warp
// per digit turns its row into exclusive offsets within the digit and writes
// the digit's total; svms_sort_digits then turns the totals into start
// offsets.
extern "C" __global__ void __launch_bounds__(256) svms_sort_scan(
    u32* __restrict__ tileHist, u32* __restrict__ totals, u32 uTiles) {
    const u32 lane = threadIdx.x & 31u;
    const u32 d = blockIdx.x * 8u + (threadIdx.x >> 5u);
    u32* row = tileHist + static_cast<size_t>(d) * uTiles;
    u32 run = 0u;
    for (u32 i0 = 0u; i0 < uTiles; i0 += 32u) {
        const u32 i = i0 + lane;
        const u32 c = i < uTiles ? row[i] : 0u;
        u32 x = c;
        for (u32 m = 1u; m < 32u; m <<= 1u) {
            const u32 y = __shfl_up_sync(0xFFFFFFFFu, x, m);
            if (lane >= m) x += y;
        }
        if (i < uTiles) row[i] = run + x - c;
        run += __shfl_sync(0xFFFFFFFFu, x, 31);
    }
    if (lane == 0u) totals[d] = run;
}

// Exclusive scan of the SORT_DIGITS totals in place (one block of 1024).
extern "C" __global__ void __launch_bounds__(1024) svms_sort_digits(u32* __restrict__ totals) {
    __shared__ u32 warpSums[32];
    const u32 t = threadIdx.x, lane = t & 31u, warp = t >> 5u;
    u32 v[4];
    u32 s = 0u;
    for (u32 k = 0u; k < 4u; ++k) { v[k] = totals[t * 4u + k]; s += v[k]; }
    u32 x = s;
    for (u32 m = 1u; m < 32u; m <<= 1u) {
        const u32 y = __shfl_up_sync(0xFFFFFFFFu, x, m);
        if (lane >= m) x += y;
    }
    if (lane == 31u) warpSums[warp] = x;
    __syncthreads();
    if (t == 0u) {
        u32 run = 0u;
        for (u32 w = 0u; w < 32u; ++w) { const u32 c = warpSums[w]; warpSums[w] = run; run += c; }
    }
    __syncthreads();
    u32 run = warpSums[warp] + x - s;
    for (u32 k = 0u; k < 4u; ++k) { totals[t * 4u + k] = run; run += v[k]; }
}

extern "C" __global__ void __launch_bounds__(256) svms_sort_scatter(
    const u32* __restrict__ keysDev, const u32* __restrict__ valsIn,
    u32* __restrict__ valsOut, const u32* __restrict__ tileHist,
    u32 uCount, u32 uBase, u32 uShift, u32 uTiles, const u32* __restrict__ starts,
    u32 uFirst) {
    __shared__ u32 running[SORT_DIGITS];
    __shared__ u32 digits[256];
    const u32 t = threadIdx.x;
    const u32 tile = blockIdx.x;
    for (u32 d = t; d < SORT_DIGITS; d += 256u)
        running[d] = starts[d] + tileHist[d * uTiles + tile];
    __syncthreads();
    for (u32 r = 0u; r < SORT_TILE / 256u; ++r) {
        const u32 j = tile * SORT_TILE + r * 256u + t;
        const bool in = j < uCount;
        u32 val = 0u, d = 0xFFFFFFFFu;
        if (in) {
            val = uFirst != 0u ? uBase + j : valsIn[uBase + j];
            d = (keysDev[val] >> uShift) & (SORT_DIGITS - 1u);
        }
        digits[t] = d;
        // Rank among this round's earlier elements with the same digit: the
        // thread's own warp first (match; lanes past the end carry a digit no
        // element has), then the earlier warps of the round.
        const u32 lane = t & 31u;
        const u32 peers = __match_any_sync(0xFFFFFFFFu, d);
        __syncthreads();
        if (in) {
            u32 rank = __popc(peers & ((1u << lane) - 1u));
            for (u32 s = 0u; s < (t & ~31u); ++s) rank += digits[s] == d ? 1u : 0u;
            valsOut[uBase + running[d] + rank] = val;
        }
        __syncthreads();
        if (in && lane == 31u - static_cast<u32>(__clz(peers)))
            atomicAdd(&running[d], static_cast<u32>(__popc(peers)));
        __syncthreads();
    }
}

// Adds the partial sums of the groups [uGroupFirst, +uGroups) frame by frame,
// in group order (the order the GLSL reduction uses).
extern "C" __global__ void svms_reduce(
    const float* __restrict__ partial, float* __restrict__ mixout, u32 uFrames,
    u32 uGroups, u32 uGroupFirst, u32 uMixBase) {
    const u32 i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= uFrames * 2u) return;
    float acc = 0.0f;
    const size_t stride = static_cast<size_t>(uFrames) * 2u;
    for (u32 g = 0u; g < uGroups; ++g)
        acc += partial[(static_cast<size_t>(uGroupFirst) + g) * stride + i];
    mixout[static_cast<size_t>(uMixBase) + i] = acc;
}

// The upload kernels read the records straight from mapped host memory, one
// thread per record word, so each warp reads whole lines; each record's
// handle (its word 0) reaches the other words through shared memory.

// Static row records (16 words) into the handle-indexed row and state buffers.
// 16 records per block of 256 threads.
extern "C" __global__ void __launch_bounds__(256) svms_scatter(
    u32* __restrict__ rows, const u32* __restrict__ upload,
    u32* __restrict__ state, u32 uCount, u32 uBase) {
    __shared__ u32 handles[16];
    const u32 r = threadIdx.x >> 4u, w = threadIdx.x & 15u;
    const u32 rec = blockIdx.x * 16u + r;
    const bool live = rec < uCount;
    u32 x = 0u;
    if (live) x = upload[(static_cast<size_t>(uBase) + rec) * 16u + w];
    if (w == 0u) handles[r] = x;
    __syncthreads();
    if (!live || w == 0u) return;
    const size_t h = handles[r];
    if (w <= 12u) rows[h * 12u + (w - 1u)] = x;
    else state[h * 9u + (w - 13u)] = x;
    if (w == 6u) state[h * 9u + 8u] = x;
}

// Envelope row records (36 words): statics, dynamic state and the block
// timeline (words 30..32, its fourth word zero).  8 records per block of 288.
extern "C" __global__ void __launch_bounds__(288) svms_env_scatter(
    u32* __restrict__ erows, const u32* __restrict__ eupload,
    u32* __restrict__ state, uint4* __restrict__ tlh, u32 uCount, u32 uBase) {
    __shared__ u32 handles[8], modes[8];
    const u32 r = threadIdx.x / 36u, w = threadIdx.x - r * 36u;
    const u32 rec = blockIdx.x * 8u + r;
    const bool live = rec < uCount;
    u32 x = 0u;
    if (live) x = eupload[(static_cast<size_t>(uBase) + rec) * 36u + w];
    if (w == 0u) handles[r] = x;
    if (w == 34u) modes[r] = x;
    __syncthreads();
    if (!live || w == 0u || w > 33u) return;
    const size_t h = handles[r];
    if (w <= 20u) {
        // The step words (5, 6) of a row keeping or copying GPU state are the
        // GPU's too: bends rewrite them there.
        const u32 mode = modes[r];
        if (w != 6u && w != 7u || mode == 0u) erows[h * 20u + (w - 1u)] = x;
        else if (mode != 0xFFFFFFFFu)
            erows[h * 20u + (w - 1u)] = erows[static_cast<size_t>(mode - 1u) * 20u + (w - 1u)];
    } else if (w <= 29u) {
        // pad[1]: the record's state, the row's own GPU state, or a copy of
        // another row's.
        const u32 mode = modes[r];
        if (mode == 0u) state[h * 9u + (w - 21u)] = x;
        else if (mode != 0xFFFFFFFFu)
            state[h * 9u + (w - 21u)] = state[static_cast<size_t>(mode - 1u) * 9u + (w - 21u)];
    } else {
        // Word 33 (pad[0]) is the timeline's fourth word: the row's first bend.
        reinterpret_cast<u32*>(tlh)[h * 4u + (w - 30u)] = x;
    }
}
