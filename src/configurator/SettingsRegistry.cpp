#include "configurator/SettingsRegistry.h"
#include "configurator/ConfigDocument.h"

#include <cctype>
#include <cstring>
#include <string>

namespace svms::cfg {
namespace {

using V = ConfigValues;

template <class T> bool Same(const T& a, const T& b) { return a == b; }
bool Same(float a, float b) { return AlmostEquals(a, b); }

template <class... M>
bool Diff(const V& a, const V& b, M... members) {
    return (!Same(a.*members, b.*members) || ...);
}

#define D(...) [](const V& a, const V& b) { return Diff(a, b, __VA_ARGS__); }

// The Windows driver restarts its audio output live; the Linux one does not.
#ifdef _WIN32
constexpr bool kAudioRestart = false;
#else
constexpr bool kAudioRestart = true;
#endif

constexpr NavPage H = NavPage::Home, S = NavPage::Sound, E = NavPage::Effects,
                  O = NavPage::Output, P = NavPage::Performance, M = NavPage::Midi,
                  R = NavPage::Render, RC = NavPage::Record, G = NavPage::Diagnostics,
                  T = NavPage::Settings, X = NavPage::Experimental, ST = NavPage::Stage,
                  AT = NavPage::AutoTune;

// Searchable rows are the prototype's IDX table (names, places and keywords
// verbatim). Rows without a name cover the remaining settings so every
// ConfigValues field counts toward the save bar and the badges.
// restart: verified against the SendLiveCommand / PushLive* sends in the pages.
const SettingDef kSettings[] = {
    // id, name, page, where, keywords, fxPanel, disclosure, restart, differs
    {"sf", "SoundFont", S, "Sound", "sf2 sfz bank instrument soundfont load choose priority stack overview", nullptr, nullptr, false, D(&V::soundFontPath, &V::soundFontPaths)},
    {"velCurve", "Velocity curve", S, "Sound \xE2\x80\xBA Velocity", "velocity loud soft dynamics", nullptr, nullptr, true, D(&V::velocityCurve)},
    {"velFloor", "Velocity floor", S, "Sound \xE2\x80\xBA Velocity", "velocity minimum quiet", nullptr, nullptr, true, D(&V::velocityFloor)},
    {"velIgnore", "Ignore notes softer than", S, "Sound \xE2\x80\xBA Velocity", "ignore velocity below threshold drop ghost notes", nullptr, nullptr, true, D(&V::velocityIgnoreBelow)},
    {"phase", "Voice character (phase rotation)", S, "Sound", "phase rotation coherent hum hilbert analytic sweep diffuse random", nullptr, nullptr, false, D(&V::phaseRotationMode)},
    {"tuning", "Tuning (12 / 31 EDO)", S, "Sound", "edo microtonal 31", nullptr, nullptr, true, D(&V::tuningEdo)},
    {"routes", "Bank and preset routes", S, "Sound \xE2\x80\xBA Routes", "bank preset route mapping", nullptr, "routes", true, D(&V::soundFontRoutes)},
    {"chfonts", "Channel SoundFonts", S, "Sound \xE2\x80\xBA Channel SoundFonts", "channel soundfont pin assign port instrument piano drums", nullptr, "chfonts", false, D(&V::soundFontChannels)},
    {"revOn", "Reverb", E, "Effects \xE2\x80\xBA Reverb", "reverb room hall space wet", "reverb", nullptr, false, D(&V::enableReverb)},
    {"revMix", "Reverb mix", E, "Effects \xE2\x80\xBA Reverb", "wet dry amount", "reverb", nullptr, false, D(&V::reverbMix)},
    {"revDecay", "Reverb decay", E, "Effects \xE2\x80\xBA Reverb", "rt60 length tail", "reverb", nullptr, false, D(&V::reverbDecay)},
    {"revDamp", "Reverb damping / tone", E, "Effects \xE2\x80\xBA Reverb \xE2\x80\xBA Fine-tune", "damping low cut high cut tone eq", "reverb", "rev", false, D(&V::reverbDamping)},
    {"limOn", "Master limiter", E, "Effects \xE2\x80\xBA Master limiter", "limiter clip clipping loudness compressor threshold", "limiter", nullptr, false, D(&V::limiterEnabled)},
    {"limMode", "Limiter mode (Classic / Adaptive)", E, "Effects \xE2\x80\xBA Master limiter", "adaptive classic lookahead", "limiter", nullptr, false, D(&V::limiterAlgorithm)},
    {"chOn", "Channel limiter", E, "Effects \xE2\x80\xBA Channel limiter", "per channel limiter 16 channels", "chlim", nullptr, false, D(&V::channelLimiterEnabled)},
    {"device", "Audio device", O, "Output", "output device speakers headphones interface refresh devices", nullptr, nullptr, kAudioRestart, D(&V::audioDevice, &V::linuxDevice)},
    {"audioBe", "WASAPI / ASIO", O, "Output", "audio backend asio wasapi shared output driver", nullptr, nullptr, kAudioRestart, D(&V::audioBackend)},
    {"asioPair", "ASIO outputs", O, "Output", "asio output pair channels outputs 1/2 3/4", nullptr, nullptr, false, D(&V::asioFirstChannel)},
    {"monoDown", "Mono output (downmix)", O, "Output", "mono downmix stereo left right both ears", nullptr, nullptr, false, D(&V::monoDownmix)},
    {"buf", "Buffer size / latency", O, "Output \xE2\x80\xBA Latency", "buffer frames latency delay crackle stutter", nullptr, nullptr, kAudioRestart, D(&V::bufferFrames)},
    {"largeBlk", "Large render blocks", O, "Output \xE2\x80\xBA Latency", "large blocks block size buffer render overhead cpu load period", nullptr, nullptr, kAudioRestart, D(&V::largeBlocks)},
    {"msSynth", "Microsoft synth sound", O, "Output", "microsoft gs wavetable synth msgs windows 22 khz 22050 clip clipping aliasing", nullptr, nullptr, kAudioRestart, D(&V::microsoftSynth)},
    {"sr", "Sample rate", O, "Output \xE2\x80\xBA Latency", "sample rate 44100 48000 khz", nullptr, nullptr, kAudioRestart, D(&V::sampleRate)},
    {"synthBe", "Synth backend (OmniMIDI, KDMAPI, WinMM)", O, "Output \xE2\x80\xBA Different synth", "kdmapi omnimidi winmm dll backend route", nullptr, "out", true, D(&V::apiBackend)},
    {"profile", "Performance profile", P, "Performance", "accurate balanced extreme preset", nullptr, nullptr, false, nullptr},
    {"voices", "Voice limit (max voices)", P, "Performance", "maximum voices voice presets polyphony limit pool ceiling", nullptr, nullptr, false, D(&V::maxVoices)},
    {"correct", "v4 rendering (Quality / Performance)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 mode quality performance correctness exact", nullptr, nullptr, false, D(&V::correctnessMode)},
    {"halfRate", "Half-rate tails (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 half rate tails release fade cpu performance", nullptr, nullptr, true, D(&V::halfRateTails)},
    {"quarterRate", "Quarter-rate tails (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 quarter rate tails release fade cpu performance", nullptr, nullptr, true, D(&V::quarterRateTails)},
    {"lowRateHeld", "Low-rate held notes (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 half quarter rate held notes sustain decay cpu performance", nullptr, nullptr, true, D(&V::lowRateHeld)},
    {"lowRateFiltered", "Low-rate filtered tails (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 half quarter rate tails filter low pass cutoff cpu performance", nullptr, nullptr, true, D(&V::lowRateFiltered)},
    {"shrunkSamples", "Shrunk samples (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 shrunk samples memory bandwidth half quarter rate tails cpu performance", nullptr, nullptr, true, D(&V::shrunkSamples)},
    {"stealCut", "Cut stolen voices (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 steal cut stolen voices ghost fade cpu performance", nullptr, nullptr, true, D(&V::stealCut)},
    {"lowRateHz", "Low-rate tails: brightest tail (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 half quarter rate tails bright dark hz threshold limit", nullptr, nullptr, true, D(&V::lowRateMaxHz)},
    {"keyMerge", "Key merging (v4)", P, "Performance \xE2\x80\xBA Mode (v4)", "v4 key merge repeat notes join performance fuller", nullptr, nullptr, true, D(&V::keyMerge)},
    {"decim", "Voice decimation", P, "Performance \xE2\x80\xBA Shortcuts that cost a little sound", "decimation mute quiet cpu", nullptr, nullptr, false, D(&V::decimation)},
    {"fastTail", "Fast tail math", P, "Performance \xE2\x80\xBA Shortcuts that cost exactness", "avx2 chunk accuracy", nullptr, nullptr, false, D(&V::fastChunkMath)},
    {"halfRate", "Half-rate voices", P, "Performance \xE2\x80\xBA Shortcuts that cost exactness", "half rate bandwidth sustained cpu voices", nullptr, nullptr, false, D(&V::halfRate)},
    {"stealReject", "Skip quiet notes (steal reject)", P, "Performance \xE2\x80\xBA Shortcuts that cost a little sound", "steal reject bassmidi drop", nullptr, nullptr, false, D(&V::stealReject)},
    {"coalesce", "Combine rapid repeats (note-on coalescing)", P, "Performance \xE2\x80\xBA Shortcuts that cost a little sound", "coalescing retrigger repeats re-excite", nullptr, nullptr, false, D(&V::noteOnCollapseThreshold)},
    {"noteMerge", "Merge identical notes", P, "Performance \xE2\x80\xBA Free shortcuts", "note merge duplicate exact", nullptr, nullptr, false, D(&V::noteMerge)},
    {"ccCol", "Skip overwritten controller changes (CC collapse)", P, "Performance \xE2\x80\xBA Free shortcuts", "cc collapse controller", nullptr, nullptr, false, D(&V::ccCollapse)},
    {"bendCol", "Thin out pitch bends (bend collapse)", P, "Performance \xE2\x80\xBA Shortcuts that cost exactness", "pitch bend collapse", nullptr, nullptr, false, D(&V::bendCollapse)},
    {"minNote", "Minimum note length", P, "Performance \xE2\x80\xBA Shortcuts that cost a little sound", "short notes clicks length", nullptr, nullptr, false, D(&V::minNoteMs)},
    {"omni", "Block timing (OmniMIDI mode)", P, "Performance \xE2\x80\xBA Shortcuts that cost exactness", "omnimidi block timing quantize", nullptr, nullptr, false, D(&V::blockTiming)},
    {"unbounded", "Never skip ahead (unbounded render)", P, "Performance \xE2\x80\xBA Shortcuts that cost exactness", "unbounded recovery slow down", nullptr, nullptr, false, D(&V::unboundedRender)},
    {"threads", "Render threads", P, "Performance \xE2\x80\xBA CPU and threads", "threads cores cpu workers", nullptr, nullptr, true, D(&V::renderThreads)},
    {"shards", "Engine shards", P, "Performance \xE2\x80\xBA CPU and threads", "shards split engine", nullptr, nullptr, true, D(&V::shards)},
    {"gpuStage", "GPU rendering (v3 only)", X, "Experimental", "gpu opengl cuda nvidia vulkan d3d11 compute offload black midi voices", nullptr, nullptr, true, D(&V::gpuApi)},
    {"gpuDevice", "GPU device (v3 only)", X, "Experimental", "gpu device adapter graphics card nvidia intel amd igpu integrated discrete laptop", nullptr, nullptr, true, D(&V::gpuDevice)},
    {"affinity", "Core placement (thread affinity)", P, "Performance \xE2\x80\xBA CPU and threads", "hybrid thread affinity p-cores e-cores intel", nullptr, nullptr, false, D(&V::threadAffinityMode)},
    {"yieldPlayer", "Yield to the player (thread priority)", P, "Performance \xE2\x80\xBA CPU and threads", "priority player bpfa kimrashi lag starve threads high mmcss", nullptr, nullptr, true, D(&V::yieldToPlayer)},
    {"largePages", "Large memory pages", P, "Performance \xE2\x80\xBA CPU and threads", "large pages tlb memory", nullptr, nullptr, true, D(&V::largePages)},
    {"keepLoaded", "Keep the engine loaded", P, "Performance \xE2\x80\xBA CPU and threads", "keep loaded preload soundfont reload reset close reopen gpu shards", nullptr, nullptr, true, D(&V::keepLoaded)},
    {"synthCore", "Synth core (v3 / v4)", H, "Home", "core v4 v3 engine new deprecated voices unlimited ceiling", nullptr, nullptr, true, D(&V::v4Core)},
    {"dropZeroLife", "Drop instant-steal blips (experimental)", X, "Experimental", "drop zero life instant steal lazy launch black midi experimental", nullptr, nullptr, true, D(&V::dropZeroLifeVictims)},
    {"sampledSteal", "Sampled voice stealing (experimental)", X, "Experimental", "sampled steal victim voice stealing quality black midi experimental", nullptr, nullptr, true, D(&V::sampledSteal)},
    {"launchStaging", "Staged note launches (experimental)", X, "Experimental", "staged launch staging ghost copy steal black midi experimental", nullptr, nullptr, true, D(&V::launchStaging)},
    {"launchStagingAuto", "Staged launches for large pools", X, "Experimental", "staged launch staging automatic auto large pool black midi", nullptr, nullptr, true, D(&V::launchStagingAuto)},
    {"bulkAdmission", "Bulk note admission (experimental)", X, "Experimental", "bulk admission block budget velocity drop notes black midi overload dense saturated", nullptr, nullptr, false, D(&V::bulkAdmissionPercent)},
    {"retire", "Retire floor", P, "Performance \xE2\x80\xBA Engine internals", "voice retire floor release tail -76 db", nullptr, "perf", false, D(&V::voiceRetireThreshold)},
    {"perKey", "Per-key voice cap", P, "Performance \xE2\x80\xBA Engine internals", "per key cap", nullptr, "perf", false, D(&V::perKeyVoiceCap)},
    {"renderCap", "Render time cap", P, "Performance › CPU and threads", "render time cap budget overload stutter keep up drop quiet notes black midi dense cpu", nullptr, nullptr, false, D(&V::renderCapPercent)},
    {"ghost", "Ghost budget", P, "Performance \xE2\x80\xBA Engine internals", "ghost steal storm", nullptr, "perf", false, D(&V::ghostBudget)},
    {"voiceMem", "Voice memory cap", P, "Performance \xE2\x80\xBA Engine internals", "voice memory budget mib ram", nullptr, "perf", true, D(&V::voiceMemoryBudgetMB)},
    {"midiIn", "MIDI keyboard input", M, "MIDI", "keyboard input hardware device physical", nullptr, nullptr, true, D(&V::midiInputEnabled)},
    {"overflow", "Overload behavior (Priority / Lossless)", M, "MIDI", "overflow shed lossless priority queue", nullptr, nullptr, true, D(&V::overflowMode)},
    {"protVel", "Protected velocity", M, "MIDI", "high-priority velocity protected shed", nullptr, nullptr, true, D(&V::highPriorityVelocity)},
    {"shedPct", "Start dropping at queue %", M, "MIDI", "shed start percent queue full", nullptr, nullptr, true, D(&V::shedStartPercent)},
    {"nestedOff", "Overlapping notes on one key", M, "MIDI", "nested overlapping same key note off release short long arp fl studio", nullptr, nullptr, false, D(&V::nestedNoteOff)},
    {"queueCap", "Queue capacity", M, "MIDI \xE2\x80\xBA Queue sizes", "ring capacity events", nullptr, "midi", true, D(&V::eventRingCapacity)},
    {"perCb", "Max events per audio block", M, "MIDI \xE2\x80\xBA Queue sizes", "events per callback", nullptr, "midi", true, D(&V::maxEventsPerBlock)},
    // Sent live with SetFastProducer (the prototype marked it ↻).
    {"fastProd", "Fast player lane (fast producer)", M, "MIDI \xE2\x80\xBA Queue sizes", "fast producer", nullptr, "midi", false, D(&V::fastProducer)},
    {"render", "Render a MIDI to WAV", R, "Tools", "offline renderer render export wav file", nullptr, nullptr, false, nullptr},
    {"record", "Record what you hear", RC, "Tools", "live recording record wav capture", nullptr, nullptr, false, nullptr},
    {"diag", "Diagnostics and system info", G, "Tools", "diagnostics bug report system", nullptr, nullptr, false, nullptr},
#ifdef _WIN32
    {"autotune", "Auto-tune performance", AT, "Tools", "auto tune autotune benchmark fastest settings voices find test", nullptr, nullptr, false, nullptr},
#endif
    {"theme", "Theme (Modern / Rack), accent colour", T, "Settings", "theme colour color custom rack dark", nullptr, nullptr, false, nullptr},
    {"motion", "Motion (animations)", T, "Settings", "animation animations motion calm bouncy springs reduce", nullptr, nullptr, false, nullptr},
    {"uiscale", "UI size (scaling)", T, "Settings", "size scale scaling zoom bigger larger text dpi small", nullptr, nullptr, false, nullptr},
    {"fire", "Load meter fire", T, "Settings", "fire flames load meter fun 500", nullptr, nullptr, false, nullptr},
    {"tour", "Welcome tour", T, "Settings", "tour intro introduction replay welcome tutorial", nullptr, nullptr, false, nullptr},
    {"config", "Config file, import / export profile, reset", T, "Settings", "advanced config json open config folder profile import export reset defaults", nullptr, nullptr, false, nullptr},
    {"diagOn", "Driver logging", T, "Settings", "debug output logging monitor window", nullptr, nullptr, true, D(&V::diagnosticsEnabled)},

    // Not searchable on their own; found through the rows above.
    {"master", nullptr, H, nullptr, nullptr, nullptr, nullptr, false, D(&V::masterVolume)},
    {"revSize", nullptr, E, nullptr, nullptr, "reverb", nullptr, false, D(&V::reverbRoomSize)},
    {"revPre", nullptr, E, nullptr, nullptr, "reverb", nullptr, false, D(&V::reverbPreDelayMs)},
    {"revWidth", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbWidth)},
    {"revEarly", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbEarlyLevel)},
    {"revLate", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbLateLevel)},
    {"revDiff", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbDiffusion)},
    {"revModD", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbModDepth)},
    {"revModR", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbModRate)},
    {"revLow", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbLowCutHz)},
    {"revHigh", nullptr, E, nullptr, nullptr, "reverb", "rev", false, D(&V::reverbHighCutHz)},
    {"limThresh", nullptr, E, nullptr, nullptr, "limiter", nullptr, false, D(&V::limiterThreshold)},
    {"limLook", nullptr, E, nullptr, nullptr, "limiter", nullptr, false, D(&V::limiterLookaheadMs)},
    {"limAtk", nullptr, E, nullptr, nullptr, "limiter", nullptr, false, D(&V::limiterAttackMs)},
    {"limRel", nullptr, E, nullptr, nullptr, "limiter", nullptr, false, D(&V::limiterReleaseMs)},
    {"chThresh", nullptr, E, nullptr, nullptr, "chlim", nullptr, false, D(&V::channelLimiterThreshold)},
    {"chRel", nullptr, E, nullptr, nullptr, "chlim", nullptr, false, D(&V::channelLimiterReleaseMs)},
    {"stageOn", "3D stage", ST, "3D Stage", "3d stage room hall space position reflections binaural ear listener", nullptr, nullptr, false, D(&V::stageEnabled, &V::stageMode, &V::stageSpeakerDirectivity, &V::stageSpeaker, &V::stageKeepReverb, &V::stageRays, &V::stageTailTrim, &V::stageRoom, &V::stageListener, &V::stageChannel, &V::stageYaw, &V::stageAir, &V::stageEar, &V::stageSurface, &V::stageChannelOn, &V::stageChannelMix, &V::stageFurniture, &V::stageMeshPath, &V::stageMeshUpY, &V::stageMeshScale, &V::stageMeshMaterial)},
    {"decByLevel", nullptr, P, nullptr, nullptr, nullptr, nullptr, false, D(&V::decimationByLevel)},
    {"cull", nullptr, P, nullptr, nullptr, nullptr, nullptr, false, D(&V::decimationCullBlocks)},
    {"reexcite", nullptr, P, nullptr, nullptr, nullptr, nullptr, false, D(&V::noteOnReexcite)},
    {"midiDev", nullptr, M, nullptr, nullptr, nullptr, nullptr, true, D(&V::midiInputDevice)},
    {"dll", nullptr, O, nullptr, nullptr, nullptr, "out", true, D(&V::apiBackendDll)},
    {"allowNested", nullptr, O, nullptr, nullptr, nullptr, "out", true, D(&V::apiAllowNested)},
    {"winmmDev", nullptr, O, nullptr, nullptr, nullptr, "out", true, D(&V::apiWinMmDevice)},
    {"diagWin", nullptr, T, nullptr, nullptr, nullptr, nullptr, true, D(&V::diagnosticsWindow)},
    {"debugOut", nullptr, T, nullptr, nullptr, nullptr, nullptr, true, D(&V::diagnosticsDebugOutput)},
};

#undef D

std::string Lower(const char* s) {
    std::string out = s ? s : "";
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

const SettingDef* AllSettings(size_t* count) {
    if (count) *count = sizeof(kSettings) / sizeof(kSettings[0]);
    return kSettings;
}

const SettingDef* FindSetting(const char* id) {
    if (!id) return nullptr;
    for (const SettingDef& s : kSettings)
        if (std::strcmp(s.id, id) == 0) return &s;
    return nullptr;
}

ChangeSummary SummarizeChanges(const ConfigValues& working, const ConfigValues& saved) {
    ChangeSummary out;
    for (const SettingDef& s : kSettings) {
        if (!s.differs || !s.differs(working, saved)) continue;
        ++out.total;
        if (s.restart) ++out.restart;
        ++out.perPage[static_cast<int>(s.page)];
    }
    // Safety net: a field missing from the table must still show the bar.
    if (out.total == 0 && !ConfigValuesEqual(working, saved)) out.total = 1;
    return out;
}

int SearchSettings(const char* query, const SettingDef** out, int max) {
    const std::string q = Lower(query);
    std::string words[8];
    int wordCount = 0;
    for (size_t i = 0; i < q.size() && wordCount < 8;) {
        while (i < q.size() && std::isspace(static_cast<unsigned char>(q[i]))) ++i;
        size_t j = i;
        while (j < q.size() && !std::isspace(static_cast<unsigned char>(q[j]))) ++j;
        if (j > i) words[wordCount++] = q.substr(i, j - i);
        i = j;
    }
    if (wordCount == 0) return 0;
    int n = 0;
    for (const SettingDef& s : kSettings) {
        if (!s.name || n >= max) continue;
        const std::string hay = Lower(s.name) + " " + Lower(s.where) + " " + Lower(s.keywords);
        bool all = true;
        for (int w = 0; w < wordCount && all; ++w)
            all = hay.find(words[w]) != std::string::npos;
        if (all) out[n++] = &s;
    }
    return n;
}

} // namespace svms::cfg
