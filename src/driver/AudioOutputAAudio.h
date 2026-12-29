// Android's audio output for the live library: blocking writes of stereo float
// blocks to an AAudio stream (Android 8 and later).
#pragma once

#include <aaudio/AAudio.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <time.h>

namespace svms {

class AAudioPcm {
public:
    AAudioPcm() = default;
    AAudioPcm(const AAudioPcm&) = delete;
    AAudioPcm& operator=(const AAudioPcm&) = delete;
    ~AAudioPcm() { Close(); }

    // `blockFrames` is what one Write brings; the stream holds two of them.
    bool Open(uint32_t sampleRate, uint32_t blockFrames, std::string& error) {
        rate_ = sampleRate;
        block_ = blockFrames;
        // Tests: the samples go to a file at the speed they would play.
        if (const char* path = std::getenv("SVMS_TEST_PCM_FILE")) {
            file_ = std::fopen(path, "wb");
            if (!file_) { error = std::string("cannot write ") + path; return false; }
            bufferFrames_ = 2u * blockFrames;
            return true;
        }
        return OpenStream(error);
    }

    void Close() {
        if (stream_) AAudioStream_close(stream_);
        if (file_) std::fclose(file_);
        stream_ = nullptr;
        file_ = nullptr;
    }

    // Blocks until the frames are taken.  Headphones that come or go end the
    // stream: the next one opens on the new device.  False only when `running`
    // went off or no device came back.
    bool Write(const float* samples, uint32_t frames, const std::atomic<bool>& running) {
        if (file_) return WriteFile(samples, frames);
        uint32_t written = 0u, failures = 0u;
        while (written < frames && running.load(std::memory_order_acquire)) {
            const aaudio_result_t got = stream_
                ? AAudioStream_write(stream_, samples + size_t(written) * 2u, int32_t(frames - written), kTimeoutNs)
                : AAUDIO_ERROR_DISCONNECTED;
            if (got > 0) { written += uint32_t(got); failures = 0u; continue; }
            // Nothing taken in time (the system may hold the stream) or it broke.
            if (got == 0 && ++failures < 20u) continue;
            if (stream_) AAudioStream_close(stream_);
            stream_ = nullptr;
            std::string error;
            if (OpenStream(error)) { failures = 0u; continue; }
            if (++failures > 50u) return false;
            Sleep(100000000);
        }
        return written == frames;
    }

    // Frames between an event's arrival and its sound: always more than what
    // the stream holds, so an event never lands in a block already rendered.
    uint64_t LeadFrames(uint32_t quantum) const { return uint64_t(bufferFrames_) + quantum; }
    uint32_t BufferFrames() const { return bufferFrames_; }
    int32_t Underruns() const { return stream_ ? AAudioStream_getXRunCount(stream_) : 0; }

private:
    static constexpr int64_t kTimeoutNs = 200000000;

    static void Sleep(int64_t ns) {
        const timespec t{time_t(ns / 1000000000), long(ns % 1000000000)};
        nanosleep(&t, nullptr);
    }

    bool OpenStream(std::string& error) {
        AAudioStreamBuilder* builder = nullptr;
        aaudio_result_t result = AAudio_createStreamBuilder(&builder);
        if (result == AAUDIO_OK) {
            AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
            AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
            AAudioStreamBuilder_setChannelCount(builder, 2);
            AAudioStreamBuilder_setSampleRate(builder, int32_t(rate_));
            AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
            // Not LOW_LATENCY: that path's buffer is smaller than two blocks, and a
            // Redmi Note 10 Pro ends such a stream as soon as it starts.
            AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_NONE);
            AAudioStreamBuilder_setBufferCapacityInFrames(builder, int32_t(2u * block_));
            result = AAudioStreamBuilder_openStream(builder, &stream_);
            AAudioStreamBuilder_delete(builder);
        }
        if (result == AAUDIO_OK) {
            const aaudio_result_t size = AAudioStream_setBufferSizeInFrames(stream_, int32_t(2u * block_));
            bufferFrames_ = uint32_t((std::max)(size, AAudioStream_getBufferSizeInFrames(stream_)));
            result = AAudioStream_requestStart(stream_);
        }
        if (result != AAUDIO_OK) {
            error = std::string("cannot open the audio output: ") + AAudio_convertResultToText(result);
            if (stream_) AAudioStream_close(stream_);
            stream_ = nullptr;
            return false;
        }
        return true;
    }

    bool WriteFile(const float* samples, uint32_t frames) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        const int64_t t = int64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
        if (due_ < t) due_ = t;   // behind: a device would have run dry
        const bool ok = std::fwrite(samples, 2u * sizeof(float), frames, file_) == frames;
        due_ += int64_t(frames) * 1000000000 / rate_;
        const int64_t held = int64_t(bufferFrames_) * 1000000000 / rate_;
        if (due_ - t > held) Sleep(due_ - t - held);
        return ok;
    }

    AAudioStream* stream_ = nullptr;
    std::FILE* file_ = nullptr;
    int64_t due_ = 0;
    uint32_t rate_ = 48000u, block_ = 1024u, bufferFrames_ = 0u;
};

}  // namespace svms
