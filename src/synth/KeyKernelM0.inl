// Part of OfflineRenderer.cpp; included inside its anonymous namespace after
// NoteTableStream.inl. Not standalone.
//
// svms_v3_render --kk-m0 <midi> --census [frames]   (note-ons per second or per bucket, JSON array)
// svms_v3_render --kk-m0 <midi> [--start-seconds S] [--window-seconds W]
//                [--out-dir DIR] [--kk-budget-mb MB]
//
// Key-kernel measurement. One window of a MIDI is played three ways, every
// way getting the same notes (notes that began before the window are dropped
// everywhere):
//   kernel + real   notes play through key-kernel identities; a note a kernel
//                   cannot play exactly goes to a real-voice session for its
//                   whole life
//   mode off        every note on one session with the configured voice limit
//   reference       every note on a session with 524288 voices
// Prints one JSON line (counts, CPU time, per-block times, kernel memory and
// the error of kernel + real against the reference) and writes kk.wav and
// ref.wav (raw mixes) to the output folder. The engine config is the usual
// config file (--config or SVMS_TEST_LOCAL_CONFIG_PATH).
//
// Identities are the worst case: (drum, bank, program, key, velocity), no
// sharing across velocities. Kernels are rendered by voices at a neutral
// channel state (volume and expression 127, pan centre, no bend); channel
// volume, expression, pan and master volume become per-channel gains.

namespace kkm0 {

using svms::kk::RealReason;
constexpr uint32_t kBlock = 1024;
constexpr uint64_t kNone = ~0ull;
constexpr uint8_t kBudget = 100;   // route: over the kernel memory budget

struct Note {
    uint64_t start = 0;
    uint64_t end = kNone;        // note-off the sessions get (frame)
    uint64_t kernelEnd = kNone;  // release of the sound (after the pedal)
    uint64_t onSeq = 0, kernelEndSeq = 0;
    uint64_t identity = 0;
    uint32_t idIndex = 0;
    uint8_t ch = 0, key = 0, vel = 0;
    bool killed = false;         // ended by all-sound-off / reset: no note-off
    uint8_t route = 0;           // RealReason, or kBudget; 0 = kernel
};

struct Ev { uint64_t frame, seq; uint32_t msg; int64_t note; };  // note -1 = channel event

struct Collector {
    uint64_t s0 = 0, w = 0, seq = 0;
    std::vector<Note> notes;
    std::vector<Ev> events;
    std::deque<int64_t> fifo[16][128];     // -1: a note that began before the window
    std::vector<uint32_t> sustained[16];   // note-off arrived while the pedal was down
    bool pedal[16] = {};
    uint8_t msb[16] = {}, lsb[16] = {}, prog[16] = {}, rpnM[16], rpnL[16], coarse[16], mod[16] = {};
    uint16_t fine[16], bend[16];
    bool tuneDirty[16] = {};
    uint16_t masterFine = 8192;
    uint8_t masterTranspose = 64;
    std::vector<uint64_t> moves[16];       // frames where pitch or modulation changed
    svms::kk::ChannelGate gate;
    uint64_t rhythmPart = 0;

    Collector() {
        for (int c = 0; c < 16; ++c) { rpnM[c] = rpnL[c] = 127; coarse[c] = 64; fine[c] = 8192; bend[c] = 8192; }
    }
    bool TuneOff(uint8_t c) const {
        return tuneDirty[c] || fine[c] != 8192 || coarse[c] != 64 || masterFine != 8192 || masterTranspose != 64;
    }
    void Move(uint8_t c, uint64_t f) { if (moves[c].empty() || moves[c].back() != f) moves[c].push_back(f); }
    void EndSustained(uint8_t c, uint64_t f, uint64_t s) {
        for (uint32_t i : sustained[c]) { notes[i].kernelEnd = f; notes[i].kernelEndSeq = s; }
        sustained[c].clear();
    }
    // All-notes-off (kill = false) or all-sound-off / reset (kill = true).
    void EndChannel(uint8_t c, uint64_t f, uint64_t s, bool kill) {
        for (auto& q : fifo[c]) {
            for (int64_t i : q) {
                if (i < 0) continue;
                Note& n = notes[size_t(i)];
                n.end = n.kernelEnd = f; n.kernelEndSeq = s; n.killed = kill;
            }
            q.clear();
        }
        if (kill) for (uint32_t i : sustained[c]) notes[i].killed = true;
        EndSustained(c, f, s);
    }
    void Bend(uint8_t c, uint64_t f, uint16_t v) {
        if (v != bend[c]) Move(c, f);
        bend[c] = v;
        gate.PitchBend(f, c, v);
    }
    void Mod(uint8_t c, uint64_t f, uint8_t v) {
        if (v != mod[c]) Move(c, f);
        mod[c] = v;
        gate.ModWheel(f, c, v);
    }
    void Handle(uint64_t f, uint32_t msg, bool pre) {
        const uint64_t s = ++seq;
        if (svms::IsInternalEngineMessage(msg)) {
            if (msg == svms::kInternalResetMessage) {
                for (uint8_t c = 0; c < 16; ++c) {
                    EndChannel(c, f, s, true);
                    pedal[c] = false; msb[c] = lsb[c] = prog[c] = 0; rpnM[c] = rpnL[c] = 127;
                    if (fine[c] != 8192 || coarse[c] != 64 || tuneDirty[c]) Move(c, f);
                    fine[c] = 8192; coarse[c] = 64; tuneDirty[c] = false;
                    Bend(c, f, 8192); Mod(c, f, 0);
                }
                masterFine = 8192; masterTranspose = 64;
            } else if ((msg & 0xffffc000u) == svms::kInternalMasterFineTuneTag) {
                if ((msg & 0x3fffu) != masterFine) for (uint8_t c = 0; c < 16; ++c) Move(c, f);
                masterFine = uint16_t(msg & 0x3fffu);
            } else if ((msg & 0xffffff80u) == svms::kInternalMasterTransposeTag) {
                if ((msg & 0x7fu) != masterTranspose) for (uint8_t c = 0; c < 16; ++c) Move(c, f);
                masterTranspose = uint8_t(msg & 0x7fu);
            } else if ((msg & 0xff000000u) == svms::kInternalRhythmPartTag) {
                ++rhythmPart;
            }
            events.push_back({f, s, msg, -1});
            return;
        }
        const uint8_t type = uint8_t(msg) & 0xf0u, c = uint8_t(msg) & 15u;
        const uint8_t d1 = (msg >> 8) & 0x7fu, d2 = (msg >> 16) & 0x7fu;
        if (type == 0x90u && d2 != 0u) {
            if (pre) { fifo[c][d1].push_back(-1); return; }
            Note n;
            n.start = f; n.onSeq = s; n.ch = c; n.key = d1; n.vel = d2;
            n.identity = (uint64_t(c == 9u) << 40) | (uint64_t(msb[c]) << 32) | (uint64_t(lsb[c]) << 24) |
                         (uint64_t(prog[c]) << 16) | (uint64_t(d1) << 8) | d2;
            RealReason r = gate.Check(f, c);
            if ((r == RealReason::None || r == RealReason::Modulation) && TuneOff(c)) r = RealReason::Bend;
            n.route = uint8_t(r);
            fifo[c][d1].push_back(int64_t(notes.size()));
            events.push_back({f, s, msg, int64_t(notes.size())});
            notes.push_back(n);
            return;
        }
        if (type == 0x80u || type == 0x90u) {
            auto& q = fifo[c][d1];
            if (q.empty()) return;
            const int64_t i = q.front();
            q.pop_front();
            if (i < 0) return;
            Note& n = notes[size_t(i)];
            n.end = f;
            events.push_back({f, s, 0x80u | c | (uint32_t(d1) << 8), i});
            if (pedal[c]) sustained[c].push_back(uint32_t(i));
            else { n.kernelEnd = f; n.kernelEndSeq = s; }
            return;
        }
        if (type == 0xb0u) {
            const bool fineSel = rpnM[c] == 0u && rpnL[c] == 1u, coarseSel = rpnM[c] == 0u && rpnL[c] == 2u;
            switch (d1) {
            case 0: msb[c] = d2; break;
            case 32: lsb[c] = d2; break;
            case 1: Mod(c, f, d2); break;
            case 64:
                if (pedal[c] && d2 < 64u) EndSustained(c, f, s);
                pedal[c] = d2 >= 64u;
                break;
            case 101: rpnM[c] = d2; break;
            case 100: rpnL[c] = d2; break;
            case 6:
                if (fineSel) { const uint16_t v = uint16_t((d2 << 7) | (fine[c] & 0x7fu)); if (v != fine[c]) Move(c, f); fine[c] = v; }
                if (coarseSel) { if (d2 != coarse[c]) Move(c, f); coarse[c] = d2; }
                break;
            case 38:
                if (fineSel) { const uint16_t v = uint16_t((fine[c] & ~0x7fu) | d2); if (v != fine[c]) Move(c, f); fine[c] = v; }
                break;
            case 96: case 97:
                if (fineSel || coarseSel) { tuneDirty[c] = true; Move(c, f); }
                break;
            case 120: EndChannel(c, f, s, true); break;
            case 123: EndChannel(c, f, s, false); break;
            case 121:
                EndSustained(c, f, s); pedal[c] = false;
                Bend(c, f, 8192); Mod(c, f, 0);
                break;
            default: break;
            }
        } else if (type == 0xc0u) {
            prog[c] = d1;
        } else if (type == 0xe0u) {
            Bend(c, f, uint16_t(d1 | (d2 << 7)));
        }
        events.push_back({f, s, msg, -1});
    }
    // Window end: held notes get their note-off, pedals come up.
    void Finish() {
        for (uint8_t c = 0; c < 16; ++c)
            for (uint8_t k = 0; k < 128; ++k) {
                for (int64_t i : fifo[c][k]) {
                    if (i < 0) continue;
                    const uint64_t s = ++seq;
                    Note& n = notes[size_t(i)];
                    n.end = w;
                    events.push_back({w, s, 0x80u | c | (uint32_t(k) << 8), i});
                    if (pedal[c]) sustained[c].push_back(uint32_t(i));
                    else { n.kernelEnd = w; n.kernelEndSeq = s; }
                }
                fifo[c][k].clear();
            }
        for (uint8_t c = 0; c < 16; ++c) {
            if (!pedal[c]) continue;
            const uint64_t s = ++seq;
            events.push_back({w, s, 0xb0u | c | (64u << 8), -1});
            EndSustained(c, w, s);
            pedal[c] = false;
        }
    }
};

bool Sink(const svms::PackedMidiEvent& e, void* p) {
    auto& c = *static_cast<Collector*>(p);
    if (e.outputFrame >= c.s0 + c.w) return false;
    const bool pre = e.outputFrame < c.s0;
    c.Handle(pre ? 0u : e.outputFrame - c.s0, e.message, pre);
    return true;
}

struct Worker {
    std::unique_ptr<LegacyOfflineSession> s;
    uint64_t cursor = uint64_t(1) << 20;
    std::vector<float> l = std::vector<float>(kBlock), r = std::vector<float>(kBlock);
};

// One note of identity `id` at the neutral channel state; note-off at
// `noteOff` (kHeld = never), at most `frames` frames, stops once silent after
// the release. releaseCount: the longest counted release after the first block.
bool RenderIdentityNote(Worker& w, uint64_t id, uint32_t noteOff, uint32_t frames, bool extend,
                        svms::kk::StereoKernel& out, uint32_t* releaseCount = nullptr) {
    LegacyOfflineSession& S = *w.s;
    uint64_t& t = w.cursor;
    const uint32_t ch = ((id >> 40) & 1u) ? 9u : 0u, key = (id >> 8) & 0x7fu, vel = id & 0x7fu;
    auto cc = [&](uint32_t n, uint32_t v) { S.Dispatch(0xb0u | ch | (n << 8) | (v << 16), t); };
    S.SetUncountedRelease(extend);
    cc(121, 0); cc(0, (id >> 32) & 0x7fu); cc(32, (id >> 24) & 0x7fu);
    S.Dispatch(0xc0u | ch | (uint32_t((id >> 16) & 0x7fu) << 8), t);
    cc(7, 127); cc(11, 127); cc(10, 64);
    S.Dispatch(0xe0u | ch | (64u << 16), t);
    out.l.assign(frames, 0.0f);
    out.r.assign(frames, 0.0f);
    bool released = false;
    uint32_t done = 0;
    while (done < frames) {
        const uint32_t n = (std::min)(kBlock, frames - done);
        RealtimeEvent ev[2];
        size_t count = 0;
        if (done == 0u) ev[count++] = {t, 0u, 0x90u | ch | (key << 8) | (vel << 16), false};
        if (!released && noteOff != svms::kk::kHeld && noteOff < done + n) {
            ev[count++] = {t + (noteOff - done), 1u, 0x80u | ch | (key << 8), false};
            released = true;
        }
        S.RenderEvents(ev, count, out.l.data() + done, out.r.data() + done, n, t);
        if (done == 0u && releaseCount) *releaseCount = S.MaxReleaseCount();
        t += n;
        done += n;
        if (released && S.Active() == 0u && S.Tails() == 0u) break;
    }
    out.l.resize(done);
    out.r.resize(done);
    cc(120, 0); cc(121, 0);
    S.RenderEvents(nullptr, 0, w.l.data(), w.r.data(), kBlock, t);
    t += kBlock;
    S.SetUncountedRelease(false);
    return true;
}

struct BlockTimes {
    std::vector<double> us;
    double total = 0.0;
    void Add(double seconds) { us.push_back(seconds * 1e6); total += seconds; }
    double Pct(double p) const {
        if (us.empty()) return 0.0;
        std::vector<double> v = us;
        const size_t i = (std::min)(v.size() - 1u, size_t(p * double(v.size() - 1u) + 0.5));
        std::nth_element(v.begin(), v.begin() + i, v.end());
        return v[i];
    }
};

// Renders the timeline's channel events plus the notes `take` accepts, one
// timed 1024-frame block at a time, adding into L/R. Returns notes started.
template <class Take>
uint64_t RenderSession(LegacyOfflineSession& S, const Collector& col, uint64_t total, Take take,
                       std::vector<float>& L, std::vector<float>& R, BlockTimes& times) {
    using Clock = std::chrono::steady_clock;
    std::vector<RealtimeEvent> ev;
    std::vector<float> bl(kBlock), br(kBlock);
    size_t next = 0;
    uint64_t started = 0;
    for (uint64_t b = 0; b < total; b += kBlock) {
        const uint32_t n = uint32_t((std::min<uint64_t>)(kBlock, total - b));
        ev.clear();
        for (; next < col.events.size() && col.events[next].frame < b + n; ++next) {
            const Ev& e = col.events[next];
            if (e.note >= 0 && !take(size_t(e.note))) continue;
            if (e.note >= 0 && (e.msg & 0xf0u) == 0x90u) ++started;
            ev.push_back({e.frame, e.seq, e.msg, false});
        }
        const auto t0 = Clock::now();
        S.RenderEvents(ev.data(), ev.size(), bl.data(), br.data(), n, b);
        times.Add(std::chrono::duration<double>(Clock::now() - t0).count());
        for (uint32_t i = 0; i < n; ++i) { L[b + i] += bl[i]; R[b + i] += br[i]; }
    }
    return started;
}

template <class F>
void Parallel(uint32_t threads, size_t count, F&& f) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (uint32_t w = 0; w < threads; ++w)
        pool.emplace_back([&, w] {
            for (size_t i; (i = next.fetch_add(1)) < count;) f(w, i);
        });
    for (auto& t : pool) t.join();
}

double Db(double signal, double error) {
    if (!(error > 0.0)) return 999.0;
    if (!(signal > 0.0)) return -999.0;
    return 10.0 * std::log10(signal / error);
}

}  // namespace kkm0

int RunKeyKernelM0(int argc, wchar_t** argv, svms::Options o, const svms::EngineConfig& cfg) {
    using namespace svms;
    using namespace kkm0;
    using Clock = std::chrono::steady_clock;
    if (argc < 3) { std::fprintf(stderr, "usage: --kk-m0 <midi> [--start-seconds S] [--window-seconds W] [--out-dir DIR] [--kk-budget-mb MB]\n"); return 2; }
    o.midi = argv[2];
    if (o.soundfont.empty()) o.soundfont = ResolveV3SoundFontPath(cfg);
    double startSeconds = 0.0, windowSeconds = 15.0, budgetMb = 4096.0;
    std::wstring outDir = L".";
    for (int i = 3; i + 1 < argc; i += 2) {
        const std::wstring a = argv[i];
        if (a == L"--start-seconds") startSeconds = std::wcstod(argv[i + 1], nullptr);
        else if (a == L"--window-seconds") windowSeconds = std::wcstod(argv[i + 1], nullptr);
        else if (a == L"--out-dir") outDir = argv[i + 1];
        else if (a == L"--kk-budget-mb") budgetMb = std::wcstod(argv[i + 1], nullptr);
        else if (a == L"--config") {}
        else if (a == L"--census") break;
        else { std::fwprintf(stderr, L"unknown option %ls\n", argv[i]); return 2; }
    }
    const uint32_t rate = o.sampleRate;
    auto fail = [](const std::string& m) { std::fprintf(stderr, "error: %s\n", m.c_str()); return 1; };
    auto since = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
    std::string error;

    // --census [frames]: note-ons per second (or per bucket of `frames`) over
    // the whole song, for picking windows
    if (argc >= 4 && std::wstring(argv[3]) == L"--census") {
        const uint32_t bucket = argc >= 5 ? uint32_t(std::wcstoul(argv[4], nullptr, 10)) : rate;
        struct Count { uint32_t rate; std::vector<uint64_t> perSecond; } count{(std::max)(1u, bucket), {}};
        MappedMidiFile midi;
        if (!OpenMidiFile(midi, o.midi, error)) return fail(error);
        ParallelMidiDecoder decoder;
        std::atomic<bool> cancel{false};
        MidiStreamInfo info{};
        decoder.Decode(midi, rate, [](const PackedMidiEvent& e, void* p) {
            auto& c = *static_cast<Count*>(p);
            if ((e.message & 0xf0u) != 0x90u || ((e.message >> 16) & 0x7fu) == 0u || IsInternalEngineMessage(e.message)) return true;
            const size_t s = size_t(e.outputFrame / c.rate);
            if (s >= c.perSecond.size()) c.perSecond.resize(s + 1u, 0u);
            ++c.perSecond[s];
            return true;
        }, &count, &cancel, &info, error);
        std::printf("[");
        for (size_t s = 0; s < count.perSecond.size(); ++s) std::printf("%s%llu", s ? "," : "", (unsigned long long)count.perSecond[s]);
        std::printf("]\n");
        return 0;
    }

    // 1. the window's notes and channel events
    auto colPtr = std::make_unique<Collector>();
    Collector& col = *colPtr;
    col.s0 = uint64_t(startSeconds * rate);
    col.w = uint64_t(windowSeconds * rate);
    col.gate.SetRotation(o.phaseRotationMode != 0u);
    {
        const auto t0 = Clock::now();
        MappedMidiFile midi;
        if (!OpenMidiFile(midi, o.midi, error)) return fail(error);
        ParallelMidiDecoder decoder;
        std::atomic<bool> cancel{false};
        MidiStreamInfo info{};
        decoder.Decode(midi, rate, Sink, &col, &cancel, &info, error);
        col.Finish();
        std::fprintf(stderr, "[kk-m0] %zu notes, %zu events, %.2fs\n", col.notes.size(), col.events.size(), since(t0));
    }
    auto& notes = col.notes;
    const uint64_t total = col.w + 3ull * rate;

    // 2. identities
    std::unordered_map<uint64_t, uint32_t> idIndex;
    std::vector<uint64_t> idKey;
    std::vector<std::vector<uint32_t>> idNotes;   // notes the gate let through
    for (uint32_t i = 0; i < notes.size(); ++i) {
        auto it = idIndex.find(notes[i].identity);
        if (it == idIndex.end()) {
            it = idIndex.emplace(notes[i].identity, uint32_t(idKey.size())).first;
            idKey.push_back(notes[i].identity);
            idNotes.emplace_back();
        }
        notes[i].idIndex = it->second;
        if (notes[i].route == 0u) idNotes[it->second].push_back(i);
    }
    std::vector<uint32_t> build;
    for (uint32_t id = 0; id < idKey.size(); ++id) if (!idNotes[id].empty()) build.push_back(id);
    // The memory budget goes to the identities that play the most notes.
    std::stable_sort(build.begin(), build.end(),
                     [&](uint32_t x, uint32_t y) { return idNotes[x].size() > idNotes[y].size(); });

    // Every session first: Initialize sets the global retire floor.
    const uint32_t workers = (std::max)(1u, (std::min)({std::thread::hardware_concurrency(), 8u, uint32_t(build.size())}));
    Options so = o;
    so.renderThreads = 1u; so.shards = 1u; so.gpuApi = 0u;
    std::vector<Worker> pool(workers);
    {
        Options wo = so; wo.maxVoices = 64u;
        std::atomic<int> failed{0};
        Parallel(workers, workers, [&](uint32_t, size_t w) {
            std::string e;
            pool[w].s = std::make_unique<LegacyOfflineSession>();
            if (!pool[w].s->Initialize(wo, e)) ++failed; else pool[w].s->SetRawMix(true);
        });
        if (failed) return fail("cannot load the SoundFont");
    }
    auto realP = std::make_unique<LegacyOfflineSession>(), offP = std::make_unique<LegacyOfflineSession>(),
         refP = std::make_unique<LegacyOfflineSession>();
    LegacyOfflineSession &realS = *realP, &offS = *offP, &refS = *refP;
    {
        Options ro = so; ro.maxVoices = 524288u; ro.renderThreads = o.renderThreads;
        if (!realS.Initialize(so, error) || !offS.Initialize(so, error) || !refS.Initialize(ro, error)) return fail(error);
        realS.SetRawMix(true); offS.SetRawMix(true); refS.SetRawMix(true);
    }

    // 3. identities and everything their notes need, at an extended floor
    //    (rung kernels ring past their counted release)
    const auto tBuild = Clock::now();
    const float floorConfigured = g_voiceRetireThreshold.load();
    g_voiceRetireThreshold.store(1e-7f);
    std::vector<kk::KernelIdentity> idents(idKey.size());
    std::vector<uint32_t> idRelease(idKey.size(), 0u);
    std::atomic<size_t> bytes{0};
    std::mutex whyLock;
    std::map<std::string, uint32_t> whyCount;
    const size_t budget = size_t(budgetMb * 1048576.0);
    Parallel(workers, build.size(), [&](uint32_t w, size_t b) {
        const uint32_t id = build[b];
        auto route = [&](uint8_t r) { for (uint32_t i : idNotes[id]) notes[i].route = r; };
        if (bytes.load() > budget) { route(kBudget); return; }
        kk::StereoKernel probe;
        uint32_t R = 0;
        RenderIdentityNote(pool[w], idKey[id], kk::kHeld, kBlock, false, probe, &R);
        idRelease[id] = R;
        kk::IdentityParams p;
        p.releaseFrames = R;
        p.kernelTailFrames = R + R / 2u;
        p.releaseLag = 1;   // the engine releases from the gain of the frame before the note-off
        const uint64_t key = idKey[id];
        Worker* worker = &pool[w];
        kk::KernelIdentity& I = idents[id];
        std::string why;
        if (R == 0u || !kk::BuildKernelIdentity(
                [worker, key](uint32_t off, uint32_t frames, bool extend, kk::StereoKernel& out) {
                    return RenderIdentityNote(*worker, key, off, frames, extend, out);
                }, p, I, &why)) {
            route(uint8_t(RealReason::NotKernelable));
            I.render = nullptr;
            std::lock_guard<std::mutex> lock(whyLock);
            ++whyCount[R == 0u ? std::string("no counted release") : why];
            return;
        }
        for (uint32_t i : idNotes[id]) {
            Note& n = notes[i];
            const uint64_t L = (std::max<uint64_t>)(1u, n.kernelEnd - n.start);
            if (L >= I.lmax) { n.route = uint8_t(RealReason::HeldPastLmax); continue; }
            const uint64_t until = n.killed ? n.kernelEnd : n.kernelEnd + R;
            const auto& mv = col.moves[n.ch];
            const auto it = std::lower_bound(mv.begin(), mv.end(), n.start);
            if (it != mv.end() && *it < until) { n.route = uint8_t(RealReason::BendWhileHeld); continue; }
            if (!n.killed) I.Weight(I.RungFor(uint32_t(L)), uint32_t(L));
        }
        I.render = nullptr;
        bytes += I.Bytes();
    });
    g_voiceRetireThreshold.store(floorConfigured);
    for (const auto& w : whyCount) std::fprintf(stderr, "[kk-m0] not kernelable: %s x%u\n", w.first.c_str(), w.second);
    const double buildSeconds = since(tBuild);

    // 4. channel gains for the kernel path: mix scale over the neutral state's
    LegacyOfflineSession& tracker = *pool[0].s;
    float neutralL[16], neutralR[16];
    tracker.Dispatch(kInternalResetMessage, 0);
    for (uint32_t c = 0; c < 16; ++c) {
        for (uint32_t m : {0xb0u | c | (121u << 8), 0xb0u | c | (7u << 8) | (127u << 16),
                           0xb0u | c | (11u << 8) | (127u << 16), 0xb0u | c | (10u << 8) | (64u << 16)})
            tracker.Dispatch(m, 0);
        tracker.ChannelMixScale(uint8_t(c), neutralL[c], neutralR[c]);
    }
    tracker.Dispatch(kInternalResetMessage, 0);
    struct Op { uint64_t frame, seq; uint8_t kind, ch; uint32_t note; float gl, gr; };  // kind 0 gain, 1 kill, 2 on, 3 off
    std::vector<Op> ops;
    auto gainOp = [&](uint64_t f, uint64_t s, uint8_t c) {
        float l, r;
        tracker.ChannelMixScale(c, l, r);
        ops.push_back({f, s, 0, c, 0, neutralL[c] > 0.0f ? l / neutralL[c] : 0.0f, neutralR[c] > 0.0f ? r / neutralR[c] : 0.0f});
    };
    for (uint8_t c = 0; c < 16; ++c) gainOp(0, 0, c);
    for (const Ev& e : col.events) {
        if (e.note >= 0) continue;
        tracker.Dispatch(e.msg, e.frame);
        const uint8_t type = uint8_t(e.msg) & 0xf0u, c = uint8_t(e.msg) & 15u, d1 = (e.msg >> 8) & 0x7fu;
        if (e.msg == kInternalResetMessage) {
            for (uint8_t k = 0; k < 16; ++k) ops.push_back({e.frame, e.seq, 1, k, 0, 0, 0});
            for (uint8_t k = 0; k < 16; ++k) gainOp(e.frame, e.seq, k);
        } else if ((e.msg & 0xffffc000u) == kInternalMasterVolumeTag) {
            for (uint8_t k = 0; k < 16; ++k) gainOp(e.frame, e.seq, k);
        } else if (!IsInternalEngineMessage(e.msg) && type == 0xb0u) {
            if (d1 == 120u) ops.push_back({e.frame, e.seq, 1, c, 0, 0, 0});
            if (d1 == 7u || d1 == 10u || d1 == 11u || d1 == 121u) gainOp(e.frame, e.seq, c);
        }
    }
    uint64_t kernelNotes = 0, skippedKilled = 0;
    for (uint32_t i = 0; i < notes.size(); ++i) {
        const Note& n = notes[i];
        if (n.route != 0u) continue;
        ++kernelNotes;
        if (n.killed && n.kernelEnd == n.start) { ++skippedKilled; continue; }
        ops.push_back({n.start, n.onSeq, 2, n.ch, i, 0, 0});
        if (!n.killed) ops.push_back({n.kernelEnd, n.kernelEndSeq, 3, n.ch, i, 0, 0});
    }
    std::stable_sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) {
        if (a.frame != b.frame) return a.frame < b.frame;
        if (a.seq != b.seq) return a.seq < b.seq;
        return (a.kind >= 2) < (b.kind >= 2);   // channel ops before note ops of the same event
    });
    pool.clear();   // frees the identity sessions (and the tracker)

    // 5. kernel path, single-threaded, timed per block
    std::vector<float> kkL(total, 0.0f), kkR(total, 0.0f);
    BlockTimes kernelTimes;
    uint64_t lateRefusals = 0;
    kk::KernelStats kstats;
    {
        kk::KernelNoteEngine eng(256);
        std::vector<kk::KernelNoteHandle> handle(notes.size());
        size_t next = 0;
        for (uint64_t b = 0; b < total; b += kBlock) {
            const uint64_t blockEnd = (std::min<uint64_t>)(b + kBlock, total);
            const auto t0 = Clock::now();
            uint64_t a = b;
            while (a < blockEnd) {
                uint64_t cut = blockEnd;
                for (; next < ops.size() && ops[next].frame < cut; ++next) {
                    const Op& op = ops[next];
                    if (op.kind < 2u && op.frame > a) { cut = op.frame; break; }
                    switch (op.kind) {
                    case 0: eng.SetChannelGains(a, op.ch, op.gl, op.gr); break;
                    case 1: eng.KillChannel(a, op.ch); break;
                    case 2: handle[op.note] = eng.NoteOn(op.frame, op.ch, &idents[notes[op.note].idIndex], notes[op.note].idIndex, 1.0f); break;
                    default: if (!eng.NoteOff(op.frame, handle[op.note])) ++lateRefusals; break;
                    }
                }
                eng.Render(a, uint32_t(cut - a), kkL.data() + a, kkR.data() + a);
                a = cut;
            }
            kernelTimes.Add(std::chrono::duration<double>(Clock::now() - t0).count());
        }
        kstats = eng.Stats();
    }

    // 6. real voices, mode off, reference
    std::vector<float> realL(total, 0.0f), realR(total, 0.0f), offL(total, 0.0f), offR(total, 0.0f),
        refL(total, 0.0f), refR(total, 0.0f);
    BlockTimes realTimes, offTimes, refTimes;
    const uint64_t realNotes = RenderSession(realS, col, total, [&](size_t i) { return notes[i].route != 0u; }, realL, realR, realTimes);
    const uint64_t offNotes = RenderSession(offS, col, total, [](size_t) { return true; }, offL, offR, offTimes);
    const uint64_t refNotes = RenderSession(refS, col, total, [](size_t) { return true; }, refL, refR, refTimes);
    const uint32_t refSteals = refS.Steals();

    // 7. accuracy: (kernel + real) against the reference
    double sig = 0.0, err = 0.0;
    std::string perSecond;
    for (uint64_t s = 0; s < total; s += rate) {
        double ss = 0.0, ee = 0.0;
        for (uint64_t t = s; t < (std::min<uint64_t>)(s + rate, total); ++t) {
            kkL[t] += realL[t]; kkR[t] += realR[t];
            const double dl = double(kkL[t]) - refL[t], dr = double(kkR[t]) - refR[t];
            ss += double(refL[t]) * refL[t] + double(refR[t]) * refR[t];
            ee += dl * dl + dr * dr;
        }
        sig += ss; err += ee;
        char buf[32];
        if (ss > 0.0) std::snprintf(buf, sizeof buf, "%s%.1f", perSecond.empty() ? "" : ",", Db(ss, ee));
        else std::snprintf(buf, sizeof buf, "%snull", perSecond.empty() ? "" : ",");   // reference silent
        perSecond += buf;
    }
    {
        auto write = [&](const wchar_t* name, std::vector<float>& l, std::vector<float>& r) {
            WaveWriter wave;
            const std::wstring path = outDir + L"/" + name;
            if (!wave.Open(path.c_str(), rate, 0)) return false;
            for (uint64_t f = 0; f < total; f += 8192) {
                const uint32_t n = uint32_t((std::min<uint64_t>)(8192, total - f));
                if (!wave.Write(l.data() + f, r.data() + f, n)) return false;
            }
            wave.Close();
            return true;
        };
        if (!write(L"kk.wav", kkL, kkR) || !write(L"ref.wav", refL, refR)) return fail("cannot write the WAVs");
    }

    // 8. report
    uint64_t reasons[8] = {}, budgetNotes = 0;
    for (const Note& n : notes) {
        if (n.route == kBudget) ++budgetNotes;
        else if (n.route != 0u) ++reasons[n.route];
    }
    uint64_t kernelable = 0, rungs = 0, occupied = 0;
    double allRungs = 0.0;
    for (size_t id = 0; id < idents.size(); ++id) {
        const kk::KernelIdentity& I = idents[id];
        if (!I.kernelable) continue;
        ++kernelable;
        for (uint8_t built : I.rungBuilt) rungs += built;
        occupied += I.Bytes();
        // every rung up to lmax: rung j holds RungStart(j) + tail frames, stereo floats
        allRungs += double(I.held.l.size()) * 8.0;
        for (uint32_t j = 0; I.RungStart(j) < I.lmax; ++j)
            allRungs += (double(I.RungStart(j)) + I.params.kernelTailFrames) * 8.0;
    }
    // kernel_notes counts route 0 only; every other route is a real note.
    const uint64_t realTotal = realNotes, kernelRouted = kernelNotes;
    const bool equal = kernelRouted + realTotal == notes.size() && offNotes == notes.size() && refNotes == notes.size();
    std::printf("{\"window\":[%.3f,%.3f],\"notes\":%zu,\"kernel_notes\":%llu,"
                "\"real_notes\":{\"not_kernelable\":%llu,\"bend\":%llu,\"modulation\":%llu,\"rotation\":%llu,"
                "\"held_past_lmax\":%llu,\"bend_while_held\":%llu,\"budget\":%llu},"
                "\"note_counts\":{\"kernel_plus_real\":%llu,\"mode_off\":%llu,\"reference\":%llu,\"equal\":%s},"
                "\"identities\":%zu,\"identities_kernelable\":%llu,\"rungs_occupied\":%llu,"
                "\"kernel_bytes_occupied\":%llu,\"kernel_bytes_all_rungs\":%.0f,\"records_peak\":%llu,"
                "\"kernel_s\":{\"create\":%.3f,\"streams\":%.3f,\"heads\":%.3f},\"streams_peak\":%llu,\"macs\":%llu,\"injections\":%llu,\"late_refusals\":%llu,\"killed_at_start\":%llu,\"rhythm_part_events\":%llu,\"build_s\":%.2f,"
                "\"cpu_s\":{\"kernel\":%.4f,\"real_voices\":%.4f,\"mode_off\":%.4f,\"reference\":%.4f},"
                "\"block_us\":{\"kernel_p50\":%.1f,\"kernel_p99\":%.1f,\"real_p50\":%.1f,\"real_p99\":%.1f,\"off_p50\":%.1f,\"off_p99\":%.1f},"
                "\"accuracy_db\":%.2f,\"accuracy_db_per_second\":[%s],\"reference_steals\":%u%s}\n",
                startSeconds, windowSeconds, notes.size(), (unsigned long long)kernelRouted,
                (unsigned long long)reasons[1], (unsigned long long)reasons[2], (unsigned long long)reasons[3],
                (unsigned long long)reasons[4], (unsigned long long)reasons[5], (unsigned long long)reasons[6],
                (unsigned long long)budgetNotes,
                (unsigned long long)(kernelRouted + realTotal), (unsigned long long)offNotes, (unsigned long long)refNotes,
                equal ? "true" : "false",
                idKey.size(), (unsigned long long)kernelable, (unsigned long long)rungs,
                (unsigned long long)occupied, allRungs, (unsigned long long)kstats.recordsPeak,
                kstats.createSeconds, kstats.streamSeconds, kstats.headSeconds, (unsigned long long)kstats.streamsPeak,
                (unsigned long long)kstats.macs, (unsigned long long)kstats.injections, (unsigned long long)lateRefusals, (unsigned long long)skippedKilled, (unsigned long long)col.rhythmPart,
                buildSeconds, kernelTimes.total, realTimes.total, offTimes.total, refTimes.total,
                kernelTimes.Pct(0.5), kernelTimes.Pct(0.99), realTimes.Pct(0.5), realTimes.Pct(0.99),
                offTimes.Pct(0.5), offTimes.Pct(0.99), Db(sig, err), perSecond.c_str(), refSteals,
                refSteals ? ",\"accuracy_unreliable\":true" : "");
    return equal && lateRefusals == 0u ? 0 : 1;
}
