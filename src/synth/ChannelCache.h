#ifndef SVMS_CHANNEL_CACHE_H
#define SVMS_CHANNEL_CACHE_H

#include "synth/Types.h"
#include "synth/Config.h"
#include <cmath>
#include <cstring>

namespace svms {

static constexpr float kDefaultPitchBendRangeSemitones = 2.0f;

// Gain of a 14-bit master volume (Universal, GS and XG SysEx), on the curve of CC7 and CC11.
inline float SysExMasterGain(uint32_t value14, const RuntimeConfigSnapshot& cfg) {
    const float v = static_cast<float>(value14) / 16383.0f;
    return cfg.gmVolumeCurve ? v * v : v;
}

class ChannelCache {
public:
    ChannelCache();

    void Reset();
    void SetMasterVolume(float vol);

    void NoteOn(uint8_t channel, uint8_t note, uint8_t velocity);
    void NoteOff(uint8_t channel, uint8_t note);
    void ControlChange(uint8_t channel, uint8_t controller, uint8_t value);
    void ProgramChange(uint8_t channel, uint8_t program);
    void SetSelectedPreset(uint8_t channel, uint16_t presetIndex);
    void ResetControllers(uint8_t channel);
    void PitchBend(uint8_t channel, int16_t value);
    // Channel aftertouch (0xD0). Combined with the mod wheel it forms the
    // normalized modulation source that scales SF2 vibrato LFO depth.
    void ChannelPressure(uint8_t channel, uint8_t value);
    // The driver maintains the exact common pitch ratio (including SysEx
    // master tune/transpose) here so the render-side vibrato pass can
    // recombine base phase increments without dropping the master offset.
    void SetBendRatio(uint8_t channel, float ratio);
    void AllNotesOff(uint8_t channel);
    void AllSoundOff(uint8_t channel);

    void RebuildCache(const struct RuntimeConfigSnapshot& cfg, float sampleRate);
    void RebuildChannel(uint8_t channel,
                        const struct RuntimeConfigSnapshot& cfg,
                        float sampleRate);
    const ChannelParamsSnapshot* GetParams() const;
    uint8_t GetProgram(uint8_t channel) const;
    uint8_t GetBankMSB(uint8_t channel) const;
    uint8_t GetBankLSB(uint8_t channel) const;
    uint16_t GetBank(uint8_t channel) const;
    uint16_t GetSelectedPreset(uint8_t channel) const;
    bool IsPercussion(uint8_t channel) const;
    void SetRhythmPart(uint8_t channel, uint8_t map);
    bool IsSustainActive(uint8_t channel) const;
    bool IsSostenutoActive(uint8_t channel) const;
    float GetPitchBendSemitones(uint8_t channel) const;
    uint16_t GetPitchBendValue(uint8_t channel) const;

    float ComputeVelocity(uint8_t velocity, const struct RuntimeConfigSnapshot& cfg) const;
    void ComputeSoundFontPan(int16_t pan, float& outLeft, float& outRight) const;
    float ComputePanGain(uint8_t pan, float& outLeft, float& outRight,
                         const struct RuntimeConfigSnapshot& cfg) const;
    float NoteToFrequency(uint8_t note) const;

private:
    ChannelParamsSnapshot channels_[kChannelCount];
    uint8_t channelVolume_[kChannelCount];
    uint8_t channelExpression_[kChannelCount];
    uint8_t channelPan_[kChannelCount];
    int16_t channelPitchBend_[kChannelCount];
    uint8_t channelRpnMSB_[kChannelCount];
    uint8_t channelRpnLSB_[kChannelCount];
    uint8_t channelBendRangeSemitones_[kChannelCount];
    uint8_t channelBendRangeCents_[kChannelCount];
    uint16_t channelFineTune_[kChannelCount];
    uint8_t channelCoarseTune_[kChannelCount];
    uint8_t channelSustain_[kChannelCount];
    uint8_t channelSostenuto_[kChannelCount];
    uint8_t channelModWheel_[kChannelCount];
    uint8_t channelPressure_[kChannelCount];
    uint8_t channelProgram_[kChannelCount];
    uint8_t channelBankMSB_[kChannelCount];
    uint8_t channelBankLSB_[kChannelCount];
    uint8_t nextBankMSB_[kChannelCount];   // selected, used from the next program change on
    uint8_t nextBankLSB_[kChannelCount];
    uint16_t channelSelectedPreset_[kChannelCount];
    uint8_t channelRhythmPart_[kChannelCount];
    bool noteActive_[kChannelCount][kNoteCount];
    float masterVolume_;
    uint16_t dirtyMask_;
    PanLaw cachedPanLaw_;
    bool cachedGmCurve_ = true;
};

inline ChannelCache::ChannelCache()
    : masterVolume_(1.0f), dirtyMask_(0xffffu),
      cachedPanLaw_(static_cast<PanLaw>(0xffu)) {
    Reset();
}

inline void ChannelCache::Reset() {
    for (uint32_t ch = 0; ch < kChannelCount; ++ch) {
        channelVolume_[ch] = 100;
        channelExpression_[ch] = 127;
        channelPan_[ch] = 64;
        channelPitchBend_[ch] = 8192;
        channelRpnMSB_[ch] = channelRpnLSB_[ch] = 127;
        channelBendRangeSemitones_[ch] = 2;
        channelBendRangeCents_[ch] = 0;
        channelFineTune_[ch] = 8192;
        channelCoarseTune_[ch] = 64;
        channelSustain_[ch] = 0;
        channelSostenuto_[ch] = 0;
        channelModWheel_[ch] = 0;
        channelPressure_[ch] = 0;
        channelProgram_[ch] = 0;
        channelBankMSB_[ch] = nextBankMSB_[ch] = 0;
        channelBankLSB_[ch] = nextBankLSB_[ch] = 0;
        channelSelectedPreset_[ch] = 0;
        channelRhythmPart_[ch] = ch == 9u ? 1u : 0u;
        for (uint32_t n = 0; n < kNoteCount; ++n) {
            noteActive_[ch][n] = false;
        }
    }
    dirtyMask_ = 0xffffu;
}

inline void ChannelCache::SetMasterVolume(float vol) {
    // Master volume contract is 0..4 (SnappySynth-style headroom boost).
    const float clamped = vol < 0.0f ? 0.0f : (vol > 4.0f ? 4.0f : vol);
    if (masterVolume_ != clamped) {
        masterVolume_ = clamped;
        dirtyMask_ = 0xffffu;
    }
}

inline void ChannelCache::NoteOn(uint8_t channel, uint8_t note, uint8_t velocity) {
    (void)velocity;
    if (channel < kChannelCount && note < kNoteCount) {
        noteActive_[channel][note] = true;
    }
}

inline void ChannelCache::NoteOff(uint8_t channel, uint8_t note) {
    if (channel < kChannelCount && note < kNoteCount) {
        if (channelSustain_[channel] >= 64) {
            return;
        }
        noteActive_[channel][note] = false;
    }
}

inline void ChannelCache::ControlChange(uint8_t channel, uint8_t controller, uint8_t value) {
    if (channel >= kChannelCount) return;
    bool affectsCache = false;
    switch (controller) {
        case 7:
            affectsCache = channelVolume_[channel] != value;
            channelVolume_[channel] = value;
            break;
        case 11:
            affectsCache = channelExpression_[channel] != value;
            channelExpression_[channel] = value;
            break;
        case 10:
            affectsCache = channelPan_[channel] != value;
            channelPan_[channel] = value;
            break;
        case 0:  nextBankMSB_[channel] = value; break;
        case 32: nextBankLSB_[channel] = value; break;
        case 64:
            affectsCache = channelSustain_[channel] != value;
            channelSustain_[channel] = value;
            break;
        case 1:
            affectsCache = channelModWheel_[channel] != value;
            channelModWheel_[channel] = value;
            break;
        case 66:
            channelSostenuto_[channel] = value;
            break;
        case 101: channelRpnMSB_[channel] = value; break;
        case 100: channelRpnLSB_[channel] = value; break;
        case 6:
            if (channelRpnMSB_[channel] == 0) {
                if (channelRpnLSB_[channel] == 0) {
                    affectsCache = channelBendRangeSemitones_[channel] != value;
                    channelBendRangeSemitones_[channel] = value;
                } else if (channelRpnLSB_[channel] == 1) {
                    const uint16_t tuning = static_cast<uint16_t>(
                        (static_cast<uint16_t>(value) << 7u) |
                        (channelFineTune_[channel] & 0x7fu));
                    affectsCache = channelFineTune_[channel] != tuning;
                    channelFineTune_[channel] = tuning;
                } else if (channelRpnLSB_[channel] == 2) {
                    affectsCache = channelCoarseTune_[channel] != value;
                    channelCoarseTune_[channel] = value;
                }
            }
            break;
        case 38:
            if (channelRpnMSB_[channel] == 0) {
                if (channelRpnLSB_[channel] == 0) {
                    const uint8_t cents = value > 99 ? 99 : value;
                    affectsCache = channelBendRangeCents_[channel] != cents;
                    channelBendRangeCents_[channel] = cents;
                } else if (channelRpnLSB_[channel] == 1) {
                    const uint16_t tuning = static_cast<uint16_t>(
                        (channelFineTune_[channel] & 0x3f80u) | value);
                    affectsCache = channelFineTune_[channel] != tuning;
                    channelFineTune_[channel] = tuning;
                }
            }
            break;
        case 96:
            if (channelRpnMSB_[channel] == 0) {
                if (channelRpnLSB_[channel] == 0 &&
                    channelBendRangeSemitones_[channel] < 127) {
                    ++channelBendRangeSemitones_[channel];
                    affectsCache = true;
                }
                else if (channelRpnLSB_[channel] == 1 &&
                         channelFineTune_[channel] < 16383) {
                    ++channelFineTune_[channel];
                    affectsCache = true;
                }
                else if (channelRpnLSB_[channel] == 2 &&
                         channelCoarseTune_[channel] < 127) {
                    ++channelCoarseTune_[channel];
                    affectsCache = true;
                }
            }
            break;
        case 97:
            if (channelRpnMSB_[channel] == 0) {
                if (channelRpnLSB_[channel] == 0 &&
                    channelBendRangeSemitones_[channel] > 0) {
                    --channelBendRangeSemitones_[channel];
                    affectsCache = true;
                }
                else if (channelRpnLSB_[channel] == 1 &&
                         channelFineTune_[channel] > 0) {
                    --channelFineTune_[channel];
                    affectsCache = true;
                }
                else if (channelRpnLSB_[channel] == 2 &&
                         channelCoarseTune_[channel] > 0) {
                    --channelCoarseTune_[channel];
                    affectsCache = true;
                }
            }
            break;
        case 120: AllSoundOff(channel); break;
        case 121: ResetControllers(channel); break;
        case 123: AllNotesOff(channel); break;
        default: break;
    }
    if (affectsCache)
        dirtyMask_ |= static_cast<uint16_t>(1u << channel);
}

inline void ChannelCache::ProgramChange(uint8_t channel, uint8_t program) {
    if (channel < kChannelCount) {
        channelProgram_[channel] = program;
        channelBankMSB_[channel] = nextBankMSB_[channel];
        channelBankLSB_[channel] = nextBankLSB_[channel];
    }
}

inline void ChannelCache::SetSelectedPreset(uint8_t channel, uint16_t presetIndex) {
    if (channel < kChannelCount)
        channelSelectedPreset_[channel] = presetIndex;
}

inline void ChannelCache::ResetControllers(uint8_t channel) {
    if (channel >= kChannelCount) return;
    // Volume (CC7), pan (CC10) and what RPNs have set (bend range, tuning) survive Reset All
    // Controllers: a song that sets up a channel and then resets it must keep the set-up.
    channelExpression_[channel] = 127;
    channelPitchBend_[channel] = 8192;
    channelRpnMSB_[channel] = channelRpnLSB_[channel] = 127;
    channelSustain_[channel] = 0;
    channelSostenuto_[channel] = 0;
    // Reset All Controllers returns the mod wheel to zero per the MIDI
    // specification; channel pressure is also a controller-domain source.
    channelModWheel_[channel] = 0;
    channelPressure_[channel] = 0;
    dirtyMask_ |= static_cast<uint16_t>(1u << channel);
}

inline void ChannelCache::PitchBend(uint8_t channel, int16_t value) {
    if (channel < kChannelCount && channelPitchBend_[channel] != value) {
        channelPitchBend_[channel] = value;
        dirtyMask_ |= static_cast<uint16_t>(1u << channel);
    }
}

inline void ChannelCache::ChannelPressure(uint8_t channel, uint8_t value) {
    if (channel < kChannelCount && channelPressure_[channel] != value) {
        channelPressure_[channel] = value;
        dirtyMask_ |= static_cast<uint16_t>(1u << channel);
    }
}

inline void ChannelCache::SetBendRatio(uint8_t channel, float ratio) {
    if (channel < kChannelCount)
        channels_[channel].bendRatio = ratio;
}

inline void ChannelCache::AllNotesOff(uint8_t channel) {
    if (channel < kChannelCount) {
        for (uint32_t n = 0; n < kNoteCount; ++n) {
            noteActive_[channel][n] = false;
        }
    }
}

inline void ChannelCache::AllSoundOff(uint8_t channel) {
    AllNotesOff(channel);
}

inline void ChannelCache::RebuildCache(const RuntimeConfigSnapshot& cfg, float sampleRate) {
    if (cachedPanLaw_ != cfg.panLaw || cachedGmCurve_ != cfg.gmVolumeCurve) {
        cachedPanLaw_ = cfg.panLaw;
        cachedGmCurve_ = cfg.gmVolumeCurve;
        dirtyMask_ = 0xffffu;
    }
    const uint16_t mask = dirtyMask_;
    if (mask == 0u) return;
    for (uint32_t channel = 0; channel < kChannelCount; ++channel) {
        if ((mask & static_cast<uint16_t>(1u << channel)) != 0u)
            RebuildChannel(static_cast<uint8_t>(channel), cfg, sampleRate);
    }
}

inline void ChannelCache::RebuildChannel(uint8_t channel,
                                         const RuntimeConfigSnapshot& cfg,
                                         float sampleRate) {
    (void)sampleRate;
    if (channel >= kChannelCount) return;
    if (cachedPanLaw_ != cfg.panLaw || cachedGmCurve_ != cfg.gmVolumeCurve) {
        cachedPanLaw_ = cfg.panLaw;
        cachedGmCurve_ = cfg.gmVolumeCurve;
        dirtyMask_ = 0xffffu;
    }
    const uint32_t ch = channel;
    // GM and SF2 both put CC7 and CC11 on a 40 dB-per-decade curve, which is the square of the straight line.
    const float cv = channelVolume_[ch] / 127.0f, ce = channelExpression_[ch] / 127.0f;
    const float vol = masterVolume_ * (cfg.gmVolumeCurve ? cv * cv : cv);
    channels_[ch].volume = vol;
    channels_[ch].expression = cfg.gmVolumeCurve ? ce * ce : ce;

    ComputePanGain(static_cast<uint8_t>(channelPan_[ch]),
                   channels_[ch].panLeft, channels_[ch].panRight, cfg);
    channels_[ch].mixScaleLeft =
        channels_[ch].panLeft * vol * channels_[ch].expression;
    channels_[ch].mixScaleRight =
        channels_[ch].panRight * vol * channels_[ch].expression;

    channels_[ch].pitchBendCents = GetPitchBendSemitones(channel) * 100.0f;

    channels_[ch].sustainActive = channelSustain_[ch] >= 64 ? 1u : 0u;
    channels_[ch].filterCutoff = 20000.0f;
    channels_[ch].filterResonance = 0.0f;
    // SF2's default modulators sum the mod-wheel and channel-pressure
    // sources into one normalized depth that scales vibrato LFO pitch.
    {
        float mod = channelModWheel_[ch] / 127.0f +
                    channelPressure_[ch] / 127.0f;
        if (!(mod > 0.0f)) mod = 0.0f;
        if (mod > 1.0f) mod = 1.0f;
        channels_[ch].modDepth = mod;
    }
    channels_[ch].bendRatio =
        powf(2.0f, channels_[ch].pitchBendCents / 1200.0f);
    dirtyMask_ &= static_cast<uint16_t>(~(1u << ch));
}

inline const ChannelParamsSnapshot* ChannelCache::GetParams() const {
    return channels_;
}

inline uint8_t ChannelCache::GetBankMSB(uint8_t channel) const {
    return (channel < kChannelCount) ? channelBankMSB_[channel] : 0;
}

inline uint8_t ChannelCache::GetBankLSB(uint8_t channel) const {
    return (channel < kChannelCount) ? channelBankLSB_[channel] : 0;
}

inline uint16_t ChannelCache::GetBank(uint8_t channel) const {
    return (channel < kChannelCount)
        ? static_cast<uint16_t>((channelBankMSB_[channel] << 7) | channelBankLSB_[channel])
        : 0;
}

inline uint16_t ChannelCache::GetSelectedPreset(uint8_t channel) const {
    return (channel < kChannelCount) ? channelSelectedPreset_[channel] : 0;
}

inline bool ChannelCache::IsPercussion(uint8_t channel) const {
    return channel < kChannelCount && channelRhythmPart_[channel] != 0u;
}

inline void ChannelCache::SetRhythmPart(uint8_t channel, uint8_t map) {
    if (channel < kChannelCount)
        channelRhythmPart_[channel] = map <= 2u ? map : 0u;
}

inline uint8_t ChannelCache::GetProgram(uint8_t channel) const {
    return (channel < kChannelCount) ? channelProgram_[channel] : 0;
}

inline bool ChannelCache::IsSustainActive(uint8_t channel) const {
    return (channel < kChannelCount) && channelSustain_[channel] >= 64;
}

inline bool ChannelCache::IsSostenutoActive(uint8_t channel) const {
    return (channel < kChannelCount) && channelSostenuto_[channel] >= 64;
}

inline float ChannelCache::GetPitchBendSemitones(uint8_t channel) const {
    if (channel >= kChannelCount) return 0.0f;
    const float wheel = static_cast<float>(channelPitchBend_[channel] - 8192) /
        8192.0f * (channelBendRangeSemitones_[channel] +
                   channelBendRangeCents_[channel] * 0.01f);
    const float coarse = static_cast<float>(
        static_cast<int>(channelCoarseTune_[channel]) - 64);
    const float fine = static_cast<float>(
        static_cast<int>(channelFineTune_[channel]) - 8192) / 8192.0f;
    return wheel + coarse + fine;
}

inline uint16_t ChannelCache::GetPitchBendValue(uint8_t channel) const {
    return channel < kChannelCount
        ? static_cast<uint16_t>(channelPitchBend_[channel]) : 8192u;
}

inline float ChannelCache::ComputeVelocity(
    uint8_t velocity, const RuntimeConfigSnapshot& cfg) const {
    if (velocity == 0 || velocity < cfg.velocityIgnoreBelow) return 0.0f;
    if (cfg.ignoreVelocity) return 1.0f;

    // velocityIgnoreBelow is only an admission gate. It must not remap the
    // surviving range: velocity N has identical loudness whether the gate is
    // zero or N, matching the setting's "ignore below" wording.
    float normalized = static_cast<float>(velocity) / 127.0f;
    if (normalized < 0.0f) normalized = 0.0f;
    if (normalized > 1.0f) normalized = 1.0f;

    float mapped = cfg.velocityFloor +
        (1.0f - cfg.velocityFloor) * ::powf(normalized, cfg.velocityCurve);
    if (mapped < 0.0f) mapped = 0.0f;
    if (mapped > 1.0f) mapped = 1.0f;
    return mapped;
}

inline void ChannelCache::ComputeSoundFontPan(int16_t pan, float& outLeft,
                                               float& outRight) const {
    float normalized = static_cast<float>(pan) / 500.0f;
    if (normalized < -1.0f) normalized = -1.0f;
    if (normalized > 1.0f) normalized = 1.0f;

    // Relative constant-power gains: center is 1/1 so it leaves the channel
    // pan unchanged; hard left/right becomes sqrt(2)/0. Combined with the
    // channel's centered constant-power gain this yields unity on the
    // selected side without attenuating center-panned SF2 regions twice.
    outLeft = ::sqrtf(1.0f - normalized);
    outRight = ::sqrtf(1.0f + normalized);
}

inline float ChannelCache::ComputePanGain(uint8_t pan, float& outLeft, float& outRight,
                                           const RuntimeConfigSnapshot& cfg) const {
    if (cfg.monoOutput) {
        outLeft = 1.0f;
        outRight = 1.0f;
        return 1.0f;
    }
    float panNorm = (pan - 64.0f) / 64.0f;
    if (panNorm < -1.0f) panNorm = -1.0f;
    if (panNorm > 1.0f) panNorm = 1.0f;

    int panLaw = static_cast<int>(cfg.panLaw);
    switch (panLaw) {
        case 1: {
            float angle = (panNorm + 1.0f) * 0.25f * 3.14159265358979323846f;
            outLeft = cosf(angle);
            outRight = sinf(angle);
            break;
        }
        case 2: {
            outLeft = 1.0f - (panNorm > 0 ? panNorm : 0);
            outRight = 1.0f - (panNorm < 0 ? -panNorm : 0);
            break;
        }
        default: {
            outLeft = (1.0f - panNorm) * 0.5f;
            outRight = (panNorm + 1.0f) * 0.5f;
            break;
        }
    }
    return 1.0f;
}

inline float ChannelCache::NoteToFrequency(uint8_t note) const {
    return 440.0f * powf(2.0f, (note - 69.0f) / 12.0f);
}

} // namespace svms

#endif
