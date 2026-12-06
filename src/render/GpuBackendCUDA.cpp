// CUDA backend of the GPU render stage (NVIDIA only).
//
// Same contract and buffer layout as the OpenGL backend: the kernels are a
// line-for-line port of VoiceStageGLSL.h (render/gpu/VoiceStageCUDA.cu).  No
// CUDA toolkit is needed at run time and nothing is imported at load time:
// nvcuda.dll / libcuda.so.1 is opened when the stage is enabled and about 30
// driver-API entry points are fetched by hand.  The kernels ship as a fat
// binary (SASS for the common architectures plus PTX) embedded in the DLL; a
// build without the toolkit compiles this file without them and Init reports it.

#include "render/GpuBackend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(SVMS_HAVE_CUDA_KERNELS)
#include "VoiceStageCUDA_fatbin.h"
#endif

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

namespace svms {
namespace gpu {
namespace {

// ── Minimal driver-API declarations (no CUDA headers needed) ────────────
using CUresult = int;
using CUdevice = int;
using CUdeviceptr = unsigned long long;
using CUcontext = struct CUctx_st*;
using CUmodule = struct CUmod_st*;
using CUfunction = struct CUfunc_st*;
using CUstream = struct CUstream_st*;
using CUevent = struct CUevent_st*;

constexpr CUresult CUDA_SUCCESS = 0;
constexpr CUresult CUDA_ERROR_NOT_READY = 600;
constexpr unsigned CU_STREAM_NON_BLOCKING = 0x1;
constexpr unsigned CU_EVENT_DEFAULT = 0x0;
constexpr unsigned CU_EVENT_DISABLE_TIMING = 0x2;
constexpr unsigned CU_MEMHOSTALLOC_PORTABLE = 0x1;
constexpr unsigned CU_MEMHOSTALLOC_DEVICEMAP = 0x2;
constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75;
constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR = 76;

#if defined(_WIN32) && !defined(_WIN64)
#  define SVMS_CUAPI __stdcall
#else
#  define SVMS_CUAPI
#endif

struct CuFns {
    CUresult (SVMS_CUAPI* Init)(unsigned) = nullptr;
    CUresult (SVMS_CUAPI* DriverGetVersion)(int*) = nullptr;
    CUresult (SVMS_CUAPI* DeviceGetCount)(int*) = nullptr;
    CUresult (SVMS_CUAPI* DeviceGet)(CUdevice*, int) = nullptr;
    CUresult (SVMS_CUAPI* DeviceGetName)(char*, int, CUdevice) = nullptr;
    CUresult (SVMS_CUAPI* DeviceGetAttribute)(int*, int, CUdevice) = nullptr;
    CUresult (SVMS_CUAPI* PrimaryCtxRetain)(CUcontext*, CUdevice) = nullptr;
    CUresult (SVMS_CUAPI* PrimaryCtxRelease)(CUdevice) = nullptr;
    CUresult (SVMS_CUAPI* CtxSetCurrent)(CUcontext) = nullptr;
    CUresult (SVMS_CUAPI* ModuleLoadData)(CUmodule*, const void*) = nullptr;
    CUresult (SVMS_CUAPI* ModuleUnload)(CUmodule) = nullptr;
    CUresult (SVMS_CUAPI* ModuleGetFunction)(CUfunction*, CUmodule, const char*) = nullptr;
    CUresult (SVMS_CUAPI* MemAlloc)(CUdeviceptr*, size_t) = nullptr;
    CUresult (SVMS_CUAPI* MemFree)(CUdeviceptr) = nullptr;
    CUresult (SVMS_CUAPI* MemHostAlloc)(void**, size_t, unsigned) = nullptr;
    CUresult (SVMS_CUAPI* MemFreeHost)(void*) = nullptr;
    CUresult (SVMS_CUAPI* MemHostGetDevicePointer)(CUdeviceptr*, void*, unsigned) = nullptr;
    CUresult (SVMS_CUAPI* MemcpyHtoD)(CUdeviceptr, const void*, size_t) = nullptr;
    CUresult (SVMS_CUAPI* MemcpyDtoHAsync)(void*, CUdeviceptr, size_t, CUstream) = nullptr;
    CUresult (SVMS_CUAPI* LaunchKernel)(CUfunction, unsigned, unsigned, unsigned,
                                        unsigned, unsigned, unsigned, unsigned,
                                        CUstream, void**, void**) = nullptr;
    CUresult (SVMS_CUAPI* StreamCreate)(CUstream*, unsigned) = nullptr;
    CUresult (SVMS_CUAPI* StreamDestroy)(CUstream) = nullptr;
    CUresult (SVMS_CUAPI* StreamSynchronize)(CUstream) = nullptr;
    CUresult (SVMS_CUAPI* EventCreate)(CUevent*, unsigned) = nullptr;
    CUresult (SVMS_CUAPI* EventDestroy)(CUevent) = nullptr;
    CUresult (SVMS_CUAPI* EventRecord)(CUevent, CUstream) = nullptr;
    CUresult (SVMS_CUAPI* EventQuery)(CUevent) = nullptr;
    CUresult (SVMS_CUAPI* EventElapsedTime)(float*, CUevent, CUevent) = nullptr;
    CUresult (SVMS_CUAPI* StreamWaitEvent)(CUstream, CUevent, unsigned) = nullptr;
    CUresult (SVMS_CUAPI* LaunchHostFunc)(CUstream, void (SVMS_CUAPI*)(void*), void*) = nullptr;
    CUresult (SVMS_CUAPI* GetErrorName)(CUresult, const char**) = nullptr;
};

// Shared issuer.  Every shard's backend shares the device's primary context,
// and the driver takes one lock per call on it: with many shards most of a
// launch was spent waiting for that lock (77 us on average, single launches up
// to 6 ms at 16 shards).  So a shard only stages its part and queues a job;
// whichever thread holds the issue lock makes the CUDA calls of every queued
// job, its own and the other shards', in queue order.  The driver lock is never
// contended, and no shard waits for another's calls: a shard that finds the
// issue lock taken leaves its job to the holder.
class CudaBackend;

enum IssueKind : uint32_t { kIssuePart, kIssueWake, kIssueDrained };

struct IssueJob {
    CudaBackend* backend;
    IssueKind kind;
    uint32_t part;
};

struct Issuer {
    static constexpr uint32_t kRing = 4096u;   // a power of two
    std::mutex queueLock;
    IssueJob ring[kRing];
    uint32_t head = 0u, tail = 0u;            // guarded by queueLock
    std::mutex issueLock;
};

Issuer& TheIssuer() {
    static Issuer issuer;
    return issuer;
}

class CudaBackend final : public Backend {
public:
    ~CudaBackend() override { Shutdown(); }

    bool Init(uint32_t adapterIndex, std::string& error) override;
    bool UploadStore(const int16_t* data, uint32_t frames) override;
    bool Reserve(uint32_t handleCapacity, uint32_t maxFrames) override;
    bool UploadRows(const UploadRecord* records, uint32_t count) override;
    bool UploadEnvRows(const EnvUploadRecord* records, uint32_t count) override;
    bool Submit(const uint32_t* list, uint32_t count, const uint32_t* envList,
                uint32_t envCount, uint32_t frames, float retireThreshold,
                bool last) override;
    Result Collect(uint64_t timeoutMicros, const float** mixLR,
                   const DynOut** dyn, const EnvDynOut** envDyn) override;
    void Abandon() override;
    void ProfileNs(uint64_t& voice, uint64_t& reduce, uint64_t& env) const override {
        voice = profileNs_[0];
        reduce = profileNs_[1];
        env = profileNs_[2];
    }
    const char* Name() const override { return name_.c_str(); }
    const uint32_t* EnvRetireBits() const override {
        return static_cast<const uint32_t*>(host_[kEnvRetireBits]);
    }
    bool SetEnvBends(const uint32_t* table, uint32_t words) override {
        if (words > kEnvBendWords || host_[kEnvBends] == nullptr) return false;
        std::memcpy(host_[kEnvBends], table, size_t(words) * sizeof(uint32_t));
        return true;
    }
    bool SupportsTimeline() const override { return true; }
    bool SortsOnDevice() const override { return true; }
    void SetPartKeys(const uint32_t* keys, const uint32_t* envKeys, uint32_t varying,
                     uint32_t envVarying) override {
        pendingKeys_ = keys;
        pendingEnvKeys_ = envKeys;
        pendingVarying_ = varying;
        pendingEnvVarying_ = envVarying;
    }
    uint32_t* HostStaging(uint32_t which) override {
        static constexpr Host kHosts[4] = {kListHost, kEnvListHost, kKeyHost, kEnvKeyHost};
        if (which >= 4u || !Drained()) return nullptr;
        return static_cast<uint32_t*>(host_[kHosts[which]]);
    }

private:
    enum Buf {
        kStore, kRows, kPartial, kEnvRows, kState, kTimeline,
        // Device sort (svms_sort_*): keys by list position (one per list),
        // the pass-0 result, the tile counts, and each list's order.
        kKeys, kEnvKeys, kSortTmp, kTileHist, kOrder, kEnvOrder,
        // A sorted part reads its list from, and writes its results to, device
        // memory (in key order those would be scattered bus transactions).
        kListDev, kEnvListDev, kDynDev, kEnvDynDev, kDevBufCount
    };
    // Pinned host memory, mapped into the device.  The kernels read the lists
    // and the row records, and write their results (mix, dynamic state) here
    // directly: no copies, so no copy-engine hand-offs in the part's critical
    // path.
    enum Host {
        kMixRead, kDynRead, kEnvDynRead, kListHost, kEnvListHost,
        kUploadSend, kEnvUploadSend, kEnvRetireBits, kEnvBends, kKeyHost, kEnvKeyHost,
        kHostBufCount
    };
    // Kernel group size / tile (constants of the .cu file).
    static constexpr uint32_t kGroup = 128u;
    static constexpr uint32_t kTile = 4u;
    // Device sort tile and digit count (constants of the .cu file).
    static constexpr uint32_t kSortTile = 1024u;
    static constexpr uint32_t kSortDigits = 4096u;
    // The bend table: 17 offsets and up to 2^18 bends a block.
    static constexpr uint32_t kEnvBendWords = 17u + 2u * (1u << 18);

    struct Part {
        CUevent done = nullptr;
        // A sorted part's results are copied to the host on copy_ (the copy
        // engine) once its kernels have run, overlapping the next part's.
        CUevent rendered = nullptr, reduced = nullptr;
        CUevent timed[6] = {};   // voice, reduce, env start/stop pairs
        bool voiceTimed = false;
        bool envTimed = false;
        bool sorted = false, envSorted = false;   // keys came with the part
        uint32_t varying = 0u, envVarying = 0u;   // key bits that differ
        bool submitted = false;
        uint32_t count = 0u, envCount = 0u, frames = 0u;
        uint32_t listBase = 0u, envBase = 0u;
        // What the issuer launches, written before the part's job is queued.
        uint32_t scatterBase = 0u, scatterCount = 0u;
        uint32_t envScatterBase = 0u, envScatterCount = 0u;
        uint32_t groupBase = 0u, groups = 0u, envGroups = 0u, retireBits = 0u;
        uint64_t seq = 0u;       // the part's job number (issued_ counts them)
    };

    bool Ok(CUresult r, const char* what);
    bool Bind();
    bool Alloc(Buf which, size_t bytes);
    bool AllocHost(Host which, size_t bytes);
    void FreeAll();
    void Shutdown();
    CUresult Kernel(CUfunction f, uint32_t blocks, uint32_t threads, void** args);
    bool Drained();
    static void SVMS_CUAPI Wake(void* self);
    // Issuer side.  Queue returns false when the ring is full.
    bool Queue(IssueKind kind, uint32_t part);
    static void Pump(CudaBackend* self);
    void Issue(IssueKind kind, uint32_t part);
    CUresult IssuePart(uint32_t part, const char*& what);
    CUresult IssueSort(CUdeviceptr keysHost, CUdeviceptr keysDev, CUdeviceptr order,
                       CUdeviceptr listHost, CUdeviceptr listDev, uint32_t count,
                       uint32_t base, uint32_t varying);
    void Flush();
    bool IssueFailed();

    CuFns cu_;
#if defined(_WIN32)
    HMODULE lib_ = nullptr;
#else
    void* lib_ = nullptr;
#endif
    CUdevice device_ = 0;
    CUcontext ctx_ = nullptr;
    CUmodule module_ = nullptr;
    CUstream stream_ = nullptr;
    // A long Collect sleeps on wakeCv_ until a callback queued on notify_
    // counts itself into wakesDone_.
    CUstream notify_ = nullptr;
    CUstream copy_ = nullptr;
    // Recorded behind an abandoned block's queued work; while it is pending
    // (draining_) the staging and lists are still being read.
    CUevent drained_ = nullptr;
    bool draining_ = false;
    uint64_t drainedSeq_ = 0u;
    // Jobs queued by this backend (on its own thread) and issued (by any).
    uint64_t queued_ = 0u;
    std::atomic<uint64_t> issued_{0u};
    // The first error an issued call returned; the backend's own thread folds
    // it into name_.
    std::atomic<CUresult> issueError_{CUDA_SUCCESS};
    const char* issueWhat_ = "";
    bool issueReported_ = false;
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    uint64_t wakesDone_ = 0u;    // guarded by wakeMutex_
    uint64_t wakesSent_ = 0u;
    CUfunction fnVoice_ = nullptr, fnEnv_ = nullptr, fnReduce_ = nullptr,
               fnScatter_ = nullptr, fnEnvScatter_ = nullptr, fnSortHist_ = nullptr,
               fnSortScan_ = nullptr, fnSortScatter_ = nullptr, fnSortDigits_ = nullptr;
    const uint32_t* pendingKeys_ = nullptr;
    const uint32_t* pendingEnvKeys_ = nullptr;
    uint32_t pendingVarying_ = 0xFFFFFFu;
    uint32_t pendingEnvVarying_ = 0xFFFFFFu;
    CUdeviceptr buf_[kDevBufCount] = {};
    size_t bufBytes_[kDevBufCount] = {};
    void* host_[kHostBufCount] = {};
    CUdeviceptr hostDev_[kHostBufCount] = {};   // host_ as the kernels see it
    size_t hostBytes_[kHostBufCount] = {};
    Part parts_[kMaxParts];
    uint32_t partsSubmitted_ = 0u, partsCollected_ = 0u;
    uint32_t listBase_ = 0u, envBase_ = 0u, groupBase_ = 0u;
    // Records staged by Upload*Rows; [*Sent_, *Cursor_) go out with the next
    // Submit.
    uint32_t uploadCursor_ = 0u, envUploadCursor_ = 0u;
    uint32_t uploadSent_ = 0u, envUploadSent_ = 0u;
    uint32_t handleCapacity_ = 0u, maxFrames_ = 0u;
    bool bound_ = false;
    std::thread::id boundThread_;
    bool profile_ = false;
    uint64_t profileNs_[3] = {};
    std::string name_ = "cuda";
    bool created_ = false;
};

template <typename F>
bool Fetch(void* lib, F& slot, const char* name, bool required = true) {
#if defined(_WIN32)
    slot = reinterpret_cast<F>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    slot = reinterpret_cast<F>(dlsym(lib, name));
#endif
    return slot != nullptr || !required;
}

bool CudaBackend::Ok(CUresult r, const char* what) {
    if (r == CUDA_SUCCESS) return true;
    const char* text = nullptr;
    if (cu_.GetErrorName) cu_.GetErrorName(r, &text);
    name_ += std::string(" [") + what + ": " + (text ? text : std::to_string(r).c_str()) + "]";
    return false;
}

bool CudaBackend::Init(uint32_t adapterIndex, std::string& error) {
#if !defined(SVMS_HAVE_CUDA_KERNELS)
    (void)adapterIndex;
    error = "this build has no CUDA kernels (built without the CUDA toolkit)";
    return false;
#else
#if defined(_WIN32)
    lib_ = LoadLibraryW(L"nvcuda.dll");
#else
    lib_ = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!lib_) {
        error = "the NVIDIA driver (nvcuda) is not available";
        return false;
    }
    bool ok = true;
#define SVMS_FETCH(field, name) ok = Fetch(lib_, cu_.field, name) && ok
    SVMS_FETCH(Init, "cuInit");
    SVMS_FETCH(DriverGetVersion, "cuDriverGetVersion");
    SVMS_FETCH(DeviceGetCount, "cuDeviceGetCount");
    SVMS_FETCH(DeviceGet, "cuDeviceGet");
    SVMS_FETCH(DeviceGetName, "cuDeviceGetName");
    SVMS_FETCH(DeviceGetAttribute, "cuDeviceGetAttribute");
    SVMS_FETCH(PrimaryCtxRetain, "cuDevicePrimaryCtxRetain");
    SVMS_FETCH(PrimaryCtxRelease, "cuDevicePrimaryCtxRelease_v2");
    SVMS_FETCH(CtxSetCurrent, "cuCtxSetCurrent");
    SVMS_FETCH(ModuleLoadData, "cuModuleLoadData");
    SVMS_FETCH(ModuleUnload, "cuModuleUnload");
    SVMS_FETCH(ModuleGetFunction, "cuModuleGetFunction");
    SVMS_FETCH(MemAlloc, "cuMemAlloc_v2");
    SVMS_FETCH(MemFree, "cuMemFree_v2");
    SVMS_FETCH(MemHostAlloc, "cuMemHostAlloc");
    SVMS_FETCH(MemFreeHost, "cuMemFreeHost");
    SVMS_FETCH(MemHostGetDevicePointer, "cuMemHostGetDevicePointer_v2");
    SVMS_FETCH(MemcpyHtoD, "cuMemcpyHtoD_v2");
    SVMS_FETCH(MemcpyDtoHAsync, "cuMemcpyDtoHAsync_v2");
    SVMS_FETCH(LaunchKernel, "cuLaunchKernel");
    SVMS_FETCH(StreamCreate, "cuStreamCreate");
    SVMS_FETCH(StreamDestroy, "cuStreamDestroy_v2");
    SVMS_FETCH(StreamSynchronize, "cuStreamSynchronize");
    SVMS_FETCH(EventCreate, "cuEventCreate");
    SVMS_FETCH(EventDestroy, "cuEventDestroy_v2");
    SVMS_FETCH(EventRecord, "cuEventRecord");
    SVMS_FETCH(EventQuery, "cuEventQuery");
    SVMS_FETCH(EventElapsedTime, "cuEventElapsedTime");
    SVMS_FETCH(StreamWaitEvent, "cuStreamWaitEvent");
    SVMS_FETCH(LaunchHostFunc, "cuLaunchHostFunc");
#undef SVMS_FETCH
    Fetch(lib_, cu_.GetErrorName, "cuGetErrorName", false);
    if (!ok) {
        error = "the CUDA driver is missing entry points";
        return false;
    }
    created_ = true;
    CUresult r = cu_.Init(0u);
    if (r != CUDA_SUCCESS) {
        error = "cuInit failed (" + std::to_string(r) + "): no NVIDIA GPU or driver";
        return false;
    }
    int count = 0;
    cu_.DeviceGetCount(&count);
    if (count <= 0 || adapterIndex >= static_cast<uint32_t>(count)) {
        error = "no CUDA device at index " + std::to_string(adapterIndex);
        return false;
    }
    cu_.DeviceGet(&device_, static_cast<int>(adapterIndex));
    char deviceName[128] = {};
    cu_.DeviceGetName(deviceName, static_cast<int>(sizeof(deviceName)), device_);
    int major = 0, minor = 0, driver = 0;
    cu_.DeviceGetAttribute(&major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, device_);
    cu_.DeviceGetAttribute(&minor, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, device_);
    cu_.DriverGetVersion(&driver);
    name_ = std::string("cuda: ") + deviceName + " (sm_" + std::to_string(major) +
            std::to_string(minor) + ", driver " + std::to_string(driver / 1000) +
            "." + std::to_string((driver % 1000) / 10) + ")";
    if (!Ok(cu_.PrimaryCtxRetain(&ctx_, device_), "context")) {
        error = name_;
        return false;
    }
    if (!Ok(cu_.CtxSetCurrent(ctx_), "set context")) {
        error = name_;
        return false;
    }
    bound_ = true;
    boundThread_ = std::this_thread::get_id();
    r = cu_.ModuleLoadData(&module_, svms_cuda_fatbin);
    if (r != CUDA_SUCCESS) {
        // 209: no kernel image for this architecture; 222: PTX newer than the
        // driver.  Either way the stage falls back to another backend.
        error = std::string("the CUDA kernels do not load on ") + deviceName +
                " (error " + std::to_string(r) + ")";
        return false;
    }
    ok = Ok(cu_.ModuleGetFunction(&fnVoice_, module_, "svms_voice"), "svms_voice") &&
         Ok(cu_.ModuleGetFunction(&fnEnv_, module_, "svms_env"), "svms_env") &&
         Ok(cu_.ModuleGetFunction(&fnReduce_, module_, "svms_reduce"), "svms_reduce") &&
         Ok(cu_.ModuleGetFunction(&fnScatter_, module_, "svms_scatter"), "svms_scatter") &&
         Ok(cu_.ModuleGetFunction(&fnEnvScatter_, module_, "svms_env_scatter"),
            "svms_env_scatter") &&
         Ok(cu_.ModuleGetFunction(&fnSortHist_, module_, "svms_sort_hist"), "svms_sort_hist") &&
         Ok(cu_.ModuleGetFunction(&fnSortScan_, module_, "svms_sort_scan"), "svms_sort_scan") &&
         Ok(cu_.ModuleGetFunction(&fnSortScatter_, module_, "svms_sort_scatter"),
            "svms_sort_scatter") &&
         Ok(cu_.ModuleGetFunction(&fnSortDigits_, module_, "svms_sort_digits"),
            "svms_sort_digits");
    if (!ok) {
        error = name_;
        return false;
    }
    if (!Ok(cu_.StreamCreate(&stream_, CU_STREAM_NON_BLOCKING), "stream") ||
        !Ok(cu_.StreamCreate(&notify_, CU_STREAM_NON_BLOCKING), "notify stream") ||
        !Ok(cu_.StreamCreate(&copy_, CU_STREAM_NON_BLOCKING), "copy stream")) {
        error = name_;
        return false;
    }
    if (!Ok(cu_.EventCreate(&drained_, CU_EVENT_DISABLE_TIMING), "event")) {
        error = name_;
        return false;
    }
    profile_ = std::getenv("SVMS_GPU_PROFILE") != nullptr;
    for (Part& p : parts_) {
        if (!Ok(cu_.EventCreate(&p.done, CU_EVENT_DISABLE_TIMING), "event") ||
            !Ok(cu_.EventCreate(&p.rendered, CU_EVENT_DISABLE_TIMING), "event") ||
            !Ok(cu_.EventCreate(&p.reduced, CU_EVENT_DISABLE_TIMING), "event")) {
            error = name_;
            return false;
        }
        if (profile_)
            for (CUevent& e : p.timed) cu_.EventCreate(&e, CU_EVENT_DEFAULT);
    }
    return true;
#endif
}

bool CudaBackend::Bind() {
    // A context is current on one thread at a time.  The audio thread binds it
    // on its first block; a rebuilt audio thread (device change) rebinds it.
    const std::thread::id self = std::this_thread::get_id();
    if (bound_ && boundThread_ == self) return true;
    if (!Ok(cu_.CtxSetCurrent(ctx_), "set context")) return false;
    boundThread_ = self;
    bound_ = true;
    return true;
}

bool CudaBackend::Alloc(Buf which, size_t bytes) {
    if (bytes == 0u) bytes = 16u;
    if (bufBytes_[which] == bytes) return true;
    if (buf_[which]) cu_.MemFree(buf_[which]);
    buf_[which] = 0u;
    bufBytes_[which] = 0u;
    if (!Ok(cu_.MemAlloc(&buf_[which], bytes), "alloc")) return false;
    bufBytes_[which] = bytes;
    return true;
}

bool CudaBackend::AllocHost(Host which, size_t bytes) {
    if (bytes == 0u) bytes = 16u;
    if (hostBytes_[which] == bytes) return true;
    if (host_[which]) cu_.MemFreeHost(host_[which]);
    host_[which] = nullptr;
    hostBytes_[which] = 0u;
    if (!Ok(cu_.MemHostAlloc(&host_[which], bytes,
                             CU_MEMHOSTALLOC_PORTABLE | CU_MEMHOSTALLOC_DEVICEMAP),
            "pinned alloc") ||
        !Ok(cu_.MemHostGetDevicePointer(&hostDev_[which], host_[which], 0u), "map")) {
        return false;
    }
    hostBytes_[which] = bytes;
    return true;
}

bool CudaBackend::UploadStore(const int16_t* data, uint32_t frames) {
    if (!Bind()) return false;
    Flush();   // queued kernels read the store
    cu_.StreamSynchronize(stream_);
    // frames + 8 elements are readable (the sample-store padding contract);
    // whole 32-bit words only.
    const size_t words = (static_cast<size_t>(frames) + 8u) / 2u;
    const size_t bytes = words * 4u;
    // One spare word: the kernel reads the word after the last sample.
    if (!Alloc(kStore, bytes + 16u)) return false;
    return Ok(cu_.MemcpyHtoD(buf_[kStore], data, bytes), "store upload");
}

bool CudaBackend::Reserve(uint32_t handleCapacity, uint32_t maxFrames) {
    if (!Bind()) return false;
    if (handleCapacity == handleCapacity_ && maxFrames == maxFrames_) return true;
    Abandon();
    Flush();
    cu_.StreamSynchronize(stream_);
    cu_.StreamSynchronize(copy_);
    const size_t cap = handleCapacity;
    // Sustained and envelope rows each round their last group up (each part
    // rounds two kernels' last groups up).
    const size_t groups = (cap + kGroup - 1u) / kGroup + 2u * kMaxParts;
    const size_t mixBytes = static_cast<size_t>(maxFrames) * 2u * kMaxParts * 4u;
    const bool ok =
        Alloc(kEnvRows, cap * kEnvRowWords * 4u) &&
        Alloc(kState, cap * kDynWords * 4u) &&
        Alloc(kTimeline, cap * 16u) &&
        Alloc(kRows, cap * kRowWords * 4u) &&
        Alloc(kPartial, groups * maxFrames * 2u * 4u) &&
        AllocHost(kMixRead, mixBytes) &&
        AllocHost(kDynRead, cap * sizeof(DynOut)) &&
        AllocHost(kEnvDynRead, cap * sizeof(EnvDynOut)) &&
        AllocHost(kUploadSend, cap * sizeof(UploadRecord)) &&
        AllocHost(kEnvUploadSend, cap * sizeof(EnvUploadRecord)) &&
        AllocHost(kListHost, cap * sizeof(uint32_t)) &&
        AllocHost(kEnvListHost, cap * sizeof(uint32_t)) &&
        AllocHost(kEnvRetireBits, (cap / 32u + 1u) * sizeof(uint32_t)) &&
        AllocHost(kEnvBends, kEnvBendWords * sizeof(uint32_t)) &&
        AllocHost(kKeyHost, cap * sizeof(uint32_t)) &&
        AllocHost(kEnvKeyHost, cap * sizeof(uint32_t)) &&
        Alloc(kKeys, cap * 4u) && Alloc(kEnvKeys, cap * 4u) && Alloc(kSortTmp, cap * 4u) &&
        Alloc(kOrder, cap * 4u) && Alloc(kEnvOrder, cap * 4u) &&
        Alloc(kTileHist, ((cap / kSortTile + 1u) + 1u) * kSortDigits * 4u) &&
        Alloc(kListDev, cap * 4u) && Alloc(kEnvListDev, cap * 4u) &&
        Alloc(kDynDev, cap * sizeof(DynOut)) && Alloc(kEnvDynDev, cap * sizeof(EnvDynOut));
    if (!ok) return false;
    handleCapacity_ = handleCapacity;
    maxFrames_ = maxFrames;
    uploadCursor_ = envUploadCursor_ = uploadSent_ = envUploadSent_ = 0u;
    return true;
}

CUresult CudaBackend::Kernel(CUfunction f, uint32_t blocks, uint32_t threads,
                             void** args) {
    return cu_.LaunchKernel(f, blocks, 1u, 1u, threads, 1u, 1u, 0u, stream_, args,
                            nullptr);
}

// The kernels read the staged records and the lists in place, and both are
// reused every block, so after an abandoned block they stay untouched until
// its queued work has run: until then the GPU sits blocks out (the stage
// renders them on the CPU).  Rewriting them under a queued kernel would hand
// it rows mixed from two voices, which can index outside the sample store.
bool CudaBackend::Drained() {
    if (!draining_) return true;
    if (issued_.load(std::memory_order_acquire) < drainedSeq_) {
        Pump(this);
        if (issued_.load(std::memory_order_acquire) < drainedSeq_) return false;
    }
    if (IssueFailed()) return false;
    const CUresult r = cu_.EventQuery(drained_);
    if (r == CUDA_ERROR_NOT_READY) return false;
    draining_ = false;
    return Ok(r, "abandoned parts");
}

// The records are only staged here (the caller uploads per job); Submit
// scatters the part's records straight from the staging, one kernel per kind.
bool CudaBackend::UploadRows(const UploadRecord* records, uint32_t count) {
    if (!Drained()) return false;
    if (count == 0u) return true;
    if (uploadCursor_ + count > handleCapacity_) return false;
    std::memcpy(static_cast<UploadRecord*>(host_[kUploadSend]) + uploadCursor_, records,
                static_cast<size_t>(count) * sizeof(UploadRecord));
    uploadCursor_ += count;
    return true;
}

bool CudaBackend::UploadEnvRows(const EnvUploadRecord* records, uint32_t count) {
    if (!Drained()) return false;
    if (count == 0u) return true;
    if (envUploadCursor_ + count > handleCapacity_) return false;
    std::memcpy(static_cast<EnvUploadRecord*>(host_[kEnvUploadSend]) + envUploadCursor_,
                records, static_cast<size_t>(count) * sizeof(EnvUploadRecord));
    envUploadCursor_ += count;
    return true;
}

bool CudaBackend::Submit(const uint32_t* list, uint32_t count,
                         const uint32_t* envList, uint32_t envCount,
                         uint32_t frames, float retireThreshold, bool last) {
    if (partsSubmitted_ != 0u && partsCollected_ == partsSubmitted_) {
        // The previous block is fully collected: this starts a new one.
        partsSubmitted_ = partsCollected_ = 0u;
        listBase_ = envBase_ = groupBase_ = 0u;
    }
    if (!Bind() || !Drained() || listBase_ + count > handleCapacity_ ||
        envBase_ + envCount > handleCapacity_ || frames == 0u ||
        frames > maxFrames_ || partsSubmitted_ >= kMaxParts) {
        return false;
    }
    if (IssueFailed()) return false;
    const uint32_t part = partsSubmitted_;
    Part& p = parts_[part];
    const uint32_t groups = (count + kGroup - 1u) / kGroup;
    const uint32_t envGroups = (envCount + kGroup - 1u) / kGroup;
    // The caller may have written a list straight into its staging buffer
    // (HostStaging): then there is nothing to copy.
    const auto stage = [this](Host which, uint32_t base, const uint32_t* src,
                              uint32_t n) {
        uint32_t* dst = static_cast<uint32_t*>(host_[which]) + base;
        if (dst != src) std::memmove(dst, src, static_cast<size_t>(n) * 4u);
    };
    stage(kListHost, listBase_, list, count);
    stage(kEnvListHost, envBase_, envList, envCount);
    p.sorted = pendingKeys_ != nullptr && count != 0u;
    p.envSorted = pendingEnvKeys_ != nullptr && envCount != 0u;
    p.varying = pendingVarying_;
    p.envVarying = pendingEnvVarying_;
    if (p.sorted) stage(kKeyHost, listBase_, pendingKeys_, count);
    if (p.envSorted) stage(kEnvKeyHost, envBase_, pendingEnvKeys_, envCount);
    pendingKeys_ = pendingEnvKeys_ = nullptr;
    p.scatterBase = uploadSent_;
    p.scatterCount = uploadCursor_ - uploadSent_;
    p.envScatterBase = envUploadSent_;
    p.envScatterCount = envUploadCursor_ - envUploadSent_;
    p.voiceTimed = profile_ && count != 0u;
    p.envTimed = profile_ && envCount != 0u;
    p.count = count;
    p.envCount = envCount;
    p.frames = frames;
    p.listBase = listBase_;
    p.envBase = envBase_;
    p.groupBase = groupBase_;
    p.groups = groups;
    p.envGroups = envGroups;
    std::memcpy(&p.retireBits, &retireThreshold, sizeof(p.retireBits));
    if (!Queue(kIssuePart, part)) return false;
    p.seq = queued_;
    p.submitted = true;
    uploadSent_ = uploadCursor_;
    envUploadSent_ = envUploadCursor_;
    listBase_ += count;
    envBase_ += envCount;
    groupBase_ += groups + envGroups;
    ++partsSubmitted_;
    if (last) {
        uploadCursor_ = envUploadCursor_ = uploadSent_ = envUploadSent_ = 0u;
    }
    Pump(this);
    return true;
}

// The part's calls: the record scatters, both render kernels and the
// reduction, then the done event.  The kernels write mix and dynamic state into
// mapped host memory, visible once that event has passed.
CUresult CudaBackend::IssuePart(uint32_t part, const char*& what) {
    const Part& p = parts_[part];
    CUresult r = CUDA_SUCCESS;
    what = "launch";
    if (p.scatterCount != 0u) {
        CUdeviceptr rows = buf_[kRows], up = hostDev_[kUploadSend], state = buf_[kState];
        uint32_t cnt = p.scatterCount, base = p.scatterBase;
        void* args[] = {&rows, &up, &state, &cnt, &base};
        if ((r = Kernel(fnScatter_, (cnt + 15u) / 16u, 256u, args)) != CUDA_SUCCESS) return r;
    }
    if (p.envScatterCount != 0u) {
        CUdeviceptr rows = buf_[kEnvRows], up = hostDev_[kEnvUploadSend], state = buf_[kState],
                    timeline = buf_[kTimeline];
        uint32_t cnt = p.envScatterCount, base = p.envScatterBase;
        void* args[] = {&rows, &up, &state, &timeline, &cnt, &base};
        if ((r = Kernel(fnEnvScatter_, (cnt + 7u) / 8u, 288u, args)) != CUDA_SUCCESS) return r;
    }
    if (p.count != 0u) {
        CUdeviceptr store = buf_[kStore], rows = buf_[kRows], listv = hostDev_[kListHost],
                    dyn = hostDev_[kDynRead], state = buf_[kState], partial = buf_[kPartial];
        uint32_t n = p.count, f = p.frames, lb = p.listBase, gb = p.groupBase;
        CUdeviceptr order = buf_[kOrder];
        uint32_t sorted = p.sorted ? 1u : 0u;
        if (p.sorted) {
            if ((r = IssueSort(hostDev_[kKeyHost], buf_[kKeys], order, listv, buf_[kListDev],
                               n, lb, p.varying)) != CUDA_SUCCESS) {
                what = "sort";
                return r;
            }
            listv = buf_[kListDev];
            dyn = buf_[kDynDev];
        }
        void* args[] = {&store, &rows, &listv, &dyn, &state, &partial, &n, &f, &lb, &gb,
                        &order, &sorted};
        if (p.voiceTimed) cu_.EventRecord(p.timed[0], stream_);
        if ((r = Kernel(fnVoice_, p.groups, kGroup, args)) != CUDA_SUCCESS) return r;
        if (p.voiceTimed) cu_.EventRecord(p.timed[1], stream_);
    }
    if (p.envCount != 0u) {
        CUdeviceptr store = buf_[kStore], erows = buf_[kEnvRows],
                    elist = hostDev_[kEnvListHost], edyn = hostDev_[kEnvDynRead],
                    state = buf_[kState], partial = buf_[kPartial], timeline = buf_[kTimeline],
                    retired = hostDev_[kEnvRetireBits], bends = hostDev_[kEnvBends];
        uint32_t n = p.envCount, f = p.frames, eb = p.envBase, gb = p.groupBase + p.groups,
                 retireBits = p.retireBits;
        CUdeviceptr order = buf_[kEnvOrder];
        uint32_t sorted = p.envSorted ? 1u : 0u;
        if (p.envSorted) {
            if ((r = IssueSort(hostDev_[kEnvKeyHost], buf_[kEnvKeys], order, elist,
                               buf_[kEnvListDev], n, eb, p.envVarying)) != CUDA_SUCCESS) {
                what = "sort";
                return r;
            }
            elist = buf_[kEnvListDev];
            edyn = buf_[kEnvDynDev];
        }
        void* args[] = {&store, &erows, &elist, &edyn, &state, &partial, &n, &f,
                        &eb, &gb, &retireBits, &timeline, &retired, &bends, &order, &sorted};
        if (p.envTimed) cu_.EventRecord(p.timed[4], stream_);
        if ((r = Kernel(fnEnv_, p.envGroups, kGroup, args)) != CUDA_SUCCESS) return r;
        if (p.envTimed) cu_.EventRecord(p.timed[5], stream_);
    }
    const bool copies = (p.sorted && p.count != 0u) || (p.envSorted && p.envCount != 0u);
    if (copies) {
        what = "result copy";
        if ((r = cu_.EventRecord(p.rendered, stream_)) != CUDA_SUCCESS ||
            (r = cu_.StreamWaitEvent(copy_, p.rendered, 0u)) != CUDA_SUCCESS)
            return r;
        if (p.sorted && p.count != 0u &&
            (r = cu_.MemcpyDtoHAsync(
                 static_cast<char*>(host_[kDynRead]) + size_t(p.listBase) * sizeof(DynOut),
                 buf_[kDynDev] + size_t(p.listBase) * sizeof(DynOut),
                 size_t(p.count) * sizeof(DynOut), copy_)) != CUDA_SUCCESS)
            return r;
        if (p.envSorted && p.envCount != 0u &&
            (r = cu_.MemcpyDtoHAsync(
                 static_cast<char*>(host_[kEnvDynRead]) + size_t(p.envBase) * sizeof(EnvDynOut),
                 buf_[kEnvDynDev] + size_t(p.envBase) * sizeof(EnvDynOut),
                 size_t(p.envCount) * sizeof(EnvDynOut), copy_)) != CUDA_SUCCESS)
            return r;
        what = "launch";
    }
    {
        CUdeviceptr partial = buf_[kPartial], mix = hostDev_[kMixRead];
        uint32_t f = p.frames, g = p.groups + p.envGroups, gf = p.groupBase,
                 mb = part * p.frames * 2u;
        void* args[] = {&partial, &mix, &f, &g, &gf, &mb};
        if (profile_) cu_.EventRecord(p.timed[2], stream_);
        if ((r = Kernel(fnReduce_, (f * 2u + 63u) / 64u, 64u, args)) != CUDA_SUCCESS) return r;
        if (profile_) cu_.EventRecord(p.timed[3], stream_);
    }
    what = "event record";
    if (!copies) return cu_.EventRecord(p.done, stream_);
    // Done once both the reduction and the copies have run.
    if ((r = cu_.EventRecord(p.reduced, stream_)) != CUDA_SUCCESS ||
        (r = cu_.StreamWaitEvent(copy_, p.reduced, 0u)) != CUDA_SUCCESS)
        return r;
    return cu_.EventRecord(p.done, copy_);
}

// Orders list positions [base, base + count) by their keys into
// order[base, +count): two digit passes of hist, scan, digits and scatter.  A
// digit that is the same for every key (no `varying` bit in it) would leave
// the order as it is, so its pass is skipped; one pass always runs, as the
// first pass also copies the keys and the list to the device.
CUresult CudaBackend::IssueSort(CUdeviceptr keysHost, CUdeviceptr keysDev, CUdeviceptr order,
                                CUdeviceptr listHost, CUdeviceptr listDev, uint32_t count,
                                uint32_t base, uint32_t varying) {
    CUresult r = CUDA_SUCCESS;
    uint32_t tiles = (count + kSortTile - 1u) / kSortTile;
    CUdeviceptr tmp = buf_[kSortTmp], hist = buf_[kTileHist];
    CUdeviceptr totals = hist + size_t(tiles) * kSortDigits * 4u;
    const bool high = (varying >> 12) != 0u;
    const bool low = (varying & (kSortDigits - 1u)) != 0u || !high;
    uint32_t first = 1u;
    for (uint32_t shift = 0u; shift <= 12u; shift += 12u) {
        if (!(shift == 0u ? low : high)) continue;
        CUdeviceptr in = tmp, out = shift == 0u && high ? tmp : order;
        uint32_t s = shift;
        void* h[] = {&keysHost, &keysDev, &in, &hist, &count, &base, &s, &tiles,
                     &listHost, &listDev, &first};
        if ((r = Kernel(fnSortHist_, tiles, 256u, h)) != CUDA_SUCCESS) return r;
        void* sc[] = {&hist, &totals, &tiles};
        if ((r = Kernel(fnSortScan_, kSortDigits / 8u, 256u, sc)) != CUDA_SUCCESS) return r;
        void* dg[] = {&totals};
        if ((r = Kernel(fnSortDigits_, 1u, 1024u, dg)) != CUDA_SUCCESS) return r;
        void* x[] = {&keysDev, &in, &out, &hist, &count, &base, &s, &tiles, &totals,
                     &first};
        if ((r = Kernel(fnSortScatter_, tiles, 256u, x)) != CUDA_SUCCESS) return r;
        first = 0u;
    }
    return r;
}

bool CudaBackend::Queue(IssueKind kind, uint32_t part) {
    Issuer& q = TheIssuer();
    std::lock_guard<std::mutex> lock(q.queueLock);
    if (q.tail - q.head >= Issuer::kRing) return false;
    q.ring[q.tail++ & (Issuer::kRing - 1u)] = IssueJob{this, kind, part};
    ++queued_;
    return true;
}

// Issues queued jobs while this thread holds the issue lock.  A job queued
// after the holder's last look is caught by its look after unlocking.
void CudaBackend::Pump(CudaBackend* self) {
    Issuer& q = TheIssuer();
    if (!self->Bind()) return;
    for (;;) {
        if (!q.issueLock.try_lock()) return;
        CUcontext current = self->ctx_;
        for (;;) {
            IssueJob job;
            {
                std::lock_guard<std::mutex> lock(q.queueLock);
                if (q.head == q.tail) break;
                job = q.ring[q.head++ & (Issuer::kRing - 1u)];
            }
            if (job.backend->ctx_ != current) {
                current = job.backend->ctx_;
                job.backend->cu_.CtxSetCurrent(current);
            }
            job.backend->Issue(job.kind, job.part);
        }
        if (current != self->ctx_) self->cu_.CtxSetCurrent(self->ctx_);
        q.issueLock.unlock();
        std::lock_guard<std::mutex> lock(q.queueLock);
        if (q.head == q.tail) return;
    }
}

void CudaBackend::Issue(IssueKind kind, uint32_t part) {
    if (issueError_.load(std::memory_order_relaxed) == CUDA_SUCCESS) {
        const char* what = "";
        CUresult r = CUDA_SUCCESS;
        if (kind == kIssuePart) {
            r = IssuePart(part, what);
        } else if (kind == kIssueWake) {
            what = "notify";
            r = cu_.StreamWaitEvent(notify_, parts_[part].done, 0u);
            if (r == CUDA_SUCCESS) r = cu_.LaunchHostFunc(notify_, &CudaBackend::Wake, this);
        } else {
            what = "abandon";
            // Both streams: abandoned parts may still be copying.
            r = cu_.EventRecord(drained_, stream_);
            if (r == CUDA_SUCCESS) r = cu_.StreamWaitEvent(copy_, drained_, 0u);
            if (r == CUDA_SUCCESS) r = cu_.EventRecord(drained_, copy_);
        }
        if (r != CUDA_SUCCESS) {
            issueWhat_ = what;
            issueError_.store(r, std::memory_order_release);
            // Through the mutex, so a Collect between its check and its wait
            // still gets the notification.
            { std::lock_guard<std::mutex> lock(wakeMutex_); }
            wakeCv_.notify_all();
        }
    }
    // The last touch: once issued_ covers every queued job, Shutdown may run.
    issued_.fetch_add(1u, std::memory_order_release);
}

void CudaBackend::Flush() {
    while (issued_.load(std::memory_order_acquire) < queued_) {
        Pump(this);
        std::this_thread::yield();
    }
}

bool CudaBackend::IssueFailed() {
    const CUresult r = issueError_.load(std::memory_order_acquire);
    if (r == CUDA_SUCCESS) return false;
    if (!issueReported_) {
        issueReported_ = true;
        Ok(r, issueWhat_);
    }
    return true;
}

void CudaBackend::Abandon() {
    // The GPU may still finish the parts in flight; nothing reads the results,
    // and the next block's work queues behind them on the same stream.
    if (partsSubmitted_ > partsCollected_) {
        if (Queue(kIssueDrained, 0u)) {
            draining_ = true;
            drainedSeq_ = queued_;
            Pump(this);
        } else if (Bind()) {
            Flush();
            cu_.StreamSynchronize(stream_);
        }
    }
    // A part's launch parameters stay: its job may not be issued yet (the next
    // block reuses a part only once Drained says everything has run).
    for (Part& p : parts_) p.submitted = false;
    partsSubmitted_ = partsCollected_ = 0u;
    listBase_ = envBase_ = groupBase_ = 0u;
    uploadCursor_ = envUploadCursor_ = uploadSent_ = envUploadSent_ = 0u;
}

Result CudaBackend::Collect(uint64_t timeoutMicros, const float** mixLR,
                            const DynOut** dyn, const EnvDynOut** envDyn) {
    if (partsCollected_ >= partsSubmitted_) return Result::Idle;
    const uint32_t part = partsCollected_;
    Part& p = parts_[part];
    if (!p.submitted) return Result::Idle;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    // An hour or more is forever (and keeps the deadline arithmetic in range).
    const bool forever = timeoutMicros >= 3600ull * 1000000ull;
    const Clock::time_point deadline =
        forever ? Clock::time_point::max() : start + std::chrono::microseconds(timeoutMicros);
    // The part's calls may still be queued (another shard is issuing): its
    // event means nothing until they have been made.
    while (issued_.load(std::memory_order_acquire) < p.seq) {
        if (Clock::now() >= deadline) return Result::Late;   // caller abandons
        Pump(this);
        _mm_pause();
    }
    if (IssueFailed()) {
        std::fprintf(stderr, "[SVMS] CUDA stage lost: %s\n", name_.c_str());
        return Result::Lost;
    }
    // Small blocks finish within tens of microseconds: a short spin catches
    // them without a callback round trip.  Every query takes the driver's
    // context lock, which the other shards need, so the queries back off to
    // one every couple of microseconds (about twenty over the whole spin).
    const Clock::time_point spinEnd = (std::min)(start + std::chrono::microseconds(50), deadline);
    CUresult r = cu_.EventQuery(p.done);
    for (uint32_t pauses = 16u; r == CUDA_ERROR_NOT_READY && Clock::now() < spinEnd;
         pauses = (std::min)(pauses * 2u, 128u)) {
        for (uint32_t i = 0u; i < pauses; ++i) _mm_pause();
        r = cu_.EventQuery(p.done);
    }
    if (r == CUDA_ERROR_NOT_READY) {
        // Sleep until a callback queued behind the part's done event (on the
        // second stream: one on stream_ would hold the next part's work until
        // it ran) wakes us.  Callbacks run in queue order, so a count of the
        // ones that ran tells whether ours has.
        if (Clock::now() >= deadline) return Result::Late;   // caller abandons
        if (!Queue(kIssueWake, part)) {
            Ok(CUDA_ERROR_NOT_READY, "issue queue full");
            std::fprintf(stderr, "[SVMS] CUDA stage lost: %s\n", name_.c_str());
            return Result::Lost;
        }
        const uint64_t ticket = ++wakesSent_;
        Pump(this);
        std::unique_lock<std::mutex> lock(wakeMutex_);
        while (wakesDone_ < ticket) {
            if (issueError_.load(std::memory_order_acquire) != CUDA_SUCCESS) break;
            // A failed stream never runs its callback: the event is checked
            // every 100 ms so a lost device ends the wait instead of hanging it.
            const Clock::time_point poll = Clock::now() + std::chrono::milliseconds(100);
            wakeCv_.wait_until(lock, (std::min)(poll, deadline));
            if (wakesDone_ >= ticket) break;
            if (Clock::now() >= deadline) return Result::Late;
            lock.unlock();
            r = cu_.EventQuery(p.done);
            lock.lock();
            if (r != CUDA_ERROR_NOT_READY) break;
        }
        lock.unlock();
        if (IssueFailed()) {
            std::fprintf(stderr, "[SVMS] CUDA stage lost: %s\n", name_.c_str());
            return Result::Lost;
        }
        if (r == CUDA_ERROR_NOT_READY) r = CUDA_SUCCESS;   // the callback ran
    }
    if (r != CUDA_SUCCESS) {
        Ok(r, "part wait");
        std::fprintf(stderr, "[SVMS] CUDA stage lost: %s\n", name_.c_str());
        return Result::Lost;
    }
    if (p.voiceTimed || p.envTimed || profile_) {
        for (uint32_t q = 0; q < 3u; ++q) {
            if ((q == 0u && !p.voiceTimed) || (q == 2u && !p.envTimed)) continue;
            const uint32_t slot = q == 0u ? 0u : (q == 1u ? 2u : 4u);
            float ms = 0.0f;
            if (cu_.EventElapsedTime(&ms, p.timed[slot], p.timed[slot + 1u]) == CUDA_SUCCESS)
                profileNs_[q] += static_cast<uint64_t>(ms * 1.0e6f);
        }
    }
    ++partsCollected_;
    *mixLR = static_cast<const float*>(host_[kMixRead]) +
             static_cast<size_t>(part) * p.frames * 2u;
    *dyn = static_cast<const DynOut*>(host_[kDynRead]);
    *envDyn = static_cast<const EnvDynOut*>(host_[kEnvDynRead]);
    return Result::Ok;
}

void SVMS_CUAPI CudaBackend::Wake(void* self) {
    // Runs on the driver's callback thread, in stream order: no CUDA calls here.
    CudaBackend& b = *static_cast<CudaBackend*>(self);
    {
        std::lock_guard<std::mutex> lock(b.wakeMutex_);
        ++b.wakesDone_;
    }
    b.wakeCv_.notify_all();
}

void CudaBackend::FreeAll() {
    for (CUdeviceptr& b : buf_) {
        if (b) cu_.MemFree(b);
        b = 0u;
    }
    for (void*& h : host_) {
        if (h) cu_.MemFreeHost(h);
        h = nullptr;
    }
}

void CudaBackend::Shutdown() {
    if (!created_) return;
    if (ctx_ && cu_.CtxSetCurrent(ctx_) == CUDA_SUCCESS) {
        bound_ = false;   // this thread may not be the audio thread
        Flush();          // no queued job may outlive us
        if (stream_) cu_.StreamSynchronize(stream_);
        if (copy_) cu_.StreamSynchronize(copy_);
        // Every pending callback has run once this returns (they point at us).
        if (notify_) cu_.StreamSynchronize(notify_);
        for (Part& p : parts_) {
            if (p.done) cu_.EventDestroy(p.done);
            if (p.rendered) cu_.EventDestroy(p.rendered);
            if (p.reduced) cu_.EventDestroy(p.reduced);
            for (CUevent e : p.timed)
                if (e) cu_.EventDestroy(e);
            p = Part{};
        }
        if (drained_) cu_.EventDestroy(drained_);
        drained_ = nullptr;
        draining_ = false;
        FreeAll();
        if (stream_) cu_.StreamDestroy(stream_);
        if (notify_) cu_.StreamDestroy(notify_);
        if (copy_) cu_.StreamDestroy(copy_);
        if (module_) cu_.ModuleUnload(module_);
        cu_.PrimaryCtxRelease(device_);
        cu_.CtxSetCurrent(nullptr);
    }
    stream_ = nullptr;
    notify_ = nullptr;
    copy_ = nullptr;
    module_ = nullptr;
    ctx_ = nullptr;
    created_ = false;
    // The driver library stays loaded for the life of the process.
}

}  // namespace

std::unique_ptr<Backend> CreateCudaBackend() {
    return std::unique_ptr<Backend>(new CudaBackend());
}

}  // namespace gpu
}  // namespace svms
