// The SVMS API: named exports over the native and remote sessions.
//
// Every session handed out here wraps one session of the legacy table
// (SVMS_GetInterface for in-process engines, SVMS_Remote_Attach for another
// process), so events and lifetimes run through exactly the code the legacy
// table uses. Offline sessions additionally buffer timed events and convert
// them to frame offsets when the caller renders.

#include "synth/Config.h"
#include "synth/SettingsSchema.h"
#include "driver/DriverSettings.h"

#define SVMSAPI_NO_CLIENT_BINDERS
#include "frontends/SVMSAPI.h"
#include "frontends/FrontApi.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace svms::api {
namespace {

using json = nlohmann::json;

std::mutex g_sessionsMutex;
std::map<SVMS_Session, std::shared_ptr<ApiSession>> g_sessions;
// Starts far above the legacy tokens so a handle from one table is never
// mistaken for the other in a bug report.
SVMS_Session g_nextHandle = 0x5356000000000001ull;

SVMS_Result NestOptions(const json& flat, json& nested) {
    nested = json::object();
    for (auto it = flat.begin(); it != flat.end(); ++it) {
        const std::string& key = it.key();
        json* node = &nested;
        size_t start = 0;
        for (;;) {
            const size_t dot = key.find('.', start);
            const std::string part = key.substr(start, dot - start);
            if (part.empty()) return SVMS_RESULT_INVALID_ARGUMENT;
            if (dot == std::string::npos) {
                (*node)[part] = it.value();
                break;
            }
            json& child = (*node)[part];
            if (child.is_null()) child = json::object();
            if (!child.is_object()) return SVMS_RESULT_INVALID_ARGUMENT;
            node = &child;
            start = dot + 1;
        }
    }
    return SVMS_RESULT_OK;
}

uint64_t NanosecondsToFrame(uint64_t ns, uint32_t rate) {
    return (ns / 1000000000ull) * rate +
           ((ns % 1000000000ull) * rate) / 1000000000ull;
}

uint64_t FrameToNanoseconds(uint64_t frame, uint32_t rate) {
    if (!rate) return 0u;
    return (frame / rate) * 1000000000ull +
           ((frame % rate) * 1000000000ull) / rate;
}

SVMS_Result OpenOffline(const json& options, ApiSession& session) {
    EngineConfig cfg = EngineConfig::Default();
    json nested;
    if (NestOptions(options, nested) != SVMS_RESULT_OK)
        return SVMS_RESULT_INVALID_ARGUMENT;
    std::string warning;
    if (!ApplyConfigJsonText(nested.dump(), cfg, &warning))
        return SVMS_RESULT_INVALID_ARGUMENT;
    const std::vector<std::wstring> fonts = ResolveV3SoundFontPaths(cfg);
    if (fonts.empty()) return SVMS_RESULT_LOAD_FAILED;

    SVMS_OfflineSessionConfig config{};
    config.struct_size = sizeof(config);
    config.struct_version = SVMS_STRUCT_VERSION_1;
    config.session_kind = SVMS_SESSION_OFFLINE_RENDER;
    config.sample_rate = cfg.sampleRate;
    config.max_voices = cfg.maxVoices;
    config.render_threads = cfg.renderThreads;
    config.shards = cfg.shards;
    config.gpu_api = cfg.gpuApi;
    config.max_block_frames = (std::max)(16u, cfg.bufferFrames);
    config.render_backend = SVMS_RENDER_BACKEND_AUTO;
    config.limiter_enabled = cfg.limiterEnabled ? 1u : 0u;
    config.limiter_algorithm = cfg.limiterAlgorithm == LimiterAlgorithm::Adaptive
        ? SVMS_LIMITER_ADAPTIVE : SVMS_LIMITER_CLASSIC;
    config.master_volume = cfg.masterVolume;
    config.limiter_threshold = cfg.limiterThreshold;
    config.limiter_lookahead_ms = cfg.limiterLookaheadMs;
    config.limiter_attack_ms = cfg.limiterAttackMs;
    config.limiter_release_ms = cfg.limiterReleaseMs;

    std::vector<std::string> paths;
    for (const std::wstring& font : fonts) paths.push_back(WideToUtf8Path(font));
    const SVMS_Result created = session.table.create_offline_session(
        &config, paths.front().c_str(), &session.inner);
    if (created != SVMS_RESULT_OK) return created;
    if (paths.size() > 1u && session.table.set_offline_soundfonts) {
        std::vector<const char*> list;
        for (const std::string& p : paths) list.push_back(p.c_str());
        const SVMS_Result stacked = session.table.set_offline_soundfonts(
            session.inner, list.data(), static_cast<uint32_t>(list.size()));
        if (stacked != SVMS_RESULT_OK) {
            session.table.destroy_session(session.inner);
            return stacked;
        }
    }
    session.sampleRate = cfg.sampleRate;
    session.maxBlockFrames = config.max_block_frames;
    session.settings = json::parse(MakeConfigJsonText(cfg));
    return SVMS_RESULT_OK;
}

SVMS_Result GetSessionSetting(ApiSession& session, const std::string& key, std::string& out) {
    if (!FindSettingRow(key)) return SVMS_RESULT_UNSUPPORTED;
    std::lock_guard<std::mutex> guard(session.mutex);
    out = ValueAtKey(session.settings, key).dump();
    return SVMS_RESULT_OK;
}

// An offline session swaps its SoundFont stack and channel pins between
// renders; every other key waits for the session's restart.
SVMS_Result SetSessionSetting(ApiSession& session, const std::string& key,
                              const std::string& text) {
    const json value = json::parse(text, nullptr, false);
    if (value.is_discarded()) return SVMS_RESULT_INVALID_ARGUMENT;
    const SettingRow* row = FindSettingRow(key);
    if (!row) return SVMS_RESULT_UNSUPPORTED;
    if (!SettingValueFits(*row, value)) return SVMS_RESULT_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> guard(session.mutex);
    json next = session.settings;
    SetValueAtKey(next, key, value);
    EngineConfig cfg = EngineConfig::Default();
    if (!ApplyConfigJsonText(next.dump(), cfg)) return SVMS_RESULT_INVALID_ARGUMENT;
    if (ValueAtKey(session.settings, key) == value)
        return session.pendingRestart.count(key) ? SVMS_RESULT_RESTART_REQUIRED
                                                 : SVMS_RESULT_OK;
    if (key == "synth.soundfont" || key == "synth.soundfonts") {
        const std::vector<std::wstring> fonts = ResolveV3SoundFontPaths(cfg);
        if (fonts.empty()) return SVMS_RESULT_LOAD_FAILED;
        if (!session.table.set_offline_soundfonts) return SVMS_RESULT_UNSUPPORTED;
        std::vector<std::string> paths;
        for (const std::wstring& font : fonts) paths.push_back(WideToUtf8Path(font));
        std::vector<const char*> list;
        for (const std::string& path : paths) list.push_back(path.c_str());
        if (session.table.set_offline_soundfonts(session.inner, list.data(),
                static_cast<uint32_t>(list.size())) != SVMS_RESULT_OK)
            return SVMS_RESULT_LOAD_FAILED;
    } else if (key == "synth.soundfont_channels") {
        if (!session.table.set_offline_channel_soundfont) return SVMS_RESULT_UNSUPPORTED;
        for (uint32_t ch = 0; ch < 16u; ++ch) {
            const SVMS_Result r = session.table.set_offline_channel_soundfont(
                session.inner, ch, cfg.soundFontChannels[ch]);
            if (r != SVMS_RESULT_OK) return r;
        }
    } else {
        session.settings = std::move(next);
        session.pendingRestart.insert(key);
        return SVMS_RESULT_RESTART_REQUIRED;
    }
    session.settings = std::move(next);
    return SVMS_RESULT_OK;
}

// One telemetry record for any session kind. Offline sessions fill only the
// counters their engine keeps; `core` is "" when the session cannot tell.
SVMS_Result ReadTelemetry(ApiSession& session, SVMS_TelemetryV3& t, bool& offline,
                          std::string& core) {
    t = SVMS_TelemetryV3{};
    t.struct_size = sizeof(t);
    t.struct_version = SVMS_STRUCT_VERSION_1;
    offline = session.kind == SVMS_OPEN_OFFLINE;
    if (offline) {
        if (!session.table.get_offline_telemetry) return SVMS_RESULT_UNSUPPORTED;
        SVMS_OfflineTelemetry o{};
        o.struct_size = sizeof(o);
        o.struct_version = SVMS_STRUCT_VERSION_1;
        const SVMS_Result r = session.table.get_offline_telemetry(session.inner, &o);
        if (r != SVMS_RESULT_OK) return r;
        t.census.active_voices = o.active_voices;
        t.census.free_voices = o.free_voices;
        t.census.voice_steals = o.voice_steals;
        t.census.sample_rate = o.sample_rate;
        t.census.buffer_frames = o.max_block_frames;
        t.census.submitted_events = o.submitted_events;
        core = "v3";
        return SVMS_RESULT_OK;
    }
    if (!session.table.get_telemetry_v3) return SVMS_RESULT_UNSUPPORTED;
    const SVMS_Result r = session.table.get_telemetry_v3(session.inner, &t);
    if (r != SVMS_RESULT_OK) return r;
    core.clear();
#if !defined(SVMS_XP_COMPAT)
    if (session.kind == SVMS_OPEN_SHARED) core = EngineRunningCore();
#endif
    return SVMS_RESULT_OK;
}

bool MetricAvailable(const MetricRow& row, bool offline, const std::string& core) {
    if (offline && !row.offline) return false;
    if (core.empty()) return true;
    return (row.cores & (core == "v4" ? kCoreV4 : kCoreV3)) != 0u;
}

// A comma list of ids; an entry ending in '.' takes every id it starts.
bool MetricWanted(const char* filter, const std::string& id) {
    if (!filter || !*filter) return true;
    const std::string list = filter;
    size_t start = 0;
    while (start <= list.size()) {
        size_t end = list.find(',', start);
        if (end == std::string::npos) end = list.size();
        std::string entry = list.substr(start, end - start);
        entry.erase(0, entry.find_first_not_of(' '));
        entry.erase(entry.find_last_not_of(' ') + 1);
        if (!entry.empty() && (entry.back() == '.' ? id.compare(0, entry.size(), entry) == 0
                                                   : id == entry))
            return true;
        start = end + 1;
    }
    return false;
}

SVMS_Result AddOfflineEvents(ApiSession& session, const SVMS_TimedEvent* events,
                             uint32_t count, bool now) {
    std::lock_guard<std::mutex> guard(session.mutex);
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t frame = now
            ? session.renderedFrames
            : NanosecondsToFrame(events[i].time_ns, session.sampleRate);
        session.pending.push_back({frame, events[i].message});
    }
    return SVMS_RESULT_OK;
}

} // namespace

std::shared_ptr<ApiSession> FindApiSession(SVMS_Session handle) {
    std::lock_guard<std::mutex> guard(g_sessionsMutex);
    const auto it = g_sessions.find(handle);
    return it == g_sessions.end() ? nullptr : it->second;
}

SVMS_Result CopyText(const std::string& text, char* out, uint32_t* inoutBytes) {
    if (!inoutBytes) return SVMS_RESULT_INVALID_ARGUMENT;
    const uint32_t needed = static_cast<uint32_t>(text.size() + 1u);
    if (!out || *inoutBytes < needed) {
        *inoutBytes = needed;
        return SVMS_RESULT_BUFFER_TOO_SMALL;
    }
    std::memcpy(out, text.c_str(), needed);
    *inoutBytes = needed;
    return SVMS_RESULT_OK;
}

} // namespace svms::api

using svms::api::ApiSession;
using svms::api::FindApiSession;

extern "C" {

SVMS_Result SVMS_CALL SVMS_Open(uint32_t kind, const char* optionsJson,
                                SVMS_Session* outSession) {
    using namespace svms::api;
    if (!outSession) return SVMS_RESULT_INVALID_ARGUMENT;
    *outSession = 0u;
    json options = json::object();
    if (optionsJson && *optionsJson) {
        options = json::parse(optionsJson, nullptr, false);
        if (options.is_discarded() || !options.is_object())
            return SVMS_RESULT_INVALID_ARGUMENT;
    }

    auto session = std::make_shared<ApiSession>();
    session->kind = kind;
    SVMS_Result result = SVMS_RESULT_INVALID_ARGUMENT;
    switch (kind) {
    case SVMS_OPEN_SHARED:
    case SVMS_OPEN_OFFLINE:
        result = SVMS_GetInterface(SVMS_ABI_VERSION_1, sizeof(session->table),
                                   &session->table);
        if (result != SVMS_RESULT_OK) return result;
        if (kind == SVMS_OPEN_SHARED)
            result = session->table.create_session(nullptr, &session->inner);
        else
            result = OpenOffline(options, *session);
        break;
    case SVMS_OPEN_ISOLATED:
        // The Windows engine is one per process; private realtime engines
        // exist only where the legacy table offers them.
        result = SVMS_GetInterface(SVMS_ABI_VERSION_1, sizeof(session->table),
                                   &session->table);
        if (result != SVMS_RESULT_OK) return result;
        if (!session->table.create_realtime_session) return SVMS_RESULT_UNSUPPORTED;
        result = SVMS_RESULT_UNSUPPORTED;
        break;
    case SVMS_OPEN_REMOTE: {
        const auto pid = options.find("pid");
        if (pid == options.end() || !pid->is_number_unsigned())
            return SVMS_RESULT_INVALID_ARGUMENT;
        result = SVMS_Remote_Attach(pid->get<uint32_t>(), sizeof(session->table),
                                    &session->table, &session->inner);
        break;
    }
    default:
        return SVMS_RESULT_INVALID_ARGUMENT;
    }
    if (result != SVMS_RESULT_OK) return result;

    std::lock_guard<std::mutex> guard(g_sessionsMutex);
    const SVMS_Session handle = g_nextHandle++;
    g_sessions.emplace(handle, std::move(session));
    *outSession = handle;
    return SVMS_RESULT_OK;
}

SVMS_Result SVMS_CALL SVMS_Close(SVMS_Session handle) {
    std::shared_ptr<ApiSession> session;
    {
        std::lock_guard<std::mutex> guard(svms::api::g_sessionsMutex);
        const auto it = svms::api::g_sessions.find(handle);
        if (it == svms::api::g_sessions.end()) return SVMS_RESULT_NOT_INITIALIZED;
        session = std::move(it->second);
        svms::api::g_sessions.erase(it);
    }
    return session->table.destroy_session(session->inner);
}

SVMS_Result SVMS_CALL SVMS_ListHosts(char* outJson, uint32_t* inoutBytes) {
    SVMS_HostInfo hosts[16]{};
    for (SVMS_HostInfo& host : hosts) {
        host.struct_size = sizeof(host);
        host.struct_version = SVMS_STRUCT_VERSION_1;
    }
    const uint32_t count = SVMS_Remote_EnumerateHosts(hosts, 16u);
    nlohmann::json list = nlohmann::json::array();
    for (uint32_t i = 0; i < count && i < 16u; ++i) {
        nlohmann::json host{{"pid", hosts[i].pid}, {"alive", hosts[i].fresh != 0u}};
        if (hosts[i].has_version_identity)
            host["version"] = std::to_string(hosts[i].product_major) + "." +
                std::to_string(hosts[i].product_minor) + "." +
                std::to_string(hosts[i].product_patch);
        list.push_back(std::move(host));
    }
    return svms::api::CopyText(list.dump(), outJson, inoutBytes);
}

SVMS_Result SVMS_CALL SVMS_Render(SVMS_Session handle, float* left, float* right,
                                  uint32_t frames) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (session->kind != SVMS_OPEN_OFFLINE) return SVMS_RESULT_UNSUPPORTED;
    if (!left || !right) return SVMS_RESULT_INVALID_ARGUMENT;
    std::lock_guard<std::mutex> guard(session->mutex);
    std::stable_sort(session->pending.begin(), session->pending.end(),
                     [](const auto& a, const auto& b) { return a.frame < b.frame; });
    // The engine renders at most maxBlockFrames per call; longer requests are
    // cut into blocks, each with the events that fall inside it.
    std::vector<SVMS_OfflineEvent> due;
    size_t used = 0;
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t n = (std::min)(frames - done, session->maxBlockFrames);
        const uint64_t begin = session->renderedFrames;
        const uint64_t end = begin + n;
        due.clear();
        size_t next = used;
        for (; next < session->pending.size() && session->pending[next].frame < end; ++next) {
            const auto& event = session->pending[next];
            SVMS_OfflineEvent out{};
            out.frame_offset = event.frame > begin
                ? static_cast<uint32_t>(event.frame - begin) : 0u;
            out.packed_message = event.message;
            due.push_back(out);
        }
        const SVMS_Result result = session->table.render_offline(
            session->inner, due.data(), static_cast<uint32_t>(due.size()), left + done,
            right + done, n);
        if (result != SVMS_RESULT_OK) {
            session->pending.erase(session->pending.begin(),
                                   session->pending.begin() + static_cast<ptrdiff_t>(used));
            return result;
        }
        used = next;
        session->renderedFrames = end;
        done += n;
    }
    session->pending.erase(session->pending.begin(),
                           session->pending.begin() + static_cast<ptrdiff_t>(used));
    return SVMS_RESULT_OK;
}

SVMS_Result SVMS_CALL SVMS_SendShort(SVMS_Session handle, uint32_t message) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (session->kind == SVMS_OPEN_OFFLINE) {
        const SVMS_TimedEvent event{0u, message, 0u};
        return svms::api::AddOfflineEvents(*session, &event, 1u, true);
    }
    if (!session->table.send_short) return SVMS_RESULT_UNSUPPORTED;
    return session->table.send_short(session->inner, message);
}

SVMS_Result SVMS_CALL SVMS_SendShortBatch(SVMS_Session handle, const uint32_t* messages,
                                          uint32_t count) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!messages && count) return SVMS_RESULT_INVALID_ARGUMENT;
    if (session->kind == SVMS_OPEN_OFFLINE) {
        std::vector<SVMS_TimedEvent> events(count);
        for (uint32_t i = 0; i < count; ++i) events[i] = {0u, messages[i], 0u};
        return svms::api::AddOfflineEvents(*session, events.data(), count, true);
    }
    if (!session->table.send_short_batch) return SVMS_RESULT_UNSUPPORTED;
    thread_local std::vector<SVMS_ShortEvent> batch;
    batch.resize(count);
    for (uint32_t i = 0; i < count; ++i) batch[i] = {0u, messages[i], 0u};
    return session->table.send_short_batch(session->inner, batch.data(), count);
}

SVMS_Result SVMS_CALL SVMS_SendTimedBatch(SVMS_Session handle, const SVMS_TimedEvent* events,
                                          uint32_t count) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!events && count) return SVMS_RESULT_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < count; ++i)
        if (events[i].reserved) return SVMS_RESULT_INVALID_ARGUMENT;
    if (session->kind == SVMS_OPEN_OFFLINE)
        return svms::api::AddOfflineEvents(*session, events, count, false);
    if (!session->table.send_timed_short_batch) return SVMS_RESULT_UNSUPPORTED;
    thread_local std::vector<SVMS_TimedShortEvent> batch;
    batch.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        batch[i] = SVMS_TimedShortEvent{};
        batch[i].timestamp = events[i].time_ns;
        batch[i].packed_message = events[i].message;
        batch[i].timestamp_domain = SVMS_TIMESTAMP_MONOTONIC_NS;
    }
    return session->table.send_timed_short_batch(session->inner, batch.data(), count);
}

SVMS_Result SVMS_CALL SVMS_SendSysEx(SVMS_Session handle, const uint8_t* data, uint32_t size) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (session->kind == SVMS_OPEN_OFFLINE || !session->table.send_system_exclusive)
        return SVMS_RESULT_UNSUPPORTED;
    return session->table.send_system_exclusive(session->inner, data, size);
}

SVMS_Result SVMS_CALL SVMS_SendMidiStream(SVMS_Session handle, const uint8_t* data,
                                          uint32_t size) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (session->kind == SVMS_OPEN_OFFLINE || !session->table.send_midi_stream)
        return SVMS_RESULT_UNSUPPORTED;
    return session->table.send_midi_stream(session->inner, data, size);
}

SVMS_Result SVMS_CALL SVMS_Reset(SVMS_Session handle) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!session->table.reset) return SVMS_RESULT_UNSUPPORTED;
    return session->table.reset(session->inner);
}

SVMS_Result SVMS_CALL SVMS_Panic(SVMS_Session handle) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!session->table.panic) return SVMS_RESULT_UNSUPPORTED;
    return session->table.panic(session->inner);
}

SVMS_Result SVMS_CALL SVMS_GetClock(SVMS_Session handle, uint64_t* nowNs) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!nowNs) return SVMS_RESULT_INVALID_ARGUMENT;
    if (session->kind == SVMS_OPEN_OFFLINE) {
        std::lock_guard<std::mutex> guard(session->mutex);
        *nowNs = svms::api::FrameToNanoseconds(session->renderedFrames,
                                               session->sampleRate);
        return SVMS_RESULT_OK;
    }
    if (!session->table.get_monotonic_clock) return SVMS_RESULT_UNSUPPORTED;
    return session->table.get_monotonic_clock(nowNs);
}

// Settings: shared sessions speak for the process engine.
SVMS_Result SVMS_CALL SVMS_Get(SVMS_Session handle, const char* key, char* outJson,
                               uint32_t* inoutBytes) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!key || !inoutBytes) return SVMS_RESULT_INVALID_ARGUMENT;
    std::string text;
    SVMS_Result result = SVMS_RESULT_UNSUPPORTED;
    if (session->kind == SVMS_OPEN_OFFLINE)
        result = svms::api::GetSessionSetting(*session, key, text);
#if !defined(SVMS_XP_COMPAT)
    if (session->kind == SVMS_OPEN_SHARED)
        result = static_cast<SVMS_Result>(svms::EngineGetSetting(key, text));
#endif
    if (result != SVMS_RESULT_OK) return result;
    return svms::api::CopyText(text, outJson, inoutBytes);
}

SVMS_Result SVMS_CALL SVMS_Set(SVMS_Session handle, const char* key, const char* valueJson) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!key || !valueJson) return SVMS_RESULT_INVALID_ARGUMENT;
    if (session->kind == SVMS_OPEN_OFFLINE)
        return svms::api::SetSessionSetting(*session, key, valueJson);
#if !defined(SVMS_XP_COMPAT)
    if (session->kind == SVMS_OPEN_SHARED)
        return static_cast<SVMS_Result>(svms::EngineSetSetting(key, valueJson));
#endif
    return SVMS_RESULT_UNSUPPORTED;
}

SVMS_Result SVMS_CALL SVMS_Save(SVMS_Session handle) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
#if !defined(SVMS_XP_COMPAT)
    if (session->kind == SVMS_OPEN_SHARED)
        return static_cast<SVMS_Result>(svms::EngineSaveSettings());
#endif
    return SVMS_RESULT_UNSUPPORTED;
}

SVMS_Result SVMS_CALL SVMS_GetMetrics(SVMS_Session handle, const char* filter,
                                      char* outJson, uint32_t* inoutBytes) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!inoutBytes) return SVMS_RESULT_INVALID_ARGUMENT;
    SVMS_TelemetryV3 t;
    bool offline = false;
    std::string core;
    const SVMS_Result r = svms::api::ReadTelemetry(*session, t, offline, core);
    if (r != SVMS_RESULT_OK) return r;
    nlohmann::json metrics = nlohmann::json::object();
    size_t count = 0;
    const svms::MetricRow* rows = svms::AllMetrics(&count);
    for (size_t i = 0; i < count; ++i)
        if (svms::api::MetricAvailable(rows[i], offline, core) &&
            svms::api::MetricWanted(filter, rows[i].id))
            metrics[rows[i].id] = rows[i].read(t);
    t.soundfont_name[sizeof(t.soundfont_name) - 1] = '\0';
    const nlohmann::json out{{"core", core}, {"soundfont", std::string(t.soundfont_name)},
                             {"metrics", std::move(metrics)}};
    return svms::api::CopyText(out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace),
                               outJson, inoutBytes);
}

SVMS_Result SVMS_CALL SVMS_GetMetric(SVMS_Session handle, const char* id, double* outValue) {
    const auto session = FindApiSession(handle);
    if (!session) return SVMS_RESULT_NOT_INITIALIZED;
    if (!id || !outValue) return SVMS_RESULT_INVALID_ARGUMENT;
    const svms::MetricRow* row = svms::FindMetricRow(id);
    if (!row) return SVMS_RESULT_UNSUPPORTED;
    SVMS_TelemetryV3 t;
    bool offline = false;
    std::string core;
    const SVMS_Result r = svms::api::ReadTelemetry(*session, t, offline, core);
    if (r != SVMS_RESULT_OK) return r;
    if (!svms::api::MetricAvailable(*row, offline, core)) return SVMS_RESULT_UNSUPPORTED;
    *outValue = row->read(t);
    return SVMS_RESULT_OK;
}

// The schema is the engine's own table: session 0 asks without opening one.
SVMS_Result SVMS_CALL SVMS_GetSchema(SVMS_Session handle, const char* maxVersion,
                                     char* outJson, uint32_t* inoutBytes) {
    if (!inoutBytes) return SVMS_RESULT_INVALID_ARGUMENT;
    if (handle != 0 && !FindApiSession(handle)) return SVMS_RESULT_NOT_INITIALIZED;
    return svms::api::CopyText(svms::SchemaJson(maxVersion), outJson, inoutBytes);
}

} // extern "C"
