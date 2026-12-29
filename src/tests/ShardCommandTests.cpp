// Live settings on a key-sharded engine reach every core.
// Drives SVMSAPI.dll with the device-free test output (SVMS_TEST_FAKE_AUDIO=1)
// and an isolated configuration that asks for two shards.
//   svms_v3_shard_commands_tests <path to SVMSAPI.dll>
#include <windows.h>

#include "include/svmsapi.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using GetInterfaceProc = SVMS_Result(SVMS_CALL*)(uint32_t, uint32_t, SVMS_Interface*);

SVMS_Interface g_api{};
SVMS_Session g_session = 0;

SVMS_TelemetryV2 Telemetry() {
    SVMS_TelemetryV2 t{};
    t.struct_size = sizeof(t);
    t.struct_version = SVMS_STRUCT_VERSION_1;
    g_api.get_telemetry_v2(g_session, &t);
    return t;
}

SVMS_Result Command(uint32_t id, uint32_t param) {
    char text[512] = {};
    return g_api.send_runtime_command(g_session, id, param, text, sizeof(text));
}

// Every key gets 64 note-ons well inside the 20 ms coalescing window, then a
// note-off; returns how many of the note-ons were submitted but not accepted
// once all of them have been counted.
uint64_t FloodDropped() {
    const SVMS_TelemetryV2 before = Telemetry();
    const uint32_t keys = 32u, hits = 64u;
    for (uint32_t key = 40u; key < 40u + keys; ++key) {
        for (uint32_t i = 0; i < hits; ++i)
            g_api.send_short(g_session, 0x90u | (key << 8) | (100u << 16));
        g_api.send_short(g_session, 0x80u | (key << 8));
    }
    const uint64_t sent = uint64_t(keys) * (hits + 1u);
    uint64_t submitted = 0, accepted = 0;
    for (int tries = 0; tries < 400 && submitted < sent; ++tries) {
        Sleep(5);
        const SVMS_TelemetryV2 now = Telemetry();
        submitted = now.submitted_events - before.submitted_events;
        accepted = now.accepted_events - before.accepted_events;
    }
    if (submitted < sent)
        std::printf("note: only %llu of %llu events were counted\n",
                    (unsigned long long)submitted, (unsigned long long)sent);
    return submitted > accepted ? submitted - accepted : 0u;
}

// With coalescing at 32 and re-excite off, a key keeps 2 of 64 hits; the rest
// are dropped on whichever core owns the key. The 32 keys split 15/17 over
// the two cores, so a master-only setting drops under half of them; asking
// for three quarters leaves room for a send loop preempted past a window.
// Switching it back off must reach every core too.
bool CoalescingReachesEveryShard() {
    const uint64_t off = FloodDropped();
    if (off != 0u) {
        std::printf("FAIL: %llu note-ons dropped with coalescing off\n",
                    (unsigned long long)off);
        return false;
    }
    if (Command(SVMS_COMMAND_SET_NOTE_ON_REEXCITE, 0u) != SVMS_RESULT_OK ||
        Command(SVMS_COMMAND_SET_NOTE_ON_COLLAPSE, 32u) != SVMS_RESULT_OK) {
        std::puts("FAIL: the coalescing commands were refused");
        return false;
    }
    const uint64_t wanted = 32u * 64u * 3u / 4u;
    const uint64_t on = FloodDropped();
    if (on < wanted) {
        std::printf("FAIL: %llu note-ons coalesced, expected at least %llu\n",
                    (unsigned long long)on, (unsigned long long)wanted);
        return false;
    }
    Sleep(30);  // let the 20 ms windows of the last flood close
    if (Command(SVMS_COMMAND_SET_NOTE_ON_COLLAPSE, 1u) != SVMS_RESULT_OK) {
        std::puts("FAIL: switching coalescing off was refused");
        return false;
    }
    const uint64_t offAgain = FloodDropped();
    if (offAgain != 0u) {
        std::printf("FAIL: %llu note-ons dropped after switching coalescing off\n",
                    (unsigned long long)offAgain);
        return false;
    }
    return true;
}

struct Counts {
    uint64_t submitted = 0u, accepted = 0u;
};

uint64_t Merged() {
    const SVMS_TelemetryV2 t = Telemetry();
    return uint64_t{t.note_merged_events_high} << 32u | t.note_merged_events_low;
}

// One send_short_batch call; the telemetry deltas once `expected` events are
// counted (a controller counts once per core: every core receives it).
Counts SendBatch(const std::vector<SVMS_ShortEvent>& batch, uint64_t expected) {
    const SVMS_TelemetryV2 before = Telemetry();
    g_api.send_short_batch(g_session, batch.data(), static_cast<uint32_t>(batch.size()));
    Counts c;
    for (int tries = 0; tries < 400 && c.submitted < expected; ++tries) {
        Sleep(5);
        const SVMS_TelemetryV2 now = Telemetry();
        c.submitted = now.submitted_events - before.submitted_events;
        c.accepted = now.accepted_events - before.accepted_events;
    }
    return c;
}

// The sharded batch intake on the fast-producer thread: a mixed batch (notes
// on every channel, note-offs, controllers every core receives) arrives whole
// on each core, and with coalescing on, a batch of only loud note-ons is still
// taken whole, as each core's all-loud-notes path always did.
bool BatchesReachEveryShard() {
    if (Command(SVMS_COMMAND_SET_FAST_PRODUCER, 1u) != SVMS_RESULT_OK) {
        std::puts("FAIL: the fast producer command was refused");
        return false;
    }
    std::vector<SVMS_ShortEvent> mixed;
    uint64_t notes = 0u, controls = 0u;
    for (uint32_t i = 0u; i < 3u * 4096u + 17u; ++i) {
        const uint32_t channel = i % 16u, key = (i * 7u) % 128u;
        uint32_t msg;
        if (i % 41u == 0u) {
            msg = 0xB0u | channel | (7u << 8) | (100u << 16);
            ++controls;
        } else if (i & 1u) {
            msg = 0x90u | channel | (key << 8) | ((1u + i % 127u) << 16);
            ++notes;
        } else {
            msg = 0x80u | channel | (key << 8);
            ++notes;
        }
        mixed.push_back({0u, msg, 0u});
    }
    const uint64_t expected = notes + 2u * controls;  // two cores
    const Counts m = SendBatch(mixed, expected);
    if (m.submitted != expected || m.accepted != expected) {
        std::printf("FAIL: mixed batch submitted %llu accepted %llu, expected %llu\n",
                    (unsigned long long)m.submitted, (unsigned long long)m.accepted,
                    (unsigned long long)expected);
        return false;
    }

    if (Command(SVMS_COMMAND_SET_NOTE_ON_REEXCITE, 0u) != SVMS_RESULT_OK ||
        Command(SVMS_COMMAND_SET_NOTE_ON_COLLAPSE, 32u) != SVMS_RESULT_OK) {
        std::puts("FAIL: the coalescing commands were refused");
        return false;
    }
    std::vector<SVMS_ShortEvent> loud;
    for (uint32_t key = 40u; key < 72u; ++key)
        for (uint32_t hit = 0u; hit < 64u; ++hit)
            loud.push_back({0u, 0x90u | (key << 8) | (110u << 16), 0u});
    const Counts l = SendBatch(loud, loud.size());
    Sleep(30);  // let the 20 ms windows close before coalescing goes off
    const bool off = Command(SVMS_COMMAND_SET_NOTE_ON_COLLAPSE, 1u) == SVMS_RESULT_OK &&
                     Command(SVMS_COMMAND_SET_FAST_PRODUCER, 0u) == SVMS_RESULT_OK;
    if (l.submitted != loud.size() || l.accepted != loud.size()) {
        std::printf("FAIL: all-loud batch submitted %llu accepted %llu of %zu\n",
                    (unsigned long long)l.submitted, (unsigned long long)l.accepted,
                    loud.size());
        return false;
    }
    if (!off) {
        std::puts("FAIL: restoring coalescing and the fast producer was refused");
        return false;
    }
    return true;
}

// With note merging on, a batch folds copies of a note before it is queued.
// The census still counts every message, on the fast producer's path and on
// the shared one, and a caller cannot pass such a count in itself.
bool FoldedBatchesCountEveryNote() {
    if (Command(SVMS_COMMAND_SET_NOTE_MERGE, 1u) != SVMS_RESULT_OK) {
        std::puts("FAIL: the note merge command was refused");
        return false;
    }
    std::vector<SVMS_ShortEvent> chord;
    for (const uint32_t status : {0x90u, 0x80u})
        for (uint32_t i = 0u; i < 50000u; ++i)
            chord.push_back({0u, status | (i % 3u) | ((40u + i % 32u) << 8) | (100u << 16), 0u});
    bool ok = true;
    for (const uint64_t fast : {0u, 1u}) {
        ok = Command(SVMS_COMMAND_SET_FAST_PRODUCER, fast) == SVMS_RESULT_OK && ok;
        const uint64_t mergedBefore = Merged();
        const Counts c = SendBatch(chord, chord.size());
        // The merge counter is the first core's, which owns about half the keys.
        const uint64_t merged = Merged() - mergedBefore;
        if (c.submitted != chord.size() || c.accepted != chord.size() || merged < 20000u || merged >= 50000u) {
            std::printf("FAIL: chord submitted %llu accepted %llu merged %llu of %zu (fast %llu)\n",
                        (unsigned long long)c.submitted, (unsigned long long)c.accepted,
                        (unsigned long long)merged, chord.size(), (unsigned long long)fast);
            ok = false;
        }
    }
    chord[7].reserved = 5u;
    if (g_api.send_short_batch(g_session, chord.data(), static_cast<uint32_t>(chord.size())) !=
        SVMS_RESULT_INVALID_ARGUMENT) {
        std::puts("FAIL: a batch with a count in `reserved` was taken");
        ok = false;
    }
    return Command(SVMS_COMMAND_SET_FAST_PRODUCER, 0u) == SVMS_RESULT_OK &&
           Command(SVMS_COMMAND_SET_NOTE_MERGE, 0u) == SVMS_RESULT_OK && ok;
}

// A CC120 silences what plays when its time comes, not when it is sent: a
// player sends a little ahead, and the notes before it still have to sound.
// A note sent before the CC120 but due after it stays silent.
bool AllSoundOffWaitsForItsTime() {
    LARGE_INTEGER freq{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    const auto at = [&](double ms) { return static_cast<uint64_t>(now.QuadPart + (100.0 + ms) * freq.QuadPart / 1000.0); };
    bool ok = true;
    for (const uint32_t cc : {120u, 123u}) {
        QueryPerformanceCounter(&now);
        std::vector<SVMS_ShortEvent> chords, late;
        for (uint32_t i = 0u; i < 20u; ++i) {
            for (uint32_t key = 60u; key < 64u; ++key) chords.push_back({at(20.0 * i), 0x90u | (key << 8) | (100u << 16), 0u});
            chords.push_back({at(20.0 * i + 15.0), 0xB0u | (cc << 8), 0u});
        }
        for (uint32_t key = 60u; key < 64u; ++key) late.push_back({at(100.0), 0x90u | (key << 8) | (100u << 16), 0u});
        late.push_back({at(0.0), 0xB0u | (cc << 8), 0u});
        const auto dropped = [&](const std::vector<SVMS_ShortEvent>& batch) {
            const uint64_t before = Telemetry().fence_suppressed_note_ons;
            g_api.send_short_batch(g_session, batch.data(), static_cast<uint32_t>(batch.size()));
            Sleep(800);
            return Telemetry().fence_suppressed_note_ons - before;
        };
        // (The counters are the first core's, which owns about half the keys.)
        const uint64_t inTime = dropped(chords);
        QueryPerformanceCounter(&now);
        for (size_t i = 0u; i < late.size(); ++i) late[i].timestamp_qpc = at(i + 1u < late.size() ? 200.0 : 0.0);
        const uint64_t after = dropped(late);
        if (inTime != 0u || after == 0u) {
            std::printf("FAIL: CC%u dropped %llu notes that were due before it, and %llu sent before but due after it\n", cc,
                        (unsigned long long)inTime, (unsigned long long)after);
            ok = false;
        }
    }
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::puts("usage: svms_v3_shard_commands_tests <SVMSAPI.dll>");
        return 1;
    }
    char temp[MAX_PATH];
    GetTempPathA(MAX_PATH, temp);
    const std::string dir = std::string(temp) + "svms_shard_commands_test\\";
    CreateDirectoryA(dir.c_str(), nullptr);
    const std::string config = dir + "config.json";
    FILE* f = std::fopen(config.c_str(), "wb");
    if (!f) {
        std::puts("FAIL: could not write the test config");
        return 1;
    }
    std::fputs("{\"schema_version\": 1, \"synth\": {\"shards\": 2, \"core\": \"v4\"}}\n", f);
    std::fclose(f);
    SetEnvironmentVariableA("SVMS_TEST_LOCAL_CONFIG_PATH", config.c_str());
    SetEnvironmentVariableA("SVMS_TEST_CONFIG_PATH", config.c_str());
    SetEnvironmentVariableA("SVMS_TEST_FAKE_AUDIO", "1");

    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        std::puts("FAIL: could not load SVMSAPI.dll");
        return 1;
    }
    auto getInterface =
        reinterpret_cast<GetInterfaceProc>(GetProcAddress(dll, "SVMS_GetInterface"));
    if (!getInterface ||
        getInterface(SVMS_ABI_VERSION_1, sizeof(g_api), &g_api) != SVMS_RESULT_OK) {
        std::puts("FAIL: no SVMS interface");
        return 1;
    }
    SVMS_SessionConfig cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.struct_version = SVMS_STRUCT_VERSION_1;
    if (g_api.create_session(&cfg, &g_session) != SVMS_RESULT_OK) {
        std::puts("FAIL: the session did not start on the test output");
        return 1;
    }
    const bool ok = AllSoundOffWaitsForItsTime() && CoalescingReachesEveryShard() && BatchesReachEveryShard() && FoldedBatchesCountEveryNote();
    g_api.destroy_session(g_session);
    FreeLibrary(dll);
    if (!ok) return 1;
    std::puts("shard command tests passed");
    return 0;
}
