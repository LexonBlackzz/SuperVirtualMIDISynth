#include "configurator/tune/TrialRunner.h"

#include "configurator/EngineLink.h"
#include "configurator/tune/StressMidi.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace svms::cfg::tune {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr auto kSampleEvery = std::chrono::milliseconds(250);
constexpr auto kFirstLineTimeout = std::chrono::seconds(90);   // SoundFont load + player start
constexpr auto kLinkTimeout = std::chrono::seconds(20);
constexpr auto kSilenceTimeout = std::chrono::seconds(10);
constexpr double kPlayingAfter = 0.5;   // song seconds
constexpr double kLoopMargin = 60.0;   // Kimrashi plays on past the trial; we stop it
constexpr wchar_t kConfigVariable[] = L"SVMS_TEST_LOCAL_CONFIG_PATH";

const char* PhaseName(Phase p) {
    switch (p) {
    case Phase::Sustained: return "sustained";
    case Phase::Chopped: return "chopped";
    case Phase::Ramp: return "ramp";
    case Phase::Storm: return "storm";
    }
    return "load";
}

void ApplyPerformance(ConfigValues& v, const TrialSettings& s) {
    v.renderThreads = s.renderThreads;
    v.shards = s.shards;
    v.threadAffinityMode = s.affinityMode;
    v.gpuApi = s.gpuApi;
    v.gpuDevice = s.gpuDevice;
    v.bufferFrames = s.bufferFrames;
    v.maxVoices = s.maxVoices;
    v.renderCapPercent = s.renderCapPercent;
    v.decimation = s.decimation;
    v.bulkAdmissionPercent = 0u;   // not searched: measured off
    v.dropZeroLifeVictims = s.dropZeroLife;
    v.fastChunkMath = s.fastTail;
    v.noteMerge = s.noteMerge;
    v.ccCollapse = s.ccCollapse;
    v.eventRingCapacity = s.eventCapacity;
    v.maxEventsPerBlock = s.eventCapacity;
}

// The current environment with `name=value` set, as a CreateProcessW block.
std::vector<wchar_t> EnvironmentWith(const wchar_t* name, const std::wstring& value) {
    std::vector<wchar_t> block;
    const std::wstring prefix = std::wstring(name) + L"=";
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += std::wcslen(p) + 1) {
            if (_wcsnicmp(p, prefix.c_str(), prefix.size()) == 0) continue;
            block.insert(block.end(), p, p + std::wcslen(p) + 1);
        }
        FreeEnvironmentStringsW(env);
    }
    const std::wstring entry = prefix + value;
    block.insert(block.end(), entry.begin(), entry.end());
    block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

// Reads Kimrashi's stdout line by line, keeping the latest per-second line.
struct LineReader {
    HANDLE pipe = nullptr;
    std::mutex mutex;
    std::optional<TrialSample> latest;
    Clock::time_point lastLine{};
    bool sawLine = false;
    int lines = 0;
    std::atomic<bool> done{false};
    std::thread thread;

    void Start() {
        thread = std::thread([this] {
            std::string pending;
            char buffer[4096];
            DWORD read = 0;
            while (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
                pending.append(buffer, read);
                size_t nl;
                while ((nl = pending.find('\n')) != std::string::npos) {
                    const std::string line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    double t = 0.0;
                    if (auto s = ParseKimrashiLine(line, &t)) {
                        std::lock_guard<std::mutex> lock(mutex);
                        latest = s;
                        lastLine = Clock::now();
                        if (KimrashiPlaying(++lines, t)) sawLine = true;
                    }
                }
            }
            done = true;
        });
    }

    // The pipe normally closes with the player. If some other process holds
    // the write end too, cancel the blocked read instead of waiting forever.
    void Stop() {
        while (!done.load()) {
            CancelSynchronousIo(thread.native_handle());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        thread.join();
    }
};

} // namespace

void ApplyTrialSettings(ConfigValues& values, const TrialSettings& s) {
    ApplyPerformance(values, s);
    values.masterVolume = kTrialMasterVolume;
}

void ApplyChosenSettings(ConfigValues& values, const TrialSettings& s, Accuracy accuracy, bool gpuTested) {
    const ConfigValues before = values;
    ApplyPerformance(values, s);
    // Put back what this run did not search.
    values.bulkAdmissionPercent = before.bulkAdmissionPercent;
    if (!gpuTested) {
        values.gpuApi = before.gpuApi;
        values.gpuDevice = before.gpuDevice;
    }
    if (!AllowedAt(accuracy, "renderCap")) values.renderCapPercent = before.renderCapPercent;
    if (!AllowedAt(accuracy, "dropZeroLife")) values.dropZeroLifeVictims = before.dropZeroLifeVictims;
    if (!AllowedAt(accuracy, "decim")) values.decimation = before.decimation;
}

bool KimrashiPlaying(int lineIndex, double t) {
    // The first line (t = 0) comes before the synth has finished starting;
    // playing means time has moved, or a second per-second line arrived
    // (short loops restart song time before it reaches kPlayingAfter).
    return t > kPlayingAfter || lineIndex >= 2;
}

namespace {
std::atomic<uint32_t> g_trialPid{0u};
}

uint32_t RunningTrialPid() {
    return g_trialPid.load();
}

std::optional<TrialSample> ParseKimrashiLine(const std::string& line, double* songSeconds) {
    if (line.empty() || line[0] != '{') return std::nullopt;
    const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("t") || !j.contains("lag_ms")) return std::nullopt;
    if (songSeconds) *songSeconds = j.value("t", 0.0);
    TrialSample s;
    s.lagMs = j.value("lag_ms", 0.0);
    s.nps = j.value("nps", uint64_t{0});
    return s;
}

TrialSample SampleFromTelemetry(const SVMS_TelemetryV3& t) {
    TrialSample s;
    s.cpuLoad = t.cpu_load_percent;
    s.p99 = t.census.callback_p99_percent;
    s.p999 = t.census.callback_p999_percent;
    s.overBudget = t.census.over_budget_callbacks;
    s.lateEvents = t.census.late_events;
    s.lateRun = t.census.max_consecutive_over_budget;
    s.activeVoices = t.census.active_voices;
    s.gpuMode = t.gpu_mode;
    s.soundfontLoaded = t.census.soundfont_loaded;
    return s;
}

std::wstring KimrashiArguments(const std::wstring& midi, const std::wstring& synthDll, double loopSeconds,
                               uint32_t parentPid) {
    wchar_t loop[32];
    std::swprintf(loop, 32, L"%g", loopSeconds);
    return L"--play \"" + midi + L"\" --no-skip --json --loop-for " + loop + L" --parent-pid " +
           std::to_wstring(parentPid) + L" --dll \"" + synthDll + L"\"";
}

TrialResult RunTrial(const TrialEnvironment& env, const TrialRequest& request, const std::atomic<bool>& cancel,
                     const std::function<void(const TrialSample&)>& onSample, std::string* note) {
    TrialResult result;
    result.request = request;
    result.verdict = Verdict::Invalid;
    auto fail = [&](const std::string& why) {
        if (note) *note = why;
        return result;
    };

    // The stress pattern (shared by every trial of the same phase and rate).
    const fs::path midi = fs::path(env.runDir) /
                          (std::string(PhaseName(request.phase)) + "-" + std::to_string(request.targetNps) + ".mid");
    std::error_code ec;
    fs::create_directories(env.runDir, ec);
    if (!fs::exists(midi, ec) &&
        !WriteStressMidiFile(midi.wstring(), request.phase, request.targetNps,
                             StressPatternSeconds(request.phase, request.targetNps), 1u))
        return fail("could not write the test pattern");

    // The trial config: the user's file with this trial's performance settings.
    const fs::path config = fs::path(env.runDir) / L"trial.json";
    {
        ConfigDocument doc;
        if (env.baseConfigPath.empty() || !doc.Load(env.baseConfigPath)) doc.LoadDefaults();
        doc.Working() = env.base;
        ApplyTrialSettings(doc.Working(), request.settings);
        if (!doc.SaveAtomic(config.wstring())) return fail("could not write the trial settings");
    }

    // Kimrashi, in a job that kills it when we close the handle (or die).
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        if (job) CloseHandle(job);
        return fail("could not set up the player process");
    }
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0)) {
        CloseHandle(job);
        return fail("could not set up the player process");
    }
    SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si = {sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullptr;
    si.hStdOutput = writeEnd;
    si.hStdError = nul;
    PROCESS_INFORMATION pi = {};
    std::wstring cmd = L"\"" + env.kimrashiExe + L"\" " +
                       KimrashiArguments(midi.wstring(), env.synthDll, request.seconds + kLoopMargin,
                                         GetCurrentProcessId());
    std::vector<wchar_t> environment = EnvironmentWith(kConfigVariable, config.wstring());
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                        environment.data(), env.runDir.c_str(), &si, &pi);
    CloseHandle(writeEnd);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(readEnd);
        CloseHandle(job);
        return fail("could not start Kimrashi");
    }
    // Outside the job it would outlive us and play beside the next trial.
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(readEnd);
        CloseHandle(job);
        return fail("could not contain the player process");
    }
    g_trialPid = pi.dwProcessId;
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    LineReader reader;
    reader.pipe = readEnd;
    reader.Start();

    auto exitNote = [&](const char* what) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        static const char* const kCodes[] = {"", "error", "bad arguments", "the synth DLL did not load",
                                             "the MIDI did not load", "the player stopped responding"};
        std::string why = what;
        if (code != STILL_ACTIVE && code != 0u)
            why += code < 6 ? std::string(" (Kimrashi: ") + kCodes[code] + ")" : " (Kimrashi exit " + std::to_string(code) + ")";
        return why;
    };
    std::string why;
    EngineLink link;
    const Clock::time_point begin = Clock::now();
    Clock::time_point linked{};
    while (!cancel.load()) {
        std::this_thread::sleep_for(kSampleEvery);
        const bool alive = WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT;
        bool sawLine;
        Clock::time_point lastLine;
        std::optional<TrialSample> latest;
        {
            std::lock_guard<std::mutex> lock(reader.mutex);
            sawLine = reader.sawLine;
            lastLine = reader.lastLine;
            latest = reader.latest;
        }
        if (!alive) {
            why = exitNote("the player stopped early");
            break;
        }
        if (!sawLine) {   // still loading the SoundFont
            if (Clock::now() - begin > kFirstLineTimeout) {
                why = exitNote("the player did not start playing");
                break;
            }
            continue;
        }
        if (Clock::now() - lastLine > kSilenceTimeout) {
            why = "the player stopped reporting";
            break;
        }
        if (!link.IsOpen()) {
            if (linked == Clock::time_point{}) linked = Clock::now();
            if (!link.Open(pi.dwProcessId)) {
                if (Clock::now() - linked > kLinkTimeout) {
                    why = "could not read the synth's numbers from the player";
                    break;
                }
                continue;
            }
        }
        SVMS_TelemetryV3 t{};
        t.struct_size = sizeof(t);
        t.struct_version = SVMS_STRUCT_VERSION_1;
        if (!link.ReadTelemetry(t)) continue;
        TrialSample s = SampleFromTelemetry(t);
        if (latest) {
            s.lagMs = latest->lagMs;
            s.nps = latest->nps;
        }
        result.samples.push_back(s);
        if (onSample) onSample(s);
        if (result.samples.size() * kSampleEvery.count() >= request.seconds * 1000.0) break;
    }
    link.Close();
    TerminateJobObject(job, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    g_trialPid = 0u;
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    reader.Stop();
    CloseHandle(readEnd);

    if (cancel.load()) return fail("cancelled");
    if (!why.empty()) return fail(why);
    PassRules rules;
    const double rate = env.base.sampleRate ? env.base.sampleRate : 48000.0;
    rules.blocksPerSample = kSampleEvery.count() / 1000.0 * rate / std::max(1u, request.settings.bufferFrames);
    result.verdict = Judge(result.samples, request.settings.gpuApi != 0u, rules);
    return result;
}

} // namespace svms::cfg::tune
