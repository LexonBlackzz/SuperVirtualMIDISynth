#ifndef SVMS_CONFIG_H
#define SVMS_CONFIG_H

#include "synth/Types.h"
#include "synth/StageConfig.h"
#include <atomic>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace svms {

enum class LimiterAlgorithm : uint32_t {
    Classic = 0u,
    Adaptive = 1u,
};

static constexpr uint32_t kMaxSoundFontStackEntries = 16u;
static constexpr uint32_t kMaxSoundFontRoutes = 256u;

// Routes one incoming MIDI bank/program to a preset in a SoundFont from the
// priority-ordered stack. A preset value of -1 preserves the incoming program.
struct SoundFontRoute {
    uint32_t soundFontIndex = 0u;
    uint16_t targetBank = 0u;
    int16_t targetPreset = -1;
    uint16_t sourceBank = 0u;
    int16_t sourcePreset = -1;
    bool percussion = false;
};

// The core of a config that names none.  Windows XP has only v3, Linux stays on
// it, and v3 has no fast kernels on Android's ARM.
#if (defined(_WIN32) && !defined(SVMS_XP_COMPAT)) || defined(__ANDROID__)
inline constexpr bool kDefaultV4Core = true;
#else
inline constexpr bool kDefaultV4Core = false;
#endif

struct EngineConfig {
    uint32_t sampleRate;
    uint32_t bufferFrames;
    uint32_t maxVoices;
    // Upper bound for voice-pool, renderer scratch, and worker storage.
    // Zero keeps legacy unlimited behavior.
    uint32_t voiceMemoryBudgetMB;
    // Total voice-render threads. 1 preserves the original audio-thread-only
    // path; 0 selects a conservative automatic count.
    uint32_t renderThreads;
    // Key-sharded engine (synth.shards, 0/1 = off): the voice pool and the
    // event stream are split across N independent engine cores, each with its
    // own ingest ring, compiler thread, voice pool and renderer. Notes go to
    // one shard by (channel,key); every other event goes to all of them.
    uint32_t shards;
    uint32_t maxSampleCacheMB;
    InterpolationMode interpolation;
    FilterType filterType;
    AudioBackend audioBackend;
    RenderBackend renderBackend;
    PanLaw panLaw;
    bool gmVolumeCurve;   // CC7 / CC11 follow the squared GM curve instead of a straight line
    float masterVolume;
    bool limiterEnabled;
    LimiterAlgorithm limiterAlgorithm;
    float limiterThreshold;
    float limiterLookaheadMs;
    float limiterAttackMs;
    float limiterReleaseMs;
    // Opt-in per-MIDI-channel limiter (ChannelLimiter.h): sixteen stereo
    // buses limited independently, then summed into the master chain. Purely
    // post-render; off = bit-identical output.
    bool channelLimiterEnabled;
    float channelLimiterThreshold;   // linear, 0.0316 (-30 dB) .. 1.0
    float channelLimiterReleaseMs;   // 20 .. 1000
    uint32_t tuningEdo = 12u; // 12 or 31; key 155 = middle C in 31EDO
    float velocityCurve;
    float velocityFloor;
    uint8_t velocityIgnoreBelow;
    bool ignoreVelocity;
    bool monoOutput;
    bool enableReverb;
    float reverbMix;
    float reverbRoomSize;
    float reverbDecay;
    float reverbDamping;
    float reverbWidth;
    float reverbDiffusion;
    float reverbPreDelayMs;
    float reverbEarlyLevel;
    float reverbLateLevel;
    float reverbModDepth;
    float reverbModRate;
    float reverbLowCutHz;
    float reverbHighCutHz;
    // Per-voice phase rotation mode (PhaseRotation.h). 0 = Coherent
    // (bit-exact bypass), 1 = Analytic, 2 = Sweep, 3 = Diffuse, 4 = Random.
    // Every voice is rotated by an independent pseudo-random constant angle
    // (Hilbert/quadrature form) at note-on, which decorrelates the coherent
    // black-MIDI "hum" without changing spectral magnitude, loudness, or
    // the sample-exact onset timing.
    uint32_t phaseRotationMode;
    // Same-key note-on coalescing spawn interval. 1 (default) = disabled:
    // every note-on spawns at its exact QPC timestamp. Higher values
    // (power-of-two rounded) collapse same-key repeats inside a fixed
    // 20 ms window into one voice per N hits.
    uint32_t noteOnCollapseThreshold;
    // With coalescing on: a collapsed repeat hit re-excites the key's live
    // voices at its exact frame instead of being dropped (timing-preserving).
    // Off by default.
    bool noteOnReexcite;
    bool enableChorus;
    bool enableFilter;
    bool enableModulators;
    // Realtime GPU render stage (render/GpuStage.h): 0 off [default], 1 auto,
    // 2 OpenGL, 3 Vulkan, 4 D3D11, 5 CUDA (auto tries CUDA, then OpenGL).
    // Restart-applied; the CPU renders every row
    // the GPU can't take.  gpuDeviceIndex picks the adapter within the API.
    uint32_t gpuApi;
    uint32_t gpuDeviceIndex;
    uint32_t eventRingCapacity;
    // Opt-in compiler-side CC collapse: superseded same-(channel,controller)
    // state events are dropped upstream. Off by default.
    bool ccCollapse;
    // Opt-in (default off): inside one compiler page a later pitch bend on a
    // channel replaces the earlier one. Cuts span splitting on bend-spam
    // material; bends reach the engine at most about once per page
    // (a few ms) per channel instead of at every source tick.
    bool bendCollapse;
    // Opt-in (default 0 = off): a note-off that lands closer than this many
    // milliseconds to its key's last note-on is moved to note-on + this
    // length (compiler-side).  Notes shorter than the floor sound for the
    // floor; lowers timing accuracy of note ends.
    uint32_t minNoteMs;
    // Opt-in single-producer ingress fast path (events.fast_producer): the
    // thread that submits first feeds the compiler through a private ring
    // with plain stores instead of the shared MPSC lanes. Off by default.
    bool fastProducer;
    // Opt-in exact note-on merging (NoteMerge.h): identical note-ons on
    // one frame become one voice at N times the gain. Off by default.
    bool noteMerge;
    // Opt-in pairing of note-offs with the newest open note-on on a key
    // (events.nested_note_off), so a short note inside a long one on the same
    // key does not end the long one. Off by default: the oldest is released.
    bool nestedNoteOff;
    // Opt-in half-rate voice bus (quality.half_rate): sustained looping voices
    // with little high-frequency content render at half the output rate and
    // are reconstructed. Nearly lossless, not bit-equal. Off by default.
    bool halfRate;
    // Opt-in block-granular dispatch: admitted events fire at block start
    // instead of their exact intra-block offset. Off by default.
    bool blockTimingMode;
    // Opt-in unbounded render: no wall-time recovery jump, no per-block
    // admission soft cap. Exact schedule at whatever speed the engine
    // manages; audio glitches are accepted. Off by default.
    bool unboundedRender;
    // Optional whole-voice ghost budget per block; 0 = unbounded (default).
    uint32_t ghostBudget;
    // Opt-in large-page backing for the biggest pools (voice SoA, dense
    // shadow). Applied at engine init; silently falls back when the
    // privilege is not held. Off by default.
    bool largePages;
    // Opt-in: when the last client closes its MIDI output the engine goes quiet
    // and stops its audio stream but stays loaded (SoundFont, GPU stage, shards),
    // so the next open starts at once.  A changed config file loads afresh.
    bool keepLoaded;
    // The synthesis core (synth.core, env SVMS_CORE): "v4", a shorter core with
    // no fixed voice ceiling, or "v3", the deprecated one it replaces.
    // Restart-applied.
    bool v4Core;
    // Experimental: a voice stolen on the frame it was launched has played
    // zero samples; skip the steal-fade tail it would leave, which also lets
    // the whole-voice plan launch chains of such steals lazily. Applied at
    // engine init. Off by default (audio unchanged).
    bool dropZeroLifeVictims;
    // v4 core, Performance mode only: a key starts at most one note per
    // 20 ms and repeats join it.  Applied at engine init.  Off by default.
    bool keyMerge;
    // v4 core, Performance mode only: fading voices render at half rate
    // (nothing above 12 kHz in them).  Applied at engine init.  Off by default.
    bool halfRateTails;
    // The same at quarter rate (nothing above 6 kHz); wins over half rate.
    bool quarterRateTails;
    // Held notes (decay, sustain) take the tail rate too once past their onset.
    bool lowRateHeld;
    // Filtered voices take the low-rate tails too (their filter rebuilt).
    bool lowRateFiltered;
    // Low-rate voices read pre-shrunk copies of the samples (more memory).
    bool shrunkSamples;
    // A stolen voice stops at the block start instead of fading out.
    bool stealCut;
    // Only tails whose sound (RMS frequency as played) is at most this go to
    // quarter rate, twice it to half rate; brighter tails stay exact.
    uint32_t lowRateMaxHz;
    // Experimental: staged steal relaunches with deferred ghost copies (bit-
    // identical audio). Applied at engine init. Off by default.
    bool launchStaging;
    // Staged launches also switch on by themselves for a pool of at least
    // kLaunchStagingAutoVoices voices (bit-identical audio). On by default;
    // voices.launch_staging = true forces staging at any pool size.
    bool launchStagingAuto;
    // Experimental bulk block admission: a block carrying more note-ons than
    // this percentage of the voice limit keeps only the loudest (by velocity,
    // the ones at the cut thinned evenly along the block) and never
    // launches the rest. 0 = off (default),
    // so every note-on is launched and stolen in order as before.
    uint32_t bulkAdmissionPercent;
    // Render-time cap, percent of a block's real duration (0 = off): over
    // it, only the loudest new notes start (RenderCapGovernor).
    uint32_t renderCapPercent;
    // Experimental: bucketed steal index (O(1) updates; the victim is taken
    // from the quietest 16-bit level bucket instead of the exact minimum).
    // Applied at engine init. Off by default (exact tournament tree).
    bool stealIndexBuckets;
    // Sampled stealing (voices.sampled_steal): a full pool takes a bounded
    // sample of voices instead of the quietest one. Applied at engine init.
    // Off by default.
    bool sampledSteal;
    // audio.mono_downmix: both output channels carry the average of left and
    // right. Live-togglable.
    bool monoDownmix;
    // audio.large_blocks: WASAPI shared renders only once half its buffer is
    // free, so blocks follow the buffer size instead of the ~10 ms device
    // period (fewer, larger blocks: less per-block overhead). Off by default.
    bool largeBlocks;
    // audio.microsoft_synth: sounds like the synth built into Windows. The
    // engine renders at 22050 Hz and clips hard instead of limiting. WASAPI
    // shared only. Off by default.
    bool microsoftSynth;
    // Synth backend routed by the event sink: 0 = SVMS engine (default,
    // in-process), 1 = external SVMS-API DLL, 2 = external KDMAPI DLL,
    // 3 = WinMM MIDI-out device. External backends own their own audio
    // output; the driver forwards events and renders silence. Applied at
    // driver init (restart to change).
    uint32_t apiBackend;
    std::wstring apiBackendDll;   // backend DLL path (kinds 1 and 2)
    bool apiAllowNested;          // permit an external backend inside a nested SVMS plugin chain (default off)
    uint32_t apiWinMmDevice;      // WinMM MIDI-out device index (kind 3)
    EventOverflowMode eventOverflowMode;
    uint32_t highPriorityVelocity;
    uint32_t shedStartPercent;
    uint32_t maxEventsPerBlock;
    float voiceRetireThreshold;
    // Opt-in per-key voice cap (0 = off): a note-on for a (channel,note)
    // already playing at the cap replaces the oldest key member instead of
    // growing the pileup. syndrv-style; release tails never count.
    uint32_t perKeyVoiceCap;
    // Opt-in (default off): drop a note-on that would be the first steal
    // victim anyway (BASSMIDI-style) instead of launching it. Changes which
    // notes sound under saturation; Quality steal policy only.
    bool stealReject;
    // Thread affinity policy: 0 off, 1 RT threads -> P-cores,
    // 2 + workers -> E-cores. No-op on single-class CPUs and XP.
    uint32_t threadAffinityMode;
    // Render threads sit just below the player's own threads (ThreadAffinity.h).
    bool yieldToPlayer;
    bool correctnessMode;
    // Voice decimation (opt-in, restart-applied): above the tier voice
    // counts the quietest voices stop mixing (state still advances).
    bool decimation;
    // With decimation on: rank by audibility (envelope level x output gain)
    // instead of velocity. Opt-in listening test, default off.
    bool decimationByLevel;
    // Opt-in (default off): AVX2 release, sustain and attack/decay chunks
    // advance gain and phase per 8 frames in closed form instead of frame by
    // frame. Faster; output differs from the exact path by float rounding
    // (the closed-form phase is the closer one to the true position at large
    // offsets), sample data and interpolation are untouched.
    bool fastChunkMath;
    // On by default: at small blocks, voices no event touches this block
    // render eight per vector (the lean path); voice state stays identical to
    // the per-voice path. Off is the escape hatch (env SVMS_LEAN_VOICES=0).
    bool leanVoices;
    // With decimation on: retire releasing voices muted this many blocks in
    // a row (0 = off). Opt-in listening test.
    uint32_t decimationCullBlocks;
    bool diagnosticsEnabled;
    bool diagnosticsWindow;
    bool diagnosticsDebugOutput;
    // Optional driver-owned physical MIDI input. The friendly name is
    // resolved against the genuine system WinMM device list at startup.
    bool midiInputEnabled;
    std::wstring midiInputDevice;
    // "default" (and legacy empty values) select the current Windows default
    // render endpoint. Otherwise this is an exact (case-insensitive) WASAPI
    // endpoint friendly name.
    std::wstring audioDevice;
    // ASIO only: first output of the stereo pair, 0-based (0 = outputs 1/2).
    uint32_t asioFirstChannel = 0u;
    std::wstring soundFontPath;
    // Canonical priority order. soundFontPath mirrors entry zero for older
    // configurations and APIs that only understand one bank.
    std::vector<std::wstring> soundFontPaths;
    std::vector<SoundFontRoute> soundFontRoutes;
    // Per-MIDI-channel SoundFont assignment: 0 = automatic (stack priority),
    // N = the Nth stack entry (1-based) answers that channel first.
    uint8_t soundFontChannels[16];
    std::wstring configPath;
    std::string configWarning;
    StageConfig stage;

    static EngineConfig Default();
    static EngineConfig Load();
    bool Validate() const;
};

// Active V3 configuration location. A portable config beside winmm.dll takes
// precedence over the Roaming AppData configuration.
std::wstring GetV3ConfigPath();
std::wstring GetV3LocalConfigPath();
std::wstring GetV3AppDataConfigPath();
std::wstring GetV3ModuleDirectory();
// An explicit absolute or DLL-relative synth.soundfont wins. If it is absent
// or missing, deterministically discover .sf2/.sfz files beneath winmm.dll's
// directory. Relative subpaths are retained for SFZ-relative sample lookup.
std::wstring ResolveV3SoundFontPath(const EngineConfig& cfg,
                                    std::string* warning = nullptr);
std::vector<std::wstring> ResolveV3SoundFontPaths(
    const EngineConfig& cfg, std::string* warning = nullptr);

// Control-thread JSON access used by the native API. Reads return the complete
// selected document. Merge patches are serialized under the same cross-process
// mutex as first-run creation, preserve untouched/unknown fields, reject a
// malformed or unsupported schema, and use the existing atomic replace path.
bool ReadV3ConfigJson(std::string& document,
                      std::string* warning = nullptr);
bool PatchV3ConfigJson(const char* mergePatch, size_t mergePatchBytes,
                       std::string* warning = nullptr);

// The whole configuration as a JSON document (config.json layout), and the
// reverse: apply a (possibly partial) document onto cfg. Returns false and
// names the rejected keys in *warning when a value has the wrong type or range.
std::string MakeConfigJsonText(const EngineConfig& cfg);
std::string WideToUtf8Path(const std::wstring& path);
bool ApplyConfigJsonText(const std::string& document, EngineConfig& cfg,
                         std::string* warning = nullptr);

struct RuntimeConfigSnapshot {
    float masterVolume;
    float velocityCurve;
    float velocityFloor;
    uint8_t velocityIgnoreBelow;
    bool ignoreVelocity;
    bool monoOutput;
    bool enableReverb;
    bool enableChorus;
    bool enableFilter;
    bool enableModulators;
    InterpolationMode interpolation;
    FilterType filterType;
    PanLaw panLaw;
    bool correctnessMode;
    bool gmVolumeCurve = true;
};

// The live part of `cfg`.  Zeroed first: the driver compares snapshots as bytes.
inline void FillSnapshot(const EngineConfig& cfg, RuntimeConfigSnapshot& s) {
    std::memset(static_cast<void*>(&s), 0, sizeof(s));
    s.masterVolume = cfg.masterVolume;
    s.velocityCurve = cfg.velocityCurve;
    s.velocityFloor = cfg.velocityFloor;
    s.velocityIgnoreBelow = cfg.velocityIgnoreBelow;
    s.ignoreVelocity = cfg.ignoreVelocity;
    s.monoOutput = cfg.monoOutput;
    s.enableReverb = cfg.enableReverb;
    s.enableChorus = cfg.enableChorus;
    s.enableFilter = cfg.enableFilter;
    s.enableModulators = cfg.enableModulators;
    s.interpolation = cfg.interpolation;
    s.filterType = cfg.filterType;
    s.panLaw = cfg.panLaw;
    s.correctnessMode = cfg.correctnessMode;
    s.gmVolumeCurve = cfg.gmVolumeCurve;
}

// ── Atomic process-local live-config mailbox ───────────────────────────
// Every field is std::atomic so the audio thread's seqlock-guarded copy
// never performs a non-atomic read while the control thread is writing.
// Writer (control thread): bump liveMailboxSeq_ to ODD, store the fields,
//   then bump to EVEN (release) — the sequence only ever increases, so no
//   odd/even ABA and no torn capture can be mistaken for a settled one.
// Reader (audio thread): load the sequence once per render block; copy
//   only when even and unchanged after the copy; skip DSP application
//   entirely when the sequence equals the last applied value.

// Plain (non-atomic) mirror of the live mailbox, used by the control
// thread as the last-applied echo and by the audio thread as its applied
// record.  Never shared across threads directly.
struct NonAtomicLiveConfigMailbox {
    float masterVolume = 1.0f;
    bool  correctnessMode = false;
    uint32_t maxVoices = 1000u;
    bool  reverbEnabled = false;
    float reverbMix = 0.25f;
    float reverbRoomSize = 0.60f;
    float reverbDecay = 0.50f;
    float reverbDamping = 0.35f;
    float reverbWidth = 1.0f;
    float reverbDiffusion = 0.70f;
    float reverbPreDelayMs = 12.0f;
    float reverbEarlyLevel = 0.35f;
    float reverbLateLevel = 0.85f;
    float reverbModDepth = 0.30f;
    float reverbModRate = 0.35f;
    float reverbLowCutHz = 70.0f;
    float reverbHighCutHz = 16000.0f;
    uint32_t phaseRotationMode = 0u;
    bool  limiterEnabled = true;
    uint32_t limiterAlgorithm = static_cast<uint32_t>(LimiterAlgorithm::Adaptive);
    float limiterThreshold = 0.95f;
    float limiterAttackCoeff = 0.25f;
    float limiterReleaseCoeff = 0.001f;
    uint32_t limiterDelayFrames = 128;
    bool channelLimiterEnabled = false;
    float channelLimiterThreshold = 0.5011872336272722f;
    float channelLimiterReleaseMs = 150.0f;
};

struct LiveConfigMailbox {
    // Master / engine limits
    std::atomic<float> masterVolume{1.0f};
    std::atomic<bool>  correctnessMode{false};
    std::atomic<uint32_t> maxVoices{1000u};

    // Reverb
    std::atomic<bool>  reverbEnabled{false};
    std::atomic<float> reverbMix{0.25f};
    std::atomic<float> reverbRoomSize{0.60f};
    std::atomic<float> reverbDecay{0.50f};
    std::atomic<float> reverbDamping{0.35f};
    std::atomic<float> reverbWidth{1.0f};
    std::atomic<float> reverbDiffusion{0.70f};
    std::atomic<float> reverbPreDelayMs{12.0f};
    std::atomic<float> reverbEarlyLevel{0.35f};
    std::atomic<float> reverbLateLevel{0.85f};
    std::atomic<float> reverbModDepth{0.30f};
    std::atomic<float> reverbModRate{0.35f};
    std::atomic<float> reverbLowCutHz{70.0f};
    std::atomic<float> reverbHighCutHz{16000.0f};
    std::atomic<uint32_t> phaseRotationMode{0u};

    // Limiter
    std::atomic<bool>     limiterEnabled{true};
    std::atomic<uint32_t> limiterAlgorithm{static_cast<uint32_t>(LimiterAlgorithm::Adaptive)};
    std::atomic<float>    limiterThreshold{0.95f};
    std::atomic<float>    limiterAttackCoeff{0.25f};
    std::atomic<float>    limiterReleaseCoeff{0.001f};
    std::atomic<uint32_t> limiterDelayFrames{128};

    // Per-MIDI-channel limiter (release travels as milliseconds; the audio
    // thread derives the one-pole coefficient from its known sample rate).
    std::atomic<uint32_t> channelLimiterEnabled{0u};
    std::atomic<float>    channelLimiterThreshold{0.5011872336272722f};
    std::atomic<float>    channelLimiterReleaseMs{150.0f};

    void InitFromEngineConfig(const EngineConfig& cfg, uint32_t sampleRate) {
        masterVolume.store(cfg.masterVolume, std::memory_order_relaxed);
        correctnessMode.store(cfg.correctnessMode, std::memory_order_relaxed);
        maxVoices.store(cfg.maxVoices, std::memory_order_relaxed);

        reverbEnabled.store(cfg.enableReverb, std::memory_order_relaxed);
        reverbMix.store(cfg.reverbMix, std::memory_order_relaxed);
        reverbRoomSize.store(cfg.reverbRoomSize, std::memory_order_relaxed);
        reverbDecay.store(cfg.reverbDecay, std::memory_order_relaxed);
        reverbDamping.store(cfg.reverbDamping, std::memory_order_relaxed);
        reverbWidth.store(cfg.reverbWidth, std::memory_order_relaxed);
        reverbDiffusion.store(cfg.reverbDiffusion, std::memory_order_relaxed);
        reverbPreDelayMs.store(cfg.reverbPreDelayMs, std::memory_order_relaxed);
        reverbEarlyLevel.store(cfg.reverbEarlyLevel, std::memory_order_relaxed);
        reverbLateLevel.store(cfg.reverbLateLevel, std::memory_order_relaxed);
        reverbModDepth.store(cfg.reverbModDepth, std::memory_order_relaxed);
        reverbModRate.store(cfg.reverbModRate, std::memory_order_relaxed);
        reverbLowCutHz.store(cfg.reverbLowCutHz, std::memory_order_relaxed);
        reverbHighCutHz.store(cfg.reverbHighCutHz, std::memory_order_relaxed);
        phaseRotationMode.store(cfg.phaseRotationMode, std::memory_order_relaxed);

        limiterEnabled.store(cfg.limiterEnabled, std::memory_order_relaxed);
        limiterAlgorithm.store(static_cast<uint32_t>(cfg.limiterAlgorithm),
                               std::memory_order_relaxed);
        limiterThreshold.store(cfg.limiterThreshold, std::memory_order_relaxed);
        limiterDelayFrames.store((std::min)(8192u,
            static_cast<uint32_t>(
                cfg.limiterLookaheadMs * sampleRate * 0.001f + 0.5f)),
            std::memory_order_relaxed);
        float attackSamples = (std::max)(1.0f,
            cfg.limiterAttackMs * sampleRate * 0.001f);
        float releaseSamples = (std::max)(1.0f,
            cfg.limiterReleaseMs * sampleRate * 0.001f);
        limiterAttackCoeff.store(1.0f - std::exp(-1.0f / attackSamples),
                                 std::memory_order_relaxed);
        limiterReleaseCoeff.store(1.0f - std::exp(-1.0f / releaseSamples),
                                  std::memory_order_relaxed);
        channelLimiterEnabled.store(cfg.channelLimiterEnabled ? 1u : 0u,
                                    std::memory_order_relaxed);
        channelLimiterThreshold.store(cfg.channelLimiterThreshold,
                                      std::memory_order_relaxed);
        channelLimiterReleaseMs.store(cfg.channelLimiterReleaseMs,
                                      std::memory_order_relaxed);
    }

    // Field-by-field copy (LiveConfigMailbox is not copy-assignable
    // because of its atomic members).  Memory_order_relaxed is correct
    // for both directions: the caller owns the seqlock sync.
    void StoreToNonAtomic(svms::NonAtomicLiveConfigMailbox& out) const {
        out.masterVolume = masterVolume.load(std::memory_order_relaxed);
        out.correctnessMode = correctnessMode.load(std::memory_order_relaxed);
        out.maxVoices = maxVoices.load(std::memory_order_relaxed);
        out.reverbEnabled = reverbEnabled.load(std::memory_order_relaxed);
        out.reverbMix = reverbMix.load(std::memory_order_relaxed);
        out.reverbRoomSize = reverbRoomSize.load(std::memory_order_relaxed);
        out.reverbDecay = reverbDecay.load(std::memory_order_relaxed);
        out.reverbDamping = reverbDamping.load(std::memory_order_relaxed);
        out.reverbWidth = reverbWidth.load(std::memory_order_relaxed);
        out.reverbDiffusion = reverbDiffusion.load(std::memory_order_relaxed);
        out.reverbPreDelayMs = reverbPreDelayMs.load(std::memory_order_relaxed);
        out.reverbEarlyLevel = reverbEarlyLevel.load(std::memory_order_relaxed);
        out.reverbLateLevel = reverbLateLevel.load(std::memory_order_relaxed);
        out.reverbModDepth = reverbModDepth.load(std::memory_order_relaxed);
        out.reverbModRate = reverbModRate.load(std::memory_order_relaxed);
        out.reverbLowCutHz = reverbLowCutHz.load(std::memory_order_relaxed);
        out.reverbHighCutHz = reverbHighCutHz.load(std::memory_order_relaxed);
        out.phaseRotationMode = phaseRotationMode.load(std::memory_order_relaxed);
        out.limiterEnabled = limiterEnabled.load(std::memory_order_relaxed);
        out.limiterAlgorithm = limiterAlgorithm.load(std::memory_order_relaxed);
        out.limiterThreshold = limiterThreshold.load(std::memory_order_relaxed);
        out.limiterAttackCoeff = limiterAttackCoeff.load(std::memory_order_relaxed);
        out.limiterReleaseCoeff = limiterReleaseCoeff.load(std::memory_order_relaxed);
        out.limiterDelayFrames = limiterDelayFrames.load(std::memory_order_relaxed);
        out.channelLimiterEnabled =
            channelLimiterEnabled.load(std::memory_order_relaxed) != 0u;
        out.channelLimiterThreshold =
            channelLimiterThreshold.load(std::memory_order_relaxed);
        out.channelLimiterReleaseMs =
            channelLimiterReleaseMs.load(std::memory_order_relaxed);
    }
};

} // namespace svms

#endif
