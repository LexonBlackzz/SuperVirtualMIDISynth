#include "render/GpuDevices.h"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

#if defined(SVMS_HAVE_VULKAN)
#  define VK_NO_PROTOTYPES
#  include <vulkan/vulkan.h>
#  include "render/VulkanDeviceOrder.h"
#endif

namespace svms {
namespace gpu {
namespace {

void* OpenLibrary(const char* windowsName, const char* posixName) {
#if defined(_WIN32)
    (void)posixName;
    return LoadLibraryA(windowsName);
#else
    (void)windowsName;
    return dlopen(posixName, RTLD_NOW | RTLD_LOCAL);
#endif
}

template <typename F>
bool Fetch(void* lib, F& slot, const char* name) {
#if defined(_WIN32)
    slot = reinterpret_cast<F>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    slot = reinterpret_cast<F>(dlsym(lib, name));
#endif
    return slot != nullptr;
}

#if defined(SVMS_HAVE_VULKAN)
void CloseLibrary(void* lib) {
#if defined(_WIN32)
    FreeLibrary(static_cast<HMODULE>(lib));
#else
    dlclose(lib);
#endif
}

struct ListFns {
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
};

std::vector<std::string> ListVulkan() {
    std::vector<std::string> names;
    void* lib = OpenLibrary("vulkan-1.dll", "libvulkan.so.1");
    if (!lib) return names;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    if (Fetch(lib, gipa, "vkGetInstanceProcAddr")) {
        auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "SuperVirtualMIDISynth";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &app;
        VkInstance instance = VK_NULL_HANDLE;
        if (create && create(&ci, nullptr, &instance) == VK_SUCCESS) {
            ListFns vk;
            vk.EnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
                gipa(instance, "vkEnumeratePhysicalDevices"));
            vk.GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                gipa(instance, "vkGetPhysicalDeviceProperties"));
            vk.GetPhysicalDeviceQueueFamilyProperties =
                reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
                    gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
            auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(
                gipa(instance, "vkDestroyInstance"));
            if (vk.EnumeratePhysicalDevices && vk.GetPhysicalDeviceProperties &&
                vk.GetPhysicalDeviceQueueFamilyProperties) {
                for (const VulkanCandidate& c : OrderVulkanDevices(vk, instance)) {
                    VkPhysicalDeviceProperties props;
                    vk.GetPhysicalDeviceProperties(c.device, &props);
                    names.emplace_back(props.deviceName);
                }
            }
            if (destroy) destroy(instance, nullptr);
        }
    }
    CloseLibrary(lib);
    return names;
}
#endif

#if defined(_WIN32) && !defined(_WIN64)
#  define SVMS_CUAPI __stdcall
#else
#  define SVMS_CUAPI
#endif

// The CUDA stage takes cuDeviceGet(gpu_device), so the driver's order is ours.
std::vector<std::string> ListCuda() {
    std::vector<std::string> names;
    void* lib = OpenLibrary("nvcuda.dll", "libcuda.so.1");
    if (!lib) return names;
    int (SVMS_CUAPI* init)(unsigned) = nullptr;
    int (SVMS_CUAPI* count)(int*) = nullptr;
    int (SVMS_CUAPI* get)(int*, int) = nullptr;
    int (SVMS_CUAPI* name)(char*, int, int) = nullptr;
    int n = 0;
    if (Fetch(lib, init, "cuInit") && Fetch(lib, count, "cuDeviceGetCount") &&
        Fetch(lib, get, "cuDeviceGet") && Fetch(lib, name, "cuDeviceGetName") &&
        init(0u) == 0 && count(&n) == 0) {
        for (int i = 0; i < n; ++i) {
            int device = 0;
            char buffer[256] = {};
            if (get(&device, i) != 0 || name(buffer, int(sizeof(buffer)), device) != 0)
                buffer[0] = '\0';
            names.emplace_back(buffer[0] ? buffer : "CUDA device");
        }
    }
    // nvcuda stays loaded: unloading the CUDA driver after cuInit is unsafe.
    return names;
}

} // namespace

std::vector<std::string> ListDevices(uint32_t api) {
#if defined(SVMS_HAVE_VULKAN)
    if (api == 3u) return ListVulkan();
#endif
    if (api == 5u) return ListCuda();
    return {};
}

} // namespace gpu
} // namespace svms
