// Loads the built VST3 the way a DAW does and checks that it plays:
//   svms_vst_check <SuperVirtualMIDISynth.vst3> <soundfont.sf2>
// A note-on at frame 100 must start sounding at frame 100 plus the reported
// latency (nothing before it), and channel 2's Volume parameter at 0 must
// silence a note on channel 2.

#include <juce_audio_processors/juce_audio_processors.h>

#include <cstdio>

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

juce::AudioProcessorParameter* FindParameter(juce::AudioPluginInstance& plugin, const juce::String& name) {
    for (auto* p : plugin.getParameters())
        if (p->getName(64) == name) return p;
    return nullptr;
}

} // namespace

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
        juce::String error;
        auto plugin = format.createInstanceFromDescription(*types[0], 48000.0, 512, error);
        if (!plugin) {
            std::printf("FAIL: %s\n", error.toRawUTF8());
            return 1;
        }
        juce::XmlElement state("SVMS");
        state.setAttribute("soundfont", test.soundFont);
        state.setAttribute("voices", 4096);
        state.setAttribute("threads", 2);
        state.setAttribute("limiter", test.limiter ? 1 : 0);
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
        std::printf("%-12s loaded in %.1f s\n", test.name,
                    (juce::Time::getMillisecondCounterHiRes() - started) / 1000.0);
        if (!loaded) {
            std::printf("FAIL: no sound\n");
            ok = false;
            continue;
        }
        juce::MidiBuffer off;
        off.addEvent(juce::MidiMessage::allNotesOff(16), 0);
        plugin->processBlock(buffer, off);
        for (int b = 0; b < 500; ++b) plugin->processBlock(buffer, none);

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
        plugin->releaseResources();
    }
    std::printf(ok ? "PASS\n" : "FAIL\n");
    return ok ? 0 : 1;
}
