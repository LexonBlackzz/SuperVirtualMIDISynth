// The v4 voice kernel body.  Included by Kernel{Scalar,SSE2,AVX2}.cpp inside
// a namespace of their own, after they define kW (frames per chunk), a float
// vector F of kW lanes (Set1/Load/Store/Add/Mul/MulAdd/Min/Max/Last; Load/Store
// unaligned) and Fetch(), which interpolates the samples at kW positions.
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
    const float s0 = a.samples[v.start + idx];
    const float s1 = a.samples[v.start + next];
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
    if (v.stage == kDelay || v.stage == kHold) return 0u;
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
    // Per-lane offsets and gain ladders for whole chunks: lane k advances
    // k steps, and its gain is the stage's recurrence applied k + 1 times.
    alignas(32) uint64_t stepK[kW];
    alignas(32) float decayK[kW], releaseK[kW], attackK[kW];
    float d = 1.0f, r = 1.0f;
    for (int k = 0; k < kW; ++k) {
        stepK[k] = step * uint64_t(k);
        decayK[k] = d *= v.decaySlope;
        releaseK[k] = r *= v.releaseDecay;
        attackK[k] = v.attackStep * float(k + 1);
    }
    const F mixL = Set1(a.mixL), mixR = Set1(a.mixR);
    float fade = a.fade;
    uint32_t n = 0u;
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
        // The voice state lives in locals for the run: the output stores
        // might alias the record as far as the compiler knows, so working on
        // `v` directly reloads and re-stores it every chunk.
        const float* const src = a.samples + v.start;
        float* const outL = a.outL;
        float* const outR = a.outR;
        const bool mute = a.mute, filter = (v.flags & kFilter) != 0u;
        const uint8_t stage = v.stage;               // no stage change inside a run
        const float floorGain = a.floor;
        const float fa0 = v.fa0, fb1 = v.fb1, fb2 = v.fb2, target = v.target, sustain = v.sustain;
        uint64_t pos = v.pos;
        float gain = v.gain, z1 = v.z1, z2 = v.z2;
        uint32_t left = v.left, relLeft = v.relLeft;
        bool finished = false;
        // A muted voice mixes nothing: unless a filter needs its input, it
        // skips the sample reads (its state advances exactly as before).
        const bool read = !mute || filter;
        for (const uint32_t end = n + run; n < end;) {
            F x = Set1(0.0f);
            if (read) {
                // Sample data streams from memory: ask for it a few chunks ahead.
                Prefetch(src + Index(pos + (step << 6)));
                x = Fetch(src, pos, stepK);
            }
            pos += step * kW;
            if (filter) {
                alignas(32) float t[kW];
                Store(t, x);
                for (int k = 0; k < kW; ++k) {
                    const float y = t[k] * fa0 + z1;
                    z1 = t[k] * (2.0f * fa0) + z2 - fb1 * y;
                    z2 = t[k] * fa0 - fb2 * y;
                    t[k] = y;
                }
                x = Load(t);
            }
            F g;
            switch (stage) {
            case kAttack:
                g = Min(Set1(target), Add(Set1(gain), Load(attackK)));
                left -= kW;
                break;
            case kDecay:
                g = Max(Set1(sustain), Mul(Set1(gain), Load(decayK)));
                left -= kW;
                break;
            case kRelease:
                g = Mul(Set1(gain), Load(releaseK));
                if (relLeft != UINT32_MAX) relLeft -= kW;
                break;
            default:
                g = Set1(gain);
                break;
            }
            gain = Last(g);
            if (!mute) {
                const F y = Mul(x, g);
                Store(outL + n, MulAdd(y, mixL, Load(outL + n)));
                Store(outR + n, MulAdd(y, mixR, Load(outR + n)));
            }
            n += kW;
            if (stage == kRelease && relLeft == UINT32_MAX && gain < floorGain) { finished = true; break; }
        }
        v.pos = pos;
        v.gain = gain;
        v.z1 = z1;
        v.z2 = z2;
        v.left = left;
        v.relLeft = relLeft;
        if (finished) {
            v.stage = kDone;
            return n;
        }
        if (v.loop && Index(v.pos) >= v.loopEnd) {
            const uint64_t span = uint64_t(v.loopEnd - v.loopStart) << 32;
            v.pos -= span * ((v.pos - (uint64_t(v.loopStart) << 32)) / span);
        }
    }
    return frames;
}
