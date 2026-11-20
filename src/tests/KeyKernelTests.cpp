// Key-kernel module tests: FFT, partitioned convolver, identities, note engine.
//   svms_v3_key_kernels_tests
#include "kernels/KernelConvolver.h"
#include "kernels/KernelIdentity.h"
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

// ── Identities ─────────────────────────────────────────────────────────────

// A synthetic voice shaped like the engine's: a non-periodic sample, linear
// attack, exponential decay to a sustain level, exponential release from the
// gain the note has at its note-off frame, cut at its counted end.
struct SynthVoice {
    uint32_t seed = 1, release = 4800;
    bool releaseFilter = false;   // filter whose cutoff drops at the note-off
    bool silent = false, nan = false;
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
            else if (t == off) gain = held;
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

void TestIdentityReconstructsNotes() {
    const SynthVoice v;
    svms::kk::KernelIdentity id;
    std::string why;
    CHECK(svms::kk::BuildKernelIdentity(v.Fn(), TestParams(), id, &why));
    CHECK(id.kernelable);
    const uint32_t R = 4800;
    for (uint32_t L : {1u, 37u, 480u, 1600u, 4799u, 9000u, 11999u}) {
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
        {"IdentityRungConditioning", TestIdentityRungConditioning},
        {"IdentityRungFor", TestIdentityRungFor},
        {"IdentityRejectsNonSeparable", TestIdentityRejectsNonSeparable},
        {"IdentityRejectsSilentOrNaN", TestIdentityRejectsSilentOrNaN},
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
