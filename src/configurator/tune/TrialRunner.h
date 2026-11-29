#ifndef SVMS_CONFIGURATOR_TUNE_TRIALRUNNER_H
#define SVMS_CONFIGURATOR_TUNE_TRIALRUNNER_H

// One auto-tune trial: write the trial config and the stress pattern, start
// Kimrashi on it (in a job object, so it dies with us), read the engine's
// telemetry over the runtime link of Kimrashi's process, stop.

#include "configurator/ConfigDocument.h"
#include "configurator/tune/TuneSearch.h"
#include "include/svmsapi.h"

#include <atomic>
#include <functional>
#include <optional>
#include <string>

namespace svms::cfg::tune {

constexpr float kTrialMasterVolume = 0.005f;

struct TrialEnvironment {
    std::wstring runDir;        // CreateRunDir()
    std::wstring kimrashiExe;   // FetchKimrashi()
    std::wstring synthDll;      // the KDMAPI module (OmniMIDI.dll next to the configurator)
    std::wstring baseConfigPath;   // the user's config file (unknown keys are carried over)
    ConfigValues base;          // the user's working settings (sound settings come from here)
};

// The trial's performance settings on top of `values`, at trial volume. Sound
// and effects settings are left alone.
void ApplyTrialSettings(ConfigValues& values, const TrialSettings& s);
// The same settings for keeps: what Apply writes. Only what the search tried
// at this accuracy changes; the user's volume and everything else stay.
void ApplyChosenSettings(ConfigValues& values, const TrialSettings& s, Accuracy accuracy, bool gpuTested);

// Kimrashi is playing: its line `lineIndex` (1 = first) reports song time `t`.
bool KimrashiPlaying(int lineIndex, double t);

// The process id of the player a trial is running now, 0 between trials. The
// configurator's own live link must not attach to it.
uint32_t RunningTrialPid();

// Kimrashi's per-second JSON line: lagMs and nps set, the rest zero. Empty for
// its final {"done":...} line and for anything that is not such a line.
// `songSeconds` (optional) receives the line's playback time.
std::optional<TrialSample> ParseKimrashiLine(const std::string& line, double* songSeconds = nullptr);
TrialSample SampleFromTelemetry(const SVMS_TelemetryV3& t);
std::wstring KimrashiArguments(const std::wstring& midi, const std::wstring& synthDll, double loopSeconds,
                               uint32_t parentPid);

// Blocking. Verdict::Invalid (with `note`) when Kimrashi does not start, the
// engine never appears, or the stream of samples stops.
TrialResult RunTrial(const TrialEnvironment& env, const TrialRequest& request, const std::atomic<bool>& cancel,
                     const std::function<void(const TrialSample&)>& onSample, std::string* note);

} // namespace svms::cfg::tune

#endif
