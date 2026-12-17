#ifndef SVMS_DRIVER_ENGINEGATE_H
#define SVMS_DRIVER_ENGINEGATE_H

// The gate in front of the engine. Every front-end call that touches the
// engine marks its thread busy for the call; a restart closes the gate,
// waits until no thread is inside, rebuilds the engine and opens it again.
//
// A call pays two plain stores and a load on a slot only its own thread
// writes: the restart pays for the ordering with FlushProcessWriteBuffers
// (either the caller sees the gate closed, or the restart sees it busy).

#if defined(SVMS_XP_COMPAT)
// No in-process restart on the XP build: the gate is never there.
#define SVMS_ENGINE_ENTER_OR_RETURN(value) ((void)0)
#define SVMS_ENGINE_ENTER_WAIT() ((void)0)
namespace svms { struct EngineStepOut {}; }
#else

#include <atomic>
#include <cstdint>
#include <windows.h>

namespace svms {

struct EngineGateSlot {
    std::atomic<uint32_t> depth{0};  // nested calls on this thread
    EngineGateSlot* next = nullptr;
};

inline std::atomic<bool> g_engineGateClosed{false};
inline std::atomic<EngineGateSlot*> g_engineGateSlots{nullptr};

// One slot per thread that ever called in, kept for the process lifetime.
inline EngineGateSlot& ThisThreadGateSlot() {
    thread_local EngineGateSlot* slot = nullptr;
    if (!slot) {
        slot = new EngineGateSlot();
        EngineGateSlot* head = g_engineGateSlots.load(std::memory_order_acquire);
        do {
            slot->next = head;
        } while (!g_engineGateSlots.compare_exchange_weak(
            head, slot, std::memory_order_acq_rel, std::memory_order_acquire));
    }
    return *slot;
}

class EngineUse {
public:
    // wait = true holds the caller until a restart is over (for calls that
    // cannot report "busy"); false gives up at once.
    explicit EngineUse(bool wait) : slot_(ThisThreadGateSlot()) {
        const uint32_t depth = slot_.depth.load(std::memory_order_relaxed);
        for (;;) {
            slot_.depth.store(depth + 1u, std::memory_order_relaxed);
            std::atomic_signal_fence(std::memory_order_seq_cst);
            if (depth != 0u || !g_engineGateClosed.load(std::memory_order_relaxed)) {
                open_ = true;
                return;
            }
            slot_.depth.store(depth, std::memory_order_release);
            if (!wait) return;
            while (g_engineGateClosed.load(std::memory_order_acquire)) Sleep(1);
        }
    }
    ~EngineUse() {
        if (open_)
            slot_.depth.store(slot_.depth.load(std::memory_order_relaxed) - 1u,
                              std::memory_order_release);
    }
    bool Open() const { return open_; }
    EngineUse(const EngineUse&) = delete;
    EngineUse& operator=(const EngineUse&) = delete;

private:
    EngineGateSlot& slot_;
    bool open_ = false;
};

// Leaves the gate for a scope inside a front-end call, then comes back in
// (waiting out a restart). Shutting the engine down joins the link thread,
// which may be the one restarting: inside the gate that would wait forever.
class EngineStepOut {
public:
    EngineStepOut() : slot_(ThisThreadGateSlot()),
                      depth_(slot_.depth.load(std::memory_order_relaxed)) {
        slot_.depth.store(0u, std::memory_order_release);
    }
    ~EngineStepOut() {
        for (;;) {
            slot_.depth.store(depth_, std::memory_order_relaxed);
            std::atomic_signal_fence(std::memory_order_seq_cst);
            if (depth_ == 0u || !g_engineGateClosed.load(std::memory_order_relaxed)) return;
            slot_.depth.store(0u, std::memory_order_release);
            while (g_engineGateClosed.load(std::memory_order_acquire)) Sleep(1);
        }
    }
    EngineStepOut(const EngineStepOut&) = delete;
    EngineStepOut& operator=(const EngineStepOut&) = delete;

private:
    EngineGateSlot& slot_;
    const uint32_t depth_;
};

// Closes the gate and waits until no other thread is inside. False (gate
// left open) when the calling thread is itself inside a front-end call.
inline bool CloseEngineGate() {
    EngineGateSlot& self = ThisThreadGateSlot();
    if (self.depth.load(std::memory_order_relaxed) != 0u) return false;
    bool expected = false;
    while (!g_engineGateClosed.compare_exchange_weak(expected, true,
                                                     std::memory_order_seq_cst)) {
        expected = false;
        Sleep(1);  // another restart is running
    }
    FlushProcessWriteBuffers();
    for (EngineGateSlot* slot = g_engineGateSlots.load(std::memory_order_acquire); slot;
         slot = slot->next)
        while (slot->depth.load(std::memory_order_acquire) != 0u) Sleep(1);
    return true;
}

inline void OpenEngineGate() {
    g_engineGateClosed.store(false, std::memory_order_release);
}

inline bool EngineGateClosed() {
    return g_engineGateClosed.load(std::memory_order_acquire);
}

} // namespace svms

// At the top of a front-end call: give up with `value` while a restart runs.
#define SVMS_ENGINE_ENTER_OR_RETURN(value)        \
    svms::EngineUse svmsEngineUse_(false);         \
    if (!svmsEngineUse_.Open()) return value
// At the top of a front-end call that cannot report "busy": wait it out.
#define SVMS_ENGINE_ENTER_WAIT() svms::EngineUse svmsEngineUse_(true)

#endif // SVMS_XP_COMPAT
#endif
