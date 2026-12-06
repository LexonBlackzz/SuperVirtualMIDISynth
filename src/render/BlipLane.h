#ifndef SVMS_BLIP_LANE_H
#define SVMS_BLIP_LANE_H

// Blip lane (offline, CUDA): notes too short to earn a pool voice render on
// the GPU from their own ring of rows, so they skip the voice pool's launch
// and steal machinery.  A blip's row is the one the engine would configure
// (the caller packs it with PackBlipRecord), and the envelope kernel renders
// it with the engine's machine from its exact start frame, flipping to its
// release at its exact note-off frame.  The caller pairs note-offs the way the
// pool does (Pairable/Release/Fork mirror a voice on its key chain): a row
// leaves the chain when it is released, cut, or retired at a block end.
//
// The GPU runs one block behind: Submit queues a block and Collect, a block
// later, hands back its mix and frees the rows that retired in it.  Rows keep
// their state on the GPU (a fork's twin copies it there), so nothing waits on
// the GPU to pair a note-off: a held row only dies by reaching the end of a
// one-shot sample, a frame Add computes exactly from the cursor.
//
// The lane holds at most `live` blips.  A blip past that takes the place of
// the oldest one, which fades out in 64 frames from the newcomer's start
// frame.  Rows are handles in [0, 5 * live): a fading row keeps its handle
// to the end of the block while the newcomer takes a free one, and a block can
// bring in about as many blips as the lane holds.  Channel changes after a blip's start
// (pitch bend, volume, pan, sustain) do not reach it.

#include "render/GpuBackend.h"
#include "synth/PhaseFx.h"
#include "synth/Types.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace svms {

// The envelope record of row h (statics and its current dynamic state), as
// the GPU stage packs it; no timeline.
inline void PackBlipRecord(const VoiceSoA& v, uint32_t h, gpu::EnvUploadRecord& r) {
    std::memset(&r, 0, sizeof(r));
    const bool released = v.state[h] == static_cast<uint8_t>(VoiceState::Releasing);
    r.dyn[0] = v.phaseIdx[h];
    r.dyn[8] = v.phaseFrac[h];
    std::memcpy(&r.dyn[1], &v.filterZ1[h], sizeof(float));
    std::memcpy(&r.dyn[2], &v.filterZ2[h], sizeof(float));
    std::memcpy(&r.dyn[3], &v.currentGain[h], sizeof(float));
    r.dyn[4] = released ? 0u : v.envelopeStage[h];
    r.dyn[5] = v.attackSamplesRemaining[h];
    r.dyn[6] = v.decaySamplesRemaining[h];
    r.dyn[7] = v.releaseSamplesRemaining[h];
    r.words[0] = v.sampleStart[h];
    // The row follows its channel's bends (the caller only sends rows whose
    // bend scale is 1: their ratio is the channel's).
    r.words[1] = (v.filterEnabled[h] != 0u ? gpu::kEnvFlagFilter : 0u) |
                 (v.loopEnabled[h] != 0u ? gpu::kEnvFlagLoop : 0u) | gpu::kEnvFlagBend |
                 (uint32_t(v.channel[h] & 15u) << 8);
    r.words[2] = v.relEnd[h];
    r.words[3] = v.relLoopS[h];
    r.words[4] = v.relLoopE[h];
    const uint64_t stepFx = phasefx::FromFloat(v.phaseIncs[h]);
    r.words[5] = phasefx::Index(stepFx);
    r.words[6] = phasefx::Frac(stepFx);
    std::memcpy(&r.words[7], &v.basePhaseIncs[h], sizeof(float));
    std::memcpy(&r.words[8], &v.mixGainL[h], sizeof(float));
    std::memcpy(&r.words[9], &v.mixGainR[h], sizeof(float));
    std::memcpy(&r.words[10], &v.targetGain[h], sizeof(float));
    std::memcpy(&r.words[11], &v.sustainLevel[h], sizeof(float));
    std::memcpy(&r.words[12], &v.attackGainStep[h], sizeof(float));
    std::memcpy(&r.words[13], &v.decaySlope[h], sizeof(float));
    std::memcpy(&r.words[14], &v.releaseDecay[h], sizeof(float));
    std::memcpy(&r.words[15], &v.filterA0[h], sizeof(float));
    std::memcpy(&r.words[16], &v.filterB1[h], sizeof(float));
    std::memcpy(&r.words[17], &v.filterB2[h], sizeof(float));
}

class BlipLane {
public:
    struct Stats {
        uint64_t added = 0, refused = 0, cuts = 0, forks = 0, uploads = 0, rows = 0, bends = 0;
        uint64_t blocks = 0, waitNs = 0, packNs = 0, uploadNs = 0, readNs = 0;
        uint32_t peakRows = 0, peakBends = 0;
    };
    // A row as the caller holds it: stale once the row is freed and reused.
    struct Ref { uint32_t h = UINT32_MAX, gen = 0; };

    bool Init(uint32_t live, uint32_t maxFrames, const int16_t* store, uint32_t storeFrames,
              uint32_t device, std::string& error) {
        backend_ = gpu::CreateBackend(gpu::Api::CUDA);
        if (!backend_) { error = "blip lane: no CUDA backend in this build"; return false; }
        if (!backend_->Init(device, error)) { backend_.reset(); return false; }
        const uint32_t handles = 5u * live;
        if (!backend_->UploadStore(store, storeFrames) || !backend_->Reserve(handles, maxFrames)) {
            error = "blip lane: GPU allocation failed";
            backend_.reset();
            return false;
        }
        backend_->Unbind();
        live_ = live;
        rows_.assign(handles, Row{});
        free_.resize(handles);
        for (uint32_t i = 0; i < handles; ++i) free_[i] = handles - 1u - i;
        occPos_.assign(handles, UINT32_MAX);
        occ_.clear();
        fifo_.clear();
        fifoHead_ = 0;
        return true;
    }
    bool Ready() const { return backend_ != nullptr; }
    uint32_t FreeRows() const { return static_cast<uint32_t>(free_.size()); }
    const Stats& GetStats() const { return stats_; }

    // A blip starting at absolute frame `start` (inside the block being
    // rendered), held until Release.  `clearLoop`: the release also ends
    // looping (SF2 sampleModes 3).
    Ref Add(const gpu::EnvUploadRecord& rec, uint64_t start, uint8_t channel, bool clearLoop) {
        if (free_.empty()) { ++stats_.refused; return {}; }
        if (liveCount_ >= live_) {
            // The oldest blip still counted fades out from here.
            while (fifoHead_ < fifo_.size()) {
                const Entry e = fifo_[fifoHead_++];
                Row& v = rows_[e.handle];
                if (!v.used || v.gen != e.gen || v.cut != UINT64_MAX) continue;
                v.cut = start;
                Touch(e.handle);
                --liveCount_;
                ++stats_.cuts;
                break;
            }
            if (fifoHead_ > 4096u && 2u * fifoHead_ > fifo_.size()) {
                fifo_.erase(fifo_.begin(), fifo_.begin() + std::ptrdiff_t(fifoHead_));
                fifoHead_ = 0;
            }
        }
        const uint32_t h = free_.back();
        free_.pop_back();
        Row& v = rows_[h];
        v.rec = rec;
        v.rec.handle = h;
        v.start = start;
        v.release = UINT64_MAX;
        v.cut = UINT64_MAX;
        v.end = EndOfSample(rec, start);
        v.anchorFrame = start;
        v.anchorPos = uint64_t(rec.dyn[0]) << 32 | rec.dyn[8];
        v.anchorStep = uint64_t(rec.words[5]) << 32 | rec.words[6];
        v.firstOp = static_cast<uint32_t>(bends_[channel & 15u].size());
        opFloor_[channel & 15u] = v.firstOp;
        v.gen = ++gen_;
        v.used = 1u;
        v.born = 1u;
        v.copyFrom = 0u;
        v.dirty = 0u;
        v.counted = 1u;
        v.channel = channel;
        v.clearLoop = clearLoop ? 1u : 0u;
        v.mark = mark_ - 1u;
        Touch(h);
        occPos_[h] = static_cast<uint32_t>(occ_.size());
        occ_.push_back(h);
        fifo_.push_back({h, v.gen});
        ++liveCount_;
        ++stats_.added;
        if (v.end != UINT64_MAX) oneShots_.push_back({h, v.gen});
        return {h, v.gen};
    }

    // The block whose events come next starts at `blockStart`.
    void BeginBlock(uint64_t blockStart) { blockStart_ = blockStart; }
    // A pitch bend on the channel at `frame`: rows started before it (in
    // dispatch order) take the step FromFloat(base * ratio) from that frame on.
    void Bend(uint8_t channel, uint64_t frame, float ratio) {
        uint32_t bits;
        std::memcpy(&bits, &ratio, sizeof(bits));
        ++stats_.bends;
        const uint32_t c = channel & 15u;
        std::vector<BendOp>& ops = bends_[c];
        const uint64_t f = frame < blockStart_ ? blockStart_ : frame;
        // Of two bends at one frame the later one wins, so it replaces the
        // earlier one when no row started between them.
        if (!ops.empty() && ops.back().frame == f && ops.size() > opFloor_[c]) {
            ops.back().ratio = bits;
            return;
        }
        ops.push_back({f, bits});
    }
    // Still on its key chain: not released, cut or retired (a held row
    // retires at the end of a one-shot sample and leaves at that block's end).
    bool Pairable(Ref r) const {
        if (r.h >= rows_.size()) return false;
        const Row& v = rows_[r.h];
        return v.used && v.gen == r.gen && v.cut == UINT64_MAX && v.release == UINT64_MAX &&
               (v.end == UINT64_MAX || v.end >= blockStart_);
    }
    void Release(Ref r, uint64_t frame) {
        if (!Pairable(r)) return;
        rows_[r.h].release = frame;
        Touch(r.h);
    }
    // The pool's ForkReleasedUnits: a twin copies the row as it stood at the
    // block start, takes `twinShare` of its gains and releases at `frame`; the
    // row keeps `keepShare` for the whole block.  No free row: the whole row
    // releases, as the pool releases the whole generation without a slot.
    void Fork(Ref r, float keepShare, float twinShare, uint64_t frame) {
        if (!Pairable(r)) return;
        if (free_.empty()) { Release(r, frame); return; }
        const uint32_t h = free_.back();
        free_.pop_back();
        Row& s = rows_[r.h];
        Row& t = rows_[h];
        t = s;
        t.rec.handle = h;
        t.gen = ++gen_;
        t.release = frame;
        t.counted = 0u;
        t.dirty = 1u;
        // A row born this block has its exact state here; an older one's is
        // on the GPU, as of this block's start.
        t.copyFrom = s.born ? 0u : r.h + 1u;
        const auto scale = [](gpu::EnvUploadRecord& rec, float share) {
            for (int w = 8; w <= 9; ++w) {
                float g;
                std::memcpy(&g, &rec.words[w], sizeof(float));
                g *= share;
                std::memcpy(&rec.words[w], &g, sizeof(float));
            }
        };
        scale(t.rec, twinShare);
        scale(s.rec, keepShare);
        s.dirty = 1u;
        t.mark = mark_ - 1u;
        Touch(h);
        Touch(r.h);
        occPos_[h] = static_cast<uint32_t>(occ_.size());
        occ_.push_back(h);
        ++stats_.forks;
    }
    // CC120 / reset: every held row of the channel (all channels: 255) fades
    // out in 64 frames from `frame`.  Rows already releasing keep their tail.
    void CutChannel(uint8_t channel, uint64_t frame) {
        for (const uint32_t h : occ_) {
            Row& v = rows_[h];
            if ((channel != 255u && v.channel != channel) || v.cut != UINT64_MAX ||
                v.release != UINT64_MAX)
                continue;
            v.cut = frame;
            Touch(h);
            if (v.counted) --liveCount_;
            ++stats_.cuts;
        }
    }

    // The block Submit queued last: its mix (frames stereo pairs, valid until
    // the next Submit) and its first frame.  The rows that retired in it are
    // freed.  False when nothing is in flight.
    bool Collect(const float*& mix, uint32_t& frames, uint64_t& start) {
        if (!backend_ || !inFlight_) return false;
        inFlight_ = false;
        const auto t0 = std::chrono::steady_clock::now();
        const gpu::DynOut* dyn = nullptr;
        const gpu::EnvDynOut* envDyn = nullptr;
        if (backend_->Collect(~0ull, &mix, &dyn, &envDyn) != gpu::Result::Ok) {
            std::fprintf(stderr, "\n[blip lane] GPU block failed; the lane stops\n");
            backend_.reset();
            return false;
        }
        const auto t1 = std::chrono::steady_clock::now();
        const uint32_t count = static_cast<uint32_t>(list_.size());
        if (const uint32_t* bits = backend_->EnvRetireBits()) {
            for (uint32_t w = 0; w < (count + 31u) / 32u; ++w)
                for (uint32_t m = bits[w]; m != 0u; m &= m - 1u)
                    Free(list_[32u * w + Ctz(m)]);
        } else {
            for (uint32_t k = 0; k < count; ++k)
                if ((envDyn[k].stageRetire & 0xFFFFFFu) != gpu::kEnvNoRetire) Free(list_[k]);
        }
        frames = flightFrames_;
        start = flightStart_;
        const auto t2 = std::chrono::steady_clock::now();
        stats_.waitNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        stats_.readNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
        return true;
    }

    // Queues the lane's block [blockStart, +frames).  Collect the block before
    // in flight first.
    void Submit(uint32_t frames, uint64_t blockStart, float retire) {
        const uint64_t blockEnd = blockStart + frames;
        const bool go = backend_ && !inFlight_ && !occ_.empty();
        const auto t0 = std::chrono::steady_clock::now();
        TakeBends(blockStart, blockEnd, go);
        if (!go) return;
        if (!backend_->SetEnvBends(table_.data(), static_cast<uint32_t>(table_.size()))) {
            std::fprintf(stderr, "\n[blip lane] too many pitch bends in a block; the lane stops\n");
            backend_.reset();
            return;
        }
        list_.assign(occ_.begin(), occ_.end());
        ups_.clear();
        for (const uint32_t h : touched_) {
            Row& v = rows_[h];
            if (!v.used) continue;   // retired in the block before, freed since
            // The row's next flip at or after the block start: its release, or
            // its cut when that comes first.
            uint64_t ev = UINT64_MAX;
            bool cut = false;
            if (v.release >= blockStart) ev = v.release;
            if (v.cut >= blockStart && v.cut <= ev && v.cut != UINT64_MAX) { ev = v.cut; cut = true; }
            const bool inBlock = ev < blockEnd;
            if (!v.born && !inBlock && !v.dirty) continue;
            gpu::EnvUploadRecord& r = ups_.emplace_back(v.rec);
            r.pad[0] = v.born ? v.firstOp : 0u;
            r.pad[1] = v.born ? 0u : v.copyFrom != 0u ? v.copyFrom : gpu::kEnvKeepState;
            r.timeline[0] = v.born && v.start > blockStart ? static_cast<uint32_t>(v.start - blockStart) : 0u;
            r.timeline[1] = inBlock ? static_cast<uint32_t>(ev - blockStart) : gpu::kNoReleaseFrame;
            r.timeline[2] = v.born || inBlock
                ? gpu::kTlActive | gpu::kTlOnce | (cut ? gpu::kTlCut : 0u) |
                      (v.clearLoop && !cut ? gpu::kTlClearLoop : 0u)
                : 0u;
            if (inBlock) {
                // What the flip changes in the static words (the kernel writes
                // the same into its copy).
                if (cut) {
                    const float fade = 0.871468f;   // as the kernel's cut
                    std::memcpy(&v.rec.words[14], &fade, sizeof(float));
                } else if (v.clearLoop) {
                    v.rec.words[1] &= ~gpu::kEnvFlagLoop;
                }
            }
            v.copyFrom = 0u;
            v.dirty = 0u;
            v.born = 0u;
        }
        touched_.clear();
        ++mark_;
        const uint32_t count = static_cast<uint32_t>(list_.size());
        stats_.uploads += ups_.size();
        stats_.rows += count;
        if (count > stats_.peakRows) stats_.peakRows = count;
        ++stats_.blocks;
        const auto t1 = std::chrono::steady_clock::now();
        const uint32_t none = 0u;
        const bool uploaded = backend_->UploadEnvRows(ups_.data(), static_cast<uint32_t>(ups_.size()));
        const auto t2 = std::chrono::steady_clock::now();
        if (!uploaded || !backend_->Submit(&none, 0u, list_.data(), count, frames, retire, true)) {
            std::fprintf(stderr, "\n[blip lane] GPU block failed; the lane stops\n");
            backend_.reset();
            return;
        }
        inFlight_ = true;
        flightFrames_ = frames;
        flightStart_ = blockStart;
        stats_.packNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        stats_.uploadNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
    }

private:
    struct Row {
        gpu::EnvUploadRecord rec{};
        uint64_t start = 0, release = UINT64_MAX, cut = UINT64_MAX;
        uint64_t end = UINT64_MAX;   // the frame a held one-shot row retires on
        // Its cursor and step at anchorFrame (its start or its last bend),
        // where `end` was worked out from.
        uint64_t anchorFrame = 0, anchorPos = 0, anchorStep = 0;
        uint32_t firstOp = 0;   // the channel's bends of its start block before it
        // copyFrom: 1 + the row whose GPU state a twin takes; mark: the
        // Submit whose touched_ holds the row.
        uint32_t gen = 0, copyFrom = 0, mark = 0;
        uint8_t used = 0, born = 0, dirty = 0, counted = 0, channel = 0, clearLoop = 0;
    };
    struct Entry { uint32_t handle, gen; };

    // The frame a held row starting at `start` reaches the end of its one-shot
    // sample and retires (UINT64_MAX: it loops or doesn't move): the kernel's
    // test, cursor index + 1 >= relEnd, on the cursor after k frames.
    static uint64_t EndOfSample(const gpu::EnvUploadRecord& rec, uint64_t start) {
        if ((rec.words[1] & gpu::kEnvFlagLoop) != 0u) return UINT64_MAX;
        return EndFrom(rec, uint64_t(rec.dyn[0]) << 32 | rec.dyn[8],
                       uint64_t(rec.words[5]) << 32 | rec.words[6], start);
    }
    // The same from cursor `pos` and step `step` at frame `start`.
    static uint64_t EndFrom(const gpu::EnvUploadRecord& rec, uint64_t pos, uint64_t step, uint64_t start) {
        const uint64_t target = rec.words[2] == 0u ? 0u : uint64_t(rec.words[2] - 1u) << 32;
        if (pos >= target) return start;
        if (step == 0u) return UINT64_MAX;
        const uint64_t d = target - pos;
        return start + d / step + (d % step != 0u ? 1u : 0u);
    }

    static uint32_t Ctz(uint32_t m) {
#if defined(_MSC_VER)
        unsigned long i;
        _BitScanForward(&i, m);
        return uint32_t(i);
#else
        return uint32_t(__builtin_ctz(m));
#endif
    }
    // Builds the block's bend table from the bends dispatched in it (later
    // ones wait for their block), moves the held one-shot rows' end frames
    // along the bends of their channel, and starts the next block's lists.
    void TakeBends(uint64_t blockStart, uint64_t blockEnd, bool table) {
        table_.assign(17u, 0u);
        size_t carried = 0;
        for (uint32_t c = 0; c < 16u; ++c) {
            table_[c] = static_cast<uint32_t>((table_.size() - 17u) / 2u);
            for (const BendOp& op : bends_[c]) {
                if (op.frame >= blockEnd) { ++carried; continue; }
                if (table) {
                    table_.push_back(static_cast<uint32_t>(op.frame - blockStart));
                    table_.push_back(op.ratio);
                }
            }
        }
        table_[16] = static_cast<uint32_t>((table_.size() - 17u) / 2u);
        if (table_[16] > stats_.peakBends) stats_.peakBends = table_[16];
        // Held one-shot rows: a bend changes the speed they reach the sample
        // end at, which says when they leave their key chain.
        size_t keep = 0;
        for (size_t i = 0; i < oneShots_.size(); ++i) {
            const Entry e = oneShots_[i];
            Row& v = rows_[e.handle];
            if (!v.used || v.gen != e.gen || v.release != UINT64_MAX || v.cut != UINT64_MAX ||
                v.end < blockStart)
                continue;
            const std::vector<BendOp>& ops = bends_[v.channel & 15u];
            for (size_t k = v.start >= blockStart ? v.firstOp : 0u; k < ops.size(); ++k) {
                const uint64_t f = ops[k].frame;
                if (f >= blockEnd) break;
                if (v.end <= f) break;   // retired before this bend
                v.anchorPos += (f - v.anchorFrame) * v.anchorStep;
                v.anchorFrame = f;
                float base, ratio;
                std::memcpy(&base, &v.rec.words[7], sizeof(float));
                std::memcpy(&ratio, &ops[k].ratio, sizeof(float));
                const float inc = base * ratio;
                v.anchorStep = phasefx::FromFloat(inc);
                v.end = EndFrom(v.rec, v.anchorPos, v.anchorStep, f);
            }
            oneShots_[keep++] = e;
        }
        oneShots_.resize(keep);
        for (uint32_t& f : opFloor_) f = 0u;
        for (auto& list : bends_) {
            if (carried == 0u) { list.clear(); continue; }
            list.erase(std::remove_if(list.begin(), list.end(),
                                      [&](const BendOp& op) { return op.frame < blockEnd; }), list.end());
        }
    }
    void Touch(uint32_t h) {
        if (rows_[h].mark == mark_) return;
        rows_[h].mark = mark_;
        touched_.push_back(h);
    }
    void Free(uint32_t h) {
        Row& v = rows_[h];
        if (v.counted && v.cut == UINT64_MAX) --liveCount_;
        v.used = 0u;
        const uint32_t pos = occPos_[h];
        const uint32_t last = occ_.back();
        occ_[pos] = last;
        occPos_[last] = pos;
        occ_.pop_back();
        occPos_[h] = UINT32_MAX;
        free_.push_back(h);
    }

    std::unique_ptr<gpu::Backend> backend_;
    uint32_t live_ = 0, liveCount_ = 0, gen_ = 0, flightFrames_ = 0, mark_ = 1;
    uint64_t blockStart_ = 0, flightStart_ = 0;
    bool inFlight_ = false;
    std::vector<Row> rows_;
    std::vector<uint32_t> free_, occ_, occPos_, list_, touched_;   // touched_: rows an event reached
    std::vector<Entry> fifo_;
    size_t fifoHead_ = 0;
    std::vector<gpu::EnvUploadRecord> ups_;
    struct BendOp { uint64_t frame; uint32_t ratio; };
    uint32_t opFloor_[16] = {};   // firstOp of the channel's last row started this block
    std::vector<BendOp> bends_[16];   // this block's bends per channel, in dispatch order
    std::vector<uint32_t> table_;
    std::vector<Entry> oneShots_;     // held rows that end with their sample
    Stats stats_;
};

} // namespace svms

#endif
