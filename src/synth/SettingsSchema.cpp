#include "synth/SettingsSchema.h"

#include "driver/RuntimeLinkProtocol.h"
#include "include/svmsapi.h"
#include "BuildInfo.h"
#include "synth/Config.h"

#include <cstdio>
#include <cstring>

namespace svms {
namespace {

using json = nlohmann::json;
using RT = RLCommandType;

// ── encoders ────────────────────────────────────────────────────────────

RuntimeLinkCommandV2 Command(const RuntimeLinkCommandV2& base, RT type) {
    RuntimeLinkCommandV2 cmd = base;
    cmd.type = static_cast<uint32_t>(type);
    cmd.groupMask = 0u;
    cmd.param = 0u;
    std::memset(cmd.resultText, 0, sizeof(cmd.resultText));
    return cmd;
}

void SetText(RuntimeLinkCommandV2& cmd, const std::string& text) {
    std::snprintf(cmd.resultText, sizeof(cmd.resultText), "%s", text.c_str());
}

uint32_t AsUint(const json& v) {
    if (v.is_boolean()) return v.get<bool>() ? 1u : 0u;
    return v.get<uint32_t>();
}

template <RT Type>
bool Param(const char*, const json& v, const json&, const RuntimeLinkCommandV2& base,
           std::vector<RuntimeLinkCommandV2>& out) {
    RuntimeLinkCommandV2 cmd = Command(base, Type);
    cmd.param = AsUint(v);
    out.push_back(cmd);
    return true;
}

// Live mixing state: one field of the ApplyLiveConfig payload.
template <uint32_t Group, class Field, Field RuntimeLiveStateV2::*Member>
bool Live(const char*, const json& v, const json&, const RuntimeLinkCommandV2& base,
          std::vector<RuntimeLinkCommandV2>& out) {
    RuntimeLinkCommandV2 cmd = Command(base, RT::ApplyLiveConfig);
    cmd.groupMask = Group;
    if (v.is_boolean()) cmd.live.*Member = static_cast<Field>(v.get<bool>() ? 1 : 0);
    else cmd.live.*Member = v.get<Field>();
    out.push_back(cmd);
    return true;
}

bool LimiterAlgorithmLive(const char*, const json& v, const json&, const RuntimeLinkCommandV2& base,
                          std::vector<RuntimeLinkCommandV2>& out) {
    RuntimeLinkCommandV2 cmd = Command(base, RT::ApplyLiveConfig);
    cmd.groupMask = RLGroupLimiter;
    cmd.live.limiterAlgorithm = v.get<std::string>() == "adaptive" ? 1u : 0u;
    out.push_back(cmd);
    return true;
}

bool RetireFloor(const char*, const json& v, const json&, const RuntimeLinkCommandV2& base,
                 std::vector<RuntimeLinkCommandV2>& out) {
    RuntimeLinkCommandV2 cmd = Command(base, RT::SetVoiceRetireFloor);
    const float threshold = v.get<float>();
    std::memcpy(&cmd.param, &threshold, sizeof(threshold));
    out.push_back(cmd);
    return true;
}

// Decimation rides one command: mode | cull blocks << 8.
bool Decimation(const char* key, const json& v, const json& before, const RuntimeLinkCommandV2& base,
                std::vector<RuntimeLinkCommandV2>& out) {
    json s = before;
    SetValueAtKey(s, key, v);
    RuntimeLinkCommandV2 cmd = Command(base, RT::SetDecimation);
    const bool on = ValueAtKey(s, "quality.decimation").get<bool>();
    const bool byLevel = ValueAtKey(s, "quality.decimation_by_level").get<bool>();
    const uint32_t cull = ValueAtKey(s, "quality.decimation_cull_blocks").get<uint32_t>();
    cmd.param = (on ? (byLevel ? 2u : 1u) : 0u) | (cull << 8);
    out.push_back(cmd);
    return true;
}

bool ChannelLimiter(const char* key, const json& v, const json& before, const RuntimeLinkCommandV2& base,
                    std::vector<RuntimeLinkCommandV2>& out) {
    json s = before;
    SetValueAtKey(s, key, v);
    RuntimeLinkCommandV2 cmd = Command(base, RT::SetChannelLimiter);
    char text[96];
    std::snprintf(text, sizeof(text), "%u;%.9g;%.9g",
                  ValueAtKey(s, "channel_limiter.enabled").get<bool>() ? 1u : 0u,
                  ValueAtKey(s, "channel_limiter.threshold").get<double>(),
                  ValueAtKey(s, "channel_limiter.release_ms").get<double>());
    SetText(cmd, text);
    out.push_back(cmd);
    return true;
}

// The audio output restarts in place from "key=value" lines.
bool AudioOutput(const char* key, const json& v, const json& before, const RuntimeLinkCommandV2& base,
                 std::vector<RuntimeLinkCommandV2>& out) {
    json s = before;
    SetValueAtKey(s, key, v);
    RuntimeLinkCommandV2 cmd = Command(base, RT::SetAudioOutput);
    const std::string backend = ValueAtKey(s, "audio.backend").get<std::string>();
    std::string text = "backend=" + std::string(backend == "asio" ? "asio" : "wasapi-shared") +
        "\ndevice=" + ValueAtKey(s, "audio.device").get<std::string>() +
        "\nframes=" + std::to_string(ValueAtKey(s, "audio.buffer_frames").get<uint32_t>()) +
        "\nrate=" + std::to_string(ValueAtKey(s, "audio.sample_rate").get<uint32_t>()) +
        "\nfirst_channel=" +
        std::to_string(ValueAtKey(s, "audio.asio_first_channel").get<uint32_t>()) +
        "\nlarge_blocks=" + (ValueAtKey(s, "audio.large_blocks").get<bool>() ? "1" : "0") +
        "\nmicrosoft_synth=" + (ValueAtKey(s, "audio.microsoft_synth").get<bool>() ? "1" : "0");
    if (text.size() >= sizeof(cmd.resultText)) return false;
    SetText(cmd, text);
    out.push_back(cmd);
    return true;
}

bool SoundFontPath(const char*, const json& v, const json&, const RuntimeLinkCommandV2& base,
                   std::vector<RuntimeLinkCommandV2>& out) {
    RuntimeLinkCommandV2 cmd = Command(base, RT::ReloadSoundFont);
    const std::string path = v.get<std::string>();
    if (path.size() >= sizeof(cmd.resultText)) return false;
    SetText(cmd, path);
    out.push_back(cmd);
    return true;
}

// The stack is edited entry by entry; entries past the new end are removed
// from the back so the indices of the rest stay put.
bool SoundFontStack(const char*, const json& v, const json& s, const RuntimeLinkCommandV2& base,
                    std::vector<RuntimeLinkCommandV2>& out) {
    const json old = ValueAtKey(s, "synth.soundfonts");
    const size_t oldCount = old.is_array() ? old.size() : 0u;
    for (size_t i = 0; i < v.size(); ++i) {
        RuntimeLinkCommandV2 cmd = Command(base, RT::SetSoundFontEntry);
        cmd.param = static_cast<uint32_t>(i);
        const std::string path = v[i].get<std::string>();
        if (path.empty() || path.size() >= sizeof(cmd.resultText)) return false;
        SetText(cmd, path);
        out.push_back(cmd);
    }
    for (size_t i = oldCount; i > v.size(); --i) {
        RuntimeLinkCommandV2 cmd = Command(base, RT::SetSoundFontEntry);
        cmd.param = static_cast<uint32_t>(i - 1u);
        out.push_back(cmd);
    }
    return true;
}

bool ChannelFonts(const char*, const json& v, const json&, const RuntimeLinkCommandV2& base,
                  std::vector<RuntimeLinkCommandV2>& out) {
    if (v.size() != 16u) return false;
    for (uint32_t ch = 0; ch < 16u; ++ch) {
        RuntimeLinkCommandV2 cmd = Command(base, RT::SetChannelSoundFont);
        cmd.param = ch | (v[ch].get<uint32_t>() << 8);
        out.push_back(cmd);
    }
    return true;
}

// ── the tables ──────────────────────────────────────────────────────────

constexpr const char* V0 = "0.13.0";  // keys that existed before the schema
constexpr SettingType B = SettingType::Bool, I = SettingType::Int, F = SettingType::Float,
                      E = SettingType::Enum, S = SettingType::String,
                      L = SettingType::List, O = SettingType::Object;
constexpr uint8_t V3 = kCoreV3, V4 = kCoreV4, BOTH = kCoreBoth;
constexpr double NA = 0.0;

using LS = RuntimeLiveStateV2;

const SettingRow kSettings[] = {
    // Output
    {"audio.backend", "Audio backend", "Which Windows audio API plays the sound.", "Output", "", E, NA, NA, "wasapi-shared=WASAPI shared|asio=ASIO|directsound=DirectSound", BOTH, V0, AudioOutput},
    {"audio.device", "Audio device", "The output device; empty plays on the system default.", "Output", "", S, NA, NA, "", BOTH, V0, AudioOutput},
    {"audio.sample_rate", "Sample rate", "Output sample rate.", "Output", "Hz", I, 8000, 384000, "", BOTH, V0, AudioOutput},
    {"audio.buffer_frames", "Buffer size", "Audio buffer length; longer is safer, shorter is quicker to respond.", "Output", "frames", I, 1, 8192, "", BOTH, V0, AudioOutput},
    {"audio.asio_first_channel", "ASIO output pair", "First ASIO output channel (0-based) of the stereo pair.", "Output", "", I, 0, 63, "", BOTH, V0, AudioOutput},
    {"audio.mono_downmix", "Mono output", "Both output channels carry the average of left and right.", "Output", "", B, NA, NA, "", BOTH, V0, Param<RT::SetMonoDownmix>},
    {"audio.large_blocks", "Large render blocks", "Renders as much of the buffer per block as is safe, for fewer, longer blocks.", "Output", "", B, NA, NA, "", BOTH, V0, AudioOutput},
    {"audio.microsoft_synth", "Microsoft synth sound", "Renders at 22 kHz and clips hard instead of limiting, like the synth built into Windows. WASAPI only.", "Output", "", B, NA, NA, "", BOTH, V0, AudioOutput},
    // Sound
    {"synth.soundfont", "SoundFont", "The SoundFont file to play.", "Sound", "", S, NA, NA, "", BOTH, V0, SoundFontPath},
    {"synth.soundfonts", "SoundFont stack", "SoundFonts in priority order; earlier entries answer first.", "Sound", "", L, NA, NA, "", BOTH, V0, SoundFontStack},
    {"synth.soundfont_routes", "Bank and preset routes", "Maps a bank/preset of one stack entry onto another bank/preset.", "Sound", "", L, NA, NA, "", BOTH, V0, nullptr},
    {"synth.soundfont_channels", "Channel SoundFonts", "Per MIDI channel: 0 = automatic, N = stack entry N answers first.", "Sound", "", L, NA, NA, "", BOTH, V0, ChannelFonts},
    {"synth.tuning_edo", "Tuning", "Equal divisions of the octave: 12, or 31 for 31-EDO files.", "Sound", "", E, NA, NA, "12=12-EDO|31=31-EDO", BOTH, V0, nullptr},
    {"synth.master_volume", "Master volume", "Output gain before the limiter.", "Sound", "x", F, 0, 4, "", BOTH, V0, Live<RLGroupMaster, float, &LS::masterVolume>},
    {"synth.velocity_curve", "Velocity curve", "Exponent applied to note velocity.", "Sound", "", F, 0.1, 10, "", BOTH, V0, nullptr},
    {"synth.velocity_floor", "Velocity floor", "Lowest gain a soft note plays at.", "Sound", "", F, 0, 0.99, "", BOTH, V0, nullptr},
    {"synth.velocity_ignore_below", "Ignore notes softer than", "Note-ons below this velocity are dropped.", "Sound", "", I, 0, 127, "", BOTH, V0, nullptr},
    {"phase_rotation.mode", "Voice character", "Per-voice phase rotation: off, analytic, sweep, diffuse or random.", "Sound", "", E, NA, NA, "0=Off|1=Analytic|2=Sweep|3=Diffuse|4=Random", BOTH, V0, Param<RT::SetPhaseRotation>},
    // Engine
    {"synth.core", "Synth core", "Which synth core renders: v4, or the deprecated v3.", "Engine", "", E, NA, NA, "v3=v3|v4=v4", BOTH, V0, nullptr},
    {"synth.max_voices", "Voice limit", "Most voices sounding at once.", "Engine", "voices", I, 1, 2147483647, "", BOTH, V0, Live<RLGroupVoices, uint32_t, &LS::maxVoices>},
    {"synth.voice_memory_budget_mb", "Voice memory budget", "Memory the voice pool may use.", "Engine", "MB", I, 0, 65536, "", BOTH, V0, nullptr},
    {"synth.large_pages", "Large pages", "Backs the voice pool with 2 MB pages when Windows allows it.", "Engine", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"synth.lean_voices", "Lean voices", "A faster path for quiet voices in tiny blocks.", "Engine", "", B, NA, NA, "", V3, V0, Param<RT::SetLeanVoices>},
    {"synth.keep_loaded", "Keep loaded", "Keeps the engine loaded between programs that use it.", "Engine", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"synth.render_threads", "Render threads", "Worker threads that render voices; 0 = automatic.", "Engine", "threads", I, 0, 64, "", BOTH, V0, nullptr},
    {"synth.shards", "Shards", "Independent engine cores that plan in parallel; 0 or 1 = one.", "Engine", "", I, 0, 32, "", BOTH, V0, nullptr},
    {"synth.thread_affinity_mode", "Thread placement", "On hybrid CPUs: where render threads run.", "Engine", "", E, NA, NA, "0=Off|1=Performance cores|2=Audio on performance cores, workers on efficiency cores", BOTH, V0, Param<RT::SetThreadAffinityMode>},
    {"synth.yield_to_player", "Yield to the player", "Render threads run just below the host program's own threads.", "Engine", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"synth.gpu_api", "GPU render stage", "Renders voices on the GPU.", "Engine", "", E, NA, NA, "0=Off|1=Auto|2=OpenGL|3=Vulkan|4=Direct3D 11|5=CUDA", V3, V0, nullptr},
    {"synth.gpu_device", "GPU device", "Which GPU the stage uses.", "Engine", "", I, 0, 15, "", V3, V0, nullptr},
    {"synth.block_timing", "Block-granular timing", "Events fire at block starts instead of their exact frame.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetBlockTiming>},
    {"synth.unbounded_render", "Unbounded render", "Never skips ahead to catch up after a late block.", "Engine", "", B, NA, NA, "", BOTH, V0, Param<RT::SetUnboundedRender>},
    // MIDI
    {"events.overflow_mode", "Overflow mode", "When the event queue fills: drop quiet notes, or wait.", "MIDI", "", E, NA, NA, "priority=Drop quiet notes|lossless=Wait", BOTH, V0, nullptr},
    {"events.cc_collapse", "Controller collapse", "Drops controller changes a later one in the same block replaces.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetCcCollapse>},
    {"events.bend_collapse", "Pitch bend collapse", "Drops pitch bends a later one in the same block replaces.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetBendCollapse>},
    {"events.min_note_ms", "Minimum note length", "Shorter notes are held this long; 0 = off.", "MIDI", "ms", I, 0, 200, "", BOTH, V0, Param<RT::SetMinNoteLength>},
    {"events.fast_producer", "Fast producer", "The sending thread feeds the event compiler directly.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetFastProducer>},
    {"events.note_merge", "Note merge", "Identical note-ons in one block play as one louder voice.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetNoteMerge>},
    {"events.nested_note_off", "Nested note-offs", "A note-off ends the newest open note on its key.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetNestedNoteOff>},
    {"events.ring_capacity", "Event queue size", "Capacity of the incoming event queue.", "MIDI", "events", I, 1, 2147483647, "", BOTH, V0, nullptr},
    {"events.high_priority_velocity", "High-priority velocity", "Notes at or above this velocity are never dropped first.", "MIDI", "", I, 1, 127, "", BOTH, V0, nullptr},
    {"events.shed_start_percent", "Shedding starts at", "Queue fill at which quiet notes start being dropped.", "MIDI", "%", I, 1, 99, "", BOTH, V0, nullptr},
    {"events.max_events_per_block", "Events per block", "Most events one block takes.", "MIDI", "events", I, 1, 2147483647, "", BOTH, V0, nullptr},
    {"note_on_collapse.threshold", "Note-on coalescing", "Repeat hits on one key within this many frames play as one; 0 or 1 = off.", "MIDI", "frames", I, 0, 65536, "", BOTH, V0, Param<RT::SetNoteOnCollapse>},
    {"note_on_collapse.reexcite", "Coalesced hits re-excite", "Coalesced repeat hits restart the held voice's attack.", "MIDI", "", B, NA, NA, "", BOTH, V0, Param<RT::SetNoteOnReexcite>},
    {"midi.input_enabled", "MIDI input", "Plays a MIDI input device through the synth.", "MIDI", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"midi.input_device", "MIDI input device", "The MIDI input device by name.", "MIDI", "", S, NA, NA, "", BOTH, V0, nullptr},
    // Quality and performance
    {"quality.correctness_mode", "Quality mode", "Exact rendering; off allows the faster Performance shortcuts.", "Performance", "", B, NA, NA, "", BOTH, V0, Live<RLGroupCorrectness, uint32_t, &LS::correctnessMode>},
    {"quality.decimation", "Voice decimation", "Above high voice counts the quietest voices stop mixing.", "Performance", "", B, NA, NA, "", BOTH, V0, Decimation},
    {"quality.decimation_by_level", "Decimate by level", "Ranks voices by how loud they are instead of by velocity.", "Performance", "", B, NA, NA, "", V3, V0, Decimation},
    {"quality.decimation_cull_blocks", "Cull muted tails after", "Blocks a muted tail keeps running before it is dropped; 0 = never.", "Performance", "blocks", I, 0, 250, "", V3, V0, Decimation},
    {"quality.half_rate", "Half-rate voices", "Eligible sustained voices render at half rate.", "Performance", "", B, NA, NA, "", V3, V0, Param<RT::SetHalfRate>},
    {"quality.fast_chunk_math", "Fast chunk math", "Closed-form release math in the AVX2 kernel.", "Performance", "", B, NA, NA, "", V3, V0, Param<RT::SetFastChunkMath>},
    {"quality.interpolation", "Interpolation", "Sample interpolation.", "Performance", "", E, NA, NA, "linear=Linear", BOTH, V0, nullptr},
    {"quality.pan_law", "Pan law", "How pan splits a voice between left and right.", "Sound", "", E, NA, NA, "constant-power=Constant power", BOTH, V0, nullptr},
    {"quality.volume_curve", "Volume curve", "How MIDI volume maps to gain.", "Sound", "", E, NA, NA, "gm=General MIDI", BOTH, V0, nullptr},
    {"voices.retire_threshold", "Voice retire floor", "Voices quieter than this linear gain stop.", "Performance", "", F, 1e-8, 0.05, "", BOTH, V0, RetireFloor},
    {"voices.per_key_voice_cap", "Voices per key", "Most voices one key may hold; 0 = no cap.", "Performance", "voices", I, 0, 256, "", V3, V0, Param<RT::SetPerKeyVoiceCap>},
    {"voices.steal_reject", "Reject instead of steal", "Drops a note-on that would steal the first victim.", "Performance", "", B, NA, NA, "", V3, V0, Param<RT::SetStealReject>},
    {"voices.ghost_budget", "Ghost budget", "Most stolen voices rendered out per block; 0 = all.", "Performance", "voices", I, 0, 65536, "", V3, V0, Param<RT::SetGhostBudget>},
    {"voices.drop_zero_life_victims", "Drop silent victims", "A stolen voice that never sounded is not rendered out.", "Performance", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"voices.key_merge", "Key merging", "Voices on one key share work (Performance mode).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.half_rate_tails", "Half-rate tails", "Dark release tails render at half rate (Performance mode).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.quarter_rate_tails", "Quarter-rate tails", "Dark release tails render at quarter rate (Performance mode).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.low_rate_filtered", "Low-rate filtered tails", "Voices with a low-pass take the low-rate tails too, their filter rebuilt for the lower rate (Performance mode).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.shrunk_samples", "Shrunk samples", "Low-rate voices read half- and quarter-size copies of the samples: less memory traffic, more memory (Performance mode).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.steal_cut", "Cut stolen voices", "A stolen voice stops at the start of its block instead of fading out (Performance mode).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.low_rate_held", "Low-rate held notes", "Dark held notes render at half or quarter rate too (Performance mode, with low-rate tails).", "Performance", "", B, NA, NA, "", V4, V0, nullptr},
    {"voices.low_rate_max_hz", "Low-rate brightness limit", "Only tails no brighter than this drop rate.", "Performance", "Hz", I, 100, 22050, "", V4, V0, nullptr},
    {"voices.launch_staging", "Launch staging", "Stages note launches before the render.", "Performance", "", B, NA, NA, "", V3, V0, nullptr},
    {"voices.launch_staging_auto", "Automatic launch staging", "Turns launch staging on for large voice pools.", "Performance", "", B, NA, NA, "", V3, V0, nullptr},
    {"voices.bulk_admission_percent", "Bulk admission", "A block with more note-ons than this share of the voice limit keeps the loudest; 0 = off.", "Performance", "%", I, 0, 1000, "", V3, V0, Param<RT::SetBulkAdmission>},
    {"voices.render_cap_percent", "Render time cap", "While a render would take longer than this share of the block, only the loudest new notes start; 0 = off.", "Performance", "%", I, 0, 100, "", BOTH, V0, Param<RT::SetRenderCap>},
    {"voices.steal_index", "Bucket steal index", "Finds steal victims through buckets.", "Performance", "", I, 0, 1, "", V3, V0, nullptr},
    {"voices.sampled_steal", "Sampled stealing", "Picks steal victims from a sample of the pool.", "Performance", "", B, NA, NA, "", V3, V0, nullptr},
    // Effects
    {"limiter.enabled", "Master limiter", "Keeps the output from clipping.", "Effects", "", B, NA, NA, "", BOTH, V0, Live<RLGroupLimiter, uint32_t, &LS::limiterEnabled>},
    {"limiter.algorithm", "Limiter mode", "Classic or Adaptive.", "Effects", "", E, NA, NA, "classic=Classic|adaptive=Adaptive", BOTH, V0, LimiterAlgorithmLive},
    {"limiter.threshold", "Limiter threshold", "Linear level the limiter holds the output under.", "Effects", "", F, 0.1, 1, "", BOTH, V0, Live<RLGroupLimiter, float, &LS::limiterThreshold>},
    {"limiter.lookahead_ms", "Limiter lookahead", "How far ahead the limiter sees peaks.", "Effects", "ms", F, 0, 20, "", BOTH, V0, Live<RLGroupLimiter, float, &LS::limiterLookaheadMs>},
    {"limiter.attack_ms", "Limiter attack", "How fast gain reduction starts.", "Effects", "ms", F, 0.01, 100, "", BOTH, V0, Live<RLGroupLimiter, float, &LS::limiterAttackMs>},
    {"limiter.release_ms", "Limiter release", "How fast gain reduction recovers.", "Effects", "ms", F, 1, 5000, "", BOTH, V0, Live<RLGroupLimiter, float, &LS::limiterReleaseMs>},
    {"channel_limiter.enabled", "Channel limiter", "Limits each MIDI channel on its own before the mix.", "Effects", "", B, NA, NA, "", BOTH, V0, ChannelLimiter},
    {"channel_limiter.threshold", "Channel limiter threshold", "Linear level each channel is held under.", "Effects", "", F, 0.0316227766, 1, "", BOTH, V0, ChannelLimiter},
    {"channel_limiter.release_ms", "Channel limiter release", "How fast each channel recovers.", "Effects", "ms", F, 20, 1000, "", BOTH, V0, ChannelLimiter},
    {"reverb.enabled", "Reverb", "Adds room reverb.", "Effects", "", B, NA, NA, "", BOTH, V0, Live<RLGroupReverb, uint32_t, &LS::reverbEnabled>},
    {"reverb.mix", "Reverb mix", "Wet share of the output.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbMix>},
    {"reverb.room_size", "Room size", "Size of the simulated room.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbRoomSize>},
    {"reverb.decay", "Reverb decay", "Length of the tail.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbDecay>},
    {"reverb.damping", "Reverb damping", "How fast high frequencies fade in the tail.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbDamping>},
    {"reverb.width", "Reverb width", "Stereo width of the tail.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbWidth>},
    {"reverb.diffusion", "Reverb diffusion", "How smeared the reflections are.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbDiffusion>},
    {"reverb.pre_delay_ms", "Reverb pre-delay", "Gap before the reverb starts.", "Effects", "ms", F, 0, 200, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbPreDelayMs>},
    {"reverb.early_level", "Early reflections", "Level of the first reflections.", "Effects", "", F, 0, 1.5, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbEarlyLevel>},
    {"reverb.late_level", "Late reverb", "Level of the tail.", "Effects", "", F, 0, 1.5, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbLateLevel>},
    {"reverb.mod_depth", "Reverb modulation depth", "Chorus-like movement in the tail.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbModDepth>},
    {"reverb.mod_rate", "Reverb modulation rate", "Speed of that movement.", "Effects", "", F, 0, 1, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbModRate>},
    {"reverb.low_cut_hz", "Reverb low cut", "Frequencies below this stay out of the reverb.", "Effects", "Hz", F, 0, 2000, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbLowCutHz>},
    {"reverb.high_cut_hz", "Reverb high cut", "Frequencies above this stay out of the reverb.", "Effects", "Hz", F, 1000, 20000, "", BOTH, V0, Live<RLGroupReverb, float, &LS::reverbHighCutHz>},
    {"stage", "3D stage", "Places the channels in a simulated room (the whole stage settings object).", "Effects", "", O, NA, NA, "", BOTH, V0, nullptr},
    // Routing, diagnostics
    {"api.backend", "Synth backend", "What plays the events: this engine or another synth.", "Routing", "", E, NA, NA, "0=This engine|1=SVMS-API DLL|2=KDMAPI DLL|3=WinMM device|4=Detect DLL", BOTH, V0, nullptr},
    {"api.backend_dll", "Backend DLL", "Path of the backend DLL.", "Routing", "", S, NA, NA, "", BOTH, V0, nullptr},
    {"api.allow_nested", "Allow nested SVMS", "Lets a backend DLL be another copy of SVMS.", "Routing", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"api.winmm_device", "WinMM device", "MIDI output device index for the WinMM backend.", "Routing", "", I, 0, 255, "", BOTH, V0, nullptr},
    {"diagnostics.enabled", "Diagnostics", "Writes diagnostic logs.", "Diagnostics", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"diagnostics.window", "Diagnostics window", "Opens the diagnostics window with the engine.", "Diagnostics", "", B, NA, NA, "", BOTH, V0, nullptr},
    {"diagnostics.debug_output", "Debug output", "Sends log lines to the debugger output.", "Diagnostics", "", B, NA, NA, "", BOTH, V0, nullptr},
};

const MetricRow kMetrics[] = {
    {"voices.active", "Active voices", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.active_voices; }, true},
    {"voices.free", "Free voices", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.free_voices; }, true},
    {"voices.max", "Voice limit", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.max_voices; }, false},
    {"voices.releasing", "Releasing voices", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.releasing_voices; }, false},
    {"voices.effective", "Effective voices", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.effective_voices; }, false},
    {"voices.effective_peak", "Effective voices (peak)", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.effective_voices_peak; }, false},
    {"voices.steals", "Voice steals", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.voice_steals); }, true},
    {"voices.configured", "Voices started", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.configured_voices); }, false},
    {"voices.retired", "Voices retired", "count", V3, V0, [](const SVMS_TelemetryV3& t) -> double { return t.retired_count; }, false},
    {"voices.retired_immediate", "Voices retired at once", "count", V3, V0, [](const SVMS_TelemetryV3& t) -> double { return t.retired_immediate_count; }, false},
    {"voices.free_top", "Free-list top", "", V3, V0, [](const SVMS_TelemetryV3& t) -> double { return t.free_top; }, false},
    {"voices.decimation_step", "Decimation step", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.decimation_step; }, false},
    {"events.submitted", "Events submitted", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.submitted_events); }, true},
    {"events.accepted", "Events accepted", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.accepted_events); }, false},
    {"events.dispatched", "Events played", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.dispatched_events); }, false},
    {"events.note_ons", "Note-ons", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.note_ons); }, false},
    {"events.matched_regions", "SoundFont regions matched", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.matched_regions); }, false},
    {"events.late", "Late events", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.late_events); }, false},
    {"events.late_clamped", "Late events moved to the block start", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.late_clamped_events); }, false},
    {"events.dropped", "Events dropped", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.dropped_events); }, false},
    {"events.shed_note_ons", "Note-ons shed", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.shed_note_ons); }, false},
    {"events.cc_collapsed", "Controllers collapsed", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.cc_collapsed_events); }, false},
    {"events.note_merged", "Note-ons merged", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double((uint64_t(t.census.note_merged_events_high) << 32) | t.census.note_merged_events_low); }, false},
    {"events.stale_note_ons_skipped", "Stale note-ons skipped", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.stale_note_ons_skipped); }, false},
    {"events.stale_note_offs_compacted", "Stale note-offs compacted", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.stale_note_offs_compacted); }, false},
    {"events.sequence_gaps", "Sequence gaps", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.sequence_gaps); }, false},
    {"events.cancelled_submissions", "Cancelled submissions", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.cancelled_submissions); }, false},
    {"queue.scheduled", "Scheduled events", "events", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.scheduled_events; }, false},
    {"queue.raw_ingress", "Events waiting for the compiler", "events", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.raw_ingress_count; }, false},
    {"queue.compiled", "Compiled events waiting", "events", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.compiled_paged_count; }, false},
    {"queue.backlog", "Scheduler backlog", "events", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.scheduled_backlog_count; }, false},
    {"cpu.load", "Render load", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.cpu_load_percent; }, false},
    {"cpu.render_ms", "Render time per block", "ms", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.render_time_ms; }, false},
    {"cpu.p95", "Render load, 95th percentile", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.callback_p95_percent; }, false},
    {"cpu.p99", "Render load, 99th percentile", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.callback_p99_percent; }, false},
    {"cpu.p999", "Render load, 99.9th percentile", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.callback_p999_percent; }, false},
    {"cpu.scheduler", "Scheduler share", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.scheduler_percent; }, false},
    {"cpu.event_dispatch", "Event dispatch share", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.event_dispatch_percent; }, false},
    {"cpu.over_budget_blocks", "Late blocks", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.over_budget_callbacks); }, false},
    {"cpu.max_consecutive_over_budget", "Late blocks in a row (most)", "blocks", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.max_consecutive_over_budget; }, false},
    {"audio.sample_rate", "Sample rate", "Hz", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.sample_rate; }, true},
    {"audio.buffer_frames", "Buffer size", "frames", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.buffer_frames; }, true},
    {"audio.running", "Audio running", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.audio_running; }, false},
    {"audio.hresult", "Audio device status", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.audio_hresult; }, false},
    {"audio.blocks", "Blocks rendered", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return double(t.census.callback_count); }, false},
    {"output.peak", "Output peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.render_peak; }, false},
    {"soundfont.loaded", "SoundFont loaded", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.census.soundfont_loaded; }, false},
    {"limiter.input_peak_l", "Limiter input peak, left", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.limiter_input_peak_l; }, false},
    {"limiter.input_peak_r", "Limiter input peak, right", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.limiter_input_peak_r; }, false},
    {"limiter.output_peak_l", "Limiter output peak, left", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.limiter_output_peak_l; }, false},
    {"limiter.output_peak_r", "Limiter output peak, right", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.limiter_output_peak_r; }, false},
    {"limiter.gain_reduction_db", "Limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.limiter_gain_reduction_db; }, false},
    {"channel_limiter.enabled", "Channel limiter on", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_enabled; }, false},
    {"channel_limiter.0.gr_db", "Channel 1 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[0]; }, false},
    {"channel_limiter.0.input_peak", "Channel 1 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[0]; }, false},
    {"channel_limiter.1.gr_db", "Channel 2 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[1]; }, false},
    {"channel_limiter.1.input_peak", "Channel 2 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[1]; }, false},
    {"channel_limiter.2.gr_db", "Channel 3 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[2]; }, false},
    {"channel_limiter.2.input_peak", "Channel 3 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[2]; }, false},
    {"channel_limiter.3.gr_db", "Channel 4 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[3]; }, false},
    {"channel_limiter.3.input_peak", "Channel 4 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[3]; }, false},
    {"channel_limiter.4.gr_db", "Channel 5 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[4]; }, false},
    {"channel_limiter.4.input_peak", "Channel 5 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[4]; }, false},
    {"channel_limiter.5.gr_db", "Channel 6 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[5]; }, false},
    {"channel_limiter.5.input_peak", "Channel 6 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[5]; }, false},
    {"channel_limiter.6.gr_db", "Channel 7 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[6]; }, false},
    {"channel_limiter.6.input_peak", "Channel 7 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[6]; }, false},
    {"channel_limiter.7.gr_db", "Channel 8 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[7]; }, false},
    {"channel_limiter.7.input_peak", "Channel 8 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[7]; }, false},
    {"channel_limiter.8.gr_db", "Channel 9 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[8]; }, false},
    {"channel_limiter.8.input_peak", "Channel 9 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[8]; }, false},
    {"channel_limiter.9.gr_db", "Channel 10 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[9]; }, false},
    {"channel_limiter.9.input_peak", "Channel 10 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[9]; }, false},
    {"channel_limiter.10.gr_db", "Channel 11 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[10]; }, false},
    {"channel_limiter.10.input_peak", "Channel 11 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[10]; }, false},
    {"channel_limiter.11.gr_db", "Channel 12 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[11]; }, false},
    {"channel_limiter.11.input_peak", "Channel 12 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[11]; }, false},
    {"channel_limiter.12.gr_db", "Channel 13 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[12]; }, false},
    {"channel_limiter.12.input_peak", "Channel 13 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[12]; }, false},
    {"channel_limiter.13.gr_db", "Channel 14 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[13]; }, false},
    {"channel_limiter.13.input_peak", "Channel 14 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[13]; }, false},
    {"channel_limiter.14.gr_db", "Channel 15 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[14]; }, false},
    {"channel_limiter.14.input_peak", "Channel 15 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[14]; }, false},
    {"channel_limiter.15.gr_db", "Channel 16 limiter gain reduction", "dB", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_gain_reduction_db[15]; }, false},
    {"channel_limiter.15.input_peak", "Channel 16 limiter input peak", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.channel_limiter_input_peak[15]; }, false},
    {"gpu.mode", "GPU stage mode", "", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.gpu_mode; }, false},
    {"gpu.share", "GPU share of voices", "%", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.gpu_share_percent; }, false},
    {"gpu.rows", "GPU voices", "voices", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.gpu_rows; }, false},
    {"gpu.late_blocks", "Late GPU blocks", "count", BOTH, V0, [](const SVMS_TelemetryV3& t) -> double { return t.gpu_late_blocks; }, false},
};
// Actions: `args` is the shape of the arguments ({} = none), as JSON text.
const ActionRow kActions[] = {
    {"reload_soundfont", "Reload SoundFont", "Loads the SoundFont again, or the file at path.", R"({"path":"string, optional"})", V0},
    {"restart", "Restart the engine", "Applies the settings that wait for a restart. Soft (the default) rebuilds the engine inside the host and refuses when a waiting setting needs more; hard also rebuilds what the host's process holds. Returns the keys applied and the keys that need a hard restart.", R"({"mode":"string: soft or hard, optional"})", V0},
    {"reset_voices", "Reset voices", "Stops every sounding voice at once.", "{}", V0},
    {"recording.start", "Start recording", "Records the output to a WAV file.", R"({"path":"string"})", V0},
    {"recording.stop", "Stop recording", "Stops the recording and finishes the WAV file.", "{}", V0},
    {"recording.query", "Recording status", "State, sample rate, frames written, frames dropped and error code of the recording.", "{}", V0},
    {"audio.query", "Audio output status", "The audio output's backend, device, buffer, rate and state.", "{}", V0},
    {"audio.probe_asio", "Probe an ASIO driver", "Buffer sizes, sample rates and outputs of an ASIO driver.", R"({"driver":"string"})", V0},
    {"channel_programs", "Channel programs", "The program each MIDI channel last chose (-1 = none yet).", "{}", V0},
    {"soundfont.load_status", "SoundFont load status", "State of the latest SoundFont load and its error, if any.", "{}", V0},
    {"cancel_submissions", "Cancel queued events", "Drops events this session sent that have not played yet.", "{}", V0},
    {"callback_trace.enable", "Block trace on or off", "Records the timing of every audio block.", R"({"on":"bool"})", V0},
    {"callback_trace.read", "Read the block trace", "Block timing records from index `from` on, and the index to read next.", R"({"from":"number"})", V0},
    {"output_scope", "Output scope", "A short window of the final stereo output.", "{}", V0},
};

const char* TypeName(SettingType t) {
    switch (t) {
    case SettingType::Bool: return "bool";
    case SettingType::Int: return "int";
    case SettingType::Float: return "float";
    case SettingType::Enum: return "enum";
    case SettingType::String: return "string";
    case SettingType::List: return "list";
    case SettingType::Object: return "object";
    }
    return "string";
}

json CoresJson(uint8_t cores) {
    json list = json::array();
    if (cores & kCoreV3) list.push_back("v3");
    if (cores & kCoreV4) list.push_back("v4");
    return list;
}

// Enum options keep the type of the default (a number for numeric enums).
json OptionsJson(const char* options, const json& defaultValue) {
    json list = json::array();
    std::string text = options ? options : "";
    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find('|', start);
        if (end == std::string::npos) end = text.size();
        const std::string item = text.substr(start, end - start);
        const size_t eq = item.find('=');
        const std::string value = item.substr(0, eq);
        const std::string label = eq == std::string::npos ? value : item.substr(eq + 1);
        json v = value;
        if (defaultValue.is_number()) v = std::stoll(value);
        list.push_back({{"value", v}, {"label", label}});
        start = end + 1;
    }
    return list;
}

} // namespace

const SettingRow* AllSettings(size_t* count) {
    if (count) *count = sizeof(kSettings) / sizeof(kSettings[0]);
    return kSettings;
}

const MetricRow* AllMetrics(size_t* count) {
    if (count) *count = sizeof(kMetrics) / sizeof(kMetrics[0]);
    return kMetrics;
}

const ActionRow* AllActions(size_t* count) {
    if (count) *count = sizeof(kActions) / sizeof(kActions[0]);
    return kActions;
}

const SettingRow* FindSettingRow(const std::string& key) {
    for (const SettingRow& row : kSettings)
        if (key == row.key) return &row;
    return nullptr;
}

const MetricRow* FindMetricRow(const std::string& id) {
    size_t n = 0;
    const MetricRow* rows = AllMetrics(&n);
    for (size_t i = 0; i < n; ++i)
        if (id == rows[i].id) return &rows[i];
    return nullptr;
}

const ActionRow* FindActionRow(const std::string& name) {
    size_t n = 0;
    const ActionRow* rows = AllActions(&n);
    for (size_t i = 0; i < n; ++i)
        if (name == rows[i].name) return &rows[i];
    return nullptr;
}

bool SettingValueFits(const SettingRow& row, const json& v) {
    switch (row.type) {
    case SettingType::Bool: return v.is_boolean();
    case SettingType::Int:
        return v.is_number_integer() && v.get<double>() >= row.min &&
               v.get<double>() <= row.max;
    case SettingType::Float:
        return v.is_number() && v.get<double>() >= row.min && v.get<double>() <= row.max;
    case SettingType::String: return v.is_string();
    case SettingType::List: return v.is_array();
    case SettingType::Object: return v.is_object();
    case SettingType::Enum: {
        const std::string text = std::string("|") + row.options;
        for (size_t at = 0; at < text.size();) {
            const size_t start = at + 1;
            const size_t eq = text.find('=', start);
            const std::string value = text.substr(start, eq - start);
            const bool numeric = !value.empty() && value[0] >= '0' && value[0] <= '9';
            if (numeric ? v.is_number_integer() && v.dump() == value
                        : v.is_string() && v.get<std::string>() == value)
                return true;
            at = text.find('|', start);
            if (at == std::string::npos) break;
        }
        return false;
    }
    }
    return false;
}

int CompareVersions(const char* a, const char* b) {
    unsigned va[3] = {}, vb[3] = {};
    std::sscanf(a ? a : "", "%u.%u.%u", &va[0], &va[1], &va[2]);
    std::sscanf(b ? b : "", "%u.%u.%u", &vb[0], &vb[1], &vb[2]);
    for (int i = 0; i < 3; ++i)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

json ValueAtKey(const json& document, const std::string& key) {
    const json* node = &document;
    size_t start = 0;
    for (;;) {
        const size_t dot = key.find('.', start);
        const std::string part = key.substr(start, dot - start);
        if (!node->is_object()) return nullptr;
        const auto it = node->find(part);
        if (it == node->end()) return nullptr;
        node = &*it;
        if (dot == std::string::npos) return *node;
        start = dot + 1;
    }
}

void SetValueAtKey(json& document, const std::string& key, const json& value) {
    json* node = &document;
    size_t start = 0;
    for (;;) {
        const size_t dot = key.find('.', start);
        const std::string part = key.substr(start, dot - start);
        if (!node->is_object()) *node = json::object();
        if (dot == std::string::npos) {
            (*node)[part] = value;
            return;
        }
        node = &(*node)[part];
        start = dot + 1;
    }
}

std::string SchemaJson(const char* maxVersion) {
    const bool all = !maxVersion || !*maxVersion;
    const json defaults = json::parse(MakeConfigJsonText(EngineConfig::Default()));
    json settings = json::array();
    for (const SettingRow& row : kSettings) {
        if (!all && CompareVersions(row.since, maxVersion) > 0) continue;
        const json def = ValueAtKey(defaults, row.key);
        json item{{"id", row.key},          {"label", row.label},
                  {"description", row.description}, {"group", row.group},
                  {"unit", row.unit},       {"type", TypeName(row.type)},
                  {"default", def},         {"live", row.encode != nullptr},
                  {"cores", CoresJson(row.cores)}, {"since", row.since}};
        if (row.type == SettingType::Int || row.type == SettingType::Float) {
            item["min"] = row.min;
            item["max"] = row.max;
        }
        if (row.type == SettingType::Enum) item["options"] = OptionsJson(row.options, def);
        settings.push_back(std::move(item));
    }
    json metrics = json::array();
    size_t n = 0;
    const MetricRow* m = AllMetrics(&n);
    for (size_t i = 0; i < n; ++i) {
        if (!all && CompareVersions(m[i].since, maxVersion) > 0) continue;
        metrics.push_back({{"id", m[i].id}, {"label", m[i].label}, {"unit", m[i].unit},
                           {"cores", CoresJson(m[i].cores)}, {"since", m[i].since}});
    }
    json actions = json::array();
    const ActionRow* a = AllActions(&n);
    for (size_t i = 0; i < n; ++i) {
        if (!all && CompareVersions(a[i].since, maxVersion) > 0) continue;
        json item{{"name", a[i].name}, {"label", a[i].label},
                  {"description", a[i].description}, {"since", a[i].since}};
        item["args"] = json::parse(a[i].args);
        actions.push_back(std::move(item));
    }
    const std::string version = std::to_string(build::kProductMajor) + "." +
        std::to_string(build::kProductMinor) + "." + std::to_string(build::kProductPatch);
    return json{{"version", version}, {"settings", std::move(settings)},
                {"metrics", std::move(metrics)}, {"actions", std::move(actions)}}
        .dump();
}

} // namespace svms
