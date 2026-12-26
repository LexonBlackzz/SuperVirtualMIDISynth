// The event pages against a plain sort: whatever the spread of frames and
// sequences, the scheduler must hand every event back unchanged and in
// (frame, sequence) order, also when it is taken block by block while the
// compiler side keeps filling recycled pages.
#include "events/EventPages.h"
#include "events/MPSCQueue.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

using namespace svms;

static int g_failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #c); ++g_failures; } } while (0)

static bool Same(const ScheduledRenderEvent& a, const ScheduledRenderEvent& b) {
    return a.targetFrame == b.targetFrame && a.sequence == b.sequence && a.type == b.type &&
           a.channel == b.channel && a.data1 == b.data1 && a.data2 == b.data2;
}

struct Spread { const char* name; uint64_t frames; uint32_t sequences; };

static void PagesKeepEveryEvent(const Spread& spread, uint32_t seed) {
    constexpr uint32_t kCapacity = 60000u;
    std::mt19937_64 rng(seed);
    CompiledEventPagePool pool;
    PagedEventScheduler scheduler;
    CHECK(pool.ConfigureCapacity(kCapacity) && scheduler.Configure(&pool, kCapacity));
    CHECK(scheduler.Capacity() >= kCapacity);

    std::vector<ScheduledRenderEvent> waiting;   // what the scheduler should hold
    uint32_t sequence = 0u - 50000u;             // wraps on the way
    int64_t now = -1000;
    uint32_t wide = 0u, packed = 0u;
    for (int block = 0; block < 60; ++block) {
        for (int chunks = 0; chunks < 6; ++chunks) {
            const uint32_t count = 1u + static_cast<uint32_t>(
                rng() % (rng() % 3u ? 1500u : kCompilerChunkEvents));
            ScheduledRenderEvent* chunk = pool.ChunkStage();
            for (uint32_t i = 0u; i < count; ++i) {
                sequence += 1u + (spread.sequences ? static_cast<uint32_t>(rng() % spread.sequences) : 0u);
                chunk[i].targetFrame = now + static_cast<int64_t>(rng() % spread.frames);
                chunk[i].sequence = sequence;
                chunk[i].type = static_cast<RenderEventType>(rng() % 256u);   // merged counts too
                chunk[i].channel = static_cast<uint8_t>(rng() % 16u);
                chunk[i].data1 = static_cast<uint8_t>(rng());
                chunk[i].data2 = static_cast<uint8_t>(rng());
            }
            // Room for it in the worst case?
            std::vector<uint32_t> pages((count + kWideEventPageCapacity - 1u) / kWideEventPageCapacity);
            size_t got = 0u;
            while (got < pages.size() && pool.AcquireForCompiler(pages[got])) ++got;
            if (got < pages.size()) {
                while (got != 0u) pool.ReturnUnusedFromCompiler(pages[--got]);
                break;
            }
            waiting.insert(waiting.end(), chunk, chunk + count);
            SortCompiledEventPage(chunk, pool.SortScratch(), count);
            size_t used = 0u;
            for (uint32_t done = 0u; done < count; ++used) {
                CompiledEventPage& page = pool.Page(pages[used]);
                const uint32_t taken = page.Fill(chunk + done, count - done);
                for (uint32_t i = 0u; i < taken; ++i) CHECK(Same(page.Event(i), chunk[done + i]));
                done += taken;
                CHECK(done == count || taken >= kWideEventPageCapacity);
                ++(page.wide ? wide : packed);
                CHECK(pool.PublishFromCompiler(pages[used]));
            }
            while (got > used) pool.ReturnUnusedFromCompiler(pages[--got]);
        }
        scheduler.ImportAllReady();
        CHECK(scheduler.Size() == waiting.size());

        std::sort(waiting.begin(), waiting.end(), ScheduledEventEarlier);
        const int64_t end = now + static_cast<int64_t>(spread.frames / 2u) + 1;
        const uint32_t budget = rng() % 4u ? UINT32_MAX : 1u + static_cast<uint32_t>(rng() % 5000u);
        size_t taken = 0u;
        while (taken < budget) {
            const PagedEventScheduler::Run run =
                scheduler.PeekRunBefore(end, budget - static_cast<uint32_t>(taken));
            if (run.count == 0u) break;
            for (uint32_t i = 0u; i < run.count; ++i)
                CHECK(taken + i < waiting.size() && Same(run[i], waiting[taken + i]));
            const uint32_t consume = rng() % 8u ? run.count : 1u;   // a consumer may stop early
            scheduler.ConsumeRun(consume);
            taken += consume;
            if (g_failures > 10) return;
        }
        CHECK(taken == budget || taken == waiting.size() || waiting[taken].targetFrame >= end);
        waiting.erase(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(taken));
        now = end;
    }
    scheduler.Reset();
    uint32_t page = 0u, free = 0u;
    while (pool.AcquireForCompiler(page)) ++free;
    CHECK(free == pool.PageCount());
    std::printf("%-30s %u packed pages, %u wide\n", spread.name, packed, wide);
}

// The lanes get their memory at the first push, from whichever thread comes first.
static void LanesFromManyThreads() {
    for (int round = 0; round < 50; ++round) {
        DynamicMPSCQueue<TimestampedMidiEvent> lane;
        CHECK(lane.ConfigureCapacity(1u << 16u));
        TimestampedMidiEvent event{};
        CHECK(!lane.TryPop(event) && lane.Size() == 0u);
        std::vector<std::thread> senders;
        for (uint32_t t = 0u; t < 4u; ++t)
            senders.emplace_back([&lane, t] {
                for (uint32_t i = 0u; i < 2000u; ++i) {
                    TimestampedMidiEvent e{};
                    e.message = t;
                    e.sequence = i;
                    while (!lane.TryPush(e)) {}
                }
            });
        uint32_t next[4]{};
        for (uint32_t popped = 0u; popped < 8000u;) {
            if (!lane.TryPop(event)) continue;
            CHECK(event.message < 4u && event.sequence == next[event.message & 3u]++);
            ++popped;
        }
        for (std::thread& sender : senders) sender.join();
        CHECK(!lane.TryPop(event));
    }
}

int main() {
    const Spread spreads[] = {
        {"dense", 4000u, 0u},
        {"one frame", 1u, 0u},
        {"just fits", 65536u, 4u},
        {"seconds apart", 400000u, 0u},
        {"hours apart", uint64_t{1} << 40u, 0u},
        {"gaps in the sequence", 4000u, 3000u},
    };
    for (const Spread& spread : spreads)
        for (uint32_t seed = 1u; seed <= 5u; ++seed) PagesKeepEveryEvent(spread, seed);
    LanesFromManyThreads();
    std::printf(g_failures ? "FAILED (%d)\n" : "OK\n", g_failures);
    return g_failures ? 1 : 0;
}
