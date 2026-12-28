// Engine configuration: config.json load/validate/patch, SoundFont path
// resolution, and the legacy config.ini import.
//
// File map:
//   helpers            platform shims (paths, UTF-8, config mutex)
//   MakeDefaultJson    the JSON written on first run
//   ApplyJson          JSON -> EngineConfig, one block per section; invalid
//                      fields append to configWarning and keep their default
//   ApplyEnvironment   SVMS_* environment overrides, applied last
//   EngineConfig::     Default / Load / Validate
//   *V3ConfigJson      read and merge-patch the document (used by the
//                      Configurator and the native API)
//   Resolve*SoundFont  turn configured names into real files
//
// Load order: defaults, then config.json, then environment variables.

#include "synth/Config.h"
#include "render/Envelope.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#include <climits>
#include <cstdlib>
#include <cwchar>
#include <mutex>
#endif
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cwctype>
#if __has_include(<filesystem>)
#include <filesystem>
namespace svms_fs_ns = std::filesystem;
#else
// GCC 7 (the Ubuntu 18.04 floor): Filesystem TS; LexicallyNormal/AbsolutePath
// below cover what the TS lacks.
#include <experimental/filesystem>
namespace svms_fs_ns = std::experimental::filesystem;
#endif
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

#ifdef _WIN32
extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif

namespace svms {
namespace {

using json = nlohmann::json;
namespace fs = svms_fs_ns;

constexpr uint32_t kConfigSchemaVersion = 1;
constexpr wchar_t kConfigMutexName[] = L"Local\\SuperVirtualMIDISynth_Config_v1";
constexpr uint64_t kMaximumConfigDocumentBytes = 16u * 1024u * 1024u;

#ifndef _WIN32
// In-process only for now; Windows additionally serialises across processes
// with a named mutex. Note: add flock() on the config file if two SVMS
// processes ever write the same config concurrently on Linux.
class ScopedConfigMutex {
public:
    ScopedConfigMutex() : lock_(Mutex()) {}
    bool Locked() const noexcept { return true; }
private:
    static std::mutex& Mutex() { static std::mutex m; return m; }
    std::lock_guard<std::mutex> lock_;
};
#else
class ScopedConfigMutex {
public:
    ScopedConfigMutex() : handle_(CreateMutexW(nullptr, FALSE,
                                               kConfigMutexName)) {
        if (handle_) {
            const DWORD wait = WaitForSingleObject(handle_, INFINITE);
            locked_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        }
    }
    ~ScopedConfigMutex() {
        if (locked_) ReleaseMutex(handle_);
        if (handle_) CloseHandle(handle_);
    }
    bool Locked() const noexcept { return locked_; }

private:
    HANDLE handle_ = nullptr;
    bool locked_ = false;
};
#endif

// exists() that never throws (false on any filesystem error).
bool PathExists(const fs::path& path) noexcept {
    if (path.empty()) return false;
    std::error_code error;
    const bool exists = fs::exists(path, error);
    return !error && exists;
}

// path::lexically_relative is missing from GCC 7's Filesystem TS.
fs::path LexicallyRelative(const fs::path& path, const fs::path& base) {
#if __has_include(<filesystem>)
    return path.lexically_relative(base);
#else
    auto a = path.begin();
    auto b = base.begin();
    while (a != path.end() && b != base.end() && *a == *b) { ++a; ++b; }
    if (a == path.begin()) return {};  // no common root
    fs::path result;
    for (; b != base.end(); ++b) result /= "..";
    for (; a != path.end(); ++a) result /= *a;
    return result.empty() ? fs::path(".") : result;
#endif
}

#ifdef _WIN32
std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        result.data(), count, nullptr, nullptr);
    return result;
}

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), result.data(), count);
    return result;
}

#else
// wchar_t is UTF-32 on Linux; convert by hand (no locale dependence).
std::string WideToUtf8(const std::wstring& value) {
    std::string out;
    for (const wchar_t wc : value) {
        const uint32_t c = static_cast<uint32_t>(wc);
        if (c < 0x80u) {
            out += static_cast<char>(c);
        } else if (c < 0x800u) {
            out += static_cast<char>(0xC0u | (c >> 6));
            out += static_cast<char>(0x80u | (c & 0x3Fu));
        } else if (c < 0x10000u) {
            out += static_cast<char>(0xE0u | (c >> 12));
            out += static_cast<char>(0x80u | ((c >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (c & 0x3Fu));
        } else {
            out += static_cast<char>(0xF0u | (c >> 18));
            out += static_cast<char>(0x80u | ((c >> 12) & 0x3Fu));
            out += static_cast<char>(0x80u | ((c >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (c & 0x3Fu));
        }
    }
    return out;
}

std::wstring Utf8ToWide(const std::string& value) {
    std::wstring out;
    for (size_t i = 0; i < value.size();) {
        const unsigned char b = static_cast<unsigned char>(value[i]);
        uint32_t c;
        size_t extra;
        if (b < 0x80u) { c = b; extra = 0; }
        else if ((b & 0xE0u) == 0xC0u) { c = b & 0x1Fu; extra = 1; }
        else if ((b & 0xF0u) == 0xE0u) { c = b & 0x0Fu; extra = 2; }
        else if ((b & 0xF8u) == 0xF0u) { c = b & 0x07u; extra = 3; }
        else return {};  // invalid UTF-8, same as MB_ERR_INVALID_CHARS
        if (i + extra >= value.size() && extra != 0) return {};
        for (size_t k = 1; k <= extra; ++k) {
            const unsigned char t = static_cast<unsigned char>(value[i + k]);
            if ((t & 0xC0u) != 0x80u) return {};
            c = (c << 6) | (t & 0x3Fu);
        }
        out += static_cast<wchar_t>(c);
        i += extra + 1;
    }
    return out;
}

using DWORD = uint32_t;
// Linux paths are case-sensitive, so the "insensitive" compare is exact.
inline int _wcsicmp(const wchar_t* a, const wchar_t* b) { return std::wcscmp(a, b); }
#define _countof(a) (sizeof(a) / sizeof((a)[0]))

// Win32-shaped getenv: returns chars copied (no NUL), or the required size
// including the NUL when the buffer is too small, or 0 when unset.
DWORD GetEnvironmentVariableW(const wchar_t* name, wchar_t* buffer, DWORD capacity) {
    const char* raw = std::getenv(WideToUtf8(name).c_str());
    if (!raw) return 0;
    const std::wstring value = Utf8ToWide(raw);
    if (value.size() >= capacity) return static_cast<DWORD>(value.size() + 1);
    std::copy(value.begin(), value.end(), buffer);
    buffer[value.size()] = L'\0';
    return static_cast<DWORD>(value.size());
}
#endif

#ifdef _WIN32
std::wstring GetExecutableDirectory() {
    std::wstring path(32768, L'\0');
    DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                     static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return {};
    path.resize(length);
    return fs::path(path).parent_path().wstring();
}

#else
std::wstring GetExecutableDirectory() {
    char path[PATH_MAX] = {};
    const ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0) return {};
    return fs::path(std::string(path, static_cast<size_t>(length))).parent_path().wstring();
}
#endif

// Directory that relative SoundFont paths and local discovery are based on.
fs::path GetSoundFontSearchDirectory() {
    // Test-only override. Production always discovers beside winmm.dll.
    std::wstring testPath(32768, L'\0');
    const DWORD length = GetEnvironmentVariableW(
        L"SVMS_TEST_SOUNDFONT_DIRECTORY", testPath.data(),
        static_cast<DWORD>(testPath.size()));
    if (length > 0u && length < testPath.size()) {
        testPath.resize(length);
        return fs::path(testPath);
    }
    return fs::path(GetV3ModuleDirectory());
}

// True for an existing regular .sf2 or .sfz file.
bool IsSoundFontFile(const fs::path& path) {
    std::error_code error;
    if (!fs::is_regular_file(path, error) || error) return false;
    std::wstring extension = path.extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return extension == L".sf2" || extension == L".sfz";
}

// SoundFonts found beside the DLL (searching its subfolders), sorted by
// relative path, case-insensitively, so "the first one" is stable.
std::vector<fs::path> DiscoverLocalSoundFonts() {
    std::vector<fs::path> paths;
    std::error_code error;
    const fs::path directory = GetSoundFontSearchDirectory();
    fs::recursive_directory_iterator iterator(
        directory, fs::directory_options::skip_permission_denied, error);
    const fs::recursive_directory_iterator end;
    while (!error && iterator != end) {
        if (IsSoundFontFile(iterator->path())) paths.push_back(iterator->path());
        iterator.increment(error);
    }
    std::sort(paths.begin(), paths.end(), [&directory](const fs::path& left,
                                                       const fs::path& right) {
        std::wstring a = LexicallyRelative(left, directory).wstring();
        std::wstring b = LexicallyRelative(right, directory).wstring();
        std::transform(a.begin(), a.end(), a.begin(),
                       [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
        std::transform(b.begin(), b.end(), b.begin(),
                       [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
        if (a != b) return a < b;
        return LexicallyRelative(left, directory).wstring() <
               LexicallyRelative(right, directory).wstring();
    });
    return paths;
}

std::string Trim(std::string value) {
    auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    return value;
}

// Reads a legacy config.ini into key -> value (section headers ignored).
std::map<std::string, std::string> ReadLegacyIni(const fs::path& path) {
    std::map<std::string, std::string> values;
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        const size_t comment = line.find('#');
        if (comment != std::string::npos) line.resize(comment);
        const size_t equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::string key = Trim(line.substr(0, equals));
        std::string value = Trim(line.substr(equals + 1));
        if (!key.empty()) values[key] = value;
    }
    return values;
}

bool ParseBool(const std::string& text, bool fallback) {
    std::string lower = text;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower == "1" || lower == "true" || lower == "yes") return true;
    if (lower == "0" || lower == "false" || lower == "no") return false;
    return fallback;
}

template <typename T>
void ImportNumber(const std::map<std::string, std::string>& ini,
                  const char* key, json& destination) {
    auto it = ini.find(key);
    if (it == ini.end()) return;
    std::istringstream input(it->second);
    T value{};
    if (input >> value) destination = value;
}

json MakeStageJson(const StageConfig& s);

// The config.json document for `cfg`, written on first run.  Its sections and
// key names are what ApplyJson reads back.
json MakeDefaultJson(const EngineConfig& cfg) {
    const char* backend = cfg.audioBackend == AudioBackend::DirectSound
                            ? "directsound"
                            : cfg.audioBackend == AudioBackend::ASIO
                            ? "asio" : "wasapi-shared";
    const char* limiterAlgorithm = cfg.limiterAlgorithm == LimiterAlgorithm::Adaptive
                            ? "adaptive" : "classic";
    json soundFonts = json::array();
    if (!cfg.soundFontPaths.empty()) {
        for (const std::wstring& path : cfg.soundFontPaths)
            soundFonts.push_back(WideToUtf8(path));
    } else if (!cfg.soundFontPath.empty()) {
        soundFonts.push_back(WideToUtf8(cfg.soundFontPath));
    }
    json soundFontRoutes = json::array();
    for (const SoundFontRoute& route : cfg.soundFontRoutes) {
        soundFontRoutes.push_back({
            {"soundfont", route.soundFontIndex},
            {"bank", route.targetBank},
            {"preset", route.targetPreset},
            {"source_bank", route.sourceBank},
            {"source_preset", route.sourcePreset},
            {"percussion", route.percussion}
        });
    }
    json soundFontChannels = json::array();
    for (uint32_t i = 0u; i < 16u; ++i)
        soundFontChannels.push_back(cfg.soundFontChannels[i]);
    return json{
        {"schema_version", kConfigSchemaVersion},
        {"audio", {
            {"backend", backend},
            {"device", WideToUtf8(cfg.audioDevice)},
            {"sample_rate", cfg.sampleRate},
            {"buffer_frames", cfg.bufferFrames},
            {"asio_first_channel", cfg.asioFirstChannel},
            {"mono_downmix", cfg.monoDownmix},
            {"large_blocks", cfg.largeBlocks},
            {"microsoft_synth", cfg.microsoftSynth}
        }},
        {"synth", {
            {"soundfont", WideToUtf8(cfg.soundFontPath)},
            {"soundfonts", std::move(soundFonts)},
            {"soundfont_routes", std::move(soundFontRoutes)},
            {"soundfont_channels", std::move(soundFontChannels)},
            {"max_voices", cfg.maxVoices},
            {"voice_memory_budget_mb", cfg.voiceMemoryBudgetMB},
            {"large_pages", cfg.largePages},
            {"lean_voices", cfg.leanVoices},
            {"keep_loaded", cfg.keepLoaded},
            {"core", cfg.v4Core ? "v4" : "v3"},
            {"render_threads", cfg.renderThreads},
            {"shards", cfg.shards},
            {"thread_affinity_mode", cfg.threadAffinityMode},
            {"yield_to_player", cfg.yieldToPlayer},
            {"gpu_api", cfg.gpuApi},
            {"gpu_device", cfg.gpuDeviceIndex},
            {"block_timing", cfg.blockTimingMode},
            {"tuning_edo", cfg.tuningEdo},
            {"unbounded_render", cfg.unboundedRender},
            {"master_volume", cfg.masterVolume},
            {"velocity_curve", cfg.velocityCurve},
            {"velocity_floor", cfg.velocityFloor},
            {"velocity_ignore_below", cfg.velocityIgnoreBelow}
        }},
        {"events", {
            {"overflow_mode",
             cfg.eventOverflowMode == EventOverflowMode::PriorityVelocity
                 ? "priority" : "lossless"},
            {"cc_collapse", cfg.ccCollapse},
            {"bend_collapse", cfg.bendCollapse},
            {"min_note_ms", cfg.minNoteMs},
            {"fast_producer", cfg.fastProducer},
            {"note_merge", cfg.noteMerge},
            {"nested_note_off", cfg.nestedNoteOff},
            {"ring_capacity", cfg.eventRingCapacity},
            {"high_priority_velocity", cfg.highPriorityVelocity},
            {"shed_start_percent", cfg.shedStartPercent},
            {"max_events_per_block", cfg.maxEventsPerBlock}
        }},
        {"quality", {
            {"correctness_mode", cfg.correctnessMode},
            {"decimation", cfg.decimation},
            {"half_rate", cfg.halfRate},
            {"decimation_by_level", cfg.decimationByLevel},
            {"fast_chunk_math", cfg.fastChunkMath},
            {"decimation_cull_blocks", cfg.decimationCullBlocks},
            {"interpolation", "linear"},
            {"pan_law", "constant-power"},
            {"volume_curve", "gm"}
        }},
        {"limiter", {
            {"enabled", cfg.limiterEnabled},
            {"algorithm", limiterAlgorithm},
            {"threshold", cfg.limiterThreshold},
            {"lookahead_ms", cfg.limiterLookaheadMs},
            {"attack_ms", cfg.limiterAttackMs},
            {"release_ms", cfg.limiterReleaseMs}
        }},
        {"channel_limiter", {
            {"enabled", cfg.channelLimiterEnabled},
            {"threshold", cfg.channelLimiterThreshold},
            {"release_ms", cfg.channelLimiterReleaseMs}
        }},
        {"reverb", {
            {"enabled", cfg.enableReverb},

            {"mix", cfg.reverbMix},

            {"room_size", cfg.reverbRoomSize},
            {"decay", cfg.reverbDecay},
            {"damping", cfg.reverbDamping},
            {"width", cfg.reverbWidth},

            {"diffusion", cfg.reverbDiffusion},
            {"pre_delay_ms", cfg.reverbPreDelayMs},

            {"early_level", cfg.reverbEarlyLevel},
            {"late_level", cfg.reverbLateLevel},

            {"mod_depth", cfg.reverbModDepth},
            {"mod_rate", cfg.reverbModRate},

            {"low_cut_hz", cfg.reverbLowCutHz},
            {"high_cut_hz", cfg.reverbHighCutHz}
        }},
        {"phase_rotation", {
            {"mode", cfg.phaseRotationMode}
        }},
        {"stage", MakeStageJson(cfg.stage)},
        {"note_on_collapse", {
            {"threshold", cfg.noteOnCollapseThreshold},
            {"reexcite", cfg.noteOnReexcite}
        }},
        {"voices", {
            {"retire_threshold", cfg.voiceRetireThreshold},
            {"per_key_voice_cap", cfg.perKeyVoiceCap},
            {"steal_reject", cfg.stealReject},
            {"ghost_budget", cfg.ghostBudget},
            {"drop_zero_life_victims", cfg.dropZeroLifeVictims},
            {"key_merge", cfg.keyMerge},
            {"half_rate_tails", cfg.halfRateTails},
            {"quarter_rate_tails", cfg.quarterRateTails},
            {"low_rate_held", cfg.lowRateHeld},
            {"low_rate_filtered", cfg.lowRateFiltered},
            {"shrunk_samples", cfg.shrunkSamples},
            {"steal_cut", cfg.stealCut},
            {"low_rate_max_hz", cfg.lowRateMaxHz},
            {"launch_staging", cfg.launchStaging},
            {"launch_staging_auto", cfg.launchStagingAuto},
            {"bulk_admission_percent", cfg.bulkAdmissionPercent},
            {"render_cap_percent", cfg.renderCapPercent},
            {"steal_index", cfg.stealIndexBuckets ? 1 : 0},
            {"sampled_steal", cfg.sampledSteal}
        }},

        {"midi", {
            {"input_enabled", cfg.midiInputEnabled},
            {"input_device", WideToUtf8(cfg.midiInputDevice)}
        }},
        {"api", {
            {"backend", cfg.apiBackend},
            {"backend_dll", WideToUtf8(cfg.apiBackendDll)},
            {"allow_nested", cfg.apiAllowNested},
            {"winmm_device", cfg.apiWinMmDevice}
        }},
        {"diagnostics", {
            {"enabled", cfg.diagnosticsEnabled},
            {"window", cfg.diagnosticsWindow},
            {"debug_output", cfg.diagnosticsDebugOutput}
        }}
    };
}

// Copies the settings of an old config.ini into a new config document.
void ImportLegacyIni(json& root, const fs::path& path) {
    const auto ini = ReadLegacyIni(path);
    if (ini.empty()) return;

    ImportNumber<uint32_t>(ini, "sample_rate", root["audio"]["sample_rate"]);
    ImportNumber<uint32_t>(ini, "buffer_frames", root["audio"]["buffer_frames"]);
    ImportNumber<uint32_t>(ini, "max_voices", root["synth"]["max_voices"]);
    ImportNumber<float>(ini, "master_volume", root["synth"]["master_volume"]);
    ImportNumber<float>(ini, "velocity_curve", root["synth"]["velocity_curve"]);
    ImportNumber<float>(ini, "velocity_floor", root["synth"]["velocity_floor"]);
    ImportNumber<uint32_t>(ini, "velocity_ignore_below",
                           root["synth"]["velocity_ignore_below"]);

    auto importString = [&](const char* oldKey, json& target) {
        auto it = ini.find(oldKey);
        if (it != ini.end() && !it->second.empty()) target = it->second;
    };
    importString("audio_backend", root["audio"]["backend"]);
    auto source = ini.find("soundfont");
    if (source == ini.end() || source->second.empty()) source = ini.find("sound_source");
    if (source != ini.end() && !source->second.empty()) {
        root["synth"]["soundfont"] = source->second;
        root["synth"]["soundfonts"] = json::array({source->second});
    }

    auto correctness = ini.find("correctness_mode");
    if (correctness != ini.end())
        root["quality"]["correctness_mode"] = ParseBool(correctness->second, true);

    // Effects remain outside this stabilization tranche, but preserve every
    // recognized legacy effects/limiter setting in the migration document
    // so the one-time import is lossless and a later schema can promote it.
    static constexpr const char* preservedLegacyKeys[] = {
        "reverb_enable", "reverb_blur", "reverb_feedback", "reverb_mix",
        "reverb_tone", "reverb_width", "chorus_enable", "filter_enable",
        "limiter_enable", "limiter_release_ms", "limiter_threshold"
    };
    for (const char* key : preservedLegacyKeys) {
        auto value = ini.find(key);
        if (value != ini.end()) root["legacy_import"][key] = value->second;
    }
}

// Writes `root` next to `target` and swaps it in, so a crash never leaves a
// half-written config.json.  Returns false if any step fails.
bool AtomicWriteJson(const fs::path& target, const json& root) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) return false;

    fs::path temporary = target;
#ifdef _WIN32
    temporary += L".tmp." + std::to_wstring(GetCurrentProcessId());
#else
    temporary += L".tmp." + std::to_wstring(static_cast<unsigned long>(getpid()));
#endif
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) return false;
        output << root.dump(2) << '\n';
        output.flush();
        if (!output) return false;
    }

#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
#else
    std::error_code renameError;
    fs::rename(temporary, target, renameError);  // atomic replace on POSIX
    if (renameError) {
        fs::remove(temporary, renameError);
        return false;
    }
#endif
    return true;
}

// The old config.ini beside the DLL or the executable, or empty if none.
fs::path FindLegacyIni() {
    std::wstring testPath(32768, L'\0');
    DWORD testLength = GetEnvironmentVariableW(L"SVMS_TEST_LEGACY_INI",
        testPath.data(), static_cast<DWORD>(testPath.size()));
    if (testLength > 0 && testLength < testPath.size()) {
        testPath.resize(testLength);
        return fs::path(testPath);
    }
    const fs::path moduleIni = fs::path(GetV3ModuleDirectory()) / L"config.ini";
    if (fs::exists(moduleIni)) return moduleIni;
    const fs::path executableIni = fs::path(GetExecutableDirectory()) / L"config.ini";
    if (fs::exists(executableIni)) return executableIni;
    return {};
}

template <typename T>
bool ReadValue(const json& object, const char* key, T& destination,
               const T& minimum, const T& maximum) {
    auto it = object.find(key);
    if (it == object.end()) return true;
    try {
        T value = it->get<T>();
        if (value < minimum || value > maximum) return false;
        destination = value;
        return true;
    } catch (...) {
        return false;
    }
}

// Reads a boolean key into `destination`; false (value untouched) if absent
// or not a boolean.
bool ReadBool(const json& object, const char* key, bool& destination) {
    auto it = object.find(key);
    if (it == object.end()) return true;
    if (!it->is_boolean()) return false;
    destination = it->get<bool>();
    return true;
}

void AppendWarning(std::string& warning, const char* field) {
    if (!warning.empty()) warning += "; ";
    warning += "invalid config field: ";
    warning += field;
}

// ── 3D stage section ─────────────────────────────────────────────────────
json MakeStageJson(const StageConfig& s) {
    json surfaces = json::array();
    for (uint8_t m : s.surface) surfaces.push_back(m);
    json channels = json::array();
    for (int i = 0; i < 16; ++i)
        channels.push_back({{"x", s.channel[i][0]}, {"y", s.channel[i][1]},
                            {"z", s.channel[i][2]}, {"on", s.channelOn[i]},
                            {"width", s.channelWidth[i]}, {"level_db", s.channelLevelDb[i]},
                            {"send", s.channelSend[i]}});
    json meshMaterials = json::array();
    for (uint8_t m : s.meshMaterial) meshMaterials.push_back(m);
    json furniture = json::array();
    for (uint32_t i = 0; i < s.furnitureCount; ++i)
        furniture.push_back({{"kind", s.furniture[i].kind}, {"x", s.furniture[i].x},
                             {"y", s.furniture[i].y}, {"rotated", s.furniture[i].rotated}});
    return {{"mode", s.mode == 1u ? "speakers" : "channels"},
            {"speakers", {{"directivity", s.speakerDirectivity}, {"left", {{"x", s.speaker[0][0]}, {"y", s.speaker[0][1]}, {"z", s.speaker[0][2]}}},
                          {"right", {{"x", s.speaker[1][0]}, {"y", s.speaker[1][1]}, {"z", s.speaker[1][2]}}},
                          {"level_db", s.speakerLevelDb}, {"send", s.speakerSend}}},
            {"enabled", s.enabled}, {"keep_reverb", s.keepReverb},
            {"air_absorption", s.airAbsorption}, {"ear_model", s.earModel},
            {"rays", s.rays}, {"tail_trim", s.tailTrim},
            {"room", {{"width", s.roomWidth}, {"depth", s.roomDepth},
                      {"height", s.roomHeight}, {"surfaces", surfaces}}},
            {"listener", {{"x", s.listener[0]}, {"y", s.listener[1]},
                          {"z", s.listener[2]}, {"yaw", s.listenerYaw}}},
            {"channels", channels}, {"furniture", furniture},
            {"mesh", {{"path", s.meshPath}, {"up_y", s.meshUpY}, {"scale", s.meshScale},
                      {"materials", meshMaterials}}}};
}

void ApplyStageJson(const json& obj, StageConfig& s, std::string& warning) {
    if (auto it = obj.find("mode"); it != obj.end()) {
        if (it->is_string() && (it->get<std::string>() == "speakers" || it->get<std::string>() == "channels"))
            s.mode = it->get<std::string>() == "speakers" ? 1u : 0u;
        else AppendWarning(warning, "stage.mode");
    }
    if (auto it = obj.find("speakers"); it != obj.end() && it->is_object()) {
        if (!ReadBool(*it, "directivity", s.speakerDirectivity)) AppendWarning(warning, "stage.speakers.directivity");
        static const char* const kSide[2] = {"left", "right"};
        for (int side = 0; side < 2; ++side) {
            auto p = it->find(kSide[side]);
            if (p == it->end() || !p->is_object()) continue;
            if (!ReadValue(*p, "x", s.speaker[side][0], -50.0f, 250.0f)) AppendWarning(warning, "stage.speakers.x");
            if (!ReadValue(*p, "y", s.speaker[side][1], -50.0f, 250.0f)) AppendWarning(warning, "stage.speakers.y");
            if (!ReadValue(*p, "z", s.speaker[side][2], 0.0f, 100.0f)) AppendWarning(warning, "stage.speakers.z");
        }
        if (!ReadValue(*it, "level_db", s.speakerLevelDb, -24.0f, 12.0f)) AppendWarning(warning, "stage.speakers.level_db");
        if (!ReadValue(*it, "send", s.speakerSend, 0.0f, 100.0f)) AppendWarning(warning, "stage.speakers.send");
    }
    if (!ReadBool(obj, "enabled", s.enabled)) AppendWarning(warning, "stage.enabled");
    if (!ReadBool(obj, "keep_reverb", s.keepReverb)) AppendWarning(warning, "stage.keep_reverb");
    if (!ReadBool(obj, "air_absorption", s.airAbsorption)) AppendWarning(warning, "stage.air_absorption");
    if (!ReadBool(obj, "ear_model", s.earModel)) AppendWarning(warning, "stage.ear_model");
    if (!ReadValue(obj, "rays", s.rays, 8000u, 400000u)) AppendWarning(warning, "stage.rays");
    if (!ReadValue(obj, "tail_trim", s.tailTrim, 0.0f, 4.0f)) AppendWarning(warning, "stage.tail_trim");
    if (auto it = obj.find("room"); it != obj.end() && it->is_object()) {
        if (!ReadValue(*it, "width", s.roomWidth, 1.0f, 200.0f)) AppendWarning(warning, "stage.room.width");
        if (!ReadValue(*it, "depth", s.roomDepth, 1.0f, 200.0f)) AppendWarning(warning, "stage.room.depth");
        if (!ReadValue(*it, "height", s.roomHeight, 1.0f, 100.0f)) AppendWarning(warning, "stage.room.height");
        if (auto sf = it->find("surfaces"); sf != it->end() && sf->is_array() && sf->size() == 6) {
            for (size_t i = 0; i < 6; ++i) {
                const int m = (*sf)[i].is_number_integer() ? (*sf)[i].get<int>() : -1;
                if (m >= 0 && m < 12) s.surface[i] = static_cast<uint8_t>(m);
                else AppendWarning(warning, "stage.room.surfaces");
            }
        }
    }
    if (auto it = obj.find("listener"); it != obj.end() && it->is_object()) {
        if (!ReadValue(*it, "x", s.listener[0], -50.0f, 250.0f)) AppendWarning(warning, "stage.listener.x");
        if (!ReadValue(*it, "y", s.listener[1], -50.0f, 250.0f)) AppendWarning(warning, "stage.listener.y");
        if (!ReadValue(*it, "z", s.listener[2], 0.0f, 100.0f)) AppendWarning(warning, "stage.listener.z");
        if (!ReadValue(*it, "yaw", s.listenerYaw, -360.0f, 360.0f)) AppendWarning(warning, "stage.listener.yaw");
    }
    if (auto it = obj.find("channels"); it != obj.end() && it->is_array()) {
        for (size_t i = 0; i < it->size() && i < 16; ++i) {
            const json& c = (*it)[i];
            if (!c.is_object()) { AppendWarning(warning, "stage.channels"); continue; }
            if (!ReadValue(c, "x", s.channel[i][0], -50.0f, 250.0f)) AppendWarning(warning, "stage.channels.x");
            if (!ReadValue(c, "y", s.channel[i][1], -50.0f, 250.0f)) AppendWarning(warning, "stage.channels.y");
            if (!ReadValue(c, "z", s.channel[i][2], 0.0f, 100.0f)) AppendWarning(warning, "stage.channels.z");
            if (!ReadBool(c, "on", s.channelOn[i])) AppendWarning(warning, "stage.channels.on");
            if (!ReadValue(c, "width", s.channelWidth[i], 0.0f, 100.0f)) AppendWarning(warning, "stage.channels.width");
            if (!ReadValue(c, "level_db", s.channelLevelDb[i], -24.0f, 12.0f)) AppendWarning(warning, "stage.channels.level_db");
            if (!ReadValue(c, "send", s.channelSend[i], 0.0f, 100.0f)) AppendWarning(warning, "stage.channels.send");
        }
    }
    if (auto it = obj.find("mesh"); it != obj.end() && it->is_object()) {
        if (auto p = it->find("path"); p != it->end() && p->is_string()) s.meshPath = p->get<std::string>();
        if (!ReadBool(*it, "up_y", s.meshUpY)) AppendWarning(warning, "stage.mesh.up_y");
        if (!ReadValue(*it, "scale", s.meshScale, 0.001f, 1000.0f)) AppendWarning(warning, "stage.mesh.scale");
        if (auto mt = it->find("materials"); mt != it->end() && mt->is_array()) {
            for (size_t i = 0; i < mt->size() && i < 24; ++i)
                if ((*mt)[i].is_number_integer()) {
                    const int m = (*mt)[i].get<int>();
                    s.meshMaterial[i] = static_cast<uint8_t>(m >= 0 && m < 12 ? m : 255);
                }
        }
    }
    if (auto it = obj.find("furniture"); it != obj.end() && it->is_array()) {
        s.furnitureCount = 0;
        for (size_t i = 0; i < it->size() && s.furnitureCount < StageConfig::kMaxFurniture; ++i) {
            const json& f = (*it)[i];
            if (!f.is_object()) { AppendWarning(warning, "stage.furniture"); continue; }
            StageConfig::Furniture item;
            uint32_t kind = 0;
            const bool ok = ReadValue(f, "kind", kind, 0u, 12u) && ReadValue(f, "x", item.x, -50.0f, 250.0f) &&
                            ReadValue(f, "y", item.y, -50.0f, 250.0f) && ReadBool(f, "rotated", item.rotated);
            if (!ok) { AppendWarning(warning, "stage.furniture"); continue; }
            item.kind = static_cast<uint8_t>(kind);
            s.furniture[s.furnitureCount++] = item;
        }
    }
}

// Applies a config document onto `cfg`, section by section.  A missing key
// keeps the current value; a key of the wrong type or out of range is skipped
// and named in cfg.configWarning.
void ApplyJson(const json& root, EngineConfig& cfg) {
    if (auto it = root.find("audio"); it != root.end() && it->is_object()) {
        if (!ReadBool(*it, "mono_downmix", cfg.monoDownmix))
            AppendWarning(cfg.configWarning, "audio.mono_downmix");
        if (!ReadBool(*it, "large_blocks", cfg.largeBlocks))
            AppendWarning(cfg.configWarning, "audio.large_blocks");
        if (!ReadBool(*it, "microsoft_synth", cfg.microsoftSynth))
            AppendWarning(cfg.configWarning, "audio.microsoft_synth");
        auto device = it->find("device");
        if (device != it->end()) {
            if (device->is_string()) cfg.audioDevice = Utf8ToWide(device->get<std::string>());
            else AppendWarning(cfg.configWarning, "audio.device");
        }
        auto backend = it->find("backend");
        if (backend != it->end()) {
            if (!backend->is_string()) {
                AppendWarning(cfg.configWarning, "audio.backend");
            } else {
                const std::string value = backend->get<std::string>();
#if defined(SVMS_XP_COMPAT)
                if (value == "directsound")
                    cfg.audioBackend = AudioBackend::DirectSound;
                else
                    AppendWarning(cfg.configWarning, "audio.backend");
#else
                if (value == "wasapi-shared")
                    cfg.audioBackend = AudioBackend::WASAPIShared;
                else if (value == "asio")
                    cfg.audioBackend = AudioBackend::ASIO;
                else
                    AppendWarning(cfg.configWarning, "audio.backend");
#endif
            }
        }
        if (!ReadValue(*it, "sample_rate", cfg.sampleRate, 8000u, 384000u))
            AppendWarning(cfg.configWarning, "audio.sample_rate");
        // ASIO drivers go down to 1-frame buffers (FlexASIO); 8 is common.
        if (!ReadValue(*it, "buffer_frames", cfg.bufferFrames, 1u, 8192u))
            AppendWarning(cfg.configWarning, "audio.buffer_frames");
        if (!ReadValue(*it, "asio_first_channel", cfg.asioFirstChannel, 0u, 63u))
            AppendWarning(cfg.configWarning, "audio.asio_first_channel");
    }
    if (auto it = root.find("synth"); it != root.end() && it->is_object()) {
        // The v3 core is capped below (each shard pool <= kMaxPolyphony); the
        // v4 core takes any count the user sets.
        if (!ReadValue(*it, "max_voices", cfg.maxVoices, 1u, 0x7fffffffu))
            AppendWarning(cfg.configWarning, "synth.max_voices");
        if (auto co = it->find("core"); co != it->end()) {
            if (co->is_string() && (*co == "v3" || *co == "v4"))
                cfg.v4Core = *co == "v4";
            else
                AppendWarning(cfg.configWarning, "synth.core");
        }
        if (auto lp = it->find("large_pages"); lp != it->end()) {
            if (lp->is_boolean())
                cfg.largePages = lp->get<bool>();
            else
                AppendWarning(cfg.configWarning, "synth.large_pages");
        }
        if (auto kl = it->find("keep_loaded"); kl != it->end()) {
            if (kl->is_boolean())
                cfg.keepLoaded = kl->get<bool>();
            else
                AppendWarning(cfg.configWarning, "synth.keep_loaded");
        }
        if (!ReadBool(*it, "lean_voices", cfg.leanVoices))
            AppendWarning(cfg.configWarning, "synth.lean_voices");
        if (!ReadValue(*it, "voice_memory_budget_mb",
                       cfg.voiceMemoryBudgetMB, 0u, 65536u))
            AppendWarning(cfg.configWarning, "synth.voice_memory_budget_mb");
        if (!ReadValue(*it, "tuning_edo", cfg.tuningEdo, 12u, 31u) ||
            (cfg.tuningEdo != 12u && cfg.tuningEdo != 31u)) {
            cfg.tuningEdo = 12u;
            AppendWarning(cfg.configWarning, "synth.tuning_edo");
        }
        if (!ReadValue(*it, "shards", cfg.shards, 0u, 32u))
            AppendWarning(cfg.configWarning, "synth.shards");
        if (!ReadValue(*it, "render_threads", cfg.renderThreads, 0u, 64u))
            AppendWarning(cfg.configWarning, "synth.render_threads");
        if (!ReadValue(*it, "thread_affinity_mode", cfg.threadAffinityMode,
                       0u, 2u))
            AppendWarning(cfg.configWarning, "synth.thread_affinity_mode");
        if (!ReadBool(*it, "yield_to_player", cfg.yieldToPlayer))
            AppendWarning(cfg.configWarning, "synth.yield_to_player");
        if (!ReadValue(*it, "gpu_api", cfg.gpuApi, 0u, 5u))
            AppendWarning(cfg.configWarning, "synth.gpu_api");
        if (!ReadValue(*it, "gpu_device", cfg.gpuDeviceIndex, 0u, 15u))
            AppendWarning(cfg.configWarning, "synth.gpu_device");
        if (auto bt = it->find("block_timing"); bt != it->end()) {
            if (bt->is_boolean())
                cfg.blockTimingMode = bt->get<bool>();
            else
                AppendWarning(cfg.configWarning, "synth.block_timing");
        }
        if (auto ub = it->find("unbounded_render"); ub != it->end()) {
            if (ub->is_boolean())
                cfg.unboundedRender = ub->get<bool>();
            else
                AppendWarning(cfg.configWarning, "synth.unbounded_render");
        }
        if (!ReadValue(*it, "master_volume", cfg.masterVolume, 0.0f, 4.0f))
            AppendWarning(cfg.configWarning, "synth.master_volume");
        if (!ReadValue(*it, "velocity_curve", cfg.velocityCurve, 0.1f, 10.0f))
            AppendWarning(cfg.configWarning, "synth.velocity_curve");
        if (!ReadValue(*it, "velocity_floor", cfg.velocityFloor, 0.0f, 0.99f))
            AppendWarning(cfg.configWarning, "synth.velocity_floor");
        uint32_t threshold = cfg.velocityIgnoreBelow;
        if (!ReadValue(*it, "velocity_ignore_below", threshold, 0u, 127u))
            AppendWarning(cfg.configWarning, "synth.velocity_ignore_below");
        else cfg.velocityIgnoreBelow = static_cast<uint8_t>(threshold);
        auto sf = it->find("soundfont");
        if (sf != it->end()) {
            if (sf->is_string()) cfg.soundFontPath = Utf8ToWide(sf->get<std::string>());
            else AppendWarning(cfg.configWarning, "synth.soundfont");
        }
        auto stack = it->find("soundfonts");
        if (stack != it->end()) {
            if (!stack->is_array()) {
                AppendWarning(cfg.configWarning, "synth.soundfonts");
            } else {
                cfg.soundFontPaths.clear();
                for (const auto& value : *stack) {
                    if (cfg.soundFontPaths.size() >= kMaxSoundFontStackEntries)
                        break;
                    if (!value.is_string()) {
                        AppendWarning(cfg.configWarning, "synth.soundfonts[]");
                        continue;
                    }
                    const std::wstring path = Utf8ToWide(value.get<std::string>());
                    if (!path.empty()) cfg.soundFontPaths.push_back(path);
                }
            }
        }
        if (cfg.soundFontPaths.empty() && !cfg.soundFontPath.empty())
            cfg.soundFontPaths.push_back(cfg.soundFontPath);
        if (!cfg.soundFontPaths.empty())
            cfg.soundFontPath = cfg.soundFontPaths.front();

        if (auto channels = it->find("soundfont_channels");
            channels != it->end()) {
            if (!channels->is_array()) {
                AppendWarning(cfg.configWarning, "synth.soundfont_channels");
            } else {
                for (size_t i = 0; i < 16u && i < channels->size(); ++i) {
                    const auto& value = (*channels)[i];
                    if (value.is_number_integer() && value.get<int>() >= 0 &&
                        value.get<int>() <= static_cast<int>(kMaxSoundFontStackEntries))
                        cfg.soundFontChannels[i] =
                            static_cast<uint8_t>(value.get<int>());
                    else
                        AppendWarning(cfg.configWarning,
                                      "synth.soundfont_channels[]");
                }
            }
        }

        auto routes = it->find("soundfont_routes");
        if (routes != it->end()) {
            if (!routes->is_array()) {
                AppendWarning(cfg.configWarning, "synth.soundfont_routes");
            } else {
                cfg.soundFontRoutes.clear();
                for (const auto& value : *routes) {
                    if (cfg.soundFontRoutes.size() >= kMaxSoundFontRoutes) break;
                    if (!value.is_object()) {
                        AppendWarning(cfg.configWarning, "synth.soundfont_routes[]");
                        continue;
                    }
                    SoundFontRoute route{};
                    int32_t preset = -1;
                    int32_t sourcePreset = -1;
                    uint32_t soundFont = 0u;
                    uint32_t bank = 0u;
                    uint32_t sourceBank = 0u;
                    bool percussion = false;
                    const bool valid =
                        ReadValue(value, "soundfont", soundFont, 0u,
                                  kMaxSoundFontStackEntries - 1u) &&
                        ReadValue(value, "bank", bank, 0u, 127u) &&
                        ReadValue(value, "preset", preset, -1, 127) &&
                        ReadValue(value, "source_bank", sourceBank, 0u, 65535u) &&
                        ReadValue(value, "source_preset", sourcePreset, -1, 127) &&
                        ReadBool(value, "percussion", percussion);
                    if (!valid) {
                        AppendWarning(cfg.configWarning,
                                      "synth.soundfont_routes[]");
                        continue;
                    }
                    route.soundFontIndex = soundFont;
                    route.targetBank = static_cast<uint16_t>(bank);
                    route.targetPreset = static_cast<int16_t>(preset);
                    route.sourceBank = static_cast<uint16_t>(sourceBank);
                    route.sourcePreset = static_cast<int16_t>(sourcePreset);
                    route.percussion = percussion;
                    cfg.soundFontRoutes.push_back(route);
                }
            }
        }
    }
    if (auto it = root.find("events"); it != root.end() && it->is_object()) {
        if (!ReadValue(*it, "ring_capacity", cfg.eventRingCapacity,
                       4096u, kMaxConfigurableEventCapacity))
            AppendWarning(cfg.configWarning, "events.ring_capacity");
        if (!ReadValue(*it, "high_priority_velocity", cfg.highPriorityVelocity, 1u, 127u))
            AppendWarning(cfg.configWarning, "events.high_priority_velocity");
        if (!ReadValue(*it, "shed_start_percent", cfg.shedStartPercent, 1u, 99u))
            AppendWarning(cfg.configWarning, "events.shed_start_percent");
        if (!ReadValue(*it, "max_events_per_block", cfg.maxEventsPerBlock, 1u,
                       kMaxConfigurableEventCapacity))
            AppendWarning(cfg.configWarning, "events.max_events_per_block");
        auto mode = it->find("overflow_mode");
        if (mode != it->end()) {
            if (mode->is_string() && mode->get<std::string>() == "lossless")
                cfg.eventOverflowMode = EventOverflowMode::LosslessBackpressure;
            else if (mode->is_string() && mode->get<std::string>() == "priority")
                cfg.eventOverflowMode = EventOverflowMode::PriorityVelocity;
            else AppendWarning(cfg.configWarning, "events.overflow_mode");
        }
        if (auto collapse = it->find("cc_collapse"); collapse != it->end()) {
            if (collapse->is_boolean())
                cfg.ccCollapse = collapse->get<bool>();
            else
                AppendWarning(cfg.configWarning, "events.cc_collapse");
        }
        if (auto bend = it->find("bend_collapse"); bend != it->end()) {
            if (bend->is_boolean())
                cfg.bendCollapse = bend->get<bool>();
            else
                AppendWarning(cfg.configWarning, "events.bend_collapse");
        }
        if (!ReadValue(*it, "min_note_ms", cfg.minNoteMs, 0u, 200u))
            AppendWarning(cfg.configWarning, "events.min_note_ms");
        if (auto fast = it->find("fast_producer"); fast != it->end()) {
            if (fast->is_boolean())
                cfg.fastProducer = fast->get<bool>();
            else
                AppendWarning(cfg.configWarning, "events.fast_producer");
        }
        if (auto merge = it->find("note_merge"); merge != it->end()) {
            if (merge->is_boolean())
                cfg.noteMerge = merge->get<bool>();
            else
                AppendWarning(cfg.configWarning, "events.note_merge");
        }
        if (auto nested = it->find("nested_note_off"); nested != it->end()) {
            if (nested->is_boolean())
                cfg.nestedNoteOff = nested->get<bool>();
            else
                AppendWarning(cfg.configWarning, "events.nested_note_off");
        }
    }
    if (auto it = root.find("quality"); it != root.end() && it->is_object()) {
        if (!ReadBool(*it, "correctness_mode", cfg.correctnessMode))
            AppendWarning(cfg.configWarning, "quality.correctness_mode");
        if (!ReadBool(*it, "half_rate", cfg.halfRate))
            AppendWarning(cfg.configWarning, "quality.half_rate");
        if (!ReadBool(*it, "decimation", cfg.decimation))
            AppendWarning(cfg.configWarning, "quality.decimation");
        if (!ReadBool(*it, "decimation_by_level", cfg.decimationByLevel))
            AppendWarning(cfg.configWarning, "quality.decimation_by_level");
        if (!ReadBool(*it, "fast_chunk_math", cfg.fastChunkMath))
            AppendWarning(cfg.configWarning, "quality.fast_chunk_math");
        if (!ReadValue(*it, "decimation_cull_blocks", cfg.decimationCullBlocks,
                       0u, 250u))
            AppendWarning(cfg.configWarning, "quality.decimation_cull_blocks");
        auto interpolation = it->find("interpolation");
        if (interpolation != it->end()) {
            if (interpolation->is_string() && interpolation->get<std::string>() == "nearest")
                cfg.interpolation = InterpolationMode::Nearest;
            else if (interpolation->is_string() && interpolation->get<std::string>() == "linear")
                cfg.interpolation = InterpolationMode::Linear;
            else if (interpolation->is_string() && interpolation->get<std::string>() == "cubic")
                cfg.interpolation = InterpolationMode::Cubic;
            else AppendWarning(cfg.configWarning, "quality.interpolation");
        }
        auto pan = it->find("pan_law");
        if (pan != it->end()) {
            if (pan->is_string() && pan->get<std::string>() == "linear") cfg.panLaw = PanLaw::Linear;
            else if (pan->is_string() && pan->get<std::string>() == "constant-power") cfg.panLaw = PanLaw::ConstantPower;
            else if (pan->is_string() && pan->get<std::string>() == "balance") cfg.panLaw = PanLaw::Balance;
            else AppendWarning(cfg.configWarning, "quality.pan_law");
        }
        auto curve = it->find("volume_curve");
        if (curve != it->end()) {
            if (curve->is_string() && curve->get<std::string>() == "gm") cfg.gmVolumeCurve = true;
            else if (curve->is_string() && curve->get<std::string>() == "linear") cfg.gmVolumeCurve = false;
            else AppendWarning(cfg.configWarning, "quality.volume_curve");
        }
    }
    if (auto it = root.find("limiter"); it != root.end() && it->is_object()) {
        if (!ReadBool(*it, "enabled", cfg.limiterEnabled))
            AppendWarning(cfg.configWarning, "limiter.enabled");
        auto algorithm = it->find("algorithm");
        if (algorithm != it->end()) {
            if (!algorithm->is_string()) {
                AppendWarning(cfg.configWarning, "limiter.algorithm");
            } else {
                const std::string value = algorithm->get<std::string>();
                if (value == "classic")
                    cfg.limiterAlgorithm = LimiterAlgorithm::Classic;
                else if (value == "adaptive")
                    cfg.limiterAlgorithm = LimiterAlgorithm::Adaptive;
                else
                    AppendWarning(cfg.configWarning, "limiter.algorithm");
            }
        }
        if (!ReadValue(*it, "threshold", cfg.limiterThreshold, 0.1f, 1.0f))
            AppendWarning(cfg.configWarning, "limiter.threshold");
        if (!ReadValue(*it, "lookahead_ms", cfg.limiterLookaheadMs, 0.0f, 20.0f))
            AppendWarning(cfg.configWarning, "limiter.lookahead_ms");
        if (!ReadValue(*it, "attack_ms", cfg.limiterAttackMs, 0.01f, 100.0f))
            AppendWarning(cfg.configWarning, "limiter.attack_ms");
        if (!ReadValue(*it, "release_ms", cfg.limiterReleaseMs, 1.0f, 5000.0f))
            AppendWarning(cfg.configWarning, "limiter.release_ms");
    }
    if (auto it = root.find("channel_limiter"); it != root.end() && it->is_object()) {
        if (!ReadBool(*it, "enabled", cfg.channelLimiterEnabled))
            AppendWarning(cfg.configWarning, "channel_limiter.enabled");
        if (!ReadValue(*it, "threshold", cfg.channelLimiterThreshold,
                       0.0316227766f, 1.0f))
            AppendWarning(cfg.configWarning, "channel_limiter.threshold");
        if (!ReadValue(*it, "release_ms", cfg.channelLimiterReleaseMs,
                       20.0f, 1000.0f))
            AppendWarning(cfg.configWarning, "channel_limiter.release_ms");
    }
    if (auto it = root.find("reverb"); it != root.end() && it->is_object()) {
            if (!ReadBool(*it, "enabled", cfg.enableReverb))
                AppendWarning(cfg.configWarning, "reverb.enabled");

            if (!ReadValue(*it, "mix", cfg.reverbMix, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.mix");

            if (!ReadValue(*it, "room_size", cfg.reverbRoomSize, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.room_size");

            if (!ReadValue(*it, "decay", cfg.reverbDecay, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.decay");

            if (!ReadValue(*it, "damping", cfg.reverbDamping, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.damping");

            if (!ReadValue(*it, "width", cfg.reverbWidth, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.width");

            if (!ReadValue(*it, "diffusion", cfg.reverbDiffusion, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.diffusion");

            if (!ReadValue(*it, "pre_delay_ms", cfg.reverbPreDelayMs, 0.0f, 200.0f))
                AppendWarning(cfg.configWarning, "reverb.pre_delay_ms");

            if (!ReadValue(*it, "early_level", cfg.reverbEarlyLevel, 0.0f, 1.5f))
                AppendWarning(cfg.configWarning, "reverb.early_level");

            if (!ReadValue(*it, "late_level", cfg.reverbLateLevel, 0.0f, 1.5f))
                AppendWarning(cfg.configWarning, "reverb.late_level");

            if (!ReadValue(*it, "mod_depth", cfg.reverbModDepth, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.mod_depth");

            if (!ReadValue(*it, "mod_rate", cfg.reverbModRate, 0.0f, 1.0f))
                AppendWarning(cfg.configWarning, "reverb.mod_rate");

            if (!ReadValue(*it, "low_cut_hz", cfg.reverbLowCutHz, 0.0f, 2000.0f))
                AppendWarning(cfg.configWarning, "reverb.low_cut_hz");

            if (!ReadValue(*it, "high_cut_hz", cfg.reverbHighCutHz, 1000.0f, 20000.0f))
                AppendWarning(cfg.configWarning, "reverb.high_cut_hz");
    }
    if (auto it = root.find("phase_rotation"); it != root.end() && it->is_object()) {
        if (!ReadValue(*it, "mode", cfg.phaseRotationMode, 0u, 4u))
            AppendWarning(cfg.configWarning, "phase_rotation.mode");
    }
    if (auto it = root.find("stage"); it != root.end() && it->is_object())
        ApplyStageJson(*it, cfg.stage, cfg.configWarning);
    if (auto it = root.find("voices"); it != root.end() && it->is_object()) {
        if (!ReadValue(*it, "retire_threshold", cfg.voiceRetireThreshold,
                       1e-8f, 0.05f))
            AppendWarning(cfg.configWarning, "voices.retire_threshold");
        if (!ReadValue(*it, "per_key_voice_cap", cfg.perKeyVoiceCap, 0u, 256u))
            AppendWarning(cfg.configWarning, "voices.per_key_voice_cap");
        if (!ReadBool(*it, "steal_reject", cfg.stealReject))
            AppendWarning(cfg.configWarning, "voices.steal_reject");
        if (!ReadValue(*it, "ghost_budget", cfg.ghostBudget, 0u, 65536u))
            AppendWarning(cfg.configWarning, "voices.ghost_budget");
        if (!ReadBool(*it, "drop_zero_life_victims", cfg.dropZeroLifeVictims))
            AppendWarning(cfg.configWarning, "voices.drop_zero_life_victims");
        if (!ReadBool(*it, "key_merge", cfg.keyMerge))
            AppendWarning(cfg.configWarning, "voices.key_merge");
        if (!ReadBool(*it, "half_rate_tails", cfg.halfRateTails))
            AppendWarning(cfg.configWarning, "voices.half_rate_tails");
        if (!ReadBool(*it, "quarter_rate_tails", cfg.quarterRateTails))
            AppendWarning(cfg.configWarning, "voices.quarter_rate_tails");
        if (!ReadBool(*it, "low_rate_held", cfg.lowRateHeld))
            AppendWarning(cfg.configWarning, "voices.low_rate_held");
        if (!ReadBool(*it, "low_rate_filtered", cfg.lowRateFiltered))
            AppendWarning(cfg.configWarning, "voices.low_rate_filtered");
        if (!ReadBool(*it, "shrunk_samples", cfg.shrunkSamples))
            AppendWarning(cfg.configWarning, "voices.shrunk_samples");
        if (!ReadBool(*it, "steal_cut", cfg.stealCut))
            AppendWarning(cfg.configWarning, "voices.steal_cut");
        if (!ReadValue(*it, "low_rate_max_hz", cfg.lowRateMaxHz, 100u, 22050u))
            AppendWarning(cfg.configWarning, "voices.low_rate_max_hz");
        if (!ReadBool(*it, "launch_staging", cfg.launchStaging))
            AppendWarning(cfg.configWarning, "voices.launch_staging");
        if (!ReadBool(*it, "launch_staging_auto", cfg.launchStagingAuto))
            AppendWarning(cfg.configWarning, "voices.launch_staging_auto");
        if (!ReadValue(*it, "bulk_admission_percent", cfg.bulkAdmissionPercent,
                       0u, 1000u))
            AppendWarning(cfg.configWarning, "voices.bulk_admission_percent");
        if (!ReadValue(*it, "render_cap_percent", cfg.renderCapPercent,
                       0u, 100u))
            AppendWarning(cfg.configWarning, "voices.render_cap_percent");
        {
            uint32_t stealIndex = cfg.stealIndexBuckets ? 1u : 0u;
            if (!ReadValue(*it, "steal_index", stealIndex, 0u, 1u))
                AppendWarning(cfg.configWarning, "voices.steal_index");
            cfg.stealIndexBuckets = stealIndex != 0u;
        }
        if (!ReadBool(*it, "sampled_steal", cfg.sampledSteal))
            AppendWarning(cfg.configWarning, "voices.sampled_steal");
    }
    if (auto it = root.find("note_on_collapse"); it != root.end() && it->is_object()) {
        if (!ReadValue(*it, "threshold", cfg.noteOnCollapseThreshold, 0u, 65536u))
            AppendWarning(cfg.configWarning, "note_on_collapse.threshold");
        if (!ReadBool(*it, "reexcite", cfg.noteOnReexcite))
            AppendWarning(cfg.configWarning, "note_on_collapse.reexcite");
    } else if (auto it2 = root.find("event_queue"); it2 != root.end() &&
               it2->is_object()) {
        // Back-compat: pre-2026-09 configurator builds wrote the threshold
        // under event_queue with a flattened key, which nothing read.
        (void)ReadValue(*it2, "note_on_collapse_threshold",
                        cfg.noteOnCollapseThreshold, 0u, 65536u);
    }

    if (auto it = root.find("diagnostics"); it != root.end() && it->is_object()) {
        if (!ReadBool(*it, "enabled", cfg.diagnosticsEnabled))
            AppendWarning(cfg.configWarning, "diagnostics.enabled");
        if (!ReadBool(*it, "window", cfg.diagnosticsWindow))
            AppendWarning(cfg.configWarning, "diagnostics.window");
        if (!ReadBool(*it, "debug_output", cfg.diagnosticsDebugOutput))
            AppendWarning(cfg.configWarning, "diagnostics.debug_output");
    }
    if (auto it = root.find("api"); it != root.end() && it->is_object()) {
        if (!ReadValue(*it, "backend", cfg.apiBackend, 0u, 4u))
            AppendWarning(cfg.configWarning, "api.backend");
        if (auto dll = it->find("backend_dll"); dll != it->end() &&
            dll->is_string()) {
            cfg.apiBackendDll = Utf8ToWide(dll->get<std::string>());
        }
        if (!ReadBool(*it, "allow_nested", cfg.apiAllowNested))
            AppendWarning(cfg.configWarning, "api.allow_nested");
        if (!ReadValue(*it, "winmm_device", cfg.apiWinMmDevice, 0u, 255u))
            AppendWarning(cfg.configWarning, "api.winmm_device");
    }
    if (auto it = root.find("midi"); it != root.end() && it->is_object()) {
        if (!ReadBool(*it, "input_enabled", cfg.midiInputEnabled))
            AppendWarning(cfg.configWarning, "midi.input_enabled");
        auto device = it->find("input_device");
        if (device != it->end()) {
            if (device->is_string())
                cfg.midiInputDevice = Utf8ToWide(device->get<std::string>());
            else
                AppendWarning(cfg.configWarning, "midi.input_device");
        }
    }
}

// Boolean environment variable: 1/true/yes or 0/false/no; anything else
// (including unset) keeps `current`.
bool EnvironmentFlag(const wchar_t* name, bool current) {
    wchar_t value[16]{};
    if (GetEnvironmentVariableW(name, value, 16) == 0) return current;
    std::wstring lower(value);
    std::transform(lower.begin(), lower.end(), lower.begin(), towlower);
    if (lower == L"1" || lower == L"true" || lower == L"yes") return true;
    if (lower == L"0" || lower == L"false" || lower == L"no") return false;
    return current;
}

// SVMS_* environment overrides, applied after config.json so a one-off run
// can change a setting without editing the file.
void ApplyEnvironment(EngineConfig& cfg) {
    wchar_t audioDevice[1024]{};
    const DWORD audioDeviceLength = GetEnvironmentVariableW(
        L"SVMS_AUDIO_DEVICE", audioDevice,
        static_cast<DWORD>(_countof(audioDevice)));
    if (audioDeviceLength > 0u && audioDeviceLength < _countof(audioDevice))
        cfg.audioDevice.assign(audioDevice, audioDeviceLength);
    wchar_t renderThreads[32]{};
    const DWORD renderThreadLength = GetEnvironmentVariableW(
        L"SVMS_RENDER_THREADS", renderThreads,
        static_cast<DWORD>(_countof(renderThreads)));
    if (renderThreadLength > 0u && renderThreadLength < _countof(renderThreads)) {
        wchar_t* end = nullptr;
        const unsigned long value = wcstoul(renderThreads, &end, 10);
        if (end != renderThreads && *end == L'\0' && value <= 64u)
            cfg.renderThreads = static_cast<uint32_t>(value);
    }
    if (EnvironmentFlag(L"SVMS_NO_DROP_EVENTS", false))
        cfg.eventOverflowMode = EventOverflowMode::LosslessBackpressure;
    // Handy for A/B renders of one file with the tools (svms_v3_midi_song).
    cfg.noteMerge = EnvironmentFlag(L"SVMS_NOTE_MERGE", cfg.noteMerge);
    cfg.nestedNoteOff = EnvironmentFlag(L"SVMS_NESTED_NOTE_OFF", cfg.nestedNoteOff);
    cfg.halfRate = EnvironmentFlag(L"SVMS_HALF_RATE", cfg.halfRate);
    cfg.leanVoices = EnvironmentFlag(L"SVMS_LEAN_VOICES", cfg.leanVoices);
    cfg.keepLoaded = EnvironmentFlag(L"SVMS_KEEP_LOADED", cfg.keepLoaded);
    wchar_t core[8]{};
    if (GetEnvironmentVariableW(L"SVMS_CORE", core, 8) != 0) {
        if (wcscmp(core, L"v4") == 0) cfg.v4Core = true;
        else if (wcscmp(core, L"v3") == 0) cfg.v4Core = false;
    }
    if (!cfg.v4Core && cfg.maxVoices > kMaxPolyphony * 32u) {
        AppendWarning(cfg.configWarning, "synth.max_voices");
        cfg.maxVoices = kMaxPolyphony * 32u;
    }
    cfg.noteOnReexcite = EnvironmentFlag(L"SVMS_NOTE_REEXCITE", cfg.noteOnReexcite);
    cfg.correctnessMode = EnvironmentFlag(L"SVMS_CORRECTNESS_MODE", cfg.correctnessMode);
    cfg.diagnosticsEnabled = EnvironmentFlag(L"SVMS_DIAGNOSTICS", cfg.diagnosticsEnabled);
    cfg.diagnosticsWindow = EnvironmentFlag(L"SVMS_DIAGNOSTICS_WINDOW", cfg.diagnosticsWindow);
    cfg.diagnosticsDebugOutput = EnvironmentFlag(L"SVMS_DEBUG_OUTPUT", cfg.diagnosticsDebugOutput);
}

} // namespace

EngineConfig EngineConfig::Default() {
    EngineConfig cfg{};
    cfg.sampleRate = kDefaultSampleRate;
    cfg.bufferFrames = kDefaultBufferFrames;
    cfg.maxVoices = kMaxVoicesDefault;
    cfg.voiceMemoryBudgetMB = 0u;
    cfg.shards = 1u;  // opt-in: one engine core by default
#if defined(SVMS_XP_COMPAT)
    cfg.renderThreads = 1u;
#else
    cfg.renderThreads = 0u;
#endif
    cfg.maxSampleCacheMB = 256;
    cfg.interpolation = InterpolationMode::Linear;
    cfg.filterType = FilterType::None;
#if defined(SVMS_XP_COMPAT)
    cfg.audioBackend = AudioBackend::DirectSound;
#else
    cfg.audioBackend = AudioBackend::WASAPIShared;
#endif
    // Auto = best backend the CPU supports (AVX2 > SSE2 > scalar).
    // Previously this defaulted to Scalar but was never consumed, so the
    // engine silently used SelectBestRenderKernelSet() anyway. The value
    // is now honored: forcing Scalar here is the fallback for CPUs without
    // AVX2 support or for A/B testing.
    cfg.renderBackend = RenderBackend::Auto;
    cfg.panLaw = PanLaw::ConstantPower;
    cfg.masterVolume = 1.0f;
    cfg.limiterEnabled = true;
    cfg.limiterAlgorithm = LimiterAlgorithm::Adaptive;
    cfg.limiterThreshold = 0.95f;
    cfg.gmVolumeCurve = true;
    cfg.limiterLookaheadMs = 3.0f;
    cfg.limiterAttackMs = 0.5f;
    cfg.limiterReleaseMs = 100.0f;
    cfg.channelLimiterEnabled = false;  // opt-in: purely post-render stage
    cfg.channelLimiterThreshold = 0.5011872336272722f;  // -6 dBFS
    cfg.channelLimiterReleaseMs = 150.0f;
    cfg.velocityCurve = 1.0f;
    cfg.velocityFloor = 0.0f;
    cfg.velocityIgnoreBelow = 0;
    cfg.ignoreVelocity = false;
    cfg.monoOutput = false;
    cfg.enableReverb = false;
    cfg.reverbMix = 0.25f;
    cfg.reverbRoomSize = 0.60f;
    cfg.reverbDecay = 0.50f;
    cfg.reverbDamping = 0.35f;
    cfg.reverbWidth = 1.0f;
    cfg.reverbDiffusion = 0.70f;
    cfg.reverbPreDelayMs = 12.0f;
    cfg.reverbEarlyLevel = 0.35f;
    cfg.reverbLateLevel = 0.85f;
    cfg.reverbModDepth = 0.30f;
    cfg.reverbModRate = 0.35f;
    cfg.reverbLowCutHz = 70.0f;
    cfg.reverbHighCutHz = 16000.0f;
    cfg.enableChorus = false;
    cfg.enableFilter = false;
    cfg.enableModulators = false;
    cfg.gpuApi = 0;             // opt-in: the GPU render stage is off
    cfg.gpuDeviceIndex = 0;
    cfg.eventRingCapacity = kDefaultEventRingCapacity;
    // Velocity shedding is opt-in: the default never culls note-ons.
    cfg.eventOverflowMode = EventOverflowMode::LosslessBackpressure;
    cfg.highPriorityVelocity = 96;
    cfg.shedStartPercent = 70;
    cfg.maxEventsPerBlock = kDefaultMaxEventsPerBlock;
    cfg.voiceRetireThreshold = 0.00177828f;  // -55 dB (default picked by listening tests)
    cfg.perKeyVoiceCap = 0;  // opt-in: no per-key limit by default
    cfg.stealReject = false;  // opt-in: every note-on launches by default
    cfg.decimation = false;  // opt-in: every voice mixes by default
    cfg.decimationByLevel = true;  // only matters once decimation is on
    cfg.fastChunkMath = false;  // opt-in: exact sequential chunk math by default
    cfg.leanVoices = true;
    cfg.v4Core = kDefaultV4Core;
    cfg.decimationCullBlocks = 5u;  // only matters once decimation is on
    cfg.threadAffinityMode = 0;  // opt-in: default scheduler placement
    cfg.yieldToPlayer = true;
    cfg.bendCollapse = false;    // opt-in: every pitch bend dispatches by default
    cfg.minNoteMs = 0u;          // opt-in: note ends at their exact time by default
    cfg.ccCollapse = false;      // opt-in: every CC dispatches by default
    cfg.fastProducer = false;    // opt-in: shared MPSC lanes by default
    cfg.noteMerge = false;       // opt-in: every note-on launches its own voice
    cfg.nestedNoteOff = false;   // opt-in: a note-off ends the oldest open note
    cfg.halfRate = false;        // opt-in: every voice renders at the output rate
    cfg.noteOnReexcite = false;  // opt-in: collapsed hits are dropped, not re-excited
    cfg.blockTimingMode = false;  // opt-in: exact-frame dispatch by default
    cfg.unboundedRender = false;  // opt-in: recovery + caps stay on by default
    cfg.ghostBudget = 0;          // optional: unbounded ghost capture by default
    cfg.largePages = false;       // opt-in: standard aligned allocation by default
    cfg.keepLoaded = false;       // opt-in: the engine shuts down with its last client
    cfg.dropZeroLifeVictims = false;  // opt-in: exact steal-fade tails by default
    cfg.keyMerge = false;
    cfg.halfRateTails = false;
    cfg.quarterRateTails = false;
    cfg.lowRateHeld = false;
    cfg.lowRateFiltered = true;
    cfg.shrunkSamples = false;
    cfg.stealCut = false;
    cfg.lowRateMaxHz = 4000u;
    cfg.launchStaging = false;    // forced staging is opt-in
    cfg.launchStagingAuto = true; // large pools stage on their own
    cfg.bulkAdmissionPercent = 0; // opt-in: every note-on launches
    cfg.renderCapPercent = 0;     // opt-in: no render-time cap
    cfg.stealIndexBuckets = false;  // opt-in: exact tournament tree by default
    cfg.monoDownmix = false;
    cfg.largeBlocks = false;        // opt-in: blocks follow the device period
    cfg.microsoftSynth = false;     // opt-in: full rate, with the limiter
    cfg.sampledSteal = false;       // opt-in: quietest-first ranking by default
    cfg.apiBackend = 0;           // SVMS engine in-process by default
    cfg.apiAllowNested = false;   // nested-chain guard on by default
    cfg.apiWinMmDevice = 0;
    cfg.correctnessMode = true;
#if defined(SVMS_XP_COMPAT)
    // XP has no WASAPI status tooling and audio failures otherwise look like
    // a completely silent synth. Keep this configurable, but make the first
    // XP run visible by default.
    cfg.diagnosticsEnabled = true;
    cfg.diagnosticsWindow = true;
#else
    cfg.diagnosticsEnabled = false;
    cfg.diagnosticsWindow = false;
#endif
    cfg.diagnosticsDebugOutput = false;
    cfg.midiInputEnabled = false;
    cfg.midiInputDevice.clear();
    // Keep the first-run choice explicit in config.json while following the
    // user's current Windows default if that default changes later.
    cfg.audioDevice = L"default";
    cfg.soundFontPath.clear();
    cfg.soundFontPaths.clear();
    cfg.soundFontRoutes.clear();
    return cfg;
}

// Loads the effective configuration: defaults, then config.json, then
// environment overrides.  Creates config.json on first run (importing a legacy
// config.ini if one exists).  Problems are reported in configWarning, never
// thrown; a malformed document falls back to the defaults.
EngineConfig EngineConfig::Load() {
    EngineConfig cfg = Default();

#ifdef _WIN32
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kConfigMutexName);
    if (mutex) WaitForSingleObject(mutex, INFINITE);
#else
    ScopedConfigMutex configLock;
#endif

    const fs::path localPath(GetV3LocalConfigPath());
    const fs::path appDataPath(GetV3AppDataConfigPath());
    fs::path path;
    if (PathExists(localPath)) path = localPath;
    else if (PathExists(appDataPath)) path = appDataPath;
    else if (!appDataPath.empty()) path = appDataPath;
    else path = localPath;
    cfg.configPath = path.wstring();

    if (!PathExists(path)) {
        // A new configuration records an actually discovered DLL-local
        // SF2/SFZ (keeping the subfolder components SFZ samples need)
        // instead of baking a particular filename into every installation.
        const auto localSoundFonts = DiscoverLocalSoundFonts();
        if (!localSoundFonts.empty())
            cfg.soundFontPath = LexicallyRelative(localSoundFonts.front(),
                GetSoundFontSearchDirectory()).wstring();
        if (!cfg.soundFontPath.empty())
            cfg.soundFontPaths.push_back(cfg.soundFontPath);
        json root = MakeDefaultJson(cfg);
        const fs::path legacy = FindLegacyIni();
        if (!legacy.empty()) ImportLegacyIni(root, legacy);
        if (!AtomicWriteJson(path, root)) {
            // Portable/demo systems may not expose a writable Roaming
            // AppData folder. In that case use the DLL directory as the
            // first-run store if it is writable.
            if (path != localPath && !localPath.empty() &&
                AtomicWriteJson(localPath, root)) {
                path = localPath;
                cfg.configPath = path.wstring();
            } else {
                cfg.configWarning =
                    "unable to create config.json in AppData or DLL directory";
            }
        }
    }

    try {
        std::ifstream input(path, std::ios::binary);
        if (input) {
            json root;
            input >> root;
            const uint32_t version = root.value("schema_version", 0u);
            if (version == kConfigSchemaVersion) ApplyJson(root, cfg);
            else if (version > kConfigSchemaVersion)
                cfg.configWarning = "config schema is newer than this V3 build";
            else
                cfg.configWarning = "unsupported or missing config schema version";
        }
    } catch (const std::exception& error) {
        cfg = Default();
        cfg.configPath = path.wstring();
        cfg.configWarning = std::string("malformed config.json: ") + error.what();
    }

#ifdef _WIN32
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
#endif

    ApplyEnvironment(cfg);
    if (cfg.soundFontPaths.empty() && !cfg.soundFontPath.empty())
        cfg.soundFontPaths.push_back(cfg.soundFontPath);
    if (!cfg.soundFontPaths.empty())
        cfg.soundFontPath = cfg.soundFontPaths.front();
    return cfg;
}

// True when every numeric setting is inside the range the engine supports.
bool EngineConfig::Validate() const {
    return sampleRate >= 8000 && sampleRate <= 384000 &&
            bufferFrames >= 1 && bufferFrames <= 8192 &&
            maxVoices >= 1 && (v4Core || maxVoices <= kMaxPolyphony * (shards > 1u ? shards : 1u)) &&
            voiceMemoryBudgetMB <= 65536u &&
            renderThreads <= 64u &&
            shards <= 32u &&
            minNoteMs <= 200u &&
            masterVolume >= 0.0f && masterVolume <= 4.0f &&
            (limiterAlgorithm == LimiterAlgorithm::Classic ||
             limiterAlgorithm == LimiterAlgorithm::Adaptive) &&
            limiterThreshold >= 0.1f && limiterThreshold <= 1.0f &&
            limiterLookaheadMs >= 0.0f && limiterLookaheadMs <= 20.0f &&
            limiterAttackMs >= 0.01f && limiterAttackMs <= 100.0f &&
            limiterReleaseMs >= 1.0f && limiterReleaseMs <= 5000.0f &&
            channelLimiterThreshold >= 0.0316227766f &&
            channelLimiterThreshold <= 1.0f &&
            channelLimiterReleaseMs >= 20.0f &&
            channelLimiterReleaseMs <= 1000.0f &&
            reverbMix >= 0.0f && reverbMix <= 1.0f &&
            reverbRoomSize >= 0.0f && reverbRoomSize <= 1.0f &&
            reverbDecay >= 0.0f && reverbDecay <= 1.0f &&
            reverbDamping >= 0.0f && reverbDamping <= 1.0f &&
            reverbWidth >= 0.0f && reverbWidth <= 1.0f &&
            reverbDiffusion >= 0.0f && reverbDiffusion <= 1.0f &&
            reverbPreDelayMs >= 0.0f && reverbPreDelayMs <= 200.0f &&
            reverbEarlyLevel >= 0.0f && reverbEarlyLevel <= 1.5f &&
            reverbLateLevel >= 0.0f && reverbLateLevel <= 1.5f &&
            reverbModDepth >= 0.0f && reverbModDepth <= 1.0f &&
            reverbModRate >= 0.0f && reverbModRate <= 1.0f &&
            reverbLowCutHz >= 0.0f && reverbLowCutHz <= 2000.0f &&
            reverbHighCutHz >= 1000.0f && reverbHighCutHz <= 20000.0f &&
            phaseRotationMode <= 4u &&
            (tuningEdo == 12u || tuningEdo == 31u) &&
            noteOnCollapseThreshold <= 65536u &&
            velocityCurve >= 0.1f && velocityCurve <= 10.0f &&
            velocityFloor >= 0.0f && velocityFloor < 1.0f &&
            eventRingCapacity >= 4096u &&
            highPriorityVelocity >= 1 && highPriorityVelocity <= 127 &&
            shedStartPercent >= 1 && shedStartPercent < 100 &&
            voiceRetireThreshold > 0.0f && voiceRetireThreshold <= 0.05f &&
            perKeyVoiceCap <= 256u &&
            threadAffinityMode <= 2u &&
            gpuApi <= 5u &&
            ghostBudget <= 65536u &&
            apiBackend <= 4u &&
            apiWinMmDevice <= 255u &&
            maxEventsPerBlock > 0;
}

// Reads the raw config.json text under the cross-process lock.  Returns false
// (with `warning` set) if the file is missing, huge or unreadable.
bool ReadV3ConfigJson(std::string& document, std::string* warning) {
    document.clear();
    if (warning) warning->clear();
    // Ensure first-run creation has had a chance to materialize the selected
    // document before taking the non-recursive cross-process lock below.
    const fs::path selected(GetV3ConfigPath());
    if (!PathExists(selected)) (void)EngineConfig::Load();

    ScopedConfigMutex guard;
    if (!guard.Locked()) {
        if (warning) *warning = "could not acquire configuration mutex";
        return false;
    }
    const fs::path path(GetV3ConfigPath());
    std::error_code error;
    const uint64_t bytes = fs::file_size(path, error);
    if (error || bytes > kMaximumConfigDocumentBytes) {
        if (warning) *warning = error ? "could not inspect config.json"
                                      : "config.json is unexpectedly large";
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (warning) *warning = "could not open config.json";
        return false;
    }
    document.assign(std::istreambuf_iterator<char>(input), {});
    if (!input.good() && !input.eof()) {
        document.clear();
        if (warning) *warning = "could not read config.json";
        return false;
    }
    return true;
}

// Applies a JSON merge patch (RFC 7386) to config.json.  The patch is
// validated first and the file is replaced atomically; on any failure the
// file is left unchanged and `warning` says why.
bool PatchV3ConfigJson(const char* mergePatch, size_t mergePatchBytes,
                       std::string* warning) {
    if (warning) warning->clear();
    if (!mergePatch || mergePatchBytes == 0u ||
        mergePatchBytes > kMaximumConfigDocumentBytes) {
        if (warning) *warning = "invalid configuration merge patch";
        return false;
    }
    const fs::path selected(GetV3ConfigPath());
    if (!PathExists(selected)) (void)EngineConfig::Load();

    ScopedConfigMutex guard;
    if (!guard.Locked()) {
        if (warning) *warning = "could not acquire configuration mutex";
        return false;
    }
    const fs::path path(GetV3ConfigPath());
    try {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            if (warning) *warning = "could not open config.json";
            return false;
        }
        json root;
        input >> root;
        input.close();
        if (!root.is_object() ||
            root.value("schema_version", 0u) != kConfigSchemaVersion) {
            if (warning) *warning =
                "configuration schema is unsupported and was not changed";
            return false;
        }
        json patch = json::parse(mergePatch, mergePatch + mergePatchBytes);
        if (!patch.is_object()) {
            if (warning) *warning = "configuration merge patch must be an object";
            return false;
        }
        const auto schema = patch.find("schema_version");
        if (schema != patch.end() &&
            (!schema->is_number_unsigned() ||
             schema->get<uint32_t>() != kConfigSchemaVersion)) {
            if (warning) *warning = "configuration schema cannot be changed";
            return false;
        }

        // Validate only recognized values supplied by this patch. Unknown
        // fields are deliberately allowed so newer clients can round-trip
        // extensions through older runtimes without losing them.
        EngineConfig validation = EngineConfig::Default();
        ApplyJson(patch, validation);
        if (!validation.configWarning.empty() || !validation.Validate()) {
            if (warning) *warning = validation.configWarning.empty()
                ? "configuration merge patch contains an invalid value"
                : validation.configWarning;
            return false;
        }

        root.merge_patch(patch);
        if (!root.is_object() ||
            root.value("schema_version", 0u) != kConfigSchemaVersion) {
            if (warning) *warning = "configuration schema cannot be removed";
            return false;
        }
        if (!AtomicWriteJson(path, root)) {
            if (warning) *warning = "atomic config.json replacement failed";
            return false;
        }
        return true;
    } catch (const std::exception& error) {
        if (warning) *warning = std::string(
            "invalid configuration document or patch: ") + error.what();
        return false;
    }
}

std::wstring GetV3LocalConfigPath() {
    // Test harness isolation only. Normal hosts use the directory containing
    // this winmm.dll module.
    std::wstring testPath(32768, L'\0');
    DWORD testLength = GetEnvironmentVariableW(L"SVMS_TEST_LOCAL_CONFIG_PATH",
        testPath.data(), static_cast<DWORD>(testPath.size()));
    if (testLength > 0 && testLength < testPath.size()) {
        testPath.resize(testLength);
        return testPath;
    }
    return (fs::path(GetV3ModuleDirectory()) / L"config.json").wstring();
}

std::wstring GetV3AppDataConfigPath() {
    // Test harness isolation only. Normal hosts use Roaming AppData.
    std::wstring testPath(32768, L'\0');
    DWORD testLength = GetEnvironmentVariableW(L"SVMS_TEST_CONFIG_PATH",
        testPath.data(), static_cast<DWORD>(testPath.size()));
    if (testLength > 0 && testLength < testPath.size()) {
        testPath.resize(testLength);
        return testPath;
    }

    std::wstring result;
#if !defined(_WIN32)
    // XDG: $XDG_CONFIG_HOME, else ~/.config
    fs::path base;
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) base = xdg;
    else if (const char* home = std::getenv("HOME"); home && *home) base = fs::path(home) / ".config";
    if (!base.empty())
        result = (base / "SuperVirtualMIDISynth" / "config.json").wstring();
#elif defined(SVMS_XP_COMPAT)
    wchar_t roaming[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA | CSIDL_FLAG_CREATE,
                                   nullptr, SHGFP_TYPE_CURRENT, roaming))) {
        result = (fs::path(roaming) / L"SuperVirtualMIDISynth" / L"config.json").wstring();
    }
#else
    PWSTR roaming = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData,
                                       KF_FLAG_DEFAULT, nullptr, &roaming))) {
        result = (fs::path(roaming) / L"SuperVirtualMIDISynth" / L"config.json").wstring();
        CoTaskMemFree(roaming);
    }
#endif
    return result;
}

// The config.json in use: the DLL-local one if present, else the AppData one.
std::wstring GetV3ConfigPath() {
    const fs::path local(GetV3LocalConfigPath());
    if (PathExists(local)) return local.wstring();
    const fs::path appData(GetV3AppDataConfigPath());
    if (!appData.empty()) return appData.wstring();
    return local.wstring();
}

#ifndef _WIN32
std::wstring GetV3ModuleDirectory() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&GetV3ModuleDirectory), &info) && info.dli_fname) {
        std::error_code error;
        const fs::path resolved = fs::canonical(fs::path(info.dli_fname), error);
        return (error ? fs::path(info.dli_fname) : resolved).parent_path().wstring();
    }
    return GetExecutableDirectory();
}
#else
std::wstring GetV3ModuleDirectory() {
    std::wstring path(32768, L'\0');
    HMODULE module = reinterpret_cast<HMODULE>(&__ImageBase);
    DWORD length = GetModuleFileNameW(module, path.data(),
                                     static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) return GetExecutableDirectory();
    path.resize(length);
    return fs::path(path).parent_path().wstring();
}
#endif

// The primary SoundFont file: the configured one if it exists, else the first
// SoundFont found beside the DLL.  `warning` explains any fallback.
std::wstring ResolveV3SoundFontPath(const EngineConfig& cfg,
                                    std::string* warning) {
    const fs::path searchDirectory = GetSoundFontSearchDirectory();
    if (!cfg.soundFontPath.empty()) {
        fs::path requested(cfg.soundFontPath);
        if (requested.is_relative()) requested = searchDirectory / requested;
        if (IsSoundFontFile(requested)) return requested.wstring();
        if (warning) {
            *warning = "configured SoundFont was not found: " +
                       WideToUtf8(cfg.soundFontPath);
        }
    }

    const auto localSoundFonts = DiscoverLocalSoundFonts();
    if (localSoundFonts.empty()) {
        if (warning) {
            if (!warning->empty()) *warning += "; ";
            *warning += "no .sf2 or .sfz file found beside winmm.dll";
        }
        return {};
    }

    if (warning && (cfg.soundFontPath.empty() || localSoundFonts.size() > 1u)) {
        if (!warning->empty()) *warning += "; ";
        *warning += "using DLL-local SoundFont " +
                    WideToUtf8(LexicallyRelative(localSoundFonts.front(),
                        searchDirectory).wstring());
        if (localSoundFonts.size() > 1u)
            *warning += " (multiple .sf2/.sfz files found; set synth.soundfont explicitly)";
    }
    return localSoundFonts.front().wstring();
}

// The full SoundFont stack: the primary file first, then the configured
// stack entries that exist (duplicates dropped, capped at
// kMaxSoundFontStackEntries).
std::vector<std::wstring> ResolveV3SoundFontPaths(
    const EngineConfig& cfg, std::string* warning) {
    std::vector<std::wstring> resolved;
    std::string primaryWarning;
    const std::wstring primary = ResolveV3SoundFontPath(cfg, &primaryWarning);
    if (!primary.empty()) resolved.push_back(primary);
    if (warning) *warning = primaryWarning;

    const fs::path directory = GetSoundFontSearchDirectory();
    for (size_t i = 1u; i < cfg.soundFontPaths.size() &&
                       resolved.size() < kMaxSoundFontStackEntries; ++i) {
        fs::path requested(cfg.soundFontPaths[i]);
        if (requested.is_relative()) requested = directory / requested;
        if (!IsSoundFontFile(requested)) {
            if (warning) {
                if (!warning->empty()) *warning += "; ";
                *warning += "stack SoundFont was not found: " +
                            WideToUtf8(cfg.soundFontPaths[i]);
            }
            continue;
        }
        bool duplicate = false;
        for (const std::wstring& existing : resolved) {
            if (_wcsicmp(existing.c_str(), requested.wstring().c_str()) == 0) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) resolved.push_back(requested.wstring());
    }
    return resolved;
}

std::string WideToUtf8Path(const std::wstring& path) { return WideToUtf8(path); }

// Config documents as text, for callers that do not include nlohmann::json.
std::string MakeConfigJsonText(const EngineConfig& cfg) {
    return MakeDefaultJson(cfg).dump();
}

bool ApplyConfigJsonText(const std::string& document, EngineConfig& cfg,
                         std::string* warning) {
    const json root = json::parse(document, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        if (warning) *warning = "invalid JSON";
        return false;
    }
    cfg.configWarning.clear();
    ApplyJson(root, cfg);
    if (warning) *warning = cfg.configWarning;
    return cfg.configWarning.empty();
}

} // namespace svms
