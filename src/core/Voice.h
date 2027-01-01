// Voice records of the v4 core, one of each per slot.  `Voice` holds everything
// the render loop and the steal path read, `VoiceWarm` what a block looks up
// once per voice, and `VoiceCold` what only launches and note-offs touch.
#pragma once

#include "synth/Types.h"

#include <cmath>
#include <cstdint>

namespace svms::core {

// A note's modulation envelope and LFO: how they move its pitch, level and
// low-pass.  A function of the note's age alone, so it does not depend on the
// blocks.
struct Modulation {
    float envCents = 0.0f, lfoCents = 0.0f, lfoOctaves = 0.0f;   // at full swing; octaves of gain
    float lfoStep = 0.0f, decayStep = 1.0f, releaseStep = 1.0f, sustain = 0.0f;
    uint32_t lfoDelay = 0u, delay = 0u, attack = 0u, hold = 0u;
    uint32_t age = 0u, releasedAt = UINT32_MAX;
    float envFilter = 0.0f, lfoFilter = 0.0f;   // cents of cutoff at full swing
    int32_t cutoff = 0, cutoffNow = INT32_MIN;  // the note's own cutoff, and where it was last put
    float qInv = 1.0f;
    uint32_t lowStill = UINT32_MAX, lowOver = UINT32_MAX;   // Voice::lowFilter while it stands still, and once it is over
    bool Moves() const { return envCents != 0.0f || lfoCents != 0.0f || lfoOctaves != 0.0f; }   // pitch or level
    bool Filters() const { return envFilter != 0.0f || lfoFilter != 0.0f; }
    explicit operator bool() const { return Moves() || Filters(); }

    // Whether the low-pass of `o` moves like this one over the next `frames`.
    // Notes let go at different times share a cutoff while it stands.
    bool SweepsLike(const Modulation& o, uint32_t frames) const {
        if (envFilter != o.envFilter || lfoFilter != o.lfoFilter || cutoff != o.cutoff || qInv != o.qInv || sustain != o.sustain ||
            decayStep != o.decayStep || releaseStep != o.releaseStep || delay != o.delay || attack != o.attack || hold != o.hold ||
            lfoStep != o.lfoStep || lfoDelay != o.lfoDelay || cutoffNow != o.cutoffNow)
            return false;
        if (age == o.age && releasedAt == o.releasedAt) return true;
        return lfoFilter == 0.0f && releasedAt != UINT32_MAX && o.releasedAt != UINT32_MAX &&
               CutoffAt(age + frames) == cutoffNow && o.CutoffAt(o.age + frames) == cutoffNow;
    }

    // Pitch and level step on a grid of this many frames of the note's age.
    uint32_t Grid() const { return lfoOctaves != 0.0f ? 16u : 64u; }
    float Envelope(uint32_t at) const;   // 0 to 1
    float Lfo(uint32_t at) const;        // -1 to 1
    // Nothing moves any more: the note is a plain one from here on.
    bool Over() const { return lfoCents == 0.0f && lfoOctaves == 0.0f && lfoFilter == 0.0f && Envelope(age) <= 0.0f &&
                               (releasedAt != UINT32_MAX || (sustain <= 0.0f && age >= delay + attack + hold)) &&
                               (!Filters() || cutoffNow == cutoff); }
    // The envelope moves nothing but the low-pass and stands at its sustain
    // level: nothing changes before the note's release, which reads the cutoff
    // at the last step of the filter's grid, up to 63 frames back.
    bool Still() const { return !Moves() && envFilter != 0.0f && lfoFilter == 0.0f && releasedAt == UINT32_MAX &&
                                age >= delay + attack + hold && Envelope(age) <= sustain && cutoffNow == CutoffAt(age) &&
                                cutoffNow == CutoffAt(age > 63u ? age - 63u : 0u); }
    int32_t CutoffAt(uint32_t at) const {
        return cutoff + int32_t(std::lround((envFilter != 0.0f ? Envelope(at) * envFilter : 0.0f) + (lfoFilter != 0.0f ? Lfo(at) * lfoFilter : 0.0f)));
    }
};

// Everything one region contributes to a launch, already resolved for the
// note, velocity and channel controls at the launch frame.
struct VoiceInit {
    uint32_t start = 0u, end = 0u, loopStart = 0u, loopEnd = 0u;
    uint8_t loopMode = 0u;
    uint16_t exclusiveClass = 0u, offByClass = 0u;
    float baseStep = 1.0f, bendScale = 1.0f;
    float gainL = 1.0f, gainR = 1.0f;          // region pan
    float initialGain = 0.0f, sustain = 1.0f;  // sustain as a fraction of initialGain
    float attackStep = 0.0f, decaySlope = 1.0f, releaseDecay = 0.0f;
    uint32_t delay = 0u, hold = 0u, attack = 0u, decay = 0u, release = 0u;
    float vibCents = 0.0f, vibStep = 0.0f;
    uint32_t vibDelay = 0u;
    float fa0 = 0.0f, fb1 = 0.0f, fb2 = 0.0f;
    bool filter = false;
    bool unrolled = false;                     // start/loop/end index the unrolled store
    bool openFilter = false;                   // cutoff >= kOpenFilterCents, little resonance
    bool sharpFilter = false;                  // too sharp for the chunked filter
    float bright = 0.0f;                       // RMS frequency of the sample, cycles per sample frame (low-rate tails)
    int16_t fc = 0, q = 0;                     // the low-pass's cutoff (cents) and resonance (cB) when `filter`
    uint32_t twinStart = UINT32_MAX;           // the other half of a stereo pair (Twin), UINT32_MAX = none
    float twinL = 0.0f, twinR = 0.0f;
    Modulation mod;
};

// The second half of a stereo pair: two layers of a note that differ only in
// sample and pan share one voice (cursor, envelope, filter coefficients).
// Its start is always above the voice's own.
struct Twin {
    uint32_t start = UINT32_MAX;               // UINT32_MAX = the voice is a single one
    float gainL = 0.0f, gainR = 0.0f, z1 = 0.0f, z2 = 0.0f;
    explicit operator bool() const { return start != UINT32_MAX; }
};

// Performance mode drops a low-pass this open: its cutoff is at least about
// 15.8 kHz (8.176 Hz x 2^(13100/1200)) and its resonance at most 3 dB.
inline constexpr int kOpenFilterCents = 13100;
inline constexpr int kOpenFilterQ = 30;

// The SIMD kernels filter a chunk at a time (Kernel.inl).  Below this cutoff
// (as a fraction of the rate) or above this resonance (cB) the chunk sums lose
// precision against the frame-by-frame filter, so those voices keep it.
inline constexpr float kChunkFilterMinCutoff = 0.008f;
inline constexpr int kChunkFilterMaxQ = 200;

// Envelope stages, in the order a voice walks them.
enum Stage : uint8_t { kDelay, kAttack, kHold, kDecay, kSustain, kRelease, kDone };

struct alignas(64) Voice {
    uint64_t pos;                  // 32.32 cursor relative to `start`
    float step, baseStep, bendScale;
    float gain, target, sustain, attackStep, decaySlope, releaseDecay;
    uint32_t left;                 // frames left in the current stage
    uint32_t relLeft;              // release frames (UINT32_MAX = until the floor)
    uint32_t attack, hold, decay;  // stage lengths still to come
    uint32_t start, end, loopStart, loopEnd;  // end/loops relative to start
    float gainL, gainR;            // region pan
    float fa0, fb1, fb2, z1, z2;
    float level;                   // steal score, refreshed every block
    uint8_t stage, loop, channel, flags, key, velocity;
    float bright;                  // VoiceInit::bright; after the bytes the GPU reads
    uint32_t lowFilter;            // the filter at half and quarter rate (Core), UINT32_MAX = none
};
static_assert(sizeof(Voice) <= 128, "the hot voice record stays within two cache lines");

enum VoiceFlags : uint8_t {
    kFilter = 1u, kHeldSustain = 2u, kHeldSostenuto = 4u, kSostenutoCaptured = 8u,
    kReleaseKillsLoop = 16u,      // SF2 sample mode 3: stop looping on release
    kUnrolled = 32u,              // reads the unrolled-loop store
    kSharpFilter = 64u,           // filters frame by frame (VoiceInit::sharpFilter)
    kPastOnset = 128u,            // has played its onset (low-rate held notes, Core)
};

struct alignas(64) VoiceWarm {
    Twin twin;                          // the second half of a stereo pair
    uint32_t copies = 1u;               // exact copies of a note it plays (1 = just itself)
    float vibCents = 0.0f, vibStep = 0.0f, vibPhase = 0.0f;
    uint32_t vibDelay = 0u;
    // Its events in block `stamp`.
    uint32_t stamp = 0u, startFrame = 0u, startOrdinal = 0u, releaseFrame = UINT32_MAX;
    bool fastRelease = false, mute = false;
    bool mod = false;                   // its Modulation runs (Core::mods)
    bool still = false;                 // ...or waits for the release (Modulation::Still)
};
static_assert(sizeof(VoiceWarm) == 64, "one cache line");

struct VoiceCold {
    uint32_t playIndex = 0u;
    uint32_t keyPrev = UINT32_MAX, keyNext = UINT32_MAX;     // (channel, key) chain
    uint32_t classPrev = UINT32_MAX, classNext = UINT32_MAX; // (channel, class) chain
    uint16_t exclusiveClass = 0u;
    uint32_t part = UINT32_MAX;      // the slot its last let-go copies moved to (Core::LetGo)
};

// A voice that keeps sounding after its slot was taken: it renders from its
// block-start state up to `endFrame`, then fades over 64 frames (or stops
// there when `kill`).  Fades run on into the next blocks.
struct Ghost {
    Voice v;
    Twin twin;
    uint32_t copies = 1u;
    uint32_t startFrame = 0u, releaseFrame = UINT32_MAX, endFrame = 0u;
    uint32_t fadeLeft = 0u;        // frames of fade still to play after endFrame
    uint32_t startOrdinal = 0u;
    float vibCents = 0.0f, vibStep = 0.0f, vibPhase = 0.0f;
    uint32_t vibDelay = 0u;
    uint32_t rotation = UINT32_MAX;
    uint32_t mod = UINT32_MAX;     // its Modulation in Core::ghostMods
    // GPU stage: where the ghost's record is on the GPU (GpuLayout.h ghost
    // sources); kNone = launched this block, so `v` itself is uploaded.
    uint32_t gpuSrc = UINT32_MAX;
    bool kill = false, fastRelease = false;
};

inline constexpr uint32_t kGhostFadeFrames = 64u;
inline constexpr uint32_t kVibratoWindow = 64u;
// A low-pass that moves takes a step every so many frames of the core's clock
// (not of the note's age: that way voices filtered together step together).
inline constexpr uint32_t kFilterGrid = 64u;
// Once the voice limit is reached, a stretch takes at most a kFloodShare-th of
// it in new notes; cuts fall on kFloodStep frames.
inline constexpr uint32_t kFloodShare = 4u, kFloodStep = 64u;

// Voices per worker job.  A phone has slow cores and fewer voices to deal out:
// with 512 a job, 512 voices would leave all cores but one idle.
#if defined(__aarch64__) || defined(__arm__)
inline constexpr uint32_t kJobVoices = 128u;
#else
inline constexpr uint32_t kJobVoices = 512u;
#endif
inline constexpr uint32_t kNone = UINT32_MAX;

}  // namespace svms::core
