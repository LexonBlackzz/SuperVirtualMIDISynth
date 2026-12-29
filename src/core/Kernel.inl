// The v4 voice kernel body.  Included by Kernel{Scalar,SSE2,AVX2,AVX512,NEON}.cpp inside
// a namespace of their own, after they define kW (frames per chunk), a float
// vector F of kW lanes (Set1/Load/Store/Add/Mul/MulAdd/Min/Max/First, Lane<K>
// = lane K in every lane; Load/Store unaligned) and Fetch<N>(), which
// interpolates N samples at the same kW positions, or a Cursor of their own.
// Both give samples in units of kUnit, a power of two: whatever unit comes out
// of unpacking the store, folded into the gains or the filter's input side.
// Every helper here is local to that namespace on purpose (see Kernel.h).

#ifndef SVMS_KERNEL_CURSOR
// The read position of a run: Read() fetches a chunk's samples, Next() moves on.
struct Cursor {
    uint64_t pos, chunk;
    alignas(64) uint64_t stepK[kW];
    Cursor(uint64_t p, uint64_t step) : pos(p), chunk(step * kW) {
        for (int j = 0; j < kW; ++j) stepK[j] = step * uint64_t(j);
    }
    static constexpr int kReaches = 1;   // ways to fetch, picked by the step before the chunk loop
    static int Reach(uint64_t) { return 0; }
    template <int N, int> void Read(const int16_t* const (&src)[N], F (&out)[N]) const { Fetch<N>(src, pos, stepK, out); }
    void Next() { pos += chunk; }
};
#endif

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

// The low-pass a chunk at a time.  The filter is linear, so a chunk's outputs
// and its end state are fixed sums of its inputs and its start state; summing
// them is independent multiply-adds, where the recurrence waits on two
// dependent ones every frame.  Rounds differently from the recurrence: the
// one-lane (scalar) build keeps the recurrence, and so do sharp filters
// (kSharpFilter), whose response the rounded sums would shift.
struct ChunkFilter {
    alignas(64) float h[2 * kW];        // kW zeros, then the impulse response
    alignas(64) float n1[kW], n2[kW];   // the outputs of a unit start z1 / z2
    alignas(64) float s[kW + 2][kW];    // lanes 0/1: end z1/z2 per input frame, then per z1, z2

    void Build(float a0, float b1, float b2) {
        // Runs the recurrence in double from one unit input or state.
        auto run = [&](double x0, double z1, double z2, double* y, double* e1, double* e2) {
            for (int n = 0; n < kW; ++n) {
                const double x = n == 0 ? x0 : 0.0;
                const double out = x * a0 + z1;
                z1 = x * (2.0 * a0) + z2 - b1 * out;
                z2 = x * a0 - b2 * out;
                y[n] = out; e1[n] = z1; e2[n] = z2;
            }
        };
        double y[kW], e1[kW], e2[kW];
        for (auto& row : s) for (float& c : row) c = 0.0f;
        run(1.0, 0.0, 0.0, y, e1, e2);
        for (int n = 0; n < kW; ++n) {
            h[n] = 0.0f;
            h[kW + n] = float(y[n]) * kUnit;
            s[n][0] = float(e1[kW - 1 - n]) * kUnit;    // input frame n has kW-1-n frames to go
            s[n][1] = float(e2[kW - 1 - n]) * kUnit;
        }
        run(0.0, 1.0, 0.0, y, e1, e2);
        for (int n = 0; n < kW; ++n) n1[n] = float(y[n]);
        s[kW][0] = float(e1[kW - 1]); s[kW][1] = float(e2[kW - 1]);
        run(0.0, 0.0, 1.0, y, e1, e2);
        for (int n = 0; n < kW; ++n) n2[n] = float(y[n]);
        s[kW + 1][0] = float(e1[kW - 1]); s[kW + 1][1] = float(e2[kW - 1]);
    }

    // Filters chunk `x`; z1/z2 hold the state in every lane.
    template <int... K>
    F Apply(F x, F& z1, F& z2, std::integer_sequence<int, K...>) const {
        F y = Set1(0.0f), st = Set1(0.0f);
        ((y = MulAdd(Lane<K>(x), Load(h + kW - K), y), st = MulAdd(Lane<K>(x), Load(s[K]), st)), ...);
        y = MulAdd(z2, Load(n2), MulAdd(z1, Load(n1), y));
        st = MulAdd(z2, Load(s[kW + 1]), MulAdd(z1, Load(s[kW]), st));
        z1 = Lane<0>(st);
        z2 = Lane<1>(st);
        return y;
    }
};

// The last index a chunk may read from without wrapping or running out.
inline uint32_t Limit(const Voice& v) { return v.loop ? v.loopEnd : v.end; }

inline float FilterFrame(const Voice& v, float s, float& z1, float& z2) {
    const float y = s * v.fa0 + z1;
    z1 = s * (2.0f * v.fa0) + z2 - v.fb1 * y;
    z2 = s * v.fa0 - v.fb2 * y;
    return y;
}

// One frame, any state.  Writes the mixed sample (before mix gains) to `x`
// (and the twin's to `x2`);
// returns false when the sample ran out before this frame (nothing produced).
inline bool Frame(Voice& v, const RunArgs& a, uint64_t step, float& x, float& x2, bool& done) {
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
    const float s0 = Pcm(a.samples[v.start + idx]);
    const float s1 = Pcm(a.samples[v.start + next]);
    float s = s0 + (s1 - s0) * w;
    if (v.flags & kFilter) s = FilterFrame(v, s, v.z1, v.z2);
    float t2 = 0.0f;
    if (a.twin) {
        const int16_t* const other = a.samples + a.twin->start;
        if (a.twinPhase) {
            const uint64_t p = v.pos + a.twinPhase;
            const int16_t* const at = other + Index(p);
            t2 = Pcm(at[0]) + (Pcm(at[1]) - Pcm(at[0])) * Weight(p);
        } else {
            t2 = Pcm(other[idx]) + (Pcm(other[next]) - Pcm(other[idx])) * w;
        }
        if (v.flags & kFilter) t2 = FilterFrame(v, t2, a.twin->z1, a.twin->z2);
    }
    if (a.rot) {
        VoiceRotationState& r = *a.rot;
        if (r.form == 2u && a.hilbert) {
            const float h0 = Pcm(a.hilbert[v.start + idx]);
            const float h1 = Pcm(a.hilbert[v.start + next]);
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
    x = a.rawG ? s : s * v.gain;
    x2 = a.rawG ? t2 : t2 * v.gain;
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
    if (frames < uint32_t(kW) || v.stage == kDelay) return 0u;
    const uint64_t limit = uint64_t(Limit(v) - 1u) << 32;  // idx + 1 < Limit
    if (v.pos >= limit || step == 0u) return 0u;
    uint64_t fit = (limit - v.pos - 1u) / step + 1u;        // frames with idx < Limit - 1
    if (v.stage <= kDecay)
        fit = fit < v.left - 1u ? fit : v.left - 1u;         // stage ends in the scalar path
    if (v.stage == kRelease && v.relLeft != UINT32_MAX)
        fit = fit < v.relLeft - 1u ? fit : v.relLeft - 1u;
    const uint64_t n = fit < frames ? fit : frames;
    return uint32_t(n - n % kW);
}

// Gain ladders for whole chunks: lane k's gain is the stage's recurrence
// applied k + 1 times.
struct Ladders {
    alignas(64) float decayK[kW], releaseK[kW], attackK[kW];
};

// Renders `run` frames (whole chunks, see ChunkRun) from frame n on.  Returns
// true when a counted-free release fell under the floor (the voice is done
// after frame n).  St is the stage when it is known at compile time (-1 = read
// it from the voice), and Plain is an unfiltered, unmuted voice: the common
// voice gets a loop of its own with nothing in it that it does not use, so its
// state stays in registers.  N is 2 for a stereo pair; Split is a pair panned
// hard apart, whose halves each mix into their own side only (the other gain
// is 0).  Reach is the cursor's way to fetch.  Same arithmetic in every
// instance.
template <int St, bool Plain, int N, bool Split, int Reach>
inline bool Chunks(Voice& v, const RunArgs& a, uint64_t step, const Ladders& k, ChunkFilter& cf,
                   bool& cfBuilt, uint32_t& frame, uint32_t run) {
    // The voice state lives in locals for the run: the output stores might
    // alias the record as far as the compiler knows, so working on `v`
    // directly reloads and re-stores it every chunk.
    const int16_t* src[N];
    F mixL[N], mixR[N], fz1[N], fz2[N];
    float z1[N], z2[N];
    src[0] = a.samples + v.start;
    // A filter takes the samples' unit off, else the gains do.
    const float unit = Plain || !(v.flags & kFilter) ? kUnit : 1.0f;
    mixL[0] = Set1(a.mixL * unit); mixR[0] = Set1(a.mixR * unit);
    z1[0] = v.z1; z2[0] = v.z2;
    if constexpr (N == 2) {
        src[1] = a.samples + a.twin->start;
        mixL[1] = Set1(a.twinL * unit); mixR[1] = Set1(a.twinR * unit);
        z1[1] = a.twin->z1; z2[1] = a.twin->z2;
    }
    const uint32_t phase = a.twinPhase;
    float* const outL = a.outL;
    float* const outR = a.outR;
    // Split: half i mixes into side[i] with its one non-zero gain.
    const bool flip = Split && a.mixL == 0.0f;
    float* const side[2] = {flip ? outR : outL, flip ? outL : outR};
    const F sideMix[2] = {Set1((flip ? a.mixR : a.mixL) * unit), Set1((flip ? a.twinL : a.twinR) * unit)};
    const bool mute = Plain ? false : a.mute;
    const bool filter = Plain ? false : (v.flags & kFilter) != 0u;
    const uint8_t stage = St >= 0 ? uint8_t(St) : v.stage;   // no stage change inside a run
    const float floorGain = a.floor;
    const float fa0 = v.fa0, fb1 = v.fb1, fb2 = v.fb2;
    const F target = Set1(v.target), sustain = Set1(v.sustain);
    const F attackK = Load(k.attackK), decayK = Load(k.decayK), releaseK = Load(k.releaseK);
    const uint64_t chunkStep = step * kW;
    uint64_t pos = v.pos;
    Cursor cursor(pos, step);
    Cursor other = N == 2 && phase ? Cursor(pos + phase, step) : cursor;
    float gain = v.gain;
    F gainV = Set1(gain);
    uint32_t left = v.left, relLeft = v.relLeft;
    uint32_t n = frame;
    bool finished = false;
    // A muted voice mixes nothing: unless a filter needs its input, it skips
    // the sample reads (its state advances exactly as before).
    const bool read = !mute || filter;
    const bool chunked = kW > 1 && filter && !(v.flags & kSharpFilter);
    if (chunked && !cfBuilt) { cf.Build(fa0, fb1, fb2); cfBuilt = true; }
    for (int i = 0; i < N; ++i) { fz1[i] = Set1(z1[i]); fz2[i] = Set1(z2[i]); }
    for (const uint32_t end = n + run; n < end;) {
        F x[N];
        for (int i = 0; i < N; ++i) x[i] = Set1(0.0f);
        if (read) {
            // Sample data streams from memory: ask for it a few chunks ahead.
            const uint32_t ahead = Index(pos + (step << 6));
            for (int i = 0; i < N; ++i) Prefetch(src[i] + ahead);
            if (N == 2 && phase) {
                F one[1];
                cursor.template Read<1, Reach>({src[0]}, one);
                x[0] = one[0];
                other.template Read<1, Reach>({src[N - 1]}, one);
                other.Next();
                x[N - 1] = one[0];
            } else {
                cursor.template Read<N, Reach>(src, x);
            }
        }
        pos += chunkStep;
        cursor.Next();
        if (filter) {
            for (int i = 0; i < N; ++i) {
                if (chunked) {
                    x[i] = cf.Apply(x[i], fz1[i], fz2[i], std::make_integer_sequence<int, kW>{});
                    continue;
                }
                alignas(64) float t[kW];
                Store(t, Mul(x[i], Set1(kUnit)));
                for (int j = 0; j < kW; ++j) {
                    const float y = t[j] * fa0 + z1[i];
                    z1[i] = t[j] * (2.0f * fa0) + z2[i] - fb1 * y;
                    z2[i] = t[j] * fa0 - fb2 * y;
                    t[j] = y;
                }
                x[i] = Load(t);
            }
        }
        F g;
        switch (stage) {
        case kAttack:
            g = Min(target, Add(gainV, attackK));
            left -= kW;
            break;
        case kDecay:
            g = Max(sustain, Mul(gainV, decayK));
            left -= kW;
            break;
        case kRelease:
            g = Mul(gainV, releaseK);
            if (relLeft != UINT32_MAX) relLeft -= kW;
            break;
        default:
            g = gainV;
            break;
        }
        if (stage == kAttack || stage == kDecay || stage == kRelease) {
            gainV = Lane<kW - 1>(g);
            gain = First(gainV);
        }
        if constexpr (!Plain) {
            if (a.rawG) {
                for (int i = 0; i < N; ++i) Store(a.rawX[i] + n, x[i]);
                Store(a.rawG + n, g);
                n += kW;
                if (stage == kRelease && relLeft == UINT32_MAX && gain < floorGain) { finished = true; break; }
                continue;
            }
        }
        if (!mute) {
            if constexpr (Split) {
                for (int i = 0; i < N; ++i)
                    Store(side[i] + n, MulAdd(Mul(x[i], g), sideMix[i], Load(side[i] + n)));
            } else {
                F l = Load(outL + n), r = Load(outR + n);
                for (int i = 0; i < N; ++i) {
                    const F y = Mul(x[i], g);
                    l = MulAdd(y, mixL[i], l);
                    r = MulAdd(y, mixR[i], r);
                }
                Store(outL + n, l);
                Store(outR + n, r);
            }
        }
        n += kW;
        if (stage == kRelease && relLeft == UINT32_MAX && gain < floorGain) { finished = true; break; }
    }
    if constexpr (kW > 1) {
        if (chunked) {
            alignas(64) float t[kW];
            for (int i = 0; i < N; ++i) {
                Store(t, fz1[i]); z1[i] = t[0];
                Store(t, fz2[i]); z2[i] = t[0];
            }
        }
    }
    v.pos = pos;
    v.gain = gain;
    v.z1 = z1[0];
    v.z2 = z2[0];
    if constexpr (N == 2) { a.twin->z1 = z1[1]; a.twin->z2 = z2[1]; }
    v.left = left;
    v.relLeft = relLeft;
    frame = n;
    return finished;
}

// The last frames of a run, too few for a chunk: computes a whole one (the
// caller checked that it could run), mixes the first `take` frames of it and
// leaves the voice after `keep` of them.  Unfiltered, unmuted voices only.
template <int N, int Reach>
inline bool Part(Voice& v, const RunArgs& a, uint64_t step, const Ladders& k, uint32_t n, uint32_t keep, uint32_t take) {
    const int16_t* src[N];
    src[0] = a.samples + v.start;
    if constexpr (N == 2) src[1] = a.samples + a.twin->start;
    F x[N];
    const Cursor cursor(v.pos, step);
    if (N == 2 && a.twinPhase) {
        F one[1];
        cursor.template Read<1, Reach>({src[0]}, one);
        x[0] = one[0];
        Cursor(v.pos + a.twinPhase, step).template Read<1, Reach>({src[N - 1]}, one);
        x[N - 1] = one[0];
    } else {
        cursor.template Read<N, Reach>(src, x);
    }
    F g = Set1(v.gain);
    switch (v.stage) {
    case kAttack: g = Min(Set1(v.target), Add(g, Load(k.attackK))); break;
    case kDecay: g = Max(Set1(v.sustain), Mul(g, Load(k.decayK))); break;
    case kRelease: g = Mul(g, Load(k.releaseK)); break;
    default: break;
    }
    F l = Mul(Mul(x[0], g), Set1(a.mixL * kUnit)), r = Mul(Mul(x[0], g), Set1(a.mixR * kUnit));
    if constexpr (N == 2) {
        l = MulAdd(Mul(x[1], g), Set1(a.twinL * kUnit), l);
        r = MulAdd(Mul(x[1], g), Set1(a.twinR * kUnit), r);
    }
    alignas(64) float lt[kW], rt[kW], gt[kW];
    Store(lt, l);
    Store(rt, r);
    for (uint32_t j = 0u; j < take; ++j) {
        a.outL[n + j] += lt[j];
        a.outR[n + j] += rt[j];
    }
    if (keep == 0u) return false;
    Store(gt, g);
    v.gain = gt[keep - 1u];
    v.pos += step * keep;
    if (v.stage <= kDecay) v.left -= keep;
    if (v.stage != kRelease) return false;
    if (v.relLeft == UINT32_MAX) return v.gain < a.floor;
    v.relLeft -= keep;
    return false;
}

// Picks the instance for the voice's stage and step.
template <int N, bool Split, int Reach = 0>
inline bool AnyChunks(Voice& v, const RunArgs& a, uint64_t step, const Ladders& k, ChunkFilter& cf,
                      bool& cfBuilt, uint32_t& n, uint32_t run) {
    if constexpr (Reach + 1 < Cursor::kReaches)
        if (Cursor::Reach(step) > Reach) return AnyChunks<N, Split, Reach + 1>(v, a, step, k, cf, cfBuilt, n, run);
    if (a.mute || a.rawG || (v.flags & kFilter)) return Chunks<-1, false, N, Split, Reach>(v, a, step, k, cf, cfBuilt, n, run);
    switch (v.stage) {
    case kAttack: return Chunks<kAttack, true, N, Split, Reach>(v, a, step, k, cf, cfBuilt, n, run);
    case kDecay: return Chunks<kDecay, true, N, Split, Reach>(v, a, step, k, cf, cfBuilt, n, run);
    case kRelease: return Chunks<kRelease, true, N, Split, Reach>(v, a, step, k, cf, cfBuilt, n, run);
    default: return Chunks<kSustain, true, N, Split, Reach>(v, a, step, k, cf, cfBuilt, n, run);
    }
}

template <int N, int Reach = 0>
inline bool AnyPart(Voice& v, const RunArgs& a, uint64_t step, const Ladders& k, uint32_t n, uint32_t keep, uint32_t take) {
    if constexpr (Reach + 1 < Cursor::kReaches)
        if (Cursor::Reach(step) > Reach) return AnyPart<N, Reach + 1>(v, a, step, k, n, keep, take);
    return Part<N, Reach>(v, a, step, k, n, keep, take);
}

inline uint32_t Run(Voice& v, const RunArgs& a, uint32_t frames) {
    const uint64_t step = uint64_t(double(v.step) * 4294967296.0);
    Ladders k;
    bool laddersBuilt = false;   // a run shorter than a chunk needs none
    ChunkFilter cf;
    bool cfBuilt = false;
    const bool split = a.twin && !a.rawG && ((a.mixR == 0.0f && a.twinL == 0.0f) || (a.mixL == 0.0f && a.twinR == 0.0f));
    uint32_t n = 0u;
    const auto ladders = [&] {
        if (laddersBuilt) return;
        laddersBuilt = true;
        float d = 1.0f, r = 1.0f;
        for (int j = 0; j < kW; ++j) {
            k.decayK[j] = d *= v.decaySlope;
            k.releaseK[j] = r *= v.releaseDecay;
            k.attackK[j] = v.attackStep * float(j + 1);
        }
    };
    const bool parts = kW > 1 && !a.rawG && !a.rot && !a.mute && !(v.flags & kFilter);
    while (n < frames || (parts && a.ahead && n == frames && !*a.aheadDone)) {
        if (const uint32_t keep = frames - n; parts && keep < uint32_t(kW)) {
            const uint32_t take = keep + a.ahead <= uint32_t(kW) ? keep + a.ahead : keep;
            if (ChunkRun(v, step, uint32_t(kW)) != 0u) {
                if (take == 0u) return frames;
                ladders();
                const bool finished = a.twin ? AnyPart<2>(v, a, step, k, n, keep, take) : AnyPart<1>(v, a, step, k, n, keep, take);
                if (a.ahead && take > keep) *a.aheadDone = true;
                if (finished) v.stage = kDone;
                if (v.loop && Index(v.pos) >= v.loopEnd) {
                    const uint64_t span = uint64_t(v.loopEnd - v.loopStart) << 32;
                    v.pos -= span * ((v.pos - (uint64_t(v.loopStart) << 32)) / span);
                }
                return frames;
            }
            if (keep == 0u) return frames;
        }
        const uint32_t run = a.rot ? 0u : ChunkRun(v, step, frames - n);
        if (run == 0u) {
            float s = 0.0f, s2 = 0.0f;
            bool done = false;
            const bool produced = Frame(v, a, step, s, s2, done);
            if (produced && a.rawG) {
                a.rawX[0][n] = s * (1.0f / kUnit);
                if (a.twin) a.rawX[1][n] = s2 * (1.0f / kUnit);
                a.rawG[n] = v.gain;
            } else if (produced && !a.mute) {
                a.outL[n] += s * a.mixL;
                a.outR[n] += s * a.mixR;
                if (a.twin) {
                    a.outL[n] += s2 * a.twinL;
                    a.outR[n] += s2 * a.twinR;
                }
            }
            ++n;
            if (done) { v.stage = kDone; return produced ? n : n - 1u; }
            continue;
        }
        ladders();
        if (v.stage == kHold) v.left -= run;   // (the gain stands still: chunks like the sustain's)
        const bool finished = !a.twin ? AnyChunks<1, false>(v, a, step, k, cf, cfBuilt, n, run)
            : split ? AnyChunks<2, true>(v, a, step, k, cf, cfBuilt, n, run)
                    : AnyChunks<2, false>(v, a, step, k, cf, cfBuilt, n, run);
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

#ifdef SVMS_KERNEL_ROWS
// Quad loads four frames from each of kW / 4 rows, one row per 128-bit lane;
// Turn4 transposes four such vectors inside their lanes (its own inverse), so
// that vector f holds frame f of kW rows; AddFold adds all lanes to four floats.
inline void FilterRowsBody(FilterRow (&rows)[kFilterRows], uint32_t frames, float* L, float* R) {
    // Two groups of rows run interleaved: the recurrence waits on its last
    // result, and the other group fills the wait.
    constexpr int kPair = kFilterRows / kW > 1 ? 2 : 1, kQuads = kW / 4;
    const uint32_t whole = frames & ~3u;
    for (int first = 0; first < kFilterRows; first += kPair * kW) {
        const float* px[kPair][4][kQuads];
        const float* pg[kPair][4][kQuads];
        F mL[kPair][4], mR[kPair][4], a0[kPair], b1[kPair], b2[kPair], z1[kPair], z2[kPair];
        alignas(64) float t[kW], u[kW];
        for (int k = 0; k < kPair; ++k) {
            const FilterRow* const r = rows + first + k * kW;
            const auto all = [&](float FilterRow::*m, float by) {
                for (int i = 0; i < kW; ++i) t[i] = r[i].*m * by;
                return Load(t);
            };
            a0[k] = all(&FilterRow::a0, kUnit);
            b1[k] = all(&FilterRow::b1, -1.0f);
            b2[k] = all(&FilterRow::b2, -1.0f);
            z1[k] = all(&FilterRow::z1, 1.0f);
            z2[k] = all(&FilterRow::z2, 1.0f);
            for (int i = 0; i < 4; ++i) {
                for (int q = 0; q < kQuads; ++q) {
                    px[k][i][q] = r[i + 4 * q].x;
                    pg[k][i][q] = r[i + 4 * q].g;
                    for (int j = 0; j < 4; ++j) { t[4 * q + j] = r[i + 4 * q].mixL; u[4 * q + j] = r[i + 4 * q].mixR; }
                }
                mL[k][i] = Load(t);
                mR[k][i] = Load(u);
            }
        }
        // (The second group's names stand for the first one's when there is none.)
        constexpr int kB = kPair - 1;
        F za1 = z1[0], za2 = z2[0], zb1 = z1[kB], zb2 = z2[kB];
        for (uint32_t n = 0u; n < whole; n += 4u) {
            F x[kPair][4];
            for (int k = 0; k < kPair; ++k) {
                for (int i = 0; i < 4; ++i) x[k][i] = Quad(px[k][i], n);
                Turn4(x[k]);
            }
            for (int f = 0; f < 4; ++f) {
                const F ta = Mul(x[0][f], a0[0]);
                const F ya = Add(ta, za1);
                za1 = MulAdd(b1[0], ya, Add(Add(ta, ta), za2));
                za2 = MulAdd(b2[0], ya, ta);
                x[0][f] = ya;
                if constexpr (kPair == 2) {
                    const F tb = Mul(x[1][f], a0[1]);
                    const F yb = Add(tb, zb1);
                    zb1 = MulAdd(b1[1], yb, Add(Add(tb, tb), zb2));
                    zb2 = MulAdd(b2[1], yb, tb);
                    x[1][f] = yb;
                }
            }
            F l = Set1(0.0f), r = Set1(0.0f);
            for (int k = 0; k < kPair; ++k) {
                Turn4(x[k]);
                for (int i = 0; i < 4; ++i) {
                    const F y = Mul(x[k][i], Quad(pg[k][i], n));
                    l = MulAdd(y, mL[k][i], l);
                    r = MulAdd(y, mR[k][i], r);
                }
            }
            AddFold(L + n, l);
            AddFold(R + n, r);
        }
        z1[0] = za1; z2[0] = za2;
        if constexpr (kPair == 2) { z1[1] = zb1; z2[1] = zb2; }
        for (int k = 0; k < kPair; ++k) {
            FilterRow* const r = rows + first + k * kW;
            Store(t, z1[k]);
            Store(u, z2[k]);
            for (int i = 0; i < kW; ++i) { r[i].z1 = t[i]; r[i].z2 = u[i]; }
        }
    }
    for (uint32_t n = whole; n < frames; ++n)
        for (FilterRow& r : rows) {
            const float s = r.x[n] * (kUnit * r.a0), y = s + r.z1;
            r.z1 = 2.0f * s + r.z2 - r.b1 * y;
            r.z2 = s - r.b2 * y;
            L[n] += y * r.g[n] * r.mixL;
            R[n] += y * r.g[n] * r.mixR;
        }
}
inline void FilterRows(FilterRow (&rows)[kFilterRows], uint32_t frames, float* L, float* R) {
    // A finished note's row rings down to denormals, which are slow: flush them.
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | 0x8040u);
    FilterRowsBody(rows, frames, L, R);
    _mm_setcsr(csr);
}
#endif
