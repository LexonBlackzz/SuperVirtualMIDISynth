// 64-bit Android's audio output for the live library: blocking writes of stereo float
// blocks to an AAudio stream (Android 8 and later; loaded when it opens, so the
// library also starts where there is none).
#pragma once

#include "driver/PcmFile.h"

#include <aaudio/AAudio.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <dlfcn.h>
#include <string>
#include <time.h>

namespace svms {

// The functions used, by name: older phones have no libaaudio.so to link to.
#define SVMS_AAUDIO_FUNCTIONS(X) \
    X(AAudioStreamBuilder_delete) \
    X(AAudioStreamBuilder_openStream) \
    X(AAudioStreamBuilder_setBufferCapacityInFrames) \
    X(AAudioStreamBuilder_setChannelCount) \
    X(AAudioStreamBuilder_setDirection) \
    X(AAudioStreamBuilder_setFormat) \
    X(AAudioStreamBuilder_setPerformanceMode) \
    X(AAudioStreamBuilder_setSampleRate) \
    X(AAudioStreamBuilder_setSharingMode) \
    X(AAudioStream_close) \
    X(AAudioStream_getBufferSizeInFrames) \
    X(AAudioStream_getXRunCount) \
    X(AAudioStream_requestStart) \
    X(AAudioStream_setBufferSizeInFrames) \
    X(AAudioStream_write) \
    X(AAudio_convertResultToText) \
    X(AAudio_createStreamBuilder)
struct AAudioLib {
#define SVMS_X(name) decltype(&::name) name = nullptr;
    SVMS_AAUDIO_FUNCTIONS(SVMS_X)
#undef SVMS_X
    bool found = false;
    AAudioLib() {
        void* const lib = dlopen("libaaudio.so", RTLD_NOW);
        found = lib != nullptr;
#define SVMS_X(name) if (lib) name = reinterpret_cast<decltype(name)>(dlsym(lib, #name)); found = found && name;
        SVMS_AAUDIO_FUNCTIONS(SVMS_X)
#undef SVMS_X
    }
    static const AAudioLib& Get() { static const AAudioLib lib; return lib; }
};

class AAudioPcm {
public:
    static bool Available() { return AAudioLib::Get().found; }
    AAudioPcm() = default;
    AAudioPcm(const AAudioPcm&) = delete;
    AAudioPcm& operator=(const AAudioPcm&) = delete;
    ~AAudioPcm() { Close(); }

    // `blockFrames` is what one Write brings; the stream holds two of them.
    bool Open(uint32_t sampleRate, uint32_t blockFrames, std::string& error) {
        rate_ = sampleRate;
        block_ = blockFrames;
        if (PcmFile::Wanted()) {
            bufferFrames_ = 2u * blockFrames;
            return file_.Open(sampleRate, bufferFrames_, error);
        }
        return OpenStream(error);
    }

    void Close() {
        if (stream_) A().AAudioStream_close(stream_);
        stream_ = nullptr;
        file_.Close();
    }

    // Blocks until the frames are taken.  Headphones that come or go end the
    // stream: the next one opens on the new device.  False only when `running`
    // went off or no device came back.
    bool Write(const float* samples, uint32_t frames, const std::atomic<bool>& running) {
        if (file_) return file_.Write(samples, frames);
        uint32_t written = 0u, failures = 0u;
        while (written < frames && running.load(std::memory_order_acquire)) {
            const aaudio_result_t got = stream_
                ? A().AAudioStream_write(stream_, samples + size_t(written) * 2u, int32_t(frames - written), kTimeoutNs)
                : AAUDIO_ERROR_DISCONNECTED;
            if (got > 0) { written += uint32_t(got); failures = 0u; continue; }
            // Nothing taken in time (the system may hold the stream) or it broke.
            if (got == 0 && ++failures < 20u) continue;
            if (stream_) A().AAudioStream_close(stream_);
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
    int32_t Underruns() const { return stream_ ? A().AAudioStream_getXRunCount(stream_) : 0; }

private:
    static constexpr int64_t kTimeoutNs = 200000000;
    static const AAudioLib& A() { return AAudioLib::Get(); }

    static void Sleep(int64_t ns) {
        const timespec t{time_t(ns / 1000000000), long(ns % 1000000000)};
        nanosleep(&t, nullptr);
    }

    bool OpenStream(std::string& error) {
        AAudioStreamBuilder* builder = nullptr;
        aaudio_result_t result = A().AAudio_createStreamBuilder(&builder);
        if (result == AAUDIO_OK) {
            A().AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
            A().AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
            A().AAudioStreamBuilder_setChannelCount(builder, 2);
            A().AAudioStreamBuilder_setSampleRate(builder, int32_t(rate_));
            A().AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
            // Not LOW_LATENCY: that path's buffer is smaller than two blocks, and a
            // Redmi Note 10 Pro ends such a stream as soon as it starts.
            A().AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_NONE);
            A().AAudioStreamBuilder_setBufferCapacityInFrames(builder, int32_t(2u * block_));
            result = A().AAudioStreamBuilder_openStream(builder, &stream_);
            A().AAudioStreamBuilder_delete(builder);
        }
        if (result == AAUDIO_OK) {
            const aaudio_result_t size = A().AAudioStream_setBufferSizeInFrames(stream_, int32_t(2u * block_));
            bufferFrames_ = uint32_t((std::max)(size, A().AAudioStream_getBufferSizeInFrames(stream_)));
            result = A().AAudioStream_requestStart(stream_);
        }
        if (result != AAUDIO_OK) {
            error = std::string("cannot open the audio output: ") + A().AAudio_convertResultToText(result);
            if (stream_) A().AAudioStream_close(stream_);
            stream_ = nullptr;
            return false;
        }
        return true;
    }

    AAudioStream* stream_ = nullptr;
    PcmFile file_;
    uint32_t rate_ = 48000u, block_ = 1024u, bufferFrames_ = 0u;
};

}  // namespace svms
