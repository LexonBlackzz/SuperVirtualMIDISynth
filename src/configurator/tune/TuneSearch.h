#ifndef SVMS_CONFIGURATOR_TUNE_TUNESEARCH_H
#define SVMS_CONFIGURATOR_TUNE_TUNESEARCH_H

// Auto-tune search: which trial to run next, whether a trial held, and what the
// results add up to. Pure logic: no processes, no telemetry, no clock.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace svms::cfg::tune {

enum class Accuracy { Exact, FewChunks, Anything };

struct TunePrefs {
    bool useGpu = false;
    Accuracy accuracy = Accuracy::Exact;
    uint32_t maxBufferFrames = 4096u;   // never above 4096 (realtime limit)
};

struct MachineInfo {
    uint32_t physicalCores = 1u;
    uint32_t performanceCores = 0u;   // 0 on single-class CPUs
    uint32_t efficiencyCores = 0u;
    std::vector<uint32_t> vulkanDevices;   // gpu_device indices (gpu::ListDevices(3))
    std::vector<uint32_t> cudaDevices;     // gpu::ListDevices(5)
    uint32_t currentBufferFrames = 1024u;
    uint32_t sampleRate = 48000u;
};

struct TrialSettings {
    uint32_t renderThreads = 0u;
    uint32_t shards = 1u;
    uint32_t affinityMode = 0u;
    uint32_t gpuApi = 0u;
    uint32_t gpuDevice = 0u;
    uint32_t bufferFrames = 1024u;
    uint32_t maxVoices = 4096u;
    uint32_t renderCapPercent = 0u;
    bool decimation = false;
    bool bulkAdmission = false;
    bool dropZeroLife = false;
    // Free at every accuracy stop (no audible change).
    bool fastTail = true;
    bool noteMerge = true;
    bool ccCollapse = true;
    uint32_t eventCapacity = 2097152u;   // ring capacity = max events per block
};

enum class Phase { Sustained, Chopped, Ramp, Storm };

// One telemetry reading (about four a second), merged with Kimrashi's line.
// Counters (overBudget, lateEvents) are cumulative since the engine started.
struct TrialSample {
    float cpuLoad = 0.0f;
    float p99 = 0.0f;
    float p999 = 0.0f;
    uint64_t overBudget = 0u;
    uint64_t lateEvents = 0u;
    uint32_t lateRun = 0u;   // longest run of over-budget blocks in a row so far
    uint32_t activeVoices = 0u;
    uint32_t gpuMode = 0u;   // 0 off, 1 requested but not running, 2 active
    uint32_t soundfontLoaded = 0u;
    double lagMs = 0.0;
    uint64_t nps = 0u;
};

enum class Verdict { Pass, Fail, GpuUnavailable, Invalid };

struct PassRules {
    uint32_t lateRunMax = 3u;   // over-budget blocks in a row that count as a dropout
    double blocksPerSample = 0.0;   // audio blocks between two samples (0 = no share check)
    double lateShareMax = 0.02;     // late blocks after the warm-up, as a share of all blocks
    double lagMsMax = 50.0;
};

// The first two seconds of a trial (at four samples a second) are warm-up.
constexpr int kWarmupSamples = 8;

// Invalid: the soundfont did not load, or too few samples after the warm-up.
// GpuUnavailable: the GPU stage was requested and did not start.
// Fail: a new run of lateRunMax over-budget blocks in a row (single late
// blocks are not heard), late events grew, or the player fell behind (lagMs).
// High p99/p99.9 alone is no failure.
Verdict Judge(const std::vector<TrialSample>& samples, bool gpuRequested, const PassRules& rules);

// Ring capacity and per-block cap (equal): four blocks' worth of events at
// `nps`, a power of two, at least 2097152, at most 16777216.
uint32_t EventCapacityForNps(uint64_t nps, uint32_t bufferFrames, uint32_t sampleRate);

// May the tuner set this setting (SettingsRegistry key) at this accuracy stop?
// Sound settings and the never-written shortcuts are always false.
bool AllowedAt(Accuracy accuracy, const char* settingsKey);

struct TrialRequest {
    TrialSettings settings;
    Phase phase = Phase::Chopped;
    uint64_t targetNps = 0u;
    double seconds = 10.0;
    const char* label = "";
};

struct TrialResult {
    TrialRequest request;
    Verdict verdict = Verdict::Invalid;
    std::vector<TrialSample> samples;
};

struct TuneOutcome {
    TrialSettings best;              // decent result (what "Apply decent result" writes)
    TrialSettings storm;             // best + render cap 85 at cappedStormVoices
    uint32_t decentVoices = 0u;
    uint64_t decentNps = 0u;         // notes/s the decent load needed to fill that pool
    uint64_t harshNps = 0u;          // highest storm NPS held at decentVoices
    uint32_t cappedStormVoices = 0u;
    bool rerunDrifted = false;
    bool gpuTested = false;          // GPU options were part of the search (Apply writes the GPU stage)
    bool invalid = false;            // a trial could not run at all (e.g. no soundfont)
    std::vector<std::string> notes;
};

class TuneSearch {
public:
    TuneSearch(const MachineInfo& machine, const TunePrefs& prefs, const TrialSettings& current);

    std::optional<TrialRequest> Next();   // nullopt = finished
    void Report(const TrialResult& result);
    const TuneOutcome& Outcome() const { return outcome_; }
    int EstimatedTrialsLeft() const;

private:
    enum class Stage { Baseline, Hardware, Decent, Harsh, Capped, Rerun, Done };
    void BuildFactor();
    void NextHardwareProbe();
    void StartDecent();
    void StartGpuOption();
    TrialSettings OptionSettings() const;
    void StartHarsh();
    void StartCapped();
    void Finish();
    TrialRequest Make(const TrialSettings& s, Phase phase, uint64_t nps, double seconds, const char* label) const;
    float Score(const TrialResult& r) const;

    MachineInfo machine_;
    TunePrefs prefs_;
    TuneOutcome outcome_;
    Stage stage_ = Stage::Baseline;
    std::optional<TrialRequest> pending_;

    // Hardware stage (coordinate descent).
    TrialSettings best_;
    float bestScore_ = 0.0f;
    bool haveReference_ = false;
    int factor_ = 0;
    std::vector<TrialSettings> candidates_;
    size_t candidate_ = 0;

    // Decent stage: one voice search per GPU option (off first), the most voices wins.
    struct GpuOption {
        uint32_t api, device;
    };
    std::vector<GpuOption> gpuOptions_;
    size_t gpuOption_ = 0;

    // Voice searches (log-space bisection; lo holds, hi does not).
    uint32_t lo_ = 0u, hi_ = 0u;
    bool decimationPass_ = false;  // capped: second search with decimation on
    uint32_t cappedPlain_ = 0u;
    uint64_t choppedNps_ = 64000u; // decent load rate, raised until it fills the pool
    bool fillLimited_ = false;     // even the top rate could not fill a probe
    uint32_t fillPeak_ = 0u;       // most voices the load reached then
    float choppedP99_ = 0.0f;      // the probe in flight: its Chopped half
    float optionP99_ = 0.0f;       // the current option at lo_
    float decentP99_ = 0.0f;       // the winner at decentVoices (drift baseline)

    size_t rampStep_ = 0;
};

} // namespace svms::cfg::tune

#endif
