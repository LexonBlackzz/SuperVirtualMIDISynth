// Native SVMS API: SVMS_GetInterface and its session functions.

#include "driver/DriverInternal.h"
#include "driver/LiveParamsConvert.h"
#include "driver/DriverSettings.h"
#include "frontends/NativeOffline.h"


extern "C" {

// â”€â”€ Native SVMS API â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static constexpr uint32_t kNativeSessionCapacity = 64u;
static std::atomic<uint64_t> g_nativeSessions[kNativeSessionCapacity]{};
static std::atomic<uint64_t>
    g_nativeSessionCancellation[kNativeSessionCapacity]{};
static std::atomic<uint32_t> g_nativeSessionGeneration{1u};
static svms::NativeOfflineSessions g_nativeOfflineSessions;

static bool NativeSessionIsValid(SVMS_Session session) {
    if (session == svms::kEngineHostSession) return g_driver != nullptr;
    const uint32_t encodedIndex = static_cast<uint32_t>(session);
    if (encodedIndex == 0u || encodedIndex > kNativeSessionCapacity)
        return false;
    return g_nativeSessions[encodedIndex - 1u].load(
        std::memory_order_acquire) == session;
}

static std::atomic<uint64_t>* NativeSessionCancellation(
    SVMS_Session session) {
    const uint32_t encodedIndex = static_cast<uint32_t>(session);
    if (encodedIndex == 0u || encodedIndex > kNativeSessionCapacity ||
        g_nativeSessions[encodedIndex - 1u].load(std::memory_order_acquire) !=
            session)
        return nullptr;
    return &g_nativeSessionCancellation[encodedIndex - 1u];
}

static SVMS_Result SVMS_CALL NativeCreateSession(
    const SVMS_SessionConfig* config, SVMS_Session* outSession) {
    SVMS_ENGINE_ENTER_WAIT();
    if (!outSession) return SVMS_RESULT_INVALID_ARGUMENT;
    *outSession = 0u;
    if (config) {
        if (config->struct_size < 16u ||
            config->struct_version != SVMS_STRUCT_VERSION_1 ||
            config->flags != 0u)
            return SVMS_RESULT_INVALID_ARGUMENT;
    }

    // Reserve engine ownership before initialization so another frontend
    // cannot shut the shared runtime down between StartAudio and slot publish.
    g_nativeOwners.fetch_add(1u, std::memory_order_acq_rel);
    if (!EnsureDriverInitialized()) {
        g_nativeOwners.fetch_sub(1u, std::memory_order_acq_rel);
        return SVMS_RESULT_INTERNAL_ERROR;
    }

    uint32_t generation = g_nativeSessionGeneration.fetch_add(
        1u, std::memory_order_relaxed) + 1u;
    if (generation == 0u)
        generation = g_nativeSessionGeneration.fetch_add(
            1u, std::memory_order_relaxed) + 1u;
    for (uint32_t i = 0u; i < kNativeSessionCapacity; ++i) {
        const uint64_t token = (static_cast<uint64_t>(generation) << 32u) |
                               static_cast<uint64_t>(i + 1u);
        uint64_t empty = 0u;
        if (g_nativeSessions[i].compare_exchange_strong(
                empty, token, std::memory_order_release,
                std::memory_order_relaxed)) {
            *outSession = token;
            return SVMS_RESULT_OK;
        }
    }
    g_nativeOwners.fetch_sub(1u, std::memory_order_acq_rel);
    MaybeShutdownDriver();
    return SVMS_RESULT_NO_RESOURCES;
}

SVMS_Result SVMS_CALL NativeDestroySession(SVMS_Session session) {
    SVMS_ENGINE_ENTER_WAIT();
    if (g_nativeOfflineSessions.IsToken(session))
        return g_nativeOfflineSessions.Destroy(session);
    const uint32_t encodedIndex = static_cast<uint32_t>(session);
    if (encodedIndex == 0u || encodedIndex > kNativeSessionCapacity)
        return SVMS_RESULT_INVALID_ARGUMENT;
    if (g_nativeSessions[encodedIndex - 1u].load(std::memory_order_acquire) !=
        session)
        return SVMS_RESULT_INVALID_ARGUMENT;
    g_nativeSessionCancellation[encodedIndex - 1u].store(
        session, std::memory_order_release);
    if (g_driver) g_driver->WakeBlockedProducers();
    uint64_t expected = session;
    if (!g_nativeSessions[encodedIndex - 1u].compare_exchange_strong(
            expected, 0u, std::memory_order_acq_rel,
            std::memory_order_acquire))
        return SVMS_RESULT_INVALID_ARGUMENT;
    g_nativeOwners.fetch_sub(1u, std::memory_order_acq_rel);
    MaybeShutdownDriver();
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeSendShort(SVMS_Session session,
                                              uint32_t message) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    LARGE_INTEGER timestamp{};
    QueryPerformanceCounter(&timestamp);
    return g_driver->SubmitShortMsgAtQpcCancellable(
               message, static_cast<uint64_t>(timestamp.QuadPart),
               cancellation, session)
        ? SVMS_RESULT_OK : SVMS_RESULT_CANCELLED;
}

static SVMS_Result SVMS_CALL NativeSendShortAtQpc(
    SVMS_Session session, uint32_t message, uint64_t timestampQpc) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (timestampQpc == 0u) {
        LARGE_INTEGER timestamp{};
        QueryPerformanceCounter(&timestamp);
        timestampQpc = static_cast<uint64_t>(timestamp.QuadPart);
    }
    return g_driver->SubmitShortMsgAtQpcCancellable(
               message, timestampQpc, cancellation, session)
        ? SVMS_RESULT_OK : SVMS_RESULT_CANCELLED;
}

static SVMS_Result SVMS_CALL NativeSendShortBatch(
    SVMS_Session session, const SVMS_ShortEvent* events,
    uint32_t eventCount) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!events && eventCount != 0u) return SVMS_RESULT_INVALID_ARGUMENT;
    // OR-accumulated without an early exit, so the check vectorizes.
    uint32_t reservedBits = 0u;
    for (uint32_t i = 0u; i < eventCount; ++i) reservedBits |= events[i].reserved;
    if (reservedBits != 0u) return SVMS_RESULT_INVALID_ARGUMENT;
    // A batch is one submission boundary. Timestamp its immediate records
    // once, just like NativeSendTimedShortBatch, rather than crossing into
    // QueryPerformanceCounter for every packed MIDI message. Explicit QPC
    // timestamps remain untouched and equal-time records retain array order.
    LARGE_INTEGER immediate{};
    if (eventCount != 0u && !QueryPerformanceCounter(&immediate))
        return SVMS_RESULT_INTERNAL_ERROR;
    const uint64_t immediateQpc = static_cast<uint64_t>(immediate.QuadPart);
    return g_driver->SubmitShortBatchAtQpcCancellable(
               events, eventCount, immediateQpc, cancellation, session)
        ? SVMS_RESULT_OK : SVMS_RESULT_CANCELLED;
}

static SVMS_Result SVMS_CALL NativeSendShortBatchDirect(
    SVMS_Session session, const SVMS_ShortEvent* events,
    uint32_t eventCount) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!events && eventCount != 0u) return SVMS_RESULT_INVALID_ARGUMENT;
    for (uint32_t i = 0u; i < eventCount; ++i) {
        if (events[i].reserved != 0u) return SVMS_RESULT_INVALID_ARGUMENT;
    }
    LARGE_INTEGER immediate{};
    if (eventCount != 0u && !QueryPerformanceCounter(&immediate))
        return SVMS_RESULT_INTERNAL_ERROR;
    switch (g_driver->SubmitShortBatchDirect(
        events, eventCount, static_cast<uint64_t>(immediate.QuadPart),
        cancellation, session)) {
    case svms::Driver::DirectSubmit::Done: return SVMS_RESULT_OK;
    case svms::Driver::DirectSubmit::Cancelled: return SVMS_RESULT_CANCELLED;
    default: return SVMS_RESULT_UNSUPPORTED;
    }
}

static SVMS_Result SVMS_CALL NativeSendSystemExclusive(
    SVMS_Session session, const uint8_t* data, uint32_t size) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!data || size < 2u || data[0] != 0xf0u || data[size - 1u] != 0xf7u)
        return SVMS_RESULT_INVALID_ARGUMENT;
    return g_driver->SubmitSystemExclusiveCancellable(
               data, size, cancellation, session)
        ? SVMS_RESULT_OK : SVMS_RESULT_CANCELLED;
}

static SVMS_Result SVMS_CALL NativeSendMidiStream(
    SVMS_Session session, const uint8_t* data, uint32_t size) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!data && size != 0u) return SVMS_RESULT_INVALID_ARGUMENT;
    return g_driver->SubmitMidiStreamCancellable(
               data, size, cancellation, session)
        ? SVMS_RESULT_OK : SVMS_RESULT_CANCELLED;
}

static SVMS_Result SVMS_CALL NativeReset(SVMS_Session session) {
    if (g_nativeOfflineSessions.IsToken(session))
        return g_nativeOfflineSessions.Reset(session);
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    g_driver->ResetAllVoices();
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeGetTelemetry(
    SVMS_Session session, SVMS_TelemetryV1* telemetry) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!telemetry || telemetry->struct_size < sizeof(SVMS_TelemetryV1) ||
        telemetry->struct_version != SVMS_STRUCT_VERSION_1)
        return SVMS_RESULT_INVALID_ARGUMENT;
    svms::DriverDebugInfo debug{};
    svms::SnappyVoiceStatistics voices{};
    g_driver->CopyDebugInfo(debug);
    g_driver->CopyVoiceStatistics(voices);
    SVMS_TelemetryV1 result{};
    result.struct_size = sizeof(result);
    result.struct_version = SVMS_STRUCT_VERSION_1;
    result.callback_count = debug.callbackCount;
    result.submitted_events = debug.submitted;
    result.accepted_events = debug.accepted;
    result.dispatched_events = debug.dispatched;
    result.note_ons = debug.noteOns;
    result.matched_regions = debug.matchedRegions;
    result.configured_voices = debug.configuredVoices;
    result.voice_steals = voices.voiceSteals;
    result.active_voices = voices.activeVoices;
    result.free_voices = voices.freeVoices;
    result.sample_rate = g_driver->sampleRate;
    result.buffer_frames = g_driver->bufferFrames;
    result.soundfont_loaded = debug.soundFontLoaded;
    result.audio_running = debug.audioRunning;
    result.render_time_ms = g_driver->GetRenderingTimeMilliseconds();
    result.render_peak = debug.renderPeak;
    *telemetry = result;
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeSendRuntimeCommand(
    SVMS_Session session, uint32_t command, uint32_t param,
    char* result_text_utf8, uint32_t inout_text_bytes) {
#if defined(SVMS_XP_COMPAT)
    (void)session; (void)command; (void)param;
    (void)result_text_utf8; (void)inout_text_bytes;
    return SVMS_RESULT_NOT_INITIALIZED;
#else
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (inout_text_bytes != 0u && !result_text_utf8)
        return SVMS_RESULT_INVALID_ARGUMENT;
    svms::RuntimeLinkCommandV2 cmd{};
    cmd.type = command;
    cmd.param = param;
    // The text buffer is in/out: commands that take a payload (SoundFont
    // path, limiter settings) read it from cmd.resultText.
    if (inout_text_bytes != 0u) {
        strncpy_s(cmd.resultText, result_text_utf8,
                  (std::min)(static_cast<size_t>(inout_text_bytes),
                             sizeof(cmd.resultText) - 1u));
    }
    char text[svms::kRuntimeLinkCommandTextCapacity]{};
    const svms::RLResult rl = g_driver->ExecuteRuntimeCommand(cmd, text);
    if (inout_text_bytes != 0u) {
        strncpy_s(result_text_utf8, inout_text_bytes, text, _TRUNCATE);
    }
    return svms::ApiResultFromRL(rl);
#endif
}

static SVMS_Result SVMS_CALL NativeGetTelemetryV2(
    SVMS_Session session, SVMS_TelemetryV2* telemetry) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!telemetry || telemetry->struct_size < sizeof(SVMS_TelemetryV2) ||
        telemetry->struct_version != SVMS_STRUCT_VERSION_1)
        return SVMS_RESULT_INVALID_ARGUMENT;
    g_driver->CopyTelemetryCensus(telemetry);
    return SVMS_RESULT_OK;
}

#if !defined(SVMS_XP_COMPAT)
static SVMS_Result SVMS_CALL NativeGetTelemetryV3(
    SVMS_Session session, SVMS_TelemetryV3* telemetry) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!telemetry || telemetry->struct_size < sizeof(SVMS_TelemetryV3) ||
        telemetry->struct_version != SVMS_STRUCT_VERSION_1)
        return SVMS_RESULT_INVALID_ARGUMENT;
    g_driver->CopyTelemetryV3(telemetry);
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeSetLiveParams(
    SVMS_Session session, uint32_t group_mask, const SVMS_LiveParams* params) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!params || params->struct_size < sizeof(SVMS_LiveParams) ||
        params->struct_version != SVMS_STRUCT_VERSION_1 ||
        (group_mask & SVMS_LIVE_GROUP_ALL) == 0u)
        return SVMS_RESULT_INVALID_ARGUMENT;
    std::string text;
    return svms::ApiResultFromRL(g_driver->SetLiveParams(group_mask, *params, text));
}

static SVMS_Result SVMS_CALL NativeGetLiveParams(
    SVMS_Session session, SVMS_LiveParams* params) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!params || params->struct_size < sizeof(SVMS_LiveParams) ||
        params->struct_version != SVMS_STRUCT_VERSION_1)
        return SVMS_RESULT_INVALID_ARGUMENT;
    g_driver->GetLiveParams(params);
    return SVMS_RESULT_OK;
}
#endif

static SVMS_Result SVMS_CALL NativeEnableCallbackTrace(
    SVMS_Session session, uint32_t enable) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    return g_driver->EnableCallbackTrace(enable != 0u)
        ? SVMS_RESULT_OK : SVMS_RESULT_NO_RESOURCES;
}

static SVMS_Result SVMS_CALL NativeReadCallbackTrace(
    SVMS_Session session, uint64_t* inoutNextIndex,
    SVMS_CallbackTrace* records, uint32_t capacity, uint32_t* outCount) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!inoutNextIndex || !outCount || (!records && capacity != 0u))
        return SVMS_RESULT_INVALID_ARGUMENT;
    *outCount = g_driver->ReadCallbackTrace(*inoutNextIndex, records, capacity);
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeGetRuntimeClock(
    uint64_t* qpcNow, uint64_t* qpcFrequency) {
    if (!qpcNow || !qpcFrequency) return SVMS_RESULT_INVALID_ARGUMENT;
    LARGE_INTEGER now{}, frequency{};
    if (!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency))
        return SVMS_RESULT_INTERNAL_ERROR;
    *qpcNow = static_cast<uint64_t>(now.QuadPart);
    *qpcFrequency = static_cast<uint64_t>(frequency.QuadPart);
    return SVMS_RESULT_OK;
}

static uint64_t QpcTicksToMonotonicNanoseconds(uint64_t ticks,
                                               uint64_t frequency) {
    if (!frequency) return 0u;
    const uint64_t seconds = ticks / frequency;
    const uint64_t remainder = ticks % frequency;
    return seconds * 1000000000ull +
        (remainder * 1000000000ull) / frequency;
}

static uint64_t MonotonicNanosecondsToQpcTicks(uint64_t nanoseconds,
                                               uint64_t frequency) {
    if (!frequency) return 0u;
    const uint64_t seconds = nanoseconds / 1000000000ull;
    const uint64_t remainder = nanoseconds % 1000000000ull;
    return seconds * frequency + (remainder * frequency) / 1000000000ull;
}

static SVMS_Result SVMS_CALL NativeGetMonotonicClock(uint64_t* nanoseconds) {
    if (!nanoseconds) return SVMS_RESULT_INVALID_ARGUMENT;
    LARGE_INTEGER now{}, frequency{};
    if (!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency))
        return SVMS_RESULT_INTERNAL_ERROR;
    *nanoseconds = QpcTicksToMonotonicNanoseconds(
        static_cast<uint64_t>(now.QuadPart),
        static_cast<uint64_t>(frequency.QuadPart));
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeSendTimedShortBatch(
    SVMS_Session session, const SVMS_TimedShortEvent* events,
    uint32_t eventCount) {
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!events && eventCount != 0u) return SVMS_RESULT_INVALID_ARGUMENT;
    for (uint32_t i = 0u; i < eventCount; ++i) {
        if (events[i].reserved != 0u ||
            events[i].timestamp_domain > SVMS_TIMESTAMP_MONOTONIC_NS ||
            (events[i].timestamp_domain == SVMS_TIMESTAMP_OUTPUT_FRAME &&
             events[i].timestamp > svms::kAbsoluteFrameTimestampMask) ||
            (events[i].timestamp_domain == SVMS_TIMESTAMP_QPC &&
             (events[i].timestamp & svms::kAbsoluteFrameTimestampTag) != 0u))
            return SVMS_RESULT_INVALID_ARGUMENT;
    }
    LARGE_INTEGER immediate{}, frequency{};
    if (!QueryPerformanceCounter(&immediate) ||
        !QueryPerformanceFrequency(&frequency))
        return SVMS_RESULT_INTERNAL_ERROR;
    const uint64_t immediateQpc = static_cast<uint64_t>(immediate.QuadPart);
    const uint64_t qpcFrequency = static_cast<uint64_t>(frequency.QuadPart);
    for (uint32_t i = 0u; i < eventCount; ++i) {
        const SVMS_TimedShortEvent& event = events[i];
        switch (event.timestamp_domain) {
        case SVMS_TIMESTAMP_IMMEDIATE:
            if (!g_driver->SubmitShortMsgAtQpcCancellable(
                    event.packed_message, immediateQpc, cancellation, session))
                return SVMS_RESULT_CANCELLED;
            break;
        case SVMS_TIMESTAMP_OUTPUT_FRAME:
            if (!g_driver->SubmitShortMsgAtFrameCancellable(
                    event.packed_message, event.timestamp, cancellation,
                    session))
                return SVMS_RESULT_CANCELLED;
            break;
        case SVMS_TIMESTAMP_QPC:
            if (!g_driver->SubmitShortMsgAtQpcCancellable(
                    event.packed_message, event.timestamp, cancellation,
                    session))
                return SVMS_RESULT_CANCELLED;
            break;
        case SVMS_TIMESTAMP_MONOTONIC_NS:
            if (!g_driver->SubmitShortMsgAtQpcCancellable(
                    event.packed_message,
                    MonotonicNanosecondsToQpcTicks(event.timestamp,
                                                   qpcFrequency),
                    cancellation, session))
                return SVMS_RESULT_CANCELLED;
            break;
        }
    }
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeGetOutputClock(
    SVMS_Session session, uint64_t* nextOutputFrame, uint32_t* sampleRate) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!nextOutputFrame || !sampleRate) return SVMS_RESULT_INVALID_ARGUMENT;
    *nextOutputFrame = g_driver->GetNextOutputFrame();
    *sampleRate = g_driver->sampleRate;
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeSetIngressMode(
    SVMS_Session session, uint32_t ingressMode) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (ingressMode > SVMS_INGRESS_LOSSLESS)
        return SVMS_RESULT_INVALID_ARGUMENT;
    g_driver->SetIngressMode(ingressMode == SVMS_INGRESS_LOSSLESS
        ? svms::EventOverflowMode::LosslessBackpressure
        : svms::EventOverflowMode::PriorityVelocity);
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeGetQueueInfo(
    SVMS_Session session, SVMS_QueueInfo* queueInfo) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!queueInfo || queueInfo->struct_size < 16u ||
        queueInfo->struct_version != SVMS_STRUCT_VERSION_1)
        return SVMS_RESULT_INVALID_ARGUMENT;
    const uint32_t callerSize = queueInfo->struct_size;
    SVMS_QueueInfo result{};
    g_driver->CopyNativeQueueInfo(result);
    std::memcpy(queueInfo, &result,
                (std::min)(callerSize,
                           static_cast<uint32_t>(sizeof(result))));
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeLoadSoundFontUtf8(
    SVMS_Session session, const char* pathUtf8) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    SVMS_ENGINE_ENTER_OR_RETURN(SVMS_RESULT_BUSY);
    if (!g_driver) return SVMS_RESULT_NOT_INITIALIZED;
    if (!pathUtf8 || !*pathUtf8) return SVMS_RESULT_INVALID_ARGUMENT;
    const int required = MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1,
                                              nullptr, 0);
    if (required <= 1) return SVMS_RESULT_INVALID_ARGUMENT;
    std::wstring path(static_cast<size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, pathUtf8, -1, path.data(), required) ==
        0)
        return SVMS_RESULT_INVALID_ARGUMENT;
    path.resize(static_cast<size_t>(required - 1));
    return g_driver->LoadSoundFont(path.c_str()) ? SVMS_RESULT_OK
                                                 : SVMS_RESULT_INTERNAL_ERROR;
}

static SVMS_Result SVMS_CALL NativePanic(SVMS_Session session) {
    SVMS_ENGINE_ENTER_WAIT();
    return NativeReset(session);
}

static bool NativeUtf8ToWide(const char* pathUtf8, std::wstring& path) {
    if (!pathUtf8 || !*pathUtf8) return false;
    const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                              pathUtf8, -1, nullptr, 0);
    if (required <= 1) return false;
    path.assign(static_cast<size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pathUtf8, -1,
                            path.data(), required) == 0) {
        path.clear();
        return false;
    }
    path.resize(static_cast<size_t>(required - 1));
    return true;
}

SVMS_Result SVMS_CALL NativeCreateOfflineSession(
    const SVMS_OfflineSessionConfig* config, const char* soundfontPathUtf8,
    SVMS_Session* outSession) {
    std::wstring soundfont;
    if (!NativeUtf8ToWide(soundfontPathUtf8, soundfont))
        return SVMS_RESULT_INVALID_ARGUMENT;
    return g_nativeOfflineSessions.Create(config, soundfont, outSession);
}

SVMS_Result SVMS_CALL NativeRenderOffline(
    SVMS_Session session, const SVMS_OfflineEvent* events,
    uint32_t eventCount, float* outputLeft, float* outputRight,
    uint32_t frameCount) {
    return g_nativeOfflineSessions.Render(session, events, eventCount,
                                           outputLeft, outputRight,
                                           frameCount);
}

SVMS_Result SVMS_CALL NativeGetOfflineTelemetry(
    SVMS_Session session, SVMS_OfflineTelemetry* telemetry) {
    return g_nativeOfflineSessions.GetTelemetry(session, telemetry);
}

bool NativeGetOfflineChannelVoices(SVMS_Session session, uint32_t (&out)[16]) {
    return g_nativeOfflineSessions.GetChannelVoices(session, out);
}

static SVMS_Result SVMS_CALL NativeSetOfflineSoundFonts(
    SVMS_Session session, const char* const* pathsUtf8, uint32_t count) {
    if (!g_nativeOfflineSessions.IsToken(session))
        return SVMS_RESULT_INVALID_ARGUMENT;
    if (!pathsUtf8 || count == 0u || count > svms::kMaxSoundFontStackEntries)
        return SVMS_RESULT_INVALID_ARGUMENT;
    std::vector<std::wstring> paths(count);
    for (uint32_t i = 0u; i < count; ++i)
        if (!NativeUtf8ToWide(pathsUtf8[i], paths[i]))
            return SVMS_RESULT_INVALID_ARGUMENT;
    return g_nativeOfflineSessions.SetSoundFonts(session, paths);
}

static SVMS_Result SVMS_CALL NativeSetOfflineSoundFontEntries(
    SVMS_Session session, const SVMS_OfflineSoundFontEntry* entries,
    uint32_t count) {
    if (!g_nativeOfflineSessions.IsToken(session))
        return SVMS_RESULT_INVALID_ARGUMENT;
    if (!entries || count == 0u || count > svms::kMaxSoundFontStackEntries)
        return SVMS_RESULT_INVALID_ARGUMENT;
    std::vector<std::wstring> paths(count);
    std::vector<std::pair<int32_t, int32_t>> filters(count);
    for (uint32_t i = 0u; i < count; ++i) {
        if (entries[i].struct_size < sizeof(SVMS_OfflineSoundFontEntry) ||
            entries[i].struct_version != SVMS_STRUCT_VERSION_1 ||
            entries[i].bank < -1 || entries[i].bank > 128 ||
            entries[i].program < -1 || entries[i].program > 127 ||
            !NativeUtf8ToWide(entries[i].path_utf8, paths[i]))
            return SVMS_RESULT_INVALID_ARGUMENT;
        filters[i] = {entries[i].bank, entries[i].program};
    }
    return g_nativeOfflineSessions.SetSoundFonts(session, paths, &filters);
}

static SVMS_Result SVMS_CALL NativeSetOfflineChannelSoundFont(
    SVMS_Session session, uint32_t channel, uint32_t font) {
    if (!g_nativeOfflineSessions.IsToken(session))
        return SVMS_RESULT_INVALID_ARGUMENT;
    return g_nativeOfflineSessions.SetChannelSoundFont(session, channel, font);
}

static SVMS_Result NativeCopyUtf8(const std::string& value, char* buffer,
                                  uint32_t* inoutBytes) {
    if (!inoutBytes || value.size() >= UINT32_MAX)
        return SVMS_RESULT_INVALID_ARGUMENT;
    const uint32_t required = static_cast<uint32_t>(value.size() + 1u);
    const uint32_t supplied = *inoutBytes;
    *inoutBytes = required;
    if (!buffer || supplied < required) return SVMS_RESULT_BUFFER_TOO_SMALL;
    std::memcpy(buffer, value.c_str(), required);
    return SVMS_RESULT_OK;
}

static SVMS_Result SVMS_CALL NativeGetConfigJson(
    SVMS_Session session, char* bufferUtf8, uint32_t* inoutBufferBytes) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    std::string document;
    if (!svms::ReadV3ConfigJson(document)) return SVMS_RESULT_INTERNAL_ERROR;
    return NativeCopyUtf8(document, bufferUtf8, inoutBufferBytes);
}

static SVMS_Result SVMS_CALL NativePatchConfigJson(
    SVMS_Session session, const char* mergePatchUtf8,
    uint32_t mergePatchBytes) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    std::string warning;
    if (svms::PatchV3ConfigJson(mergePatchUtf8, mergePatchBytes, &warning))
        return SVMS_RESULT_OK;
    return warning.find("invalid") != std::string::npos ||
           warning.find("schema") != std::string::npos ||
           warning.find("must be") != std::string::npos
        ? SVMS_RESULT_INVALID_ARGUMENT : SVMS_RESULT_INTERNAL_ERROR;
}

static SVMS_Result SVMS_CALL NativeGetConfigPathUtf8(
    SVMS_Session session, char* bufferUtf8, uint32_t* inoutBufferBytes) {
    if (!NativeSessionIsValid(session)) return SVMS_RESULT_NOT_INITIALIZED;
    const std::wstring path = svms::GetV3ConfigPath();
    if (path.empty()) return SVMS_RESULT_INTERNAL_ERROR;
    const int bytes = WideCharToMultiByte(
        CP_UTF8, 0, path.data(), static_cast<int>(path.size()),
        nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return SVMS_RESULT_INTERNAL_ERROR;
    std::string utf8(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, path.data(),
                            static_cast<int>(path.size()), utf8.data(), bytes,
                            nullptr, nullptr) == 0)
        return SVMS_RESULT_INTERNAL_ERROR;
    return NativeCopyUtf8(utf8, bufferUtf8, inoutBufferBytes);
}

static SVMS_Result SVMS_CALL NativeCancelSessionSubmissions(
    SVMS_Session session) {
    SVMS_ENGINE_ENTER_WAIT();
    std::atomic<uint64_t>* cancellation =
        NativeSessionCancellation(session);
    if (!cancellation) return SVMS_RESULT_NOT_INITIALIZED;
    cancellation->store(session, std::memory_order_release);
    if (g_driver) g_driver->WakeBlockedProducers();
    return SVMS_RESULT_OK;
}

SVMS_Result SVMS_CALL SVMS_GetInterface(
    uint32_t requestedAbi, uint32_t callerTableSize,
    SVMS_Interface* outInterface) {
    constexpr uint32_t minimumSize = static_cast<uint32_t>(
        offsetof(SVMS_Interface, get_runtime_clock) +
        sizeof(SVMS_GetRuntimeClockFn));
    if (!outInterface || callerTableSize < minimumSize)
        return SVMS_RESULT_INVALID_ARGUMENT;
    if (requestedAbi != SVMS_ABI_VERSION_1)
        return SVMS_RESULT_UNSUPPORTED_ABI;

    SVMS_Interface table{};
    table.struct_size = sizeof(table);
    table.struct_version = SVMS_STRUCT_VERSION_1;
    table.abi_version = SVMS_ABI_VERSION_1;
    table.capabilities = SVMS_CAP_EXACT_QPC_TIMESTAMPS |
        SVMS_CAP_SHORT_EVENT_BATCH | SVMS_CAP_SYSTEM_EXCLUSIVE |
        SVMS_CAP_TELEMETRY_V1 | SVMS_CAP_KDMAPI_FACADE |
        SVMS_CAP_EXACT_MONOTONIC_NS | SVMS_CAP_EXACT_OUTPUT_FRAMES |
        SVMS_CAP_QUEUE_CONTROL | SVMS_CAP_SOUNDFONT_RELOAD |
        SVMS_CAP_MIXED_TIMESTAMP_BATCH |
        SVMS_CAP_ISOLATED_OFFLINE_SESSIONS | SVMS_CAP_CONFIG_JSON |
        SVMS_CAP_CANCELLABLE_SUBMISSION | SVMS_CAP_TELEMETRY_V2 |
        SVMS_CAP_CALLBACK_TRACE | SVMS_CAP_MIDI_STREAM |
        SVMS_CAP_DIRECT_PAGES | SVMS_CAP_OFFLINE_SOUNDFONT_STACK;
#if !defined(SVMS_XP_COMPAT)
    table.capabilities |= SVMS_CAP_RUNTIME_COMMANDS | SVMS_CAP_LIVE_PARAMS |
        SVMS_CAP_TELEMETRY_V3;
    table.get_telemetry_v3 = NativeGetTelemetryV3;
    table.set_live_params = NativeSetLiveParams;
    table.get_live_params = NativeGetLiveParams;
#endif
    table.product_major = svms::build::kProductMajor;
    table.product_minor = svms::build::kProductMinor;
    table.product_patch = svms::build::kProductPatch;
    table.build_number = svms::build::kBuildNumber;
    table.create_session = NativeCreateSession;
    table.destroy_session = NativeDestroySession;
    table.send_short = NativeSendShort;
    table.send_short_at_qpc = NativeSendShortAtQpc;
    table.send_short_batch = NativeSendShortBatch;
    table.send_system_exclusive = NativeSendSystemExclusive;
    table.reset = NativeReset;
    table.get_telemetry = NativeGetTelemetry;
    table.get_runtime_clock = NativeGetRuntimeClock;
    table.send_timed_short_batch = NativeSendTimedShortBatch;
    table.get_output_clock = NativeGetOutputClock;
    table.get_monotonic_clock = NativeGetMonotonicClock;
    table.set_ingress_mode = NativeSetIngressMode;
    table.get_queue_info = NativeGetQueueInfo;
    table.load_soundfont_utf8 = NativeLoadSoundFontUtf8;
    table.panic = NativePanic;
    table.create_offline_session = NativeCreateOfflineSession;
    table.render_offline = NativeRenderOffline;
    table.get_offline_telemetry = NativeGetOfflineTelemetry;
    table.get_config_json = NativeGetConfigJson;
    table.patch_config_json = NativePatchConfigJson;
    table.get_config_path_utf8 = NativeGetConfigPathUtf8;
    table.cancel_session_submissions = NativeCancelSessionSubmissions;
    table.send_runtime_command = NativeSendRuntimeCommand;
    table.get_telemetry_v2 = NativeGetTelemetryV2;
    table.enable_callback_trace = NativeEnableCallbackTrace;
    table.read_callback_trace = NativeReadCallbackTrace;
    table.send_midi_stream = NativeSendMidiStream;
    table.send_short_batch_direct = NativeSendShortBatchDirect;
    table.set_offline_soundfonts = NativeSetOfflineSoundFonts;
    table.set_offline_channel_soundfont = NativeSetOfflineChannelSoundFont;
    table.set_offline_soundfont_entries = NativeSetOfflineSoundFontEntries;
    std::memcpy(outInterface, &table,
                (std::min)(callerTableSize,
                           static_cast<uint32_t>(sizeof(table))));
    return SVMS_RESULT_OK;
}

} // extern "C"
