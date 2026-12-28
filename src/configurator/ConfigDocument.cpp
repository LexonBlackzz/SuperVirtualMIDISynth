#include "configurator/ConfigDocument.h"

#include "configurator/PlatformUtil.h"
#ifndef _WIN32
#include <unistd.h>
#endif
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace svms::cfg {
namespace {

using json = nlohmann::json;

std::string WideToUtf8(const std::wstring& value) {
    return util::WideToUtf8(value);
}

std::wstring Utf8ToWide(const std::string& value) {
    return util::Utf8ToWide(value);
}

constexpr uint32_t kConfigSchemaVersion = 1;
constexpr uint64_t kMaxProfileBytes = 16ull * 1024ull * 1024ull;

#ifdef _WIN32
unsigned long CurrentProcessId() { return GetCurrentProcessId(); }
#else
unsigned long CurrentProcessId() { return static_cast<unsigned long>(getpid()); }
#endif

bool WriteJsonAtomic(const fs::path& path, const json& root,
                     bool preserveBackup, std::string* error) {
    auto fail = [&](const char* message) {
        if (error) *error = message;
        return false;
    };
    std::error_code ec;
    const fs::path parent = path.parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) return fail("could not create the destination directory");
    }

    if (preserveBackup && fs::exists(path, ec)) {
        fs::path backup = path.wstring() + L".bak";
        fs::copy_file(path, backup, fs::copy_options::overwrite_existing, ec);
        // A backup is best effort. Failure must not prevent the same atomic
        // replacement behavior that existing config saves already provide.
        ec.clear();
    }

    fs::path temp = path;
    temp += L".tmp." + std::to_wstring(CurrentProcessId());
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) return fail("could not create the temporary file");
        output << root.dump(2) << '\n';
        output.flush();
        if (!output) {
            output.close();
            fs::remove(temp, ec);
            return fail("could not write the complete profile");
        }
    }

#ifdef _WIN32
    if (!MoveFileExW(temp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        return fail("could not atomically replace the destination file");
    }
#else
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(temp, ec);
        return fail("could not atomically replace the destination file");
    }
#endif
    if (error) error->clear();
    return true;
}

template <typename T>
void ReadNum(const json& obj, const char* key, T& dest, T min, T max) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return;
    try {
        T v = it->get<T>();
        if (v >= min && v <= max) dest = v;
    } catch (...) {}
}

void ReadBool(const json& obj, const char* key, bool& dest) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) return;
    dest = it->get<bool>();
}

void ReadString(const json& obj, const char* key, std::wstring& dest) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return;
    dest = Utf8ToWide(it->get<std::string>());
}

void ReadOverflowMode(const json& obj, const char* key, int& dest) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return;
    std::string v = it->get<std::string>();
    if (v == "priority") dest = 0;
    else if (v == "lossless") dest = 1;
}

void ReadLimiterAlgorithm(const json& obj, const char* key, uint32_t& dest) {
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return;
    const std::string v = it->get<std::string>();
    if (v == "classic") dest = 0u;
    else if (v == "adaptive") dest = 1u;
}

} // namespace

ConfigValues ConfigDocument::Defaults() {
    ConfigValues d{};
    d.sampleRate = 44100;
    for (auto& c : d.stageChannel) c = {12.0f, 10.0f, 1.5f};
    d.stageChannelOn.fill(true);
    d.stageMeshMaterial.fill(255);
    for (auto& m : d.stageChannelMix) m = {0.0f, 0.0f, 35.0f};
    d.bufferFrames = 2048;
    d.monoDownmix = false;
    d.largeBlocks = false;
    d.microsoftSynth = false;
    d.maxVoices = 1000;
    d.voiceMemoryBudgetMB = 0;
    d.renderThreads = 0;
    d.masterVolume = 1.0f;
    d.velocityCurve = 1.0f;
    d.velocityFloor = 0.0f;
    d.velocityIgnoreBelow = 0;
    d.limiterEnabled = true;
    d.limiterAlgorithm = 1u;
    d.limiterThreshold = 0.95f;
    d.limiterLookaheadMs = 3.0f;
    d.limiterAttackMs = 0.5f;
    d.limiterReleaseMs = 100.0f;
    d.channelLimiterEnabled = false;
    d.channelLimiterThreshold = 0.5011872336272722f;
    d.channelLimiterReleaseMs = 150.0f;
    d.enableReverb = false;
    d.reverbMix = 0.25f;
    d.reverbRoomSize = 0.60f;
    d.reverbDecay = 0.50f;
    d.reverbDamping = 0.35f;
    d.reverbWidth = 1.0f;
    d.reverbDiffusion = 0.70f;
    d.reverbPreDelayMs = 12.0f;
    d.reverbEarlyLevel = 0.35f;
    d.reverbLateLevel = 0.85f;
    d.reverbModDepth = 0.30f;
    d.reverbModRate = 0.35f;
    d.reverbLowCutHz = 70.0f;
    d.reverbHighCutHz = 16000.0f;
    d.phaseRotationMode = 0u;
    d.tuningEdo = 12u;
    d.eventRingCapacity = 2097152;
    d.noteOnCollapseThreshold = 1u;
    d.highPriorityVelocity = 96;
    d.shedStartPercent = 70;
    d.maxEventsPerBlock = 2097152;
    d.voiceRetireThreshold = 0.00177828f;  // -55 dB
    d.perKeyVoiceCap = 0u;
    d.stealReject = false;
    d.threadAffinityMode = 0u;
    d.yieldToPlayer = true;
    d.gpuApi = 0u;
    d.gpuDevice = 0u;
    d.ccCollapse = false;
    d.bendCollapse = false;
    d.minNoteMs = 0u;
    d.fastProducer = false;
    d.shards = 1u;
    d.noteMerge = false;
    d.nestedNoteOff = false;
    d.noteOnReexcite = false;
    d.blockTiming = false;
    d.unboundedRender = false;
    d.ghostBudget = 0u;
    d.largePages = false;
    d.keepLoaded = false;
    d.v4Core = kDefaultV4Core;
    d.dropZeroLifeVictims = false;
    d.keyMerge = false;
    d.halfRateTails = false;
    d.quarterRateTails = false;
    d.lowRateHeld = false;
    d.lowRateFiltered = true;
    d.shrunkSamples = false;
    d.stealCut = false;
    d.lowRateMaxHz = 4000u;
    d.sampledSteal = false;
    d.launchStaging = false;
    d.launchStagingAuto = true;
    d.bulkAdmissionPercent = 0u;
    d.renderCapPercent = 0u;
    d.apiBackend = 0u;
    d.apiAllowNested = false;
    d.apiWinMmDevice = 0u;
    // Velocity shedding ("priority") is opt-in; the default never culls.
    d.overflowMode = 1;
    d.correctnessMode = true;
    d.decimation = false;
    d.halfRate = false;
    d.decimationByLevel = true;
    d.fastChunkMath = false;
    d.leanVoices = true;
    d.decimationCullBlocks = 5;
    d.diagnosticsEnabled = false;
    d.diagnosticsWindow = false;
    d.diagnosticsDebugOutput = false;
    d.midiInputEnabled = false;
    d.midiInputDevice.clear();
    d.audioDevice = L"default";
    d.audioBackend = L"wasapi-shared";
    d.soundFontPath.clear();
    d.soundFontPaths.clear();
    d.soundFontRoutes.clear();
    return d;
}

void ConfigDocument::FromJson(const json& root) {
    defaults_ = Defaults();

    if (auto it = root.find("audio"); it != root.end() && it->is_object()) {
        ReadString(*it, "backend", working_.audioBackend);
        ReadString(*it, "device", working_.audioDevice);
        ReadString(*it, "linux_device", working_.linuxDevice);
        ReadNum(*it, "sample_rate", working_.sampleRate, 8000u, 384000u);
        ReadNum(*it, "buffer_frames", working_.bufferFrames, 1u, 8192u);
        ReadNum(*it, "asio_first_channel", working_.asioFirstChannel, 0u, 63u);
        ReadBool(*it, "mono_downmix", working_.monoDownmix);
        ReadBool(*it, "large_blocks", working_.largeBlocks);
        ReadBool(*it, "microsoft_synth", working_.microsoftSynth);
    }
    if (auto it = root.find("synth"); it != root.end() && it->is_object()) {
        ReadString(*it, "soundfont", working_.soundFontPath);
        if (auto stack = it->find("soundfonts");
            stack != it->end() && stack->is_array()) {
            working_.soundFontPaths.clear();
            for (const auto& item : *stack) {
                if (working_.soundFontPaths.size() >= 16u) break;
                if (item.is_string()) {
                    const std::wstring path = Utf8ToWide(item.get<std::string>());
                    if (!path.empty()) working_.soundFontPaths.push_back(path);
                }
            }
        }
        if (working_.soundFontPaths.empty() && !working_.soundFontPath.empty())
            working_.soundFontPaths.push_back(working_.soundFontPath);
        if (!working_.soundFontPaths.empty())
            working_.soundFontPath = working_.soundFontPaths.front();
        ReadNum(*it, "tuning_edo", working_.tuningEdo, 12u, 31u);
        if (working_.tuningEdo != 31u) working_.tuningEdo = 12u;
        ReadNum(*it, "thread_affinity_mode", working_.threadAffinityMode,
                0u, 2u);
        ReadBool(*it, "yield_to_player", working_.yieldToPlayer);
        ReadNum(*it, "gpu_api", working_.gpuApi, 0u, 5u);
        ReadNum(*it, "gpu_device", working_.gpuDevice, 0u, 15u);
        if (auto bt = it->find("block_timing"); bt != it->end()) {
            if (bt->is_boolean())
                working_.blockTiming = bt->get<bool>();
        }
        if (auto ub = it->find("unbounded_render"); ub != it->end()) {
            if (ub->is_boolean())
                working_.unboundedRender = ub->get<bool>();
        }
        if (auto lp = it->find("large_pages"); lp != it->end()) {
            if (lp->is_boolean())
                working_.largePages = lp->get<bool>();
        }
        if (auto kl = it->find("keep_loaded"); kl != it->end()) {
            if (kl->is_boolean())
                working_.keepLoaded = kl->get<bool>();
        }
        if (auto co = it->find("core"); co != it->end() && co->is_string())
            working_.v4Core = *co == "v4";
        if (auto lv = it->find("lean_voices"); lv != it->end()) {
            if (lv->is_boolean())
                working_.leanVoices = lv->get<bool>();
        }
        ReadNum(*it, "backend", working_.apiBackend, 0u, 4u);
        if (auto dll = it->find("backend_dll"); dll != it->end() &&
            dll->is_string()) {
            working_.apiBackendDll = Utf8ToWide(dll->get<std::string>());
        }
        if (auto an = it->find("allow_nested"); an != it->end() && an->is_boolean())
            working_.apiAllowNested = an->get<bool>();
        ReadNum(*it, "winmm_device", working_.apiWinMmDevice, 0u, 255u);

        if (auto routes = it->find("soundfont_routes");
            routes != it->end() && routes->is_array()) {
            working_.soundFontRoutes.clear();
            for (const auto& item : *routes) {
                if (working_.soundFontRoutes.size() >= 256u ||
                    !item.is_object()) break;
                SoundFontRouteValue route{};
                route.soundFontIndex = item.value("soundfont", 0u);
                route.targetBank = item.value("bank", 0u);
                route.targetPreset = item.value("preset", -1);
                route.sourceBank = item.value("source_bank", 0u);
                route.sourcePreset = item.value("source_preset", -1);
                route.percussion = item.value("percussion", false);
                if (route.soundFontIndex < 16u && route.targetBank <= 127u &&
                    route.targetPreset >= -1 && route.targetPreset <= 127 &&
                    route.sourceBank <= 65535u && route.sourcePreset >= -1 &&
                    route.sourcePreset <= 127) {
                    working_.soundFontRoutes.push_back(route);
                }
            }
        }
        if (auto channels = it->find("soundfont_channels");
            channels != it->end() && channels->is_array()) {
            for (size_t i = 0; i < 16u && i < channels->size(); ++i) {
                const auto& item = (*channels)[i];
                if (item.is_number_integer() && item.get<int>() >= 0 &&
                    item.get<int>() <= 16)
                    working_.soundFontChannels[i] =
                        static_cast<uint8_t>(item.get<int>());
            }
        }
        ReadNum(*it, "max_voices", working_.maxVoices, 1u, 0x7fffffffu);
        ReadNum(*it, "voice_memory_budget_mb", working_.voiceMemoryBudgetMB,
                0u, 65536u);
        ReadNum(*it, "render_threads", working_.renderThreads, 0u, 64u);
        ReadNum(*it, "shards", working_.shards, 0u, 32u);
        ReadNum(*it, "master_volume", working_.masterVolume, 0.0f, 4.0f);
        ReadNum(*it, "velocity_curve", working_.velocityCurve, 0.1f, 10.0f);
        ReadNum(*it, "velocity_floor", working_.velocityFloor, 0.0f, 0.99f);
        uint32_t vib = working_.velocityIgnoreBelow;
        ReadNum(*it, "velocity_ignore_below", vib, 0u, 127u);
        working_.velocityIgnoreBelow = vib;
    }
    if (auto it = root.find("events"); it != root.end() && it->is_object()) {
        if (auto collapse = it->find("cc_collapse"); collapse != it->end() &&
            collapse->is_boolean()) {
            working_.ccCollapse = collapse->get<bool>();
        }
        if (auto bend = it->find("bend_collapse"); bend != it->end() &&
            bend->is_boolean()) {
            working_.bendCollapse = bend->get<bool>();
        }
        ReadNum(*it, "min_note_ms", working_.minNoteMs, 0u, 200u);
        if (auto fast = it->find("fast_producer"); fast != it->end() &&
            fast->is_boolean()) {
            working_.fastProducer = fast->get<bool>();
        }
        if (auto merge = it->find("note_merge"); merge != it->end() &&
            merge->is_boolean()) {
            working_.noteMerge = merge->get<bool>();
        }
        if (auto nested = it->find("nested_note_off"); nested != it->end() &&
            nested->is_boolean()) {
            working_.nestedNoteOff = nested->get<bool>();
        }
        ReadNum(*it, "ring_capacity", working_.eventRingCapacity, 4096u, UINT32_MAX);
        ReadNum(*it, "high_priority_velocity", working_.highPriorityVelocity, 1u, 127u);
        ReadNum(*it, "shed_start_percent", working_.shedStartPercent, 1u, 99u);
        ReadNum(*it, "max_events_per_block", working_.maxEventsPerBlock, 1u, UINT32_MAX);
        ReadOverflowMode(*it, "overflow_mode", working_.overflowMode);
    }
    if (auto it = root.find("quality"); it != root.end() && it->is_object()) {
        ReadBool(*it, "correctness_mode", working_.correctnessMode);
        ReadBool(*it, "decimation", working_.decimation);
        ReadBool(*it, "half_rate", working_.halfRate);
        ReadBool(*it, "decimation_by_level", working_.decimationByLevel);
        ReadBool(*it, "fast_chunk_math", working_.fastChunkMath);
        ReadNum(*it, "decimation_cull_blocks", working_.decimationCullBlocks,
                0u, 250u);
    }
    if (auto it = root.find("limiter"); it != root.end() && it->is_object()) {
        ReadBool(*it, "enabled", working_.limiterEnabled);
        ReadLimiterAlgorithm(*it, "algorithm", working_.limiterAlgorithm);
        ReadNum(*it, "threshold", working_.limiterThreshold, 0.1f, 1.0f);
        ReadNum(*it, "lookahead_ms", working_.limiterLookaheadMs, 0.0f, 20.0f);
        ReadNum(*it, "attack_ms", working_.limiterAttackMs, 0.01f, 100.0f);
        ReadNum(*it, "release_ms", working_.limiterReleaseMs, 1.0f, 5000.0f);
    }
    if (auto it = root.find("channel_limiter"); it != root.end() && it->is_object()) {
        ReadBool(*it, "enabled", working_.channelLimiterEnabled);
        ReadNum(*it, "threshold", working_.channelLimiterThreshold,
                0.0316227766f, 1.0f);
        ReadNum(*it, "release_ms", working_.channelLimiterReleaseMs,
                20.0f, 1000.0f);
    }
    if (auto it = root.find("stage"); it != root.end() && it->is_object()) {
        ReadBool(*it, "enabled", working_.stageEnabled);
        if (auto m = it->find("mode"); m != it->end() && m->is_string())
            working_.stageMode = m->get<std::string>() == "speakers" ? 1u : 0u;
        if (auto sp = it->find("speakers"); sp != it->end() && sp->is_object()) {
            ReadBool(*sp, "directivity", working_.stageSpeakerDirectivity);
            static const char* const kSide[2] = {"left", "right"};
            for (int side = 0; side < 2; ++side)
                if (auto p = sp->find(kSide[side]); p != sp->end() && p->is_object()) {
                    ReadNum(*p, "x", working_.stageSpeaker[side * 3], -50.0f, 250.0f);
                    ReadNum(*p, "y", working_.stageSpeaker[side * 3 + 1], -50.0f, 250.0f);
                    ReadNum(*p, "z", working_.stageSpeaker[side * 3 + 2], 0.0f, 100.0f);
                }
            ReadNum(*sp, "level_db", working_.stageSpeaker[6], -24.0f, 12.0f);
            ReadNum(*sp, "send", working_.stageSpeaker[7], 0.0f, 100.0f);
        }
        ReadBool(*it, "keep_reverb", working_.stageKeepReverb);
        ReadNum(*it, "rays", working_.stageRays, 8000u, 400000u);
        ReadNum(*it, "tail_trim", working_.stageTailTrim, 0.0f, 4.0f);
        ReadBool(*it, "air_absorption", working_.stageAir);
        ReadBool(*it, "ear_model", working_.stageEar);
        if (auto r = it->find("room"); r != it->end() && r->is_object()) {
            ReadNum(*r, "width", working_.stageRoom[0], 1.0f, 200.0f);
            ReadNum(*r, "depth", working_.stageRoom[1], 1.0f, 200.0f);
            ReadNum(*r, "height", working_.stageRoom[2], 1.0f, 100.0f);
            if (auto sf = r->find("surfaces"); sf != r->end() && sf->is_array() && sf->size() == 6) {
                for (size_t i = 0; i < 6; ++i)
                    if ((*sf)[i].is_number_integer() && (*sf)[i].get<int>() >= 0 && (*sf)[i].get<int>() < 12)
                        working_.stageSurface[i] = static_cast<uint8_t>((*sf)[i].get<int>());
            }
        }
        if (auto l = it->find("listener"); l != it->end() && l->is_object()) {
            ReadNum(*l, "x", working_.stageListener[0], -50.0f, 250.0f);
            ReadNum(*l, "y", working_.stageListener[1], -50.0f, 250.0f);
            ReadNum(*l, "z", working_.stageListener[2], 0.0f, 100.0f);
            ReadNum(*l, "yaw", working_.stageYaw, -360.0f, 360.0f);
        }
        if (auto ch = it->find("channels"); ch != it->end() && ch->is_array()) {
            for (size_t i = 0; i < ch->size() && i < 16; ++i) {
                if (!(*ch)[i].is_object()) continue;
                ReadNum((*ch)[i], "x", working_.stageChannel[i][0], -50.0f, 250.0f);
                ReadNum((*ch)[i], "y", working_.stageChannel[i][1], -50.0f, 250.0f);
                ReadNum((*ch)[i], "z", working_.stageChannel[i][2], 0.0f, 100.0f);
                ReadBool((*ch)[i], "on", working_.stageChannelOn[i]);
                ReadNum((*ch)[i], "width", working_.stageChannelMix[i][0], 0.0f, 100.0f);
                ReadNum((*ch)[i], "level_db", working_.stageChannelMix[i][1], -24.0f, 12.0f);
                ReadNum((*ch)[i], "send", working_.stageChannelMix[i][2], 0.0f, 100.0f);
            }
        }
        if (auto me = it->find("mesh"); me != it->end() && me->is_object()) {
            if (auto p = me->find("path"); p != me->end() && p->is_string()) working_.stageMeshPath = p->get<std::string>();
            ReadBool(*me, "up_y", working_.stageMeshUpY);
            ReadNum(*me, "scale", working_.stageMeshScale, 0.001f, 1000.0f);
            if (auto mt = me->find("materials"); mt != me->end() && mt->is_array())
                for (size_t i = 0; i < mt->size() && i < 24; ++i)
                    if ((*mt)[i].is_number_integer()) {
                        const int m = (*mt)[i].get<int>();
                        working_.stageMeshMaterial[i] = static_cast<uint8_t>(m >= 0 && m < 12 ? m : 255);
                    }
        }
        if (auto fu = it->find("furniture"); fu != it->end() && fu->is_array()) {
            working_.stageFurniture.clear();
            for (const auto& f : *fu) {
                if (!f.is_object() || working_.stageFurniture.size() >= 32) continue;
                StageFurnitureValue v;
                uint32_t kind = 99;
                ReadNum(f, "kind", kind, 0u, 12u);
                if (kind > 12u) continue;
                v.kind = static_cast<uint8_t>(kind);
                ReadNum(f, "x", v.x, -50.0f, 250.0f);
                ReadNum(f, "y", v.y, -50.0f, 250.0f);
                ReadBool(f, "rotated", v.rotated);
                working_.stageFurniture.push_back(v);
            }
        }
    }
    if (auto it = root.find("reverb"); it != root.end() && it->is_object()) {
        ReadBool(*it, "enabled", working_.enableReverb);
        ReadNum(*it, "mix", working_.reverbMix, 0.0f, 1.0f);
        ReadNum(*it, "room_size", working_.reverbRoomSize, 0.0f, 1.0f);
        ReadNum(*it, "decay", working_.reverbDecay, 0.0f, 1.0f);
        ReadNum(*it, "damping", working_.reverbDamping, 0.0f, 1.0f);
        ReadNum(*it, "width", working_.reverbWidth, 0.0f, 1.0f);
        ReadNum(*it, "diffusion", working_.reverbDiffusion, 0.0f, 1.0f);
        ReadNum(*it, "pre_delay_ms", working_.reverbPreDelayMs, 0.0f, 200.0f);
        ReadNum(*it, "early_level", working_.reverbEarlyLevel, 0.0f, 1.5f);
        ReadNum(*it, "late_level", working_.reverbLateLevel, 0.0f, 1.5f);
        ReadNum(*it, "mod_depth", working_.reverbModDepth, 0.0f, 1.0f);
        ReadNum(*it, "mod_rate", working_.reverbModRate, 0.0f, 1.0f);
        ReadNum(*it, "low_cut_hz", working_.reverbLowCutHz, 0.0f, 2000.0f);
        ReadNum(*it, "high_cut_hz", working_.reverbHighCutHz, 1000.0f, 20000.0f);
    }
    if (auto it = root.find("note_on_collapse"); it != root.end() &&
        it->is_object()) {
        // Canonical key (matches the engine's reader).
        ReadNum(*it, "threshold", working_.noteOnCollapseThreshold, 1u, 65536u);
        ReadBool(*it, "reexcite", working_.noteOnReexcite);
    } else if (auto it2 = root.find("event_queue"); it2 != root.end() &&
               it2->is_object()) {
        // Back-compat: the pre-2026-09 configurator wrote the threshold
        // under event_queue with a flattened key, which the engine never
        // read — JSON edits silently did nothing.
        ReadNum(*it2, "note_on_collapse_threshold",
                working_.noteOnCollapseThreshold, 1u, 65536u);
    }
    if (auto it = root.find("phase_rotation"); it != root.end() && it->is_object()) {
        ReadNum(*it, "mode", working_.phaseRotationMode, 0u, 3u);
    }
    if (auto it = root.find("voices"); it != root.end() && it->is_object()) {
        ReadNum(*it, "retire_threshold", working_.voiceRetireThreshold,
                1e-8f, 0.05f);
    }
    if (auto it = root.find("voices"); it != root.end() && it->is_object()) {
        ReadNum(*it, "per_key_voice_cap", working_.perKeyVoiceCap, 0u, 256u);
        ReadBool(*it, "steal_reject", working_.stealReject);
        ReadNum(*it, "ghost_budget", working_.ghostBudget, 0u, 65536u);
        ReadBool(*it, "drop_zero_life_victims", working_.dropZeroLifeVictims);
        ReadBool(*it, "key_merge", working_.keyMerge);
        ReadBool(*it, "half_rate_tails", working_.halfRateTails);
        ReadBool(*it, "quarter_rate_tails", working_.quarterRateTails);
        ReadBool(*it, "low_rate_held", working_.lowRateHeld);
        ReadBool(*it, "low_rate_filtered", working_.lowRateFiltered);
        ReadBool(*it, "shrunk_samples", working_.shrunkSamples);
        ReadBool(*it, "steal_cut", working_.stealCut);
        ReadNum(*it, "low_rate_max_hz", working_.lowRateMaxHz, 100u, 22050u);
        ReadBool(*it, "sampled_steal", working_.sampledSteal);
        ReadBool(*it, "launch_staging", working_.launchStaging);
        ReadBool(*it, "launch_staging_auto", working_.launchStagingAuto);
        ReadNum(*it, "bulk_admission_percent", working_.bulkAdmissionPercent,
                  0u, 1000u);
        ReadNum(*it, "render_cap_percent", working_.renderCapPercent, 0u, 100u);
    }
    if (auto it = root.find("diagnostics"); it != root.end() && it->is_object()) {
        ReadBool(*it, "enabled", working_.diagnosticsEnabled);
        ReadBool(*it, "window", working_.diagnosticsWindow);
        ReadBool(*it, "debug_output", working_.diagnosticsDebugOutput);
    }
    if (auto it = root.find("midi"); it != root.end() && it->is_object()) {
        ReadBool(*it, "input_enabled", working_.midiInputEnabled);
        ReadString(*it, "input_device", working_.midiInputDevice);
    }
}

nlohmann::json ConfigDocument::ToJson() const {
    json root = rawJson_;

    root["schema_version"] = kConfigSchemaVersion;

    root["audio"]["backend"] = WideToUtf8(working_.audioBackend);
    root["audio"]["device"] = WideToUtf8(working_.audioDevice);
    root["audio"]["linux_device"] = WideToUtf8(working_.linuxDevice);
    root["audio"]["sample_rate"] = working_.sampleRate;
    root["audio"]["buffer_frames"] = working_.bufferFrames;
    root["audio"]["asio_first_channel"] = working_.asioFirstChannel;
    root["audio"]["mono_downmix"] = working_.monoDownmix;
    root["audio"]["large_blocks"] = working_.largeBlocks;
    root["audio"]["microsoft_synth"] = working_.microsoftSynth;

    root["synth"]["soundfont"] = WideToUtf8(working_.soundFontPath);
    json soundFonts = json::array();
    if (!working_.soundFontPaths.empty()) {
        for (const std::wstring& path : working_.soundFontPaths)
            soundFonts.push_back(WideToUtf8(path));
    } else if (!working_.soundFontPath.empty()) {
        soundFonts.push_back(WideToUtf8(working_.soundFontPath));
    }
    root["synth"]["soundfonts"] = std::move(soundFonts);
    json routes = json::array();
    for (const SoundFontRouteValue& route : working_.soundFontRoutes) {
        routes.push_back({
            {"soundfont", route.soundFontIndex},
            {"bank", route.targetBank},
            {"preset", route.targetPreset},
            {"source_bank", route.sourceBank},
            {"source_preset", route.sourcePreset},
            {"percussion", route.percussion}
        });
    }
    root["synth"]["soundfont_routes"] = std::move(routes);
    root["synth"]["soundfont_channels"] = working_.soundFontChannels;
    root["synth"]["max_voices"] = working_.maxVoices;
    root["synth"]["voice_memory_budget_mb"] =
        working_.voiceMemoryBudgetMB;
    root["synth"]["render_threads"] = working_.renderThreads;
    root["synth"]["shards"] = working_.shards;
    root["synth"]["master_volume"] = working_.masterVolume;
    root["synth"]["velocity_curve"] = working_.velocityCurve;
    root["synth"]["velocity_floor"] = working_.velocityFloor;
    root["synth"]["velocity_ignore_below"] = working_.velocityIgnoreBelow;

    root["events"]["overflow_mode"] = working_.overflowMode == 0 ? "priority" : "lossless";
    root["events"]["ring_capacity"] = working_.eventRingCapacity;
    root["events"]["high_priority_velocity"] = working_.highPriorityVelocity;
    root["events"]["shed_start_percent"] = working_.shedStartPercent;
    root["events"]["max_events_per_block"] = working_.maxEventsPerBlock;

    root["quality"]["correctness_mode"] = working_.correctnessMode;
    root["quality"]["decimation"] = working_.decimation;
    root["quality"]["half_rate"] = working_.halfRate;
    root["quality"]["decimation_by_level"] = working_.decimationByLevel;
    root["quality"]["fast_chunk_math"] = working_.fastChunkMath;
    root["quality"]["decimation_cull_blocks"] = working_.decimationCullBlocks;
    root["quality"]["interpolation"] = "linear";
    root["quality"]["pan_law"] = "constant-power";

    root["limiter"]["enabled"] = working_.limiterEnabled;
    root["limiter"]["algorithm"] = working_.limiterAlgorithm == 1u ? "adaptive" : "classic";
    root["limiter"]["threshold"] = working_.limiterThreshold;
    root["limiter"]["lookahead_ms"] = working_.limiterLookaheadMs;
    root["limiter"]["attack_ms"] = working_.limiterAttackMs;
    root["limiter"]["release_ms"] = working_.limiterReleaseMs;
    root["channel_limiter"]["enabled"] = working_.channelLimiterEnabled;
    root["channel_limiter"]["threshold"] = working_.channelLimiterThreshold;
    root["channel_limiter"]["release_ms"] = working_.channelLimiterReleaseMs;

    root["stage"]["enabled"] = working_.stageEnabled;
    root["stage"]["mode"] = working_.stageMode == 1u ? "speakers" : "channels";
    root["stage"]["speakers"]["directivity"] = working_.stageSpeakerDirectivity;
    for (int side = 0; side < 2; ++side) {
        auto& p = root["stage"]["speakers"][side == 0 ? "left" : "right"];
        p["x"] = working_.stageSpeaker[side * 3];
        p["y"] = working_.stageSpeaker[side * 3 + 1];
        p["z"] = working_.stageSpeaker[side * 3 + 2];
    }
    root["stage"]["speakers"]["level_db"] = working_.stageSpeaker[6];
    root["stage"]["speakers"]["send"] = working_.stageSpeaker[7];
    root["stage"]["keep_reverb"] = working_.stageKeepReverb;
    root["stage"]["rays"] = working_.stageRays;
    root["stage"]["tail_trim"] = working_.stageTailTrim;
    root["stage"]["air_absorption"] = working_.stageAir;
    root["stage"]["ear_model"] = working_.stageEar;
    for (int i = 0; i < 6; ++i) root["stage"]["room"]["surfaces"][i] = working_.stageSurface[i];
    root["stage"]["listener"]["yaw"] = working_.stageYaw;
    root["stage"]["mesh"]["path"] = working_.stageMeshPath;
    root["stage"]["mesh"]["up_y"] = working_.stageMeshUpY;
    root["stage"]["mesh"]["scale"] = working_.stageMeshScale;
    root["stage"]["mesh"]["materials"] = nlohmann::json::array();
    for (uint8_t m : working_.stageMeshMaterial) root["stage"]["mesh"]["materials"].push_back(m);
    root["stage"]["furniture"] = nlohmann::json::array();
    for (const auto& f : working_.stageFurniture)
        root["stage"]["furniture"].push_back({{"kind", f.kind}, {"x", f.x}, {"y", f.y}, {"rotated", f.rotated}});
    root["stage"]["room"]["width"] = working_.stageRoom[0];
    root["stage"]["room"]["depth"] = working_.stageRoom[1];
    root["stage"]["room"]["height"] = working_.stageRoom[2];
    root["stage"]["listener"]["x"] = working_.stageListener[0];
    root["stage"]["listener"]["y"] = working_.stageListener[1];
    root["stage"]["listener"]["z"] = working_.stageListener[2];
    for (int i = 0; i < 16; ++i) {
        root["stage"]["channels"][i]["x"] = working_.stageChannel[i][0];
        root["stage"]["channels"][i]["y"] = working_.stageChannel[i][1];
        root["stage"]["channels"][i]["z"] = working_.stageChannel[i][2];
        root["stage"]["channels"][i]["on"] = working_.stageChannelOn[i];
        root["stage"]["channels"][i]["width"] = working_.stageChannelMix[i][0];
        root["stage"]["channels"][i]["level_db"] = working_.stageChannelMix[i][1];
        root["stage"]["channels"][i]["send"] = working_.stageChannelMix[i][2];
    }

    root["reverb"]["enabled"] = working_.enableReverb;
    root["reverb"]["mix"] = working_.reverbMix;
    root["reverb"]["room_size"] = working_.reverbRoomSize;
    root["reverb"]["decay"] = working_.reverbDecay;
    root["reverb"]["damping"] = working_.reverbDamping;
    root["reverb"]["width"] = working_.reverbWidth;
    root["reverb"]["diffusion"] = working_.reverbDiffusion;
    root["reverb"]["pre_delay_ms"] = working_.reverbPreDelayMs;
    root["reverb"]["early_level"] = working_.reverbEarlyLevel;
    root["reverb"]["late_level"] = working_.reverbLateLevel;
    root["reverb"]["mod_depth"] = working_.reverbModDepth;
    root["reverb"]["mod_rate"] = working_.reverbModRate;
    root["reverb"]["low_cut_hz"] = working_.reverbLowCutHz;
    root["reverb"]["high_cut_hz"] = working_.reverbHighCutHz;


    root["phase_rotation"]["mode"] = working_.phaseRotationMode;
    root["voices"]["retire_threshold"] = working_.voiceRetireThreshold;
    root["voices"]["per_key_voice_cap"] = working_.perKeyVoiceCap;
    root["voices"]["steal_reject"] = working_.stealReject;
    root["voices"]["ghost_budget"] = working_.ghostBudget;
    root["voices"]["drop_zero_life_victims"] = working_.dropZeroLifeVictims;
    root["voices"]["key_merge"] = working_.keyMerge;
    root["voices"]["half_rate_tails"] = working_.halfRateTails;
    root["voices"]["quarter_rate_tails"] = working_.quarterRateTails;
    root["voices"]["low_rate_held"] = working_.lowRateHeld;
    root["voices"]["low_rate_filtered"] = working_.lowRateFiltered;
    root["voices"]["shrunk_samples"] = working_.shrunkSamples;
    root["voices"]["steal_cut"] = working_.stealCut;
    root["voices"]["low_rate_max_hz"] = working_.lowRateMaxHz;
    root["voices"]["sampled_steal"] = working_.sampledSteal;
    root["voices"]["launch_staging"] = working_.launchStaging;
    root["voices"]["launch_staging_auto"] = working_.launchStagingAuto;
    root["voices"]["bulk_admission_percent"] = working_.bulkAdmissionPercent;
    root["voices"]["render_cap_percent"] = working_.renderCapPercent;
    root["synth"]["thread_affinity_mode"] = working_.threadAffinityMode;
    root["synth"]["yield_to_player"] = working_.yieldToPlayer;
    root["synth"]["gpu_api"] = working_.gpuApi;
    root["synth"]["gpu_device"] = working_.gpuDevice;
    root["events"]["cc_collapse"] = working_.ccCollapse;
    root["events"]["bend_collapse"] = working_.bendCollapse;
    root["events"]["min_note_ms"] = working_.minNoteMs;
    root["events"]["fast_producer"] = working_.fastProducer;
    root["events"]["note_merge"] = working_.noteMerge;
    root["events"]["nested_note_off"] = working_.nestedNoteOff;
    root["synth"]["block_timing"] = working_.blockTiming;
    root["synth"]["tuning_edo"] = working_.tuningEdo;
    root["synth"]["unbounded_render"] = working_.unboundedRender;
    root["synth"]["large_pages"] = working_.largePages;
    root["synth"]["keep_loaded"] = working_.keepLoaded;
    root["synth"]["core"] = working_.v4Core ? "v4" : "v3";
    root["synth"]["lean_voices"] = working_.leanVoices;
    root["api"]["backend"] = working_.apiBackend;
    root["api"]["backend_dll"] = WideToUtf8(working_.apiBackendDll);
    root["api"]["allow_nested"] = working_.apiAllowNested;
    root["api"]["winmm_device"] = working_.apiWinMmDevice;
    root["note_on_collapse"]["threshold"] = working_.noteOnCollapseThreshold;
    root["note_on_collapse"]["reexcite"] = working_.noteOnReexcite;

    root["midi"]["input_enabled"] = working_.midiInputEnabled;
    root["midi"]["input_device"] = WideToUtf8(working_.midiInputDevice);

    root["diagnostics"]["enabled"] = working_.diagnosticsEnabled;
    root["diagnostics"]["window"] = working_.diagnosticsWindow;
    root["diagnostics"]["debug_output"] = working_.diagnosticsDebugOutput;

    return root;
}

bool ConfigDocument::Load(const std::wstring& path) {
    working_ = Defaults();
    defaults_ = Defaults();
    rawJson_ = json::object();
    loadedRawJson_ = rawJson_;
    parseError_.clear();
    configWarning_.clear();
    dirty_ = false;
    readOnly_ = false;
    loadedSchemaVersion_ = 0u;
    activePath_ = path;

    try {
        std::ifstream input(fs::path(path), std::ios::binary);
        if (!input) {
            configWarning_ = "unable to open config file";
            loaded_ = working_;
            return true;
        }
        input >> rawJson_;
        uint32_t version = rawJson_.value("schema_version", 0u);
        loadedSchemaVersion_ = version;
        if (version == kConfigSchemaVersion) {
            FromJson(rawJson_);
        } else if (version > kConfigSchemaVersion) {
            configWarning_ = "config schema is newer than this build";
            readOnly_ = true;
            FromJson(rawJson_);
        } else {
            configWarning_ = "unsupported or missing config schema version";
            FromJson(rawJson_);
        }
    } catch (const std::exception& e) {
        parseError_ = std::string("malformed config.json: ") + e.what();
        readOnly_ = true;
        working_ = Defaults();
    }

    loaded_ = working_;
    loadedRawJson_ = rawJson_;
    return true;
}

bool ConfigDocument::LoadDefaults() {
    const bool preserveReadOnly = readOnly_ && !activePath_.empty();
    const uint32_t previousSchemaVersion = loadedSchemaVersion_;
    working_ = Defaults();
    loaded_ = working_;
    rawJson_ = json::object();
    loadedRawJson_ = rawJson_;
    parseError_.clear();
    configWarning_.clear();
    dirty_ = false;
    readOnly_ = preserveReadOnly;
    loadedSchemaVersion_ = preserveReadOnly ? previousSchemaVersion : 0u;
    return true;
}

bool ConfigDocument::Save(const std::wstring& path) {
    if (readOnly_) return false;
    ConfigValidation v = Validate();
    if (!v.valid) return false;

    return SaveAtomic(path);
}

bool ConfigDocument::SaveAtomic(const std::wstring& path) {
    if (readOnly_) return false;
    json root = ToJson();
    if (!WriteJsonAtomic(fs::path(path), root, true, nullptr)) return false;

    loaded_ = working_;
    rawJson_ = root;
    loadedRawJson_ = root;
    dirty_ = false;
    return true;
}

bool ConfigDocument::ImportProfile(const std::wstring& path,
                                   std::string* error) {
    auto fail = [&](const std::string& message) {
        if (error) *error = message;
        return false;
    };
    if (readOnly_)
        return fail("the active configuration is read-only");

    try {
        std::error_code ec;
        const uint64_t size = fs::file_size(path, ec);
        if (ec) return fail("could not open the profile");
        if (size == 0u) return fail("the profile is empty");
        if (size > kMaxProfileBytes)
            return fail("the profile exceeds the 16 MiB safety limit");

        std::ifstream input(fs::path(path), std::ios::binary);
        if (!input) return fail("could not open the profile");
        json profile;
        input >> profile;
        if (!profile.is_object())
            return fail("the profile root must be a JSON object");
        const auto schema = profile.find("schema_version");
        if (schema == profile.end() || !schema->is_number_unsigned())
            return fail("the profile has no valid schema_version");
        const uint32_t version = schema->get<uint32_t>();
        if (version > kConfigSchemaVersion)
            return fail("the profile uses a newer unsupported schema");
        if (version != kConfigSchemaVersion)
            return fail("the profile schema is unsupported");

        ConfigDocument candidate;
        candidate.working_ = Defaults();
        candidate.defaults_ = candidate.working_;
        candidate.rawJson_ = profile;
        candidate.FromJson(profile);
        const ConfigValidation validation = candidate.Validate();
        if (!validation.valid)
            return fail("the profile contains invalid settings: " +
                        validation.warnings);

        working_ = candidate.working_;
        rawJson_ = std::move(profile);
        dirty_ = true;
        if (error) error->clear();
        return true;
    } catch (const std::exception& exception) {
        return fail(std::string("malformed profile: ") + exception.what());
    }
}

bool ConfigDocument::ExportProfile(const std::wstring& path,
                                   std::string* error) const {
    if (readOnly_) {
        if (error) *error = "the active configuration is read-only";
        return false;
    }
    const ConfigValidation validation = Validate();
    if (!validation.valid) {
        if (error)
            *error = "current settings are invalid: " + validation.warnings;
        return false;
    }
    return WriteJsonAtomic(fs::path(path), ToJson(), false, error);
}

bool ConfigValuesEqual(const ConfigValues& a, const ConfigValues& b) {
    return a.sampleRate == b.sampleRate
        && a.bufferFrames == b.bufferFrames
        && a.monoDownmix == b.monoDownmix
        && a.largeBlocks == b.largeBlocks
        && a.microsoftSynth == b.microsoftSynth
        && a.maxVoices == b.maxVoices
        && a.voiceMemoryBudgetMB == b.voiceMemoryBudgetMB
        && a.renderThreads == b.renderThreads
        && AlmostEquals(a.masterVolume, b.masterVolume)
        && AlmostEquals(a.velocityCurve, b.velocityCurve)
        && AlmostEquals(a.velocityFloor, b.velocityFloor)
        && a.velocityIgnoreBelow == b.velocityIgnoreBelow
        && a.limiterEnabled == b.limiterEnabled
        && a.limiterAlgorithm == b.limiterAlgorithm
        && AlmostEquals(a.limiterThreshold, b.limiterThreshold)
        && AlmostEquals(a.limiterLookaheadMs, b.limiterLookaheadMs)
        && AlmostEquals(a.limiterAttackMs, b.limiterAttackMs)
        && AlmostEquals(a.limiterReleaseMs, b.limiterReleaseMs)
        && a.channelLimiterEnabled == b.channelLimiterEnabled
        && AlmostEquals(a.channelLimiterThreshold, b.channelLimiterThreshold)
        && AlmostEquals(a.channelLimiterReleaseMs, b.channelLimiterReleaseMs)
        && a.enableReverb == b.enableReverb
        && AlmostEquals(a.reverbMix, b.reverbMix)
        && AlmostEquals(a.reverbRoomSize, b.reverbRoomSize)
        && AlmostEquals(a.reverbDecay, b.reverbDecay)
        && AlmostEquals(a.reverbDamping, b.reverbDamping)
        && AlmostEquals(a.reverbWidth, b.reverbWidth)
        && AlmostEquals(a.reverbDiffusion, b.reverbDiffusion)
        && AlmostEquals(a.reverbPreDelayMs, b.reverbPreDelayMs)
        && AlmostEquals(a.reverbEarlyLevel, b.reverbEarlyLevel)
        && AlmostEquals(a.reverbLateLevel, b.reverbLateLevel)
        && AlmostEquals(a.reverbModDepth, b.reverbModDepth)
        && AlmostEquals(a.reverbModRate, b.reverbModRate)
        && AlmostEquals(a.reverbLowCutHz, b.reverbLowCutHz)
        && AlmostEquals(a.reverbHighCutHz, b.reverbHighCutHz)
        && a.phaseRotationMode == b.phaseRotationMode
        && a.tuningEdo == b.tuningEdo
        && a.noteOnCollapseThreshold == b.noteOnCollapseThreshold
        && a.eventRingCapacity == b.eventRingCapacity
        && a.highPriorityVelocity == b.highPriorityVelocity
        && a.shedStartPercent == b.shedStartPercent
        && a.voiceRetireThreshold == b.voiceRetireThreshold
        && a.perKeyVoiceCap == b.perKeyVoiceCap
        && a.stealReject == b.stealReject
        && a.ghostBudget == b.ghostBudget
        && a.dropZeroLifeVictims == b.dropZeroLifeVictims
        && a.keyMerge == b.keyMerge
        && a.halfRateTails == b.halfRateTails
        && a.quarterRateTails == b.quarterRateTails
        && a.lowRateHeld == b.lowRateHeld
        && a.lowRateFiltered == b.lowRateFiltered
        && a.shrunkSamples == b.shrunkSamples
        && a.stealCut == b.stealCut
        && a.lowRateMaxHz == b.lowRateMaxHz
        && a.sampledSteal == b.sampledSteal
        && a.launchStaging == b.launchStaging
        && a.launchStagingAuto == b.launchStagingAuto
        && a.bulkAdmissionPercent == b.bulkAdmissionPercent
        && a.renderCapPercent == b.renderCapPercent
        && a.threadAffinityMode == b.threadAffinityMode
        && a.yieldToPlayer == b.yieldToPlayer
        && a.gpuApi == b.gpuApi
        && a.gpuDevice == b.gpuDevice
        && a.ccCollapse == b.ccCollapse
        && a.bendCollapse == b.bendCollapse
        && a.minNoteMs == b.minNoteMs
        && a.fastProducer == b.fastProducer
        && a.shards == b.shards
        && a.noteMerge == b.noteMerge
        && a.nestedNoteOff == b.nestedNoteOff
        && a.noteOnReexcite == b.noteOnReexcite
        && a.blockTiming == b.blockTiming
        && a.unboundedRender == b.unboundedRender
        && a.largePages == b.largePages
        && a.keepLoaded == b.keepLoaded
        && a.v4Core == b.v4Core
        && a.apiBackend == b.apiBackend
        && a.apiBackendDll == b.apiBackendDll
        && a.apiAllowNested == b.apiAllowNested
        && a.apiWinMmDevice == b.apiWinMmDevice
        && a.maxEventsPerBlock == b.maxEventsPerBlock
        && a.overflowMode == b.overflowMode
        && a.correctnessMode == b.correctnessMode
        && a.decimation == b.decimation
        && a.halfRate == b.halfRate
        && a.decimationByLevel == b.decimationByLevel
        && a.fastChunkMath == b.fastChunkMath
        && a.leanVoices == b.leanVoices
        && a.decimationCullBlocks == b.decimationCullBlocks
        && a.diagnosticsEnabled == b.diagnosticsEnabled
        && a.diagnosticsWindow == b.diagnosticsWindow
        && a.diagnosticsDebugOutput == b.diagnosticsDebugOutput
        && a.midiInputEnabled == b.midiInputEnabled
        && a.midiInputDevice == b.midiInputDevice
        && a.audioDevice == b.audioDevice
        && a.asioFirstChannel == b.asioFirstChannel
        && a.linuxDevice == b.linuxDevice
        && a.audioBackend == b.audioBackend
        && a.soundFontPath == b.soundFontPath
        && a.soundFontPaths == b.soundFontPaths
        && a.soundFontRoutes == b.soundFontRoutes
        && a.soundFontChannels == b.soundFontChannels;
}

bool ConfigDocument::IsDirty() const {
    return dirty_ || !ConfigValuesEqual(working_, loaded_);
}

void ConfigDocument::MarkDirty() {
    dirty_ = true;
}

void ConfigDocument::ClearDirty() {
    dirty_ = false;
}

void ConfigDocument::Revert() {
    working_ = loaded_;
    rawJson_ = loadedRawJson_;
    dirty_ = false;
}

ConfigValidation ConfigDocument::Validate() const {
    ConfigValidation v;
    v.valid = true;

    auto warn = [&](const char* field, const char* msg) {
        v.valid = false;
        if (!v.warnings.empty()) v.warnings += "; ";
        v.warnings += std::string(field) + ": " + msg;
    };

    if (working_.sampleRate < 8000 || working_.sampleRate > 384000)
        warn("audio.sample_rate", "must be 8000..384000");
    if (working_.bufferFrames < 1 || working_.bufferFrames > 8192)
        warn("audio.buffer_frames", "must be 1..8192");
    if (working_.maxVoices < 1 ||
        (!working_.v4Core && working_.maxVoices > 524288u * (working_.shards > 1u ? working_.shards : 1u)))
        warn("synth.max_voices", "must be 1..524288 (x shard count) with the v3 core");
    if (working_.voiceMemoryBudgetMB > 65536)
        warn("synth.voice_memory_budget_mb", "must be 0..65536");
    if (working_.renderThreads > 64)
        warn("synth.render_threads", "must be 0..64");
    if (working_.masterVolume < 0.0f || working_.masterVolume > 4.0f)
        warn("synth.master_volume", "must be 0..4");
    if (working_.velocityCurve < 0.1f || working_.velocityCurve > 10.0f)
        warn("synth.velocity_curve", "must be 0.1..10");
    if (working_.velocityFloor < 0.0f || working_.velocityFloor >= 1.0f)
        warn("synth.velocity_floor", "must be 0..0.99");
    if (working_.velocityIgnoreBelow > 127)
        warn("synth.velocity_ignore_below", "must be 0..127");
    if (working_.limiterAlgorithm > 1u)
        warn("limiter.algorithm", "must be classic or adaptive");
    if (working_.limiterThreshold < 0.1f || working_.limiterThreshold > 1.0f)
        warn("limiter.threshold", "must be 0.1..1");
    if (working_.limiterLookaheadMs < 0.0f || working_.limiterLookaheadMs > 20.0f)
        warn("limiter.lookahead_ms", "must be 0..20");
    if (working_.limiterAttackMs < 0.01f || working_.limiterAttackMs > 100.0f)
        warn("limiter.attack_ms", "must be 0.01..100");
    if (working_.limiterReleaseMs < 1.0f || working_.limiterReleaseMs > 5000.0f)
        warn("limiter.release_ms", "must be 1..5000");
    if (working_.reverbMix < 0.0f || working_.reverbMix > 1.0f)
        warn("reverb.mix", "must be 0..1");
    if (working_.reverbRoomSize < 0.0f || working_.reverbRoomSize > 1.0f)
        warn("reverb.room_size", "must be 0..1");
    if (working_.reverbDecay < 0.0f || working_.reverbDecay > 1.0f)
        warn("reverb.decay", "must be 0..1");
    if (working_.reverbDamping < 0.0f || working_.reverbDamping > 1.0f)
        warn("reverb.damping", "must be 0..1");
    if (working_.reverbWidth < 0.0f || working_.reverbWidth > 1.0f)
        warn("reverb.width", "must be 0..1");
    if (working_.reverbDiffusion < 0.0f || working_.reverbDiffusion > 1.0f)
        warn("reverb.diffusion", "must be 0..1");
    if (working_.reverbPreDelayMs < 0.0f || working_.reverbPreDelayMs > 200.0f)
        warn("reverb.pre_delay_ms", "must be 0..200");
    if (working_.reverbEarlyLevel < 0.0f || working_.reverbEarlyLevel > 1.5f)
        warn("reverb.early_level", "must be 0..1.5");
    if (working_.reverbLateLevel < 0.0f || working_.reverbLateLevel > 1.5f)
        warn("reverb.late_level", "must be 0..1.5");
    if (working_.reverbModDepth < 0.0f || working_.reverbModDepth > 1.0f)
        warn("reverb.mod_depth", "must be 0..1");
    if (working_.reverbModRate < 0.0f || working_.reverbModRate > 1.0f)
        warn("reverb.mod_rate", "must be 0..1");
    if (working_.reverbLowCutHz < 0.0f || working_.reverbLowCutHz > 2000.0f)
        warn("reverb.low_cut_hz", "must be 0..2000");
    if (working_.reverbHighCutHz < 1000.0f || working_.reverbHighCutHz > 20000.0f)
        warn("reverb.high_cut_hz", "must be 1000..20000");
    if (working_.phaseRotationMode > 4u)
        warn("phase_rotation.mode", "must be 0..4");
    if (working_.noteOnCollapseThreshold < 1u ||
        working_.noteOnCollapseThreshold > 65536u ||
        (working_.noteOnCollapseThreshold & (working_.noteOnCollapseThreshold - 1u)) != 0u)
        warn("event_queue.note_on_collapse_threshold",
             "must be 1 (off) or a power of two");
    if (working_.eventRingCapacity < 4096)
        warn("events.ring_capacity", "must be >= 4096");
    if (working_.highPriorityVelocity < 1 || working_.highPriorityVelocity > 127)
        warn("events.high_priority_velocity", "must be 1..127");
    if (working_.shedStartPercent < 1 || working_.shedStartPercent >= 100)
        warn("events.shed_start_percent", "must be 1..99");
    if (working_.maxEventsPerBlock == 0)
        warn("events.max_events_per_block", "must be > 0");

    return v;
}

void ConfigValidation::AddWarning(const char* field) {
    valid = false;
    if (!warnings.empty()) warnings += "; ";
    warnings += std::string("invalid: ") + field;
}

} // namespace svms::cfg
