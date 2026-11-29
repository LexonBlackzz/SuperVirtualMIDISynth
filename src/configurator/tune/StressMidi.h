#ifndef SVMS_CONFIGURATOR_TUNE_STRESSMIDI_H
#define SVMS_CONFIGURATOR_TUNE_STRESSMIDI_H

// The auto-tune load: short generated MIDI patterns that the player loops.
// SMF format 1, 960 ticks per quarter at 120 BPM, one track per MIDI channel.

#include "configurator/tune/TuneSearch.h"

#include <cstdint>
#include <ostream>
#include <string>

namespace svms::cfg::tune {

// Pattern length for a phase: 8 s of held notes; 2 s of note churn, shortened
// so no pattern holds more than about five million notes.
double StressPatternSeconds(Phase phase, uint64_t targetNps);

// Sustained: 32768 notes that start in the first tenth of the pattern and hold
// to 90% of it (`targetNps` is ignored). Chopped and Ramp: notes 1/64 s long at
// `targetNps`, spread over 128 keys and 16 channels. Storm: Chopped plus CC7,
// CC10, CC11 and pitch bend on every channel, 2000 of each per second.
// The same arguments always give the same bytes.
bool WriteStressMidi(std::ostream& out, Phase phase, uint64_t targetNps, double seconds, uint32_t seed);
bool WriteStressMidiFile(const std::wstring& path, Phase phase, uint64_t targetNps, double seconds,
                         uint32_t seed);

} // namespace svms::cfg::tune

#endif
