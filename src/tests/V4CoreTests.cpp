// Tests for the v4 core, on small SoundFonts built in memory.
#include "core/Core.h"
#include "core/Pool.h"
#include "render/RenderCap.h"
#include "core/Kernel.h"
#include "core/Launch.h"
#include "render/VoiceFilter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if defined(__aarch64__) || defined(__arm__)
#include "synth/ArmCompat.h"
#else
#include <xmmintrin.h>
#endif

using namespace svms;
using namespace svms::core;

static int g_failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, #cond);          \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

// One preset, one region over every key: a constant (or sine) sample of
// `frames` frames, looping over its middle half, no envelope to speak of.
struct TestFont {
    std::unique_ptr<SF2Data> data{new SF2Data()};
    std::vector<int16_t> store;
    CoreFonts fonts;

    explicit TestFont(int16_t level = 16384, bool sine = false, int16_t vib = 0,
                      uint32_t frames = 4000u) {
        store.assign(frames + 8u, 0);
        for (uint32_t i = 0u; i < frames; ++i)
            store[i] = sine ? int16_t(level * std::sin(6.283185307 * i / 100.0)) : level;
        SF2Data& d = *data;
        d.presetCount = 1u;
        d.presets[0].bank = 0u;
        d.presets[0].preset = 0u;
        d.sampleCount = 1u;
        d.samples[0].sampleRate = 48000u;
        d.samples[0].originalPitch = 60u;
        d.samples[0].end = frames;
        SFSampleRegion& r = d.regions[0];
        r = SFSampleRegion{};
        r.keyLo = 0u; r.keyHi = 127u; r.velLo = 0u; r.velHi = 127u;
        r.rootKey = 60; r.loopMode = 1u; r.scaleTuning = 100;
        r.attackVolEnv = r.decayVolEnv = r.holdVolEnv = r.delayVolEnv = -12000;
        r.releaseVolEnv = -12000;
        r.startOffset = 0; r.endOffset = int32_t(frames) - 1;
        r.loopStartOffset = int32_t(frames / 4u); r.loopEndOffset = int32_t(3u * frames / 4u);
        r.initialFilterFc = 13500;
        r.vibLfoToPitch = vib;
        for (const int g : {0, 4, 5, 6, 7, 9}) r.modGen[g] = -12000;
        r.delayVibLfo = -12000;
        r.exclusiveClass = 0; r.offByClass = 0;
        d.regionCount = 1u;
        d.presetRegionStart[0] = 0u;
        d.presetRegionCount[0] = 1u;
        d.fallbackPresetIndex = 0u;
        d.sampleData = store.data();
        d.sampleDataFrames = frames;
        d.loaded = true;
        fonts.data[0] = data.get();
        fonts.count = 1u;
        fonts.samples = store.data();
        fonts.frames = frames;
    }
};

static RenderEvent Ev(RenderEventType t, uint8_t ch, uint8_t d1, uint8_t d2, uint32_t frame) {
    RenderEvent e{};
    e.type = t; e.channel = ch; e.data1 = d1; e.data2 = d2; e.frameOffset = frame; e.count = 1u;
    return e;
}
static RenderEvent On(uint8_t key, uint32_t frame, uint8_t ch = 0, uint8_t vel = 100) {
    return Ev(RenderEventType::NoteOn, ch, key, vel, frame);
}
static RenderEvent Off(uint8_t key, uint32_t frame, uint8_t ch = 0) {
    return Ev(RenderEventType::NoteOff, ch, key, 0, frame);
}
static RenderEvent CC(uint8_t cc, uint8_t v, uint32_t frame, uint8_t ch = 0) {
    return Ev(RenderEventType::ControlChange, ch, cc, v, frame);
}

// The second pass of main() runs every test with the voices on the GPU.
static bool g_gpu = false;

static CoreConfig Config(uint32_t voices = 64u, RenderBackend b = RenderBackend::Scalar,
                         uint32_t threads = 1u) {
    CoreConfig c;
    c.gpu = g_gpu;
    c.maxVoices = voices;
    c.maxFrames = 4096u;
    c.backend = b;
    c.renderThreads = threads;
    return c;
}

struct Out { std::vector<float> l, r; };

// Renders `total` frames in blocks of `block`, events given in absolute frames.
static Out Play(Core& core, std::vector<RenderEvent> ev, uint32_t total, uint32_t block) {
    Out o;
    o.l.resize(total);
    o.r.resize(total);
    size_t at = 0u;
    for (uint32_t f = 0u; f < total; f += block) {
        const uint32_t n = std::min(block, total - f);
        std::vector<RenderEvent> part;
        while (at < ev.size() && ev[at].frameOffset < f + n) {
            RenderEvent e = ev[at++];
            e.frameOffset -= f;
            part.push_back(e);
        }
        core.Render(part.data(), uint32_t(part.size()), o.l.data() + f, o.r.data() + f, n);
    }
    return o;
}

static size_t g_diffAt = 0u;
static float MaxDiff(const Out& a, const Out& b) {
    float m = 0.0f;
    for (size_t i = 0; i < a.l.size(); ++i) {
        const float d = std::max(std::fabs(a.l[i] - b.l[i]), std::fabs(a.r[i] - b.r[i]));
        if (d > m) { m = d; g_diffAt = i; }
    }
    return m;
}

static void OnsetAtExactFrame() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    const Out o = Play(core, {On(60, 100)}, 256, 256);
    for (int i = 0; i < 100; ++i) CHECK(o.l[i] == 0.0f);
    CHECK(o.l[100] != 0.0f);
    CHECK(o.l[200] > 0.01f);
}

static void ReleaseAtExactFrame() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    const Out o = Play(core, {On(60, 0), Off(60, 300)}, 1024, 1024);
    CHECK(std::fabs(o.l[299] - o.l[200]) < 1e-6f);
    CHECK(o.l[302] < o.l[299]);
    CHECK(o.l[1000] < o.l[299] * 0.1f);
}

static void SameFrameOrder() {
    TestFont font;
    Core a, b;
    CHECK(a.Init(Config(), font.fonts));
    CHECK(b.Init(Config(), font.fonts));
    // On then off at the same frame: released at once.  Off then on: sounds.
    const Out released = Play(a, {On(60, 10), Off(60, 10)}, 2048, 512);
    const Out held = Play(b, {Off(60, 10), On(60, 10)}, 2048, 512);
    CHECK(std::fabs(released.l[2000]) < 1e-4f);
    CHECK(held.l[2000] > 0.01f);
}

static void SustainReleasesAllHeldGenerations() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    Play(core, {CC(64, 127, 0), On(60, 10), On(60, 20), Off(60, 30), Off(60, 40)}, 512, 512);
    CHECK(core.Stats().active == 2u);
    const Out o = Play(core, {CC(64, 0, 100)}, 4096, 512);
    CHECK(core.Stats().active == 0u);
    CHECK(o.l[99] > 0.01f);
}

static void BarrierMidBlock() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    std::vector<RenderEvent> ev{On(60, 0), Ev(RenderEventType::Reset, 0, 0, 0, 128)};
    const Out o = Play(core, ev, 512, 512);
    CHECK(o.l[127] > 0.01f);
    for (int i = 128; i < 512; ++i) CHECK(o.l[i] == 0.0f);
    CHECK(core.Stats().active == 0u);
}

static void GhostFadesOver64() {
    TestFont font;
    Core small, big;
    CHECK(small.Init(Config(1u), font.fonts));
    CHECK(big.Init(Config(2u), font.fonts));
    const std::vector<RenderEvent> ev{On(60, 0, 0, 40), On(64, 600, 0, 127)};
    const Out a = Play(small, ev, 1024, 512);
    const Out b = Play(big, ev, 1024, 512);
    // The stolen note keeps playing to the steal frame, then fades in a line.
    for (int i = 0; i < 600; ++i) CHECK(a.l[i] == b.l[i]);
    const float full = b.l[700] - a.l[700];  // fade done: the whole old note is missing
    CHECK(full > 0.0f);
    for (int k = 0; k < 64; ++k) CHECK(std::fabs(b.l[600 + k] - a.l[600 + k] - full * float(k) / 64.0f) < 1e-6f);
}

// A storm of loud notes steals every carried quiet voice once, and the rest
// of the storm is dropped (notes in their attack are never stolen); no ghost
// is lost.
static void StealStormKeepsEveryGhost() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(4u), font.fonts));
    std::vector<RenderEvent> ev;
    for (uint8_t i = 0u; i < 4u; ++i) ev.push_back(On(uint8_t(50 + i), 0u, 0, 30));
    for (uint32_t i = 0u; i < 40u; ++i) ev.push_back(On(uint8_t(60 + i), 600u + i, 0, 127));
    Play(core, ev, 1024, 512);
    CHECK(core.Stats().steals == 4u);
    CHECK(core.Stats().dropped == 36u);
    CHECK(core.Stats().ghostsLost == 0u);
}

// The v3 admission rules: a note that is not louder (or in a higher velocity
// lane) than the quietest voice is dropped instead of stealing it.
static void StealRules() {
    TestFont font, slowRelease;
    slowRelease.data->regions[0].releaseVolEnv = 1200;  // 2 s
    auto run = [&](std::vector<RenderEvent> ev, const TestFont& f) {
        Core core;
        CHECK(core.Init(Config(1u), f.fonts));
        Play(core, ev, 1024, 512);
        return core.Stats();
    };
    // Same lane: dropped.
    CoreStats st = run({On(60, 0, 0, 100), On(64, 600, 0, 100)}, font);
    CHECK(st.steals == 0u && st.dropped == 1u);
    // Higher lane: steals.
    st = run({On(60, 0, 0, 40), On(64, 600, 0, 127)}, font);
    CHECK(st.steals == 1u && st.dropped == 0u);
    // A voice still in its attack is never stolen.
    st = run({On(60, 0, 0, 40), On(64, 10, 0, 127)}, font);
    CHECK(st.steals == 0u && st.dropped == 1u);
    // Bass below key 48 is kept from a higher note.
    st = run({On(40, 0, 0, 40), On(64, 600, 0, 127)}, font);
    CHECK(st.steals == 0u && st.dropped == 1u);
    // A releasing voice goes to a note at least half as loud.
    st = run({On(60, 0, 0, 100), Off(60, 100), On(64, 600, 0, 100)}, slowRelease);
    CHECK(st.steals == 1u && st.dropped == 0u);
    // The same key takes its own older note.
    st = run({On(60, 0, 0, 100), On(60, 600, 0, 100)}, font);
    CHECK(st.steals == 1u && st.dropped == 0u);
}

// Of voices equally quiet the oldest is stolen first, also when a newer one
// sits in a slot that was stolen before.
static void OldestOfEqualsGoesFirst() {
    TestFont font;
    font.data->regions[0].releaseVolEnv = 1200;  // 2 s
    Core core;
    CHECK(core.Init(Config(3u), font.fonts));
    // The note on channel 0 lets go, the one on channel 3 takes its place;
    // then the other three let go together and channel 4 needs a voice.
    Play(core, {On(60, 0, 0), On(62, 10, 1), On(64, 20, 2), Off(60, 600, 0), On(65, 1100, 3),
                Off(62, 2100, 1), Off(64, 2100, 2), Off(65, 2100, 3), On(67, 2600, 4)}, 3072, 512);
    CHECK(core.Stats().steals == 2u);
    CHECK(core.Stats().active == 3u);
    Play(core, {CC(120, 0, 0, 1)}, 512, 512);
    CHECK(core.Stats().active == 3u);   // channel 1's was the oldest: gone already
    Play(core, {CC(120, 0, 0, 2)}, 512, 512);
    CHECK(core.Stats().active == 2u);
    Play(core, {CC(120, 0, 0, 3)}, 512, 512);
    CHECK(core.Stats().active == 1u);
}

// The hold stage keeps the peak up to its last frame, in every kernel, block
// size and with a filter in the way.
static void HoldEndsOnItsFrame() {
    for (const bool filter : {false, true}) {
        TestFont font;
        SFSampleRegion& region = font.data->regions[0];
        region.holdVolEnv = -5000;     // 55.7 ms: 2672 frames
        region.decayVolEnv = -7000;    // to silence in no time
        region.sustainVolEnv = 1000;
        if (filter) { region.filterType = uint8_t(FilterType::LowPass2Pole); region.initialFilterFc = 7000; }
        Out ref;
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512})
            for (uint32_t block : {512u, 4096u, 37u}) {
                Core core;
                CHECK(core.Init(Config(8u, b), font.fonts));
                const Out o = Play(core, {On(60, 5)}, 4096, block);
                if (ref.l.empty()) {
                    ref = o;
                    const float peak = o.l[2600];
                    uint32_t last = 0u;
                    for (uint32_t i = 0u; i < 4096u; ++i) if (std::fabs(o.l[i] - peak) <= 1e-6f) last = i;
                    CHECK(peak > 0.01f);
                    CHECK(last >= 2674u && last <= 2678u);
                } else {
                    const float d = MaxDiff(ref, o);
                    CHECK(d <= (filter ? 1e-4f : 2e-5f) * ref.l[2600]);   // (the filter's chunks round more)
                }
            }
    }
}

static void KillHasNoFade() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    const Out o = Play(core, {On(60, 0), On(64, 0), CC(120, 0, 300)}, 1024, 512);
    CHECK(o.l[299] > 0.01f);
    for (int i = 300; i < 1024; ++i) CHECK(o.l[i] == 0.0f);
}

static std::vector<RenderEvent> Song() {
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 40u; ++i) {
        ev.push_back(On(uint8_t(40 + i % 30), i * 97u, uint8_t(i % 4u), uint8_t(40 + i)));
        if (i % 3u == 0u) ev.push_back(Ev(RenderEventType::PitchBend, uint8_t(i % 4u), 0, uint8_t(64 + i % 20), i * 97u + 5u));
        if (i > 5u) ev.push_back(Off(uint8_t(40 + (i - 5u) % 30), i * 97u + 50u, uint8_t((i - 5u) % 4u)));
    }
    std::stable_sort(ev.begin(), ev.end(),
                     [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
    return ev;
}

static void BlockSizeInvariance() {
    TestFont font(12000, true);
    Out ref;
    for (uint32_t block : {4096u, 64u, 100u}) {
        Core core;
        CHECK(core.Init(Config(), font.fonts));
        const Out o = Play(core, Song(), 4096, block);
        if (block == 4096u) ref = o;
        else {
            const float d = MaxDiff(ref, o);
            if (d > 1e-6f) {
                std::printf("  block %u: %g at frame %zu\n", block, d, g_diffAt);
            }
            CHECK(d <= 1e-6f);
        }
    }
}

static void BackendsAgree() {
    TestFont font(12000, true);
    Out ref;
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
        Core core;
        CHECK(core.Init(Config(64u, b), font.fonts));
        if (b == RenderBackend::AVX512) std::printf("  auto backend: %s\n", core.BackendName());
        const Out o = Play(core, Song(), 4096, 512);
        if (b == RenderBackend::Scalar) ref = o; else CHECK(MaxDiff(ref, o) <= 2e-4f);
    }
}

// Neighbouring samples a full scale apart need 17 bits for their difference.
// Slow, two-per-frame and steeper notes each read the store their own way, and
// the one-shots run into its last frame.
static void LoudestSamplesRead() {
    for (const uint8_t loop : {uint8_t(1), uint8_t(0)})
        for (const uint8_t key : {36, 60, 71, 72, 79, 96, 108}) {
            TestFont font;
            uint32_t seed = 1u;
            for (uint32_t i = 0u; i < font.fonts.frames; ++i) {
                seed = seed * 1664525u + 1013904223u;
                font.store[i] = (seed >> 28) < 8u ? int16_t(-32768) : (seed >> 28) < 15u ? int16_t(32767) : int16_t(seed >> 8);
            }
            font.data->regions[0].loopMode = loop;
            Out ref;
            float peak = 0.0f;
            for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
                Core core;
                CHECK(core.Init(Config(64u, b), font.fonts));
                const Out o = Play(core, {On(key, 5)}, 4096, 512);
                if (b == RenderBackend::Scalar) {
                    ref = o;
                    for (float v : ref.l) peak = std::max(peak, std::fabs(v));
                    CHECK(peak > 0.05f);
                } else {
                    const float d = MaxDiff(ref, o);
                    if (d > 1e-5f * peak) std::fprintf(stderr, "  key %d loop %d backend %d: %g of %g at %zu\n", key, loop, int(b), d, peak, g_diffAt);
                    CHECK(d <= 1e-5f * peak);
                }
            }
        }
}

// Closed low-passes, at the 480 Hz tone: the SIMD kernels run the first two a
// chunk at a time, the sharp ones (60 dB resonance, a 26 Hz cutoff) frame by
// frame.  All must stay with the scalar recurrence.
static void FilteredBackendsAgree() {
    const int16_t cases[][2] = {{7000, 0}, {7000, 200}, {7000, 600}, {2000, 0}};
    for (const auto& fq : cases) {
        const int16_t q = fq[1];
        TestFont font(12000, true);
        font.data->regions[0].filterType = uint8_t(FilterType::LowPass2Pole);
        font.data->regions[0].initialFilterFc = fq[0];
        font.data->regions[0].initialFilterQ = q;
        font.data->regions[0].releaseVolEnv = -2400;    // 250 ms
        Out ref;
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
            Core core;
            CHECK(core.Init(Config(64u, b), font.fonts));
            const Out o = Play(core, Song(), 8192, 512);
            if (b == RenderBackend::Scalar) ref = o;
            else {
                const float d = MaxDiff(ref, o);
                if (d > 2e-4f) std::fprintf(stderr, "  fc %d q %d backend %d: %g at %zu\n", fq[0], q, int(b), d, g_diffAt);
                CHECK(d <= 2e-4f);
            }
        }
        float peak = 0.0f;
        for (float v : ref.l) peak = std::max(peak, std::fabs(v));
        CHECK(peak > 1e-4f);
    }
}

// Sixteen filters in lockstep: every row comes out like the plain recurrence
// in double, whatever the length, and the state carries over.
static void RowsMatchTheRecurrence() {
    TestFont font;
    for (RenderBackend b : {RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512, RenderBackend::NEON}) {
        Core core;
        CHECK(core.Init(Config(16u, b), font.fonts));
        if (core.Backend() != b) continue;   // not on this CPU
#if defined(__aarch64__) || defined(__arm__)
        const FilterRowsFn run = NeonFilterRows();
#else
        const FilterRowsFn run = b == RenderBackend::AVX512 ? Avx512FilterRows()
                               : b == RenderBackend::AVX2 ? Avx2FilterRows() : Sse2FilterRows();
#endif
        constexpr uint32_t kMax = 512u;
        std::vector<float> x(kMax * kFilterRows), g(kMax * kFilterRows), zero(kMax, 0.0f);
        // The unit the kernel's samples come in, read off a filter that does nothing.
        float unit = 0.0f, unused = 0.0f;
        const float one = 1.0f;
        {
            FilterRow rows[kFilterRows];
            for (FilterRow& r : rows) r = {zero.data(), zero.data(), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            rows[3] = {&one, &one, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
            run(rows, 1u, &unit, &unused);
            CHECK(unit > 0.0f && unused == 0.0f);
        }
        uint32_t seed = 1u;
        const auto noise = [&] { seed = seed * 1664525u + 1013904223u; return float(int32_t(seed)) / 2147483648.0f; };
        for (uint32_t r = 0u; r < uint32_t(kFilterRows); ++r)
            for (uint32_t n = 0u; n < kMax; ++n) {
                x[r * kMax + n] = 0.5f * noise() / unit;
                g[r * kMax + n] = 1.0f - 0.001f * float(n) * float(r) / 16.0f;
            }
        const auto fill = [&](FilterRow (&rows)[kFilterRows]) {
            for (uint32_t r = 0u; r < uint32_t(kFilterRows); ++r) {
                const PreparedVoiceFilter f = PrepareVoiceLowPass(uint8_t(FilterType::LowPass2Pole), int16_t(2000 + 700 * r), int16_t(40 * r), 48000u);
                rows[r] = {&x[r * kMax], &g[r * kMax], f.a0, f.b1, f.b2, 0.0f, 0.0f, 0.1f * float(r + 1u), 1.7f - 0.1f * float(r)};
            }
            rows[5] = {zero.data(), zero.data(), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};   // unused
        };
        for (uint32_t frames : {1u, 3u, 4u, 100u, 441u, 512u}) {
            FilterRow rows[kFilterRows];
            fill(rows);
            std::vector<double> wantL(frames, 0.0), wantR(frames, 0.0);
            for (const FilterRow& r : rows) {
                double z1 = 0.0, z2 = 0.0;
                for (uint32_t n = 0u; n < frames; ++n) {
                    const double in = double(r.x[n]) * unit, y = in * r.a0 + z1;
                    z1 = in * 2.0 * r.a0 + z2 - double(r.b1) * y;
                    z2 = in * r.a0 - double(r.b2) * y;
                    wantL[n] += y * r.g[n] * r.mixL;
                    wantR[n] += y * r.g[n] * r.mixR;
                }
            }
            const unsigned csr = _mm_getcsr();
            std::vector<float> l(frames, 0.0f), rr(frames, 0.0f);
            run(rows, frames, l.data(), rr.data());
            CHECK(_mm_getcsr() == csr);
            double peak = 0.0, worst = 0.0;
            for (uint32_t n = 0u; n < frames; ++n) {
                peak = (std::max)({peak, std::fabs(wantL[n]), std::fabs(wantR[n])});
                worst = (std::max)({worst, std::fabs(wantL[n] - l[n]), std::fabs(wantR[n] - rr[n])});
            }
            CHECK(peak > 0.0);
            if (worst > 2e-5 * peak) std::fprintf(stderr, "  %s %u frames: %g of %g\n", core.BackendName(), frames, worst, peak);
            CHECK(worst <= 2e-5 * peak);
            // The same in two calls.
            if (frames < 8u) continue;
            fill(rows);
            std::vector<float> l2(frames, 0.0f), r2(frames, 0.0f);
            run(rows, 40u, l2.data(), r2.data());
            for (FilterRow& r : rows) { r.x += 40; r.g += 40; }
            run(rows, frames - 40u, l2.data() + 40, r2.data() + 40);
            CHECK(l2 == l && r2 == rr);
        }
        // A silent row never drags denormals along: they are slow.
        FilterRow rows[kFilterRows];
        fill(rows);
        std::vector<float> l(kMax), r2(kMax);
        run(rows, kMax, l.data(), r2.data());
        for (FilterRow& r : rows) r.x = zero.data();
        for (uint32_t n = 0u; n < 240000u; n += kMax) run(rows, kMax, l.data(), r2.data());
        for (const FilterRow& r : rows) CHECK(std::fpclassify(r.z1) != FP_SUBNORMAL && std::fpclassify(r.z2) != FP_SUBNORMAL);
    }
}

static void ThreadsAgree() {
    TestFont font(4000, true);
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 2000u; ++i) ev.push_back(On(uint8_t(30 + i % 60), i % 300u, uint8_t(i % 8u), 90));
    std::stable_sort(ev.begin(), ev.end(),
                     [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
    // The sum order does not depend on the thread count: renders are
    // identical with any number of threads.
    Core one, three, four;
    CHECK(one.Init(Config(2048u, RenderBackend::AVX2, 1u), font.fonts));
    CHECK(three.Init(Config(2048u, RenderBackend::AVX2, 3u), font.fonts));
    CHECK(four.Init(Config(2048u, RenderBackend::AVX2, 4u), font.fonts));
    const Out a = Play(one, ev, 2048, 512);
    const Out b = Play(four, ev, 2048, 512);
    const Out c = Play(three, ev, 2048, 512);
    CHECK(one.Stats().active == 2000u);
    CHECK(MaxDiff(a, b) == 0.0f);
    CHECK(MaxDiff(a, c) == 0.0f);
}

static void VibratoModulates() {
    TestFont plain(12000, true, 0), vib(12000, true, 100);
    Core a, b;
    CHECK(a.Init(Config(), plain.fonts));
    CHECK(b.Init(Config(), vib.fonts));
    const std::vector<RenderEvent> ev{CC(1, 127, 0), On(60, 0)};
    const Out x = Play(a, ev, 4096, 512);
    const Out y = Play(b, ev, 4096, 512);
    CHECK(MaxDiff(x, y) > 1e-3f);
}

static void RotationModesRun() {
    TestFont font(12000, true);
    double plainEnergy = 0.0;
    for (uint32_t mode = 0u; mode <= 4u; ++mode) {
        CoreConfig c = Config();
        c.rotationMode = mode;
        Core core;
        CHECK(core.Init(c, font.fonts));
        const Out o = Play(core, {On(60, 0)}, 8192, 512);
        double e = 0.0;
        for (size_t i = 4096; i < o.l.size(); ++i) { CHECK(std::isfinite(o.l[i])); e += double(o.l[i]) * o.l[i]; }
        if (mode == 0u) plainEnergy = e;
        else CHECK(std::fabs(e / plainEnergy - 1.0) < 0.1);   // rotation keeps the level
    }
}

static void DecimationSkipsQuietest() {
    TestFont font(4000);
    CoreConfig c = Config(12000u, RenderBackend::AVX2, 4u);
    c.decimation = true;
    Core core;
    CHECK(core.Init(c, font.fonts));
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 11000u; ++i)
        ev.push_back(On(uint8_t(20 + i % 100), 0, uint8_t(i % 8u), uint8_t(1 + i % 127)));
    Play(core, ev, 512, 512);
    Play(core, {}, 512, 512);
    CHECK(core.Stats().active == 11000u);
    CHECK(core.Stats().mixed < core.Stats().active);
}

static void RenderCapBoundsNotes() {
    TestFont font(4000);
    CoreConfig c = Config(4096u, RenderBackend::AVX2, 1u);
    c.renderCapPercent = 1u;
    Core core;
    CHECK(core.Init(c, font.fonts));
    for (int block = 0; block < 30; ++block) {
        std::vector<RenderEvent> ev;
        for (uint32_t i = 0u; i < 5000u; ++i)
            ev.push_back(On(uint8_t(20 + i % 100), i % 256u, uint8_t(i % 8u), uint8_t(1 + i % 127)));
        std::stable_sort(ev.begin(), ev.end(),
                         [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
        Play(core, ev, 256, 256);
    }
    CHECK(core.Stats().dropped > 0u);
}

// The first block may arrive while the render threads are still starting: each
// counts as done once, and every job is over when Run returns.
static void ThreadsStartIntoABlock() {
    struct Jobs { std::atomic<uint32_t> done{0u}; } jobs;
    const auto job = [](uint32_t, float*, float*, float* const*, float* const*, void* user) {
        static_cast<Jobs*>(user)->done.fetch_add(1u);
    };
    std::atomic<uint32_t> starts{0u};
    std::atomic<bool> over{false};
    // A hang would never come back to report itself.
    std::thread watch([&] {
        for (uint32_t last = UINT32_MAX, still = 0u; !over.load();) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const uint32_t now = starts.load();
            still = now == last ? still + 1u : 0u;
            last = now;
            if (still > 100u) { std::printf("  FAIL the render threads hang after %u starts\n", now); std::fflush(stdout); std::_Exit(1); }
        }
    });
    Pool pool;
    for (uint32_t i = 0u; i < 3000u; ++i) {
        CHECK(pool.Start(8u, 16u));
        // Anywhere in the first 0.3 ms, about what the threads take to start.
        const auto from = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - from < std::chrono::nanoseconds(i * 7919u % 300000u)) {}
        for (uint32_t block = 1u; block <= 3u; ++block) {
            jobs.done.store(0u);
            pool.Run(8u, 16u, job, &jobs, nullptr, nullptr, nullptr, nullptr);
            CHECK(jobs.done.load() == 8u);
        }
        starts.fetch_add(1u);
    }
    over.store(true);
    watch.join();
}

// A storm floods a small pool, so the block renders in many slices: the note
// budget is still one for the whole block, and its notes spread along it.
static void RenderCapCountsTheWholeBlock() {
    TestFont font;
    CoreConfig c = Config(1024u);
    c.renderCapPercent = 100000u;   // never over: the budget is the forced one
    Core core;
    CHECK(core.Init(c, font.fonts));
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 4000u; ++i)
        ev.push_back(On(uint8_t(20 + i % 100), i * 2048u / 4000u, uint8_t(i % 8u)));
    for (int block = 0; block < 4; ++block) {
        const CoreStats was = core.Stats();
        core.RenderCapForTest().ForceBudgetForTest(200u);
        Play(core, ev, 2048, 2048);
        CHECK(core.Stats().launches - was.launches <= 200u);
        CHECK(core.Stats().launches - was.launches >= 100u);
        CHECK(core.Stats().dropped - was.dropped >= 3800u);
    }
    // A merged note costs one start, however many it stands for.
    for (RenderEvent& e : ev) e.count = 240u;
    const uint64_t was = core.Stats().launches;
    core.RenderCapForTest().ForceBudgetForTest(200u);
    Play(core, ev, 2048, 2048);
    CHECK(core.Stats().launches > was);
}

// New notes do not fill the pool up again past what the cap allows.
static void RenderCapHoldsTheVoices() {
    TestFont font;
    CoreConfig c = Config(1024u);
    c.renderCapPercent = 100000u;
    Core core;
    CHECK(core.Init(c, font.fonts));
    uint32_t key = 0u;
    const auto storm = [&](uint32_t n) {
        std::vector<RenderEvent> ev;
        for (uint32_t i = 0u; i < n; ++i, ++key)
            ev.push_back(On(uint8_t(20 + key % 100), i * 2048u / n, uint8_t(key % 8u), uint8_t(60 + key % 60)));
        Play(core, ev, 2048, 2048);
    };
    storm(1500u);
    CHECK(core.Stats().active > 900u);
    for (int block = 0; block < 6; ++block) {
        core.RenderCapForTest().ForceVoiceBudgetForTest(300u);
        storm(500u);
    }
    CHECK(core.Stats().active <= 300u);
    CHECK(core.Stats().active >= 200u);
}

static void FontSwapFadesAndDropsOldStore() {
    TestFont first(16384), second(8192);
    Core core;
    CHECK(core.Init(Config(), first.fonts));
    Play(core, {On(60, 0)}, 512, 512);
    core.SetFonts(second.fonts);
    const Out fade = Play(core, {}, 512, 512);
    CHECK(fade.l[10] > 0.0f);         // still fading on the old samples
    CHECK(fade.l[100] == 0.0f);       // done after 64 frames
    CHECK(core.Stats().active == 0u && core.Stats().ghosts == 0u);
    first.store.assign(first.store.size(), 32767);   // nothing reads it any more
    const Out next = Play(core, {On(60, 0)}, 512, 512);
    Core ref;
    CHECK(ref.Init(Config(), second.fonts));
    const Out want = Play(ref, {On(60, 0)}, 512, 512);
    CHECK(MaxDiff(next, want) == 0.0f);
}

// Live and offline hosts build the core from the user's settings the same way.
static void UserSettingsReachTheCore() {
    TestFont font(16384);
    EngineConfig user = EngineConfig::Default();
    const auto level = [&](float curve, float master) {
        user.velocityCurve = curve;
        user.masterVolume = master;
        CoreConfig c = MakeCoreConfig(user);
        c.renderThreads = 1u;
        Core core;
        CHECK(core.Init(c, font.fonts));
        const Out out = Play(core, {On(60, 0, 0, 40)}, 512, 512);
        float peak = 0.0f;
        for (float x : out.l) peak = (std::max)(peak, std::fabs(x));
        return peak;
    };
    const float plain = level(1.0f, 1.0f);
    CHECK(plain > 0.0f);
    CHECK(level(2.0f, 1.0f) < 0.5f * plain);
    CHECK(std::fabs(level(1.0f, 0.5f) - 0.5f * plain) < 1e-4f * plain);
}

// The output may restart at another rate: old voices fade, and from the next
// block on the core plays exactly like one that started at that rate.
static void SampleRateChangesLive() {
    TestFont font(16384);
    CoreConfig c = Config();
    const uint32_t before = c.sampleRate;
    Core core;
    CHECK(core.Init(c, font.fonts));
    Play(core, {On(60, 0)}, 512, 512);
    core.SetSampleRate(22050u);
    Play(core, {}, 512, 512);
    CHECK(core.Stats().active == 0u);
    const std::vector<RenderEvent> notes = {On(60, 0), Off(60, 200)};
    const Out got = Play(core, notes, 2048, 512);
    c.sampleRate = 22050u;
    Core ref, old;
    CHECK(ref.Init(c, font.fonts));
    CHECK(MaxDiff(got, Play(ref, notes, 2048, 512)) == 0.0f);
    c.sampleRate = before;
    CHECK(old.Init(c, font.fonts));
    CHECK(MaxDiff(got, Play(old, notes, 2048, 512)) > 0.0f);
}

// At 22 kHz a half- or quarter-rate tail would lose what is left of the highs.
static void NoLowRateTailsAt22k() {
    TestFont font(16384, true);                  // 480 Hz sine at key 60
    font.data->regions[0].releaseVolEnv = 0;     // 1 s release
    for (uint32_t rate : {48000u, 22050u}) {
        CoreConfig c = Config(16u);
        c.sampleRate = rate;
        c.performance = c.halfRateTails = c.quarterRateTails = true;
        c.lowRateMaxHz = 22050.0f;
        Core core;
        CHECK(core.Init(c, font.fonts));
        Play(core, {On(60, 0), Off(60, 512)}, 16384, 1024);
        const CoreStats s = core.Stats();
        CHECK((s.halfRateBlocks + s.quarterRateBlocks > 0u) == (rate == 48000u));
    }
}

// Repeated notes reuse their launch values, which must follow a font swap
// and a velocity curve change exactly like a fresh core.
static void LaunchCacheFollowsChanges() {
    TestFont first, second;
    second.data->regions[0].initialAttenuation = 120;   // (quieter)
    Core core;
    CHECK(core.Init(Config(), first.fonts));
    Play(core, {On(60, 0, 0, 64)}, 512, 512);
    core.SetFonts(second.fonts);
    Play(core, {}, 512, 512);
    Out got = Play(core, {On(60, 0, 0, 64)}, 512, 512);
    Core ref;
    CHECK(ref.Init(Config(), second.fonts));
    CHECK(MaxDiff(got, Play(ref, {On(60, 0, 0, 64)}, 512, 512)) == 0.0f);

    RuntimeConfigSnapshot live{};
    live.velocityCurve = 2.0f;
    live.masterVolume = 1.0f;
    core.ApplyLive(live);
    ref.ApplyLive(live);
    Play(core, {CC(120, 0, 0)}, 512, 512);
    Play(ref, {CC(120, 0, 0)}, 512, 512);
    got = Play(core, {On(60, 0, 0, 64)}, 512, 512);
    Core fresh;
    CHECK(fresh.Init(Config(), second.fonts));
    fresh.ApplyLive(live);
    Play(fresh, {}, 512, 512);
    CHECK(MaxDiff(got, Play(fresh, {On(60, 0, 0, 64)}, 512, 512)) == 0.0f);
}

static void MergedNoteOnLaunchesEach() {
    TestFont font;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    RenderEvent e = On(60, 0);
    e.count = 3u;
    Play(core, {e}, 128, 128);
    CHECK(core.Stats().active == 3u);
}

// The pool starts small and grows to fit each block's notes, up to the
// user's limit: a limit of two billion costs nothing until notes need it,
// and growing while voices sound changes nothing in the output.
// Performance mode launches one note per key per 20 ms: repeats join the
// newest note (louder by their energy) and the joined note ends with the last
// of their note-offs.  Quality mode launches every note.
static void NoteMergeBoundsVoices() {
    TestFont font;
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 40u; ++i) ev.push_back(On(60u, i * 10u));       // 40 hits in 8 ms
    for (uint32_t i = 0u; i < 39u; ++i) ev.push_back(Off(60u, 1000u + i));
    ev.push_back(Off(60u, 3000u));
    auto run = [&](bool performance, uint32_t frames, CoreStats& st) {
        CoreConfig c = Config(256u);
        c.performance = performance;
        c.keyMerge = true;
        Core core;
        CHECK(core.Init(c, font.fonts));
        const Out o = Play(core, ev, frames, 256);
        st = core.Stats();
        double e = 0.0;
        for (uint32_t i = 512u; i < 1000u; ++i) e += double(o.l[i]) * o.l[i];
        return e;
    };
    CoreStats q, p;
    const double eq = run(false, 2048u, q), ep = run(true, 2048u, p);
    CHECK(q.launches == 40u && q.merged == 0u);
    CHECK(p.launches == 1u && p.merged == 39u);
    CHECK(p.active == 1u);                       // 39 note-offs absorbed, still held
    const double db = 10.0 * std::log10(ep / eq);   // sqrt(40) vs 40 same-phase voices: -16 dB
    CHECK(db > -17.0 && db < -15.0);
    CoreStats end;
    run(true, 4096u, end);
    CHECK(end.active == 0u);                     // the last note-off ends it
}

// Half- and quarter-rate tails: in performance mode a fading voice renders
// every other (fourth) frame.  A low tone's tail stays within 0.5 dB of the
// exact one and ends at about the same time; quality mode and the switches
// off stay exact, and quarter rate wins over half.
static void HalfRateTailsStayClose() {
    TestFont font(16384, true);                  // 480 Hz sine at key 60
    font.data->regions[0].releaseVolEnv = 0;     // 1 s release
    const std::vector<RenderEvent> ev = {On(60u, 0u), Off(60u, 512u)};
    auto run = [&](bool performance, bool half, bool quarter, CoreStats& st, float maxHz = 4000.0f) {
        CoreConfig c = Config(16u);
        c.performance = performance;
        c.halfRateTails = half;
        c.quarterRateTails = quarter;
        c.lowRateMaxHz = maxHz;
        Core core;
        CHECK(core.Init(c, font.fonts));
        const Out o = Play(core, ev, 65536u, 1024u);
        st = core.Stats();
        return o;
    };
    CoreStats exact, off, quality, half, quarter;
    const Out a = run(false, false, false, exact), b = run(true, false, false, off),
              q = run(false, true, true, quality), h = run(true, true, false, half),
              f = run(true, true, true, quarter);
    CHECK(MaxDiff(a, b) == 0.0f);
    CHECK(MaxDiff(a, q) == 0.0f);
    CHECK(quality.halfRateBlocks == 0u && off.halfRateBlocks == 0u && quality.quarterRateBlocks == 0u);
    CHECK(half.halfRateBlocks > 20u && half.quarterRateBlocks == 0u);
    CHECK(quarter.quarterRateBlocks > 20u && quarter.halfRateBlocks == 0u);
    CHECK(half.active == exact.active && quarter.active == exact.active);
    // Too bright for the limit (a 480 Hz sine over a 400 Hz limit): the tail
    // stays exact.  Between the limit and twice it: half rate, not quarter.
    CoreStats bright, between;
    CHECK(MaxDiff(run(true, true, true, bright, 200.0f), a) == 0.0f);
    CHECK(bright.halfRateBlocks == 0u && bright.quarterRateBlocks == 0u);
    run(true, true, true, between, 400.0f);
    CHECK(between.halfRateBlocks > 20u && between.quarterRateBlocks == 0u);
    for (const Out* o : {&h, &f})
        for (uint32_t from = 2048u; from < 40960u; from += 4096u) {
            double ea = 0.0, eh = 0.0;
            for (uint32_t i = from; i < from + 4096u; ++i) {
                ea += double(a.l[i]) * a.l[i];
                eh += double(o->l[i]) * o->l[i];
            }
            const double db = 10.0 * std::log10(eh / ea);
            if (std::fabs(db) > 0.5) std::fprintf(stderr, "  %s tail at %u: %.2f dB\n", o == &h ? "half" : "quarter", from, db);
            CHECK(std::fabs(db) <= 0.5);
        }
}

// Filtered voices take low-rate tails with the low-pass rebuilt for the lower
// rate.  The tail keeps its level, its error stays near the unfiltered tail's
// (the lower rate shifts the filter's phase a little), and the first low-rate
// block has no blip: the state is rebuilt from the inputs, not converted.  A
// volume change mid-tail renders one block at full rate (the way back) and
// then returns to the low rate; neither move blips.
static void FilteredTailsStayClose() {
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::AVX2}) {
        auto run = [&](int16_t fc, bool tails, CoreStats& st) {
            TestFont font(16384, true);                  // 480 Hz sine at key 60
            font.data->regions[0].releaseVolEnv = 0;     // 1 s release
            if (fc) {
                font.data->regions[0].filterType = uint8_t(FilterType::LowPass2Pole);
                font.data->regions[0].initialFilterFc = fc;
            }
            CoreConfig c = Config(16u, b);
            c.performance = true;
            c.halfRateTails = c.quarterRateTails = tails;
            c.lowRateMaxHz = 4000.0f;
            Core core;
            CHECK(core.Init(c, font.fonts));
            const Out o = Play(core, {On(60u, 0u), Off(60u, 512u), CC(7u, 90u, 8300u)}, 65536u, 1024u);
            st = core.Stats();
            return o;
        };
        float worst[3] = {};
        const int16_t fcs[3] = {0, 8232, 9908};
        for (int k = 0; k < 3; ++k) {
            CoreStats e, t;
            const Out a = run(fcs[k], false, e), o = run(fcs[k], true, t);
            CHECK(t.quarterRateBlocks > 20u && t.halfRateBlocks == 0u);
            float peak = 0.0f;
            for (float x : a.l) peak = std::max(peak, std::fabs(x));
            worst[k] = MaxDiff(a, o) / peak;
            // Error relative to the level per block: the moves (blocks 1, 8
            // and 9) are no worse than the steady blocks next to them.
            float rel[12];
            for (int w = 0; w < 12; ++w) {
                float e = 0.0f, pk = 0.0f;
                for (uint32_t i = 1024u * w; i < 1024u * (w + 1); ++i) {
                    e = std::max(e, std::fabs(a.l[i] - o.l[i]));
                    pk = std::max(pk, std::fabs(a.l[i]));
                }
                rel[w] = e / pk;
            }
            const float steady = std::max(rel[2], std::max(rel[7], rel[10]));
            for (int w : {1, 8, 9}) {
                if (rel[w] > 1.2f * steady) std::fprintf(stderr, "  fc %d block %d: %.2e vs %.2e\n", fcs[k], w, rel[w], steady);
                CHECK(rel[w] <= 1.2f * steady);
            }
            for (uint32_t from = 2048u; from < 40960u; from += 4096u) {
                double ea = 0.0, eo = 0.0;
                for (uint32_t i = from; i < from + 4096u; ++i) {
                    ea += double(a.l[i]) * a.l[i];
                    eo += double(o.l[i]) * o.l[i];
                }
                const double db = 10.0 * std::log10(eo / ea);
                if (std::fabs(db) > 0.5) std::fprintf(stderr, "  fc %d tail at %u: %.2f dB\n", fcs[k], from, db);
                CHECK(std::fabs(db) <= 0.5);
            }
        }
        std::fprintf(stderr, "  low-rate tail error / peak: none %.2e, 1 kHz %.2e, 2.6 kHz %.2e\n", worst[0], worst[1], worst[2]);
        CHECK(worst[1] <= 3.0f * worst[0] && worst[2] <= 3.0f * worst[0]);
    }
}

// voices.low_rate_held: dark notes still held (decay, sustain) render at the
// tail rate too.  Levels stay within 0.5 dB, the decay reaches sustain in the
// same block, the note-off still lands on its exact frame, entering the low
// rate does not blip (plain, filtered and pedal-held notes), the onset stays
// exact, and the switch
// changes nothing without low-rate tails or in Quality mode.
// voices.shrunk_samples: a released note at three pitches (a loop the core
// unrolls, and the plain store) reads the shrunk copies at quarter rate and
// keeps the level of the plain low-rate tail; off, or in Quality mode, the
// switch changes nothing.
static void ShrunkSamplesStayClose() {
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::AVX2})
    for (bool unroll : {true, false})
    for (uint8_t key : {48u, 60u, 72u}) {
        auto run = [&](bool perf, bool shrunk, CoreStats* st = nullptr) {
            TestFont font(16384, true);              // 480 Hz sine at key 60
            font.data->regions[0].releaseVolEnv = 0; // 1 s release
            CoreConfig c = Config(16u, b);
            c.performance = perf;
            c.quarterRateTails = true;
            c.shrunkSamples = shrunk;
            c.unrollLoops = unroll;
            c.lowRateMaxHz = 4000.0f;
            Core core;
            CHECK(core.Init(c, font.fonts));
            const Out o = Play(core, {On(key, 0u), Off(key, 2048u)}, 49152u, 1024u);
            if (st) *st = core.Stats();
            return o;
        };
        CoreStats plain, sh;
        const Out a = run(true, false, &plain), o = run(true, true, &sh);
        // At quarter rate key 48 plays the sample at half speed: no shrunk copy
        // keeps all the treble its tail can carry, so it reads the full store.
        if (key == 48u) CHECK(sh.shrunkBlocks == 0u);
        else CHECK(sh.shrunkBlocks > 20u);
        CHECK(sh.quarterRateBlocks == plain.quarterRateBlocks);
        for (uint32_t w = 4096u; w < 40960u; w += 4096u) {
            double ea = 0.0, eo = 0.0;
            for (uint32_t i = w; i < w + 4096u; ++i) {
                ea += double(a.l[i]) * a.l[i];
                eo += double(o.l[i]) * o.l[i];
            }
            const double db = 10.0 * std::log10(eo / ea);
            if (std::fabs(db) > 0.2) std::fprintf(stderr, "  shrunk key %u window %u: %.2f dB\n", key, w, db);
            CHECK(std::fabs(db) <= 0.2);
        }
        CHECK(MaxDiff(run(false, true), run(false, false)) == 0.0f);
    }
}

// voices.steal_cut: with one voice, a louder note steals 500 frames into the
// second block; the stolen note is silent for the whole block and the new
// note plays exactly as it would after the old one's fade.  Quality mode ignores the switch.
static void StealCutDropsTheVictim() {
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::AVX2}) {
        auto run = [&](bool perf, bool cut) {
            TestFont font(16384, true);
            CoreConfig c = Config(1u, b);
            c.performance = perf;
            c.stealCut = cut;
            Core core;
            CHECK(core.Init(c, font.fonts));
            return Play(core, {On(60u, 0u), On(64u, 1524u, 0u, 127u)}, 8192u, 1024u);
        };
        const Out ghost = run(true, false), cut = run(true, true);
        float before = 0.0f, ghostBefore = 0.0f;
        for (uint32_t i = 1024u; i < 1524u; ++i) {
            before = std::max(before, std::fabs(cut.l[i]));
            ghostBefore = std::max(ghostBefore, std::fabs(ghost.l[i]));
        }
        CHECK(before == 0.0f);
        CHECK(ghostBefore > 0.01f);
        float after = 0.0f;
        // Past the 64-frame ghost fade the two renders hold the same voice.
        for (uint32_t i = 1524u + 64u; i < 8192u; ++i) after = std::max(after, std::fabs(cut.l[i] - ghost.l[i]));
        CHECK(after == 0.0f);
        CHECK(MaxDiff(run(false, true), run(false, false)) == 0.0f);
    }
}

static void HeldNotesGoLowRate() {
    struct Case { bool performance = true, quarter = true, held = false; int16_t fc = 0; int16_t vib = 0; };
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::AVX2}) {
        auto run = [&](const Case& k, std::vector<RenderEvent> ev, CoreStats* st = nullptr) {
            TestFont font(16384, true, k.vib);           // 480 Hz sine at key 60
            SFSampleRegion& r = font.data->regions[0];
            r.decayVolEnv = 0;                           // 1 s decay
            r.sustainVolEnv = 200;                       // to -20 dB
            r.releaseVolEnv = 0;                         // 1 s release
            if (k.fc) { r.filterType = uint8_t(FilterType::LowPass2Pole); r.initialFilterFc = k.fc; }
            CoreConfig c = Config(16u, b);
            c.performance = k.performance;
            c.quarterRateTails = k.quarter;
            c.lowRateHeld = k.held;
            c.lowRateMaxHz = 4000.0f;
            Core core;
            CHECK(core.Init(c, font.fonts));
            const Out o = Play(core, ev, 65536u, 1024u);
            if (st) *st = core.Stats();
            return o;
        };
        auto levelsMatch = [&](const Out& a, const Out& o, uint32_t from, uint32_t to) {
            for (uint32_t w = from; w < to; w += 4096u) {
                double ea = 0.0, eo = 0.0;
                for (uint32_t i = w; i < w + 4096u; ++i) {
                    ea += double(a.l[i]) * a.l[i];
                    eo += double(o.l[i]) * o.l[i];
                }
                const double db = 10.0 * std::log10(eo / ea);
                if (std::fabs(db) > 0.5) std::fprintf(stderr, "  held window %u: %.2f dB\n", w, db);
                CHECK(std::fabs(db) <= 0.5);
            }
        };
        // Error relative to the level per 1024-frame block.
        auto rel = [&](const Out& a, const Out& o, int w) {
            float e = 0.0f, pk = 0.0f;
            for (uint32_t i = 1024u * w; i < 1024u * (w + 1); ++i) {
                e = std::max(e, std::fabs(a.l[i] - o.l[i]));
                pk = std::max(pk, std::fabs(a.l[i]));
            }
            return e / pk;
        };
        // The steady error swings with the tone's phase against the low-rate
        // grid (a period of about 22 blocks here), so compare with its peak.
        auto noBlip = [&](const Out& a, const Out& o, std::initializer_list<int> moves) {
            float steady = 0.0f;
            for (int w = 10; w < 38; ++w) steady = std::max(steady, rel(a, o, w));
            for (int w : moves) {
                if (rel(a, o, w) > 1.2f * steady) std::fprintf(stderr, "  held block %d: %.2e vs %.2e\n", w, rel(a, o, w), steady);
                CHECK(rel(a, o, w) <= 1.2f * steady);
            }
        };
        const std::vector<RenderEvent> note = {On(60u, 0u), Off(60u, 40000u)};
        Case tails, held;
        held.held = true;
        CoreStats st, stHeld;
        const Out a = run(tails, note, &st), o = run(held, note, &stHeld);
        // Every block from the first past the onset to the one before the
        // note-off (2..38) stays low-rate, though the sample loops.
        CHECK(stHeld.quarterRateBlocks >= st.quarterRateBlocks + 37u);
        levelsMatch(a, o, 2048u, 61440u);
        // The onset stays exact: an instant attack starts the note in its
        // decay, and its first 2048 frames still render at full rate.
        float onset = 0.0f;
        for (uint32_t i = 0; i < 2048u; ++i) onset = std::max(onset, std::fabs(a.l[i] - o.l[i]));
        CHECK(onset == 0.0f);
        noBlip(a, o, {1, 2, 3, 39});
        // The decay reaches sustain in the same block: the first block whose
        // peak is within 1% of the sustained peak (block 35).
        auto settled = [&](const Out& x) {
            auto peak = [&](int w) {
                float p = 0.0f;
                for (uint32_t i = 1024u * w; i < 1024u * (w + 1); ++i) p = std::max(p, std::fabs(x.l[i]));
                return p;
            };
            const float s = peak(35);
            for (int w = 1; w < 35; ++w) if (peak(w) <= 1.01f * s) return w;
            return 35;
        };
        CHECK(settled(a) == settled(o));
        // The note-off lands on its exact frame: moving it moves the output
        // from that frame on and not before.
        const Out later = run(held, {On(60u, 0u), Off(60u, 40064u)});
        float before = 0.0f, after = 0.0f;
        for (uint32_t i = 0; i < 40000u; ++i) before = std::max(before, std::fabs(o.l[i] - later.l[i]));
        for (uint32_t i = 40000u; i < 40064u; ++i) after = std::max(after, std::fabs(o.l[i] - later.l[i]));
        CHECK(before == 0.0f && after > 0.0f);
        // Held by the pedal after its note-off.
        const std::vector<RenderEvent> pedal = {On(60u, 0u), CC(64u, 127u, 512u), Off(60u, 2048u), CC(64u, 0u, 30000u)};
        levelsMatch(run(tails, pedal), run(held, pedal), 4096u, 28672u);
        // Filtered.
        Case ft = tails, fh = held;
        ft.fc = fh.fc = 8232;
        const Out fa = run(ft, note), fo = run(fh, note);
        levelsMatch(fa, fo, 2048u, 61440u);
        noBlip(fa, fo, {1, 2, 3, 39});
        // The vibrato LFO runs on while the note is low-rate: raising the mod
        // wheel later finds it where the full-rate render has it.
        Case vt = tails, vh = held;
        vt.vib = vh.vib = 100;
        const std::vector<RenderEvent> wheel = {On(60u, 0u), CC(1u, 127u, 20000u), Off(60u, 40000u)};
        const Out va = run(vt, wheel), vo = run(vh, wheel);
        float vd = 0.0f, vp = 0.0f;
        for (uint32_t i = 21504u; i < 30000u; ++i) {
            vd = std::max(vd, std::fabs(va.l[i] - vo.l[i]));
            vp = std::max(vp, std::fabs(va.l[i]));
        }
        if (vd > 0.1f * vp) std::fprintf(stderr, "  held vibrato after the wheel: %.3f of peak\n", vd / vp);
        CHECK(vd <= 0.1f * vp);
        // Without low-rate tails, or in Quality mode, the switch does nothing.
        Case off, offHeld, quality, qualityHeld;
        off.quarter = offHeld.quarter = false;
        offHeld.held = true;
        quality.performance = qualityHeld.performance = false;
        qualityHeld.held = true;
        CHECK(MaxDiff(run(off, note), run(offHeld, note)) == 0.0f);
        CHECK(MaxDiff(run(quality, note), run(qualityHeld, note)) == 0.0f);
    }
}

// Open filters (performance mode): a low-pass at 13500 cents is dropped, so
// the voice renders exactly as one without a filter; a closed one stays, and
// quality mode keeps both.
static void OpenFiltersSkipInPerformance() {
    const std::vector<RenderEvent> ev = {On(60u, 0u), On(67u, 300u), Off(60u, 2000u), Off(67u, 2500u)};
    auto run = [&](uint8_t type, int16_t fc, bool performance) {
        TestFont font(16384, true);
        font.data->regions[0].filterType = type;
        font.data->regions[0].initialFilterFc = fc;
        CoreConfig c = Config(16u);
        c.performance = performance;
        Core core;
        CHECK(core.Init(c, font.fonts));
        return Play(core, ev, 8192u, 512u);
    };
    const uint8_t lp = uint8_t(FilterType::LowPass2Pole), none = uint8_t(FilterType::None);
    const Out bare = run(none, 13500, false);
    const Out openQ = run(lp, 13500, false), openP = run(lp, 13500, true);
    CHECK(MaxDiff(openP, bare) == 0.0f);
    CHECK(MaxDiff(openQ, bare) > 0.0f);
    CHECK(MaxDiff(run(lp, 8000, true), run(lp, 8000, false)) == 0.0f);
}

// A note-on modulator (velocity -> cutoff, +12400 cents) moves the cutoff at
// launch: velocity 50 from 4335 cents sounds as a fixed 9217-cent cutoff does
// (4335 + 12400 x 50 / 127, rounded), and velocity 127 opens it further.
static void VelocityMovesCutoff() {
    auto run = [&](int16_t fc, int16_t mod, uint8_t vel) {
        TestFont font(12000, true);
        SFSampleRegion& r = font.data->regions[0];
        r.filterType = uint8_t(FilterType::LowPass2Pole);
        r.initialFilterFc = fc;
        r.filterFcMods[0] = SFFilterMod{0x0002u, 0u, mod};
        Core core;
        CHECK(core.Init(Config(16u), font.fonts));
        return Play(core, {On(60u, 0u, 0, vel), Off(60u, 3000u)}, 4096u, 512u);
    };
    const Out modded = run(4335, 12400, 50), fixed = run(9217, 0, 50);
    CHECK(MaxDiff(modded, fixed) == 0.0f);
    CHECK(MaxDiff(modded, run(4335, 0, 50)) > 0.0f);
}

// Notes that fill the voice limit early in a long block must not shut out
// the ones after them: the block length may not be heard.
static void LongBlocksLetLateNotesIn() {
    TestFont font;
    auto run = [&](uint32_t block, bool loud) {
        Core core;
        CHECK(core.Init(Config(64u), font.fonts));
        std::vector<RenderEvent> ev;
        for (uint32_t i = 0u; i < 64u; ++i) ev.push_back(On(uint8_t(50u + i), i * 8u, 0, 20));
        if (loud) ev.push_back(On(120u, 3000u, 1, 127));
        return Play(core, ev, 4096u, block);
    };
    const Out longBlock = run(4096u, true), without = run(4096u, false);
    CHECK(longBlock.l[3500] > without.l[3500] * 1.2f);
    CHECK(MaxDiff(longBlock, run(256u, true)) < 1e-5f);
    CHECK(MaxDiff(without, run(256u, false)) < 1e-5f);
}

// A voice a note may not take must not stand in the way of the others: here
// the quietest is a bass note, then a hard hit on a quiet channel.
static void ProtectedVoicesDoNotBlockTheRest() {
    TestFont font;
    auto run = [&](bool bass, bool loud) {
        Core core;
        CHECK(core.Init(Config(64u), font.fonts));
        std::vector<RenderEvent> ev;
        if (!bass) ev.push_back(CC(7u, 20u, 0u, 2));
        ev.push_back(bass ? On(30u, 0u, 2, 20) : On(60u, 0u, 2, 127));
        for (uint32_t i = 0u; i < 63u; ++i) ev.push_back(On(uint8_t(50u + i), 0u, 0, 40));
        if (loud) ev.push_back(On(120u, 1000u, 1, 127));
        return Play(core, ev, 2048u, 512u).l[1500];
    };
    CHECK(run(true, true) > run(true, false) + 0.1f);
    CHECK(run(false, true) > run(false, false) + 0.1f);
}

// The level of a constant sample 0.1 s into a note.
static float LevelAfterTenth(const TestFont& font, uint8_t key, uint8_t vel, bool released = false) {
    Core core;
    CHECK(core.Init(Config(16u), font.fonts));
    std::vector<RenderEvent> ev = {On(key, 0u, 0, vel)};
    if (released) ev.push_back(Off(key, 1000u));
    return Play(core, ev, 8192u, 512u).l[released ? 5800u : 4800u];
}
static float Decibels(float a, float b) { return 20.0f * std::log10(a / b); }

// An envelope's time is the time to -100 dB: a second long, it is at -10 after a tenth.
static void FadesTakeTheirTime() {
    TestFont font;
    const float full = LevelAfterTenth(font, 60, 127);
    font.data->regions[0].releaseVolEnv = 0;
    CHECK(std::fabs(Decibels(LevelAfterTenth(font, 60, 127, true), full) + 10.0f) < 0.02f);
    font.data->regions[0].decayVolEnv = 0;
    font.data->regions[0].sustainVolEnv = 1000;
    CHECK(std::fabs(Decibels(LevelAfterTenth(font, 60, 127), full) + 10.0f) < 0.02f);
}

// Keys above 60 hold and decay for less time, keys below for more.
static void HighKeysFadeFaster() {
    TestFont font;
    const float full = LevelAfterTenth(font, 60, 127);
    SFSampleRegion& r = font.data->regions[0];
    r.decayVolEnv = 0;
    r.sustainVolEnv = 1000;
    r.keyToDecay = 100;
    CHECK(std::fabs(Decibels(LevelAfterTenth(font, 60, 127), full) + 10.0f) < 0.02f);
    CHECK(std::fabs(Decibels(LevelAfterTenth(font, 72, 127), full) + 20.0f) < 0.02f);
    CHECK(std::fabs(Decibels(LevelAfterTenth(font, 48, 127), full) + 5.0f) < 0.02f);
    r.holdVolEnv = -4800;   // a sixteenth of a second at key 60, an eighth at 48
    r.keyToHold = 100;
    CHECK(std::fabs(Decibels(LevelAfterTenth(font, 60, 127), full) + 3.75f) < 0.02f);
    CHECK(LevelAfterTenth(font, 48, 127) == full);
}

// A velocity modulator on the attack: a hard hit gets there sooner.
static void VelocityMovesAttack() {
    TestFont font;
    const float full = LevelAfterTenth(font, 60, 127);
    SFSampleRegion& r = font.data->regions[0];
    r.attackVolEnv = 0;
    CHECK(std::fabs(LevelAfterTenth(font, 60, 127) / full - 0.1f) < 0.001f);
    r.attackMod = SFFilterMod{0x0002u, 0u, -1200};
    CHECK(std::fabs(LevelAfterTenth(font, 60, 127) / full - 0.2f) < 0.001f);
    r.attackMod.amount = -4800;
    CHECK(LevelAfterTenth(font, 60, 127) == full);
}

// The modulation envelope bends the pitch: an octave up at the start, home
// again after its decay, and back up again never.
static void SwoopsMoveThePitch() {
    if (g_gpu) return;   // the GPU stage plays notes unmodulated
    auto run = [&](uint8_t key, int16_t cents, uint32_t block, bool release = false) {
        TestFont font(12000, true);
        SFSampleRegion& r = font.data->regions[0];
        r.modEnvToPitch = cents;
        r.modGen[7] = -3986;   // decays in a tenth of a second
        r.modGen[8] = 1000;
        r.releaseVolEnv = 0;
        Core core;
        CHECK(core.Init(Config(16u), font.fonts));
        std::vector<RenderEvent> ev = {On(key, 0u)};
        if (release) ev.push_back(Off(key, 2000u));
        return Play(core, ev, 14400u, block);
    };
    const Out swoop = run(60u, 1200, 512u), octave = run(72u, 0, 512u);
    for (uint32_t i = 0u; i < 64u; ++i) CHECK(swoop.l[i] == octave.l[i]);
    auto cycles = [](const Out& o, uint32_t from, uint32_t to) {
        uint32_t n = 0u;
        for (uint32_t i = from + 1u; i < to; ++i) n += o.l[i - 1u] < 0.0f && o.l[i] >= 0.0f;
        return n;
    };
    // Cents fall in a straight line: 1.44 times the pitch on average on the way.
    const uint32_t down = cycles(swoop, 0u, 4800u);
    CHECK(down >= 68u && down <= 70u);
    CHECK(cycles(swoop, 4800u, 14400u) == 96u);
    // Whatever the block length, also across a release.
    CHECK(MaxDiff(swoop, run(60u, 1200, 100u)) < 1e-5f);
    CHECK(MaxDiff(run(60u, 1200, 512u, true), run(60u, 1200, 333u, true)) < 1e-5f);
}

// Tremolo: 10 dB up and down with the modulation LFO, 8.176 Hz when a font
// does not say how fast.
static void TremoloMovesTheLevel() {
    if (g_gpu) return;
    auto run = [&](int16_t depth, uint32_t block) {
        TestFont font;
        font.data->regions[0].modLfoToVolume = depth;
        font.data->regions[0].modGen[0] = -12000;
        Core core;
        CHECK(core.Init(Config(16u), font.fonts));
        return Play(core, {On(60u, 0u)}, 8192u, block);
    };
    const Out plain = run(0, 512u), tremolo = run(100, 512u);
    const uint32_t quarter = uint32_t(48000.0f / 8.176f / 4.0f);
    CHECK(std::fabs(Decibels(tremolo.l[quarter], plain.l[quarter]) - 10.0f) < 0.2f);
    CHECK(std::fabs(Decibels(tremolo.l[quarter * 2u], plain.l[quarter * 2u])) < 0.2f);
    CHECK(std::fabs(Decibels(tremolo.l[quarter * 3u], plain.l[quarter * 3u]) + 10.0f) < 0.2f);
    CHECK(MaxDiff(tremolo, run(100, 100u)) < 1e-5f);
}

// Short loops are copied out end to end; the output must not change beyond
// rounding, across pitches, a bend and a stolen voice's ghost.
static void UnrolledLoopsAreExact() {
    TestFont font(16384, true, 0, 200u);         // 200 frames, loop 50..150
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 24u; ++i) ev.push_back(On(uint8_t(30u + i * 3u), i * 97u));
    ev.push_back(Ev(RenderEventType::PitchBend, 0u, 0u, 90u, 1500u));
    for (uint32_t i = 0u; i < 24u; ++i) ev.push_back(Off(uint8_t(30u + i * 3u), 3000u + i * 61u));
    std::sort(ev.begin(), ev.end(), [](const RenderEvent& x, const RenderEvent& y) {
        return x.frameOffset < y.frameOffset;
    });
    auto run = [&](bool unroll, RenderBackend b) {
        CoreConfig c = Config(16u, b);           // 16 voices: steals and ghosts too
        c.unrollLoops = unroll;
        Core core;
        CHECK(core.Init(c, font.fonts));
        return Play(core, ev, 8192u, 256u);
    };
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
        const Out plain = run(false, b), unrolled = run(true, b);
        // Scalar: bit for bit.  SIMD chunks now break at other frames, and a
        // chunk's gain ladder rounds differently from single steps.
        CHECK(b == RenderBackend::Scalar ? MaxDiff(plain, unrolled) == 0.0f : MaxDiff(plain, unrolled) <= 1e-6f);
    }
}

// A controller resent at the value it already has must not change the sound:
// Black MIDIs resend volume and expression thousands of times a second.
static void RepeatedControllersAreFree() {
    TestFont font(16384, true, 0, 200u);
    auto run = [&](bool repeats, RenderBackend b) {
        std::vector<RenderEvent> ev;
        ev.push_back(CC(7u, 100u, 0u));
        for (uint32_t i = 0u; i < 24u; ++i) ev.push_back(On(uint8_t(30u + i * 3u), 1u + i * 97u));
        for (uint32_t i = 0u; i < 24u; ++i) ev.push_back(Off(uint8_t(30u + i * 3u), 3000u + i * 61u));
        ev.push_back(CC(7u, 80u, 4000u));        // a real change still lands
        if (repeats)
            for (uint32_t f = 5u; f < 8000u; f += 37u) {
                ev.push_back(CC(7u, f < 4000u ? 100u : 80u, f));
                ev.push_back(CC(11u, 127u, f));
            }
        std::stable_sort(ev.begin(), ev.end(), [](const RenderEvent& x, const RenderEvent& y) {
            return x.frameOffset < y.frameOffset;
        });
        Core core;
        CHECK(core.Init(Config(16u, b), font.fonts));
        return Play(core, ev, 8192u, 256u);
    };
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
        const Out plain = run(false, b), repeated = run(true, b);
        // Scalar: bit for bit.  SIMD chunks break at other frames than before.
        CHECK(b == RenderBackend::Scalar ? MaxDiff(plain, repeated) == 0.0f : MaxDiff(plain, repeated) <= 1e-6f);
    }
}

// Diagnostics: the core reports how many voices a pedal holds and how many
// are releasing.
// Reset All Controllers lets go of the wheel and the parameter selection, not of
// what an RPN has set: bend range and tuning stay (RP-015, and what Windows does).
static void ResetControllersKeepsTuning() {
    TestFont font(16384, true);
    std::vector<RenderEvent> plain = {CC(101, 0, 0), CC(100, 0, 0), CC(6, 12, 0),
                                      CC(101, 0, 0), CC(100, 2, 0), CC(6, 71, 0)};
    std::vector<RenderEvent> reset = plain;
    // The wheel goes back to the middle, and the data entry after it has nothing selected.
    for (const RenderEvent& e : {Ev(RenderEventType::PitchBend, 0, 0, 0, 0), CC(121, 0, 0), CC(6, 40, 0)})
        reset.push_back(e);
    for (std::vector<RenderEvent>* ev : {&plain, &reset}) {
        ev->push_back(On(60, 10));
        ev->push_back(Ev(RenderEventType::PitchBend, 0, 127, 127, 500));
    }
    Core a, b;
    CHECK(a.Init(Config(), font.fonts) && b.Init(Config(), font.fonts));
    CHECK(MaxDiff(Play(a, plain, 2048, 512), Play(b, reset, 2048, 512)) == 0.0f);
}

// A bank select waits for the program change that follows it.
static void BankWaitsForProgram() {
    TestFont font;
    SF2Data& d = *font.data;
    d.presetCount = 2u;
    d.presets[1] = d.presets[0];
    d.presets[1].bank = 8u;
    d.regions[1] = d.regions[0];
    d.regions[1].initialAttenuation = 200;
    d.regionCount = 2u;
    d.presetRegionStart[1] = 1u;
    d.presetRegionCount[1] = 1u;
    const auto level = [&](std::vector<RenderEvent> ev) {
        ev.push_back(On(60, 10));
        Core core;
        CHECK(core.Init(Config(), font.fonts));
        return Play(core, ev, 512, 512).l[400];
    };
    const RenderEvent program = Ev(RenderEventType::ProgramChange, 0, 0, 0, 0);
    const float first = level({}), other = level({CC(0, 8, 0), program});
    CHECK(first > 0.01f && other > 0.0f && other < 0.5f * first);
    CHECK(level({CC(0, 8, 0)}) == first);
    CHECK(level({CC(0, 8, 0), program, CC(0, 0, 0)}) == other);
}

// Universal and GS master volume: half way is -12 dB, the curve of CC7 and CC11.
static void MasterVolumeFollowsTheGmCurve() {
    TestFont font;
    const auto level = [&](std::vector<RenderEvent> ev) {
        ev.push_back(On(60, 10));
        Core core;
        CHECK(core.Init(Config(), font.fonts));
        return Play(core, ev, 512, 512).l[400];
    };
    const float full = level({}), half = level({Ev(RenderEventType::MasterVolume, 0, 0, 64, 0)});
    CHECK(std::fabs(half / full - 0.25f) < 1e-3f);
}

static void CountsVoiceStates() {
    TestFont font(16384, true);                  // looping: voices sustain
    Core core;
    CHECK(core.Init(Config(64u), font.fonts));
    std::vector<RenderEvent> ev;
    ev.push_back(CC(64u, 127u, 0u));
    for (uint8_t k = 0; k < 10u; ++k) ev.push_back(On(uint8_t(40u + k), 1u));
    for (uint8_t k = 0; k < 10u; ++k) ev.push_back(Off(uint8_t(40u + k), 100u));
    Play(core, ev, 1024u, 1024u);
    CHECK(core.Stats().held == 10u && core.Stats().releasing == 0u);
    Play(core, {CC(64u, 0u, 0u)}, 64u, 64u);       // shorter than the release
    CHECK(core.Stats().held == 0u && core.Stats().releasing == 10u);
}

// The voice limit changes live: raised, the pool grows to it; lowered, the
// quietest voices over it release quickly and new notes steal.
static void VoiceLimitChangesLive() {
    TestFont font;
    auto notes = [](uint32_t from, uint32_t n) {
        std::vector<RenderEvent> ev;
        for (uint32_t i = 0u; i < n; ++i) ev.push_back(On(uint8_t(i % 128u), from, uint8_t(i / 128u % 8u)));
        return ev;
    };
    Core core;
    CHECK(core.Init(Config(100u), font.fonts));
    Play(core, notes(0u, 500u), 256u, 256u);
    CHECK(core.Stats().active == 100u);
    core.SetVoiceLimit(300u);
    Play(core, notes(0u, 500u), 256u, 256u);
    CHECK(core.Stats().active == 300u);
    core.SetVoiceLimit(50u);
    Play(core, {}, 4096u, 256u);                 // the excess fades out quickly
    CHECK(core.Stats().active == 50u);
    Play(core, notes(0u, 600u), 256u, 256u);
    CHECK(core.Stats().active <= 50u);           // new notes steal, never add
}

// Notes that are fading already make room as fast as held ones when the limit
// comes down, instead of ringing on.
static void VoiceLimitShedsReleasedNotes() {
    TestFont font;
    font.data->regions[0].releaseVolEnv = 2400;   // 4 s
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 300u; ++i) ev.push_back(On(uint8_t(i % 128u), 0u, uint8_t(i / 128u)));
    for (uint32_t i = 0u; i < 300u; ++i) ev.push_back(Off(uint8_t(i % 128u), 100u, uint8_t(i / 128u)));
    Core core;
    CHECK(core.Init(Config(300u), font.fonts));
    Play(core, ev, 1024u, 256u);
    CHECK(core.Stats().active == 300u && core.Stats().releasing == 300u);
    core.SetVoiceLimit(50u);
    Play(core, {}, 4096u, 256u);
    CHECK(core.Stats().active == 50u);
}

// 31-EDO: key 155 is middle C (the same voice as key 60 in 12-EDO), key 158
// sounds 3 x 12/31 semitones above it, and the drum channel stays 12-EDO.
static void Edo31Tunes() {
    TestFont font(16384, true, 0, 40000u);       // 480 Hz sine at key 60
    auto play = [&](uint32_t edo, uint8_t key, uint8_t ch) {
        CoreConfig c = Config(16u);
        c.tuningEdo = edo;
        Core core;
        CHECK(core.Init(c, font.fonts));
        return Play(core, {On(key, 0u, ch)}, 8192u, 1024u);
    };
    auto hz = [](const Out& o) {
        uint32_t crossings = 0u;
        for (uint32_t i = 2049u; i < 8192u; ++i) crossings += (o.l[i - 1u] < 0.0f) != (o.l[i] < 0.0f);
        return crossings * 0.5 * 48000.0 / (8192.0 - 2049.0);
    };
    CHECK(MaxDiff(play(31u, 155u, 0u), play(12u, 60u, 0u)) == 0.0f);
    const double want = 480.0 * std::pow(2.0, (158.0 * 12.0 / 31.0 - 60.0) / 12.0);
    const double got = hz(play(31u, 158u, 0u));
    if (std::fabs(got / want - 1.0) > 0.01) std::fprintf(stderr, "  31-EDO key 158: %.1f Hz, want %.1f\n", got, want);
    CHECK(std::fabs(got / want - 1.0) <= 0.01);
    CHECK(MaxDiff(play(31u, 60u, 9u), play(12u, 60u, 9u)) == 0.0f);
}

static void PoolGrowsOnDemand() {
    TestFont font;
    auto notes = [](uint32_t from, uint32_t n) {
        std::vector<RenderEvent> ev;
        for (uint32_t i = 0u; i < n; ++i)
            ev.push_back(On(uint8_t(i % 128u), from + i % 1000u, uint8_t((i / 128u) % 8u)));  // no drums
        std::sort(ev.begin(), ev.end(), [](const RenderEvent& x, const RenderEvent& y) {
            return x.frameOffset < y.frameOffset;
        });
        return ev;
    };
    std::vector<RenderEvent> ev = notes(0u, 10000u), later = notes(4096u, 10000u);
    ev.insert(ev.end(), later.begin(), later.end());

    Core grown;
    CHECK(grown.Init(Config(2000000000u), font.fonts));
    Play(grown, {}, 64, 64);
    CHECK(grown.Stats().capacity <= 4096u);
    const Out a = Play(grown, ev, 8192, 2048);
    CHECK(grown.Stats().launches == 20000u);
    CHECK(grown.Stats().steals == 0u);
    CHECK(grown.Stats().dropped == 0u);
    CHECK(grown.Stats().active == 20000u);
    CHECK(grown.Stats().capacity >= 20000u);

    CoreConfig big = Config(2000000000u);
    big.initialVoices = 32768u;
    Core fixed;
    CHECK(fixed.Init(big, font.fonts));
    Play(fixed, {}, 64, 64);
    const Out b = Play(fixed, ev, 8192, 2048);
    CHECK(MaxDiff(a, b) == 0.0f);
}

// The one-region font with a second sample for the right side: the same
// region over a different tone, panned apart.  `gap` shifts the second start.
static void MakeStereo(TestFont& f, int16_t panL, int16_t panR, uint32_t gap = 0u) {
    const uint32_t n = f.fonts.frames;
    f.store.assign(size_t(n) * 2u + gap + 8u, 0);
    for (uint32_t i = 0u; i < n; ++i) {
        f.store[i] = int16_t(12000 * std::sin(6.283185307 * i / 100.0));
        f.store[n + gap + i] = int16_t(9000 * std::sin(6.283185307 * i / 50.0 + 1.0));
    }
    SF2Data& d = *f.data;
    d.sampleCount = 2u;
    d.samples[1] = d.samples[0];
    d.samples[1].start += n + gap;
    d.samples[1].end += n + gap;
    d.regions[1] = d.regions[0];
    d.regions[1].sampleIndex = 1;
    d.regions[0].pan = panL;
    d.regions[1].pan = panR;
    d.regions[1].startOffset += int32_t(n + gap);
    d.regions[1].endOffset += int32_t(n + gap);
    d.regions[1].loopStartOffset += int32_t(n + gap);
    d.regions[1].loopEndOffset += int32_t(n + gap);
    d.regionCount = 2u;
    d.presetRegionCount[0] = 2u;
    d.sampleData = f.store.data();
    d.sampleDataFrames = n * 2u + gap;
    f.fonts.samples = f.store.data();
    f.fonts.frames = n * 2u + gap;
}

// A stereo pair renders as one record; it must sound like the two voices it
// stands for: every kernel, pan, filter, loop, vibrato, ghosts and tails.
static void StereoPairsMatchSingles() {
    struct Case { int16_t panL, panR; int fc; uint8_t loop; int16_t vib; bool low; uint32_t gap; };
    const Case cases[] = {
        {-500, 500, 0, 1, 0, false, 0},   {500, -500, 0, 1, 0, false, 1},   {-300, 200, 0, 1, 50, false, 0},
        {-500, 500, 7000, 1, 0, false, 0}, {-500, 500, 2000, 0, 0, false, 3}, {-500, 500, 0, 0, 0, false, 0},
        {-500, 500, 0, 0, 0, true, 0},    {-500, 500, 0, 0, 0, true, 1},    {-200, 500, 7000, 0, 0, true, 3},
    };
    std::vector<RenderEvent> ev = Song();
    ev.insert(ev.begin(), CC(1, 90, 0, 1));
    ev.insert(ev.begin(), CC(10, 20, 0, 2));
    ev.push_back(CC(120, 0, 3950, 3));
    int at = 0;
    for (const Case& c : cases) {
        TestFont font(12000, true, c.vib, c.low ? 40000u : 4000u);
        SFSampleRegion& r = font.data->regions[0];
        r.releaseVolEnv = -1200;
        r.loopMode = c.loop;
        if (c.fc) { r.filterType = uint8_t(FilterType::LowPass2Pole); r.initialFilterFc = int16_t(c.fc); }
        MakeStereo(font, c.panL, c.panR, c.gap);
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
            CoreConfig cfg = Config(256u, b);
            cfg.performance = cfg.quarterRateTails = cfg.shrunkSamples = c.low;
            cfg.lowRateMaxHz = 22050.0f;
            Core pair, single;
            CHECK(pair.Init(cfg, font.fonts));
            cfg.pairStereo = false;
            CHECK(single.Init(cfg, font.fonts));
            const Out p = Play(pair, ev, 8192, 512), q = Play(single, ev, 8192, 512);
            const float d = MaxDiff(p, q);
            if (d > 1e-5f) std::printf("  case %d backend %d: %g at %zu\n", at, int(b), d, g_diffAt);
            CHECK(d <= 1e-5f);
            CHECK(single.Stats().launches == pair.Stats().launches);
            CHECK(single.Stats().active == pair.Stats().active);
            CHECK(single.Stats().pairs == 0u);
            CHECK(pair.Stats().pairs * 2u == pair.Stats().active || g_gpu);
            CHECK(pair.Stats().pairs > 0u || pair.Stats().active == 0u || g_gpu);
            if (c.low) CHECK(pair.Stats().quarterRateBlocks > 0u);
        }
        ++at;
    }
}

// A font whose notes run through a low-pass and fade out over 250 ms.
static void Filtered(TestFont& f, bool stereo, int16_t fc = 7000, int16_t q = 100) {
    SFSampleRegion& r = f.data->regions[0];
    r.filterType = uint8_t(FilterType::LowPass2Pole);
    r.initialFilterFc = fc;
    r.initialFilterQ = q;
    r.releaseVolEnv = -2400;
    if (stereo) MakeStereo(f, -300, 500);
}
static std::vector<RenderEvent> Chords() {
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < 24u; ++i) ev.push_back(On(uint8_t(40u + i), i * 11u, uint8_t(i % 4u), uint8_t(60u + i)));
    for (uint32_t i = 0u; i < 24u; i += 2u) ev.push_back(Off(uint8_t(40u + i), 3000u + i * 13u, uint8_t(i % 4u)));
    return ev;
}
static Out PlayRows(const TestFont& font, const std::vector<RenderEvent>& ev, RenderBackend b, bool rows, uint32_t block,
                    CoreStats* st = nullptr, uint32_t voices = 256u) {
    CoreConfig c = Config(voices, b);
    c.filterRows = rows;
    Core core;
    CHECK(core.Init(c, font.fonts));
    const Out o = Play(core, ev, 8192u, block);
    if (st) *st = core.Stats();
    return o;
}
constexpr RenderBackend kSimd[] = {RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512};

// How far apart two renders are, against the loudest sample.
static float Apart(const Out& a, const Out& b) {
    float peak = 0.0f;
    for (size_t i = 0; i < b.l.size(); ++i) peak = (std::max)({peak, std::fabs(b.l[i]), std::fabs(b.r[i])});
    CHECK(peak > 0.0f);
    const float d = MaxDiff(a, b) / peak;
    if (std::getenv("SVMS_SHOW_DIFFS")) std::printf("  apart %g of %g\n", d, peak);
    return d;
}

// What rows may differ from voices rendered one by one: rows run the plain
// recurrence like the scalar build, which rounds differently from the chunked
// filter (most without fused multiply-adds), so no more than that build does.
static float RowLimit(const TestFont& font, const Out& oneByOne) {
    return (std::max)(2e-5f, 1.2f * Apart(PlayRows(font, Chords(), RenderBackend::Scalar, false, 512u), oneByOne));
}

// Filtered voices in rows sound like the same voices one at a time.
static void RowsMatchOneByOne() {
    for (bool stereo : {false, true}) {
        TestFont font(12000, true);
        Filtered(font, stereo);
        for (RenderBackend b : kSimd) {
            CoreStats on, off;
            const Out a = PlayRows(font, Chords(), b, true, 512u, &on), z = PlayRows(font, Chords(), b, false, 512u, &off);
            CHECK(Apart(a, z) <= RowLimit(font, z));
            CHECK(on.rowBlocks > 100u);
            CHECK(off.rowBlocks == 0u);
            CHECK(on.active == off.active && on.voiceSamples == off.voiceSamples);
        }
        CoreStats st;
        PlayRows(font, Chords(), RenderBackend::Scalar, true, 512u, &st);
        CHECK(st.rowBlocks == 0u);
    }
}

// Controllers, bends, vibrato and steals take a voice out of its row and back.
static void RowsSurviveControllers() {
    std::vector<RenderEvent> ev = Chords();
    for (uint32_t i = 0u; i < 12u; ++i) {
        const uint8_t c = uint8_t(i % 4u);
        const uint32_t at = 700u + i * 531u;
        ev.push_back(i % 4u == 0u ? CC(7, uint8_t(50 + 5 * i), at, c) : i % 4u == 1u ? CC(10, uint8_t(10 * i), at, c)
                   : i % 4u == 2u ? Ev(RenderEventType::PitchBend, c, 0, uint8_t(40 + 4 * i), at) : CC(1, i < 8u ? 80 : 0, at, c));
        if (i > 6u) ev.push_back(On(uint8_t(70u + i), at + 9u, c));
    }
    std::stable_sort(ev.begin(), ev.end(), [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
    for (bool stereo : {false, true}) {
        TestFont font(12000, true, 50);
        Filtered(font, stereo);
        const Out ref = PlayRows(font, ev, RenderBackend::Scalar, true, 512u, nullptr, 20u);
        for (RenderBackend b : kSimd) {
            CoreStats st;
            const Out o = PlayRows(font, ev, b, true, 512u, &st, 20u);
            CHECK(MaxDiff(ref, o) <= 2e-4f);
            CHECK(st.rowBlocks > 0u && st.steals > 0u);
        }
    }
}

static void RowsAnyBlockLength() {
    TestFont font(12000, true);
    Filtered(font, true);
    for (RenderBackend b : kSimd) {
        const Out ref = PlayRows(font, Chords(), b, true, 512u);
        const float limit = RowLimit(font, PlayRows(font, Chords(), b, false, 512u));
        for (uint32_t block : {64u, 100u, 441u, 1000u, 4096u}) CHECK(Apart(PlayRows(font, Chords(), b, true, block), ref) <= limit);
    }
}

// Notes whose pitch and level move stay in their rows.
static void RowsCarryPitchAndTremolo() {
    for (bool stereo : {false, true}) {
        TestFont font(12000, true);
        SFSampleRegion& r = font.data->regions[0];
        r.modEnvToPitch = 1200;
        r.modLfoToVolume = 100;
        r.modGen[7] = -3986;
        r.modGen[8] = 1000;
        Filtered(font, stereo);
        for (RenderBackend b : kSimd) {
            CoreStats st;
            const Out a = PlayRows(font, Chords(), b, true, 512u, &st);
            const Out z = PlayRows(font, Chords(), b, false, 512u);
            CHECK(Apart(a, z) <= RowLimit(font, z));
            CHECK(st.rowBlocks > 100u);
        }
    }
}

static void RowsLeavePlainFontsAlone() {
    TestFont font(12000, true);
    for (RenderBackend b : kSimd) {
        CoreStats st;
        const Out a = PlayRows(font, Song(), b, true, 512u, &st);
        CHECK(MaxDiff(a, PlayRows(font, Song(), b, false, 512u)) == 0.0f);
        CHECK(st.rowBlocks == 0u);
    }
}

// Performance mode: a voice at full rate rides a row, one at a low rate does
// not, and a voice may change between the two.
static void RowsBesideLowRates() {
    for (bool stereo : {false, true}) {
        TestFont font(12000, true, 0, 40000u);
        Filtered(font, stereo, 7000, 0);   // (a ringing filter keeps the full rate)
        const auto play = [&](RenderBackend b, bool rows, CoreStats& st) {
            CoreConfig c = Config(256u, b);
            c.performance = c.halfRateTails = c.quarterRateTails = c.lowRateHeld = true;
            c.lowRateMaxHz = 2000.0f;
            c.filterRows = rows;
            Core core;
            CHECK(core.Init(c, font.fonts));
            std::vector<RenderEvent> ev = Chords();
            ev.push_back(Ev(RenderEventType::PitchBend, 1, 0, 127, 5000u));   // a brighter tail may leave the low rate
            const Out o = Play(core, ev, 8192u, 512u);
            st = core.Stats();
            return o;
        };
        for (RenderBackend b : kSimd) {
            CoreStats on, off;
            const Out a = play(b, true, on), z = play(b, false, off);
            CHECK(Apart(a, z) <= 2e-5f);
            CHECK(on.rowBlocks > 0u);
            CHECK(on.halfRateBlocks + on.quarterRateBlocks > 0u);
            CHECK(on.halfRateBlocks == off.halfRateBlocks && on.quarterRateBlocks == off.quarterRateBlocks);
        }
    }
}

// A font whose sample is noise (every frequency for a filter to move over)
// and whose modulation envelope and LFO move a low-pass.
struct Sweep {
    int fc = 4000, q = 60, env = 0, lfo = 0;
    int decay = -3986, sustain = 1000, release = -3986, attack = -12000;   // timecents, per mille down
    bool stereo = false;
    uint32_t rate = 48000u;
};
static void MakeSweep(TestFont& f, const Sweep& w) {
    uint32_t seed = 7u;
    for (uint32_t i = 0u; i < f.fonts.frames; ++i) { seed = seed * 1664525u + 1013904223u; f.store[i] = int16_t(int32_t(seed) >> 18); }
    SFSampleRegion& r = f.data->regions[0];
    r.filterType = uint8_t(FilterType::LowPass2Pole);
    r.initialFilterFc = int16_t(w.fc);
    r.initialFilterQ = int16_t(w.q);
    r.modEnvToFilterFc = int16_t(w.env);
    r.modLfoToFilterFc = int16_t(w.lfo);
    r.modGen[5] = int16_t(w.attack);
    r.modGen[7] = int16_t(w.decay);
    r.modGen[8] = int16_t(w.sustain);
    r.modGen[9] = int16_t(w.release);
    r.releaseVolEnv = 0;
    if (w.stereo) {
        const std::vector<int16_t> noise(f.store.begin(), f.store.begin() + f.fonts.frames);
        MakeStereo(f, -300, 500);
        for (size_t i = 0u; i < noise.size(); ++i) { f.store[i] = noise[i]; f.store[noise.size() + i] = noise[noise.size() - 1u - i]; }
    }
}
static Out PlaySweep(const Sweep& w, const std::vector<RenderEvent>& ev, uint32_t total, uint32_t block,
                     RenderBackend b = RenderBackend::Scalar, bool rows = true, CoreStats* st = nullptr, uint32_t voices = 64u) {
    TestFont font;
    MakeSweep(font, w);
    CoreConfig c = Config(voices, b);
    c.sampleRate = w.rate;
    c.filterRows = rows;
    Core core;
    CHECK(core.Init(c, font.fonts));
    const Out o = Play(core, ev, total, block);
    if (st) *st = core.Stats();
    return o;
}

// The cutoff table gives the plain filter for every cent, except where rounding
// makes that one swell by itself: there the table's does not, and its level
// (a0) is the same.
static void CutoffTableMatchesTheFilter() {
    const auto stable = [](double b1, double b2) { return b2 < 1.0 && 1.0 + b1 + b2 > 0.0 && 1.0 - b1 + b2 > 0.0; };
    for (uint32_t rate : {22050u, 44100u, 48000u, 192000u}) {
        CutoffTable table;
        table.Build(rate);
        uint32_t nudged = 0u;
        bool same = true, steady = true;
        for (int q : {0, 100, 600, 960})
            for (int cents = -12000; cents <= 13500; ++cents) {
                const PreparedVoiceFilter f = PrepareVoiceLowPass(uint8_t(FilterType::LowPass2Pole), int16_t(cents), int16_t(q), rate);
                if (!f.enabled || size_t(cents + 12000) >= table.tangent.size()) continue;
                float a0, b1, b2;
                table.At(cents, QInverse(q), a0, b1, b2);
                const bool plain = stable(f.b1, f.b2);
                nudged += !plain;
                steady = steady && stable(b1, b2);
                same = same && a0 == f.a0 && (!plain || (b1 == f.b1 && b2 == f.b2)) &&
                       std::fabs(b1 - f.b1) < 1e-6f && std::fabs(b2 - f.b2) < 1e-6f;
            }
        CHECK(same);
        CHECK(steady);
        CHECK(nudged > 0u);
    }
}

// The modulation envelope and LFO move the cutoff in a straight line of cents,
// read every 64 frames of the core's clock; worked out here frame by frame
// from the same note without a filter.
static void SweepsMoveTheFilter() {
    if (g_gpu) return;   // the GPU stage plays notes unmodulated
    for (const Sweep& w : {Sweep{4000, 60, 4800, 0}, Sweep{9000, 0, -5000, 0}, Sweep{6000, 100, 0, 2400}, Sweep{5000, 0, 3000, -1200, -3986, 400}}) {
        for (uint32_t start : {0u, 37u}) {
            const Out got = PlaySweep(w, {On(60, start)}, 9600u, 512u);
            TestFont plain;
            MakeSweep(plain, w);
            SFSampleRegion& r = plain.data->regions[0];
            r.filterType = uint8_t(FilterType::None);
            r.modEnvToFilterFc = r.modLfoToFilterFc = 0;
            Core core;
            CHECK(core.Init(Config(), plain.fonts));
            const Out dry = Play(core, {On(60, start)}, 9600u, 512u);
            const uint32_t decay = uint32_t(std::pow(2.0f, float(w.decay) / 1200.0f) * 48000.0f);
            double z1 = 0.0, z2 = 0.0, worst = 0.0, peak = 0.0;
            PreparedVoiceFilter f;
            for (uint32_t n = start; n < 9600u; ++n) {
                if (n == start || n % 64u == 0u) {
                    const double age = double(n - start);
                    const double level = (std::max)(1.0 - w.sustain / 1000.0, 1.0 - age / decay);
                    double turn = age * 8.176 / 48000.0;
                    turn = 4.0 * (turn - std::floor(turn));
                    const double lfo = turn < 1.0 ? turn : turn < 3.0 ? 2.0 - turn : turn - 4.0;
                    f = PrepareVoiceLowPass(uint8_t(FilterType::LowPass2Pole), int16_t(std::lround(w.fc + level * w.env + lfo * w.lfo)), int16_t(w.q), 48000u);
                }
                const double x = dry.l[n], y = x * f.a0 + z1;
                z1 = 2.0 * x * f.a0 + z2 - f.b1 * y;
                z2 = x * f.a0 - f.b2 * y;
                worst = (std::max)(worst, std::fabs(y - got.l[n]));
                peak = (std::max)(peak, std::fabs(y));
            }
            if (worst > 1e-3 * peak) std::printf("  fc %d env %d lfo %d start %u: off by %g of %g\n", w.fc, w.env, w.lfo, start, worst, peak);
            CHECK(worst <= 1e-3 * peak);   // (a cent of rounding may fall either way)
        }
    }
    // Once the envelope has run out the note is the plain filtered one.
    const Out moved = PlaySweep({4000, 60, 4800, 0}, {On(60, 0)}, 14400u, 512u), still = PlaySweep({4000, 60, 0, 0}, {On(60, 0)}, 14400u, 512u);
    float early = 0.0f, late = 0.0f;
    for (uint32_t n = 0u; n < 2400u; ++n) early = (std::max)(early, std::fabs(moved.l[n] - still.l[n]));
    for (uint32_t n = 9600u; n < 14400u; ++n) late = (std::max)(late, std::fabs(moved.l[n] - still.l[n]));
    CHECK(early > 0.01f && late < 1e-5f);
}

// Whatever the block length, also across a release and a steal.
static void SweepAnyBlockLength() {
    if (g_gpu) return;
    const std::vector<RenderEvent> ev = {On(60, 5), On(64, 300), On(67, 301), Off(60, 1500), On(55, 2100), On(57, 2131), Off(64, 2500)};
    const std::vector<RenderEvent> steal = {On(60, 5), On(64, 1500), Off(64, 2900), On(67, 3333)};   // one note at a time
    for (const Sweep& w : {Sweep{4000, 60, 4800, 0}, Sweep{4000, 0, 4800, 1200, -3986, 500}, Sweep{4000, 0, 4800, 0, -7000, 500}})
        for (bool stereo : {false, true}) {
            Sweep x = w;
            x.stereo = stereo;
            const uint32_t one = stereo ? 2u : 1u;
            const Out ref = PlaySweep(x, ev, 8192u, 512u);
            const Out ref1 = PlaySweep(x, steal, 8192u, 512u, RenderBackend::Scalar, true, nullptr, one);
            for (uint32_t block : {64u, 100u, 1000u, 4096u}) {
                CHECK(MaxDiff(ref, PlaySweep(x, ev, 8192u, block)) <= 1e-5f);
                CHECK(MaxDiff(ref1, PlaySweep(x, steal, 8192u, block, RenderBackend::Scalar, true, nullptr, one)) <= 1e-5f);
            }
        }
}

static void ExtremeSweepsStayBounded() {
    if (g_gpu) return;
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512})
        for (int env : {-12000, 12000})
            for (int fc : {1500, 13500})
                for (uint32_t rate : {22050u, 48000u}) {
                    Sweep w{fc, 960, env, 0, -7000};
                    w.rate = rate;
                    const Out o = PlaySweep(w, {On(60, 0), On(72, 100), Off(60, 3000)}, 8192u, 512u, b);
                    float peak = 0.0f;
                    bool finite = true;
                    for (float x : o.l) { finite = finite && std::isfinite(x); peak = (std::max)(peak, std::fabs(x)); }
                    if (!finite || peak > 64.0f) std::printf("  backend %d env %d fc %d rate %u: peak %g\n", int(b), env, fc, rate, peak);
                    CHECK(finite && peak < 64.0f && peak > 0.0f);
                }
}

// A long note whose envelope asks for a cutoff far below hearing: the filter
// must not swell by itself, however long the note is held.
static void HeldLowSweepsStayQuiet() {
    if (g_gpu) return;
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512})
        for (int env : {-5000, -12000})
            for (uint32_t rate : {22050u, 48000u, 192000u}) {
                Sweep w{1500, 0, env, 0, -3986, 0};
                w.rate = rate;
                const Out o = PlaySweep(w, {On(60, 0), On(72, 100)}, 3u * rate, 2048u, b);
                float peak = 0.0f;
                for (float x : o.l) peak = std::isfinite(x) ? (std::max)(peak, std::fabs(x)) : 1e9f;
                if (peak > 1.0f) std::printf("  backend %d env %d rate %u: peak %g\n", int(b), env, rate, peak);
                CHECK(peak < 1.0f && peak > 0.0f);
            }
}

// The release finds the filter where it stood, also when the envelope came to
// rest only just before the end of a block.
static void RestingSweepsReleaseAlike() {
    if (g_gpu) return;
    for (int decay = -7000; decay <= -6000; decay += 20)
        for (uint32_t off : {4008u, 4016u, 4024u}) {
            const Sweep w{4000, 0, 4800, 0, decay, 500};
            const Out ref = PlaySweep(w, {On(60, 5), Off(60, off)}, 6144u, 64u);
            for (uint32_t block : {100u, 480u, 1000u})
                CHECK(MaxDiff(ref, PlaySweep(w, {On(60, 5), Off(60, off)}, 6144u, block)) <= 1e-5f);
        }
}

// Fonts and rates change under moving notes: they fade, and the next note is
// the one a new core plays.
static void SweepSurvivesFontAndRateChange() {
    if (g_gpu) return;
    TestFont a, b;
    MakeSweep(a, {4000, 60, 4800, 0});
    MakeSweep(b, {7000, 0, -3000, 600});
    CoreConfig c = Config();
    Core core;
    CHECK(core.Init(c, a.fonts));
    Play(core, {On(60, 0), On(64, 10)}, 1024u, 512u);
    core.SetFonts(b.fonts);
    Play(core, {}, 512u, 512u);
    CHECK(core.Stats().active == 0u);
    Play(core, {On(60, 0)}, 1024u, 512u);
    core.SetSampleRate(22050u);
    Play(core, {}, 512u, 512u);
    CHECK(core.Stats().active == 0u);
    const Out got = Play(core, {On(62, 0)}, 4096u, 512u);
    c.sampleRate = 22050u;
    Core ref;
    CHECK(ref.Init(c, b.fonts));
    CHECK(MaxDiff(got, Play(ref, {On(62, 0)}, 4096u, 512u)) == 0.0f);
}

// Performance mode drops a filter that is open, unless it moves shut.
static void OpenFilterThatMovesStays() {
    if (g_gpu) return;
    const auto play = [](int env, bool filter) {
        TestFont f;
        MakeSweep(f, {13500, 0, env, 0, -3986, 500});
        if (!filter) f.data->regions[0].filterType = uint8_t(FilterType::None), f.data->regions[0].modEnvToFilterFc = 0;
        CoreConfig c = Config();
        c.performance = true;
        Core core;
        CHECK(core.Init(c, f.fonts));
        return Play(core, {On(60, 0)}, 4096u, 512u);
    };
    const Out plain = play(0, false);
    CHECK(MaxDiff(play(2000, true), plain) == 0.0f);
    CHECK(MaxDiff(play(-6000, true), plain) > 0.01f);
}

// Moving low-passes ride the rows too, and sound like the scalar build's.
static void SweepsRideTheRows() {
    if (g_gpu) return;
    for (const Sweep& w : {Sweep{4000, 60, 4800, 0, -2700, 500}, Sweep{6000, 0, -3000, 900}})
        for (bool stereo : {false, true}) {
            Sweep x = w;
            x.stereo = stereo;
            const Out ref = PlaySweep(x, Chords(), 8192u, 512u);
            for (RenderBackend b : kSimd)
                for (uint32_t block : {100u, 512u, 1000u}) {
                    CoreStats st;
                    const Out o = PlaySweep(x, Chords(), 8192u, block, b, true, &st);
                    CHECK(Apart(o, ref) <= 2e-4f);
                    CHECK(st.rowBlocks > 100u);
                }
        }
}

// Once the envelope stands still the note is one like any other: it shares,
// and its release moves the filter again.
static void RestingSweepsShare() {
    if (g_gpu) return;
    Sweep w{4000, 60, 4800, 0, -5000, 500};
    w.release = -2400;
    std::vector<RenderEvent> ev;
    for (uint8_t c = 0u; c < 8u; ++c) ev.push_back(On(60, 0, c));
    const std::vector<RenderEvent> hold = ev;
    ev.push_back(Off(60, 6000, 3));
    ev.push_back(Off(60, 6100, 5));
    for (bool stereo : {false, true}) {
        w.stereo = stereo;
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
            CoreStats st;
            PlaySweep(w, hold, 8192u, 512u, b, true, &st);
            CHECK(st.rendered == 1u && st.active == (stereo ? 16u : 8u));
            // One by one the notes never share: the same sound.
            TestFont font;
            MakeSweep(font, w);
            CoreConfig c = Config(64u, b);
            c.shareVoices = c.stackNotes = false;
            Core apart;
            CHECK(apart.Init(c, font.fonts));
            CHECK(Apart(PlaySweep(w, ev, 12288u, 512u, b), Play(apart, ev, 12288u, 512u)) <= 2e-4f);
        }
        // The release starts from the same place whatever the block length.
        const Out ref = PlaySweep(w, ev, 12288u, 512u);
        for (uint32_t block : {64u, 100u, 1000u, 4096u}) CHECK(Apart(PlaySweep(w, ev, 12288u, block), ref) <= 1e-5f);
    }
}

// Notes whose filters move alike share a voice while they move, through a
// release too; one let go at another time has a filter of its own.
static void MovingSweepsShare() {
    if (g_gpu) return;
    Sweep w{4000, 60, 4800, 0, 1200, 500};
    w.release = 7973;   // (FluidR3's piano: 100 s, so its released notes never stand still)
    std::vector<RenderEvent> held;
    for (uint8_t c = 0u; c < 8u; ++c) held.push_back(On(60, 0, c));
    std::vector<RenderEvent> together = held, apart = held, close = held, later = held;
    for (uint8_t c = 0u; c < 8u; ++c) together.push_back(Off(60, 3000, c));
    apart.push_back(Off(60, 3000, 3));
    // Let go 50 frames apart, a filter closing over 100 s has not moved yet.
    for (uint8_t c = 0u; c < 8u; ++c) close.push_back(Off(60, 3000u + 50u * c, c));
    // Half of them two blocks later, and a filter that closes in a second.
    for (uint8_t c = 0u; c < 8u; ++c) later.push_back(Off(60, c < 4u ? 3000u : 4100u, c));
    for (bool stereo : {false, true}) {
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
            Sweep top = w;   // (stands at its peak until the release)
            top.sustain = 0;
            top.env = 400;
            const auto check = [&](const std::vector<RenderEvent>& ev, uint32_t want, Sweep x) {
                CoreStats st;
                x.stereo = stereo;
                const Out o = PlaySweep(x, ev, 8192u, 512u, b, true, &st);
                CHECK(st.rendered == want && st.active == (stereo ? 16u : 8u));
                TestFont font;
                MakeSweep(font, x);
                CoreConfig c = Config(64u, b);
                c.shareVoices = c.stackNotes = false;
                Core alone;
                CHECK(alone.Init(c, font.fonts));
                CHECK(Apart(o, Play(alone, ev, 8192u, 512u)) <= 2e-4f);
            };
            check(held, 1u, w);
            check(together, 1u, w);
            check(apart, 2u, w);
            check(close, 1u, top);
            top.release = 0;
            top.env = 4800;
            check(later, 2u, top);
        }
    }
}

// Performance mode: held notes at rest and tails whose envelope has run out
// take low rates with the filter of where they came to rest.
static void RestingSweepsGoLowRate() {
    if (g_gpu) return;
    for (bool stereo : {false, true}) {
        Sweep w{7000, 0, 1500, 0, -5000, 500};   // (a lower filter rings too long for a low rate)
        w.release = -5000;
        w.stereo = stereo;
        TestFont font(16384, true, 0, 40000u);
        SFSampleRegion& r = font.data->regions[0];
        r.filterType = uint8_t(FilterType::LowPass2Pole);
        r.initialFilterFc = int16_t(w.fc);
        r.modEnvToFilterFc = int16_t(w.env);
        r.modGen[7] = r.modGen[9] = -5000;
        r.modGen[8] = 500;
        r.releaseVolEnv = 0;
        if (stereo) MakeStereo(font, -300, 500);
        const auto play = [&](bool low, bool held, CoreStats& st) {
            CoreConfig c = Config(16u);
            c.performance = true;
            c.halfRateTails = c.quarterRateTails = low;
            c.lowRateHeld = held;
            c.lowRateMaxHz = 8000.0f;
            Core core;
            CHECK(core.Init(c, font.fonts));
            const Out o = Play(core, {On(60, 0), Off(60, 8192)}, 24576u, 1024u);
            st = core.Stats();
            return o;
        };
        CoreStats full, tail, both;
        const Out ref = play(false, false, full), t = play(true, false, tail), h = play(true, true, both);
        CHECK(full.halfRateBlocks + full.quarterRateBlocks == 0u);
        CHECK(tail.halfRateBlocks + tail.quarterRateBlocks > 0u);
        CHECK(both.halfRateBlocks + both.quarterRateBlocks > tail.halfRateBlocks + tail.quarterRateBlocks);
        CHECK(Apart(t, ref) <= 2e-2f && Apart(h, ref) <= 2e-2f);
    }
}

// Two copies of a note share a voice; letting one go moves only its filter.
static void OneOfTwoSweepsReleases() {
    if (g_gpu) return;
    Sweep w{4000, 60, 4800, 0, -5000, 500};
    w.release = -2400;
    const std::vector<RenderEvent> ev = {On(60, 0), On(60, 0), Off(60, 6000)};
    for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
        TestFont font;
        MakeSweep(font, w);
        CoreConfig c = Config(16u, b);
        Core stacked, single;
        CHECK(stacked.Init(c, font.fonts));
        c.stackNotes = c.shareVoices = false;
        CHECK(single.Init(c, font.fonts));
        CHECK(Apart(Play(stacked, ev, 12288u, 512u), Play(single, ev, 12288u, 512u)) <= 2e-4f);
    }
}

// A font adds a preset's filter movement to its instrument's; the sum stays
// within the 12000 cents the format allows (FluidR3 has one of 34000, which
// would come out negative in 16 bits).
static void FilterSumsStayInRange() {
    std::vector<uint8_t> file;
    const auto put = [](std::vector<uint8_t>& b, uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) b.push_back(i < 4 ? uint8_t(v >> (8 * i)) : uint8_t(0u)); };
    const auto name = [](std::vector<uint8_t>& b, const char* s) { for (size_t i = 0u, n = std::strlen(s); i < 20u; ++i) b.push_back(i < n ? uint8_t(s[i]) : 0u); };
    const auto chunk = [&](std::vector<uint8_t>& to, const char* id, const std::vector<uint8_t>& data) {
        to.insert(to.end(), id, id + 4);
        put(to, uint32_t(data.size()), 4);
        to.insert(to.end(), data.begin(), data.end());
    };
    const auto list = [&](std::vector<uint8_t>& to, const char* type, const std::vector<uint8_t>& chunks) {
        std::vector<uint8_t> data(type, type + 4);
        data.insert(data.end(), chunks.begin(), chunks.end());
        chunk(to, "LIST", data);
    };
    const auto gens = [&](std::initializer_list<std::pair<int, int>> g) {
        std::vector<uint8_t> b;
        for (const auto& x : g) { put(b, uint32_t(x.first), 2); put(b, uint32_t(uint16_t(x.second)), 2); }
        put(b, 0u, 4);
        return b;
    };
    std::vector<uint8_t> info, sdta, pdta, b;
    put(b, 2u, 2); put(b, 1u, 2); chunk(info, "ifil", b);
    chunk(info, "INAM", {'t', 0u});
    chunk(sdta, "smpl", std::vector<uint8_t>(2u * (1000u + 46u), uint8_t(1u)));
    b.clear(); name(b, "p"); put(b, 0u, 18); name(b, "EOP"); put(b, 0u, 4); put(b, 1u, 2); put(b, 0u, 12); chunk(pdta, "phdr", b);
    b.clear(); put(b, 0u, 4); put(b, 3u, 2); put(b, 0u, 2); chunk(pdta, "pbag", b);
    chunk(pdta, "pmod", std::vector<uint8_t>(10u, uint8_t(0u)));
    chunk(pdta, "pgen", gens({{10, -9000}, {11, 24000}, {41, 0}}));
    b.clear(); name(b, "i"); put(b, 0u, 2); name(b, "EOI"); put(b, 1u, 2); chunk(pdta, "inst", b);
    b.clear(); put(b, 0u, 4); put(b, 3u, 2); put(b, 0u, 2); chunk(pdta, "ibag", b);
    chunk(pdta, "imod", std::vector<uint8_t>(10u, uint8_t(0u)));
    chunk(pdta, "igen", gens({{10, -9000}, {11, 10000}, {53, 0}}));
    b.clear(); name(b, "s"); put(b, 0u, 4); put(b, 1000u, 4); put(b, 100u, 4); put(b, 900u, 4); put(b, 48000u, 4); put(b, 60u, 2); put(b, 0u, 2); put(b, 1u, 2);
    name(b, "EOS"); put(b, 0u, 26); chunk(pdta, "shdr", b);
    std::vector<uint8_t> body{'s', 'f', 'b', 'k'};
    list(body, "INFO", info); list(body, "sdta", sdta); list(body, "pdta", pdta);
    chunk(file, "RIFF", body);
    const char* dir = std::getenv("TEMP");
    const std::string path = std::string(dir ? dir : ".") + "/svms_v4_filter_sums.sf2";
    FILE* f = std::fopen(path.c_str(), "wb");
    CHECK(f != nullptr);
    if (!f) return;
    std::fwrite(file.data(), 1u, file.size(), f);
    std::fclose(f);
    std::unique_ptr<SF2Data> data(new SF2Data());
    const bool loaded = sf2_load(path.c_str(), data.get());
    std::remove(path.c_str());
    CHECK(loaded);
    if (!loaded) return;
    sf2_build_regions(data.get());
    CHECK(data->regionCount == 1u);
    CHECK(data->regions[0].modEnvToFilterFc == 12000);
    CHECK(data->regions[0].modLfoToFilterFc == -12000);
}

// SoundFonts are tuned for hardware that applied 40 % of their initial
// attenuation; an SFZ's volume is in real decibels.
static void SoundFontAttenuationIsFortyPercent() {
    const auto peak = [](int centibels, bool sfz) {
        TestFont font;
        font.data->regions[0].initialAttenuation = int16_t(centibels);
        font.data->isSfz = sfz;
        Core core;
        CHECK(core.Init(Config(8u), font.fonts));
        const Out o = Play(core, {On(60, 0)}, 2048u, 512u);
        float p = 0.0f;
        for (float x : o.l) p = (std::max)(p, std::fabs(x));
        return p;
    };
    const auto db = [&](int centibels, bool sfz) { return 20.0f * std::log10(peak(centibels, sfz) / peak(0, sfz)); };
    CHECK(std::fabs(db(100, false) + 4.0f) < 0.02f);
    CHECK(std::fabs(db(385, false) + 15.4f) < 0.02f);
    CHECK(std::fabs(db(100, true) + 10.0f) < 0.02f);
}

// A low-rate block ends on two samples looked up ahead of it.  They must be
// the ones the next block renders, shrunk copies included: a tail then sounds
// the same just before a block edge as it does in one long block.
static void LookAheadMatchesNextBlock() {
    for (uint8_t key : {uint8_t(55), uint8_t(60), uint8_t(67)}) {
        TestFont font(12000, true, 0, 60000u);
        font.data->regions[0].loopMode = 0u;
        font.data->regions[0].releaseVolEnv = 2400;    // 4 s
        MakeStereo(font, -500, 500, 1u);
        uint32_t noise = 5u;    // highs, so that the full store and its copies differ
        for (uint32_t i = 0u; i < font.fonts.frames; ++i) {
            noise = noise * 1664525u + 1013904223u;
            font.store[i] = int16_t(font.store[i] / 2 + int(noise >> 20) - 2048);
        }
        Out o[2];
        for (int i = 0; i < 2; ++i) {
            CoreConfig cfg = Config(16u, RenderBackend::AVX2);
            cfg.performance = cfg.quarterRateTails = cfg.shrunkSamples = true;
            cfg.lowRateMaxHz = 22050.0f;
            Core core;
            CHECK(core.Init(cfg, font.fonts));
            Play(core, {On(key, 0), Off(key, 1000)}, 4096, 4096);
            o[i] = Play(core, {}, 4096, i ? 512u : 4096u);
            CHECK(core.Stats().shrunkBlocks > 0u);
        }
        double diff = 0.0, sum = 0.0;
        for (uint32_t edge = 512u; edge < 4096u; edge += 512u)
            for (uint32_t k = edge - 8u; k < edge; ++k) {
                diff += std::pow(double(o[0].l[k]) - o[1].l[k], 2.0);
                sum += double(o[0].l[k]) * o[0].l[k];
            }
        CHECK(sum > 0.0);
        CHECK(diff <= sum * 1e-10);    // 100 dB down
    }
}

// Exact copies of a note share one voice, played that many times as loud and
// counted that many times.  Against one voice per copy: copies let go together
// or one by one, under pedals, with controllers between them on their frame,
// cut by all-sound-off, in every kernel, single and in pairs.
static void StackedNotesMatchSeparate() {
    std::vector<RenderEvent> ev;
    uint32_t r = 7u;
    const auto roll = [&r](uint32_t n) { r = r * 1664525u + 1013904223u; return (r >> 12) % n; };
    for (uint32_t i = 0u; i < 70u; ++i) {
        const uint32_t at = i * 110u;
        const uint8_t c = uint8_t(roll(3u)), key = uint8_t(50u + roll(12u)), vel = uint8_t(60u + 20u * roll(3u));
        const uint32_t copies = 1u + roll(6u);
        for (uint32_t k = 0u; k < copies; ++k) {
            ev.push_back(On(key, at, c, vel));
            switch (roll(12u)) {
            case 0u: ev.push_back(Ev(RenderEventType::PitchBend, c, 0, uint8_t(60u + roll(9u)), at)); break;
            case 1u: ev.push_back(CC(7, uint8_t(80u + roll(40u)), at, c)); break;
            case 2u: ev.push_back(On(key, at, c, 45)); ev.push_back(Off(key, at + 700u, c)); break;
            case 3u: ev.push_back(CC(66, uint8_t(roll(2u) * 127u), at, c)); break;
            case 4u: ev.push_back(Off(key, at, c)); break;
            default: break;
            }
        }
        const bool together = roll(2u) == 0u;
        for (uint32_t k = 0u; k < copies; ++k) ev.push_back(Off(key, at + 300u + (together ? 0u : 90u * roll(8u)), c));
        if (i % 9u == 4u) ev.push_back(CC(64, 127, at + 20u, c));
        if (i % 9u == 8u) for (uint8_t ch = 0u; ch < 3u; ++ch) ev.push_back(CC(64, 0, at + 60u, ch));
        if (i == 40u) ev.push_back(CC(120, 0, at + 33u, 1));
        if (i == 55u) ev.push_back(CC(123, 0, at + 33u, 2));
    }
    std::stable_sort(ev.begin(), ev.end(),
                     [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
    for (int kind = 0; kind < 4; ++kind) {   // single, pair, filtered pair, pair with the shortcuts
        TestFont font(6000, true, kind == 0 ? 30 : 0, 40000u);
        font.data->regions[0].releaseVolEnv = -1200;
        if (kind == 2) { font.data->regions[0].filterType = uint8_t(FilterType::LowPass2Pole); font.data->regions[0].initialFilterFc = 7000; }
        if (kind) MakeStereo(font, -500, 500, 1u);
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
            CoreConfig cfg = Config(4096u, b);
            cfg.initialVoices = 16u;    // splits must find slots in a small pool too
            cfg.performance = cfg.quarterRateTails = cfg.shrunkSamples = kind == 3;
            Core stacked, separate;
            CHECK(stacked.Init(cfg, font.fonts));
            cfg.stackNotes = false;
            CHECK(separate.Init(cfg, font.fonts));
            uint64_t saved = 0u;
            size_t next = 0u;
            float worst = 0.0f, peak = 0.0f;
            for (uint32_t f = 0u; f < 12288u; f += 512u) {
                std::vector<RenderEvent> part;
                while (next < ev.size() && ev[next].frameOffset < f + 512u) { part.push_back(ev[next++]); part.back().frameOffset -= f; }
                float l[2][512], rr[2][512];
                stacked.Render(part.data(), uint32_t(part.size()), l[0], rr[0], 512u);
                separate.Render(part.data(), uint32_t(part.size()), l[1], rr[1], 512u);
                for (int k = 0; k < 512; ++k) {
                    worst = std::max(worst, std::max(std::fabs(l[0][k] - l[1][k]), std::fabs(rr[0][k] - rr[1][k])));
                    peak = std::max(peak, std::fabs(l[1][k]));
                }
                CHECK(stacked.Stats().active == separate.Stats().active);
                CHECK(stacked.Stats().releasing == separate.Stats().releasing);
                CHECK(stacked.Stats().held == separate.Stats().held);
                saved += separate.Stats().active - stacked.Stats().rendered;
            }
            if (worst > 2e-5f * peak) std::printf("  kind %d backend %d: %g of peak %g\n", kind, int(b), worst, peak);
            CHECK(peak > 0.01f);
            CHECK(worst <= 2e-5f * peak);
            CHECK(stacked.Stats().launches == separate.Stats().launches);
            CHECK(saved > 0u || g_gpu);
        }
    }
}

// Voices that differ only in loudness, pan and channel render once for all of
// them.  Against each voice rendering for itself: chords over channels with
// their own volume and pan, let go together or apart, held by pedals, bent
// apart and back, cut by all-sound-off, in every kernel, with each envelope
// stage, filters, vibrato, pairs and the shortcuts.
static void SharedVoicesMatchSeparate() {
    std::vector<RenderEvent> ev;
    uint32_t r = 5u;
    const auto roll = [&r](uint32_t n) { r = r * 1664525u + 1013904223u; return (r >> 12) % n; };
    for (uint8_t c = 0u; c < 4u; ++c) {
        ev.push_back(CC(7, uint8_t(70u + 15u * c), 0, c));
        ev.push_back(CC(10, uint8_t(20u + 29u * c), 0, c));
    }
    for (uint32_t i = 0u; i < 60u; ++i) {
        const uint32_t at = 10u + i * 130u;
        const uint8_t key = uint8_t(50u + roll(14u));
        const bool together = roll(2u) == 0u;
        for (uint8_t c = 0u; c < 4u; ++c) {
            ev.push_back(On(key, at, c, uint8_t(40u + roll(80u))));
            ev.push_back(Off(key, at + 900u + (together ? 0u : 170u * roll(8u)), c));
            if (roll(3u) == 0u) {   // the same key again, softer or louder
                ev.push_back(On(key, at, c, uint8_t(40u + roll(80u))));
                ev.push_back(Off(key, at + 1500u, c));
            }
        }
        const uint8_t c = uint8_t(roll(4u));
        if (i % 7u == 2u) ev.push_back(CC(7, uint8_t(60u + roll(60u)), at + 40u, c));
        if (i % 11u == 3u) {
            ev.push_back(Ev(RenderEventType::PitchBend, c, 0, 70, at + 50u));
            ev.push_back(Ev(RenderEventType::PitchBend, c, 0, 64, at + 400u));
        }
        if (i % 9u == 4u) ev.push_back(CC(64, 127, at + 20u, c));
        if (i % 9u == 8u) for (uint8_t ch = 0u; ch < 4u; ++ch) ev.push_back(CC(64, 0, at + 60u, ch));
        if (i == 30u) ev.push_back(CC(1, 90, at, 1));
        if (i == 45u) ev.push_back(CC(120, 0, at + 33u, 2));
    }
    for (uint8_t c = 0u; c < 4u; ++c) ev.push_back(CC(64, 0, 9000, c));
    std::stable_sort(ev.begin(), ev.end(),
                     [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
    // plain, full envelopes, vibrato, filter, pair, filtered pair, one-shot, shortcuts, filtered shortcuts
    for (int kind = 0; kind < 9; ++kind) {
        TestFont font(6000, true, kind == 2 ? 40 : 0, 40000u);
        SFSampleRegion& region = font.data->regions[0];
        region.releaseVolEnv = -1200;
        if (kind == 1 || kind >= 7) {
            region.attackVolEnv = -7000; region.holdVolEnv = -7500; region.decayVolEnv = -1500; region.sustainVolEnv = 200;
        }
        if (kind == 3 || kind == 5 || kind == 8) { region.filterType = uint8_t(FilterType::LowPass2Pole); region.initialFilterFc = 7000; }
        if (kind == 6) region.loopMode = 0u;
        if (kind == 4 || kind == 5 || kind >= 7) MakeStereo(font, -500, 500, 1u);
        if (kind == 1 || kind == 8) {   // loud notes play the same sample with another decay and release
            SF2Data& d = *font.data;
            const uint32_t n = d.regionCount;
            for (uint32_t i = 0u; i < n; ++i) {
                SFSampleRegion& loud = d.regions[n + i] = d.regions[i];
                d.regions[i].velHi = 79u;
                loud.velLo = 80u;
                loud.decayVolEnv = -2400;
                loud.releaseVolEnv = -2400;
            }
            d.regionCount = d.presetRegionCount[0] = 2u * n;
        }
        for (RenderBackend b : {RenderBackend::Scalar, RenderBackend::SSE2, RenderBackend::AVX2, RenderBackend::AVX512}) {
            CoreConfig cfg = Config(4096u, b, b == RenderBackend::AVX2 ? 3u : 1u);
            cfg.performance = cfg.quarterRateTails = cfg.halfRateTails = cfg.shrunkSamples = kind >= 7;
            cfg.lowRateHeld = cfg.lowRateFiltered = kind >= 7;
            Core shared, separate;
            CHECK(shared.Init(cfg, font.fonts));
            cfg.shareVoices = false;
            CHECK(separate.Init(cfg, font.fonts));
            uint64_t saved = 0u;
            size_t next = 0u;
            float worst = 0.0f, peak = 0.0f;
            for (uint32_t f = 0u; f < 40960u; f += 256u) {
                std::vector<RenderEvent> part;
                while (next < ev.size() && ev[next].frameOffset < f + 256u) { part.push_back(ev[next++]); part.back().frameOffset -= f; }
                float l[2][256], rr[2][256];
                shared.Render(part.data(), uint32_t(part.size()), l[0], rr[0], 256u);
                separate.Render(part.data(), uint32_t(part.size()), l[1], rr[1], 256u);
                for (int k = 0; k < 256; ++k) {
                    worst = std::max(worst, std::max(std::fabs(l[0][k] - l[1][k]), std::fabs(rr[0][k] - rr[1][k])));
                    peak = std::max(peak, std::fabs(l[1][k]));
                }
                CHECK(shared.Stats().active == separate.Stats().active);
                CHECK(shared.Stats().releasing == separate.Stats().releasing);
                CHECK(shared.Stats().held == separate.Stats().held);
                saved += separate.Stats().rendered - shared.Stats().rendered;
            }
            if (worst > 2e-5f * peak) std::printf("  kind %d backend %d: %g of peak %g\n", kind, int(b), worst, peak);
            CHECK(peak > 0.01f);
            CHECK(worst <= 2e-5f * peak);
            CHECK(shared.Stats().active == 0u);
            CHECK(shared.Stats().launches == separate.Stats().launches);
            if (saved <= 1000u && !g_gpu) std::printf("  kind %d backend %d: saved only %llu\n", kind, int(b), static_cast<unsigned long long>(saved));
            CHECK(saved > 1000u || g_gpu);
        }
    }
}

// The same chord on sixteen channels, a channel at a time: 88 sounds, however
// many voices lie between two that match.
static void MatchingNotesMeet() {
    TestFont font(6000, true, 0, 40000u);
    font.data->regions[0].releaseVolEnv = 1200;
    Core core;
    CHECK(core.Init(Config(4096u), font.fonts));
    std::vector<RenderEvent> ev;
    for (uint8_t c = 0u; c < 16u; ++c)
        for (uint8_t k = 20u; k < 108u; ++k) if (c != 9u) ev.push_back(On(k, 7u, c, uint8_t(60u + 4u * c)));
    Play(core, ev, 1024, 512);
    CHECK(core.Stats().active == 15u * 88u);
    CHECK(core.Stats().rendered <= 88u + 15u * 88u / kJobVoices);   // (a sound can fall into two jobs)
}

// A full pool under everything at once: notes that steal, stacks, pedals,
// cuts, a limit that moves.  The count stays under the limit, every voice ends,
// and the output does not depend on the number of threads.
static void StormKeepsItsVoices() {
    TestFont font(6000, true, 0, 40000u);
    MakeStereo(font, -500, 500, 1u);
    for (uint32_t i = 0u; i < font.data->regionCount; ++i) font.data->regions[i].releaseVolEnv = -1200;
    Core one, many;
    CHECK(one.Init(Config(1500u, RenderBackend::AVX2, 1u), font.fonts));
    CHECK(many.Init(Config(1500u, RenderBackend::AVX2, 6u), font.fonts));
    uint32_t r = 3u;
    const auto roll = [&r](uint32_t n) { r = r * 1664525u + 1013904223u; return (r >> 12) % n; };
    for (uint32_t b = 0u; b < 500u; ++b) {
        std::vector<RenderEvent> ev;
        const uint32_t notes = b < 300u ? roll(400u) : 0u;
        for (uint32_t i = 0u; i < notes; ++i) {
            const uint32_t at = i * 512u / notes;
            const uint8_t c = uint8_t(roll(4u)), key = uint8_t(40u + roll(40u));
            switch (roll(40u)) {
            case 0u: ev.push_back(CC(64, uint8_t(roll(2u) * 127u), at, c)); break;
            case 1u: if (roll(8u) == 0u) ev.push_back(CC(120, 0, at, c)); break;
            case 2u: if (roll(8u) == 0u) ev.push_back(CC(123, 0, at, c)); break;
            case 3u: ev.push_back(CC(7, uint8_t(60u + roll(60u)), at, c)); break;
            default:
                if (roll(5u) < 3u) for (uint32_t k = 1u + roll(3u); k-- > 0u;) ev.push_back(On(key, at, c, uint8_t(30u + 12u * roll(8u))));
                else ev.push_back(Off(key, at, c));
            }
        }
        if (b == 300u) for (uint8_t c = 0u; c < 4u; ++c) { ev.push_back(CC(64, 0, 0, c)); ev.push_back(CC(123, 0, 0, c)); }
        const uint32_t limit = b == 150u ? 700u : b == 200u ? 1500u : 0u;
        Out o[2];
        Core* const cores[2] = {&one, &many};
        for (int k = 0; k < 2; ++k) {
            if (limit) cores[k]->SetVoiceLimit(limit);
            o[k].l.resize(512u); o[k].r.resize(512u);
            cores[k]->Render(ev.data(), uint32_t(ev.size()), o[k].l.data(), o[k].r.data(), 512u);
        }
        CHECK(o[0].l == o[1].l && o[0].r == o[1].r);
        for (float v : o[0].l) CHECK(std::fabs(v) < 1000.0f);
        CHECK(one.Stats().active <= 1500u);
        CHECK(one.Stats().active == many.Stats().active && one.Stats().rendered == many.Stats().rendered);
        CHECK(one.Stats().rendered <= one.Stats().active);
    }
    CHECK(one.Stats().steals > 10000u);
    CHECK(one.Stats().active == 0u && one.Stats().ghosts == 0u);
}

// One event standing for many copies does exactly what the copies would do one
// after another, also where only some fit under the voice limit.
static void CountedNotesMatchOneByOne() {
    std::vector<RenderEvent> ev;
    uint32_t r = 11u;
    const auto roll = [&r](uint32_t n) { r = r * 1664525u + 1013904223u; return (r >> 12) % n; };
    for (uint32_t i = 0u; i < 160u; ++i) {
        const uint32_t at = i / 4u * 200u;
        const uint8_t c = uint8_t(roll(2u)), key = uint8_t(45u + roll(9u));
        RenderEvent on = On(key, at, c, uint8_t(30u + roll(90u)));
        on.count = roll(3u) ? 1u + roll(9u) : 60u + roll(180u);
        ev.push_back(on);
        if (roll(9u) == 0u) ev.push_back(CC(7, uint8_t(70u + roll(50u)), at, c));
        if (roll(12u) == 0u) ev.push_back(CC(64, uint8_t(roll(2u) * 127u), at, c));
        ev.push_back(Ev(RenderEventType::StaleNoteOffBatch, c, uint8_t(45u + roll(9u)), uint8_t(1u + roll(240u)), at + roll(190u)));
    }
    std::stable_sort(ev.begin(), ev.end(),
                     [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
    std::vector<RenderEvent> single;
    for (const RenderEvent& e : ev) {
        RenderEvent one = e;
        uint32_t n = e.count;
        if (e.type == RenderEventType::StaleNoteOffBatch) { one = Off(e.data1, e.frameOffset, e.channel); n = e.data2; }
        one.count = 1u;
        single.insert(single.end(), n, one);
    }
    for (const bool pair : {false, true})
        for (const bool choke : {false, true})
            for (const uint32_t limit : {24u, 301u, 20000u}) {
                TestFont font(6000, true);
                font.data->regions[0].releaseVolEnv = -1200;
                if (pair) MakeStereo(font, -500, 500, 1u);
                if (choke) font.data->regions[0].exclusiveClass = 3u;
                Core counted, separate;
                CHECK(counted.Init(Config(limit), font.fonts));
                CHECK(separate.Init(Config(limit), font.fonts));
                size_t a = 0u, b = 0u;
                bool same = true;
                for (uint32_t f = 0u; f < 10240u; f += 512u) {
                    std::vector<RenderEvent> p, q;
                    while (a < ev.size() && ev[a].frameOffset < f + 512u) { p.push_back(ev[a++]); p.back().frameOffset -= f; }
                    while (b < single.size() && single[b].frameOffset < f + 512u) { q.push_back(single[b++]); q.back().frameOffset -= f; }
                    float l[2][512], rr[2][512];
                    counted.Render(p.data(), uint32_t(p.size()), l[0], rr[0], 512u);
                    separate.Render(q.data(), uint32_t(q.size()), l[1], rr[1], 512u);
                    same = same && !std::memcmp(l[0], l[1], sizeof(l[0])) && !std::memcmp(rr[0], rr[1], sizeof(rr[0]));
                    CHECK(counted.Stats().active == separate.Stats().active);
                    CHECK(counted.Stats().releasing == separate.Stats().releasing);
                }
                CHECK(same || g_gpu);
                CHECK(counted.Stats().launches == separate.Stats().launches);
                CHECK(counted.Stats().dropped == separate.Stats().dropped);
                CHECK(counted.Stats().steals == separate.Stats().steals);
                CHECK(limit > 1000u || separate.Stats().dropped > 0u);
            }
}

// A stack counts every copy against the limit, joined or launched.
static void StacksCountEveryCopy() {
    TestFont font;
    font.data->regions[0].releaseVolEnv = 0;
    for (const bool pair : {false, true}) {
        if (pair) MakeStereo(font, -500, 500);
        Core core;
        CHECK(core.Init(Config(20u), font.fonts));
        uint32_t peak = 0u;
        for (uint32_t i = 0u; i < 80u; ++i) {
            const uint8_t key = uint8_t(40u + i % 20u), vel = uint8_t(40u + i);
            std::vector<RenderEvent> ev;
            for (uint32_t k = 0u; k <= i % 7u; ++k) ev.push_back(On(key, 10, 0, vel));
            for (uint32_t k = 0u; k <= i % 7u; ++k) ev.push_back(Off(key, 60 + 40 * (k % 3u)));
            std::stable_sort(ev.begin(), ev.end(),
                             [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
            Play(core, ev, 256, 256);
            CHECK(core.Stats().active <= 20u);
            peak = std::max(peak, core.Stats().active);
        }
        CHECK(peak >= 18u);
        CHECK(core.Stats().steals > 0u);
        Play(core, {CC(120, 0, 0)}, 512, 256);
        CHECK(core.Stats().active == 0u);
    }
}

// Halves that differ in anything but sample and pan stay two voices.
static void UnequalHalvesStaySingle() {
    TestFont font;
    MakeStereo(font, -500, 500);
    font.data->regions[1].releaseVolEnv = 0;
    Core core;
    CHECK(core.Init(Config(), font.fonts));
    Play(core, {On(60, 0)}, 512, 512);
    CHECK(core.Stats().active == 2u);
    CHECK(core.Stats().pairs == 0u);
}

// A pair counts as two voices against the limit, and leaves as two.
static void PairsCountAsTwoVoices() {
    TestFont font;
    font.data->regions[0].releaseVolEnv = 0;    // 1 s: the tails fill the pool
    MakeStereo(font, -500, 500);
    // Keys from 64 up play the left half alone, so singles and pairs mix.
    font.data->regions[1].keyHi = 63u;
    Core core;
    CHECK(core.Init(Config(5u), font.fonts));
    uint32_t peak = 0u;
    for (uint32_t i = 0u; i < 60u; ++i) {
        const uint8_t key = uint8_t(i % 3u ? 48u + i % 16u : 64u + i % 16u);
        Play(core, {On(key, 10, 0, uint8_t(40 + i)), Off(key, 200)}, 256, 256);
        peak = std::max(peak, core.Stats().active);
        CHECK(core.Stats().active <= 5u);
    }
    CHECK(peak >= 4u);
    CHECK(core.Stats().steals > 0u);
    Play(core, {CC(120, 0, 0)}, 512, 256);
    CHECK(core.Stats().active == 0u);
    CHECK(core.Stats().pairs == 0u);
}

static bool GpuAvailable() {
    TestFont font;
    CoreConfig c = Config();
    c.gpu = true;
    Core core;
    if (!core.Init(c, font.fonts)) return false;
    if (!core.Stats().gpu) std::printf("  GPU stage unavailable: %s\n", core.GpuError());
    else std::printf("  GPU stage: %s\n", core.BackendName());
    return core.Stats().gpu;
}

// Renders with channel buses: the 32 bus planes, then L and R.
static std::vector<float> PlayBuses(Core& core, std::vector<RenderEvent> ev, uint32_t total, uint32_t block) {
    std::vector<float> planes(34u * size_t(total), 0.0f);
    size_t at = 0u;
    for (uint32_t f = 0u; f < total; f += block) {
        const uint32_t n = std::min(block, total - f);
        std::vector<RenderEvent> part;
        while (at < ev.size() && ev[at].frameOffset < f + n) {
            RenderEvent e = ev[at++];
            e.frameOffset -= f;
            part.push_back(e);
        }
        float* bl[kChannelCount];
        float* br[kChannelCount];
        for (uint32_t c = 0u; c < kChannelCount; ++c) {
            bl[c] = planes.data() + size_t(2u * c) * total + f;
            br[c] = planes.data() + size_t(2u * c + 1u) * total + f;
        }
        core.Render(part.data(), uint32_t(part.size()), planes.data() + 32u * size_t(total) + f,
                    planes.data() + 33u * size_t(total) + f, n, bl, br);
    }
    return planes;
}

static void Sorted(std::vector<RenderEvent>& ev) {
    std::stable_sort(ev.begin(), ev.end(),
                     [](const RenderEvent& a, const RenderEvent& b) { return a.frameOffset < b.frameOffset; });
}

// The GPU stage against the scalar kernel, over every voice behaviour:
// launches, releases (normal and exclusive-class fast), channel controllers,
// pitch bend, vibrato windows, ghosts and their fade, kills, pedals,
// envelopes, filters, one-shots, retirement, decimation, key merging, buses,
// block sizes, a font swap and a lowered voice limit.  The plan is the same
// code on both, so the counts must match exactly.
static void GpuMatchesCpu() {
    if (!GpuAvailable()) { std::printf("  skipped: no GPU stage\n"); return; }
    TestFont sine(12000, true), vib(12000, true, 100), env(12000, true), filt(12000, true),
        oneShot(12000, true, 0, 3000u), excl(12000, true), tuned(12000, true), other(6000, true);
    SFSampleRegion& e = env.data->regions[0];
    e.delayVolEnv = -7000; e.attackVolEnv = -4000; e.holdVolEnv = -6000; e.decayVolEnv = -3000;
    e.sustainVolEnv = 200; e.releaseVolEnv = -2000;
    filt.data->regions[0].initialFilterFc = 6000;
    filt.data->regions[0].initialFilterQ = 120;
    filt.data->regions[0].releaseVolEnv = -1500;
    oneShot.data->regions[0].loopMode = 0u;
    excl.data->regions[0].exclusiveClass = 1;
    excl.data->regions[0].releaseVolEnv = 0;
    tuned.data->regions[0].scaleTuning = 50;

    std::vector<RenderEvent> notes, ctl, storm, kills, pedals, vibEv, merge, many;
    for (uint32_t i = 0u; i < 60u; ++i) {
        notes.push_back(On(uint8_t(36 + i % 40), i * 61u, uint8_t(i % 5u), uint8_t(30 + i)));
        if (i > 4u) notes.push_back(Off(uint8_t(36 + (i - 4u) % 40), i * 61u + 33u, uint8_t((i - 4u) % 5u)));
    }
    ctl = notes;
    for (uint32_t i = 0u; i < 40u; ++i) {
        const uint8_t ch = uint8_t(i % 5u);
        ctl.push_back(Ev(RenderEventType::PitchBend, ch, uint8_t(i * 3u), uint8_t(40 + i), i * 97u + 7u));
        ctl.push_back(CC(7, uint8_t(60 + i), i * 89u + 3u, ch));
        ctl.push_back(CC(10, uint8_t(20 + 2u * i), i * 83u + 11u, ch));
        ctl.push_back(CC(11, uint8_t(127 - i), i * 79u + 5u, ch));
    }
    ctl.push_back(Ev(RenderEventType::MasterVolume, 0, 0, 90, 1500u));
    ctl.push_back(Ev(RenderEventType::MasterFineTune, 0, 0, 70, 2100u));
    ctl.push_back(Ev(RenderEventType::MasterTranspose, 0, 66, 0, 2900u));
    Sorted(ctl);
    for (uint32_t i = 0u; i < 12u; ++i) storm.push_back(On(uint8_t(50 + i), i * 3u, 0, 30));
    for (uint32_t i = 0u; i < 80u; ++i) storm.push_back(On(uint8_t(40 + i % 50), 600u + i * 37u, uint8_t(i % 3u), uint8_t(60 + i % 60)));
    Sorted(storm);
    kills = notes;
    kills.push_back(CC(120, 0, 777u, 1));
    kills.push_back(CC(123, 0, 1501u, 2));
    kills.push_back(Ev(RenderEventType::Reset, 0, 0, 0, 2600u));
    kills.push_back(On(60, 2700u));
    Sorted(kills);
    pedals = {CC(64, 127, 0), On(60, 10), On(62, 20), Off(60, 30), Off(62, 40), On(64, 300), CC(66, 127, 310),
              Off(64, 320), On(67, 400), Off(67, 420), CC(64, 0, 900), CC(66, 0, 1700), On(70, 1800), Off(70, 2300)};
    vibEv = notes;
    for (uint32_t i = 0u; i < 20u; ++i) vibEv.push_back(CC(1, uint8_t(i * 6u), i * 151u, uint8_t(i % 5u)));
    vibEv.push_back(Ev(RenderEventType::ChannelPressure, 1, 100, 0, 1234u));
    Sorted(vibEv);
    for (uint32_t i = 0u; i < 40u; ++i) merge.push_back(On(60u, i * 10u));
    for (uint32_t i = 0u; i < 39u; ++i) merge.push_back(Off(60u, 1000u + i));
    merge.push_back(On(64u, 1200u));
    merge.push_back(Off(60u, 3000u));
    Sorted(merge);
    for (uint32_t i = 0u; i < 11000u; ++i) many.push_back(On(uint8_t(20 + i % 100), i % 7u, uint8_t(i % 8u), uint8_t(1 + i % 127)));
    Sorted(many);

    struct Case {
        const char* name; TestFont* font; const std::vector<RenderEvent>* ev; uint32_t total, block, voices;
        bool perf, decimation, merge, bus;
    };
    const Case cases[] = {
        {"notes", &sine, &notes, 4096, 512, 64, false, false, false, false},
        {"controllers", &sine, &ctl, 4096, 512, 64, false, false, false, false},
        {"controllers/64", &sine, &ctl, 4096, 64, 64, false, false, false, false},
        {"controllers/4096", &sine, &ctl, 4096, 4096, 64, false, false, false, false},
        {"bend scale", &tuned, &ctl, 4096, 500, 64, false, false, false, false},
        {"vibrato", &vib, &vibEv, 6144, 512, 64, false, false, false, false},
        {"steal storm", &sine, &storm, 4096, 256, 8, false, false, false, false},
        {"kills", &sine, &kills, 4096, 512, 64, false, false, false, false},
        {"pedals", &sine, &pedals, 4096, 512, 64, false, false, false, false},
        {"envelope", &env, &notes, 12288, 1024, 64, false, false, false, false},
        {"filter", &filt, &ctl, 4096, 512, 16, false, false, false, false},
        {"one-shot", &oneShot, &notes, 8192, 512, 64, false, false, false, false},
        {"exclusive class", &excl, &notes, 4096, 512, 64, false, false, false, false},
        {"decimation", &sine, &many, 1536, 512, 12000, false, true, false, false},
        {"key merge", &sine, &merge, 4096, 512, 64, true, false, true, false},
        {"buses", &sine, &ctl, 4096, 512, 64, false, false, false, true},
    };
    for (const Case& k : cases) {
        std::vector<float> got[2];
        CoreStats st[2];
        for (int g = 0; g < 2; ++g) {
            CoreConfig c = Config(k.voices);
            c.gpu = g == 1;
            c.performance = k.perf;
            c.keyMerge = k.merge;
            c.decimation = k.decimation;
            Core core;
            CHECK(core.Init(c, k.font->fonts));
            CHECK(core.Stats().gpu == (g == 1));
            if (k.bus) {
                got[g] = PlayBuses(core, *k.ev, k.total, k.block);
            } else {
                const Out o = Play(core, *k.ev, k.total, k.block);
                got[g] = o.l;
                got[g].insert(got[g].end(), o.r.begin(), o.r.end());
            }
            st[g] = core.Stats();
        }
        float d = 0.0f;
        size_t at = 0u;
        for (size_t i = 0u; i < got[0].size(); ++i)
            if (std::fabs(got[0][i] - got[1][i]) > d) { d = std::fabs(got[0][i] - got[1][i]); at = i; }
        const bool same = st[0].launches == st[1].launches && st[0].steals == st[1].steals &&
                          st[0].dropped == st[1].dropped && st[0].active == st[1].active &&
                          st[0].ghosts == st[1].ghosts && st[0].merged == st[1].merged;
        double energy = 0.0;
        for (float x : got[0]) energy += double(x) * x;
        std::printf("  %-16s max diff %.3g, rms %.3g, %llu launches\n", k.name, d,
                    std::sqrt(energy / double(got[0].size())), (unsigned long long)st[0].launches);
        if (d > 2e-4f || !same)
            std::printf("  %s: max diff %g at %zu; launches %llu/%llu steals %llu/%llu active %u/%u ghosts %u/%u\n",
                        k.name, d, at, (unsigned long long)st[0].launches, (unsigned long long)st[1].launches,
                        (unsigned long long)st[0].steals, (unsigned long long)st[1].steals, st[0].active,
                        st[1].active, st[0].ghosts, st[1].ghosts);
        CHECK(d <= 2e-4f);
        CHECK(same);
    }

    // A font swap fades every voice out on the old store, and a lowered
    // limit sheds voices; both through the GPU's records.
    std::vector<float> got[2];
    for (int g = 0; g < 2; ++g) {
        CoreConfig c = Config(64u);
        c.gpu = g == 1;
        Core core;
        CHECK(core.Init(c, sine.fonts));
        Out a = Play(core, notes, 2048, 512);
        core.SetFonts(other.fonts);
        Out b = Play(core, notes, 2048, 512);
        core.SetVoiceLimit(3u);
        Out d = Play(core, notes, 2048, 512);
        for (const Out* o : {&a, &b, &d}) got[g].insert(got[g].end(), o->l.begin(), o->l.end());
    }
    float d = 0.0f;
    for (size_t i = 0u; i < got[0].size(); ++i) d = std::max(d, std::fabs(got[0][i] - got[1][i]));
    if (d > 2e-4f) std::printf("  font swap / limit: max diff %g\n", d);
    CHECK(d <= 2e-4f);
}

// With arguments, only the tests whose name starts with one of them.
int main(int argc, char** argv) {
    const auto wanted = [&](const char* name) {
        for (int i = 1; i < argc; ++i)
            if (std::strncmp(name, argv[i], std::strlen(argv[i])) == 0) return true;
        return argc < 2;
    };
    struct { const char* name; void (*fn)(); } tests[] = {
        {"GpuMatchesCpu", GpuMatchesCpu},
        {"OnsetAtExactFrame", OnsetAtExactFrame},
        {"ReleaseAtExactFrame", ReleaseAtExactFrame},
        {"SameFrameOrder", SameFrameOrder},
        {"SustainReleasesAllHeldGenerations", SustainReleasesAllHeldGenerations},
        {"BarrierMidBlock", BarrierMidBlock},
        {"GhostFadesOver64", GhostFadesOver64},
        {"StealStormKeepsEveryGhost", StealStormKeepsEveryGhost},
        {"StealRules", StealRules},
        {"OldestOfEqualsGoesFirst", OldestOfEqualsGoesFirst},
        {"HoldEndsOnItsFrame", HoldEndsOnItsFrame},
        {"KillHasNoFade", KillHasNoFade},
        {"BlockSizeInvariance", BlockSizeInvariance},
        {"BackendsAgree", BackendsAgree},
        {"LoudestSamplesRead", LoudestSamplesRead},
        {"FilteredBackendsAgree", FilteredBackendsAgree},
        {"ThreadsAgree", ThreadsAgree},
        {"VibratoModulates", VibratoModulates},
        {"RotationModesRun", RotationModesRun},
        {"DecimationSkipsQuietest", DecimationSkipsQuietest},
        {"ThreadsStartIntoABlock", ThreadsStartIntoABlock},
        {"RenderCapBoundsNotes", RenderCapBoundsNotes},
        {"RenderCapCountsTheWholeBlock", RenderCapCountsTheWholeBlock},
        {"RenderCapHoldsTheVoices", RenderCapHoldsTheVoices},
        {"FontSwapFadesAndDropsOldStore", FontSwapFadesAndDropsOldStore},
        {"UserSettingsReachTheCore", UserSettingsReachTheCore},
        {"SampleRateChangesLive", SampleRateChangesLive},
        {"NoLowRateTailsAt22k", NoLowRateTailsAt22k},
        {"MergedNoteOnLaunchesEach", MergedNoteOnLaunchesEach},
        {"LaunchCacheFollowsChanges", LaunchCacheFollowsChanges},
        {"PoolGrowsOnDemand", PoolGrowsOnDemand},
        {"Edo31Tunes", Edo31Tunes},
        {"VoiceLimitChangesLive", VoiceLimitChangesLive},
        {"VoiceLimitShedsReleasedNotes", VoiceLimitShedsReleasedNotes},
        {"UnrolledLoopsAreExact", UnrolledLoopsAreExact},
        {"ResetControllersKeepsTuning", ResetControllersKeepsTuning},
        {"BankWaitsForProgram", BankWaitsForProgram},
        {"MasterVolumeFollowsTheGmCurve", MasterVolumeFollowsTheGmCurve},
        {"CountsVoiceStates", CountsVoiceStates},
        {"RepeatedControllersAreFree", RepeatedControllersAreFree},
        {"HalfRateTailsStayClose", HalfRateTailsStayClose},
        {"FilteredTailsStayClose", FilteredTailsStayClose},
        {"HeldNotesGoLowRate", HeldNotesGoLowRate},
        {"ShrunkSamplesStayClose", ShrunkSamplesStayClose},
        {"StealCutDropsTheVictim", StealCutDropsTheVictim},
        {"OpenFiltersSkipInPerformance", OpenFiltersSkipInPerformance},
        {"VelocityMovesCutoff", VelocityMovesCutoff},
        {"LongBlocksLetLateNotesIn", LongBlocksLetLateNotesIn},
        {"ProtectedVoicesDoNotBlockTheRest", ProtectedVoicesDoNotBlockTheRest},
        {"FadesTakeTheirTime", FadesTakeTheirTime},
        {"HighKeysFadeFaster", HighKeysFadeFaster},
        {"VelocityMovesAttack", VelocityMovesAttack},
        {"SwoopsMoveThePitch", SwoopsMoveThePitch},
        {"TremoloMovesTheLevel", TremoloMovesTheLevel},
        {"NoteMergeBoundsVoices", NoteMergeBoundsVoices},
        {"StereoPairsMatchSingles", StereoPairsMatchSingles},
        {"LookAheadMatchesNextBlock", LookAheadMatchesNextBlock},
        {"StackedNotesMatchSeparate", StackedNotesMatchSeparate},
        {"StacksCountEveryCopy", StacksCountEveryCopy},
        {"SharedVoicesMatchSeparate", SharedVoicesMatchSeparate},
        {"MatchingNotesMeet", MatchingNotesMeet},
        {"StormKeepsItsVoices", StormKeepsItsVoices},
        {"CountedNotesMatchOneByOne", CountedNotesMatchOneByOne},
        {"RowsMatchTheRecurrence", RowsMatchTheRecurrence},
        {"SoundFontAttenuationIsFortyPercent", SoundFontAttenuationIsFortyPercent},
        {"MovingSweepsShare", MovingSweepsShare},
        {"FilterSumsStayInRange", FilterSumsStayInRange},
        {"SweepsRideTheRows", SweepsRideTheRows},
        {"RestingSweepsShare", RestingSweepsShare},
        {"RestingSweepsGoLowRate", RestingSweepsGoLowRate},
        {"OneOfTwoSweepsReleases", OneOfTwoSweepsReleases},
        {"CutoffTableMatchesTheFilter", CutoffTableMatchesTheFilter},
        {"SweepsMoveTheFilter", SweepsMoveTheFilter},
        {"SweepAnyBlockLength", SweepAnyBlockLength},
        {"RestingSweepsReleaseAlike", RestingSweepsReleaseAlike},
        {"ExtremeSweepsStayBounded", ExtremeSweepsStayBounded},
        {"HeldLowSweepsStayQuiet", HeldLowSweepsStayQuiet},
        {"SweepSurvivesFontAndRateChange", SweepSurvivesFontAndRateChange},
        {"OpenFilterThatMovesStays", OpenFilterThatMovesStays},
        {"RowsMatchOneByOne", RowsMatchOneByOne},
        {"RowsSurviveControllers", RowsSurviveControllers},
        {"RowsAnyBlockLength", RowsAnyBlockLength},
        {"RowsCarryPitchAndTremolo", RowsCarryPitchAndTremolo},
        {"RowsLeavePlainFontsAlone", RowsLeavePlainFontsAlone},
        {"RowsBesideLowRates", RowsBesideLowRates},
        {"UnequalHalvesStaySingle", UnequalHalvesStaySingle},
        {"PairsCountAsTwoVoices", PairsCountAsTwoVoices},
    };
    for (auto& t : tests) {
        if (!wanted(t.name)) continue;
        const int before = g_failures;
        t.fn();
        std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", t.name);
    }
    // Every test again with the voices on the GPU (rotation stays on the CPU).
    if (GpuAvailable()) {
        g_gpu = true;
        for (auto& t : tests) {
            // Half-rate tails are a CPU shortcut: the GPU renders every voice at full rate.
            if (t.fn == GpuMatchesCpu || t.fn == HalfRateTailsStayClose || t.fn == FilteredTailsStayClose ||
                t.fn == HeldNotesGoLowRate || t.fn == NoLowRateTailsAt22k || t.fn == ShrunkSamplesStayClose || t.fn == StealCutDropsTheVictim ||
                t.fn == StereoPairsMatchSingles || t.fn == LookAheadMatchesNextBlock ||
                t.fn == SharedVoicesMatchSeparate || t.fn == MatchingNotesMeet || t.fn == StormKeepsItsVoices ||
                std::strncmp(t.name, "Rows", 4u) == 0) continue;   // the GPU never pairs
            if (!wanted(t.name)) continue;
            const int before = g_failures;
            t.fn();
            std::printf("%s %s [gpu]\n", g_failures == before ? "ok  " : "FAIL", t.name);
        }
    }
    std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
