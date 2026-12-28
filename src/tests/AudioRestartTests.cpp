// Live audio output restarts, driven through SVMSAPI.dll with the device-free
// test output (SVMS_TEST_FAKE_AUDIO=1) and an isolated configuration.
//   svms_v3_audio_restart_tests <path to SVMSAPI.dll>
#include <windows.h>

#include "include/svmsapi.h"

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

// ---- session helpers -----------------------------------------------------

using GetInterfaceProc = SVMS_Result(SVMS_CALL*)(uint32_t, uint32_t, SVMS_Interface*);

SVMS_Interface g_api{};
SVMS_Session g_session = 0;

bool WaitFor(bool (*cond)(), int ms) {
    const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(ms);
    while (GetTickCount64() < end) {
        if (cond()) return true;
        Sleep(5);
    }
    return cond();
}

SVMS_TelemetryV1 Telemetry() {
    SVMS_TelemetryV1 t{};
    t.struct_size = sizeof(t);
    t.struct_version = SVMS_STRUCT_VERSION_1;
    g_api.get_telemetry(g_session, &t);
    return t;
}

bool CallbacksAdvance() {
    const uint64_t before = Telemetry().callback_count;
    const ULONGLONG end = GetTickCount64() + 2000;
    while (GetTickCount64() < end) {
        if (Telemetry().callback_count > before + 3) return true;
        Sleep(5);
    }
    return false;
}

void PlayNotes(int pairs) {
    for (int i = 0; i < pairs; ++i) {
        const uint32_t key = 36u + static_cast<uint32_t>(i % 48);
        g_api.send_short(g_session, 0x90u | (key << 8) | (100u << 16));
        g_api.send_short(g_session, 0x80u | (key << 8));
    }
}

bool VoicesQuiet() { return Telemetry().active_voices == 0u; }
bool VoicesSounding() { return Telemetry().active_voices > 0u; }
bool SoundFontLoaded() { return Telemetry().soundfont_loaded != 0u; }

SVMS_Result Command(uint32_t id, const std::string& in, std::string* out = nullptr) {
    char text[512] = {};
    strncpy_s(text, in.c_str(), _TRUNCATE);
    const SVMS_Result r = g_api.send_runtime_command(g_session, id, 0u, text, sizeof(text));
    if (out) *out = text;
    return r;
}

std::string QueryValue(const std::string& key) {
    std::string text;
    Command(SVMS_COMMAND_QUERY_AUDIO_OUTPUT, "", &text);
    const std::string all = "\n" + text;
    const std::string k = "\n" + key + "=";
    size_t p = all.find(k);
    if (p == std::string::npos) return {};
    p += k.size();
    const size_t end = all.find('\n', p);
    return all.substr(p, end == std::string::npos ? std::string::npos : end - p);
}

uint32_t QueryNumber(const std::string& key) {
    return static_cast<uint32_t>(std::strtoul(QueryValue(key).c_str(), nullptr, 10));
}

bool Settled() { return QueryValue("restarting") == "0"; }

bool SetOutput(const std::string& lines) {
    return Command(SVMS_COMMAND_SET_AUDIO_OUTPUT, lines) == SVMS_RESULT_OK &&
           WaitFor(&Settled, 10000);
}

// ---- tests ---------------------------------------------------------------

void FakeOutputPlays() {
    CHECK(Telemetry().audio_running == 1u);
    CHECK(CallbacksAdvance());
    for (uint32_t key = 40; key < 48; ++key)
        g_api.send_short(g_session, 0x90u | (key << 8) | (100u << 16));
    CHECK(WaitFor(&VoicesSounding, 2000));
    for (uint32_t key = 40; key < 48; ++key) g_api.send_short(g_session, 0x80u | (key << 8));
    PlayNotes(64);
    CHECK(WaitFor(&VoicesQuiet, 3000));
}

// Held notes on several channels and pans reach both output channels, finite.
// Run on the v4 core's GPU stage, where the driver's own buffers and block
// sizes meet the stage.
bool ManyVoices() { return Telemetry().active_voices > 20000u; }

// `storm`: every key on every channel, struck again and again, so tens of
// thousands of voices ring (the pool grows, read-back runs in several jobs).
void HeldNotesReachBothChannels(bool storm) {
    CHECK(CallbacksAdvance());
    for (uint32_t c = 0; c < 4; ++c) {
        g_api.send_short(g_session, 0xB0u | c | (10u << 8) | ((c * 40u) << 16));   // pan
        for (uint32_t key = 48; key < 72; key += 3)
            g_api.send_short(g_session, 0x90u | c | (key << 8) | (100u << 16));
    }
    CHECK(WaitFor(&VoicesSounding, 2000));
    if (storm) {
        for (uint32_t c = 0; c < 16; ++c) g_api.send_short(g_session, 0xB0u | c | (64u << 8) | (127u << 16));
        for (int round = 0; round < 16; ++round) {
            for (uint32_t c = 0; c < 16; ++c)
                for (uint32_t key = 0; key < 128; ++key) {
                    g_api.send_short(g_session, 0x90u | c | (key << 8) | (90u << 16));
                    g_api.send_short(g_session, 0x80u | c | (key << 8));
                }
            Sleep(10);
        }
        CHECK(WaitFor(&ManyVoices, 3000));
        std::printf("storm: %u voices\n", Telemetry().active_voices);
    }
    Sleep(300);
    // The limiter's input and output peaks: a NaN or silent side shows as a
    // missing or non-finite peak.
    float inL = 0.0f, inR = 0.0f, outL = 0.0f, outR = 0.0f;
    bool finite = true;
    uint32_t gpuMode = 0u, gpuRows = 0u;
    for (int i = 0; i < 8; ++i) {
        SVMS_TelemetryV3 t{};
        t.struct_size = sizeof(t);
        t.struct_version = SVMS_STRUCT_VERSION_1;
        CHECK(g_api.get_telemetry_v3(g_session, &t) == SVMS_RESULT_OK);
        finite = finite && std::isfinite(t.limiter_input_peak_l) && std::isfinite(t.limiter_input_peak_r) &&
                 std::isfinite(t.limiter_output_peak_l) && std::isfinite(t.limiter_output_peak_r);
        inL = (std::max)(inL, t.limiter_input_peak_l);
        inR = (std::max)(inR, t.limiter_input_peak_r);
        outL = (std::max)(outL, t.limiter_output_peak_l);
        outR = (std::max)(outR, t.limiter_output_peak_r);
        gpuMode = t.gpu_mode;
        gpuRows = (std::max)(gpuRows, t.gpu_rows);
        Sleep(25);
    }
    std::printf("held notes: gpu mode %u, %u voices on it; in L %g R %g, out L %g R %g%s\n",
                gpuMode, gpuRows, inL, inR, outL, outR, finite ? "" : ", NOT FINITE");
    CHECK(finite);
    CHECK(outL > 1e-3f);
    CHECK(outR > 1e-3f);
    for (uint32_t c = 0; c < 16; ++c) {
        g_api.send_short(g_session, 0xB0u | c | (64u << 8));
        g_api.send_short(g_session, 0xB0u | c | (120u << 8));
    }
    CHECK(WaitFor(&VoicesQuiet, 3000));
}

// The most any event so far arrived behind the render cursor, in frames (it
// is then clamped onto the block start).
uint64_t MaxLatenessFrames() {
    SVMS_TelemetryV2 t{};
    t.struct_size = sizeof(t);
    t.struct_version = SVMS_STRUCT_VERSION_1;
    g_api.get_telemetry_v2(g_session, &t);
    return t.late_clamp_max_lateness_frames;
}

// Event frames are counted from one clock epoch at the current rate. A live
// rate change must keep the render cursor on the wall clock, or every later
// event lands (seconds played x rate difference) frames off: going down from
// 48 kHz after 3 s put the cursor about 12000 frames ahead of every new note,
// so each one was clamped onto a block start. Normal jitter stays well under
// one 256-frame block.
void RateChangeKeepsEventTiming() {
    CHECK(SetOutput("frames=256\nrate=48000"));
    Sleep(3000);
    CHECK(SetOutput("rate=44100"));
    CHECK(CallbacksAdvance());
    Sleep(200);
    for (int i = 0; i < 25; ++i) {
        const uint32_t key = 48u + static_cast<uint32_t>(i % 24);
        g_api.send_short(g_session, 0x90u | (key << 8) | (100u << 16));
        Sleep(10);
        g_api.send_short(g_session, 0x80u | (key << 8));
        Sleep(10);
    }
    Sleep(300);
    const uint64_t lateness = MaxLatenessFrames();
    if (lateness > 256u)
        std::fprintf(stderr, "events up to %llu frames late after the rate change\n",
                     static_cast<unsigned long long>(lateness));
    CHECK(lateness <= 256u);
    CHECK(WaitFor(&VoicesQuiet, 3000));
}

void RestartGrowsCapacity() {
    const uint32_t sizes[] = {32u, 2048u, 8192u, 64u};
    for (uint32_t frames : sizes) {
        CHECK(SetOutput("frames=" + std::to_string(frames)));
        CHECK(QueryNumber("frames") == frames);
        CHECK(Telemetry().buffer_frames == frames);
        CHECK(QueryValue("running") == "1");
        CHECK(CallbacksAdvance());
        if (frames == 8192u) CHECK(QueryNumber("capacity") >= 8192u);
    }
    PlayNotes(64);
    CHECK(WaitFor(&VoicesQuiet, 3000));
}

void RestartStorm() {
    const uint32_t sizes[] = {8u, 32u, 256u, 2048u, 441u};
    for (int i = 0; i < 50; ++i) {
        const std::string lines = "frames=" + std::to_string(sizes[i % 5]) +
                                  "\nrate=" + (i % 2 ? "48000" : "44100");
        CHECK(Command(SVMS_COMMAND_SET_AUDIO_OUTPUT, lines) == SVMS_RESULT_OK);
        PlayNotes(40);
        Sleep(10);
    }
    CHECK(WaitFor(&Settled, 15000));
    CHECK(QueryNumber("frames") == 441u);
    CHECK(QueryNumber("rate") == 48000u);
    CHECK(QueryNumber("capacity") >= 2048u);
    CHECK(CallbacksAdvance());
    CHECK(WaitFor(&VoicesQuiet, 3000));
    CHECK(SetOutput("frames=8192"));
    CHECK(QueryNumber("capacity") >= 8192u);
    CHECK(SetOutput("frames=441\nrate=44100"));
    CHECK(CallbacksAdvance());
}

// A live rate change rebuilds the 3D stage on the restart thread while stage
// edits from the Configurator arrive on the RuntimeLink thread; the rebuild
// must not replace the stage under an edit.
void RestartWithStageEdits() {
    char commit[512] = {};
    g_api.send_runtime_command(g_session, SVMS_COMMAND_SET_STAGE, 0x100u, commit, sizeof(commit));
    CHECK(std::string(commit).find("3D stage") == 0);   // the engine has a stage to rebuild
    std::atomic<bool> stop{false};
    std::thread editor([&] {
        while (!stop) {
            char text[512] = {};
            g_api.send_runtime_command(g_session, SVMS_COMMAND_SET_STAGE, 0x100u, text,
                                       sizeof(text));
        }
    });
    for (int i = 0; i < 20; ++i)
        CHECK(SetOutput(std::string("rate=") + (i % 2 ? "48000" : "44100")));
    stop = true;
    editor.join();
    CHECK(CallbacksAdvance());
}

// The Microsoft synth mode runs the engine at 22050 Hz with a buffer of the
// same length in time, and clips at full scale (or the master volume, if that
// is lower) where the limiter would turn the music down.
void MicrosoftSynthMode() {
    CHECK(SetOutput("frames=960\nrate=48000\nmicrosoft_synth=1"));
    CHECK(QueryValue("microsoft_synth") == "1");
    CHECK(QueryNumber("rate") == 22050u);
    CHECK(QueryNumber("frames") == 441u);
    CHECK(CallbacksAdvance());
    SVMS_LiveParams live{};
    live.struct_size = sizeof(live);
    live.struct_version = SVMS_STRUCT_VERSION_1;
    CHECK(g_api.get_live_params(g_session, &live) == SVMS_RESULT_OK);
    const float ceiling = (std::min)(1.0f, live.master_volume);
    float in = 0.0f, out = 0.0f;
    for (int round = 0; round < 10; ++round) {
        for (uint32_t c = 0; c < 16; ++c)
            for (uint32_t key = 48; key < 72; ++key)
                g_api.send_short(g_session, 0x90u | c | (key << 8) | (127u << 16));
        Sleep(30);
        SVMS_TelemetryV3 t{};
        t.struct_size = sizeof(t);
        t.struct_version = SVMS_STRUCT_VERSION_1;
        CHECK(g_api.get_telemetry_v3(g_session, &t) == SVMS_RESULT_OK);
        in = (std::max)(in, t.limiter_input_peak_l);
        out = (std::max)(out, t.limiter_output_peak_l);
    }
    std::printf("Microsoft synth mode: peak %g in, %g out, ceiling %g\n", in, out, ceiling);
    CHECK(in > 2.0f * ceiling);
    CHECK(out == ceiling);
    for (uint32_t c = 0; c < 16; ++c) g_api.send_short(g_session, 0xB0u | c | (120u << 8));
    CHECK(WaitFor(&VoicesQuiet, 3000));
    // Other output changes keep the mode; switching it off brings the rate back.
    CHECK(SetOutput("frames=1920"));
    CHECK(QueryNumber("rate") == 22050u);
    CHECK(QueryNumber("frames") == 882u);
    CHECK(SetOutput("microsoft_synth=0"));
    CHECK(QueryValue("microsoft_synth") == "0");
    CHECK(QueryNumber("rate") == 48000u);
    CHECK(QueryNumber("frames") == 1920u);
    CHECK(CallbacksAdvance());
    CHECK(Command(SVMS_COMMAND_SET_AUDIO_OUTPUT, "microsoft_synth=2") != SVMS_RESULT_OK);
}

void SetAudioOutputRejectsUnknown() {
    std::string out;
    CHECK(Command(SVMS_COMMAND_SET_AUDIO_OUTPUT, "bogus=1", &out) != SVMS_RESULT_OK);
    CHECK(out.find("bogus") != std::string::npos);
    CHECK(Command(SVMS_COMMAND_SET_AUDIO_OUTPUT, "frames=0", &out) != SVMS_RESULT_OK);
    CHECK(Command(SVMS_COMMAND_SET_AUDIO_OUTPUT, "backend=dsound", &out) != SVMS_RESULT_OK);
    CHECK(QueryValue("restarting") == "0");
}

void QueryAfterFallback() {
    CHECK(SetOutput("backend=asio\ndevice=NoSuchDriver"));
    CHECK(QueryValue("requested") == "asio");
    CHECK(QueryValue("active") == "wasapi-shared");
    CHECK(QueryValue("fallback") == "1");
    CHECK(!QueryValue("error").empty());
    CHECK(CallbacksAdvance());
    CHECK(SetOutput("backend=wasapi-shared\ndevice="));
    CHECK(QueryValue("fallback") == "0");
    CHECK(CallbacksAdvance());
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::puts("usage: svms_v3_audio_restart_tests <SVMSAPI.dll>");
        return 1;
    }
    char temp[MAX_PATH];
    GetTempPathA(MAX_PATH, temp);
    const std::string dir = std::string(temp) + "svms_audio_restart_test\\";
    CreateDirectoryA(dir.c_str(), nullptr);
    const std::string config = dir + "config.json";
    const std::string sf2 = dir + "restart_test.sf2";
    DeleteFileA(config.c_str());
    // SVMS_CORE=v4 reruns everything on the v4 core, with a pool above the
    // v3 core's single-pool ceiling (524288).
    char core[8] = {};
    const bool haveCore = GetEnvironmentVariableA("SVMS_CORE", core, sizeof(core)) != 0;
    // SVMS_CORE=v4gpu: only the held-note checks, on the v4 core's GPU stage.
    const bool gpu = haveCore && std::string(core) == "v4gpu";
    const bool v4 = haveCore && (std::string(core) == "v4" || gpu);
    if (gpu) {
        FILE* f = std::fopen(config.c_str(), "wb");
        if (!f) {
            std::puts("FAIL: could not write the test config");
            return 1;
        }
        std::fputs("{\"schema_version\": 1, \"synth\": {\"core\": \"v4\", \"max_voices\": 400000, "
                   "\"render_threads\": 20, \"shards\": 1, \"gpu_api\": 1}, \"audio\": {\"large_blocks\": true}, "
                   "\"quality\": {\"correctness_mode\": false}, \"voices\": {\"half_rate_tails\": true}}\n", f);
        std::fclose(f);
    } else if (v4) {
        FILE* f = std::fopen(config.c_str(), "wb");
        if (!f) {
            std::puts("FAIL: could not write the test config");
            return 1;
        }
        std::fputs("{\"schema_version\": 1, \"synth\": {\"core\": \"v4\", \"max_voices\": 600000}}\n", f);
        std::fclose(f);
    }
    SetEnvironmentVariableA("SVMS_TEST_LOCAL_CONFIG_PATH", config.c_str());
    SetEnvironmentVariableA("SVMS_TEST_CONFIG_PATH", config.c_str());
    SetEnvironmentVariableA("SVMS_TEST_FAKE_AUDIO", "1");
    if (!WriteTestSoundFont(sf2)) {
        std::puts("FAIL: could not write the test SoundFont");
        return 1;
    }

    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        std::puts("FAIL: could not load SVMSAPI.dll");
        return 1;
    }
    auto getInterface =
        reinterpret_cast<GetInterfaceProc>(GetProcAddress(dll, "SVMS_GetInterface"));
    if (!getInterface ||
        getInterface(SVMS_ABI_VERSION_1, sizeof(g_api), &g_api) != SVMS_RESULT_OK) {
        std::puts("FAIL: no SVMS interface");
        return 1;
    }
    SVMS_SessionConfig cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.struct_version = SVMS_STRUCT_VERSION_1;
    if (g_api.create_session(&cfg, &g_session) != SVMS_RESULT_OK) {
        std::puts("FAIL: the session did not start on the test output");
        return 1;
    }
    if (g_api.load_soundfont_utf8(g_session, sf2.c_str()) != SVMS_RESULT_OK ||
        !WaitFor(&SoundFontLoaded, 5000)) {
        std::puts("FAIL: the test SoundFont did not load");
        return 1;
    }

    if (gpu) {
        HeldNotesReachBothChannels(false);
        HeldNotesReachBothChannels(true);
        g_api.destroy_session(g_session);
        FreeLibrary(dll);
        if (g_failures) {
            std::fprintf(stderr, "%d check(s) failed\n", g_failures);
            return 1;
        }
        std::puts("v4 GPU driver test passed");
        return 0;
    }
    if (v4) {
        SVMS_LiveParams live{};
        live.struct_size = sizeof(live);
        live.struct_version = SVMS_STRUCT_VERSION_1;
        CHECK(g_api.get_live_params(g_session, &live) == SVMS_RESULT_OK);
        CHECK(live.max_voices == 600000u);
    }
    FakeOutputPlays();
    RateChangeKeepsEventTiming();
    RestartGrowsCapacity();
    RestartStorm();
    RestartWithStageEdits();
    MicrosoftSynthMode();
    SetAudioOutputRejectsUnknown();
    QueryAfterFallback();

    g_api.destroy_session(g_session);
    FreeLibrary(dll);
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("audio restart tests passed");
    return 0;
}
