// Plays notes through key-kernel identities instead of voices.
//
// An open note adds its held waveform H frame by frame (the head), at the
// live channel gains. At its note-off the note becomes one impulse at its
// note-on frame into the stream of (identity, rung): weight
// gain x channel gains x c_L, injected after the fact. For the frames of the
// current render call before the note-off the head adds H - c_L K instead of
// H, so head and tail sum to the note. Tails keep the gains of their note-off.
//
// ChannelGate decides which notes may use a kernel at all: anything whose
// pitch or phase moves while it sounds goes to a real voice.
#pragma once

#include "kernels/KernelConvolver.h"
#include "kernels/KernelIdentity.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace svms::kk {

enum class RealReason : uint8_t { None, NotKernelable, Bend, Modulation, Rotation, HeldPastLmax, BendWhileHeld };

class ChannelGate {
public:
    explicit ChannelGate(uint32_t bendQuietFrames = 12000);
    void PitchBend(uint64_t frame, uint8_t channel, uint16_t value14);
    void ModWheel(uint64_t frame, uint8_t channel, uint8_t value);
    void SetRotation(bool on) { rotation_ = on; }
    // Rotation > Bend > Modulation. A controller is "moving" while it is off
    // its rest value or changed less than the quiet window ago.
    RealReason Check(uint64_t frame, uint8_t channel) const;

private:
    struct Controller { uint32_t value; uint32_t rest; uint64_t changed = ~0ull; };
    bool Moving(const Controller& c, uint64_t frame) const;
    uint32_t quiet_;
    bool rotation_ = false;
    Controller bend_[16], mod_[16];
};

struct KernelNoteHandle { uint32_t index = 0xffffffffu; uint32_t generation = 0; };

struct KernelStats {
    uint64_t notes = 0, injections = 0, streamsLive = 0, streamsPeak = 0, macs = 0, records = 0, recordsPeak = 0;
    size_t bytes = 0;
    double createSeconds = 0.0, streamSeconds = 0.0, headSeconds = 0.0;   // wall time inside the engine
};

class KernelNoteEngine {
public:
    explicit KernelNoteEngine(uint32_t partitionFrames = 256);
    KernelNoteHandle NoteOn(uint64_t frame, uint8_t channel, KernelIdentity* identity,
                            uint32_t identityIndex, float noteGain);
    // Heads follow from `frame` on; tails keep the value of their note-off.
    // Only between Render calls, at the frame the last one ended.
    void SetChannelGains(uint64_t frame, uint8_t channel, float gainL, float gainR);
    // False (and the note is dropped) when the note is as long as lmax or
    // longer: the caller plays it as a real voice. Length 0 counts as 1.
    // Only safe before any of the note's head was rendered: a refused note
    // that already sounded stops abruptly, and a real voice started then
    // would repeat what was heard. Route such notes before their note-on.
    bool NoteOff(uint64_t frame, KernelNoteHandle note);
    // Silences the channel's heads and tails from `frame` (between Render calls).
    void KillChannel(uint64_t frame, uint8_t channel);
    // Adds [start, start + frames) into outL/outR. Every NoteOn/NoteOff below
    // start + frames comes first.
    void Render(uint64_t start, uint32_t frames, float* outL, float* outR);
    KernelStats Stats() const;

private:
    struct Note {
        uint64_t start = 0, end = ~0ull;   // end: note-off frame (s + L), ~0 while held
        KernelIdentity* identity = nullptr;
        uint32_t generation = 0;
        float gain = 0.0f, c = 0.0f;
        uint32_t identityIndex = 0, rung = 0;
        uint8_t channel = 0;
        bool live = false;
    };
    struct Tail { uint64_t stream, start, expires; float wl, wr; };

    uint32_t p_;
    float gainL_[16], gainR_[16];
    std::vector<Note> notes_;
    std::vector<uint32_t> free_, heads_;               // heads_: notes still adding H
    std::vector<Tail> tails_[16];
    std::unordered_map<uint64_t, std::unique_ptr<KernelConvolver>> streams_;
    KernelStats stats_;
    uint64_t retiredMacs_ = 0;
};

}  // namespace svms::kk
