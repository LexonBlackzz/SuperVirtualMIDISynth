#include "configurator/tune/StressMidi.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <vector>

namespace svms::cfg::tune {

namespace {

constexpr uint32_t kTicksPerQuarter = 960u;
constexpr uint32_t kTicksPerSecond = kTicksPerQuarter * 2u;   // 120 BPM
constexpr uint32_t kChannels = 16u;
constexpr uint32_t kNoteTicks = kTicksPerSecond / 64u;        // 1/64 s
constexpr uint32_t kSustainedNotes = 32768u;
constexpr uint32_t kControlRate = 2000u;                      // per second, per kind, per channel
constexpr double kMaxPatternNotes = 5000000.0;

struct Event {
    uint32_t tick;
    uint8_t order;   // at one tick: note-offs, then controls, then note-ons
    uint8_t status, data1, data2;
};

struct XorShift {
    uint32_t state;
    uint32_t Next() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    }
};

void PutVarLen(std::string& out, uint32_t value) {
    uint8_t bytes[5];
    int n = 0;
    bytes[n++] = static_cast<uint8_t>(value & 0x7Fu);
    while (value >>= 7) bytes[n++] = static_cast<uint8_t>(0x80u | (value & 0x7Fu));
    while (n) out += static_cast<char>(bytes[--n]);
}

void Put32(std::ostream& out, uint32_t v) {
    const char b[4] = {char(v >> 24), char(v >> 16), char(v >> 8), char(v)};
    out.write(b, 4);
}

std::vector<Event> TrackEvents(uint32_t channel, Phase phase, uint64_t targetNps, double seconds, uint32_t seed) {
    XorShift rng{seed * 2654435761u + channel * 40503u + 1u};
    if (rng.state == 0u) rng.state = 1u;
    const uint32_t patternTicks = std::max(1u, static_cast<uint32_t>(std::lround(seconds * kTicksPerSecond)));
    const uint8_t on = static_cast<uint8_t>(0x90u | channel);
    std::vector<Event> ev;

    auto note = [&](uint32_t start, uint32_t end) {
        const uint32_t r = rng.Next();
        const uint8_t key = static_cast<uint8_t>(r % 128u);
        const uint8_t vel = static_cast<uint8_t>(64u + (r >> 8) % 64u);
        ev.push_back({start, 2, on, key, vel});
        ev.push_back({end, 0, on, key, 0});
    };

    if (phase == Phase::Sustained) {
        // targetNps, for held notes, is how many to hold (0 = the default 32768).
        const uint64_t total = targetNps ? std::min<uint64_t>(targetNps, 1048576u) : kSustainedNotes;
        const uint32_t notes = static_cast<uint32_t>((total + kChannels - 1u) / kChannels);
        const uint32_t spread = patternTicks / 10u;
        const uint32_t end = patternTicks * 9u / 10u;
        ev.reserve(notes * 2u);
        for (uint32_t i = 0; i < notes; ++i) note(static_cast<uint32_t>(uint64_t(i) * spread / notes), end);
    } else {
        const uint64_t notes = static_cast<uint64_t>(std::llround(double(targetNps) * seconds / kChannels));
        ev.reserve(static_cast<size_t>(notes * 2u));
        // Chopped plays a mix like real music (40% 1/64 s, 30% 1/16 s, 20%
        // 1/4 s, 10% 1 s): long notes reach the sustained part of the
        // envelope. Ramp and storm stay all-short, the worst case for launches.
        for (uint64_t i = 0; i < notes; ++i) {
            const uint32_t start = static_cast<uint32_t>(i * patternTicks / notes);
            uint32_t length = kNoteTicks;
            if (phase == Phase::Chopped) {
                const uint32_t pick = rng.Next() % 10u;
                length = pick < 4u ? kNoteTicks : pick < 7u ? kTicksPerSecond / 16u
                         : pick < 9u ? kTicksPerSecond / 4u : kTicksPerSecond;
            }
            note(start, std::min(start + length, patternTicks));
        }
        if (phase == Phase::Storm) {
            const uint32_t controls = static_cast<uint32_t>(std::lround(kControlRate * seconds));
            for (uint32_t i = 0; i < controls; ++i) {
                const uint32_t t = static_cast<uint32_t>(uint64_t(i) * patternTicks / controls);
                const uint32_t r = rng.Next();
                const uint8_t cc = static_cast<uint8_t>(0xB0u | channel);
                ev.push_back({t, 1, cc, 7, static_cast<uint8_t>(80u + r % 48u)});
                ev.push_back({t, 1, cc, 10, static_cast<uint8_t>((r >> 7) % 128u)});
                ev.push_back({t, 1, cc, 11, static_cast<uint8_t>(80u + (r >> 14) % 48u)});
                const uint32_t bend = 8192u + ((r >> 16) % 2048u) - 1024u;
                ev.push_back({t, 1, static_cast<uint8_t>(0xE0u | channel), static_cast<uint8_t>(bend & 0x7Fu),
                              static_cast<uint8_t>(bend >> 7)});
            }
        }
    }
    std::stable_sort(ev.begin(), ev.end(), [](const Event& a, const Event& b) {
        return a.tick != b.tick ? a.tick < b.tick : a.order < b.order;
    });
    return ev;
}

} // namespace

double StressPatternSeconds(Phase phase, uint64_t targetNps) {
    if (phase == Phase::Sustained) return 8.0;
    if (targetNps == 0u) return 2.0;
    // Chopped loops less often (each loop restart drops the notes in flight).
    const double longest = phase == Phase::Chopped ? 8.0 : 2.0;
    return std::clamp(kMaxPatternNotes / static_cast<double>(targetNps), 0.25, longest);
}

bool WriteStressMidi(std::ostream& out, Phase phase, uint64_t targetNps, double seconds, uint32_t seed) {
    if (!(seconds > 0.0)) return false;
    out.write("MThd", 4);
    Put32(out, 6u);
    const char header[6] = {0, 1, 0, char(kChannels), char(kTicksPerQuarter >> 8), char(kTicksPerQuarter & 0xFF)};
    out.write(header, 6);
    std::string track;
    for (uint32_t ch = 0; ch < kChannels; ++ch) {
        track.clear();
        if (ch == 0u) track.append("\x00\xFF\x51\x03\x07\xA1\x20", 7);   // 500000 us per quarter
        uint32_t last = 0u;
        uint8_t running = 0u;
        for (const Event& e : TrackEvents(ch, phase, targetNps, seconds, seed)) {
            PutVarLen(track, e.tick - last);
            last = e.tick;
            if (e.status != running) {
                track += static_cast<char>(e.status);
                running = e.status;
            }
            track += static_cast<char>(e.data1);
            track += static_cast<char>(e.data2);
        }
        track.append("\x00\xFF\x2F\x00", 4);
        out.write("MTrk", 4);
        Put32(out, static_cast<uint32_t>(track.size()));
        out.write(track.data(), static_cast<std::streamsize>(track.size()));
    }
    return static_cast<bool>(out);
}

bool WriteStressMidiFile(const std::wstring& path, Phase phase, uint64_t targetNps, double seconds,
                         uint32_t seed) {
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    return out && WriteStressMidi(out, phase, targetNps, seconds, seed) && out.flush();
}

} // namespace svms::cfg::tune
