// Key-kernel module tests: FFT, partitioned convolver, identities, note engine.
//   svms_v3_key_kernels_tests
#include "kernels/RealFft.h"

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

}  // namespace

int main() {
    struct Case { const char* name; void (*fn)(); };
    const Case cases[] = {
        {"RealFftMatchesDft", TestRealFftMatchesDft},
        {"RealFftRoundTrip", TestRealFftRoundTrip},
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
