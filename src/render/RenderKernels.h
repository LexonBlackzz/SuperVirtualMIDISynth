#ifndef SVMS_RENDER_KERNELS_H
#define SVMS_RENDER_KERNELS_H

#include "synth/Types.h"
#include "render/PhaseRotation.h"

namespace svms {

struct SpanRetirement {
    uint32_t handle;
    uint32_t frameOffset;
    uint32_t capturePosition;
};

// Backend-neutral span contract.  Explicit SSE2 and AVX2 implementations can
// replace a class function without changing scheduling or voice ownership.
// A step change inside a span: from `frame` (relative to the span start) on,
// the voice advances by `step` (32.32 fixed point) per frame.  `phaseInc` is
// the float the row's phaseIncs holds from there on (the caller writes it back
// after the span).  A pitch bend is one of these.
struct StepBreak {
    uint32_t frame;
    float phaseInc;
    uint64_t step;
};

struct RenderSpanContext {
    VoiceSoA* voices;
    const int16_t* sampleData;
    // Optional analytic companion store (Hilbert pair, form-2 rotation).
    // Null when the bundle carries no pair or rotation is off; kernels may
    // forward it to the 6-arg RotateVoiceSample overload unconditionally —
    // non-pair rotation states ignore it.
    const int16_t* hilbertData;
    uint32_t sampleDataFrames;
    float* outputLeft;
    float* outputRight;
    uint32_t frameStart;
    uint32_t frameCount;
    uint32_t voiceCapacity;
    uint32_t* classChangeHandles;
    uint32_t* classChangeCount;
    const uint32_t* activePositions;
    SpanRetirement* retirements;
    uint32_t* retirementCount;
    // Whole-voice vibrato (CC1 / channel pressure).  When lfoActive is
    // non-zero the per-row kernels rebuild the voice's 64-frame LFO control
    // window internally (scalar ratio refresh between vectorized chunks),
    // so whole-voice blocks never refuse on vibrato.  lfoDepth/lfoBendRatio
    // are the channel modulation depth and bend ratio at segment start —
    // segment-constant because channel ops split timelines before segments
    // render.  Scalar/SSE2 blocks leave lfoActive zero: the renderer splits
    // their segments at the exact LFO window boundaries and refreshes
    // phaseIncs itself (AdvanceVibratoSpanRow).
    float lfoDepth;
    float lfoBendRatio;
    uint32_t lfoActive;
    // Optional per-MIDI-channel bus planes (ChannelLimiter.h).  Null in
    // legacy mode: kernels mix into outputLeft/outputRight as before.  When
    // set, each of the kChannelCount entries is a block-length (or job-length)
    // planar buffer and the voice's destination is channelBusLeft[voice
    // channel] — a voice's MIDI channel is fixed for its lifetime, so the
    // plane is selected once per voice/span, never per frame.  frameStart
    // stays relative to the plane exactly as it is relative to outputLeft.
    // Aggregate initializers that omit these fields value-init them to null
    // (legacy behavior), so existing construction sites stay untouched.
    float* const* channelBusLeft;
    float* const* channelBusRight;
    // Optional step changes inside the span (pitch bends), strictly
    // increasing frames in 1..frameCount-1.  Only the AVX2 per-voice class
    // kernels honor them and only for a batch of one voice of 8+ frames
    // without vibrato; every other kernel returns false (nothing mutated)
    // when stepBreakCount is non-zero, so callers pass them only to kernels
    // that take them and split the span otherwise.  Aggregate initializers
    // that omit these fields value-init them to none.
    const StepBreak* stepBreaks;
    uint32_t stepBreakCount;
    // Optional volume/pan curve of the voice's channel over the span: from
    // block frame mixCurveFrom on (the block frame is frameStart plus the
    // frame inside the span) the voice mixes with gainLeft x mixCurveL[frame]
    // and gainRight x mixCurveR[frame], the product a mix op leaves in the
    // row's mixGainL/R; before that frame it mixes with the gains the row
    // carries.  Honored by the same kernels, under the same conditions, as the
    // step breaks (the arrays are readable up to 8 frames past the span).
    const float* mixCurveL;
    const float* mixCurveR;
    uint32_t mixCurveFrom;
};

// Per-voice destination resolution for class kernels: when the span carries
// channel buses, the voice's plane replaces the shared mix.  Returns the
// context unchanged (by value; cheap POD) in legacy mode.
inline RenderSpanContext SelectVoiceDestination(const RenderSpanContext& c,
                                                uint32_t channel) {
    if (c.channelBusLeft == nullptr) return c;
    RenderSpanContext vc = c;
    const uint32_t safeChannel =
        channel < kChannelCount ? channel : 0u;
    vc.outputLeft = c.channelBusLeft[safeChannel];
    vc.outputRight = c.channelBusRight[safeChannel];
    return vc;
}

// exp2(cents / 1200) for vibrato ratios.  Degree-5 Taylor in
// x = cents * ln2 / 1200: |x| <= 0.35 at +-600 cents keeps the truncation
// below ~3e-7 relative — two orders under the 2e-5 AVX2 oracle tolerance
// and far under the 64-frame control-rate drift this path already carries.
// Replaces a ~30-50-cycle powf per voice per window at high polyphony.
inline float Exp2CentsApprox(float cents) {
    const float x = cents * 5.776226504666211e-4f;
    return 1.0f + x * (0.6931471805599453f +
        x * (0.2402265069591007f +
        x * (0.05550410866482158f +
        x * (0.009618129107628477f + x * 0.0013333558146428443f))));
}

// One whole-voice LFO control window for a single row: advance the voice's
// free-running triangle LFO across `frames` (look-ahead — the same
// advance-then-use semantics as AdvanceVibratoSpan), rebuild the pitch
// ratio and return the segment phase increment.  Marks the row modulated
// and stores phaseIncs so a mid-segment fallback, the next segment or the
// next block observes a consistent row.
inline float AdvanceVibratoLfoWindow(VoiceSoA& v, uint32_t row,
                                     uint32_t frames, float depth,
                                     float bendRatio) {
    float lfoPhase = v.vibLfoPhases[row] +
        v.vibLfoSteps[row] * static_cast<float>(frames);
    lfoPhase -= std::floor(lfoPhase);
    v.vibLfoPhases[row] = lfoPhase;
    const float t = lfoPhase * 4.0f;
    const float tri = t < 1.0f ? t : (t < 3.0f ? 2.0f - t : t - 4.0f);
    const float cents = v.vibLfoToPitchCents[row] * depth * tri;
    const float step = v.basePhaseIncs[row] * bendRatio *
        Exp2CentsApprox(cents);
    v.vibLfoModulated[row] = 1u;
    v.phaseIncs[row] = step;
    return step;
}

// A backend returns false without mutating state when it cannot safely consume
// the complete class, allowing the established scalar voice path to take over.
using RenderClassKernel = bool(*)(const RenderSpanContext& context,
                                  const uint32_t* handles,
                                  uint32_t handleCount);
// Optional: renders the first whole 8-frame chunks of one steal-tail span for
// the row `idx` of `v` and returns how many frames it consumed (0 when it
// cannot take the span); state is committed, so the caller finishes the rest
// with the scalar RenderStealTailSpan.
using StealTailSpanFn = uint32_t(*)(VoiceSoA& v, uint32_t idx,
                                    const int16_t* sampleData,
                                    uint32_t sampleDataFrames,
                                    float* outputLeft, float* outputRight,
                                    uint32_t frameStart, uint32_t frameCount);
// Optional (AVX2): renders `count` (a multiple of eight) quiet voices of one
// render class over the whole span, eight voices per vector, frames outer.
// Only voices RenderScalar::WholeVoiceRowQuiet accepted are passed, so it
// never refuses; the span is at most kLeanMaxFrames frames.
using QuietVoicesFn = void(*)(const RenderSpanContext& context,
                              const uint32_t* handles, uint32_t count,
                              VoiceRenderClass renderClass);
// Longest block the quiet-voice kernel takes; longer blocks render quiet
// voices through the class kernels.
inline constexpr uint32_t kLeanMaxFrames = 64u;
struct RenderKernelSet {
    RenderClassKernel kernels[kVoiceRenderClassCount];
    RenderBackend backend;
    const char* name;
    StealTailSpanFn stealTailSpan;
    QuietVoicesFn quietVoices;
    // The AVX2 kernel code, natively or built from SSE2 (RenderKernelsSSE2.cpp):
    // the renderer gives these sets the vibrato windows, bend fusion and the
    // lean path it gives AVX2.
    bool avx2Kernels;
};

const RenderKernelSet& GetScalarRenderKernelSet();
const RenderKernelSet& GetSSE2RenderKernelSet();
#if !defined(SVMS_XP_COMPAT)
const RenderKernelSet& GetAVX2RenderKernelSet();
// Test hook: route filtered sustained voices through the per-voice kernel only.
void SetFilteredGroupKernelForTest(bool enabled);
// quality.fast_chunk_math (AVX2 sustained, transient and release loops):
// closed-form gain/phase per 8-frame chunk. Not bit-exact vs scalar; default off.
void SetFastChunkMath(bool enabled);
bool FastChunkMathEnabled();
#else
inline void SetFastChunkMath(bool) {}  // no AVX2 kernels on the XP build
inline bool FastChunkMathEnabled() { return false; }
#endif
// Fast chunk math gain ladders, shared by the per-voice kernels and the lean
// path.  Release: ladder[k] = decay^(k + 1), powers by squaring in double
// (three dependent steps, each float entry correctly rounded); a chunk's
// gains are gain * ladder[k] and the next chunk starts at gain * ladder[7].
inline void FastReleaseLadder(float decay, float* ladder) {
    const double dd = decay, d2 = dd * dd, d4 = d2 * d2;
    ladder[0] = decay; ladder[1] = static_cast<float>(d2);
    ladder[2] = static_cast<float>(d2 * dd);
    ladder[3] = static_cast<float>(d4);
    ladder[4] = static_cast<float>(d4 * dd);
    ladder[5] = static_cast<float>(d4 * d2);
    ladder[6] = static_cast<float>(d4 * d2 * dd);
    ladder[7] = static_cast<float>(d4 * d4);
}
// Decay stage: gains[k] = gain * slope^(k + 1) in double.  Returns whether the
// chunk may use them (no sustain clamp at either end); otherwise the exact
// recurrence runs.
inline bool FastDecayChunk(float gain, float slope, float sustain,
                           float* gains) {
    const double s1 = slope, s2 = s1 * s1, s4 = s2 * s2;
    const double g = gain;
    gains[0] = static_cast<float>(g * s1);
    gains[1] = static_cast<float>(g * s2);
    gains[2] = static_cast<float>(g * s2 * s1);
    gains[3] = static_cast<float>(g * s4);
    gains[4] = static_cast<float>(g * s4 * s1);
    gains[5] = static_cast<float>(g * s4 * s2);
    gains[6] = static_cast<float>(g * s4 * s2 * s1);
    gains[7] = static_cast<float>(g * s4 * s4);
    return gains[0] >= sustain && gains[7] >= sustain;
}

const RenderKernelSet& SelectBestRenderKernelSet();
const RenderKernelSet* SelectRenderKernelSet(RenderBackend backend);
bool IsRenderBackendSupported(RenderBackend backend);

#if !defined(SVMS_XP_COMPAT)
// Builds the exact packed keys used by the volatile steal heap. Returns false
// when the absolute frame is outside the vector kernel's exact 32-bit age
// range, allowing the caller to retain the scalar path.
bool BuildVolatileStealKeysAVX2(
    const uint32_t* handles, uint32_t handleCount,
    const uint64_t* birthFrames, const VoiceHot* hotRecords,
    const float* outputGains, const uint32_t* activePositions,
    uint64_t currentFrame, float gainScale, float ageScale, uint64_t* outputKeys,
    uint32_t* outputHandles, uint32_t* inverseHeapPositions,
    uint32_t positionBase = 0u);
#endif

uint32_t ScalarRenderSustainedLoop(
    VoiceSoA& voices, uint32_t handle, const int16_t* sampleData,
    const int16_t* hilbertData, uint32_t sampleDataFrames,
    float* outputLeft, float* outputRight,
    uint32_t frameStart, uint32_t frameCount);

uint32_t RenderSustainedOneShotSpan(
    VoiceSoA& v, uint32_t idx, const int16_t* sampleData,
    const int16_t* hilbertData, uint32_t sampleDataFrames,
    float* outputLeft, float* outputRight, uint32_t frameStart,
    uint32_t frameCount);
uint32_t ScalarRenderSustainedOneShot(
    VoiceSoA& voices, uint32_t handle, const int16_t* sampleData,
    const int16_t* hilbertData, uint32_t sampleDataFrames,
    float* outputLeft, float* outputRight,
    uint32_t frameStart, uint32_t frameCount);

void ScalarRenderSustainedLoopShortBatch(
    VoiceSoA& voices, const uint32_t* handles, uint32_t handleCount,
    const int16_t* sampleData, const int16_t* hilbertData,
    uint32_t sampleDataFrames, float* outputLeft,
    float* outputRight, uint32_t frameStart, uint32_t frameCount,
    float* const* channelBusLeft = nullptr,
    float* const* channelBusRight = nullptr);

bool ScalarRenderTransientLoopClass(const RenderSpanContext& context,
                                    const uint32_t* handles,
                                    uint32_t handleCount);

} // namespace svms

#endif
