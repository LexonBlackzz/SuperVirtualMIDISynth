#ifndef SVMS_RUNTIME_LINK_PROTOCOL_H
#define SVMS_RUNTIME_LINK_PROTOCOL_H
//
// PRIVATE TO THE TRANSPORT: only the driver, frontends/RemoteClient.cpp and the
// wire tests include this. Everything else (the Configurator, tools) talks to the
// engine through svmsapi.h: SVMS_TelemetryV3, SVMS_LiveParams, SVMS_COMMAND_*.
//
// SVMS RuntimeLink Protocol — V2
// =============================
//
// Cross-process IPC between the SVMS V3 driver (winmm.dll) and the
// V3 Configurator.  V2 replaces the V1 double-buffered telemetry +
// 256-entry command-ring protocol.  The V1 protocol was unsafe for IPC:
// it placed std::atomic members inside the mapped structure, opened the
// mapping FILE_MAP_READ and const_cast'd it to write commands, kept two
// disjoint atomics (pointers/index) that could tear on 32-bit builds,
// wrote telemetry from the audio thread, and made no distinction between
// live and restart-only parameters.
//
// V2 design rules (enforced by static_asserts below):
//   1. Everything mapped into shared memory is plain-old-data:
//      uint32_t / int32_t / float / fixed char arrays only.
//      No std::atomic, no size_t, no bool, no pointers, no HANDLEs,
//      no strings, no containers inside the mapping.
//   2. Synchronization fields are single 32-bit words.  Aligned 32-bit
//      loads/stores are atomic on x86/x64, and the processor provides
//      TSO ordering, so a plain volatile store followed by the commit
//      word (requestId / telemetrySequence) is a valid release pattern
//      for these targets.  RLV2_MemBarrier() emits a compiler fence;
//      the hardware guarantees visibility order.
//   3. The named mutex EXISTS ONLY to serialize cross-process COPIES
//      (configurator → command slot).  No code on the audio thread and
//      no code on the driver control thread ever waits on the mutex.
//   4. Telemetry is a single stable slot guarded by an odd/even
//      telemetrySequence: the writer stores odd → writes the slot →
//      stores even.  Readers skip (or keep their last good copy) while
//      the sequence is odd or changed mid-copy.  No double buffer, no
//      atomic index swaps.
//   5. Commands use a single mailbox with a requestId/processedId
//      commit marker plus a per-client request token.  The client
//      writes the payload, then the requestId (+ token); the driver
//      detects new work when (requestId, token) differs from the last
//      processed pair, and only then reads the payload.  A client's
//      ACK condition is processedId == requestId AND processedToken
//      == its token, so two clients can never falsely observe each
//      other's results.
//   6. The audio thread never touches shared memory.  It only updates
//      a process-local RuntimeAudioSnapshot (monotonic odd/even
//      sequence; payload fields are C++ atomics carrying integers and
//      IEEE float values as exact bit patterns).  The driver control
//      thread reads that snapshot and publishes the shared-memory
//      telemetry at ~30 Hz.
//   7. Discovery uses a fixed, well-known hosts registry mapping
//      (Local\SVMS_V3_RuntimeHosts_v2) with per-slot heartbeats, so
//      the configurator can enumerate running drivers without scanning
//      the process table.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <cmath>
#include <atomic>
#include <string>

#include "BuildInfo.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdio>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#endif

namespace svms {

// ─── Naming conventions ─────────────────────────────────────────────────────
//
//   Shared memory:  Local\SVMS_RuntimeDiscovery_v1_<PID>
//   Mutex:          Local\SVMS_RuntimeCommandMutex_v3_<PID>
//   Command event:  Local\SVMS_RuntimeCommandEvent_v3_<PID>   (auto-reset)
//   Host registry:  Local\SVMS_RuntimeDiscoveryHosts_v1
//   Hosts mutex:    Local\SVMS_RuntimeDiscoveryHostsMutex_v1
//
// (The V2 per-PID objects and hosts registry were removed; V3 is the only
// wire, and it is private to the remote client, frontends/RemoteClient.cpp.)
//
// The driver creates the per-PID objects on Initialize().  The remote client
// discovers drivers via the hosts registry, then opens the per-PID objects.

#ifdef _WIN32
inline const wchar_t* RLV3_SharedMemName(uint32_t pid, wchar_t* buf,
                                         size_t bufLen) {
    _snwprintf_s(buf, bufLen, _TRUNCATE,
                 L"Local\\SVMS_RuntimeDiscovery_v1_%u", pid);
    return buf;
}

inline const wchar_t* RLV3_MutexName(uint32_t pid, wchar_t* buf,
                                     size_t bufLen) {
    _snwprintf_s(buf, bufLen, _TRUNCATE,
                 L"Local\\SVMS_RuntimeCommandMutex_v3_%u", pid);
    return buf;
}

inline const wchar_t* RLV3_CmdEventName(uint32_t pid, wchar_t* buf,
                                        size_t bufLen) {
    _snwprintf_s(buf, bufLen, _TRUNCATE,
                 L"Local\\SVMS_RuntimeCommandEvent_v3_%u", pid);
    return buf;
}

inline const wchar_t* RLV3_HostsRegName(wchar_t* buf, size_t bufLen) {
    _snwprintf_s(buf, bufLen, _TRUNCATE,
                 L"Local\\SVMS_RuntimeDiscoveryHosts_v1");
    return buf;
}

inline const wchar_t* RLV3_HostsMutexName(wchar_t* buf, size_t bufLen) {
    _snwprintf_s(buf, bufLen, _TRUNCATE,
                 L"Local\\SVMS_RuntimeDiscoveryHostsMutex_v1");
    return buf;
}
#endif

// ─── Protocol constants ─────────────────────────────────────────────────────

inline constexpr uint32_t kRLV2ChannelCount    = 16u;  // MIDI channels
inline constexpr uint32_t kRuntimeLinkArchX86  = 0;
inline constexpr uint32_t kRuntimeLinkArchX64  = 1;
inline constexpr uint32_t kRuntimeHostMaxCount = 16;
inline constexpr uint32_t kRuntimeHostTimeoutMs = 5000u;   // stale after 5 s
inline constexpr uint32_t kRuntimeLinkMutexTimeoutMs = 1000u;
inline constexpr uint32_t kRuntimeLinkResultTextCapacity = 256;
// The command's former trailing reserve extends request text without changing
// the 512-byte mailbox ABI. Results remain capped at the original 256 bytes.
inline constexpr uint32_t kRuntimeLinkCommandTextCapacity = 348;
inline constexpr uint32_t kRuntimeLinkDefaultCommandTimeoutMs = 400u;
inline constexpr uint32_t kRuntimeLinkPublishIntervalMs = 33u;  // ~30 Hz

inline constexpr uint32_t kRuntimeDiscoveryMagic = 0x334C5253u; // "SRL3"
inline constexpr uint32_t kRuntimeDiscoveryHeaderVersion = 1u;
inline constexpr uint32_t kRuntimeLinkVersionV3 = 3u;
inline constexpr uint32_t kRuntimeDiscoveryRegistryMagic = 0x31445253u; // "SRD1"
inline constexpr uint32_t kRuntimeDiscoveryRegistryVersion = 1u;
inline constexpr uint32_t kRuntimeAccessTelemetryRead = 1u << 0;
inline constexpr uint32_t kRuntimeAccessCommandWrite = 1u << 1;

inline constexpr uint32_t RLV2_PadTo64(uint32_t n) { return (n + 63u) & ~63u; }

// Compiler fence.  Ordering on x86/x64 is provided by the TSO memory
// model; this prevents the compiler from reordering the adjacent
// volatile accesses.
inline void RLV2_MemBarrier() {
#ifdef _MSC_VER
    _ReadWriteBarrier();
#else
    __asm__ volatile("" ::: "memory");
#endif
}

// ─── Result codes ───────────────────────────────────────────────────────────

enum class RLResult : uint32_t {
    Ok              = 0,
    InvalidArgument = 1,
    Unsupported     = 2,
    Busy            = 3,
    RestartRequired = 4,
    LoadFailed      = 5,
    InternalError   = 6,
};

inline const char* RLV2_ResultToString(RLResult r) {
    switch (r) {
        case RLResult::Ok:              return "OK";
        case RLResult::InvalidArgument: return "Invalid argument";
        case RLResult::Unsupported:     return "Unsupported";
        case RLResult::Busy:            return "Busy";
        case RLResult::RestartRequired: return "Restart required";
        case RLResult::LoadFailed:      return "Load failed";
        case RLResult::InternalError:   return "Internal error";
    }
    return "Unknown";
}

// ─── Command types ──────────────────────────────────────────────────────────
//
// LIVE parameter changes are routed through the single ApplyLiveConfig
// command, which carries the complete RuntimeLiveStateV2 payload and a
// groupMask describing which groups the driver must apply.  This is one
// command per UI change (not one command per knob).  The Set* values in
// the 0x01..0x1F range are kept for configurator-internal routing (which
// widget mutated the working state) and map to groups via
// RLV2_GroupForType(); they never cross the process boundary.

enum class RLCommandType : uint32_t {
    NoCommand            = 0x00000000,

    // Live-field ids (configurator-internal routing; grouped on the wire)
    SetMasterVolume      = 0x00000001,
    SetReverbEnabled     = 0x00000002,
    SetReverbMix         = 0x00000003,
    SetReverbRoomSize    = 0x00000004,
    SetReverbDecay       = 0x00000005,
    SetReverbDamping     = 0x00000006,
    SetReverbWidth       = 0x00000007,
    SetReverbDiffusion   = 0x00000008,
    SetReverbPreDelayMs  = 0x00000009,
    SetReverbEarlyLevel  = 0x0000000A,
    SetReverbLateLevel   = 0x0000000B,
    SetReverbModDepth    = 0x0000000C,
    SetReverbModRate     = 0x0000000D,
    SetReverbLowCutHz    = 0x0000000E,
    SetReverbHighCutHz   = 0x0000000F,
    SetCorrectnessMode   = 0x00000010,
    SetLimiterEnabled    = 0x00000011,
    SetLimiterThreshold  = 0x00000012,
    SetLimiterLookahead  = 0x00000013,
    SetLimiterAttack     = 0x00000014,
    SetLimiterRelease    = 0x00000015,
    SetMaxVoices         = 0x00000016,
    SetLimiterAlgorithm  = 0x00000017,

    // Wire commands (cross the process boundary)
    Ping                 = 0x00000020,
    ApplyLiveConfig      = 0x00000100,
    ReloadSoundFont      = 0x00000101,
    ResetVoices          = 0x00000102,
    StartLiveRecording   = 0x00000103,
    StopLiveRecording    = 0x00000104,
    QueryLiveRecording   = 0x00000105,
    QuerySoundFontLoad   = 0x00000106,
    RequestRestart       = 0x00000110,
    SetPhaseRotation     = 0x00000111,
    SetNoteOnCollapse    = 0x00000112,
    SetVoiceRetireFloor  = 0x00000113,
    SetStealPolicy       = 0x00000114,
    SetPerKeyVoiceCap    = 0x00000115,
    SetThreadAffinityMode = 0x00000116,
    SetCcCollapse         = 0x00000117,
    SetBlockTiming        = 0x00000118,
    SetGhostBudget        = 0x00000119,
    SetUnboundedRender    = 0x0000011A,
    SetChannelLimiter     = 0x0000011B,
    SetNoteMerge          = 0x0000011C,
    SetNoteOnReexcite     = 0x0000011D,
    SetDecimation         = 0x0000011E,
    SetStealReject        = 0x0000011F,
    SetFastProducer       = 0x00000120,
    SetBendCollapse       = 0x00000121,
    SetFastChunkMath      = 0x00000122,
    SetMinNoteLength      = 0x00000123,
    // param = stack entry index; text = UTF-8 path (empty removes the entry,
    // index == current count appends). Unchanged entries are reused.
    SetSoundFontEntry     = 0x00000124,
    // param = channel | (font << 8); font 0 = automatic, N = stack entry N.
    SetChannelSoundFont   = 0x00000125,
    // param = 1: left and right both carry their average (mono output).
    SetMonoDownmix        = 0x00000126,
    // param = bulk block admission budget, percent of the voice limit
    // (0 = off, 1..1000).
    SetBulkAdmission      = 0x00000127,
    // param = 1: a note-off ends the newest open note on its key.
    SetNestedNoteOff      = 0x00000128,
    // param = 1: eligible sustained voices render at half rate.
    SetHalfRate           = 0x00000129,
    // param = part of the 3D stage settings (see synth/StageWire.h), text = that part;
    // param 0x100 applies the parts received so far.
    SetStage              = 0x0000012A,
    // Returns the program each channel last asked for, "p,p,..." (255 = none yet).
    QueryChannelPrograms  = 0x0000012B,
    // text = "key=value" lines (backend, device, frames, rate, first_channel,
    // large_blocks, microsoft_synth);
    // missing keys keep their value. Restarts the audio output; returns at once.
    SetAudioOutput        = 0x0000012C,
    // Returns the audio output's state as "key=value" lines.
    QueryAudioOutput      = 0x0000012D,
    // text = ASIO driver name; returns its buffer sizes, rates and outputs.
    ProbeAsioDriver       = 0x0000012E,
    // param = 1: voices no event touches render on the lean path (default);
    // 0 = every voice on the per-voice path. Applies from the next block.
    SetLeanVoices         = 0x0000012F,
    // param = render-time cap, percent of a block's real duration (0 = off,
    // 1..100): over it, only the loudest new notes start.
    SetRenderCap          = 0x00000130,


    Invalid              = 0xFFFFFFFF,
};

// Live-parameter groups.  The driver applies whole groups per command.
inline constexpr uint32_t RLGroupMaster      = 0x00000001u;
inline constexpr uint32_t RLGroupCorrectness = 0x00000002u;
inline constexpr uint32_t RLGroupReverb      = 0x00000004u;
inline constexpr uint32_t RLGroupLimiter     = 0x00000008u;
inline constexpr uint32_t RLGroupVoices      = 0x00000010u;
inline constexpr uint32_t RLGroupChannelLimiter = 0x00000020u;
inline constexpr uint32_t RLGroupAll =
    RLGroupMaster | RLGroupCorrectness | RLGroupReverb | RLGroupLimiter |
    RLGroupVoices;

inline uint32_t RLV2_GroupForType(RLCommandType type) {
    switch (type) {
        case RLCommandType::SetMasterVolume:     return RLGroupMaster;
        case RLCommandType::SetReverbEnabled:
        case RLCommandType::SetReverbMix:
        case RLCommandType::SetReverbRoomSize:
        case RLCommandType::SetReverbDecay:
        case RLCommandType::SetReverbDamping:
        case RLCommandType::SetReverbWidth:
        case RLCommandType::SetReverbDiffusion:
        case RLCommandType::SetReverbPreDelayMs:
        case RLCommandType::SetReverbEarlyLevel:
        case RLCommandType::SetReverbLateLevel:
        case RLCommandType::SetReverbModDepth:
        case RLCommandType::SetReverbModRate:
        case RLCommandType::SetReverbLowCutHz:
        case RLCommandType::SetReverbHighCutHz:  return RLGroupReverb;
        case RLCommandType::SetCorrectnessMode:  return RLGroupCorrectness;
        case RLCommandType::SetLimiterEnabled:
        case RLCommandType::SetLimiterThreshold:
        case RLCommandType::SetLimiterLookahead:
        case RLCommandType::SetLimiterAttack:
        case RLCommandType::SetLimiterRelease:
        case RLCommandType::SetLimiterAlgorithm: return RLGroupLimiter;
        case RLCommandType::SetMaxVoices:        return RLGroupVoices;
        case RLCommandType::SetChannelLimiter:   return RLGroupChannelLimiter;
        default:                                 return 0u;
    }
}

// ─── Float bit-pattern helpers ────────────────────────────────────────────
//
// Telemetry floats travel as exact IEEE-754 bit patterns in integer
// slot fields (plain uint32_t / std::atomic<uint32_t>), so no float
// atomic traffic ever crosses the ABI or the snapshot.

inline uint32_t RLV2_FloatBits(float v) {
    static_assert(sizeof(float) == sizeof(uint32_t), "float must be 32-bit");
    uint32_t b;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

inline float RLV2_BitsToFloat(uint32_t b) {
    float v;
    std::memcpy(&v, &b, sizeof(v));
    return v;
}

// ─── Live-parameter payload ─────────────────────────────────────────────────
//
// The complete set of live-tweakable parameters.  Full group payloads
// travel in ApplyLiveConfig commands and are echoed back in the
// telemetry's `live` field so the configurator can display the RUNTIME
// state (as opposed to the SAVED or WORKING state it owns locally).

struct RuntimeLiveStateV2 {
    uint32_t correctnessMode   = 0;
    uint32_t reverbEnabled     = 0;
    uint32_t limiterEnabled    = 1;

    float masterVolume         = 1.0f;   // 0..4 (contract honored end-to-end)

    float reverbMix            = 0.25f;
    float reverbRoomSize       = 0.60f;
    float reverbDecay          = 0.50f;
    float reverbDamping        = 0.35f;
    float reverbWidth          = 1.0f;
    float reverbDiffusion      = 0.70f;
    float reverbPreDelayMs     = 12.0f;
    float reverbEarlyLevel     = 0.35f;
    float reverbLateLevel      = 0.85f;
    float reverbModDepth       = 0.30f;
    float reverbModRate        = 0.35f;
    float reverbLowCutHz       = 70.0f;
    float reverbHighCutHz      = 16000.0f;

    float limiterThreshold     = 0.95f;
    float limiterLookaheadMs   = 3.0f;
    float limiterAttackMs      = 0.5f;
    float limiterReleaseMs     = 100.0f;

    // Logical runtime cap. The trailing word used to be reserved; it is now
    // an ABI-preserving limiter algorithm selector: 0 = Classic, 1 = Adaptive.
    uint32_t maxVoices         = 0;
    uint32_t limiterAlgorithm  = 0;
};

static_assert(std::is_trivially_copyable<RuntimeLiveStateV2>::value,
              "RuntimeLiveStateV2 must be trivially copyable");
static_assert(alignof(RuntimeLiveStateV2) == 4,
              "RuntimeLiveStateV2 must be 4-byte aligned");

inline bool RLV2_IsFinite(float v) { return std::isfinite(v); }

// ─── Telemetry snapshot ─────────────────────────────────────────────────────
//
// Single stable slot.  Written by the driver's control thread under the
// odd/even telemetrySequence guard in the header; read by any number of
// configurators with a skip-if-busy pattern.  Percentile fields carry
// PERCENT OF CALLBACK BUDGET (P95 = 48 means the P95 callback consumed
// 48% of its budget), not raw milliseconds.

struct alignas(64) RuntimeLinkTelemetryV2 {
    uint64_t timestampQpc            = 0;   // QPC of publish (same clock as heartbeatQpc)
    uint64_t overBudgetCallbacks     = 0;
    uint64_t eventsSubmitted         = 0;
    uint64_t eventsAccepted          = 0;
    uint64_t eventsDropped           = 0;
    uint64_t eventsDispatched        = 0;

    uint32_t activeVoices            = 0;
    uint32_t maxVoices               = 0;
    uint32_t releasingVoices         = 0;
    uint32_t freeTop                 = 0;
    uint32_t voiceSteals             = 0;
    uint32_t retiredCount            = 0;
    uint32_t retiredImmediateCount   = 0;
    uint32_t decimationStep          = 1;

    uint32_t sampleRate              = 44100;
    uint32_t bufferFrames            = 2048;
    uint32_t audioRunning            = 0;
    uint32_t soundFontLoaded         = 0;
    int32_t  audioHResult            = 0;

    float    renderPeak              = 0.0f;
    float    cpuLoadPercent          = 0.0f;   // smoothed
    float    callbackP95Percent      = 0.0f;   // percent of budget
    float    callbackP99Percent      = 0.0f;
    float    callbackP999Percent     = 0.0f;
    uint32_t maxConsecutiveOverBudget = 0;

    // Limiter meters — measured in the audio loop, published from the
    // snapshot.  Gain reduction is POSITIVE dB (0 = no reduction).
    float    limiterInputPeakL       = 0.0f;
    float    limiterInputPeakR       = 0.0f;
    float    limiterOutputPeakL      = 0.0f;
    float    limiterOutputPeakR      = 0.0f;
    float    limiterGainReductionDb  = 0.0f;

    // Live-state echo (what the driver actually applied)
    RuntimeLiveStateV2 live;

    char     soundFontName[256]      = {};

    // ABI-preserving use of the original five reserved words.
    float    schedulerPercent        = 0.0f;
    float    eventDispatchPercent    = 0.0f;
    uint32_t rawIngressCount         = 0u;
    uint32_t compiledPagedCount      = 0u;
    uint32_t scheduledBacklogCount   = 0u;

    // ── Per-MIDI-channel limiter meters (appended; growth anticipated by
    // the header.structSize / command-offset design) ──────────────────────
    // The original 512-byte layout above is a strict prefix of this struct,
    // so an older configurator reading a newer driver (or vice versa, via
    // the structSize check) simply sees zeros/legacy fields.
    uint32_t channelLimiterEnabled   = 0u;
    // Positive dB gain reduction per MIDI channel (0 = not limiting).
    float    channelLimiterGainReductionDb[kRLV2ChannelCount] = {};
    // Pre-limit bus peak per MIDI channel (linear).
    float    channelLimiterInputPeak[kRLV2ChannelCount] = {};
    // ── Exact note-on merging (carved from the reserved words, ABI size
    // unchanged). effectiveVoices is what the pool would hold had no note-on
    // been merged; noteMerged* is the cumulative count of note-ons folded
    // away, as two halves of a 64-bit value.
    uint32_t effectiveVoices         = 0u;
    uint32_t effectiveVoicesPeak     = 0u;
    uint32_t noteMergedLow           = 0u;
    uint32_t noteMergedHigh          = 0u;
    // ── GPU render stage (carved from the reserved words, size unchanged) ──
    // gpuMode: 0 off, 1 requested but unavailable, 2 active.
    uint32_t gpuMode                 = 0u;
    float    gpuSharePercent         = 0.0f;   // recent blocks taken by the GPU
    uint32_t gpuRows                 = 0u;     // voices on the GPU, last GPU block
    uint32_t gpuLateBlocks           = 0u;
    uint32_t channelLimiterReserved[7] = {};
};

static_assert(std::is_trivially_copyable<RuntimeLinkTelemetryV2>::value,
              "RuntimeLinkTelemetryV2 must be trivially copyable");
static_assert(sizeof(RuntimeLinkTelemetryV2) % 64 == 0,
              "RuntimeLinkTelemetryV2 must be a multiple of one cache line");
static_assert(sizeof(RuntimeLinkTelemetryV2) == 704u,
              "RuntimeLink V2 telemetry ABI (512-byte legacy prefix + "
              "per-channel limiter meters) must remain 704 bytes");

// ─── Command mailbox ────────────────────────────────────────────────────────
//
// Single command slot.  Client-writable fields: type, groupMask, param,
// live.  Driver-writable field: resultText (best-effort detail for the
// last ACKed command).  The commit markers (commandRequestId +
// commandRequestToken) live in the header and are written LAST by the
// client; the driver only reads the payload after those markers change.

struct alignas(64) RuntimeLinkCommandV2 {
    uint32_t type           = 0;    // RLCommandType
    uint32_t groupMask      = 0;
    uint32_t param          = 0;    // command-specific int argument
    uint32_t reserved0      = 0;

    RuntimeLiveStateV2 live;        // ApplyLiveConfig payload

    // Driver response text occupies the first 256 bytes. New commands may use
    // the complete former result+reserve area as a UTF-8 request payload; the
    // control thread copies the command before replacing it with the result.
    char resultText[kRuntimeLinkCommandTextCapacity] = {};
};

static_assert(std::is_trivially_copyable<RuntimeLinkCommandV2>::value,
              "RuntimeLinkCommandV2 must be trivially copyable");
static_assert(sizeof(RuntimeLinkCommandV2) % 64 == 0,
              "RuntimeLinkCommandV2 must be a multiple of one cache line");

inline uint32_t RLV2_Fnv1a32(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < len; ++i) {
        hash ^= p[i];
        hash *= 16777619u;
    }
    return hash;
}

// RuntimeLink V3 keeps the V2 telemetry and command payloads for this first
// negotiated generation, but moves identity, capability, and section layout
// into a permanent discovery header. Future protocols may replace either
// section without changing the discovery mapping name or prefix.
struct alignas(64) RuntimeDiscoveryHeaderV3 {
    uint32_t magic = kRuntimeDiscoveryMagic;
    uint32_t headerVersion = kRuntimeDiscoveryHeaderVersion;
    uint32_t headerSize = sizeof(RuntimeDiscoveryHeaderV3);
    uint32_t totalSize = 0;
    uint32_t publisherPid = 0;
    uint32_t archClass = 0;
    uint32_t productMajor = build::kProductMajor;
    uint32_t productMinor = build::kProductMinor;
    uint32_t productPatch = build::kProductPatch;
    uint32_t buildNumber = build::kBuildNumber;
    uint32_t releaseChannel = build::kReleaseChannelId;
    uint32_t protocolMin = build::kRuntimeProtocolMin;
    uint32_t protocolMax = build::kRuntimeProtocolMax;
    uint32_t nativeAbiMin = build::kNativeAbiMin;
    uint32_t nativeAbiMax = build::kNativeAbiMax;
    uint32_t telemetryOffset = 0;
    uint32_t telemetrySize = 0;
    uint32_t commandOffset = 0;
    uint32_t commandSize = 0;
    uint32_t accessFlags = 0;
    uint64_t capabilityFlags = build::kDriverCapabilities;
    uint32_t headerCrc = 0;
    uint32_t reservedStable = 0;

    uint64_t sessionId = 0;
    uint64_t heartbeatQpc = 0;
    uint32_t telemetrySequence = 0;
    uint32_t commandRequestId = 0;
    uint32_t commandRequestToken = 0;
    uint32_t commandProcessedId = 0;
    uint32_t commandProcessedToken = 0;
    uint32_t commandResult = 0;
    uint32_t reserved[14] = {};
};

static_assert(std::is_trivially_copyable<RuntimeDiscoveryHeaderV3>::value,
              "RuntimeDiscoveryHeaderV3 must be trivially copyable");
static_assert(sizeof(RuntimeDiscoveryHeaderV3) == 192u,
              "RuntimeDiscoveryHeaderV3 must remain 192 bytes");

struct RuntimeLinkSharedMemoryV3 {
    RuntimeDiscoveryHeaderV3 header;
    RuntimeLinkTelemetryV2 telemetry;
    RuntimeLinkCommandV2 command;
};

static_assert(std::is_trivially_copyable<RuntimeLinkSharedMemoryV3>::value,
              "RuntimeLinkSharedMemoryV3 must be trivially copyable");
static_assert(offsetof(RuntimeLinkSharedMemoryV3, telemetry) == 192u,
              "RuntimeLink V3 telemetry must be 64-byte aligned");
static_assert(offsetof(RuntimeLinkSharedMemoryV3, command) == 896u,
              "RuntimeLink V3 command must follow telemetry");
static_assert(sizeof(RuntimeLinkSharedMemoryV3) == 1408u,
              "RuntimeLink V3 mapping layout must remain deterministic");

inline constexpr uint32_t RuntimeLinkMappingSizeV3() {
    return sizeof(RuntimeLinkSharedMemoryV3);
}

// ─── Output scope (appended section) ────────────────────────────────────────
//
// A short window of the final stereo output for the configurator's logo and
// scopes. It lives after the V3 structs in the same mapping; the discovery
// header advertises it in reserved[0] (offset) and reserved[1] (size), words
// an older driver leaves zero and an older configurator never reads. It is
// written and read under the same telemetrySequence guard as the telemetry.
// Each frame is the mean of kRLScopeDecimation consecutive output frames.

inline constexpr uint32_t kRLScopeFrames = 256u;
inline constexpr uint32_t kRLScopeDecimation = 4u;

struct alignas(64) RuntimeLinkScopeV1 {
    uint32_t frames     = 0;                    // valid frames, newest last
    uint32_t decimation = kRLScopeDecimation;
    uint32_t sampleRate = 0;                    // of the undecimated output
    uint32_t position   = 0;                    // decimated frames written so far
    float    left[kRLScopeFrames]  = {};
    float    right[kRLScopeFrames] = {};
};

static_assert(std::is_trivially_copyable<RuntimeLinkScopeV1>::value,
              "RuntimeLinkScopeV1 must be trivially copyable");

inline constexpr uint32_t RuntimeLinkScopeOffsetV3() {
    return (sizeof(RuntimeLinkSharedMemoryV3) + 63u) & ~63u;
}
inline constexpr uint32_t RuntimeLinkMappingSizeWithScopeV3() {
    return RuntimeLinkScopeOffsetV3() + sizeof(RuntimeLinkScopeV1);
}

// ─── Settings document (appended section) ───────────────────────────────────
//
// Settings, metrics, actions and the schema as JSON text, for clients in
// another process. It follows the scope section; the discovery header
// advertises it in reserved[2] (offset) and reserved[3] (size), zero on an
// older host. A client holds the host's command mutex for the whole round
// trip: it writes op, name and request, then requestToken and requestId; the
// host answers with result, the response and processedId/processedToken.

inline constexpr uint32_t kRLDocumentBytes = 512u * 1024u;
// SVMS_RESULT_UNSUPPORTED / SVMS_RESULT_NO_RESOURCES, for hosts without a handler.
inline constexpr uint32_t kRLDocumentUnsupported = 3u;
inline constexpr uint32_t kRLDocumentNoRoom = 5u;

enum class RLDocumentOp : uint32_t {
    Get = 1, Set = 2, Save = 3, Run = 4, Schema = 5, Metrics = 6,
};

struct alignas(64) RuntimeLinkDocumentV1 {
    uint32_t requestId = 0;
    uint32_t requestToken = 0;
    uint32_t processedId = 0;
    uint32_t processedToken = 0;
    uint32_t op = 0;             // RLDocumentOp
    uint32_t result = 0;         // SVMS_RESULT_*
    uint32_t requestBytes = 0;   // of data, request text
    uint32_t responseBytes = 0;  // of data, response text
    char name[256] = {};         // key, action, metric filter or schema version
    // data[] follows: the request in, the response out.
};

static_assert(sizeof(RuntimeLinkDocumentV1) == 320u,
              "RuntimeLinkDocumentV1 layout must remain deterministic");

inline constexpr uint32_t kRLDocumentDataBytes =
    kRLDocumentBytes - static_cast<uint32_t>(sizeof(RuntimeLinkDocumentV1));

inline constexpr uint32_t RuntimeLinkDocumentOffsetV3() {
    return (RuntimeLinkMappingSizeWithScopeV3() + 63u) & ~63u;
}
inline constexpr uint32_t RuntimeLinkMappingSizeWithDocumentV3() {
    return RuntimeLinkDocumentOffsetV3() + kRLDocumentBytes;
}

// Serves one document request in the host process (registered by the API
// front end; nullptr = the host answers UNSUPPORTED). Returns SVMS_RESULT_*.
using RuntimeDocumentHandler = uint32_t (*)(uint32_t op, const std::string& name,
                                            const std::string& request,
                                            std::string& response);
inline std::atomic<RuntimeDocumentHandler> g_runtimeDocumentHandler{nullptr};

// Audio thread -> control thread hand-off: Push() only averages and stores
// into a ring; Snapshot() copies the newest window out on the control thread.
class OutputScopeRing {
public:
    static constexpr uint32_t kRing = 1024u;  // power of two

    // Audio thread. `interleaved` is stereo.
    void Push(const float* interleaved, uint32_t frames, uint32_t sampleRate) {
        rate_.store(sampleRate, std::memory_order_relaxed);
        uint32_t w = write_.load(std::memory_order_relaxed);
        for (uint32_t i = 0u; i < frames; ++i) {
            accL_ += interleaved[2u * i];
            accR_ += interleaved[2u * i + 1u];
            if (++count_ == kRLScopeDecimation) {
                const float k = 1.0f / static_cast<float>(kRLScopeDecimation);
                left_[w & (kRing - 1u)].store(accL_ * k, std::memory_order_relaxed);
                right_[w & (kRing - 1u)].store(accR_ * k, std::memory_order_relaxed);
                ++w;
                accL_ = accR_ = 0.0f;
                count_ = 0u;
            }
        }
        write_.store(w, std::memory_order_release);
    }

    // Control thread.
    void Snapshot(RuntimeLinkScopeV1& out) const {
        const uint32_t w = write_.load(std::memory_order_acquire);
        const uint32_t n = w < kRLScopeFrames ? w : kRLScopeFrames;
        out.decimation = kRLScopeDecimation;
        out.sampleRate = rate_.load(std::memory_order_relaxed);
        out.position = w;
        for (uint32_t i = 0u; i < n; ++i) {
            const uint32_t at = (w - n + i) & (kRing - 1u);
            out.left[i] = left_[at].load(std::memory_order_relaxed);
            out.right[i] = right_[at].load(std::memory_order_relaxed);
        }
        // The writer would need 768 more frames (~64 ms) to lap what was just
        // copied; a lapped window is reported empty rather than torn.
        const bool lapped = write_.load(std::memory_order_acquire) - w > kRing - n;
        out.frames = lapped ? 0u : n;
    }

private:
    std::atomic<uint32_t> write_{0u};
    std::atomic<uint32_t> rate_{0u};
    std::atomic<float> left_[kRing]{};
    std::atomic<float> right_[kRing]{};
    float accL_ = 0.0f, accR_ = 0.0f;  // audio thread only
    uint32_t count_ = 0u;
};

inline OutputScopeRing g_outputScopeRing;

inline uint32_t RLV3_HeaderCrc(const RuntimeDiscoveryHeaderV3& h) {
    // The stable prefix ends immediately before headerCrc. Heartbeats and
    // command/telemetry sequence words intentionally do not affect identity.
    return RLV2_Fnv1a32(&h, offsetof(RuntimeDiscoveryHeaderV3, headerCrc));
}

struct alignas(64) RuntimeDiscoveryHostSlotV1 {
    uint32_t magic = 0;
    uint32_t pid = 0;
    uint32_t archClass = 0;
    uint32_t headerVersion = 0;
    uint64_t sessionId = 0;
    uint64_t lastHeartbeatQpc = 0;
    uint64_t capabilityFlags = 0;
    uint32_t productMajor = 0;
    uint32_t productMinor = 0;
    uint32_t productPatch = 0;
    uint32_t buildNumber = 0;
    uint32_t protocolMax = 0;
    uint32_t nativeAbiMax = 0;
};

static_assert(sizeof(RuntimeDiscoveryHostSlotV1) == 64u,
              "Runtime discovery host slot must remain one cache line");

struct alignas(64) RuntimeDiscoveryHostsRegistryV1 {
    uint32_t magic = kRuntimeDiscoveryRegistryMagic;
    uint32_t version = kRuntimeDiscoveryRegistryVersion;
    uint32_t totalSize = sizeof(RuntimeDiscoveryHostsRegistryV1);
    uint32_t slotCapacity = kRuntimeHostMaxCount;
    uint32_t slotSize = sizeof(RuntimeDiscoveryHostSlotV1);
    uint32_t reserved[11] = {};
    RuntimeDiscoveryHostSlotV1 slots[kRuntimeHostMaxCount];
};

static_assert(sizeof(RuntimeDiscoveryHostsRegistryV1) ==
                  64u + 64u * kRuntimeHostMaxCount,
              "Runtime discovery registry layout must remain deterministic");

inline bool RLV3_HostsSlotIsEmpty(const RuntimeDiscoveryHostSlotV1& s) {
    return s.magic != kRuntimeDiscoveryMagic || s.pid == 0u ||
           s.sessionId == 0u;
}

inline bool RLV3_HostsSlotIsFresh(const RuntimeDiscoveryHostSlotV1& s,
                                  uint64_t nowQpc, uint64_t qpcFreq,
                                  uint32_t timeoutMs) {
    if (RLV3_HostsSlotIsEmpty(s)) return false;
    const uint64_t ageQpc = nowQpc > s.lastHeartbeatQpc
        ? nowQpc - s.lastHeartbeatQpc : 0u;
    if (qpcFreq == 0u) return ageQpc == 0u;
    return (ageQpc * 1000u) / qpcFreq < timeoutMs;
}

// ─── Process-local audio snapshot ───────────────────────────────────────────
//
// NEVER MAPPED.  The audio thread stores into this structure once per
// render block under a monotonically increasing seqlock: sequence is set
// ODD (previous even value + 1), all payload fields are stored, the
// sequence is set EVEN (previous value + 2).  The driver control thread
// reads it at publish time; an odd sequence or a sequence that changed
// mid-copy means a torn/in-progress snapshot and the reader keeps the
// previous snapshot.  Because the sequence only ever increases (2, 4, 6,
// ...), a reader can never mistake two consecutive publishes for one
// (no odd/even ABA), unlike the old 1 -> 2 toggle.
//
// All payload fields are std::atomic so the individual 32-bit/64-bit
// accesses are race-free even while the seqlock is mid-write; the seqlock
// provides cross-field consistency (integers transport their exact
// values, no float round-trip).  Float fields travel as their exact
// IEEE-754 bit patterns in std::atomic<uint32_t> words.
//
// 64-bit counters race only against the seqlock parity (the writer stores
// them before releasing the even sequence), and on x86/x64 an aligned
// 64-bit atomic load is a single instruction.

struct alignas(64) RuntimeAudioSnapshot {
    // Monotonically increasing seqlock word.  Odd = writer inside the
    // snapshot, even = settled.  Starts at 2 (settled, empty slot).
    std::atomic<uint32_t> sequence{2u};
    // GetTickCount() truncated, for diagnostics.
    std::atomic<uint32_t> tickMs{0u};

    // Integer quantities — exact bit transport, no float round-trip.
    std::atomic<uint32_t> activeVoices{0u};
    std::atomic<uint32_t> releasingVoices{0u};
    std::atomic<uint32_t> freeTop{0u};
    std::atomic<uint32_t> voiceSteals{0u};
    std::atomic<uint32_t> retiredCount{0u};
    std::atomic<uint32_t> retiredImmediateCount{0u};
    std::atomic<uint32_t> decimationStep{1u};

    std::atomic<uint32_t> audioRunning{0u};
    std::atomic<uint32_t> soundFontLoaded{0u};
    std::atomic<int32_t>  audioHResult{0};
    std::atomic<uint32_t> maxConsecutiveOverBudget{0u};

    // Float fields as exact IEEE-754 bit patterns (see RLV2_FloatBits).
    std::atomic<uint32_t> renderPeakBits{0u};
    std::atomic<uint32_t> cpuLoadPercentBits{0u};
    std::atomic<uint32_t> callbackP95PercentBits{0u};
    std::atomic<uint32_t> callbackP99PercentBits{0u};
    std::atomic<uint32_t> callbackP999PercentBits{0u};

    // Limiter meters (linear peaks + positive dB gain reduction)
    std::atomic<uint32_t> limiterInputPeakLBits{0u};
    std::atomic<uint32_t> limiterInputPeakRBits{0u};
    std::atomic<uint32_t> limiterOutputPeakLBits{0u};
    std::atomic<uint32_t> limiterOutputPeakRBits{0u};
    std::atomic<uint32_t> limiterGainReductionDbBits{0u};

    std::atomic<uint32_t> schedulerPercentBits{0u};
    std::atomic<uint32_t> eventDispatchPercentBits{0u};
    std::atomic<uint32_t> rawIngressCount{0u};
    std::atomic<uint32_t> compiledPagedCount{0u};
    std::atomic<uint32_t> scheduledBacklogCount{0u};

    // Exact note-on merging census (see RuntimeLinkTelemetryV2).
    std::atomic<uint32_t> effectiveVoices{0u};
    std::atomic<uint32_t> effectiveVoicesPeak{0u};
    std::atomic<uint32_t> noteMergedLow{0u};
    std::atomic<uint32_t> noteMergedHigh{0u};

    // GPU render stage census (see RuntimeLinkTelemetryV2).
    std::atomic<uint32_t> gpuMode{0u};
    std::atomic<uint32_t> gpuSharePercentBits{0u};
    std::atomic<uint32_t> gpuRows{0u};
    std::atomic<uint32_t> gpuLateBlocks{0u};

    // Per-MIDI-channel limiter (positive dB gain reduction + pre-limit
    // peak, exact IEEE-754 bit patterns; kRLV2ChannelCount entries).
    std::atomic<uint32_t> channelLimiterEnabled{0u};
    std::atomic<uint32_t> channelLimiterGainReductionDbBits[kRLV2ChannelCount]{};
    std::atomic<uint32_t> channelLimiterInputPeakBits[kRLV2ChannelCount]{};

    // 64-bit event/overload counters (each atomic on its own).
    std::atomic<uint64_t> overBudgetCallbacks{0u};
    std::atomic<uint64_t> eventsSubmitted{0u};
    std::atomic<uint64_t> eventsAccepted{0u};
    std::atomic<uint64_t> eventsDropped{0u};
    std::atomic<uint64_t> eventsDispatched{0u};

};

static_assert(sizeof(RuntimeAudioSnapshot) % 64 == 0,
              "RuntimeAudioSnapshot must be a multiple of one cache line");

inline constexpr int32_t RLV2_SnapshotSettledParity = 0;

} // namespace svms

#endif // SVMS_RUNTIME_LINK_PROTOCOL_H
