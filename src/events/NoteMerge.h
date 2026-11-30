#ifndef SVMS_NOTE_MERGE_H
#define SVMS_NOTE_MERGE_H

#include "events/EventCompile.h"
#include "events/EventScheduler.h"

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
    // A compiler page holds 8192 events, so a run never has more than 8192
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

} // namespace svms

#endif
