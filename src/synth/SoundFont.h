#ifndef SVMS_SOUNDFONT_H
#define SVMS_SOUNDFONT_H

#include "synth/Types.h"
#include "synth/Config.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>

namespace svms {

struct SF2PresetZone {
    uint16_t generatorIndex;
    uint16_t modulatorIndex;
};

struct SF2InstrumentZone {
    uint16_t generatorIndex;
    uint16_t modulatorIndex;
};

struct SF2Generator {
    uint16_t genOper;
    uint16_t amount;
};

struct SF2Modulator {
    uint16_t srcOper;
    uint16_t destOper;
    int16_t amount;
    uint16_t amtSrcOper;
    uint16_t transformOper;
};

struct SF2Sample {
    char name[20];
    uint32_t start;
    uint32_t end;
    uint32_t loopStart;
    uint32_t loopEnd;
    uint32_t sampleRate;
    uint8_t originalPitch;
    int8_t pitchCorrection;
    uint16_t sampleLink;
    uint16_t sampleType;
    uint32_t sampleDataOffset;
};

// A note-on modulator onto the filter cutoff: amount (cents) x the source x
// the amount source, each an SF2 source enum on note-on velocity, key number
// or none.  amount 0 = unused.
struct SFFilterMod {
    uint16_t src;
    uint16_t amtSrc;
    int16_t amount;
};

struct SFSampleRegion {
    uint16_t sampleIndex;
    uint16_t presetIndex;
    uint8_t keyLo, keyHi;
    uint8_t velLo, velHi;
    int8_t  rootKey;
    uint8_t loopMode;       // SF2 sampleModes: 0=none, 1=continuous, 2=reserved, 3=until release
    uint8_t filterType;     // svms::FilterType; orthogonal to render class
    int16_t coarseTune;
    int16_t fineTune;
    int16_t scaleTuning;
    int16_t attackVolEnv;   // timecents
    int16_t decayVolEnv;    // timecents
    int16_t sustainVolEnv;  // 0-1000 (0 = 0dB)
    int16_t releaseVolEnv;  // timecents
    int16_t holdVolEnv;     // timecents
    int16_t delayVolEnv;    // timecents
    int16_t initialAttenuation; // centibels (0 = none)
    int32_t startOffset;    // sample-point offset
    int32_t endOffset;
    int32_t loopStartOffset;
    int32_t loopEndOffset;
    int32_t startCoarseOffset;
    int32_t endCoarseOffset;
    int16_t initialFilterFc;
    int16_t initialFilterQ;
    int16_t pan;
    int16_t reverbSend;
    int16_t chorusSend;
    int16_t modLfoToPitch;
    int16_t vibLfoToPitch;
    int16_t delayVibLfo;    // timecents
    int16_t freqVibLfo;     // absolute cents: 2^(c/1200) Hz, 0 = 1 Hz
    int16_t modEnvToPitch;
    int16_t modLfoToFilterFc;
    int16_t modEnvToFilterFc;
    int16_t modLfoToVolume;
    int16_t exclusiveClass;
    // Compiled SFZ group/off_by identifiers. SF2 exclusiveClass populates
    // both fields with the same value. SFZ uses -1 for a group with no
    // off_by so membership alone does not acquire SF2 self-choke semantics.
    int16_t offByClass;
    SFFilterMod filterFcMods[2];
    SFFilterMod attackMod;       // note-on modulator onto the attack time
    int16_t keyToHold, keyToDecay;   // timecents per key below 60
    // Generators 21 to 32 as the font has them: the modulation LFO's delay
    // and speed (cents above 8.176 Hz), two unused, then the modulation
    // envelope's delay, attack, hold, decay, sustain, release and what the
    // key does to its hold and decay.
    int16_t modGen[12];
};

// An SF2 modulator source (velocity, key number or none) at note-on, through
// its curve, direction and polarity.
inline float SF2NoteOnSource(uint16_t src, uint8_t key, uint8_t velocity) {
    const uint16_t index = src & 0x7Fu;
    if (index == 0u) return 1.0f;   // no controller counts as 1
    float x = float(index == 2u ? velocity : key) / 127.0f;
    if (src & 0x100u) x = 1.0f - x;
    float y = x;
    switch (src >> 10) {
    case 1: y = x >= 1.0f ? 1.0f : -(40.0f / 96.0f) * std::log10(1.0f - x); break;   // concave
    case 2: y = x <= 0.0f ? 0.0f : 1.0f + (40.0f / 96.0f) * std::log10(x); break;    // convex
    case 3: y = x >= 0.5f ? 1.0f : 0.0f; break;                                      // switch
    default: break;
    }
    y = y < 0.0f ? 0.0f : (y > 1.0f ? 1.0f : y);
    return (src & 0x200u) ? 2.0f * y - 1.0f : y;
}

inline float SF2NoteOnModCents(const SFFilterMod& m, uint8_t key, uint8_t velocity) {
    return m.amount == 0 ? 0.0f : float(m.amount) * SF2NoteOnSource(m.src, key, velocity) *
                                      SF2NoteOnSource(m.amtSrc, key, velocity);
}

// Cents the region's note-on modulators add to its filter cutoff.
inline int32_t SF2FilterFcModCents(const SFSampleRegion& r, uint8_t key, uint8_t velocity) {
    float cents = 0.0f;
    for (const SFFilterMod& m : r.filterFcMods) cents += SF2NoteOnModCents(m, key, velocity);
    return int32_t(std::lround(cents));
}

enum SF2GeneratorType : uint16_t {
    Gen_StartAddrsOffset = 0,
    Gen_EndAddrsOffset = 1,
    Gen_StartLoopAddrsOffset = 2,
    Gen_EndLoopAddrsOffset = 3,
    Gen_StartAddrsCoarseOffset = 4,
    Gen_ModLfoToPitch = 5,
    Gen_VibLfoToPitch = 6,
    Gen_ModEnvToPitch = 7,
    Gen_InitialFilterFc = 8,
    Gen_InitialFilterQ = 9,
    Gen_ModLfoToFilterFc = 10,
    Gen_ModEnvToFilterFc = 11,
    Gen_EndAddrsCoarseOffset = 12,
    Gen_ModLfoToVolume = 13,
    Gen_Unused1 = 14,
    Gen_ChorusEffectsSend = 15,
    Gen_ReverbEffectsSend = 16,
    Gen_Pan = 17,
    Gen_Unused2 = 18,
    Gen_Unused3 = 19,
    Gen_Unused4 = 20,
    Gen_DelayModLFO = 21,
    Gen_FreqModLFO = 22,
    Gen_DelayVibLFO = 23,
    Gen_FreqVibLFO = 24,
    Gen_DelayModEnv = 25,
    Gen_AttackModEnv = 26,
    Gen_HoldModEnv = 27,
    Gen_DecayModEnv = 28,
    Gen_SustainModEnv = 29,
    Gen_ReleaseModEnv = 30,
    Gen_KeynumToModEnvHold = 31,
    Gen_KeynumToModEnvDecay = 32,
    Gen_DelayVolEnv = 33,
    Gen_AttackVolEnv = 34,
    Gen_HoldVolEnv = 35,
    Gen_DecayVolEnv = 36,
    Gen_SustainVolEnv = 37,
    Gen_ReleaseVolEnv = 38,
    Gen_KeynumToVolEnvHold = 39,
    Gen_KeynumToVolEnvDecay = 40,
    Gen_Instrument = 41,
    Gen_Reserved1 = 42,
    Gen_KeyRange = 43,
    Gen_VelRange = 44,
    Gen_StartLoopAddrsCoarseOffset = 45,
    Gen_Keynum = 46,
    Gen_Velocity = 47,
    Gen_InitialAttenuation = 48,
    Gen_Reserved2 = 49,
    Gen_EndLoopAddrsCoarseOffset = 50,
    Gen_CoarseTune = 51,
    Gen_FineTune = 52,
    Gen_SampleID = 53,
    Gen_SampleModes = 54,
    Gen_Reserved3 = 55,
    Gen_ScaleTuning = 56,
    Gen_ExclusiveClass = 57,
    Gen_OverridingRootKey = 58,
    Gen_Unused5 = 59,
    Gen_EndOper = 60
};

static constexpr uint16_t Gen_RootKey = 58;
// Bag and generator indices are 16-bit in SF2, and large General MIDI banks
// routinely use substantially more than the original conservative limits.
// Keep bounded, allocation-free metadata storage while covering the complete
// representable generator/index space and practical large-bank header counts.
static constexpr uint32_t kMaxPresets = 512;
static constexpr uint32_t kMaxInstruments = 4096;
static constexpr uint32_t kMaxSamples = 8192;
static constexpr uint32_t kMaxZones = 65536;
static constexpr uint32_t kMaxGenerators = 65536;

struct SF2PresetHeader {
    char name[20];
    uint16_t preset;
    uint16_t bank;
    uint16_t zoneIndex;
    uint16_t dummy;
    uint32_t library;
    uint32_t genre;
    uint32_t morphology;
};

struct SF2InstrumentHeader {
    char name[20];
    uint16_t zoneIndex;
};

struct SF2Data {
    SF2PresetHeader presets[kMaxPresets];
    uint32_t presetCount;

    SF2InstrumentHeader instruments[kMaxInstruments];
    uint32_t instrumentCount;

    SF2Sample samples[kMaxSamples];
    uint32_t sampleCount;

    SF2PresetZone presetZones[kMaxZones];
    uint32_t presetZoneCount;

    SF2InstrumentZone instrumentZones[kMaxZones];
    uint32_t instrumentZoneCount;

    SF2Generator generators[kMaxGenerators];
    uint32_t generatorCount;
    uint32_t pgenCount;

    // pmod then imod, like the generators (ibag indices are offset by pmodCount).
    SF2Modulator modulators[kMaxGenerators];
    uint32_t modulatorCount;
    uint32_t pmodCount;

    static constexpr uint32_t kMaxCompiledRegions = 65536;
    SFSampleRegion regions[kMaxCompiledRegions];
    uint32_t regionCount;
    uint32_t presetRegionStart[kMaxPresets];
    uint32_t presetRegionCount[kMaxPresets];
    bool regionOverflow;

    // Widest-keyboard-coverage preset, computed once after region build.
    // Note-ons whose requested preset lacks a matching region resolve
    // against this preset so incomplete instruments stay audible instead
    // of silently dropping notes. UINT16_MAX when no preset has regions.
    uint16_t fallbackPresetIndex;

    int16_t* sampleData;
    uint32_t sampleDataSize;
    uint32_t sampleDataFrames;

    bool loaded;
    // SFZ is compiled directly into the same sample/header/region tables.
    // Its single instrument intentionally resolves for every MIDI program.
    bool isSfz;
};

struct InstrumentVoiceParams {
    uint32_t sampleStart;
    uint32_t sampleEnd;
    uint32_t loopStart;
    uint32_t loopEnd;
    uint8_t loopMode;
    uint8_t rootKey;
    float initialAttenuation;
    float panLeft;
    float panRight;
    float filterCutoff;
    float filterResonance;
    float reverbSend;
    float chorusSend;
    EnvelopeParams volEnv;
    EnvelopeParams modEnv;
    float coarseTune;
    float fineTune;
    float scaleTuning;
    float dummy;
};

bool sf2_load(const char* path, SF2Data* outData);
bool sf2_load(const wchar_t* path, SF2Data* outData);
bool sfz_load(const char* path, SF2Data* outData);
bool sfz_load(const wchar_t* path, SF2Data* outData);
// Format-dispatching frontend used by V3 runtime/offline loaders. Existing
// sf2_load callers retain strict SF2 behavior.
bool soundfont_load(const char* path, SF2Data* outData);
bool soundfont_load(const wchar_t* path, SF2Data* outData);
void sf2_free(SF2Data* data);

bool sf2_find_preset(const SF2Data* data, uint16_t bank, uint16_t preset,
                     uint32_t* outPresetIndex);
bool sf2_resolve_preset(const SF2Data* data, uint16_t bank, uint8_t program,
                        bool percussionChannel, uint32_t* outPresetIndex);
bool sf2_find_instrument(const SF2Data* data, uint32_t presetIndex,
                         uint8_t note, uint8_t velocity,
                         uint32_t* outInstrumentIndex, uint32_t* outSampleIndex);
bool sf2_build_voice_params(const SF2Data* data, uint32_t instrumentIndex,
                             uint32_t sampleIndex, uint8_t note, uint8_t velocity,
                             float sampleRate, InstrumentVoiceParams* outParams);
void sf2_build_regions(SF2Data* data);
uint32_t sf2_find_regions(const SF2Data* data, uint32_t presetIndex,
                          uint8_t note, uint8_t velocity,
                          const SFSampleRegion** outRegions,
                          uint32_t outCapacity);
bool sf2_validate_region(const SF2Data* data, const SFSampleRegion* region);
float sf2_region_initial_peak(const SF2Data* data, const SFSampleRegion* region,
                              uint32_t windowFrames = 512);

uint32_t sf2_read_u32(const uint8_t* buf);
uint16_t sf2_read_u16(const uint8_t* buf);
int16_t sf2_read_i16(const uint8_t* buf);

} // namespace svms

#endif
