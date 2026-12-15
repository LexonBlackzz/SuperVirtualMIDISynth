// The v4 voice kernel body.  Included by Kernel{Scalar,SSE2,AVX2}.cpp inside
// a namespace of their own, after they define kW (frames per chunk) and
// Fetch(), which turns kW sample positions into kW interpolated samples.
// Every helper here is local to that namespace on purpose (see Kernel.h).

inline uint32_t Index(uint64_t p) { return uint32_t(p >> 32); }
inline float Weight(uint64_t p) { return float(uint32_t(p) >> 8) * (1.0f / 16777216.0f); }

// One frame's envelope step.  Returns true when the voice is finished after
// this frame.
inline bool Envelope(Voice& v, float floor) {
    switch (v.stage) {
    case kDelay:
        if (--v.left == 0u) EnterStage(v, kAttack);
        return false;
    case kAttack:
        v.gain += v.attackStep;
        if (v.gain > v.target) v.gain = v.target;
        if (--v.left == 0u) { v.gain = v.target; EnterStage(v, kHold); }
        return false;
    case kHold:
        if (--v.left == 0u) EnterStage(v, kDecay);
        return false;
    case kDecay:
        v.gain *= v.decaySlope;
        if (v.gain < v.sustain) v.gain = v.sustain;
        if (--v.left == 0u) { v.gain = v.sustain; v.stage = kSustain; }
        return false;
    case kRelease:
        v.gain *= v.releaseDecay;
        if (v.relLeft == UINT32_MAX) return v.gain < floor;
        return --v.relLeft == 0u;
    default:
        return false;
    }
}

// The last index a chunk may read from without wrapping or running out.
inline uint32_t Limit(const Voice& v) { return v.loop ? v.loopEnd : v.end; }

// One frame, any state.  Writes the mixed sample (before mix gains) to `x`;
// returns false when the sample ran out before this frame (nothing produced).
inline bool Frame(Voice& v, const RunArgs& a, uint64_t step, float& x, bool& done) {
    uint32_t idx = Index(v.pos);
    if (idx + 1u >= v.end) {
        if (!v.loop) { done = true; return false; }
        v.pos = uint64_t(v.loopStart) << 32;
        idx = v.loopStart;
    }
    uint32_t next = idx + 1u;
    if (v.loop && next >= v.loopEnd) next = v.loopStart;
    if (next >= v.end) next = v.end - 1u;
    const float w = Weight(v.pos);
    const float s0 = float(a.samples[v.start + idx]) * (1.0f / 32768.0f);
    const float s1 = float(a.samples[v.start + next]) * (1.0f / 32768.0f);
    float s = s0 + (s1 - s0) * w;
    if (v.flags & kFilter) {
        const float y = s * v.fa0 + v.z1;
        v.z1 = s * (2.0f * v.fa0) + v.z2 - v.fb1 * y;
        v.z2 = s * v.fa0 - v.fb2 * y;
        s = y;
    }
    if (a.rot) {
        VoiceRotationState& r = *a.rot;
        if (r.form == 2u && a.hilbert) {
            const float h0 = float(a.hilbert[v.start + idx]) * (1.0f / 32768.0f);
            const float h1 = float(a.hilbert[v.start + next]) * (1.0f / 32768.0f);
            const float c = r.c, sn = r.s;
            r.c = c * r.dc - sn * r.ds;
            r.s = sn * r.dc + c * r.ds;
            s = s * c - (h0 + (h1 - h0) * w) * sn;
        } else if (r.form == 1u) {
            float t = r.a0 * s + r.z0; r.z0 = s - r.a0 * t;
            float y = r.a1 * t + r.z1; r.z1 = t - r.a1 * y;
            t = r.a2 * y + r.z2; r.z2 = y - r.a2 * t;
            y = r.a3 * t + r.z3; r.z3 = t - r.a3 * y;
            s = y;
        }
    }
    done = Envelope(v, a.floor);
    x = s * v.gain;
    v.pos += step;
    if (v.loop && Index(v.pos) >= v.loopEnd) {
        const uint64_t span = uint64_t(v.loopEnd - v.loopStart) << 32;
        v.pos -= span * ((v.pos - (uint64_t(v.loopStart) << 32)) / span);
    }
    return true;
}

// Frames the voice can run as whole chunks: no wrap, no sample end, no stage
// change, no filter state carried between lanes by the vector part.
inline uint32_t ChunkRun(const Voice& v, uint64_t step, uint32_t frames) {
    if (kW == 1 || v.stage == kDelay || v.stage == kHold) return 0u;
    const uint64_t limit = uint64_t(Limit(v) - 1u) << 32;  // idx + 1 < Limit
    if (v.pos >= limit || step == 0u) return 0u;
    uint64_t fit = (limit - v.pos - 1u) / step + 1u;        // frames with idx < Limit - 1
    if (v.stage == kAttack || v.stage == kDecay)
        fit = fit < v.left - 1u ? fit : v.left - 1u;         // stage ends in the scalar path
    if (v.stage == kRelease && v.relLeft != UINT32_MAX)
        fit = fit < v.relLeft - 1u ? fit : v.relLeft - 1u;
    const uint64_t n = fit < frames ? fit : frames;
    return uint32_t(n - n % kW);
}

inline uint32_t Run(Voice& v, const RunArgs& a, uint32_t frames) {
    const uint64_t step = uint64_t(double(v.step) * 4294967296.0);
    float fade = a.fade;
    uint32_t n = 0u;
    alignas(32) uint32_t idx[kW];
    alignas(32) float w[kW], x[kW], g[kW];
    while (n < frames) {
        const uint32_t run = a.rot || a.fadeStep != 0.0f ? 0u : ChunkRun(v, step, frames - n);
        if (run == 0u) {
            float s = 0.0f;
            bool done = false;
            const bool produced = Frame(v, a, step, s, done);
            if (produced && !a.mute) {
                a.outL[n] += s * fade * a.mixL;
                a.outR[n] += s * fade * a.mixR;
            }
            fade -= a.fadeStep;
            ++n;
            if (done) { v.stage = kDone; return produced ? n : n - 1u; }
            continue;
        }
        for (const uint32_t end = n + run; n < end; n += kW) {
            uint64_t p = v.pos;
            for (int k = 0; k < kW; ++k, p += step) { idx[k] = v.start + Index(p); w[k] = Weight(p); }
            v.pos = p;
            Fetch(a.samples, idx, w, x);
            if (v.flags & kFilter) {
                for (int k = 0; k < kW; ++k) {
                    const float y = x[k] * v.fa0 + v.z1;
                    v.z1 = x[k] * (2.0f * v.fa0) + v.z2 - v.fb1 * y;
                    v.z2 = x[k] * v.fa0 - v.fb2 * y;
                    x[k] = y;
                }
            }
            float gain = v.gain;
            switch (v.stage) {
            case kAttack:
                for (int k = 0; k < kW; ++k) { gain += v.attackStep; if (gain > v.target) gain = v.target; g[k] = gain; }
                v.left -= kW;
                break;
            case kDecay:
                for (int k = 0; k < kW; ++k) { gain *= v.decaySlope; if (gain < v.sustain) gain = v.sustain; g[k] = gain; }
                v.left -= kW;
                break;
            case kRelease:
                for (int k = 0; k < kW; ++k) { gain *= v.releaseDecay; g[k] = gain; }
                if (v.relLeft != UINT32_MAX) v.relLeft -= kW;
                break;
            default:
                for (int k = 0; k < kW; ++k) g[k] = gain;
                break;
            }
            v.gain = gain;
            if (!a.mute) {
                float* outL = a.outL + n;
                float* outR = a.outR + n;
                for (int k = 0; k < kW; ++k) {
                    const float s = x[k] * g[k];
                    outL[k] += s * a.mixL;
                    outR[k] += s * a.mixR;
                }
            }
            if (v.stage == kRelease && v.relLeft == UINT32_MAX && v.gain < a.floor) {
                v.stage = kDone;
                return n + kW;
            }
        }
        if (v.loop && Index(v.pos) >= v.loopEnd) {
            const uint64_t span = uint64_t(v.loopEnd - v.loopStart) << 32;
            v.pos -= span * ((v.pos - (uint64_t(v.loopStart) << 32)) / span);
        }
    }
    return frames;
}
