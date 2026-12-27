// Intake throughput with key shards: today's path against a raw 4-byte ring.
//
//   single   one call per message (SendDirectData): clock, route, a 16-byte
//            event into the shard's FastProducerRing, one compiler per shard
//   batch    4096-message batches (native API): SplitBatch with note merging on
//            the sender, then the same rings and compilers
//   raw      one call per message, but the sender only stores the 4 bytes; every
//            shard reads the whole ring and keeps its own keys
//   raw+fold raw, with note merging on the shards
//   rawbatch 4096 messages per call into the raw ring, one time for all of them
//
// "single" and "batch" leave out Driver's fences, wake-ups and pressure checks,
// so they are a little faster here than in the driver. No audio, no voices.
//
// svms_v3_raw_ring_bench [--messages millions] [--shards n] [--runs n] [--rest us]

#include "events/EventCompile.h"
#include "events/MPSCQueue.h"
#include "events/NoteMerge.h"
#include "include/svmsapi.h"

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace svms;

namespace {

constexpr uint32_t kPage = 8192u;
constexpr uint32_t kMaxShards = 16u;
constexpr uint64_t kFrequency = 10000000u;
constexpr uint32_t kRate = 48000u;

uint8_t g_shardOfKey[16u * 128u];

// How long a shard leaves its ring alone after emptying it, in TSC cycles. A
// shard that keeps looking takes the cache line of the ring's end away from the
// sender at every message.
uint64_t g_restCycles = 0u;

void Rest() noexcept {
    const uint64_t begin = __rdtsc();
    do _mm_pause(); while (__rdtsc() - begin < g_restCycles);
}

uint32_t ShardOf(uint32_t message) noexcept {
    return g_shardOfKey[(message & 15u) * 128u + ((message >> 8u) & 127u)];
}

// What a shard received. `order` depends on every message and its place.
struct alignas(64) Result {
    uint64_t events = 0u, ons = 0u, offs = 0u, order = 0u;
    void Add(const ScheduledRenderEvent* page, uint32_t count) noexcept {
        events += count;
        for (uint32_t i = 0u; i < count; ++i) {
            const ScheduledRenderEvent& e = page[i];
            const bool batch = e.type == RenderEventType::StaleNoteOffBatch;   // merged note-offs
            const uint32_t copies = batch ? e.data2 : e.NoteCount();
            const bool off = batch || e.type == RenderEventType::NoteOff;
            offs += off ? copies : 0u;
            ons += (e.IsMergedNoteOn() || e.type == RenderEventType::NoteOn) ? copies : 0u;
            order = order * 31u + (uint32_t{e.channel} << 16u | uint32_t{e.data1} << 8u | e.data2) + off;
        }
    }
};

struct RawRing {
    static constexpr uint64_t kCapacity = uint64_t{1} << 20u, kMask = kCapacity - 1u;
    // Time is written only when it moved on by this many cycles (about 1 us),
    // so a message on its own always carries its own time.
    static constexpr uint64_t kStampCycles = 4096u;
    std::unique_ptr<uint32_t[]> words{new uint32_t[kCapacity]()};
    uint32_t shards = 1u;
    alignas(64) uint64_t tail = 0u;
    uint64_t knownHead = 0u, stamped = 0u;
    alignas(64) std::atomic<uint64_t> published{0u};
    struct alignas(64) Head { std::atomic<uint64_t> at{0u}; } heads[kMaxShards];

    void WaitForRoom(uint64_t need) noexcept {
        for (;;) {
            knownHead = UINT64_MAX;
            for (uint32_t s = 0u; s < shards; ++s)
                knownHead = (std::min)(knownHead, heads[s].at.load(std::memory_order_acquire));
            if (tail + need - knownHead <= kCapacity) return;
            _mm_pause();
        }
    }
};

struct Setup {
    uint32_t shards;
    std::unique_ptr<FastProducerRing<TimestampedMidiEvent>[]> rings;
    RawRing raw;
    uint32_t sequence = 0u;
    BatchFold fold;
    std::vector<SVMS_ShortEvent> perShard[kMaxShards];
};

// The bodies a player would call through a DLL export.
__declspec(noinline) void SendSingle(Setup& s, uint32_t message) noexcept {
    TimestampedMidiEvent e{__rdtsc() >> 9u, message, s.sequence++};
    auto& ring = s.rings[ShardOf(message)];
    while (!ring.TryPush(e)) _mm_pause();
}

__declspec(noinline) void SendBatch(Setup& s, const SVMS_ShortEvent* events, uint32_t count) {
    SVMS_ShortEvent* buffers[kMaxShards];
    uint32_t counts[kMaxShards];
    for (uint32_t c = 0u; c < s.shards; ++c) {
        s.perShard[c].resize(count);
        buffers[c] = s.perShard[c].data();
    }
    SplitBatch(events, count, s.shards, [](uint8_t ch, uint8_t key) { return g_shardOfKey[ch * 128u + key]; },
               &s.fold, true, buffers, counts);
    TimestampedMidiEvent prepared[256];
    for (uint32_t c = 0u; c < s.shards; ++c) {
        for (uint32_t at = 0u; at < counts[c];) {
            const uint32_t n = (std::min)(counts[c] - at, 256u);
            for (uint32_t i = 0u; i < n; ++i) {
                const SVMS_ShortEvent& e = buffers[c][at + i];
                const uint32_t copies = e.reserved > 1u ? e.reserved : 0u;
                prepared[i] = {e.timestamp_qpc, e.packed_message | copies << kNoteCountShift, s.sequence++};
            }
            while (!s.rings[c].TryPushBatch(prepared, n)) _mm_pause();
            at += n;
        }
    }
}

__declspec(noinline) void SendRaw(RawRing& r, uint32_t message) noexcept {
    if (r.tail + 3u - r.knownHead > RawRing::kCapacity) r.WaitForRoom(3u);
    const uint64_t now = __rdtsc();
    if (now - r.stamped >= RawRing::kStampCycles) {
        // Two words with bit 7 clear, which no status byte has.
        r.stamped = now;
        const uint64_t t = now >> 9u;
        const uint32_t low = static_cast<uint32_t>(t) & 0x7fffffu, high = static_cast<uint32_t>(t >> 23u) & 0x7fffffu;
        r.words[r.tail++ & RawRing::kMask] = low << 8u;
        r.words[r.tail++ & RawRing::kMask] = high << 8u | 1u;
    }
    r.words[r.tail++ & RawRing::kMask] = message;
    r.published.store(r.tail, std::memory_order_release);
}

__declspec(noinline) void SendRawBatch(RawRing& r, const uint32_t* messages, uint32_t count) noexcept {
    r.stamped = 0u;   // the first message writes the time
    SendRaw(r, messages[0]);
    if (r.tail + count - r.knownHead > RawRing::kCapacity) r.WaitForRoom(count);
    for (uint32_t i = 1u; i < count; ++i) r.words[r.tail++ & RawRing::kMask] = messages[i];
    r.published.store(r.tail, std::memory_order_release);
}

void Compiler(FastProducerRing<TimestampedMidiEvent>& ring, const std::atomic<bool>& done, Result& result) {
    std::vector<ScheduledRenderEvent> page(kPage);
    uint32_t used = 0u;
    TimestampedMidiEvent e;
    for (;;) {
        const bool last = done.load(std::memory_order_acquire);
        bool any = false;
        while (ring.TryPop(e)) {
            any = true;
            used += CompileTimestampedEvent(e, 0u, kFrequency, kRate, 0u, page[used]);
            if (used == kPage) { result.Add(page.data(), used); used = 0u; }
        }
        if (!any && last) break;
        Rest();
    }
    result.Add(page.data(), used);
}

template <bool Fold>
void RawReader(RawRing& ring, uint32_t shard, const std::atomic<bool>& done, Result& result) {
    std::vector<ScheduledRenderEvent> page(kPage);
    std::vector<SVMS_ShortEvent> mine(kPage), folded(kPage);
    BatchFold fold;
    uint32_t used = 0u;
    uint64_t head = 0u, time = 0u;
    int64_t frame = 0;
    for (;;) {
        const bool last = done.load(std::memory_order_acquire);
        const uint64_t end = (std::min)(ring.published.load(std::memory_order_acquire), head + kPage);
        if (head == end) {
            if (last) break;
            Rest();
            continue;
        }
        uint32_t taken = 0u;
        for (uint64_t at = head; at < end; ++at) {
            const uint32_t w = ring.words[at & RawRing::kMask];
            if ((w & 0x80u) == 0u) {
                const uint64_t part = w >> 8u;
                time = (w & 1u) != 0u ? (time & 0x7fffffu) | part << 23u : (time & ~uint64_t{0x7fffff}) | part;
                if ((w & 1u) != 0u)
                    frame = QpcDeltaToFrames(static_cast<int64_t>(time), static_cast<int64_t>(kFrequency), kRate);
                continue;
            }
            // Written whether it is this shard's or not: whose key it is cannot be predicted.
            const bool note = (w & 0x60u) == 0u;
            const uint32_t keep = uint32_t{!note} | uint32_t{ShardOf(w) == shard};
            if constexpr (Fold) {
                mine[taken] = {static_cast<uint64_t>(frame) | kAbsoluteFrameTimestampTag, w, 0u};   // notes of one frame merge
                taken += keep;
            } else {
                ScheduledRenderEvent& e = page[used];
                if (note) {
                    const uint8_t velocity = static_cast<uint8_t>((w >> 16u) & 0x7fu);
                    e.targetFrame = frame;
                    e.sequence = static_cast<uint32_t>(at);
                    e.type = ((w & 0x10u) != 0u) & (velocity != 0u) ? RenderEventType::NoteOn : RenderEventType::NoteOff;
                    e.channel = static_cast<uint8_t>(w & 15u);
                    e.data1 = static_cast<uint8_t>(w >> 8u);
                    e.data2 = velocity;
                    used += keep;
                } else {
                    used += CompileTimestampedEvent({time, w, static_cast<uint32_t>(at)}, 0u, kFrequency, kRate, 0u, e);
                }
                if (used == kPage) { result.Add(page.data(), used); used = 0u; }
            }
        }
        if constexpr (Fold) {
            if (taken != 0u) {
                SVMS_ShortEvent* out = folded.data();
                uint32_t kept = 0u;
                SplitBatch(mine.data(), taken, 1u, [](uint8_t, uint8_t) { return 0u; }, &fold, true, &out, &kept);
                for (uint32_t i = 0u; i < kept; ++i) {
                    const uint32_t copies = out[i].reserved > 1u ? out[i].reserved : 0u;
                    used += CompileTimestampedEvent({out[i].timestamp_qpc, out[i].packed_message | copies << kNoteCountShift,
                        static_cast<uint32_t>(head) + i}, 0u, kFrequency, kRate, 0u, page[used]);
                    if (used == kPage) { result.Add(page.data(), used); used = 0u; }
                }
            }
        }
        head = end;
        ring.heads[shard].at.store(head, std::memory_order_release);
    }
    result.Add(page.data(), used);
}

enum Path { kSingle, kBatch, kRaw, kRawFold, kRawBatch, kPaths };
const char* const kNames[kPaths] = {"single", "batch", "raw", "raw+fold", "rawbatch"};

struct Run { double seconds = 0.0; Result shard[kMaxShards]; };

Run Measure(Path path, const std::vector<uint32_t>& pattern, uint64_t total, uint32_t shards) {
    auto setup = std::make_unique<Setup>();
    Setup& s = *setup;
    s.shards = s.raw.shards = shards;
    const bool raw = path >= kRaw;
    if (!raw) {
        s.rings.reset(new FastProducerRing<TimestampedMidiEvent>[shards]);
        for (uint32_t i = 0u; i < shards; ++i)
            if (!s.rings[i].ConfigureCapacity(1u << 20u)) std::abort();
    }
    Run run;
    std::atomic<bool> done{false};
    std::vector<std::thread> threads;
    for (uint32_t i = 0u; i < shards; ++i) {
        if (path == kRaw || path == kRawBatch) threads.emplace_back(RawReader<false>, std::ref(s.raw), i, std::cref(done), std::ref(run.shard[i]));
        else if (path == kRawFold) threads.emplace_back(RawReader<true>, std::ref(s.raw), i, std::cref(done), std::ref(run.shard[i]));
        else threads.emplace_back(Compiler, std::ref(s.rings[i]), std::cref(done), std::ref(run.shard[i]));
    }
    std::vector<SVMS_ShortEvent> batch(4096u);
    const size_t mask = pattern.size() - 1u;
    const auto begin = std::chrono::steady_clock::now();
    if (path == kBatch) {
        for (uint64_t at = 0u; at < total; at += batch.size()) {
            const uint32_t n = static_cast<uint32_t>((std::min)(total - at, uint64_t{batch.size()}));
            const uint64_t now = __rdtsc() >> 9u;
            for (uint32_t i = 0u; i < n; ++i) batch[i] = {now, pattern[(at + i) & mask], 0u};
            SendBatch(s, batch.data(), n);
        }
    } else if (path == kRawBatch) {
        for (uint64_t at = 0u; at < total; at += 4096u)
            SendRawBatch(s.raw, &pattern[at & mask], static_cast<uint32_t>((std::min)(total - at, uint64_t{4096u})));
    } else if (raw) {
        for (uint64_t at = 0u; at < total; ++at) SendRaw(s.raw, pattern[at & mask]);
    } else {
        for (uint64_t at = 0u; at < total; ++at) SendSingle(s, pattern[at & mask]);
    }
    done.store(true, std::memory_order_release);
    for (auto& t : threads) t.join();
    run.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    return run;
}

// Notes on and off over 16 channels; each is sent `copies` times in a row, as a
// player does for that many tracks stacked on one another.
std::vector<uint32_t> Pattern(uint32_t copies) {
    std::vector<uint32_t> out(size_t{1} << 20u);
    uint64_t seed = 88172645463325252u;
    std::vector<uint32_t> held;
    for (size_t i = 0u; i < out.size();) {
        seed ^= seed << 13u; seed ^= seed >> 7u; seed ^= seed << 17u;
        const uint32_t channel = seed & 15u, key = (seed >> 8u) & 127u, velocity = 1u + (seed >> 20u) % 127u;
        uint32_t message = 0x90u | channel | key << 8u | velocity << 16u;
        if (held.size() >= 256u) { message = (held.front() & 0x7f0fu) | 0x80u; held.erase(held.begin()); }
        else held.push_back(message);
        for (uint32_t c = 0u; c < copies && i < out.size(); ++c) out[i++] = message;
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    uint64_t messages = 30u;
    uint32_t shards = 4u, runs = 5u, rest = 200u;
    for (int i = 1; i + 1 < argc; i += 2) {
        const uint32_t v = static_cast<uint32_t>(std::strtoul(argv[i + 1], nullptr, 10));
        if (std::strcmp(argv[i], "--messages") == 0) messages = v;
        else if (std::strcmp(argv[i], "--shards") == 0) shards = v;
        else if (std::strcmp(argv[i], "--runs") == 0) runs = v;
        else if (std::strcmp(argv[i], "--rest") == 0) rest = v;
        else { std::printf("unknown option %s\n", argv[i]); return 2; }
    }
    if (messages == 0u || runs == 0u || shards == 0u || shards > kMaxShards) return 2;
    messages *= 1000000u;
    for (uint32_t k = 0u; k < 16u * 128u; ++k) g_shardOfKey[k] = static_cast<uint8_t>((k * 2654435761u >> 16u) % shards);

    const uint64_t tsc = __rdtsc();
    const auto clock = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const double perMicrosecond = static_cast<double>(__rdtsc() - tsc) /
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - clock).count();

    bool good = true;
    for (const uint32_t copies : {1u, 16u}) for (const uint32_t wait : {0u, rest}) {
        g_restCycles = static_cast<uint64_t>(wait * perMicrosecond);
        const std::vector<uint32_t> pattern = Pattern(copies);
        double best[kPaths], median[kPaths];
        std::vector<double> times[kPaths];
        uint64_t queued[kPaths] = {};
        for (uint32_t r = 0u; r < runs; ++r) {
            Run result[kPaths];
            for (uint32_t p = 0u; p < kPaths; ++p) {
                result[p] = Measure(static_cast<Path>(p), pattern, messages, shards);
                times[p].push_back(result[p].seconds);
                queued[p] = 0u;
                for (uint32_t s = 0u; s < shards; ++s) {
                    const Result& a = result[0].shard[s];
                    const Result& b = result[p].shard[s];
                    queued[p] += b.events;
                    // Every shard gets the same notes; unmerged, in the same order too.
                    if (a.ons != b.ons || a.offs != b.offs || ((p == kRaw || p == kRawBatch) && a.order != b.order)) {
                        std::printf("MISMATCH %s shard %u\n", kNames[p], s);
                        good = false;
                    }
                }
            }
        }
        std::printf("%u shards, %llu M messages, each note sent %u times in a row, shards rest %u us\n", shards,
                    static_cast<unsigned long long>(messages / 1000000u), copies, wait);
        for (uint32_t p = 0u; p < kPaths; ++p) {
            std::sort(times[p].begin(), times[p].end());
            best[p] = messages / times[p].front() / 1e6;
            median[p] = messages / times[p][times[p].size() / 2u] / 1e6;
            std::printf("  %-9s best %7.1f  median %7.1f M messages/s   %5.2f ns each   %.1f M events after merging\n",
                        kNames[p], best[p], median[p], 1e3 / best[p], queued[p] / 1e6);
        }
    }
    std::puts(good ? "every path delivered the same notes" : "FAILED");
    return good ? 0 : 1;
}
