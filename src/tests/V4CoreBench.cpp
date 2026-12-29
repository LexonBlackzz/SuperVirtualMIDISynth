// Cost of the v4 core per voice-sample on synthetic voices:
//   svms_v4_core_bench [voices] [frames] [threads] [loopFrames] [filter 0|1|2] [release 0|1] [backend 0|1|2]
// The notes repeat, so copies share voices; SVMS_V4_EACH=1 renders every voice.
// SVMS_V4_GPU=1 renders on the GPU stage (Vulkan device 0); SVMS_V4_PERF=1 runs
// Performance mode.
#include "core/Core.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace svms;
using namespace svms::core;

int main(int argc, char** argv) {
    auto arg = [&](int i, uint32_t d) { return argc > i ? uint32_t(std::strtoul(argv[i], nullptr, 10)) : d; };
    const uint32_t voices = arg(1, 8192u), frames = arg(2, 2048u), threads = arg(3, 1u);
    const uint32_t loop = arg(4, 2000u), filter = arg(5, 0u), release = arg(6, 0u), backend = arg(7, 2u);
    const uint32_t total = 48000u;
    std::unique_ptr<SF2Data> d(new SF2Data());
    std::vector<int16_t> store(total + 8u);
    for (uint32_t i = 0u; i < total; ++i) store[i] = int16_t(8000.0 * std::sin(i * 0.05));
    d->presetCount = 1u;
    d->sampleCount = 1u;
    d->samples[0].sampleRate = 48000u;
    d->samples[0].originalPitch = 60u;
    SFSampleRegion& r = d->regions[0];
    r = SFSampleRegion{};
    r.keyHi = 127u; r.velHi = 127u; r.rootKey = 60; r.loopMode = 1u; r.scaleTuning = 100;
    r.attackVolEnv = r.decayVolEnv = r.holdVolEnv = r.delayVolEnv = -12000;
    r.releaseVolEnv = 2400;   // 4 s
    r.delayVibLfo = -12000;
    r.startOffset = 0; r.endOffset = int32_t(total) - 1;
    r.loopStartOffset = 1000; r.loopEndOffset = int32_t(1000u + loop);
    // filter: 0 = none, 1 = low-pass at 8000 cents (~840 Hz), 2 = open (13500 cents).
    r.filterType = uint8_t(filter ? FilterType::LowPass2Pole : FilterType::None);
    r.initialFilterFc = filter == 1u ? 8000 : 13500;
    d->regionCount = 1u;
    d->presetRegionCount[0] = 1u;
    d->sampleData = store.data();
    d->sampleDataFrames = total;
    CoreFonts fonts;
    fonts.data[0] = d.get();
    fonts.count = 1u;
    fonts.samples = store.data();
    fonts.frames = total;
    CoreConfig c;
    c.maxVoices = voices;
    c.maxFrames = frames;
    c.renderThreads = threads;
    c.backend = RenderBackend(backend);
    if (const char* g = std::getenv("SVMS_V4_GPU")) c.gpu = g[0] == '1';
    if (const char* p = std::getenv("SVMS_V4_PERF")) c.performance = p[0] == '1';
    if (const char* e = std::getenv("SVMS_V4_EACH"))
        if (e[0] == '1') c.stackNotes = c.shareVoices = false;
    if (const char* h = std::getenv("SVMS_V4_HALF")) c.halfRateTails = h[0] == '1';
    if (const char* q = std::getenv("SVMS_V4_QUARTER")) c.quarterRateTails = q[0] == '1';
    if (const char* held = std::getenv("SVMS_V4_LOW_RATE_HELD")) c.lowRateHeld = held[0] == '1';
    if (const char* hz = std::getenv("SVMS_V4_LOW_MAX_HZ")) c.lowRateMaxHz = float(std::atof(hz));
    Core core;
    if (!core.Init(c, fonts)) return 1;
    std::vector<float> L(frames), R(frames);
    std::vector<RenderEvent> ev;
    for (uint32_t i = 0u; i < voices; ++i) {
        RenderEvent e{};
        e.type = RenderEventType::NoteOn;
        e.channel = uint8_t(i % 8u);
        e.data1 = uint8_t(36 + i % 60u);
        e.data2 = 100u;
        e.count = 1u;
        ev.push_back(e);
    }
    core.Render(ev.data(), uint32_t(ev.size()), L.data(), R.data(), frames);
    if (release) {
        ev.clear();
        for (uint8_t ch = 0; ch < 8u; ++ch) {
            RenderEvent e{};
            e.type = RenderEventType::ControlChange; e.channel = ch; e.data1 = 123u; e.count = 1u;
            ev.push_back(e);
        }
        core.Render(ev.data(), uint32_t(ev.size()), L.data(), R.data(), frames);
    }
    const int blocks = 20;
    const auto t0 = std::chrono::steady_clock::now();
    for (int b = 0; b < blocks; ++b) core.Render(nullptr, 0u, L.data(), R.data(), frames);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double vs = double(core.Stats().active) * frames * blocks;
    std::printf("%s active %u: %.2f ns/voice-sample (%.2f cycles @4.5GHz, x%u threads), %.2f ms/block = %.0f%% of realtime\n",
                core.BackendName(), core.Stats().active, s * 1e9 / vs, s * 4.5e9 / vs * threads, threads,
                s * 1e3 / blocks, 100.0 * s / blocks / (frames / 48000.0));
    const CoreStats st = core.Stats();
    std::printf("  voices really rendered: %u\n", st.rendered);
    std::printf("  per block: plan %.2f ms, render %.2f ms, post %.2f ms\n", st.planSeconds * 1e3 / (blocks + 1 + release),
                st.renderSeconds * 1e3 / (blocks + 1 + release), st.postSeconds * 1e3 / (blocks + 1 + release));
    return 0;
}
