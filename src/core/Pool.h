// The v4 core's render threads: runs a block's jobs on them and sums what the
// jobs mixed.  Knows nothing about voices.
#pragma once

#include "synth/Types.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace svms::core {

// Persistent render threads.  The caller runs jobs too; every thread mixes
// into its own planes, summed into the output in thread order afterwards.
// Jobs are dealt to kGroups fixed groups (job j to group j % groups, which
// spreads clusters of costly voices evenly); each group sums into
// its own plane and the planes add up in group order, so the output does not
// depend on the thread count or on which thread took which group.
class Pool {
public:
    static constexpr uint32_t kGroups = 64u;
    using Job = void (*)(uint32_t job, float* l, float* r, float* const* bl, float* const* br, void* user);
    ~Pool() { Stop(); }
    bool Start(uint32_t threads, uint32_t maxFrames, void (*onStart)() = nullptr) {
        Stop();
        frames_ = maxFrames;
        try {
            planes_.assign(size_t(kGroups) * 2u * maxFrames, 0.0f);
            // A thread that comes up late still waits for the first block after
            // this: it must not take the generation Stop left for one.
            const uint64_t born = generation_;
            for (uint32_t t = 1u; t < threads; ++t)
                workers_.emplace_back([this, onStart, born] { if (onStart) onStart(); Loop(born); });
        } catch (...) {
            Stop();
            return false;
        }
        threads_ = threads;
        return true;
    }
    void Stop() {
        { std::lock_guard<std::mutex> lock(mutex_); quit_ = true; ++generation_; }
        wake_.notify_all();
        for (std::thread& t : workers_) t.join();
        workers_.clear();
        quit_ = false;
        threads_ = 0u;
    }
    void Run(uint32_t jobs, uint32_t frames, Job job, void* user, float* L, float* R,
             float* const* busL, float* const* busR) {
        mix_ = L != nullptr;   // without L the jobs mix nothing
        bus_ = mix_ && busL && busR;
        if (bus_ && busPlanes_.empty()) {
            try { busPlanes_.assign(size_t(kGroups) * 2u * kChannelCount * frames_, 0.0f); }
            catch (...) { bus_ = false; }   // out of memory: the buses stay silent
        }
        job_ = job; user_ = user; jobs_ = jobs; count_ = frames;
        groups_ = (std::min)(jobs, kGroups);
        next_.store(0u);
        { std::lock_guard<std::mutex> lock(mutex_); pending_ = uint32_t(workers_.size()); ++generation_; }
        wake_.notify_all();
        Work();
        { std::unique_lock<std::mutex> lock(mutex_); done_.wait(lock, [this] { return pending_ == 0u; }); }
        for (uint32_t g = 0u; mix_ && g < groups_; ++g) {
            const float* p = Plane(g);
            for (uint32_t i = 0u; i < frames; ++i) { L[i] += p[i]; R[i] += p[frames_ + i]; }
            if (bus_)
                for (uint32_t c = 0u; c < kChannelCount; ++c) {
                    const float* bl = BusPlane(g, c);
                    const float* br = bl + frames_;
                    for (uint32_t i = 0u; i < frames; ++i) { busL[c][i] += bl[i]; busR[c][i] += br[i]; }
                }
        }
    }
private:
    float* Plane(uint32_t g) { return planes_.data() + size_t(g) * 2u * frames_; }
    float* BusPlane(uint32_t g, uint32_t c) { return busPlanes_.data() + (size_t(g) * kChannelCount + c) * 2u * frames_; }
    void Work() {
        for (uint32_t g; (g = next_.fetch_add(1u)) < groups_;) {
            float* l = Plane(g);
            float* bl[kChannelCount];
            float* br[kChannelCount];
            if (mix_) std::memset(l, 0, sizeof(float) * frames_ * 2u);
            if (bus_) {
                std::memset(BusPlane(g, 0u), 0, sizeof(float) * frames_ * 2u * kChannelCount);
                for (uint32_t c = 0u; c < kChannelCount; ++c) { bl[c] = BusPlane(g, c); br[c] = bl[c] + frames_; }
            }
            for (uint32_t j = g; j < jobs_; j += groups_)
                job_(j, l, l + frames_, bus_ ? bl : nullptr, bus_ ? br : nullptr, user_);
        }
    }
    void Loop(uint64_t seen) {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [&] { return generation_ != seen; });
                seen = generation_;
                if (quit_) return;
            }
            Work();
            std::lock_guard<std::mutex> lock(mutex_);
            if (--pending_ == 0u) done_.notify_one();
        }
    }
    std::vector<std::thread> workers_;
    std::vector<float> planes_, busPlanes_;
    std::mutex mutex_;
    std::condition_variable wake_, done_;
    uint64_t generation_ = 0u;
    uint32_t pending_ = 0u, threads_ = 0u, frames_ = 0u, jobs_ = 0u, count_ = 0u, groups_ = 0u;
    bool quit_ = false, bus_ = false, mix_ = true;
    std::atomic<uint32_t> next_{0u};
    Job job_ = nullptr;
    void* user_ = nullptr;
};

}  // namespace svms::core
