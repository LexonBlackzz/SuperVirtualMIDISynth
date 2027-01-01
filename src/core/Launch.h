// Note launch for the v4 core: which preset a channel plays, and the voice
// values each matching region contributes to a note-on.
#pragma once

#include "core/Core.h"
#include "core/Voice.h"
#include "synth/ChannelCache.h"

#include <algorithm>
#include <vector>

namespace svms::core {

// CC71-74 and GS NRPN edits to a channel's filter and envelope.
struct SoundCtl {
    int16_t cutoff = 0, resonance = 0, attack = 0, release = 0;
    uint8_t nrpnMsb = 0u, nrpnLsb = 0u;
};

inline constexpr uint32_t kMaxLayers = 512u;

// The low-pass of PrepareVoiceLowPass for a cutoff that moves: its tangent
// for every whole cent of the output rate, exact at each of them.  Below
// about 3 Hz the coefficients can round to a filter that swells by itself;
// there they go to the nearest ones that do not.
struct CutoffTable {
    static constexpr int kLowest = -12000, kHighest = 13500;
    std::vector<float> tangent;   // up to 0.49 of the rate, where a cutoff that moves on stays
    void Build(uint32_t sampleRate);
    void At(int cents, float qInv, float& a0, float& b1, float& b2) const {
        const float k = tangent[size_t((std::max)(kLowest, (std::min)(kLowest + int(tangent.size()) - 1, cents)) - kLowest)];
        const float kk = k * k;
        const float norm = 1.0f / (1.0f + k * qInv + kk);
        a0 = kk * norm;
        b1 = 2.0f * (kk - 1.0f) * norm;
        b2 = (1.0f - k * qInv + kk) * norm;
        // Both poles stay inside the unit circle: b2 < 1 and 1 + b1 + b2 > 0
        // (these sums are exact).
        b2 = (std::min)(b2, 1.0f - 0x1p-24f);
        while ((1.0f + b1) + b2 <= 0.0f) b1 += 0x1p-23f;
    }
};
// 1 / Q for a resonance in centibels, as PrepareVoiceLowPass takes it.
float QInverse(int centibels);

bool ResolvePreset(const CoreFonts& fonts, const ChannelCache& channels,
                   uint8_t channel, uint8_t* font, uint32_t* preset);

// Fills out[0..n) for a note-on and returns n (0 = nothing to play, also for
// an invalid region: a note never plays part of its layers).
uint32_t BuildNoteLaunch(const CoreFonts& fonts, uint8_t font, uint32_t preset,
                         const ChannelCache& channels, const SoundCtl& ctl,
                         uint32_t sampleRate, float velocityGain, uint8_t key,
                         uint8_t velocity, VoiceInit* out, uint32_t maxOut);

// Velocity -> gain, after the configured curve, floor and ignore threshold.
void BuildVelocityTable(const ChannelCache& channels,
                        const RuntimeConfigSnapshot& live, float out[128]);

}  // namespace svms::core
