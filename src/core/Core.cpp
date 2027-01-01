// The v4 core.  A block is two passes:
//
//   plan    events in order, each at its exact frame: channel state changes,
//           launches (with steals), releases, kills.  Voice records are not
//           rendered here; the plan only notes per slot when the voice starts
//           and releases inside the block, per channel when bend/mix/vibrato
//           depth change, and copies stolen voices to ghosts.
//   render  every voice and ghost renders the whole block on its own, cut
//           into segments at its own start/release frames and its channel's
//           change frames, spread over the worker pool.  Retirements are
//           applied after.
//
// A Reset splits the block: the part before it renders, then everything is
// cleared at its frame.
#include "core/Core.h"

#include "core/Gpu.h"
#include "core/GpuLayout.h"
#include "core/Kernel.h"
#include "core/Launch.h"
#include "core/Pool.h"
#include "render/Envelope.h"
#include "render/PhaseRotation.h"
#include "render/RenderCap.h"
#include "render/VoiceFilter.h"
#include "synth/ChannelCache.h"
#include "synth/Tuning.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace svms::core {
namespace {

constexpr uint32_t kClasses = 128u;     // exclusive classes tracked per channel
constexpr uint32_t kBuckets = 128u;     // steal-score buckets (quarter octaves)
constexpr uint32_t kQueues = 13u;       // steal queues: release tails, then lane by lane high keys and bass
constexpr uint32_t kUnrollFrames = 2048u; // short loops are copied out to at least this
constexpr uint32_t kMergeMs = 20u;      // performance mode: one note per key per this many ms

bool CpuHasAvx2();
#if defined(__aarch64__)
bool CpuHasNeon() { return true; }
#elif defined(__arm__)
// A few ARMv7 chips have none (Tegra 2).  A 64-bit kernel calls it asimd.
bool CpuHasNeon() {
    std::ifstream info("/proc/cpuinfo");
    for (std::string line; std::getline(info, line);)
        if (line.compare(0u, 8u, "Features") == 0)
            return (line + ' ').find(" neon ") != std::string::npos || (line + ' ').find(" asimd ") != std::string::npos;
    return false;
}
#endif

// AVX512F with the OS saving the ZMM and mask registers.
bool CpuHasAvx512() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    if (!CpuHasAvx2() || (_xgetbv(0) & 0xe6u) != 0xe6u) return false;
    int r[4];
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 16)) != 0;
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    return __builtin_cpu_supports("avx512f");
#else
    return false;
#endif
}

bool CpuHasAvx2() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    int r[4];
    __cpuid(r, 0);
    if (r[0] < 7) return false;
    __cpuid(r, 1);
    const bool osxsave = (r[2] & (1 << 27)) != 0, avx = (r[2] & (1 << 28)) != 0;
    const bool fma = (r[2] & (1 << 12)) != 0;   // the AVX2 kernel uses FMA too
    if (!osxsave || !avx || !fma || (_xgetbv(0) & 6u) != 6u) return false;
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 5)) != 0;
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#else
    return false;
#endif
}

// A channel's render-relevant state at one point of the block.
struct ChanState {
    float semis = 0.0f, ratio = 1.0f;  // bend incl. master tune
    float mixL = 1.0f, mixR = 1.0f;    // channel volume/expression/pan/master
    float depth = 0.0f;                // vibrato depth (mod wheel + pressure)
};

// A change of channel state at a frame, applied to voices that started
// before it in event order (ordinal).
struct Op {
    uint32_t frame, ordinal;
    ChanState state;
};

struct Retire { uint32_t slot; };

// The GPU stage's shader reads these records and rules through GpuLayout.h.
#define SVMS_GV(field, word) static_assert(offsetof(Voice, field) == 4u * (word), "GpuLayout.h: Voice::" #field);
SVMS_GV(pos, GV_POS) SVMS_GV(step, GV_STEP) SVMS_GV(baseStep, GV_BASESTEP) SVMS_GV(bendScale, GV_BENDSCALE)
SVMS_GV(gain, GV_GAIN) SVMS_GV(target, GV_TARGET) SVMS_GV(sustain, GV_SUSTAIN) SVMS_GV(attackStep, GV_ATTACKSTEP)
SVMS_GV(decaySlope, GV_DECAYSLOPE) SVMS_GV(releaseDecay, GV_RELEASEDECAY) SVMS_GV(left, GV_LEFT)
SVMS_GV(relLeft, GV_RELLEFT) SVMS_GV(attack, GV_ATTACK) SVMS_GV(hold, GV_HOLD) SVMS_GV(decay, GV_DECAY)
SVMS_GV(start, GV_START) SVMS_GV(end, GV_END) SVMS_GV(loopStart, GV_LOOPSTART) SVMS_GV(loopEnd, GV_LOOPEND)
SVMS_GV(gainL, GV_GAINL) SVMS_GV(gainR, GV_GAINR) SVMS_GV(fa0, GV_FA0) SVMS_GV(fb1, GV_FB1) SVMS_GV(fb2, GV_FB2)
SVMS_GV(z1, GV_Z1) SVMS_GV(z2, GV_Z2) SVMS_GV(level, GV_LEVEL)
#undef SVMS_GV
static_assert(offsetof(Voice, stage) == 4u * GV_BYTES && offsetof(Voice, loop) == 4u * GV_BYTES + 1u &&
              offsetof(Voice, channel) == 4u * GV_BYTES + 2u && offsetof(Voice, flags) == 4u * GV_BYTES + 3u,
              "GpuLayout.h: the voice's byte word");
static_assert(sizeof(Voice) == 4u * GV_VOICE_WORDS, "GpuLayout.h: Voice size");
static_assert(kDelay == GS_DELAY && kAttack == GS_ATTACK && kHold == GS_HOLD && kDecay == GS_DECAY &&
              kSustain == GS_SUSTAIN && kRelease == GS_RELEASE && kDone == GS_DONE, "GpuLayout.h: stages");
static_assert(kFilter == GF_FILTER && kReleaseKillsLoop == GF_RELEASE_KILLS_LOOP, "GpuLayout.h: flags");
static_assert(kGhostFadeFrames == G_GHOST_FADE && kVibratoWindow == G_VIBRATO_WINDOW && kNone == G_NONE,
              "GpuLayout.h: constants");
static_assert(sizeof(ChanState) == 4u * GI_CHAN_WORDS && sizeof(Op) == 4u * GI_OP_WORDS &&
              offsetof(Op, state) == 8u && kChannelCount == G_CHANNELS, "GpuLayout.h: channel state");
static_assert(sizeof(GpuPush) == 19u * 4u, "Gpu.comp push constants");

}  // namespace

// Pre-shrunk copies of a sample store for low-rate voices: q[0][j] is the
// store low-passed and taken at 2j, q[1][j] at 4j (windowed sinc, cutoff
// 0.95 of the new Nyquist).  A low-rate voice reads every second or fourth frame,
// which still touches every cache line of the full store; the copies are 2x
// and 4x smaller.  Taps stop at [lo, hi).
struct ShrunkStore { std::vector<int16_t> q[2]; };
static std::vector<float> MakeShrinkTaps(int factor) {
    const int half = 16 * factor;
    const double fc = 0.475 / factor, pi = 3.14159265358979;
    std::vector<double> d;
    double sum = 0.0;
    for (int k = -half; k <= half; ++k) {
        const double x = 2.0 * fc * k, sinc = k == 0 ? 1.0 : std::sin(pi * x) / (pi * x);
        const double w = 0.42 + 0.5 * std::cos(pi * k / (half + 1)) + 0.08 * std::cos(2.0 * pi * k / (half + 1));
        d.push_back(2.0 * fc * sinc * w);
        sum += d.back();
    }
    std::vector<float> t;
    for (double v : d) t.push_back(float(v / sum));
    return t;
}
static const std::vector<float>& ShrinkTaps(uint32_t f) {
    static const std::vector<float> t2 = MakeShrinkTaps(2), t4 = MakeShrinkTaps(4);
    return f == 4u ? t4 : t2;
}
static void ShrinkRange(const int16_t* x, size_t lo, size_t hi, uint32_t f, size_t j0, size_t j1, int16_t* q) {
    const std::vector<float>& t = ShrinkTaps(f);
    const ptrdiff_t half = ptrdiff_t(t.size() / 2u);
    for (size_t j = j0; j < j1; ++j) {
        const ptrdiff_t c = ptrdiff_t(j * f);
        float acc = 0.0f;
        if (c - half >= ptrdiff_t(lo) && c + half < ptrdiff_t(hi)) {
            const int16_t* p = x + (c - half);
            for (size_t k = 0u; k < t.size(); ++k) acc += t[k] * float(p[k]);
        } else {
            for (ptrdiff_t k = -half; k <= half; ++k) {
                const ptrdiff_t i = (std::min)((std::max)(c + k, ptrdiff_t(lo)), ptrdiff_t(hi) - 1);
                acc += t[size_t(k + half)] * float(x[i]);
            }
        }
        q[j] = int16_t(std::lrint((std::min)((std::max)(acc, -32768.0f), 32767.0f)));
    }
}
// Both copies of [lo, hi) into q (indexed by absolute position / f).
static void ShrinkInto(const int16_t* x, size_t lo, size_t hi, std::vector<int16_t>* q, bool threads) {
    for (uint32_t i = 0u; i < 2u; ++i) {
        const uint32_t f = 2u << i;
        const size_t j0 = (lo + f - 1u) / f, j1 = (hi + f - 1u) / f;
        if (q[i].size() < j1 + 8u) q[i].resize(j1 + 8u, int16_t(0));
        int16_t* out = q[i].data();
        const size_t n = j1 > j0 ? j1 - j0 : 0u;
        const unsigned workers = threads && n > (1u << 20) ? (std::max)(1u, std::thread::hardware_concurrency()) : 1u;
        std::vector<std::thread> pool;
        for (unsigned w = 0u; w < workers; ++w) {
            const size_t a = j0 + n * w / workers, b = j0 + n * (w + 1u) / workers;
            if (workers == 1u) ShrinkRange(x, lo, hi, f, a, b, out);
            else pool.emplace_back([=] { ShrinkRange(x, lo, hi, f, a, b, out); });
        }
        for (std::thread& t : pool) t.join();
    }
}
static std::shared_ptr<const ShrunkStore> SharedShrunk(const int16_t* x, uint32_t frames) {
    static std::mutex mu;
    static std::map<std::pair<const int16_t*, uint32_t>, std::weak_ptr<const ShrunkStore>> cache;
    std::lock_guard<std::mutex> lock(mu);
    std::weak_ptr<const ShrunkStore>& slot = cache[{x, frames}];
    if (std::shared_ptr<const ShrunkStore> p = slot.lock()) return p;
    auto s = std::make_shared<ShrunkStore>();
    try { ShrinkInto(x, 0u, frames, s->q, true); } catch (...) { return nullptr; }
    slot = s;
    return s;
}

// Adds a low-rate plane (sample i at frame f x i) to `out`, Catmull-Rom
// between samples.  lo[n] and lo[n + 1] are the two samples past the block;
// before the block the first sample repeats.  Straight lines would
// dull the tails' mids and leave images of them in the highs.
template <uint32_t f>
static void Upsample(const float* lo, uint32_t n, float* out) {
    static const auto w = [] {
        struct { float c[f][4]; } t{};
        for (uint32_t k = 0u; k < f; ++k) {
            const float x = float(k) / float(f), x2 = x * x, x3 = x2 * x;
            t.c[k][0] = -0.5f * x3 + x2 - 0.5f * x;
            t.c[k][1] = 1.5f * x3 - 2.5f * x2 + 1.0f;
            t.c[k][2] = -1.5f * x3 + 2.0f * x2 + 0.5f * x;
            t.c[k][3] = 0.5f * x3 - 0.5f * x2;
        }
        return t;
    }();
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t a = i ? i - 1u : 0u, b = i + 1u, c = i + 2u;
        for (uint32_t k = 0u; k < f; ++k)
            out[f * i + k] += w.c[k][0] * lo[a] + w.c[k][1] * lo[i] + w.c[k][2] * lo[b] + w.c[k][3] * lo[c];
    }
}

struct Core::Impl {
    Impl() { ForgetPrograms(); }
    void ForgetPrograms() { for (auto& p : programs) p.store(255u, std::memory_order_relaxed); }
    std::atomic<uint8_t> programs[kChannelCount];   // as Core::Program
    CoreConfig cfg;
    CoreFonts fonts, pendingFonts;
    // Short loops, copied end to end until the loop is at least
    // kUnrollFrames long: the vector path only stops at a loop wrap, and a
    // repeated loop holds the same samples at the same fractional positions,
    // so the scalar output is unchanged bit for bit (SIMD within rounding: its
    // chunks break at other frames).  Built once per (sample, loop)
    // the first time a note uses it; rotating voices keep the plain store
    // (their companion store has no unrolled copy).
    std::vector<int16_t> unroll;
    std::shared_ptr<const ShrunkStore> shrunk, pendingShrunk;   // copies of the store (voices.shrunk_samples)
    std::vector<int16_t> unrollShrunk[2];                        // copies of unroll
    struct Unrolled { uint32_t loopEnd = 0u, end = 0u, at = 0u, copies = 0u; };
    std::unordered_map<uint64_t, Unrolled> unrolled;
    // 31-EDO (melodic channels): key k plays pitch k x 12/31 semitones.  The
    // region is the one at the nearest 12-EDO key; the step is then retuned
    // from that key to the exact pitch, as the v3 core does.
    bool Edo31(uint8_t c) const { return cfg.tuningEdo == 31u && !channels.IsPercussion(c); }
    uint8_t RegionKey(uint8_t c, uint8_t key) const { return MidiRegionKey(key, Edo31(c)); }
    void Retune(VoiceInit& in, uint8_t c, uint8_t key) const {
        if (!Edo31(c)) return;
        const uint8_t region = MidiRegionKey(key, true);
        in.baseStep *= std::pow(2.0f, (MidiKeyPitch(key, true) - float(region)) * in.bendScale / 12.0f);
    }
    // Low-rate tails (performance mode) only take dark voices.  A sample's
    // brightness is its RMS frequency, sqrt(mean x'^2 / mean x^2) / 2pi in
    // cycles per frame, over its loop (or its first 64k frames without one),
    // measured the first time a note uses it.
    std::unordered_map<uint64_t, float> brightness;
    float lowRateMax = 0.0f;   // cycles per output frame, 0 = no low-rate tails
    CutoffTable cutoffs;
    // Everything the core derives from the output rate, except what the
    // channels hold.  Below 32 kHz no tail drops its rate: half of 22 kHz
    // would take highs that are still easy to hear.
    void UseRate(uint32_t rate) {
        cfg.sampleRate = rate;
        fastReleaseFrames = MakeReleaseSamples(kMinReleaseSeconds, rate);
        fastReleaseDecay = MakeReleaseDecay(kMinReleaseSeconds, rate);
        cutoffs.Build(rate);
        lowRateMax = (cfg.halfRateTails || cfg.quarterRateTails) && rate >= 32000u ? cfg.lowRateMaxHz / float(rate) : 0.0f;
    }
    void Brightness(VoiceInit& in) {
        if (lowRateMax <= 0.0f || in.end <= in.start + 2u || in.end > fonts.frames) return;
        const bool looped = (in.loopMode == 1u || in.loopMode == 3u) && in.loopEnd > in.loopStart + 2u &&
                            in.loopStart >= in.start && in.loopEnd <= in.end;
        const uint32_t from = looped ? in.loopStart : in.start;
        const uint32_t to = looped ? in.loopEnd : (std::min)(in.end, in.start + 65536u);
        const auto [it, fresh] = brightness.try_emplace(uint64_t(from) << 32 | to, 0.0f);
        if (fresh) {
            double sum = 0.0, diff = 0.0;
            for (uint32_t i = from; i < to; ++i) {
                const double x = fonts.samples[i];
                const double d = x - fonts.samples[i + 1u < to ? i + 1u : (looped ? from : i)];
                sum += x * x;
                diff += d * d;
            }
            it->second = sum > 0.0 ? float(std::sqrt(diff / sum) / (2.0 * 3.14159265358979323846)) : 0.0f;
        }
        in.bright = it->second;
    }
    // A filtered voice takes a low-rate tail with its low-pass rebuilt for the
    // lower rate.  Built at launch (the serial plan), read by the render jobs;
    // never shrinks, so indices stay valid.  Voice::lowFilter holds the index
    // and, in its top two bits, the rate the voice's z1/z2 (and fa0/fb1/fb2)
    // are at: 0 full, 1 half, 2 quarter.
    static constexpr uint32_t kHeldOnsetFrames = 2048u;   // sample frames a held note plays before it may drop rate
    static constexpr uint32_t kRateShift = 30u, kLowFilterIndex = (1u << kRateShift) - 1u;
    static constexpr uint32_t kMaxWarm = 512u;   // a filter that rings longer keeps the full rate
    struct LowFilter {
        float a0[3], b1[3], b2[3];   // [0] full, [1] half, [2] quarter rate
        uint32_t warm[3];            // inputs that settle the state (to 1e-4) at that rate
        bool ok;
    };
    std::vector<LowFilter> lowFilters;
    std::unordered_map<uint32_t, uint32_t> lowFilterAt;
    uint32_t LowFilterFor(int16_t fc, int16_t q) {
        const auto [it, fresh] = lowFilterAt.try_emplace(uint32_t(uint16_t(fc)) << 16 | uint16_t(q), uint32_t(lowFilters.size()));
        if (fresh) {
            LowFilter lf{};
            lf.ok = lowFilters.size() < kLowFilterIndex;
            for (uint32_t i = 0u; i < 3u; ++i) {
                const PreparedVoiceFilter p = PrepareVoiceLowPass(uint8_t(FilterType::LowPass2Pole), fc, q, cfg.sampleRate >> i);
                lf.a0[i] = p.a0; lf.b1[i] = p.b1; lf.b2[i] = p.b2;
                // The slowest pole of z^2 + b1 z + b2 sets how long the state remembers.
                const double b1 = p.b1, b2 = p.b2, disc = b1 * b1 - 4.0 * b2;
                const double radius = disc < 0.0 ? std::sqrt(b2) : (std::fabs(b1) + std::sqrt(disc)) * 0.5;
                const double n = radius > 0.0 && radius < 1.0 ? std::ceil(std::log(1e-4) / std::log(radius)) : 1e9;
                lf.warm[i] = uint32_t((std::min)(n, 1e9)) + 2u;
                lf.ok = lf.ok && p.enabled && lf.warm[i] <= kMaxWarm;
            }
            lowFilters.push_back(lf);
        }
        return it->second;
    }
    // Moves a filtered voice to rate `to` (0 full, 1 half, 2 quarter): its
    // coefficients for that rate, and the state that rate's filter would have
    // after the inputs just before the cursor (the low-pass reads the
    // interpolated sample before the envelope, so they are known).  The run
    // starts from the state a constant first input would leave and is long
    // enough for that start to fade.  Looking back never wraps a loop.
    void MoveFilter(Voice& v, uint32_t to) const {
        const LowFilter& lf = lowFilters[v.lowFilter & kLowFilterIndex];
        const float a0 = lf.a0[to], b1 = lf.b1[to], b2 = lf.b2[to];
        const int16_t* src = Samples(v) + v.start;
        const uint64_t step = uint64_t(double(v.step) * double(1u << to) * 4294967296.0);
        const uint32_t n = lf.warm[to], last = v.end ? v.end - 1u : 0u;
        auto input = [&](uint32_t k) {
            const uint64_t back = step * k;
            const uint64_t p = v.pos > back ? v.pos - back : 0u;
            const uint32_t i = (std::min)(uint32_t(p >> 32), last), j = (std::min)(i + 1u, last);
            const float w = float(uint32_t(p) >> 8) * (1.0f / 16777216.0f);
            return Pcm(src[i]) + (Pcm(src[j]) - Pcm(src[i])) * w;
        };
        const float x0 = input(n);
        float z1 = (1.0f - a0) * x0, z2 = (a0 - b2) * x0;
        for (uint32_t k = n; k >= 1u; --k) {
            const float x = input(k);
            const float y = x * a0 + z1;
            z1 = x * (2.0f * a0) + z2 - b1 * y;
            z2 = x * a0 - b2 * y;
        }
        v.z1 = z1; v.z2 = z2;
        v.fa0 = a0; v.fb1 = b1; v.fb2 = b2;
        v.lowFilter = (v.lowFilter & kLowFilterIndex) | to << kRateShift;
    }
    void MoveFilter(Voice& v, Twin* tw, uint32_t to) const {
        if (tw) {
            Voice other = v;
            other.start = tw->start;
            MoveFilter(other, to);
            tw->z1 = other.z1; tw->z2 = other.z2;
        }
        MoveFilter(v, to);
    }
    const int16_t* Samples(const Voice& v) const { return (v.flags & kUnrolled) ? unroll.data() : fonts.samples; }
    // The pre-shrunk copy a voice at rate 1/f may read, or null.
    const int16_t* ShrunkSamples(const Voice& v, uint32_t f) const {
        const size_t i = f == 4u ? 1u : 0u;
        if (v.flags & kUnrolled) {
            const std::vector<int16_t>& q = unrollShrunk[i];
            return q.size() >= (unroll.size() - 8u + f - 1u) / f + 8u ? q.data() : nullptr;   // unroll ends in 8 padding frames
        }
        return shrunk ? shrunk->q[i].data() : nullptr;
    }
    // A low-rate run (v.step already f times the step) that reads the shrunk
    // copy for every stretch that cannot reach a loop wrap or the sample end,
    // and the full store around those.
    uint32_t RunShrunk(Voice& v, const RunArgs& h, uint32_t n, uint32_t f, uint64_t* count = nullptr) {
        // The copy g keeps source content up to 0.475 / g cycles per frame;
        // the low-rate output carries up to 0.5 / stride.  A voice played
        // below its sample's pitch (stride under g / 0.95) takes the next
        // smaller shrink, so its tail keeps all the treble the low rate can.
        uint32_t g = f;
        while (g > 1u && float(g) > 0.95f * v.step) g >>= 1u;
        const int16_t* q = cfg.shrunkSamples && g > 1u ? ShrunkSamples(v, g) : nullptr;
        if (!q) return run(v, h, n);
        f = g;
        if (count) ++*count;
        const uint32_t shift = f == 4u ? 2u : 1u;
        const uint64_t stepLow = uint64_t(double(v.step) * 4294967296.0);
        if (stepLow == 0u) return run(v, h, n);
        uint32_t done = 0u;
        while (done < n && v.stage != kDone) {
            RunArgs a = h;
            a.outL += done;
            a.outR += done;
            a.ahead = 0u;
            const uint64_t limit = uint64_t(v.loop ? v.loopEnd : v.end);
            const uint64_t margin = 2u * f + 4u;
            const uint64_t safe = limit > margin ? (limit - margin) << 32 : 0u;
            const uint64_t room = safe > v.pos ? (safe - v.pos) / stepLow : 0u;
            const uint32_t m = uint32_t((std::min)(room, uint64_t(n - done)));
            if (m >= 8u || m == n) {   // (or all of it: the two look-ahead samples)
                const uint64_t pos = v.pos;
                const uint32_t start = v.start, end = v.end, ls = v.loopStart, le = v.loopEnd;
                const uint8_t loop = v.loop;
                const float step = v.step;
                v.pos = ((uint64_t(start) << 32) + pos) >> shift;
                const uint32_t twinStart = h.twin ? h.twin->start : 0u;
                if (h.twin) {
                    // The halves may fall between different frames of the copy.
                    const uint64_t apart = (uint64_t(twinStart - start) << 32) >> shift;
                    h.twin->start = uint32_t(apart >> 32);
                    a.twinPhase = uint32_t(apart);
                }
                v.start = 0u;
                v.end = uint32_t((uint64_t(start) + end) >> shift);
                v.loop = 0u;
                v.loopStart = v.loopEnd = 0u;
                v.step = step / float(f);
                a.samples = q;
                if (m == n - done && room >= uint64_t(m) + h.ahead) a.ahead = h.ahead;
                const uint32_t got = run(v, a, m);
                if (h.twin) h.twin->start = twinStart;
                v.start = start; v.end = end; v.loopStart = ls; v.loopEnd = le; v.loop = loop; v.step = step;
                v.pos = pos + uint64_t(got) * stepLow;
                done += got;
                if (got < m) break;
            } else {
                // Across the wrap or up to the end on the full store.
                const uint32_t k = (std::min)(n - done, m + 4u);
                const uint32_t got = run(v, a, k);
                done += got;
                if (got < k) break;
            }
        }
        return done;
    }
    void Unroll(VoiceInit& in) {
        if (!cfg.unrollLoops || cfg.rotationMode != 0u || in.loopMode != 1u || in.loopStart < in.start || in.loopEnd > in.end ||
            in.loopEnd <= in.loopStart + 1u || in.end > fonts.frames)
            return;
        const uint32_t len = in.loopEnd - in.loopStart;
        if (len >= kUnrollFrames) return;
        const uint32_t head = in.loopStart - in.start, tail = in.end - in.loopEnd;
        Unrolled& u = unrolled[uint64_t(in.start) << 32 | in.loopStart];
        if (u.copies == 0u || u.loopEnd != in.loopEnd || u.end != in.end) {
            const uint32_t copies = (kUnrollFrames + len - 1u) / len;
            const size_t at = unroll.size(), total = size_t(head) + size_t(len) * copies + tail;
            if (at + total + 8u > UINT32_MAX) return;
            try { unroll.resize(at + total + 8u, int16_t(0)); } catch (...) { return; }   // 8 zero frames of padding
            int16_t* dst = unroll.data() + at;
            const int16_t* src = fonts.samples + in.start;
            std::copy(src, src + head, dst);
            for (uint32_t k = 0u; k < copies; ++k) std::copy(src + head, src + head + len, dst + head + size_t(k) * len);
            std::copy(src + head + len, src + head + len + tail, dst + head + size_t(len) * copies);
            u = Unrolled{in.loopEnd, in.end, uint32_t(at), copies};
            if (cfg.shrunkSamples) {
                try { ShrinkInto(unroll.data(), at, at + total, unrollShrunk, false); }
                catch (...) { for (auto& q : unrollShrunk) std::vector<int16_t>().swap(q); }
            }
        }
        in.start = u.at;
        in.loopStart = u.at + head;
        in.loopEnd = in.loopStart + len * u.copies;
        in.end = in.loopEnd + tail;
        in.unrolled = true;
    }
    // Joins layers that differ only in sample and pan into stereo pairs, and
    // returns how many voices are left.  Not under phase rotation or on the
    // GPU: both keep one voice per layer.
    uint32_t PairLayers(VoiceInit* l, uint32_t n) const {
        if (!cfg.pairStereo || cfg.rotationMode != 0u || gpu) return n;
        const auto same = [](const VoiceInit& a, const VoiceInit& b) {
            return a.end - a.start == b.end - b.start && a.loopStart - a.start == b.loopStart - b.start &&
                   a.loopEnd - a.start == b.loopEnd - b.start && a.loopMode == b.loopMode &&
                   a.exclusiveClass == b.exclusiveClass && a.offByClass == b.offByClass &&
                   a.baseStep == b.baseStep && a.bendScale == b.bendScale && a.initialGain == b.initialGain &&
                   a.sustain == b.sustain && a.attackStep == b.attackStep && a.decaySlope == b.decaySlope &&
                   a.releaseDecay == b.releaseDecay && a.delay == b.delay && a.hold == b.hold &&
                   a.attack == b.attack && a.decay == b.decay && a.release == b.release &&
                   a.vibCents == b.vibCents && a.vibStep == b.vibStep && a.vibDelay == b.vibDelay &&
                   a.fa0 == b.fa0 && a.fb1 == b.fb1 && a.fb2 == b.fb2 && a.filter == b.filter &&
                   a.unrolled == b.unrolled && a.openFilter == b.openFilter && a.sharpFilter == b.sharpFilter &&
                   a.fc == b.fc && a.q == b.q && std::memcmp(&a.mod, &b.mod, sizeof(a.mod)) == 0;
        };
        for (uint32_t i = 0u; i < n; ++i) {
            for (uint32_t j = i + 1u; j < n; ++j) {
                if (!same(l[i], l[j])) continue;
                VoiceInit a = l[i], b = l[j];
                if (b.start < a.start) std::swap(a, b);
                a.twinStart = b.start; a.twinL = b.gainL; a.twinR = b.gainR;
                a.bright = (std::max)(a.bright, b.bright);
                l[i] = a;
                std::copy(l + j + 1u, l + n, l + j);
                --n;
                break;
            }
        }
        return n;
    }
    // Loudness of a voice for the steal rules; a pair answers for one half, so
    // it compares with single voices as its two halves would.
    static float Loud(float gain, float gainL, float gainR, const Twin& t, float mixL, float mixR) {
        const float one = gain * (gainL * mixL + gainR * mixR);
        return t ? 0.5f * (one + gain * (t.gainL * mixL + t.gainR * mixR)) : one;
    }
    // Voices playing: a pair is two, a stack of copies counts every copy, and
    // a slot freed to make room for one is none (it stays in `active` until
    // the next Compact).
    uint32_t Voices() const { return uint32_t(active.size()) + extra - roomHoles; }
    uint32_t Halves(uint32_t s) const { return warm[s].twin ? 2u : 1u; }
    uint32_t Units(uint32_t s) const { return warm[s].copies * Halves(s); }
    bool fontsPending = false;
    uint32_t pendingVoices = 0u;
    uint32_t pendingRate = 0u;
    uint32_t growCeiling = UINT32_MAX;      // lowered when an allocation fails
    std::atomic<uint32_t> pendingLimit{0u};  // SetVoiceLimit, applied at the next block
    RuntimeConfigSnapshot live{}, pendingLive{};
    bool livePending = false;
    float floorGain = kVoiceRetireThreshold;
    RunFn run = nullptr;
    const char* backendName = "scalar";
    // GPU stage: every voice and ghost lives on the GPU (see Gpu.comp).  The
    // records here keep what the plan reads (static fields, and stage and
    // level read back after each block).
    std::unique_ptr<Gpu> gpu;
    std::string gpuError;
    std::vector<uint32_t> gpuPatches;   // key-merge gain changes this block
    uint32_t gpuPrevGhosts = 0u;
    NoteOnAdmit admit = nullptr;
    void* admitUser = nullptr;

    // Channels.
    ChannelCache channels;
    SoundCtl ctl[kChannelCount];
    uint8_t selFont[kChannelCount]{};
    float velGain[128]{};
    // Launch values per (font, preset, key, velocity), built once: a repeated
    // note copies them instead of redoing the SoundFont math.  Channels with
    // CC71-74/NRPN sound edits build afresh; a font swap clears it.
    struct Launched { float vg; uint32_t at, n; };
    std::unordered_map<uint64_t, Launched> launched;
    std::vector<VoiceInit> launchedLayers, scratchLayers;
    float masterVolume = 1.0f, masterFine = 0.0f, masterTranspose = 0.0f;
    ChanState chan[kChannelCount];          // current (plan) state
    ChanState chanStart[kChannelCount];     // state at stretch start
    std::vector<Op> ops[kChannelCount];
    uint32_t playIndex = 1u;

    // Voices.
    std::vector<Voice> hot;
    std::vector<VoiceWarm> warm;
    uint32_t pairs = 0u, extra = 0u, roomHoles = 0u;    // extra: voices beyond one per slot (Voices())
    std::vector<VoiceCold> cold;
    std::vector<VoiceRotationState> rot;    // per slot, when rotating
    std::vector<uint32_t> freeList, active, activePos;
    bool holes = false;
    std::vector<uint32_t> keyHead, keyTail;         // [channel][key]
    std::vector<uint32_t> classHead;                // [channel][class]
    uint64_t rotationCounter = 0u, framesDone = 0u;

    uint32_t block = 0u;
    // Steal rank per slot (0 = never a victim, else level bucket + 1), set
    // by the mix job that rendered the voice, when it is still in cache, and
    // cleared when the plan touches the slot.
    std::vector<Modulation> mods;       // per slot, while warm[s].mod; empty when no font modulates
    std::vector<Modulation> ghostMods;
    std::vector<uint16_t> rank;
    std::vector<uint32_t> candidates;               // the queues end to end, each quietest first
    struct Queue { uint32_t at = 0u, end = 0u; } queues[kQueues];
    bool candidatesBuilt = false;
    std::vector<Ghost> ghosts;
    uint32_t stretchFrames = 0u;
    uint32_t fastReleaseFrames = 1u;
    float fastReleaseDecay = 0.0f;

    // Render.
    Pool workers;
    uint32_t threads = 1u;
    std::vector<uint32_t> items;                    // active slots, then ghosts | 0x80000000
    std::vector<std::vector<uint32_t>> retired;     // per job
    float* busL = nullptr;                          // job-level bus context
    float* const* jobBusL = nullptr;

    // Load management.
    RenderCapGovernor cap;
    bool decimation = false, performance = false;
    uint32_t pendingCap = UINT32_MAX;
    int pendingDecimation = -1, pendingPerformance = -1;
    std::vector<RenderEvent> filtered;
    CoreStats stats;

    // ---------------------------------------------------------------- setup
    bool Modulates() const {
        for (uint32_t f = 0u; f < fonts.count; ++f)
            for (uint32_t r = 0u; fonts.data[f] && r < fonts.data[f]->regionCount; ++r) {
                const SFSampleRegion& g = fonts.data[f]->regions[r];
                if (g.modEnvToPitch || g.modLfoToPitch || g.modLfoToVolume || g.modEnvToFilterFc || g.modLfoToFilterFc) return true;
            }
        return false;
    }
    bool Allocate(uint32_t voices) {
        voices = (std::max)(1u, voices);
        try {
            mods.assign(Modulates() ? voices : 0u, Modulation{});
            ghostMods.clear();
            hot.assign(voices, Voice{});
            cold.assign(voices, VoiceCold{});
            warm.assign(voices, VoiceWarm{});
            pairs = extra = roomHoles = 0u;
            newest.assign(kChannelCount * kNoteCount, Newest{});
            rot.assign(cfg.rotationMode ? voices : 0u, VoiceRotationState{});
            rank.assign(voices, 0u);
            activePos.assign(voices, kNone);
            freeList.resize(voices);
            for (uint32_t i = 0u; i < voices; ++i) freeList[i] = voices - 1u - i;
            active.clear();
            active.reserve(size_t(voices) * 2u);   // (every voice can be stolen once a block: Join)
            candidates.reserve(voices);
            items.reserve(size_t(voices) * 2u);
            ghosts.clear();
            ghosts.reserve(voices);
            keyHead.assign(kChannelCount * kNoteCount, kNone);
            keyTail.assign(kChannelCount * kNoteCount, kNone);
            classHead.assign(kChannelCount * kClasses, kNone);
            for (auto& o : ops) { o.clear(); o.reserve(256u); }
        } catch (...) {
            return false;
        }
        return true;
    }

    // Grows the pool to hold `want` voices (at least doubling, at most the
    // limit), keeping every voice as it is.  New slots are handed out after
    // the free ones, lowest first, as a pool that large from the start
    // would.  Out of memory: the pool stays as it is and stops growing.
    void Grow(uint64_t want) {
        const uint32_t old = uint32_t(hot.size());
        const uint32_t ceiling = (std::min)(cfg.maxVoices, growCeiling);
        if (want <= old || old >= ceiling) return;
        const uint32_t n = uint32_t((std::min)(uint64_t(ceiling), (std::max)(want, uint64_t(old) * 2u)));
        try {
            // Every per-slot array before `hot`: hot.size() is the capacity,
            // so a failure part way leaves the others merely longer.
            cold.resize(n);
            warm.resize(n);
            if (cfg.rotationMode) rot.resize(n);
            if (!mods.empty()) mods.resize(n);
            rank.resize(n, 0u);
            activePos.resize(n, kNone);
            std::vector<uint32_t> free;
            free.reserve(freeList.size() + (n - old));
            for (uint32_t i = n; i-- > old;) free.push_back(i);
            free.insert(free.end(), freeList.begin(), freeList.end());
            active.reserve(size_t(n) * 2u);
            candidates.reserve(n);
            items.reserve(size_t(n) * 2u);
            ghosts.reserve(n);
            hot.resize(n, Voice{});
            freeList.swap(free);
        } catch (...) {
            growCeiling = uint32_t(hot.size());
        }
    }

    void ResetChannels() {
        channels.Reset();
        ForgetPrograms();
        channels.SetMasterVolume(live.masterVolume * masterVolume);
        channels.RebuildCache(live, float(cfg.sampleRate));
        std::memset(ctl, 0, sizeof(ctl));
        masterFine = masterTranspose = 0.0f;
        for (uint8_t c = 0; c < kChannelCount; ++c) {
            channels.SetBendRatio(c, 1.0f);
            RefreshPreset(c);
            chan[c] = Snapshot(c);
        }
    }

    ChanState Snapshot(uint8_t c) const {
        const ChannelParamsSnapshot& p = channels.GetParams()[c];
        ChanState s;
        s.semis = channels.GetPitchBendSemitones(c) + masterFine + masterTranspose;
        s.ratio = std::pow(2.0f, s.semis / 12.0f);
        s.mixL = p.mixScaleLeft;
        s.mixR = p.mixScaleRight;
        s.depth = p.modDepth;
        return s;
    }

    void RefreshPreset(uint8_t c) {
        uint8_t font = 0u;
        uint32_t preset = 0u;
        if (ResolvePreset(fonts, channels, c, &font, &preset)) {
            selFont[c] = font;
            channels.SetSelectedPreset(c, uint16_t(preset));
        } else {
            channels.SetSelectedPreset(c, UINT16_MAX);
        }
    }

    // ---------------------------------------------------------- voice pool
    void Link(uint32_t* head, uint32_t* tail, uint32_t s, uint32_t VoiceCold::*prev,
              uint32_t VoiceCold::*next, uint32_t at) {
        VoiceCold& c = cold[s];
        c.*prev = tail ? tail[at] : kNone;
        c.*next = tail ? kNone : head[at];
        if (tail) {
            if (tail[at] != kNone) cold[tail[at]].*next = s; else head[at] = s;
            tail[at] = s;
        } else {
            if (head[at] != kNone) cold[head[at]].*prev = s;
            head[at] = s;
        }
    }
    void Unlink(uint32_t* head, uint32_t* tail, uint32_t s, uint32_t VoiceCold::*prev,
                uint32_t VoiceCold::*next, uint32_t at) {
        VoiceCold& c = cold[s];
        if (c.*prev != kNone) cold[c.*prev].*next = c.*next; else if (head[at] == s) head[at] = c.*next;
        if (c.*next != kNone) cold[c.*next].*prev = c.*prev; else if (tail && tail[at] == s) tail[at] = c.*prev;
        c.*prev = c.*next = kNone;
    }
    uint32_t KeyAt(uint32_t s) const { return hot[s].channel * kNoteCount + hot[s].key; }
    uint32_t ClassAt(uint32_t s) const { return hot[s].channel * kClasses + (cold[s].exclusiveClass % kClasses); }
    bool KeyLinked(uint32_t s) const {
        const VoiceCold& c = cold[s];
        return c.keyPrev != kNone || keyHead[KeyAt(s)] == s;
    }
    void UnlinkAll(uint32_t s) {
        if (KeyLinked(s))
            Unlink(keyHead.data(), keyTail.data(), s, &VoiceCold::keyPrev, &VoiceCold::keyNext, KeyAt(s));
        if (cold[s].exclusiveClass &&
            (cold[s].classPrev != kNone || classHead[ClassAt(s)] == s))
            Unlink(classHead.data(), nullptr, s, &VoiceCold::classPrev, &VoiceCold::classNext, ClassAt(s));
    }
    // Freed slots leave a hole in `active` until the next Compact, so the
    // voices keep their order (and the mix its summation order) whatever
    // the block size.
    void Free(uint32_t s) {
        if (activePos[s] == kNone) return;
        UnlinkAll(s);
        Alone(s);
        activePos[s] = kNone;
        freeList.push_back(s);
        holes = true;
    }
    void Alone(uint32_t s) {
        extra -= Units(s) - 1u;
        warm[s].copies = 1u;
        if (warm[s].twin) { --pairs; warm[s].twin = Twin{}; }
    }
    bool Live(size_t i) const { return activePos[active[i]] == i; }
    // Slot `s` starts a voice: it goes to the end of the list, also when it was
    // stolen, so the list runs from the oldest voice to the newest.
    void Join(uint32_t s) {
        activePos[s] = uint32_t(active.size());
        active.push_back(s);
    }
    void Compact() {
        if (!holes) return;
        size_t j = 0u, from = SIZE_MAX;
        for (size_t i = 0u; i < active.size(); ++i) {
            if (i == fresh) from = j;
            if (Live(i)) { const uint32_t s = active[i]; activePos[s] = uint32_t(j); active[j++] = s; }
        }
        fresh = (std::min)(from, j);
        active.resize(j);
        holes = false;
        roomHoles = 0u;
    }
    // Puts the voices that joined this block side by side when they play the
    // same place of the same sample at the same speed: they do so until an
    // event parts them, and a job only shares among its own voices (Share).
    // (A hash met again is taken for the same sound; Share compares for real.)
    struct Joined { uint64_t sound; uint32_t slot, next; };
    std::vector<Joined> joined;
    std::vector<uint32_t> heard;    // sound -> the last of `joined` that plays it
    size_t fresh = 0u;              // `active` from here on joined this block
    void Gather() {
        const uint32_t n = uint32_t(active.size() - fresh);
        if (n < 2u || !Shares()) return;
        uint32_t bits = 4u;
        while ((size_t(1u) << bits) < 2u * size_t(n)) ++bits;
        heard.assign(size_t(1u) << bits, kNone);
        joined.resize(n);
        for (uint32_t i = 0u; i < n; ++i) {
            const uint32_t s = active[fresh + i];
            const Voice& v = hot[s];
            uint32_t step;
            std::memcpy(&step, &v.step, sizeof(step));
            const uint64_t sound = ((uint64_t(v.start) << 32 | step) * 0x9e3779b97f4a7c15ull ^ (v.pos ? v.pos : warm[s].startFrame)) *
                                   0x9e3779b97f4a7c15ull;
            size_t place = size_t(sound >> (64u - bits));
            while (heard[place] != kNone && joined[heard[place]].sound != sound) place = (place + 1u) & (heard.size() - 1u);
            if (heard[place] != kNone) joined[heard[place]].next = i;
            heard[place] = i;
            joined[i] = Joined{sound, s, kNone};
        }
        uint32_t at = uint32_t(fresh);
        for (uint32_t i = 0u; i < n; ++i)   // each sound where its first voice was
            for (uint32_t k = i; k != kNone && joined[k].slot != kNone; k = joined[k].next) {
                const uint32_t s = std::exchange(joined[k].slot, kNone);
                activePos[s] = at;
                active[at++] = s;
            }
    }

    // The block's steal order: carried voices quietest first (bucketed by
    // quarter octaves of level, the oldest first in each), built the first time
    // a block steals.  Voices the rules treat alike share a queue, so one that
    // a note may not take holds up only its own kind.
    static float Score(const Voice& v) { return v.stage >= kRelease ? v.level * 0.45f : v.level; }
    static uint16_t Rank(const Voice& v) {
        if (v.stage <= kHold) return 0u;   // never a victim
        const uint32_t queue = v.stage >= kRelease ? 0u : 1u + 2u * Lane(v.velocity) + (v.key < 48u ? 1u : 0u);
        const float level = Score(v);
        const int b = level > 1e-9f ? int(std::log2(level) * 4.0f) + 120 : 0;
        return uint16_t(queue * kBuckets + uint32_t(b < 0 ? 0 : (b >= int(kBuckets) ? int(kBuckets) - 1 : b)) + 1u);
    }
    void BuildCandidates() {
        candidatesBuilt = true;
        candidates.clear();
        uint32_t count[kQueues * kBuckets + 1u]{};
        Compact();
        auto key = [&](uint32_t s) { return uint32_t(rank[s]); };
        for (uint32_t s : active) ++count[key(s)];
        for (uint32_t b = 1u; b <= kQueues * kBuckets; ++b) count[b] += count[b - 1u];
        const uint32_t skip = count[0];
        for (uint32_t q = 0u; q < kQueues; ++q)
            queues[q] = Queue{count[q * kBuckets] - skip, count[(q + 1u) * kBuckets] - skip};
        candidates.resize(count[kQueues * kBuckets] - skip);
        for (uint32_t s : active)
            if (const uint32_t k = key(s)) candidates[count[k - 1u]++ - skip] = s;
    }

    void Touch(uint32_t s) {
        VoiceWarm& w = warm[s];
        if (w.stamp == block) return;
        rank[s] = 0u;
        w.stamp = block;
        w.startFrame = w.startOrdinal = 0u;
        w.releaseFrame = kNone;
        w.fastRelease = w.mute = false;
    }

    // Copies slot `s` (as it stands at the start of the block) to a ghost that
    // plays until `frame`, then fades (or stops there when `kill`).
    void Ghostify(uint32_t s, uint32_t frame, bool kill) {
        Ghost g;
        g.v = hot[s];
        const VoiceWarm& w = warm[s];
        g.twin = w.twin;
        g.copies = w.copies;
        const bool touched = w.stamp == block;
        if (w.mod || w.still) {
            g.mod = uint32_t(ghostMods.size());
            try { ghostMods.push_back(mods[s]); } catch (...) { g.mod = kNone; }
        }
        g.gpuSrc = touched && w.startOrdinal != 0u ? kNone : s;   // launched this block: not on the GPU yet
        g.startFrame = touched ? w.startFrame : 0u;
        g.startOrdinal = touched ? w.startOrdinal : 0u;
        g.releaseFrame = touched ? w.releaseFrame : kNone;
        g.fastRelease = touched && w.fastRelease;
        if (g.startFrame >= frame && touched && w.startOrdinal != 0u) return;  // never sounded
        g.endFrame = frame;
        g.kill = kill;
        g.fadeLeft = kill ? 0u : kGhostFadeFrames;
        g.vibCents = w.vibCents; g.vibStep = w.vibStep; g.vibPhase = w.vibPhase; g.vibDelay = w.vibDelay;
        // The slot's rotation state goes to its next voice: the ghost plays
        // its last frames unrotated.
        // Unbounded like the pool: a steal storm grows the list (once; the
        // capacity stays for later blocks) rather than cutting voices.
        try { ghosts.push_back(g); } catch (...) { ++stats.ghostsLost; }
    }

    // The note asking for a voice, for the steal rules.
    struct Incoming { float level; uint8_t channel, key, velocity; };
    static uint32_t Lane(uint32_t velocity) {
        return velocity <= 52u ? 0u : velocity <= 68u ? 1u : velocity <= 84u ? 2u
             : velocity <= 95u ? 3u : velocity <= 109u ? 4u : 5u;
    }
    // Whether `in` may take carried voice `s` (the v3 sampled stealer's rules):
    // a release tail goes unless it is over twice as loud as the note; a
    // sounding voice goes to a note at least as loud, from its own key or from
    // a strictly higher velocity lane, and bass under key 48 is kept from
    // higher notes.
    bool MayTake(uint32_t s, const Incoming& in) const {
        const Voice& v = hot[s];
        if (v.stage >= kRelease) return v.level <= 2.0f * in.level;
        if (v.level > in.level) return false;
        if (v.channel == in.channel && v.key == in.key) return true;
        if (v.key < 48u && in.key > v.key) return false;
        return Lane(v.velocity) < Lane(in.velocity);
    }

    // Voice-frames the block's stretches rendered.  Starting a voice's piece of
    // a stretch costs about as much as this many frames of it (100 to 150,
    // measured on a 13600KF and on a phone).
    static constexpr uint32_t kSliceSetupFrames = 128u;
    uint64_t work = 0u;

    // The voices that may play now: the user's limit, or the render cap's while
    // that is lower.  Every note start obeys it, so the voices the cap takes
    // away at the start of a block stay away.
    uint32_t VoiceLimit() const { return (std::min)(cfg.maxVoices, cap.VoiceBudget()); }

    // A slot for a new voice: free, else the oldest softer note on the same
    // key, else the quietest carried voice the note may take.  None (the note
    // is dropped) when the quietest is out of reach: voices launched this
    // block, or still in delay/attack/hold, are never stolen.
    uint32_t Take(uint32_t frame, uint32_t protect, const Incoming& in, uint32_t need) {
        // Under a lowered limit the pool can hold more slots than the limit:
        // new notes steal until the voices fit again.
        if (!freeList.empty() && Voices() + need <= VoiceLimit()) {
            const uint32_t s = freeList.back();
            freeList.pop_back();
            Join(s);
            return s;
        }
        uint32_t s = keyHead[in.channel * kNoteCount + in.key];
        if (s != kNone) {
            const Voice& v = hot[s];
            if (cold[s].playIndex == protect || v.stage <= kHold || v.velocity > in.velocity ||
                !(v.level < 0.5f * in.level))
                s = kNone;
        }
        if (s == kNone) s = Quietest(in, kNone);
        if (s == kNone) return kNone;
        // A pair that takes a single voice's slot needs one more voice gone.
        if (need == 2u && Units(s) == 1u && Voices() + 1u > VoiceLimit()) {
            const uint32_t t = Quietest(in, s);
            if (t == kNone) return kNone;
            Evict(t, frame);
            Free(t);
            ++roomHoles;
        }
        Evict(s, frame);
        UnlinkAll(s);
        Alone(s);
        ++roomHoles;
        holes = true;
        Join(s);
        return s;
    }
    // Takes the quietest voice at the head of the first `n` queues that `may` go.
    template <typename May>
    uint32_t Pop(uint32_t n, uint32_t except, May may) {
        if (!candidatesBuilt) BuildCandidates();
        uint32_t best = kNone;
        for (uint32_t i = 0u; i < n; ++i) {
            Queue& q = queues[i];
            for (; q.at < q.end; ++q.at) {
                const uint32_t c = candidates[q.at];
                if (activePos[c] != kNone && warm[c].stamp != block && c != except) break;
            }
            if (q.at < q.end && may(candidates[q.at]) &&
                (best == kNone || Score(hot[candidates[q.at]]) < Score(hot[candidates[queues[best].at]])))
                best = i;
        }
        return best == kNone ? kNone : candidates[queues[best].at++];
    }
    uint32_t Quietest(const Incoming& in, uint32_t except) {
        // Release tails and the lanes below the note's; in its own and higher
        // ones only a voice of its key is up for it, when it is next in line.
        const uint32_t s = Pop(1u + 2u * Lane(in.velocity), except, [&](uint32_t c) { return MayTake(c, in); });
        const uint32_t own = keyHead[in.channel * kNoteCount + in.key];
        if (s != kNone || own == kNone || own == except || rank[own] == 0u || !MayTake(own, in)) return s;
        Queue& q = queues[(rank[own] - 1u) / kBuckets];
        if (q.at >= q.end || candidates[q.at] != own) return kNone;
        ++q.at;
        return own;
    }
    void Evict(uint32_t s, uint32_t frame) {
        stats.steals += Units(s);
        // voices.steal_cut: the victim goes silent at the block start instead
        // of playing to the steal frame and fading (no ghost to render).
        if (!(cfg.stealCut && cfg.performance)) Ghostify(s, frame, false);
    }

    void InitVoice(uint32_t s, const VoiceInit& in, uint8_t channel, uint8_t key, uint8_t velocity,
                   uint32_t frame, uint32_t ordinal, uint32_t gen) {
        Voice& v = hot[s];
        v = Voice{};
        v.start = in.start;
        const uint32_t end = in.end > in.start ? in.end - in.start : 0u;
        v.end = end;
        v.loopStart = in.loopStart > in.start ? in.loopStart - in.start : 0u;
        v.loopEnd = in.loopEnd > in.start ? in.loopEnd - in.start : 0u;
        v.loop = (in.loopMode == 1u || in.loopMode == 3u) && v.loopEnd > v.loopStart + 1u &&
                 v.loopEnd <= end;
        v.baseStep = in.baseStep;
        v.bendScale = in.bendScale;
        const ChanState& cs = chan[channel];
        const float ratio = in.bendScale == 1.0f ? cs.ratio : std::pow(2.0f, cs.semis * in.bendScale / 12.0f);
        v.step = in.baseStep * ratio;
        v.target = in.initialGain;
        v.sustain = in.sustain * in.initialGain;
        v.attackStep = in.attackStep;
        v.decaySlope = in.decaySlope;
        v.releaseDecay = in.releaseDecay;
        v.relLeft = in.release ? FloorLimitedReleaseSamples(in.release, in.releaseDecay, in.initialGain)
                               : UINT32_MAX;
        v.attack = in.attack;
        v.hold = in.hold;
        v.decay = in.decay;
        v.gainL = in.gainL;
        v.gainR = in.gainR;
        Twin& tw = warm[s].twin;
        tw = Twin{in.twinStart, in.twinL, in.twinR, 0.0f, 0.0f};
        if (tw) { ++pairs; ++extra; }
        v.fa0 = in.fa0; v.fb1 = in.fb1; v.fb2 = in.fb2;
        v.bright = in.bright;
        v.lowFilter = UINT32_MAX;
        v.channel = channel;
        v.key = key;
        v.velocity = velocity;
        const bool open = performance && in.openFilter;
        v.flags = uint8_t((in.filter && !open ? kFilter : 0u) | (in.loopMode == 3u ? kReleaseKillsLoop : 0u) |
                          (in.unrolled ? kUnrolled : 0u) | (in.sharpFilter ? kSharpFilter : 0u));
        if ((v.flags & kFilter) && cfg.lowRateFiltered && lowRateMax > 0.0f) v.lowFilter = LowFilterFor(in.fc, in.q);
        if (in.delay) { v.stage = kDelay; v.left = in.delay; } else EnterStage(v, kAttack);
        if (v.end < 2u || (tw ? tw.start : v.start) + end > (in.unrolled ? unroll.size() : size_t(fonts.frames)))
            v.end = 0u;  // invalid: retires at once
        v.level = Loud(in.initialGain, in.gainL, in.gainR, tw, 1.0f, 1.0f);

        VoiceCold& c = cold[s];
        c.playIndex = gen;
        c.exclusiveClass = in.exclusiveClass;
        VoiceWarm& w = warm[s];
        w.vibCents = in.vibCents; w.vibStep = in.vibStep; w.vibPhase = 0.0f; w.vibDelay = in.vibDelay;
        Modulation mod = in.mod;
        if (open) mod.envFilter = mod.lfoFilter = 0.0f;
        w.mod = mod && s < mods.size();
        w.still = false;
        if (w.mod) {
            mods[s] = mod;
            if (v.lowFilter != UINT32_MAX && mod.Filters()) {
                mods[s].lowOver = v.lowFilter;
                const int32_t rest = mod.cutoff + int32_t(std::lround(mod.sustain * mod.envFilter));
                mods[s].lowStill = LowFilterFor(int16_t((std::max)(CutoffTable::kLowest, (std::min)(CutoffTable::kHighest, rest))), in.q);
            }
        }
        w.stamp = 0u;   // a slot freed this block still holds its last voice's release
        c.part = kNone;
        if (!rot.empty()) {
            SeedVoiceRotation(rot[s], cfg.rotationMode,
                              MakeVoiceRotationSeed(channel, key, s, framesDone + frame, ++rotationCounter),
                              float(cfg.sampleRate));
        }
        Touch(s);
        w.startFrame = frame;
        w.startOrdinal = ordinal;
        Link(keyHead.data(), keyTail.data(), s, &VoiceCold::keyPrev, &VoiceCold::keyNext, KeyAt(s));
        if (in.exclusiveClass)
            Link(classHead.data(), nullptr, s, &VoiceCold::classPrev, &VoiceCold::classNext, ClassAt(s));
    }

    // ------------------------------------------------------------- events
    void Release(uint32_t s, uint32_t frame, bool fast = false) {
        Touch(s);
        if (warm[s].releaseFrame == kNone) warm[s].releaseFrame = frame;
        if (fast) warm[s].fastRelease = true;
        UnlinkAll(s);
        hot[s].flags &= uint8_t(~(kHeldSustain | kHeldSostenuto));
    }

    // The newest note of each (channel, key), to recognise a copy of it.
    struct Newest { uint32_t block = 0u, frame = 0u, ordinal = 0u, gen = 0u, layers = 0u; uint64_t id = 0u; };
    std::vector<Newest> newest;
    // Adds copies to the newest note on the key instead of launching them:
    // same frame, preset, key and velocity, and nothing that would tell the
    // two apart since.  The note must still end the key's chain, so note-offs
    // go on letting notes go in the order they came.  Returns how many of the
    // `wanted` copies it dealt with, all that fit at once: 0 = launch one.
    uint32_t Stack(uint8_t c, uint8_t key, uint64_t id, uint32_t frame, uint32_t wanted) {
        const Newest& n = newest[size_t(c) * kNoteCount + key];
        if (n.block != block || n.frame != frame || n.id != id || n.layers == 0u) return 0u;
        if (!ops[c].empty() && ops[c].back().ordinal > n.ordinal) return 0u;
        uint32_t layers = 0u, need = 0u, s = keyTail[c * kNoteCount + key];
        for (; s != kNone && cold[s].playIndex == n.gen; s = cold[s].keyPrev) {
            if (hot[s].flags & kSostenutoCaptured) return 0u;
            ++layers;
            need += Halves(s);
        }
        if (layers != n.layers) return 0u;
        const uint32_t playing = Voices();
        const uint32_t limit = VoiceLimit();
        const uint32_t fit = playing < limit ? (limit - playing) / need : 0u;
        const uint32_t add = (std::max)(1u, (std::min)(wanted, fit));
        // At the limit a copy takes room like any note, or is dropped (and so
        // is every copy after it: nothing here changes between them).
        while (Voices() + need > limit) {
            const uint32_t like = keyTail[c * kNoteCount + key];
            const Voice& v = hot[like];
            const uint32_t t = Quietest(Incoming{Loud(v.target, v.gainL, v.gainR, warm[like].twin, chan[c].mixL, chan[c].mixR),
                                                 c, key, v.velocity}, kNone);
            if (t == kNone) { stats.dropped += wanted; return wanted; }
            Evict(t, frame);
            Free(t);
            ++roomHoles;
        }
        for (s = keyTail[c * kNoteCount + key]; layers-- > 0u; s = cold[s].keyPrev) {
            warm[s].copies += add;
            extra += Halves(s) * add;
            stats.launches += Halves(s) * add;
        }
        return add;
    }
    // One copy of a stack is let go: it moves to a slot of its own, or joins
    // the copies that went the same way before it (same pedal hold, or released
    // on the same frame).  False = `s` is down to its last copy, which goes
    // as itself (and takes those copies back).
    bool LetGo(uint32_t s, uint8_t hold, uint32_t frame) {
        uint32_t p = cold[s].part;
        const bool same = p != kNone && activePos[p] != kNone && cold[p].playIndex == cold[s].playIndex && p != s &&
                          (hot[p].flags & (kHeldSustain | kHeldSostenuto)) == hold && !(warm[p].stamp == block && warm[p].fastRelease) &&
                          (hold ? hot[p].stage != kRelease && !Released(p) : warm[p].stamp == block && warm[p].releaseFrame == frame);
        if (warm[s].copies == 1u) {
            if (same) {
                warm[s].copies += warm[p].copies;
                extra += warm[p].copies * Halves(s);
                Free(p);
                ++roomHoles;
            }
            return false;
        }
        --warm[s].copies;
        if (same) { ++warm[p].copies; return true; }
        if (freeList.empty()) { extra -= Halves(s); return true; }   // out of memory: the copy just stops
        p = freeList.back();
        freeList.pop_back();
        Join(p);
        --extra;   // the slot counts for one of the voices it takes over
        hot[p] = hot[s];
        warm[p] = warm[s];
        warm[p].copies = 1u;
        warm[p].releaseFrame = kNone;
        warm[p].fastRelease = false;
        if (warm[p].twin) ++pairs;
        if (warm[p].mod || warm[p].still) mods[p] = mods[s];
        cold[p] = cold[s];
        cold[p].keyPrev = cold[p].keyNext = cold[p].part = kNone;
        rank[p] = rank[s];
        cold[s].part = p;
        if (hold) hot[p].flags |= hold; else Release(p, frame);
        return true;
    }

    void NoteOn(const RenderEvent& e, uint32_t frame, uint32_t ordinal) {
        const uint8_t c = e.channel, key = e.data1, vel = e.data2 & 127u;
        if (c >= kChannelCount || key >= kNoteCount) return;
        if (admit && !admit(e, admitUser)) return;
        const float vg = velGain[vel];
        if (vg <= 0.0f) return;
        channels.NoteOn(c, key, vel);
        if (performance && cfg.keyMerge && MergeHit(c, key, vg, frame)) return;
        uint32_t preset = channels.GetSelectedPreset(c);
        if (selFont[c] >= fonts.count || !fonts.data[selFont[c]] ||
            preset >= fonts.data[selFont[c]]->presetCount) {
            RefreshPreset(c);
            preset = channels.GetSelectedPreset(c);
            if (preset == UINT16_MAX) return;
        }
        const VoiceInit* layers = nullptr;
        uint32_t n = 0u;
        uint32_t copiesLeft = e.count > 1u ? e.count : 1u;   // a merged note-on stands for `count` identical ones
        const SoundCtl& k = ctl[c];
        const uint64_t noteId = uint64_t(selFont[c]) << 32 | uint64_t(preset) << 14 | uint64_t(key) << 7 | vel;
        const bool stackable = cfg.stackNotes && !gpu && rot.empty() && !(performance && cfg.keyMerge) &&
                               !(k.cutoff | k.resonance | k.attack | k.release);
        const auto stack = [&] {
            while (copiesLeft) {
                const uint32_t done = Stack(c, key, noteId, frame, copiesLeft);
                if (done == 0u) return;
                copiesLeft -= done;
            }
        };
        if (stackable) stack();
        if (copiesLeft == 0u) return;
        if (k.cutoff | k.resonance | k.attack | k.release) {
            scratchLayers.resize(kMaxLayers);
            layers = scratchLayers.data();
            n = BuildNoteLaunch(fonts, selFont[c], preset, channels, k, cfg.sampleRate, vg, RegionKey(c, key),
                                vel, scratchLayers.data(), kMaxLayers);
            for (uint32_t i = 0u; i < n; ++i) { Retune(scratchLayers[i], c, key); Brightness(scratchLayers[i]); Unroll(scratchLayers[i]); }
            n = PairLayers(scratchLayers.data(), n);
        } else {
            Launched& e = launched[noteId];
            if (e.vg != vg) {   // new (vg 0 never plays) or the velocity curve moved
                e.vg = vg;
                e.at = uint32_t(launchedLayers.size());
                launchedLayers.resize(e.at + kMaxLayers);
                e.n = BuildNoteLaunch(fonts, selFont[c], preset, channels, k, cfg.sampleRate, vg,
                                      RegionKey(c, key), vel, launchedLayers.data() + e.at, kMaxLayers);
                launchedLayers.resize(e.at + e.n);
                for (uint32_t i = 0u; i < e.n; ++i) {
                    Retune(launchedLayers[e.at + i], c, key);
                    Brightness(launchedLayers[e.at + i]);
                    Unroll(launchedLayers[e.at + i]);
                }
                e.n = PairLayers(launchedLayers.data() + e.at, e.n);
                launchedLayers.resize(e.at + e.n);
            }
            layers = launchedLayers.data() + e.at;
            n = e.n;
        }
        if (n == 0u) return;
        while (copiesLeft) {
            --copiesLeft;
            if (playIndex == 0u || playIndex >= UINT32_MAX - 1u) playIndex = 1u;
            const uint32_t gen = playIndex++;
            uint32_t launchedNow = 0u;
            bool choking = false;   // its exclusive class would silence an earlier copy
            for (uint32_t i = 0u; i < n; ++i) {
                // Exclusive class: the new note chokes the class on its channel.
                const uint16_t off = layers[i].offByClass == UINT16_MAX ? 0u
                    : (layers[i].offByClass ? layers[i].offByClass : layers[i].exclusiveClass);
                choking |= off != 0u || layers[i].exclusiveClass != 0u;
                if (off) {
                    const uint32_t at = c * kClasses + (off % kClasses);
                    for (uint32_t s = classHead[at]; s != kNone;) {
                        const uint32_t next = cold[s].classNext;
                        if (cold[s].playIndex != gen) Release(s, frame, true);
                        s = next;
                    }
                }
                const VoiceInit& l = layers[i];
                const Twin half{l.twinStart, l.twinL, l.twinR, 0.0f, 0.0f};
                const Incoming want{Loud(l.initialGain, l.gainL, l.gainR, half, chan[c].mixL, chan[c].mixR), c, key, vel};
                const uint32_t s = Take(frame, gen, want, half ? 2u : 1u);
                if (s == kNone) { ++stats.dropped; break; }
                InitVoice(s, layers[i], c, key, vel, frame, ordinal, gen);
                stats.launches += half ? 2u : 1u;
                ++launchedNow;
            }
            newest[size_t(c) * kNoteCount + key] =
                Newest{block, frame, ordinal, gen, launchedNow == n && !choking ? n : 0u, noteId};
            if (performance && cfg.keyMerge) {
                KeyMerge& km = merges[size_t(c) * kNoteCount + key];
                km.at = framesDone + frame;
                km.gen = gen;
                km.energy = double(vg) * vg;
            }
            // No room even for its first layer: the same for every copy.
            if (launchedNow == 0u) { stats.dropped += copiesLeft; return; }
            if (stackable) stack();
        }
    }

    // Key merging (performance mode): a key launches at most one note per kMergeMs.  A
    // note-on inside that window joins the key's newest note instead: its
    // voices grow by sqrt((E + vg^2) / E), so the key is as loud as the
    // separate notes would be on average, and the note's own note-off is
    // owed (absorbed later), so the joined note lasts until the last one
    // it stands for is released.
    struct KeyMerge { uint64_t at = 0u; uint32_t gen = 0u, owed = 0u; double energy = 0.0; };
    std::vector<KeyMerge> merges;   // per (channel, key)
    bool MergeHit(uint8_t c, uint8_t key, float vg, uint32_t frame) {
        if (merges.empty()) {
            try { merges.resize(size_t(kChannelCount) * kNoteCount); } catch (...) { return false; }
        }
        KeyMerge& km = merges[size_t(c) * kNoteCount + key];
        const uint64_t now = framesDone + frame;
        if (km.gen == 0u || now - km.at >= uint64_t(cfg.sampleRate) * kMergeMs / 1000u) return false;
        const float boost = float(std::sqrt((km.energy + double(vg) * vg) / km.energy));
        bool any = false;
        for (uint32_t s = keyHead[c * kNoteCount + key]; s != kNone; s = cold[s].keyNext) {
            if (cold[s].playIndex != km.gen) continue;
            Voice& v = hot[s];
            v.gainL *= boost;
            v.gainR *= boost;
            warm[s].twin.gainL *= boost;
            warm[s].twin.gainR *= boost;
            v.level *= boost;
            if (gpu) gpuPatches.push_back(s);
            any = true;
        }
        if (!any) return false;   // the note was released or stolen: launch anew
        km.energy += double(vg) * vg;
        ++km.owed;
        ++stats.merged;
        return true;
    }

    // Releases the oldest generation sounding on (channel, key), or holds it
    // for the pedals.  False = nothing was left to let go (nor will be for the
    // next note-off).
    bool NoteOff(uint8_t c, uint8_t key, uint32_t frame) {
        if (c >= kChannelCount || key >= kNoteCount) return false;
        const bool sustain = channels.IsSustainActive(c);
        channels.NoteOff(c, key);
        if (!merges.empty() && merges[size_t(c) * kNoteCount + key].owed) {
            --merges[size_t(c) * kNoteCount + key].owed;
            return true;
        }
        const uint32_t at = c * kNoteCount + key;
        const uint32_t first = keyHead[at];
        if (first == kNone) return false;
        // Voices join the chain at its tail only, one note's layers in a row,
        // so the oldest note is the run at the head.
        const uint32_t gen = cold[first].playIndex;
        for (uint32_t s = first; s != kNone && cold[s].playIndex == gen;) {
            const uint32_t next = cold[s].keyNext;
            Voice& v = hot[s];
            const uint8_t hold = uint8_t((sustain ? kHeldSustain : 0u) |
                                         (v.flags & kSostenutoCaptured ? kHeldSostenuto : 0u));
            if (LetGo(s, hold, frame)) { s = next; continue; }
            if (hold) {
                Unlink(keyHead.data(), keyTail.data(), s, &VoiceCold::keyPrev, &VoiceCold::keyNext, at);
                v.flags |= hold;
            } else {
                Release(s, frame);
            }
            s = next;
        }
        return true;
    }

    template <class F> void ForChannel(uint8_t c, F&& f) {
        for (size_t i = active.size(); i-- > 0u;)
            if (Live(i) && hot[active[i]].channel == c) f(active[i]);
    }
    bool Released(uint32_t s) const { return warm[s].stamp == block && warm[s].releaseFrame != kNone; }

    void PedalUp(uint8_t c, uint8_t bit, uint32_t frame) {
        ForChannel(c, [&](uint32_t s) {
            Voice& v = hot[s];
            if (bit == kHeldSostenuto) v.flags &= uint8_t(~kSostenutoCaptured);
            if (!(v.flags & bit)) return;
            v.flags &= uint8_t(~bit);
            if (!(v.flags & (kHeldSustain | kHeldSostenuto))) Release(s, frame);
        });
    }

    void Kill(uint32_t s, uint32_t frame) {
        Ghostify(s, frame, true);
        Free(s);
    }

    void PushOp(uint8_t c, uint32_t frame, uint32_t ordinal) {
        const ChanState next = Snapshot(c);
        // A controller resent at the value it already has changes nothing, so
        // it does not cut the channel's voices.  Black MIDIs resend volume and
        // expression constantly (Hypernova: 96% of its channel events).  With
        // vibrato up an op also restarts the vibrato window, so those stay.
        if (next.depth == 0.0f && chan[c].depth == 0.0f &&
            std::memcmp(&next, &chan[c], sizeof(ChanState)) == 0)
            return;
        chan[c] = next;
        ops[c].push_back(Op{frame, ordinal, chan[c]});
    }

    void ControlChange(uint8_t c, uint8_t cc, uint8_t value, uint32_t frame, uint32_t ordinal) {
        if (c >= kChannelCount) return;
        const bool sustainWas = channels.IsSustainActive(c);
        const bool sostenutoWas = channels.IsSostenutoActive(c);
        channels.ControlChange(c, cc, value);
        SoundCtl& k = ctl[c];
        const int centered = int(value) - 64;
        switch (cc) {
        case 74: k.cutoff = int16_t(centered * 2400 / 64); break;
        case 71: k.resonance = int16_t(centered * 240 / 63); break;
        case 73: k.attack = int16_t(centered * 3600 / 64); break;
        case 72: k.release = int16_t(centered * 3600 / 64); break;
        case 121: k = SoundCtl{}; break;
        case 99: case 98:
            // Selecting an NRPN deselects the RPN.
            (cc == 99 ? k.nrpnMsb : k.nrpnLsb) = value;
            channels.ControlChange(c, 101u, 127u);
            channels.ControlChange(c, 100u, 127u);
            break;
        case 101: case 100: k.nrpnMsb = k.nrpnLsb = 0u; break;
        case 6:
            if (k.nrpnMsb == 1u) {
                switch (k.nrpnLsb) {   // GS NRPNs
                case 0x20: k.cutoff = int16_t(centered * 2400 / 64); break;
                case 0x21: k.resonance = int16_t(centered * 240 / 63); break;
                case 0x63: k.attack = int16_t(centered * 3600 / 64); break;
                case 0x66: k.release = int16_t(centered * 3600 / 64); break;
                default: break;
                }
            }
            break;
        default: break;
        }
        if (cc == 64u && value < 64u) PedalUp(c, kHeldSustain, frame);
        if (cc == 66u) {
            const bool on = value >= 64u;
            if (!sostenutoWas && on)
                ForChannel(c, [&](uint32_t s) { if (KeyLinked(s)) hot[s].flags |= kSostenutoCaptured; });
            else if (sostenutoWas && !on)
                PedalUp(c, kHeldSostenuto, frame);
        }
        if ((cc == 120u || cc == 123u) && !merges.empty())   // owed note-offs die with the notes
            for (uint32_t k = 0u; k < kNoteCount; ++k) merges[size_t(c) * kNoteCount + k] = KeyMerge{};
        if (cc == 120u) ForChannel(c, [&](uint32_t s) { Kill(s, frame); });
        if (cc == 120u) KillGhosts(c, frame);
        if (cc == 123u) ForChannel(c, [&](uint32_t s) { if (!Released(s)) Release(s, frame); });
        if (cc == 121u) {
            if (sustainWas) PedalUp(c, kHeldSustain, frame);
            if (sostenutoWas) PedalUp(c, kHeldSostenuto, frame);
            channels.PitchBend(c, 8192);
        }
        if (cc == 7u || cc == 10u || cc == 11u || cc == 64u || cc == 121u || cc == 6u ||
            cc == 38u || cc == 96u || cc == 97u || cc == 1u) {
            channels.RebuildChannel(c, live, float(cfg.sampleRate));
            PushOp(c, frame, ordinal);
        }
    }

    void KillGhosts(uint8_t c, uint32_t frame) {
        for (Ghost& g : ghosts)
            if (g.v.channel == c && (g.endFrame > frame || g.fadeLeft)) {
                if (g.endFrame > frame) g.endFrame = frame;
                g.kill = true;
                g.fadeLeft = 0u;
            }
    }

    void Dispatch(const RenderEvent& e, uint32_t frame, uint32_t ordinal) {
        const uint8_t c = e.channel;
        switch (e.type) {
        case RenderEventType::NoteOn:
        case RenderEventType::NoteReExcite:
            NoteOn(e, frame, ordinal);
            break;
        case RenderEventType::NoteOff:
            NoteOff(c, e.data1, frame);
            break;
        case RenderEventType::StaleNoteOffBatch:
            for (uint32_t i = 0u; i < e.data2 && NoteOff(c, e.data1, frame); ++i) {}
            break;
        case RenderEventType::ControlChange:
            if (admit && (e.data1 == 120u || e.data1 == 123u)) admit(e, admitUser);
            ControlChange(c, e.data1, e.data2, frame, ordinal);
            break;
        case RenderEventType::ProgramChange:
            if (c < kChannelCount) {
                channels.ProgramChange(c, e.data1);
                RefreshPreset(c);
                programs[c].store(e.data1, std::memory_order_relaxed);
            }
            break;
        case RenderEventType::PitchBend:
            if (c < kChannelCount) {
                channels.PitchBend(c, int16_t((e.data2 << 7) | e.data1));
                PushOp(c, frame, ordinal);
            }
            break;
        case RenderEventType::ChannelPressure:
            if (c < kChannelCount) {
                channels.ChannelPressure(c, e.data1);
                channels.RebuildChannel(c, live, float(cfg.sampleRate));
                PushOp(c, frame, ordinal);
            }
            break;
        case RenderEventType::MasterVolume:
            masterVolume = SysExMasterGain(e.data1 | (e.data2 << 7), live);
            channels.SetMasterVolume(live.masterVolume * masterVolume);
            channels.RebuildCache(live, float(cfg.sampleRate));
            for (uint8_t ch = 0; ch < kChannelCount; ++ch) PushOp(ch, frame, ordinal);
            break;
        case RenderEventType::MasterFineTune:
            masterFine = float(int32_t(e.data1 | (e.data2 << 7)) - 8192) / 8192.0f;
            for (uint8_t ch = 0; ch < kChannelCount; ++ch) PushOp(ch, frame, ordinal);
            break;
        case RenderEventType::MasterTranspose:
            masterTranspose = float(int32_t(e.data1) - 64);
            for (uint8_t ch = 0; ch < kChannelCount; ++ch) PushOp(ch, frame, ordinal);
            break;
        case RenderEventType::RhythmPart:
            if (c < kChannelCount) { channels.SetRhythmPart(c, e.data1); RefreshPreset(c); }
            break;
        default:
            // AllNotesOff/AllSoundOff arrive as CC123/CC120; Reset splits the block.
            break;
        }
    }

    // --------------------------------------------------------------- render
    float Ratio(const ChanState& s, float scale) const {
        return scale == 1.0f ? s.ratio : std::pow(2.0f, s.semis * scale / 12.0f);
    }

    // A fast release also takes a voice that is fading slowly already.
    static void StartRelease(Voice& v, bool fast, uint32_t fastFrames, float fastDecay) {
        if (v.stage == kRelease && (!fast || v.relLeft <= fastFrames)) return;
        v.stage = kRelease;
        if (fast) { v.relLeft = fastFrames; v.releaseDecay = fastDecay; }
        if (v.flags & kReleaseKillsLoop) v.loop = 0u;
    }

    // The step at the LFO's current point (SF2 triangle, starts at 0 going up).
    static float VibratoStep(float step, float cents, float phase, uint32_t delay) {
        if (delay) return step;
        const float t = phase * 4.0f;
        const float tri = t < 1.0f ? t : (t < 3.0f ? 2.0f - t : t - 4.0f);
        return step * std::exp2(cents * tri / 1200.0f);
    }
    static void AdvanceLfo(float& phase, uint32_t& delay, float lfoStep, uint32_t frames) {
        if (delay >= frames) { delay -= frames; return; }
        frames -= delay;
        delay = 0u;
        phase += lfoStep * float(frames);
        phase -= std::floor(phase);
    }

    // A voice's gains into the mix, and its twin's.
    struct Mix {
        float l = 0.0f, r = 0.0f, twinL = 0.0f, twinR = 0.0f;
        void To(RunArgs& a) const { a.mixL = l; a.mixR = r; a.twinL = twinL; a.twinR = twinR; }
    };
    // The copies of a note sound as one, that many times as loud.
    static Mix MixOf(const Voice& v, const Twin& t, const ChanState& st, uint32_t copies) {
        const float many = float(copies);
        return {v.gainL * st.mixL * many, v.gainR * st.mixR * many, t.gainL * st.mixL * many, t.gainR * st.mixR * many};
    }

    // Voices that read the same place of the same sample at the same speed,
    // through the same filter and envelope, differ only in how loud they are
    // and where their channel puts them: the same notes on several channels or
    // at several velocities.  The first of them in a job (its lead) renders
    // with the gains of all added up, and the others take over its state.  A
    // voice with an event of its own or on its channel this block renders for
    // itself, so voices part and meet again block by block.
    struct Sharing {
        std::vector<uint16_t> table;   // hash of the read place -> job item + 1
        std::vector<uint16_t> lead;    // per job item: the item that renders it
        std::vector<float> ratio;      // per follower: its loudness against the lead's
        std::vector<Mix> mix;          // per lead: everyone's gains
        std::vector<uint8_t> leads;    // per job item: others follow it
    };
    static inline thread_local Sharing sharing;
    bool Shares() const { return cfg.shareVoices && rot.empty(); }   // (rotation gives every voice a phase of its own)
    std::atomic<uint32_t> following{0u};   // voices this block that did not render themselves

    // Whether `x` of a voice peaking at `xt` is the same share of its peak as
    // `y` is of `yt` (100 dB: well above what rounding leaves between them).
    static bool SameShare(float x, float xt, float y, float yt) {
        const float a = x * yt, b = y * xt;
        return std::fabs(a - b) <= 1e-5f * std::fabs(b);
    }
    // Filters fed the same samples are in the same state but for rounding.
    static bool SameState(float x, float y) { return std::fabs(x - y) <= 2e-6f; }
    bool Alike(uint32_t s, uint32_t t) const {
        const Voice& a = hot[s];
        const Voice& b = hot[t];
        constexpr uint8_t kSame = kFilter | kUnrolled | kSharpFilter | kPastOnset;
        if (a.pos != b.pos || a.start != b.start || a.step != b.step || a.stage != b.stage || a.loop != b.loop ||
            a.end != b.end || a.loopStart != b.loopStart || a.loopEnd != b.loopEnd || ((a.flags ^ b.flags) & kSame) ||
            a.bright != b.bright || warm[s].twin.start != warm[t].twin.start)
            return false;
        // From the sustain on a gain holds or shrinks by the same factor every
        // frame, so two of them keep their ratio whatever came before.
        if (a.stage == kRelease) {
            if (a.releaseDecay != b.releaseDecay) return false;
        } else if (a.stage != kSustain &&
                   (a.left != b.left || a.attack != b.attack || a.hold != b.hold || a.decay != b.decay ||
                    !SameShare(a.gain, a.target, b.gain, b.target) || a.decaySlope != b.decaySlope || !SameShare(a.attackStep, a.target, b.attackStep, b.target) ||
                    !SameShare(a.sustain, a.target, b.sustain, b.target))) {
            return false;
        }
        if ((a.flags & kFilter) &&
            (a.fa0 != b.fa0 || a.fb1 != b.fb1 || a.fb2 != b.fb2 || a.lowFilter != b.lowFilter || !SameState(a.z1, b.z1) ||
             !SameState(a.z2, b.z2) || !SameState(warm[s].twin.z1, warm[t].twin.z1) || !SameState(warm[s].twin.z2, warm[t].twin.z2)))
            return false;
        // Low-passes that move alike stay alike.
        if (warm[s].mod != warm[t].mod || (warm[s].mod && !mods[s].SweepsLike(mods[t], stretchFrames))) return false;
        // An LFO runs on for all alike, but moves the pitch by each channel's
        // own mod wheel and bend.
        const VoiceWarm& ca = warm[s];
        const VoiceWarm& cb = warm[t];
        const bool vib = ca.vibStep != 0.0f && ca.vibCents > 0.0f;
        if (!vib) return !(cb.vibStep != 0.0f && cb.vibCents > 0.0f);
        return ca.vibCents == cb.vibCents && ca.vibStep == cb.vibStep && ca.vibPhase == cb.vibPhase &&
               ca.vibDelay == cb.vibDelay && !(chanStart[a.channel].depth > 0.0f) && !(chanStart[b.channel].depth > 0.0f);
    }
    // Finds the leads among a job's items.  Returns whether any of its voices
    // is filtered.
    bool Share(const uint32_t* list, uint32_t n, bool buses) {
        Sharing& sh = sharing;
        uint32_t size = 2u;
        while (size < 2u * n) size *= 2u;
        sh.table.assign(size, 0u);
        sh.lead.resize(n);
        sh.ratio.resize(n);
        sh.mix.resize(n);
        sh.leads.assign(n, 0u);
        bool quiet[kChannelCount];
        for (uint32_t c = 0u; c < kChannelCount; ++c) quiet[c] = ops[c].empty();
        uint8_t flags = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            sh.lead[i] = uint16_t(i);
            // The records sit all over the pool: ask for them ahead of time.
            if (i + 16u < n && !(list[i + 16u] & 0x80000000u)) {
                const uint32_t next = list[i + 16u];
                Prefetch(&hot[next]);
                Prefetch(&hot[next].end);
                Prefetch(&warm[next]);
            }
            const uint32_t s = list[i];
            if (s & 0x80000000u) continue;
            const Voice& v = hot[s];
            flags |= v.flags;
            if (warm[s].stamp == block || (warm[s].mod && mods[s].Moves())) continue;
            // (A release that ends this block ends at a frame of its own.)
            if (!quiet[v.channel] || !(v.target > 0.0f) || (v.stage >= kSustain && !(v.gain > 0.0f)) ||
                (v.stage == kRelease && (v.relLeft == UINT32_MAX || v.relLeft <= stretchFrames)))
                continue;
            uint32_t step;
            std::memcpy(&step, &v.step, sizeof(step));
            uint64_t h = (v.pos ^ uint64_t(v.start) << 32 ^ step) * 0x9e3779b97f4a7c15ull;
            h ^= h >> 32;
            // (Bounded: thousands of voices can read one place and still differ.)
            for (uint32_t tries = 0u; tries < 16u; ++tries, ++h) {
                uint16_t& at = sh.table[size_t(h) & (size - 1u)];
                if (at == 0u) { at = uint16_t(i + 1u); break; }
                const uint32_t k = at - 1u, t = list[k];
                if ((buses && hot[t].channel != v.channel) || !Alike(s, t)) continue;
                if (!sh.leads[k]) { sh.leads[k] = 1u; sh.mix[k] = MixOf(hot[t], warm[t].twin, chanStart[hot[t].channel], warm[t].copies); }
                const Mix m = MixOf(v, warm[s].twin, chanStart[v.channel], warm[s].copies);
                const float r = v.stage >= kSustain ? v.gain / hot[t].gain : v.target / hot[t].target;
                sh.ratio[i] = r;
                sh.mix[k].l += r * m.l;
                sh.mix[k].r += r * m.r;
                sh.mix[k].twinL += r * m.twinL;
                sh.mix[k].twinR += r * m.twinR;
                sh.lead[i] = uint16_t(k);
                break;
            }
        }
        return (flags & kFilter) != 0u;
    }
    // Moves `s` on by the block its lead `t` has rendered.  False = finished.
    bool Follow(uint32_t s, uint32_t t, float ratio) {
        Voice& v = hot[s];
        const Voice& o = hot[t];
        if (v.stage != kSustain) v.gain = o.gain * ratio;
        v.stage = o.stage;
        if (v.stage == kDone) return false;
        v.pos = o.pos;
        v.left = o.left;
        if (v.stage == kRelease) v.relLeft -= stretchFrames;
        if (v.flags & kFilter) {
            v.fa0 = o.fa0; v.fb1 = o.fb1; v.fb2 = o.fb2; v.z1 = o.z1; v.z2 = o.z2;
            v.lowFilter = o.lowFilter;
            if (warm[s].mod) { mods[s].age += stretchFrames; mods[s].cutoffNow = mods[t].cutoffNow; }
            warm[s].twin.z1 = warm[t].twin.z1; warm[s].twin.z2 = warm[t].twin.z2;
        }
        if (warm[s].vibStep != 0.0f) { warm[s].vibPhase = warm[t].vibPhase; warm[s].vibDelay = warm[t].vibDelay; }
        const ChanState& st = chanStart[v.channel];
        v.level = Loud(v.gain, v.gainL, v.gainR, warm[s].twin, st.mixL, st.mixR);
        return true;
    }

    // The rate a voice that nothing happens to this block takes in performance
    // mode: 0 full, 1 half, 2 quarter (RenderItem has the rules).
    uint32_t LowRate(const Voice& v, const ChanState& st, float vibCents, float vibStep) const {
        const bool lowStage = v.stage == kRelease ||
                              (cfg.lowRateHeld && (v.stage == kDecay || v.stage == kSustain) && (v.flags & kPastOnset));
        // Frames the stage still counts down (UINT32_MAX: none).
        const uint32_t stageLeft = v.stage == kRelease ? v.relLeft : v.stage == kDecay ? v.left : UINT32_MAX;
        if (!halfL || !lowStage || (stretchFrames & 1u) != 0u || stageLeft < 4u || v.bright * v.step > 2.0f * lowRateMax ||
            ((v.flags & kFilter) && (v.lowFilter == UINT32_MAX || !lowFilters[v.lowFilter & kLowFilterIndex].ok)) ||
            (vibStep != 0.0f && vibCents > 0.0f && st.depth > 0.0f))
            return 0u;
        return quarterL && (stretchFrames & 3u) == 0u && stageLeft >= 8u && v.bright * v.step <= lowRateMax ? 2u : 1u;
    }

    // Puts a moving low-pass where the note's age has it.  False = it was there.
    bool MoveCutoff(Voice& v, Modulation& m, uint32_t at) const {
        const int32_t cents = m.CutoffAt(at);
        if (cents == m.cutoffNow) return false;
        m.cutoffNow = cents;
        cutoffs.At(cents, m.qInv, v.fa0, v.fb1, v.fb2);
        return true;
    }

    // Renders one voice or ghost over the stretch, with the gains `shared`
    // when it renders for others too.  Returns false when it finished.
    bool RenderItem(Voice& v, Twin& pair, uint32_t copies, uint32_t start, uint32_t startOrd, uint32_t release, bool fast,
                    uint32_t end, uint32_t fadeLeft, bool kill, float& vibPhase, uint32_t& vibDelay,
                    float vibCents, float vibStep, Modulation* m, VoiceRotationState* r, bool muted, const Mix* shared,
                    float* outL, float* outR, float* const* busL, float* const* busR) {
        Twin* const tw = pair ? &pair : nullptr;
        const uint32_t halves = tw ? 2u : 1u;
        const uint8_t c = v.channel;
        const std::vector<Op>& list = ops[c];
        ChanState st = chanStart[c];
        size_t op = 0u;
        while (op < list.size() && list[op].ordinal < startOrd) st = list[op++].state;
        float swoop = 1.0f, tremolo = 1.0f;   // what the modulation makes of pitch and level
        const auto mix = [&](RunArgs& a) {
            (shared ? *shared : MixOf(v, pair, st, copies)).To(a);
            if (tremolo != 1.0f) { a.mixL *= tremolo; a.mixR *= tremolo; a.twinL *= tremolo; a.twinR *= tremolo; }
        };
        // Low-rate tails (performance mode): a fading voice no event touches
        // this block renders every other frame (half rate: twice the step,
        // the squared release decay) or every fourth (quarter rate) into the
        // job's low-rate planes; the job upsamples them once.  Nothing above
        // 12 kHz (half) or 6 kHz (quarter) survives in the tail.  With
        // voices.low_rate_held, held notes in decay or sustain take the same
        // rate once past their onset (kPastOnset: an instant SF2 attack
        // starts a note in its decay, and the onset is where the highs are);
        // a decay runs its slope to the f-th power over frames-left / f, like
        // the release.  A filtered voice runs its
        // low-pass rebuilt for the lower rate (MoveFilter) and stays at that
        // rate until it renders at full rate again.
        const bool filtered = (v.flags & kFilter) != 0u;
        const uint32_t low = start == 0u && release == kNone && end >= stretchFrames && list.empty() && !r && !m && !muted && !busL
            ? LowRate(v, st, vibCents, vibStep) : 0u;
        if (low) {
            const bool quarter = low == 2u;
            const uint32_t f = quarter ? 4u : 2u;
            if (filtered && (v.lowFilter >> kRateShift) != (quarter ? 2u : 1u)) MoveFilter(v, tw, quarter ? 2u : 1u);
            RunArgs h;
            h.samples = Samples(v);
            h.floor = floorGain;
            h.outL = quarter ? quarterL : halfL;
            h.outR = quarter ? quarterR : halfR;
            h.twin = tw;
            mix(h);
            const float step = v.step, decay = v.releaseDecay;
            const uint32_t rel = v.relLeft, relLow = rel == UINT32_MAX ? rel : rel / f;
            v.step = step * float(f);
            v.releaseDecay = quarter ? (decay * decay) * (decay * decay) : decay * decay;
            v.relLeft = relLow;
            // The vibrato LFO runs on (as on the full-rate path) so a mod
            // wheel raised later finds it where it would be.
            if (vibStep != 0.0f && vibCents > 0.0f) AdvanceLfo(vibPhase, vibDelay, vibStep, stretchFrames);
            const float slope = v.decaySlope;
            const uint32_t left = v.left, leftLow = left / f;
            if (v.stage == kDecay) {
                v.decaySlope = quarter ? (slope * slope) * (slope * slope) : slope * slope;
                v.left = leftLow;
            }
            const uint32_t n = stretchFrames / f;
            bool aheadDone = false;
            h.ahead = 2u;
            h.aheadDone = &aheadDone;
            const uint32_t got = RunShrunk(v, h, n, f, &shrunkCount);
            // The upsampler needs the two low-rate samples past the block to
            // end the block where the next one starts; a throwaway copy of the
            // voice renders them (without them the edge clicks once a block),
            // from the same sample copy the next block reads.  Mostly the run
            // above had them left over in its last chunk.
            if (v.stage != kDone && !aheadDone) {
                Voice t = v;
                Twin t2 = pair;
                RunArgs ahead = h;
                ahead.ahead = 0u;
                ahead.twin = tw ? &t2 : nullptr;
                ahead.outL += n;
                ahead.outR += n;
                RunShrunk(t, ahead, 2u, f);
            }
            v.step = step;
            v.releaseDecay = decay;
            v.decaySlope = slope;
            if (v.stage == kDecay) v.left = left - f * (leftLow - v.left);
            if (rel != UINT32_MAX && v.stage != kDone) v.relLeft = rel - f * (relLow - v.relLeft);
            counted += uint64_t(got) * halves;
            ++segs;
            ++(quarter ? quarterCount : halfCount);
            if (v.stage == kDone) return false;
            v.level = Loud(v.gain, v.gainL, v.gainR, pair, st.mixL, st.mixR);
            return true;
        }
        if (v.lowFilter != UINT32_MAX && (v.lowFilter >> kRateShift)) MoveFilter(v, tw, 0u);
        RunArgs a;
        a.samples = Samples(v);
        a.hilbert = r ? fonts.hilbert : nullptr;
        a.rot = r;
        a.twin = tw;
        a.floor = floorGain;
        a.mute = muted;
        float* L = busL ? busL[c] : outL;
        float* R = busR ? busR[c] : outR;
        const bool vib = vibStep != 0.0f && vibCents > 0.0f;
        bool released = release == kNone;
        uint32_t cursor = start;
        const uint32_t frames = stretchFrames;
        const uint32_t stop = end < frames ? end : frames;
        float ratio = Ratio(st, v.bendScale);
        uint32_t window = 0u;
        while (true) {
            if (!released && cursor >= release) {
                StartRelease(v, fast, fastReleaseFrames, fastReleaseDecay);
                released = true;
                if (m && m->releasedAt == kNone) m->releasedAt = (std::max)(1u, m->age);
            }
            bool changed = false;
            while (op < list.size() && list[op].frame <= cursor && cursor < stop) {
                st = list[op++].state;
                changed = true;
            }
            if (changed) { ratio = Ratio(st, v.bendScale); v.step = v.baseStep * ratio * swoop; window = 0u; }
            if (cursor >= stop) break;
            uint32_t next = stop;
            if (!released && release < next) next = release;
            if (op < list.size() && list[op].frame < next) next = list[op].frame;
            if (m && m->Filters()) {
                const uint32_t in = uint32_t(framesDone + cursor) & (kFilterGrid - 1u);
                MoveCutoff(v, *m, m->age > in ? m->age - in : 0u);
                // Runs on to the step that really moves it, but no further than
                // four: at large blocks longer runs came out slower.
                next = (std::min)(next, cursor + (4u * kFilterGrid - in));
                uint32_t step = cursor + (kFilterGrid - in);
                while (step < next && m->CutoffAt(m->age + (step - cursor)) == m->cutoffNow) step += kFilterGrid;
                next = (std::min)(next, step);
            }
            if (m && m->Moves()) {
                const uint32_t grid = m->Grid(), at = m->age & ~(grid - 1u);
                const float lfo = m->Lfo(at);
                swoop = std::exp2((m->Envelope(at) * m->envCents + lfo * m->lfoCents) / 1200.0f);
                tremolo = std::exp2(lfo * m->lfoOctaves);
                v.step = v.baseStep * ratio * swoop;
                window = 0u;
                if (cursor + (at + grid - m->age) < next) next = cursor + (at + grid - m->age);
            }
            // Vibrato steps the pitch once per 64-frame window while the
            // channel's depth is up; the LFO runs on either way.
            if (vib && st.depth > 0.0f) {
                if (window == 0u) {
                    window = kVibratoWindow;
                    v.step = VibratoStep(v.baseStep * ratio * swoop, st.depth * vibCents, vibPhase, vibDelay);
                }
                if (cursor + window < next) next = cursor + window;
            } else if (window != 0u) {
                window = 0u;
                v.step = v.baseStep * ratio * swoop;
            }
            a.outL = L + cursor;
            a.outR = R + cursor;
            mix(a);
            const uint32_t want = next - cursor;
            const uint32_t got = run(v, a, want);
            counted += uint64_t(got) * halves;
            ++segs;
            if (vib) {
                AdvanceLfo(vibPhase, vibDelay, vibStep, want);
                window -= want < window ? want : window;
            }
            if (m) m->age += want;
            if (v.stage == kDone) return false;
            (void)got;
            cursor = next;
        }
        if (m && m->Over()) v.step = v.baseStep * ratio;
        v.level = Loud(v.gain, v.gainL, v.gainR, pair, st.mixL, st.mixR);
        if (end >= frames) return true;
        // A ghost past its end frame: fade out (or stop on a kill).
        if (kill || fadeLeft == 0u) return false;
        const uint32_t n = (std::min)(fadeLeft, frames - stop);
        alignas(64) float l[kGhostFadeFrames]{}, right[kGhostFadeFrames]{};
        a.outL = l;
        a.outR = right;
        mix(a);
        const uint32_t got = run(v, a, n);
        for (uint32_t k = 0u; k < n; ++k) {
            const float fade = float(int32_t(fadeLeft - k)) * (1.0f / float(kGhostFadeFrames));
            L[stop + k] += l[k] * fade;
            R[stop + k] += right[k] * fade;
        }
        return got == n && v.stage != kDone && fadeLeft > n;
    }

    std::atomic<uint64_t> voiceSamples{0u}, segments{0u};
    static inline thread_local uint64_t counted = 0u, segs = 0u, halfCount = 0u, quarterCount = 0u, shrunkCount = 0u;
    static inline thread_local float* halfL = nullptr;
    static inline thread_local float* halfR = nullptr;
    static inline thread_local float* quarterL = nullptr;
    static inline thread_local float* quarterR = nullptr;
    static inline thread_local std::vector<float> halfStore;
    std::atomic<uint64_t> halfVoiceBlocks{0u}, quarterVoiceBlocks{0u}, shrunkVoiceBlocks{0u};
    std::atomic<uint32_t> releasing{0u}, held{0u};   // this block's voices, for diagnostics
    void RenderJob(uint32_t job, float* outL, float* outR, float* const* busL, float* const* busR) {
        counted = segs = halfCount = quarterCount = shrunkCount = 0u;
        const uint32_t half = stretchFrames / 2u, quarter = stretchFrames / 4u;
        halfL = halfR = quarterL = quarterR = nullptr;
        if (performance && lowRateMax > 0.0f && !busL) {
            const size_t need = size_t(half) * 2u + size_t(quarter) * 2u + 32u;
            if (halfStore.size() < need) halfStore.resize(need);
            std::fill(halfStore.begin(), halfStore.begin() + need, 0.0f);
            halfL = halfStore.data();
            halfR = halfL + half + 8u;
            if (cfg.quarterRateTails) {
                quarterL = halfR + half + 8u;
                quarterR = quarterL + quarter + 8u;
            }
        }
        const size_t first = size_t(job) * kJobVoices;
        const size_t last = (std::min)(items.size(), first + kJobVoices);
        std::vector<uint32_t>& gone = retired[job];
        gone.clear();
        uint32_t nReleasing = 0u, nHeld = 0u, nFollowing = 0u;
        const bool share = Shares();
        const bool filters = !share || Share(items.data() + first, uint32_t(last - first), busL != nullptr);
        const bool riding = filters && filterRows && !busL && rot.empty();
        if (riding) RenderRows(items.data() + first, uint32_t(last - first), share, outL, outR);
        for (size_t i = first; i < last; ++i) {
            const uint32_t item = items[i];
            if (item & 0x80000000u) {
                Ghost& g = ghosts[item & 0x7fffffffu];
                VoiceRotationState* r = g.rotation != kNone ? &rot[g.rotation] : nullptr;
                const bool alive = RenderItem(g.v, g.twin, g.copies, g.startFrame, g.startOrdinal, g.releaseFrame,
                                              g.fastRelease, g.endFrame, g.fadeLeft, g.kill, g.vibPhase,
                                              g.vibDelay, g.vibCents, g.vibStep, g.mod != kNone ? &ghostMods[g.mod] : nullptr,
                                              r, false, nullptr, outL, outR,
                                              busL, busR);
                if (!alive) g.fadeLeft = 0u, g.kill = true;
                continue;
            }
            const uint32_t s = item;
            VoiceWarm& w = warm[s];
            const bool touched = w.stamp == block;
            // (The release starts from the level it stood at, so the age may
            // have stood still too.)
            if (w.still && touched && w.releaseFrame != kNone) { w.still = false; w.mod = true; }
            VoiceRotationState* r = rot.empty() ? nullptr : &rot[s];
            const uint64_t pos0 = hot[s].pos;
            const size_t k = i - first, lead = share ? sharing.lead[k] : k;
            const Mix* const shared = share && sharing.leads[k] ? &sharing.mix[k] : nullptr;
            const bool alive = lead != k ? Follow(s, items[first + lead], sharing.ratio[k])
                             : riding && rows.state[k] ? rows.state[k] == RowBatch::kAlive
                             : RenderItem(hot[s], w.twin, w.copies, touched ? w.startFrame : 0u,
                                          touched ? w.startOrdinal : 0u, touched ? w.releaseFrame : kNone,
                                          touched && w.fastRelease, kNone, 0u, false, w.vibPhase, w.vibDelay,
                                          w.vibCents, w.vibStep, w.mod ? &mods[s] : nullptr, r, touched && w.mute, shared,
                                          outL, outR, busL, busR);
            if (!alive) { gone.push_back(s); continue; }
            if (w.mod && (mods[s].Over() || mods[s].Still())) {
                w.mod = false;
                w.still = mods[s].Still();
                if (mods[s].Filters()) hot[s].lowFilter = w.still ? mods[s].lowStill : mods[s].lowOver;
            }
            nFollowing += lead != k;
            // Past its onset once the sample has played kHeldOnsetFrames or
            // wrapped at its loop (the position alone falls back on a wrap).
            if ((hot[s].pos >> 32) >= kHeldOnsetFrames || hot[s].pos < pos0) hot[s].flags |= kPastOnset;
            const Voice& v = hot[s];
            rank[s] = Rank(v);
            const uint32_t voices = Units(s);
            if (v.stage == kRelease) nReleasing += voices;
            if (v.flags & (kHeldSustain | kHeldSostenuto)) nHeld += voices;
        }
        releasing += nReleasing;
        held += nHeld;
        following += nFollowing;
        if (halfL && halfCount) Upsample<2u>(halfL, half, outL), Upsample<2u>(halfR, half, outR);
        if (quarterL && quarterCount) Upsample<4u>(quarterL, quarter, outL), Upsample<4u>(quarterR, quarter, outR);
        halfVoiceBlocks += halfCount;
        quarterVoiceBlocks += quarterCount;
        shrunkVoiceBlocks += shrunkCount;
        voiceSamples += counted;
        segments += segs;
    }

    // Filtered voices that nothing happens to in the block are filtered sixteen
    // rows at a time (Kernel.inl), a stereo pair as two rows: each voice first
    // writes its plain samples and its gains, a window at a time, then the rows
    // are filtered together and mixed.  A voice whose pitch and level move
    // (Modulation) writes them in the pieces of its own grid; one whose filter
    // moves gets new coefficients on the core's grid.
    static constexpr uint32_t kRowWindow = 512u, kRowStride = kRowWindow + 16u;   // (a chunk may write past the end)
    struct RowBatch {
        enum : uint8_t { kNotTaken, kAlive, kFinished };
        std::vector<uint8_t> state;    // per job item
        std::vector<float> store;      // samples and gains of every row, and a row of zeros
        uint32_t item[kFilterRows], row[kFilterRows];
        uint32_t items, used;
        RowBatch() : items(0u), used(0u) {}   // (GCC 7 refuses initializers on the members here)
        float* X(uint32_t r) { return store.data() + size_t(r) * kRowStride; }
        float* G(uint32_t r) { return store.data() + size_t(kFilterRows + r) * kRowStride; }
        const float* Zero() const { return store.data() + size_t(2 * kFilterRows) * kRowStride; }
    };
    static inline thread_local RowBatch rows;
    FilterRowsFn filterRows = nullptr;   // null: every voice renders for itself
    std::atomic<uint64_t> rowVoiceBlocks{0u};

    // Writes `len` frames of a voice to its rows (a.rawX, a.rawG).
    void Feed(Voice& v, Modulation* m, float ratio, RunArgs a, uint32_t len) {
        const auto write = [&](uint32_t want) {
            const uint32_t got = v.stage == kDone ? 0u : run(v, a, want);
            counted += uint64_t(got) * (a.twin ? 2u : 1u);
            if (got < want) {
                std::fill(a.rawG + got, a.rawG + want, 0.0f);
                std::fill(a.rawX[0] + got, a.rawX[0] + want, 0.0f);
                if (a.twin) std::fill(a.rawX[1] + got, a.rawX[1] + want, 0.0f);
            }
            return got;
        };
        if (!m || !m->Moves()) {
            write(len);
            if (m) m->age += len;
            return;
        }
        const uint32_t grid = m->Grid();
        while (len) {
            const uint32_t at = m->age & ~(grid - 1u), want = (std::min)(at + grid - m->age, len);
            const float lfo = m->Lfo(at), tremolo = std::exp2(lfo * m->lfoOctaves);
            v.step = v.baseStep * ratio * std::exp2((m->Envelope(at) * m->envCents + lfo * m->lfoCents) / 1200.0f);
            const uint32_t got = write(want);
            if (tremolo != 1.0f) for (uint32_t i = 0u; i < got; ++i) a.rawG[i] *= tremolo;
            m->age += want;
            len -= want;
            a.rawG += want;
            a.rawX[0] += want;
            if (a.twin) a.rawX[1] += want;
        }
    }
    void FlushRows(const uint32_t* list, bool share, float* outL, float* outR) {
        RowBatch& b = rows;
        FilterRow row[kFilterRows];
        for (FilterRow& r : row) r = {b.Zero(), b.Zero(), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        RunArgs args[kFilterRows];
        uint64_t began[kFilterRows];
        uint32_t age[kFilterRows];      // of a note whose filter moves, else kNone
        bool sweeps = false;
        for (uint32_t i = 0u; i < b.items; ++i) {
            const uint32_t k = b.item[i], at = b.row[i];
            Voice& v = hot[list[k]];
            VoiceWarm& w = warm[list[k]];
            Twin* const tw = w.twin ? &w.twin : nullptr;
            if (v.lowFilter != UINT32_MAX && (v.lowFilter >> kRateShift)) MoveFilter(v, tw, 0u);
            RunArgs& a = args[i];
            a.samples = Samples(v);
            a.floor = floorGain;
            a.twin = tw;
            (share && sharing.leads[k] ? sharing.mix[k] : MixOf(v, w.twin, chanStart[v.channel], w.copies)).To(a);
            a.rawG = b.G(at);
            a.rawX[0] = b.X(at);
            row[at] = {b.X(at), b.G(at), v.fa0, v.fb1, v.fb2, v.z1, v.z2, a.mixL, a.mixR};
            if (tw) {
                a.rawX[1] = b.X(at + 1u);
                row[at + 1u] = {b.X(at + 1u), b.G(at), v.fa0, v.fb1, v.fb2, tw->z1, tw->z2, a.twinL, a.twinR};
            }
            began[i] = v.pos;
            age[i] = w.mod && mods[list[k]].Filters() ? mods[list[k]].age : kNone;
            sweeps |= age[i] != kNone;
            v.flags &= uint8_t(~kFilter);   // the run writes plain samples
            if (w.vibStep != 0.0f && w.vibCents > 0.0f) AdvanceLfo(w.vibPhase, w.vibDelay, w.vibStep, stretchFrames);
        }
        for (uint32_t from = 0u; from < stretchFrames; from += kRowWindow) {
            const uint32_t len = (std::min)(kRowWindow, stretchFrames - from);
            for (uint32_t i = 0u; i < b.items; ++i) {
                const uint32_t s = list[b.item[i]];
                Voice& v = hot[s];
                Feed(v, warm[s].mod ? &mods[s] : nullptr, Ratio(chanStart[v.channel], v.bendScale), args[i], len);
            }
            if (!sweeps) { filterRows(row, len, outL + from, outR + from); continue; }
            // Low-passes that move take their steps together (kFilterGrid); the
            // rows stop only where one of them really moves.
            uint32_t done = 0u;
            const auto filter = [&](uint32_t to) {
                if (to == done) return;
                filterRows(row, to - done, outL + from + done, outR + from + done);
                for (FilterRow& r : row) { r.x += to - done; r.g += to - done; }
                done = to;
            };
            for (uint32_t at = 0u; at < len;) {
                const uint32_t in = uint32_t(framesDone + from + at) & (kFilterGrid - 1u);
                for (uint32_t i = 0u; i < b.items; ++i) {
                    if (age[i] == kNone) continue;
                    const uint32_t s = list[b.item[i]], now = age[i] + from + at;
                    Voice& v = hot[s];
                    if (!MoveCutoff(v, mods[s], now > in ? now - in : 0u)) continue;
                    filter(at);
                    for (uint32_t r = b.row[i]; r < b.row[i] + (args[i].twin ? 2u : 1u); ++r) { row[r].a0 = v.fa0; row[r].b1 = v.fb1; row[r].b2 = v.fb2; }
                }
                at = (std::min)(len, at + kFilterGrid - in);
            }
            filter(len);
            for (FilterRow& r : row) { r.x -= len; r.g -= len; }
        }
        for (uint32_t i = 0u; i < b.items; ++i) {
            const uint32_t s = list[b.item[i]], at = b.row[i];
            Voice& v = hot[s];
            VoiceWarm& w = warm[s];
            v.flags |= kFilter;
            v.z1 = row[at].z1; v.z2 = row[at].z2;
            if (w.twin) { w.twin.z1 = row[at + 1u].z1; w.twin.z2 = row[at + 1u].z2; }
            const ChanState& st = chanStart[v.channel];
            if (w.mod && mods[s].Over()) v.step = v.baseStep * Ratio(st, v.bendScale);
            if (v.pos < began[i]) v.flags |= kPastOnset;   // wrapped at its loop (RenderJob sees only the new position)
            v.level = Loud(v.gain, v.gainL, v.gainR, w.twin, st.mixL, st.mixR);
            b.state[b.item[i]] = v.stage == kDone ? RowBatch::kFinished : RowBatch::kAlive;
        }
        segs += b.items;
        rowVoiceBlocks += b.items;
        b.items = b.used = 0u;
    }
    void RenderRows(const uint32_t* list, uint32_t n, bool share, float* outL, float* outR) {
        RowBatch& b = rows;
        b.store.resize(size_t(2 * kFilterRows + 1) * kRowStride);
        b.state.assign(n, RowBatch::kNotTaken);
        for (uint32_t k = 0u; k < n; ++k) {
            const uint32_t s = list[k];
            if ((s & 0x80000000u) || (share && sharing.lead[k] != k)) continue;
            const Voice& v = hot[s];
            const VoiceWarm& w = warm[s];
            const ChanState& st = chanStart[v.channel];
            if (!(v.flags & kFilter) || w.stamp == block || !ops[v.channel].empty() ||
                (w.vibStep != 0.0f && w.vibCents > 0.0f && st.depth > 0.0f) ||
                (!w.mod && LowRate(v, st, w.vibCents, w.vibStep) != 0u))
                continue;
            const uint32_t need = w.twin ? 2u : 1u;
            if (b.used + need > uint32_t(kFilterRows)) FlushRows(list, share, outL, outR);
            b.item[b.items] = k;
            b.row[b.items++] = b.used;
            b.used += need;
        }
        if (b.items) FlushRows(list, share, outL, outR);
    }

    static void JobThunk(uint32_t job, float* l, float* r, float* const* bl, float* const* br, void* user) {
        static_cast<Impl*>(user)->RenderJob(job, l, r, bl, br);
    }

    // Plans and renders one stretch of `frames` frames (no Reset inside).
    void Stretch(const RenderEvent* ev, uint32_t n, uint32_t base, float* L, float* R,
                 uint32_t frames, float* const* busL, float* const* busR) {
        const auto stretchBegan = std::chrono::steady_clock::now();
        ++block;
        if (block == 0u) { for (VoiceWarm& w : warm) w.stamp = 0u; block = 1u; }
        stretchFrames = frames;
        candidatesBuilt = false;
        fresh = active.size();
        for (uint8_t c = 0; c < kChannelCount; ++c) { chanStart[c] = chan[c]; ops[c].clear(); }

        // Load management at block start: decimation mutes the quietest
        // carried voices; a voice budget below the pool sheds the quietest,
        // and so does a voice limit lowered under the voices playing.
        const uint32_t step = decimation ? ComputeDecimationStep(Voices()) : 1u;
        const uint32_t voiceBudget = VoiceLimit();
        if (step > 1u || Voices() > voiceBudget) {
            BuildCandidates();
            if (Voices() > voiceBudget) {
                const size_t shed = Voices() - voiceBudget;
                for (size_t i = 0u; i < shed;) {
                    const uint32_t s = Pop(kQueues, kNone, [](uint32_t) { return true; });
                    if (s == kNone) break;
                    i += Units(s);
                    Release(s, 0u, true);
                }
            }
            if (step > 1u) {
                const size_t muted = candidates.size() - candidates.size() / step;
                for (size_t i = 0u; i < muted; ++i) {
                    const uint32_t s = Pop(kQueues, kNone, [](uint32_t) { return true; });
                    if (s == kNone) break;
                    Touch(s);
                    warm[s].mute = true;
                }
            }
        }

        for (uint32_t i = 0u; i < n; ++i) {
            const uint32_t f = ev[i].frameOffset > base ? ev[i].frameOffset - base : 0u;
            Dispatch(ev[i], f < frames ? f : frames - 1u, i + 1u);
        }

        // Render.
        const auto planned = std::chrono::steady_clock::now();
        stats.planSeconds += std::chrono::duration<double>(planned - stretchBegan).count();
        Compact();
        Gather();
        items.clear();
        items.insert(items.end(), active.begin(), active.end());
        for (uint32_t g = 0u; g < ghosts.size(); ++g) items.push_back(g | 0x80000000u);
        work += uint64_t(items.size()) * (frames + kSliceSetupFrames);
        uint32_t jobs = uint32_t((items.size() + kJobVoices - 1u) / kJobVoices);
        if (retired.size() < (std::max)(jobs, 1u)) retired.resize((std::max)(jobs, 1u));
        releasing = 0u;
        held = 0u;
        following = 0u;
        if (gpu) {
            jobs = GpuRender(L, R, busL, busR);
        } else if (jobs) {
            workers.Run(jobs, frames, &JobThunk, this, L, R, busL, busR);
        }

        const auto rendered = std::chrono::steady_clock::now();
        stats.renderSeconds += std::chrono::duration<double>(rendered - planned).count();
        // Post: retire, drop finished ghosts, carry fades on.
        for (uint32_t j = 0u; j < jobs; ++j)
            for (uint32_t s : retired[j]) Free(s);
        Compact();
        size_t keep = 0u;
        uint32_t keepMods = 0u;
        for (size_t i = 0u; i < ghosts.size(); ++i) {
            Ghost& g = ghosts[i];
            if (g.kill || g.fadeLeft == 0u) continue;
            if (g.endFrame < frames) {
                const uint32_t used = frames - g.endFrame;
                if (used >= g.fadeLeft) continue;
                g.fadeLeft -= used;
            }
            g.startFrame = 0u;
            g.startOrdinal = 0u;
            g.releaseFrame = kNone;   // applied during the render
            g.endFrame = 0u;
            g.gpuSrc = GI_GHOST | uint32_t(i);
            if (g.mod != kNone) { ghostMods[keepMods] = ghostMods[g.mod]; g.mod = keepMods++; }
            ghosts[keep++] = g;
        }
        ghosts.resize(keep);
        ghostMods.resize(keepMods);
        gpuPrevGhosts = uint32_t(keep);
        for (uint8_t c = 0; c < kChannelCount; ++c) chan[c] = Snapshot(c);
        framesDone += frames;
        stats.active = Voices();
        stats.pairs = pairs;
        stats.rendered = uint32_t(active.size()) - following;
        stats.ghosts = uint32_t(ghosts.size());
        stats.mixed = step > 1u ? stats.active / step : stats.active;
        stats.postSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - rendered).count();
    }

    // Renders the stretch's voices and ghosts on the GPU: one input buffer
    // (GpuLayout.h), one submit, then the mix and each item's stage and level.
    // Returns how many retire lists the read-back filled.
    std::vector<uint32_t> gpuExt;     // the GPU's items in order: extended records, then plain slots
    std::vector<uint32_t> gpuCounts;  // releasing, held per read-back job
    const uint32_t* gpuBack = nullptr;
    static constexpr uint32_t kBackItems = 8192u;   // items per read-back job
    uint32_t GpuRender(float* L, float* R, float* const* busL, float* const* busR) {
        const uint32_t frames = stretchFrames;
        retired[0].clear();
        // Items: those with events this block (and every ghost) get a record.
        gpuExt.clear();
        uint32_t nPlain = 0u, nUploads = uint32_t(gpuPatches.size());
        for (uint32_t s : active) {
            if (warm[s].stamp == block) {
                gpuExt.push_back(s);
                if (warm[s].startOrdinal != 0u) ++nUploads;
            } else {
                ++nPlain;
            }
        }
        for (uint32_t g = 0u; g < ghosts.size(); ++g) {
            gpuExt.push_back(g | GI_GHOST);
            if (ghosts[g].gpuSrc == kNone) ++nUploads;
        }
        size_t nOps = 0u;
        for (const std::vector<Op>& o : ops) nOps += o.size();
        GpuPush p;
        p.frames = frames;
        p.nExt = uint32_t(gpuExt.size());
        p.nItems = p.nExt + nPlain;
        p.nGhosts = uint32_t(ghosts.size());
        p.nUploads = nUploads;
        p.planes = busL ? 2u * kChannelCount : 2u;
        p.oPlain = p.nExt * GI_EXT_WORDS;
        p.oGhost = p.oPlain + nPlain;
        p.oUpload = p.oGhost + p.nGhosts;
        p.oChan = p.oUpload + nUploads * GI_UPLOAD_WORDS;
        p.oOps = p.oChan + kChannelCount * GI_CHAN_WORDS + kChannelCount + 1u;
        p.oRead = p.planes * frames;
        p.floorGain = floorGain;
        p.fastDecay = fastReleaseDecay;
        p.fastFrames = fastReleaseFrames;
        uint32_t* in = gpu->Input(size_t(p.oOps) + nOps * GI_OP_WORDS);
        if (!in) { GpuLost(); return 1u; }
        auto record = [&](uint32_t* to, const Voice& v, float vibCents, float vibStep, float vibPhase, uint32_t vibDelay) {
            std::memcpy(to, &v, sizeof(Voice));
            std::memcpy(to + GV_VIBCENTS, &vibCents, 4u);
            std::memcpy(to + GV_VIBSTEP, &vibStep, 4u);
            std::memcpy(to + GV_VIBPHASE, &vibPhase, 4u);
            to[GV_VIBDELAY] = vibDelay;
        };
        uint32_t* up = in + p.oUpload;
        for (uint32_t i = 0u; i < p.nExt; ++i) {
            uint32_t* r = in + size_t(i) * GI_EXT_WORDS;
            const uint32_t item = gpuExt[i];
            if (item & GI_GHOST) {
                const Ghost& g = ghosts[item & ~GI_GHOST];
                const uint32_t rec[GI_EXT_WORDS] = {item, g.startFrame, g.startOrdinal, g.releaseFrame, g.endFrame,
                                                    g.fadeLeft, (g.fastRelease ? GI_FAST : 0u) | (g.kill ? GI_KILL : 0u), 0u};
                std::memcpy(r, rec, sizeof(rec));
            } else {
                const uint32_t rec[GI_EXT_WORDS] = {item, warm[item].startFrame, warm[item].startOrdinal, warm[item].releaseFrame, kNone,
                                                    0u, (warm[item].fastRelease ? GI_FAST : 0u) | (warm[item].mute ? GI_MUTE : 0u), 0u};
                std::memcpy(r, rec, sizeof(rec));
                if (warm[item].startOrdinal != 0u) {   // launched this block: the whole record goes up
                    const VoiceWarm& c = warm[item];
                    up[0] = item;
                    record(up + 1, hot[item], c.vibCents, c.vibStep, c.vibPhase, c.vibDelay);
                    up += GI_UPLOAD_WORDS;
                }
            }
        }
        for (uint32_t s : gpuPatches) {
            up[0] = (activePos[s] != kNone && !(warm[s].stamp == block && warm[s].startOrdinal != 0u)) ? (s | GI_PATCH) : kNone;
            record(up + 1, hot[s], 0.0f, 0.0f, 0.0f, 0u);
            up += GI_UPLOAD_WORDS;
        }
        gpuPatches.clear();
        uint32_t* plain = in + p.oPlain;
        for (uint32_t s : active)
            if (warm[s].stamp != block) { *plain++ = s; gpuExt.push_back(s); }
        for (uint32_t g = 0u; g < p.nGhosts; ++g) {
            const Ghost& gh = ghosts[g];
            if (gh.gpuSrc != kNone) { in[p.oGhost + g] = gh.gpuSrc; continue; }
            in[p.oGhost + g] = GI_INLINE | uint32_t((up - (in + p.oUpload)) / GI_UPLOAD_WORDS);
            up[0] = kNone;
            record(up + 1, gh.v, gh.vibCents, gh.vibStep, gh.vibPhase, gh.vibDelay);
            up += GI_UPLOAD_WORDS;
        }
        std::memcpy(in + p.oChan, chanStart, sizeof(chanStart));
        uint32_t* opStart = in + p.oChan + kChannelCount * GI_CHAN_WORDS;
        uint32_t* o = in + p.oOps;
        uint32_t at = 0u;
        for (uint32_t c = 0u; c < kChannelCount; ++c) {
            opStart[c] = at;
            if (!ops[c].empty()) std::memcpy(o + size_t(at) * GI_OP_WORDS, ops[c].data(), ops[c].size() * sizeof(Op));
            at += uint32_t(ops[c].size());
        }
        opStart[kChannelCount] = at;
        const auto t0 = std::chrono::steady_clock::now();
        if (!gpu->Run(p, uint32_t(hot.size()), gpuPrevGhosts)) { GpuLost(); return 1u; }
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() * cfg.sampleRate > frames)
            ++stats.gpuLate;

        const uint32_t* out = gpu->Output();
        const float* mix = reinterpret_cast<const float*>(out);
        if (busL) {
            for (uint32_t c = 0u; c < kChannelCount; ++c)
                for (uint32_t i = 0u; i < frames; ++i) {
                    busL[c][i] += mix[(2u * c) * frames + i];
                    busR[c][i] += mix[(2u * c + 1u) * frames + i];
                }
        } else {
            for (uint32_t i = 0u; i < frames; ++i) { L[i] += mix[i]; R[i] += mix[frames + i]; }
        }
        // Read-back: each voice's level and stage, the steal ranks, retirements
        // (one list per job, freed in job order: the same order as one pass).
        gpuBack = out + p.oRead;
        const uint32_t jobs = (std::max)(1u, (p.nItems + kBackItems - 1u) / kBackItems);
        if (retired.size() < jobs) retired.resize(jobs);
        gpuCounts.assign(2u * size_t(jobs), 0u);
        if (jobs > 1u && threads > 1u) {
            workers.Run(jobs, frames, &GpuBackThunk, this, nullptr, nullptr, nullptr, nullptr);
        } else {
            for (uint32_t j = 0u; j < jobs; ++j) GpuBack(j);
        }
        for (uint32_t j = 0u; j < jobs; ++j) { releasing += gpuCounts[2u * j]; held += gpuCounts[2u * j + 1u]; }
        voiceSamples += uint64_t(p.nItems) * frames;   // what the GPU had to walk
        segments += p.nItems;
        return jobs;
    }
    void GpuBack(uint32_t job) {
        std::vector<uint32_t>& gone = retired[job];
        gone.clear();
        const uint32_t end = (std::min)(uint32_t(gpuExt.size()), (job + 1u) * kBackItems);
        uint32_t nReleasing = 0u, nHeld = 0u;
        for (uint32_t i = job * kBackItems; i < end; ++i) {
            const uint32_t item = gpuExt[i];
            const uint32_t* r = gpuBack + size_t(i) * GO_WORDS;
            const bool alive = (r[1] & 256u) != 0u;
            if (item & GI_GHOST) {
                if (!alive) { Ghost& g = ghosts[item & ~GI_GHOST]; g.fadeLeft = 0u; g.kill = true; }
                continue;
            }
            if (!alive) { gone.push_back(item); continue; }
            Voice& v = hot[item];
            std::memcpy(&v.level, r, 4u);
            v.stage = uint8_t(r[1] & 255u);
            rank[item] = Rank(v);
            nReleasing += v.stage == kRelease;
            nHeld += (v.flags & (kHeldSustain | kHeldSostenuto)) != 0u;
        }
        gpuCounts[2u * job] = nReleasing;
        gpuCounts[2u * job + 1u] = nHeld;
    }
    static void GpuBackThunk(uint32_t job, float*, float*, float* const*, float* const*, void* user) {
        static_cast<Impl*>(user)->GpuBack(job);
    }

    // The device is gone: its voices go with it, and the core goes on on the
    // CPU from silence.
    void GpuLost() {
        gpu.reset();
        gpuError = "the GPU stopped responding; its voices were dropped";
        for (size_t i = active.size(); i-- > 0u;) if (Live(i)) Free(active[i]);
        Compact();
        ghosts.clear();
        retired[0].clear();
    }

    void ResetAll() {
        for (size_t i = active.size(); i-- > 0u;) if (Live(i)) Free(active[i]);
        Compact();
        ghosts.clear();
        merges.clear();
        masterVolume = 1.0f;
        ResetChannels();
        playIndex = 1u;
        ++stats.resets;
    }

    // Every sounding voice becomes a ghost fading out from the block start.
    void FadeAll() {
        ++block;
        for (size_t i = 0u; i < active.size(); ++i)
            if (Live(i)) { Ghostify(active[i], 0u, false); Free(active[i]); }
        Compact();
    }
};

Core::Core() : impl_(new Impl) {}
Core::~Core() = default;

bool Core::Init(const CoreConfig& config, const CoreFonts& fonts) {
    Impl& m = *impl_;
    m.cfg = config;
    if (m.cfg.sampleRate == 0u) m.cfg.sampleRate = 48000u;
    if (m.cfg.maxFrames == 0u) m.cfg.maxFrames = 4096u;
    m.fonts = fonts;
    if (m.cfg.shrunkSamples) m.shrunk = SharedShrunk(fonts.samples, fonts.frames);
    m.live = config.live;
    m.floorGain = VoiceRetireThreshold();
    m.UseRate(m.cfg.sampleRate);
    RenderBackend b = config.backend;
#if defined(__aarch64__) || defined(__arm__)
    if (b != RenderBackend::Scalar) b = CpuHasNeon() ? RenderBackend::NEON : RenderBackend::Scalar;
    m.run = b == RenderBackend::NEON ? NeonRun() : ScalarRun();
    m.filterRows = m.cfg.filterRows && b == RenderBackend::NEON ? NeonFilterRows() : nullptr;
    m.backendName = b == RenderBackend::NEON ? "neon" : "scalar";
#else
    // Auto (AVX512 doubles as auto in the configs) takes the widest the CPU
    // has; env SVMS_V4_AVX512=0 keeps AVX-512 off to compare against AVX2.
    const bool avx2 = CpuHasAvx2();
    const char* no512 = std::getenv("SVMS_V4_AVX512");
    const bool avx512 = CpuHasAvx512() && !(no512 && no512[0] == '0');
    if (b == RenderBackend::Auto || b == RenderBackend::AVX512 || b > RenderBackend::AVX2)
        b = avx512 ? RenderBackend::AVX512 : avx2 ? RenderBackend::AVX2 : RenderBackend::SSE2;
    if (b == RenderBackend::AVX2 && !avx2) b = RenderBackend::SSE2;
#if !(defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__))
    b = RenderBackend::Scalar;
#endif
    m.run = b == RenderBackend::AVX512 ? Avx512Run() : b == RenderBackend::AVX2 ? Avx2Run()
          : b == RenderBackend::SSE2 ? Sse2Run() : ScalarRun();
    m.filterRows = !m.cfg.filterRows ? nullptr : b == RenderBackend::AVX512 ? Avx512FilterRows()
                 : b == RenderBackend::AVX2 ? Avx2FilterRows() : b == RenderBackend::SSE2 ? Sse2FilterRows() : nullptr;
    m.backendName = b == RenderBackend::AVX512 ? "avx512" : b == RenderBackend::AVX2 ? "avx2"
                  : b == RenderBackend::SSE2 ? "sse2" : "scalar";
#endif
    m.cfg.backend = b;
    if (m.cfg.gpu) {
        if (m.cfg.rotationMode != 0u) {
            m.gpuError = "phase rotation renders on the CPU";
        } else {
            m.gpu = Gpu::Create(m.cfg.gpuDevice, m.gpuError);
            if (m.gpu && !m.gpu->SetSamples(fonts.samples, fonts.frames)) {
                m.gpu.reset();
                m.gpuError = "the sample store does not fit on the GPU";
            }
            // The GPU reads the plain store; unrolled loops only help the CPU kernels.
            if (m.gpu) m.cfg.unrollLoops = false;
        }
    }
    if (!m.Allocate((std::min)(m.cfg.maxVoices, (std::max)(1u, config.initialVoices)))) return false;
    m.ResetChannels();
    BuildVelocityTable(m.channels, m.live, m.velGain);
    m.cap.SetPercent(config.renderCapPercent);
    m.decimation = config.decimation;
    m.performance = config.performance;
    m.retired.resize(1u);
    uint32_t threads = config.renderThreads;
    if (threads == 0u) threads = (std::min)(16u, (std::max)(1u, std::thread::hardware_concurrency()));
    m.threads = threads;
    if (!m.workers.Start(threads, m.cfg.maxFrames, m.cfg.workerStart) && !m.workers.Start(1u, m.cfg.maxFrames)) return false;
    return true;
}

void Core::SetAdmit(NoteOnAdmit admit, void* user) { impl_->admit = admit; impl_->admitUser = user; }
void Core::ApplyLive(const RuntimeConfigSnapshot& live) { impl_->pendingLive = live; impl_->livePending = true; }
void Core::SetRenderCap(uint32_t percent) { impl_->pendingCap = percent; }
RenderCapGovernor& Core::RenderCapForTest() { return impl_->cap; }
void Core::SetDecimation(bool on) { impl_->pendingDecimation = on ? 1 : 0; }
void Core::SetPerformance(bool on) { impl_->pendingPerformance = on ? 1 : 0; }
void Core::SetFonts(const CoreFonts& fonts) {
    // The shrunk copies are built here, on the caller's thread (shared with the
    // other cores on the same store), so the swap at the next block only moves
    // them; without them the new font reads the full store.
    impl_->pendingShrunk = impl_->cfg.shrunkSamples ? SharedShrunk(fonts.samples, fonts.frames) : nullptr;
    impl_->pendingFonts = fonts;
    impl_->fontsPending = true;
}
void Core::SetSampleRate(uint32_t rate) { impl_->pendingRate = rate; }
void Core::Resize(uint32_t maxVoices) { impl_->pendingVoices = maxVoices; }
void Core::SetVoiceLimit(uint32_t maxVoices) { impl_->pendingLimit.store((std::max)(1u, maxVoices)); }

void Core::Render(const RenderEvent* events, uint32_t count, float* left, float* right,
                  uint32_t frames, float* const* busLeft, float* const* busRight) {
    Impl& m = *impl_;
    const auto began = std::chrono::steady_clock::now();
    frames = (std::min)(frames, m.cfg.maxFrames);
    std::memset(left, 0, sizeof(float) * frames);
    std::memset(right, 0, sizeof(float) * frames);
    if (busLeft && busRight)
        for (uint32_t c = 0u; c < kChannelCount; ++c) {
            std::memset(busLeft[c], 0, sizeof(float) * frames);
            std::memset(busRight[c], 0, sizeof(float) * frames);
        }
    if (m.livePending) {
        m.livePending = false;
        m.live = m.pendingLive;
        m.channels.SetMasterVolume(m.live.masterVolume * m.masterVolume);
        m.channels.RebuildCache(m.live, float(m.cfg.sampleRate));
        BuildVelocityTable(m.channels, m.live, m.velGain);
        for (uint8_t c = 0; c < kChannelCount; ++c) m.chan[c] = m.Snapshot(c);
    }
    if (m.pendingCap != UINT32_MAX) { m.cap.SetPercent(m.pendingCap); m.pendingCap = UINT32_MAX; }
    if (const uint32_t limit = m.pendingLimit.exchange(0u)) {
        m.cfg.maxVoices = limit;
        m.growCeiling = UINT32_MAX;   // a raised limit may try growing again
    }
    if (m.pendingDecimation >= 0) { m.decimation = m.pendingDecimation != 0; m.pendingDecimation = -1; }
    if (m.pendingPerformance >= 0) {
        m.performance = m.pendingPerformance != 0;
        m.pendingPerformance = -1;
        if (!m.performance) m.merges.clear();   // owed note-offs go back to their notes
    }
    const bool newRate = m.pendingRate != 0u && m.pendingRate != m.cfg.sampleRate;
    if (m.fontsPending || newRate || (m.pendingVoices != 0u && m.pendingVoices != m.cfg.maxVoices)) {
        // Sounding voices fade out over this block on the old store, pool and
        // rate; the block's events then play on the new ones.
        m.FadeAll();
        m.Stretch(nullptr, 0u, 0u, left, right, frames, busLeft, busRight);
        m.ghosts.clear();
        if (newRate) {
            m.UseRate(m.pendingRate);
            m.launched.clear();
            m.launchedLayers.clear();
            m.lowFilters.clear();
            m.lowFilterAt.clear();
            m.channels.RebuildCache(m.live, float(m.cfg.sampleRate));
            for (uint8_t c = 0; c < kChannelCount; ++c) m.chan[c] = m.Snapshot(c);
        }
        if (m.fontsPending) {
            m.fonts = m.pendingFonts;
            try { m.mods.assign(m.Modulates() ? m.hot.size() : 0u, Modulation{}); } catch (...) { m.mods.clear(); }
            m.launched.clear();
            m.launchedLayers.clear();
            m.unrolled.clear();
            m.brightness.clear();
            std::vector<int16_t>().swap(m.unroll);
            m.shrunk = std::move(m.pendingShrunk);
            for (auto& q : m.unrollShrunk) std::vector<int16_t>().swap(q);
            if (m.gpu && !m.gpu->SetSamples(m.fonts.samples, m.fonts.frames)) {
                m.GpuLost();
                m.gpuError = "the sample store does not fit on the GPU";
            }
        }
        if (m.pendingVoices != 0u && m.pendingVoices != m.cfg.maxVoices) {
            const uint32_t start = (std::max)(1u, m.cfg.initialVoices);
            if (m.Allocate((std::min)(m.pendingVoices, start))) m.cfg.maxVoices = m.pendingVoices;
            else m.Allocate((std::min)(m.cfg.maxVoices, start));
            m.growCeiling = UINT32_MAX;

        }
        m.fontsPending = false;
        for (uint8_t c = 0; c < kChannelCount; ++c) m.RefreshPreset(c);
    }
    m.pendingVoices = m.pendingRate = 0u;

    // Render cap: only the loudest note-ons within the block's budget start
    // (repeats of a key go first).  Once for the whole block: a storm renders
    // it in many slices below, and the budget is not theirs one by one.
    uint64_t offered = 0u, others = 0u, dropped = 0u;
    const double blockSeconds = double(frames) / m.cfg.sampleRate;
    if (m.cap.Percent() != 0u && count != 0u) {
        for (uint32_t i = 0u; i < count; ++i)
            ++(events[i].type == RenderEventType::NoteOn && events[i].data2 ? offered : others);
        const uint32_t budget = m.cap.BudgetFor(blockSeconds, others);
        if (offered > budget) {
            dropped = BulkAdmissionFilter(events, count, budget, m.filtered, true, true);
            m.stats.dropped += dropped;
            events = m.filtered.data();
            count = uint32_t(m.filtered.size());
        }
    }
    m.work = 0u;
    const uint64_t carried = m.active.size();
    const double plan0 = m.stats.planSeconds, render0 = m.stats.renderSeconds, all0 = plan0 + m.stats.renderSeconds + m.stats.postSeconds;

    // Room for this block's notes: each may start a voice per layer (two
    // covers stereo pairs; a larger stack steals until the next block grows).
    uint64_t launches = 0u, offs = 0u;
    for (uint32_t i = 0u; i < count; ++i)
        if (events[i].type == RenderEventType::NoteOn || events[i].type == RenderEventType::NoteReExcite)
            launches += events[i].count > 1u ? events[i].count : 1u;
        else if (events[i].type == RenderEventType::NoteOff) ++offs;   // may split a stack
        else if (events[i].type == RenderEventType::StaleNoteOffBatch) offs += events[i].data2;
    if (m.extra == 0u && launches == 0u) offs = 0u;
    if (launches + offs) m.Grow(m.active.size() + 2u * (launches + offs));

    // Split at resets, and where notes flood the voice limit: a voice launched
    // in a stretch cannot make room for later notes of the same stretch, so in
    // one long stretch the first notes would keep every slot until its end.
    uint32_t from = 0u, first = 0u, step = 0u;
    uint64_t started = 0u;
    for (uint32_t i = 0u; i <= count; ++i) {
        const bool end = i == count;
        const bool reset = !end && events[i].type == RenderEventType::Reset;
        uint32_t at = end ? frames : (std::min)(events[i].frameOffset, frames - 1u);
        if (!end && !reset) {
            const uint32_t before = step;
            step = at & ~(kFloodStep - 1u);
            const bool flood = step > before && step > from && started * kFloodShare >= m.VoiceLimit() &&
                               m.Voices() + 2u * started > m.VoiceLimit();
            if (flood) at = step;
            const uint32_t starts = events[i].type != RenderEventType::NoteOn || events[i].data2 == 0u ? 0u
                                    : (std::max)(1u, uint32_t(events[i].count));
            started = flood ? starts : started + starts;
            if (!flood) continue;
        }
        if (at > from) {
            float* bl[kChannelCount];
            float* br[kChannelCount];
            if (busLeft && busRight)
                for (uint32_t c = 0u; c < kChannelCount; ++c) { bl[c] = busLeft[c] + from; br[c] = busRight[c] + from; }
            m.Stretch(events + first, i - first, from, left + from, right + from,
                      at - from, busLeft ? bl : nullptr, busRight ? br : nullptr);
        }
        if (reset) { m.ResetAll(); started = 0u; }
        from = at;
        first = reset ? i + 1u : i;
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    // What starting the notes cost: the planning, and the rendering past one
    // piece per sounding voice.  In a storm the notes cut the block in slices
    // and leave stolen voices to fade; taking voices away would only make more
    // of both, so that part is the note budget's to bring down.
    const double voiceWork = double((std::max)(carried, uint64_t(m.active.size()))) * (frames + Core::Impl::kSliceSetupFrames);
    const double extra = double(m.work) > voiceWork ? 1.0 - voiceWork / double(m.work) : 0.0;
    const double starting = m.stats.planSeconds - plan0 + extra * (m.stats.renderSeconds - render0);
    const double all = m.stats.planSeconds + m.stats.renderSeconds + m.stats.postSeconds - all0;
    m.cap.Update(seconds, blockSeconds, offered, offered - dropped,
                 all > 0.0 ? starting / all : 1.0, m.Voices(), others);
}

CoreStats Core::Stats() const {
    CoreStats s = impl_->stats;
    s.voiceSamples = impl_->voiceSamples.load();
    s.halfRateBlocks = impl_->halfVoiceBlocks.load();
    s.rowBlocks = impl_->rowVoiceBlocks.load();
    s.quarterRateBlocks = impl_->quarterVoiceBlocks.load();
    s.shrunkBlocks = impl_->shrunkVoiceBlocks.load();
    s.segments = impl_->segments.load();
    s.releasing = impl_->releasing.load();
    s.held = impl_->held.load();
    s.capacity = uint32_t(impl_->hot.size());
    s.gpu = impl_->gpu != nullptr;
    return s;
}
const char* Core::BackendName() const { return impl_->gpu ? impl_->gpu->Name() : impl_->backendName; }
const char* Core::GpuError() const { return impl_->gpuError.c_str(); }
RenderBackend Core::Backend() const { return impl_->cfg.backend; }
uint32_t Core::Threads() const { return impl_->threads; }
uint8_t Core::Program(uint32_t channel) const {
    return channel < kChannelCount ? impl_->programs[channel].load(std::memory_order_relaxed) : 255u;
}

}  // namespace svms::core
