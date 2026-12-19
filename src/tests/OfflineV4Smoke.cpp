// OfflineV4Smoke.cpp - the native offline session on the v4 core
// (SVMS_OFFLINE_FLAG_V4_CORE) through the real SVMSAPI.dll: events land on their exact
// frame, the output matches the v3 core's level, voices show in telemetry, and
// a reset silences the session.
#include <windows.h>

#include "include/svmsapi.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>

namespace {

using GetInterfaceProc = SVMS_Result (SVMS_CALL*)(uint32_t, uint32_t, SVMS_Interface*);

int g_failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++g_failures; }
}

void WriteU32(std::ofstream& f, uint32_t v) { f.write(reinterpret_cast<char*>(&v), 4); }
void WriteU16(std::ofstream& f, uint16_t v) { f.write(reinterpret_cast<char*>(&v), 2); }

// 1 s of a 441 Hz sine, mono 16-bit 44.1 kHz.
void WriteWav(const std::string& path) {
    const uint32_t frames = 44100u;
    std::ofstream f(path, std::ios::binary);
    f.write("RIFF", 4); WriteU32(f, 36u + frames * 2u); f.write("WAVE", 4);
    f.write("fmt ", 4); WriteU32(f, 16u); WriteU16(f, 1u); WriteU16(f, 1u);
    WriteU32(f, 44100u); WriteU32(f, 88200u); WriteU16(f, 2u); WriteU16(f, 16u);
    f.write("data", 4); WriteU32(f, frames * 2u);
    for (uint32_t i = 0; i < frames; ++i) {
        const double s = 0.5 * std::sin(2.0 * 3.14159265358979 * 441.0 * i / 44100.0);
        WriteU16(f, static_cast<uint16_t>(static_cast<int16_t>(s * 32767.0)));
    }
}

struct Run {
    float before = 0.0f;   // peak of the frames ahead of the note-on
    float after = 0.0f;    // peak of the frames from it on
    float quiet = 0.0f;    // peak after a reset
    uint32_t active = 0u;
};

constexpr uint32_t kBlock = 512u, kNoteAt = 100u;

// A4 at frame 100 of the first block; block 4 resets; block 5 renders silence.
bool Play(const SVMS_Interface& api, const std::string& sfz, bool v4, Run& run,
          uint32_t voices = 64u) {
    SVMS_OfflineSessionConfig config{};
    config.struct_size = sizeof(config);
    config.struct_version = SVMS_STRUCT_VERSION_1;
    config.session_kind = SVMS_SESSION_OFFLINE_RENDER;
    config.flags = v4 ? SVMS_OFFLINE_FLAG_V4_CORE : 0u;
    config.sample_rate = 44100u;
    config.max_voices = voices;
    config.render_threads = 1u;
    config.max_block_frames = kBlock;
    config.render_backend = SVMS_RENDER_BACKEND_SCALAR;
    config.limiter_algorithm = SVMS_LIMITER_CLASSIC;
    config.master_volume = 1.0f;
    config.limiter_threshold = 0.95f;
    config.limiter_lookahead_ms = 3.0f;
    config.limiter_attack_ms = 0.5f;
    config.limiter_release_ms = 100.0f;
    SVMS_Session session = 0;
    if (api.create_offline_session(&config, sfz.c_str(), &session) != SVMS_RESULT_OK) return false;
    float left[kBlock], right[kBlock];
    for (uint32_t block = 0; block < 6u; ++block) {
        SVMS_OfflineEvent events[1]{};
        uint32_t count = 0u;
        if (block == 0u) events[count++] = {kNoteAt, 0x90u | (69u << 8u) | (100u << 16u), {0u, 0u}};
        if (block == 4u) api.reset(session);
        if (api.render_offline(session, events, count, left, right, kBlock) != SVMS_RESULT_OK) return false;
        for (uint32_t i = 0; i < kBlock; ++i) {
            const float v = std::fabs(left[i]);
            if (block == 0u && i < kNoteAt) run.before = (std::max)(run.before, v);
            else if (block < 4u) run.after = (std::max)(run.after, v);
            else if (block == 5u) run.quiet = (std::max)(run.quiet, v);
        }
        if (block == 3u) {
            SVMS_OfflineTelemetry t{};
            t.struct_size = sizeof(t);
            t.struct_version = SVMS_STRUCT_VERSION_1;
            if (api.get_offline_telemetry(session, &t) == SVMS_RESULT_OK) run.active = t.active_voices;
        }
    }
    api.destroy_session(session);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::puts("FAIL: expected <SVMSAPI.dll path>"); return 1; }
    HMODULE module = LoadLibraryA(argv[1]);
    if (!module) { std::puts("FAIL: could not load the runtime"); return 1; }
    const auto getInterface = reinterpret_cast<GetInterfaceProc>(
        GetProcAddress(module, "SVMS_GetInterface"));
    SVMS_Interface api{};
    if (!getInterface || getInterface(SVMS_ABI_VERSION_1, sizeof(api), &api) != SVMS_RESULT_OK) {
        std::puts("FAIL: no interface");
        return 1;
    }

    char tempDir[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tempDir);
    const std::string dir = std::string(tempDir) + "svms_v4_offline_" +
                            std::to_string(GetCurrentProcessId()) + "\\";
    CreateDirectoryA(dir.c_str(), nullptr);
    WriteWav(dir + "tone.wav");
    { std::ofstream f(dir + "tone.sfz");
      f << "<region> sample=tone.wav pitch_keycenter=69 lokey=0 hikey=127\n"; }
    const std::string sfz = dir + "tone.sfz";

    // The flag picks the core per session, whatever the user's config says.
    Run v3, v4;
    Check(Play(api, sfz, false, v3), "v3 session renders");
    Check(Play(api, sfz, true, v4), "v4 session renders");

    // v4 takes a pool far past v3's ceiling; v3 still refuses it.
    Run big;
    Check(Play(api, sfz, true, big, 1000000u), "v4 session with a million voices");
    Run refused;
    Check(!Play(api, sfz, false, refused, 1000000u), "v3 session refuses a million voices");

    Check(v4.before == 0.0f, "v4: silent before the note-on frame");
    Check(v4.after > 0.01f, "v4: the note sounds");
    Check(std::fabs(v4.after - v3.after) < v3.after * 0.1f, "v4 level matches v3");
    Check(v4.active >= 1u, "v4 telemetry counts the voice");
    // What is left is the reverb's own tail, which the v3 core leaves too.
    Check(v4.quiet <= v3.quiet * 1.01f && v4.quiet < v4.after * 0.05f, "v4: reset silences the voices");

    DeleteFileA((dir + "tone.wav").c_str());
    DeleteFileA((dir + "tone.sfz").c_str());
    RemoveDirectoryA(dir.c_str());
    if (g_failures == 0) std::puts("PASS: native offline session on the v4 core");
    return g_failures == 0 ? 0 : 1;
}
