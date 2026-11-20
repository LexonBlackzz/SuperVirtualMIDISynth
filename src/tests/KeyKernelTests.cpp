// Key-kernel module tests: FFT, partitioned convolver, identities, note engine.
//   svms_v3_key_kernels_tests
#include "kernels/KernelConvolver.h"
#include "kernels/KernelIdentity.h"
#include "kernels/KernelNotes.h"
#include "kernels/RealFft.h"

#include <algorithm>
#include <string>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

std::vector<float> Noise(size_t n, uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<float> v(n);
    for (float& x : v) x = d(rng);
    return v;
}

void TestRealFftMatchesDft() {
    for (uint32_t n : {16u, 256u, 2048u}) {
        const std::vector<float> x = Noise(n, 1234u);
        svms::kk::RealFft fft(n);
        CHECK(fft.Size() == n);
        std::vector<std::complex<float>> out(n / 2u + 1u);
        fft.Forward(x.data(), out.data());
        std::vector<std::complex<double>> ref(n / 2u + 1u);
        double peak = 0.0;
        for (uint32_t k = 0; k <= n / 2u; ++k) {
            std::complex<double> s = 0.0;
            for (uint32_t t = 0; t < n; ++t) {
                const double a = -2.0 * 3.14159265358979323846 * double(k) * double(t) / double(n);
                s += double(x[t]) * std::complex<double>(std::cos(a), std::sin(a));
            }
            ref[k] = s;
            peak = (std::max)(peak, std::abs(s));
        }
        double worst = 0.0;
        for (uint32_t k = 0; k <= n / 2u; ++k)
            worst = (std::max)(worst, std::abs(std::complex<double>(out[k]) - ref[k]));
        if (!(worst <= 1e-4 * peak)) std::printf("  n=%u worst=%g peak=%g\n", n, worst, peak);
        CHECK(worst <= 1e-4 * peak);
    }
}

void TestRealFftRoundTrip() {
    for (uint32_t n : {16u, 1024u, 8192u}) {
        const std::vector<float> x = Noise(n, 99u + n);
        svms::kk::RealFft fft(n);
        std::vector<std::complex<float>> spec(n / 2u + 1u);
        std::vector<float> back(n);
        fft.Forward(x.data(), spec.data());
        fft.Inverse(spec.data(), back.data());
        float peak = 0.0f, worst = 0.0f;
        for (uint32_t t = 0; t < n; ++t) {
            peak = (std::max)(peak, std::fabs(x[t]));
            worst = (std::max)(worst, std::fabs(back[t] - x[t]));
        }
        if (!(worst <= 1e-6f * peak)) std::printf("  n=%u worst=%g\n", n, worst);
        CHECK(worst <= 1e-6f * peak);
    }
}

// ── Convolver ──────────────────────────────────────────────────────────────

struct Impulse { uint64_t at; float wl, wr; };

svms::kk::StereoKernel DecayingKernel(size_t taps, size_t leadingZeros = 0) {
    svms::kk::StereoKernel k;
    const std::vector<float> nl = Noise(taps, 7u), nr = Noise(taps, 8u);
    k.l.assign(taps, 0.0f);
    k.r.assign(taps, 0.0f);
    for (size_t t = leadingZeros; t < taps; ++t) {
        const float e = std::exp(-float(t - leadingZeros) / 1500.0f);
        k.l[t] = nl[t] * e;
        k.r[t] = nr[t] * e;
    }
    return k;
}

// Direct stereo convolution in double over [0, frames).
void DirectConvolve(const svms::kk::StereoKernel& k, const std::vector<Impulse>& in,
                    size_t frames, std::vector<double>& l, std::vector<double>& r) {
    l.assign(frames, 0.0);
    r.assign(frames, 0.0);
    for (const Impulse& i : in)
        for (size_t t = 0; t < k.l.size() && i.at + t < frames; ++t) {
            l[i.at + t] += double(i.wl) * k.l[t];
            r[i.at + t] += double(i.wr) * k.r[t];
        }
}

// Renders [from, to) in chunk sizes cycling through `chunks`.
void RenderChunks(svms::kk::KernelConvolver& c, uint64_t from, uint64_t to,
                  std::vector<float>& l, std::vector<float>& r) {
    static const uint32_t chunks[] = {441u, 1024u, 7u, 256u, 1000u};
    if (l.size() < to) { l.resize(to, 0.0f); r.resize(to, 0.0f); }
    size_t i = 0;
    for (uint64_t at = from; at < to; ++i) {
        const uint32_t n = uint32_t((std::min<uint64_t>)(chunks[i % 5u], to - at));
        c.Render(at, n, l.data() + at, r.data() + at);
        at += n;
    }
}

// Largest |a - b| over [from, to) on both sides, and the reference peak.
void Compare(const std::vector<float>& l, const std::vector<float>& r,
             const std::vector<double>& rl, const std::vector<double>& rr,
             size_t from, size_t to, double& worst, double& peak) {
    worst = 0.0;
    peak = 0.0;
    for (size_t t = from; t < to; ++t) {
        worst = (std::max)(worst, (std::max)(std::fabs(l[t] - rl[t]), std::fabs(r[t] - rr[t])));
        peak = (std::max)(peak, (std::max)(std::fabs(rl[t]), std::fabs(rr[t])));
    }
}

std::vector<Impulse> RandomImpulses(size_t count, uint64_t span, uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<uint64_t> at(0, span - 1u);
    std::uniform_real_distribution<float> w(-1.0f, 1.0f);
    std::vector<Impulse> v(count);
    for (Impulse& i : v) { i.at = at(rng); i.wl = w(rng); i.wr = w(rng); }
    return v;
}

void TestConvolverMatchesDirect() {
    const svms::kk::StereoKernel k = DecayingKernel(5000);
    svms::kk::KernelConvolver c(k, 256u);
    const std::vector<Impulse> in = RandomImpulses(200, 40000, 42u);
    for (const Impulse& i : in) c.AddImpulse(i.at, i.wl, i.wr);
    std::vector<float> l, r;
    RenderChunks(c, 0, 50000, l, r);
    std::vector<double> rl, rr;
    DirectConvolve(k, in, 50000, rl, rr);
    double worst, peak;
    Compare(l, r, rl, rr, 0, 50000, worst, peak);
    if (!(worst <= 1e-5 * peak)) std::printf("  worst=%g peak=%g\n", worst, peak);
    CHECK(worst <= 1e-5 * peak);
}

void TestConvolverRetroInjection() {
    const svms::kk::StereoKernel k = DecayingKernel(5000);
    svms::kk::KernelConvolver c(k, 256u);
    const uint64_t b = 20000;
    std::vector<float> l, r;
    RenderChunks(c, 0, b, l, r);
    std::vector<Impulse> in;
    for (uint64_t back : {1u, 3000u, 4900u, 12000u}) in.push_back({b - back, 0.7f, -0.4f});
    for (const Impulse& i : in) c.AddImpulse(i.at, i.wl, i.wr);
    RenderChunks(c, b, 40000, l, r);
    std::vector<double> rl, rr;
    DirectConvolve(k, in, 40000, rl, rr);
    double worst, peak;
    Compare(l, r, rl, rr, b, 40000, worst, peak);
    if (!(worst <= 1e-5 * peak)) std::printf("  worst=%g peak=%g\n", worst, peak);
    CHECK(peak > 0.0);
    CHECK(worst <= 1e-5 * peak);
    bool silentBefore = true;
    for (uint64_t t = 0; t < b; ++t) silentBefore = silentBefore && l[t] == 0.0f && r[t] == 0.0f;
    CHECK(silentBefore);
}

void TestConvolverCancelAtBarrier() {
    const svms::kk::StereoKernel k = DecayingKernel(5000);
    svms::kk::KernelConvolver c(k, 256u);
    const Impulse a{1000, 0.8f, 0.5f}, b{3000, -0.6f, 0.9f};
    c.AddImpulse(a.at, a.wl, a.wr);
    c.AddImpulse(b.at, b.wl, b.wr);
    const uint64_t f = 4100;
    std::vector<float> l, r;
    RenderChunks(c, 0, f, l, r);
    c.AddImpulse(a.at, -a.wl, -a.wr);
    RenderChunks(c, f, 12000, l, r);
    std::vector<double> bl, br, ol, orr;
    DirectConvolve(k, {a, b}, 12000, bl, br);
    DirectConvolve(k, {b}, 12000, ol, orr);
    double worst, peak;
    Compare(l, r, bl, br, 0, f, worst, peak);
    CHECK(worst <= 1e-5 * peak);
    Compare(l, r, ol, orr, f, 12000, worst, peak);
    if (!(worst <= 1e-5 * peak)) std::printf("  after barrier worst=%g peak=%g\n", worst, peak);
    CHECK(worst <= 1e-5 * peak);
}

void TestConvolverSkipsEmpty() {
    {
        svms::kk::KernelConvolver c(DecayingKernel(5000), 256u);
        std::vector<float> l, r;
        RenderChunks(c, 0, 100000, l, r);
        CHECK(c.MacCount() == 0u);
    }
    // 4096 leading zero taps + 2048 live taps: 8 live kernel partitions of 256.
    svms::kk::KernelConvolver c(DecayingKernel(4096 + 2048, 4096), 256u);
    c.AddImpulse(100, 1.0f, 1.0f);
    std::vector<float> l, r;
    RenderChunks(c, 0, 20000, l, r);
    const uint64_t rendered = (20000 + 255) / 256;
    // Both trains carry the impulse, so the bound is per train times two.
    const uint64_t bound = 2u * (2048u / 256u + 1u) * (256u + 1u) * rendered;
    if (!(c.MacCount() <= bound)) std::printf("  macs=%llu bound=%llu\n", (unsigned long long)c.MacCount(), (unsigned long long)bound);
    CHECK(c.MacCount() > 0u);
    CHECK(c.MacCount() <= bound);
}

void TestConvolverIdle() {
    svms::kk::KernelConvolver c(DecayingKernel(5000), 256u);
    c.AddImpulse(0, 1.0f, 1.0f);
    std::vector<float> l, r;
    RenderChunks(c, 0, 4000, l, r);
    CHECK(!c.Idle());
    RenderChunks(c, 4000, 5000 + 2 * 256 + 1, l, r);
    CHECK(c.Idle());
}

// A stream created late in a song: its first render starts far from frame 0,
// impulses land before that frame, before and after the first render.
void TestConvolverStartsLate() {
    const svms::kk::StereoKernel k = DecayingKernel(5000);
    svms::kk::KernelConvolver c(k, 256u);
    const uint64_t b = 2000000;
    const Impulse a{b - 3000, 0.7f, -0.4f}, late{b + 200 - 4500, -0.5f, 0.6f};
    c.AddImpulse(a.at, a.wl, a.wr);
    std::vector<float> l, r;
    RenderChunks(c, b, b + 200, l, r);
    c.AddImpulse(late.at, late.wl, late.wr);
    RenderChunks(c, b + 200, b + 12000, l, r);
    std::vector<double> rl, rr;
    DirectConvolve(k, {a, late}, b + 12000, rl, rr);
    std::vector<double> ol, orr;
    DirectConvolve(k, {a}, b + 200, ol, orr);
    double worst, peak;
    Compare(l, r, ol, orr, b, b + 200, worst, peak);
    CHECK(peak > 0.0 && worst <= 1e-5 * peak);
    Compare(l, r, rl, rr, b + 200, b + 12000, worst, peak);
    if (!(worst <= 1e-5 * peak)) std::printf("  worst=%g peak=%g\n", worst, peak);
    CHECK(worst <= 1e-5 * peak);
}

// ── Identities ─────────────────────────────────────────────────────────────

// A synthetic voice shaped like the engine's: a non-periodic sample, linear
// attack, exponential decay to a sustain level, exponential release from the
// gain the note has at its note-off frame, cut at its counted end.
struct SynthVoice {
    uint32_t seed = 1, release = 4800;
    bool releaseFilter = false;   // filter whose cutoff drops at the note-off
    bool silent = false, nan = false;
    bool lag = false;             // engine-style: the release starts from the gain one frame before the note-off
    float Sample(uint32_t t) const {
        double s = 0.0;
        for (int i = 1; i <= 3; ++i) {
            const double f = 110.0 * i * (1.0 + 0.013 * double(seed + uint32_t(i)));
            const double a = (1.0 / i) * (1.0 + 0.3 * std::sin(2.0 * 3.14159265358979 * t / (37000.0 * i)));
            s += a * std::sin(2.0 * 3.14159265358979 * f * t / 48000.0 + seed * i);
        }
        return float(s);
    }
    bool Render(uint32_t noteOff, uint32_t frames, bool extend, svms::kk::StereoKernel& out) const {
        out.l.assign(frames, 0.0f);
        out.r.assign(frames, 0.0f);
        if (silent) return true;
        const float decayStep = std::exp(-5.0f / 2000.0f), rel = std::exp(-9.226f / float(release));
        const uint32_t off = noteOff == svms::kk::kHeld ? svms::kk::kHeld : (std::max)(1u, noteOff);
        float held = 0.0f, gain = 0.0f, zl = 0.0f, zr = 0.0f;
        for (uint32_t t = 0; t < frames; ++t) {
            held = t < 200u ? float(t + 1u) / 200.0f : 0.6f + (held - 0.6f) * decayStep;
            if (t < off) gain = held;
            else if (t == off) gain = lag ? gain * rel : held;
            else gain *= rel;
            if (off != svms::kk::kHeld && !extend && t >= off + release) break;
            float l = Sample(t) * gain, r = Sample(t + 17u) * gain * 0.8f;
            if (releaseFilter) {
                const float a = (off != svms::kk::kHeld && t >= off) ? 0.8f : 0.2f;
                zl = a * zl + (1.0f - a) * l; zr = a * zr + (1.0f - a) * r;
                l = zl; r = zr;
            }
            out.l[t] = l;
            out.r[t] = r;
        }
        if (nan && frames > 100u) out.l[100] = std::nanf("");
        return true;
    }
    svms::kk::NoteRenderFn Fn() const {
        const SynthVoice v = *this;
        return [v](uint32_t off, uint32_t frames, bool extend, svms::kk::StereoKernel& out) {
            return v.Render(off, frames, extend, out);
        };
    }
};

svms::kk::IdentityParams TestParams() {
    svms::kk::IdentityParams p;
    p.lmax = 12000;
    p.releaseFrames = 4800;
    p.kernelTailFrames = 4800 + 2400;
    return p;
}

double Energy(const std::vector<float>& l, const std::vector<float>& r, size_t from, size_t to) {
    double e = 0.0;
    for (size_t t = from; t < to && t < l.size(); ++t) e += double(l[t]) * l[t] + double(r[t]) * r[t];
    return e;
}

void CheckReconstructs(const SynthVoice& v, const svms::kk::IdentityParams& p) {
    svms::kk::KernelIdentity id;
    std::string why;
    CHECK(svms::kk::BuildKernelIdentity(v.Fn(), p, id, &why));
    CHECK(id.kernelable);
    const uint32_t R = 4800;
    // 190..210 straddle the attack-to-decay corner at frame 200.
    for (uint32_t L : {1u, 37u, 190u, 196u, 199u, 200u, 201u, 204u, 210u, 480u, 1600u, 4799u, 9000u, 11999u}) {
        svms::kk::StereoKernel note;
        v.Render(L, L + R, false, note);
        const uint32_t j = id.RungFor(L);
        const svms::kk::StereoKernel& K = id.Rung(j);
        const float c = id.Weight(j, L);
        double err = 0.0, extra = 0.0;
        for (uint32_t t = 0; t < L + R; ++t) {
            const float rl = t < L ? id.held.l[t] : c * (t < K.l.size() ? K.l[t] : 0.0f);
            const float rr = t < L ? id.held.r[t] : c * (t < K.r.size() ? K.r[t] : 0.0f);
            err += double(rl - note.l[t]) * (rl - note.l[t]) + double(rr - note.r[t]) * (rr - note.r[t]);
        }
        for (size_t t = L + R; t < K.l.size(); ++t)
            extra += double(c * K.l[t]) * (c * K.l[t]) + double(c * K.r[t]) * (c * K.r[t]);
        const double e = Energy(note.l, note.r, 0, L + R);
        if (!(err <= 1e-8 * e)) std::printf("  L=%u err/e=%g\n", L, err / e);
        CHECK(err <= 1e-8 * e);
        if (!(extra <= std::pow(10.0, -7.5) * e)) std::printf("  L=%u extra/e=%g\n", L, extra / e);
        CHECK(extra <= std::pow(10.0, -7.5) * e);
    }
}

void TestIdentityReconstructsNotes() { CheckReconstructs(SynthVoice(), TestParams()); }

// The engine releases from the gain of the frame before the note-off.
void TestIdentityReleaseLag() {
    SynthVoice v;
    v.lag = true;
    svms::kk::IdentityParams p = TestParams();
    p.releaseLag = 1;
    CheckReconstructs(v, p);
}

void TestIdentityRungConditioning() {
    svms::kk::KernelIdentity id;
    CHECK(svms::kk::BuildKernelIdentity(SynthVoice().Fn(), TestParams(), id, nullptr));
    float heldPeak = 0.0f;
    for (size_t t = 0; t < id.held.l.size(); ++t)
        heldPeak = (std::max)(heldPeak, (std::max)(std::fabs(id.held.l[t]), std::fabs(id.held.r[t])));
    for (uint32_t L = 1; L < 12000u; L += 97u) {
        const uint32_t j = id.RungFor(L);
        const float c = id.Weight(j, L);
        CHECK(std::isfinite(c));
        const svms::kk::StereoKernel& K = id.Rung(j);
        float carried = 0.0f;
        for (uint32_t t = id.RungStart(j); t < L && t < K.l.size(); ++t)
            carried = (std::max)(carried, (std::max)(std::fabs(c * K.l[t]), std::fabs(c * K.r[t])));
        if (!(carried <= 25.0f * heldPeak)) std::printf("  L=%u carried=%g heldPeak=%g\n", L, carried, heldPeak);
        CHECK(carried <= 25.0f * heldPeak);
    }
}

void TestIdentityRungFor() {
    svms::kk::KernelIdentity id;
    CHECK(svms::kk::BuildKernelIdentity(SynthVoice().Fn(), TestParams(), id, nullptr));
    const uint32_t s = id.spacing;
    CHECK(s == 1600u);
    CHECK(id.RungStart(0) == 1u);
    for (uint32_t L : {1u, s - 1u, s, 5u * s + 3u}) {
        const uint32_t j = id.RungFor(L);
        CHECK(id.RungStart(j) <= L);
        CHECK(id.RungStart(j + 1u) > L);
    }
}

void TestIdentityRejectsNonSeparable() {
    SynthVoice v;
    v.releaseFilter = true;
    svms::kk::KernelIdentity id;
    std::string why;
    svms::kk::BuildKernelIdentity(v.Fn(), TestParams(), id, &why);
    CHECK(!id.kernelable);
    CHECK(!why.empty());
}

void TestIdentityRejectsSilentOrNaN() {
    for (int variant = 0; variant < 2; ++variant) {
        SynthVoice v;
        (variant == 0 ? v.silent : v.nan) = true;
        svms::kk::KernelIdentity id;
        std::string why;
        svms::kk::BuildKernelIdentity(v.Fn(), TestParams(), id, &why);
        CHECK(!id.kernelable);
    }
}

// ── Note engine ────────────────────────────────────────────────────────────

struct TestNote { uint64_t s, e; uint8_t ch; uint32_t id; float g; };
struct GainChange { uint64_t f; uint8_t ch; float gl, gr; };

struct NoteWorld {
    std::vector<SynthVoice> voices;
    std::vector<svms::kk::KernelIdentity> ids;
    explicit NoteWorld(uint32_t count) : voices(count), ids(count) {
        for (uint32_t i = 0; i < count; ++i) {
            voices[i].seed = 3u + i * 5u;
            svms::kk::BuildKernelIdentity(voices[i].Fn(), TestParams(), ids[i], nullptr);
        }
    }
};

// Channel gains in effect at frame t (changes apply from their frame on).
void GainsAt(const std::vector<GainChange>& g, uint8_t ch, uint64_t t, float& gl, float& gr) {
    gl = gr = 1.0f;
    for (const GainChange& c : g)
        if (c.ch == ch && c.f <= t) { gl = c.gl; gr = c.gr; }
}

// Per-note reference: head frames at the gains of their frame, tail frames at
// the gains of the note-off. The release rings on past its counted end and
// stops where the note's rung stops, as a kernel note does (how close that is
// to a real voice is pinned by the identity tests, not here).
void ReferenceMix(NoteWorld& w, const std::vector<TestNote>& notes, const std::vector<GainChange>& g,
                  size_t frames, std::vector<double>& l, std::vector<double>& r) {
    l.assign(frames, 0.0);
    r.assign(frames, 0.0);
    for (const TestNote& n : notes) {
        const uint32_t L = uint32_t((std::max<uint64_t>)(1u, n.e - n.s));
        svms::kk::StereoKernel wave;
        const svms::kk::KernelIdentity& id = w.ids[n.id];
        w.voices[n.id].Render(L, id.RungStart(id.RungFor(L)) + TestParams().kernelTailFrames, true, wave);
        float tl, tr;
        GainsAt(g, n.ch, n.e, tl, tr);
        for (size_t t = 0; t < wave.l.size() && n.s + t < frames; ++t) {
            float gl = tl, gr = tr;
            if (t < L) GainsAt(g, n.ch, n.s + t, gl, gr);
            l[n.s + t] += double(n.g) * gl * wave.l[t];
            r[n.s + t] += double(n.g) * gr * wave.r[t];
        }
    }
}

// Feeds notes and gain changes in frame order (gains first on a tie, then
// note-ons, then note-offs) and renders in ragged chunks that stop at every
// gain change. Notes refused at their note-off are reported in `refused`.
void Drive(NoteWorld& w, svms::kk::KernelNoteEngine& eng, const std::vector<TestNote>& notes,
           const std::vector<GainChange>& gains, uint64_t frames, std::vector<float>& l,
           std::vector<float>& r, std::vector<size_t>* refused = nullptr, bool oneCall = false) {
    struct Ev { uint64_t f; int kind; size_t i; };   // kind: 0 gain, 1 on, 2 off
    std::vector<Ev> ev;
    for (size_t i = 0; i < gains.size(); ++i) ev.push_back({gains[i].f, 0, i});
    for (size_t i = 0; i < notes.size(); ++i) {
        ev.push_back({notes[i].s, 1, i});
        ev.push_back({notes[i].e, 2, i});
    }
    std::stable_sort(ev.begin(), ev.end(), [](const Ev& a, const Ev& b) {
        return a.f != b.f ? a.f < b.f : a.kind < b.kind;
    });
    std::vector<svms::kk::KernelNoteHandle> handle(notes.size());
    l.assign(frames, 0.0f);
    r.assign(frames, 0.0f);
    static const uint32_t chunks[] = {441u, 1024u, 7u, 256u};
    size_t next = 0, chunk = 0;
    uint64_t cursor = 0;
    while (cursor < frames) {
        while (next < ev.size() && ev[next].kind == 0 && ev[next].f == cursor) {
            const GainChange& c = gains[ev[next].i];
            eng.SetChannelGains(cursor, c.ch, c.gl, c.gr);
            ++next;
        }
        uint64_t end = oneCall ? frames : (std::min<uint64_t>)(frames, cursor + chunks[chunk++ % 4u]);
        for (size_t k = next; k < ev.size() && ev[k].f < end; ++k)
            if (ev[k].kind == 0) { end = ev[k].f; break; }
        while (next < ev.size() && ev[next].f < end) {
            const Ev& e = ev[next++];
            const TestNote& n = notes[e.i];
            if (e.kind == 1) {
                handle[e.i] = eng.NoteOn(n.s, n.ch, &w.ids[n.id], n.id, n.g);
            } else if (!eng.NoteOff(n.e, handle[e.i]) && refused) {
                refused->push_back(e.i);
            }
        }
        eng.Render(cursor, uint32_t(end - cursor), l.data() + cursor, r.data() + cursor);
        cursor = end;
    }
}

double ErrorRatio(const std::vector<float>& l, const std::vector<float>& r,
                  const std::vector<double>& rl, const std::vector<double>& rr,
                  size_t from, size_t to) {
    double err = 0.0, sig = 0.0;
    for (size_t t = from; t < to; ++t) {
        err += (l[t] - rl[t]) * (l[t] - rl[t]) + (r[t] - rr[t]) * (r[t] - rr[t]);
        sig += rl[t] * rl[t] + rr[t] * rr[t];
    }
    return sig > 0.0 ? err / sig : (err > 0.0 ? 1.0 : 0.0);
}

void TestNotesMatchPerNoteSum() {
    NoteWorld w(3);
    std::mt19937 rng(77u);
    std::uniform_int_distribution<uint64_t> start(0, 59999);
    std::uniform_int_distribution<uint32_t> shortLen(1, 999), longLen(1000, 11999), id(0, 2), ch(0, 7);
    std::uniform_real_distribution<float> gain(0.2f, 1.0f);
    std::vector<TestNote> notes(2000);
    for (size_t i = 0; i < notes.size(); ++i) {
        TestNote& n = notes[i];
        n.s = start(rng);
        n.e = n.s + (i % 2u ? shortLen(rng) : longLen(rng));
        n.ch = uint8_t(ch(rng));
        n.id = id(rng);
        n.g = gain(rng);
    }
    std::vector<GainChange> gains;
    for (uint8_t c = 0; c < 8; ++c) gains.push_back({0, c, gain(rng), gain(rng)});
    svms::kk::KernelNoteEngine eng(256u);
    std::vector<float> l, r;
    Drive(w, eng, notes, gains, 80000, l, r);
    std::vector<double> rl, rr;
    ReferenceMix(w, notes, gains, 80000, rl, rr);
    const double e = ErrorRatio(l, r, rl, rr, 0, 80000);
    if (!(e <= std::pow(10.0, -7.5))) std::printf("  err ratio %g\n", e);
    CHECK(e <= std::pow(10.0, -7.5));
}

void TestSameFrameNotesSum() {
    NoteWorld w(1);
    std::vector<TestNote> notes;
    for (uint32_t i = 0; i < 100; ++i) notes.push_back({5000, 5000 + 1 + (i % 10u) * 523u, 0, 0, 0.3f + 0.005f * i});
    svms::kk::KernelNoteEngine eng(256u);
    std::vector<float> l, r;
    Drive(w, eng, notes, {}, 20000, l, r);
    std::vector<double> rl, rr;
    ReferenceMix(w, notes, {}, 20000, rl, rr);
    const double e = ErrorRatio(l, r, rl, rr, 0, 20000);
    if (!(e <= 1e-8)) std::printf("  err ratio %g\n", e);
    CHECK(e <= 1e-8);
}

void TestZeroLengthNote() {
    NoteWorld w(1);
    const std::vector<TestNote> notes = {{3000, 3000, 0, 0, 1.0f}};
    svms::kk::KernelNoteEngine eng(256u);
    std::vector<float> l, r;
    Drive(w, eng, notes, {}, 12000, l, r);
    std::vector<double> rl, rr;
    ReferenceMix(w, notes, {}, 12000, rl, rr);
    const double e = ErrorRatio(l, r, rl, rr, 0, 12000);
    if (!(e <= 1e-8)) std::printf("  err ratio %g\n", e);
    CHECK(e <= 1e-8);
}

void TestNoteOffAcrossBlocks() {
    NoteWorld w(1);
    for (int variant = 0; variant < 2; ++variant) {
        // One call covering both ends, then the note-off three calls later.
        const std::vector<TestNote> notes = {{1000, variant == 0 ? 1200u : 2500u, 0, 0, 1.0f}};
        svms::kk::KernelNoteEngine eng(256u);
        std::vector<float> l, r;
        Drive(w, eng, notes, {}, 12000, l, r, nullptr, variant == 0);
        std::vector<double> rl, rr;
        ReferenceMix(w, notes, {}, 12000, rl, rr);
        const double e = ErrorRatio(l, r, rl, rr, 0, 12000);
        if (!(e <= 1e-8)) std::printf("  variant %d err ratio %g\n", variant, e);
        CHECK(e <= 1e-8);
    }
}

void TestKillChannelSilencesTails() {
    NoteWorld w(1);
    std::vector<TestNote> all, keep;
    for (uint32_t i = 0; i < 40; ++i) {
        const TestNote n{100u + i * 97u, 100u + i * 97u + 50u + (i % 7u) * 300u, uint8_t(i % 2u), 0, 0.5f};
        all.push_back(n);
        if (n.ch == 1) keep.push_back(n);
    }
    const uint64_t f = 6000;   // after every note-off
    svms::kk::KernelNoteEngine eng(256u);
    std::vector<svms::kk::KernelNoteHandle> h(all.size());
    std::vector<float> l(20000, 0.0f), r(20000, 0.0f);
    for (size_t i = 0; i < all.size(); ++i) h[i] = eng.NoteOn(all[i].s, all[i].ch, &w.ids[0], 0, all[i].g);
    // Feed note-offs in frame order between render calls.
    std::vector<size_t> order(all.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return all[a].e < all[b].e; });
    uint64_t cursor = 0;
    for (size_t i : order) {
        if (all[i].e > cursor) { eng.Render(cursor, uint32_t(all[i].e - cursor), l.data() + cursor, r.data() + cursor); cursor = all[i].e; }
        eng.NoteOff(all[i].e, h[i]);
    }
    eng.Render(cursor, uint32_t(f - cursor), l.data() + cursor, r.data() + cursor);
    eng.KillChannel(f, 0);
    eng.Render(f, uint32_t(20000 - f), l.data() + f, r.data() + f);
    std::vector<double> al, ar, kl, kr;
    ReferenceMix(w, all, {}, 20000, al, ar);
    ReferenceMix(w, keep, {}, 20000, kl, kr);
    const double before = ErrorRatio(l, r, al, ar, 0, f), after = ErrorRatio(l, r, kl, kr, f, 20000);
    if (!(before <= std::pow(10.0, -7.5)) || !(after <= std::pow(10.0, -7.5)))
        std::printf("  before %g after %g\n", before, after);
    CHECK(before <= std::pow(10.0, -7.5));
    CHECK(after <= std::pow(10.0, -7.5));
}

void TestChannelGainsHeadsLiveTailsFrozen() {
    NoteWorld w(1);
    std::vector<TestNote> notes;
    for (uint32_t i = 0; i < 30; ++i) notes.push_back({500u + i * 211u, 500u + i * 211u + 300u + (i % 5u) * 900u, 2, 0, 0.6f});
    const std::vector<GainChange> gains = {{2000, 2, 0.3f, 0.9f}, {4100, 2, 1.0f, 0.2f}, {7333, 2, 0.5f, 0.5f}};
    svms::kk::KernelNoteEngine eng(256u);
    std::vector<float> l, r;
    Drive(w, eng, notes, gains, 20000, l, r);
    std::vector<double> rl, rr;
    ReferenceMix(w, notes, gains, 20000, rl, rr);
    const double e = ErrorRatio(l, r, rl, rr, 0, 20000);
    if (!(e <= 1e-8)) std::printf("  err ratio %g\n", e);
    CHECK(e <= 1e-8);
}

void TestNoteOffPastLmaxRefused() {
    NoteWorld w(1);
    const std::vector<TestNote> notes = {{1000, 1000 + 12000, 0, 0, 1.0f}, {2000, 2600, 0, 0, 1.0f}};
    svms::kk::KernelNoteEngine eng(256u);
    std::vector<float> l, r;
    std::vector<size_t> refused;
    Drive(w, eng, notes, {}, 20000, l, r, &refused, true);
    CHECK(refused.size() == 1u && refused[0] == 0u);
    std::vector<double> rl, rr;
    ReferenceMix(w, {notes[1]}, {}, 20000, rl, rr);
    const double e = ErrorRatio(l, r, rl, rr, 0, 20000);
    if (!(e <= 1e-8)) std::printf("  err ratio %g\n", e);
    CHECK(e <= 1e-8);
}

void TestGateRules() {
    using svms::kk::RealReason;
    svms::kk::ChannelGate gate(12000u);
    CHECK(gate.Check(50000, 0) == RealReason::None);
    gate.PitchBend(1000, 1, 9000);
    CHECK(gate.Check(30000, 1) == RealReason::Bend);
    gate.PitchBend(29900, 1, 8192);
    CHECK(gate.Check(30000, 1) == RealReason::Bend);
    CHECK(gate.Check(29900 + 12000, 1) == RealReason::None);
    gate.ModWheel(100, 2, 10);
    CHECK(gate.Check(50000, 2) == RealReason::Modulation);
    gate.SetRotation(true);
    CHECK(gate.Check(50000, 0) == RealReason::Rotation);
}

}  // namespace

int main() {
    struct Case { const char* name; void (*fn)(); };
    const Case cases[] = {
        {"RealFftMatchesDft", TestRealFftMatchesDft},
        {"RealFftRoundTrip", TestRealFftRoundTrip},
        {"ConvolverMatchesDirect", TestConvolverMatchesDirect},
        {"ConvolverRetroInjection", TestConvolverRetroInjection},
        {"ConvolverCancelAtBarrier", TestConvolverCancelAtBarrier},
        {"ConvolverSkipsEmpty", TestConvolverSkipsEmpty},
        {"ConvolverIdle", TestConvolverIdle},
        {"IdentityReconstructsNotes", TestIdentityReconstructsNotes},
        {"IdentityReleaseLag", TestIdentityReleaseLag},
        {"IdentityRungConditioning", TestIdentityRungConditioning},
        {"IdentityRungFor", TestIdentityRungFor},
        {"IdentityRejectsNonSeparable", TestIdentityRejectsNonSeparable},
        {"IdentityRejectsSilentOrNaN", TestIdentityRejectsSilentOrNaN},
        {"ConvolverStartsLate", TestConvolverStartsLate},
        {"NotesMatchPerNoteSum", TestNotesMatchPerNoteSum},
        {"SameFrameNotesSum", TestSameFrameNotesSum},
        {"ZeroLengthNote", TestZeroLengthNote},
        {"NoteOffAcrossBlocks", TestNoteOffAcrossBlocks},
        {"KillChannelSilencesTails", TestKillChannelSilencesTails},
        {"ChannelGainsHeadsLiveTailsFrozen", TestChannelGainsHeadsLiveTailsFrozen},
        {"NoteOffPastLmaxRefused", TestNoteOffPastLmaxRefused},
        {"GateRules", TestGateRules},
    };
    for (const Case& c : cases) {
        const int before = g_failures;
        c.fn();
        std::printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", c.name);
        if (g_failures != before) return 1;
    }
    std::puts("key kernel tests passed");
    return 0;
}
