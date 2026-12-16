#include "render/Limiter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

using svms::EngineConfig;
using svms::LimiterAlgorithm;
using svms::LimiterRouterState;
using svms::PostHighPass3Hz;

EngineConfig LimiterConfig(bool enabled, float threshold, float lookaheadMs,
                           float attackMs, float releaseMs,
                           LimiterAlgorithm algorithm = LimiterAlgorithm::Classic) {
    EngineConfig cfg{};
    cfg.limiterEnabled = enabled;
    cfg.limiterAlgorithm = algorithm;
    cfg.limiterThreshold = threshold;
    cfg.limiterLookaheadMs = lookaheadMs;
    cfg.limiterAttackMs = attackMs;
    cfg.limiterReleaseMs = releaseMs;
    return cfg;
}

bool AllFinite(const std::vector<float>& samples) {
    for (float sample : samples) {
        if (!std::isfinite(sample)) return false;
    }
    return true;
}

float MaximumAbs(const std::vector<float>& samples) {
    float maximum = 0.0f;
    for (float sample : samples)
        maximum = (std::max)(maximum, std::fabs(sample));
    return maximum;
}

bool TestBypassHasNoLookaheadLatency() {
    constexpr uint32_t kRate = 44100u;
    LimiterRouterState limiter;
    PostHighPass3Hz highPass;
    highPass.Initialize(kRate);
    limiter.Configure(kRate, LimiterConfig(false, 0.5f, 5.0f, 0.5f, 100.0f));

    float samples[8] = {0.25f, -0.125f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    limiter.Process(samples, 4u, 2u, highPass);

    return std::fabs(samples[0] - 0.25f) < 1.0e-6f &&
           std::fabs(samples[1] + 0.125f) < 1.0e-6f;
}

bool TestImpulseIsCaughtEvenWithSlowUserAttack() {
    constexpr uint32_t kRate = 44100u;
    constexpr float kThreshold = 0.5f;
    constexpr float kLookaheadMs = 1.0f;
    const uint32_t lookaheadFrames = static_cast<uint32_t>(
        kLookaheadMs * kRate * 0.001f + 0.5f);

    LimiterRouterState limiter;
    PostHighPass3Hz highPass;
    highPass.Initialize(kRate);
    limiter.Configure(kRate,
        LimiterConfig(true, kThreshold, kLookaheadMs, 100.0f, 100.0f,
                      LimiterAlgorithm::Adaptive));

    constexpr uint32_t kFrames = 256u;
    constexpr uint32_t kImpulseFrame = 64u;
    std::vector<float> samples(kFrames * 2u, 0.0f);
    samples[kImpulseFrame * 2u] = 2.0f;
    samples[kImpulseFrame * 2u + 1u] = -2.0f;

    limiter.Process(samples.data(), kFrames, 2u, highPass);

    if (MaximumAbs(samples) > kThreshold + 1.0e-5f) return false;

    const uint32_t expected = kImpulseFrame + lookaheadFrames;
    for (uint32_t frame = 0u; frame < expected; ++frame) {
        if (std::fabs(samples[frame * 2u]) > 1.0e-5f ||
            std::fabs(samples[frame * 2u + 1u]) > 1.0e-5f) {
            return false;
        }
    }

    // Also require the delayed impulse to actually arrive where expected;
    // "nothing before expected" alone would allow an accidentally longer
    // delay line to pass.
    return std::fabs(samples[expected * 2u]) > 1.0e-3f &&
           std::fabs(samples[expected * 2u + 1u]) > 1.0e-3f;
}

bool TestDenseWallStaysBounded() {
    constexpr uint32_t kRate = 48000u;
    constexpr float kThreshold = 0.72f;
    LimiterRouterState limiter;
    PostHighPass3Hz highPass;
    highPass.Initialize(kRate);
    limiter.Configure(kRate,
        LimiterConfig(true, kThreshold, 1.0f, 0.5f, 80.0f,
                      LimiterAlgorithm::Adaptive));

    constexpr uint32_t kFrames = 4096u;
    std::vector<float> samples(kFrames * 2u);
    for (uint32_t frame = 0u; frame < kFrames; ++frame) {
        const float carrier = std::sin(
            6.28318530717958647692f * 997.0f *
            static_cast<float>(frame) / static_cast<float>(kRate));
        const float burst = (frame % 31u) == 0u ? 1.85f : 1.15f;
        samples[frame * 2u] = carrier * burst;
        samples[frame * 2u + 1u] = -carrier * burst * 0.93f;
    }

    limiter.Process(samples.data(), kFrames, 2u, highPass);

    return AllFinite(samples) &&
           MaximumAbs(samples) <= kThreshold + 1.0e-5f &&
           limiter.gainReductionDb > 0.0f;
}

std::vector<float> MakeRoutingSignal(uint32_t frames, uint32_t rate) {
    std::vector<float> samples(frames * 2u);
    for (uint32_t frame = 0u; frame < frames; ++frame) {
        const float a = std::sin(6.28318530717958647692f * 733.0f *
                                 static_cast<float>(frame) /
                                 static_cast<float>(rate));
        const float transient = (frame % 79u) == 0u ? 1.70f : 0.92f;
        samples[frame * 2u] = a * transient;
        samples[frame * 2u + 1u] = a * transient * -0.81f;
    }
    return samples;
}

bool TestRouterLiveSwitchStaysFinite() {
    constexpr uint32_t kRate = 48000u;
    constexpr uint32_t kFrames = 4096u;
    const EngineConfig cfg = LimiterConfig(
        true, 0.76f, 1.0f, 0.5f, 90.0f, LimiterAlgorithm::Classic);

    LimiterRouterState router;
    PostHighPass3Hz unused;
    unused.Initialize(kRate);
    router.Configure(kRate, cfg);

    std::vector<float> first = MakeRoutingSignal(kFrames, kRate);
    router.Process(first.data(), kFrames, 2u, unused);
    if (!AllFinite(first)) return false;

    router.algorithmTarget = static_cast<uint32_t>(LimiterAlgorithm::Adaptive);
    std::vector<float> second = MakeRoutingSignal(kFrames, kRate);
    router.Process(second.data(), kFrames, 2u, unused);
    if (!AllFinite(second)) return false;

    // Switch back as well; this catches one-way transition state bugs.
    router.algorithmTarget = static_cast<uint32_t>(LimiterAlgorithm::Classic);
    std::vector<float> third = MakeRoutingSignal(kFrames, kRate);
    router.Process(third.data(), kFrames, 2u, unused);
    if (!AllFinite(third)) return false;

    return MaximumAbs(second) < 4.0f && MaximumAbs(third) < 4.0f;
}

// Fixed signals and live changes through the router, hashed bit for bit
// (outputs and meters).  The hashes were recorded from the 0.13.0 limiter;
// any change to them is an audible change.  libm results differ between
// toolchains, so only MSVC x64 compares against the table.
uint64_t HashBits(uint64_t h, const float* p, size_t n) {
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(p);
    for (size_t i = 0u; i < n * sizeof(float); ++i)
        h = (h ^ bytes[i]) * 1099511628211ull;
    return h;
}

// layout: 0 planar, else interleaved with that many channels.
uint64_t RunGolden(uint32_t rate, LimiterAlgorithm start, uint32_t layout) {
    LimiterRouterState lim;
    PostHighPass3Hz unused;
    unused.Initialize(rate);
    lim.Configure(rate, LimiterConfig(true, 0.8f, 2.0f, 0.5f, 120.0f, start));
    static const uint32_t kSizes[] = {512u, 37u, 1u, 2048u, 9000u, 256u, 700u};
    uint64_t h = 1469598103934665603ull;
    uint32_t seed = 12345u, n = 0u;
    std::vector<float> buf, left, right;
    for (int b = 0; b < 42; ++b) {
        switch (b) {
        case 6: case 16: case 17: case 32: lim.algorithmTarget ^= 1u; break;
        case 9: lim.thresholdTarget = 0.5f; break;
        case 12: lim.delayFramesTarget = 400u; break;
        case 14: lim.attackCoeff = 0.02f; lim.releaseCoeff = 0.0005f; break;
        case 19: lim.delayFramesTarget = 0u; break;
        case 21: lim.enabled = false; break;
        case 23: lim.enabled = true; lim.thresholdTarget = 0.95f; break;
        case 26: lim.Reset(); break;
        case 28: lim.delayFramesTarget = 8192u; lim.thresholdTarget = 0.3f; break;
        default: break;
        }
        const uint32_t frames = kSizes[b % 7];
        const int kind = (b / 3) % 4;
        const uint32_t channels = layout == 0u ? 2u : layout;
        buf.assign(static_cast<size_t>(frames) * channels, 0.0f);
        for (float& s : buf) {
            seed = seed * 1664525u + 1013904223u;
            const float noise = static_cast<float>(static_cast<int32_t>(seed)) *
                                (1.0f / 2147483648.0f);
            const uint32_t t = n++ / channels;
            switch (kind) {
            case 0: s = ((t / 300u) % 3u == 0u ? 2.5f : 0.2f) * noise; break;
            case 1: s = 1.6f * std::sin(0.0571f * static_cast<float>(t)); break;
            case 2: s = 0.0f; break;
            default:
                s = (t % 97u == 0u ? 3.0f : 0.7f) *
                    std::sin(0.013f * static_cast<float>(t)) + 0.05f * noise;
            }
        }
        if (layout == 0u) {
            left.resize(frames);
            right.resize(frames);
            for (uint32_t f = 0u; f < frames; ++f) {
                left[f] = buf[f * 2u];
                right[f] = buf[f * 2u + 1u];
            }
            lim.ProcessPlanar(left.data(), right.data(), frames, unused);
            h = HashBits(h, left.data(), frames);
            h = HashBits(h, right.data(), frames);
        } else {
            lim.Process(buf.data(), frames, channels, unused);
            h = HashBits(h, buf.data(), buf.size());
        }
        const float meters[5] = {lim.inputPeakL, lim.inputPeakR, lim.outputPeakL,
                                 lim.outputPeakR, lim.gainReductionDb};
        h = HashBits(h, meters, 5u);
    }
    return h;
}

bool TestGoldenOutput() {
    static const uint64_t kExpected[16] = {
        0x51581b4a21b6a4c3ull, 0xcd0da1deda3b05a0ull, 0x9327d7c039bdaf0full, 0x8a53630e7a16c1f8ull,
        0xd235db5cca2736d8ull, 0x7dfaa460c77a5bb8ull, 0xdf7be3da064e53ccull, 0x3320a05dfaf03b59ull,
        0xa7a725d2ac633d81ull, 0x628aa014bdb7642aull, 0x67c990b50347110dull, 0xaa00a140f60cac10ull,
        0xd13eee582275e647ull, 0xf606efcf7e30ea30ull, 0xabba30467ca86397ull, 0x6244671828e6ec1eull};
    bool ok = true;
    int i = 0;
    for (uint32_t rate : {44100u, 48000u})
        for (LimiterAlgorithm algo : {LimiterAlgorithm::Classic, LimiterAlgorithm::Adaptive})
            for (uint32_t layout = 0u; layout < 4u; ++layout, ++i) {
                const uint64_t got = RunGolden(rate, algo, layout);
                std::printf("  golden[%d] = 0x%016llxull\n", i,
                            static_cast<unsigned long long>(got));
#if defined(_MSC_VER) && defined(_M_X64)
                ok = ok && got == kExpected[i];
#endif
            }
    return ok;
}

} // namespace

int main() {
    struct Test { const char* name; bool (*fn)(); };
    const Test tests[] = {
        {"bypass-no-lookahead-latency", TestBypassHasNoLookaheadLatency},
        {"slow-attack-impulse", TestImpulseIsCaughtEvenWithSlowUserAttack},
        {"dense-wall-bounded", TestDenseWallStaysBounded},
        {"router-live-switch-finite", TestRouterLiveSwitchStaysFinite},
        {"golden-output", TestGoldenOutput},
    };

    bool ok = true;
    for (const Test& test : tests) {
        const bool passed = test.fn();
        std::printf("[%s] %s\n", passed ? "PASS" : "FAIL", test.name);
        ok = ok && passed;
    }
    return ok ? 0 : 1;
}
