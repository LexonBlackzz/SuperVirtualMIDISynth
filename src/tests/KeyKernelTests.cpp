// Key-kernel module tests: FFT, partitioned convolver, identities, note engine.
//   svms_v3_key_kernels_tests
#include "kernels/KernelConvolver.h"
#include "kernels/RealFft.h"

#include <algorithm>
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
