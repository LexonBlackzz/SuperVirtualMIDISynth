// AndroidLiveSmoke.cpp - the live library on a phone, played into a file and at
// last, silently, on the phone's own output: a missing SoundFont fails cleanly, a note starts when it should,
// restarts work, and after a freeze new notes are not late for good.
//   svms_android_live_smoke <libsvmsapi.so> <work folder>
#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr uint32_t kRate = 48000u, kBlock = 1024u, kLead = 3u * kBlock;

int g_failures = 0;
void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
}

double Now() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return double(t.tv_sec) + double(t.tv_nsec) * 1e-9;
}

template <class T> void Put(std::ofstream& f, T v) { f.write(reinterpret_cast<char*>(&v), sizeof(v)); }

// 1 s of a 441 Hz sine, mono 16-bit 44.1 kHz.
void WriteWav(const std::string& path) {
    const uint32_t frames = 44100u;
    std::ofstream f(path, std::ios::binary);
    f.write("RIFF", 4); Put(f, uint32_t(36u + frames * 2u)); f.write("WAVEfmt ", 8);
    Put(f, uint32_t(16)); Put(f, uint16_t(1)); Put(f, uint16_t(1));
    Put(f, uint32_t(44100)); Put(f, uint32_t(88200)); Put(f, uint16_t(2)); Put(f, uint16_t(16));
    f.write("data", 4); Put(f, uint32_t(frames * 2u));
    for (uint32_t i = 0; i < frames; ++i)
        Put(f, int16_t(16383.0 * std::sin(2.0 * 3.14159265358979 * 441.0 * i / 44100.0)));
}

std::string g_work;
void WriteConfig(const std::string& soundfont, int volume = 1) {
    std::ofstream f(g_work + "/SuperVirtualMIDISynth/config.json");
    f << "{\"schema_version\": 1, \"audio\": {\"sample_rate\": " << kRate << ", \"buffer_frames\": " << kBlock
      << "}, \"synth\": {\"core\": \"v4\", \"max_voices\": 64, \"master_volume\": " << volume << ", \"soundfont\": \"" << soundfont << "\"}}\n";
}

size_t FramesWritten() {
    struct stat s{};
    return stat((g_work + "/out.pcm").c_str(), &s) == 0 ? size_t(s.st_size) / 8u : 0u;
}

// The first audible frame at or after `from`, or SIZE_MAX.
size_t Onset(size_t from, float* before = nullptr) {
    std::ifstream f(g_work + "/out.pcm", std::ios::binary);
    std::vector<float> all(FramesWritten() * 2u);
    f.read(reinterpret_cast<char*>(all.data()), std::streamsize(all.size() * sizeof(float)));
    if (before) *before = 0.0f;
    for (size_t i = from; i < all.size() / 2u; ++i) {
        const float v = std::fabs(all[2u * i]);
        if (v > 0.005f) return i;
        if (before) *before = (std::max)(*before, v);
    }
    return SIZE_MAX;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    g_work = argv[2];
    mkdir(g_work.c_str(), 0755);
    mkdir((g_work + "/SuperVirtualMIDISynth").c_str(), 0755);
    WriteWav(g_work + "/tone.wav");
    std::ofstream(g_work + "/tone.sfz") << "<region> sample=tone.wav pitch_keycenter=69 loop_mode=loop_continuous "
                                           "loop_start=0 loop_end=44099 ampeg_release=0.01\n";
    setenv("XDG_CONFIG_HOME", g_work.c_str(), 1);
    // A config.json in the current folder or beside the library would win.
    if (std::ifstream("config.json").good()) { std::printf("remove config.json from here first\n"); return 2; }
    setenv("SVMS_TEST_PCM_FILE", (g_work + "/out.pcm").c_str(), 1);
    void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) { std::fprintf(stderr, "%s\n", dlerror()); return 3; }
    const auto start = reinterpret_cast<void* (*)()>(dlsym(library, "InitializeKDMAPIStream"));
    const auto stop = reinterpret_cast<int (*)()>(dlsym(library, "TerminateKDMAPIStream"));
    const auto send = reinterpret_cast<void (*)(uint32_t)>(dlsym(library, "SendDirectData"));
    const auto voices = reinterpret_cast<uint32_t (*)()>(dlsym(library, "GetVoiceCount"));
    if (!start || !stop || !send || !voices || !dlsym(library, "SVMS_GetInterface")) return 4;
    constexpr uint32_t kOn = 0x90u | (69u << 8u) | (100u << 16u), kOff = 0x80u | (69u << 8u);

    // First run without a settings file, then with the one it wrote.
    const std::string config = g_work + "/SuperVirtualMIDISynth/config.json";
    unlink(config.c_str());
    setenv("SVMS_SOUNDFONT", (g_work + "/tone.sfz").c_str(), 1);
    Check(start() != nullptr, "starts without settings");
    stop();
    std::ifstream settings(config);
    const std::string text((std::istreambuf_iterator<char>(settings)), {});
    Check(text.find("\"core\": \"v4\"") != std::string::npos &&
              text.find("\"sample_rate\": 48000") != std::string::npos, "and writes the phone defaults");
    Check(start() != nullptr, "starts with those");
    stop();
    unsetenv("SVMS_SOUNDFONT");

    WriteConfig(g_work + "/missing.sf2");
    Check(start() == nullptr, "a missing SoundFont does not start");

    WriteConfig(g_work + "/tone.sfz");
    double t0 = Now();
    Check(start() != nullptr, "starts");
    const double t1 = Now();
    usleep(300000);
    const double sent = Now();
    send(kOn);
    usleep(300000);
    Check(voices() == 1u, "one voice plays");
    send(kOff);
    usleep(300000);
    Check(voices() == 0u, "and ends");
    stop();
    float before = 0.0f;
    size_t at = Onset(0u, &before);
    // The clock starts somewhere inside start().
    Check(at != SIZE_MAX && double(at) >= (sent - t1) * kRate + kLead - 48.0 &&
              double(at) <= (sent - t0) * kRate + kLead + 480.0, "the note starts on its frame");
    Check(before == 0.0f, "nothing sounds before it");
    std::printf("     onset at %zu, %.0f..%.0f expected\n", at, (sent - t1) * kRate + kLead, (sent - t0) * kRate + kLead);

    bool all = true;
    for (int i = 0; i < 20 && all; ++i) {
        all = start() != nullptr;
        send(kOn);
        stop();
    }
    Check(all, "restarts twenty times");

    Check(start() != nullptr, "starts again");
    usleep(200000);
    const pid_t self = getpid();
    if (const pid_t child = fork(); child == 0) {   // freezes this process for a second
        kill(self, SIGSTOP);
        usleep(1000000);
        kill(self, SIGCONT);
        _exit(0);
    }
    usleep(300000);
    const size_t written = FramesWritten();
    send(kOn);
    usleep(500000);
    stop();
    at = Onset(0u);
    Check(at != SIZE_MAX && at > written && at - written < 3u * kLead, "a note after a freeze is not late");
    std::printf("     %zu frames after it was sent\n", at - written);
    // The phone's own output, at volume 0.
    unsetenv("SVMS_TEST_PCM_FILE");
    WriteConfig(g_work + "/tone.sfz", 0);
    for (int i = 0; i < 3; ++i) {
        Check(start() != nullptr, "the phone's output opens");
        // Sound hardware that slept takes a while to start.
        const double sentAt = Now();
        send(kOn);
        while (voices() == 0u && Now() - sentAt < 2.0) usleep(10000);
        Check(voices() == 1u, "a note plays on it");
        std::printf("     %.0f ms after it was sent\n", (Now() - sentAt) * 1000.0);
        send(kOff);
        usleep(400000);
        Check(voices() == 0u, "and ends");
        stop();
    }
    std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
