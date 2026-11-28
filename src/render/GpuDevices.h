#ifndef SVMS_GPU_DEVICES_H
#define SVMS_GPU_DEVICES_H

#include <cstdint>
#include <string>
#include <vector>

namespace svms {
namespace gpu {

// Names of the GPUs synth.gpu_device can pick for `api` (gpu::Api values),
// index = gpu_device.  Only Vulkan (3) and CUDA (5) choose a device; every
// other API returns an empty list, and so does an API whose driver is absent.
// Loads the driver on each call (tens of milliseconds): cache the result.
std::vector<std::string> ListDevices(uint32_t api);

} // namespace gpu
} // namespace svms

#endif
