// Part of OfflineRenderer.cpp; included inside its anonymous namespace after
// NoteTableRender.inl. Not standalone.
//
// SPIKE: key-kernel renderer (--key-kernels).
//
// After its note-off a note is the sample continuing from its start times the
// release curve, and an exponential release splits into a per-note number
// times a curve every note of the same sound shares. So every note of one
// identity (program, channel, key, velocity, channel state) is
//   its exact head (the frames before its note-off), plus
//   c_L x K, where K is one released waveform of the identity
// and c_L depends only on the note's length. The heads are added directly,
// the tails are one FFT convolution per identity of an impulse train (c_L at
// each note's start) with K. No voices, no voice limit.
//
// SVMS_KK_REF=1 also renders every note the plain way (exact waveform copies)
// and prints how far the two are apart. SVMS_KK_RAW=1 skips reverb+limiter.

// HilbertPair.h (FFT helpers) arrives through StandaloneSynth.h.

constexpr uint32_t kKkFit = 256;         // frames after the note-off used to fit c_L
constexpr uint32_t kKkMaxHead = 48000;   // notes longer than 1 s render the plain way

struct KkWave { std::vector<float> l, r; };

// Renders one note of identity `key` (state id in its top word), note-off at
// `d` (kNtNone = held), at most `need` frames, stopping once silent after the
// release. Trailing silence is trimmed.
void KkRender(LegacyOfflineSession& S, uint64_t key, const NtState& st, uint32_t d,
              uint32_t need, KkWave& out, uint64_t& cursor, float* releaseDecay = nullptr) {
    constexpr uint32_t kBlock = 1024;
    std::vector<float> bl(kBlock), br(kBlock);
    const uint8_t prog = (key >> 24) & 0xff, ch = (key >> 16) & 0xff,
                  nk = (key >> 8) & 0xff, vel = key & 0xff;
    S.Dispatch(0xc0u | ch | (uint32_t(prog) << 8), cursor);
    for (uint32_t cc = 0; cc < 128; ++cc)
        if (st.cc[cc] >= 0)
            S.Dispatch(0xb0u | ch | (cc << 8) | (uint32_t(st.cc[cc]) << 16), cursor);
    S.Dispatch(0xe0u | ch | ((uint32_t(st.bend) & 0x7fu) << 8) |
               (((uint32_t(st.bend) >> 7) & 0x7fu) << 16), cursor);
    out.l.clear(); out.r.clear();
    out.l.reserve(need); out.r.reserve(need);
    bool released = false;
    RealtimeEvent ev[2];
    for (uint32_t done = 0; done < need; done += kBlock) {
        const uint32_t n = (std::min)(kBlock, need - done);
        size_t count = 0;
        if (done == 0u) ev[count++] = {cursor, 0u, 0x90u | ch | (uint32_t(nk) << 8) | (uint32_t(vel) << 16), false};
        if (!released && d != kNtNone && d >= done && d < done + n) {
            ev[count++] = {cursor + (d - done), 1u, 0x80u | ch | (uint32_t(nk) << 8), false};
            released = true;
        }
        S.RenderEvents(ev, count, bl.data(), br.data(), n, cursor);
        if (done == 0u && releaseDecay) *releaseDecay = S.FirstVoiceReleaseDecay();
        out.l.insert(out.l.end(), bl.begin(), bl.begin() + n);
        out.r.insert(out.r.end(), br.begin(), br.begin() + n);
        cursor += n;
        if (released && S.Active() == 0u && S.Tails() == 0u) break;
    }
    S.Dispatch(0xb0u | ch | (120u << 8), cursor);
    S.Dispatch(0xb0u | ch | (121u << 8), cursor);
    S.RenderEvents(nullptr, 0, bl.data(), br.data(), kBlock, cursor);
    cursor += kBlock;
    size_t len = out.l.size();
    while (len > 0u && out.l[len - 1u] == 0.0f && out.r[len - 1u] == 0.0f) --len;
    out.l.resize(len); out.r.resize(len);
    out.l.shrink_to_fit(); out.r.shrink_to_fit();   // the reserve above was `need` frames
}

// SVMS_KK_START=<seconds>: notes before it are dropped and every frame is
// shifted so the window starts at 0 (channel state is still followed).
struct KkWindow { NtCollect* collect; uint64_t start; bool noCc; };
bool KkSink(const PackedMidiEvent& e, void* p) {
    auto& w = *static_cast<KkWindow*>(p);
    // Speed test: controllers other than bank select, and pitch bend, are
    // dropped, so a note's identity is (program, channel, key, velocity).
    // Volume, expression and pan would be per-channel gains after the
    // convolution; bend would need a time-warped kernel. Neither is built.
    // (w.noCc is read once: getenv per event took a lock per event and was
    // most of the decode time.)
    if (w.noCc) {
        const uint8_t st = static_cast<uint8_t>(e.message);
        const uint8_t type = st & 0xf0u, d1 = (e.message >> 8) & 0x7fu;
        if (type == 0xe0u || (type == 0xb0u && d1 != 0u && d1 != 32u)) return true;
    }
    if (e.outputFrame < w.start) {
        const uint8_t type = static_cast<uint8_t>(e.message) & 0xf0u;
        if (type == 0x80u || type == 0x90u) return true;
        PackedMidiEvent c = e; c.outputFrame = 0; return NtSink(c, w.collect);
    }
    PackedMidiEvent c = e; c.outputFrame -= w.start;
    return NtSink(c, w.collect);
}

template <class F>
void KkParallel(uint32_t threads, size_t count, F&& f) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (uint32_t w = 0; w < threads; ++w)
        pool.emplace_back([&, w] {
            for (size_t i; (i = next.fetch_add(1)) < count;) f(w, i);
        });
    for (auto& t : pool) t.join();
}

int RunKeyKernels(const svms::Options& o, const svms::EngineConfig& cfg) {
    using namespace svms;
    using Clock = std::chrono::steady_clock;
    auto since = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
    const uint32_t threads = o.renderThreads ? o.renderThreads : (std::max)(1u, std::thread::hardware_concurrency());
    const bool wantRef = std::getenv("SVMS_KK_REF") != nullptr;
    const bool raw = std::getenv("SVMS_KK_RAW") != nullptr;
    const uint32_t maxLife = 4u * o.sampleRate;
    std::string error;
    const uint64_t startFrame = std::getenv("SVMS_KK_START")
        ? uint64_t(std::atof(std::getenv("SVMS_KK_START")) * o.sampleRate) : 0u;
    uint64_t maxFrames = uint64_t(o.maxSeconds) * o.sampleRate;
    if (o.maxSeconds == 0u) {
        MappedMidiFile m; uint64_t total = 0;
        if (!m.Open(o.midi.c_str(), error) || !ParallelMidiDecoder::MeasureDuration(m, o.sampleRate, total, error)) {
            std::fprintf(stderr, "error: %s\n", error.c_str()); return 1;
        }
        maxFrames = total > startFrame ? total - startFrame : 0u;
    }
    const auto tAll = Clock::now();
    std::vector<std::unique_ptr<LegacyOfflineSession>> sessions(threads);
    {
        Options wo = o; wo.maxVoices = 64u; wo.renderThreads = 1u; wo.shards = 1u;
        std::atomic<int> failed{0};
        KkParallel(threads, threads, [&](uint32_t, size_t w) {
            std::string e;
            sessions[w] = std::make_unique<LegacyOfflineSession>();
            if (!sessions[w]->Initialize(wo, e)) ++failed; else sessions[w]->SetRawMix(true);
        });
        if (failed) { std::fprintf(stderr, "error: cannot load the SoundFont\n"); return 1; }
    }

    // 1. note table
    auto t0 = Clock::now();
    NtCollect collect;
    collect.maxFrames = maxFrames;
    collect.maxNotes = NtNoteBudget();
    // Channel state is not part of the sound here (see KkSink), so every
    // channel but the drum channel shares its kernels. SVMS_KK_KEEPCH=1 keeps them apart.
    collect.foldChannels = !std::getenv("SVMS_KK_KEEPCH");
    std::vector<uint64_t> cursors(threads, uint64_t(1) << 20);
    {
        MappedMidiFile midi;
        if (!midi.Open(o.midi.c_str(), error)) { std::fprintf(stderr, "error: %s\n", error.c_str()); return 1; }
        std::fprintf(stderr, "[kk] open (%s): %.2fs\n", midi.Format(), since(t0));
        const auto tDecode = Clock::now();
        ParallelMidiDecoder decoder;
        std::atomic<bool> cancel{false};
        MidiStreamInfo info{};
        KkWindow window{&collect, startFrame, std::getenv("SVMS_KK_NOCC") != nullptr};
        decoder.Decode(midi, o.sampleRate, KkSink, &window, &cancel, &info, error);
        std::fprintf(stderr, "[kk] events: %.2fs\n", since(tDecode));
        if (collect.overflow) { std::fprintf(stderr, "error: notes do not fit in memory\n"); return 1; }
    }
    auto& notes = collect.notes;
    for (auto& n : notes) if (n.end == kNtNone) n.end = static_cast<uint32_t>(maxFrames);
    const size_t ids = collect.probeKeys.size();
    std::fprintf(stderr, "[kk] decode: %zu notes, %zu identities, %.2fs\n", notes.size(), ids, since(t0));

    // 1b. velocity families: a velocity that only changes a note's level plays
    //     the loudest velocity's waveform times a gain. Checked per identity
    //     with a short probe (attack, hold and release start) fitted as a
    //     scaled copy; only near-exact fits share (velocity filters, layers or
    //     envelope changes keep their own kernel). SVMS_KK_NOVELSHARE=1 skips it.
    std::vector<float> noteGain(notes.size(), 1.0f);
    if (!std::getenv("SVMS_KK_NOVELSHARE")) {
        t0 = Clock::now();
        constexpr uint32_t kProbeOff = 2048, kProbeLen = 4096;
        std::vector<KkWave> probe(ids);
        KkParallel(threads, ids, [&](uint32_t w, size_t id) {
            const uint64_t key = collect.probeKeys[id];
            KkRender(*sessions[w], key, collect.states[key >> 32], kProbeOff, kProbeLen, probe[id], cursors[w]);
        });
        std::unordered_map<uint64_t, uint32_t> loudest;  // identity without velocity -> id
        for (uint32_t id = 0; id < ids; ++id) {
            const uint64_t fam = collect.probeKeys[id] & ~uint64_t(0xff);
            auto it = loudest.find(fam);
            if (it == loudest.end()) loudest.emplace(fam, id);
            else if ((collect.probeKeys[id] & 0xff) > (collect.probeKeys[it->second] & 0xff)) it->second = id;
        }
        std::vector<uint32_t> alias(ids);
        std::vector<float> gain(ids, 1.0f);
        uint32_t shared = 0;
        for (uint32_t id = 0; id < ids; ++id) {
            const uint32_t ref = loudest[collect.probeKeys[id] & ~uint64_t(0xff)];
            alias[id] = id;
            if (ref == id) continue;
            const KkWave& p = probe[id];
            const KkWave& r = probe[ref];
            double pr = 0.0, rr = 0.0, pp = 0.0;
            const size_t n = (std::max)(p.l.size(), r.l.size());
            auto at = [](const std::vector<float>& v, size_t t) { return t < v.size() ? double(v[t]) : 0.0; };
            for (size_t t = 0; t < n; ++t) {
                const double a = at(p.l, t), b = at(r.l, t), c = at(p.r, t), d = at(r.r, t);
                pr += a * b + c * d; rr += b * b + d * d; pp += a * a + c * c;
            }
            if (rr <= 0.0 || pp <= 0.0) continue;
            const double g = pr / rr;
            double e = 0.0;
            for (size_t t = 0; t < n; ++t) {
                const double a = at(p.l, t) - g * at(r.l, t), c = at(p.r, t) - g * at(r.r, t);
                e += a * a + c * c;
            }
            if (e > 1e-10 * pp) continue;  // not a scaled copy within 100 dB
            alias[id] = ref; gain[id] = float(g); ++shared;
        }
        for (size_t i = 0; i < notes.size(); ++i) {
            noteGain[i] = gain[notes[i].base];
            notes[i].base = alias[notes[i].base];
        }
        std::fprintf(stderr, "[kk] velocity sharing: %u of %zu identities play a louder velocity's kernel, %.2fs\n",
                     shared, ids, since(t0));
    }

    // 2. lengths: per identity the shortest short note (the kernel's own length),
    //    and every distinct (identity, length)
    t0 = Clock::now();
    std::vector<uint32_t> d0(ids, kNtNone);
    std::unordered_map<uint64_t, uint32_t> shapeIndex;  // identity << 32 | length
    std::vector<uint64_t> shapes;
    std::vector<uint32_t> noteShape(notes.size());
    uint64_t longNotes = 0;
    for (size_t i = 0; i < notes.size(); ++i) {
        const NtNote& n = notes[i];
        const uint32_t len = (std::max)(1u, n.end - n.start);
        const bool isLong = len > kKkMaxHead;
        longNotes += isLong;
        if (!isLong) d0[n.base] = (std::min)(d0[n.base], len);
        const uint64_t k = (uint64_t(n.base) << 32) | (isLong ? (0x80000000u | (std::min)(len, 0x7fffffffu)) : len);
        auto it = shapeIndex.find(k);
        if (it == shapeIndex.end()) { it = shapeIndex.emplace(k, uint32_t(shapes.size())).first; shapes.push_back(k); }
        noteShape[i] = it->second;
    }
    std::fprintf(stderr, "[kk] %zu distinct (identity, length) shapes, %llu long notes, %.2fs\n",
                 shapes.size(), (unsigned long long)longNotes, since(t0));

    // 3. per identity: the held note (every head is its first frames) and the
    //    kernel (released at the identity's shortest length)
    t0 = Clock::now();
    std::vector<uint32_t> maxHead(ids, 0u);
    for (size_t i = 0; i < notes.size(); ++i) {
        const uint32_t code = uint32_t(shapes[noteShape[i]]);
        if (!(code & 0x80000000u)) maxHead[notes[i].base] = (std::max)(maxHead[notes[i].base], code);
    }
    std::vector<KkWave> kernel(ids), held(ids);
    std::vector<float> decay(ids, 1.0f);
    KkParallel(threads, ids, [&](uint32_t w, size_t id) {
        if (d0[id] == kNtNone) return;
        const uint64_t key = collect.probeKeys[id];
        KkRender(*sessions[w], key, collect.states[key >> 32], d0[id], maxLife, kernel[id], cursors[w]);
        KkRender(*sessions[w], key, collect.states[key >> 32], kNtNone, maxHead[id] + kKkFit, held[id], cursors[w], &decay[id]);
    });
    uint64_t kernelFrames = 0;
    for (const auto& k : kernel) kernelFrames += k.l.size();
    std::fprintf(stderr, "[kk] kernels + held notes: %.1f M kernel frames, %.2fs\n", kernelFrames * 1e-6, since(t0));

    // 4. tail weight per shape: just after its note-off a note is the held note
    //    times decay^(t - L), which is c_L x kernel. Long shapes render whole.
    t0 = Clock::now();
    std::vector<KkWave> head(shapes.size());
    std::vector<float> coef(shapes.size(), 0.0f), resid(shapes.size(), 0.0f);
    KkParallel(threads, shapes.size(), [&](uint32_t w, size_t s) {
        const uint32_t id = uint32_t(shapes[s] >> 32), code = uint32_t(shapes[s]);
        const uint32_t len = code & 0x7fffffffu;
        if (code & 0x80000000u) {
            const uint64_t key = collect.probeKeys[id];
            KkRender(*sessions[w], key, collect.states[key >> 32], len, len + maxLife, head[s], cursors[w]);
            return;
        }
        // Past the kernel's own note-off (t >= d0) held / kernel is exactly
        // the tail weight a note released at t would get, and it is smooth in
        // t. Fit held ~ c K + e (t - L) K around t = L; c is the weight at L.
        const KkWave& K = kernel[id];
        const KkWave& Hd = held[id];
        const uint32_t from = (std::max)(d0[id], len > kKkFit / 2u ? len - kKkFit / 2u : 0u);
        const uint32_t to = len + kKkFit / 2u;
        double saa = 0.0, sab = 0.0, sbb = 0.0, sha = 0.0, shb = 0.0, shh = 0.0;
        auto at = [](const std::vector<float>& v, uint32_t t) { return t < v.size() ? double(v[t]) : 0.0; };
        for (uint32_t t = from; t < to; ++t) {
            const double x = double(t) - double(len);
            for (int chn = 0; chn < 2; ++chn) {
                const double k = at(chn ? K.r : K.l, t), h = at(chn ? Hd.r : Hd.l, t);
                const double a = k, b = x * k;
                saa += a * a; sab += a * b; sbb += b * b; sha += h * a; shb += h * b; shh += h * h;
            }
        }
        const double det = saa * sbb - sab * sab;
        double c = 0.0, e = 0.0;
        if (det > 1e-30 * (saa * sbb + 1e-300)) { c = (sha * sbb - shb * sab) / det; e = (shb * saa - sha * sab) / det; }
        else if (saa > 0.0) c = sha / saa;
        const double err = shh - 2.0 * (c * sha + e * shb) + c * c * saa + 2.0 * c * e * sab + e * e * sbb;
        coef[s] = float(c);
        resid[s] = shh > 0.0 ? float(std::sqrt((std::max)(0.0, err) / shh)) : 0.0f;
        (void)decay;
    });
    {
        double worst = 0.0, sum = 0.0; uint64_t n = 0, bad = 0;
        for (size_t s = 0; s < shapes.size(); ++s) {
            if (uint32_t(shapes[s]) & 0x80000000u) continue;
            worst = (std::max)(worst, double(resid[s])); sum += resid[s]; ++n; bad += resid[s] > 1e-3f;
        }
        std::fprintf(stderr, "[kk] weights: %.2fs; tail fit residual mean %.2e worst %.2e, %llu of %llu shapes above 1e-3\n",
                     since(t0), n ? sum / n : 0.0, worst, (unsigned long long)bad, (unsigned long long)n);
    }

    // 5. mix: heads (and long notes) directly, tails by convolution
    const uint64_t outFrames = maxFrames + maxLife + 1024u;
    std::vector<std::vector<float>> bufL(threads), bufR(threads);
    for (uint32_t w = 0; w < threads; ++w) { bufL[w].assign(outFrames, 0.0f); bufR[w].assign(outFrames, 0.0f); }
    t0 = Clock::now();
    uint64_t directFrames = 0;
    {
        const size_t per = (notes.size() + threads - 1u) / threads;
        std::vector<uint64_t> frames(threads, 0);
        KkParallel(threads, threads, [&](uint32_t, size_t w) {
            float* L = bufL[w].data(); float* R = bufR[w].data();
            const size_t lo = w * per, hi = (std::min)(notes.size(), lo + per);
            for (size_t i = lo; i < hi; ++i) {
                const NtNote& n = notes[i];
                const uint32_t s = noteShape[i];
                const bool isLong = (uint32_t(shapes[s]) & 0x80000000u) != 0u;
                const KkWave& H = isLong ? head[s] : held[n.base];
                const size_t len = (std::min<size_t>)(isLong ? H.l.size() : (std::min<size_t>)(H.l.size(), uint32_t(shapes[s])),
                                                      outFrames - n.start);
                float* dl = L + n.start; float* dr = R + n.start;
                const float g = noteGain[i];
                if (isLong) {
                    for (size_t t = 0; t < len; ++t) { dl[t] += g * H.l[t]; dr[t] += g * H.r[t]; }
                } else {
                    const KkWave& K = kernel[n.base];
                    const float c = coef[s];
                    const size_t kl = (std::min)(len, K.l.size());
                    size_t t = 0;
                    for (; t < kl; ++t) { dl[t] += g * (H.l[t] - c * K.l[t]); dr[t] += g * (H.r[t] - c * K.r[t]); }
                    for (; t < len; ++t) { dl[t] += g * H.l[t]; dr[t] += g * H.r[t]; }
                }
                frames[w] += len;
            }
        });
        for (uint64_t f : frames) directFrames += f;
    }
    const double tHeads = since(t0);
    t0 = Clock::now();
    std::vector<std::vector<uint32_t>> byId(ids);
    for (uint32_t i = 0; i < notes.size(); ++i)
        if (!(uint32_t(shapes[noteShape[i]]) & 0x80000000u)) byId[notes[i].base].push_back(i);
    std::atomic<uint64_t> fftCount{0}, fftPoints{0};
    KkParallel(threads, ids, [&](uint32_t w, size_t id) {
        const KkWave& K = kernel[id];
        if (byId[id].empty() || K.l.empty()) return;
        const uint32_t B = (std::max)(1024u, svms::hilbert_detail::NextPow2(K.l.size()));
        const uint32_t N = 2u * B;
        const auto tw = svms::hilbert_detail::Twiddles(N);
        std::vector<double> hr(N, 0.0), hi(N, 0.0), xr(N), xi(N);
        for (size_t t = 0; t < K.l.size(); ++t) { hr[t] = K.l[t]; hi[t] = K.r[t]; }
        svms::hilbert_detail::Fft(hr.data(), hi.data(), N, false, *tw);
        float* L = bufL[w].data(); float* R = bufR[w].data();
        const auto& list = byId[id];
        size_t i = 0;
        uint64_t ffts = 1;
        while (i < list.size()) {
            const uint64_t block = notes[list[i]].start / B, base = block * B;
            std::fill(xr.begin(), xr.end(), 0.0); std::fill(xi.begin(), xi.end(), 0.0);
            for (; i < list.size() && notes[list[i]].start / B == block; ++i)
                xr[notes[list[i]].start - base] += coef[noteShape[list[i]]] * noteGain[list[i]];
            svms::hilbert_detail::Fft(xr.data(), xi.data(), N, false, *tw);
            for (uint32_t k = 0; k < N; ++k) {
                const double a = xr[k], b = xi[k];
                xr[k] = a * hr[k] - b * hi[k];
                xi[k] = a * hi[k] + b * hr[k];
            }
            svms::hilbert_detail::Fft(xr.data(), xi.data(), N, true, *tw);
            const double scale = 1.0 / N;
            const uint64_t stop = (std::min<uint64_t>)(N, outFrames - base);
            for (uint64_t t = 0; t < stop; ++t) {
                L[base + t] += float(xr[t] * scale);
                R[base + t] += float(xi[t] * scale);
            }
            ffts += 2;
        }
        fftCount += ffts; fftPoints += ffts * N;
    });
    const double tConv = since(t0);
    std::vector<float> L(outFrames, 0.0f), R(outFrames, 0.0f);
    for (uint32_t w = 0; w < threads; ++w)
        for (uint64_t t = 0; t < outFrames; ++t) { L[t] += bufL[w][t]; R[t] += bufR[w][t]; }
    std::fprintf(stderr, "[kk] mix: heads %.2fs (%.1f M frames), convolution %.2fs (%llu FFTs, %.1f G points)\n",
                 tHeads, directFrames * 1e-6, tConv, (unsigned long long)fftCount.load(), fftPoints.load() * 1e-9);
    std::fprintf(stderr, "[kk] total %.2fs\n", since(tAll));

    // 6. optional reference: every note as a plain copy of its exact waveform
    if (wantRef) {
        t0 = Clock::now();
        std::vector<KkWave> full(shapes.size());
        KkParallel(threads, shapes.size(), [&](uint32_t w, size_t s) {
            const uint32_t id = uint32_t(shapes[s] >> 32), len = uint32_t(shapes[s]) & 0x7fffffffu;
            const uint64_t key = collect.probeKeys[id];
            KkRender(*sessions[w], key, collect.states[key >> 32], len, len + maxLife, full[s], cursors[w]);
        });
        std::vector<float> rl(outFrames, 0.0f), rr(outFrames, 0.0f);
        uint64_t refFrames = 0;
        for (size_t i = 0; i < notes.size(); ++i) {
            const KkWave& W = full[noteShape[i]];
            const size_t len = (std::min<size_t>)(W.l.size(), outFrames - notes[i].start);
            float* dl = rl.data() + notes[i].start; float* dr = rr.data() + notes[i].start;
            const float g = noteGain[i];
            for (size_t t = 0; t < len; ++t) { dl[t] += g * W.l[t]; dr[t] += g * W.r[t]; }
            refFrames += len;
        }
        double ref2 = 0.0, diff2 = 0.0, peak = 0.0, peakDiff = 0.0;
        for (uint64_t t = 0; t < outFrames; ++t) {
            const double dl = double(L[t]) - rl[t], dr = double(R[t]) - rr[t];
            ref2 += double(rl[t]) * rl[t] + double(rr[t]) * rr[t];
            diff2 += dl * dl + dr * dr;
            peak = (std::max)(peak, (std::max)(std::fabs(double(rl[t])), std::fabs(double(rr[t]))));
            peakDiff = (std::max)(peakDiff, (std::max)(std::fabs(dl), std::fabs(dr)));
        }
        std::fprintf(stderr, "[kk] reference: %.1f M voice-frames, %.2fs; difference %.1f dB below the signal (rms), peak diff %.2e of peak %.3f\n",
                     refFrames * 1e-6, since(t0), ref2 > 0.0 && diff2 > 0.0 ? 10.0 * std::log10(ref2 / diff2) : 999.0, peakDiff, peak);
        std::wstring refOut = o.output;
        const size_t dot = refOut.rfind(L'.');
        refOut = (dot == std::wstring::npos ? refOut : refOut.substr(0, dot)) + L"_ref.wav";
        auto postPtr = std::make_unique<LegacyOfflineSession>(); LegacyOfflineSession& post = *postPtr;
        Options po = o; po.maxVoices = 8u; po.renderThreads = 1u; po.shards = 1u;
        WaveWriter wave;
        if (post.Initialize(po, error) && wave.Open(refOut.c_str(), o.sampleRate, 0)) {
            for (uint64_t f = 0; f < outFrames; f += 8192) {
                const uint32_t n = uint32_t((std::min<uint64_t>)(8192, outFrames - f));
                if (!raw) post.PostProcess(rl.data() + f, rr.data() + f, n);
                wave.Write(rl.data() + f, rr.data() + f, n);
            }
            wave.Close();
        }
    }

    // 7. reverb + limiter, then the WAV
    auto postPtr = std::make_unique<LegacyOfflineSession>(); LegacyOfflineSession& post = *postPtr;
    {
        Options po = o; po.maxVoices = 8u; po.renderThreads = 1u; po.shards = 1u;
        if (!post.Initialize(po, error)) { std::fprintf(stderr, "error: %s\n", error.c_str()); return 1; }
    }
    WaveWriter wave;
    if (!wave.Open(o.output.c_str(), o.sampleRate, 0)) { std::fprintf(stderr, "error: cannot open output\n"); return 1; }
    for (uint64_t f = 0; f < outFrames; f += 8192) {
        const uint32_t n = uint32_t((std::min<uint64_t>)(8192, outFrames - f));
        if (!raw) post.PostProcess(L.data() + f, R.data() + f, n);
        if (!wave.Write(L.data() + f, R.data() + f, n)) return 1;
    }
    wave.Close();
    (void)cfg;
    return 0;
}
