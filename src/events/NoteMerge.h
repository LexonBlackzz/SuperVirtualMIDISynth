#ifndef SVMS_NOTE_MERGE_H
#define SVMS_NOTE_MERGE_H

#include "events/EventCompile.h"
#include "events/EventScheduler.h"
#include "include/svmsapi.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace svms {

// Exact note-on merging (opt-in).
//
// N note-ons with the same channel, key and velocity on the same frame are N
// identical voices; identical voices sum linearly, so one voice with N times
// the gain sounds the same. This pass folds such duplicates in an already
// sorted run of events into one event carrying a count (in the type byte of a
// ScheduledRenderEvent, see kMergedNoteOnTypeBase; in RenderEvent::count).
// Nothing is approximated: the launch frame is untouched, and the engine
// releases the merged voice one unit per note-off, forking a twin when the
// copies end at different times (VoiceManager::ForkReleasedUnits).
//
// This is NOT the time-window coalescing gate (NoteOnCollapse.h): that
// one drops note-ons across a 20 ms window and approximates their loudness.
//
// Ordering. Within one frame the pass pulls a later duplicate up to the
// first one ("hoisting"), so note-ons of other keys that sat between them
// now launch after the merged voice. That is unobservable unless voices are
// stolen (a different victim can be chosen) or a SoundFont has exclusive
// classes (a hi-hat choke can land on the other side). Callers with
// exclusive classes pass allowHoist=false, which only merges note-ons that
// are adjacent on their channel.
//
// A merge never crosses an event that could change what a launch sees: any
// non-note-on event on the same channel (note-off, controller, program,
// pitch bend, pressure) or any global event (reset, master controls) ends
// the merge window for the affected channels.
class NoteMerger {
public:
    NoteMerger() { slots_.resize(kSlotCount); }

    // Folds duplicates inside compiled-page events (sorted by targetFrame,
    // sequence). Returns the new event count and adds the number of note-ons
    // folded away to `removed`.
    uint32_t Merge(ScheduledRenderEvent* events, uint32_t count,
                   bool allowHoist, uint64_t& removed) noexcept {
        return MergeImpl<ScheduledTraits>(events, count, allowHoist, removed);
    }

    // The same pass over a block of RenderEvents (offline/prerender), sorted
    // by frameOffset with ties in dispatch order. A note-on that already
    // carries a count (folded by FoldRealtime) is a head like any other and
    // adds its count when it folds, so folding early changes nothing here.
    uint32_t MergeEvents(RenderEvent* events, uint32_t count, bool allowHoist,
                         uint64_t& removed) noexcept {
        return MergeImpl<RenderTraits>(events, count, allowHoist, removed);
    }

    // The same rules, one event at a time, as a reader streams a sorted list:
    // one frame of a Black MIDI file can hold 100 M note-ons, too many to
    // collect before merging. `kept` holds the `size` events kept so far.
    // Returns the index in `kept` that `event` folded into, or -1: the caller
    // appends it (at index `size`, where the merger expects it).
    std::ptrdiff_t FoldRealtime(RealtimeEvent* kept, size_t size,
                                const RealtimeEvent& event, bool allowHoist) noexcept {
        if (!streaming_ || event.targetFrame != streamFrame_) {
            streaming_ = true;
            streamFrame_ = event.targetFrame;
            BeginRun();
        }
        uint64_t removed = 0u;
        size_t head = 0u;
        return Step<RealtimeTraits>(kept, static_cast<uint32_t>(size), event, allowHoist, removed, head)
            ? static_cast<std::ptrdiff_t>(head) : -1;
    }

private:
    static constexpr uint32_t kChannels = 16u;
    // A compiler chunk holds 8192 events, so a run never has more than 8192
    // distinct keys; twice that keeps the open-addressing probe short.
    static constexpr uint32_t kSlotCount = 16384u;

    struct ScheduledTraits {
        using Event = ScheduledRenderEvent;
        static int64_t Frame(const Event& e) noexcept { return e.targetFrame; }
        // A merged note-on has a type >= kMergedNoteOnTypeBase, so it never
        // compares equal to NoteOn and acts as a channel barrier.
        static RenderEventType Type(const Event& e) noexcept { return e.type; }
        static uint8_t Channel(const Event& e) noexcept { return e.channel; }
        static uint8_t Key(const Event& e) noexcept { return e.data1; }
        static uint8_t Velocity(const Event& e) noexcept { return e.data2; }
        static uint32_t Count(const Event& e) noexcept { return e.NoteCount(); }
        static void SetCount(Event& e, uint32_t n) noexcept { e.SetNoteCount(n); }
    };
    struct RenderTraits {
        using Event = RenderEvent;
        static int64_t Frame(const Event& e) noexcept { return e.frameOffset; }
        static RenderEventType Type(const Event& e) noexcept { return e.type; }
        static uint8_t Channel(const Event& e) noexcept { return e.channel; }
        static uint8_t Key(const Event& e) noexcept { return e.data1; }
        static uint8_t Velocity(const Event& e) noexcept { return e.data2; }
        static uint32_t Count(const Event& e) noexcept {
            return e.count > 1u ? e.count : 1u;
        }
        static void SetCount(Event& e, uint32_t n) noexcept { e.count = n; }
    };
    // Packed MIDI as a host schedules it. What the block renderer cannot hand
    // to RenderBlock (resets, engine-internal and system messages) splits the
    // block, so it ends every merge; any other non-note-on ends its channel's.
    struct RealtimeTraits {
        using Event = RealtimeEvent;
        static int64_t Frame(const Event& e) noexcept { return static_cast<int64_t>(e.targetFrame); }
        static RenderEventType Type(const Event& e) noexcept {
            const uint32_t status = e.message & 0xffu;
            if (e.reset || IsInternalEngineMessage(e.message) || status < 0x80u || status >= 0xf0u)
                return RenderEventType::Reset;
            if ((status & 0xf0u) == 0x90u && (e.message & 0x7f0000u) != 0u) return RenderEventType::NoteOn;
            return RenderEventType::ControlChange;
        }
        static uint8_t Channel(const Event& e) noexcept { return static_cast<uint8_t>(e.message & 0x0fu); }
        static uint8_t Key(const Event& e) noexcept { return static_cast<uint8_t>((e.message >> 8u) & 0xffu); }
        static uint8_t Velocity(const Event& e) noexcept { return static_cast<uint8_t>((e.message >> 16u) & 0x7fu); }
        static uint32_t Count(const Event& e) noexcept { return e.count > 1u ? e.count : 1u; }
        static void SetCount(Event& e, uint32_t n) noexcept { e.count = static_cast<uint8_t>(n); }
    };

    struct Slot {
        uint32_t generation = 0u;
        uint32_t key = 0u;
        uint32_t epoch = 0u;
        uint32_t head = 0u;
    };

    template <class Traits>
    uint32_t MergeImpl(typename Traits::Event* events, uint32_t count,
                       bool allowHoist, uint64_t& removed) noexcept {
        using Event = typename Traits::Event;
        if (count < 2u) return count;
        uint32_t write = 0u;
        int64_t runFrame = Traits::Frame(events[0]);
        BeginRun();
        size_t head = 0u;
        for (uint32_t read = 0u; read < count; ++read) {
            const Event event = events[read];
            if (Traits::Frame(event) != runFrame) {
                runFrame = Traits::Frame(event);
                BeginRun();
            }
            if (Step<Traits>(events, write, event, allowHoist, removed, head)) continue;
            events[write++] = event;
        }
        return write;
    }

    // One event of the current frame run. `events` holds the `write` events
    // kept so far. True: it folded into events[head]. False: the caller keeps
    // it as events[write].
    template <class Traits>
    bool Step(typename Traits::Event* events, uint32_t write,
              const typename Traits::Event& event, bool allowHoist,
              uint64_t& removed, size_t& head) noexcept {
        const RenderEventType type = Traits::Type(event);
        const uint8_t channel = Traits::Channel(event);
        if (type == RenderEventType::NoteOn && channel < kChannels) {
            const uint32_t key =
                (static_cast<uint32_t>(channel) << 16u) |
                (static_cast<uint32_t>(Traits::Key(event)) << 8u) | Traits::Velocity(event);
            Slot& slot = Find(key);
            if (slot.generation == generation_ && slot.key == key &&
                slot.epoch == epoch_[channel]) {
                const uint32_t merged = Traits::Count(events[slot.head]);
                const uint32_t add = Traits::Count(event);
                if (merged + add <= kMergedNoteOnMaxCount) {
                    Traits::SetCount(events[slot.head], merged + add);
                    ++removed;
                    head = slot.head;
                    return true;
                }
            }
            // Not mergeable into an open head: this event becomes one.
            // Without hoisting, an unrelated note-on ends every other
            // open head on its channel.
            if (!allowHoist) ++epoch_[channel];
            const bool fresh = slot.generation != generation_;
            if (!fresh || liveInRun_ < kSlotCount / 2u) {
                slot.generation = generation_;
                slot.key = key;
                slot.epoch = epoch_[channel];
                slot.head = write;
                if (fresh) ++liveInRun_;
            }
        } else if (channel < kChannels &&
                   type != RenderEventType::Reset &&
                   type != RenderEventType::MasterVolume &&
                   type != RenderEventType::MasterFineTune &&
                   type != RenderEventType::MasterTranspose) {
            ++epoch_[channel];  // channel-scoped barrier
        } else {
            for (uint32_t c = 0u; c < kChannels; ++c) ++epoch_[c];
        }
        return false;
    }

    void BeginRun() noexcept {
        liveInRun_ = 0u;
        if (++generation_ == 0u) {  // wrapped: stale slots would look live
            for (Slot& slot : slots_) slot.generation = 0u;
            generation_ = 1u;
        }
    }

    // Returns the slot holding `key` for this run, or the free slot where it
    // belongs (generation != current).
    Slot& Find(uint32_t key) noexcept {
        uint32_t index = (key * 0x9e3779b1u) >> (32u - 14u);
        for (;;) {
            Slot& slot = slots_[index];
            if (slot.generation != generation_ || slot.key == key) return slot;
            index = (index + 1u) & (kSlotCount - 1u);
        }
    }

    std::vector<Slot> slots_;
    uint32_t generation_ = 0u;
    // Distinct open heads in the current run. Past half the table a new key
    // is simply not recorded (it passes through unmerged), so the probe loop
    // always finds a free slot however large the caller's run is.
    uint32_t liveInRun_ = 0u;
    uint32_t epoch_[kChannels] = {};
    bool streaming_ = false;        // FoldRealtime: a run is open
    uint64_t streamFrame_ = 0u;     //   at this frame
};

// The reader's fold for a key-sharded render. Each shard merges only the
// events it gets (its own notes and everyone's other events), so a note-off of
// another shard's key does not end its fold. One NoteMerger per shard, fed
// exactly that, gives each shard the events its own merge would make: folding
// with every key present would split some folds differently, and with the
// count cap that changes how many voices a note gets.
class ShardedNoteFold {
public:
    void Reset(uint32_t shards, bool hoist) {
        mergers_.clear();
        mergers_.resize(shards != 0u ? shards : 1u);
        hoist_ = hoist;
    }
    // Appends `e` to `kept`, or folds it into an event already there. `shard`
    // is the shard that plays a note (ignored for events every shard gets).
    void Add(std::vector<RealtimeEvent>& kept, const RealtimeEvent& e, uint32_t shard) {
        const uint32_t type = e.message & 0xf0u;
        if (!e.reset && (type == 0x80u || type == 0x90u) && !IsInternalEngineMessage(e.message)) {
            if (mergers_[shard].FoldRealtime(kept.data(), kept.size(), e, hoist_) >= 0) return;
        } else {
            for (NoteMerger& m : mergers_) m.FoldRealtime(kept.data(), kept.size(), e, hoist_);
        }
        kept.push_back(e);
    }

private:
    std::vector<NoteMerger> mergers_;
    bool hoist_ = true;
};

// How far a fold may reach back in a player's batch: the chunk the compiler
// thread merges. The order of note-ons decides which of them fit under the
// voice limit, so a copy never moves further ahead than it does there.
inline constexpr uint32_t kBatchFoldReach = 8192u;

// Where each note of a batch was last kept and its copies there, for
// SplitBatch. A plain table over channel, velocity and key, the keys of one
// velocity side by side. Positions only ever grow from batch to batch, so
// nothing needs clearing: one below the batch's base is an old one.
class BatchFold {
public:
    struct Kept { uint32_t position = 0u, copies = 0u; };
    // The base for a batch of `count` messages.
    uint32_t Begin(uint32_t count) {
        if (kept.empty() || base_ > UINT32_MAX - count) {
            kept.assign(size_t{1} << 18u, Kept{});
            base_ = 1u;
        }
        const uint32_t base = base_;
        base_ += count;
        return base;
    }
    std::vector<Kept> kept;
    // Messages to pass unfolded: the last batch had few copies, so the next
    // fifteen times as many are not worth looking through.
    uint32_t pause = 0u;

private:
    uint32_t base_ = 1u;
};

// Splits a player's batch by core before it is queued: a note goes to the core
// `coreOf(channel, key)`, everything else to every core, each core's events in
// the original order. With `fold`, copies of a note at one time become one
// event whose `reserved` is their count, by NoteMerger's rules: any other event
// on the channel ends the fold, and without `allowHoist` a different note-on
// does too. Note-offs fold the same way: a run of note-offs of one key lets go
// of its notes oldest first, whatever the note-offs of other keys between them.
// buffers[c] must hold `count` events; counts[c] is what core c gets.
template <class CoreOf>
void SplitBatch(const SVMS_ShortEvent* events, uint32_t count, uint32_t cores, CoreOf&& coreOf,
                BatchFold* fold, bool allowHoist, SVMS_ShortEvent* const* buffers, uint32_t* counts) {
    if (fold && fold->pause != 0u) {
        fold->pause -= (std::min)(fold->pause, count);
        fold = nullptr;
    }
    if (!fold) {
        for (uint32_t c = 0u; c < cores; ++c) counts[c] = 0u;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t message = events[i].packed_message;
            if ((message & 0xe0u) == 0x80u && !IsInternalEngineMessage(message)) {
                const uint32_t c = coreOf(static_cast<uint8_t>(message & 0x0fu),
                                          static_cast<uint8_t>((message >> 8u) & 0x7fu));
                buffers[c][counts[c]++] = events[i];
            } else {
                for (uint32_t c = 0u; c < cores; ++c) buffers[c][counts[c]++] = events[i];
            }
        }
        return;
    }
    struct Core {
        SVMS_ShortEvent* out;
        uint32_t next;             // position of the next event kept
        uint32_t reach;            // messages since `open` last moved
        // The first position a copy may still join: on any channel, and by
        // channel for note-offs [0] and note-ons [1].
        uint32_t open, channel[16][2];
    } state[32];
    const uint32_t base = fold->Begin(count);
    for (uint32_t c = 0u; c < cores; ++c) state[c] = {buffers[c], base, 0u, base, {}};
    BatchFold::Kept* const table = fold->kept.data();
    uint64_t time = count != 0u ? events[0].timestamp_qpc : 0u;
    for (uint32_t i = 0u; i < count;) {
        const uint32_t message = events[i].packed_message, channel = message & 0x0fu;
        if (events[i].timestamp_qpc != time) {
            time = events[i].timestamp_qpc;
            for (uint32_t c = 0u; c < cores; ++c) state[c].open = state[c].next;
        }
        if ((message & 0xe0u) != 0x80u || IsInternalEngineMessage(message)) {
            const bool everyChannel = (message & 0xf0u) == 0xf0u || IsInternalEngineMessage(message);
            for (uint32_t c = 0u; c < cores; ++c) {
                Core& core = state[c];
                core.out[core.next++ - base] = events[i];
                if (everyChannel) core.open = core.next;
                else core.channel[channel][0] = core.channel[channel][1] = core.next;
            }
            ++i;
            continue;
        }
        const uint32_t key = (message >> 8u) & 0x7fu;
        Core& core = state[coreOf(static_cast<uint8_t>(channel), static_cast<uint8_t>(key))];
        // Players that stack tracks send long runs of one message.
        const uint32_t first = i++;
        while (i < count && events[i].packed_message == message && events[i].timestamp_qpc == time) ++i;
        uint32_t left = i - first;
        const uint32_t velocity = (message & 0x10u) != 0u ? (message >> 16u) & 0x7fu : 0u;   // 0 = note-off
        const uint32_t on = velocity != 0u;
        if ((core.reach += left) > kBatchFoldReach) {
            core.reach = left;
            core.open = core.next;
        }
        core.channel[channel][on ^ 1u] = core.next;
        BatchFold::Kept& kept = table[channel << 14u | velocity << 7u | key];
        do {
            // No branches (whether a note folds is a coin toss), and nothing
            // reads `out` back: that made each message wait for the last one.
            const uint32_t copies = (std::min)(left, kMergedNoteOnMaxCount);
            const bool joins = (kept.position >= core.open) & (kept.position >= core.channel[channel][on]) &
                               (kept.copies + copies <= kMergedNoteOnMaxCount);
            const uint32_t mask = 0u - uint32_t{joins};   // a ?: here compiles to a jump
            const uint32_t position = core.next ^ ((core.next ^ kept.position) & mask);
            const uint32_t total = (kept.copies & mask) + copies;
            kept = {position, total};
            core.out[position - base] = {time, CleanNoteMessage(message), total};
            core.next += 1u + mask;
            if (!allowHoist && on && !joins) core.channel[channel][1] = position;
            left -= copies;
        } while (left != 0u);
    }
    uint32_t total = 0u;
    for (uint32_t c = 0u; c < cores; ++c) total += counts[c] = state[c].next - base;
    if (total > count - count / 8u) fold->pause = count * 15u;
}

} // namespace svms

#endif
