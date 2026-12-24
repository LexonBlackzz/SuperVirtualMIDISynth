// CompileDirectRun must give, event for event, what the ring path's
// CompileTimestampedEvent gives, and report the same termination fences.
// Also times it against the reference (the compile step only), and checks the
// fold a batch goes through before either path (SplitBatch).
#include "events/DirectIngest.h"
#include "events/NoteMerge.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <random>
#include <vector>

using namespace svms;

static int g_failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++g_failures; } } while (0)

// Unfolds what SplitBatch gives each core and compares it with the batch: every
// message is there once, in its place but for copies that joined an earlier one
// of theirs. A copy may only move ahead over note events of its own kind at its
// own time on its channel (or anything on other channels), at most
// kBatchFoldReach messages; with `hoist` off it moves over no note-on of its
// channel at all.
static void CheckFold(const std::vector<SVMS_ShortEvent>& batch, uint32_t cores, bool hoist, size_t* keptOut = nullptr) {
    const auto coreOf = [cores](uint32_t c, uint32_t k) { return (c * 5u + k) % cores; };
    static BatchFold fold;   // kept over batches, as a sender keeps it
    fold.pause = 0u;
    std::vector<std::vector<SVMS_ShortEvent>> out(cores, std::vector<SVMS_ShortEvent>(batch.size()));
    std::vector<SVMS_ShortEvent*> buffers;
    for (auto& o : out) buffers.push_back(o.data());
    std::vector<uint32_t> counts(cores);
    SplitBatch(batch.data(), static_cast<uint32_t>(batch.size()), cores,
               [&](uint8_t c, uint8_t k) { return coreOf(c, k); }, &fold, hoist, buffers.data(), counts.data());
    size_t kept = 0u;
    for (uint32_t core = 0u; core < cores; ++core) {
        kept += counts[core];
        // What the core would get unfolded; `segment` changes wherever a fold
        // on that channel must end.
        struct Message { uint64_t time; uint32_t what, segment; bool note; };
        std::vector<Message> raw;
        std::map<std::pair<uint32_t, uint32_t>, std::deque<size_t>> places;   // (segment, message) -> positions left
        uint32_t segment = 0u, open[16] = {};
        int kind[16];
        uint64_t time[16] = {};
        std::fill(kind, kind + 16, -1);
        for (const auto& e : batch) {
            const uint32_t m = e.packed_message, ch = m & 15u;
            const bool note = (m & 0xe0u) == 0x80u && !IsInternalEngineMessage(m);
            if (note && coreOf(ch, (m >> 8u) & 127u) != core) continue;
            const bool on = note && (m & 0x10u) != 0u && (m & 0x7f0000u) != 0u;
            const uint32_t what = !note ? m : on ? m & 0x7fffffu : 0x80u | ch | (m & 0xff00u);
            if (!note) {
                for (uint32_t c = 0u; c < 16u; ++c)
                    if (c == ch || (m & 0xf0u) == 0xf0u || IsInternalEngineMessage(m)) kind[c] = -1;
                raw.push_back({e.timestamp_qpc, what, ++segment, false});
            } else {
                const bool sameNote = !raw.empty() && kind[ch] == int(on) && time[ch] == e.timestamp_qpc &&
                                      !places[{open[ch], what}].empty();
                if (kind[ch] != int(on) || time[ch] != e.timestamp_qpc || (!hoist && on && !sameNote)) open[ch] = ++segment;
                kind[ch] = on;
                time[ch] = e.timestamp_qpc;
                raw.push_back({e.timestamp_qpc, what, open[ch], true});
            }
            places[{raw.back().segment, what}].push_back(raw.size() - 1u);
        }
        size_t next = 0u;                         // first message not yet covered
        std::vector<char> covered(raw.size(), 0);
        for (uint32_t i = 0u; i < counts[core]; ++i) {
            const SVMS_ShortEvent& e = out[core][i];
            while (next < raw.size() && covered[next]) ++next;
            // The event itself is never late nor early: it is the first message left.
            CHECK(next < raw.size());
            if (next >= raw.size()) return;
            const Message& head = raw[next];
            const uint32_t m = e.packed_message;
            const bool on = (m & 0x10u) != 0u && (m & 0x7f0000u) != 0u;
            CHECK(e.timestamp_qpc == head.time);
            CHECK((head.note ? (on ? m & 0x7fffffu : 0x80u | (m & 0xff0fu & ~0x90u)) : m) == head.what);
            CHECK(!head.note || (m >> 24u) == 0u);
            const uint32_t copies = (std::max)(e.reserved, 1u);
            CHECK(copies <= kMergedNoteOnMaxCount && (head.note || copies == 1u));
            auto& left = places[{head.segment, head.what}];
            CHECK(left.size() >= copies && left.front() == next);
            for (uint32_t k = 0u; k < copies && !left.empty(); ++k) {
                CHECK(left.front() - next <= kBatchFoldReach);
                covered[left.front()] = 1;
                left.pop_front();
            }
            if (g_failures > 20) return;
        }
        for (char c : covered) CHECK(c != 0);
    }
    if (keptOut) *keptOut = kept;
}

static void TestBatchFold() {
    std::mt19937 rng(99u);
    for (int round = 0; round < 300; ++round) {
        std::vector<SVMS_ShortEvent> batch;
        const uint32_t n = 1u + rng() % 4000u, keys = 1u + rng() % 12u, channels = 1u + rng() % 16u;
        const uint32_t spice = rng() % 3u == 0u ? 0u : 1u + rng() % 60u;   // events other than notes
        uint64_t time = rng() % 2u ? 5000u : 0u;
        while (batch.size() < n) {
            if (time && rng() % 200u == 0u) time += rng() % 3u;
            const uint32_t ch = rng() % channels;
            uint32_t m = 0x90u | ch | (40u + rng() % keys) << 8u | (rng() % 3u) * 50u << 16u;   // velocity 0 = note-off
            if (rng() % 4u == 0u) m = 0x80u | ch | (40u + rng() % keys) << 8u | (rng() % 128u) << 16u;
            if (rng() % 50u == 0u) m |= (rng() % 200u) << 24u;                 // junk in the undefined byte
            if (spice && rng() % (spice * 10u) == 0u) {
                const uint32_t other[] = {0xB0u | ch | 7u << 8u, 0xC0u | ch, 0xE0u | ch, 0xA0u | ch | 41u << 8u,
                                          0xB0u | ch | 123u << 8u, kInternalResetMessage, 0xFEu};
                m = other[rng() % 7u];
            }
            for (uint32_t run = rng() % 5u ? 1u : 1u + rng() % 600u; run; --run) batch.push_back({time, m, 0u});
        }
        CheckFold(batch, 1u + rng() % 4u, rng() % 2u != 0u);
        if (g_failures > 20) return;
    }
    // A chord whose copies come round after round: folded within the reach,
    // never past it, and well past the count one event holds.
    std::vector<SVMS_ShortEvent> chord;
    for (uint32_t i = 0u; i < 100000u; ++i) chord.push_back({777u, 0x90u | (40u + i % 50u) << 8u | 90u << 16u, 0u});
    size_t kept = 0u;
    CheckFold(chord, 1u, true, &kept);
    CHECK(kept <= 13u * 50u);
    CheckFold(chord, 4u, false, &kept);
    CHECK(kept == chord.size());
    chord.assign(100000u, SVMS_ShortEvent{777u, 0x80u | 60u << 8u, 0u});
    CheckFold(chord, 2u, false, &kept);
    CHECK(kept <= 100000u / kMergedNoteOnMaxCount + 1u);

    // A batch without copies pauses the fold; it comes back by itself.
    BatchFold fold;
    std::vector<SVMS_ShortEvent> plain, out(chord.size());
    for (uint32_t i = 0u; i < 1000u; ++i) plain.push_back({777u, 0x90u | i % 16u | (i / 16u) << 8u | 90u << 16u, 0u});
    SVMS_ShortEvent* buffer = out.data();
    uint32_t count = 0u, unfolded = 0u;
    const auto split = [&](const std::vector<SVMS_ShortEvent>& batch, uint32_t n) {
        SplitBatch(batch.data(), n, 1u, [](uint8_t, uint8_t) { return 0u; }, &fold, true, &buffer, &count);
    };
    split(plain, 1000u);
    CHECK(count == 1000u);
    for (split(chord, 1000u); count == 1000u && unfolded < 100u; split(chord, 1000u)) ++unfolded;
    CHECK(unfolded == 15u && count <= 1000u / kMergedNoteOnMaxCount + 1u);

    // The queued form: every count survives to the scheduled event.
    for (uint32_t copies = 1u; copies <= kMergedNoteOnMaxCount; ++copies) {
        for (const uint32_t note : {0x93u | 60u << 8u | 101u << 16u, 0x83u | 60u << 8u, 0x93u | 60u << 8u}) {
            TimestampedMidiEvent timed{};
            timed.message = WithNoteCount(note, copies);
            ScheduledRenderEvent s{};
            CHECK(CompileTimestampedEvent(timed, 0u, 1000u, 48000u, 0u, s));
            const bool on = (note >> 16u) != 0u;
            CHECK(s.BaseType() == (on ? RenderEventType::NoteOn
                                      : copies > 1u ? RenderEventType::StaleNoteOffBatch : RenderEventType::NoteOff));
            CHECK(s.channel == 3u && s.data1 == 60u && s.NoteCount() == (on ? copies : 1u));
            CHECK(on ? s.data2 == 101u : copies == 1u || s.data2 == copies);
        }
    }
}

// Collapse keeps the last value of a controller in a page. What a note reads only
// when it starts (bank, filter, envelope) would then be wrong for the notes before it.
static void CollapseKeepsWhatNotesStartWith() {
    for (int cc : {0, 32, 71, 72, 73, 74}) CHECK(!IsCollapsibleController(uint8_t(cc)));
    for (int cc : {7, 10, 11}) CHECK(IsCollapsibleController(uint8_t(cc)));
}

int main() {
    CollapseKeepsWhatNotesStartWith();
    TestBatchFold();
    const DirectCompileContext ctx{1000000u, 10000000, 48000u, 1024u};
    std::mt19937_64 rng(12345);
    const uint64_t immediate = 1000000u + 777u;

    for (int round = 0; round < 200; ++round) {
        const uint32_t n = 1u + static_cast<uint32_t>(rng() % 3000u);
        std::vector<SVMS_ShortEvent> events(n);
        uint64_t t = ctx.epochQpc + rng() % 5000u;
        for (auto& e : events) {
            if (rng() % 3u == 0u) t += rng() % 4000u;           // repeats share a timestamp
            e.timestamp_qpc = rng() % 40u == 0u ? 0u : t;        // some "at submission"
            uint32_t pick = static_cast<uint32_t>(rng() % 100u);
            uint32_t status;
            if (pick < 70u) status = 0x90u | (rng() % 16u);
            else if (pick < 85u) status = 0x80u | (rng() % 16u);
            else if (pick < 92u) status = 0xB0u | (rng() % 16u);
            else if (pick < 96u) status = 0xC0u | (rng() % 16u);
            else if (pick < 98u) status = 0xE0u | (rng() % 16u);
            else status = static_cast<uint32_t>(rng() % 256u);   // anything, incl. 0xF0+
            uint32_t message = status | static_cast<uint32_t>(rng() % 256u) << 8u |
                               static_cast<uint32_t>(rng() % 256u) << 16u;
            const uint32_t odd = static_cast<uint32_t>(rng() % 50u);
            if (odd == 0u) message |= 0x01000000u;                       // re-excite tag
            else if (odd == 1u) message = kInternalResetMessage;
            else if (odd == 2u) message = MakeInternalMasterVolumeMessage(static_cast<uint16_t>(rng()));
            else if (odd == 3u) message = (0xB0u | (rng() % 16u)) | (120u + (rng() % 4u == 0u ? 3u : 0u)) << 8u;
            e.packed_message = message;
            e.reserved = 0u;
        }
        const uint32_t seqBase = static_cast<uint32_t>(rng());

        std::vector<ScheduledRenderEvent> got(n), want;
        struct Fence { bool global; uint8_t channel; uint32_t sequence; };
        std::vector<Fence> gotFences, wantFences;
        const uint32_t shedBelow = rng() % 3u == 0u ? 0u : 1u + static_cast<uint32_t>(rng() % 100u);
        std::vector<uint8_t> gotShed, wantShed;
        const uint32_t written = CompileDirectRun(
            events.data(), n, immediate, seqBase, ctx, got.data(),
            [&](bool g, uint8_t c, uint32_t s) { gotFences.push_back({g, c, s}); },
            shedBelow, [&](uint8_t v, uint32_t) { gotShed.push_back(v); });

        for (uint32_t i = 0; i < n; ++i) {
            TimestampedMidiEvent timed{};
            timed.message = CleanNoteMessage(events[i].packed_message);
            timed.qpcTimestamp = events[i].timestamp_qpc ? events[i].timestamp_qpc : immediate;
            timed.sequence = seqBase + i;
            ScheduledRenderEvent s{};
            if (!CompileTimestampedEvent(timed, ctx.epochQpc, ctx.qpcFrequency,
                                         ctx.sampleRate, ctx.leadFrames, s)) continue;
            const uint8_t status = static_cast<uint8_t>(timed.message & 0xffu);
            if (s.type == RenderEventType::NoteOn && (timed.message & 0xff000000u) == 0u &&
                (status & 0xe0u) == 0x80u && s.data2 < shedBelow) {
                wantShed.push_back(s.data2);
                continue;
            }
            want.push_back(s);
            if (timed.message == kInternalResetMessage)
                wantFences.push_back({true, 0u, timed.sequence});
            else if ((status & 0xf0u) == 0xb0u) {
                const uint8_t c = static_cast<uint8_t>((timed.message >> 8u) & 0x7fu);
                if (c == 120u || c == 123u)
                    wantFences.push_back({false, static_cast<uint8_t>(status & 0x0f), timed.sequence});
            }
        }
        CHECK(written == want.size());
        for (uint32_t i = 0; i < written && i < want.size(); ++i) {
            CHECK(got[i].targetFrame == want[i].targetFrame);
            CHECK(got[i].sequence == want[i].sequence);
            CHECK(got[i].type == want[i].type);
            CHECK(got[i].channel == want[i].channel);
            CHECK(got[i].data1 == want[i].data1);
            CHECK(got[i].data2 == want[i].data2);
            if (g_failures > 20) return 1;
        }
        CHECK(gotShed == wantShed);
        CHECK(gotFences.size() == wantFences.size());
        for (size_t i = 0; i < gotFences.size() && i < wantFences.size(); ++i) {
            CHECK(gotFences[i].global == wantFences[i].global);
            CHECK(gotFences[i].channel == wantFences[i].channel);
            CHECK(gotFences[i].sequence == wantFences[i].sequence);
        }
    }

    // Timing: a dense plain-note batch, 16 events per timestamp.
    {
        const uint32_t n = 8192u;
        std::vector<SVMS_ShortEvent> events(n);
        for (uint32_t i = 0; i < n; ++i) {
            events[i].timestamp_qpc = ctx.epochQpc + 5000u + (i / 16u) * 7u;
            events[i].packed_message = 0x90u | (i & 15u) | (static_cast<uint32_t>(40u + i % 60u) << 8u) | (100u << 16u);
            events[i].reserved = 0u;
        }
        std::vector<ScheduledRenderEvent> out(n);
        auto bench = [&](auto&& fn) {
            double best = 1e9;
            for (int r = 0; r < 200; ++r) {
                const auto a = std::chrono::steady_clock::now();
                fn();
                const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - a).count();
                if (s < best) best = s;
            }
            return best / n * 1e9;
        };
        volatile uint32_t sink = 0;
        const double direct = bench([&] {
            sink = CompileDirectRun(events.data(), n, 0u, 0u, ctx, out.data(), [](bool, uint8_t, uint32_t) {}, 0u, [](uint8_t, uint32_t) {});
        });
        const double reference = bench([&] {
            uint32_t w = 0;
            for (uint32_t i = 0; i < n; ++i) {
                TimestampedMidiEvent timed{events[i].timestamp_qpc, events[i].packed_message, i};
                ScheduledRenderEvent s{};
                if (CompileTimestampedEvent(timed, ctx.epochQpc, ctx.qpcFrequency, ctx.sampleRate, ctx.leadFrames, s))
                    out[w++] = s;
            }
            sink = w;
        });
        std::printf("compile ns/event: direct %.2f, reference %.2f\n", direct, reference);
    }

    std::printf(g_failures ? "FAILED (%d)\n" : "OK\n", g_failures);
    return g_failures ? 1 : 0;
}
