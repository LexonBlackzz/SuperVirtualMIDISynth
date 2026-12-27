// Tests for the SVMS API (frontends/SVMSAPI.h), driven through the real DLL
// with the device-free test output and an isolated configuration.
//   svms_api_tests <path to SVMSAPI.dll> <mode>
// Each mode runs in its own process because the shared engine is one per
// process and some modes change its configuration.
#include <windows.h>

#include "frontends/SVMSAPI.h"

#include "include/svmsapi.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__,    \
                         #cond);                                                     \
            ++g_failures;                                                            \
        }                                                                            \
    } while (0)

// ---- a one-sample looping SoundFont --------------------------------------


void Put16(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>(v));
    b.push_back(static_cast<uint8_t>(v >> 8));
}
void Put32(std::vector<uint8_t>& b, uint32_t v) {
    Put16(b, v & 0xFFFFu);
    Put16(b, v >> 16);
}
void PutName(std::vector<uint8_t>& b, const char* name) {
    char n[20] = {};
    std::strncpy(n, name, 19);
    b.insert(b.end(), n, n + 20);
}
std::vector<uint8_t> Chunk(const char* id, const std::vector<uint8_t>& body) {
    std::vector<uint8_t> c(id, id + 4);
    Put32(c, static_cast<uint32_t>(body.size()));
    c.insert(c.end(), body.begin(), body.end());
    if (body.size() & 1u) c.push_back(0);
    return c;
}
std::vector<uint8_t> List(const char* type, const std::vector<std::vector<uint8_t>>& chunks) {
    std::vector<uint8_t> body(type, type + 4);
    for (const auto& c : chunks) body.insert(body.end(), c.begin(), c.end());
    return Chunk("LIST", body);
}

bool WriteTestSoundFont(const std::string& path) {
    const uint32_t frames = 2000;
    std::vector<uint8_t> smpl;
    for (uint32_t i = 0; i < frames + 46; ++i) {
        const double s = i < frames ? std::sin(i * 2.0 * 3.14159265358979 / 100.0) : 0.0;
        Put16(smpl, static_cast<uint16_t>(static_cast<int16_t>(s * 12000.0)));
    }
    std::vector<uint8_t> ifil, inam, phdr, pbag, pmod, pgen, inst, ibag, imod, igen, shdr;
    Put16(ifil, 2); Put16(ifil, 1);
    inam = {'t', 0};
    PutName(phdr, "p"); Put16(phdr, 0); Put16(phdr, 0); Put16(phdr, 0);
    Put32(phdr, 0); Put32(phdr, 0); Put32(phdr, 0);
    PutName(phdr, "EOP"); Put16(phdr, 0); Put16(phdr, 0); Put16(phdr, 1);
    Put32(phdr, 0); Put32(phdr, 0); Put32(phdr, 0);
    Put16(pbag, 0); Put16(pbag, 0); Put16(pbag, 1); Put16(pbag, 0);
    pmod.assign(10, 0);
    Put16(pgen, 41); Put16(pgen, 0);   // instrument 0
    Put16(pgen, 0); Put16(pgen, 0);
    PutName(inst, "i"); Put16(inst, 0);
    PutName(inst, "EOI"); Put16(inst, 1);
    Put16(ibag, 0); Put16(ibag, 0); Put16(ibag, 2); Put16(ibag, 0);
    imod.assign(10, 0);
    Put16(igen, 54); Put16(igen, 1);   // loop continuously
    Put16(igen, 53); Put16(igen, 0);   // sample 0
    Put16(igen, 0); Put16(igen, 0);
    PutName(shdr, "s"); Put32(shdr, 0); Put32(shdr, frames); Put32(shdr, 100);
    Put32(shdr, 1900); Put32(shdr, 44100); shdr.push_back(60); shdr.push_back(0);
    Put16(shdr, 0); Put16(shdr, 1);
    PutName(shdr, "EOS"); Put32(shdr, 0); Put32(shdr, 0); Put32(shdr, 0); Put32(shdr, 0);
    Put32(shdr, 0); shdr.push_back(0); shdr.push_back(0); Put16(shdr, 0); Put16(shdr, 0);

    std::vector<uint8_t> body{'s', 'f', 'b', 'k'};
    for (const auto& part :
         {List("INFO", {Chunk("ifil", ifil), Chunk("INAM", inam)}),
          List("sdta", {Chunk("smpl", smpl)}),
          List("pdta", {Chunk("phdr", phdr), Chunk("pbag", pbag), Chunk("pmod", pmod),
                        Chunk("pgen", pgen), Chunk("inst", inst), Chunk("ibag", ibag),
                        Chunk("imod", imod), Chunk("igen", igen), Chunk("shdr", shdr)})})
        body.insert(body.end(), part.begin(), part.end());
    const std::vector<uint8_t> riff = Chunk("RIFF", body);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(riff.data(), 1, riff.size(), f) == riff.size();
    std::fclose(f);
    return ok;
}

// ---- environment ---------------------------------------------------------

std::string g_dir;
std::string g_sf2;
std::string g_config;

void WriteFile(const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fwrite(text.data(), 1, text.size(), f);
    std::fclose(f);
}

std::string JsonPath(const std::string& path) {
    std::string out;
    for (char c : path) {
        if (c == '\\') out += "\\\\";
        else out += c;
    }
    return out;
}

bool Prepare(const char* mode) {
    char temp[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, temp);
    g_dir = std::string(temp) + "svms_api_" + mode + "_" +
            std::to_string(GetCurrentProcessId()) + "\\";
    CreateDirectoryA(g_dir.c_str(), nullptr);
    g_sf2 = g_dir + "api_test.sf2";
    g_config = g_dir + "config.json";
    if (!WriteTestSoundFont(g_sf2)) return false;
    // (v4 with a GPU setting left over from v3)
    const std::string core = std::string(mode) == "actions_v4" ? "\"core\": \"v4\", \"gpu_api\": 3" : "\"core\": \"v3\"";
    WriteFile(g_config, "{\"schema_version\": 1, \"synth\": {" + core + ", \"soundfont\": \"" +
                            JsonPath(g_sf2) + "\"}}\n");
    SetEnvironmentVariableA("SVMS_TEST_LOCAL_CONFIG_PATH", g_config.c_str());
    SetEnvironmentVariableA("SVMS_TEST_CONFIG_PATH", g_config.c_str());
    SetEnvironmentVariableA("SVMS_TEST_FAKE_AUDIO", "1");
    return true;
}

float Peak(const std::vector<float>& v) {
    float peak = 0.0f;
    for (float x : v) peak = (std::max)(peak, std::fabs(x));
    return peak;
}

// ---- sessions and events --------------------------------------------------

void OpenCloseShared() {
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) == SVMS_RESULT_OK);
    CHECK(s != 0);
    CHECK(SVMS_SendShort(s, 0x7F3C90u) == SVMS_RESULT_OK);
    uint64_t now = 0;
    CHECK(SVMS_GetClock(s, &now) == SVMS_RESULT_OK && now > 0u);
    const uint32_t batch[2] = {0x7F4090u, 0x004090u};
    CHECK(SVMS_SendShortBatch(s, batch, 2u) == SVMS_RESULT_OK);
    const SVMS_TimedEvent timed{now + 1000000u, 0x003C90u, 0u};
    CHECK(SVMS_SendTimedBatch(s, &timed, 1u) == SVMS_RESULT_OK);
    const SVMS_TimedEvent bad{now, 0x003C90u, 1u};
    CHECK(SVMS_SendTimedBatch(s, &bad, 1u) == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Reset(s) == SVMS_RESULT_OK);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
    CHECK(SVMS_Close(s) == SVMS_RESULT_NOT_INITIALIZED);
    CHECK(SVMS_SendShort(s, 0x7F3C90u) == SVMS_RESULT_NOT_INITIALIZED);
    CHECK(SVMS_SendShort(0xDEADBEEFull, 0x7F3C90u) == SVMS_RESULT_NOT_INITIALIZED);
    CHECK(SVMS_Render(s, nullptr, nullptr, 0u) == SVMS_RESULT_NOT_INITIALIZED);
}

SVMS_Session OpenOffline(const std::string& extra) {
    const std::string options = "{\"audio.sample_rate\": 48000, \"synth.soundfont\": \"" +
                                JsonPath(g_sf2) + "\"" + extra + "}";
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_OFFLINE, options.c_str(), &s) == SVMS_RESULT_OK);
    return s;
}

void OfflineRenderMakesSound() {
    const SVMS_Session s = OpenOffline("");
    if (!s) return;
    const SVMS_TimedEvent events[2] = {{0u, 0x7F3C90u, 0u}, {500000000u, 0x003C80u, 0u}};
    CHECK(SVMS_SendTimedBatch(s, events, 2u) == SVMS_RESULT_OK);
    std::vector<float> left(48000), right(48000);
    CHECK(SVMS_Render(s, left.data(), right.data(), 48000u) == SVMS_RESULT_OK);
    CHECK(Peak(left) > 1e-3f);
    uint64_t now = 0;
    CHECK(SVMS_GetClock(s, &now) == SVMS_RESULT_OK);
    CHECK(now == 1000000000u);
    // Released and silent a second later.
    std::vector<float> l2(48000), r2(48000);
    CHECK(SVMS_Render(s, l2.data(), r2.data(), 48000u) == SVMS_RESULT_OK);
    CHECK(Peak(std::vector<float>(l2.end() - 4800, l2.end())) < 1e-4f);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
}

void UnknownOpenKeyIgnored() {
    const SVMS_Session s = OpenOffline(", \"future.key\": 1");
    if (s) CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
    SVMS_Session bad = 0;
    CHECK(SVMS_Open(SVMS_OPEN_OFFLINE, "{\"audio.sample_rate\": \"fast\"}", &bad) ==
          SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Open(SVMS_OPEN_OFFLINE, "not json", &bad) == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Open(99u, nullptr, &bad) == SVMS_RESULT_INVALID_ARGUMENT);
}

// ---- the schema ---------------------------------------------------------

void GetSchemaThroughDll() {
    uint32_t bytes = 0;
    CHECK(SVMS_GetSchema(0, nullptr, nullptr, &bytes) == SVMS_RESULT_BUFFER_TOO_SMALL);
    CHECK(bytes > 1000u);
    std::string text(bytes, '\0');
    CHECK(SVMS_GetSchema(0, nullptr, &text[0], &bytes) == SVMS_RESULT_OK);
    const nlohmann::json schema = nlohmann::json::parse(text.c_str(), nullptr, false);
    CHECK(schema.is_object() && schema["settings"].is_array());
    bool sawCore = false;
    for (const auto& row : schema["settings"]) {
        if (row["id"] != "synth.core") continue;
        sawCore = true;
        CHECK(row["cores"] == nlohmann::json::array({"v3", "v4"}));
        CHECK(row["type"] == "enum" && row["live"] == false);
    }
    CHECK(sawCore);
    bytes = static_cast<uint32_t>(text.size());
    CHECK(SVMS_GetSchema(0, "0.1.0", &text[0], &bytes) == SVMS_RESULT_OK);
    const nlohmann::json old = nlohmann::json::parse(text.c_str(), nullptr, false);
    CHECK(old.is_object() && old["settings"].empty());
    // A session handle that is not open is refused; 0 means "the engine".
    CHECK(SVMS_GetSchema(0xDEADBEEFull, nullptr, nullptr, &bytes) ==
          SVMS_RESULT_NOT_INITIALIZED);
    CHECK(SVMS_GetSchema(0, nullptr, nullptr, nullptr) == SVMS_RESULT_INVALID_ARGUMENT);
}

// ---- settings on the shared engine ----------------------------------------

std::string GetText(SVMS_Session s, const char* key) {
    char buffer[4096] = {};
    uint32_t bytes = sizeof(buffer);
    if (SVMS_Get(s, key, buffer, &bytes) != SVMS_RESULT_OK) return "<error>";
    return buffer;
}

std::string ReadFileText(const std::string& path) {
    std::string text;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        char chunk[4096];
        size_t n;
        while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, n);
        std::fclose(f);
    }
    return text;
}

// The live mixing state through the old table, the way the configurator
// reads and writes it. `set` < 0 only reads; the read waits (the change lands
// at the next audio block) until the volume is `expect`.
float LegacyMasterVolume(HMODULE dll, float expect, float set = -1.0f) {
    const auto getInterface = reinterpret_cast<decltype(&SVMS_GetInterface)>(
        GetProcAddress(dll, "SVMS_GetInterface"));
    SVMS_Interface table{};
    if (!getInterface ||
        getInterface(SVMS_ABI_VERSION_1, sizeof(table), &table) != SVMS_RESULT_OK)
        return -1.0f;
    SVMS_Session legacy = 0;
    if (table.create_session(nullptr, &legacy) != SVMS_RESULT_OK) return -1.0f;
    SVMS_LiveParams live{};
    live.struct_size = sizeof(live);
    live.struct_version = SVMS_STRUCT_VERSION_1;
    if (set >= 0.0f && table.get_live_params(legacy, &live) == SVMS_RESULT_OK) {
        live.master_volume = set;
        table.set_live_params(legacy, SVMS_LIVE_GROUP_MASTER, &live);
    }
    float volume = -1.0f;
    for (int i = 0; i < 100 && volume != expect; ++i) {
        if (table.get_live_params(legacy, &live) == SVMS_RESULT_OK) volume = live.master_volume;
        if (volume != expect) Sleep(10);
    }
    table.destroy_session(legacy);
    return volume;
}

void SettingsOnSharedEngine(HMODULE dll) {
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) == SVMS_RESULT_OK);
    if (!s) return;

    // SetLiveKeyApplies
    CHECK(SVMS_Set(s, "synth.master_volume", "0.25") == SVMS_RESULT_OK);
    CHECK(GetText(s, "synth.master_volume") == "0.25");
    CHECK(LegacyMasterVolume(dll, 0.25f) == 0.25f);
    CHECK(SVMS_Set(s, "reverb.mix", "0.5") == SVMS_RESULT_OK);
    CHECK(GetText(s, "reverb.mix") == "0.5");
    CHECK(SVMS_Set(s, "synth.max_voices", "512") == SVMS_RESULT_OK);
    CHECK(GetText(s, "synth.max_voices") == "512");

    // SetRestartKeyIsPending
    CHECK(SVMS_Set(s, "synth.render_threads", "3") == SVMS_RESULT_RESTART_REQUIRED);
    CHECK(GetText(s, "synth.render_threads") == "3");

    // WrongCoreRefused: the scratch config runs v3.
    const std::string before = GetText(s, "voices.quarter_rate_tails");
    CHECK(SVMS_Set(s, "voices.quarter_rate_tails", "true") == SVMS_RESULT_UNSUPPORTED);
    CHECK(GetText(s, "voices.quarter_rate_tails") == before);
    CHECK(SVMS_Set(s, "voices.shrunk_samples", "true") == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_Set(s, "voices.steal_cut", "true") == SVMS_RESULT_UNSUPPORTED);

    // BadValuesRejected
    CHECK(SVMS_Set(s, "reverb.mix", "\"loud\"") == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Set(s, "reverb.mix", "2.0") == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Set(s, "limiter.algorithm", "\"loudest\"") == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Set(s, "synth.lean_voices", "1") == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(GetText(s, "reverb.mix") == "0.5");
    CHECK(SVMS_Set(s, "future.key", "1") == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_Set(s, "reverb.mix", "{nope") == SVMS_RESULT_INVALID_ARGUMENT);
    char tiny[2];
    uint32_t bytes = sizeof(tiny);
    CHECK(SVMS_Get(s, "synth.core", tiny, &bytes) == SVMS_RESULT_BUFFER_TOO_SMALL &&
          bytes == 5u);
    CHECK(SVMS_Get(s, "future.key", tiny, &bytes) == SVMS_RESULT_UNSUPPORTED);

    // Another session on the same engine sees the same values.
    SVMS_Session other = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &other) == SVMS_RESULT_OK);
    CHECK(GetText(other, "reverb.mix") == "0.5");
    CHECK(SVMS_Close(other) == SVMS_RESULT_OK);

    // SaveWritesFile: the file keeps keys this SVMS does not know.
    std::string text = ReadFileText(g_config);
    text.insert(text.find('{') + 1, "\"future\": {\"key\": 7}, ");
    WriteFile(g_config, text);
    CHECK(SVMS_Save(s) == SVMS_RESULT_OK);
    const nlohmann::json saved = nlohmann::json::parse(ReadFileText(g_config), nullptr, false);
    CHECK(saved.is_object());
    if (saved.is_object()) {
        CHECK(saved["reverb"]["mix"] == 0.5);
        CHECK(saved["synth"]["render_threads"] == 3);
        CHECK(saved["future"]["key"] == 7);
        CHECK(saved["synth"].contains("soundfont"));
    }
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
    CHECK(SVMS_Set(s, "reverb.mix", "0.1") == SVMS_RESULT_NOT_INITIALIZED);
}

// ---- settings on an offline session ---------------------------------------

bool RendersANote(SVMS_Session s) {
    uint64_t now = 0;
    SVMS_GetClock(s, &now);
    const SVMS_TimedEvent events[2] = {{now, 0x7F3C90u, 0u}, {now + 100000000u, 0x003C80u, 0u}};
    if (SVMS_SendTimedBatch(s, events, 2u) != SVMS_RESULT_OK) return false;
    std::vector<float> left(4800), right(4800);
    if (SVMS_Render(s, left.data(), right.data(), 4800u) != SVMS_RESULT_OK) return false;
    std::vector<float> l2(48000), r2(48000);
    SVMS_Render(s, l2.data(), r2.data(), 48000u);  // let it ring out
    return Peak(left) > 1e-3f;
}

void SettingsOnOfflineSession() {
    const SVMS_Session s = OpenOffline("");
    if (!s) return;
    // OfflineSoundFontStackBySet
    const std::string second = g_dir + "second.sf2";
    CHECK(CopyFileA(g_sf2.c_str(), second.c_str(), FALSE) != 0);
    const std::string two = "[\"" + JsonPath(g_sf2) + "\", \"" + JsonPath(second) + "\"]";
    CHECK(SVMS_Set(s, "synth.soundfonts", two.c_str()) == SVMS_RESULT_OK);
    CHECK(RendersANote(s));
    const std::string missing = "[\"" + JsonPath(g_dir + "missing.sf2") + "\"]";
    CHECK(SVMS_Set(s, "synth.soundfonts", missing.c_str()) == SVMS_RESULT_LOAD_FAILED);
    CHECK(RendersANote(s));
    const nlohmann::json stack = nlohmann::json::parse(GetText(s, "synth.soundfonts"), nullptr, false);
    CHECK(stack.is_array() && stack.size() == 2u);
    const std::string channels = "[1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2]";
    CHECK(SVMS_Set(s, "synth.soundfont_channels", channels.c_str()) == SVMS_RESULT_OK);
    CHECK(RendersANote(s));
    // OfflineRestartKeyPending
    CHECK(SVMS_Set(s, "synth.max_voices", "64") == SVMS_RESULT_RESTART_REQUIRED);
    CHECK(GetText(s, "synth.max_voices") == "64");
    CHECK(GetText(s, "audio.sample_rate") == "48000");
    CHECK(SVMS_Set(s, "reverb.mix", "2.0") == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Set(s, "future.key", "1") == SVMS_RESULT_UNSUPPORTED);
    // OfflineSaveUnsupported
    CHECK(SVMS_Save(s) == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
}

// ---- metrics ---------------------------------------------------------------

bool LegacyTelemetry(HMODULE dll, SVMS_TelemetryV3& out) {
    const auto getInterface = reinterpret_cast<decltype(&SVMS_GetInterface)>(
        GetProcAddress(dll, "SVMS_GetInterface"));
    SVMS_Interface table{};
    if (!getInterface ||
        getInterface(SVMS_ABI_VERSION_1, sizeof(table), &table) != SVMS_RESULT_OK)
        return false;
    SVMS_Session legacy = 0;
    if (table.create_session(nullptr, &legacy) != SVMS_RESULT_OK) return false;
    out = SVMS_TelemetryV3{};
    out.struct_size = sizeof(out);
    out.struct_version = SVMS_STRUCT_VERSION_1;
    const bool ok = table.get_telemetry_v3(legacy, &out) == SVMS_RESULT_OK;
    table.destroy_session(legacy);
    return ok;
}

// Values move between the sizing call and the read: retry with what it needs.
nlohmann::json Metrics(SVMS_Session s, const char* filter) {
    uint32_t bytes = 0;
    if (SVMS_GetMetrics(s, filter, nullptr, &bytes) != SVMS_RESULT_BUFFER_TOO_SMALL)
        return nullptr;
    for (int attempt = 0; attempt < 4; ++attempt) {
        std::string text(bytes + 64u, '\0');
        bytes = static_cast<uint32_t>(text.size());
        const SVMS_Result r = SVMS_GetMetrics(s, filter, &text[0], &bytes);
        if (r == SVMS_RESULT_OK) return nlohmann::json::parse(text.c_str(), nullptr, false);
        if (r != SVMS_RESULT_BUFFER_TOO_SMALL) return nullptr;
    }
    return nullptr;
}

void MetricsOnSharedEngine(HMODULE dll) {
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) == SVMS_RESULT_OK);
    if (!s) return;
    const uint32_t chord[3] = {0x7F3C90u, 0x7F4090u, 0x7F4390u};
    CHECK(SVMS_SendShortBatch(s, chord, 3u) == SVMS_RESULT_OK);
    Sleep(300);

    // MetricsMatchLegacyTelemetry: held looping notes keep the count still.
    SVMS_TelemetryV3 legacy{};
    CHECK(LegacyTelemetry(dll, legacy));
    double active = -1.0, maxVoices = -1.0;
    CHECK(SVMS_GetMetric(s, "voices.active", &active) == SVMS_RESULT_OK);
    CHECK(SVMS_GetMetric(s, "voices.max", &maxVoices) == SVMS_RESULT_OK);
    CHECK(active == legacy.census.active_voices);
    CHECK(active >= 3.0);
    CHECK(maxVoices == legacy.max_voices);

    // MetricsFilterPrefix
    const nlohmann::json voices = Metrics(s, "voices.,cpu.load");
    CHECK(voices.is_object() && voices["metrics"].is_object() && !voices["metrics"].empty());
    if (voices.is_object()) {
        CHECK(voices["core"] == "v3");
        for (auto it = voices["metrics"].begin(); it != voices["metrics"].end(); ++it)
            CHECK(it.key().rfind("voices.", 0) == 0 || it.key() == "cpu.load");
        CHECK(voices["metrics"].contains("cpu.load"));
    }

    // SchemaListsEveryEmittedMetric
    uint32_t bytes = 0;
    SVMS_GetSchema(0, nullptr, nullptr, &bytes);
    std::string text(bytes, '\0');
    CHECK(SVMS_GetSchema(0, nullptr, &text[0], &bytes) == SVMS_RESULT_OK);
    const nlohmann::json schema = nlohmann::json::parse(text.c_str(), nullptr, false);
    std::vector<std::string> known;
    if (schema.is_object())
        for (const auto& row : schema["metrics"]) known.push_back(row["id"]);
    const nlohmann::json all = Metrics(s, nullptr);
    CHECK(all.is_object() && all["metrics"].size() > 20u);
    if (all.is_object())
        for (auto it = all["metrics"].begin(); it != all["metrics"].end(); ++it)
            CHECK(std::find(known.begin(), known.end(), it.key()) != known.end());

    // UnknownMetricUnsupported
    double v = 0.0;
    CHECK(SVMS_GetMetric(s, "future.metric", &v) == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_GetMetric(s, "voices.active", nullptr) == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Panic(s) == SVMS_RESULT_OK);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);

    // Offline sessions report what their engine counts.
    const SVMS_Session offline = OpenOffline("");
    if (!offline) return;
    CHECK(SVMS_GetMetric(offline, "audio.sample_rate", &v) == SVMS_RESULT_OK && v == 48000.0);
    CHECK(SVMS_GetMetric(offline, "cpu.load", &v) == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_Close(offline) == SVMS_RESULT_OK);
}

// ---- actions ---------------------------------------------------------------

nlohmann::json RunAction(SVMS_Session s, const char* name, const char* args,
                         SVMS_Result* result) {
    char buffer[16384] = {};
    uint32_t bytes = sizeof(buffer);
    *result = SVMS_Run(s, name, args, buffer, &bytes);
    if (*result != SVMS_RESULT_OK && *result != SVMS_RESULT_RESTART_REQUIRED) return nullptr;
    return nlohmann::json::parse(buffer, nullptr, false);
}

void GpuIsNotOfferedOnV4() {
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) == SVMS_RESULT_OK);
    if (!s) return;
    CHECK(Metrics(s, "cpu.load")["core"] == "v4");
    CHECK(SVMS_Set(s, "synth.gpu_api", "3") == SVMS_RESULT_UNSUPPORTED);
    CHECK(Metrics(s, "gpu.mode")["metrics"]["gpu.mode"] == 0);   // the config asks for Vulkan
    SVMS_Close(s);
}

void ActionsOnSharedEngine() {
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) == SVMS_RESULT_OK);
    if (!s) return;
    SVMS_Result r = SVMS_RESULT_INTERNAL_ERROR;

    // ChannelProgramsAction
    CHECK(SVMS_SendShort(s, 0x0005C2u) == SVMS_RESULT_OK);
    Sleep(200);
    const nlohmann::json programs = RunAction(s, "channel_programs", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK);
    CHECK(programs.is_object() && programs["programs"].is_array() &&
          programs["programs"].size() == 16u);
    if (programs.is_object() && programs["programs"].size() == 16u) {
        CHECK(programs["programs"][2] == 5);
        CHECK(programs["programs"][0] == -1);
    }

    // RecordingStartStop
    const std::string wav = g_dir + "take.wav";
    const std::string args = "{\"path\": \"" + JsonPath(wav) + "\"}";
    RunAction(s, "recording.start", args.c_str(), &r);
    CHECK(r == SVMS_RESULT_OK);
    CHECK(SVMS_SendShort(s, 0x7F3C90u) == SVMS_RESULT_OK);
    Sleep(500);
    RunAction(s, "recording.stop", "{}", &r);
    CHECK(r == SVMS_RESULT_OK);
    const nlohmann::json status = RunAction(s, "recording.query", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && status.is_object() && status["state"] == "stopped");
    CHECK(ReadFileText(wav).size() > 44u);

    // Results parsed from the engine's text.
    const nlohmann::json audio = RunAction(s, "audio.query", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && audio.is_object() && audio["rate"].is_number());
    const nlohmann::json load = RunAction(s, "soundfont.load_status", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && load.is_object() && load.contains("state"));
    RunAction(s, "reset_voices", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK);
    RunAction(s, "callback_trace.enable", "{\"on\": true}", &r);
    CHECK(r == SVMS_RESULT_OK);
    Sleep(100);
    const nlohmann::json trace = RunAction(s, "callback_trace.read", "{\"from\": 0}", &r);
    CHECK(r == SVMS_RESULT_OK && trace.is_object() && trace["records"].is_array() &&
          !trace["records"].empty());

    // UnknownActionUnsupported and BadArgsRejected
    RunAction(s, "future.action", nullptr, &r);
    CHECK(r == SVMS_RESULT_UNSUPPORTED);
    RunAction(s, "recording.start", "{}", &r);
    CHECK(r == SVMS_RESULT_INVALID_ARGUMENT);
    RunAction(s, "recording.start", "{\"path\": 3}", &r);
    CHECK(r == SVMS_RESULT_INVALID_ARGUMENT);
    RunAction(s, "reset_voices", "[1]", &r);
    CHECK(r == SVMS_RESULT_INVALID_ARGUMENT);
    char tiny[2];
    uint32_t bytes = sizeof(tiny);
    CHECK(SVMS_Run(s, "channel_programs", nullptr, tiny, &bytes) ==
          SVMS_RESULT_BUFFER_TOO_SMALL && bytes > 2u);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);

    // Offline sessions have no engine actions.
    const SVMS_Session offline = OpenOffline("");
    if (!offline) return;
    RunAction(offline, "reset_voices", nullptr, &r);
    CHECK(r == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_Close(offline) == SVMS_RESULT_OK);
}

// ---- restart ---------------------------------------------------------------

bool Contains(const nlohmann::json& list, const char* key) {
    if (!list.is_array()) return false;
    for (const auto& item : list)
        if (item == key) return true;
    return false;
}

double ActiveVoicesSoon(SVMS_Session s) {
    double active = 0.0;
    for (int i = 0; i < 50 && active == 0.0; ++i) {
        Sleep(20);
        SVMS_GetMetric(s, "voices.active", &active);
    }
    return active;
}

void RestartOnSharedEngine(HMODULE dll) {
    using InitFn = LPVOID(WINAPI*)();
    using SendFn = void(WINAPI*)(DWORD);
    using TermFn = BOOL(WINAPI*)();
    const auto init = reinterpret_cast<InitFn>(GetProcAddress(dll, "InitializeKDMAPIStream"));
    const auto send = reinterpret_cast<SendFn>(GetProcAddress(dll, "SendDirectData"));
    const auto term = reinterpret_cast<TermFn>(GetProcAddress(dll, "TerminateKDMAPIStream"));
    CHECK(init && send && term);
    if (!init || !send || !term) return;
    CHECK(init() != nullptr);
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) == SVMS_RESULT_OK);
    if (!s) return;
    SVMS_Result r = SVMS_RESULT_INTERNAL_ERROR;

    // SoftRestartSwitchesCore
    CHECK(Metrics(s, "cpu.load")["core"] == "v3");
    CHECK(SVMS_Set(s, "synth.core", "\"v4\"") == SVMS_RESULT_RESTART_REQUIRED);
    nlohmann::json out = RunAction(s, "restart", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK);
    CHECK(out.is_object() && Contains(out["applied"], "synth.core"));
    CHECK(Metrics(s, "cpu.load")["core"] == "v4");
    CHECK(GetText(s, "synth.core") == "\"v4\"");

    // KdmapiSurvivesRestart
    send(0x7F3C90u);
    CHECK(ActiveVoicesSoon(s) > 0.0);
    send(0x003C80u);
    CHECK(SVMS_Panic(s) == SVMS_RESULT_OK);

    // SoftRefusesHardOnlyKey: nothing changes until a hard restart.
    CHECK(SVMS_Set(s, "synth.large_pages", "true") == SVMS_RESULT_RESTART_REQUIRED);
    CHECK(SVMS_Set(s, "synth.render_threads", "2") == SVMS_RESULT_RESTART_REQUIRED);
    out = RunAction(s, "restart", "{\"mode\": \"soft\"}", &r);
    CHECK(r == SVMS_RESULT_RESTART_REQUIRED);
    CHECK(out.is_object() && Contains(out["need_hard"], "synth.large_pages") &&
          !Contains(out["need_hard"], "synth.render_threads") && out["applied"].empty());
    CHECK(Metrics(s, "cpu.load")["core"] == "v4");

    // EventsDuringHardRestartAreBusy: every send is OK or BUSY, nothing crashes.
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0}, busy{0}, ok{0};
    std::thread sender([&] {
        for (uint32_t i = 0; !stop.load(); ++i) {
            const SVMS_Result one = SVMS_SendShort(s, (i & 1u) ? 0x003C80u : 0x7F3C90u);
            if (one == SVMS_RESULT_OK) ++ok;
            else if (one == SVMS_RESULT_BUSY) ++busy;
            else ++bad;
            send((i & 1u) ? 0x004080u : 0x7F4090u);
        }
    });
    Sleep(50);
    out = RunAction(s, "restart", "{\"mode\": \"hard\"}", &r);
    CHECK(r == SVMS_RESULT_OK);
    CHECK(out.is_object() && Contains(out["applied"], "synth.large_pages") &&
          Contains(out["applied"], "synth.render_threads"));
    Sleep(50);
    stop = true;
    sender.join();
    CHECK(bad == 0);
    CHECK(ok > 0);
    std::printf("sends during the hard restart: %d ok, %d busy\n", ok.load(), busy.load());
    CHECK(SVMS_Panic(s) == SVMS_RESULT_OK);
    CHECK(GetText(s, "synth.large_pages") == "true");
    send(0x7F3C90u);
    CHECK(ActiveVoicesSoon(s) > 0.0);

    // LiveSettingSurvivesRestart: what plays now comes back after a restart.
    CHECK(SVMS_Set(s, "synth.master_volume", "0.25") == SVMS_RESULT_OK);
    RunAction(s, "restart", "{\"mode\": \"hard\"}", &r);
    CHECK(r == SVMS_RESULT_OK);
    CHECK(LegacyMasterVolume(dll, 0.25f) == 0.25f);

    // SetAfterOutsideChange: the configurator moved the value meanwhile.
    CHECK(LegacyMasterVolume(dll, 0.5f, 0.5f) == 0.5f);
    CHECK(SVMS_Set(s, "synth.master_volume", "0.25") == SVMS_RESULT_OK);
    CHECK(LegacyMasterVolume(dll, 0.25f) == 0.25f);

    // RunWithoutBuffer: the action runs once and its own result comes back.
    CHECK(SVMS_Set(s, "synth.render_threads", "3") == SVMS_RESULT_RESTART_REQUIRED);
    uint32_t bytes = 0;
    CHECK(SVMS_Run(s, "restart", nullptr, nullptr, &bytes) == SVMS_RESULT_OK && bytes > 0u);
    out = RunAction(s, "restart", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && out.is_object() && out["applied"].empty());

    // Restart arguments
    RunAction(s, "restart", "{\"mode\": 2}", &r);
    CHECK(r == SVMS_RESULT_INVALID_ARGUMENT);
    RunAction(s, "restart", "{\"mode\": \"harder\"}", &r);
    CHECK(r == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(term() != FALSE);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
}

void RestartOfflineSession() {
    const SVMS_Session s = OpenOffline("");
    if (!s) return;
    CHECK(SVMS_Set(s, "synth.max_voices", "64") == SVMS_RESULT_RESTART_REQUIRED);
    SVMS_Result r = SVMS_RESULT_INTERNAL_ERROR;
    const nlohmann::json out = RunAction(s, "restart", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && out.is_object() && Contains(out["applied"], "synth.max_voices"));
    CHECK(SVMS_Set(s, "synth.max_voices", "64") == SVMS_RESULT_OK);
    CHECK(RendersANote(s));
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
}

// ---- remote sessions ---------------------------------------------------------

// The child half: an engine kept open until the parent ends this process.
void HostForParent() {
    SVMS_Session s = 0;
    if (SVMS_Open(SVMS_OPEN_SHARED, nullptr, &s) != SVMS_RESULT_OK) return;
    Sleep(60000);
    SVMS_Close(s);
}

struct Host {
    PROCESS_INFORMATION process{};
    bool ok = false;
};

Host StartHost(const char* dllPath) {
    Host host;
    char self[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    std::string commandLine = std::string("\"") + self + "\" \"" + dllPath + "\" host";
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    if (!CreateProcessA(nullptr, commandLine.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &startup, &host.process))
        return host;
    // Up once its engine is listed.
    for (DWORD start = GetTickCount(); GetTickCount() - start < 15000u; Sleep(50)) {
        std::vector<char> text(1 << 16);
        uint32_t bytes = static_cast<uint32_t>(text.size());
        if (SVMS_ListHosts(text.data(), &bytes) != SVMS_RESULT_OK) continue;
        const nlohmann::json hosts = nlohmann::json::parse(text.data(), nullptr, false);
        for (const auto& h : hosts)
            if (h.value("pid", 0u) == host.process.dwProcessId && h.contains("core")) {
                host.ok = true;
                return host;
            }
    }
    return host;
}

void StopHost(Host& host) {
    if (!host.process.hProcess) return;
    TerminateProcess(host.process.hProcess, 0);
    WaitForSingleObject(host.process.hProcess, 5000);
    CloseHandle(host.process.hThread);
    CloseHandle(host.process.hProcess);
    host.process = PROCESS_INFORMATION{};
}

SVMS_Session OpenRemote(const Host& host) {
    const std::string options = "{\"pid\": " + std::to_string(host.process.dwProcessId) + "}";
    SVMS_Session s = 0;
    CHECK(SVMS_Open(SVMS_OPEN_REMOTE, options.c_str(), &s) == SVMS_RESULT_OK);
    return s;
}

void RemoteSetGetSchemaMetrics(const char* dllPath) {
    Host host = StartHost(dllPath);
    CHECK(host.ok);
    if (!host.ok) { StopHost(host); return; }
    const SVMS_Session s = OpenRemote(host);
    if (!s) { StopHost(host); return; }

    std::vector<char> text(1 << 20);
    uint32_t bytes = static_cast<uint32_t>(text.size());
    CHECK(SVMS_GetSchema(s, nullptr, text.data(), &bytes) == SVMS_RESULT_OK);
    const nlohmann::json schema = nlohmann::json::parse(text.data(), nullptr, false);
    CHECK(schema.is_object() && schema["settings"].is_array() && !schema["settings"].empty());

    CHECK(SVMS_Set(s, "synth.master_volume", "0.25") == SVMS_RESULT_OK);
    CHECK(GetText(s, "synth.master_volume") == "0.25");
    CHECK(SVMS_Set(s, "synth.render_threads", "3") == SVMS_RESULT_RESTART_REQUIRED);
    CHECK(SVMS_Set(s, "reverb.mix", "2.0") == SVMS_RESULT_INVALID_ARGUMENT);
    CHECK(SVMS_Set(s, "no.such_key", "1") == SVMS_RESULT_UNSUPPORTED);

    const nlohmann::json metrics = Metrics(s, "cpu.");
    CHECK(metrics.is_object() && metrics["core"] == "v3" && metrics["metrics"].is_object());
    double active = -1.0;
    CHECK(SVMS_GetMetric(s, "voices.active", &active) == SVMS_RESULT_OK && active >= 0.0);

    SVMS_Result r = SVMS_RESULT_INTERNAL_ERROR;
    const nlohmann::json audio = RunAction(s, "audio.query", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && audio.is_object());
    RunAction(s, "no.such_action", nullptr, &r);
    CHECK(r == SVMS_RESULT_UNSUPPORTED);

    // A restart asked from here runs on the host's link thread; the link
    // stays attached through it.
    CHECK(SVMS_Set(s, "synth.core", "\"v4\"") == SVMS_RESULT_RESTART_REQUIRED);
    const nlohmann::json restarted = RunAction(s, "restart", nullptr, &r);
    CHECK(r == SVMS_RESULT_OK && restarted.is_object() &&
          Contains(restarted["applied"], "synth.core"));
    CHECK(Metrics(s, "cpu.")["core"] == "v4");
    CHECK(GetText(s, "synth.master_volume") == "0.25");

    // RemoteEventsUnsupported
    CHECK(SVMS_SendShort(s, 0x7F3C90u) == SVMS_RESULT_UNSUPPORTED);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
    StopHost(host);
}

void RemoteHostExitsWhilePolling(const char* dllPath) {
    Host host = StartHost(dllPath);
    CHECK(host.ok);
    if (!host.ok) { StopHost(host); return; }
    const SVMS_Session s = OpenRemote(host);
    if (!s) { StopHost(host); return; }
    std::thread killer([&] { Sleep(300); StopHost(host); });
    bool sawGone = false;
    for (DWORD start = GetTickCount(); GetTickCount() - start < 6000u && !sawGone;) {
        std::vector<char> text(1 << 16);
        uint32_t bytes = static_cast<uint32_t>(text.size());
        const DWORD before = GetTickCount();
        const SVMS_Result r = SVMS_GetMetrics(s, "voices.", text.data(), &bytes);
        CHECK(GetTickCount() - before < 2000u);
        CHECK(r == SVMS_RESULT_OK || r == SVMS_RESULT_NOT_INITIALIZED);
        sawGone = r == SVMS_RESULT_NOT_INITIALIZED;
        double value = 0.0;
        const SVMS_Result one = SVMS_Set(s, "synth.master_volume", "0.5");
        CHECK(one == SVMS_RESULT_OK || one == SVMS_RESULT_NOT_INITIALIZED);
        (void)value;
    }
    killer.join();
    CHECK(sawGone);
    CHECK(SVMS_Close(s) == SVMS_RESULT_OK);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::puts("usage: svms_api_tests <SVMSAPI.dll> <mode>");
        return 1;
    }
    const std::string mode = argv[2];
    if (!Prepare(mode.c_str())) {
        std::puts("FAIL: could not prepare the test files");
        return 1;
    }
    // Loaded by path first; the header's binders then find it by name.
    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        std::puts("FAIL: could not load the DLL");
        return 1;
    }
    if (mode == "basic") {
        OpenCloseShared();
        OfflineRenderMakesSound();
        UnknownOpenKeyIgnored();
    } else if (mode == "settings") {
        SettingsOnSharedEngine(dll);
    } else if (mode == "offline") {
        SettingsOnOfflineSession();
    } else if (mode == "metrics") {
        MetricsOnSharedEngine(dll);
    } else if (mode == "actions") {
        ActionsOnSharedEngine();
    } else if (mode == "actions_v4") {
        ActionsOnSharedEngine();
        GpuIsNotOfferedOnV4();
    } else if (mode == "restart") {
        RestartOnSharedEngine(dll);
        RestartOfflineSession();
    } else if (mode == "host") {
        HostForParent();
    } else if (mode == "remote") {
        RemoteSetGetSchemaMetrics(argv[1]);
        RemoteHostExitsWhilePolling(argv[1]);
    } else if (mode == "schema") {
        GetSchemaThroughDll();
    } else {
        std::printf("FAIL: unknown mode %s\n", mode.c_str());
        return 1;
    }
    SVMSAPI_UnloadApi();
    FreeLibrary(dll);
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("api tests (%s) passed\n", mode.c_str());
    return 0;
}
