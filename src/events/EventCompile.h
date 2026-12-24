#ifndef SVMS_EVENT_COMPILE_H
#define SVMS_EVENT_COMPILE_H

#include "events/EventScheduler.h"
#include "events/FrameClock.h"

#include <cstdint>

namespace svms {

inline constexpr uint32_t kInternalResetMessage = 0xFF000001u;
inline constexpr uint32_t kInternalMasterVolumeTag = 0xFE000000u;
inline constexpr uint32_t kInternalRhythmPartTag = 0xFD000000u;
inline constexpr uint32_t kInternalMasterFineTuneTag = 0xFC000000u;
inline constexpr uint32_t kInternalMasterTransposeTag = 0xFB000000u;
// Top byte of a note-on message that note-on coalescing kept as a re-excite
// hit instead of dropping (ordinary short messages leave it zero).
inline constexpr uint32_t kReExciteMessageTag = 0x01000000u;
// A queued note that stands for 2..kMergedNoteOnMaxCount copies of itself
// (SplitBatch in NoteMerge.h) carries the count in that byte. 1 is the
// re-excite tag and the internal messages start above the largest count.
inline constexpr uint32_t kNoteCountShift = 24u;
static_assert(kMergedNoteOnMaxCount < (kInternalMasterTransposeTag >> kNoteCountShift));
inline constexpr uint64_t kAbsoluteFrameTimestampTag = uint64_t{1} << 63u;
inline constexpr uint64_t kAbsoluteFrameTimestampMask =
    ~kAbsoluteFrameTimestampTag;

inline constexpr uint32_t MakeInternalMasterVolumeMessage(
    uint16_t value14) noexcept {
    return kInternalMasterVolumeTag | (value14 & 0x3fffu);
}

inline constexpr uint32_t MakeInternalRhythmPartMessage(
    uint8_t channel, uint8_t map) noexcept {
    return kInternalRhythmPartTag |
        (static_cast<uint32_t>(channel & 0x0fu) << 8u) |
        static_cast<uint32_t>(map & 0x03u);
}

// Fine tuning uses the Universal SysEx 14-bit centered representation:
// 8192 is unshifted and the full range is approximately +/- one semitone.
inline constexpr uint32_t MakeInternalMasterFineTuneMessage(
    uint16_t value14) noexcept {
    return kInternalMasterFineTuneTag | (value14 & 0x3fffu);
}

// XG transpose is encoded exactly like its wire value: 64 is zero and the
// useful range is 40..88 (-24..+24 semitones).
inline constexpr uint32_t MakeInternalMasterTransposeMessage(
    uint8_t centeredValue) noexcept {
    return kInternalMasterTransposeTag |
        static_cast<uint32_t>(centeredValue & 0x7fu);
}

inline constexpr bool IsInternalEngineMessage(uint32_t message) noexcept {
    const uint32_t tag = message & 0xff000000u;
    return message == kInternalResetMessage ||
        tag == kInternalMasterVolumeTag ||
        tag == kInternalRhythmPartTag ||
        tag == kInternalMasterFineTuneTag ||
        tag == kInternalMasterTransposeTag;
}

// A note-on or note-off (status 0x8n/0x9n) with nothing in the top byte: no
// internal engine message and no tag. The batch intake's shortcut.
inline constexpr bool IsPlainNoteMessage(uint32_t message) noexcept {
    return (message & 0xff0000e0u) == 0x80u;
}

// A note as a player sent it: MIDI leaves the top byte of a short message
// undefined, so whatever is in it must not reach the queue as a tag.
inline constexpr uint32_t CleanNoteMessage(uint32_t message) noexcept {
    return (message >> 24u) != 0u && (message & 0xe0u) == 0x80u && !IsInternalEngineMessage(message)
        ? message & 0x00ffffffu : message;
}

// `count` copies of a note, as one queued message.
inline constexpr uint32_t WithNoteCount(uint32_t message, uint32_t count) noexcept {
    return count >= kMergedNoteOnMinCount && (message >> kNoteCountShift) == 0u
        ? message | (count << kNoteCountShift) : message;
}

inline constexpr uint32_t QueuedCopies(uint32_t message) noexcept {
    const uint32_t count = message >> kNoteCountShift;
    return count >= kMergedNoteOnMinCount && count <= kMergedNoteOnMaxCount ? count : 1u;
}

// Controllers whose effect is pure channel state — a later value fully
// replaces an earlier one. Eligible for the opt-in compiler-side collapse of
// superseded same-(channel,controller) events (CC7/10/11 mix, RPN data entry
// 6/38, FX sends 91/93). Not what a note reads only when it starts (bank select,
// filter and envelope CCs 71-74): a note between two values needs the first.
inline constexpr bool IsCollapsibleController(uint8_t controller) noexcept {
    switch (controller) {
        case 6: case 7: case 10: case 11: case 38: case 91: case 93:
            return true;
        default: return false;
    }
}

// Controllers that re-target controller state (RPN/NRPN selection) or reset
// it wholesale. Any of these on a channel invalidates the channel's pending
// collapse records: a dropped CC6 could otherwise belong to an RPN parameter
// that the selection no longer points at.
inline constexpr bool IsControllerStateReset(uint8_t controller) noexcept {
    return (controller >= 98u && controller <= 101u) ||
        controller == 120u || controller == 121u || controller == 123u;
}

inline bool CompileTimestampedEvent(const TimestampedMidiEvent& timed,
                                    uint64_t epochQPC,
                                    uint64_t qpcFrequency,
                                    uint32_t sampleRate,
                                    uint32_t leadFrames,
                                    ScheduledRenderEvent& scheduled) noexcept {
    const uint32_t message = timed.message;
    const uint8_t status = static_cast<uint8_t>(message & 0xffu);
    uint8_t data1 = static_cast<uint8_t>((message >> 8u) & (((status & 0xe0u) == 0x80u) ? 0xffu : 0x7fu));
    uint8_t data2 = static_cast<uint8_t>((message >> 16u) & 0x7fu);
    uint8_t channel = status & 0x0fu;
    RenderEventType type;
    if (message == kInternalResetMessage) {
        type = RenderEventType::Reset;
        channel = data1 = data2 = 0u;
    } else if ((message & 0xffffc000u) == kInternalMasterVolumeTag) {
        type = RenderEventType::MasterVolume;
        channel = 0u;
        data1 = static_cast<uint8_t>(message & 0x7fu);
        data2 = static_cast<uint8_t>((message >> 7u) & 0x7fu);
    } else if ((message & 0xff000000u) == kInternalRhythmPartTag) {
        type = RenderEventType::RhythmPart;
        channel = static_cast<uint8_t>((message >> 8u) & 0x0fu);
        data1 = static_cast<uint8_t>(message & 0x03u);
        data2 = 0u;
    } else if ((message & 0xffffc000u) == kInternalMasterFineTuneTag) {
        type = RenderEventType::MasterFineTune;
        channel = 0u;
        data1 = static_cast<uint8_t>(message & 0x7fu);
        data2 = static_cast<uint8_t>((message >> 7u) & 0x7fu);
    } else if ((message & 0xffffff80u) == kInternalMasterTransposeTag) {
        type = RenderEventType::MasterTranspose;
        channel = 0u;
        data1 = static_cast<uint8_t>(message & 0x7fu);
        data2 = 0u;
    } else {
        switch (status & 0xf0u) {
            case 0x90u:
                type = data2 != 0u
                    ? ((message & 0xff000000u) == kReExciteMessageTag
                           ? RenderEventType::NoteReExcite
                           : RenderEventType::NoteOn)
                    : RenderEventType::NoteOff;
                break;
            case 0x80u: type = RenderEventType::NoteOff; break;
            case 0xb0u: type = RenderEventType::ControlChange; break;
            case 0xc0u: type = RenderEventType::ProgramChange; break;
            case 0xd0u: type = RenderEventType::ChannelPressure; break;
            case 0xe0u: type = RenderEventType::PitchBend; break;
            default: return false;
        }
    }

    scheduled.type = type;
    scheduled.channel = channel;
    scheduled.data1 = data1;
    scheduled.data2 = data2;
    if (const uint32_t copies = QueuedCopies(message); copies > 1u)
        scheduled.SetCopies(copies);
    if ((timed.qpcTimestamp & kAbsoluteFrameTimestampTag) != 0u) {
        scheduled.targetFrame = static_cast<int64_t>(
            timed.qpcTimestamp & kAbsoluteFrameTimestampMask);
    } else {
        scheduled.targetFrame = QpcDeltaToFrames(
            static_cast<int64_t>(timed.qpcTimestamp) -
                static_cast<int64_t>(epochQPC),
            static_cast<int64_t>(qpcFrequency), sampleRate) + leadFrames;
    }
    scheduled.sequence = timed.sequence;
    return true;
}

} // namespace svms

#endif
