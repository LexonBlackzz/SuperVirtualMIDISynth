#include "configurator/tune/AutoTuneSession.h"

#include "configurator/tune/KimrashiFetch.h"
#include "configurator/tune/TrialRunner.h"
#include "render/GpuDevices.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace svms::cfg::tune {

namespace {

constexpr double kExtraSeconds = 10.0;
constexpr uint64_t kExtraNps = 64000u;

TrialSettings FromValues(const ConfigValues& v) {
    TrialSettings s;
    s.renderThreads = v.renderThreads;
    s.shards = std::max(1u, v.shards);
    s.affinityMode = v.threadAffinityMode;
    // Auto / OpenGL / D3D11 cannot pick a device: the search starts CPU-only.
    s.gpuApi = v.gpuApi == 3u || v.gpuApi == 5u ? v.gpuApi : 0u;
    s.gpuDevice = v.gpuDevice;
    s.bufferFrames = v.bufferFrames;
    s.maxVoices = v.maxVoices;
    s.eventCapacity = std::max(v.eventRingCapacity, 2097152u);
    return s;
}

float MedianP99(const TrialResult& r) {
    if (r.samples.size() <= static_cast<size_t>(kWarmupSamples)) return 0.0f;
    std::vector<float> p;
    for (size_t i = kWarmupSamples; i < r.samples.size(); ++i) p.push_back(r.samples[i].p99);
    std::nth_element(p.begin(), p.begin() + p.size() / 2, p.end());
    return p[p.size() / 2];
}

} // namespace

MachineInfo DetectMachine(uint32_t bufferFrames, uint32_t sampleRate, bool listGpus) {
    MachineInfo m;
    m.currentBufferFrames = bufferFrames;
    m.sampleRate = sampleRate;
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    std::vector<uint8_t> buffer(bytes);
    std::map<BYTE, uint32_t> perClass;
    uint32_t cores = 0;
    if (bytes && GetLogicalProcessorInformationEx(
                     RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()),
                     &bytes)) {
        for (DWORD at = 0; at < bytes;) {
            auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + at);
            ++cores;
            ++perClass[info->Processor.EfficiencyClass];
            at += info->Size;
        }
    }
    m.physicalCores = std::max(1u, cores);
    if (perClass.size() >= 2) {   // fastest class = P-cores, the next one down = E-cores
        auto it = perClass.rbegin();
        m.performanceCores = it->second;
        m.efficiencyCores = (++it)->second;
    } else {
        m.performanceCores = m.physicalCores;
    }
    if (listGpus) {
        for (uint32_t i = 0; i < gpu::ListDevices(3u).size(); ++i) m.vulkanDevices.push_back(i);
        for (uint32_t i = 0; i < gpu::ListDevices(5u).size(); ++i) m.cudaDevices.push_back(i);
    }
    return m;
}

AutoTuneSession::~AutoTuneSession() {
    Stop();
}

void AutoTuneSession::Stop() {
    cancel_ = true;
    if (worker_.joinable()) worker_.join();
}

void AutoTuneSession::Start(const TunePrefs& prefs, const ConfigDocument& doc, const std::wstring& synthDll) {
    if (Busy()) return;
    if (worker_.joinable()) worker_.join();
    cancel_ = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        view_ = SessionView{};
        view_.state = SessionView::State::Downloading;
        view_.status = "Downloading Kimrashi from GitHub...";
    }
    worker_ = std::thread(&AutoTuneSession::Worker, this, prefs, doc.Working(), doc.GetActivePath(), synthDll);
}

// Only raises the flag: the worker notices within a trial's sampling step (or
// the download's next read) and finishes on its own; the page stays responsive.
void AutoTuneSession::Cancel() {
    cancel_ = true;
    Update([](SessionView& v) {
        if (v.state == SessionView::State::Downloading || v.state == SessionView::State::Running) {
            v.cancelling = true;
            v.status = "Stopping...";
        }
    });
}

bool AutoTuneSession::Busy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return view_.state == SessionView::State::Downloading || view_.state == SessionView::State::Running;
}

SessionView AutoTuneSession::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return view_;
}

void AutoTuneSession::Reset() {
    if (Busy()) return;
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    view_ = SessionView{};
}

void AutoTuneSession::Worker(TunePrefs prefs, ConfigValues base, std::wstring basePath, std::wstring synthDll) {
    auto fail = [&](const std::string& why) {
        Update([&](SessionView& v) {
            v.state = cancel_ ? SessionView::State::Idle : SessionView::State::Failed;
            v.status = cancel_ ? "Cancelled." : why;
        });
    };
    const std::wstring runDir = CreateRunDir();
    if (runDir.empty()) return fail("Could not create a folder for the test.");
    std::string why;
    const std::wstring exe = FetchKimrashi(runDir, cancel_, &why);
    if (exe.empty()) {
        RemoveRunDir(runDir);
        return fail("Could not download Kimrashi: " + why + ".");
    }

    const MachineInfo machine = DetectMachine(base.bufferFrames, base.sampleRate, prefs.useGpu);
    std::vector<std::string> gpuNames = prefs.useGpu ? gpu::ListDevices(3u) : std::vector<std::string>{};
    TuneSearch search(machine, prefs, FromValues(base));
    Update([&](SessionView& v) {
        v.state = SessionView::State::Running;
        v.status = "Testing...";
        v.gpuNames = gpuNames;
        v.trialsLeft = search.EstimatedTrialsLeft();
    });

    TrialEnvironment env;
    env.runDir = runDir;
    env.kimrashiExe = exe;
    env.synthDll = synthDll;
    env.baseConfigPath = basePath;
    env.base = base;
    auto run = [&](const TrialRequest& request, const TrialEnvironment& e) {
        Update([&](SessionView& v) {
            v.current = request;
            v.haveCurrent = true;
        });
        std::string note;
        TrialResult r = RunTrial(e, request, cancel_,
                                 [&](const TrialSample& s) { Update([&](SessionView& v) { v.latest = s; }); }, &note);
        if (!note.empty() && r.verdict == Verdict::Invalid)
            Update([&](SessionView& v) { v.status = "Last trial: " + note; });
        Update([&](SessionView& v) { v.history.push_back(r); });
        return r;
    };

    while (!cancel_) {
        const std::optional<TrialRequest> next = search.Next();
        if (!next) break;
        search.Report(run(*next, env));
        Update([&](SessionView& v) { v.trialsLeft = search.EstimatedTrialsLeft(); });
    }
    if (cancel_) {
        RemoveRunDir(runDir);
        return fail("Cancelled.");
    }
    TuneOutcome outcome = search.Outcome();

    // What the user's sound settings cost, and what the never-written
    // shortcuts would save, each against one reference trial.
    std::vector<CostLine> costs;
    if (!outcome.invalid && outcome.decentVoices > 0u) {
        TrialRequest reference;
        reference.settings = outcome.best;
        reference.phase = Phase::Chopped;
        reference.targetNps = std::max(outcome.decentNps, kExtraNps);   // the rate that filled the pool
        reference.seconds = kExtraSeconds;
        reference.label = "reference";
        const float base99 = MedianP99(run(reference, env));
        struct Extra {
            const char* label;
            bool applies;
            void (*edit)(ConfigValues&);
            const char* name;
            const char* caveat;   // nullptr = a sound setting the user has on
        };
        const Extra extras[] = {
            {"phase rotation off", base.phaseRotationMode != 0u, [](ConfigValues& v) { v.phaseRotationMode = 0u; },
             "Phase rotation", nullptr},
            {"channel limiter off", base.channelLimiterEnabled, [](ConfigValues& v) { v.channelLimiterEnabled = false; },
             "The channel limiter", nullptr},
            {"reverb off", base.enableReverb, [](ConfigValues& v) { v.enableReverb = false; }, "Reverb", nullptr},
            {"combine rapid repeats", base.noteOnCollapseThreshold <= 1u,
             [](ConfigValues& v) { v.noteOnCollapseThreshold = 2u; }, "combine rapid repeats",
             "it merges fast repeated notes into one"},
            {"block timing", !base.blockTiming, [](ConfigValues& v) { v.blockTiming = true; }, "block timing",
             "it moves every note to the start of its audio block"},
            {"minimum note length", base.minNoteMs == 0u, [](ConfigValues& v) { v.minNoteMs = 10u; },
             "a 10 ms minimum note length", "it lengthens short notes"},
            {"never skip ahead", !base.unboundedRender, [](ConfigValues& v) { v.unboundedRender = true; },
             "never skip ahead", "the audio may fall behind under heavy load"},
        };
        for (const Extra& x : extras) {
            if (cancel_ || !x.applies || base99 <= 0.0f) continue;
            TrialEnvironment e = env;
            x.edit(e.base);
            TrialRequest r = reference;
            r.label = x.label;
            const TrialResult res = run(r, e);
            if (res.verdict != Verdict::Pass) continue;
            const float p99 = MedianP99(res);
            const int percent = static_cast<int>(std::lround(100.0 * (base99 - p99) / base99));
            if (x.caveat) {
                if (percent > 0)
                    costs.push_back({std::to_string(percent) + "% less load with " + x.name + ", but " + x.caveat + "."});
            } else {
                costs.push_back({std::string(x.name) + " costs about " + std::to_string(std::max(0, percent)) + "% load."});
            }
        }
    }
    RemoveRunDir(runDir);
    Update([&](SessionView& v) {
        v.outcome = outcome;
        v.costs = costs;
        v.trialsLeft = 0;
        v.haveCurrent = false;
        if (cancel_) {
            v.state = SessionView::State::Idle;
            v.status = "Cancelled.";
        } else {
            v.state = SessionView::State::Done;
            v.status = outcome.invalid ? "The test could not run." : "Done.";
        }
    });
}

} // namespace svms::cfg::tune
