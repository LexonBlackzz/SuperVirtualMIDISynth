// SuperVirtualMIDISynth as a VST3 instrument.
//
// The engine lives in SVMSAPI.dll next to the plugin binary; every plugin
// instance owns one isolated offline session and pulls audio from it in
// processBlock, so MIDI lands at its exact sample offset and host exports
// render faster than realtime. Per-channel automation parameters turn into
// controller, program and pitch-bend messages at the start of the block.

#include <juce_audio_utils/juce_audio_utils.h>

#include "include/svmsapi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

namespace {

constexpr int kChannels = 16;

enum Control { kVolume, kPan, kExpression, kModulation, kSustain, kBend, kBank, kProgram, kControlCount };

struct ControlInfo {
    const char* id;
    const char* name;
    int max;
    int initial;  // the GM power-on value, so untouched parameters send nothing
};

constexpr std::array<ControlInfo, kControlCount> kControls{{
    {"vol", "Volume", 127, 100},
    {"pan", "Pan", 127, 64},
    {"expr", "Expression", 127, 127},
    {"mod", "Modulation", 127, 0},
    {"sus", "Sustain", 1, 0},
    {"bend", "Pitch Bend", 16383, 8192},
    {"bank", "Bank", 127, 0},
    {"prog", "Program", 127, 0},
}};

constexpr std::array<uint32_t, 10> kVoiceChoices{128u, 256u, 512u, 1024u, 4096u, 16384u, 65536u, 262144u, 524288u, 1048576u};
// One engine core holds at most this many voices; bigger pools run on several
// cores that split the notes by channel and key.
constexpr uint32_t kVoicesPerCore = 524288u;
constexpr std::array<uint32_t, 5> kThreadChoices{1u, 2u, 4u, 8u, 0u};  // 0 = engine picks
// GPU render stage (the engine's gpu_api values). It only pays off with tens of
// thousands of voices; below that the round trip costs more than it saves.
constexpr std::array<uint32_t, 6> kGpuChoices{0u, 1u, 3u, 5u, 4u, 2u};
constexpr std::array<const char*, 6> kGpuNames{"CPU only", "GPU: auto", "GPU: Vulkan", "GPU: CUDA",
                                               "GPU: Direct3D 11", "GPU: OpenGL"};

juce::String ParamId(int channel, int control) {
    return "ch" + juce::String(channel + 1) + "_" + kControls[size_t(control)].id;
}

uint32_t Pack(uint32_t status, uint32_t data1, uint32_t data2 = 0u) {
    return status | (data1 << 8u) | (data2 << 16u);
}

// The engine renders fixed blocks of one host buffer (clamped to this range)
// and the plugin plays them one block late. FL Studio starts a new plugin
// call at every note, so a dense song arrives as hundreds of calls a few
// frames long; rendering each one would pay the engine's per-call cost for
// every voice hundreds of times per buffer.
constexpr int kMinQuantum = 128;
constexpr int kBlockFrames = 2048;

class Loader final : public juce::Thread {
public:
    explicit Loader(std::function<void()> work) : Thread("SVMS SoundFont loader"), work_(std::move(work)) {}
    void run() override {
        while (!threadShouldExit()) {
            wait(-1);
            if (!threadShouldExit()) work_();
        }
    }

private:
    std::function<void()> work_;
};

class Processor final : public juce::AudioProcessor {
public:
    Processor()
        : AudioProcessor(BusesProperties().withOutput("Output", juce::AudioChannelSet::stereo(), true)),
          params_(*this, nullptr, "SVMS", Layout()) {
        for (int c = 0; c < kChannels; ++c)
            for (int k = 0; k < kControlCount; ++k)
                values_[size_t(c)][size_t(k)] = params_.getRawParameterValue(ParamId(c, k));
        events_.reserve(1u << 16u);
        ForgetSentControls();
        LoadEngine();
        loader_.startThread();
    }

    ~Processor() override {
        loader_.signalThreadShouldExit();
        loader_.notify();
        loader_.stopThread(60000);  // a large SoundFont may be mid-load
        const SVMS_Session old = session_.exchange(0u);
        if (old) api_.destroy_session(old);
    }

    // ── Engine session ──────────────────────────────────────────────────

    void prepareToPlay(double sampleRate, int maximumBlock) override {
        quantum_ = std::clamp(maximumBlock, kMinQuantum, kBlockFrames);
        // The ring holds what one call reads (a block back) plus what it renders.
        size_t size = 1;
        while (size < size_t(quantum_ + std::max(maximumBlock, 8192))) size <<= 1u;
        ringLeft_.assign(size, 0.0f);
        ringRight_.assign(size, 0.0f);
        scratchLeft_.assign(size_t(kBlockFrames), 0.0f);
        scratchRight_.assign(size_t(kBlockFrames), 0.0f);
        resend_ = true;
        {
            std::lock_guard<std::mutex> guard(settingsLock_);
            wanted_.sampleRate = sampleRate;
            ReportLatency(wanted_.limiter, sampleRate);
        }
        loader_.notify();
    }

    // One block of delay, plus the limiter's lookahead; the host's delay
    // compensation keeps notes on the grid.
    void ReportLatency(bool limiter, double sampleRate) {
        setLatencySamples(quantum_ + (limiter ? juce::roundToInt(kLookaheadMs * sampleRate / 1000.0) : 0));
    }

    void releaseResources() override {}

    void reset() override {
        if (const SVMS_Session s = session_.load()) api_.reset(s);
        resend_ = true;
    }

    // Loader thread: builds a session for the wanted settings when they
    // differ from the live one, then swaps it in. Loading a big SoundFont
    // takes seconds, so it never runs on the host's threads; the plugin is
    // silent until the session is ready. The audio thread may still be inside
    // the old session: the DLL serializes calls per session, and a render on a
    // destroyed token returns without writing.
    void LoadWanted() {
        Settings wanted;
        {
            std::lock_guard<std::mutex> guard(settingsLock_);
            wanted = wanted_;
        }
        if (!apiReady_ || wanted.sampleRate <= 0.0 || (built_ && wanted == *built_)) return;
        built_ = wanted;

        SVMS_Session fresh = 0u;
        const bool fromConfig = wanted.soundFont.isEmpty();
        const juce::String path = fromConfig ? ConfiguredSoundFont() : wanted.soundFont;
        const juce::String name = juce::File(path).getFileName() + (fromConfig ? " (SVMS default)" : "");
        if (path.isEmpty()) {
            SetStatus("Load a SoundFont (none is set in the SVMS configurator)");
        } else {
            SetStatus("Loading " + name + "...");
            SVMS_OfflineSessionConfig config{};
            config.struct_size = sizeof(config);
            config.struct_version = SVMS_STRUCT_VERSION_1;
            config.session_kind = SVMS_SESSION_OFFLINE_RENDER;
            config.sample_rate = uint32_t(wanted.sampleRate + 0.5);
            config.max_voices = wanted.voices;
            config.render_threads = wanted.threads;
            config.gpu_api = wanted.gpu;
            config.shards = (wanted.voices + kVoicesPerCore - 1u) / kVoicesPerCore;
            config.max_block_frames = uint32_t(kBlockFrames);
            config.render_backend = SVMS_RENDER_BACKEND_AUTO;
            config.limiter_enabled = wanted.limiter ? 1u : 0u;
            config.limiter_algorithm = SVMS_LIMITER_CLASSIC;
            config.master_volume = 1.0f;
            config.limiter_threshold = 0.95f;
            config.limiter_lookahead_ms = kLookaheadMs;
            config.limiter_attack_ms = 0.5f;
            config.limiter_release_ms = 100.0f;
            const SVMS_Result result = api_.create_offline_session(&config, path.toRawUTF8(), &fresh);
            if (result != SVMS_RESULT_OK) {
                fresh = 0u;
                SetStatus("Could not load " + name + " (error " + juce::String(int(result)) + ")");
            } else {
                SetStatus(name);
                ReportLatency(wanted.limiter, wanted.sampleRate);
            }
        }
        const SVMS_Session old = session_.exchange(fresh);
        resend_ = true;
        if (old) api_.destroy_session(old);
    }

    // ── Audio ───────────────────────────────────────────────────────────

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override {
        return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override {
        juce::ScopedNoDenormals noDenormals;
        buffer.clear();
        const int frames = buffer.getNumSamples();
        if (resend_.exchange(false)) {
            ForgetSentControls();
            events_.clear();
            received_ = rendered_ = 0u;
            own_ = {};
        }
        const SVMS_Session session = session_.load();
        if (!session || frames <= 0 || ringLeft_.empty()) return;
        const uint64_t quantum = uint64_t(quantum_);
        if (size_t(quantum + uint64_t(frames)) > ringLeft_.size()) {   // a call longer than announced
            size_t size = ringLeft_.size();
            while (size < size_t(quantum + uint64_t(frames))) size <<= 1u;
            std::vector<float> left(size), right(size);
            for (uint64_t f = received_ > quantum ? received_ - quantum : 0u; f < rendered_; ++f) {
                left[f & (size - 1u)] = ringLeft_[f & (ringLeft_.size() - 1u)];
                right[f & (size - 1u)] = ringRight_[f & (ringRight_.size() - 1u)];
            }
            ringLeft_.swap(left);
            ringRight_.swap(right);
        }

        // Event offsets count from the first frame not yet rendered.
        const uint32_t callBase = uint32_t(received_ - rendered_);
        queueAt_ = callBase;
        QueueControlChanges();
        for (const auto meta : midi) {
            const juce::uint8* data = meta.data;
            const int size = meta.numBytes;
            // Channel messages only; the offline session ignores system messages.
            if (size < 1 || size > 3 || data[0] < 0x80u || data[0] >= 0xf0u) continue;
            uint32_t packed = data[0];
            if (size > 1) packed |= uint32_t(data[1]) << 8u;
            if (size > 2) packed |= uint32_t(data[2]) << 16u;
            const uint32_t at = callBase + uint32_t(std::clamp(meta.samplePosition, 0, frames - 1));
            events_.push_back({at, packed, {0u, 0u}});
            if ((data[0] & 0xf0u) >= 0xa0u) Remember(packed);
            const int kind = OwnKind(packed);
            if (kind >= 0 && (data[0] & 15u) != 0u) own_[size_t(kind)] |= 1u << (data[0] & 15u);
            // FL Studio sends its channel Pitch knob, volume and pan, its
            // stop-time All Notes Off and the pitch bend range RPN on MIDI
            // channel 1 only, while notes arrive on the channel of their
            // piano-roll colour. A channel that has sent its own bends, volume
            // or pan (a MIDI Out channel set to it, say) keeps them; All Notes
            // Off still reaches every channel.
            if (bendAll_.load(std::memory_order_relaxed) && (packed & 15u) == 0u &&
                (kind >= 0 || IsNotesOff(packed))) {
                for (uint32_t c = 1; c < uint32_t(kChannels); ++c)
                    if (kind < 0 || !(own_[size_t(kind)] & (1u << c))) events_.push_back({at, packed | c, {0u, 0u}});
            }
        }
        const uint64_t callStart = received_;
        received_ += uint64_t(frames);

        // Render every whole block whose events have all arrived.
        const size_t mask = ringLeft_.size() - 1u;
        size_t next = 0;
        while (rendered_ + quantum <= received_) {
            const size_t first = next;
            while (next < events_.size() && events_[next].frame_offset < uint32_t(quantum)) ++next;
            api_.render_offline(session, events_.data() + first, uint32_t(next - first),
                                scratchLeft_.data(), scratchRight_.data(), uint32_t(quantum));
            for (size_t i = next; i < events_.size(); ++i) events_[i].frame_offset -= uint32_t(quantum);
            for (uint64_t i = 0; i < quantum; ++i) {
                ringLeft_[(rendered_ + i) & mask] = scratchLeft_[size_t(i)];
                ringRight_[(rendered_ + i) & mask] = scratchRight_[size_t(i)];
            }
            rendered_ += quantum;
        }
        events_.erase(events_.begin(), events_.begin() + std::ptrdiff_t(next));

        // Output lags the input by one block.
        float* left = buffer.getWritePointer(0);
        float* right = buffer.getWritePointer(1);
        for (int i = 0; i < frames; ++i) {
            const uint64_t f = callStart + uint64_t(i);
            if (f < quantum) continue;
            left[i] = ringLeft_[(f - quantum) & mask];
            right[i] = ringRight_[(f - quantum) & mask];
        }
    }

    // ── Settings shown in the editor ────────────────────────────────────

    juce::String SoundFont() { std::lock_guard<std::mutex> g(settingsLock_); return wanted_.soundFont; }
    uint32_t Voices() { std::lock_guard<std::mutex> g(settingsLock_); return wanted_.voices; }
    uint32_t Threads() { std::lock_guard<std::mutex> g(settingsLock_); return wanted_.threads; }
    bool Limiter() { std::lock_guard<std::mutex> g(settingsLock_); return wanted_.limiter; }
    uint32_t Gpu() { std::lock_guard<std::mutex> g(settingsLock_); return wanted_.gpu; }

    // An empty SoundFont means "the one set in the SVMS configurator".
    void SetSettings(const juce::String& soundFont, uint32_t voices, uint32_t threads, bool limiter, uint32_t gpu) {
        {
            std::lock_guard<std::mutex> guard(settingsLock_);
            wanted_.soundFont = soundFont;
            wanted_.voices = voices;
            wanted_.threads = threads;
            wanted_.limiter = limiter;
            wanted_.gpu = gpu;
        }
        loader_.notify();
    }

    // The last few controller, bend, program and pressure messages from the
    // host, newest first, so the editor shows what actually arrives.
    juce::String RecentControls() {
        const uint32_t count = recentCount_.load();
        juce::StringArray lines;
        for (uint32_t i = 0; i < std::min<uint32_t>(count, uint32_t(kRecent)); ++i) {
            const uint32_t m = recent_[(count - 1u - i) % kRecent].load(std::memory_order_relaxed);
            const int status = int(m & 0xf0u), channel = int(m & 15u) + 1;
            const int d1 = int((m >> 8u) & 127u), d2 = int((m >> 16u) & 127u);
            const juce::String ch = " ch" + juce::String(channel);
            switch (status) {
            case 0xa0: lines.add("Poly AT" + ch); break;
            case 0xb0: lines.add("CC" + juce::String(d1) + ch + " = " + juce::String(d2)); break;
            case 0xc0: lines.add("Program" + ch + " = " + juce::String(d1)); break;
            case 0xd0: lines.add("Pressure" + ch + " = " + juce::String(d1)); break;
            case 0xe0: lines.add("Bend" + ch + " = " + juce::String(((d2 << 7) | d1) - 8192)); break;
            default: break;
            }
        }
        return lines.isEmpty() ? juce::String("No controller or pitch bend messages received yet")
                               : "Received: " + lines.joinIntoString(",  ");
    }

    juce::String Status() {
        juce::String text;
        {
            const juce::ScopedLock guard(statusLock_);
            text = status_;
        }
        const SVMS_Session s = session_.load();
        SVMS_OfflineTelemetry t{};
        t.struct_size = sizeof(t);
        t.struct_version = SVMS_STRUCT_VERSION_1;
        if (s && api_.get_offline_telemetry && api_.get_offline_telemetry(s, &t) == SVMS_RESULT_OK)
            text << "   |   " << int(t.active_voices) << " voices";
        return text;
    }

    // ── State ───────────────────────────────────────────────────────────

    void getStateInformation(juce::MemoryBlock& dest) override {
        juce::ValueTree state = params_.copyState();
        {
            std::lock_guard<std::mutex> guard(settingsLock_);
            state.setProperty("soundfont", wanted_.soundFont, nullptr);
            state.setProperty("voices", int(wanted_.voices), nullptr);
            state.setProperty("threads", int(wanted_.threads), nullptr);
            state.setProperty("limiter", wanted_.limiter, nullptr);
            state.setProperty("gpu", int(wanted_.gpu), nullptr);
            state.setProperty("bend_all", bendAll_.load(), nullptr);
        }
        if (auto xml = state.createXml()) copyXmlToBinary(*xml, dest);
    }

    void setStateInformation(const void* data, int size) override {
        auto xml = getXmlFromBinary(data, size);
        if (!xml || !xml->hasTagName(params_.state.getType())) return;
        const juce::ValueTree state = juce::ValueTree::fromXml(*xml);
        params_.replaceState(state);
        bendAll_ = bool(state.getProperty("bend_all", true));
        SetSettings(state.getProperty("soundfont", "").toString(),
                    uint32_t(int(state.getProperty("voices", 4096))),
                    uint32_t(int(state.getProperty("threads", 2))),
                    bool(state.getProperty("limiter", true)),
                    uint32_t(int(state.getProperty("gpu", 0))));
    }

    // ── Boilerplate ─────────────────────────────────────────────────────

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout Layout() {
        juce::AudioProcessorValueTreeState::ParameterLayout layout;
        for (int c = 0; c < kChannels; ++c)
            for (int k = 0; k < kControlCount; ++k) {
                const ControlInfo& info = kControls[size_t(k)];
                layout.add(std::make_unique<juce::AudioParameterInt>(
                    juce::ParameterID{ParamId(c, k), 1},
                    "Ch " + juce::String(c + 1) + " " + info.name, 0, info.max, info.initial));
            }
        return layout;
    }

    void LoadEngine() {
        const juce::File dll = juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                                   .getSiblingFile("SVMSAPI.dll");
        if (!engine_.open(dll.getFullPathName())) {
            SetStatus("SVMSAPI.dll is missing from " + dll.getParentDirectory().getFullPathName());
            return;
        }
        using GetInterfaceFn = SVMS_Result(SVMS_CALL*)(uint32_t, uint32_t, SVMS_Interface*);
        auto getInterface = reinterpret_cast<GetInterfaceFn>(engine_.getFunction("SVMS_GetInterface"));
        constexpr uint32_t needed = uint32_t(offsetof(SVMS_Interface, get_offline_telemetry) + sizeof(void*));
        if (!getInterface || getInterface(SVMS_ABI_VERSION_1, sizeof(api_), &api_) != SVMS_RESULT_OK ||
            api_.struct_size < needed || !(api_.capabilities & SVMS_CAP_ISOLATED_OFFLINE_SESSIONS)) {
            SetStatus("SVMSAPI.dll is too old for the plugin");
            return;
        }
        apiReady_ = true;
        SetStatus("Waiting for the host to start audio");
    }

    // synth.soundfont from the SVMS configurator's config.json, else the
    // first entry of its SoundFont stack.
    static juce::String ConfiguredSoundFont() {
        const juce::File file = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                                    .getChildFile("SuperVirtualMIDISynth").getChildFile("config.json");
        const juce::var synth = juce::JSON::parse(file)["synth"];
        juce::String path = synth["soundfont"].toString();
        if (path.isEmpty() && synth["soundfonts"].size() > 0) path = synth["soundfonts"][0].toString();
        return juce::File::isAbsolutePath(path) && juce::File(path).existsAsFile() ? path : juce::String();
    }

    void SetStatus(const juce::String& text) {
        const juce::ScopedLock guard(statusLock_);
        status_ = text;
    }

    // A fresh or reset engine sits at the GM power-on values.
    void ForgetSentControls() {
        for (auto& channel : sent_)
            for (int k = 0; k < kControlCount; ++k) channel[size_t(k)] = kControls[size_t(k)].initial;
    }

    void QueueControlChanges() {
        for (uint32_t c = 0; c < uint32_t(kChannels); ++c) {
            auto& sent = sent_[c];
            auto& values = values_[c];
            bool program = false;
            for (int k = 0; k < kControlCount; ++k) {
                const int value = juce::roundToInt(values[size_t(k)]->load());
                if (value == sent[size_t(k)]) continue;
                sent[size_t(k)] = value;
                const uint32_t v = uint32_t(value);
                switch (k) {
                case kVolume:
                    Queue(Pack(0xb0u | c, 7u, v));
                    if (c != 0u) own_[kOwnVolume] |= 1u << c;
                    break;
                case kPan:
                    Queue(Pack(0xb0u | c, 10u, v));
                    if (c != 0u) own_[kOwnPan] |= 1u << c;
                    break;
                case kExpression: Queue(Pack(0xb0u | c, 11u, v)); break;
                case kModulation: Queue(Pack(0xb0u | c, 1u, v)); break;
                case kSustain: Queue(Pack(0xb0u | c, 64u, v ? 127u : 0u)); break;
                case kBend:
                    Queue(Pack(0xe0u | c, v & 127u, v >> 7u));
                    if (c != 0u) own_[kOwnBend] |= 1u << c;
                    break;
                case kBank: Queue(Pack(0xb0u | c, 0u, v)); program = true; break;  // takes effect on the next program change
                case kProgram: program = true; break;
                default: break;
                }
            }
            if (program) Queue(Pack(0xc0u | c, uint32_t(sent[kProgram])));
        }
    }

    void Queue(uint32_t packed) { events_.push_back({queueAt_, packed, {0u, 0u}}); }

    juce::AudioProcessorValueTreeState params_;
    std::array<std::array<std::atomic<float>*, kControlCount>, kChannels> values_{};
    std::array<std::array<int, kControlCount>, kChannels> sent_{};
    std::vector<SVMS_OfflineEvent> events_;   // offsets from rendered_
    static constexpr float kLookaheadMs = 3.0f;
    int quantum_ = 512;
    uint64_t received_ = 0, rendered_ = 0;     // host frames taken in / engine frames rendered
    uint32_t queueAt_ = 0;
    // Channels that have sent their own bends / volume / pan since the last reset.
    enum { kOwnBend, kOwnVolume, kOwnPan };
    std::array<uint32_t, 3> own_{};
    std::vector<float> ringLeft_, ringRight_, scratchLeft_, scratchRight_;
    std::atomic<bool> resend_{true};
    static constexpr int kRecent = 5;
    std::array<std::atomic<uint32_t>, kRecent> recent_{};
    std::atomic<uint32_t> recentCount_{0u};
    void Remember(uint32_t packed) {
        const uint32_t n = recentCount_.load(std::memory_order_relaxed);
        recent_[n % kRecent].store(packed, std::memory_order_relaxed);
        recentCount_.store(n + 1u, std::memory_order_release);
    }

    juce::DynamicLibrary engine_;  // never closed: SVMSAPI.dll pins itself in the process
    SVMS_Interface api_{};
    bool apiReady_ = false;
    std::atomic<SVMS_Session> session_{0u};

public:
    std::atomic<bool> bendAll_{true};

private:
    // Channel-1 pitch bend, the RPN controllers that set its range, and All
    // Sound Off / All Notes Off.
    // Which channel-1 message kind is copied to the other channels: -1 for none.
    static int OwnKind(uint32_t packed) {
        if ((packed & 0xf0u) == 0xe0u) return kOwnBend;
        if ((packed & 0xf0u) != 0xb0u) return -1;
        switch ((packed >> 8u) & 127u) {
        case 101u: case 100u: case 6u: case 38u: return kOwnBend;  // pitch bend range RPN
        case 7u: return kOwnVolume;
        case 10u: return kOwnPan;
        default: return -1;
        }
    }
    static bool IsNotesOff(uint32_t packed) {
        const uint32_t controller = (packed >> 8u) & 127u;
        return (packed & 0xf0u) == 0xb0u && (controller == 120u || controller == 123u);
    }

    struct Settings {
        juce::String soundFont;
        uint32_t voices = 4096u;
        uint32_t threads = 2u;
        bool limiter = true;
        uint32_t gpu = 0u;   // off
        double sampleRate = 0.0;
        bool operator==(const Settings&) const = default;
    };
    std::mutex settingsLock_;
    Settings wanted_;
    std::optional<Settings> built_;  // loader thread only

    juce::CriticalSection statusLock_;
    juce::String status_;

    Loader loader_{[this] { LoadWanted(); }};
};

// ── Editor ──────────────────────────────────────────────────────────────

class Editor final : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit Editor(Processor& processor) : AudioProcessorEditor(processor), processor_(processor) {
        addAndMakeVisible(load_);
        load_.onClick = [this] { ChooseSoundFont(); };

        for (size_t i = 0; i < kVoiceChoices.size(); ++i)
            voices_.addItem(juce::String(kVoiceChoices[i]) + " voices", int(i) + 1);
        for (size_t i = 0; i < kThreadChoices.size(); ++i)
            threads_.addItem(kThreadChoices[i] ? juce::String(kThreadChoices[i]) + " threads"
                                               : juce::String("Auto threads"), int(i) + 1);
        SelectChoice(voices_, kVoiceChoices, processor.Voices());
        SelectChoice(threads_, kThreadChoices, processor.Threads());
        for (size_t i = 0; i < kGpuChoices.size(); ++i) gpu_.addItem(kGpuNames[i], int(i) + 1);
        SelectChoice(gpu_, kGpuChoices, processor.Gpu());
        gpu_.setTooltip("Worth it with tens of thousands of voices; a GPU that cannot start leaves it on the CPU.");
        limiter_.setToggleState(processor.Limiter(), juce::dontSendNotification);
        voices_.onChange = threads_.onChange = gpu_.onChange = limiter_.onClick = [this] { Apply(processor_.SoundFont()); };
        addAndMakeVisible(gpu_);
        addAndMakeVisible(voices_);
        addAndMakeVisible(threads_);
        addAndMakeVisible(limiter_);
        bendAll_.setToggleState(processor.bendAll_.load(), juce::dontSendNotification);
        bendAll_.onClick = [this] { processor_.bendAll_ = bendAll_.getToggleState(); };
        addAndMakeVisible(bendAll_);

        status_.setJustificationType(juce::Justification::centredLeft);
        addAndMakeVisible(status_);
        hint_.setText("Automate per-channel volume, pan, expression, modulation, sustain, "
                      "pitch bend, bank and program from the host's parameter list.",
                      juce::dontSendNotification);
        hint_.setFont(juce::FontOptions(13.0f));
        hint_.setColour(juce::Label::textColourId, juce::Colours::grey);
        addAndMakeVisible(hint_);
        controls_.setFont(juce::FontOptions(13.0f));
        addAndMakeVisible(controls_);

        setSize(520, 256);
        timerCallback();
        startTimerHz(4);
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(getLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId));
        g.setColour(juce::Colours::white);
        g.setFont(juce::FontOptions(20.0f, juce::Font::bold));
        g.drawText("SuperVirtualMIDISynth", 14, 10, 400, 26, juce::Justification::centredLeft);
    }

    void resized() override {
        load_.setBounds(14, 46, 150, 28);
        voices_.setBounds(174, 46, 130, 28);
        threads_.setBounds(312, 46, 110, 28);
        limiter_.setBounds(430, 46, 80, 28);
        gpu_.setBounds(14, 82, 150, 26);
        status_.setBounds(14, 112, getWidth() - 28, 24);
        bendAll_.setBounds(10, 136, 440, 24);
        controls_.setBounds(14, 166, getWidth() - 28, 22);
        hint_.setBounds(14, 194, getWidth() - 28, 44);
    }

private:
    template <size_t N>
    static void SelectChoice(juce::ComboBox& box, const std::array<uint32_t, N>& choices, uint32_t value) {
        const auto it = std::find(choices.begin(), choices.end(), value);
        box.setSelectedId(it == choices.end() ? 1 : int(it - choices.begin()) + 1, juce::dontSendNotification);
    }

    void ChooseSoundFont() {
        chooser_ = std::make_unique<juce::FileChooser>("Choose a SoundFont",
                                                       juce::File(processor_.SoundFont()), "*.sf2;*.sfz");
        chooser_->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [this](const juce::FileChooser& chooser) {
                                  const juce::File file = chooser.getResult();
                                  if (file.existsAsFile()) Apply(file.getFullPathName());
                              });
    }

    void Apply(const juce::String& soundFont) {
        status_.setText("Loading...", juce::dontSendNotification);
        processor_.SetSettings(soundFont,
                               kVoiceChoices[size_t(std::max(voices_.getSelectedId(), 1) - 1)],
                               kThreadChoices[size_t(std::max(threads_.getSelectedId(), 1) - 1)],
                               limiter_.getToggleState(),
                               kGpuChoices[size_t(std::max(gpu_.getSelectedId(), 1) - 1)]);
        timerCallback();
    }

    void timerCallback() override {
        status_.setText(processor_.Status(), juce::dontSendNotification);
        controls_.setText(processor_.RecentControls(), juce::dontSendNotification);
    }

    Processor& processor_;
    juce::TextButton load_{"Load SoundFont..."};
    juce::ComboBox voices_;
    juce::ComboBox threads_;
    juce::ComboBox gpu_;
    juce::TooltipWindow tooltips_{this};
    juce::ToggleButton limiter_{"Limiter"};
    juce::ToggleButton bendAll_{"Channel 1 pitch bend, volume, pan and all-notes-off reach all 16 channels"};
    juce::Label status_;
    juce::Label hint_;
    juce::Label controls_;
    std::unique_ptr<juce::FileChooser> chooser_;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }

} // namespace

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
