// The Android outputs' test mode: with SVMS_TEST_PCM_FILE set, the samples go
// to that file at the speed they would play.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <time.h>

namespace svms {

class PcmFile {
public:
    static bool Wanted() { return std::getenv("SVMS_TEST_PCM_FILE") != nullptr; }
    explicit operator bool() const { return file_ != nullptr; }

    bool Open(uint32_t rate, uint32_t bufferFrames, std::string& error) {
        const char* const path = std::getenv("SVMS_TEST_PCM_FILE");
        rate_ = rate;
        bufferFrames_ = bufferFrames;
        file_ = std::fopen(path, "wb");
        if (!file_) error = std::string("cannot write ") + path;
        return file_ != nullptr;
    }
    void Close() {
        if (file_) std::fclose(file_);
        file_ = nullptr;
    }
    bool Write(const float* samples, uint32_t frames) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        const int64_t t = int64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
        if (due_ < t) due_ = t;   // behind: a device would have run dry
        const bool ok = std::fwrite(samples, 2u * sizeof(float), frames, file_) == frames;
        due_ += int64_t(frames) * 1000000000 / rate_;
        const int64_t wait = due_ - t - int64_t(bufferFrames_) * 1000000000 / rate_;
        if (wait > 0) {
            const timespec pause{time_t(wait / 1000000000), long(wait % 1000000000)};
            nanosleep(&pause, nullptr);
        }
        return ok;
    }

private:
    std::FILE* file_ = nullptr;
    int64_t due_ = 0;
    uint32_t rate_ = 48000u, bufferFrames_ = 0u;
};

}  // namespace svms
