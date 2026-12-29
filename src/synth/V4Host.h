// The v4 core with what it needs around it, for hosts other than the Windows
// driver: a one-voice StandaloneSynth loads the SoundFont stack and runs the
// post chain (reverb, mono, limiter), the core renders everything between.
#pragma once

#include "core/Core.h"
#include "events/EventCompile.h"
#include "synth/StandaloneSynth.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace svms {

// The host's loaded SoundFont stack, as the v4 core takes it.
inline core::CoreFonts CoreFontsOf(const StandaloneSynth& host) {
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

class V4Host {
public:
    // `host` sets the SoundFonts, the rate and the post chain; its voices and
    // threads are ignored.  c.maxFrames is the longest piece the core renders.
    bool Initialize(StandaloneSynthConfig host, const core::CoreConfig& c, std::string& error) {
        host.maxVoices = 1u;
        host.renderThreads = 1u;
        host.gpuApi = 0u;
        if (!host_.Initialize(host, error)) return false;
        if (!core_.Init(c, CoreFontsOf(host_))) { error = "v4 core: out of memory"; return false; }
        maxFrames_ = c.maxFrames;
        return true;
    }
    // Events in order; one before `frame` plays at the block's start, one past
    // its end on its last frame.
    void Render(const RealtimeEvent* events, size_t count, float* left, float* right,
                uint32_t frames, uint64_t frame) {
        ClearEventBuffer(batch_);
        for (size_t i = 0u; i < count; ++i) {
            RenderEvent ev{};
            if (Convert(events[i], ev)) {
                const uint64_t at = (std::max)(events[i].targetFrame, frame) - frame;
                ev.frameOffset = uint32_t((std::min)(at, uint64_t(frames - 1u)));
                batch_.push_back(ev);
            }
        }
        // Blocks longer than the core's limit render in pieces.
        size_t at = 0u;
        for (uint32_t done = 0u; done < frames;) {
            const uint32_t n = (std::min)(frames - done, maxFrames_);
            size_t end = at;
            while (end < batch_.size() && batch_[end].frameOffset < done + n) batch_[end++].frameOffset -= done;
            core_.Render(batch_.data() + at, uint32_t(end - at), left + done, right + done, n);
            host_.PostProcess(left + done, right + done, n);
            at = end;
            done += n;
        }
    }
    StandaloneSynth& Host() { return host_; }
    const StandaloneSynth& Host() const { return host_; }
    core::Core& Core() { return core_; }
    const core::Core& Core() const { return core_; }

private:
    // MIDI and the engine's tagged SysEx messages to core events.
    static bool Convert(const RealtimeEvent& due, RenderEvent& ev) {
        const uint32_t m = due.message;
        ev.ingressSequence = uint32_t(due.sequence);
        if (due.reset || m == kInternalResetMessage) { ev.type = RenderEventType::Reset; return true; }
        if (IsInternalEngineMessage(m)) {
            if ((m & 0xffffc000u) == kInternalMasterVolumeTag) ev.type = RenderEventType::MasterVolume;
            else if ((m & 0xffffc000u) == kInternalMasterFineTuneTag) ev.type = RenderEventType::MasterFineTune;
            else if ((m & 0xffffff80u) == kInternalMasterTransposeTag) { ev.type = RenderEventType::MasterTranspose; ev.data1 = uint8_t(m & 0x7fu); return true; }
            else if ((m & 0xff000000u) == kInternalRhythmPartTag) {
                ev.type = RenderEventType::RhythmPart;
                ev.channel = uint8_t((m >> 8u) & 0x0fu);
                ev.data1 = uint8_t(m & 0x03u);
                return true;
            } else return false;
            ev.data1 = uint8_t(m & 0x7fu);
            ev.data2 = uint8_t((m >> 7u) & 0x7fu);
            return true;
        }
        const uint8_t status = uint8_t(m);
        switch (status & 0xf0u) {
        case 0x90u: ev.type = (m & 0xff0000u) ? RenderEventType::NoteOn : RenderEventType::NoteOff; break;
        case 0x80u: ev.type = RenderEventType::NoteOff; break;
        case 0xb0u: ev.type = RenderEventType::ControlChange; break;
        case 0xc0u: ev.type = RenderEventType::ProgramChange; break;
        case 0xd0u: ev.type = RenderEventType::ChannelPressure; break;
        case 0xe0u: ev.type = RenderEventType::PitchBend; break;
        default: return false;
        }
        ev.channel = status & 0x0fu;
        ev.data1 = uint8_t((m >> 8u) & 0x7fu);
        ev.data2 = uint8_t((m >> 16u) & 0x7fu);
        if (ev.type == RenderEventType::NoteOn && due.count > 1u) ev.count = due.count;
        return true;
    }

    StandaloneSynth host_;
    core::Core core_;
    std::vector<RenderEvent> batch_;
    uint32_t maxFrames_ = 4096u;
};

}  // namespace svms
