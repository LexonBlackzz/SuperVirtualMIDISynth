// The v4 synthesis core: channel state, note launch, voices, stealing and
// rendering behind one call per block.  The host keeps everything around it:
// ingress, scheduling, audio output and the post chain (limiters, reverb,
// stage).  Events arrive in the same block arrays RenderScalar::RenderBlock
// takes, each applied at its exact frame in array order.
#pragma once

#include "render/RenderEvent.h"
#include "synth/Config.h"
#include "synth/SoundFont.h"
#include "synth/Types.h"

#include <cstdint>
#include <memory>

namespace svms { class RenderCapGovernor; }

namespace svms::core {

// One SoundFont stack in priority order.  Sample indices are absolute in
// `samples` (each font's regions start at sampleBase[i]); the store and the
// optional Hilbert companion carry 8 zero frames of padding past `frames`.
// Both belong to the host and stay until the block after the next SetFonts.
struct CoreFonts {
    const SF2Data* data[kMaxSoundFontStackEntries]{};
    uint32_t sampleBase[kMaxSoundFontStackEntries]{};
    uint32_t count = 0u;
    const int16_t* samples = nullptr;
    const int16_t* hilbert = nullptr;
    uint32_t frames = 0u;
    const SoundFontRoute* routes = nullptr;
    uint32_t routeCount = 0u;
    int8_t channelFont[kChannelCount]{-1, -1, -1, -1, -1, -1, -1, -1,
                                      -1, -1, -1, -1, -1, -1, -1, -1};
};

// Whether synth.gpu_api can turn the v4 GPU stage on.  Not in 0.14: after a storm
// of notes one side of the limiter's output sometimes went silent (see the test
// svms_v4_gpu_driver).  The stage itself, its tests and its bench are still built.
inline constexpr bool kGpuStageOffered = false;

struct CoreConfig {
    uint32_t maxVoices = 1000u;                // the user's limit, any size
    uint32_t initialVoices = 4096u;            // the pool starts here and grows on demand
    uint32_t maxFrames = 4096u;
    uint32_t sampleRate = 48000u;
    uint32_t renderThreads = 1u;               // 0 = hardware concurrency
    RenderBackend backend = RenderBackend::Auto;
    uint32_t rotationMode = 0u;                // phase_rotation.mode, 0..4
    bool decimation = false;                   // quality.decimation
    // Performance mode (quality.correctness_mode off): shortcuts that change
    // the output a little for speed.  Off = every block is exact.
    bool performance = false;
    uint32_t renderCapPercent = 0u;            // voices.render_cap_percent
    bool dropZeroLifeVictims = false;          // voices.drop_zero_life_victims
    bool keyMerge = false;                     // voices.key_merge (performance mode only)
    bool halfRateTails = false;                // voices.half_rate_tails (performance mode only)
    bool quarterRateTails = false;             // voices.quarter_rate_tails: tails at quarter rate (performance mode only)
    bool lowRateFiltered = true;               // voices.low_rate_filtered: filtered voices take low-rate tails too
    bool shrunkSamples = false;                // voices.shrunk_samples: low-rate voices read pre-shrunk sample copies
    bool stealCut = false;                     // voices.steal_cut: a stolen voice stops at the block start (performance mode only)
    bool lowRateHeld = false;                  // voices.low_rate_held: decay/sustain at the tail rate too (needs a tail rate)
    // Only tails whose sound is dark enough go to a low rate: RMS frequency
    // (as played, after pitch) at most this for quarter rate, twice it for half.
    float lowRateMaxHz = 4000.0f;               // voices.low_rate_max_hz
    uint32_t tuningEdo = 12u;                  // tuning.edo: 12 or 31 (melodic channels)
    bool pairStereo = true;                    // stereo pairs share a voice (off = two voices, to compare)
    bool stackNotes = true;                    // exact copies of a note share a voice (off = one each, to compare)
    bool shareVoices = true;                   // voices alike but for loudness and pan render once (off = each, to compare)
    bool filterRows = true;                    // filtered voices sixteen at a time (off = one by one, to compare)
    bool unrollLoops = true;                   // short loops copied out (same output; tests turn it off)
    void (*workerStart)() = nullptr;           // called first on each worker thread (the host sets its priority)
    // Voices live and render on the GPU (Vulkan device `gpuDevice` in the
    // configurator's order).  No CPU fallback: a late GPU block is a late
    // block, so this suits large buffers.  Phase rotation keeps the core on
    // the CPU; a lost device drops its voices and the core goes on on the CPU.
    bool gpu = false;
    uint32_t gpuDevice = 0u;
    RuntimeConfigSnapshot live{1.0f, 1.0f, 0.0f, 0u, false, false, false,
                               false, true, true, InterpolationMode::Linear,
                               FilterType::LowPass2Pole, PanLaw::ConstantPower,
                               false, true};
};

// The user's settings for the core, the same live and offline.  The host adds
// its block size, rate, threads and GPU.
inline CoreConfig MakeCoreConfig(const EngineConfig& cfg) {
    CoreConfig c;
    c.maxVoices = cfg.maxVoices;
    c.backend = cfg.renderBackend;
    c.rotationMode = cfg.phaseRotationMode;
    c.decimation = cfg.decimation;
    c.performance = !cfg.correctnessMode;
    c.renderCapPercent = cfg.renderCapPercent;
    c.dropZeroLifeVictims = cfg.dropZeroLifeVictims;
    c.keyMerge = cfg.keyMerge;
    c.halfRateTails = cfg.halfRateTails;
    c.quarterRateTails = cfg.quarterRateTails;
    c.lowRateHeld = cfg.lowRateHeld;
    c.lowRateFiltered = cfg.lowRateFiltered;
    c.shrunkSamples = cfg.shrunkSamples;
    c.stealCut = cfg.stealCut;
    c.lowRateMaxHz = float(cfg.lowRateMaxHz);
    c.tuningEdo = cfg.tuningEdo;
    FillSnapshot(cfg, c.live);
    return c;
}

struct CoreStats {
    uint32_t active = 0u, ghosts = 0u, mixed = 0u;
    uint64_t launches = 0u, steals = 0u, dropped = 0u, resets = 0u;
    uint64_t gpuLate = 0u;   // GPU blocks that took longer than their audio
    double planSeconds = 0.0, renderSeconds = 0.0, postSeconds = 0.0;
    uint64_t voiceSamples = 0u, segments = 0u, ghostsLost = 0u;
    uint32_t capacity = 0u;                    // slots allocated now (<= the limit)
    uint64_t halfRateBlocks = 0u;              // half-rate tails: voice-blocks rendered at half rate
    uint64_t quarterRateBlocks = 0u;           // deep tails: voice-blocks rendered at quarter rate
    uint64_t shrunkBlocks = 0u;                // low-rate voice-blocks that read a shrunk sample copy
    uint64_t rowBlocks = 0u;                   // filtered voice-blocks rendered sixteen at a time
    uint64_t merged = 0u;                      // key merging: note-ons joined to a recent one
    uint32_t pairs = 0u;                       // stereo pairs playing (each counts as two in `active`)
    uint32_t rendered = 0u;                    // voices really rendered: pairs, stacked notes and shared voices are one
    uint32_t releasing = 0u, held = 0u;        // last block: voices releasing / held by a pedal
    bool gpu = false;                          // voices render on the GPU
};

// A note-on the host still wants (termination fences); null = all.  Also told
// of each CC120/CC123 as it plays, whose answer does not matter.
using NoteOnAdmit = bool (*)(const RenderEvent& event, void* user);

class Core {
public:
    Core();
    ~Core();
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;

    bool Init(const CoreConfig& config, const CoreFonts& fonts);
    void SetAdmit(NoteOnAdmit admit, void* user);
    void ApplyLive(const RuntimeConfigSnapshot& live);  // next block
    void SetRenderCap(uint32_t percent);                 // next block
    void SetDecimation(bool on);                         // next block
    void SetPerformance(bool on);                        // next block
    void SetFonts(const CoreFonts& fonts);               // next block, voices fade
    void SetSampleRate(uint32_t rate);                   // next block, voices fade
    void Resize(uint32_t maxVoices);                     // next block, voices fade
    void SetVoiceLimit(uint32_t maxVoices);              // live, next block: the pool grows to it, or
                                                         // new notes steal until under it
    // Renders `frames` (≤ maxFrames) frames.  Output is overwritten.  With
    // bus planes every voice mixes into its MIDI channel's plane instead
    // (planes are overwritten too) and L/R are left zero.
    void Render(const RenderEvent* events, uint32_t count, float* left,
                float* right, uint32_t frames, float* const* busLeft = nullptr,
                float* const* busRight = nullptr);
    CoreStats Stats() const;
    const char* BackendName() const;
    const char* GpuError() const;                        // why CoreConfig::gpu is not running, or ""

    RenderBackend Backend() const;
    uint32_t Threads() const;
    RenderCapGovernor& RenderCapForTest();
    uint8_t Program(uint32_t channel) const;             // the last one chosen, 255: none yet (any thread)

    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace svms::core
