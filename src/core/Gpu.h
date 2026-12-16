// The v4 core's GPU stage (Vulkan compute): the device side of a core whose
// voices live on the GPU.  The core writes one block's input (GpuLayout.h),
// Run renders it and waits, and the mix and the per-voice read-back are in
// Output().  Every core shares one process-wide device and takes its own
// queue.  Without the Vulkan SDK at build time Create always fails.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace svms::core {

// Mirrors the shader's push constants (Gpu.comp).
struct GpuPush {
    uint32_t frames = 0u, nExt = 0u, nItems = 0u, nGhosts = 0u, nUploads = 0u;
    uint32_t groups = 0u, passes = 0u, planes = 2u;
    uint32_t oPlain = 0u, oGhost = 0u, oUpload = 0u, oChan = 0u, oOps = 0u, oRead = 0u;
    uint32_t prevBase = 0u, curBase = 0u;
    float floorGain = 0.0f, fastDecay = 0.0f;
    uint32_t fastFrames = 0u;
};

class Gpu {
public:
    static std::unique_ptr<Gpu> Create(uint32_t device, std::string& error);
    ~Gpu();
    // The int16 store (8 frames of padding), shared with other cores using it.
    bool SetSamples(const int16_t* data, uint32_t frames);
    // The block's input buffer, at least `words` long, valid until Run.
    uint32_t* Input(size_t words);
    // Renders a block for `slots` voice slots; last block's ghosts were
    // `prevGhosts`.  Fills groups/passes/prevBase/curBase.  False = the
    // device is gone.
    bool Run(GpuPush& p, uint32_t slots, uint32_t prevGhosts);
    // Mix planes (planes x frames floats), then the read-back at p.oRead.
    const uint32_t* Output() const;
    const char* Name() const;

    struct Impl;
private:
    explicit Gpu(Impl* impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace svms::core
