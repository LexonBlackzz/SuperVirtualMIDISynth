#include "configurator/PageAutoTune.h"
#include "configurator/ConfigDocument.h"
#include "configurator/ModernWidgets.h"
#include "configurator/Theme.h"
#include "configurator/tune/AutoTuneSession.h"
#include "configurator/tune/KimrashiFetch.h"
#include "configurator/tune/TrialRunner.h"
#include "include/svmsapi.h"
#include "imgui.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace svms::cfg {

namespace {

using namespace tune;

AutoTuneSession& Session() {
    static AutoTuneSession session;
    return session;
}

struct SetupState {
    bool useGpu = true;
    int accuracy = 0;       // Exact / A few chunks off / Anything goes
    int buffer = 4;         // index into kBuffers
    bool confirming = false;
};

SetupState& Setup() {
    static SetupState state;
    return state;
}

constexpr uint32_t kBuffers[] = {256u, 512u, 1024u, 2048u, 4096u};
const char* const kBufferLabels[] = {"256", "512", "1024", "2048", "4096"};
const char* const kAccuracyLabels[] = {"Exact", "A few chunks off", "Anything goes"};

std::wstring SynthDllPath() {
    wchar_t exe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return (std::filesystem::path(exe).parent_path() / L"OmniMIDI.dll").wstring();
}

bool OtherSynthRunning() {
    SVMS_HostInfo hosts[8] = {};
    return SVMS_Remote_EnumerateHosts(hosts, 8) > 0u;
}

bool OnBattery() {
    SYSTEM_POWER_STATUS power = {};
    return GetSystemPowerStatus(&power) && power.ACLineStatus == 0;
}

void Muted(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ui::Tok().muted);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void Warning(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ui::Tok().bad);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

std::string GpuText(const TrialSettings& s, const std::vector<std::string>& vulkanNames) {
    if (s.gpuApi == 3u)
        return s.gpuDevice < vulkanNames.size() ? "Vulkan: " + vulkanNames[s.gpuDevice]
                                                : "Vulkan device " + std::to_string(s.gpuDevice);
    if (s.gpuApi == 5u) return "CUDA device " + std::to_string(s.gpuDevice);
    return "Off (CPU only)";
}

std::string Number(uint64_t v) {
    std::string digits = std::to_string(v), out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return out;
}

void SettingsGrid(const TrialSettings& s, const std::vector<std::string>& vulkanNames) {
    const std::string threads = s.renderThreads ? std::to_string(s.renderThreads) : "Automatic";
    const std::string shards = std::to_string(s.shards);
    const char* affinity[] = {"Any core", "P-cores only", "Audio on P, workers on E"};
    const std::string gpu = GpuText(s, vulkanNames);
    const std::string buffer = std::to_string(s.bufferFrames) + " frames";
    const std::string voices = Number(s.maxVoices);
    const std::string cap = s.renderCapPercent ? std::to_string(s.renderCapPercent) + "%" : "Off";
    const std::string events = Number(s.eventCapacity);
    const char* keys[] = {"Render threads", "Engine shards", "Core placement", "GPU rendering",
                          "Buffer", "Voice limit", "Render time cap", "Events per block"};
    const char* values[] = {threads.c_str(), shards.c_str(), affinity[std::min(2u, s.affinityMode)],
                            gpu.c_str(), buffer.c_str(), voices.c_str(), cap.c_str(), events.c_str()};
    ui::KeyValueGrid(keys, values, 8);
}

const char* VerdictText(Verdict v) {
    switch (v) {
    case Verdict::Pass: return "held";
    case Verdict::Fail: return "dropouts";
    case Verdict::GpuUnavailable: return "GPU did not start";
    default: return "could not run";
    }
}

void DrawSetup(ConfigDocument& doc) {
    SetupState& st = Setup();
    const ConfigValues& w = doc.Working();
    const std::wstring dll = SynthDllPath();
    std::error_code ec;
    const bool haveDll = !dll.empty() && std::filesystem::exists(dll, ec);
    const bool haveFont = !w.soundFontPath.empty() || !w.soundFontPaths.empty();

    ui::BeginCard("##autotune", "Find the fastest settings for this computer",
                  "Plays a heavy test load through SVMS and tries different settings. Your SoundFont, "
                  "reverb and other sound settings stay as they are.");
    if (!w.v4Core) {   // v4 renders on the CPU
        ui::BeginRow("autotuneGpu", "Try GPU rendering", "Also test the Vulkan and CUDA stages on each GPU.",
                     ImVec2(46.0f * ui::Scale(), 28.0f * ui::Scale()));
        ui::Toggle("##autotunegpu", &st.useGpu);
        ui::EndRow();
    }
    ui::BeginRow("autotuneAccuracy", "Accuracy",
                 st.accuracy == 0 ? "Only settings that do not change the sound."
                 : st.accuracy == 1 ? "Adds the render time cap: drops the quietest notes when a block runs late."
                                    : "Adds voice decimation: quiet voices may skip blocks under heavy load.",
                 ui::SegmentedSize(kAccuracyLabels, 3));
    ui::Segmented("##autotuneaccuracy", &st.accuracy, kAccuracyLabels, 3);
    ui::EndRow();
    ui::BeginRow("autotuneBuffer", "Largest buffer", "Bigger buffers carry more voices but add delay.",
                 ui::SegmentedSize(kBufferLabels, 5));
    ui::Segmented("##autotunebuffer", &st.buffer, kBufferLabels, 5);
    ui::EndRow();

    const TunePrefs prefs{st.useGpu && !w.v4Core, static_cast<Accuracy>(st.accuracy), kBuffers[st.buffer]};
    const int trials = TuneSearch(MachineInfo{}, prefs, TrialSettings{}).EstimatedTrialsLeft();
    char estimate[96];
    std::snprintf(estimate, sizeof(estimate), "About %d trials, roughly %d minutes.", trials,
                  std::max(1, trials * 20 / 60));
    Muted(estimate);

    if (!haveFont) Warning("Pick a SoundFont on the Sound page first.");
    if (!haveDll) Warning("OmniMIDI.dll is missing next to the configurator, so the test cannot load SVMS.");
    if (OtherSynthRunning()) Warning("Another app is using SVMS right now; the results will come out lower.");
    if (OnBattery()) Warning("This computer is on battery; plug it in for honest numbers.");

    if (!st.confirming) {
        if (ui::Button("Start test", ui::ButtonKind::Primary, ImVec2(0, 0), haveFont && haveDll))
            st.confirming = true;
    } else {
        ImGui::Spacing();
        ImGui::TextWrapped("%s",
                           "Kimrashi (a MIDI player) will be downloaded from GitHub for this test and deleted "
                           "afterwards. The test plays very quietly through your speakers for several minutes. "
                           "Continue?");
        if (ui::Button("Download and start", ui::ButtonKind::Primary)) {
            st.confirming = false;
            Session().Start(prefs, doc, dll);
        }
        ImGui::SameLine();
        if (ui::Button("Back")) st.confirming = false;
    }
    ui::EndCard();
}

void DrawRunning(const SessionView& v) {
    ui::BeginCard("##autotunerun", v.state == SessionView::State::Downloading ? "Getting the player" : "Testing",
                  v.status.c_str());
    const float done = static_cast<float>(v.history.size());
    ui::StripedProgress(v.state == SessionView::State::Downloading ? -1.0f
                                                                   : done / std::max(1.0f, done + v.trialsLeft));
    if (v.haveCurrent) {
        ImGui::Spacing();
        char line[160];
        std::snprintf(line, sizeof(line), "Now: %s (%s notes/s)", v.current.label,
                      Number(v.current.targetNps).c_str());
        ImGui::TextUnformatted(line);
        SettingsGrid(v.current.settings, v.gpuNames);
        char load[24], p99[24], voices[24], over[24];
        std::snprintf(load, sizeof(load), "%.0f%%", v.latest.cpuLoad);
        std::snprintf(p99, sizeof(p99), "%.0f%%", v.latest.p99);
        std::snprintf(voices, sizeof(voices), "%s", Number(v.latest.activeVoices).c_str());
        std::snprintf(over, sizeof(over), "%llu", static_cast<unsigned long long>(v.latest.overBudget));
        const char* labels[] = {"Load", "p99", "Voices", "Late blocks"};
        const char* values[] = {load, p99, voices, over};
        ui::StatGrid(labels, values, 4);
    }
    ImGui::Spacing();
    if (ui::Button("Cancel", ui::ButtonKind::Danger, ImVec2(0, 0), !v.cancelling)) Session().Cancel();
    ui::EndCard();

    if (!v.history.empty()) {
        ui::BeginCard("##autotunehistory", "Tried so far");
        const size_t from = v.history.size() > 14 ? v.history.size() - 14 : 0;
        for (size_t i = from; i < v.history.size(); ++i) {
            const TrialResult& r = v.history[i];
            char line[200];
            std::snprintf(line, sizeof(line), "%s: %s voices, %s threads, %u shard(s), %s - %s", r.request.label,
                          Number(r.request.settings.maxVoices).c_str(),
                          std::to_string(r.request.settings.renderThreads).c_str(), r.request.settings.shards,
                          GpuText(r.request.settings, v.gpuNames).c_str(), VerdictText(r.verdict));
            ImGui::PushStyleColor(ImGuiCol_Text, r.verdict == Verdict::Pass ? ui::Tok().text : ui::Tok().muted);
            ImGui::TextUnformatted(line);
            ImGui::PopStyleColor();
        }
        ui::EndCard();
    }
}

void DrawResult(ConfigDocument& doc, const SessionView& v) {
    const TuneOutcome& o = v.outcome;
    const Accuracy accuracy = static_cast<Accuracy>(Setup().accuracy);
    ui::BeginCard("##autotuneresult", v.state == SessionView::State::Failed ? "The test stopped" : "Results",
                  v.status.c_str());
    if (v.state == SessionView::State::Done && !o.invalid && o.decentVoices > 0u) {
        char nps[48];
        if (o.harshNps == 0u)
            std::snprintf(nps, sizeof(nps), "under 250k notes/s");
        else if (o.harshNps < 1000000u)
            std::snprintf(nps, sizeof(nps), "%llu k notes/s", static_cast<unsigned long long>(o.harshNps / 1000u));
        else
            std::snprintf(nps, sizeof(nps), "%.0fM notes/s", static_cast<double>(o.harshNps) / 1e6);
        const std::string decent = Number(o.decentVoices), storm = Number(o.cappedStormVoices);
        const char* labels[] = {"Max voices, decent load", "Survives up to", "With render cap 85%"};
        const char* values[] = {decent.c_str(), nps, storm.c_str()};
        ui::StatGrid(labels, values, 3);
        ImGui::Spacing();
        if (accuracy == Accuracy::Exact)
            Muted("At Exact the render time cap is only a suggestion: it would hold the storm at the voice "
                  "count above, but it drops the quietest notes when a block runs late.");
        for (const std::string& n : o.notes) Muted(n.c_str());
        for (const CostLine& c : v.costs) Muted(c.text.c_str());
        ImGui::Spacing();
        ImGui::TextUnformatted("Decent-load settings");
        SettingsGrid(o.best, v.gpuNames);
        ImGui::Spacing();
        if (ui::Button("Apply decent result", ui::ButtonKind::Primary)) {
            ApplyChosenSettings(doc.Working(), o.best, accuracy, o.gpuTested);
            doc.MarkDirty();
        }
        if (accuracy != Accuracy::Exact && o.cappedStormVoices > 0u) {
            ImGui::SameLine();
            if (ui::Button("Apply storm result")) {
                ApplyChosenSettings(doc.Working(), o.storm, accuracy, o.gpuTested);
                doc.MarkDirty();
            }
        }
        Muted("Apply changes the settings here; press Save to keep them.");
    } else {
        for (const std::string& n : o.notes) Muted(n.c_str());
    }
    ImGui::Spacing();
    if (ui::Button("Back to setup")) Session().Reset();
    ui::EndCard();
}

} // namespace

void DrawAutoTunePage(ConfigDocument& doc) {
    const SessionView v = Session().Snapshot();
    switch (v.state) {
    case SessionView::State::Idle:
        if (!v.status.empty()) Muted(v.status.c_str());
        DrawSetup(doc);
        break;
    case SessionView::State::Downloading:
    case SessionView::State::Running:
        DrawRunning(v);
        break;
    case SessionView::State::Done:
    case SessionView::State::Failed:
        DrawResult(doc, v);
        break;
    }
}

void CleanUpAutoTune() {
    RemoveStaleRunDirs();
}

void ShutdownAutoTune() {
    Session().Stop();
}

} // namespace svms::cfg
