#include "core/Launch.h"

#include "render/Envelope.h"
#include "render/VoiceFilter.h"
#include "synth/PresetResolve.h"

#include <algorithm>
#include <cmath>

namespace svms::core {

bool ResolvePreset(const CoreFonts& fonts, const ChannelCache& channels,
                   uint8_t channel, uint8_t* font, uint32_t* preset) {
    if (fonts.count == 0u || channel >= kChannelCount) return false;
    return ResolveStackPreset(fonts.data, fonts.count, fonts.routes, fonts.routeCount,
                              fonts.channelFont[channel], channels.GetBankMSB(channel),
                              channels.GetProgram(channel), channels.IsPercussion(channel),
                              font, preset);
}

void BuildVelocityTable(const ChannelCache& channels,
                        const RuntimeConfigSnapshot& live, float out[128]) {
    for (uint32_t v = 0u; v < 128u; ++v) {
        const float mapped = channels.ComputeVelocity(uint8_t(v), live);
        if (mapped <= 0.0f) { out[v] = 0.0f; continue; }
        const uint32_t idx = (std::max)(1u, (std::min)(127u, uint32_t(mapped * 127.0f + 0.5f)));
        out[v] = float(idx) * float(idx) / (127.0f * 127.0f);
    }
}

static uint32_t Frames(float seconds, float rate) {
    return seconds > 0.0f ? uint32_t(seconds * rate) : 0u;
}

// An envelope time in seconds, moved by `cents` (key number or velocity).
static float EnvelopeSeconds(int32_t timecents, float cents) {
    const float tc = float(timecents) + cents;
    return TimecentsToSeconds(int16_t((std::max)(-12000.0f, (std::min)(8000.0f, tc))));
}

// SF2 counts decay and release to -100 dB. The envelope code counts to -80
// (as SFZ fonts keep it), which the same slope reaches in 80 % of the time.
constexpr float kSf2FadeTime = 9.226f / 11.5129f;

float Modulation::Envelope(uint32_t at) const {
    if (at >= releasedAt)
        return (std::max)(0.0f, Envelope(releasedAt - 1u) - releaseStep * float(at - releasedAt));
    if (at < delay) return 0.0f;
    at -= delay;
    if (at < attack)   // SF2's convex curve
        return at == 0u ? 0.0f : (std::max)(0.0f, 1.0f + (40.0f / 96.0f) * std::log10(float(at) / float(attack)));
    at -= attack;
    if (at < hold) return 1.0f;
    return (std::max)(sustain, 1.0f - decayStep * float(at - hold));
}

float Modulation::Lfo(uint32_t at) const {
    if (at < lfoDelay) return 0.0f;
    const double turns = double(at - lfoDelay) * double(lfoStep);
    const float t = float(turns - std::floor(turns)) * 4.0f;
    return t < 1.0f ? t : (t < 3.0f ? 2.0f - t : t - 4.0f);
}

void CutoffTable::Build(uint32_t sampleRate) {
    tangent.clear();
    for (int cents = kLowest; cents <= kHighest; ++cents) {
        const float hz = 8.176f * std::pow(2.0f, float(cents) / 1200.0f), part = hz / float(sampleRate);
        if (part >= 0.49f) break;
        tangent.push_back(std::tan(3.14159265358979323846f * part));
    }
}

float QInverse(int centibels) {
    return 1.0f / std::pow(10.0f, float((std::max)(0, (std::min)(960, centibels))) * 0.1f / 20.0f);
}

uint32_t BuildNoteLaunch(const CoreFonts& fonts, uint8_t font, uint32_t preset,
                         const ChannelCache& channels, const SoundCtl& ctl,
                         uint32_t sampleRate, float velocityGain, uint8_t key,
                         uint8_t velocity, VoiceInit* out, uint32_t maxOut) {
    if (font >= fonts.count || !fonts.data[font] || velocityGain <= 0.0f) return 0u;
    const SF2Data* data = fonts.data[font];
    const SFSampleRegion* regions[kMaxLayers];
    const uint32_t cap = (std::min)(maxOut, kMaxLayers);
    uint32_t count = preset < data->presetCount
        ? sf2_find_regions(data, preset, key, velocity, regions, cap) : 0u;
    // A preset that does not cover this key plays the font's widest preset.
    if ((count == 0u || count > cap) && data->fallbackPresetIndex < data->presetCount &&
        data->fallbackPresetIndex != preset)
        count = sf2_find_regions(data, data->fallbackPresetIndex, key, velocity, regions, cap);
    if (count == 0u || count > cap) return 0u;

    const float rate = float(sampleRate ? sampleRate : 44100u);
    const uint32_t base = fonts.sampleBase[font];
    const float fadeTime = data->isSfz ? 1.0f : kSf2FadeTime;
    const float below60 = 60.0f - float(key);
    for (uint32_t i = 0u; i < count; ++i) {
        const SFSampleRegion& r = *regions[i];
        if (!sf2_validate_region(data, &r)) return 0u;
        const SF2Sample& sample = data->samples[r.sampleIndex];
        VoiceInit& v = out[i];
        v = VoiceInit{};
        v.start = base + uint32_t(r.startOffset);
        v.end = base + uint32_t(r.endOffset);
        v.loopStart = base + uint32_t(r.loopStartOffset);
        v.loopEnd = base + uint32_t(r.loopEndOffset);
        v.loopMode = r.loopMode;
        v.exclusiveClass = r.exclusiveClass > 0 ? uint16_t(r.exclusiveClass) : 0u;
        v.offByClass = r.offByClass < 0 ? UINT16_MAX : uint16_t(r.offByClass > 0 ? r.offByClass : 0);

        const int root = r.rootKey >= 0 ? r.rootKey : sample.originalPitch;
        v.bendScale = float(r.scaleTuning ? r.scaleTuning : 100) / 100.0f;
        const float semitones = (float(key) + float(r.coarseTune) + float(r.fineTune) / 100.0f -
                                 float(root)) * v.bendScale;
        v.baseStep = float(sample.sampleRate ? sample.sampleRate : 44100u) / rate *
                     std::pow(2.0f, semitones / 12.0f);
        if (!std::isfinite(v.baseStep) || v.baseStep <= 0.0f) v.baseStep = 1.0f;

        // Fonts are tuned by ear on the EMU chips, which apply 40 % of the
        // initial attenuation; BASSMIDI does the same.  SFZ is in real dB.
        const float attenuation = (r.initialAttenuation > 0 || (data->isSfz && r.initialAttenuation != 0))
            ? InitialAttenuationToGain(float(r.initialAttenuation) * (data->isSfz ? 1.0f : 0.4f)) : 1.0f;
        v.initialGain = velocityGain * attenuation;
        v.sustain = (std::min)(1.0f, SustainAttenuationToGain((std::max)(0.0f, float(r.sustainVolEnv))));
        v.delay = Frames(TimecentsToSeconds(r.delayVolEnv), rate);
        v.hold = Frames(EnvelopeSeconds(r.holdVolEnv, float(r.keyToHold) * below60), rate);
        float attack = EnvelopeSeconds(r.attackVolEnv, SF2NoteOnModCents(r.attackMod, key, velocity));
        if (ctl.attack != 0)
            attack = (std::max)(0.001f, attack) * std::pow(2.0f, float(ctl.attack) / 1200.0f);
        v.attack = attack > 0.0001f ? uint32_t(attack * rate) : 0u;
        v.attackStep = v.attack ? v.initialGain / float(v.attack) : 0.0f;
        const float decay = EnvelopeSeconds(r.decayVolEnv, float(r.keyToDecay) * below60) * fadeTime;
        v.decay = decay > 0.0001f ? uint32_t(decay * rate) : 0u;
        if (v.decay) {
            const float slope = -9.226f / float(v.decay);
            v.decaySlope = std::exp(slope);
            if (v.sustain > 0.0f && v.sustain < 1.0f) v.decay = uint32_t(std::log(v.sustain) / slope);
        }
        float release = TimecentsToSeconds(r.releaseVolEnv) * fadeTime;
        if (ctl.release != 0) release *= std::pow(2.0f, float(ctl.release) / 1200.0f);
        v.releaseDecay = MakeReleaseDecay(release, sampleRate);
        v.release = MakeReleaseSamples(release, sampleRate);

        channels.ComputeSoundFontPan(r.pan, v.gainL, v.gainR);
        v.vibCents = float(r.vibLfoToPitch);
        v.vibStep = std::pow(2.0f, float(r.freqVibLfo) / 1200.0f) / rate;
        v.vibDelay = Frames(TimecentsToSeconds(r.delayVibLfo), rate);

        Modulation& m = v.mod;
        m.envCents = float(r.modEnvToPitch);
        m.lfoCents = float(r.modLfoToPitch);
        m.lfoOctaves = float(r.modLfoToVolume) / 200.0f * std::log2(10.0f);   // centibels
        m.envFilter = float(r.modEnvToFilterFc);
        m.lfoFilter = float(r.modLfoToFilterFc);
        if (m) {
            const int16_t* g = r.modGen;
            m.lfoDelay = Frames(TimecentsToSeconds(g[0]), rate);
            m.lfoStep = 8.176f * std::pow(2.0f, float(g[1]) / 1200.0f) / rate;
            m.delay = Frames(TimecentsToSeconds(g[4]), rate);
            m.attack = Frames(TimecentsToSeconds(g[5]), rate);
            m.hold = Frames(EnvelopeSeconds(g[6], float(g[10]) * below60), rate);
            m.decayStep = 1.0f / float((std::max)(1u, Frames(EnvelopeSeconds(g[7], float(g[11]) * below60), rate)));
            m.sustain = 1.0f - float((std::max)(0, (std::min)(1000, int(g[8])))) / 1000.0f;
            m.releaseStep = 1.0f / float((std::max)(1u, Frames(TimecentsToSeconds(g[9]), rate)));
            if (m.envCents == 0.0f && m.envFilter == 0.0f) m.sustain = 0.0f;
        }

        const bool lowPass = r.filterType == uint8_t(FilterType::LowPass2Pole);
        // Note-on modulators (velocity, key) move the region's cutoff.
        const int32_t fcMod = SF2FilterFcModCents(r, key, velocity);
        const bool edited = ctl.cutoff != 0 || ctl.resonance != 0 || fcMod != 0;
        const int fc = (std::max)(-32768, (std::min)(32767, edited
            ? (lowPass ? r.initialFilterFc : 13500) + ctl.cutoff + fcMod : int(r.initialFilterFc)));
        const int q = edited ? (lowPass ? r.initialFilterQ : 0) + ctl.resonance : r.initialFilterQ;
        PreparedVoiceFilter f = PrepareVoiceLowPass(
            edited ? uint8_t(FilterType::LowPass2Pole) : r.filterType, int16_t(fc), int16_t(q), sampleRate);
        if (m.Filters()) {
            if (!f.enabled) f = {1.0f, 2.0f, 1.0f, 1u};   // lets everything through until it moves
            m.cutoff = (std::max)(CutoffTable::kLowest, (std::min)(CutoffTable::kHighest, fc));
            m.qInv = QInverse(int16_t(q));
        }
        // How far down the cutoff may go.
        const float lowest = float(int16_t(fc)) + (std::min)(0.0f, m.envFilter) - std::fabs(m.lfoFilter);
        v.fa0 = f.a0; v.fb1 = f.b1; v.fb2 = f.b2; v.filter = f.enabled != 0u;
        v.fc = int16_t(fc); v.q = int16_t(q);
        v.openFilter = lowest >= float(kOpenFilterCents) && int16_t(q) <= kOpenFilterQ;
        const float cutoffHz = 8.176f * std::pow(2.0f, (std::max)(-12000.0f, (std::min)(13500.0f, lowest)) / 1200.0f);
        v.sharpFilter = cutoffHz < kChunkFilterMinCutoff * float(sampleRate) || int16_t(q) > kChunkFilterMaxQ;
    }
    return count;
}

}  // namespace svms::core
