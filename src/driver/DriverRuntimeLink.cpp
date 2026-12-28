// RuntimeLink V2 command handling, telemetry and census.

#include "driver/DriverInternal.h"
#include "driver/LiveParamsConvert.h"

namespace svms {

// ── RuntimeLink command handler (runs on control thread) ────────────────
// V2 command handling.  Live parameters arrive as ONE grouped
// ApplyLiveConfig command carrying the full RuntimeLiveStateV2 payload
// and a groupMask; the handler validates the payload, writes only the
// masked groups into the seqlock mailbox (odd sequence = in-progress,
// even = published; the audio thread reads it once per block — no locks,
// no torn reads). ReloadSoundFont only queues the dedicated loader thread;
// ResetVoices routes through the SPSC ingress exactly
// like midiOutReset so the audio thread performs the release work.

#if !defined(SVMS_XP_COMPAT)
static svms::RuntimeLiveStateV2 LiveStateFromMailbox(
    const NonAtomicLiveConfigMailbox& mb, uint32_t sampleRate) {
    svms::RuntimeLiveStateV2 l{};
    l.masterVolume = mb.masterVolume;
    l.correctnessMode = mb.correctnessMode ? 1u : 0u;
    l.reverbEnabled = mb.reverbEnabled ? 1u : 0u;
    l.reverbMix = mb.reverbMix;
    l.reverbRoomSize = mb.reverbRoomSize;
    l.reverbDecay = mb.reverbDecay;
    l.reverbDamping = mb.reverbDamping;
    l.reverbWidth = mb.reverbWidth;
    l.reverbDiffusion = mb.reverbDiffusion;
    l.reverbPreDelayMs = mb.reverbPreDelayMs;
    l.reverbEarlyLevel = mb.reverbEarlyLevel;
    l.reverbLateLevel = mb.reverbLateLevel;
    l.reverbModDepth = mb.reverbModDepth;
    l.reverbModRate = mb.reverbModRate;
    l.reverbLowCutHz = mb.reverbLowCutHz;
    l.reverbHighCutHz = mb.reverbHighCutHz;
    l.limiterEnabled = mb.limiterEnabled ? 1u : 0u;
    l.limiterAlgorithm = mb.limiterAlgorithm;
    l.limiterThreshold = mb.limiterThreshold;
    l.limiterLookaheadMs = static_cast<float>(mb.limiterDelayFrames)
                         / sampleRate * 1000.0f;
    const float attackCoeff = mb.limiterAttackCoeff;
    const float releaseCoeff = mb.limiterReleaseCoeff;
    l.limiterAttackMs = attackCoeff > 0.0f
        ? -1000.0f / (sampleRate * std::log(1.0f - attackCoeff))
        : 0.01f;
    l.limiterReleaseMs = releaseCoeff > 0.0f
        ? -1000.0f / (sampleRate * std::log(1.0f - releaseCoeff))
        : 100.0f;
    return l;
}

// "key=value" lines for the live audio output commands.
static const char* AudioBackendName(AudioBackend backend) {
    return backend == AudioBackend::ASIO ? "asio" : "wasapi-shared";
}

static std::string Utf8FromWide(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

static std::wstring WideFromUtf8Text(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n - 1 : 0), L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

static bool ParseUnsigned(const std::string& text, uint32_t lo, uint32_t hi, uint32_t& out) {
    if (text.empty() || text.size() > 9) return false;
    uint32_t v = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + static_cast<uint32_t>(c - '0');
    }
    if (v < lo || v > hi) return false;
    out = v;
    return true;
}

// Applies the request's lines on top of `s`; false names the bad line.
static bool ParseAudioOutputRequest(const char* text, AudioOutputSettings& s,
                                    std::string& bad) {
    std::string all(text ? text : "");
    size_t pos = 0;
    while (pos <= all.size()) {
        size_t end = all.find('\n', pos);
        if (end == std::string::npos) end = all.size();
        std::string line = all.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) continue;
        const size_t eq = line.find('=');
        const std::string key = line.substr(0, eq);
        const std::string value = eq == std::string::npos ? std::string() : line.substr(eq + 1);
        bool ok = eq != std::string::npos;
        if (!ok) {
        } else if (key == "backend") {
            if (value == "asio") s.backend = AudioBackend::ASIO;
            else if (value == "wasapi-shared") s.backend = AudioBackend::WASAPIShared;
            else ok = false;
        } else if (key == "device") {
            s.device = WideFromUtf8Text(value);
        } else if (key == "frames") {
            ok = ParseUnsigned(value, 1u, 8192u, s.bufferFrames);
        } else if (key == "rate") {
            ok = ParseUnsigned(value, 8000u, 384000u, s.sampleRate);
        } else if (key == "first_channel") {
            ok = ParseUnsigned(value, 0u, 63u, s.asioFirstChannel);
        } else if (key == "large_blocks") {
            uint32_t on = 0u;
            ok = ParseUnsigned(value, 0u, 1u, on);
            s.largeBlocks = on != 0u;
        } else if (key == "microsoft_synth") {
            uint32_t on = 0u;
            ok = ParseUnsigned(value, 0u, 1u, on);
            s.microsoftSynth = on != 0u;
        } else {
            ok = false;
        }
        if (!ok) {
            bad = line;
            return false;
        }
    }
    return true;
}

// Settings each engine core keeps for itself (ingress gates, compiler flags,
// its own renderer and voice pool). On a sharded engine the master hands these
// to every shard too, so a live change reaches all keys, not just the master's.
// Mailbox state (master volume, correctness, phase rotation) is copied to the
// shards each block by KickShards; output-stage settings live on the master.
static bool IsPerCoreCommand(svms::RLCommandType type) {
    using RT = svms::RLCommandType;
    switch (type) {
    case RT::SetNoteOnCollapse:   case RT::SetNoteOnReexcite:
    case RT::SetPerKeyVoiceCap:   case RT::SetStealReject:
    case RT::SetThreadAffinityMode: case RT::SetFastProducer:
    case RT::SetCcCollapse:       case RT::SetBendCollapse:
    case RT::SetMinNoteLength:    case RT::SetLeanVoices:
    case RT::SetBulkAdmission:    case RT::SetDecimation:
    case RT::SetNoteMerge:        case RT::SetNestedNoteOff:
    case RT::SetHalfRate:         case RT::SetBlockTiming:
    case RT::SetGhostBudget:      case RT::SetUnboundedRender:
    case RT::SetRenderCap:
        return true;
    default:
        return false;
    }
}

svms::RLResult Driver::HandleRuntimeLinkCommand(
    const svms::RuntimeLinkCommandV2& cmd, char* resultText) {
    using RT = svms::RLCommandType;
    constexpr uint32_t kText = svms::kRuntimeLinkResultTextCapacity;
    std::lock_guard<std::mutex> commandLock(runtimeCommandMutex_);

    // Shards validate the same way; the master's result is the one reported.
    if (IsPerCoreCommand(static_cast<RT>(cmd.type))) {
        for (Driver* shard : shards_) {
            char shardText[kText] = {};
            (void)shard->HandleRuntimeLinkCommand(cmd, shardText);
        }
    }

    switch (static_cast<RT>(cmd.type)) {
    case RT::Ping:
        return svms::RLResult::Ok;

    case RT::ApplyLiveConfig: {
        if (cmd.groupMask == 0u) {
            strncpy_s(resultText, kText, "empty group mask", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        const svms::RuntimeLiveStateV2& l = cmd.live;
        // Reject non-finite payloads before touching the mailbox.
        if (!svms::RLV2_IsFinite(l.masterVolume) ||
            !svms::RLV2_IsFinite(l.reverbMix) ||
            !svms::RLV2_IsFinite(l.reverbRoomSize) ||
            !svms::RLV2_IsFinite(l.reverbDecay) ||
            !svms::RLV2_IsFinite(l.reverbDamping) ||
            !svms::RLV2_IsFinite(l.reverbWidth) ||
            !svms::RLV2_IsFinite(l.reverbDiffusion) ||
            !svms::RLV2_IsFinite(l.reverbPreDelayMs) ||
            !svms::RLV2_IsFinite(l.reverbEarlyLevel) ||
            !svms::RLV2_IsFinite(l.reverbLateLevel) ||
            !svms::RLV2_IsFinite(l.reverbModDepth) ||
            !svms::RLV2_IsFinite(l.reverbModRate) ||
            !svms::RLV2_IsFinite(l.reverbLowCutHz) ||
            !svms::RLV2_IsFinite(l.reverbHighCutHz) ||
            !svms::RLV2_IsFinite(l.limiterThreshold) ||
            !svms::RLV2_IsFinite(l.limiterLookaheadMs) ||
            !svms::RLV2_IsFinite(l.limiterAttackMs) ||
            !svms::RLV2_IsFinite(l.limiterReleaseMs)) {
            strncpy_s(resultText, kText, "non-finite parameter", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        if (l.correctnessMode > 1u || l.reverbEnabled > 1u ||
            l.limiterEnabled > 1u) {
            strncpy_s(resultText, kText, "boolean flags must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        if (l.limiterAlgorithm > 1u) {
            strncpy_s(resultText, kText,
                      "limiter algorithm must be 0 or 1", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }

        // Seqlock write: odd sequence marks the mailbox as in-progress
        // for the audio thread, even publishes the completed copy.
        LiveConfigMailbox* mb = &liveMailbox_;
        const uint32_t even = liveMailboxSeq_.load(std::memory_order_relaxed);
        liveMailboxSeq_.store(even | 1u, std::memory_order_relaxed);
        RLV2_MemBarrier();

        if (cmd.groupMask & svms::RLGroupMaster) {
            mb->masterVolume = (std::max)(0.0f, (std::min)(4.0f, l.masterVolume));
        }
        if (cmd.groupMask & svms::RLGroupCorrectness) {
            mb->correctnessMode = l.correctnessMode != 0u;
        }
        if (cmd.groupMask & svms::RLGroupReverb) {
            mb->reverbEnabled = l.reverbEnabled != 0u;
            mb->reverbMix = (std::max)(0.0f, (std::min)(1.0f, l.reverbMix));
            mb->reverbRoomSize = (std::max)(0.0f, (std::min)(1.0f, l.reverbRoomSize));
            mb->reverbDecay = (std::max)(0.0f, (std::min)(1.0f, l.reverbDecay));
            mb->reverbDamping = (std::max)(0.0f, (std::min)(1.0f, l.reverbDamping));
            mb->reverbWidth = (std::max)(0.0f, (std::min)(1.0f, l.reverbWidth));
            mb->reverbDiffusion = (std::max)(0.0f, (std::min)(1.0f, l.reverbDiffusion));
            mb->reverbPreDelayMs = (std::max)(0.0f, (std::min)(200.0f, l.reverbPreDelayMs));
            mb->reverbEarlyLevel = (std::max)(0.0f, (std::min)(1.5f, l.reverbEarlyLevel));
            mb->reverbLateLevel = (std::max)(0.0f, (std::min)(1.5f, l.reverbLateLevel));
            mb->reverbModDepth = (std::max)(0.0f, (std::min)(1.0f, l.reverbModDepth));
            mb->reverbModRate = (std::max)(0.0f, (std::min)(1.0f, l.reverbModRate));
            mb->reverbLowCutHz = (std::max)(0.0f, (std::min)(2000.0f, l.reverbLowCutHz));
            mb->reverbHighCutHz = (std::max)(1000.0f,
                (std::min)(static_cast<float>(sampleRate) * 0.45f, l.reverbHighCutHz));
        }
        if (cmd.groupMask & svms::RLGroupLimiter) {
            mb->limiterEnabled = l.limiterEnabled != 0u;
            mb->limiterAlgorithm = l.limiterAlgorithm;
            mb->limiterThreshold = (std::max)(0.1f, (std::min)(1.0f, l.limiterThreshold));
            uint32_t frames = static_cast<uint32_t>(
                (std::max)(0.0f, (std::min)(20.0f, l.limiterLookaheadMs))
                * sampleRate * 0.001f + 0.5f);
            mb->limiterDelayFrames =
                (std::min)(svms::LimiterState::kMaxDelayFrames, frames);
            float attackSamples = (std::max)(0.01f, (std::min)(100.0f, l.limiterAttackMs))
                                * sampleRate * 0.001f;
            attackSamples = (std::max)(1.0f, attackSamples);
            mb->limiterAttackCoeff = 1.0f - std::exp(-1.0f / attackSamples);
            float releaseSamples = (std::max)(1.0f, (std::min)(5000.0f, l.limiterReleaseMs))
                                 * sampleRate * 0.001f;
            releaseSamples = (std::max)(1.0f, releaseSamples);
            mb->limiterReleaseCoeff = 1.0f - std::exp(-1.0f / releaseSamples);
        }

        // Publish the completed copy (even sequence, release store).
        RLV2_MemBarrier();
        liveMailboxSeq_.store(even + 2u, std::memory_order_release);
        lastPublishedMailboxSeq_ = even + 2u;
        return svms::RLResult::Ok;
    }

    case RT::SetChannelLimiter: {
        // Payload: "enabled;threshold;releaseMs" in the command text area
        // (the documented extension area for new commands).  Values are
        // clamped, then written to the mailbox under RLGroupChannelLimiter
        // seqlock discipline; the audio thread adopts at the next block.
        const char* payload = cmd.resultText;
        if (!payload || !payload[0]) {
            strncpy_s(resultText, kText, "empty channel limiter payload",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        unsigned enabledValue = 0u;
        float thresholdValue = 0.0f;
        float releaseValue = 0.0f;
        if (sscanf_s(payload, "%u;%f;%f", &enabledValue, &thresholdValue,
                     &releaseValue) != 3) {
            strncpy_s(resultText, kText, "malformed channel limiter payload",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        if (thresholdValue <= 0.0f || !std::isfinite(thresholdValue) ||
            !std::isfinite(releaseValue)) {
            strncpy_s(resultText, kText, "non-finite parameter", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        thresholdValue = (std::max)(0.0316227766f,
                                    (std::min)(1.0f, thresholdValue));
        releaseValue = (std::max)(20.0f, (std::min)(1000.0f, releaseValue));

        LiveConfigMailbox* mb = &liveMailbox_;
        const uint32_t even = liveMailboxSeq_.load(std::memory_order_relaxed);
        liveMailboxSeq_.store(even | 1u, std::memory_order_relaxed);
        RLV2_MemBarrier();
        mb->channelLimiterEnabled = enabledValue != 0u ? 1u : 0u;
        mb->channelLimiterThreshold = thresholdValue;
        mb->channelLimiterReleaseMs = releaseValue;
        RLV2_MemBarrier();
        liveMailboxSeq_.store(even + 2u, std::memory_order_release);
        lastPublishedMailboxSeq_ = even + 2u;
        return svms::RLResult::Ok;
    }

    case RT::ReloadSoundFont: {
        // Queue a transactional immutable-bundle load. The loader thread does
        // all file, conversion, and preparation work; callback entry performs
        // only the completed bundle activation.
        std::wstring widePath;
        const size_t length = strnlen_s(
            cmd.resultText, svms::kRuntimeLinkCommandTextCapacity);
        if (length != 0u && length < svms::kRuntimeLinkCommandTextCapacity) {
            const int wideLength = MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, cmd.resultText,
                static_cast<int>(length), nullptr, 0);
            if (wideLength <= 0) {
                strncpy_s(resultText, kText,
                          "SoundFont path is not valid UTF-8", _TRUNCATE);
                return svms::RLResult::InvalidArgument;
            }
            widePath.resize(static_cast<size_t>(wideLength));
            if (MultiByteToWideChar(
                    CP_UTF8, MB_ERR_INVALID_CHARS, cmd.resultText,
                    static_cast<int>(length), widePath.data(), wideLength) !=
                wideLength) {
                strncpy_s(resultText, kText, "could not decode SoundFont path",
                          _TRUNCATE);
                return svms::RLResult::InvalidArgument;
            }
        } else {
            std::string resolutionWarning;
            widePath = ResolveV3SoundFontPath(engineConfig_, &resolutionWarning);
            if (widePath.empty() && !resolutionWarning.empty())
                strncpy_s(resultText, kText, resolutionWarning.c_str(), _TRUNCATE);
        }
        if (widePath.empty()) {
            strncpy_s(resultText, kText, "no SoundFont configured", _TRUNCATE);
            return svms::RLResult::LoadFailed;
        }
        uint64_t requestId = 0u;
        if (!QueueSoundFontLoad(widePath, requestId)) {
            strncpy_s(resultText, kText, "SoundFont loader is unavailable",
                      _TRUNCATE);
            return svms::RLResult::LoadFailed;
        }
        snprintf(resultText, kText, "loading request %llu",
                 static_cast<unsigned long long>(requestId));
        return svms::RLResult::Ok;
    }

    case RT::QuerySoundFontLoad: {
        ReclaimRetiredSoundFonts();
        const uint32_t state = soundFontLoadState_.load(
            std::memory_order_acquire);
        const uint64_t requested = soundFontRequestId_.load(
            std::memory_order_acquire);
        const uint64_t activated = soundFontActivatedId_.load(
            std::memory_order_acquire);
        std::string error;
        EnterCriticalSection(&cs);
        error = soundFontLoadError_;
        LeaveCriticalSection(&cs);
        snprintf(resultText, kText, "%u\t%llu\t%llu\t%s", state,
                 static_cast<unsigned long long>(requested),
                 static_cast<unsigned long long>(activated), error.c_str());
        return svms::RLResult::Ok;
    }

    case RT::ResetVoices:
        // Routes through the SPSC ingress when audio is running, so the
        // release work happens on the audio thread exactly like
        // midiOutReset.
        ResetAllVoices();
        return svms::RLResult::Ok;

    case RT::SetPhaseRotation: {
        const uint32_t mode = cmd.param;
        if (mode > 4u) {
            strncpy_s(resultText, kText,
                      "phase rotation mode must be 0..4", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        LiveConfigMailbox* mb = &liveMailbox_;
        const uint32_t even = liveMailboxSeq_.load(std::memory_order_relaxed);
        liveMailboxSeq_.store(even | 1u, std::memory_order_relaxed);
        RLV2_MemBarrier();
        mb->phaseRotationMode.store(mode, std::memory_order_relaxed);
        RLV2_MemBarrier();
        liveMailboxSeq_.store(even + 2u, std::memory_order_release);
        lastPublishedMailboxSeq_ = even + 2u;
        if (RotationNeedsHilbert()) EnsureHilbertStoreAsync();
        strncpy_s(resultText, kText, "phase rotation mode set", _TRUNCATE);
        return svms::RLResult::Ok;
    }

    case RT::SetNoteOnCollapse: {
        // param = spawn interval; 0/1 disables coalescing (default state:
        // every note-on spawns at its exact QPC timestamp). The gate
        // rounds the value down to a power of two internally.
        const uint32_t threshold = cmd.param;
        if (threshold > 65536u) {
            strncpy_s(resultText, kText,
                      "note-on collapse threshold must be 0..65536",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        noteOnCollapse_.SetThreshold(threshold);
        if (threshold <= 1u) {
            strncpy_s(resultText, kText,
                      "note-on coalescing disabled (every note-on spawns)",
                      _TRUNCATE);
        } else {
            snprintf(resultText, kText,
                     "note-on coalescing enabled, 1 voice per %u hits",
                     noteOnCollapse_.Threshold());
        }
        return svms::RLResult::Ok;
    }

    case RT::SetVoiceRetireFloor: {
        // param = raw linear gain threshold bits (IEEE-754). Applies to
        // newly started releases; sounding tails finish at their start
        // floor, so live changes never truncate a fade mid-flight.
        float threshold = 0.0f;
        static_assert(sizeof(threshold) == sizeof(cmd.param),
                      "retire floor rides the param word");
        std::memcpy(&threshold, &cmd.param, sizeof(threshold));
        if (!std::isfinite(threshold) || threshold <= 0.0f ||
            threshold > 0.05f) {
            strncpy_s(resultText, kText,
                      "retire floor must be finite in (0, 0.05]",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        g_voiceRetireThreshold.store(threshold,
                                     std::memory_order_relaxed);
        engineConfig_.voiceRetireThreshold = threshold;
        snprintf(resultText, kText,
                 "voice retire floor set to %.6f (%.2f dB)",
                 threshold, 20.0 * std::log10(static_cast<double>(threshold)));
        return svms::RLResult::Ok;
    }
    case RT::SetStealPolicy: {
        // Quality is the only victim ranking left. The command id stays so
        // existing clients keep working: 0 is accepted as a no-op.
        if (cmd.param != 0u) {
            strncpy_s(resultText, kText, "steal policy must be 0 (quality)",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        snprintf(resultText, kText, "steal policy: quality");
        return svms::RLResult::Ok;
    }
    case RT::SetPerKeyVoiceCap: {
        // param = max still-playing voices per (channel,note); 0 disables.
        // At the cap a note-on replaces the oldest key member (syndrv-style
        // per-key slots) instead of growing the pileup.
        if (cmd.param > 256u || !voiceManager) {
            strncpy_s(resultText, kText,
                      "per-key voice cap must be 0 (off) or 1..256",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        voiceManager->SetPerKeyVoiceCap(cmd.param);
        engineConfig_.perKeyVoiceCap = cmd.param;
        if (cmd.param != 0u) {
            snprintf(resultText, kText,
                     "per-key voice cap: %u voice%s per key",
                     cmd.param, cmd.param != 1u ? "s" : "");
        } else {
            strncpy_s(resultText, kText, "per-key voice cap: off",
                      _TRUNCATE);
        }
        return svms::RLResult::Ok;
    }
    case RT::SetStealReject: {
        // param 0/1: drop a note-on that would be the first steal victim
        // anyway (opt-in, audible under saturation; Quality policy only).
        if (cmd.param > 1u || !voiceManager) {
            strncpy_s(resultText, kText, "steal reject must be 0 or 1", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        voiceManager->SetStealReject(cmd.param != 0u);
        engineConfig_.stealReject = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "steal reject: on (notes that would be the first victim are dropped)"
                            : "steal reject: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetThreadAffinityMode: {
        // param = 0 off, 1 all render threads on P-cores,
        // 2 RT on P-cores + workers on E-cores.
        // Re-applies to the live threads; threads created later pick the
        // mode up at birth. No-op on single-class CPUs and XP.
        if (cmd.param > 2u) {
            strncpy_s(resultText, kText,
                      "thread affinity mode must be 0, 1 or 2", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        svms::g_threadAffinityMode.store(cmd.param,
                                         std::memory_order_relaxed);
        engineConfig_.threadAffinityMode = cmd.param;
        if (useEventCompiler_ && eventCompilerThread_.joinable()) {
            svms::ApplyThreadAffinity(eventCompilerThread_.native_handle(),
                                      svms::AffinityRole::Compiler);
        }
        if (renderScalar) renderScalar->ApplyWorkerAffinity();
        if (audioOutput) audioOutput->ApplyThreadAffinity();
        static const char* const affinityText[] = {
            "thread affinity: off",
            "thread affinity: all render threads on P-cores",
            "thread affinity: RT on P-cores, workers on E-cores",
        };
        strncpy_s(resultText, kText, affinityText[cmd.param], _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetFastProducer: {
        // param 0/1: the submitting thread feeds the compiler through a
        // private single-producer ring (plain stores, leased sequence block)
        // instead of the shared MPSC lanes. Same per-thread event order.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "fast producer must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        SetFastProducer(cmd.param != 0u);
        engineConfig_.fastProducer = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "fast producer: on (first submitting thread owns the ring)"
                            : "fast producer: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetCcCollapse: {
        // param = opt-in compiler-side collapse of superseded
        // same-(channel,controller) state CCs. The compiler thread reads the
        // flag at page-fill time, so it applies to the next compiled page.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "cc collapse must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        ccCollapseEnabled_.store(cmd.param != 0u,
                                 std::memory_order_relaxed);
        engineConfig_.ccCollapse = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "cc collapse: on (compiler-side)"
                            : "cc collapse: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetBendCollapse: {
        // param = opt-in compiler-side collapse of superseded pitch bends
        // inside one page. Read at page-fill time.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "bend collapse must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        bendCollapseEnabled_.store(cmd.param != 0u,
                                   std::memory_order_relaxed);
        engineConfig_.bendCollapse = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "bend collapse: on (compiler-side, lowers accuracy)"
                            : "bend collapse: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetSoundFontEntry: {
        std::wstring widePath;
        const size_t length = strnlen_s(
            cmd.resultText, svms::kRuntimeLinkCommandTextCapacity);
        if (length != 0u && length < svms::kRuntimeLinkCommandTextCapacity) {
            const int wideLength = MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS, cmd.resultText,
                static_cast<int>(length), nullptr, 0);
            if (wideLength <= 0) {
                strncpy_s(resultText, kText,
                          "SoundFont path is not valid UTF-8", _TRUNCATE);
                return svms::RLResult::InvalidArgument;
            }
            widePath.resize(static_cast<size_t>(wideLength));
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, cmd.resultText,
                                static_cast<int>(length), widePath.data(),
                                wideLength);
        }
        std::string text;
        const bool ok = EditSoundFontEntry(cmd.param, widePath, text);
        strncpy_s(resultText, kText, text.c_str(), _TRUNCATE);
        return ok ? svms::RLResult::Ok : svms::RLResult::InvalidArgument;
    }
    case RT::SetChannelSoundFont: {
        std::string text;
        const bool ok = AssignChannelSoundFont(cmd.param & 0xffu,
                                               cmd.param >> 8, text);
        strncpy_s(resultText, kText, text.c_str(), _TRUNCATE);
        return ok ? svms::RLResult::Ok : svms::RLResult::InvalidArgument;
    }
    case RT::SetMinNoteLength: {
        // param = minimum note length in ms (0 = off).  Read per compiler
        // page.
        if (cmd.param > 200u) {
            strncpy_s(resultText, kText, "minimum note length must be 0..200 ms",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        minNoteMs_.store(cmd.param, std::memory_order_relaxed);
        engineConfig_.minNoteMs = cmd.param;
        strncpy_s(resultText, kText,
                  cmd.param ? "minimum note length: on (lowers accuracy)"
                            : "minimum note length: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetFastChunkMath: {
        // param = opt-in closed-form chunk math in the AVX2 release kernel.
        // Process-wide flag read per kernel call; not bit-exact vs scalar.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "fast chunk math must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        SetFastChunkMath(cmd.param != 0u);
        engineConfig_.fastChunkMath = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "fast chunk math: on (lowers accuracy)"
                            : "fast chunk math: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetLeanVoices: {
        if (cmd.param > 1u || !renderScalar) {
            strncpy_s(resultText, kText, "lean voices must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        renderScalar->SetLeanVoices(cmd.param != 0u);
        engineConfig_.leanVoices = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "lean voices: on" : "lean voices: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetMonoDownmix: {
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "mono downmix must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        monoDownmix_.store(cmd.param != 0u, std::memory_order_relaxed);
        engineConfig_.monoDownmix = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "mono output: on" : "mono output: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetBulkAdmission: {
        // param = budget in percent of the voice limit per block; 0 = off.
        // Read once per block by the renderer.
        if (cmd.param > 1000u || !renderScalar) {
            strncpy_s(resultText, kText,
                      "bulk admission must be 0 (off) to 1000 percent",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        renderScalar->SetBulkAdmissionPercent(cmd.param);
        engineConfig_.bulkAdmissionPercent = cmd.param;
        if (cmd.param == 0u)
            strncpy_s(resultText, kText, "bulk admission: off", _TRUNCATE);
        else
            _snprintf_s(resultText, kText, _TRUNCATE,
                        "bulk admission: %u%% of the voice limit per block",
                        cmd.param);
        return svms::RLResult::Ok;
    }
    case RT::SetRenderCap: {
        // param = percent of the block's real duration a render may take;
        // 0 = off. Read once per block by the renderer.
        if (cmd.param > 100u || !renderScalar) {
            strncpy_s(resultText, kText,
                      "render cap must be 0 (off) to 100 percent", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        renderScalar->SetRenderCapPercent(cmd.param);
#if !defined(SVMS_XP_COMPAT)
        if (v4Core_) v4Core_->SetRenderCap(cmd.param);
#endif
        engineConfig_.renderCapPercent = cmd.param;
        if (cmd.param == 0u)
            strncpy_s(resultText, kText, "render cap: off", _TRUNCATE);
        else
            _snprintf_s(resultText, kText, _TRUNCATE,
                        "render cap: %u%% of each block", cmd.param);
        return svms::RLResult::Ok;
    }
    case RT::SetNoteOnReexcite: {
        // param = 1: coalescing keeps collapsed repeat hits as re-excite
        // events (timing-exact); 0: it drops them.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "note-on re-excite must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        noteOnReexcite_.store(cmd.param != 0u, std::memory_order_relaxed);
        engineConfig_.noteOnReexcite = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "note-on re-excite: on (collapsed hits restart "
                              "live voices at their exact frame)"
                            : "note-on re-excite: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetDecimation: {
        // param = opt-in voice decimation: above the tier voice counts the
        // quietest voices stop mixing (state still advances).  Read once per
        // block by the renderer, so it lands at the next block boundary.
        // param low byte: 0 = off, 1 = on ranked by velocity, 2 = on ranked by
        // level; bits 8..15 = muted-tail cull blocks (0 = off).
        if ((cmd.param & 0xFFu) > 2u || (cmd.param >> 16) != 0u ||
            !renderScalar) {
            strncpy_s(resultText, kText, "decimation must be 0, 1 or 2 (+ cull blocks << 8)",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        const uint32_t decMode = cmd.param & 0xFFu;
        renderScalar->SetDecimationEnabled(decMode != 0u);
#if !defined(SVMS_XP_COMPAT)
        if (v4Core_) v4Core_->SetDecimation(decMode != 0u);
#endif
        renderScalar->SetDecimationByLevel(decMode == 2u);
        renderScalar->SetMutedTailCullBlocks(cmd.param >> 8);
        engineConfig_.decimation = decMode != 0u;
        engineConfig_.decimationByLevel = decMode == 2u;
        engineConfig_.decimationCullBlocks = cmd.param >> 8;
        strncpy_s(resultText, kText,
                  decMode ? (decMode == 2u
                                   ? "decimation: on, ranked by audibility"
                                   : "decimation: on (quietest voices stop mixing above the tier counts)")
                            : "decimation: off (every voice mixes)",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetNoteMerge: {
        // param = opt-in exact note-on merging. The compiler thread reads the
        // flag per page, so it applies to the next compiled page; voices
        // already merged keep playing and release normally.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "note merge must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        noteMergeEnabled_.store(cmd.param != 0u, std::memory_order_relaxed);
        engineConfig_.noteMerge = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "note merge: on (identical same-frame note-ons "
                              "become one voice)"
                            : "note merge: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetNestedNoteOff: {
        // param = opt-in: note-offs pair with the newest open note-on. Read by
        // the audio thread per note-off; sounding voices are untouched.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "nested note-off must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        nestedNoteOff_.store(cmd.param != 0u, std::memory_order_relaxed);
        engineConfig_.nestedNoteOff = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "nested note-off: on (a note-off ends the "
                              "newest open note on its key)"
                            : "nested note-off: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetHalfRate: {
        // param = opt-in half-rate voice bus; read once per block.
        if (cmd.param > 1u || !renderScalar) {
            strncpy_s(resultText, kText, "half rate must be 0 or 1", _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        renderScalar->SetHalfRate(cmd.param != 0u, 0.0f);
        engineConfig_.halfRate = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "half rate: on (eligible sustained voices render at half rate)"
                            : "half rate: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::QueryChannelPrograms: {
        const uint32_t seen = programSeenMask_.load(std::memory_order_relaxed);
        std::string text;
        for (uint32_t c = 0; c < 16u; ++c) {
            unsigned program = (((seen >> c) & 1u) != 0u && channelCache) ? channelCache->GetProgram(static_cast<uint8_t>(c)) : 255u;
#if !defined(SVMS_XP_COMPAT)
            if (v4Core_) program = v4Core_->Program(c);   // (the v3 channel state is idle)
#endif
            text += (c ? "," : "") + std::to_string(program);
        }
        strncpy_s(resultText, kText, text.c_str(), _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetAudioOutput: {
        AudioOutputSettings settings = CurrentAudioSettings();
        std::string bad;
        if (shardMaster_ || !ParseAudioOutputRequest(cmd.resultText, settings, bad)) {
            strncpy_s(resultText, kText, ("bad audio output setting: " + bad).c_str(),
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        engineConfig_.audioBackend = settings.backend;
        engineConfig_.audioDevice = settings.device;
        engineConfig_.bufferFrames = settings.bufferFrames;
        engineConfig_.sampleRate = settings.sampleRate;
        engineConfig_.asioFirstChannel = settings.asioFirstChannel;
        engineConfig_.largeBlocks = settings.largeBlocks;
        engineConfig_.microsoftSynth = settings.microsoftSynth;
        RequestAudioRestart(settings);
        strncpy_s(resultText, kText, "audio output: restarting", _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::QueryAudioOutput: {
        const AudioOutputStatus s = GetAudioOutputStatus();
        char head[240];
        std::snprintf(head, sizeof(head),
                      "requested=%s\nactive=%s\nframes=%u\nrate=%u\nfirst_channel=%u\n"
                      "latency=%ld\nxruns=%llu\ncapacity=%u\nrunning=%d\nrestarting=%d\n"
                      "fallback=%d\nmicrosoft_synth=%d\n",
                      AudioBackendName(s.requested), AudioBackendName(s.active), s.frames,
                      s.rate, s.firstChannel, s.outputLatencyFrames,
                      static_cast<unsigned long long>(s.xruns), s.capacityFrames,
                      s.running ? 1 : 0, s.restarting ? 1 : 0, s.fallback ? 1 : 0,
                      s.microsoftSynth ? 1 : 0);
        const std::string text = std::string(head) + "device=" + Utf8FromWide(s.device) +
                                 "\nnote=" + s.note + "\nerror=" + s.error;
        strncpy_s(resultText, kText, text.c_str(), _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::ProbeAsioDriver: {
#if defined(SVMS_WITH_ASIO)
        AsioCaps caps;
        std::string error;
        if (!AsioHost::Instance().Probe(cmd.resultText, caps, error)) {
            strncpy_s(resultText, kText, error.c_str(), _TRUNCATE);
            return svms::RLResult::LoadFailed;
        }
        std::string text = "sizes=";
        for (size_t i = 0; i < caps.legalSizes.size(); ++i)
            text += (i ? "," : "") + std::to_string(caps.legalSizes[i]);
        text += "\npreferred=" + std::to_string(caps.preferredSize) + "\nrates=";
        for (size_t i = 0; i < caps.rates.size(); ++i)
            text += (i ? "," : "") + std::to_string(caps.rates[i]);
        text += "\noutputs=" + std::to_string(caps.outputChannels) + "\nnames=";
        for (size_t i = 0; i < caps.outputNames.size(); ++i)
            text += (i ? "|" : "") + caps.outputNames[i];
        strncpy_s(resultText, kText, text.c_str(), _TRUNCATE);
        return svms::RLResult::Ok;
#else
        strncpy_s(resultText, kText, "ASIO is not built in", _TRUNCATE);
        return svms::RLResult::Unsupported;
#endif
    }
    case RT::SetStage: {
        std::string text;
        const bool ok = ApplyStagePart(cmd.param, cmd.resultText, text);
        strncpy_s(resultText, kText, text.c_str(), _TRUNCATE);
        return ok ? svms::RLResult::Ok : svms::RLResult::InvalidArgument;
    }
    case RT::SetBlockTiming: {
        // param = opt-in block-granular dispatch. Events still admitted in
        // order; only their intra-block offset is relinquished (fires at
        // block start).
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "block timing must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        blockTimingEnabled_.store(cmd.param != 0u,
                                  std::memory_order_relaxed);
        engineConfig_.blockTimingMode = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "block timing: on (events fire at block start)"
                            : "block timing: off (exact-frame dispatch)",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }
    case RT::SetGhostBudget: {
        // param = max whole-voice ghosts captured per block; 0 = unbounded.
        if (cmd.param > 65536u || !renderScalar) {
            strncpy_s(resultText, kText,
                      "ghost budget must be 0 (unbounded) or 1..65536",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        renderScalar->SetGhostBudget(cmd.param);
        engineConfig_.ghostBudget = cmd.param;
        if (cmd.param != 0u) {
            snprintf(resultText, kText, "ghost budget: %u per block",
                     cmd.param);
        } else {
            strncpy_s(resultText, kText, "ghost budget: unbounded",
                      _TRUNCATE);
        }
        return svms::RLResult::Ok;
    }
    case RT::SetUnboundedRender: {
        // param = opt-in unbounded render: no wall-time recovery jump, no
        // per-block admission soft cap. The schedule renders in exact
        // order at whatever speed the engine manages.
        if (cmd.param > 1u) {
            strncpy_s(resultText, kText, "unbounded render must be 0 or 1",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        unboundedRenderEnabled_.store(cmd.param != 0u,
                                      std::memory_order_relaxed);
        engineConfig_.unboundedRender = cmd.param != 0u;
        strncpy_s(resultText, kText,
                  cmd.param ? "unbounded render: on (schedule over realtime)"
                            : "unbounded render: off",
                  _TRUNCATE);
        return svms::RLResult::Ok;
    }

    case RT::StartLiveRecording: {
        const size_t length = strnlen_s(
            cmd.resultText, svms::kRuntimeLinkCommandTextCapacity);
        if (length == 0u ||
            length >= svms::kRuntimeLinkCommandTextCapacity) {
            strncpy_s(resultText, kText, "missing or invalid WAV path",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        const int wideLength = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, cmd.resultText,
            static_cast<int>(length), nullptr, 0);
        if (wideLength <= 0) {
            strncpy_s(resultText, kText, "WAV path is not valid UTF-8",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        std::wstring path(static_cast<size_t>(wideLength), L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                cmd.resultText, static_cast<int>(length),
                                path.data(), wideLength) != wideLength) {
            strncpy_s(resultText, kText, "could not decode WAV path",
                      _TRUNCATE);
            return svms::RLResult::InvalidArgument;
        }
        const auto status = liveRecorder_.GetStatus();
        if (status.state == svms::LiveWaveRecorder::State::Recording ||
            status.state == svms::LiveWaveRecorder::State::Starting ||
            status.state == svms::LiveWaveRecorder::State::Stopping) {
            strncpy_s(resultText, kText, "a live recording is already active",
                      _TRUNCATE);
            return svms::RLResult::Busy;
        }
        std::string error;
        if (!liveRecorder_.Start(path.c_str(), sampleRate, error)) {
            strncpy_s(resultText, kText, error.c_str(), _TRUNCATE);
            return svms::RLResult::LoadFailed;
        }
        strncpy_s(resultText, kText, "recording started", _TRUNCATE);
        return svms::RLResult::Ok;
    }

    case RT::StopLiveRecording:
        liveRecorder_.Stop();
        strncpy_s(resultText, kText, "recording stopped and WAV finalized",
                  _TRUNCATE);
        return svms::RLResult::Ok;

    case RT::QueryLiveRecording: {
        const auto status = liveRecorder_.GetStatus();
        std::snprintf(resultText, kText, "%u\t%u\t%llu\t%llu\t%u",
                      static_cast<unsigned>(status.state), status.sampleRate,
                      static_cast<unsigned long long>(status.framesWritten),
                      static_cast<unsigned long long>(status.droppedFrames),
                      status.errorCode);
        return svms::RLResult::Ok;
    }

    case RT::RequestRestart:
        strncpy_s(resultText, kText,
                  "restart is a manual operation: change restart-only "
                  "fields and restart the driver",
                  _TRUNCATE);
        return svms::RLResult::Unsupported;

    default:
        strncpy_s(resultText, kText, "unknown command type", _TRUNCATE);
        return svms::RLResult::InvalidArgument;
    }
}
#endif // !defined(SVMS_XP_COMPAT)

// ── RuntimeLink telemetry builder (runs on the control thread) ──────────
// Reads the process-local audio snapshot (written by the audio thread),
// the immutable engine parameters, and the applied-live echo, then hands
// the result to the driver for publication.  No audio-thread structures
// are touched here: every per-block counter travels through the snapshot.
#if !defined(SVMS_XP_COMPAT)
svms::RuntimeLinkTelemetryV2 Driver::BuildRuntimeLinkTelemetry() {
    // This control thread is the sole reclaimer. Draining before reading the
    // active pointer ensures a bundle retired concurrently after the load
    // remains alive until the next telemetry pass.
    ReclaimRetiredSoundFonts();
    // Callers: the runtime-link thread and native-API get_telemetry_v3. The
    // function-static last-good snapshot and the echo cache need one reader.
    static std::mutex buildMutex;
    std::lock_guard<std::mutex> buildLock(buildMutex);
    // Wide→UTF-8 for the SoundFont name broadcast (local helper; the
    // Config.cpp copy of WideToUtf8 is not exported via the header).
    auto wideToUtf8 = [](const std::wstring& value) -> std::string {
        if (value.empty()) return std::string();
        const int count = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                              static_cast<int>(value.size()),
                                              nullptr, 0, nullptr, nullptr);
        if (count <= 0) return std::string();
        std::string out(static_cast<size_t>(count), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.data(),
                            static_cast<int>(value.size()), out.data(), count,
                            nullptr, nullptr);
        return out;
    };

    svms::RuntimeLinkTelemetryV2 snap{};
    static svms::RuntimeLinkTelemetryV2 s_lastBuilt;  // last stable publish

    // Monotonic seqlock read: take the even sequence, copy the relaxed
    // payload, then confirm nothing moved (odd, or the sequence advanced
    // mid-copy = the frame may be torn).  Because the sequence only ever
    // grows by 2, an equality check is exact (no ABA).
    const svms::RuntimeAudioSnapshot& as = g_audioSnapshot;
    const uint32_t seq = as.sequence.load(std::memory_order_acquire);
    if ((seq & 1u) == 0u) {
        const uint32_t tick = as.tickMs.load(std::memory_order_relaxed);
        snap.activeVoices = as.activeVoices.load(std::memory_order_relaxed);
        snap.releasingVoices = as.releasingVoices.load(std::memory_order_relaxed);
        snap.freeTop = as.freeTop.load(std::memory_order_relaxed);
        snap.voiceSteals = as.voiceSteals.load(std::memory_order_relaxed);
        snap.retiredCount = as.retiredCount.load(std::memory_order_relaxed);
        snap.retiredImmediateCount =
            as.retiredImmediateCount.load(std::memory_order_relaxed);
        snap.decimationStep = as.decimationStep.load(std::memory_order_relaxed);
        snap.renderPeak = U32BitsToFloat(
            as.renderPeakBits.load(std::memory_order_relaxed));
        snap.audioRunning = as.audioRunning.load(std::memory_order_relaxed);
        snap.soundFontLoaded = as.soundFontLoaded.load(std::memory_order_relaxed);
        snap.audioHResult = as.audioHResult.load(std::memory_order_relaxed);
        snap.cpuLoadPercent = U32BitsToFloat(
            as.cpuLoadPercentBits.load(std::memory_order_relaxed));
        snap.callbackP95Percent = U32BitsToFloat(
            as.callbackP95PercentBits.load(std::memory_order_relaxed));
        snap.callbackP99Percent = U32BitsToFloat(
            as.callbackP99PercentBits.load(std::memory_order_relaxed));
        snap.callbackP999Percent = U32BitsToFloat(
            as.callbackP999PercentBits.load(std::memory_order_relaxed));
        snap.maxConsecutiveOverBudget =
            as.maxConsecutiveOverBudget.load(std::memory_order_relaxed);
        snap.overBudgetCallbacks =
            as.overBudgetCallbacks.load(std::memory_order_relaxed);
        snap.eventsSubmitted = as.eventsSubmitted.load(std::memory_order_relaxed);
        snap.eventsAccepted = as.eventsAccepted.load(std::memory_order_relaxed);
        snap.eventsDropped = as.eventsDropped.load(std::memory_order_relaxed);
        snap.eventsDispatched = as.eventsDispatched.load(std::memory_order_relaxed);
        snap.limiterInputPeakL = U32BitsToFloat(
            as.limiterInputPeakLBits.load(std::memory_order_relaxed));
        snap.limiterInputPeakR = U32BitsToFloat(
            as.limiterInputPeakRBits.load(std::memory_order_relaxed));
        snap.limiterOutputPeakL = U32BitsToFloat(
            as.limiterOutputPeakLBits.load(std::memory_order_relaxed));
        snap.limiterOutputPeakR = U32BitsToFloat(
            as.limiterOutputPeakRBits.load(std::memory_order_relaxed));
        snap.limiterGainReductionDb = U32BitsToFloat(
            as.limiterGainReductionDbBits.load(std::memory_order_relaxed));
        snap.channelLimiterEnabled =
            as.channelLimiterEnabled.load(std::memory_order_relaxed);
        for (uint32_t clChannel = 0u; clChannel < kRLV2ChannelCount;
             ++clChannel) {
            snap.channelLimiterGainReductionDb[clChannel] = U32BitsToFloat(
                as.channelLimiterGainReductionDbBits[clChannel].load(
                    std::memory_order_relaxed));
            snap.channelLimiterInputPeak[clChannel] = U32BitsToFloat(
                as.channelLimiterInputPeakBits[clChannel].load(
                    std::memory_order_relaxed));
        }
        snap.schedulerPercent = U32BitsToFloat(
            as.schedulerPercentBits.load(std::memory_order_relaxed));
        snap.eventDispatchPercent = U32BitsToFloat(
            as.eventDispatchPercentBits.load(std::memory_order_relaxed));
        snap.rawIngressCount =
            as.rawIngressCount.load(std::memory_order_relaxed);
        snap.compiledPagedCount =
            as.compiledPagedCount.load(std::memory_order_relaxed);
        snap.scheduledBacklogCount =
            as.scheduledBacklogCount.load(std::memory_order_relaxed);
        snap.effectiveVoices = as.effectiveVoices.load(std::memory_order_relaxed);
        snap.effectiveVoicesPeak =
            as.effectiveVoicesPeak.load(std::memory_order_relaxed);
        snap.noteMergedLow = as.noteMergedLow.load(std::memory_order_relaxed);
        snap.noteMergedHigh = as.noteMergedHigh.load(std::memory_order_relaxed);
        snap.gpuMode = as.gpuMode.load(std::memory_order_relaxed);
        snap.gpuSharePercent = U32BitsToFloat(
            as.gpuSharePercentBits.load(std::memory_order_relaxed));
        snap.gpuRows = as.gpuRows.load(std::memory_order_relaxed);
        snap.gpuLateBlocks = as.gpuLateBlocks.load(std::memory_order_relaxed);

        // Re-verify the settlement: a writer that started mid-copy means
        // this frame may be torn — reuse the last stable publish instead
        // (same skip-if-busy pattern as the client side).
        RLV2_MemBarrier();
        if (as.sequence.load(std::memory_order_acquire) != seq ||
            as.tickMs.load(std::memory_order_relaxed) != tick) {
            return s_lastBuilt;
        }
        s_lastBuilt = snap;
    } else {
        return s_lastBuilt;
    }

    snap.maxVoices = MaxVoicesHere() + ShardsMaxVoices();  // the pool is split across shards
    snap.sampleRate = sampleRate;
    snap.bufferFrames = bufferFrames;

    // Live-state echo: what the audio thread last applied from the
    // mailbox (appliedMailbox_ + appliedSeq_ — release/acquire ordered),
    // forwarded to the client as the "applied" live config.
    const uint32_t appliedSeq = appliedSeq_.load(std::memory_order_acquire);
    if (appliedSeq != lastEchoedAppliedSeq_) {
        lastEchoedAppliedSeq_ = appliedSeq;
        appliedLiveEcho_ = LiveStateFromMailbox(appliedMailbox_, sampleRate);
    }
    snap.live = appliedLiveEcho_;

    const std::wstring activePath = CopyActiveSoundFontPath();
    if (!activePath.empty()) {
        std::string narrow = wideToUtf8(activePath);
        strncpy_s(snap.soundFontName, sizeof(snap.soundFontName),
                  narrow.c_str(), _TRUNCATE);
    }

    return snap;
}
#endif // !defined(SVMS_XP_COMPAT)

#if !defined(SVMS_XP_COMPAT)
svms::RLResult Driver::ExecuteRuntimeCommand(
    const svms::RuntimeLinkCommandV2& cmd, char* resultText) {
    return HandleRuntimeLinkCommand(cmd, resultText);
}
#endif

bool Driver::EnableCallbackTrace(bool enable) {
    if (enable && !callbackTrace_.load(std::memory_order_acquire)) {
        CallbackTraceRing* ring = new (std::nothrow) CallbackTraceRing();
        if (!ring) return false;
        CallbackTraceRing* expected = nullptr;
        if (!callbackTrace_.compare_exchange_strong(
                expected, ring, std::memory_order_acq_rel))
            delete ring;  // another caller won the race
    }
    callbackTraceEnabled_.store(enable, std::memory_order_release);
    return true;
}

uint32_t Driver::ReadCallbackTrace(uint64_t& nextIndex,
                                   SVMS_CallbackTrace* out,
                                   uint32_t capacity) const {
    const CallbackTraceRing* ring =
        callbackTrace_.load(std::memory_order_acquire);
    if (!ring || capacity == 0u) return 0u;
    constexpr uint64_t kCapacity = CallbackTraceRing::kCapacity;
    // The writer may be inside record `head`, whose slot holds record
    // head - kCapacity: the oldest readable record is the one after it.
    const auto oldestIntact = [](uint64_t head) {
        return head >= kCapacity ? head - kCapacity + 1u : 0u;
    };
    const uint64_t head = ring->head.load(std::memory_order_acquire);
    const uint64_t first = (std::max)(nextIndex, oldestIntact(head));
    const uint64_t end = (std::min)(head, first + capacity);
    if (end <= first) return 0u;
    uint32_t count = static_cast<uint32_t>(end - first);
    for (uint32_t i = 0u; i < count; ++i)
        out[i] = ring->records[(first + i) & (kCapacity - 1u)];
    // Seqlock-style validation: drop whatever the writer lapped meanwhile.
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t safe =
        oldestIntact(ring->head.load(std::memory_order_acquire));
    if (safe > first) {
        const uint32_t lost =
            static_cast<uint32_t>((std::min)(safe - first, uint64_t{count}));
        std::memmove(out, out + lost, (count - lost) * sizeof(*out));
        count -= lost;
    }
    nextIndex = end;
    return count;
}

void Driver::CopyTelemetryCensus(SVMS_TelemetryV2* out) const {
    if (!out) return;
    DriverDebugInfo debug{};
    SnappyVoiceStatistics voices{};
    CopyDebugInfo(debug);
    CopyVoiceStatistics(voices);
    for (const Driver* shard : shards_) {
        DriverDebugInfo other{};
        shard->CopyDebugInfo(other);
        debug.submitted += other.submitted;
        debug.accepted += other.accepted;
        debug.dispatched += other.dispatched;
        debug.noteOns += other.noteOns;
        debug.matchedRegions += other.matchedRegions;
        debug.configuredVoices += other.configuredVoices;
    }
    SVMS_TelemetryV2 r{};
    r.struct_size = sizeof(r);
    r.struct_version = SVMS_STRUCT_VERSION_1;
    r.callback_count = debug.callbackCount;
    r.submitted_events = debug.submitted;
    r.accepted_events = debug.accepted;
    r.dispatched_events = debug.dispatched;
    r.note_ons = debug.noteOns;
    r.matched_regions = debug.matchedRegions;
    r.configured_voices = debug.configuredVoices;
    r.voice_steals = voices.voiceSteals;
    r.active_voices = voices.activeVoices;
    r.free_voices = voices.freeVoices;
    r.sample_rate = sampleRate;
    r.buffer_frames = bufferFrames;
    r.soundfont_loaded = debug.soundFontLoaded;
    r.audio_running = debug.audioRunning;
    r.render_time_ms = GetRenderingTimeMilliseconds();
    r.render_peak = debug.renderPeak;
    const EventTelemetry& t = telemetry_;
    r.late_events = t.late;
    r.late_clamped_events = t.lateClamped;
    r.late_clamp_max_lateness_frames = t.lateClampMaxLateness;
    r.late_clamp_block_pileup_max = t.lateClampBlockPileupMax;
    r.stale_note_ons_skipped = t.staleNoteOnsSkipped;
    r.stale_note_offs_compacted = t.staleNoteOffsCompacted;
    r.fence_suppressed_note_ons = fenceSuppressedNoteOns_;
    r.cc_collapsed_events = ccCollapsedCount_;
    r.shed_note_ons = t.shedNoteOns;
    r.sequence_gaps = t.sequenceGaps;
    r.dropped_events = t.dropped;
    r.cancelled_submissions = t.cancelledSubmissions;
    r.scheduled_events = scheduledSizePublished_.load(std::memory_order_acquire);
    r.render_paths = renderScalar ? renderScalar->GetLastRenderPaths() : 0u;
    if (renderScalar)
        renderScalar->GetLastPlanRefusal(r.plan_refusal_type,
                                         r.plan_refusal_data1);
    r.backend_kind =
        static_cast<uint16_t>(externalBackendKind_.load(std::memory_order_relaxed));
    RenderScalar::GetPrimarySpanTotals(r.primary_span_calls,
                                       r.primary_span_frames);
    r.over_budget_callbacks = t.overBudgetCallbacks;
    r.max_consecutive_over_budget = t.maxConsecutiveOverBudget;
    r.callback_p95_percent = t.callbackP95Percent;
    r.callback_p99_percent = t.callbackP99Percent;
    r.callback_p999_percent = t.callbackP999Percent;
    const uint64_t effective =
        effectiveVoicesAtomic_.load(std::memory_order_relaxed);
    const uint64_t effectivePeak =
        effectiveVoicesPeakAtomic_.load(std::memory_order_relaxed);
    const uint64_t merged = noteMergedAtomic_.load(std::memory_order_relaxed);
    r.effective_voices = effective > UINT32_MAX
        ? UINT32_MAX : static_cast<uint32_t>(effective);
    r.effective_voices_peak = effectivePeak > UINT32_MAX
        ? UINT32_MAX : static_cast<uint32_t>(effectivePeak);
    r.note_merged_events_low = static_cast<uint32_t>(merged);
    r.note_merged_events_high = static_cast<uint32_t>(merged >> 32u);
    *out = r;
}


#if !defined(SVMS_XP_COMPAT)
// ── Native-API views of the runtime-link surface ────────────────────────
void Driver::GetLiveParams(SVMS_LiveParams* out) {
    if (!out) return;
    NonAtomicLiveConfigMailbox mb;
    for (uint32_t attempt = 0u; attempt < 8u; ++attempt) {
        const uint32_t seq = liveMailboxSeq_.load(std::memory_order_acquire);
        if ((seq & 1u) != 0u) continue;  // writer mid-publish
        liveMailbox_.StoreToNonAtomic(mb);
        if (liveMailboxSeq_.load(std::memory_order_acquire) == seq) break;
    }
    svms::RuntimeLiveStateV2 live = LiveStateFromMailbox(mb, sampleRate);
    live.maxVoices = MaxVoicesHere();
    svms::ApiFromLive(live, *out);
}

svms::RLResult Driver::SetLiveParams(uint32_t groupMask,
                                     const SVMS_LiveParams& params,
                                     std::string& text) {
    svms::RuntimeLinkCommandV2 cmd{};
    cmd.type = static_cast<uint32_t>(svms::RLCommandType::ApplyLiveConfig);
    cmd.groupMask = groupMask & SVMS_LIVE_GROUP_ALL;
    svms::LiveFromApi(params, cmd.live);
    char result[svms::kRuntimeLinkResultTextCapacity]{};
    const svms::RLResult rl = HandleRuntimeLinkCommand(cmd, result);
    text = result;
    return rl;
}

void Driver::CopyTelemetryV3(SVMS_TelemetryV3* out) {
    if (!out) return;
    SVMS_TelemetryV3 r{};
    r.struct_size = sizeof(r);
    r.struct_version = SVMS_STRUCT_VERSION_1;
    CopyTelemetryCensus(&r.census);
    const svms::RuntimeLinkTelemetryV2 t = BuildRuntimeLinkTelemetry();
    svms::FillTelemetryV3Extension(t, r);
    if (r.publish_timestamp == 0u) {
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        r.publish_timestamp = static_cast<uint64_t>(qpc.QuadPart);
    }
    *out = r;
}
#endif // !defined(SVMS_XP_COMPAT)

} // namespace svms
