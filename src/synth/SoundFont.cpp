#include "synth/SoundFont.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <codecvt>
#include <locale>
#endif
#include <cstdio>
#include <algorithm>
#include <cctype>
#include <cwctype>
#if __has_include(<filesystem>)
#include <filesystem>
namespace svms_fs = std::filesystem;
#define SVMS_FILESYSTEM_TS 0
#else
// GCC 7 (the Ubuntu 18.04 Linux build floor) ships only the Filesystem TS,
// which lacks lexically_normal() and the error_code absolute().
#include <experimental/filesystem>
namespace svms_fs = std::experimental::filesystem;
#define SVMS_FILESYSTEM_TS 1
#endif
#include <fstream>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

namespace svms {

static uint32_t read_u32(const uint8_t* buf) {
    return static_cast<uint32_t>(buf[0]) |
           (static_cast<uint32_t>(buf[1]) << 8) |
           (static_cast<uint32_t>(buf[2]) << 16) |
           (static_cast<uint32_t>(buf[3]) << 24);
}

static uint16_t read_u16(const uint8_t* buf) {
    return static_cast<uint16_t>(buf[0]) |
           (static_cast<uint16_t>(buf[1]) << 8);
}

static int16_t read_i16(const uint8_t* buf) {
    return static_cast<int16_t>(read_u16(buf));
}

uint32_t sf2_read_u32(const uint8_t* buf) { return read_u32(buf); }
uint16_t sf2_read_u16(const uint8_t* buf) { return read_u16(buf); }
int16_t sf2_read_i16(const uint8_t* buf) { return read_i16(buf); }

static bool read_chunk_header(FILE* f, uint32_t* outId, uint32_t* outSize) {
    uint8_t header[8];
    if (fread(header, 1, 8, f) != 8) return false;
    *outId = read_u32(header);
    *outSize = read_u32(header + 4);
    return true;
}

static uint32_t seek_pad(uint32_t size) {
    return (size + 1) & ~1u;
}

// Appends a pmod or imod table to outData->modulators.
static void ReadModulators(FILE* f, SF2Data* outData, uint32_t subSize) {
    uint32_t count = subSize / 10;
    const uint32_t startIdx = outData->modulatorCount;
    if (startIdx + count > kMaxGenerators) count = kMaxGenerators - startIdx;
    uint32_t i = 0;
    for (; i < count; ++i) {
        uint8_t buf[10];
        if (fread(buf, 1, 10, f) != 10) break;
        SF2Modulator& m = outData->modulators[startIdx + i];
        m.srcOper = read_u16(buf);
        m.destOper = read_u16(buf + 2);
        m.amount = static_cast<int16_t>(read_u16(buf + 4));
        m.amtSrcOper = read_u16(buf + 6);
        m.transformOper = read_u16(buf + 8);
    }
    outData->modulatorCount = startIdx + i;
}

static bool sf2_load_file(FILE* f, SF2Data* outData) {
    std::memset(outData, 0, sizeof(SF2Data));

    char dbg[256];

    uint8_t riffHeader[12];
    if (fread(riffHeader, 1, 12, f) != 12) {
        sprintf(dbg, "[SVMS-SF2] failed to read RIFF header\n");
        OutputDebugStringA(dbg);
        fclose(f); return false;
    }

    if (read_u32(riffHeader) != 0x46464952) {  // "RIFF"
        sprintf(dbg, "[SVMS-SF2] not a RIFF file, tag=0x%08X\n", read_u32(riffHeader));
        OutputDebugStringA(dbg);
        fclose(f); return false;
    }
    const uint32_t formType = read_u32(riffHeader + 8);
    // A small set of older Creative-era banks uses "sfpk" despite carrying
    // the ordinary uncompressed INFO/sdta/pdta SoundFont layout. Accept that
    // legacy tag only here; the required chunks below still validate the bank.
    if (formType != 0x6B626673 && formType != 0x6B706673) { // "sfbk", "sfpk"
        sprintf(dbg, "[SVMS-SF2] not an SF2 file (sfbk missing), tag=0x%08X\n", read_u32(riffHeader + 8));
        OutputDebugStringA(dbg);
        fclose(f); return false;
    }

    sprintf(dbg, "[SVMS-SF2] RIFF sfbk found, size=%u\n", read_u32(riffHeader + 4));
    OutputDebugStringA(dbg);

    int chunkNum = 0;
    while (true) {
        uint32_t chunkId, chunkSize;
        if (!read_chunk_header(f, &chunkId, &chunkSize)) {
            sprintf(dbg, "[SVMS-SF2] end of chunks after %d\n", chunkNum);
            OutputDebugStringA(dbg);
            break;
        }
        chunkNum++;

        if (chunkId == 0x5453494C) {  // "LIST"
            uint8_t listTypeBuf[4];
            if (fread(listTypeBuf, 1, 4, f) != 4) break;
            uint32_t listType = read_u32(listTypeBuf);
            uint32_t listEnd = static_cast<uint32_t>(ftell(f)) + chunkSize - 4;

            if (listType == 0x61746470) {  // "pdta"
                uint32_t pdtaPos = static_cast<uint32_t>(ftell(f));
                uint32_t pdtaEnd = listEnd;
                sprintf(dbg, "[SVMS-SF2]  parsing pdta from %u to %u\n", pdtaPos, pdtaEnd);
                OutputDebugStringA(dbg);

                while (static_cast<uint32_t>(ftell(f)) < pdtaEnd) {
                    uint32_t subId, subSize;
                    if (!read_chunk_header(f, &subId, &subSize)) break;
                    uint32_t subEnd = static_cast<uint32_t>(ftell(f)) + subSize;

                    if (subId == 0x72646870) {  // "phdr"
                        sprintf(dbg, "[SVMS-SF2]    phdr: size=%u count=%u\n", subSize, subSize/38);
                        OutputDebugStringA(dbg);
                        uint32_t count = subSize / 38;
                        if (count > kMaxPresets) count = kMaxPresets;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[38];
                            if (fread(buf, 1, 38, f) != 38) break;
                            std::memcpy(outData->presets[i].name, buf, 20);
                            outData->presets[i].name[19] = 0;
                            outData->presets[i].preset = read_u16(buf + 20);
                            outData->presets[i].bank = read_u16(buf + 22);
                            outData->presets[i].zoneIndex = read_u16(buf + 24);
                        }
                        outData->presetCount = count;
                    } else if (subId == 0x67616270) {  // "pbag"
                        uint32_t count = subSize / 4;
                        if (count > kMaxZones) count = kMaxZones;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[4];
                            if (fread(buf, 1, 4, f) != 4) break;
                            outData->presetZones[i].generatorIndex = read_u16(buf);
                            outData->presetZones[i].modulatorIndex = read_u16(buf + 2);
                        }
                        outData->presetZoneCount = count;
                    } else if (subId == 0x646F6D70) {  // "pmod"
                        ReadModulators(f, outData, subSize);
                        outData->pmodCount = outData->modulatorCount;
                    } else if (subId == 0x6E656770) {  // "pgen"
                        uint32_t count = subSize / 4;
                        if (count > kMaxGenerators) count = kMaxGenerators;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[4];
                            if (fread(buf, 1, 4, f) != 4) break;
                            outData->generators[i].genOper = read_u16(buf);
                            outData->generators[i].amount = read_u16(buf + 2);
                        }
                        outData->generatorCount = count;
                        outData->pgenCount = count;
                    } else if (subId == 0x74736E69) {  // "inst"
                        uint32_t count = subSize / 22;
                        if (count > kMaxInstruments) count = kMaxInstruments;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[22];
                            if (fread(buf, 1, 22, f) != 22) break;
                            std::memcpy(outData->instruments[i].name, buf, 20);
                            outData->instruments[i].name[19] = 0;
                            outData->instruments[i].zoneIndex = read_u16(buf + 20);
                        }
                        outData->instrumentCount = count;
                    } else if (subId == 0x67616269) {  // "ibag"
                        uint32_t count = subSize / 4;
                        if (count > kMaxZones) count = kMaxZones;
                        uint16_t igenBase = static_cast<uint16_t>(outData->generatorCount);
                        uint16_t imodBase = static_cast<uint16_t>(outData->modulatorCount);
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[4];
                            if (fread(buf, 1, 4, f) != 4) break;
                            uint32_t idx = outData->instrumentZoneCount;
                            outData->instrumentZones[idx].generatorIndex = read_u16(buf) + igenBase;
                            outData->instrumentZones[idx].modulatorIndex = read_u16(buf + 2) + imodBase;
                            outData->instrumentZoneCount++;
                        }
                    } else if (subId == 0x646F6D69) {  // "imod"
                        ReadModulators(f, outData, subSize);
                    } else if (subId == 0x6E656769) {  // "igen"
                        uint32_t count = subSize / 4;
                        uint32_t startIdx = outData->generatorCount;
                        if (startIdx + count > kMaxGenerators)
                            count = kMaxGenerators - startIdx;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[4];
                            if (fread(buf, 1, 4, f) != 4) break;
                            outData->generators[startIdx + i].genOper = read_u16(buf);
                            outData->generators[startIdx + i].amount = read_u16(buf + 2);
                        }
                        outData->generatorCount = startIdx + count;
                    } else if (subId == 0x72646873) {  // "shdr"
                        uint32_t count = subSize / 46;
                        if (count > kMaxSamples) count = kMaxSamples;
                        for (uint32_t i = 0; i < count; ++i) {
                            uint8_t buf[46];
                            if (fread(buf, 1, 46, f) != 46) break;
                            SF2Sample& s = outData->samples[i];
                            std::memcpy(s.name, buf, 20);
                            s.name[19] = 0;
                            s.start = read_u32(buf + 20);
                            s.end = read_u32(buf + 24);
                            s.loopStart = read_u32(buf + 28);
                            s.loopEnd = read_u32(buf + 32);
                            s.sampleRate = read_u32(buf + 36);
                            s.originalPitch = buf[40];
                            s.pitchCorrection = static_cast<int8_t>(buf[41]);
                            s.sampleLink = read_u16(buf + 42);
                            s.sampleType = read_u16(buf + 44);
                        }
                        outData->sampleCount = count;
                    } else {
                        fseek(f, seek_pad(subSize), 1);
                        fseek(f, subEnd, 0);
                    }

                    // Always land on the next chunk even when a malformed or
                    // oversized table had to be capped. Previously the unread
                    // tail was interpreted as a chunk header, which prevented
                    // the later shdr table from ever being discovered.
                    const uint32_t paddedSubEnd = subEnd + (subSize & 1u);
                    if (fseek(f, static_cast<long>(paddedSubEnd), SEEK_SET) != 0)
                        break;
                }
            } else if (listType == 0x61746473) {  // "sdta"
                uint32_t sdtaPos = static_cast<uint32_t>(ftell(f));
                uint32_t sdtaEnd = listEnd;
                sprintf(dbg, "[SVMS-SF2]  parsing sdta from %u to %u\n", sdtaPos, sdtaEnd);
                OutputDebugStringA(dbg);

                while (static_cast<uint32_t>(ftell(f)) < sdtaEnd) {
                    uint32_t subId, subSize;
                    if (!read_chunk_header(f, &subId, &subSize)) break;

                    if (subId == 0x6C706D73) {  // "smpl"
                        sprintf(dbg, "[SVMS-SF2]    smpl: size=%u frames=%u\n", subSize, subSize/2);
                        OutputDebugStringA(dbg);
                        uint32_t frameCount = subSize / 2;
                        int16_t* buf = static_cast<int16_t*>(malloc(subSize));
                        if (buf && fread(buf, 1, subSize, f) == subSize) {
                            outData->sampleData = buf;
                            outData->sampleDataSize = subSize;
                            outData->sampleDataFrames = frameCount;
                            sprintf(dbg, "[SVMS-SF2]    smpl read OK: %u bytes %u frames\n", subSize, frameCount);
                            OutputDebugStringA(dbg);
                        } else {
                            sprintf(dbg, "[SVMS-SF2]    smpl read FAILED: buf=%p subSize=%u\n", buf, subSize);
                            OutputDebugStringA(dbg);
                            free(buf);
                        }
                    } else {
                        fseek(f, seek_pad(subSize), 1);
                    }
                }
            } else {
                sprintf(dbg, "[SVMS-SF2]  skipping LIST type=0x%08X size=%u\n", listType, chunkSize);
                OutputDebugStringA(dbg);
                fseek(f, chunkSize - 4, 1);
            }
        } else {
            sprintf(dbg, "[SVMS-SF2]  skipping chunk id=0x%08X size=%u\n", chunkId, chunkSize);
            OutputDebugStringA(dbg);
            fseek(f, seek_pad(chunkSize), 1);
        }
    }

    fclose(f);
    outData->loaded = outData->sampleData != nullptr && outData->presetCount > 0;
    sprintf(dbg, "[SVMS-SF2] load complete: loaded=%d presets=%u inst=%u samples=%u frames=%u\n",
            outData->loaded ? 1 : 0, outData->presetCount, outData->instrumentCount,
            outData->sampleCount, outData->sampleDataFrames);
    OutputDebugStringA(dbg);
    return outData->loaded;
}

bool sf2_load(const char* path, SF2Data* outData) {
    if (!path || !outData) return false;
    FILE* file = fopen(path, "rb");
    if (!file) {
        std::memset(outData, 0, sizeof(SF2Data));
        OutputDebugStringA("[SVMS-SF2] unable to open SoundFont\n");
        return false;
    }
    return sf2_load_file(file, outData);
}

bool sf2_load(const wchar_t* path, SF2Data* outData) {
    if (!path || !outData) return false;
#if defined(_WIN32)
    FILE* file = _wfopen(path, L"rb");
#else
    std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
    const std::string utf8 = converter.to_bytes(path);
    FILE* file = std::fopen(utf8.c_str(), "rb");
#endif
    if (!file) {
        std::memset(outData, 0, sizeof(SF2Data));
        OutputDebugStringA("[SVMS-SF2] unable to open Unicode SoundFont path\n");
        return false;
    }
    return sf2_load_file(file, outData);
}

void sf2_free(SF2Data* data) {
    free(data->sampleData);
    std::memset(data, 0, sizeof(SF2Data));
}

static int16_t clamp_gen_value(SF2GeneratorType gen, int16_t amount) {
    switch (gen) {
        case Gen_KeyRange:
        case Gen_VelRange:
            return amount;
        case Gen_Pan:
            return amount > 500 ? 500 : (amount < -500 ? -500 : amount);
        case Gen_InitialAttenuation:
            return amount;
        default:
            return amount;
    }
}

bool sf2_find_preset(const SF2Data* data, uint16_t bank, uint16_t preset,
                     uint32_t* outPresetIndex) {
    if (!data || !outPresetIndex) return false;
    if (data->isSfz && data->presetCount != 0u) {
        *outPresetIndex = 0u;
        return true;
    }
    for (uint32_t i = 0; i < data->presetCount; ++i) {
        if (data->presets[i].bank == bank && data->presets[i].preset == preset) {
            *outPresetIndex = i;
            return true;
        }
    }
    return false;
}

bool sf2_resolve_preset(const SF2Data* data, uint16_t bank, uint8_t program,
                        bool percussionChannel, uint32_t* outPresetIndex) {
    if (!data || !outPresetIndex) return false;

    if (data->isSfz && data->presetCount != 0u) {
        *outPresetIndex = 0u;
        return true;
    }

    if (percussionChannel) {
        if (sf2_find_preset(data, static_cast<uint16_t>(128u | bank), program,
                            outPresetIndex)) return true;
        if (sf2_find_preset(data, 128, program, outPresetIndex)) return true;
        if (sf2_find_preset(data, 128, 0, outPresetIndex)) return true;
        return false;  // no drum kit in this SoundFont: the channel stays silent, never a melodic preset
    }

    if (sf2_find_preset(data, bank, program, outPresetIndex)) return true;
    return bank != 0 && sf2_find_preset(data, 0, program, outPresetIndex);
}

bool sf2_build_voice_params(const SF2Data* data, uint32_t instrumentIndex,
                             uint32_t sampleIndex, uint8_t note, uint8_t velocity,
                             float sampleRate, InstrumentVoiceParams* outParams) {
    if (!data->loaded || sampleIndex >= data->sampleCount) return false;

    std::memset(outParams, 0, sizeof(InstrumentVoiceParams));

    const SF2Sample& sample = data->samples[sampleIndex];

    outParams->sampleStart = sample.start;
    outParams->loopStart = sample.loopStart;
    outParams->loopEnd = sample.loopEnd;
    outParams->sampleEnd = sample.end;

    outParams->loopMode = (sample.sampleType & 1) ? 1 : 0;
    outParams->rootKey = sample.originalPitch;

    EnvelopeParams volEnv{};
    volEnv.delay = -7800.0f;
    volEnv.attack = -7800.0f;
    volEnv.hold = -7800.0f;
    volEnv.decay = -7800.0f;
    volEnv.sustain = 0.0f;
    volEnv.release = -7800.0f;
    outParams->volEnv = volEnv;

    return true;
}

struct ZoneGenState {
    int16_t coarseTune;
    int16_t fineTune;
    int16_t keyTrack;
    int8_t  rootKey;
    uint8_t loopMode;
    int32_t attackVolEnv;
    int32_t decayVolEnv;
    int32_t sustainVolEnv;
    int32_t releaseVolEnv;
    int32_t holdVolEnv;
    int32_t delayVolEnv;
    int16_t initialAttenuation;
    int16_t initialFilterFc, initialFilterQ, pan, reverbSend, chorusSend;
    int16_t modLfoToPitch, vibLfoToPitch, modEnvToPitch;
    int16_t delayVibLfo, freqVibLfo;
    int16_t modLfoToFilterFc, modEnvToFilterFc, modLfoToVolume;
    int16_t exclusiveClass;
    uint8_t keyLo, keyHi;
    uint8_t velLo, velHi;
    int32_t startOffset, endOffset;
    int32_t loopStartOffset, loopEndOffset;
    int32_t startCoarseOffset, endCoarseOffset;
    uint16_t sampleIndex;
    bool hasSample;
    bool hasKeyRange;
    bool hasVelRange;
    bool hasRootKey;
    bool hasLoopMode;
    bool hasCoarseTune;
    bool hasFineTune;
    bool hasScaleTuning;
    bool hasInitialAttenuation;
    bool hasAttackVolEnv;
    bool hasDecayVolEnv;
    bool hasSustainVolEnv;
    bool hasReleaseVolEnv;
    bool hasHoldVolEnv;
    bool hasDelayVolEnv;
    bool hasInitialFilterFc;
    bool hasInitialFilterQ;
    bool hasPan;
    bool hasReverbSend;
    bool hasChorusSend;
    bool hasModLfoToPitch;
    bool hasVibLfoToPitch;
    bool hasDelayVibLfo;
    bool hasFreqVibLfo;
    bool hasModEnvToPitch;
    bool hasModLfoToFilterFc;
    bool hasModEnvToFilterFc;
    bool hasModLfoToVolume;
    int16_t modGen[12] = {-12000, 0, 0, 0, -12000, -12000, -12000, -12000, 0, -12000, 0, 0};
    uint16_t hasModGen = 0;     // a bit per entry
    int16_t keyToHold = 0, keyToDecay = 0;
    bool hasKeyToHold = false, hasKeyToDecay = false;
    bool hasExclusiveClass;

    ZoneGenState()
        : coarseTune(0), fineTune(0), keyTrack(100), rootKey(-1), loopMode(0),
          attackVolEnv(-12000), decayVolEnv(-12000), sustainVolEnv(0),
          releaseVolEnv(-12000), holdVolEnv(-12000), delayVolEnv(-12000),
          keyLo(0), keyHi(127), velLo(0), velHi(127),
          startOffset(0), endOffset(0),
          loopStartOffset(0), loopEndOffset(0),
           startCoarseOffset(0), endCoarseOffset(0),
           sampleIndex(0), hasSample(false),
           initialAttenuation(0), initialFilterFc(13500), initialFilterQ(0), pan(0),
           reverbSend(0), chorusSend(0), modLfoToPitch(0), vibLfoToPitch(0),
           // delayVibLfo is timecents (-12000 = 0 s) but freqVibLfo is
           // absolute cents where the SF2 default of 0 means 1 Hz. Treating
           // an absent frequency as -12000 would freeze the LFO at ~0.001 Hz
           // and silence vibrato entirely.
           delayVibLfo(-12000), freqVibLfo(0),
           modEnvToPitch(0), modLfoToFilterFc(0), modEnvToFilterFc(0),
           modLfoToVolume(0), exclusiveClass(0),
           hasKeyRange(false), hasVelRange(false), hasRootKey(false),
           hasLoopMode(false), hasCoarseTune(false), hasFineTune(false),
           hasScaleTuning(false), hasInitialAttenuation(false),
           hasAttackVolEnv(false), hasDecayVolEnv(false), hasSustainVolEnv(false),
           hasReleaseVolEnv(false), hasHoldVolEnv(false), hasDelayVolEnv(false),
           hasInitialFilterFc(false), hasInitialFilterQ(false), hasPan(false),
           hasReverbSend(false), hasChorusSend(false),
           hasModLfoToPitch(false), hasVibLfoToPitch(false),
           hasDelayVibLfo(false), hasFreqVibLfo(false),
           hasModEnvToPitch(false), hasModLfoToFilterFc(false),
           hasModEnvToFilterFc(false), hasModLfoToVolume(false),
           hasExclusiveClass(false) {}
};

// `src` in place of `dst`, or on top of it.
static void MergeModGens(ZoneGenState& dst, const ZoneGenState& src, bool add) {
    for (int i = 0; i < 12; ++i)
        if (src.hasModGen & (1u << i))
            dst.modGen[i] = static_cast<int16_t>(add ? dst.modGen[i] + src.modGen[i] : src.modGen[i]);
    dst.hasModGen |= src.hasModGen;
}

static void applyGenSet(ZoneGenState& st, const SF2Generator& gen) {
    if (gen.genOper >= Gen_DelayModLFO && gen.genOper <= Gen_KeynumToModEnvDecay) {
        st.modGen[gen.genOper - Gen_DelayModLFO] = static_cast<int16_t>(gen.amount);
        st.hasModGen |= static_cast<uint16_t>(1u << (gen.genOper - Gen_DelayModLFO));
    }
    switch (gen.genOper) {
        case Gen_KeyRange:
            st.keyLo = static_cast<uint8_t>(gen.amount & 0xFF);
            st.keyHi = static_cast<uint8_t>((gen.amount >> 8) & 0xFF);
            st.hasKeyRange = true;
            break;
        case Gen_VelRange:
            st.velLo = static_cast<uint8_t>(gen.amount & 0xFF);
            st.velHi = static_cast<uint8_t>((gen.amount >> 8) & 0xFF);
            st.hasVelRange = true;
            break;
        case Gen_OverridingRootKey:
            st.rootKey = static_cast<int8_t>(gen.amount);
            st.hasRootKey = true;
            break;
        case Gen_CoarseTune:
            st.coarseTune = static_cast<int16_t>(gen.amount);
            st.hasCoarseTune = true;
            break;
        case Gen_FineTune:
            st.fineTune = static_cast<int16_t>(gen.amount);
            st.hasFineTune = true;
            break;
        case Gen_ScaleTuning:
            st.keyTrack = static_cast<int16_t>(gen.amount);
            st.hasScaleTuning = true;
            break;
        case Gen_SampleModes:
            st.loopMode = static_cast<uint8_t>(gen.amount & 0x3);
            st.hasLoopMode = true;
            break;
        case Gen_SampleID:
            st.sampleIndex = static_cast<uint16_t>(gen.amount);
            st.hasSample = true;
            break;
        case Gen_StartAddrsOffset:
            st.startOffset += static_cast<int16_t>(gen.amount);
            break;
        case Gen_EndAddrsOffset:
            st.endOffset += static_cast<int16_t>(gen.amount);
            break;
        case Gen_StartLoopAddrsOffset:
            st.loopStartOffset += static_cast<int16_t>(gen.amount);
            break;
        case Gen_EndLoopAddrsOffset:
            st.loopEndOffset += static_cast<int16_t>(gen.amount);
            break;
        case Gen_StartAddrsCoarseOffset:
            st.startCoarseOffset += static_cast<int16_t>(gen.amount);
            break;
        case Gen_EndAddrsCoarseOffset:
            st.endCoarseOffset += static_cast<int16_t>(gen.amount);
            break;
        case Gen_AttackVolEnv:
            st.attackVolEnv = static_cast<int16_t>(gen.amount);
            st.hasAttackVolEnv = true;
            break;
        case Gen_DecayVolEnv:
            st.decayVolEnv = static_cast<int16_t>(gen.amount);
            st.hasDecayVolEnv = true;
            break;
        case Gen_SustainVolEnv:
            st.sustainVolEnv = static_cast<int16_t>(gen.amount);
            st.hasSustainVolEnv = true;
            break;
        case Gen_ReleaseVolEnv:
            st.releaseVolEnv = static_cast<int16_t>(gen.amount);
            st.hasReleaseVolEnv = true;
            break;
        case Gen_HoldVolEnv:
            st.holdVolEnv = static_cast<int16_t>(gen.amount);
            st.hasHoldVolEnv = true;
            break;
        case Gen_KeynumToVolEnvHold:
            st.keyToHold = static_cast<int16_t>(gen.amount);
            st.hasKeyToHold = true;
            break;
        case Gen_KeynumToVolEnvDecay:
            st.keyToDecay = static_cast<int16_t>(gen.amount);
            st.hasKeyToDecay = true;
            break;
        case Gen_DelayVolEnv:
            st.delayVolEnv = static_cast<int16_t>(gen.amount);
            st.hasDelayVolEnv = true;
            break;
        case Gen_InitialAttenuation:
            st.initialAttenuation = static_cast<int16_t>(gen.amount);
            st.hasInitialAttenuation = true;
            break;
        case Gen_InitialFilterFc:
            st.initialFilterFc = static_cast<int16_t>(gen.amount);
            st.hasInitialFilterFc = true;
            break;
        case Gen_InitialFilterQ:
            st.initialFilterQ = static_cast<int16_t>(gen.amount);
            st.hasInitialFilterQ = true;
            break;
        case Gen_Pan:
            st.pan = static_cast<int16_t>(gen.amount);
            st.hasPan = true;
            break;
        case Gen_ReverbEffectsSend:
            st.reverbSend = static_cast<int16_t>(gen.amount);
            st.hasReverbSend = true;
            break;
        case Gen_ChorusEffectsSend:
            st.chorusSend = static_cast<int16_t>(gen.amount);
            st.hasChorusSend = true;
            break;
        case Gen_ModLfoToPitch:
            st.modLfoToPitch = static_cast<int16_t>(gen.amount);
            st.hasModLfoToPitch = true;
            break;
        case Gen_VibLfoToPitch:
            st.vibLfoToPitch = static_cast<int16_t>(gen.amount);
            st.hasVibLfoToPitch = true;
            break;
        case Gen_DelayVibLFO:
            st.delayVibLfo = static_cast<int16_t>(gen.amount);
            st.hasDelayVibLfo = true;
            break;
        case Gen_FreqVibLFO:
            st.freqVibLfo = static_cast<int16_t>(gen.amount);
            st.hasFreqVibLfo = true;
            break;
        case Gen_ModEnvToPitch:
            st.modEnvToPitch = static_cast<int16_t>(gen.amount);
            st.hasModEnvToPitch = true;
            break;
        case Gen_ModLfoToFilterFc:
            st.modLfoToFilterFc = static_cast<int16_t>(gen.amount);
            st.hasModLfoToFilterFc = true;
            break;
        case Gen_ModEnvToFilterFc:
            st.modEnvToFilterFc = static_cast<int16_t>(gen.amount);
            st.hasModEnvToFilterFc = true;
            break;
        case Gen_ModLfoToVolume:
            st.modLfoToVolume = static_cast<int16_t>(gen.amount);
            st.hasModLfoToVolume = true;
            break;
        case Gen_ExclusiveClass:
            st.exclusiveClass = static_cast<int16_t>(gen.amount);
            st.hasExclusiveClass = true;
            break;
        default:
            break;
    }
}

// Filter movement adds up within the 12000 cents the format allows.
static int16_t AddFilterCents(int a, int b) {
    return static_cast<int16_t>((std::max)(-12000, (std::min)(12000, a + b)));
}

static void mergeZoneInto(ZoneGenState& dst, const ZoneGenState& src) {
    // SF2 ranges intersect; additive generators accumulate; overriding
    // generators use the later (more local) zone's value.
    dst.coarseTune = static_cast<int16_t>(dst.coarseTune + src.coarseTune);
    dst.fineTune = static_cast<int16_t>(dst.fineTune + src.fineTune);
    if (src.hasCoarseTune) dst.hasCoarseTune = true;
    if (src.hasFineTune) dst.hasFineTune = true;
    if (src.hasScaleTuning) {
        dst.keyTrack = static_cast<int16_t>(dst.keyTrack + src.keyTrack - 100);
        dst.hasScaleTuning = true;
    }
    if (src.hasRootKey) {
        dst.rootKey = src.rootKey;
        dst.hasRootKey = true;
    }
    if (src.hasSample) {
        dst.sampleIndex = src.sampleIndex;
        dst.hasSample = true;
    }
    if (src.hasKeyRange) {
        if (dst.hasKeyRange) {
            uint8_t lo = src.keyLo > dst.keyLo ? src.keyLo : dst.keyLo;
            uint8_t hi = src.keyHi < dst.keyHi ? src.keyHi : dst.keyHi;
            if (lo > hi) {
                // Preserve an empty intersection. Collapsing it to a
                // single key creates a region that does not exist in SF2.
                dst.keyLo = 1;
                dst.keyHi = 0;
            } else {
                dst.keyLo = lo;
                dst.keyHi = hi;
            }
        } else {
            dst.keyLo = src.keyLo;
            dst.keyHi = src.keyHi;
            dst.hasKeyRange = true;
        }
    }
    if (src.hasVelRange) {
        if (dst.hasVelRange) {
            uint8_t lo = src.velLo > dst.velLo ? src.velLo : dst.velLo;
            uint8_t hi = src.velHi < dst.velHi ? src.velHi : dst.velHi;
            if (lo > hi) {
                dst.velLo = 1;
                dst.velHi = 0;
            } else {
                dst.velLo = lo;
                dst.velHi = hi;
            }
        } else {
            dst.velLo = src.velLo;
            dst.velHi = src.velHi;
            dst.hasVelRange = true;
        }
    }
    if (src.hasLoopMode) {
        dst.loopMode = src.loopMode;
        dst.hasLoopMode = true;
    }
    if (src.hasAttackVolEnv) { dst.attackVolEnv = dst.hasAttackVolEnv ? dst.attackVolEnv + src.attackVolEnv : src.attackVolEnv; dst.hasAttackVolEnv = true; }
    if (src.hasDecayVolEnv) { dst.decayVolEnv = dst.hasDecayVolEnv ? dst.decayVolEnv + src.decayVolEnv : src.decayVolEnv; dst.hasDecayVolEnv = true; }
    if (src.hasSustainVolEnv) { dst.sustainVolEnv += src.sustainVolEnv; dst.hasSustainVolEnv = true; }
    if (src.hasReleaseVolEnv) { dst.releaseVolEnv = dst.hasReleaseVolEnv ? dst.releaseVolEnv + src.releaseVolEnv : src.releaseVolEnv; dst.hasReleaseVolEnv = true; }
    if (src.hasHoldVolEnv) { dst.holdVolEnv = dst.hasHoldVolEnv ? dst.holdVolEnv + src.holdVolEnv : src.holdVolEnv; dst.hasHoldVolEnv = true; }
    if (src.hasDelayVolEnv) { dst.delayVolEnv = dst.hasDelayVolEnv ? dst.delayVolEnv + src.delayVolEnv : src.delayVolEnv; dst.hasDelayVolEnv = true; }
    MergeModGens(dst, src, false);
    if (src.hasKeyToHold) { dst.keyToHold = static_cast<int16_t>(dst.keyToHold + src.keyToHold); dst.hasKeyToHold = true; }
    if (src.hasKeyToDecay) { dst.keyToDecay = static_cast<int16_t>(dst.keyToDecay + src.keyToDecay); dst.hasKeyToDecay = true; }
    if (src.hasInitialAttenuation) { dst.initialAttenuation = static_cast<int16_t>(dst.initialAttenuation + src.initialAttenuation); dst.hasInitialAttenuation = true; }
    if (src.hasInitialFilterFc) { dst.initialFilterFc = src.initialFilterFc; dst.hasInitialFilterFc = true; }
    if (src.hasInitialFilterQ) { dst.initialFilterQ = src.initialFilterQ; dst.hasInitialFilterQ = true; }
    if (src.hasPan) { dst.pan = static_cast<int16_t>(dst.pan + src.pan); dst.hasPan = true; }
    if (src.hasReverbSend) { dst.reverbSend = static_cast<int16_t>(dst.reverbSend + src.reverbSend); dst.hasReverbSend = true; }
    if (src.hasChorusSend) { dst.chorusSend = static_cast<int16_t>(dst.chorusSend + src.chorusSend); dst.hasChorusSend = true; }
    if (src.hasModLfoToPitch) { dst.modLfoToPitch = static_cast<int16_t>(dst.modLfoToPitch + src.modLfoToPitch); dst.hasModLfoToPitch = true; }
    if (src.hasVibLfoToPitch) { dst.vibLfoToPitch = static_cast<int16_t>(dst.vibLfoToPitch + src.vibLfoToPitch); dst.hasVibLfoToPitch = true; }
    if (src.hasDelayVibLfo) { dst.delayVibLfo = dst.hasDelayVibLfo ? dst.delayVibLfo + src.delayVibLfo : src.delayVibLfo; dst.hasDelayVibLfo = true; }
    if (src.hasFreqVibLfo) { dst.freqVibLfo = dst.hasFreqVibLfo ? dst.freqVibLfo + src.freqVibLfo : src.freqVibLfo; dst.hasFreqVibLfo = true; }
    if (src.hasModEnvToPitch) { dst.modEnvToPitch = static_cast<int16_t>(dst.modEnvToPitch + src.modEnvToPitch); dst.hasModEnvToPitch = true; }
    if (src.hasModLfoToFilterFc) { dst.modLfoToFilterFc = AddFilterCents(dst.modLfoToFilterFc, src.modLfoToFilterFc); dst.hasModLfoToFilterFc = true; }
    if (src.hasModEnvToFilterFc) { dst.modEnvToFilterFc = AddFilterCents(dst.modEnvToFilterFc, src.modEnvToFilterFc); dst.hasModEnvToFilterFc = true; }
    if (src.hasModLfoToVolume) { dst.modLfoToVolume = static_cast<int16_t>(dst.modLfoToVolume + src.modLfoToVolume); dst.hasModLfoToVolume = true; }
    if (src.hasExclusiveClass) { dst.exclusiveClass = src.exclusiveClass; dst.hasExclusiveClass = true; }
    dst.startOffset += src.startOffset;
    dst.endOffset += src.endOffset;
    dst.loopStartOffset += src.loopStartOffset;
    dst.loopEndOffset += src.loopEndOffset;
    dst.startCoarseOffset += src.startCoarseOffset;
    dst.endCoarseOffset += src.endCoarseOffset;
}

// Same-level resolution (SF2 2.04 9.4): a local zone's generator replaces the
// global zone's value for that generator; generators the local zone leaves
// unset keep the global (or default) value.
static void overlayZone(ZoneGenState& dst, const ZoneGenState& src) {
#define SVMS_OVERRIDE(field, flag) \
    if (src.flag) { dst.field = src.field; dst.flag = true; }
    if (src.hasKeyRange) { dst.keyLo = src.keyLo; dst.keyHi = src.keyHi; dst.hasKeyRange = true; }
    if (src.hasVelRange) { dst.velLo = src.velLo; dst.velHi = src.velHi; dst.hasVelRange = true; }
    SVMS_OVERRIDE(sampleIndex, hasSample)
    SVMS_OVERRIDE(rootKey, hasRootKey)
    SVMS_OVERRIDE(loopMode, hasLoopMode)
    SVMS_OVERRIDE(coarseTune, hasCoarseTune)
    SVMS_OVERRIDE(fineTune, hasFineTune)
    SVMS_OVERRIDE(keyTrack, hasScaleTuning)
    SVMS_OVERRIDE(initialAttenuation, hasInitialAttenuation)
    SVMS_OVERRIDE(attackVolEnv, hasAttackVolEnv)
    SVMS_OVERRIDE(decayVolEnv, hasDecayVolEnv)
    SVMS_OVERRIDE(sustainVolEnv, hasSustainVolEnv)
    SVMS_OVERRIDE(releaseVolEnv, hasReleaseVolEnv)
    SVMS_OVERRIDE(holdVolEnv, hasHoldVolEnv)
    SVMS_OVERRIDE(delayVolEnv, hasDelayVolEnv)
    MergeModGens(dst, src, false);
    SVMS_OVERRIDE(keyToHold, hasKeyToHold)
    SVMS_OVERRIDE(keyToDecay, hasKeyToDecay)
    SVMS_OVERRIDE(initialFilterFc, hasInitialFilterFc)
    SVMS_OVERRIDE(initialFilterQ, hasInitialFilterQ)
    SVMS_OVERRIDE(pan, hasPan)
    SVMS_OVERRIDE(reverbSend, hasReverbSend)
    SVMS_OVERRIDE(chorusSend, hasChorusSend)
    SVMS_OVERRIDE(modLfoToPitch, hasModLfoToPitch)
    SVMS_OVERRIDE(vibLfoToPitch, hasVibLfoToPitch)
    SVMS_OVERRIDE(delayVibLfo, hasDelayVibLfo)
    SVMS_OVERRIDE(freqVibLfo, hasFreqVibLfo)
    SVMS_OVERRIDE(modEnvToPitch, hasModEnvToPitch)
    SVMS_OVERRIDE(modLfoToFilterFc, hasModLfoToFilterFc)
    SVMS_OVERRIDE(modEnvToFilterFc, hasModEnvToFilterFc)
    SVMS_OVERRIDE(modLfoToVolume, hasModLfoToVolume)
    SVMS_OVERRIDE(exclusiveClass, hasExclusiveClass)
#undef SVMS_OVERRIDE
    // Address offsets carry no presence flag; global zones almost never set
    // them, so accumulating keeps the previous behavior for that rare case.
    dst.startOffset += src.startOffset;
    dst.endOffset += src.endOffset;
    dst.loopStartOffset += src.loopStartOffset;
    dst.loopEndOffset += src.loopEndOffset;
    dst.startCoarseOffset += src.startCoarseOffset;
    dst.endCoarseOffset += src.endCoarseOffset;
}

// Preset level onto instrument level (SF2 2.04 9.4): every preset generator
// is an offset added to the instrument's value, or to the generator default
// when the instrument leaves it unset (dst already holds that default).
// Ranges intersect. Sample, root key, sample modes, exclusive class and
// address offsets are instrument-only generators and are ignored here.
static void addPresetLevel(ZoneGenState& dst, const ZoneGenState& p) {
    if (p.hasKeyRange) {
        const uint8_t lo = (std::max)(dst.keyLo, p.keyLo);
        const uint8_t hi = (std::min)(dst.keyHi, p.keyHi);
        if (lo > hi) { dst.keyLo = 1; dst.keyHi = 0; } else { dst.keyLo = lo; dst.keyHi = hi; }
        dst.hasKeyRange = true;
    }
    if (p.hasVelRange) {
        const uint8_t lo = (std::max)(dst.velLo, p.velLo);
        const uint8_t hi = (std::min)(dst.velHi, p.velHi);
        if (lo > hi) { dst.velLo = 1; dst.velHi = 0; } else { dst.velLo = lo; dst.velHi = hi; }
        dst.hasVelRange = true;
    }
#define SVMS_ADD(field, flag) \
    if (p.flag) { dst.field = static_cast<decltype(dst.field)>(dst.field + p.field); dst.flag = true; }
    SVMS_ADD(coarseTune, hasCoarseTune)
    SVMS_ADD(fineTune, hasFineTune)
    SVMS_ADD(keyTrack, hasScaleTuning)
    SVMS_ADD(initialAttenuation, hasInitialAttenuation)
    SVMS_ADD(attackVolEnv, hasAttackVolEnv)
    SVMS_ADD(decayVolEnv, hasDecayVolEnv)
    SVMS_ADD(sustainVolEnv, hasSustainVolEnv)
    SVMS_ADD(releaseVolEnv, hasReleaseVolEnv)
    SVMS_ADD(holdVolEnv, hasHoldVolEnv)
    SVMS_ADD(delayVolEnv, hasDelayVolEnv)
    MergeModGens(dst, p, true);
    SVMS_ADD(keyToHold, hasKeyToHold)
    SVMS_ADD(keyToDecay, hasKeyToDecay)
    SVMS_ADD(initialFilterFc, hasInitialFilterFc)
    SVMS_ADD(initialFilterQ, hasInitialFilterQ)
    SVMS_ADD(pan, hasPan)
    SVMS_ADD(reverbSend, hasReverbSend)
    SVMS_ADD(chorusSend, hasChorusSend)
    SVMS_ADD(modLfoToPitch, hasModLfoToPitch)
    SVMS_ADD(vibLfoToPitch, hasVibLfoToPitch)
    SVMS_ADD(delayVibLfo, hasDelayVibLfo)
    SVMS_ADD(freqVibLfo, hasFreqVibLfo)
    SVMS_ADD(modEnvToPitch, hasModEnvToPitch)
    if (p.hasModLfoToFilterFc) { dst.modLfoToFilterFc = AddFilterCents(dst.modLfoToFilterFc, p.modLfoToFilterFc); dst.hasModLfoToFilterFc = true; }
    if (p.hasModEnvToFilterFc) { dst.modEnvToFilterFc = AddFilterCents(dst.modEnvToFilterFc, p.modEnvToFilterFc); dst.hasModEnvToFilterFc = true; }
    SVMS_ADD(modLfoToVolume, hasModLfoToVolume)
#undef SVMS_ADD
}

bool sf2_find_instrument(const SF2Data* data, uint32_t presetIndex,
                         uint8_t note, uint8_t velocity,
                         uint32_t* outInstrumentIndex, uint32_t* outSampleIndex) {
    if (presetIndex >= data->presetCount) return false;

    uint16_t zoneIdx = data->presets[presetIndex].zoneIndex;
    uint16_t zoneEnd = (presetIndex + 1 < data->presetCount)
                           ? data->presets[presetIndex + 1].zoneIndex
                           : static_cast<uint16_t>(data->presetZoneCount);

    for (uint16_t zi = zoneIdx; zi < zoneEnd; ++zi) {
        const SF2PresetZone& zone = data->presetZones[zi];
        uint16_t nextGenIdx = (static_cast<uint32_t>(zi) + 1u < data->presetZoneCount)
                                  ? data->presetZones[zi + 1].generatorIndex
                                  : static_cast<uint16_t>(data->pgenCount);

        if (zone.generatorIndex >= data->pgenCount || zone.generatorIndex == nextGenIdx)
            continue;

        uint16_t firstGenOper = data->generators[zone.generatorIndex].genOper;
        if (firstGenOper != Gen_Instrument)
            continue;

        uint32_t instIdx = data->generators[zone.generatorIndex].amount;
        if (instIdx >= data->instrumentCount) continue;

        uint16_t izoneIdx = data->instruments[instIdx].zoneIndex;
        uint16_t izoneEnd = (instIdx + 1 < data->instrumentCount)
                                ? data->instruments[instIdx + 1].zoneIndex
                                : static_cast<uint16_t>(data->instrumentZoneCount);

        ZoneGenState instGlobal;
        bool hasInstGlobal = false;

        for (uint16_t izi = izoneIdx; izi < izoneEnd; ++izi) {
            const SF2InstrumentZone& izone = data->instrumentZones[izi];
            uint16_t genIdx = izone.generatorIndex;
            uint16_t genNext = (static_cast<uint32_t>(izi) + 1u < data->instrumentZoneCount)
                                   ? data->instrumentZones[izi + 1].generatorIndex
                                   : static_cast<uint16_t>(data->generatorCount);

            if (genIdx >= data->generatorCount || genIdx == genNext)
                continue;

            ZoneGenState instZone;
            for (uint16_t g = genIdx; g < genNext; ++g) {
                applyGenSet(instZone, data->generators[g]);
            }

            if (!instZone.hasSample) {
                if (!hasInstGlobal) {
                    instGlobal = instZone;
                    hasInstGlobal = true;
                }
                continue;
            }

            ZoneGenState merged = hasInstGlobal ? instGlobal : ZoneGenState();
            for (uint16_t g = genIdx; g < genNext; ++g) {
                applyGenSet(merged, data->generators[g]);
            }

            if (!merged.hasSample || merged.sampleIndex >= data->sampleCount)
                continue;

            bool keyOk = (note >= merged.keyLo && note <= merged.keyHi);
            bool velOk = (velocity >= merged.velLo && velocity <= merged.velHi);

            if (keyOk && velOk) {
                *outInstrumentIndex = instIdx;
                *outSampleIndex = merged.sampleIndex;
                return true;
            }
        }
    }

    return false;
}


static ZoneGenState ParseZone(const SF2Data* data, uint16_t generatorIndex,
                              uint16_t generatorEnd) {
    ZoneGenState state;
    if (generatorIndex >= data->generatorCount) return state;
    if (generatorEnd > data->generatorCount) generatorEnd = static_cast<uint16_t>(data->generatorCount);
    for (uint16_t g = generatorIndex; g < generatorEnd; ++g)
        applyGenSet(state, data->generators[g]);
    return state;
}

static bool ZoneHasGenerator(const SF2Data* data, uint16_t generatorIndex,
                             uint16_t generatorEnd, uint16_t operation) {
    if (generatorIndex >= data->generatorCount) return false;
    generatorEnd = (std::min)(generatorEnd, static_cast<uint16_t>(data->generatorCount));
    for (uint16_t g = generatorIndex; g < generatorEnd; ++g)
        if (data->generators[g].genOper == operation) return true;
    return false;
}

static int16_t ClampEnvelopeTimecents(int32_t value) {
    if (value < -12000) value = -12000;
    if (value > 8000) value = 8000;
    return static_cast<int16_t>(value);
}

static int16_t ClampVolumeEnvelopeSustain(int32_t value) {
    if (value < 0) value = 0;
    if (value > 1440) value = 1440;
    return static_cast<int16_t>(value);
}

// Cutoff and attack modulators of the zone [begin, end) merged into `list`: one with the
// same sources, destination and transform replaces the earlier entry.
static void MergeZoneMods(const SF2Data* data, uint32_t begin, uint32_t end,
                                std::vector<SF2Modulator>& list) {
    if (end > data->modulatorCount) end = data->modulatorCount;
    for (uint32_t i = begin; i < end; ++i) {
        const SF2Modulator& m = data->modulators[i];
        if (m.destOper != Gen_InitialFilterFc && m.destOper != Gen_AttackVolEnv) continue;
        bool replaced = false;
        for (SF2Modulator& e : list) {
            if (e.destOper == m.destOper && e.srcOper == m.srcOper &&
                e.amtSrcOper == m.amtSrcOper && e.transformOper == m.transformOper) {
                e = m;
                replaced = true;
                break;
            }
        }
        if (!replaced) list.push_back(m);
    }
}

// Velocity, key number or no controller: known at note-on.
static bool IsNoteOnModSource(uint16_t src) {
    const uint16_t index = src & 0x7Fu;
    return (src & 0x80u) == 0u && (index == 0u || index == 2u || index == 3u);
}

static void AppendCompiledRegion(SF2Data* data, uint32_t presetIndex,
                                 const ZoneGenState& merged,
                                 const std::vector<SF2Modulator>& noteOnMods) {
    if (merged.sampleIndex >= data->sampleCount) return;
    if (data->regionCount >= SF2Data::kMaxCompiledRegions) {
        data->regionOverflow = true;
        return;
    }

    const SF2Sample& sample = data->samples[merged.sampleIndex];
    const uint32_t maxFrame = data->sampleDataFrames > 0 ? data->sampleDataFrames - 1 : 0;
    int64_t start = static_cast<int64_t>(sample.start) + merged.startOffset +
                    static_cast<int64_t>(merged.startCoarseOffset) * 32768;
    int64_t end = static_cast<int64_t>(sample.end) + merged.endOffset +
                  static_cast<int64_t>(merged.endCoarseOffset) * 32768;
    int64_t loopStart = static_cast<int64_t>(sample.loopStart) + merged.loopStartOffset;
    int64_t loopEnd = static_cast<int64_t>(sample.loopEnd) + merged.loopEndOffset;

    start = (std::max)(int64_t(0), start);
    end = (std::min)(static_cast<int64_t>(maxFrame), end);
    loopStart = (std::max)(start, loopStart);
    loopEnd = (std::min)(end, loopEnd);
    if (end <= start) return;
    if (loopEnd <= loopStart + 1) loopStart = loopEnd = 0;

    int8_t root = merged.rootKey;
    if (root < 0) root = (sample.originalPitch == 0 || sample.originalPitch == 255)
        ? 60 : static_cast<int8_t>(sample.originalPitch);

    SFSampleRegion& region = data->regions[data->regionCount++];
    std::memset(&region, 0, sizeof(region));
    region.sampleIndex = merged.sampleIndex;
    region.presetIndex = static_cast<uint16_t>(presetIndex);
    region.keyLo = merged.keyLo; region.keyHi = merged.keyHi;
    region.velLo = merged.velLo; region.velHi = merged.velHi;
    region.rootKey = root;
    region.loopMode = (loopEnd > loopStart + 1) ? merged.loopMode : 0;
    region.coarseTune = merged.coarseTune;
    region.fineTune = static_cast<int16_t>(merged.fineTune + sample.pitchCorrection);
    region.scaleTuning = merged.keyTrack;
    region.attackVolEnv = ClampEnvelopeTimecents(merged.attackVolEnv);
    region.decayVolEnv = ClampEnvelopeTimecents(merged.decayVolEnv);
    region.sustainVolEnv = ClampVolumeEnvelopeSustain(merged.sustainVolEnv);
    region.releaseVolEnv = ClampEnvelopeTimecents(merged.releaseVolEnv);
    region.holdVolEnv = ClampEnvelopeTimecents(merged.holdVolEnv);
    region.delayVolEnv = ClampEnvelopeTimecents(merged.delayVolEnv);
    std::memcpy(region.modGen, merged.modGen, sizeof(region.modGen));
    region.keyToHold = merged.keyToHold;
    region.keyToDecay = merged.keyToDecay;
    region.initialAttenuation = merged.initialAttenuation;
    region.startOffset = static_cast<int32_t>(start);
    region.endOffset = static_cast<int32_t>(end);
    region.loopStartOffset = static_cast<int32_t>(loopStart);
    region.loopEndOffset = static_cast<int32_t>(loopEnd);
    region.filterType =
        (merged.hasInitialFilterFc || merged.hasInitialFilterQ ||
         merged.hasModLfoToFilterFc || merged.hasModEnvToFilterFc)
            ? static_cast<uint8_t>(FilterType::LowPass2Pole)
            : static_cast<uint8_t>(FilterType::None);
    region.initialFilterFc = merged.initialFilterFc;
    region.initialFilterQ = merged.initialFilterQ;
    region.pan = merged.pan;
    region.reverbSend = merged.reverbSend;
    region.chorusSend = merged.chorusSend;
    region.modLfoToPitch = merged.modLfoToPitch;
    // SF2's built-in default modulator ("vibrato LFO → initial pitch",
    // ±50 cents driven by CC1/channel pressure) supplies the depth on
    // virtually every SoundFont; the vibLfoToPitch generator itself
    // defaults to zero and appears only when a font overrides it.
    region.vibLfoToPitch = merged.hasVibLfoToPitch
        ? merged.vibLfoToPitch : 50;
    region.delayVibLfo = ClampEnvelopeTimecents(merged.delayVibLfo);
    // A font counts from 8.176 Hz, the region from 1 Hz.
    region.freqVibLfo = static_cast<int16_t>((std::min)(32767, merged.freqVibLfo + 3638));
    region.modEnvToPitch = merged.modEnvToPitch;
    region.modLfoToFilterFc = merged.modLfoToFilterFc;
    region.modEnvToFilterFc = merged.modEnvToFilterFc;
    region.modLfoToVolume = merged.modLfoToVolume;
    region.exclusiveClass = merged.exclusiveClass;
    region.offByClass = merged.exclusiveClass;
    // Modulators that note-on fixes (velocity, key), two onto the cutoff and
    // one onto the attack; ones driven by controllers are not applied.
    std::memset(region.filterFcMods, 0, sizeof(region.filterFcMods));
    uint32_t mods = 0;
    for (const SF2Modulator& m : noteOnMods) {
        if (m.amount == 0 || m.transformOper != 0u ||
            !IsNoteOnModSource(m.srcOper) || !IsNoteOnModSource(m.amtSrcOper))
            continue;
        const SFFilterMod mod{m.srcOper, m.amtSrcOper, m.amount};
        if (m.destOper == Gen_AttackVolEnv) region.attackMod = mod;
        else if (mods < 2u) region.filterFcMods[mods++] = mod;
    }
    if (mods) region.filterType = static_cast<uint8_t>(FilterType::LowPass2Pole);
}

void sf2_build_regions(SF2Data* data) {
    // SFZ bypasses the SF2 bag/generator compiler but produces the identical
    // final region tables. Keep those direct compiled regions intact.
    if (data && data->isSfz) return;
    data->regionCount = 0;
    std::memset(data->presetRegionStart, 0, sizeof(data->presetRegionStart));
    std::memset(data->presetRegionCount, 0, sizeof(data->presetRegionCount));
    data->regionOverflow = false;

    for (uint32_t pi = 0; pi < data->presetCount; ++pi) {
        data->presetRegionStart[pi] = data->regionCount;
        if (data->presets[pi].preset == 0xFFFF) continue;
        const uint16_t pBegin = data->presets[pi].zoneIndex;
        const uint16_t pEnd = (pi + 1 < data->presetCount)
            ? data->presets[pi + 1].zoneIndex
            : static_cast<uint16_t>(data->presetZoneCount);
        ZoneGenState presetGlobal;
        std::vector<SF2Modulator> presetGlobalMods;
        std::vector<std::pair<uint16_t, ZoneGenState>> presetLocal;
        std::vector<uint16_t> presetLocalZone;
        // A zone's modulators run up to the next zone's first one.
        auto presetModEnd = [&](uint32_t zi) {
            return zi + 1u < data->presetZoneCount ? data->presetZones[zi + 1].modulatorIndex
                                                   : data->pmodCount;
        };
        auto instrumentModEnd = [&](uint32_t zi) {
            return zi + 1u < data->instrumentZoneCount ? data->instrumentZones[zi + 1].modulatorIndex
                                                       : data->modulatorCount;
        };

        for (uint16_t zi = pBegin; zi < pEnd; ++zi) {
            // The bag at pEnd belongs to the next preset (or the terminal
            // record), but its generator index is precisely the end of this
            // preset's last zone. Do not let that zone consume later pgen.
            const uint16_t next = (static_cast<uint32_t>(zi) + 1u < data->presetZoneCount)
                ? data->presetZones[zi + 1].generatorIndex
                : static_cast<uint16_t>(data->pgenCount);
            ZoneGenState zone = ParseZone(data, data->presetZones[zi].generatorIndex, next);
            if (!ZoneHasGenerator(data, data->presetZones[zi].generatorIndex, next, Gen_Instrument)) {
                mergeZoneInto(presetGlobal, zone);
                MergeZoneMods(data, data->presetZones[zi].modulatorIndex, presetModEnd(zi),
                                    presetGlobalMods);
            } else {
                uint32_t instrumentIndex = UINT32_MAX;
                for (uint16_t g = data->presetZones[zi].generatorIndex; g < next; ++g) {
                    if (data->generators[g].genOper == Gen_Instrument) {
                        instrumentIndex = data->generators[g].amount;
                        break;
                    }
                }
                if (instrumentIndex != UINT32_MAX) {
                    presetLocal.emplace_back(static_cast<uint16_t>(instrumentIndex), zone);
                    presetLocalZone.push_back(zi);
                }
            }
        }

        for (size_t pz = 0; pz < presetLocal.size(); ++pz) {
            const auto& presetZone = presetLocal[pz];
            const uint32_t instrumentIndex = presetZone.first;
            std::vector<SF2Modulator> presetMods = presetGlobalMods;
            MergeZoneMods(data, data->presetZones[presetLocalZone[pz]].modulatorIndex,
                                presetModEnd(presetLocalZone[pz]), presetMods);
            if (instrumentIndex >= data->instrumentCount) continue;
            const uint16_t iBegin = data->instruments[instrumentIndex].zoneIndex;
            const uint16_t iEnd = (instrumentIndex + 1 < data->instrumentCount)
                ? data->instruments[instrumentIndex + 1].zoneIndex
                : static_cast<uint16_t>(data->instrumentZoneCount);
            ZoneGenState instrumentGlobal;
            std::vector<SF2Modulator> instrumentGlobalMods;

            for (uint16_t izi = iBegin; izi < iEnd; ++izi) {
                // As with pbag, the first bag of the next instrument is the
                // sentinel that terminates this instrument's final zone.
                const uint16_t next = (static_cast<uint32_t>(izi) + 1u < data->instrumentZoneCount)
                    ? data->instrumentZones[izi + 1].generatorIndex
                    : static_cast<uint16_t>(data->generatorCount);
                ZoneGenState zone = ParseZone(data, data->instrumentZones[izi].generatorIndex, next);
                if (!ZoneHasGenerator(data, data->instrumentZones[izi].generatorIndex, next, Gen_SampleID)) {
                    mergeZoneInto(instrumentGlobal, zone);
                    MergeZoneMods(data, data->instrumentZones[izi].modulatorIndex,
                                        instrumentModEnd(izi), instrumentGlobalMods);
                    continue;
                }
                // Resolve each level on its own (local overrides global),
                // then add the preset level onto the instrument level.
                ZoneGenState merged = instrumentGlobal;
                overlayZone(merged, zone);
                ZoneGenState presetLevel = presetGlobal;
                overlayZone(presetLevel, presetZone.second);
                addPresetLevel(merged, presetLevel);
                // Modulators: local replaces global per level, and the preset
                // level adds onto the instrument level.
                std::vector<SF2Modulator> mods = instrumentGlobalMods;
                MergeZoneMods(data, data->instrumentZones[izi].modulatorIndex,
                                    instrumentModEnd(izi), mods);
                for (const SF2Modulator& m : presetMods) {
                    bool added = false;
                    for (SF2Modulator& e : mods) {
                        if (e.destOper == m.destOper && e.srcOper == m.srcOper &&
                            e.amtSrcOper == m.amtSrcOper && e.transformOper == m.transformOper) {
                            e.amount = static_cast<int16_t>((std::max)(-32768, (std::min)(32767, e.amount + m.amount)));
                            added = true;
                            break;
                        }
                    }
                    if (!added) mods.push_back(m);
                }
                if (merged.keyLo <= merged.keyHi && merged.velLo <= merged.velHi)
                    AppendCompiledRegion(data, pi, merged, mods);
            }
        }
        data->presetRegionCount[pi] =
            data->regionCount - data->presetRegionStart[pi];
    }

    /* Legacy compiler retained below for reference during migration. */
#if 0
    for (uint32_t pi = 0; pi < data->presetCount; ++pi) {
        if (data->presets[pi].preset == 0xFFFF) continue;

        uint16_t zoneIdx = data->presets[pi].zoneIndex;
        uint16_t zoneEnd = (pi + 1 < data->presetCount)
            ? data->presets[pi + 1].zoneIndex
            : static_cast<uint16_t>(data->presetZoneCount);

        for (uint16_t zi = zoneIdx; zi < zoneEnd; ++zi) {
            uint16_t genIdx = data->presetZones[zi].generatorIndex;
            uint16_t genNext = (zi + 1 < zoneEnd)
                ? data->presetZones[zi + 1].generatorIndex
                : static_cast<uint16_t>(data->pgenCount);

            if (genIdx >= data->pgenCount) continue;

            uint32_t instIdx = 0xFFFFFFFF;
            for (uint16_t g = genIdx; g < genNext && g < data->pgenCount; ++g) {
                if (data->generators[g].genOper == Gen_Instrument) {
                    instIdx = data->generators[g].amount;
                    break;
                }
            }
            if (instIdx >= data->instrumentCount) continue;

            uint16_t izoneIdx = data->instruments[instIdx].zoneIndex;
            uint16_t izoneEnd = (instIdx + 1 < data->instrumentCount)
                ? data->instruments[instIdx + 1].zoneIndex
                : static_cast<uint16_t>(data->instrumentZoneCount);

            ZoneGenState instGlobal;
            bool hasInstGlobal = false;

            for (uint16_t izi = izoneIdx; izi < izoneEnd; ++izi) {
                uint16_t genIdxI = data->instrumentZones[izi].generatorIndex;
                uint16_t genNextI = (izi + 1 < izoneEnd)
                    ? data->instrumentZones[izi + 1].generatorIndex
                    : static_cast<uint16_t>(data->generatorCount);

                if (genIdxI >= data->generatorCount) continue;

                ZoneGenState instZone;
                for (uint16_t g = genIdxI; g < genNextI && g < data->generatorCount; ++g) {
                    applyGenSet(instZone, data->generators[g]);
                }

                if (!instZone.hasSample) {
                    if (!hasInstGlobal) {
                        instGlobal = instZone;
                        hasInstGlobal = true;
                    }
                    continue;
                }

                ZoneGenState merged = hasInstGlobal ? instGlobal : ZoneGenState();
                for (uint16_t g = genIdxI; g < genNextI && g < data->generatorCount; ++g) {
                    applyGenSet(merged, data->generators[g]);
                }

                for (uint16_t g = genIdx; g < genNext && g < data->pgenCount; ++g) {
                    if (data->generators[g].genOper != Gen_Instrument) {
                        if (data->generators[g].genOper == Gen_KeyRange) {
                            uint8_t pLo = static_cast<uint8_t>(data->generators[g].amount & 0xFF);
                            uint8_t pHi = static_cast<uint8_t>((data->generators[g].amount >> 8) & 0xFF);
                            uint8_t iLo = merged.keyLo > pLo ? merged.keyLo : pLo;
                            uint8_t iHi = merged.keyHi < pHi ? merged.keyHi : pHi;
                            if (iLo <= iHi) { merged.keyLo = iLo; merged.keyHi = iHi; merged.hasKeyRange = true; }
                        } else if (data->generators[g].genOper == Gen_VelRange) {
                            uint8_t pLo = static_cast<uint8_t>(data->generators[g].amount & 0xFF);
                            uint8_t pHi = static_cast<uint8_t>((data->generators[g].amount >> 8) & 0xFF);
                            uint8_t iLo = merged.velLo > pLo ? merged.velLo : pLo;
                            uint8_t iHi = merged.velHi < pHi ? merged.velHi : pHi;
                            if (iLo <= iHi) { merged.velLo = iLo; merged.velHi = iHi; merged.hasVelRange = true; }
                        } else {
                            applyGenSet(merged, data->generators[g]);
                        }
                    }
                }

                if (!merged.hasSample || merged.sampleIndex >= data->sampleCount)
                    continue;
                if (data->regionCount >= 4096) break;

                const SF2Sample& samp = data->samples[merged.sampleIndex];
                uint32_t maxFrame = data->sampleDataFrames > 0
                    ? data->sampleDataFrames - 1 : 0;

                int64_t sStart = (int64_t)samp.start + merged.startOffset
                    + (int64_t)merged.startCoarseOffset * 32768LL;
                int64_t sEnd = (int64_t)samp.end + merged.endOffset
                    + (int64_t)merged.endCoarseOffset * 32768LL;
                int64_t sLoopStart = (int64_t)samp.loopStart + merged.loopStartOffset;
                int64_t sLoopEnd = (int64_t)samp.loopEnd + merged.loopEndOffset;

                if (sStart < 0) sStart = 0;
                if (sEnd <= sStart) continue;
                if (sEnd > (int64_t)maxFrame) sEnd = maxFrame;
                if (sLoopStart < sStart) sLoopStart = sStart;
                if (sLoopEnd > sEnd) sLoopEnd = sEnd;
                if (sLoopEnd <= sLoopStart + 1)
                    merged.loopMode = 0;

                int8_t effectiveRootKey = merged.rootKey;
                if (effectiveRootKey == -1) {
                    if (samp.originalPitch == 255 || samp.originalPitch == 0)
                        effectiveRootKey = 60;
                    else
                        effectiveRootKey = static_cast<int8_t>(samp.originalPitch);
                }

                SFSampleRegion& r = data->regions[data->regionCount++];
                r.sampleIndex = merged.sampleIndex;
                r.presetIndex = static_cast<uint16_t>(pi);
                r.keyLo = merged.keyLo;
                r.keyHi = merged.keyHi;
                r.velLo = merged.velLo;
                r.velHi = merged.velHi;
                r.rootKey = effectiveRootKey;
                r.loopMode = merged.loopMode;
                r.coarseTune = merged.coarseTune;
                r.fineTune = static_cast<int16_t>(merged.fineTune + samp.pitchCorrection);
                r.scaleTuning = merged.keyTrack;
                r.attackVolEnv = ClampEnvelopeTimecents(merged.attackVolEnv);
                r.decayVolEnv = ClampEnvelopeTimecents(merged.decayVolEnv);
                r.sustainVolEnv = ClampVolumeEnvelopeSustain(merged.sustainVolEnv);
                r.releaseVolEnv = ClampEnvelopeTimecents(merged.releaseVolEnv);
                r.holdVolEnv = ClampEnvelopeTimecents(merged.holdVolEnv);
                r.delayVolEnv = ClampEnvelopeTimecents(merged.delayVolEnv);
                r.initialAttenuation = merged.initialAttenuation;
                r.startOffset = static_cast<int32_t>(sStart);
                r.endOffset = static_cast<int32_t>(sEnd);
                r.loopStartOffset = static_cast<int32_t>(sLoopStart);
                r.loopEndOffset = static_cast<int32_t>(sLoopEnd);
                r.startCoarseOffset = 0;
                r.endCoarseOffset = 0;
            }
        }
    }

#endif
    char dbg[128];
    sprintf(dbg, "[SVMS-SF2] build_regions: %u regions from %u presets\n",
            data->regionCount, data->presetCount);
    OutputDebugStringA(dbg);
    if (data->regionOverflow)
        OutputDebugStringA("[SVMS-SF2] ERROR: compiled region capacity exceeded; SoundFont rejected partially\n");

    // No region fallback: a preset that has no region for a key/velocity stays silent
    // (BASSMIDI behaviour) instead of borrowing the widest preset (usually a piano).
    data->fallbackPresetIndex = UINT16_MAX;

    for (uint32_t ri = 0; ri < data->regionCount && ri < 20; ++ri) {
        const SFSampleRegion& r = data->regions[ri];
        sprintf(dbg, "[SVMS-SF2]   region[%u] preset=%u key=%u-%u vel=%u-%u root=%d coarse=%d fine=%d scale=%d loop=%u sampIdx=%u\n",
                ri, r.presetIndex, r.keyLo, r.keyHi, r.velLo, r.velHi,
                r.rootKey, r.coarseTune, r.fineTune, r.scaleTuning,
                r.loopMode, r.sampleIndex);
        OutputDebugStringA(dbg);
    }
}

uint32_t sf2_find_regions(const SF2Data* data, uint32_t presetIndex,
                          uint8_t note, uint8_t velocity,
                          const SFSampleRegion** outRegions,
                          uint32_t outCapacity) {
    if (!data || !outRegions || presetIndex >= data->presetCount) return 0;
    uint32_t count = 0;
    const uint32_t begin = data->presetRegionStart[presetIndex];
    const uint32_t end = begin + data->presetRegionCount[presetIndex];
    if (begin > data->regionCount || end > data->regionCount) return 0;
    if (note > 127u) {
        uint8_t highest = 0;
        for (uint32_t i = begin; i < end; ++i)
            highest = (std::max)(highest, data->regions[i].keyHi);
        if (note > highest) note = highest;
    }
    for (uint32_t i = begin; i < end; ++i) {
        const SFSampleRegion& region = data->regions[i];
        if (note < region.keyLo || note > region.keyHi ||
            velocity < region.velLo || velocity > region.velHi) continue;
        if (count < outCapacity) outRegions[count] = &region;
        ++count;
    }
    return count;
}

bool sf2_validate_region(const SF2Data* data, const SFSampleRegion* region) {
    if (!data || !region ||
        region->sampleIndex >= data->sampleCount || data->sampleDataFrames < 2)
        return false;

    const int64_t start = region->startOffset;
    const int64_t end = region->endOffset;
    const int64_t loopStart = region->loopStartOffset;
    const int64_t loopEnd = region->loopEndOffset;
    const int64_t frames = data->sampleDataFrames;

    if (start < 0 || end <= start || end >= frames) return false;
    if (region->loopMode != 0 &&
        (loopStart < start || loopEnd <= loopStart + 1 || loopEnd > end))
        return false;
    return true;
}

float sf2_region_initial_peak(const SF2Data* data, const SFSampleRegion* region,
                              uint32_t windowFrames) {
    if (!sf2_validate_region(data, region) || !data->sampleData ||
        windowFrames == 0) return 0.0f;
    const uint32_t start = static_cast<uint32_t>(region->startOffset);
    const uint32_t end = static_cast<uint32_t>(region->endOffset);
    const uint32_t count = (std::min)(windowFrames, end - start);
    int32_t peak = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t value = data->sampleData[start + i];
        const int32_t magnitude = value < 0 ? -value : value;
        if (magnitude > peak) peak = magnitude;
    }
    return static_cast<float>(peak) / 32768.0f;
}

} // namespace svms
