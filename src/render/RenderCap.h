#pragma once

#include "render/RenderEvent.h"
#include "synth/Types.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace svms {

// Render-time cap (voices.render_cap_percent): keeps a block's render under
// `percent` of the block's real duration. While renders stay under the cap
// nothing is limited and nothing changes.
//
// It reacts to a running average of the render time (weight kSmoothing, about
// the last four blocks) and only on a block that is itself over the cap, so a
// lone spike costs at most one cut, and no cut takes more than a quarter
// (kMaxCut). A sustained overload still keeps cutting, block after block.
//
// A block that runs over is split into its two costs: planning (starting the
// new notes, serial) and rendering the voices that sound. Planning gets what
// the voices leave, at least half the cap. Past that a note budget switches
// on: from the average planning cost of one event it sets how many note-on
// units fit next to the block's other events, and the next blocks start only
// those, repeats of a key first to go, then the quietest (the bulk admission
// filter; controllers and note-offs are never dropped). Set from a cost
// rather than chased block by block, the budget holds steady through a storm,
// so the skipped notes spread evenly instead of leaving gaps. The voices get
// the rest of the cap; past that the voice limit comes down in proportion and
// the voice manager releases the quietest voices over a short fade.
//
// Both limits move by at most a quarter per block. The voice limit grows back
// under the cap, the note budget follows its cost model, and after a run of
// comfortable blocks both are lifted. Lifted, a block is still held to the
// note-on units the whole cap can plan (BudgetFor), so a burst that follows a
// calm run is cut in its first block.
//
// One governor per renderer, so every shard core caps its own blocks. The
// percent may be set from any thread; the rest runs on the render thread.
class RenderCapGovernor {
public:
    static constexpr uint32_t kUnlimited = UINT32_MAX;
    // A block always admits this many note-on units and keeps this many
    // voices: a cap the CPU cannot meet still lets the loudest through.
    static constexpr uint32_t kFloorUnits = 16u;
    static constexpr uint32_t kFloorVoices = 256u;
    // Comfortable blocks (under half the cap, nothing binding) before the
    // limits are lifted. About 0.7 s at 1024 frames and 48 kHz.
    static constexpr uint32_t kReleaseBlocks = 32u;
    // Weight of the newest block in the running average of the render time.
    static constexpr double kSmoothing = 0.35;
    // A cut keeps at least this share of a limit.
    static constexpr double kMaxCut = 0.75;
    // Blocks planning at least this many events teach the burst cost; in
    // lighter blocks the per-block fixed costs inflate the cost per event.
    static constexpr uint64_t kBurstLearnEvents = 2048u;

    void SetPercent(uint32_t percent) {
        percent_.store(percent, std::memory_order_relaxed);
    }
    uint32_t Percent() const { return percent_.load(std::memory_order_relaxed); }

    // Tests: start the coming blocks from this note budget, voices unlimited.
    void ForceBudgetForTest(uint32_t units) {
        budget_ = units;
        voiceBudget_ = kUnlimited;
    }
    void ForceVoiceBudgetForTest(uint32_t voices) {
        budget_ = kUnlimited;
        voiceBudget_ = voices;
    }

    // Note-on units the coming block may start (kUnlimited = all of them).
    uint32_t Budget() const { return Percent() != 0u ? budget_ : kUnlimited; }
    // The note-on units a block of this length with this many other events
    // may start.  While the budget is lifted, a block still starts no more
    // than the whole cap can plan at the cost per event learned from heavy
    // blocks, so a sudden burst after a calm run (a chord the player held
    // back, then sent at once) is cut in its first block instead of running
    // at many times the cap.  Ordinary blocks stay far below that.
    uint32_t BudgetFor(double blockSeconds, uint64_t otherEvents) const {
        const uint32_t percent = Percent();
        const uint32_t held = Budget();
        if (percent == 0u || held != kUnlimited || burstCost_ <= 0.0 ||
            blockSeconds <= 0.0)
            return held;
        const double target = blockSeconds * percent / 100.0;
        return Clamp(target / burstCost_ - static_cast<double>(otherEvents),
                     kFloorUnits);
    }
    // Voices the pool may hold (kUnlimited = the configured limit).
    uint32_t VoiceBudget() const {
        return Percent() != 0u ? voiceBudget_ : kUnlimited;
    }

    // After a block: its render time and real duration in seconds, the note-on
    // units it was offered and started, the share of the render spent
    // planning (0..1; v4 adds what the started notes cost the rendering), the voices sounding at its end and the other events it
    // planned (note-offs, controllers: never dropped, but they cost planning).
    void Update(double renderSeconds, double blockSeconds,
                uint64_t offeredUnits, uint64_t admittedUnits,
                double planShare = 1.0, uint64_t activeVoices = 0u,
                uint64_t otherEvents = 0u) {
        const uint32_t percent = Percent();
        if (percent == 0u || blockSeconds <= 0.0) {
            budget_ = voiceBudget_ = kUnlimited;
            calmBlocks_ = 0u;
            smoothed_ = 0.0;
            eventCost_ = 0.0;
            burstCost_ = 0.0;
            return;
        }
        smoothed_ += kSmoothing * (renderSeconds - smoothed_);
        if (planShare < 0.0) planShare = 0.0;
        if (planShare > 1.0) planShare = 1.0;
        const double target = blockSeconds * percent / 100.0;
        // Planning cost of one event, note-on unit or other, averaged.
        const uint64_t planned = admittedUnits + otherEvents;
        if (planned >= kFloorUnits && planShare > 0.0) {
            const double sample = renderSeconds * planShare /
                                  static_cast<double>(planned);
            eventCost_ = eventCost_ > 0.0
                ? eventCost_ + kSmoothing * (sample - eventCost_) : sample;
            if (planned >= kBurstLearnEvents)
                burstCost_ = burstCost_ > 0.0
                    ? burstCost_ + kSmoothing * (sample - burstCost_) : sample;
        }
        const double plan = smoothed_ * planShare;
        const double voices = smoothed_ - plan;
        // Planning gets what the voices leave, at least half the cap.
        const double planAllowed =
            target - (voices < 0.5 * target ? voices : 0.5 * target);
        const bool over = renderSeconds > target && smoothed_ > target;
        if (over) {
            calmBlocks_ = 0u;
            if (budget_ == kUnlimited && plan > planAllowed &&
                admittedUnits != 0u)
                budget_ = Clamp(static_cast<double>(admittedUnits), kFloorUnits);
            const double voicesAllowed =
                target - (plan < planAllowed ? plan : planAllowed);
            if (voices > voicesAllowed && activeVoices != 0u) {
                // The target follows the voices sounding now; the quarter
                // bound follows the current limit, so a pool still fading
                // down to it does not drive the limit lower block after block.
                const double next = static_cast<double>(activeVoices) *
                                    (voicesAllowed / voices);
                const double base = static_cast<double>(
                    activeVoices < voiceBudget_ ? activeVoices : voiceBudget_);
                const uint32_t shed = Clamp(
                    next > kMaxCut * base ? next : kMaxCut * base, kFloorVoices);
                voiceBudget_ = shed < voiceBudget_ ? shed : voiceBudget_;
            }
        }
        // While the note budget holds, it is set from the cost model: the
        // note-on units that fit the planning allowance next to this block's
        // other events.  It moves by at most a quarter per block either way,
        // so it settles on that point instead of swinging around it.
        if (budget_ != kUnlimited) {
            const double current = static_cast<double>(budget_);
            double want = eventCost_ > 0.0
                ? planAllowed / eventCost_ - static_cast<double>(otherEvents)
                : kMaxCut * current;
            if (want < kMaxCut * current) want = kMaxCut * current;
            if (want > current * 1.25 + 1.0) want = current * 1.25 + 1.0;
            budget_ = Clamp(want, kFloorUnits);
        }
        if (over) return;
        if (budget_ == kUnlimited && voiceBudget_ == kUnlimited) return;
        const bool notesBind = budget_ != kUnlimited && offeredUnits > budget_;
        const bool voicesBind = voiceBudget_ != kUnlimited &&
                                activeVoices >= voiceBudget_;
        if (!notesBind && !voicesBind && renderSeconds < 0.5 * target) {
            if (++calmBlocks_ >= kReleaseBlocks) {
                budget_ = voiceBudget_ = kUnlimited;
                calmBlocks_ = 0u;
            }
            return;
        }
        calmBlocks_ = 0u;
        const double room = renderSeconds > 0.0 ? target / renderSeconds : 1.25;
        const double grow = room < 1.25 ? room : 1.25;
        if (voiceBudget_ != kUnlimited) voiceBudget_ = Grow(voiceBudget_, grow);
    }

private:
    static uint32_t Clamp(double value, uint32_t floor) {
        if (value < floor) return floor;
        if (value >= static_cast<double>(kUnlimited - 1u)) return kUnlimited - 1u;
        return static_cast<uint32_t>(value);
    }
    static uint32_t Grow(uint32_t value, double factor) {
        return Clamp(static_cast<double>(value) * factor + 1.0, value);
    }

    std::atomic<uint32_t> percent_{0u};
    uint32_t budget_ = kUnlimited;
    uint32_t voiceBudget_ = kUnlimited;
    uint32_t calmBlocks_ = 0u;
    double smoothed_ = 0.0;   // running average of the render time, seconds
    double eventCost_ = 0.0;  // average planning seconds per planned event
    double burstCost_ = 0.0;  // the same, from heavy blocks only
};

// Keep the `budgetUnits` highest-ranked note-on units of a block (rank:
// velocity), drop the rest.  A velocity histogram finds the cut in one pass, so
// a block of a quarter million note-ons costs a few passes over its events, not
// a sort.  Of the notes at exactly the cut velocity only part fit; they are
// thinned evenly along the block (an error-diffusion walk over those events),
// never earliest-first: keeping the late ones would start every kept note near
// the end of its block and turn the block rate into an audible buzz.  A merged
// note-on counts for its `count` units and is kept or dropped whole.
// With repeatsFirst (the render-time cap) a repeat of a (channel, key) already
// started earlier in the block goes before every first note-on: skipping the
// 40th copy of a stacked chord is nearly inaudible, skipping a key's only note
// leaves a hole.
// With mergedAsOne (v4, where identical notes share one voice) a merged note-on
// counts as a single unit.
inline uint32_t BulkAdmissionFilter(
    const RenderEvent* events, uint32_t count, uint32_t budgetUnits,
    std::vector<RenderEvent>& out, bool repeatsFirst = false,
    bool mergedAsOne = false) {
    const auto isNote = [](const RenderEvent& e) {
        return e.type == RenderEventType::NoteOn && e.data2 != 0u;
    };
    const auto unitsOf = [mergedAsOne](const RenderEvent& e) -> uint32_t {
        return e.count > 1u && !mergedAsOne ? e.count : 1u;
    };
    if (budgetUnits == 0u) budgetUnits = 1u;
    // Rank 0 is kept first: 127 - velocity, and with repeatsFirst a note-on
    // whose (channel, key) already had one earlier in the block ranks after
    // every first note-on (128 + 127 - velocity).
    uint64_t seen[kChannelCount][2] = {};
    auto rankOf = [&](const RenderEvent& e) {
        const uint32_t rank = 127u - (e.data2 & 127u);
        if (!repeatsFirst) return rank;
        uint64_t& word = seen[e.channel & (kChannelCount - 1u)][(e.data1 >> 6) & 1u];
        const uint64_t bit = uint64_t{1} << (e.data1 & 63u);
        const bool repeat = (word & bit) != 0u;
        word |= bit;
        return repeat ? 128u + rank : rank;
    };
    uint64_t units[256] = {};
    uint64_t total = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (!isNote(events[i])) continue;
        const uint64_t u = unitsOf(events[i]);
        units[rankOf(events[i])] += u;
        total += u;
    }
    if (total <= budgetUnits) return 0u;
    // Lowest ranks first until the budget would be exceeded.
    uint64_t kept = 0u;
    uint32_t cutRank = 0u;
    for (; cutRank < 256u; ++cutRank) {
        if (kept + units[cutRank] > budgetUnits) break;
        kept += units[cutRank];
    }
    const uint64_t tieUnits = units[cutRank];
    const uint64_t tieKeep = budgetUnits - kept;   // < tieUnits
    uint64_t tieSeen = 0u, tieKept = 0u;
    for (auto& keys : seen) keys[0] = keys[1] = 0u;   // same tiers again
    out.clear();
    out.reserve(count);
    uint32_t dropped = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const RenderEvent& e = events[i];
        if (isNote(e)) {
            const uint32_t rank = rankOf(e);
            const uint32_t u = unitsOf(e);
            bool drop = rank > cutRank;
            if (rank == cutRank) {
                tieSeen += u;
                // Units that should be kept by now, spread evenly.
                const uint64_t due = tieSeen * tieKeep / tieUnits;
                if (tieKept < due && tieKept + u <= tieKeep) {
                    tieKept += u;
                } else {
                    drop = true;
                }
            }
            if (drop) { dropped += u; continue; }
        }
        out.push_back(e);
    }
    return dropped;
}

} // namespace svms
