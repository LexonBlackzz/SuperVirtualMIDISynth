#ifndef SVMS_CONFIGURATOR_CONFIGDOCUMENT_H
#define SVMS_CONFIGURATOR_CONFIGDOCUMENT_H

#include <array>
#include <string>
#include <vector>
#include <cmath>
#include <nlohmann/json.hpp>

#include "synth/Config.h"

namespace svms::cfg {

struct SoundFontRouteValue {
    uint32_t soundFontIndex = 0u;
    uint32_t targetBank = 0u;
    int32_t targetPreset = -1;
    uint32_t sourceBank = 0u;
    int32_t sourcePreset = -1;
    bool percussion = false;

    bool operator==(const SoundFontRouteValue& other) const {
        return soundFontIndex == other.soundFontIndex &&
               targetBank == other.targetBank &&
               targetPreset == other.targetPreset &&
               sourceBank == other.sourceBank &&
               sourcePreset == other.sourcePreset &&
               percussion == other.percussion;
    }
};

struct StageFurnitureValue {
    uint8_t kind = 0;   // render/StageSolver.h FurnitureKind
    float x = 0.0f, y = 0.0f;
    bool rotated = false;
    bool operator==(const StageFurnitureValue& o) const {
        return kind == o.kind && x == o.x && y == o.y && rotated == o.rotated;
    }
};

struct ConfigValues {
    uint32_t sampleRate = 44100;
    uint32_t bufferFrames = 2048;
    bool monoDownmix = false;
    bool largeBlocks = false;
    bool microsoftSynth = false;
    uint32_t maxVoices = 1024;
    uint32_t voiceMemoryBudgetMB = 0;
    uint32_t renderThreads = 0;
    float masterVolume = 1.0f;
    float velocityCurve = 1.0f;
    float velocityFloor = 0.0f;
    uint32_t velocityIgnoreBelow = 0;

    bool limiterEnabled = true;
    uint32_t limiterAlgorithm = 0; // 0 = Classic, 1 = Adaptive
    float limiterThreshold = 0.95f;
    float limiterLookaheadMs = 3.0f;
    float limiterAttackMs = 0.5f;
    float limiterReleaseMs = 100.0f;

    // Opt-in per-MIDI-channel limiter (purely post-render; off = identical).
    bool channelLimiterEnabled = false;
    float channelLimiterThreshold = 0.5011872336272722f;  // -6 dBFS
    float channelLimiterReleaseMs = 150.0f;

    // 3D stage (applied at engine start; surfaces and furniture stay in the file).
    bool stageEnabled = false;
    // 0 = the 16 channels, 1 = the finished mix through two speakers. [0..2] is the left speaker's x, y, z in the
    // room, [3..5] the right one's; [6] is a level trim in dB and [7] the room send in percent (35 neutral).
    uint32_t stageMode = 0u;
    bool stageSpeakerDirectivity = true;
    std::array<float, 8> stageSpeaker = {10.75f, 26.17f, 1.2f, 13.25f, 26.17f, 1.2f, 0.0f, 35.0f};
    bool stageKeepReverb = false;
    uint32_t stageRays = 40000u;
    float stageTailTrim = 1.0f;
    std::array<float, 3> stageRoom = {24.0f, 36.0f, 14.0f};
    std::array<float, 3> stageListener = {12.0f, 24.0f, 1.2f};
    std::array<std::array<float, 3>, 16> stageChannel{};
    float stageYaw = 0.0f;
    bool stageAir = true;
    bool stageEar = true;
    std::array<uint8_t, 6> stageSurface = {6, 0, 3, 3, 3, 7};
    std::array<bool, 16> stageChannelOn{};
    // Per channel: width (percent, drawn only), level trim (dB) and room send (percent, 35 neutral).
    std::array<std::array<float, 3>, 16> stageChannelMix{};
    std::vector<StageFurnitureValue> stageFurniture;
    // An imported OBJ model replaces the box (empty path = no model). Materials are per group of
    // the file, 255 meaning the guess from the group's name.
    std::string stageMeshPath;
    bool stageMeshUpY = true;
    float stageMeshScale = 1.0f;
    std::array<uint8_t, 24> stageMeshMaterial{};

    bool enableReverb = false;
    float reverbMix = 0.25f;
    float reverbRoomSize = 0.60f;
    float reverbDecay = 0.50f;
    float reverbDamping = 0.35f;
    float reverbWidth = 1.0f;
    float reverbDiffusion = 0.70f;
    float reverbPreDelayMs = 12.0f;
    float reverbEarlyLevel = 0.35f;
    float reverbLateLevel = 0.85f;
    float reverbModDepth = 0.30f;
    float reverbModRate = 0.35f;
    float reverbLowCutHz = 70.0f;
    float reverbHighCutHz = 16000.0f;
    // 0 = Coherent (off), 1 = Analytic, 2 = Sweep, 3 = Diffuse
    uint32_t phaseRotationMode = 0u;
    uint32_t tuningEdo = 12u;

    uint32_t eventRingCapacity = 2097152;
    // Same-key note-on coalescing spawn interval. 1 = disabled (default):
    // every note-on spawns. Values >= 2 are rounded down to a power of two.
    uint32_t noteOnCollapseThreshold = 1u;
    uint32_t highPriorityVelocity = 96;
    uint32_t shedStartPercent = 70;
    uint32_t maxEventsPerBlock = 2097152;
    float voiceRetireThreshold = 0.00177828f;
    // Opt-in per-key voice cap; 0 = off (no per-key limit).
    uint32_t perKeyVoiceCap = 0u;
    // Opt-in listening test: drop note-ons that would be the first steal victim.
    bool stealReject = false;
    // 0 off, 1 RT threads -> P-cores, 2 + workers -> E-cores.
    uint32_t threadAffinityMode = 0u;
    bool yieldToPlayer = true;
    uint32_t gpuApi = 0u;       // 0 off, 1 auto, 2 OpenGL, 3 Vulkan, 4 D3D11, 5 CUDA
    uint32_t gpuDevice = 0u;
    // Opt-in compiler-side CC collapse (superseded same-(channel,controller)).
    bool ccCollapse = false;
    bool bendCollapse = false;
    uint32_t minNoteMs = 0u;
    bool fastProducer = false;
    // Key-sharded engine (JSON-only for now): 0/1 = off.
    uint32_t shards = 1u;
    bool noteMerge = false;
    bool nestedNoteOff = false;
    bool noteOnReexcite = false;
    // Opt-in block-granular dispatch (events fire at block start).
    bool blockTiming = false;
    // Opt-in unbounded render (no recovery jump, no admission soft cap).
    bool unboundedRender = false;
    // Optional whole-voice ghost budget per block; 0 = unbounded.
    uint32_t ghostBudget = 0u;
    // Opt-in large-page backing for the biggest pools (needs restart).
    bool largePages = false;
    // Keep the engine (SoundFont, GPU) loaded after the last client closes.
    bool keepLoaded = false;
    // The synthesis core (synth.core; needs restart): v4, which has no fixed
    // voice ceiling, or the deprecated v3.
    bool v4Core = kDefaultV4Core;
    // Experimental: skip the steal-fade tail of voices stolen on their birth
    // frame and launch chains of such steals lazily (needs restart).
    bool dropZeroLifeVictims = false;
    bool keyMerge = false;
    bool halfRateTails = false;
    bool quarterRateTails = false;
    bool lowRateHeld = false;
    bool lowRateFiltered = true;
    bool shrunkSamples = false;
    bool stealCut = false;
    uint32_t lowRateMaxHz = 4000u;
    // Experimental: pick steal victims from a bounded sample of voices instead
    // of the quietest one (needs restart).
    bool sampledSteal = false;
    // Experimental: stage steal relaunches in launch records and defer the
    // victims' ghost copies to the render workers (needs restart).
    bool launchStaging = false;
    // Staged launches switch on by themselves for large pools (needs restart).
    bool launchStagingAuto = true;
    // Bulk block admission, percent of the voice limit per block (0 = off).
    uint32_t bulkAdmissionPercent = 0u;
    // Render-time cap, percent of each block (0 = off).
    uint32_t renderCapPercent = 0u;
    // Synth backend routing: 0 SVMS engine, 1 SVMS-API DLL, 2 KDMAPI DLL,
    // 3 WinMM device. Applied at driver init (restart).
    uint32_t apiBackend = 0u;
    std::wstring apiBackendDll;
    bool apiAllowNested = false;
    uint32_t apiWinMmDevice = 0u;
    int overflowMode = 0;
    bool correctnessMode = true;
    bool decimation = false;
    bool halfRate = false;
    bool decimationByLevel = true;
    bool fastChunkMath = false;
    bool leanVoices = true;
    uint32_t decimationCullBlocks = 5;

    bool diagnosticsEnabled = false;
    bool diagnosticsWindow = false;
    bool diagnosticsDebugOutput = false;

    bool midiInputEnabled = false;
    std::wstring midiInputDevice;

    std::wstring audioBackend = L"wasapi-shared";
    std::wstring audioDevice = L"default";
    uint32_t asioFirstChannel = 0;          // audio.asio_first_channel (0 = outputs 1/2)
    std::wstring linuxDevice = L"default";  // audio.linux_device (ALSA PCM, Linux driver only)
    std::wstring soundFontPath;
    std::vector<std::wstring> soundFontPaths;
    std::vector<SoundFontRouteValue> soundFontRoutes;
    // 0 = automatic, N = Nth stack entry answers that channel first.
    std::array<uint8_t, 16> soundFontChannels{};
};

struct ConfigValidation {
    bool valid = true;
    std::string warnings;

    void AddWarning(const char* field);
};

inline bool AlmostEquals(float a, float b, float eps = 1e-6f) {
    return std::fabs(a - b) <= eps;
}

bool ConfigValuesEqual(const ConfigValues& a, const ConfigValues& b);

class ConfigDocument {
public:
    ConfigDocument() = default;

    bool Load(const std::wstring& path);
    bool LoadDefaults();
    bool Save(const std::wstring& path);
    bool SaveAtomic(const std::wstring& path);
    bool ImportProfile(const std::wstring& path, std::string* error = nullptr);
    bool ExportProfile(const std::wstring& path, std::string* error = nullptr) const;

    bool IsDirty() const;
    void MarkDirty();
    void ClearDirty();
    void Revert();

    bool HasParseError() const { return !parseError_.empty(); }
    const std::string& ParseError() const { return parseError_; }
    const std::string& ConfigWarning() const { return configWarning_; }
    bool IsReadOnly() const { return readOnly_; }
    uint32_t LoadedSchemaVersion() const { return loadedSchemaVersion_; }

    std::wstring GetActivePath() const { return activePath_; }
    void SetActivePath(const std::wstring& path) { activePath_ = path; }

    ConfigValues& Working() { return working_; }
    const ConfigValues& Working() const { return working_; }
    const ConfigValues& Loaded() const { return loaded_; }

    static ConfigValues Defaults();

    ConfigValidation Validate() const;

private:
    void FromJson(const nlohmann::json& root);
    nlohmann::json ToJson() const;

    ConfigValues defaults_;
    ConfigValues loaded_;
    ConfigValues working_;
    nlohmann::json rawJson_;
    nlohmann::json loadedRawJson_;
    std::wstring activePath_;
    std::string parseError_;
    std::string configWarning_;
    bool dirty_ = false;
    bool readOnly_ = false;
    uint32_t loadedSchemaVersion_ = 0u;
};

} // namespace svms::cfg

#endif
