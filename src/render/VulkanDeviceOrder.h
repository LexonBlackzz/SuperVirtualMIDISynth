#ifndef SVMS_VULKAN_DEVICE_ORDER_H
#define SVMS_VULKAN_DEVICE_ORDER_H

// The order synth.gpu_device counts Vulkan devices in: Vulkan 1.1 devices with
// a compute queue family, discrete GPUs first, then integrated, then the rest,
// each group in the loader's order.  The GPU stage and the Configurator's
// device list both use this, so index N names the same GPU in both.
// Include after <vulkan/vulkan.h> (VK_NO_PROTOTYPES): `Fns` is any table with
// EnumeratePhysicalDevices, GetPhysicalDeviceProperties and
// GetPhysicalDeviceQueueFamilyProperties members.

#include <algorithm>
#include <cstdint>
#include <vector>

namespace svms {
namespace gpu {

struct VulkanCandidate {
    VkPhysicalDevice device;
    uint32_t family;   // compute family, compute-only preferred
    uint32_t queues;
    int rank;
};

template <typename Fns>
std::vector<VulkanCandidate> OrderVulkanDevices(const Fns& vk, VkInstance instance) {
    uint32_t n = 0u;
    vk.EnumeratePhysicalDevices(instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devices(n);
    if (n) vk.EnumeratePhysicalDevices(instance, &n, devices.data());
    devices.resize(n);
    std::vector<VulkanCandidate> found;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties props;
        vk.GetPhysicalDeviceProperties(d, &props);
        if (props.apiVersion < VK_API_VERSION_1_1) continue;
        uint32_t qn = 0u;
        vk.GetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> fams(qn);
        if (qn) vk.GetPhysicalDeviceQueueFamilyProperties(d, &qn, fams.data());
        // A compute family without graphics keeps the work off the 3D engine.
        int best = -1;
        uint32_t family = 0u;
        for (uint32_t i = 0u; i < qn; ++i) {
            if ((fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0u) continue;
            const int score = (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) ? 1 : 2;
            if (score > best) {
                best = score;
                family = i;
            }
        }
        if (best < 0) continue;
        const int rank = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 0
                         : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 2;
        found.push_back({d, family, fams[family].queueCount, rank});
    }
    std::stable_sort(found.begin(), found.end(),
                     [](const VulkanCandidate& a, const VulkanCandidate& b) {
                         return a.rank < b.rank;
                     });
    return found;
}

} // namespace gpu
} // namespace svms

#endif
