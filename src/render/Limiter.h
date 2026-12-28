#pragma once

#include "synth/Config.h"
#include "render/PostFilter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace svms {

namespace limiter {

inline float Clamp01(float v) noexcept { return (std::max)(0.0f, (std::min)(1.0f, v)); }
inline float ClampCoeff(float v) noexcept { return std::isfinite(v) ? Clamp01(v) : 0.0f; }
inline float ClampThreshold(float v) noexcept { return (std::max)(0.1f, (std::min)(1.0f, v)); }

// One-pole coefficient for a time constant (rate >= 1).
inline float TimeToCoeff(float ms, uint32_t rate, float minMs) noexcept {
    const float samples = (std::max)(1.0f,
        (std::max)(minMs, ms) * static_cast<float>(rate) * 0.001f);
    return 1.0f - std::exp(-1.0f / samples);
}

inline void StepToward(uint32_t& v, uint32_t target) noexcept {
    if (v < target) ++v;
    else if (v > target) --v;
}

// The v0.6.5 limiter: envelope follower, lookahead delay and tanh soft clip.
// Its delay never drops below one frame, even when 0 ms is requested.
struct Classic {
    static constexpr uint32_t kMaxDelay = 8192u;
    alignas(64) float ring[kMaxDelay * 2u]{};
    uint32_t pos = 0u;
    uint32_t delay = 128u;
    float envelope = 0.0f;
    float grDb = 0.0f;

    void Reset(uint32_t delayTarget) noexcept {
        std::memset(ring, 0, sizeof(ring));
        pos = 0u;
        envelope = 0.0f;
        delay = delayTarget;
    }

    void Frame(float inL, float inR, float& outL, float& outR, uint32_t delayTarget,
               float threshold, float attack, float release, bool enabled,
               PostHighPass3Hz& hp) noexcept {
        StepToward(delay, delayTarget);
        const uint32_t w = pos * 2u;
        if (enabled) {
            const float peak = (std::max)(std::fabs(inL), std::fabs(inR));
            envelope += (peak > envelope ? attack : release) * (peak - envelope);
            float gain = 1.0f;
            if (envelope > threshold) {
                gain = threshold / envelope;
                grDb = (std::max)(grDb, -20.0f * std::log10((std::max)(gain, 1.0e-12f)));
            }
            const float headroom = 1.0f - threshold;
            const auto soft = [&](float x) noexcept {
                const float ax = std::fabs(x);
                if (ax <= threshold) return x;
                const float c = threshold + headroom *
                    std::tanh((ax - threshold) / (headroom > 0.0001f ? headroom : 0.0001f));
                return x < 0.0f ? -c : c;
            };
            outL = soft(ring[w] * gain);
            outR = soft(ring[w + 1u] * gain);
        } else {
            outL = inL;
            outR = inR;
        }
        ring[w] = inL;
        ring[w + 1u] = inR;
        hp.ProcessStereoSample(outL, outR);
        pos = (pos + 1u) % delay;
    }
};

// Predictive limiter: the lookahead is a real future window (sliding minimum
// of the required gain), attack is forced fast enough to meet it, and release
// stretches with the density of the passage so dense walls do not pump.
struct Adaptive {
    // Must exceed the 8192-frame maximum delay: write - N would alias write.
    static constexpr uint32_t kRing = 16384u;
    static constexpr uint32_t kMask = kRing - 1u;
    alignas(64) float ring[kRing * 2u]{};
    alignas(64) float detGain[kRing]{};
    alignas(64) uint64_t detIndex[kRing]{};

    uint32_t pos = 0u, delay = 128u, head = 0u, tail = 0u;
    uint64_t counter = 0u;
    float gain = 1.0f, averagePeak = 0.0f, peakMemory = 0.0f, density = 0.0f;
    float minGain = 1.0f;
    uint32_t hold = 0u;
    uint32_t cachedDeadline = UINT32_MAX;
    float deadlineAttack = 1.0f;

    float averagePeakCoeff = 0.001f, densityAttack = 0.001f, densityRelease = 0.0001f;
    float peakMemoryDecay = 0.999f;
    uint32_t holdFrames = 1u;

    void SetRate(uint32_t rate) noexcept {
        // Recognize dense passages quickly, forget them slowly: Black MIDI
        // walls have tiny waveform gaps that must not surge the gain back.
        averagePeakCoeff = TimeToCoeff(30.0f, rate, 1.0f);
        densityAttack = TimeToCoeff(15.0f, rate, 1.0f);
        densityRelease = TimeToCoeff(220.0f, rate, 1.0f);
        peakMemoryDecay = std::exp(-1.0f /
            ((std::max)(1.0f, 80.0f * static_cast<float>(rate) * 0.001f)));
        holdFrames = (std::max)(1u, static_cast<uint32_t>(
            8.0f * static_cast<float>(rate) * 0.001f + 0.5f));
    }

    void Reset(uint32_t delayTarget) noexcept {
        std::memset(ring, 0, sizeof(ring));
        pos = head = tail = hold = 0u;
        counter = 0u;
        gain = 1.0f;
        averagePeak = peakMemory = density = 0.0f;
        delay = delayTarget;
        cachedDeadline = UINT32_MAX;
        deadlineAttack = 1.0f;
    }

    void Frame(float inL, float inR, float& outL, float& outR, uint32_t delayTarget,
               float threshold, float attack, float release, bool enabled,
               PostHighPass3Hz& hp) noexcept {
        const float peak = (std::max)(std::fabs(inL), std::fabs(inR));
        ring[pos * 2u] = inL;
        ring[pos * 2u + 1u] = inR;
        StepToward(delay, delayTarget);

        const float raw = peak > threshold && peak > 0.0f ? threshold / peak : 1.0f;
        const float target = PushDetector(Clamp01(raw));
        averagePeak += averagePeakCoeff * (peak - averagePeak);
        peakMemory = (std::max)(peak, peakMemory * peakMemoryDecay);
        const float demand = 1.0f - raw;
        density += (demand > density ? densityAttack : densityRelease) * (demand - density);

        if (!enabled) {
            gain = 1.0f;
            hold = 0u;
            outL = inL;
            outR = inR;
            hp.ProcessStereoSample(outL, outR);
        } else {
            if (cachedDeadline != delay) {
                cachedDeadline = delay;
                deadlineAttack = delay == 0u ? 1.0f : ClampCoeff(1.0f -
                    std::exp(std::log(0.001f) / static_cast<float>(delay)));
            }
            if (target < gain) {
                gain += (std::max)(ClampCoeff(attack), deadlineAttack) * (target - gain);
                // Hold off recovery through tiny gaps between dense peaks
                // while real attenuation is still requested.
                if (target < 0.995f || gain < 0.995f) hold = holdFrames;
            } else if (hold > 0u) {
                --hold;
            } else {
                gain += ReleaseCoeff(release) * (target - gain);
            }
            gain = Clamp01(gain);

            const uint32_t r = ((pos - delay) & kMask) * 2u;
            outL = ring[r] * gain;
            outR = ring[r + 1u] * gain;
            hp.ProcessStereoSample(outL, outR);

            float safety = 1.0f;
            const float post = (std::max)(std::fabs(outL), std::fabs(outR));
            if (post > threshold && post > 0.0f) {
                safety = threshold / post;
                outL *= safety;
                outR *= safety;
            }
            minGain = (std::min)(minGain, gain * safety);
        }
        pos = (pos + 1u) & kMask;
        ++counter;
    }

    float PushDetector(float target) noexcept {
        while (head != tail) {
            const uint32_t back = (tail - 1u) & kMask;
            if (detGain[back] < target) break;
            tail = back;
        }
        detGain[tail] = target;
        detIndex[tail] = counter;
        tail = (tail + 1u) & kMask;
        while (head != tail && counter - detIndex[head] > delay)
            head = (head + 1u) & kMask;
        return head != tail ? detGain[head] : 1.0f;
    }

    // Release is the fastest normal recovery. Density stretches its time
    // constant up to 5.5x; a transient relaxes part of that stretch but never
    // makes recovery faster than the user's Release.
    float ReleaseCoeff(float release) const noexcept {
        const float base = ClampCoeff(release);
        if (base <= 0.0f) return 0.0f;
        const float dense = Clamp01(density * 3.0f);
        const float crest = peakMemory / (std::max)(averagePeak, 1.0e-5f);
        const float transient = Clamp01((crest - 1.5f) / 4.5f);
        const float scale = (std::max)(1.0f, (std::min)(5.5f,
            1.0f + 4.5f * dense * (1.0f - 0.18f * transient)));
        return ClampCoeff(1.0f - std::exp(std::log((std::max)(1.0e-9f, 1.0f - base)) / scale));
    }
};

} // namespace limiter

// Runs Classic and Adaptive side by side on the same input so both stay warm,
// and crossfades between them over ~5 ms when the algorithm changes live.
// The public fields are the live parameters (written by the audio thread
// between blocks) and the per-block meters.
struct LimiterRouterState {
    static constexpr uint32_t kMaxDelayFrames = limiter::Classic::kMaxDelay;

    bool enabled = true;
    uint32_t algorithmTarget = static_cast<uint32_t>(LimiterAlgorithm::Adaptive);
    float thresholdTarget = 0.95f;
    uint32_t delayFramesTarget = 128u;
    float attackCoeff = 0.25f;
    float releaseCoeff = 0.001f;

    float inputPeakL = 0.0f;
    float inputPeakR = 0.0f;
    float outputPeakL = 0.0f;
    float outputPeakR = 0.0f;
    float gainReductionDb = 0.0f;

    void Configure(uint32_t sampleRate, const EngineConfig& cfg) noexcept {
        const uint32_t rate = (std::max)(1u, sampleRate);
        enabled = cfg.limiterEnabled;
        algorithmTarget = static_cast<uint32_t>(cfg.limiterAlgorithm);
        thresholdTarget = limiter::ClampThreshold(cfg.limiterThreshold);
        delayFramesTarget = (std::min)(kMaxDelayFrames, static_cast<uint32_t>(
            (std::max)(0.0f, cfg.limiterLookaheadMs) * static_cast<float>(rate) * 0.001f + 0.5f));
        attackCoeff = limiter::TimeToCoeff(cfg.limiterAttackMs, rate, 0.01f);
        releaseCoeff = limiter::TimeToCoeff(cfg.limiterReleaseMs, rate, 1.0f);
        adaptive_.SetRate(rate);
        classicHp_.Initialize(rate);
        adaptiveHp_.Initialize(rate);
        blendStep_ = 1.0f / (std::max)(1.0f, static_cast<float>(rate) * 0.005f);
        Sync();
        Reset();
    }

    // Snaps threshold and delay to the targets the last block saw.
    void Reset() noexcept {
        threshold_ = limiter::ClampThreshold(syncedThreshold_);
        classic_.Reset(classicDelay_);
        adaptive_.Reset(adaptiveDelay_);
        classicHp_.Reset();
        adaptiveHp_.Reset();
        blend_ = BlendTarget();
        ResetMeters();
    }

    // The high-pass argument is unused: each algorithm owns its 3 Hz filter.
    void Process(float* interleaved, uint32_t numFrames, uint32_t channels,
                 PostHighPass3Hz&) noexcept {
        ResetMeters();
        if (!interleaved || numFrames == 0u || channels == 0u) return;
        Run(interleaved, channels > 1u ? interleaved + 1 : nullptr, channels, numFrames);
    }

    // Hard clipping at `ceiling` where the limiter would run (Microsoft synth
    // mode). The meters show the peaks before and after it.
    void Clip(float* interleaved, uint32_t numFrames, float ceiling) noexcept {
        ResetMeters();
        for (uint32_t f = 0u; f < numFrames; ++f) {
            float& l = interleaved[2u * f];
            float& r = interleaved[2u * f + 1u];
            inputPeakL = (std::max)(inputPeakL, std::fabs(l));
            inputPeakR = (std::max)(inputPeakR, std::fabs(r));
            l = (std::max)(-ceiling, (std::min)(ceiling, l));
            r = (std::max)(-ceiling, (std::min)(ceiling, r));
        }
        outputPeakL = (std::min)(ceiling, inputPeakL);
        outputPeakR = (std::min)(ceiling, inputPeakR);
    }

    void ProcessPlanar(float* left, float* right, uint32_t numFrames,
                       PostHighPass3Hz&) noexcept {
        ResetMeters();
        if (!left || !right || numFrames == 0u) return;
        Run(left, right, 1u, numFrames);
    }

private:
    static constexpr uint32_t kChunk = 8192u; // meter granularity

    float BlendTarget() const noexcept {
        return algorithmTarget == static_cast<uint32_t>(LimiterAlgorithm::Adaptive) ? 1.0f : 0.0f;
    }

    void ResetMeters() noexcept {
        inputPeakL = inputPeakR = outputPeakL = outputPeakR = gainReductionDb = 0.0f;
    }

    void Sync() noexcept {
        syncedThreshold_ = thresholdTarget;
        adaptiveDelay_ = (std::min)(kMaxDelayFrames, delayFramesTarget);
        classicDelay_ = (std::max)(1u, adaptiveDelay_);
    }

    // right == nullptr: mono, the left samples feed both sides.
    void Run(float* left, float* right, uint32_t stride, uint32_t frames) noexcept {
        Sync();
        for (uint32_t base = 0u; base < frames; base += kChunk) {
            const uint32_t end = (std::min)(frames, base + kChunk);
            const float startBlend = blend_;
            classic_.grDb = 0.0f;
            adaptive_.minGain = 1.0f;
            for (uint32_t f = base; f < end; ++f) {
                float* l = left + static_cast<size_t>(f) * stride;
                float* r = right ? right + static_cast<size_t>(f) * stride : nullptr;
                const float inL = *l;
                const float inR = r ? *r : inL;
                inputPeakL = (std::max)(inputPeakL, std::fabs(inL));
                inputPeakR = (std::max)(inputPeakR, std::fabs(inR));
                if (threshold_ != thresholdTarget) {
                    threshold_ = limiter::ClampThreshold(threshold_ < thresholdTarget
                        ? (std::min)(thresholdTarget, threshold_ + 0.0005f)
                        : (std::max)(thresholdTarget, threshold_ - 0.0005f));
                }
                float cL, cR, aL, aR;
                classic_.Frame(inL, inR, cL, cR, classicDelay_, threshold_, attackCoeff,
                               releaseCoeff, enabled, classicHp_);
                adaptive_.Frame(inL, inR, aL, aR, adaptiveDelay_, threshold_, attackCoeff,
                                releaseCoeff, enabled, adaptiveHp_);
                if (!r) cR = cL;
                const float target = BlendTarget();
                if (blend_ < target) blend_ = (std::min)(target, blend_ + blendStep_);
                else if (blend_ > target) blend_ = (std::max)(target, blend_ - blendStep_);
                const float inverse = 1.0f - blend_;
                const float outL = cL * inverse + aL * blend_;
                const float outR = cR * inverse + aR * blend_;
                *l = outL;
                if (r) *r = outR;
                outputPeakL = (std::max)(outputPeakL, std::fabs(outL));
                outputPeakR = (std::max)(outputPeakR, std::fabs(outR));
            }
            classicHp_.FinishBlock();
            adaptiveHp_.FinishBlock();
            const float adaptiveGr = adaptive_.minGain < 0.999999f
                ? -20.0f * std::log10((std::max)(adaptive_.minGain, 1.0e-12f)) : 0.0f;
            // Mid-crossfade, report the stronger one so the meter never dips.
            const float gr = startBlend > 0.001f && startBlend < 0.999f
                ? (std::max)(classic_.grDb, adaptiveGr)
                : startBlend >= 0.999f ? adaptiveGr : classic_.grDb;
            gainReductionDb = (std::max)(gainReductionDb, gr);
        }
    }

    limiter::Classic classic_;
    limiter::Adaptive adaptive_;
    PostHighPass3Hz classicHp_{};
    PostHighPass3Hz adaptiveHp_{};
    float threshold_ = 0.95f;
    float syncedThreshold_ = 0.95f;
    uint32_t classicDelay_ = 128u;
    uint32_t adaptiveDelay_ = 128u;
    float blend_ = 0.0f;
    float blendStep_ = 1.0f / 220.5f;
};

} // namespace svms
