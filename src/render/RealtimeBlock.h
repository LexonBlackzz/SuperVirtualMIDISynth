#ifndef SVMS_REALTIME_BLOCK_H
#define SVMS_REALTIME_BLOCK_H

// One realtime audio block for StandaloneSynth hosts (the Linux KDMAPI
// runtime): every event due inside the block goes to the whole-voice
// RenderBlock machinery in ONE call, at its exact frame, with the worker pool
// and batched dispatch -- the same path the offline renderer uses.
//
// The previous Linux loop rendered up to the next event, dispatched it, and
// re-entered RenderBlock for every event. At Black MIDI densities that is a
// RenderBlock call every few frames (the offline path's comment measured it
// at a fraction of realtime).
//
// Anything RenderBlock cannot take (Reset, XG/SysEx-derived internal
// messages, unmapped statuses) is a barrier: the block is split at its exact
// frame, exactly like the driver's barrier splitting.

#include "render/RenderEvent.h"
#include "synth/StandaloneSynth.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace svms {

class RealtimeBlockRenderer {
public:
    // `events` must be sorted by (targetFrame, sequence) and hold only events
    // with targetFrame < outputFrame + frames. Output is planar left/right.
    void Render(StandaloneSynth& synth, const RealtimeEvent* events,
                size_t eventCount, float* left, float* right, uint32_t frames,
                uint64_t outputFrame) {
        Prepare(events, eventCount, outputFrame);
        Play(synth, left, right, frames, outputFrame);
    }
    // Render in two steps: Prepare converts the events, after which the caller
    // may free them, and Play renders the block.
    void Prepare(const RealtimeEvent* events, size_t eventCount, uint64_t outputFrame) {
        ClearEventBuffer(batch_);
        barriers_.clear();
        batch_.reserve(eventCount);
        uint32_t cursor = 0u;   // where Play's cursor_ will be: the last barrier's frame
        for (size_t i = 0u; i < eventCount; ++i) {
            const RealtimeEvent& due = events[i];
            // Never place an event before frames already committed.
            const uint64_t writable = outputFrame + cursor;
            const uint64_t target = (std::max)(due.targetFrame, writable);
            const uint32_t at = static_cast<uint32_t>(target - outputFrame);
            RenderEvent ev{};
            if (!due.reset && Convert(due, ev)) {
                ev.frameOffset = at - cursor;
                batch_.push_back(ev);
                continue;
            }
            barriers_.push_back({batch_.size(), target, at, due.message, due.reset});
            cursor = at;
        }
    }
    void Play(StandaloneSynth& synth, float* left, float* right, uint32_t frames,
              uint64_t outputFrame) {
        cursor_ = 0u;
        size_t from = 0u;
        for (const Barrier& b : barriers_) {
            Flush(synth, left, right, b.at, outputFrame, from, b.batchEnd);
            from = b.batchEnd;
            if (b.reset) synth.ResetAll(b.target);
            else synth.Dispatch(b.message, b.target);
        }
        Flush(synth, left, right, frames, outputFrame, from, batch_.size());
        ClearEventBuffer(batch_);
    }

private:
    // An event Play dispatches between two flushes, after the batch events before batchEnd.
    struct Barrier { size_t batchEnd; uint64_t target; uint32_t at; uint32_t message; bool reset; };

    static bool Convert(const RealtimeEvent& due, RenderEvent& ev) {
        const uint32_t message = due.message;
        const uint8_t status = static_cast<uint8_t>(message & 0xffu);
        RenderEventType type;
        switch (status & 0xf0u) {
        case 0x90u:
            type = (message & 0xff0000u) != 0u ? RenderEventType::NoteOn
                                               : RenderEventType::NoteOff;
            break;
        case 0x80u: type = RenderEventType::NoteOff; break;
        case 0xb0u: type = RenderEventType::ControlChange; break;
        case 0xc0u: type = RenderEventType::ProgramChange; break;
        case 0xd0u: type = RenderEventType::ChannelPressure; break;
        case 0xe0u: type = RenderEventType::PitchBend; break;
        default: return false;
        }
        // Engine-internal tagged messages (XG master volume, tuning, ...) are
        // not MIDI; Dispatch() decodes them.
        if (IsInternalEngineMessage(message)) return false;
        ev.type = type;
        ev.channel = status & 0x0fu;
        ev.data1 = static_cast<uint8_t>(
            (message >> 8u) & (((status & 0xe0u) == 0x80u) ? 0xffu : 0x7fu));
        ev.data2 = static_cast<uint8_t>((message >> 16u) & 0x7fu);
        ev.ingressSequence = static_cast<uint32_t>(due.sequence);
        if (type == RenderEventType::NoteOn && due.count > 1u) ev.count = due.count;   // folded by the reader
        return true;
    }

    // Renders [cursor_, upTo) with batch_[from, end). Events landing on the
    // sub-block's end belong to the next stretch: they apply right after it.
    void Flush(StandaloneSynth& synth, float* left, float* right,
               uint32_t upTo, uint64_t outputFrame, size_t from, size_t end) {
        const uint32_t span = upTo - cursor_;
        size_t inBlock = end;
        while (inBlock > from && batch_[inBlock - 1u].frameOffset >= span) --inBlock;
        if (span != 0u) {
            // The events are consumed here: merged and split in place.
            synth.RenderWithOwnedEvents(batch_.data() + from, static_cast<uint32_t>(inBlock - from),
                                        left + cursor_, right + cursor_, span,
                                        outputFrame + cursor_);
        }
        if (inBlock != end) {
            synth.SetCursor(outputFrame + upTo);
            for (size_t i = inBlock; i < end; ++i)
                synth.ApplyRenderEvent(batch_[i]);
        }
        cursor_ = upTo;
    }

    std::vector<RenderEvent> batch_;
    std::vector<Barrier> barriers_;
    uint32_t cursor_ = 0u;
};

} // namespace svms

#endif
