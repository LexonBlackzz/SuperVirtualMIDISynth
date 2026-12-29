// The live library's audio output on older and 32-bit Android: blocks of stereo
// float, played as 16-bit through OpenSL ES (Android 2.3 and later; float only came
// with Android 5).
#pragma once

#include "driver/PcmFile.h"

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace svms {

class OpenSLPcm {
public:
    OpenSLPcm() = default;
    OpenSLPcm(const OpenSLPcm&) = delete;
    OpenSLPcm& operator=(const OpenSLPcm&) = delete;
    ~OpenSLPcm() { Close(); }

    // `blockFrames` is the most one Write brings at a time; the queue holds two.
    bool Open(uint32_t sampleRate, uint32_t blockFrames, std::string& error) {
        rate_ = sampleRate;
        block_ = blockFrames;
        for (auto& b : buffers_) b.assign(size_t(blockFrames) * 2u, 0);
        if (PcmFile::Wanted()) return file_.Open(sampleRate, BufferFrames(), error);
        return OpenPlayer(error);
    }

    void Close() {
        if (player_) (*player_)->Destroy(player_);   // waits for a callback under way
        if (mix_) (*mix_)->Destroy(mix_);
        if (engine_) (*engine_)->Destroy(engine_);
        player_ = mix_ = engine_ = nullptr;
        queue_ = nullptr;
        file_.Close();
    }

    // Blocks until the frames are queued.  The system moves the sound to
    // headphones and back by itself; a queue that stands still for five seconds
    // lost its audio server and is opened again.  False only when `running`
    // went off or no output came back.
    bool Write(const float* samples, uint32_t frames, const std::atomic<bool>& running) {
        if (file_) return file_.Write(samples, frames);
        uint32_t failures = 0u;
        while (frames && running.load(std::memory_order_acquire)) {
            if (!queue_ || !WaitForRoom()) {
                if (queue_ && ++failures < 25u) continue;
                Close();
                std::string error;
                if (OpenPlayer(error)) { failures = 0u; continue; }
                if (++failures > 75u) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            failures = 0u;
            const uint32_t n = frames < block_ ? frames : block_;
            int16_t* const out = buffers_[next_].data();
            for (uint32_t i = 0u; i < n * 2u; ++i) out[i] = Pcm16(samples[i]);
            next_ ^= 1u;
            { std::lock_guard<std::mutex> lock(mutex_); ++queued_; }
            if ((*queue_)->Enqueue(queue_, out, n * 2u * uint32_t(sizeof(int16_t))) != SL_RESULT_SUCCESS) {
                Close();
                continue;
            }
            samples += size_t(n) * 2u;
            frames -= n;
        }
        return frames == 0u;
    }

    // Frames between an event's arrival and its sound: always more than what
    // the queue holds, so an event never lands in a block already rendered.
    uint64_t LeadFrames(uint32_t quantum) const { return uint64_t(BufferFrames()) + quantum; }
    uint32_t BufferFrames() const { return 2u * block_; }
    int32_t Underruns() const { return underruns_.load(std::memory_order_relaxed); }

private:
    static int16_t Pcm16(float x) {
        x *= 32768.0f;
        if (!(x > -32768.0f)) return -32768;   // and not a number
        if (x >= 32767.0f) return 32767;
        return int16_t(x + (x < 0.0f ? -0.5f : 0.5f));
    }

    bool WaitForRoom() {
        std::unique_lock<std::mutex> lock(mutex_);
        return room_.wait_for(lock, std::chrono::milliseconds(200), [this] { return queued_ < 2u; });
    }

    static void Played(SLAndroidSimpleBufferQueueItf, void* self) {
        OpenSLPcm& out = *static_cast<OpenSLPcm*>(self);
        {
            std::lock_guard<std::mutex> lock(out.mutex_);
            if (out.queued_) --out.queued_;
            if (out.queued_ == 0u) out.underruns_.fetch_add(1, std::memory_order_relaxed);
        }
        out.room_.notify_one();
    }

    bool OpenPlayer(std::string& error) {
        queued_ = next_ = 0u;
        SLEngineItf make = nullptr;
        SLPlayItf play = nullptr;
        SLDataLocator_AndroidSimpleBufferQueue from = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2u};
        SLDataFormat_PCM pcm = {SL_DATAFORMAT_PCM, 2u, SLuint32(rate_ * 1000u), SL_PCMSAMPLEFORMAT_FIXED_16,
                                SL_PCMSAMPLEFORMAT_FIXED_16, SL_SPEAKER_FRONT_LEFT | SL_SPEAKER_FRONT_RIGHT,
                                SL_BYTEORDER_LITTLEENDIAN};
        SLDataSource source = {&from, &pcm};
        const SLInterfaceID ids[] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE};
        const SLboolean need[] = {SL_BOOLEAN_TRUE};
        SLresult r = slCreateEngine(&engine_, 0u, nullptr, 0u, nullptr, nullptr);
        if (r == SL_RESULT_SUCCESS) r = (*engine_)->Realize(engine_, SL_BOOLEAN_FALSE);
        if (r == SL_RESULT_SUCCESS) r = (*engine_)->GetInterface(engine_, SL_IID_ENGINE, &make);
        if (r == SL_RESULT_SUCCESS) r = (*make)->CreateOutputMix(make, &mix_, 0u, nullptr, nullptr);
        if (r == SL_RESULT_SUCCESS) r = (*mix_)->Realize(mix_, SL_BOOLEAN_FALSE);
        if (r == SL_RESULT_SUCCESS) {
            SLDataLocator_OutputMix to = {SL_DATALOCATOR_OUTPUTMIX, mix_};
            SLDataSink sink = {&to, nullptr};
            r = (*make)->CreateAudioPlayer(make, &player_, &source, &sink, 1u, ids, need);
        }
        if (r == SL_RESULT_SUCCESS) r = (*player_)->Realize(player_, SL_BOOLEAN_FALSE);
        if (r == SL_RESULT_SUCCESS) r = (*player_)->GetInterface(player_, SL_IID_PLAY, &play);
        if (r == SL_RESULT_SUCCESS) r = (*player_)->GetInterface(player_, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &queue_);
        if (r == SL_RESULT_SUCCESS) r = (*queue_)->RegisterCallback(queue_, &Played, this);
        if (r == SL_RESULT_SUCCESS) r = (*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING);
        if (r == SL_RESULT_SUCCESS) return true;
        error = "cannot open the audio output: OpenSL ES error " + std::to_string(r);
        Close();
        return false;
    }

    SLObjectItf engine_ = nullptr, mix_ = nullptr, player_ = nullptr;
    SLAndroidSimpleBufferQueueItf queue_ = nullptr;
    PcmFile file_;
    std::vector<int16_t> buffers_[2];
    uint32_t next_ = 0u, queued_ = 0u;   // queued_ under mutex_
    std::mutex mutex_;
    std::condition_variable room_;
    std::atomic<int32_t> underruns_{0};
    uint32_t rate_ = 48000u, block_ = 1024u;
};

}  // namespace svms
