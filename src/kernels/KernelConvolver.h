// One key-kernel stream: a stereo kernel convolved with two sparse impulse
// trains (left and right weights), uniform partitioned overlap-save.
//
// Impulses may land in the past (retro-injection): a note's tail weight is
// only known at its note-off, but its impulse sits at the note-on. Input is
// kept in time-domain partitions; a partition that changes after it was
// transformed is transformed again, and an output partition is recomputed
// when anything it depends on changed. Output frames already handed out are
// never revisited, so the caller decides what they contained.
#pragma once

#include "kernels/RealFft.h"

#include <complex>
#include <cstdint>
#include <map>
#include <vector>

namespace svms::kk {

struct StereoKernel { std::vector<float> l, r; };  // same length; leading zeros allowed

class KernelConvolver {
public:
    KernelConvolver(const StereoKernel& kernel, uint32_t partitionFrames);

    // Impulse at absolute frame `at`: weight wl into the left train, wr into
    // the right. Impulses older than the kernel reach are ignored.
    void AddImpulse(uint64_t at, float wl, float wr);
    // Adds output for [start, start + frames) into outL/outR. Calls are
    // contiguous and increasing; the first may start at any frame.
    void Render(uint64_t start, uint32_t frames, float* outL, float* outR);
    // Nothing non-zero left that can reach future output.
    bool Idle() const;
    size_t Bytes() const;                              // approximate heap footprint
    size_t KernelFrames() const { return size_t(kp_) * p_; }
    uint64_t MacCount() const { return macs_; }  // complex multiply-adds so far

private:
    struct Slot {
        uint64_t index = ~0ull;                       // absolute partition held here
        std::vector<float> x[2];                      // input frames, per train
        bool live[2] = {false, false};
        std::vector<std::complex<float>> spec[2];     // FFT of [x(index-1), x(index)]
        bool specLive[2] = {false, false};
        bool specDirty = true;
    };
    struct Pending { float wl, wr; uint32_t offset; };

    Slot* Find(uint64_t partition);
    void AdvanceTo(uint64_t partition);
    void Insert(Slot& slot, uint32_t offset, float wl, float wr);
    void UpdateSpectrum(Slot& slot);
    void ComputeOutput(uint64_t partition);

    uint32_t p_ = 0, kp_ = 0;                          // partition frames, kernel partitions
    RealFft fft_;
    std::vector<std::vector<std::complex<float>>> h_[2];
    std::vector<uint8_t> hLive_[2];
    std::vector<Slot> ring_;                           // kp_ + 2 slots
    uint64_t head_ = 0;                                // newest partition in the ring
    std::multimap<uint64_t, Pending> pending_;         // impulses beyond head_
    uint64_t cached_ = ~0ull;                          // partition held in y_
    bool cacheValid_ = false;
    std::vector<float> y_[2];
    uint64_t next_ = 0;                                // next frame Render expects
    uint64_t macs_ = 0;
    std::vector<float> time_;                          // 2P scratch
    std::vector<std::complex<float>> acc_;             // P+1 scratch
};

}  // namespace svms::kk
