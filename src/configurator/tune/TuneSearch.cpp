#include "configurator/tune/TuneSearch.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace svms::cfg::tune {

namespace {

constexpr uint32_t kProbeVoices = 16384u;
constexpr uint64_t kChoppedNps = 64000u;
constexpr uint64_t kMaxDecentNps = 4000000u;   // past this the "decent" load is a storm
constexpr double kFillFraction = 0.9;          // a probe counts once 90% of its pool sounds

uint32_t PeakVoices(const TrialResult& r) {
    uint32_t peak = 0u;
    for (size_t i = kWarmupSamples; i < r.samples.size(); ++i) peak = std::max(peak, r.samples[i].activeVoices);
    return peak;
}
constexpr uint32_t kMinVoices = 1024u;
constexpr uint32_t kMaxVoices = 524288u;
constexpr uint32_t kAboveMax = kMaxVoices * 2u;   // "nothing failed yet" for the bisection
constexpr double kVoicePrecision = 1.05;          // stop when hi/lo is within 5%
constexpr float kKeepImprovement = 0.97f;         // a factor change must cut p99 by 3%
constexpr float kDriftLimit = 1.10f;              // re-run more than 10% worse = drift
constexpr uint64_t kRampSteps[] = {250000u,  500000u,   1000000u,  2000000u, 4000000u,
                                   8000000u, 12000000u, 16000000u, 20000000u};
constexpr uint64_t kMaxStormNps = 20000000u;
constexpr uint32_t kCapPercent = 85u;
constexpr int kFactorCount = 4;   // threads, shards, affinity, buffer (GPU: per option in the decent stage)

const char* const kExactKeys[] = {"voices", "threads", "shards", "affinity", "gpuStage", "gpuDevice",
                                  "buf", "queueCap", "perCb", "largePages", "launchStaging",
                                  "launchStagingAuto", "noteMerge", "ccCol", "fastTail"};
const char* const kFewChunksKeys[] = {"renderCap", "dropZeroLife"};
const char* const kAnythingKeys[] = {"decim", "bulkAdmission", "stealReject", "bendCol", "halfRate"};

template <size_t N>
bool In(const char* const (&keys)[N], const char* key) {
    for (const char* k : keys)
        if (std::strcmp(k, key) == 0) return true;
    return false;
}

bool Same(const TrialSettings& a, const TrialSettings& b) {
    return a.renderThreads == b.renderThreads && a.shards == b.shards && a.affinityMode == b.affinityMode &&
           a.gpuApi == b.gpuApi && a.gpuDevice == b.gpuDevice && a.bufferFrames == b.bufferFrames &&
           a.maxVoices == b.maxVoices && a.renderCapPercent == b.renderCapPercent &&
           a.decimation == b.decimation && a.bulkAdmission == b.bulkAdmission &&
           a.dropZeroLife == b.dropZeroLife && a.fastTail == b.fastTail && a.noteMerge == b.noteMerge &&
           a.ccCollapse == b.ccCollapse && a.eventCapacity == b.eventCapacity;
}

uint32_t RoundVoices(double v) {
    const uint32_t r = static_cast<uint32_t>(std::lround(v / 256.0)) * 256u;
    return std::clamp(r, kMinVoices, kMaxVoices);
}

uint32_t NextPow2(uint32_t v) {
    uint32_t p = 1u;
    while (p < v) p <<= 1;
    return p;
}

// Next bisection probe between lo (held) and hi (failed, or kAboveMax), or 0 when done.
uint32_t Bisect(uint32_t lo, uint32_t hi) {
    if (lo >= kMaxVoices) return 0u;
    if (static_cast<double>(hi) <= static_cast<double>(lo) * kVoicePrecision) return 0u;
    const uint32_t mid = RoundVoices(std::sqrt(static_cast<double>(lo) * static_cast<double>(hi)));
    return mid > lo && mid < hi ? mid : 0u;
}

} // namespace

Verdict Judge(const std::vector<TrialSample>& samples, bool gpuRequested, const PassRules& rules) {
    if (samples.size() <= static_cast<size_t>(kWarmupSamples)) return Verdict::Invalid;
    // The engine may say "no SoundFont" for a moment while it starts.
    for (size_t i = kWarmupSamples; i < samples.size(); ++i)
        if (samples[i].soundfontLoaded == 0u) return Verdict::Invalid;
    const TrialSample& first = samples[kWarmupSamples];
    const TrialSample& last = samples.back();
    for (size_t i = kWarmupSamples; i < samples.size(); ++i)
        if (gpuRequested && samples[i].gpuMode == 1u) return Verdict::GpuUnavailable;
    // One late block is covered by the audio already queued; a run of them is a dropout.
    if (last.lateRun >= rules.lateRunMax && last.lateRun > first.lateRun) return Verdict::Fail;
    // The run counter spans the engine's life, so a run during the warm-up
    // hides later ones: many late blocks fail on their own.
    if (rules.blocksPerSample > 0.0) {
        const double blocks = rules.blocksPerSample * static_cast<double>(samples.size() - kWarmupSamples);
        if (static_cast<double>(last.overBudget - first.overBudget) > rules.lateShareMax * blocks)
            return Verdict::Fail;
    }
    if (last.lateEvents > first.lateEvents) return Verdict::Fail;
    for (size_t i = kWarmupSamples; i < samples.size(); ++i)
        if (samples[i].lagMs > rules.lagMsMax) return Verdict::Fail;
    return Verdict::Pass;
}

uint32_t EventCapacityForNps(uint64_t nps, uint32_t bufferFrames, uint32_t sampleRate) {
    constexpr uint64_t kFloor = 2097152u, kCeiling = 16777216u;
    const uint64_t perBlock = sampleRate ? nps * bufferFrames / sampleRate * 4u : kCeiling;
    if (perBlock <= kFloor) return static_cast<uint32_t>(kFloor);
    if (perBlock >= kCeiling) return static_cast<uint32_t>(kCeiling);
    return NextPow2(static_cast<uint32_t>(perBlock));
}

bool AllowedAt(Accuracy accuracy, const char* key) {
    if (!key) return false;
    if (In(kExactKeys, key)) return true;
    if (In(kFewChunksKeys, key)) return accuracy != Accuracy::Exact;
    if (In(kAnythingKeys, key)) return accuracy == Accuracy::Anything;
    return false;
}

TuneSearch::TuneSearch(const MachineInfo& machine, const TunePrefs& prefs, const TrialSettings& current)
    : machine_(machine), prefs_(prefs), best_(current) {
    prefs_.maxBufferFrames = std::min(prefs_.maxBufferFrames, 4096u);
    best_.fastTail = best_.noteMerge = best_.ccCollapse = true;
    best_.renderCapPercent = 0u;
    best_.decimation = best_.bulkAdmission = best_.dropZeroLife = false;
    // The hardware stage runs on the CPU; each GPU option gets its own voice
    // search later (the GPU stage costs more than it saves at a small pool).
    best_.gpuApi = best_.gpuDevice = 0u;
    gpuOptions_.push_back({0u, 0u});
    if (prefs_.useGpu) {
        for (uint32_t d : machine_.vulkanDevices) gpuOptions_.push_back({3u, d});
        for (uint32_t d : machine_.cudaDevices) gpuOptions_.push_back({5u, d});
    }
    outcome_.gpuTested = gpuOptions_.size() > 1u;
    if (best_.renderThreads == 0u) best_.renderThreads = std::max(1u, machine_.physicalCores > 2u ? machine_.physicalCores - 2u : 1u);
    best_.shards = std::clamp(best_.shards, 1u, best_.renderThreads);
    if (machine_.efficiencyCores == 0u && best_.affinityMode == 2u) best_.affinityMode = 0u;
    best_.bufferFrames = std::min(best_.bufferFrames, prefs_.maxBufferFrames);
    best_.eventCapacity = EventCapacityForNps(kChoppedNps, best_.bufferFrames, machine_.sampleRate);
}

TrialRequest TuneSearch::Make(const TrialSettings& s, Phase phase, uint64_t nps, double seconds,
                              const char* label) const {
    TrialRequest r;
    r.settings = s;
    r.settings.eventCapacity = EventCapacityForNps(std::max<uint64_t>(nps, kChoppedNps), s.bufferFrames,
                                                   machine_.sampleRate);
    r.phase = phase;
    r.targetNps = nps;
    r.seconds = seconds;
    r.label = label;
    return r;
}

float TuneSearch::Score(const TrialResult& r) const {
    if (r.verdict != Verdict::Pass || r.samples.size() <= static_cast<size_t>(kWarmupSamples))
        return std::numeric_limits<float>::infinity();
    std::vector<float> p99;
    for (size_t i = kWarmupSamples; i < r.samples.size(); ++i) p99.push_back(r.samples[i].p99);
    std::nth_element(p99.begin(), p99.begin() + p99.size() / 2, p99.end());
    return p99[p99.size() / 2];
}

void TuneSearch::BuildFactor() {
    candidates_.clear();
    candidate_ = 0;
    auto add = [&](TrialSettings s) {
        s.shards = std::clamp(s.shards, 1u, s.renderThreads);
        for (const TrialSettings& c : candidates_)
            if (Same(c, s)) return;
        if (!Same(s, best_)) candidates_.push_back(s);
    };
    TrialSettings s = best_;
    switch (factor_) {
    case 0: {   // render threads
        const uint32_t phys = std::max(1u, machine_.physicalCores);
        for (uint32_t t : {phys > 2u ? phys - 2u : 1u, machine_.performanceCores, phys}) {
            if (t == 0u) continue;
            s = best_;
            s.renderThreads = t;
            add(s);
        }
        break;
    }
    case 1:   // shards: each shard keeps at least two render lanes
        for (uint32_t n : {1u, 2u, 3u}) {
            if (n > 1u && best_.renderThreads / n < 2u) continue;
            s = best_;
            s.shards = n;
            add(s);
        }
        break;
    case 2:   // core placement only matters on hybrid CPUs
        if (machine_.efficiencyCores > 0u)
            for (uint32_t mode : {0u, 2u}) {
                s = best_;
                s.affinityMode = mode;
                add(s);
            }
        break;
    case 3:   // buffer: the current one and one step up, under the latency cap
        for (uint32_t b : {machine_.currentBufferFrames, NextPow2(machine_.currentBufferFrames + 1u)}) {
            if (b == 0u || b > prefs_.maxBufferFrames) continue;
            s = best_;
            s.bufferFrames = b;
            add(s);
        }
        break;
    default:
        break;
    }
}

void TuneSearch::NextHardwareProbe() {
    TrialSettings probe;
    if (!haveReference_) {
        probe = best_;
        probe.maxVoices = kProbeVoices;
        pending_ = Make(probe, Phase::Chopped, kChoppedNps, 10.0, "current settings");
        return;
    }
    while (candidate_ >= candidates_.size()) {
        if (++factor_ >= kFactorCount) {
            StartDecent();
            return;
        }
        BuildFactor();
    }
    probe = candidates_[candidate_];
    probe.maxVoices = kProbeVoices;
    static const char* const kLabels[kFactorCount] = {"render threads", "engine shards", "core placement",
                                                       "buffer size"};
    pending_ = Make(probe, Phase::Chopped, kChoppedNps, 10.0, kLabels[factor_]);
}

void TuneSearch::StartDecent() {
    stage_ = Stage::Decent;
    gpuOption_ = 0;
    StartGpuOption();
}

TrialSettings TuneSearch::OptionSettings() const {
    TrialSettings s = best_;
    s.gpuApi = gpuOptions_[gpuOption_].api;
    s.gpuDevice = gpuOptions_[gpuOption_].device;
    return s;
}

// The first option searches up from the smallest pool. Each later one starts
// at the best count so far: if it cannot hold that, it cannot win.
void TuneSearch::StartGpuOption() {
    lo_ = 0u;
    hi_ = kAboveMax;
    optionP99_ = 0.0f;
    TrialSettings s = OptionSettings();
    s.maxVoices = std::max(outcome_.decentVoices, kMinVoices);
    pending_ = Make(s, Phase::Chopped, choppedNps_, 10.0, s.gpuApi ? "voice limit with GPU" : "voice limit");
}

void TuneSearch::StartHarsh() {
    stage_ = Stage::Harsh;
    rampStep_ = 0;
    TrialSettings s = best_;
    s.maxVoices = outcome_.decentVoices;
    pending_ = Make(s, Phase::Ramp, kRampSteps[0], 8.0, "notes per second");
}

void TuneSearch::StartCapped() {
    stage_ = Stage::Capped;
    lo_ = 0u;
    hi_ = kAboveMax;
    TrialSettings s = best_;
    s.renderCapPercent = kCapPercent;
    s.dropZeroLife = prefs_.accuracy != Accuracy::Exact;
    s.decimation = decimationPass_;
    s.maxVoices = kMinVoices;
    const uint64_t nps = std::min<uint64_t>(std::max<uint64_t>(outcome_.harshNps, kRampSteps[0]) * 2u, kMaxStormNps);
    pending_ = Make(s, Phase::Storm, nps, 8.0, decimationPass_ ? "storm with render cap and decimation"
                                                              : "storm with render cap");
}

void TuneSearch::Finish() {
    stage_ = Stage::Done;
    pending_.reset();
    outcome_.best = best_;
    outcome_.best.maxVoices = outcome_.decentVoices;
    outcome_.best.eventCapacity = EventCapacityForNps(std::max({outcome_.harshNps, outcome_.decentNps, kChoppedNps}),
                                                      best_.bufferFrames, machine_.sampleRate);
    outcome_.storm = outcome_.best;
    outcome_.storm.renderCapPercent = kCapPercent;
    outcome_.storm.dropZeroLife = prefs_.accuracy != Accuracy::Exact;
    outcome_.storm.maxVoices = outcome_.cappedStormVoices;
}

std::optional<TrialRequest> TuneSearch::Next() {
    if (stage_ == Stage::Done) return std::nullopt;
    if (!pending_) {
        if (stage_ == Stage::Baseline) {
            TrialSettings s = best_;
            pending_ = Make(s, Phase::Sustained, 0u, 5.0, "idle baseline");
        } else if (stage_ == Stage::Hardware) {
            NextHardwareProbe();
        }
    }
    return pending_;
}

void TuneSearch::Report(const TrialResult& input) {
    pending_.reset();
    if (stage_ == Stage::Done) return;
    TrialResult r = input;
    if (r.verdict == Verdict::Invalid) {
        // Before anything has run, it is the setup (SoundFont, player); stop.
        // Later, only this candidate could not run: it counts as failed.
        if (stage_ == Stage::Baseline || (stage_ == Stage::Hardware && !haveReference_)) {
            outcome_.invalid = true;
            outcome_.notes.push_back(std::string("A trial (") + r.request.label +
                                     ") could not run: check that the SoundFont loads and the player starts.");
            Finish();
            return;
        }
        outcome_.notes.push_back(std::string("One trial (") + r.request.label +
                                 ") could not run; it counts as failed.");
        r.verdict = Verdict::Fail;
    }
    if (r.verdict == Verdict::GpuUnavailable)
        outcome_.notes.push_back(std::string("The GPU stage did not start (") +
                                 (r.request.settings.gpuApi == 5u ? "CUDA" : "Vulkan") + " device " +
                                 std::to_string(r.request.settings.gpuDevice) + ").");
    const float score = Score(r);

    switch (stage_) {
    case Stage::Baseline: {
        const float idle = r.samples.size() > static_cast<size_t>(kWarmupSamples) ? Score(TrialResult{r.request, Verdict::Pass, r.samples}) : 0.0f;
        outcome_.notes.push_back("Idle load (no notes): p99 " + std::to_string(static_cast<int>(idle + 0.5f)) + "%.");
        stage_ = Stage::Hardware;
        factor_ = 0;
        haveReference_ = false;
        return;
    }
    case Stage::Hardware:
        if (!haveReference_) {
            haveReference_ = true;
            bestScore_ = score;
            BuildFactor();
        } else {
            if (score < bestScore_ * kKeepImprovement) {
                best_ = candidates_[candidate_];
                bestScore_ = score;
            }
            ++candidate_;
        }
        return;
    case Stage::Decent: {
        const uint32_t probe = r.request.settings.maxVoices;
        bool unproven = false;
        if (r.request.phase == Phase::Chopped && r.verdict == Verdict::Pass) {
            // A pool the load does not fill proves nothing: play more notes per
            // second until it fills, up to a ceiling.
            const uint32_t peak = PeakVoices(r);
            if (peak < static_cast<uint32_t>(probe * kFillFraction)) {
                if (choppedNps_ < kMaxDecentNps) {
                    const double scale = 1.25 * probe / std::max(1u, peak);
                    choppedNps_ = std::min<uint64_t>(
                        kMaxDecentNps, (static_cast<uint64_t>(choppedNps_ * scale) / 1000u + 1u) * 1000u);
                    pending_ = Make(r.request.settings, Phase::Chopped, choppedNps_, 10.0, "voice limit (more notes)");
                    return;
                }
                fillLimited_ = true;
                fillPeak_ = std::max(fillPeak_, peak);
                unproven = true;
            } else {
                choppedP99_ = score;
                // As many held notes as the pool takes.
                pending_ = Make(r.request.settings, Phase::Sustained, probe, 10.0, "voice limit (held notes)");
                return;
            }
        }
        if (!unproven && r.request.phase == Phase::Sustained && r.verdict == Verdict::Pass) {
            lo_ = probe;
            optionP99_ = choppedP99_;
        } else {
            hi_ = probe;
        }
        if (lo_ != 0u)
            if (const uint32_t next = Bisect(lo_, hi_)) {
                TrialSettings s = OptionSettings();
                s.maxVoices = next;
                pending_ = Make(s, Phase::Chopped, choppedNps_, 10.0,
                                s.gpuApi ? "voice limit with GPU" : "voice limit");
                return;
            }
        if (lo_ > outcome_.decentVoices) {   // ties stay with the earlier option (CPU first)
            outcome_.decentVoices = lo_;
            decentP99_ = optionP99_;
            best_.gpuApi = gpuOptions_[gpuOption_].api;
            best_.gpuDevice = gpuOptions_[gpuOption_].device;
        }
        if (++gpuOption_ < gpuOptions_.size()) {
            StartGpuOption();
            return;
        }
        if (outcome_.decentVoices == 0u) {   // not even the smallest pool held
            outcome_.notes.push_back("No tested setting held 1,024 voices without dropouts.");
            Finish();
            return;
        }
        outcome_.decentNps = choppedNps_;
        if (fillLimited_)
            outcome_.notes.push_back("The test load filled at most " + std::to_string(fillPeak_) +
                                     " voices even at " + std::to_string(kMaxDecentNps / 1000000u) +
                                     "M notes/s, so the voice limit may be higher than shown.");
        StartHarsh();
        return;
    }
    case Stage::Harsh:
        if (r.verdict == Verdict::Pass) {
            outcome_.harshNps = r.request.targetNps;
            if (++rampStep_ < std::size(kRampSteps)) {
                TrialSettings s = best_;
                s.maxVoices = outcome_.decentVoices;
                pending_ = Make(s, Phase::Ramp, kRampSteps[rampStep_], 8.0, "notes per second");
                return;
            }
        }
        StartCapped();
        return;
    case Stage::Capped: {
        const uint32_t probe = r.request.settings.maxVoices;
        // The cap decides how many voices sound; a pool the storm does not
        // fill is not a result (it would report the pool, not the voices).
        if (r.verdict == Verdict::Pass && PeakVoices(r) >= static_cast<uint32_t>(probe * kFillFraction)) lo_ = probe;
        else hi_ = probe;
        const uint32_t next = lo_ == 0u ? 0u : Bisect(lo_, hi_);
        if (next) {
            TrialSettings s = r.request.settings;
            s.maxVoices = next;
            pending_ = Make(s, Phase::Storm, r.request.targetNps, 8.0, r.request.label);
            return;
        }
        if (!decimationPass_) {
            cappedPlain_ = lo_;
            outcome_.cappedStormVoices = lo_;
            if (prefs_.accuracy == Accuracy::Anything) {
                decimationPass_ = true;
                StartCapped();
                return;
            }
        } else if (lo_ > cappedPlain_) {
            outcome_.cappedStormVoices = lo_;
            outcome_.storm.decimation = true;
        }
        stage_ = Stage::Rerun;
        TrialSettings s = best_;
        s.maxVoices = outcome_.decentVoices;
        pending_ = Make(s, Phase::Chopped, choppedNps_, 10.0, "re-run");
        return;
    }
    case Stage::Rerun: {
        const bool stormDecimation = outcome_.storm.decimation;
        if (score > decentP99_ * kDriftLimit) {
            const double ratio = std::isfinite(score) && score > 0.0f ? decentP99_ / score : 0.9;
            outcome_.rerunDrifted = true;
            outcome_.decentVoices = RoundVoices(outcome_.decentVoices * ratio);
            if (outcome_.cappedStormVoices)
                outcome_.cappedStormVoices = RoundVoices(outcome_.cappedStormVoices * ratio);
            // The ramp has no scale: step back one rung.
            uint64_t lower = 0u;
            for (uint64_t step : kRampSteps)
                if (step < outcome_.harshNps) lower = step;
            outcome_.harshNps = lower;
            outcome_.notes.push_back("The last check ran slower than the first ones (the computer may be "
                                     "warming up); the results are lowered to match.");
        }
        Finish();
        outcome_.storm.decimation = stormDecimation;
        return;
    }
    default:
        return;
    }
}

int TuneSearch::EstimatedTrialsLeft() const {
    constexpr int kHardware = 7, kDecent = 14, kGpuOption = 8, kHarsh = 7, kCapped = 7, kRerun = 1;
    const int capped = prefs_.accuracy == Accuracy::Anything ? 2 * kCapped : kCapped;
    const int gpu = static_cast<int>(gpuOptions_.size() - 1u) * kGpuOption;
    switch (stage_) {
    case Stage::Baseline: return 1 + kHardware + kDecent + gpu + kHarsh + capped + kRerun;
    case Stage::Hardware: return kHardware / 2 + kDecent + gpu + kHarsh + capped + kRerun;
    case Stage::Decent: {
        const int left = static_cast<int>(gpuOptions_.size() - 1u - gpuOption_) * kGpuOption;
        return (gpuOption_ == 0 ? kDecent / 2 : kGpuOption / 2) + left + kHarsh + capped + kRerun;
    }
    case Stage::Harsh: return static_cast<int>(std::size(kRampSteps) - rampStep_) + capped + kRerun;
    case Stage::Capped: return (decimationPass_ ? kCapped / 2 : capped / 2) + kRerun;
    case Stage::Rerun: return kRerun;
    default: return 0;
    }
}

} // namespace svms::cfg::tune
