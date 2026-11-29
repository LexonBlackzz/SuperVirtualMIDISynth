// Auto-tune: the pure parts (release parsing, signature check, search, judging,
// stress MIDI, trial settings). Nothing here touches the network or audio.

#include "configurator/tune/KimrashiFetch.h"
#include "configurator/tune/TuneSearch.h"
#include "configurator/tune/StressMidi.h"
#include "configurator/tune/TrialRunner.h"

#include <algorithm>
#include <functional>
#include <sstream>
#include <vector>
#include <cstdio>
#include <cstring>
#include <string>

using namespace svms::cfg::tune;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

std::string Hex(const std::array<uint8_t, 32>& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (uint8_t b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

// Kimrashi's own updater fixture (src/update.rs tests).
const char* kReleaseFixture = R"({
    "url": "https://api.github.com/repos/LexonBlackzz/Kimrashi/releases/1",
    "tag_name": "v0.4.1", "draft": false, "prerelease": false,
    "html_url": "https://github.com/LexonBlackzz/Kimrashi/releases/tag/v0.4.1",
    "body": "Fixes.",
    "assets": [
      {"name": "notes.txt", "size": 10, "browser_download_url": "https://github.com/x/notes.txt", "digest": null},
      {"name": "kimrashi.exe", "size": 10870784,
       "browser_download_url": "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe",
       "digest": "sha256:b8457be768b857f19e34265d1f31f91a0d8b256d9d52a709cc1fd790d53bed59"},
      {"name": "kimrashi.exe.sig", "size": 129,
       "browser_download_url": "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe.sig",
       "digest": null}
    ]})";

const std::array<uint32_t, 3> kAnyVersion = {0u, 0u, 0u};

std::string Replace(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}

void ParseReleaseFixture() {
    std::string why;
    const auto asset = ParseKimrashiRelease(kReleaseFixture, &why, kAnyVersion);
    CHECK(asset.has_value());
    if (!asset) return;
    CHECK(asset->tag == "v0.4.1");
    CHECK(asset->version == (std::array<uint32_t, 3>{0u, 4u, 1u}));
    CHECK(asset->exeUrl == "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe");
    CHECK(asset->sigUrl == "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe.sig");
    CHECK(asset->size == 10870784u);
    CHECK(Hex(asset->sha256) == "b8457be768b857f19e34265d1f31f91a0d8b256d9d52a709cc1fd790d53bed59");
}

void ParseReleaseRejectsNonGithub() {
    std::string why;
    const std::string json = Replace(kReleaseFixture,
        "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe\"",
        "https://example.com/kimrashi.exe\"");
    CHECK(!ParseKimrashiRelease(json, &why, kAnyVersion).has_value());
    CHECK(!why.empty());
}

void ParseReleaseRejectsMissingSig() {
    std::string why;
    const std::string json = Replace(kReleaseFixture, "\"kimrashi.exe.sig\"", "\"other.sig\"");
    CHECK(!ParseKimrashiRelease(json, &why, kAnyVersion).has_value());
}

void ParseReleaseRejectsOldVersion() {
    std::string why;
    CHECK(!ParseKimrashiRelease(kReleaseFixture, &why, {0u, 7u, 1u}).has_value());
    CHECK(why.find("0.7.1") != std::string::npos);
}

void ParseReleaseRejectsPrerelease() {
    std::string why;
    const std::string json = Replace(kReleaseFixture, "\"prerelease\": false", "\"prerelease\": true");
    CHECK(!ParseKimrashiRelease(json, &why, kAnyVersion).has_value());
}

void ParseReleaseTwoPartTag() {
    std::string why;
    const std::string json = Replace(kReleaseFixture, "\"tag_name\": \"v0.4.1\"", "\"tag_name\": \"v0.7\"");
    const auto asset = ParseKimrashiRelease(json, &why, kAnyVersion);
    CHECK(asset.has_value());
    if (asset) CHECK(asset->version == (std::array<uint32_t, 3>{0u, 7u, 0u}));
}

// The published v0.7 release: its GitHub digest and its kimrashi.exe.sig.
const char* kV07Sha256 = "bb68bd3aaf57fe2eee7f2e8ddda26e280f7ba23cefb03f7da078adc05ae2314f";
const char* kV07Sig =
    "e6c36a59b19679f26866215d5558e0770177012127a67829500c794438a9134b"
    "5c9cdf45385a936df15ed41f3345d5ee464c45b858cf294a5f4d69e312979e0a\n";

std::array<uint8_t, 32> FromHex(const char* hex) {
    std::array<uint8_t, 32> out{};
    for (size_t i = 0; i < 32; ++i) {
        unsigned v = 0;
        std::sscanf(hex + 2 * i, "%2x", &v);
        out[i] = static_cast<uint8_t>(v);
    }
    return out;
}

void VerifySignatureKnownGood() {
    CHECK(VerifyKimrashiSignature({0u, 7u, 0u}, FromHex(kV07Sha256), kV07Sig));
}

void VerifySignatureTampered() {
    std::array<uint8_t, 32> sha = FromHex(kV07Sha256);
    sha[31] ^= 1u;
    CHECK(!VerifyKimrashiSignature({0u, 7u, 0u}, sha, kV07Sig));
    CHECK(!VerifyKimrashiSignature({0u, 7u, 1u}, FromHex(kV07Sha256), kV07Sig));
    CHECK(!VerifyKimrashiSignature({0u, 7u, 0u}, FromHex(kV07Sha256), "not hex"));
}

void Sha256Abc() {
    const char* abc = "abc";
    CHECK(Hex(Sha256(reinterpret_cast<const uint8_t*>(abc), 3)) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

// --- search and judging ------------------------------------------------------

TrialSample Clean() {
    TrialSample s{};
    s.cpuLoad = 40.0f;
    s.p99 = 50.0f;
    s.p999 = 60.0f;
    s.activeVoices = 1000u;
    s.soundfontLoaded = 1u;
    return s;
}

std::vector<TrialSample> Run(int count, const std::function<void(int, TrialSample&)>& edit = {}) {
    std::vector<TrialSample> out;
    for (int i = 0; i < count; ++i) {
        TrialSample s = Clean();
        if (edit) edit(i, s);
        out.push_back(s);
    }
    return out;
}

void JudgeInvalidWhenSoundFontMissing() {
    const auto samples = Run(20, [](int i, TrialSample& s) { if (i == 12) s.soundfontLoaded = 0u; });
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Invalid);
}

void JudgeIgnoresSoundFontDuringWarmup() {
    // The engine may report "no SoundFont" for a moment while it starts.
    const auto samples = Run(20, [](int i, TrialSample& s) { if (i == 0) s.soundfontLoaded = 0u; });
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Pass);
}

void JudgeFlagsGpuUnavailable() {
    const auto samples = Run(20, [](int, TrialSample& s) { s.gpuMode = 1u; });
    CHECK(Judge(samples, true, PassRules{}) == Verdict::GpuUnavailable);
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Pass);
}

void JudgePassesCleanRun() {
    CHECK(Judge(Run(20), false, PassRules{}) == Verdict::Pass);
}

void JudgeFailsOnOverBudgetGrowth() {
    const auto samples = Run(20, [](int i, TrialSample& s) { s.overBudget = i < 15 ? 0u : 3u; });
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Fail);
    // Over-budget blocks during the warm-up do not count.
    const auto warm = Run(20, [](int i, TrialSample& s) {
        s.overBudget = static_cast<uint64_t>(i < kWarmupSamples ? i : kWarmupSamples);
    });
    CHECK(Judge(warm, false, PassRules{}) == Verdict::Pass);
}

void JudgeFailsOnLag() {
    const auto samples = Run(20, [](int i, TrialSample& s) { if (i == 15) s.lagMs = 80.0; });
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Fail);
}

void JudgeFailsOnLateEvents() {
    const auto samples = Run(20, [](int i, TrialSample& s) { s.lateEvents = i < 15 ? 10u : 500u; });
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Fail);
}

void JudgeCapModeIgnoresHighLoad() {
    const auto samples = Run(20, [](int, TrialSample& s) { s.p999 = 95.0f; });
    CHECK(Judge(samples, false, PassRules{}) == Verdict::Fail);
    PassRules cap;
    cap.capMode = true;
    CHECK(Judge(samples, false, cap) == Verdict::Pass);
}

void JudgeTooFewSamplesIsInvalid() {
    CHECK(Judge(Run(kWarmupSamples), false, PassRules{}) == Verdict::Invalid);
}

void EventCapacityFloor() {
    CHECK(EventCapacityForNps(500000u, 1024u, 48000u) == 2097152u);
    CHECK(EventCapacityForNps(20000000u, 4096u, 48000u) == 8388608u);
    CHECK(EventCapacityForNps(400000000u, 4096u, 48000u) == 16777216u);
}

void AccuracyGates() {
    CHECK(!AllowedAt(Accuracy::Exact, "renderCap"));
    CHECK(AllowedAt(Accuracy::FewChunks, "renderCap"));
    CHECK(AllowedAt(Accuracy::FewChunks, "dropZeroLife"));
    CHECK(!AllowedAt(Accuracy::FewChunks, "decim"));
    CHECK(AllowedAt(Accuracy::Anything, "decim"));
    CHECK(!AllowedAt(Accuracy::Anything, "coalesce"));
    CHECK(!AllowedAt(Accuracy::Anything, "omni"));
    CHECK(!AllowedAt(Accuracy::Anything, "unbounded"));
    CHECK(!AllowedAt(Accuracy::Anything, "minNote"));
    CHECK(AllowedAt(Accuracy::Exact, "fastTail"));
    CHECK(AllowedAt(Accuracy::Exact, "threads"));
    CHECK(!AllowedAt(Accuracy::Anything, "revOn"));   // sound settings are never the tuner's
}

MachineInfo EightCore() {
    MachineInfo m;
    m.physicalCores = 8u;
    m.performanceCores = 8u;
    m.efficiencyCores = 0u;
    m.currentBufferFrames = 1024u;
    m.sampleRate = 48000u;
    return m;
}

TrialSettings Current() {
    TrialSettings s{};
    s.renderThreads = 6u;
    s.shards = 1u;
    s.bufferFrames = 1024u;
    s.maxVoices = 4096u;
    s.eventCapacity = 2097152u;
    return s;
}

// Drains the search, answering every trial with `verdict(request)` and samples
// whose p99 is `p99(request)`. Returns the number of trials.
int Drain(TuneSearch& search, const std::function<Verdict(const TrialRequest&)>& verdict,
          const std::function<float(const TrialRequest&)>& p99, std::vector<TrialRequest>* seen = nullptr) {
    int n = 0;
    while (auto request = search.Next()) {
        if (seen) seen->push_back(*request);
        TrialResult result;
        result.request = *request;
        result.verdict = verdict(*request);
        const float value = p99(*request);
        result.samples = Run(20, [&](int, TrialSample& s) { s.p99 = value; });
        search.Report(result);
        if (++n > 500) break;
    }
    return n;
}

Verdict AlwaysPass(const TrialRequest&) { return Verdict::Pass; }
float Flat(const TrialRequest&) { return 50.0f; }

void HardwareCandidatesNoGpu() {
    MachineInfo m = EightCore();
    m.vulkanDevices = {0u};
    TunePrefs prefs{false, Accuracy::Exact, 4096u};
    TuneSearch search(m, prefs, Current());
    std::vector<TrialRequest> seen;
    Drain(search, AlwaysPass, Flat, &seen);
    for (const TrialRequest& r : seen) {
        CHECK(r.settings.gpuApi == 0u);
        CHECK(r.settings.affinityMode != 2u);
        CHECK(!r.settings.decimation);
        CHECK(r.settings.renderCapPercent == 0u || r.phase == Phase::Storm);
    }
}

void HardwareCandidatesGpu() {
    MachineInfo m = EightCore();
    m.vulkanDevices = {0u, 1u};
    m.cudaDevices = {0u};
    TunePrefs prefs{true, Accuracy::Exact, 4096u};
    TuneSearch search(m, prefs, Current());
    std::vector<TrialRequest> seen;
    Drain(search, AlwaysPass, Flat, &seen);
    int vulkan1 = 0, cuda = 0;
    for (const TrialRequest& r : seen) {
        if (r.settings.gpuApi == 3u && r.settings.gpuDevice == 1u) ++vulkan1;
        if (r.settings.gpuApi == 5u) ++cuda;
    }
    CHECK(vulkan1 >= 1);
    CHECK(cuda >= 1);
}

void HardwareCandidatesBufferCap() {
    TrialSettings current = Current();
    current.bufferFrames = 2048u;
    MachineInfo m = EightCore();
    m.currentBufferFrames = 2048u;
    TunePrefs prefs{false, Accuracy::Exact, 2048u};
    TuneSearch search(m, prefs, current);
    std::vector<TrialRequest> seen;
    Drain(search, AlwaysPass, Flat, &seen);
    for (const TrialRequest& r : seen) CHECK(r.settings.bufferFrames <= 2048u);
}

void SearchFinishes() {
    TunePrefs prefs{true, Accuracy::Anything, 4096u};
    MachineInfo m = EightCore();
    m.vulkanDevices = {0u};
    {
        TuneSearch search(m, prefs, Current());
        const int n = Drain(search, AlwaysPass, Flat);
        CHECK(n <= 60);
        CHECK(!search.Next().has_value());
        CHECK(search.Outcome().decentVoices >= 400000u);
        CHECK(search.Outcome().harshNps == 20000000u);
        CHECK(search.EstimatedTrialsLeft() == 0);
    }
    {
        TuneSearch search(m, prefs, Current());
        const int n = Drain(search, [](const TrialRequest&) { return Verdict::Fail; }, Flat);
        CHECK(n <= 60);
        CHECK(search.Outcome().decentVoices == 0u);
        CHECK(!search.Outcome().notes.empty());
    }
}

void SearchFindsVoiceLimit() {
    // A machine that holds up to 50000 voices and 4M notes/s.
    TunePrefs prefs{false, Accuracy::FewChunks, 4096u};
    TuneSearch search(EightCore(), prefs, Current());
    Drain(search,
          [](const TrialRequest& r) {
              if (r.phase == Phase::Ramp) return r.targetNps <= 4000000u ? Verdict::Pass : Verdict::Fail;
              if (r.phase == Phase::Storm) return r.settings.maxVoices <= 80000u ? Verdict::Pass : Verdict::Fail;
              return r.settings.maxVoices <= 50000u ? Verdict::Pass : Verdict::Fail;
          },
          Flat);
    const TuneOutcome& o = search.Outcome();
    CHECK(o.decentVoices <= 50000u && o.decentVoices >= 47000u);
    CHECK(o.harshNps == 4000000u);
    CHECK(o.cappedStormVoices <= 80000u && o.cappedStormVoices >= 70000u);
    CHECK(o.best.maxVoices == o.decentVoices);
    CHECK(o.best.renderCapPercent == 0u);
    CHECK(o.storm.renderCapPercent == 85u);
    CHECK(o.storm.maxVoices == o.cappedStormVoices);
    CHECK(o.best.eventCapacity == EventCapacityForNps(4000000u, o.best.bufferFrames, 48000u));
}

void SearchStopsWhenInvalid() {
    TunePrefs prefs{false, Accuracy::Exact, 4096u};
    TuneSearch search(EightCore(), prefs, Current());
    const int n = Drain(search, [](const TrialRequest&) { return Verdict::Invalid; }, Flat);
    CHECK(n == 1);
    CHECK(search.Outcome().invalid);
}

void SearchHarshBelowFirstStep() {
    // Nothing fast holds: the ramp starts low and the storm follows the first step.
    TunePrefs prefs{false, Accuracy::FewChunks, 4096u};
    TuneSearch search(EightCore(), prefs, Current());
    std::vector<TrialRequest> seen;
    Drain(search,
          [](const TrialRequest& r) {
              return r.phase == Phase::Ramp || r.phase == Phase::Storm ? Verdict::Fail : Verdict::Pass;
          },
          Flat, &seen);
    CHECK(search.Outcome().harshNps == 0u);
    uint64_t firstRamp = 0, firstStorm = 0;
    for (const TrialRequest& r : seen) {
        if (r.phase == Phase::Ramp && !firstRamp) firstRamp = r.targetNps;
        if (r.phase == Phase::Storm && !firstStorm) firstStorm = r.targetNps;
    }
    CHECK(firstRamp == 250000u);
    CHECK(firstStorm == 500000u);
}

void SearchSkipsInvalidCandidate() {
    // One candidate cannot run (CUDA here); the rest of the search goes on.
    MachineInfo m = EightCore();
    m.cudaDevices = {0u};
    TunePrefs prefs{true, Accuracy::Exact, 4096u};
    TuneSearch search(m, prefs, Current());
    const int n = Drain(search,
                        [](const TrialRequest& r) { return r.settings.gpuApi == 5u ? Verdict::Invalid : Verdict::Pass; },
                        Flat);
    const TuneOutcome& o = search.Outcome();
    CHECK(n > 10);
    CHECK(!o.invalid);
    CHECK(o.decentVoices > 0u);
    CHECK(o.best.gpuApi != 5u);
    bool noted = false;
    for (const std::string& note : o.notes) noted |= note.find("GPU rendering") != std::string::npos;
    CHECK(noted);
}

void SearchUsesRerunWhenWorse() {
    TunePrefs prefs{false, Accuracy::Exact, 4096u};
    TuneSearch search(EightCore(), prefs, Current());
    // Everything passes at p99 50 until the final re-run, which reads 60 (20% worse).
    Drain(search, AlwaysPass,
          [](const TrialRequest& r) { return std::string(r.label) == "re-run" ? 60.0f : 50.0f; });
    const TuneOutcome& o = search.Outcome();
    CHECK(o.rerunDrifted);
    // 524288 voices held, then the re-run read 20% more load: scaled by 50/60.
    CHECK(o.decentVoices == 436992u);
    CHECK(o.best.maxVoices == o.decentVoices);
}

// --- stress MIDI ---------------------------------------------------------------

// The writer's bytes, in memory (the tests never write MIDI files).
std::vector<uint8_t> Generate(Phase phase, uint64_t nps, double seconds, uint32_t seed) {
    std::ostringstream out(std::ios::binary);
    CHECK(WriteStressMidi(out, phase, nps, seconds, seed));
    const std::string s = out.str();
    return std::vector<uint8_t>(s.begin(), s.end());
}

// Counts bytes without keeping them.
class CountingBuf : public std::streambuf {
public:
    uint64_t count = 0u;

protected:
    int_type overflow(int_type ch) override {
        if (ch != traits_type::eof()) ++count;
        return traits_type::not_eof(ch);
    }
    std::streamsize xsputn(const char*, std::streamsize n) override {
        count += static_cast<uint64_t>(n);
        return n;
    }
};

struct MidiCounts {
    bool valid = false;
    uint32_t tracks = 0u;
    uint64_t noteOns = 0u;
    uint64_t noteOffs = 0u;
    uint32_t cc7Channels = 0u;     // bit per channel
    uint32_t bendChannels = 0u;    // bit per channel
};

// A small SMF reader: running status, note on/off, CC, pitch bend, meta, sysex.
MidiCounts CountMidi(const std::vector<uint8_t>& f) {
    MidiCounts c;
    auto be32 = [&](size_t at) {
        return (uint32_t(f[at]) << 24) | (uint32_t(f[at + 1]) << 16) | (uint32_t(f[at + 2]) << 8) | f[at + 3];
    };
    if (f.size() < 14 || std::memcmp(f.data(), "MThd", 4) != 0) return c;
    const uint32_t declared = (uint32_t(f[10]) << 8) | f[11];
    size_t at = 8 + be32(4);
    while (at + 8 <= f.size()) {
        if (std::memcmp(&f[at], "MTrk", 4) != 0) return c;
        const size_t end = at + 8 + be32(at + 4);
        if (end > f.size()) return c;
        at += 8;
        uint8_t status = 0;
        bool eot = false;
        while (at < end) {
            while (f[at] & 0x80) ++at;   // delta
            ++at;
            if (f[at] & 0x80) status = f[at++];
            const uint8_t type = status & 0xF0, ch = status & 0x0F;
            if (status == 0xFF) {
                const uint8_t meta = f[at++];
                uint32_t len = 0;
                while (f[at] & 0x80) len = (len << 7) | (f[at++] & 0x7F);
                len = (len << 7) | f[at++];
                at += len;
                if (meta == 0x2F) eot = true;
                status = 0;
            } else if (status == 0xF0 || status == 0xF7) {
                uint32_t len = 0;
                while (f[at] & 0x80) len = (len << 7) | (f[at++] & 0x7F);
                len = (len << 7) | f[at++];
                at += len;
                status = 0;
            } else if (type == 0x90) {
                (f[at + 1] ? c.noteOns : c.noteOffs) += 1;
                at += 2;
            } else if (type == 0x80) {
                ++c.noteOffs;
                at += 2;
            } else if (type == 0xB0) {
                if (f[at] == 7) c.cc7Channels |= 1u << ch;
                at += 2;
            } else if (type == 0xE0) {
                c.bendChannels |= 1u << ch;
                at += 2;
            } else if (type == 0xC0 || type == 0xD0) {
                at += 1;
            } else {
                at += 2;
            }
        }
        if (!eot) return c;
        ++c.tracks;
    }
    c.valid = c.tracks == declared;
    return c;
}

void StressMidiDeterministic() {
    const auto a = Generate(Phase::Chopped, 200000u, 1.0, 7u);
    CHECK(a == Generate(Phase::Chopped, 200000u, 1.0, 7u));
    CHECK(a != Generate(Phase::Chopped, 200000u, 1.0, 8u));
}

void StressMidiNoteCount() {
    const MidiCounts c = CountMidi(Generate(Phase::Chopped, 1000000u, 2.0, 1u));
    CHECK(c.valid);
    CHECK(c.tracks == 16u);
    CHECK(c.noteOns >= 1980000u && c.noteOns <= 2020000u);
    CHECK(c.noteOffs == c.noteOns);
    CHECK(c.cc7Channels == 0u);
}

void StressMidiStormHasControllers() {
    const MidiCounts c = CountMidi(Generate(Phase::Storm, 500000u, 1.0, 1u));
    CHECK(c.valid);
    CHECK(c.cc7Channels == 0xFFFFu);
    CHECK(c.bendChannels == 0xFFFFu);
    CHECK(c.noteOns >= 490000u);
}

void StressMidiSustainedHolds() {
    const MidiCounts c = CountMidi(Generate(Phase::Sustained, 0u, 8.0, 1u));
    CHECK(c.valid);
    CHECK(c.noteOns == 32768u);
    CHECK(c.noteOffs == 32768u);
}

void StressMidiSizeBound() {
    const double seconds = StressPatternSeconds(Phase::Ramp, 20000000u);
    CHECK(seconds <= 0.25);
    CountingBuf counter;
    std::ostream out(&counter);
    CHECK(WriteStressMidi(out, Phase::Ramp, 20000000u, seconds, 1u));
    CHECK(counter.count < 40u * 1024u * 1024u);
    CHECK(StressPatternSeconds(Phase::Chopped, 64000u) == 2.0);
    CHECK(StressPatternSeconds(Phase::Sustained, 0u) == 8.0);
}

// --- trial runner (pure parts) -------------------------------------------------

void ApplyTrialKeepsSound() {
    svms::cfg::ConfigValues v;
    v.enableReverb = true;
    v.phaseRotationMode = 2u;
    v.soundFontPath = L"D:\\fonts\\piano.sf2";
    v.limiterEnabled = true;
    v.masterVolume = 1.0f;
    v.bulkAdmissionPercent = 400u;
    TrialSettings s;
    s.renderThreads = 7u;
    s.shards = 2u;
    s.affinityMode = 2u;
    s.gpuApi = 3u;
    s.gpuDevice = 1u;
    s.bufferFrames = 2048u;
    s.maxVoices = 65536u;
    s.renderCapPercent = 85u;
    s.decimation = true;
    s.dropZeroLife = true;
    s.eventCapacity = 8388608u;
    ApplyTrialSettings(v, s);
    CHECK(v.enableReverb);
    CHECK(v.phaseRotationMode == 2u);
    CHECK(v.soundFontPath == L"D:\\fonts\\piano.sf2");
    CHECK(v.limiterEnabled);
    CHECK(v.masterVolume == 0.005f);
    CHECK(v.renderThreads == 7u && v.shards == 2u && v.threadAffinityMode == 2u);
    CHECK(v.gpuApi == 3u && v.gpuDevice == 1u);
    CHECK(v.bufferFrames == 2048u && v.maxVoices == 65536u);
    CHECK(v.renderCapPercent == 85u && v.decimation && v.dropZeroLifeVictims);
    CHECK(v.fastChunkMath && v.noteMerge && v.ccCollapse);
    CHECK(v.eventRingCapacity == 8388608u && v.maxEventsPerBlock == 8388608u);
    CHECK(v.bulkAdmissionPercent == 0u);
}

void ApplyChosenKeepsVolume() {
    svms::cfg::ConfigValues v;
    v.masterVolume = 0.7f;
    TrialSettings s;
    s.maxVoices = 32768u;
    ApplyChosenSettings(v, s);
    CHECK(v.masterVolume == 0.7f);
    CHECK(v.maxVoices == 32768u);
}

void ParseKimrashiLineFields() {
    const auto s = ParseKimrashiLine(
        R"({"t":3.000,"nps":64000,"skipped_nps":0,"lag_ms":12.500,"load":40.00,"voices":1000,"late_per_s":0})");
    CHECK(s.has_value());
    if (s) {
        CHECK(s->lagMs == 12.5);
        CHECK(s->nps == 64000u);
    }
    double songSeconds = -1.0;
    CHECK(ParseKimrashiLine(R"({"t":3.250,"nps":1,"skipped_nps":0,"lag_ms":0,"load":1,"voices":1,"late_per_s":0})",
                            &songSeconds).has_value());
    CHECK(songSeconds == 3.25);
    CHECK(!ParseKimrashiLine(R"({"done":true,"elapsed_s":6.0})").has_value());
    CHECK(!ParseKimrashiLine("loaded x.mid in 0.00 s").has_value());
    CHECK(!ParseKimrashiLine("").has_value());
}

void SampleFromTelemetryFields() {
    SVMS_TelemetryV3 t{};
    t.cpu_load_percent = 41.0f;
    t.census.callback_p99_percent = 52.0f;
    t.census.callback_p999_percent = 63.0f;
    t.census.over_budget_callbacks = 4u;
    t.census.late_events = 9u;
    t.census.active_voices = 1234u;
    t.census.soundfont_loaded = 1u;
    t.gpu_mode = 2u;
    const TrialSample s = SampleFromTelemetry(t);
    CHECK(s.cpuLoad == 41.0f && s.p99 == 52.0f && s.p999 == 63.0f);
    CHECK(s.overBudget == 4u && s.lateEvents == 9u && s.activeVoices == 1234u);
    CHECK(s.soundfontLoaded == 1u && s.gpuMode == 2u);
}

void KimrashiArgsQuoteAndLoop() {
    const std::wstring args = KimrashiArguments(L"C:\\run dir\\chopped.mid", L"C:\\SVMS\\OmniMIDI.dll", 12.5, 4242u);
    CHECK(args.find(L"--play \"C:\\run dir\\chopped.mid\"") != std::wstring::npos);
    CHECK(args.find(L"--dll \"C:\\SVMS\\OmniMIDI.dll\"") != std::wstring::npos);
    CHECK(args.find(L"--loop-for 12.5") != std::wstring::npos);
    CHECK(args.find(L"--parent-pid 4242") != std::wstring::npos);
    CHECK(args.find(L"--json") != std::wstring::npos);
    CHECK(args.find(L"--no-skip") != std::wstring::npos);
}

} // namespace

int main() {
    ParseReleaseFixture();
    ParseReleaseRejectsNonGithub();
    ParseReleaseRejectsMissingSig();
    ParseReleaseRejectsOldVersion();
    ParseReleaseRejectsPrerelease();
    ParseReleaseTwoPartTag();
    VerifySignatureKnownGood();
    VerifySignatureTampered();
    Sha256Abc();
    JudgeInvalidWhenSoundFontMissing();
    JudgeFlagsGpuUnavailable();
    JudgePassesCleanRun();
    JudgeFailsOnOverBudgetGrowth();
    JudgeFailsOnLag();
    JudgeFailsOnLateEvents();
    JudgeCapModeIgnoresHighLoad();
    JudgeTooFewSamplesIsInvalid();
    EventCapacityFloor();
    AccuracyGates();
    HardwareCandidatesNoGpu();
    HardwareCandidatesGpu();
    HardwareCandidatesBufferCap();
    SearchFinishes();
    SearchFindsVoiceLimit();
    SearchStopsWhenInvalid();
    SearchUsesRerunWhenWorse();
    SearchSkipsInvalidCandidate();
    SearchHarshBelowFirstStep();
    JudgeIgnoresSoundFontDuringWarmup();
    StressMidiDeterministic();
    StressMidiNoteCount();
    StressMidiStormHasControllers();
    StressMidiSustainedHolds();
    StressMidiSizeBound();
    ApplyTrialKeepsSound();
    ApplyChosenKeepsVolume();
    ParseKimrashiLineFields();
    SampleFromTelemetryFields();
    KimrashiArgsQuoteAndLoop();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("auto-tune tests passed\n");
    return 0;
}
