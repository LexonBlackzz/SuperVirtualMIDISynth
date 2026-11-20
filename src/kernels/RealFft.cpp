#include "kernels/RealFft.h"

#include <cmath>
#include <utility>

namespace svms::kk {

// A real n-point transform is one complex n/2-point transform of the even and
// odd samples packed as real and imaginary parts, then split into the n/2+1
// bins. Both directions work in place in the caller's buffer, so the object has
// no scratch state and concurrent calls are safe.
RealFft::RealFft(uint32_t n) : n_(n), half_(n / 2u) {
    twiddle_.resize(half_ + 1u);
    const double pi = 3.14159265358979323846;
    for (uint32_t k = 0; k <= half_; ++k) {
        const double a = -2.0 * pi * double(k) / double(n);
        twiddle_[k] = std::complex<float>(float(std::cos(a)), float(std::sin(a)));
    }
    uint32_t bits = 0;
    while ((1u << bits) < half_) ++bits;
    reverse_.resize(half_);
    for (uint32_t i = 0; i < half_; ++i) {
        uint32_t r = 0;
        for (uint32_t b = 0; b < bits; ++b) r |= ((i >> b) & 1u) << (bits - 1u - b);
        reverse_[i] = r;
    }
}

void RealFft::Transform(std::complex<float>* data, bool inverse) const {
    const uint32_t m = half_;
    for (uint32_t i = 0; i < m; ++i)
        if (i < reverse_[i]) std::swap(data[i], data[reverse_[i]]);
    // Twiddles of the m-point transform are every second n-point twiddle.
    for (uint32_t len = 2; len <= m; len <<= 1) {
        const uint32_t step = (m / len) * 2u;
        for (uint32_t start = 0; start < m; start += len) {
            for (uint32_t j = 0; j < len / 2u; ++j) {
                std::complex<float> w = twiddle_[j * step];
                if (inverse) w = std::conj(w);
                const std::complex<float> a = data[start + j];
                const std::complex<float> b = data[start + j + len / 2u] * w;
                data[start + j] = a + b;
                data[start + j + len / 2u] = a - b;
            }
        }
    }
}

void RealFft::Forward(const float* in, std::complex<float>* out) const {
    const uint32_t m = half_;
    for (uint32_t j = 0; j < m; ++j) out[j] = std::complex<float>(in[2u * j], in[2u * j + 1u]);
    Transform(out, false);
    // X[k] = E[k] + W^k O[k], E = (Z[k] + conj Z[m-k]) / 2, O = (Z[k] - conj Z[m-k]) / 2i.
    const std::complex<float> z0 = out[0];
    out[0] = std::complex<float>(z0.real() + z0.imag(), 0.0f);
    out[m] = std::complex<float>(z0.real() - z0.imag(), 0.0f);
    const std::complex<float> halfI(0.0f, -0.5f);  // 1 / (2i)
    for (uint32_t k = 1; k <= m / 2u; ++k) {
        const uint32_t q = m - k;
        const std::complex<float> a = out[k], b = out[q];
        const std::complex<float> ek = 0.5f * (a + std::conj(b)), ok = halfI * (a - std::conj(b));
        const std::complex<float> eq = 0.5f * (b + std::conj(a)), oq = halfI * (b - std::conj(a));
        out[k] = ek + twiddle_[k] * ok;
        out[q] = eq + twiddle_[q] * oq;
    }
}

void RealFft::Inverse(const std::complex<float>* in, float* out) const {
    const uint32_t m = half_;
    // The n output floats hold the m complex values of the packed transform.
    std::complex<float>* z = reinterpret_cast<std::complex<float>*>(out);
    // E[k] = (X[k] + conj X[m-k]) / 2, O[k] = (X[k] - conj X[m-k]) / (2 W^k), Z = E + i O.
    for (uint32_t k = 0; k < m; ++k) {
        const std::complex<float> a = in[k], b = std::conj(in[m - k]);
        const std::complex<float> e = 0.5f * (a + b);
        const std::complex<float> o = 0.5f * (a - b) * std::conj(twiddle_[k]);
        z[k] = e + std::complex<float>(0.0f, 1.0f) * o;
    }
    Transform(z, true);
    const float scale = 1.0f / float(m);
    for (uint32_t j = 0; j < m; ++j) z[j] *= scale;
}

}  // namespace svms::kk
