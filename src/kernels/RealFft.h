// Float FFT of a real signal (power-of-two size), for the key-kernel convolver.
#pragma once

#include <complex>
#include <cstdint>
#include <vector>

namespace svms::kk {

class RealFft {
public:
    // n: power of two, at least 16.
    explicit RealFft(uint32_t n);
    uint32_t Size() const { return n_; }
    // n real samples -> n/2+1 bins (unscaled).
    void Forward(const float* in, std::complex<float>* out) const;
    // n/2+1 bins -> n real samples, scaled by 1/n (Inverse(Forward(x)) == x).
    void Inverse(const std::complex<float>* in, float* out) const;

private:
    void Transform(std::complex<float>* data, bool inverse) const;  // n/2-point, in place

    uint32_t n_ = 0, half_ = 0;
    std::vector<std::complex<float>> twiddle_;  // exp(-2 pi i k / n), k = 0..n/2
    std::vector<uint32_t> reverse_;             // bit reversal for the n/2-point transform
};

}  // namespace svms::kk
