#ifndef SVMS_NATIVE_OFFLINE_H
#define SVMS_NATIVE_OFFLINE_H

#include "synth/StandaloneSynth.h"
#include "synth/ShardCores.h"
#if !defined(SVMS_XP_COMPAT)
#include "core/Core.h"
#endif
#include "include/svmsapi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace svms {

// Set by the bass.dll shim before it creates a session: new offline sessions use
// the BASSMIDI voice-admission rule (see StandaloneSynthConfig::stealReject).
inline std::atomic<bool> g_nativeOfflineStealReject{false};
inline std::atomic<bool> g_nativeOfflineStealAgeless{false};

// Independent caller-driven sessions for native API users. These sessions do
// not own an OS audio device and never share MIDI, SoundFont, voice, limiter,
// or render state with the process-global real-time driver.
class NativeOfflineSessions {
public:
    static constexpr uint32_t kCapacity = 16u;

    bool IsToken(SVMS_Session session) const noexcept {
        const uint32_t encoded = static_cast<uint32_t>(session);
        return (encoded & kTypeBit) != 0u &&
               (encoded & ~kTypeBit) >= 1u &&
               (encoded & ~kTypeBit) <= kCapacity;
    }

    SVMS_Result Create(const SVMS_OfflineSessionConfig* config,
                       const std::wstring& soundfont,
                       SVMS_Session* outSession) {
        if (!config || !outSession || soundfont.empty())
            return SVMS_RESULT_INVALID_ARGUMENT;
        *outSession = 0u;
        if (!ValidateConfig(*config)) return SVMS_RESULT_INVALID_ARGUMENT;

        try {
            for (uint32_t i = 0u; i < kCapacity; ++i) {
                Slot& slot = slots_[i];
                std::lock_guard<std::mutex> guard(slot.mutex);
                if (slot.token != 0u) continue;

                std::unique_ptr<State> state(new (std::nothrow) State{});
                if (!state) return SVMS_RESULT_NO_RESOURCES;
                StandaloneSynthConfig synthConfig{};
                synthConfig.soundfont = soundfont;
                synthConfig.tuningEdo = EngineConfig::Load().tuningEdo;
                synthConfig.stealReject = g_nativeOfflineStealReject.load(std::memory_order_relaxed);
                synthConfig.stealAgeless = g_nativeOfflineStealAgeless.load(std::memory_order_relaxed);
                synthConfig.sampleRate = config->sample_rate;
                synthConfig.maxVoices = config->max_voices;
                synthConfig.gpuApi = config->gpu_api;
                synthConfig.renderThreads = config->render_threads;
                synthConfig.maxBlockFrames = config->max_block_frames;
                synthConfig.masterVolume = config->master_volume;
                synthConfig.limiterEnabled = config->limiter_enabled != 0u;
                synthConfig.limiterAlgorithm = config->limiter_algorithm ==
                        SVMS_LIMITER_ADAPTIVE
                    ? LimiterAlgorithm::Adaptive : LimiterAlgorithm::Classic;
                synthConfig.limiterThreshold = config->limiter_threshold;
                synthConfig.limiterLookaheadMs = config->limiter_lookahead_ms;
                synthConfig.limiterAttackMs = config->limiter_attack_ms;
                synthConfig.limiterReleaseMs = config->limiter_release_ms;
                switch (config->render_backend) {
                case SVMS_RENDER_BACKEND_AUTO:
                    synthConfig.backend = RenderBackend::AVX512;
                    break;
                case SVMS_RENDER_BACKEND_SCALAR:
                    synthConfig.backend = RenderBackend::Scalar;
                    break;
                case SVMS_RENDER_BACKEND_SSE2:
                    synthConfig.backend = RenderBackend::SSE2;
                    break;
                case SVMS_RENDER_BACKEND_AVX2:
                    synthConfig.backend = RenderBackend::AVX2;
                    break;
                default:
                    return SVMS_RESULT_INVALID_ARGUMENT;
                }
                std::string error;
#if !defined(SVMS_XP_COMPAT)
                const EngineConfig engineConfig = EngineConfig::Load();
                // Asked for per session (or process-wide by SVMS_CORE=v4), never
                // from the user's config: sessions that pin SoundFonts to channels
                // or filter by program stay on v3.
                if (UsesV4(*config)) {
                    // The v4 core renders and a
                    // one-voice StandaloneSynth holds the SoundFonts and runs the
                    // reverb / mono / limiter chain after it.
                    synthConfig.maxVoices = 1u;
                    synthConfig.renderThreads = 1u;
                    synthConfig.gpuApi = 0u;
                    if (!state->synth.Initialize(synthConfig, error))
                        return SVMS_RESULT_INTERNAL_ERROR;
                    core::CoreConfig c;
                    c.maxVoices = config->max_voices;
                    c.maxFrames = config->max_block_frames;
                    c.sampleRate = config->sample_rate;
                    c.renderThreads = config->render_threads;
                    c.backend = config->render_backend == SVMS_RENDER_BACKEND_AUTO
                        ? RenderBackend::Auto : synthConfig.backend;
                    c.rotationMode = engineConfig.phaseRotationMode;
                    c.decimation = engineConfig.decimation;
                    c.performance = !engineConfig.correctnessMode;
                    c.keyMerge = engineConfig.keyMerge;
                    c.halfRateTails = engineConfig.halfRateTails;
                    c.quarterRateTails = engineConfig.quarterRateTails;
                    c.lowRateHeld = engineConfig.lowRateHeld;
                    c.lowRateFiltered = engineConfig.lowRateFiltered;
                    c.shrunkSamples = engineConfig.shrunkSamples;
                    c.stealCut = engineConfig.stealCut;
                    c.lowRateMaxHz = float(engineConfig.lowRateMaxHz);
                    c.tuningEdo = engineConfig.tuningEdo;
                    c.live.masterVolume = 1.0f;   // the host applies it after
                    // The v4 GPU stage is Vulkan only; Auto takes the first device.
                    c.gpu = core::kGpuStageOffered && (config->gpu_api == 1u || config->gpu_api == 3u);
                    state->v4.reset(new (std::nothrow) core::Core());
                    if (!state->v4 || !state->v4->Init(c, FontsOf(state->synth)))
                        return SVMS_RESULT_NO_RESOURCES;
                } else
#endif
                if (!state->cores.Init(state->synth, synthConfig, config->shards,
                                       config->max_block_frames, error))
                    return SVMS_RESULT_INTERNAL_ERROR;
                state->scratchLeft.resize(config->max_block_frames);
                state->scratchRight.resize(config->max_block_frames);
                state->sampleRate = config->sample_rate;
                state->maxVoices = config->max_voices;
                state->maxBlockFrames = config->max_block_frames;
                state->sessionKind = config->session_kind;

                uint32_t generation = generation_.fetch_add(
                    1u, std::memory_order_relaxed) + 1u;
                if (generation == 0u) {
                    generation = generation_.fetch_add(
                        1u, std::memory_order_relaxed) + 1u;
                }
                const uint64_t token =
                    (static_cast<uint64_t>(generation) << 32u) |
                    static_cast<uint64_t>(kTypeBit | (i + 1u));
                slot.state = std::move(state);
                slot.token = token;
                *outSession = token;
                return SVMS_RESULT_OK;
            }
        } catch (const std::bad_alloc&) {
            return SVMS_RESULT_NO_RESOURCES;
        } catch (...) {
            return SVMS_RESULT_INTERNAL_ERROR;
        }
        return SVMS_RESULT_NO_RESOURCES;
    }

    SVMS_Result Destroy(SVMS_Session session) {
        Slot* slot = FindSlot(session);
        if (!slot) return SVMS_RESULT_INVALID_ARGUMENT;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state)
            return SVMS_RESULT_INVALID_ARGUMENT;
        slot->state.reset();
        slot->token = 0u;
        return SVMS_RESULT_OK;
    }

    SVMS_Result SetSoundFonts(SVMS_Session session,
                              const std::vector<std::wstring>& paths,
                              const std::vector<std::pair<int32_t, int32_t>>*
                                  filters = nullptr) {
        Slot* slot = FindSlot(session);
        if (!slot) return SVMS_RESULT_NOT_INITIALIZED;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state)
            return SVMS_RESULT_NOT_INITIALIZED;
        if (paths.empty() || paths.size() > kMaxSoundFontStackEntries)
            return SVMS_RESULT_INVALID_ARGUMENT;
        try {
            std::string error;
            bool ok = true;
#if !defined(SVMS_XP_COMPAT)
            if (slot->state->v4) {
                // Bank/program filters are routes the v4 core does not have yet.
                if (filters) return SVMS_RESULT_UNSUPPORTED;
                if (!slot->state->synth.SetSoundFonts(paths, error))
                    return SVMS_RESULT_INTERNAL_ERROR;
                slot->state->v4->SetFonts(FontsOf(slot->state->synth));
                return SVMS_RESULT_OK;
            }
#endif
            slot->state->cores.ForEachCore(slot->state->synth,
                [&](StandaloneSynth& core) {
                    ok = core.SetSoundFonts(paths, error, filters) && ok;
                });
            return ok ? SVMS_RESULT_OK : SVMS_RESULT_INTERNAL_ERROR;
        } catch (const std::bad_alloc&) {
            return SVMS_RESULT_NO_RESOURCES;
        } catch (...) {
            return SVMS_RESULT_INTERNAL_ERROR;
        }
    }

    SVMS_Result SetChannelSoundFont(SVMS_Session session, uint32_t channel,
                                    uint32_t font) {
        Slot* slot = FindSlot(session);
        if (!slot) return SVMS_RESULT_NOT_INITIALIZED;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state)
            return SVMS_RESULT_NOT_INITIALIZED;
        if (channel >= 16u) return SVMS_RESULT_INVALID_ARGUMENT;
#if !defined(SVMS_XP_COMPAT)
        if (slot->state->v4) return SVMS_RESULT_UNSUPPORTED;
#endif
        bool ok = true;
        slot->state->cores.ForEachCore(slot->state->synth,
            [&](StandaloneSynth& core) {
                ok = core.SetChannelSoundFont(static_cast<uint8_t>(channel), font) && ok;
            });
        return ok ? SVMS_RESULT_OK : SVMS_RESULT_INVALID_ARGUMENT;
    }

    SVMS_Result Reset(SVMS_Session session) {
        Slot* slot = FindSlot(session);
        if (!slot) return SVMS_RESULT_NOT_INITIALIZED;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state)
            return SVMS_RESULT_NOT_INITIALIZED;
        slot->state->cores.ForEachCore(slot->state->synth,
            [&](StandaloneSynth& core) { core.ResetAll(slot->state->outputFrame); });
#if !defined(SVMS_XP_COMPAT)
        if (slot->state->v4) slot->state->synth.ResetAll(slot->state->outputFrame);   // reverb, limiter
#endif
        slot->state->resetPending = true;   // the v4 core resets at the next block's start
        return SVMS_RESULT_OK;
    }

    SVMS_Result Render(SVMS_Session session,
                       const SVMS_OfflineEvent* events,
                       uint32_t eventCount, float* outputLeft,
                       float* outputRight, uint32_t frameCount) {
        Slot* slot = FindSlot(session);
        if (!slot) return SVMS_RESULT_NOT_INITIALIZED;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state)
            return SVMS_RESULT_NOT_INITIALIZED;
        State& state = *slot->state;
        if ((!events && eventCount != 0u) ||
            frameCount > state.maxBlockFrames ||
            (state.sessionKind == SVMS_SESSION_OFFLINE_RENDER && frameCount &&
             (!outputLeft || !outputRight)))
            return SVMS_RESULT_INVALID_ARGUMENT;

        uint32_t priorOffset = 0u;
        for (uint32_t i = 0u; i < eventCount; ++i) {
            if (events[i].reserved[0] != 0u || events[i].reserved[1] != 0u ||
                events[i].frame_offset > frameCount ||
                (i != 0u && events[i].frame_offset < priorOffset))
                return SVMS_RESULT_INVALID_ARGUMENT;
            priorOffset = events[i].frame_offset;
        }

        float* const outL = outputLeft ? outputLeft
                                       : state.scratchLeft.data();
        float* const outR = outputRight ? outputRight
                                        : state.scratchRight.data();
        // Convert the caller's packed messages to RenderEvents and hand the
        // WHOLE block to the production RenderBlock machinery: events
        // dispatch at their exact frames inside the whole-voice
        // renderer with the worker pool. (The previous per-event
        // Dispatch+span loop re-entered RenderBlock once per event — at
        // Black MIDI event densities that is a RenderBlock call every few
        // frames and rendered at a fraction of realtime.)
        state.renderEvents.clear();
        state.renderEvents.reserve(eventCount);
        uint32_t applied = 0u;
        for (uint32_t i = 0u; i < eventCount; ++i) {
            const uint32_t message = events[i].packed_message;
            const uint8_t status = static_cast<uint8_t>(message & 0xffu);
            RenderEventType type;
            switch (status & 0xf0u) {
            case 0x90u:
                type = (message & 0xff0000u) != 0u
                    ? RenderEventType::NoteOn : RenderEventType::NoteOff;
                break;
            case 0x80u: type = RenderEventType::NoteOff; break;
            case 0xb0u: type = RenderEventType::ControlChange; break;
            case 0xc0u: type = RenderEventType::ProgramChange; break;
            case 0xd0u: type = RenderEventType::ChannelPressure; break;
            case 0xe0u: type = RenderEventType::PitchBend; break;
            default: continue;  // system/per-note: no standalone mapping
            }
            RenderEvent ev{};
            ev.type = type;
            ev.channel = status & 0x0fu;
            ev.data1 = static_cast<uint8_t>((message >> 8u) & (((status & 0xe0u) == 0x80u) ? 0xffu : 0x7fu));
            ev.data2 = static_cast<uint8_t>((message >> 16u) & 0x7fu);
            ev.frameOffset = events[i].frame_offset;
            // Monotonic across calls so later-call control fences dominate
            // earlier-call note-ons, exactly like the realtime scheduler.
            ev.ingressSequence = state.submittedEvents + applied;
            if (ev.frameOffset < frameCount) {
                state.renderEvents.push_back(ev);
                ++applied;
            } else {
                // Event at the block's end: outside tested RenderBlock
                // dispatch territory. Apply it directly after the block,
                // preserving the previous call's dispatch order.
                state.pendingTailEvents.push_back(ev);
            }
        }
#if !defined(SVMS_XP_COMPAT)
        if (state.v4) {
            // Events parked at the previous block's end, then a pending reset,
            // come first at offset 0; the caller's events follow in order.
            std::vector<RenderEvent> head;
            if (state.resetPending) {
                RenderEvent reset{};
                reset.type = RenderEventType::Reset;
                head.push_back(reset);
                state.resetPending = false;
            }
            for (RenderEvent ev : state.pendingTailEvents) {
                ev.frameOffset = 0u;
                head.push_back(ev);
            }
            state.pendingTailEvents.clear();
            state.renderEvents.insert(state.renderEvents.begin(), head.begin(), head.end());
            if (frameCount) {
                state.v4->Render(state.renderEvents.data(),
                                 static_cast<uint32_t>(state.renderEvents.size()),
                                 outL, outR, frameCount);
                state.synth.PostProcess(outL, outR, frameCount);
            }
        } else
#endif
        if (state.cores.Active()) {
            state.cores.RenderEvents(
                state.synth, state.renderEvents.data(),
                static_cast<uint32_t>(state.renderEvents.size()),
                outL, outR, frameCount, state.outputFrame);
        } else {
            state.synth.RenderWithEvents(
                state.renderEvents.data(),
                static_cast<uint32_t>(state.renderEvents.size()),
                outL, outR, frameCount, state.outputFrame);
        }
        if (!state.v4 && !state.pendingTailEvents.empty()) {
            for (uint32_t core = 0u; core < state.cores.Count(); ++core) {
                StandaloneSynth& synth = state.cores.At(state.synth, core);
                synth.SetCursor(state.outputFrame + frameCount);
                for (const RenderEvent& ev : state.pendingTailEvents)
                    if (state.cores.Wants(core, ev)) synth.ApplyRenderEvent(ev);
            }
            state.pendingTailEvents.clear();
        }
        state.outputFrame += frameCount;
        state.renderedFrames += frameCount;
        state.submittedEvents += eventCount;
        return SVMS_RESULT_OK;
    }

    bool GetChannelVoices(SVMS_Session session, uint32_t (&out)[16]) {
        Slot* slot = FindSlot(session);
        if (!slot) return false;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state) return false;
#if !defined(SVMS_XP_COMPAT)
        if (slot->state->v4) return false;   // the v4 core keeps no per-channel count
#endif
        std::fill(std::begin(out), std::end(out), 0u);
        slot->state->cores.ForEachCore(slot->state->synth,
            [&](StandaloneSynth& core) {
                uint32_t part[16];
                core.ChannelVoices(part);
                for (uint32_t c = 0u; c < 16u; ++c) out[c] += part[c];
            });
        return true;
    }

    SVMS_Result GetTelemetry(SVMS_Session session,
                             SVMS_OfflineTelemetry* telemetry) {
        Slot* slot = FindSlot(session);
        if (!slot) return SVMS_RESULT_NOT_INITIALIZED;
        if (!telemetry || telemetry->struct_size < 16u ||
            telemetry->struct_version != SVMS_STRUCT_VERSION_1)
            return SVMS_RESULT_INVALID_ARGUMENT;
        std::lock_guard<std::mutex> guard(slot->mutex);
        if (slot->token != session || !slot->state)
            return SVMS_RESULT_NOT_INITIALIZED;
        const uint32_t callerSize = telemetry->struct_size;
        const State& state = *slot->state;
        SVMS_OfflineTelemetry result{};
        result.struct_size = sizeof(result);
        result.struct_version = SVMS_STRUCT_VERSION_1;
        result.output_frame = state.outputFrame;
        result.rendered_frames = state.renderedFrames;
        result.submitted_events = state.submittedEvents;
        result.active_voices = static_cast<uint32_t>(state.cores.Sum(
            state.synth, [](const StandaloneSynth& c) { return c.Active(); }));
        result.free_voices = static_cast<uint32_t>(state.cores.Sum(
            state.synth, [](const StandaloneSynth& c) { return c.Free(); }));
        result.voice_steals = static_cast<uint32_t>(state.cores.Sum(
            state.synth, [](const StandaloneSynth& c) { return c.Steals(); }));
#if !defined(SVMS_XP_COMPAT)
        if (state.v4) {
            const core::CoreStats st = state.v4->Stats();
            result.active_voices = st.active;
            result.free_voices = 0u;
            result.voice_steals = static_cast<uint32_t>((std::min<uint64_t>)(st.steals, UINT32_MAX));
        }
#endif
        result.sample_rate = state.sampleRate;
        result.max_block_frames = state.maxBlockFrames;
        result.session_kind = state.sessionKind;
        result.render_paths = state.synth.GetRenderPaths();
        const auto& profile = state.synth.dispatchProfile;
        result.dispatch_note_ons = static_cast<uint32_t>(
            (std::min<uint64_t>)(profile.noteOnCalls, UINT32_MAX));
        result.dispatch_note_on_cycles = profile.noteOnTotal;
        result.dispatch_note_off_cycles = profile.noteOffTotal;
        result.dispatch_resolve_cycles = profile.resolve;
        result.dispatch_alloc_cycles = profile.alloc;
        result.dispatch_configure_cycles = profile.configure;
        result.dispatch_control_cycles = profile.controlTotal;
        result.dispatch_coalesced = state.synth.CoalescedNoteOns();
        result.render_cycles = state.synth.RenderCycles();
        result.wv_plan_cycles = state.synth.WvPlanCycles();
        result.wv_job_cycles = state.synth.WvJobCycles();
        result.wv_post_cycles = state.synth.WvPostCycles();
        result.wv_seg_calls = state.synth.WvSegCalls();
        result.wv_seg_cycles = state.synth.WvSegCycles();
        result.wv_seg_kernel_ok = state.synth.WvSegKernelOk();
        result.wv_seg_fallback = state.synth.WvSegFallback();
        result.wv_seg_kernel_frames = state.synth.WvSegKernelFrames();
        result.wv_seg_fallback_frames = state.synth.WvSegFallbackFrames();
        std::memcpy(telemetry, &result,
                    (std::min)(callerSize,
                               static_cast<uint32_t>(sizeof(result))));
        return SVMS_RESULT_OK;
    }

private:
    static constexpr uint32_t kTypeBit = 0x80000000u;

    struct State {
        StandaloneSynth synth;
        ShardCores cores;
#if !defined(SVMS_XP_COMPAT)
        std::unique_ptr<core::Core> v4;   // set when synth.core is v4
#endif
        bool resetPending = false;
        std::vector<float> scratchLeft;
        std::vector<float> scratchRight;
        std::vector<RenderEvent> renderEvents;
        std::vector<RenderEvent> pendingTailEvents;
        uint64_t outputFrame = 0u;
        uint64_t renderedFrames = 0u;
        uint64_t submittedEvents = 0u;
        uint32_t sampleRate = 0u;
        uint32_t maxVoices = 0u;
        uint32_t maxBlockFrames = 0u;
        uint32_t sessionKind = 0u;
    };

    struct Slot {
        std::mutex mutex;
        uint64_t token = 0u;
        std::unique_ptr<State> state;
    };

#if !defined(SVMS_XP_COMPAT)
    // The host's loaded SoundFont stack, as the v4 core takes it.
    static core::CoreFonts FontsOf(const StandaloneSynth& host) {
        core::CoreFonts fonts;
        fonts.count = (std::min)(host.FontCount(), uint32_t(kMaxSoundFontStackEntries));
        for (uint32_t i = 0u; i < fonts.count; ++i) {
            fonts.data[i] = host.Font(i);
            fonts.sampleBase[i] = host.FontSampleBase(i);
        }
        fonts.samples = host.SampleData();
        fonts.hilbert = host.HilbertData();
        fonts.frames = host.SampleFrames();
        return fonts;
    }
#endif

    // The v4 core, asked for per session or process-wide by SVMS_CORE=v4.
    static bool UsesV4(const SVMS_OfflineSessionConfig& config) {
#if defined(SVMS_XP_COMPAT)
        (void)config;
        return false;
#else
        const char* coreEnv = std::getenv("SVMS_CORE");
        return (config.flags & SVMS_OFFLINE_FLAG_V4_CORE) != 0u ||
               (coreEnv && std::strcmp(coreEnv, "v4") == 0);
#endif
    }

    static bool ValidateConfig(const SVMS_OfflineSessionConfig& config) {
        if (config.struct_size < sizeof(SVMS_OfflineSessionConfig) ||
            config.struct_version != SVMS_STRUCT_VERSION_1 ||
            (config.session_kind != SVMS_SESSION_OFFLINE_RENDER &&
             config.session_kind != SVMS_SESSION_SILENT_ANALYSIS) ||
            (config.flags & ~SVMS_OFFLINE_FLAG_V4_CORE) != 0u || config.sample_rate < 8000u ||
            config.sample_rate > 384000u || config.max_voices == 0u ||
            // v3 splits its pool across shards; v4 has no ceiling but the caller's.
            (!UsesV4(config) &&
             uint64_t(config.max_voices) > uint64_t(kMaxPolyphony) * (std::max)(1u, config.shards)) ||
            config.render_threads > 64u || config.shards > 64u ||
            config.max_block_frames < 16u ||
            config.max_block_frames > 1048576u ||
            config.render_backend > SVMS_RENDER_BACKEND_AVX2 ||
            config.limiter_enabled > 1u ||
            config.limiter_algorithm > SVMS_LIMITER_ADAPTIVE ||
            !std::isfinite(config.master_volume) ||
            config.master_volume < 0.0f || config.master_volume > 4.0f ||
            !std::isfinite(config.limiter_threshold) ||
            config.limiter_threshold < 0.1f ||
            config.limiter_threshold > 1.0f ||
            !std::isfinite(config.limiter_lookahead_ms) ||
            config.limiter_lookahead_ms < 0.0f ||
            config.limiter_lookahead_ms > 20.0f ||
            !std::isfinite(config.limiter_attack_ms) ||
            config.limiter_attack_ms < 0.01f ||
            config.limiter_attack_ms > 100.0f ||
            !std::isfinite(config.limiter_release_ms) ||
            config.limiter_release_ms < 1.0f ||
            config.limiter_release_ms > 5000.0f)
            return false;
        for (uint32_t value : config.reserved)
            if (value != 0u) return false;
        return true;
    }

    Slot* FindSlot(SVMS_Session session) {
        if (!IsToken(session)) return nullptr;
        const uint32_t index =
            (static_cast<uint32_t>(session) & ~kTypeBit) - 1u;
        return &slots_[index];
    }

    std::array<Slot, kCapacity> slots_{};
    std::atomic<uint32_t> generation_{1u};
};

} // namespace svms

#endif
