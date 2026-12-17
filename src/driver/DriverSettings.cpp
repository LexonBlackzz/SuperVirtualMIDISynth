#include "driver/DriverInternal.h"

#if !defined(SVMS_XP_COMPAT)

#include "driver/DriverSettings.h"
#include "driver/LiveParamsConvert.h"
#include "synth/SettingsSchema.h"

#include <nlohmann/json.hpp>

#include <set>

namespace svms {
namespace {

using json = nlohmann::json;

// One engine per process, so one settings document. It starts as the
// configuration the engine runs with; restart keys keep their new value here
// until the engine restarts.
std::mutex g_settingsMutex;
bool g_seeded = false;
json g_settings;
std::set<std::string> g_unsaved;
std::set<std::string> g_pendingRestart;

void Seed(const Driver& driver) {
    if (g_seeded) return;
    g_settings = json::parse(MakeConfigJsonText(driver.RunningConfig()));
    g_unsaved.clear();
    g_pendingRestart.clear();
    g_seeded = true;
}

RLResult RunCommand(Driver& driver, const RuntimeLinkCommandV2& cmd) {
    // The voice limit is checked and requested beside the handler, as the
    // runtime link does it.
    if (cmd.type == static_cast<uint32_t>(RLCommandType::ApplyLiveConfig) &&
        (cmd.groupMask & RLGroupVoices) != 0u) {
        const char* why = "";
        const int cap = RequestRuntimeVoiceCap(cmd.live.maxVoices, &why);
        return cap == 0 ? RLResult::Ok
             : cap == 1 ? RLResult::InvalidArgument : RLResult::RestartRequired;
    }
    char text[kRuntimeLinkResultTextCapacity] = {};
    return driver.ExecuteRuntimeCommand(cmd, text);
}

// Keys whose rebuild reaches past the render engine: memory and queue sizes
// fixed at allocation, and what the process around the engine is wired to.
bool NeedsHardRestart(const std::string& key) {
    static const char* const kKeys[] = {
        "synth.large_pages", "synth.voice_memory_budget_mb", "synth.keep_loaded",
        "events.ring_capacity", "events.max_events_per_block",
    };
    for (const char* hardKey : kKeys)
        if (key == hardKey) return true;
    return key.rfind("api.", 0) == 0 || key.rfind("midi.", 0) == 0 ||
           key.rfind("diagnostics.", 0) == 0;
}

bool StartEngine(Driver& driver, const EngineConfig& cfg) {
    driver.SetRestartConfig(cfg);
    if (!driver.Initialize()) return false;
    driver.LoadConfiguredSoundFont();
    return driver.StartAudio();
}

} // namespace

uint32_t EngineRestart(bool hard, std::vector<std::string>& applied,
                       std::vector<std::string>& needHard) {
    applied.clear();
    needHard.clear();
    // Closed first: a Set landing after the snapshot would be lost.
    if (!CloseEngineGate()) return SVMS_RESULT_BUSY;
    std::vector<std::string> pending, unsaved;
    json document;
    json unsavedValues = json::object();
    {
        std::lock_guard<std::mutex> guard(g_settingsMutex);
        Driver* driver = g_driver;
        if (!driver) {
            OpenEngineGate();
            return SVMS_RESULT_NOT_INITIALIZED;
        }
        Seed(*driver);
        document = g_settings;
        for (const std::string& key : g_pendingRestart) {
            pending.push_back(key);
            if (NeedsHardRestart(key)) needHard.push_back(key);
        }
        for (const std::string& key : g_unsaved) {
            unsaved.push_back(key);
            SetValueAtKey(unsavedValues, key, ValueAtKey(g_settings, key));
        }
    }
    if ((!hard && !needHard.empty()) || (!hard && pending.empty())) {
        OpenEngineGate();
        return needHard.empty() ? SVMS_RESULT_OK : SVMS_RESULT_RESTART_REQUIRED;
    }

    // A front end closing the engine holds this lock while it waits for the
    // RuntimeLink thread, which may be the one asking for this restart.
    bool locked = false;
    for (DWORD start = GetTickCount(); !(locked = TryEnterCriticalSection(&g_frontendLock) != FALSE) &&
                                       GetTickCount() - start < 2000u;)
        Sleep(1);
    if (!locked) {
        OpenEngineGate();
        return SVMS_RESULT_BUSY;
    }
    uint32_t result = SVMS_RESULT_OK;
    Driver* driver = g_driver;
    if (!driver || !driver->initialized) {
        result = SVMS_RESULT_NOT_INITIALIZED;
    } else {
        // The whole document, not only the waiting keys: live values set
        // since the start play on after the restart.
        const EngineConfig before = driver->RunningConfig();
        EngineConfig next = before;
        if (!ApplyConfigJsonText(document.dump(), next)) {
            result = SVMS_RESULT_INVALID_ARGUMENT;
        } else {
            LOG("Engine restart (%s): %zu key(s)", hard ? "hard" : "soft", pending.size());
            driver->KeepRuntimeLink(true);
            driver->Shutdown();
            if (!StartEngine(*driver, next)) {
                // Back to what ran before; the pending keys stay pending.
                LOG("Engine restart failed; starting the previous configuration again");
                driver->Shutdown();
                StartEngine(*driver, before);
                result = SVMS_RESULT_INTERNAL_ERROR;
            }
            driver->KeepRuntimeLink(false);
        }
    }
    if (result == SVMS_RESULT_OK) {
        applied = pending;
        needHard.clear();
    }
    {
        // Shutdown forgot the document: what was not saved stays unsaved,
        // and after a failed restart the keys keep waiting.
        std::lock_guard<std::mutex> guard(g_settingsMutex);
        if (g_driver && g_driver->initialized) {
            Seed(*g_driver);
            for (const std::string& key : unsaved) {
                SetValueAtKey(g_settings, key, ValueAtKey(unsavedValues, key));
                g_unsaved.insert(key);
            }
            if (result != SVMS_RESULT_OK)
                for (const std::string& key : pending) g_pendingRestart.insert(key);
        }
    }
    LeaveCriticalSection(&g_frontendLock);
    OpenEngineGate();
    return result;
}

uint32_t EngineGetSetting(const std::string& key, std::string& valueJson) {
    SVMS_ENGINE_ENTER_WAIT();
    if (!FindSettingRow(key)) return SVMS_RESULT_UNSUPPORTED;
    Driver* driver = g_driver;
    if (!driver) return SVMS_RESULT_NOT_INITIALIZED;
    std::lock_guard<std::mutex> guard(g_settingsMutex);
    Seed(*driver);
    valueJson = ValueAtKey(g_settings, key).dump();
    return SVMS_RESULT_OK;
}

uint32_t EngineSetSetting(const std::string& key, const std::string& valueJson) {
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    const json value = json::parse(valueJson, nullptr, false);
    if (value.is_discarded()) return SVMS_RESULT_INVALID_ARGUMENT;
    const SettingRow* row = FindSettingRow(key);
    if (!row) return SVMS_RESULT_UNSUPPORTED;
    if (!SettingValueFits(*row, value)) return SVMS_RESULT_INVALID_ARGUMENT;
    {
        // Lists and objects are checked entry by entry by the config reader.
        json document = json::object();
        SetValueAtKey(document, key, value);
        EngineConfig scratch = EngineConfig::Default();
        if (!ApplyConfigJsonText(document.dump(), scratch)) return SVMS_RESULT_INVALID_ARGUMENT;
    }
    Driver* driver = g_driver;
    if (!driver) return SVMS_RESULT_NOT_INITIALIZED;
    std::lock_guard<std::mutex> guard(g_settingsMutex);
    Seed(*driver);
    const uint8_t core = driver->RunningConfig().v4Core ? kCoreV4 : kCoreV3;
    if ((row->cores & core) == 0u) return SVMS_RESULT_UNSUPPORTED;
    // A live value may have moved elsewhere (the configurator) since this
    // document saw it, so only restart keys skip a repeat.
    if (!row->encode && ValueAtKey(g_settings, key) == value)
        return g_pendingRestart.count(key) ? SVMS_RESULT_RESTART_REQUIRED : SVMS_RESULT_OK;

    RLResult result = RLResult::RestartRequired;
    if (row->encode) {
        RuntimeLinkCommandV2 base{};
        SVMS_LiveParams live{};
        live.struct_size = sizeof(live);
        live.struct_version = SVMS_STRUCT_VERSION_1;
        driver->GetLiveParams(&live);
        LiveFromApi(live, base.live);
        std::vector<RuntimeLinkCommandV2> commands;
        if (!row->encode(row->key, value, g_settings, base, commands))
            return SVMS_RESULT_INVALID_ARGUMENT;
        result = RLResult::Ok;
        for (const RuntimeLinkCommandV2& cmd : commands) {
            const RLResult one = RunCommand(*driver, cmd);
            if (one == RLResult::Ok) continue;
            result = one;
            if (one != RLResult::RestartRequired) break;
        }
    }
    if (result != RLResult::Ok && result != RLResult::RestartRequired)
        return ApiResultFromRL(result);
    SetValueAtKey(g_settings, key, value);
    g_unsaved.insert(key);
    if (result == RLResult::RestartRequired) g_pendingRestart.insert(key);
    return ApiResultFromRL(result);
}

uint32_t EngineSaveSettings() {
    std::lock_guard<std::mutex> guard(g_settingsMutex);
    if (!g_seeded) return g_driver ? SVMS_RESULT_OK : SVMS_RESULT_NOT_INITIALIZED;
    if (g_unsaved.empty()) return SVMS_RESULT_OK;
    json patch = json::object();
    for (const std::string& key : g_unsaved)
        SetValueAtKey(patch, key, ValueAtKey(g_settings, key));
    const std::string text = patch.dump();
    if (!PatchV3ConfigJson(text.data(), text.size())) return SVMS_RESULT_INTERNAL_ERROR;
    g_unsaved.clear();
    return SVMS_RESULT_OK;
}

std::string EngineRunningCore() {
    SVMS_ENGINE_ENTER_WAIT();
    const Driver* driver = g_driver;
    if (!driver) return std::string();
    return driver->RunningConfig().v4Core ? "v4" : "v3";
}

void ForgetEngineSettings() {
    std::lock_guard<std::mutex> guard(g_settingsMutex);
    g_seeded = false;
    g_settings = json();
    g_unsaved.clear();
    g_pendingRestart.clear();
}

} // namespace svms

#endif // !defined(SVMS_XP_COMPAT)
