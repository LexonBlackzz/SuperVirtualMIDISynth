#ifndef SVMS_TYPES_H
#define SVMS_TYPES_H

#include "synth/Portability.h"
#include "synth/LargePages.h"
#include "synth/PhaseFx.h"
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <new>

namespace svms {

constexpr uint32_t kChannelCount = 16;
constexpr uint32_t kNoteCount = 256;
// Logical hard ceiling. Storage is sized to the configured pool, so this does
// not impose a 500K allocation on ordinary 1K/4K instances. A build can raise
// it (CMake SVMS_MAX_POLYPHONY) for offline renders with huge pools.
#ifndef SVMS_MAX_POLYPHONY
#define SVMS_MAX_POLYPHONY 524288
#endif
constexpr uint32_t kMaxPolyphony = SVMS_MAX_POLYPHONY;
constexpr uint32_t kSamplesPerPage = 4096;
#if defined(__ANDROID__)
constexpr uint32_t kDefaultSampleRate = 48000;   // what phones play at
constexpr uint32_t kDefaultBufferFrames = 1024;
#else
constexpr uint32_t kDefaultSampleRate = 44100;
constexpr uint32_t kDefaultBufferFrames = 2048;
#endif
constexpr uint32_t kMaxVoicesDefault = 1000;

constexpr uint32_t kMixBufferAlign = 64;

// Logical event counts, not bytes.  Only the queued part of the ring is ever
// touched, so a big ring costs memory, not cache; it just absorbs bursts.  The
// per-block cap matches it: one 1024-frame block at 15M notes/s is ~320k
// events, and overload is the render-time cap's job, not this one's.
constexpr uint32_t kDefaultEventRingCapacity = 2097152;
constexpr uint32_t kDefaultMaxEventsPerBlock = 2097152;
constexpr uint32_t kEventBufferCapacity = kDefaultEventRingCapacity;
// Configuration is intentionally not capped to a cache-size-derived value.
// Runtime allocation and the process address space define the practical
// ceiling (especially for 32-bit/XP builds).
constexpr uint32_t kMaxConfigurableEventCapacity = UINT32_MAX;
constexpr uint32_t kMaxEventsPerBlock = UINT32_MAX;

constexpr uint32_t kNewbornProtectSamples = 64;
// A stolen voice is not allowed to disappear at an arbitrary waveform
// phase. Keep a compact copy for a short fixed ramp. Sixty-four output frames
// suppress the discontinuity without retaining a near-second voice layer
// throughout sustained full-pool stealing.
constexpr uint32_t kStealFadeFrames = 64;
constexpr uint32_t kStealTailReserve = 50;
// BASSMIDI converts its internal voice gain back to mixer amplitude with a
// 1/42000 factor. Keep the inverse scale so loudness and age retain the same
// relative weight in the replicated victim score.
constexpr float kBassMidiStealGainScale = 42000.0f;

// Raw MIDI ingress record. Producers capture both timestamp and global
// sequence before any backpressure wait.
struct TimestampedMidiEvent {
    uint64_t qpcTimestamp;
    uint32_t message;
    uint32_t sequence;
};

// Sequence comparisons remain valid across uint32 wrap as long as the live
// window is smaller than 2^31 events (the complete ingress capacity is well
// below that).  Equality is included because the terminating controller owns
// the fence sequence itself.
inline bool SequenceAtOrBefore(uint32_t sequence, uint32_t fence) noexcept {
    return static_cast<int32_t>(sequence - fence) <= 0;
}

// Voice decimation tiers (opt-in, see RenderScalar::SetDecimationEnabled):
// step 1 through 10,000 voices, 2 through 25,000, 4 through 50,000, 8
// through 150,000, 16 beyond.  A step of N lets the loudest 1/N of the
// voices (by velocity) keep mixing; the rest still advance their state.
constexpr uint32_t kDecimationTier1 = 10000;
constexpr uint32_t kDecimationTier2 = 25000;
constexpr uint32_t kDecimationTier3 = 50000;
constexpr uint32_t kDecimationTier4 = 150000;

inline uint32_t ComputeDecimationStep(uint32_t activeVoiceCount) {
    if (activeVoiceCount <= kDecimationTier1) return 1;
    if (activeVoiceCount <= kDecimationTier2) return 2;
    if (activeVoiceCount <= kDecimationTier3) return 4;
    if (activeVoiceCount <= kDecimationTier4) return 8;
    return 16;
}

enum class EventType : uint8_t {
    NoteOn = 0,
    NoteOff = 1,
    ControlChange = 2,
    ProgramChange = 3,
    PitchBend = 4,
    ChannelPressure = 5,
    KeyPressure = 6,
    AllNotesOff = 7,
    AllSoundOff = 8,
    ResetAllControllers = 9,
    SystemExclusive = 10,
    Invalid = 0xFF,
};

enum class EventOverflowMode : uint8_t {
    PriorityVelocity = 0,
    LosslessBackpressure = 1,
    // Source compatibility with the pre-stabilization names.
    DropOnOverflow = PriorityVelocity,
    NoDropBackpressure = LosslessBackpressure,
};

// Audio-thread-owned counters.  Producers only update submitted/accepted/
// dropped and blocked QPC counters through the driver's admission path.
struct EventTelemetry {
    uint64_t submitted = 0;
    uint64_t accepted = 0;
    uint64_t dropped = 0;
    uint64_t producerBlockedQPC = 0;
    uint64_t backpressureBlocks = 0;
    uint64_t ingressHighWater = 0;
    uint64_t scheduledHighWater = 0;
    uint64_t dispatched = 0;
    uint64_t late = 0;
    // Events admitted with targetFrame already behind the render cursor:
    // admission clamps their offset to frame 0, so every one of them lands on
    // the block-start sample. This is the only block-grid-coupled timing
    // distortion in the live chain and the suspected mechanism behind the
    // load-dependent 100 Hz roughness. Kept separate from `late`, which also
    // counts obsolete-event skips (stale note-ons, XP early-target clamps).
    uint64_t lateClamped = 0;
    // High-water of (renderCursor - targetFrame) at clamp time, in frames.
    uint64_t lateClampMaxLateness = 0;
    // High-water of clamped events piled into one callback block.
    uint32_t lateClampBlockPileupMax = 0;
    uint64_t skippedOutputFrames = 0;
    uint64_t staleNoteOnsSkipped = 0;
    uint64_t staleNoteOffsCompacted = 0;
    uint64_t sequenceGaps = 0;
    uint64_t zeroMatchedRegions = 0;
    uint64_t noteRegionCacheHits = 0;
    uint64_t noteRegionCacheMisses = 0;
    uint64_t allocationFailures = 0;
    uint64_t voiceSteals = 0;
    uint64_t immediateRetirements = 0;
    uint64_t maxCallbackQPC = 0;
    float callbackP95Percent = 0.0f;
    float callbackP99Percent = 0.0f;
    float callbackP999Percent = 0.0f;
    uint64_t overBudgetCallbacks = 0;
    uint32_t maxConsecutiveOverBudget = 0;
    uint64_t shedNoteOns = 0;
    uint64_t shedByVelocity[128]{};
    uint64_t cancelledSubmissions = 0;
    uint32_t currentVelocityCutoff = 1;
};

// Audio-thread-owned proof that live note-ons reached a valid SF2 sample.
// The diagnostic window reads a snapshot once per callback.
struct LiveSF2Telemetry {
    uint64_t noteOns = 0;
    uint64_t exactRegionMatches = 0;
    uint64_t zeroMatchedRegions = 0;
    uint64_t fallbackRegionMatches = 0;
    uint64_t invalidPresets = 0;
    uint64_t invalidRegions = 0;
    uint64_t invalidSampleRanges = 0;
    uint64_t configuredVoices = 0;
    float lastInitialPeak = 0.0f;
    float lastVoiceGain = 0.0f;
    float lastMixGainL = 0.0f;
    float lastMixGainR = 0.0f;
    float renderPeak = 0.0f;
    float lastFloatSample = 0.0f;
    float lastPhaseStep = 0.0f;
    float lastPhase = 0.0f;
    uint32_t lastDelaySamples = 0;
    uint32_t lastAttackSamples = 0;
    uint32_t lastRelativeEnd = 0;
    uint32_t lastVoiceHandle = UINT32_MAX;
    uint8_t lastSampleBacked = 0;
    uint8_t lastChannel = 0;
    uint8_t lastNote = 0;
    uint8_t lastVelocity = 0;
    uint16_t lastPreset = UINT16_MAX;
    uint16_t lastRegion = UINT16_MAX;
    uint16_t lastSample = UINT16_MAX;
    uint32_t lastSampleStart = 0;
    uint32_t lastSampleEnd = 0;
};

// Stable, read-only snapshot returned by the versioned
// SVMSGetDriverDebugInfoV1 export.
// The audio thread publishes this as a whole through a double buffer so a
// diagnostic client never has to inspect live engine structures.
struct DriverDebugInfo {
    static constexpr uint32_t kMagic = 0x534D5653u; // "SVMS"
    uint32_t magic = kMagic;
    uint32_t version = 1;
    uint32_t size = sizeof(DriverDebugInfo);
    uint32_t reserved = 0;
    uint64_t callbackCount = 0;
    uint64_t submitted = 0;
    uint64_t accepted = 0;
    uint64_t dispatched = 0;
    uint64_t noteOns = 0;
    uint64_t matchedRegions = 0;
    uint64_t configuredVoices = 0;
    uint32_t activeVoices = 0;
    uint32_t sampleDataFrames = 0;
    uint32_t sampleCount = 0;
    uint32_t soundFontLoaded = 0;
    uint32_t audioRunning = 0;
    int32_t audioHResult = 0;
    float renderPeak = 0.0f;
};

// Compatibility payload used by SnappySynth V2's GetVoiceStatistics export.
// Ziggy reads these three DWORDs in this exact order.
struct SnappyVoiceStatistics {
    uint32_t activeVoices = 0;
    uint32_t freeVoices = 0;
    uint32_t voiceSteals = 0;
};

// Legacy OmniMIDI/KDMAPI debug layout returned by GetDriverDebugInfo().
// Keep this separate from DriverDebugInfo: the latter is V3's versioned ABI.
struct LegacyDriverDebugInfo {
    float renderingTime = 0.0f;
    uint32_t activeVoices[kChannelCount]{};
    double asioInputLatency = 0.0;
    double asioOutputLatency = 0.0;
    double healthThreadTime = 0.0;
    double activeThreadTime = 0.0;
    double eventProcessingThreadTime = 0.0;
    double cookedThreadTime = 0.0;
    uint32_t currentSoundFontList = 0;
    double audioLatency = 0.0;
    uint32_t audioBufferSize = 0;
};

static_assert(sizeof(SnappyVoiceStatistics) == 12,
              "SSV2 voice statistics ABI changed");

struct MidiEvent {
    EventType type;
    uint8_t channel;
    uint8_t data1;
    uint8_t data2;
    int64_t sampleOffset;
};

enum class VoiceState : uint8_t {
    Free = 0,
    Active = 1,
    Releasing = 2,
};

// Stable kernel eligibility shared by scalar and future SIMD backends.  The
// lifecycle list remains independent so render ordering never changes MIDI or
// stealing semantics.
enum class VoiceRenderClass : uint8_t {
    SustainedLoop = 0,
    SustainedOneShot,
    TransientLoop,
    TransientOneShot,
    ReleaseLoop,
    ReleaseOneShot,
    Generic,
    Count
};

inline constexpr uint32_t kVoiceRenderClassCount =
    static_cast<uint32_t>(VoiceRenderClass::Count);

enum class SampleInterpolation : uint8_t {
    Nearest = 0,
    Linear = 1,
    Cubic = 2,
    Sinc = 3,
};

enum class FilterType : uint8_t {
    None = 0,
    LowPass2Pole = 1,
    LowPass4Pole = 2,
};

enum class InterpolationMode : uint8_t {
    Nearest = 0,
    Linear = 1,
    Cubic = 2,
};

enum class AudioBackend : uint8_t {
    WASAPIShared = 0,
    WASAPIExclusive = 1,
    ASIO = 2,
    DirectSound = 3,
};

enum class RenderBackend : uint8_t {
    Scalar = 0,
    SSE2 = 1,
    AVX2 = 2,
    AVX512 = 3,
    CUDA = 4,
    Vulkan = 5,
    GPU = 6, // D3D11 compute (offline/realtime, non-XP only)
    NEON = 7, // 64-bit ARM (v4 core only; there it stands in for every SIMD choice)
    Auto = 255, // pick the best backend the CPU supports (default)
};

enum class PanLaw : uint8_t {
    Linear = 0,
    ConstantPower = 1,
    Balance = 2,
};

enum class OverloadState : uint8_t {
    Normal = 0,
    Soft = 1,
    Hard = 2,
    Panic = 3,
};

using VoiceHandle = uint32_t;
constexpr VoiceHandle kInvalidVoice = UINT32_MAX;

struct EnvelopeParams {
    float delay;
    float attack;
    float hold;
    float decay;
    float sustain;
    float release;
};

struct ChannelParamsSnapshot {
    float volume;
    float expression;
    float panLeft;
    float panRight;
    // Rebuilt only when this channel changes. Note launch and controller gain
    // refresh then need one region-gain multiply per side instead of three.
    float mixScaleLeft;
    float mixScaleRight;
    float pitchBendCents;
    float filterCutoff;
    float filterResonance;
    // Combined normalized mod-wheel + channel-pressure source value (0..1).
    // Scales each voice's SF2 vibrato LFO pitch depth.
    float modDepth;
    uint32_t sustainActive;
    // Exact common pitch ratio for this channel including SysEx master
    // tune/transpose, maintained by the driver at every bend event. The
    // vibrato pass multiplies basePhaseInc * bendRatio * lfoRatio so an
    // active LFO can never drop the master offset between bend events.
    float bendRatio;
};

struct RenderStats {
    uint32_t activeVoices;
    uint32_t maxVoices;
    uint32_t voicesRendered;
    uint32_t underruns;
    float cpuLoadPercent;
    OverloadState overload;
};

struct SoundFontHeader {
    uint32_t sampleRate;
    uint32_t sampleCount;
    uint32_t presetCount;
    uint32_t instrumentCount;
    float dummy;
};

struct SamplePage {
    float samples[kSamplesPerPage];
    uint32_t sampleRate;
    uint32_t frameCount;
    uint32_t loopStart;
    uint32_t loopEnd;
    uint8_t loopMode;
    uint8_t mipLevel;
    uint16_t padding;
};

// ════════════════════════════════════════════════════════════════════════
// VoiceSoA — Structure-of-Arrays voice pool.
//
// Dropped from V3 initial design:
//   - Doubly-linked steal lists (nextStealVoice, prevStealVoice, stealClass)
//   - Singly-linked free list (freeListNext)
//   Replaced by flat arrays activeList[] / freeStack[] in VoiceManager.
//
// Added:
//   - birthFrame: absolute output frame captured at allocation. Voice age is
//     derived from the render clock, so block size and decimation cannot
//     skew stealing or newborn protection.
//
// Render-hot precomputed fields (filled by SetVoiceSample / RefreshMixGain,
// read every sample by RenderBlock — keep these arrays dense):
//   - relEnd / relLoopS / relLoopE: sample-region bounds relative to
//     sampleStart, so the per-sample loop never recomputes them.
//   - relLoopSF / relLoopEF: float copies for the phase-wrap compare
//     (avoids per-sample cvtsi2ss).
//   - loopEnabled: ShouldLoop result cached per voice.  Cleared by
//     StartRelease for loopMode==3 (loop-during-key-depression) voices.
//   - mixGainL / mixGainR: gainLeft/Right × channel pan × channel volume,
//     premultiplied so the per-sample mix is a single FMA per channel.
//     Refreshed at note-on and only for a channel whose gain state changes.
//   - renderGainL / renderGainR: sustained-envelope gain folded into mixGain,
//     avoiding redundant multiplies in dense short-span kernels.
//
// Removed: fractional phase offsets; event starts are integer output frames.
// ════════════════════════════════════════════════════════════════════════
#define SVMS_VOICE_SOA_DENSE_FIELDS(X) \
    X(float, targetGain) \
    X(float, sustainLevel) \
    X(float, attackGainStep) \
    X(float, filterA0) \
    X(float, filterB1) \
    X(float, filterB2) \
    X(float, filterZ1) \
    X(float, filterZ2) \
    X(uint32_t, filterEnabled) \
    X(float, relLoopSF) \
    X(float, relLoopEF) \
    X(uint32_t, holdSamplesRemaining) \
    X(uint32_t, attackSamplesRemaining) \
    X(uint32_t, decaySamplesRemaining) \
    X(uint32_t, delaySamplesRemaining) \
    X(float, decaySlope) \
    X(uint32_t, stealFadeInFramesRemaining) \
    X(uint32_t, stealFadeInFramesTotal)

// Cold fields that stay SoA: the steal scorers scan them across many voices
// (index gathers in BuildVolatileStealKeysAVX2).
#define SVMS_VOICE_SOA_COLD_FIELDS(X) \
    X(float, stealOutputGain) \
    X(uint64_t, birthFrame) \
    X(uint8_t, halfBand)

#define SVMS_VOICE_SOA_DYNAMIC_FIELDS(X) \
    SVMS_VOICE_SOA_DENSE_FIELDS(X) \
    SVMS_VOICE_SOA_COLD_FIELDS(X)

// Launch-written per-voice bookkeeping, stored AoS: one 64-byte VoiceRow per
// handle.  A steal+relaunch rewrites all of these, and as separate SoA arrays
// each one was its own victim cache miss (~21 lines per steal); as a row they
// are one line.  Accessed through RowColumn, so `v.note[h]` keeps its
// SoA spelling; only pointer-style uses (memcpy, `v.note + i`) cannot exist.
// Ordered largest-first so the row packs to 63 bytes without padding holes.
// `mult` is the number of exact-duplicate note-ons (same channel, key,
// velocity, frame) one voice stands for: its gains already carry the factor,
// so 0 and 1 both mean an ordinary single voice.
#define SVMS_VOICE_ROW_FIELDS(X) \
    X(uint32_t, playIndex) \
    X(uint32_t, mult) \
    X(float, basePhaseIncs) \
    X(float, pitchBendScales) \
    X(float, gainLeft) \
    X(float, gainRight) \
    X(float, vibLfoToPitchCents) \
    X(float, vibLfoSteps) \
    X(float, vibLfoPhases) \
    X(uint32_t, vibLfoDelays) \
    X(uint32_t, releaseStartInBlock) \
    X(int32_t, nextChannelKeyVoice) \
    X(int32_t, prevChannelKeyVoice) \
    X(uint16_t, presetIndex) \
    X(uint16_t, regionIndex) \
    X(uint8_t, channel) \
    X(uint8_t, note) \
    X(uint8_t, velocity) \
    X(uint8_t, vibLfoModulated) \
    X(uint8_t, loopMode) \
    X(uint8_t, heldBySustain) \
    X(uint8_t, heldBySostenuto) \
    X(uint8_t, staged)

struct alignas(64) VoiceRow {
#define SVMS_DECLARE_ROW_FIELD(type, name) type name;
    SVMS_VOICE_ROW_FIELDS(SVMS_DECLARE_ROW_FIELD)
#undef SVMS_DECLARE_ROW_FIELD
};
static_assert(sizeof(VoiceRow) == 64, "VoiceRow must stay one cache line");

// Render-hot per-voice state, stored AoS: one 64-byte VoiceHot per handle.
// Everything the per-block render of a plain voice reads and writes (cursor,
// gain, mix, release countdown, sample bounds, lifecycle bytes) shares one
// line, so a voice costs one miss instead of one per array.  Accessed through
// RowColumn (`v.currentGain[h]`); vector code gathers from the record with
// handle * kVoiceHotDwords as the index.  The 32-bit fields come first so
// every one sits at a dword offset.
#define SVMS_VOICE_HOT_FIELDS(X) \
    X(uint32_t, phaseIdx) \
    X(uint32_t, phaseFrac) \
    X(float, phaseIncs) \
    X(float, currentGain) \
    X(float, mixGainL) \
    X(float, mixGainR) \
    X(float, renderGainL) \
    X(float, renderGainR) \
    X(float, releaseDecay) \
    X(uint32_t, releaseSamplesRemaining) \
    X(uint32_t, sampleStart) \
    X(uint32_t, relEnd) \
    X(uint32_t, relLoopS) \
    X(uint32_t, relLoopE) \
    X(uint8_t, state) \
    X(uint8_t, envelopeStage) \
    X(uint8_t, loopEnabled) \
    X(uint8_t, sampleBacked) \
    X(uint8_t, renderClass)

struct alignas(64) VoiceHot {
#define SVMS_DECLARE_HOT_FIELD(type, name) type name;
    SVMS_VOICE_HOT_FIELDS(SVMS_DECLARE_HOT_FIELD)
#undef SVMS_DECLARE_HOT_FIELD
    uint8_t hotPad[3];  // always zero, so whole records compare with memcmp
};
static_assert(sizeof(VoiceHot) == 64, "VoiceHot must stay one cache line");
inline constexpr uint32_t kVoiceHotDwords = 16u;

// Launch staging (experimental, `voices.launch_staging`, default off).  An
// in-place steal relaunch inside the whole-voice plan writes these launch-
// derived dense values into one 128-byte VoiceLaunchRecord instead of ~25
// separate SoA arrays, sets VoiceRow::staged, and the render item that owns
// the row copies the record into the SoA arrays (VoiceManager::
// MaterializeLaunch) before its first kernel read.  The fields the steal
// scorers and the render-class logic read at launch (state, envelopeStage,
// renderClass, loopEnabled, currentGain, targetGain, stealOutputGain,
// birthFrame, stealFadeIn*) stay SoA and are written at launch.  Constants
// the launch always writes (phaseIdx/phaseFrac, filterZ1/Z2 = 0; relLoopSF/EF derived
// from relLoopS/E) are rebuilt by Materialize, not stored.
#define SVMS_VOICE_LAUNCH_FIELDS(X) \
    X(float, phaseIncs) \
    X(float, sustainLevel) \
    X(float, attackGainStep) \
    X(float, releaseDecay) \
    X(float, decaySlope) \
    X(float, mixGainL) \
    X(float, mixGainR) \
    X(float, renderGainL) \
    X(float, renderGainR) \
    X(float, filterA0) \
    X(float, filterB1) \
    X(float, filterB2) \
    X(uint32_t, filterEnabled) \
    X(uint32_t, sampleStart) \
    X(uint32_t, relEnd) \
    X(uint32_t, relLoopS) \
    X(uint32_t, relLoopE) \
    X(uint32_t, holdSamplesRemaining) \
    X(uint32_t, attackSamplesRemaining) \
    X(uint32_t, decaySamplesRemaining) \
    X(uint32_t, delaySamplesRemaining) \
    X(uint32_t, releaseSamplesRemaining) \
    X(uint8_t, sampleBacked)

struct alignas(64) VoiceLaunchRecord {
#define SVMS_DECLARE_LAUNCH_FIELD(type, name) type name;
    SVMS_VOICE_LAUNCH_FIELDS(SVMS_DECLARE_LAUNCH_FIELD)
#undef SVMS_DECLARE_LAUNCH_FIELD
};
static_assert(sizeof(VoiceLaunchRecord) == 128,
              "VoiceLaunchRecord must stay two cache lines");

// `column[h]` = rows[h].*Member: SoA spelling over AoS row storage.
template <typename Row, typename T, T Row::*Member>
struct RowColumn {
    Row* rows = nullptr;
    T& operator[](size_t handle) const noexcept {
        return rows[handle].*Member;
    }
};

// ════════════════════════════════════════════════════════════════════════
// VoiceRotationState — per-voice phase rotation state (DSP in
// PhaseRotation.h).  POD so it can live in the fixed steal-tail
// reserve. 48 bytes.  A VoiceSoA owns a lazily allocated array of these
// (VoiceSoA::rot) whenever a non-Coherent phase-rotation mode is active;
// in Coherent mode the pointer is null and the render path is untouched.
struct VoiceRotationState {
    float c;        // current cos(theta)
    float s;        // current sin(theta)
    float dc;       // per-sample cos(theta increment); 1,0 = static angle
    float ds;       // per-sample sin(theta increment)
    float z0;       // allpass section 1 delay state
    float z1;       // allpass section 2 delay state
    float z2;       // allpass section 3 delay state
    float z3;       // allpass section 4 delay state
    float a0;       // allpass section 1 coefficient
    float a1;       // allpass section 2 coefficient
    float a2;       // allpass section 3 coefficient
    float a3;       // allpass section 4 coefficient
    uint32_t form;  // 0 = quadrature splitter, 1 = plain cascade
    uint32_t pad;
};

#define SVMS_VOICE_SOA_FIXED_TAIL_FIELDS(X) \
    X(uint32_t, stealTailPhaseIdx, kStealTailReserve) \
    X(uint32_t, stealTailPhaseFrac, kStealTailReserve) \
    X(float, stealTailPhaseInc, kStealTailReserve) \
    X(float, stealTailGain, kStealTailReserve) \
    X(float, stealTailMixGainL, kStealTailReserve) \
    X(float, stealTailMixGainR, kStealTailReserve) \
    X(float, stealTailFilterA0, kStealTailReserve) \
    X(float, stealTailFilterB1, kStealTailReserve) \
    X(float, stealTailFilterB2, kStealTailReserve) \
    X(float, stealTailFilterZ1, kStealTailReserve) \
    X(float, stealTailFilterZ2, kStealTailReserve) \
    X(uint8_t, stealTailFilterEnabled, kStealTailReserve) \
    X(uint32_t, stealTailSampleStart, kStealTailReserve) \
    X(uint32_t, stealTailRelEnd, kStealTailReserve) \
    X(uint32_t, stealTailRelLoopS, kStealTailReserve) \
    X(uint32_t, stealTailRelLoopE, kStealTailReserve) \
    X(float, stealTailRelLoopSF, kStealTailReserve) \
    X(float, stealTailRelLoopEF, kStealTailReserve) \
    X(uint32_t, stealTailFramesRemaining, kStealTailReserve) \
    X(uint32_t, stealTailFramesTotal, kStealTailReserve) \
    X(uint8_t, stealTailSampleBacked, kStealTailReserve) \
    X(uint8_t, stealTailLoopEnabled, kStealTailReserve) \
    X(uint8_t, stealTailChannel, kStealTailReserve) \
    X(VoiceRotationState, stealTailRot, kStealTailReserve)

struct alignas(64) VoiceSoA {
#define SVMS_DECLARE_DYNAMIC_FIELD(type, name) type* name = nullptr;
    SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_DECLARE_DYNAMIC_FIELD)
#undef SVMS_DECLARE_DYNAMIC_FIELD

    // AoS launch bookkeeping (see SVMS_VOICE_ROW_FIELDS); null in dense-only
    // images.  Each column below aliases `rows`.
    VoiceRow* rows = nullptr;
    // Render-hot records (see SVMS_VOICE_HOT_FIELDS); each column below
    // aliases `hot`.  Zeroed when reserved.
    VoiceHot* hot = nullptr;
    // Launch staging records (VoiceLaunchRecord); null unless the storage was
    // reserved with `launchStaging` set.  Bound after `rows` in the block.
    VoiceLaunchRecord* launch = nullptr;
    bool launchStaging = false;
#define SVMS_DECLARE_ROW_COLUMN(type, name) \
    RowColumn<VoiceRow, type, &VoiceRow::name> name;
    SVMS_VOICE_ROW_FIELDS(SVMS_DECLARE_ROW_COLUMN)
#undef SVMS_DECLARE_ROW_COLUMN
#define SVMS_DECLARE_HOT_COLUMN(type, name) \
    RowColumn<VoiceHot, type, &VoiceHot::name> name;
    SVMS_VOICE_HOT_FIELDS(SVMS_DECLARE_HOT_COLUMN)
#undef SVMS_DECLARE_HOT_COLUMN

    // Lazily allocated per-voice phase-rotation states (PhaseRotation.h).
    // Null in Coherent mode — every render path checks this pointer and is
    // bit-identical when it is null.  Not part of the field macros on
    // purpose: it is manager-owned live state, never dense-copied.
    VoiceRotationState* rot = nullptr;
    uint32_t rotCapacity_ = 0;

    uint16_t pad16 = 0;

    // SoundFont identity captured at note-on.  These fields must remain
    // attached to the voice so later program changes and pitch bends cannot
    // reinterpret an already sounding voice through another preset/region.
    // Click-free voice replacement.  These arrays hold the previous contents
    // of a slot after that slot has been stolen.  They are intentionally much
    // smaller than a second complete VoiceSoA: a steal tail needs only sample
    // traversal and its instantaneous output gain, not MIDI/envelope state.
    // Tail slots are independent from primary voice handles and are hard-
    // capped by kStealTailReserve. Keeping one tail record per potential voice
    // wasted roughly 55 bytes/voice despite only 50 ever being addressable.
#define SVMS_DECLARE_FIXED_TAIL_FIELD(type, name, count) type name[count]{};
    SVMS_VOICE_SOA_FIXED_TAIL_FIELDS(SVMS_DECLARE_FIXED_TAIL_FIELD)
#undef SVMS_DECLARE_FIXED_TAIL_FIELD

    VoiceSoA() noexcept { ResetFixedTails(); }

    ~VoiceSoA() {
        FreeStorageBlock();
        _aligned_free(rot);
    }

    VoiceSoA(const VoiceSoA& other) {
        ResetFixedTails();
        launchStaging = other.launchStaging;
        const bool reserved = Reserve(other.capacity_);
        if (!reserved) throw std::bad_alloc();
        CopyFrom(other);
        rot = nullptr;             // copies start rotation-inactive
        rotCapacity_ = 0u;
    }

    VoiceSoA& operator=(const VoiceSoA& other) {
        if (this == &other) return *this;
        launchStaging = other.launchStaging;
        const bool reserved = Reserve(other.capacity_);
        if (!reserved) throw std::bad_alloc();
        CopyFrom(other);
        _aligned_free(rot);        // copies start rotation-inactive
        rot = nullptr;
        rotCapacity_ = 0u;
        return *this;
    }

    // Lazily allocate (or grow) the per-voice rotation state array.
    // Existing contents are preserved on growth so voices keep their angle
    // and filter state across a live capacity change.
    bool ReserveRotation(uint32_t capacity) noexcept {
        if (capacity == 0u) return true;
        if (rot && capacity <= rotCapacity_) return true;
        void* allocation = _aligned_malloc(
            static_cast<size_t>(capacity) * sizeof(VoiceRotationState),
            kMixBufferAlign);
        if (!allocation) return false;
        auto* next = static_cast<VoiceRotationState*>(allocation);
        std::memset(next, 0, static_cast<size_t>(capacity) *
                                  sizeof(VoiceRotationState));
        if (rot) {
            std::memcpy(next, rot, static_cast<size_t>(rotCapacity_) *
                                       sizeof(VoiceRotationState));
        }
        _aligned_free(rot);
        rot = next;
        rotCapacity_ = capacity;
        return true;
    }

    void ReleaseRotation() noexcept {
        _aligned_free(rot);
        rot = nullptr;
        rotCapacity_ = 0u;
    }

    VoiceSoA(VoiceSoA&& other) noexcept { MoveFrom(other); }

    VoiceSoA& operator=(VoiceSoA&& other) noexcept {
        if (this == &other) return *this;
        FreeStorageBlock();
        MoveFrom(other);
        return *this;
    }

    bool Reserve(uint32_t capacity) noexcept {
        if (capacity == capacity_) return true;
        if (capacity == 0u) {
            ReleaseStorage();
            return true;
        }

        size_t bytes = 0u;
#define SVMS_ACCUMULATE_FIELD_SIZE(type, name) \
        bytes = AlignUp(bytes); \
        bytes += static_cast<size_t>(capacity) * sizeof(type);
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_ACCUMULATE_FIELD_SIZE)
#undef SVMS_ACCUMULATE_FIELD_SIZE
        bytes = AlignUp(bytes) + static_cast<size_t>(capacity) * sizeof(VoiceRow);
        bytes = AlignUp(bytes) + static_cast<size_t>(capacity) * sizeof(VoiceHot);
        if (launchStaging)
            bytes = AlignUp(bytes) +
                    static_cast<size_t>(capacity) * sizeof(VoiceLaunchRecord);

        void* allocation = TryAllocateLargePages(bytes);
        const bool largePages = allocation != nullptr;
        if (!allocation) allocation = _aligned_malloc(bytes, kMixBufferAlign);
        if (!allocation) return false;
        FreeStorageBlock();
        storage_ = allocation;
        storageLargePages_ = largePages;
        storageBytes_ = bytes;
        capacity_ = capacity;

#define SVMS_NULL_BEFORE_BIND(type, name) name = nullptr;
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_NULL_BEFORE_BIND)
#undef SVMS_NULL_BEFORE_BIND

        size_t offset = 0u;
        uint8_t* base = static_cast<uint8_t*>(storage_);
#define SVMS_BIND_DYNAMIC_FIELD(type, name) \
        offset = AlignUp(offset); \
        name = reinterpret_cast<type*>(base + offset); \
        offset += static_cast<size_t>(capacity_) * sizeof(type);
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_BIND_DYNAMIC_FIELD)
#undef SVMS_BIND_DYNAMIC_FIELD
        offset = AlignUp(offset);
        BindRows(reinterpret_cast<VoiceRow*>(base + offset));
        offset += static_cast<size_t>(capacity_) * sizeof(VoiceRow);
        offset = AlignUp(offset);
        BindHot(reinterpret_cast<VoiceHot*>(base + offset));
        std::memset(hot, 0, static_cast<size_t>(capacity_) * sizeof(VoiceHot));
        offset += static_cast<size_t>(capacity_) * sizeof(VoiceHot);
        if (launchStaging) {
            offset = AlignUp(offset);
            launch = reinterpret_cast<VoiceLaunchRecord*>(base + offset);
        } else {
            launch = nullptr;
        }
        return true;
    }

    void Reset() noexcept {
#define SVMS_CLEAR_DYNAMIC_FIELD(type, name) \
        if (name) std::memset(name, 0, static_cast<size_t>(capacity_) * sizeof(type));
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_CLEAR_DYNAMIC_FIELD)
#undef SVMS_CLEAR_DYNAMIC_FIELD
        if (rows) std::memset(rows, 0, static_cast<size_t>(capacity_) * sizeof(VoiceRow));
        if (hot) std::memset(hot, 0, static_cast<size_t>(capacity_) * sizeof(VoiceHot));
        if (launch) std::memset(launch, 0, static_cast<size_t>(capacity_) * sizeof(VoiceLaunchRecord));
        pad16 = 0u;
        ResetFixedTails();
    }

    uint32_t GetCapacity() const noexcept { return capacity_; }
    size_t GetAllocatedBytes() const noexcept {
        return sizeof(*this) + storageBytes_ +
               static_cast<size_t>(rotCapacity_) * sizeof(VoiceRotationState);
    }
    static size_t EstimateStorageBytes(uint32_t capacity,
                                       bool withLaunch = false) noexcept {
        if (capacity == 0u) return 0u;
        size_t bytes = 0u;
#define SVMS_ESTIMATE_FIELD_SIZE(type, name) \
        bytes = AlignUp(bytes); \
        bytes += static_cast<size_t>(capacity) * sizeof(type);
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_ESTIMATE_FIELD_SIZE)
        bytes = AlignUp(bytes) + static_cast<size_t>(capacity) * sizeof(VoiceRow);
        bytes = AlignUp(bytes) + static_cast<size_t>(capacity) * sizeof(VoiceHot);
        if (withLaunch)
            bytes = AlignUp(bytes) +
                    static_cast<size_t>(capacity) * sizeof(VoiceLaunchRecord);
#undef SVMS_ESTIMATE_FIELD_SIZE
        return bytes;
    }

    static void CopyVoice(VoiceSoA& destination, uint32_t destinationHandle,
                          const VoiceSoA& source,
                          uint32_t sourceHandle) noexcept {
#define SVMS_COPY_ONE_DYNAMIC_FIELD(type, name) \
        destination.name[destinationHandle] = source.name[sourceHandle];
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_COPY_ONE_DYNAMIC_FIELD)
#undef SVMS_COPY_ONE_DYNAMIC_FIELD
        destination.rows[destinationHandle] = source.rows[sourceHandle];
        destination.hot[destinationHandle] = source.hot[sourceHandle];
        if (destination.launch && source.launch)
            destination.launch[destinationHandle] =
                source.launch[sourceHandle];
    }

    void CopyFixedTailsFrom(const VoiceSoA& source) noexcept {
#define SVMS_COPY_ONE_FIXED_TAIL_FIELD(type, name, count) \
        std::memcpy(name, source.name, sizeof(name));
        SVMS_VOICE_SOA_FIXED_TAIL_FIELDS(SVMS_COPY_ONE_FIXED_TAIL_FIELD)
#undef SVMS_COPY_ONE_FIXED_TAIL_FIELD
    }

private:
    static size_t AlignUp(size_t value) noexcept {
        return (value + (kMixBufferAlign - 1u)) &
               ~(static_cast<size_t>(kMixBufferAlign) - 1u);
    }

    void ResetFixedTails() noexcept {
#define SVMS_CLEAR_FIXED_TAIL_FIELD(type, name, count) \
        std::memset(name, 0, sizeof(name));
        SVMS_VOICE_SOA_FIXED_TAIL_FIELDS(SVMS_CLEAR_FIXED_TAIL_FIELD)
#undef SVMS_CLEAR_FIXED_TAIL_FIELD
    }

    void CopyFrom(const VoiceSoA& other) noexcept {
#define SVMS_COPY_DYNAMIC_FIELD(type, name) \
        if (name && other.name) std::memcpy(name, other.name, \
            static_cast<size_t>(capacity_) * sizeof(type));
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_COPY_DYNAMIC_FIELD)
#undef SVMS_COPY_DYNAMIC_FIELD
        if (rows && other.rows) std::memcpy(rows, other.rows,
            static_cast<size_t>(capacity_) * sizeof(VoiceRow));
        if (hot && other.hot) std::memcpy(hot, other.hot,
            static_cast<size_t>(capacity_) * sizeof(VoiceHot));
        if (launch && other.launch) std::memcpy(launch, other.launch,
            static_cast<size_t>(capacity_) * sizeof(VoiceLaunchRecord));
#define SVMS_COPY_FIXED_TAIL_FIELD(type, name, count) \
        std::memcpy(name, other.name, sizeof(name));
        SVMS_VOICE_SOA_FIXED_TAIL_FIELDS(SVMS_COPY_FIXED_TAIL_FIELD)
#undef SVMS_COPY_FIXED_TAIL_FIELD
        pad16 = other.pad16;
    }

    void MoveFrom(VoiceSoA& other) noexcept {
        storage_ = other.storage_;
        storageBytes_ = other.storageBytes_;
        capacity_ = other.capacity_;
        storageLargePages_ = other.storageLargePages_;
        other.storageLargePages_ = false;
        rot = other.rot;
        rotCapacity_ = other.rotCapacity_;
        other.rot = nullptr;
        other.rotCapacity_ = 0u;
#define SVMS_MOVE_DYNAMIC_FIELD(type, name) \
        name = other.name; \
        other.name = nullptr;
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_MOVE_DYNAMIC_FIELD)
#undef SVMS_MOVE_DYNAMIC_FIELD
        BindRows(other.rows);
        other.BindRows(nullptr);
        BindHot(other.hot);
        other.BindHot(nullptr);
        launch = other.launch;
        other.launch = nullptr;
        launchStaging = other.launchStaging;
#define SVMS_MOVE_FIXED_TAIL_FIELD(type, name, count) \
        std::memcpy(name, other.name, sizeof(name));
        SVMS_VOICE_SOA_FIXED_TAIL_FIELDS(SVMS_MOVE_FIXED_TAIL_FIELD)
#undef SVMS_MOVE_FIXED_TAIL_FIELD
        pad16 = other.pad16;
        other.storage_ = nullptr;
        other.storageBytes_ = 0u;
        other.capacity_ = 0u;
        other.pad16 = 0u;
        other.ResetFixedTails();
    }

    // Frees storage_ with the allocator that produced it (large-page
    // VirtualAlloc when the optional memory.large_pages backing engaged,
    // otherwise the aligned allocator).
    void FreeStorageBlock() noexcept {
        if (storageLargePages_) {
            FreeLargePages(storage_);
            storageLargePages_ = false;
        } else {
            _aligned_free(storage_);
        }
        storage_ = nullptr;
    }

    void ReleaseStorage() noexcept {
        FreeStorageBlock();
        storage_ = nullptr;
        storageBytes_ = 0u;
        capacity_ = 0u;
#define SVMS_NULL_DYNAMIC_FIELD(type, name) name = nullptr;
        SVMS_VOICE_SOA_DYNAMIC_FIELDS(SVMS_NULL_DYNAMIC_FIELD)
#undef SVMS_NULL_DYNAMIC_FIELD
        BindRows(nullptr);
        BindHot(nullptr);
        launch = nullptr;
    }

    void BindRows(VoiceRow* next) noexcept {
        rows = next;
#define SVMS_BIND_ROW_COLUMN(type, name) name.rows = next;
        SVMS_VOICE_ROW_FIELDS(SVMS_BIND_ROW_COLUMN)
#undef SVMS_BIND_ROW_COLUMN
    }

    void BindHot(VoiceHot* next) noexcept {
        hot = next;
#define SVMS_BIND_HOT_COLUMN(type, name) name.rows = next;
        SVMS_VOICE_HOT_FIELDS(SVMS_BIND_HOT_COLUMN)
#undef SVMS_BIND_HOT_COLUMN
    }

    void* storage_ = nullptr;
    size_t storageBytes_ = 0u;
    uint32_t capacity_ = 0u;
    bool storageLargePages_ = false;
};

// The field-list macros stay defined: RenderScalar.h reuses them for
// whole-voice row copies and tail adoption, so new SoA fields can never be
// missed by those copies.
// #undef SVMS_VOICE_SOA_FIXED_TAIL_FIELDS
// #undef SVMS_VOICE_SOA_DYNAMIC_FIELDS
// #undef SVMS_VOICE_SOA_COLD_FIELDS
// #undef SVMS_VOICE_SOA_DENSE_FIELDS


} // namespace svms

#endif
