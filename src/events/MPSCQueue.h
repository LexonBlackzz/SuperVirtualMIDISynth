#ifndef SVMS_MPSC_QUEUE_H
#define SVMS_MPSC_QUEUE_H

#include "synth/Types.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace svms {

// Consumer-side ring prefetch: on deep queues the next cells are cold, and
// the single consumer knows exactly where the next pops will land. Depth 4
// cells (96 B) reliably reaches the next cache line beyond the current one.
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#define SVMS_MPSCQ_PREFETCH(addr) _mm_prefetch( \
    reinterpret_cast<const char*>(addr), _MM_HINT_T0)
#elif defined(__GNUC__)
#define SVMS_MPSCQ_PREFETCH(addr) __builtin_prefetch(addr, 0, 3)
#else
#define SVMS_MPSCQ_PREFETCH(addr) ((void)0)
#endif

template <typename T, uint32_t Capacity>
class MPSCQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "MPSC capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>);

    struct Cell {
        std::atomic<uint64_t> sequence;
        T value;
    };

public:
    MPSCQueue() : enqueue_(0), dequeue_(0) {
        cells_ = static_cast<Cell*>(::operator new[](sizeof(Cell) * Capacity,
                                                     std::align_val_t{64}));
        for (uint64_t i = 0; i < Capacity; ++i)
            new (&cells_[i]) Cell{std::atomic<uint64_t>(i), T{}};
    }

    ~MPSCQueue() {
        for (uint32_t i = 0; i < Capacity; ++i) cells_[i].~Cell();
        ::operator delete[](cells_, std::align_val_t{64});
    }

    MPSCQueue(const MPSCQueue&) = delete;
    MPSCQueue& operator=(const MPSCQueue&) = delete;

    bool TryPush(const T& value) noexcept {
        uint64_t position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            Cell& cell = cells_[position & (Capacity - 1u)];
            const uint64_t sequence = cell.sequence.load(std::memory_order_acquire);
            const intptr_t difference = static_cast<intptr_t>(sequence - position);
            if (difference == 0) {
                if (enqueue_.compare_exchange_weak(position, position + 1,
                        std::memory_order_relaxed, std::memory_order_relaxed)) {
                    cell.value = value;
                    cell.sequence.store(position + 1, std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = enqueue_.load(std::memory_order_relaxed);
            }
        }
    }

    // Reserve one contiguous producer range with a single CAS, then publish
    // each cell in FIFO order. This is all-or-nothing so callers can retain
    // their existing lossless backpressure and priority-shedding decisions.
    bool TryPushBatch(const T* values, uint32_t count) noexcept {
        if (count == 0u) return true;
        if (!values || count > Capacity) return false;
        uint64_t position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            bool retry = false;
            for (uint32_t i = 0u; i < count; ++i) {
                Cell& cell = cells_[static_cast<size_t>(
                    (position + i) & (Capacity - 1u))];
                const uint64_t sequence =
                    cell.sequence.load(std::memory_order_acquire);
                const intptr_t difference = static_cast<intptr_t>(
                    sequence - (position + i));
                if (difference < 0) return false;
                if (difference > 0) {
                    position = enqueue_.load(std::memory_order_relaxed);
                    retry = true;
                    break;
                }
            }
            if (retry) continue;
            if (!enqueue_.compare_exchange_weak(
                    position, position + count,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                continue;
            }
            for (uint32_t i = 0u; i < count; ++i) {
                Cell& cell = cells_[static_cast<size_t>(
                    (position + i) & (Capacity - 1u))];
                cell.value = values[i];
                cell.sequence.store(position + i + 1u,
                                    std::memory_order_release);
            }
            return true;
        }
    }

    bool TryPop(T& value) noexcept {
        const uint64_t position = dequeue_.load(std::memory_order_relaxed);
        Cell& cell = cells_[position & (Capacity - 1u)];
        const uint64_t sequence = cell.sequence.load(std::memory_order_acquire);
        if (static_cast<intptr_t>(sequence - (position + 1)) != 0) return false;
        value = cell.value;
        cell.sequence.store(position + Capacity, std::memory_order_release);
        dequeue_.store(position + 1, std::memory_order_relaxed);
        return true;
    }

    uint32_t Size() const noexcept {
        const uint64_t head = enqueue_.load(std::memory_order_acquire);
        const uint64_t tail = dequeue_.load(std::memory_order_acquire);
        const uint64_t size = head - tail;
        return static_cast<uint32_t>(size > Capacity ? Capacity : size);
    }

private:
    Cell* cells_ = nullptr;
    alignas(64) std::atomic<uint64_t> enqueue_;
    alignas(64) std::atomic<uint64_t> dequeue_;
};

// Runtime-sized bounded MPSC queue. Capacity is selected while the engine is
// stopped; producers and the single consumer then use the same sequence-cell
// algorithm as the fixed-size test queue. The requested capacity is rounded
// up to a power of two so indexing is a mask, never a 64-bit integer division
// on the producer or compiler hot path.
//
// Cell sequences are stored relative to the cell's own index
// (stored = sequence - index), so all-zero memory is a valid empty ring.
// The storage comes straight from the OS zero-page allocator and is never
// touched at configure time: resident memory follows what has actually been
// used, not the configured capacity. On Windows it is only address space until
// the first push: a player that sends from one thread uses FastProducerRing and
// never needs these.
template <typename T>
class DynamicMPSCQueue {
    static_assert(std::is_trivially_copyable_v<T>);

    struct Cell {
        std::atomic<uint64_t> sequence;
        T value;
    };

public:
    DynamicMPSCQueue() = default;
    ~DynamicMPSCQueue() { Release(); }

    DynamicMPSCQueue(const DynamicMPSCQueue&) = delete;
    DynamicMPSCQueue& operator=(const DynamicMPSCQueue&) = delete;

    bool ConfigureCapacity(uint32_t capacity) noexcept {
        if (capacity < 2u ||
            static_cast<size_t>(capacity) >
                (std::numeric_limits<size_t>::max)() / sizeof(Cell)) {
            return false;
        }
        uint32_t rounded = 2u;
        while (rounded < capacity) rounded <<= 1u;
        // Page-aligned OS blocks put every lane's cell[i] at the same offset
        // modulo 4 KiB, so the producer's store into one lane falsely stalls
        // its next load from another (4K aliasing, ~25% producer rate).
        // Stagger each queue's base by a different multiple of 64 bytes.
        static std::atomic<uint32_t> nextColor{0u};
        const size_t color = static_cast<size_t>(
            (nextColor.fetch_add(1u, std::memory_order_relaxed) * 17u) % 61u)
            * 64u;
        void* block = AllocateZeroed(
            sizeof(Cell) * static_cast<size_t>(rounded) + 4096u);
        if (!block) return false;
        Cell* replacement = reinterpret_cast<Cell*>(
            static_cast<unsigned char*>(block) + color);
        Release();
        block_ = block;
        blockBytes_ = sizeof(Cell) * static_cast<size_t>(rounded) + 4096u;
        cells_ = replacement;
        capacity_ = rounded;
        capacityMask_ = rounded - 1u;
        enqueue_.store(0u, std::memory_order_relaxed);
        dequeue_.store(0u, std::memory_order_relaxed);
        return true;
    }

    bool TryPush(const T& value) noexcept {
        if (!Backed()) return false;
        uint64_t position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            const uint64_t index = position & capacityMask_;
            Cell& cell = cells_[static_cast<size_t>(index)];
            const uint64_t sequence =
                cell.sequence.load(std::memory_order_acquire) + index;
            const intptr_t difference =
                static_cast<intptr_t>(sequence - position);
            if (difference == 0) {
                if (enqueue_.compare_exchange_weak(
                        position, position + 1u,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                    cell.value = value;
                    cell.sequence.store(position + 1u - index,
                                        std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = enqueue_.load(std::memory_order_relaxed);
            }
        }
    }

    bool TryPushBatch(const T* values, uint32_t count) noexcept {
        if (count == 0u) return true;
        if (!values || count > capacity_ || !Backed()) return false;
        uint64_t position = enqueue_.load(std::memory_order_relaxed);
        for (;;) {
            bool retry = false;
            for (uint32_t i = 0u; i < count; ++i) {
                const uint64_t index = (position + i) & capacityMask_;
                Cell& cell = cells_[static_cast<size_t>(index)];
                const uint64_t sequence =
                    cell.sequence.load(std::memory_order_acquire) + index;
                const intptr_t difference = static_cast<intptr_t>(
                    sequence - (position + i));
                if (difference < 0) return false;
                if (difference > 0) {
                    position = enqueue_.load(std::memory_order_relaxed);
                    retry = true;
                    break;
                }
            }
            if (retry) continue;
            if (!enqueue_.compare_exchange_weak(
                    position, position + count,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed)) {
                continue;
            }
            for (uint32_t i = 0u; i < count; ++i) {
                const uint64_t index = (position + i) & capacityMask_;
                Cell& cell = cells_[static_cast<size_t>(index)];
                cell.value = values[i];
                cell.sequence.store(position + i + 1u - index,
                                    std::memory_order_release);
            }
            return true;
        }
    }

    bool TryPop(T& value) noexcept {
        if (!backed_.load(std::memory_order_acquire)) return false;
        const uint64_t position = dequeue_.load(std::memory_order_relaxed);
        const uint64_t index = position & capacityMask_;
        Cell& cell = cells_[static_cast<size_t>(index)];
        const uint64_t sequence =
            cell.sequence.load(std::memory_order_acquire) + index;
        if (static_cast<intptr_t>(sequence - (position + 1u)) != 0)
            return false;
        value = cell.value;
        SVMS_MPSCQ_PREFETCH(
            &cells_[static_cast<size_t>((position + 4u) & capacityMask_)]);
        cell.sequence.store(position + capacity_ - index,
                            std::memory_order_release);
        dequeue_.store(position + 1u, std::memory_order_relaxed);
        return true;
    }

    uint32_t Size() const noexcept {
        const uint64_t head = enqueue_.load(std::memory_order_acquire);
        const uint64_t tail = dequeue_.load(std::memory_order_acquire);
        const uint64_t size = head - tail;
        return static_cast<uint32_t>(size > capacity_ ? capacity_ : size);
    }

    uint32_t CapacityValue() const noexcept { return capacity_; }

private:
    // Zero-filled once Backed, demand-paged, >= 64-byte aligned. Cell is trivially
    // copyable with an all-zero valid state, so no construction is needed.
    static void* AllocateZeroed(size_t bytes) noexcept {
#ifdef _WIN32
        return VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_READWRITE);
#else
        return std::calloc(1u, bytes);
#endif
    }
    // Producers: puts memory behind the storage at the first push. Several may
    // do it at once: committing twice changes nothing. Without memory the push
    // fails like one into a full queue, and the next one tries again.
    bool Backed() noexcept {
        if (backed_.load(std::memory_order_acquire)) return true;
        if (!cells_) return false;
#ifdef _WIN32
        if (!VirtualAlloc(block_, blockBytes_, MEM_COMMIT, PAGE_READWRITE))
            return false;
#endif
        backed_.store(true, std::memory_order_release);
        return true;
    }
    static void FreeZeroed(void* p) noexcept {
#ifdef _WIN32
        if (p) VirtualFree(p, 0, MEM_RELEASE);
#else
        std::free(p);
#endif
    }

    void Release() noexcept {
        backed_.store(false, std::memory_order_relaxed);
        FreeZeroed(block_);
        block_ = nullptr;
        cells_ = nullptr;
        capacity_ = 0u;
    }

    std::atomic<bool> backed_{false};
    void* block_ = nullptr;
    size_t blockBytes_ = 0u;
    Cell* cells_ = nullptr;
    uint32_t capacity_ = 0u;
    uint32_t capacityMask_ = 0u;
    alignas(64) std::atomic<uint64_t> enqueue_{0u};
    alignas(64) std::atomic<uint64_t> dequeue_{0u};
};

// Single-producer / single-consumer ring for the one thread that feeds the
// driver almost all of the time (the MIDI player). The producer never does a
// locked operation and never loads a line the consumer writes on the hot path:
// it writes the cell and release-stores its tail (plain stores on x86, absorbed
// by the store buffer); it re-reads the consumer's head only when the ring
// looks full. The consumer mirrors that with a cached tail. Both sides keep
// their private indices on their own cache lines.
template <typename T>
class FastProducerRing {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    FastProducerRing() = default;
    ~FastProducerRing() { Release(); }
    FastProducerRing(const FastProducerRing&) = delete;
    FastProducerRing& operator=(const FastProducerRing&) = delete;

    // Engine stopped only: not safe against a running producer/consumer.
    bool ConfigureCapacity(uint32_t capacity) noexcept {
        if (capacity < 2u) return false;
        uint32_t rounded = 2u;
        while (rounded < capacity) rounded <<= 1u;
        Release();
#ifdef _WIN32
        cells_ = static_cast<T*>(VirtualAlloc(
            nullptr, sizeof(T) * static_cast<size_t>(rounded),
            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
        cells_ = static_cast<T*>(
            std::calloc(static_cast<size_t>(rounded), sizeof(T)));
#endif
        if (!cells_) return false;
        capacity_ = rounded;
        mask_ = rounded - 1u;
        producerTail_ = 0u;
        producerCachedHead_ = 0u;
        consumerHead_ = 0u;
        consumerCachedTail_ = 0u;
        tailPublished_.store(0u, std::memory_order_relaxed);
        headPublished_.store(0u, std::memory_order_relaxed);
        return true;
    }

    // Producer thread only.
    bool TryPush(const T& value) noexcept {
        if (!cells_) return false;
        const uint64_t tail = producerTail_;
        if (tail - producerCachedHead_ >= capacity_) {
            producerCachedHead_ =
                headPublished_.load(std::memory_order_acquire);
            if (tail - producerCachedHead_ >= capacity_) return false;
        }
        cells_[static_cast<size_t>(tail & mask_)] = value;
        producerTail_ = tail + 1u;
        tailPublished_.store(tail + 1u, std::memory_order_release);
        return true;
    }

    // Producer thread only: all `count` events or none, one tail publish.
    bool TryPushBatch(const T* values, uint32_t count) noexcept {
        if (!cells_ || count > capacity_) return false;
        const uint64_t tail = producerTail_;
        if (tail + count - producerCachedHead_ > capacity_) {
            producerCachedHead_ =
                headPublished_.load(std::memory_order_acquire);
            if (tail + count - producerCachedHead_ > capacity_) return false;
        }
        for (uint32_t i = 0u; i < count; ++i)
            cells_[static_cast<size_t>((tail + i) & mask_)] = values[i];
        producerTail_ = tail + count;
        tailPublished_.store(tail + count, std::memory_order_release);
        return true;
    }

    // Consumer thread only.
    bool TryPop(T& value) noexcept {
        if (!cells_) return false;
        const uint64_t head = consumerHead_;
        if (head == consumerCachedTail_) {
            consumerCachedTail_ =
                tailPublished_.load(std::memory_order_acquire);
            if (head == consumerCachedTail_) return false;
        }
        value = cells_[static_cast<size_t>(head & mask_)];
        consumerHead_ = head + 1u;
        headPublished_.store(head + 1u, std::memory_order_release);
        return true;
    }

    // Any thread (telemetry / pressure).
    uint32_t Size() const noexcept {
        const uint64_t tail = tailPublished_.load(std::memory_order_acquire);
        const uint64_t head = headPublished_.load(std::memory_order_acquire);
        const uint64_t size = tail - head;
        return static_cast<uint32_t>(size > capacity_ ? capacity_ : size);
    }
    uint32_t CapacityValue() const noexcept { return capacity_; }

private:
    void Release() noexcept {
#ifdef _WIN32
        if (cells_) VirtualFree(cells_, 0, MEM_RELEASE);
#else
        std::free(cells_);
#endif
        cells_ = nullptr;
        capacity_ = 0u;
    }

    T* cells_ = nullptr;
    uint32_t capacity_ = 0u;
    uint32_t mask_ = 0u;
    alignas(64) uint64_t producerTail_ = 0u;
    uint64_t producerCachedHead_ = 0u;
    alignas(64) std::atomic<uint64_t> tailPublished_{0u};
    alignas(64) uint64_t consumerHead_ = 0u;
    uint64_t consumerCachedTail_ = 0u;
    alignas(64) std::atomic<uint64_t> headPublished_{0u};
};

enum class EventLane : uint8_t { State, Loud, UpperMedium, Medium, Quiet };

template <typename T>
class PriorityEventIngress {
public:
    struct OrderedMergeState {
        T heads[6]{};
        uint8_t heap[6]{};
        uint8_t queued[6]{};
        uint8_t heapCount = 0u;
        uint8_t pollCountdown = 0u;
    };

    PriorityEventIngress() { (void)ConfigureCapacity(393216u); }

    bool ConfigureCapacity(uint32_t totalCapacity) noexcept {
        if (totalCapacity < 12u) return false;
        const uint32_t state = totalCapacity / 3u;
        const uint32_t loud = totalCapacity / 3u;
        const uint32_t upperMedium = totalCapacity / 6u;
        const uint32_t medium = totalCapacity / 12u;
        const uint32_t quiet =
            totalCapacity - state - loud - upperMedium - medium;
        // The single-producer ring carries the whole stream of the one
        // thread that owns it, so it is sized like two lanes.
        if (!fast_.ConfigureCapacity(totalCapacity / 2u) ||
            !state_.ConfigureCapacity(state) ||
            !loud_.ConfigureCapacity(loud) ||
            !upperMedium_.ConfigureCapacity(upperMedium) ||
            !medium_.ConfigureCapacity(medium) ||
            !quiet_.ConfigureCapacity(quiet)) {
            return false;
        }
        // Each lane rounds up to a power of two, so report the real
        // post-rounding capacities rather than the requested proportions.
        laneCapacities_[0] = state_.CapacityValue();
        laneCapacities_[1] = loud_.CapacityValue();
        laneCapacities_[2] = upperMedium_.CapacityValue();
        laneCapacities_[3] = medium_.CapacityValue();
        laneCapacities_[4] = quiet_.CapacityValue();
        totalCapacity_ = laneCapacities_[0] + laneCapacities_[1] +
            laneCapacities_[2] + laneCapacities_[3] + laneCapacities_[4];
        return true;
    }

    bool TryPush(EventLane lane, const T& event) noexcept {
        switch (lane) {
            case EventLane::State: return state_.TryPush(event);
            case EventLane::Loud: return loud_.TryPush(event);
            case EventLane::UpperMedium: return upperMedium_.TryPush(event);
            case EventLane::Medium: return medium_.TryPush(event);
            case EventLane::Quiet: return quiet_.TryPush(event);
        }
        return false;
    }

    bool TryPushBatch(EventLane lane, const T* events,
                      uint32_t count) noexcept {
        switch (lane) {
            case EventLane::State: return state_.TryPushBatch(events, count);
            case EventLane::Loud: return loud_.TryPushBatch(events, count);
            case EventLane::UpperMedium:
                return upperMedium_.TryPushBatch(events, count);
            case EventLane::Medium: return medium_.TryPushBatch(events, count);
            case EventLane::Quiet: return quiet_.TryPushBatch(events, count);
        }
        return false;
    }

    bool TryPop(EventLane lane, T& event) noexcept {
        switch (lane) {
            case EventLane::State: return state_.TryPop(event);
            case EventLane::Loud: return loud_.TryPop(event);
            case EventLane::UpperMedium: return upperMedium_.TryPop(event);
            case EventLane::Medium: return medium_.TryPop(event);
            case EventLane::Quiet: return quiet_.TryPop(event);
        }
        return false;
    }

    // Producer side of the single-producer ring (owner thread only).
    bool TryPushFast(const T& event) noexcept { return fast_.TryPush(event); }
    bool TryPushFastBatch(const T* events, uint32_t count) noexcept {
        return fast_.TryPushBatch(events, count);
    }
    uint32_t FastSize() const noexcept { return fast_.Size(); }
    uint32_t FastCapacity() const noexcept { return fast_.CapacityValue(); }

    bool TryPop(T& event) noexcept {
        return fast_.TryPop(event) || state_.TryPop(event) || loud_.TryPop(event) ||
               upperMedium_.TryPop(event) || medium_.TryPop(event) ||
               quiet_.TryPop(event);
    }

    // Fair consumer-side drain. Priority affects admission/backpressure, but
    // must not let a saturated state/note-off lane permanently starve loud
    // note-ons. Absolute frame and ingress sequence restore semantic order
    // after compilation, so the physical lane drain order is irrelevant.
    bool TryPopFair(T& event, uint32_t& cursor) noexcept {
        for (uint32_t attempt = 0u; attempt < 5u; ++attempt) {
            const uint32_t lane = cursor++ % 5u;
            bool popped = false;
            switch (lane) {
                case 0u: popped = state_.TryPop(event); break;
                case 1u: popped = loud_.TryPop(event); break;
                case 2u: popped = upperMedium_.TryPop(event); break;
                case 3u: popped = medium_.TryPop(event); break;
                default: popped = quiet_.TryPop(event); break;
            }
            if (popped) return true;
        }
        return false;
    }

    // Merge the five FIFO lane heads by the global ingress sequence. The
    // caller owns the tiny lookahead set so it persists across compiler pages.
    // This keeps adjacent immutable pages non-overlapping for ordinary hosts,
    // greatly reducing page-head winner churn without changing event order.
    bool TryPopSequenceOrdered(T& event, T (&heads)[5],
                               uint8_t (&valid)[5]) noexcept {
        for (uint32_t lane = 0u; lane < 5u; ++lane) {
            if (valid[lane]) continue;
            valid[lane] = TryPop(static_cast<EventLane>(lane), heads[lane])
                ? 1u : 0u;
        }
        uint32_t winner = UINT32_MAX;
        for (uint32_t lane = 0u; lane < 5u; ++lane) {
            if (!valid[lane]) continue;
            if (winner == UINT32_MAX ||
                static_cast<int32_t>(heads[lane].sequence -
                                     heads[winner].sequence) < 0) {
                winner = lane;
            }
        }
        if (winner == UINT32_MAX) return false;
        event = heads[winner];
        valid[winner] = 0u;
        return true;
    }

    bool TryPopSequenceOrdered(T& event,
                               OrderedMergeState& state) noexcept {
        auto earlierLane = [&state](uint8_t a, uint8_t b) noexcept {
            return static_cast<int32_t>(state.heads[a].sequence -
                                        state.heads[b].sequence) < 0;
        };
        auto siftUp = [&state, &earlierLane](uint32_t position) noexcept {
            while (position != 0u) {
                const uint32_t parent = (position - 1u) >> 1u;
                if (!earlierLane(state.heap[position], state.heap[parent]))
                    break;
                std::swap(state.heap[position], state.heap[parent]);
                position = parent;
            }
        };
        auto siftDown = [&state, &earlierLane](uint32_t position) noexcept {
            for (;;) {
                const uint32_t left = position * 2u + 1u;
                if (left >= state.heapCount) break;
                const uint32_t right = left + 1u;
                uint32_t best = left;
                if (right < state.heapCount &&
                    earlierLane(state.heap[right], state.heap[left])) {
                    best = right;
                }
                if (!earlierLane(state.heap[best], state.heap[position]))
                    break;
                std::swap(state.heap[position], state.heap[best]);
                position = best;
            }
        };

        // Saturated lanes remain in the tiny heap. Empty lanes are sampled
        // every 16 outputs; timestamps retain their exact target frames, and
        // the bounded sampling delay is far below one audio frame at dense
        // rates while avoiding three failed atomic pops per event.
        if (state.heapCount == 0u || state.pollCountdown == 0u) {
            state.pollCountdown = 15u;
            for (uint8_t lane = 0u; lane < 6u; ++lane) {
                if (state.queued[lane]) continue;
                if (!PopSource(lane, state.heads[lane])) continue;
                state.queued[lane] = 1u;
                const uint32_t position = state.heapCount++;
                state.heap[position] = lane;
                siftUp(position);
            }
        } else {
            --state.pollCountdown;
        }
        if (state.heapCount == 0u) return false;

        const uint8_t winner = state.heap[0];
        event = state.heads[winner];
        if (PopSource(winner, state.heads[winner])) {
            siftDown(0u);
        } else {
            state.queued[winner] = 0u;
            --state.heapCount;
            if (state.heapCount != 0u) {
                state.heap[0] = state.heap[state.heapCount];
                siftDown(0u);
            }
        }
        return true;
    }

    // Drain bounded FIFO runs instead of alternating lanes for every event.
    // Admission priority and consumer fairness stay unchanged, while ordered
    // producers reach the downstream sorter as a handful of natural runs.
    template <typename Consumer>
    uint32_t DrainFairRuns(uint32_t maxEvents, uint32_t runQuota,
                           uint32_t& cursor, Consumer&& consume) noexcept {
        if (maxEvents == 0u) return 0u;
        if (runQuota == 0u) runQuota = 1u;
        uint32_t drained = 0u;
        T event{};
        while (drained < maxEvents) {
            bool madeProgress = false;
            for (uint32_t attempt = 0u;
                 attempt < 5u && drained < maxEvents; ++attempt) {
                const EventLane lane = static_cast<EventLane>(cursor++ % 5u);
                uint32_t laneCount = 0u;
                while (laneCount < runQuota && drained < maxEvents &&
                       TryPop(lane, event)) {
                    consume(event);
                    ++laneCount;
                    ++drained;
                    madeProgress = true;
                }
            }
            if (!madeProgress) break;
        }
        return drained;
    }

    uint32_t TotalSize() const noexcept {
        return fast_.Size() + state_.Size() + loud_.Size() +
               upperMedium_.Size() + medium_.Size() + quiet_.Size();
    }

    uint32_t LaneSize(EventLane lane) const noexcept {
        switch (lane) {
            case EventLane::State: return state_.Size();
            case EventLane::Loud: return loud_.Size();
            case EventLane::UpperMedium: return upperMedium_.Size();
            case EventLane::Medium: return medium_.Size();
            case EventLane::Quiet: return quiet_.Size();
        }
        return 0u;
    }

    uint32_t LaneCapacity(EventLane lane) const noexcept {
        const uint32_t index = static_cast<uint32_t>(lane);
        return index < 5u ? laneCapacities_[index] : 1u;
    }

    uint32_t DrainAvailable() noexcept {
        uint32_t drained = 0;
        T event{};
        while (TryPop(event)) ++drained;
        return drained;
    }

    uint32_t TotalCapacity() const noexcept { return totalCapacity_; }

private:
    // Merge sources 0..4 are the MPSC lanes, 5 is the single-producer ring.
    bool PopSource(uint8_t source, T& event) noexcept {
        return source < 5u ? TryPop(static_cast<EventLane>(source), event)
                           : fast_.TryPop(event);
    }

    FastProducerRing<T> fast_;
    DynamicMPSCQueue<T> state_;
    DynamicMPSCQueue<T> loud_;
    DynamicMPSCQueue<T> upperMedium_;
    DynamicMPSCQueue<T> medium_;
    DynamicMPSCQueue<T> quiet_;
    uint32_t laneCapacities_[5]{131072u, 131072u, 65536u, 32768u, 32768u};
    uint32_t totalCapacity_ = 393216u;
};

} // namespace svms

#endif
