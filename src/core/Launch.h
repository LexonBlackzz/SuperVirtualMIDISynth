// Note launch for the v4 core: which preset a channel plays, and the voice
// values each matching region contributes to a note-on.
#pragma once

#include "core/Core.h"
#include "core/Voice.h"
#include "synth/ChannelCache.h"

namespace svms::core {

// CC71-74 and GS NRPN edits to a channel's filter and envelope.
struct SoundCtl {
    int16_t cutoff = 0, resonance = 0, attack = 0, release = 0;
    uint8_t nrpnMsb = 0u, nrpnLsb = 0u;
};

inline constexpr uint32_t kMaxLayers = 512u;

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
