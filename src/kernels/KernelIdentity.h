// One key-kernel identity: everything needed to play any note of one sound
// (preset, key, velocity) without a voice.
//
// A note of length L is its held waveform H for the frames before its
// note-off, then c_L x K_j: the sound released at d_j (the largest rung start
// at or below L), scaled. The release is exponential, so the ratio between a
// note released at L and one released at d_j is the same number at every
// frame after L. Rungs keep that number small enough for float rounding.
#pragma once

#include "kernels/KernelConvolver.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace svms::kk {

constexpr uint32_t kHeld = 0xffffffffu;

// Renders one note of the identity: note-off at frame `noteOff` (kHeld =
// never), `frames` frames long. extendRelease: the release is not cut at its
// counted end (rung kernels ring on below the retire level).
using NoteRenderFn = std::function<bool(uint32_t noteOff, uint32_t frames,
                                        bool extendRelease, StereoKernel& out)>;

struct IdentityParams {
    uint32_t lmax = 48000;          // longest kernel note; longer notes are real voices
    uint32_t releaseFrames = 0;     // R, the counted release length of this identity
    uint32_t kernelTailFrames = 0;  // rung length past its start (R plus the extended part)
    uint32_t releaseLag = 0;        // the release starts from the held gain this many frames before the note-off
};

struct KernelIdentity {
    bool kernelable = false;
    uint32_t lmax = 0, spacing = 0;   // spacing = max(1, R / 3)
    StereoKernel held;                // H: lmax + 256 frames

    uint32_t RungFor(uint32_t length) const;       // largest j with RungStart(j) <= length
    uint32_t RungStart(uint32_t j) const { return j == 0u ? 1u : j * spacing; }
    const StereoKernel& Rung(uint32_t j);          // built on first use, zero before its start
    float Weight(uint32_t j, uint32_t length);     // c_L against rung j, cached
    size_t Bytes() const;

    NoteRenderFn render;
    IdentityParams params;
    std::vector<StereoKernel> rungs;
    std::vector<uint8_t> rungBuilt;
    std::vector<std::vector<float>> weights;       // per rung, NaN = not computed yet
};

// Builds H and runs the kernelability probes; rungs are built lazily.
bool BuildKernelIdentity(NoteRenderFn render, const IdentityParams& p,
                         KernelIdentity& out, std::string* whyNot);

}  // namespace svms::kk
