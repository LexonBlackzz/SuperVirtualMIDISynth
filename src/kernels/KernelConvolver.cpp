#include "kernels/KernelConvolver.h"

#include <algorithm>

namespace svms::kk {

KernelConvolver::KernelConvolver(const StereoKernel& kernel, uint32_t partitionFrames)
    : p_(partitionFrames), fft_(2u * partitionFrames) {
    const size_t taps = (std::max)(kernel.l.size(), kernel.r.size());
    kp_ = uint32_t((taps + p_ - 1u) / p_);
    if (kp_ == 0u) kp_ = 1u;
    time_.assign(2u * p_, 0.0f);
    acc_.assign(p_ + 1u, {});
    for (int c = 0; c < 2; ++c) {
        const std::vector<float>& taps1 = c ? kernel.r : kernel.l;
        h_[c].assign(kp_, std::vector<std::complex<float>>(p_ + 1u));
        hLive_[c].assign(kp_, 0u);
        for (uint32_t k = 0; k < kp_; ++k) {
            std::fill(time_.begin(), time_.end(), 0.0f);
            bool live = false;
            for (uint32_t t = 0; t < p_; ++t) {
                const size_t i = size_t(k) * p_ + t;
                if (i < taps1.size()) { time_[t] = taps1[i]; live = live || taps1[i] != 0.0f; }
            }
            hLive_[c][k] = live ? 1u : 0u;
            if (live) fft_.Forward(time_.data(), h_[c][k].data());
        }
        y_[c].assign(p_, 0.0f);
    }
    ring_.resize(kp_ + 2u);
    for (Slot& s : ring_)
        for (int c = 0; c < 2; ++c) {
            s.x[c].assign(p_, 0.0f);
            s.spec[c].assign(p_ + 1u, {});
        }
    ring_[0].index = 0;
}

KernelConvolver::Slot* KernelConvolver::Find(uint64_t partition) {
    Slot& s = ring_[partition % ring_.size()];
    return s.index == partition ? &s : nullptr;
}

void KernelConvolver::Insert(Slot& slot, uint32_t offset, float wl, float wr) {
    slot.x[0][offset] += wl;
    slot.x[1][offset] += wr;
    slot.live[0] = slot.live[0] || wl != 0.0f;
    slot.live[1] = slot.live[1] || wr != 0.0f;
    slot.specDirty = true;
    if (Slot* nextSlot = Find(slot.index + 1u)) nextSlot->specDirty = true;
}

void KernelConvolver::AdvanceTo(uint64_t partition) {
    // A stream created late (or silent for long) skips straight to the last
    // ring's worth of partitions; anything older cannot reach the output.
    if (partition - head_ > ring_.size()) {
        head_ = partition - ring_.size();
        pending_.erase(pending_.begin(), pending_.upper_bound(head_));
    }
    while (head_ < partition) {
        ++head_;
        Slot& s = ring_[head_ % ring_.size()];
        s.index = head_;
        for (int c = 0; c < 2; ++c) {
            std::fill(s.x[c].begin(), s.x[c].end(), 0.0f);
            s.live[c] = false;
            s.specLive[c] = false;
        }
        s.specDirty = true;
        auto range = pending_.equal_range(head_);
        for (auto it = range.first; it != range.second; ++it)
            Insert(s, it->second.offset, it->second.wl, it->second.wr);
        pending_.erase(range.first, range.second);
    }
}

void KernelConvolver::AddImpulse(uint64_t at, float wl, float wr) {
    const uint64_t partition = at / p_;
    const uint32_t offset = uint32_t(at % p_);
    if (partition > head_) {
        pending_.emplace(partition, Pending{wl, wr, offset});
        return;
    }
    // Partitions older than head - kp no longer reach any output still to come.
    if (head_ >= kp_ && partition < head_ - kp_) return;
    Slot* s = Find(partition);
    if (!s) return;
    Insert(*s, offset, wl, wr);
    if (cached_ != ~0ull && partition <= cached_) cacheValid_ = false;
}

void KernelConvolver::UpdateSpectrum(Slot& slot) {
    if (!slot.specDirty) return;
    slot.specDirty = false;
    const Slot* prev = slot.index > 0u ? Find(slot.index - 1u) : nullptr;
    for (int c = 0; c < 2; ++c) {
        const bool prevLive = prev && prev->live[c];
        slot.specLive[c] = prevLive || slot.live[c];
        if (!slot.specLive[c]) continue;
        if (prevLive) std::copy(prev->x[c].begin(), prev->x[c].end(), time_.begin());
        else std::fill(time_.begin(), time_.begin() + p_, 0.0f);
        std::copy(slot.x[c].begin(), slot.x[c].end(), time_.begin() + p_);
        fft_.Forward(time_.data(), slot.spec[c].data());
    }
}

void KernelConvolver::ComputeOutput(uint64_t partition) {
    for (int c = 0; c < 2; ++c) {
        std::fill(acc_.begin(), acc_.end(), std::complex<float>());
        bool any = false;
        for (uint32_t k = 0; k < kp_ && k <= partition; ++k) {
            if (!hLive_[c][k]) continue;
            Slot* s = Find(partition - k);
            if (!s) continue;
            UpdateSpectrum(*s);
            if (!s->specLive[c]) continue;
            const std::complex<float>* a = s->spec[c].data();
            const std::complex<float>* h = h_[c][k].data();
            for (uint32_t b = 0; b <= p_; ++b) acc_[b] += a[b] * h[b];
            macs_ += p_ + 1u;
            any = true;
        }
        if (!any) {
            std::fill(y_[c].begin(), y_[c].end(), 0.0f);
            continue;
        }
        fft_.Inverse(acc_.data(), time_.data());
        std::copy(time_.begin() + p_, time_.end(), y_[c].begin());
    }
    cached_ = partition;
    cacheValid_ = true;
}

void KernelConvolver::Render(uint64_t start, uint32_t frames, float* outL, float* outR) {
    next_ = start;
    uint32_t done = 0;
    while (done < frames) {
        const uint64_t at = start + done;
        const uint64_t partition = at / p_;
        if (partition > head_) AdvanceTo(partition);
        if (!cacheValid_ || cached_ != partition) ComputeOutput(partition);
        const uint32_t offset = uint32_t(at % p_);
        const uint32_t n = (std::min)(frames - done, p_ - offset);
        for (uint32_t t = 0; t < n; ++t) {
            outL[done + t] += y_[0][offset + t];
            outR[done + t] += y_[1][offset + t];
        }
        done += n;
    }
    next_ = start + frames;
}

size_t KernelConvolver::Bytes() const {
    const size_t spectrum = size_t(p_ + 1u) * sizeof(std::complex<float>);
    const size_t slot = 2u * (size_t(p_) * sizeof(float) + spectrum);
    return 2u * size_t(kp_) * spectrum + ring_.size() * slot + pending_.size() * 48u;
}

bool KernelConvolver::Idle() const {
    if (!pending_.empty()) return false;
    const uint64_t current = next_ / p_;
    const uint64_t oldest = current >= kp_ ? current - kp_ : 0u;
    for (const Slot& s : ring_)
        if (s.index != ~0ull && s.index >= oldest && (s.live[0] || s.live[1])) return false;
    return true;
}

}  // namespace svms::kk
