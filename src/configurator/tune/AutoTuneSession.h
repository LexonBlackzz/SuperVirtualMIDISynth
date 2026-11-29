#ifndef SVMS_CONFIGURATOR_TUNE_AUTOTUNESESSION_H
#define SVMS_CONFIGURATOR_TUNE_AUTOTUNESESSION_H

// One auto-tune run on a worker thread: download Kimrashi, run the search's
// trials, measure what the user's sound settings and the never-written
// shortcuts cost, clean up. The page reads a snapshot every frame.

#include "configurator/ConfigDocument.h"
#include "configurator/tune/TuneSearch.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace svms::cfg::tune {

// What one extra measurement found: "<name> costs about N% load" for the user's
// sound settings, or "N% less load with <name>, but <caveat>" for a shortcut.
struct CostLine {
    std::string text;
};

struct SessionView {
    enum class State { Idle, Downloading, Running, Done, Failed } state = State::Idle;
    std::string status;            // one line: what is happening, or why it failed
    bool cancelling = false;       // Cancel pressed, the worker is still finishing
    TrialRequest current;
    bool haveCurrent = false;
    TrialSample latest;
    std::vector<TrialResult> history;
    TuneOutcome outcome;
    std::vector<CostLine> costs;
    int trialsLeft = 0;
    std::vector<std::string> gpuNames;   // index = gpu_device, for the Vulkan stage
};

class AutoTuneSession {
public:
    AutoTuneSession() = default;
    ~AutoTuneSession();
    AutoTuneSession(const AutoTuneSession&) = delete;
    AutoTuneSession& operator=(const AutoTuneSession&) = delete;

    // `synthDll`: the KDMAPI module the trials load.
    void Start(const TunePrefs& prefs, const ConfigDocument& doc, const std::wstring& synthDll);
    void Cancel();   // returns at once; the run winds down in the background
    void Stop();     // cancels and waits (window closing)
    bool Busy() const;
    SessionView Snapshot() const;
    void Reset();   // back to Idle once Done/Failed

private:
    void Worker(TunePrefs prefs, ConfigValues base, std::wstring basePath, std::wstring synthDll);
    template <typename F> void Update(F&& f) {
        std::lock_guard<std::mutex> lock(mutex_);
        f(view_);
    }

    mutable std::mutex mutex_;
    SessionView view_;
    std::thread worker_;
    std::atomic<bool> cancel_{false};
};

// Logical-processor topology for the search (physical cores, P/E split).
MachineInfo DetectMachine(uint32_t bufferFrames, uint32_t sampleRate, bool listGpus);

} // namespace svms::cfg::tune

#endif
