#include "kernels/KernelNotes.h"

#include <algorithm>
#include <chrono>

namespace svms::kk {

ChannelGate::ChannelGate(uint32_t bendQuietFrames) : quiet_(bendQuietFrames) {
    for (int c = 0; c < 16; ++c) {
        bend_[c] = {8192u, 8192u};
        mod_[c] = {0u, 0u};
    }
}

void ChannelGate::PitchBend(uint64_t frame, uint8_t channel, uint16_t value14) {
    Controller& c = bend_[channel & 15u];
    if (c.value != value14) { c.value = value14; c.changed = frame; }
}

void ChannelGate::ModWheel(uint64_t frame, uint8_t channel, uint8_t value) {
    Controller& c = mod_[channel & 15u];
    if (c.value != value) { c.value = value; c.changed = frame; }
}

bool ChannelGate::Moving(const Controller& c, uint64_t frame) const {
    return c.value != c.rest || (c.changed != ~0ull && frame < c.changed + quiet_);
}

RealReason ChannelGate::Check(uint64_t frame, uint8_t channel) const {
    if (rotation_) return RealReason::Rotation;
    if (Moving(bend_[channel & 15u], frame)) return RealReason::Bend;
    if (Moving(mod_[channel & 15u], frame)) return RealReason::Modulation;
    return RealReason::None;
}

KernelNoteEngine::KernelNoteEngine(uint32_t partitionFrames) : p_(partitionFrames) {
    std::fill(gainL_, gainL_ + 16, 1.0f);
    std::fill(gainR_, gainR_ + 16, 1.0f);
}

KernelNoteHandle KernelNoteEngine::NoteOn(uint64_t frame, uint8_t channel, KernelIdentity* identity,
                                          uint32_t identityIndex, float noteGain) {
    uint32_t i;
    if (!free_.empty()) { i = free_.back(); free_.pop_back(); }
    else { i = uint32_t(notes_.size()); notes_.emplace_back(); }
    Note& n = notes_[i];
    const uint32_t generation = n.generation;
    n = Note();
    n.generation = generation;
    n.start = frame;
    n.identity = identity;
    n.identityIndex = identityIndex;
    n.gain = noteGain;
    n.channel = uint8_t(channel & 15u);
    n.live = true;
    heads_.push_back(i);
    ++stats_.notes;
    return {i, generation};
}

void KernelNoteEngine::SetChannelGains(uint64_t, uint8_t channel, float gainL, float gainR) {
    gainL_[channel & 15u] = gainL;
    gainR_[channel & 15u] = gainR;
}

bool KernelNoteEngine::NoteOff(uint64_t frame, KernelNoteHandle h) {
    if (h.index >= notes_.size()) return true;
    Note& n = notes_[h.index];
    if (!n.live || n.generation != h.generation || n.end != ~0ull) return true;  // killed or done
    const uint64_t raw = frame > n.start ? frame - n.start : 0u;
    const uint32_t L = uint32_t((std::max<uint64_t>)(1u, (std::min<uint64_t>)(raw, 0xffffffffu)));
    KernelIdentity& id = *n.identity;
    if (L >= id.lmax) { n.live = false; return false; }
    const uint32_t j = id.RungFor(L);
    const StereoKernel& K = id.Rung(j);
    if (K.l.empty()) { n.live = false; return false; }
    const float c = id.Weight(j, L);
    const uint64_t key = (uint64_t(n.identityIndex) << 32) | j;
    std::unique_ptr<KernelConvolver>& stream = streams_[key];
    if (!stream) {
        const auto t0 = std::chrono::steady_clock::now();
        stream = std::make_unique<KernelConvolver>(K, p_);
        stats_.createSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
    const float wl = n.gain * gainL_[n.channel] * c, wr = n.gain * gainR_[n.channel] * c;
    stream->AddImpulse(n.start, wl, wr);
    tails_[n.channel].push_back({key, n.start, n.start + K.l.size(), wl, wr});
    ++stats_.injections;
    n.end = n.start + L;
    n.c = c;
    n.rung = j;
    return true;
}

void KernelNoteEngine::KillChannel(uint64_t, uint8_t channel) {
    std::vector<Tail>& tails = tails_[channel & 15u];
    for (const Tail& t : tails) {
        auto it = streams_.find(t.stream);
        if (it != streams_.end()) it->second->AddImpulse(t.start, -t.wl, -t.wr);
    }
    tails.clear();
    for (uint32_t i : heads_)
        if (notes_[i].channel == (channel & 15u)) notes_[i].live = false;
}

void KernelNoteEngine::Render(uint64_t start, uint32_t frames, float* outL, float* outR) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    for (auto& s : streams_) s.second->Render(start, frames, outL, outR);
    const auto t1 = Clock::now();
    stats_.streamSeconds += std::chrono::duration<double>(t1 - t0).count();

    const uint64_t stop = start + frames;
    size_t keep = 0;
    for (size_t h = 0; h < heads_.size(); ++h) {
        const uint32_t i = heads_[h];
        Note& n = notes_[i];
        if (n.live) {
            const uint64_t from = (std::max)(n.start, start), to = (std::min)(n.end, stop);
            const float gl = n.gain * gainL_[n.channel], gr = n.gain * gainR_[n.channel];
            const StereoKernel& H = n.identity->held;
            const size_t hn = H.l.size();
            if (n.end == ~0ull) {
                for (uint64_t t = from; t < to; ++t) {
                    const size_t k = size_t(t - n.start);
                    if (k >= hn) break;
                    outL[t - start] += gl * H.l[k];
                    outR[t - start] += gr * H.r[k];
                }
            } else {
                const StereoKernel& K = n.identity->Rung(n.rung);
                const size_t kn = K.l.size();
                for (uint64_t t = from; t < to; ++t) {
                    const size_t k = size_t(t - n.start);
                    const float hl = k < hn ? H.l[k] : 0.0f, hr = k < hn ? H.r[k] : 0.0f;
                    const float kl = k < kn ? K.l[k] : 0.0f, kr = k < kn ? K.r[k] : 0.0f;
                    outL[t - start] += gl * (hl - n.c * kl);
                    outR[t - start] += gr * (hr - n.c * kr);
                }
            }
        }
        if (n.live && n.end > stop) {
            heads_[keep++] = i;
        } else {
            n.live = false;
            ++n.generation;
            free_.push_back(i);
        }
    }
    heads_.resize(keep);
    stats_.headSeconds += std::chrono::duration<double>(Clock::now() - t1).count();

    for (auto it = streams_.begin(); it != streams_.end();) {
        if (it->second->Idle()) {
            retiredMacs_ += it->second->MacCount();
            it = streams_.erase(it);
        } else {
            ++it;
        }
    }
    uint64_t records = 0;
    for (std::vector<Tail>& tails : tails_) {
        tails.erase(std::remove_if(tails.begin(), tails.end(), [&](const Tail& t) { return t.expires <= stop; }),
                    tails.end());
        records += tails.size();
    }
    stats_.records = records;
    stats_.recordsPeak = (std::max)(stats_.recordsPeak, records);
    stats_.streamsLive = streams_.size();
    stats_.streamsPeak = (std::max)(stats_.streamsPeak, stats_.streamsLive);
}

KernelStats KernelNoteEngine::Stats() const {
    KernelStats s = stats_;
    s.macs = retiredMacs_;
    s.bytes = notes_.capacity() * sizeof(Note) + (free_.capacity() + heads_.capacity()) * sizeof(uint32_t);
    for (const std::vector<Tail>& tails : tails_) s.bytes += tails.capacity() * sizeof(Tail);
    for (const auto& st : streams_) {
        s.macs += st.second->MacCount();
        s.bytes += st.second->Bytes();
    }
    return s;
}

}  // namespace svms::kk
