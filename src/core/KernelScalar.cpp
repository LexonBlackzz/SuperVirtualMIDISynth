// The v4 voice kernel, one frame at a time.
#include "core/Kernel.h"

namespace svms::core {
namespace scalar {

constexpr int kW = 1;
constexpr float kUnit = 1.0f;
using F = float;
inline F Set1(float x) { return x; }
inline F Load(const float* p) { return *p; }
inline void Store(float* p, F x) { *p = x; }
inline F Add(F a, F b) { return a + b; }
inline F Mul(F a, F b) { return a * b; }
inline F MulAdd(F a, F b, F c) { return a * b + c; }
inline F Min(F a, F b) { return a < b ? a : b; }
inline F Max(F a, F b) { return a > b ? a : b; }
inline float First(F a) { return a; }
template <int K> inline F Lane(F a) { return a; }

template <int N> inline void Fetch(const int16_t* const (&src)[N], uint64_t pos, const uint64_t*, F (&out)[N]) {
    const uint32_t i = uint32_t(pos >> 32);
    const float w = float(uint32_t(pos) >> 8) * (1.0f / 16777216.0f);
    for (int n = 0; n < N; ++n) {
        const float s0 = Pcm(src[n][i]), s1 = Pcm(src[n][i + 1u]);
        out[n] = s0 + (s1 - s0) * w;
    }
}

#include "core/Kernel.inl"

}  // namespace scalar

RunFn ScalarRun() { return &scalar::Run; }

}  // namespace svms::core
