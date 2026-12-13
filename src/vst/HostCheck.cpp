// Loads the built VST3 the way a DAW does and checks that it plays:
//   svms_vst_check <SuperVirtualMIDISynth.vst3> <soundfont.sf2>
// A note-on at frame 100 must start sounding at frame 100 plus the reported
// latency (nothing before it), and channel 2's Volume parameter at 0 must
// silence a note on channel 2. A full pitch bend up, from the MIDI pitch wheel
// and from the channel's Pitch Bend parameter, must raise the pitch 2 semitones,
// also for a note started under the bend and for a channel-1 bend (FL's channel
// Pitch knob) on a channel-5 note; a channel that sent its own bends ignores it.
// Channel 1's volume reaches the other channels the same way.
// The same notes sent in calls a few frames long (FL Studio starts a call at
// every note) must give exactly the output of 512-frame calls.

#include <juce_audio_processors/juce_audio_processors.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

namespace {

struct Run {
    int onset = -1;  // first non-silent frame
    double energy = 0.0;
};

Run Play(juce::AudioPluginInstance& plugin, int channel, int blocks) {
    constexpr int kBlock = 512;
    juce::AudioBuffer<float> buffer(2, kBlock);
    Run run;
    for (int b = 0; b < blocks; ++b) {
        juce::MidiBuffer midi;
        if (b == 0) midi.addEvent(juce::MidiMessage::noteOn(channel, 60, juce::uint8(100)), 100);
        if (b == blocks / 2) midi.addEvent(juce::MidiMessage::noteOff(channel, 60), 0);
        plugin.processBlock(buffer, midi);
        for (int f = 0; f < kBlock; ++f) {
            const float l = buffer.getSample(0, f), r = buffer.getSample(1, f);
            if (run.onset < 0 && (l != 0.0f || r != 0.0f)) run.onset = b * kBlock + f;
            run.energy += double(l) * l + double(r) * r;
        }
    }
    return run;
}

// Fundamental period in frames of the left channel, by normalized autocorrelation.
double Period(const std::vector<float>& x) {
    int best = 0;
    double bestScore = 0.0;
    const int window = int(x.size()) - 1200;
    for (int lag = 40; lag < 1200; ++lag) {
        double num = 0.0, a = 0.0, b = 0.0;
        for (int i = 0; i < window; ++i) {
            num += double(x[size_t(i)]) * x[size_t(i + lag)];
            a += double(x[size_t(i)]) * x[size_t(i)];
            b += double(x[size_t(i + lag)]) * x[size_t(i + lag)];
        }
        const double score = num / std::sqrt(a * b + 1e-30);
        if (score > bestScore * 1.02) { bestScore = score; best = lag; }  // first clear peak wins over octave errors
    }
    return best;
}

// Renders `blocks` blocks, returning the left channel of the last `keep`.
std::vector<float> Capture(juce::AudioPluginInstance& plugin, juce::MidiBuffer first, int blocks, int keep) {
    juce::AudioBuffer<float> buffer(2, 512);
    std::vector<float> out;
    for (int b = 0; b < blocks; ++b) {
        juce::MidiBuffer none;
        plugin.processBlock(buffer, b == 0 ? first : none);
        if (b >= blocks - keep) out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + 512);
    }
    return out;
}

juce::AudioProcessorParameter* FindParameter(juce::AudioPluginInstance& plugin, const juce::String& name) {
    for (auto* p : plugin.getParameters())
        if (p->getName(64) == name) return p;
    return nullptr;
}

} // namespace

// Creates an instance with the given settings, waits until its SoundFont
// sounds, then lets the probe note die out.
std::unique_ptr<juce::AudioPluginInstance> Load(juce::VST3PluginFormat& format, const juce::PluginDescription& type,
                                                const juce::String& soundFont, bool limiter, const char* name,
                                                uint32_t gpu = 0, int voices = 4096) {
    juce::String error;
    auto plugin = format.createInstanceFromDescription(type, 48000.0, 512, error);
    if (!plugin) {
        std::printf("FAIL: %s\n", error.toRawUTF8());
        return nullptr;
    }
    juce::XmlElement state("SVMS");
    state.setAttribute("soundfont", soundFont);
    state.setAttribute("voices", voices);
    state.setAttribute("threads", 2);
    state.setAttribute("limiter", limiter ? 1 : 0);
    state.setAttribute("gpu", int(gpu));
    juce::MemoryBlock component;
    juce::AudioProcessor::copyXmlToBinary(state, component);
    // The JUCE VST3 host wraps the plugin's own state block like this.
    juce::XmlElement wrapped("VST3PluginState");
    wrapped.createNewChildElement("IComponent")->addTextElement(component.toBase64Encoding());
    juce::MemoryBlock data;
    juce::AudioProcessor::copyXmlToBinary(wrapped, data);
    plugin->setStateInformation(data.getData(), int(data.getSize()));
    plugin->prepareToPlay(48000.0, 512);

    juce::AudioBuffer<float> buffer(2, 512);
    juce::MidiBuffer none;
    // The SoundFont loads on a background thread: poke a note on channel 16
    // until it sounds, then let it die out.
    const auto started = juce::Time::getMillisecondCounterHiRes();
    bool loaded = false;
    while (!loaded && juce::Time::getMillisecondCounterHiRes() - started < 120000.0) {
        juce::MidiBuffer probe;
        probe.addEvent(juce::MidiMessage::noteOn(16, 60, juce::uint8(100)), 0);
        plugin->processBlock(buffer, probe);
        for (int b = 0; b < 4 && !loaded; ++b) {
            plugin->processBlock(buffer, none);
            loaded = buffer.getMagnitude(0, 512) > 0.0f;
        }
        juce::MessageManager::getInstance()->runDispatchLoopUntil(20);  // latency updates arrive here
    }
    std::printf("%-12s loaded in %.1f s\n", name,
                (juce::Time::getMillisecondCounterHiRes() - started) / 1000.0);
    if (!loaded) {
        std::printf("FAIL: no sound\n");
        return nullptr;
    }
    juce::MidiBuffer off;
    off.addEvent(juce::MidiMessage::allNotesOff(16), 0);
    plugin->processBlock(buffer, off);
    for (int b = 0; b < 500; ++b) plugin->processBlock(buffer, none);

    return plugin;
}

// Plays the same notes in 512-frame calls and in calls a few frames long (FL
// Studio starts a call at every note); the output must not change.
bool SlicedCallsMatch(juce::VST3PluginFormat& format, const juce::PluginDescription& type, const juce::String& soundFont) {
    auto whole = Load(format, type, soundFont, true, "whole calls");
    auto sliced = Load(format, type, soundFont, true, "tiny calls");
    if (!whole || !sliced) return false;
    struct Note { int frame; juce::MidiMessage message; };
    std::vector<Note> notes;
    for (int i = 0; i < 64; ++i) {
        const int at = 37 + i * 731, channel = 1 + i % 16, key = 40 + (i * 7) % 40;
        notes.push_back({at, juce::MidiMessage::noteOn(channel, key, juce::uint8(90))});
        notes.push_back({at + 1500 + i % 5, juce::MidiMessage::noteOff(channel, key)});
    }
    std::sort(notes.begin(), notes.end(), [](const Note& a, const Note& b) { return a.frame < b.frame; });
    const int total = 64 * 731 + 9600;
    auto render = [&](juce::AudioPluginInstance& plugin, auto nextSize) {
        std::vector<float> out;
        size_t n = 0;
        for (int pos = 0; pos < total;) {
            const int size = std::min(nextSize(pos), total - pos);
            juce::AudioBuffer<float> buffer(2, size);
            juce::MidiBuffer midi;
            for (; n < notes.size() && notes[n].frame < pos + size; ++n)
                midi.addEvent(notes[n].message, notes[n].frame - pos);
            plugin.processBlock(buffer, midi);
            out.insert(out.end(), buffer.getReadPointer(0), buffer.getReadPointer(0) + size);
            pos += size;
        }
        return out;
    };
    const std::vector<float> a = render(*whole, [](int) { return 512; });
    int step = 0;
    const std::vector<float> b = render(*sliced, [&](int) { static const int sizes[] = {1, 7, 31, 64, 3, 200, 13, 90}; return sizes[step++ % 8]; });
    double peak = 0.0, diff = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        peak = std::max(peak, double(std::abs(a[i])));
        diff = std::max(diff, double(std::abs(a[i] - b[i])));
    }
    const bool same = peak > 1e-3 && diff == 0.0;
    std::printf("tiny calls   peak %.3f, largest difference from 512-frame calls %.3g (%s)\n", peak, diff,
                same ? "ok" : "FAIL");
    return same;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: svms_vst_check <plugin.vst3> <soundfont>\n");
        return 2;
    }
    juce::ScopedJuceInitialiser_GUI juce;
    juce::VST3PluginFormat format;
    juce::OwnedArray<juce::PluginDescription> types;
    format.findAllTypesForFile(types, juce::String::fromUTF8(argv[1]));
    if (types.isEmpty()) {
        std::printf("FAIL: no plugin in %s\n", argv[1]);
        return 1;
    }
    bool ok = true;
    // An empty SoundFont is the plugin's "use the SVMS configurator's" default.
    struct Case { const char* name; juce::String soundFont; bool limiter; };
    for (const Case& test : {Case{"limiter off", juce::String::fromUTF8(argv[2]), false},
                             Case{"limiter on", juce::String::fromUTF8(argv[2]), true},
                             Case{"svms default", {}, true}}) {
        auto plugin = Load(format, *types[0], test.soundFont, test.limiter, test.name);
        if (!plugin) { ok = false; continue; }
        juce::AudioBuffer<float> buffer(2, 512);
        juce::MidiBuffer none;

        const int latency = plugin->getLatencySamples();
        const Run loud = Play(*plugin, 1, 40);
        if (auto* volume = FindParameter(*plugin, "Ch 2 Volume")) volume->setValueNotifyingHost(0.0f);
        else { std::printf("FAIL: no 'Ch 2 Volume' parameter\n"); ok = false; }
        // Lets the parameter change reach the plugin and channel 1's release
        // and reverb tail die out before the measured note.
        for (int b = 0; b < 500; ++b) plugin->processBlock(buffer, none);
        const Run quiet = Play(*plugin, 2, 40);

        const bool onsetOk = loud.onset == 100 + latency;
        const bool quietOk = loud.energy > 1e-3 && quiet.energy < loud.energy * 1e-6;
        std::printf("%-12s latency %d onset %d (%s), energy ch1 %.3f ch2@vol0 %.3g (%s)\n",
                    test.name, latency, loud.onset, onsetOk ? "ok" : "FAIL",
                    loud.energy, quiet.energy, quietOk ? "ok" : "FAIL");
        ok = ok && onsetOk && quietOk;

        // Pitch: a full bend up (default range 2 semitones) must raise the pitch
        // by about 2^(2/12) = 1.122, from a MIDI pitch wheel and from the
        // channel's Pitch Bend parameter.
        juce::MidiBuffer on;
        on.addEvent(juce::MidiMessage::noteOn(3, 57, juce::uint8(100)), 0);
        const double base = Period(Capture(*plugin, on, 12, 8));
        juce::MidiBuffer wheel;
        wheel.addEvent(juce::MidiMessage::pitchWheel(3, 16383), 0);
        const double bentWheel = Period(Capture(*plugin, wheel, 6, 4));
        juce::MidiBuffer centre;
        centre.addEvent(juce::MidiMessage::pitchWheel(3, 8192), 0);
        Capture(*plugin, centre, 2, 1);
        auto* bendParam = FindParameter(*plugin, "Ch 3 Pitch Bend");
        if (bendParam) bendParam->setValueNotifyingHost(1.0f);
        const double bentParam = Period(Capture(*plugin, {}, 6, 4));
        if (bendParam) bendParam->setValueNotifyingHost(8192.0f / 16383.0f);
        // A note that starts while the wheel is already bent must start bent too.
        juce::MidiBuffer before;
        before.addEvent(juce::MidiMessage::noteOff(3, 57), 0);
        before.addEvent(juce::MidiMessage::pitchWheel(3, 16383), 0);
        Capture(*plugin, before, 200, 1);
        juce::MidiBuffer late;
        late.addEvent(juce::MidiMessage::noteOn(3, 57, juce::uint8(100)), 0);
        const double bentLate = Period(Capture(*plugin, late, 12, 8));
        juce::MidiBuffer reset;
        reset.addEvent(juce::MidiMessage::pitchWheel(3, 8192), 0);
        Capture(*plugin, reset, 2, 1);
        // Channel 3 has sent bends of its own, so a channel-1 bend (FL's
        // channel Pitch knob) must leave its note alone.
        juce::MidiBuffer knob;
        knob.addEvent(juce::MidiMessage::pitchWheel(1, 16383), 0);
        const double ownKnob = Period(Capture(*plugin, knob, 6, 4));
        juce::MidiBuffer knobBack;
        knobBack.addEvent(juce::MidiMessage::pitchWheel(1, 8192), 0);
        Capture(*plugin, knobBack, 2, 1);
        const double ownRatio = base / std::max(ownKnob, 1.0);
        std::printf("%-12s channel-1 bend on a channel-3 note with its own bends: ratio %.3f (%s)\n", test.name,
                    ownRatio, std::abs(ownRatio - 1.0) < 0.03 ? "ok" : "FAIL");
        ok = ok && std::abs(ownRatio - 1.0) < 0.03;
        // FL's stop-time All Notes Off arrives on channel 1; it must release the
        // channel-3 note as well.
        juce::MidiBuffer stop;
        stop.addEvent(juce::MidiMessage::allNotesOff(1), 0);
        const std::vector<float> after = Capture(*plugin, stop, 600, 4);
        float tail = 0.0f;
        for (float v : after) tail = std::max(tail, std::abs(v));
        std::printf("%-12s channel-1 all-notes-off releases a channel-3 note: peak %.3g (%s)\n", test.name, tail,
                    tail < 1e-4f ? "ok" : "FAIL");
        ok = ok && tail < 1e-4f;
        // A channel that never sent a bend follows channel 1 (the plugin's default).
        juce::MidiBuffer knobOn;
        knobOn.addEvent(juce::MidiMessage::pitchWheel(1, 16383), 0);
        knobOn.addEvent(juce::MidiMessage::noteOn(5, 57, juce::uint8(100)), 0);
        const double bentKnob = Period(Capture(*plugin, knobOn, 12, 8));
        juce::MidiBuffer knobOff;
        knobOff.addEvent(juce::MidiMessage::noteOff(5, 57), 0);
        knobOff.addEvent(juce::MidiMessage::pitchWheel(1, 8192), 0);
        Capture(*plugin, knobOff, 600, 1);
        const double knobRatio = base / std::max(bentKnob, 1.0);
        std::printf("%-12s channel-1 bend on a channel-5 note: ratio %.3f (%s)\n", test.name, knobRatio,
                    std::abs(knobRatio - 1.1225) < 0.03 ? "ok" : "FAIL");
        ok = ok && std::abs(knobRatio - 1.1225) < 0.03;
        const double lateRatio = base / std::max(bentLate, 1.0);
        std::printf("%-12s note started under a full bend: ratio %.3f (%s)\n", test.name, lateRatio,
                    std::abs(lateRatio - 1.1225) < 0.03 ? "ok" : "FAIL");
        ok = ok && std::abs(lateRatio - 1.1225) < 0.03;
        const double wheelRatio = base / std::max(bentWheel, 1.0);
        const double paramRatio = base / std::max(bentParam, 1.0);
        const bool pitchOk = std::abs(wheelRatio - 1.1225) < 0.03 && std::abs(paramRatio - 1.1225) < 0.03;
        std::printf("%-12s period %.0f, bend ratio wheel %.3f param %.3f (%s)\n", test.name, base,
                    wheelRatio, paramRatio, pitchOk ? "ok" : "FAIL");
        ok = ok && pitchOk;
        // Volume: a channel-1 CC7 (FL's channel volume) reaches a channel-6
        // note (down 50 dB or more; the reverb tail is still fading), while channel 2,
        // whose own Volume is 0, stays silent at 127.
        auto energyOf = [](const std::vector<float>& x) {
            double e = 0.0;
            for (float v : x) e += double(v) * v;
            return e;
        };
        juce::MidiBuffer six;
        six.addEvent(juce::MidiMessage::noteOn(6, 57, juce::uint8(100)), 0);
        const double sixLoud = energyOf(Capture(*plugin, six, 12, 8));
        juce::MidiBuffer duck;
        duck.addEvent(juce::MidiMessage::controllerEvent(1, 7, 0), 0);
        const double sixDucked = energyOf(Capture(*plugin, duck, 20, 8));
        juce::MidiBuffer up;
        up.addEvent(juce::MidiMessage::noteOff(6, 57), 0);
        up.addEvent(juce::MidiMessage::controllerEvent(1, 7, 127), 0);
        Capture(*plugin, up, 600, 1);
        juce::MidiBuffer two;
        two.addEvent(juce::MidiMessage::noteOn(2, 57, juce::uint8(100)), 0);
        const double twoOwn = energyOf(Capture(*plugin, two, 12, 8));
        juce::MidiBuffer twoOff;
        twoOff.addEvent(juce::MidiMessage::noteOff(2, 57), 0);
        Capture(*plugin, twoOff, 600, 1);
        const bool volumeOk = sixLoud > 1e-3 && sixDucked < sixLoud * 1e-5 && twoOwn < sixLoud * 1e-6;
        std::printf("%-12s channel-1 volume: ch6 %.3g -> %.3g, ch2 with own volume %.3g (%s)\n", test.name,
                    sixLoud, sixDucked, twoOwn, volumeOk ? "ok" : "FAIL");
        ok = ok && volumeOk;
        plugin->releaseResources();
    }
    ok = SlicedCallsMatch(format, *types[0], juce::String::fromUTF8(argv[2])) && ok;
    // The GPU setting must still play (a machine without a usable GPU stays on the CPU).
    ok = Load(format, *types[0], juce::String::fromUTF8(argv[2]), true, "gpu auto", 1u) != nullptr && ok;
    // A pool bigger than one engine core runs on two.
    ok = Load(format, *types[0], juce::String::fromUTF8(argv[2]), true, "1M voices", 0u, 1048576) != nullptr && ok;
    std::printf(ok ? "PASS\n" : "FAIL\n");
    return ok ? 0 : 1;
}
