// The v4 GPU stage's device side (see Gpu.h).  vulkan-1 is opened at run
// time; the SDK is needed only to build (headers, and glslc for Gpu.comp).
#include "core/Gpu.h"

#include "core/GpuLayout.h"

#include <algorithm>
#include <cstring>
#include <list>
#include <mutex>
#include <vector>

#if defined(SVMS_HAVE_VULKAN)

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "render/VulkanDeviceOrder.h"

#include "CoreGpu_spv.h"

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

namespace svms::core {
namespace {

#define SVMS_V4_INSTANCE_FNS(X)                                                     \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties)   \
    X(GetPhysicalDeviceProperties2) X(GetPhysicalDeviceQueueFamilyProperties)       \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceFeatures) X(CreateDevice) \
    X(GetDeviceProcAddr)
#define SVMS_V4_DEVICE_FNS(X)                                                       \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer)             \
    X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) \
    X(MapMemory) X(CreateShaderModule) X(DestroyShaderModule)                       \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) \
    X(DestroyPipelineLayout) X(CreateComputePipelines) X(DestroyPipeline)           \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets)      \
    X(UpdateDescriptorSets) X(CreateCommandPool) X(DestroyCommandPool)              \
    X(ResetCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer)             \
    X(EndCommandBuffer) X(CmdBindPipeline) X(CmdBindDescriptorSets)                 \
    X(CmdPushConstants) X(CmdDispatch) X(CmdCopyBuffer) X(CmdPipelineBarrier)       \
    X(QueueSubmit) X(CreateFence) X(DestroyFence) X(ResetFences) X(WaitForFences)   \
    X(DeviceWaitIdle)

struct Fns {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance CreateInstance = nullptr;
#define X(n) PFN_vk##n n = nullptr;
    SVMS_V4_INSTANCE_FNS(X)
    SVMS_V4_DEVICE_FNS(X)
#undef X
};

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0u;
    void* map = nullptr;
};

// The process-wide device: one context for every core (separate devices are
// separate contexts the driver time-slices).  `lock` guards everything here.
struct Device {
    std::mutex lock;
    uint32_t refs = 0u, index = 0u, queues = 1u, nextQueue = 0u, family = 0u;
    Fns vk;
#if defined(_WIN32)
    HMODULE lib = nullptr;
#else
    void* lib = nullptr;
#endif
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps{};
    std::string name;
    std::mutex queueLocks[16];
    struct Store { const int16_t* data; uint32_t frames; Buffer b; uint32_t refs; };
    std::list<Store> stores;   // addresses stay put
};
Device& Dev() {
    static Device* d = new Device();   // lives until exit
    return *d;
}

bool Open(Device& d, uint32_t index, std::string& error) {
#if defined(_WIN32)
    d.lib = LoadLibraryA("vulkan-1.dll");
    auto get = d.lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(d.lib, "vkGetInstanceProcAddr")) : nullptr;
#else
    d.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    auto get = d.lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(d.lib, "vkGetInstanceProcAddr")) : nullptr;
#endif
    if (!get) { error = "no Vulkan loader"; return false; }
    Fns& vk = d.vk;
    vk.GetInstanceProcAddr = get;
    vk.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "SVMS v4";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (!vk.CreateInstance || vk.CreateInstance(&ici, nullptr, &d.instance) != VK_SUCCESS) {
        error = "no Vulkan 1.1 driver";
        return false;
    }
    bool ok = true;
#define X(n) ok = (vk.n = reinterpret_cast<PFN_vk##n>(get(d.instance, "vk" #n))) != nullptr && ok;
    SVMS_V4_INSTANCE_FNS(X)
#undef X
    if (!ok) { error = "the Vulkan loader lacks entry points"; return false; }
    const std::vector<svms::gpu::VulkanCandidate> found = svms::gpu::OrderVulkanDevices(vk, d.instance);
    if (index >= found.size()) { error = "no Vulkan compute device " + std::to_string(index); return false; }
    d.phys = found[index].device;
    d.family = found[index].family;
    d.queues = (std::max)(1u, (std::min)(found[index].queues, 16u));
    VkPhysicalDeviceSubgroupProperties sub{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props.pNext = &sub;
    vk.GetPhysicalDeviceProperties2(d.phys, &props);
    VkPhysicalDeviceFeatures have{};
    vk.GetPhysicalDeviceFeatures(d.phys, &have);
    d.name = props.properties.deviceName;
    const VkSubgroupFeatureFlags need = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT |
                                        VK_SUBGROUP_FEATURE_VOTE_BIT | VK_SUBGROUP_FEATURE_SHUFFLE_BIT;
    if (!have.shaderInt64 || sub.subgroupSize < 32u || (sub.supportedOperations & need) != need ||
        !(sub.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT)) {
        error = d.name + " lacks 64-bit integers or 32-wide subgroup arithmetic";
        return false;
    }
    float prio[16];
    std::fill(prio, prio + 16, 1.0f);
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = d.family;
    qci.queueCount = d.queues;
    qci.pQueuePriorities = prio;
    VkPhysicalDeviceFeatures want{};
    want.shaderInt64 = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1u;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &want;
    if (vk.CreateDevice(d.phys, &dci, nullptr, &d.device) != VK_SUCCESS) { error = "vkCreateDevice failed"; return false; }
#define X(n) ok = (vk.n = reinterpret_cast<PFN_vk##n>(vk.GetDeviceProcAddr(d.device, "vk" #n))) != nullptr && ok;
    SVMS_V4_DEVICE_FNS(X)
#undef X
    if (!ok) { error = "the Vulkan driver lacks entry points"; return false; }
    vk.GetPhysicalDeviceMemoryProperties(d.phys, &d.memProps);
    d.index = index;
    return true;
}

void Close(Device& d) {
    if (d.device) d.vk.DestroyDevice(d.device, nullptr);
    if (d.instance) d.vk.DestroyInstance(d.instance, nullptr);
    d.device = VK_NULL_HANDLE;
    d.instance = VK_NULL_HANDLE;
#if defined(_WIN32)
    if (d.lib) FreeLibrary(d.lib);
#else
    if (d.lib) dlclose(d.lib);
#endif
    d.lib = nullptr;
}

// Device-local, or host-visible and mapped (`cached` prefers host-cached).
bool Alloc(Device& d, Buffer& b, VkDeviceSize size, bool host, bool cached = false) {
    const Fns& vk = d.vk;
    b = Buffer{};
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = (std::max)(size, VkDeviceSize(16u));
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vk.CreateBuffer(d.device, &bi, nullptr, &b.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vk.GetBufferMemoryRequirements(d.device, b.buf, &req);
    const VkMemoryPropertyFlags must = host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                            : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkMemoryPropertyFlags nice = cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0u;
    int type = -1;
    for (int pass = 0; pass < 2 && type < 0; ++pass)
        for (uint32_t i = 0u; i < d.memProps.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags f = d.memProps.memoryTypes[i].propertyFlags;
            if ((req.memoryTypeBits & (1u << i)) && (f & must) == must && (pass == 1 || (f & nice) == nice)) {
                type = int(i);
                break;
            }
        }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = uint32_t(type);
    if (type < 0 || vk.AllocateMemory(d.device, &ai, nullptr, &b.mem) != VK_SUCCESS ||
        vk.BindBufferMemory(d.device, b.buf, b.mem, 0u) != VK_SUCCESS ||
        (host && vk.MapMemory(d.device, b.mem, 0u, VK_WHOLE_SIZE, 0u, &b.map) != VK_SUCCESS)) {
        if (b.buf) vk.DestroyBuffer(d.device, b.buf, nullptr);
        if (b.mem) vk.FreeMemory(d.device, b.mem, nullptr);
        b = Buffer{};
        return false;
    }
    b.size = bi.size;
    return true;
}
void Free(Device& d, Buffer& b) {
    if (b.buf) d.vk.DestroyBuffer(d.device, b.buf, nullptr);
    if (b.mem) d.vk.FreeMemory(d.device, b.mem, nullptr);   // unmaps too
    b = Buffer{};
}

}  // namespace

struct Gpu::Impl {
    Device& d = Dev();
    VkQueue queue = VK_NULL_HANDLE;
    std::mutex* queueLock = nullptr;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline pipes[4]{};
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // The input is written on the host and copied to the device before the
    // dispatches: the shader reads it per item, and over the bus that cost
    // more than the whole render at short blocks.  The output goes the other
    // way for the same reason.
    Buffer state, input, inputDev, partial, output, outputDev;
    VkDeviceSize inputBytes = 0u;
    const Device::Store* store = nullptr;
    Buffer empty;                        // stands in for a missing sample store
    uint32_t slotCap = 0u, ghostCap = 0u, bank = 0u;
    std::vector<Buffer> garbage;
    bool joined = false, lost = false;
    std::string name;

    bool Init(uint32_t index, std::string& error) {
        std::lock_guard<std::mutex> g(d.lock);
        if (d.refs && d.index != index) { error = "the GPU stage already runs on another device"; return false; }
        if (!d.refs && !Open(d, index, error)) { Close(d); return false; }
        ++d.refs;
        joined = true;
        const uint32_t q = d.nextQueue++ % d.queues;
        d.vk.GetDeviceQueue(d.device, d.family, q, &queue);
        queueLock = &d.queueLocks[q];
        name = "vulkan: " + d.name;
        const Fns& vk = d.vk;
        VkDescriptorSetLayoutBinding binds[5];
        for (uint32_t i = 0u; i < 5u; ++i)
            binds[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo sli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        sli.bindingCount = 5u;
        sli.pBindings = binds;
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(GpuPush)};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1u;
        pli.pSetLayouts = &setLayout;
        pli.pushConstantRangeCount = 1u;
        pli.pPushConstantRanges = &range;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sizeof(svms_spv_core_gpu);
        mi.pCode = svms_spv_core_gpu;
        VkShaderModule module = VK_NULL_HANDLE;
        bool ok = vk.CreateDescriptorSetLayout(d.device, &sli, nullptr, &setLayout) == VK_SUCCESS &&
                  vk.CreatePipelineLayout(d.device, &pli, nullptr, &pipeLayout) == VK_SUCCESS &&
                  vk.CreateShaderModule(d.device, &mi, nullptr, &module) == VK_SUCCESS;
        for (uint32_t m = 0u; ok && m < 4u; ++m) {
            VkSpecializationMapEntry entry{0u, 0u, sizeof(uint32_t)};
            VkSpecializationInfo spec{1u, &entry, sizeof(uint32_t), &m};
            VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            pi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0u,
                        VK_SHADER_STAGE_COMPUTE_BIT, module, "main", &spec};
            pi.layout = pipeLayout;
            ok = vk.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1u, &pi, nullptr, &pipes[m]) == VK_SUCCESS;
        }
        if (module) vk.DestroyShaderModule(d.device, module, nullptr);
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5u};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = 1u;
        dpi.poolSizeCount = 1u;
        dpi.pPoolSizes = &size;
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.queueFamilyIndex = d.family;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1u;
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        ok = ok && vk.CreateDescriptorPool(d.device, &dpi, nullptr, &descPool) == VK_SUCCESS;
        dai.descriptorPool = descPool;
        dai.descriptorSetCount = 1u;
        dai.pSetLayouts = &setLayout;
        ok = ok && vk.AllocateDescriptorSets(d.device, &dai, &set) == VK_SUCCESS &&
             vk.CreateCommandPool(d.device, &cpi, nullptr, &cmdPool) == VK_SUCCESS;
        cai.commandPool = cmdPool;
        ok = ok && vk.AllocateCommandBuffers(d.device, &cai, &cmd) == VK_SUCCESS &&
             vk.CreateFence(d.device, &fci, nullptr, &fence) == VK_SUCCESS &&
             Alloc(d, empty, 16u, false);
        if (!ok) error = "could not set up the Vulkan pipeline on " + d.name;
        return ok;
    }

    void ReleaseStore() {
        if (!store) return;
        std::lock_guard<std::mutex> g(d.lock);
        for (auto it = d.stores.begin(); it != d.stores.end(); ++it)
            if (&*it == store) {
                if (--it->refs == 0u) { Free(d, it->b); d.stores.erase(it); }
                break;
            }
        store = nullptr;
    }

    ~Impl() {
        if (!joined) return;
        const Fns& vk = d.vk;
        vk.DeviceWaitIdle(d.device);
        ReleaseStore();
        for (Buffer* b : {&state, &input, &inputDev, &partial, &output, &outputDev, &empty}) Free(d, *b);
        for (Buffer& b : garbage) Free(d, b);
        if (fence) vk.DestroyFence(d.device, fence, nullptr);
        if (cmdPool) vk.DestroyCommandPool(d.device, cmdPool, nullptr);
        if (descPool) vk.DestroyDescriptorPool(d.device, descPool, nullptr);
        for (VkPipeline p : pipes) if (p) vk.DestroyPipeline(d.device, p, nullptr);
        if (pipeLayout) vk.DestroyPipelineLayout(d.device, pipeLayout, nullptr);
        if (setLayout) vk.DestroyDescriptorSetLayout(d.device, setLayout, nullptr);
        std::lock_guard<std::mutex> g(d.lock);
        if (--d.refs == 0u) Close(d);
    }

    // Records into `cmd` and runs it.  False = device lost.
    bool Submit() {
        const Fns& vk = d.vk;
        VkResult r;
        {
            std::lock_guard<std::mutex> g(*queueLock);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &cmd;
            r = vk.QueueSubmit(queue, 1u, &si, fence);
        }
        if (r == VK_SUCCESS) r = vk.WaitForFences(d.device, 1u, &fence, VK_TRUE, 10000000000ull);
        vk.ResetFences(d.device, 1u, &fence);
        return r == VK_SUCCESS;
    }
    void Begin() {
        d.vk.ResetCommandPool(d.device, cmdPool, 0u);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        d.vk.BeginCommandBuffer(cmd, &bi);
    }
    void Barrier(VkPipelineStageFlags from, VkPipelineStageFlags to, VkAccessFlags toAccess) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = toAccess;
        d.vk.CmdPipelineBarrier(cmd, from, to, 0u, 1u, &mb, 0u, nullptr, 0u, nullptr);
    }
};

Gpu::Gpu(Impl* impl) : impl_(impl) {}
Gpu::~Gpu() = default;

std::unique_ptr<Gpu> Gpu::Create(uint32_t device, std::string& error) {
    std::unique_ptr<Impl> impl(new (std::nothrow) Impl());
    if (!impl || !impl->Init(device, error)) return nullptr;
    return std::unique_ptr<Gpu>(new Gpu(impl.release()));
}

const char* Gpu::Name() const { return impl_->name.c_str(); }
const uint32_t* Gpu::Output() const { return static_cast<const uint32_t*>(impl_->output.map); }

bool Gpu::SetSamples(const int16_t* data, uint32_t frames) {
    Impl& m = *impl_;
    m.ReleaseStore();
    if (!data || !frames) return true;
    Device& d = m.d;
    std::lock_guard<std::mutex> g(d.lock);
    for (Device::Store& s : d.stores)
        if (s.data == data && s.frames == frames) { ++s.refs; m.store = &s; return true; }
    const VkDeviceSize bytes = (VkDeviceSize(frames) + 8u) * 2u;
    Buffer stage, b;
    if (!Alloc(d, stage, bytes, true)) return false;
    if (!Alloc(d, b, bytes, false)) { Free(d, stage); return false; }
    std::memcpy(stage.map, data, size_t(bytes));
    m.Begin();
    const VkBufferCopy c{0u, 0u, bytes};
    d.vk.CmdCopyBuffer(m.cmd, stage.buf, b.buf, 1u, &c);
    d.vk.EndCommandBuffer(m.cmd);
    const bool ok = m.Submit();
    Free(d, stage);
    if (!ok) { Free(d, b); return false; }
    d.stores.push_back(Device::Store{data, frames, b, 1u});
    m.store = &d.stores.back();
    return true;
}

uint32_t* Gpu::Input(size_t words) {
    Impl& m = *impl_;
    const VkDeviceSize bytes = VkDeviceSize(words) * 4u;
    if (m.input.size < bytes) {
        Free(m.d, m.input);
        if (!Alloc(m.d, m.input, bytes + bytes / 2u, true)) return nullptr;
    }
    m.inputBytes = bytes;
    return static_cast<uint32_t*>(m.input.map);
}

bool Gpu::Run(GpuPush& p, uint32_t slots, uint32_t prevGhosts) {
    Impl& m = *impl_;
    if (m.lost) return false;
    Device& d = m.d;
    const Fns& vk = d.vk;
    constexpr VkDeviceSize kRec = GV_WORDS * 4u;
    // Workgroups: one pass over the items when the group planes stay small,
    // else several passes adding into fewer planes (channel buses: 16x).
    const uint32_t maxGroups = p.planes > 2u ? 64u : 2048u;
    const uint32_t need = (p.nItems + G_GROUP - 1u) / G_GROUP;
    p.groups = (std::max)(1u, (std::min)(need, maxGroups));
    p.passes = (std::max)(1u, (need + p.groups - 1u) / p.groups);

    m.Begin();
    // State: slots | ghost bank 0 | ghost bank 1.  Growing keeps the slots
    // and last block's ghosts.
    const uint32_t prevBank = m.bank, curBank = m.bank ^ 1u;
    if (slots > m.slotCap || (std::max)(p.nGhosts, prevGhosts) > m.ghostCap || !m.state.buf) {
        const uint32_t sc = (std::max)(slots, m.slotCap), gc = (std::max)({p.nGhosts, prevGhosts, m.ghostCap * 2u, 64u});
        Buffer next;
        if (!Alloc(d, next, (VkDeviceSize(sc) + 2u * gc) * kRec, false)) { m.lost = true; return false; }
        if (m.state.buf) {
            VkBufferCopy c[2] = {{0u, 0u, VkDeviceSize(m.slotCap) * kRec},
                                 {(VkDeviceSize(m.slotCap) + prevBank * m.ghostCap) * kRec,
                                  (VkDeviceSize(sc) + prevBank * gc) * kRec, VkDeviceSize(prevGhosts) * kRec}};
            vk.CmdCopyBuffer(m.cmd, m.state.buf, next.buf, prevGhosts ? 2u : 1u, c);
            m.Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            m.garbage.push_back(m.state);
        }
        m.state = next;
        m.slotCap = sc;
        m.ghostCap = gc;
    }
    p.prevBase = m.slotCap + prevBank * m.ghostCap;
    p.curBase = m.slotCap + curBank * m.ghostCap;
    const VkDeviceSize partBytes = VkDeviceSize(p.groups) * p.planes * p.frames * 4u;
    const VkDeviceSize outBytes = (VkDeviceSize(p.oRead) + VkDeviceSize(p.nItems) * GO_WORDS) * 4u;
    if (m.partial.size < partBytes) {
        m.garbage.push_back(m.partial);
        if (!Alloc(d, m.partial, partBytes + partBytes / 2u, false)) { m.lost = true; return false; }
    }
    if (m.output.size < outBytes) {
        Free(d, m.output);
        m.garbage.push_back(m.outputDev);
        if (!Alloc(d, m.output, outBytes + outBytes / 2u, true, true) ||
            !Alloc(d, m.outputDev, outBytes + outBytes / 2u, false)) { m.lost = true; return false; }
    }
    if (m.inputDev.size < m.inputBytes) {
        m.garbage.push_back(m.inputDev);
        if (!Alloc(d, m.inputDev, m.input.size, false)) { m.lost = true; return false; }
    }
    if (m.inputBytes) {
        const VkBufferCopy c{0u, 0u, m.inputBytes};
        vk.CmdCopyBuffer(m.cmd, m.input.buf, m.inputDev.buf, 1u, &c);
        m.Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    const Buffer* bufs[5] = {m.store ? &m.store->b : &m.empty, &m.state, m.inputDev.buf ? &m.inputDev : &m.empty,
                             &m.partial, &m.outputDev};
    VkDescriptorBufferInfo info[5];
    VkWriteDescriptorSet w[5];
    for (uint32_t i = 0u; i < 5u; ++i) {
        info[i] = {bufs[i]->buf, 0u, VK_WHOLE_SIZE};
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, m.set, i, 0u, 1u,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &info[i], nullptr};
    }
    vk.UpdateDescriptorSets(d.device, 5u, w, 0u, nullptr);
    vk.CmdBindDescriptorSets(m.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m.pipeLayout, 0u, 1u, &m.set, 0u, nullptr);
    vk.CmdPushConstants(m.cmd, m.pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(GpuPush), &p);
    const uint32_t counts[4] = {(p.nGhosts + G_GROUP - 1u) / G_GROUP, (p.nUploads + G_GROUP - 1u) / G_GROUP,
                                p.groups, (p.planes * p.frames + G_GROUP - 1u) / G_GROUP};
    for (uint32_t k = 0u; k < 4u; ++k) {
        if (!counts[k]) continue;
        vk.CmdBindPipeline(m.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m.pipes[k]);
        vk.CmdDispatch(m.cmd, counts[k], 1u, 1u);
        m.Barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                k == 3u ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                k == 3u ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    const VkBufferCopy back{0u, 0u, outBytes};
    vk.CmdCopyBuffer(m.cmd, m.outputDev.buf, m.output.buf, 1u, &back);
    m.Barrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
    vk.EndCommandBuffer(m.cmd);
    if (!m.Submit()) { m.lost = true; return false; }
    for (Buffer& b : m.garbage) Free(d, b);
    m.garbage.clear();
    m.bank = curBank;
    return true;
}

}  // namespace svms::core

#else  // no Vulkan SDK at build time

namespace svms::core {
struct Gpu::Impl {};
Gpu::Gpu(Impl* impl) : impl_(impl) {}
Gpu::~Gpu() = default;
std::unique_ptr<Gpu> Gpu::Create(uint32_t, std::string& error) {
    error = "this build has no Vulkan support";
    return nullptr;
}
bool Gpu::SetSamples(const int16_t*, uint32_t) { return false; }
uint32_t* Gpu::Input(size_t) { return nullptr; }
bool Gpu::Run(GpuPush&, uint32_t, uint32_t) { return false; }
const uint32_t* Gpu::Output() const { return nullptr; }
const char* Gpu::Name() const { return ""; }
}  // namespace svms::core

#endif
