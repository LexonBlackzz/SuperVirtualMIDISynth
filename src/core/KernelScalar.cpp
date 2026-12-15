// The v4 voice kernel, one frame at a time.
#include "core/Kernel.h"

namespace svms::core {
namespace scalar {

constexpr int kW = 1;
using F = float;
inline F Set1(float x) { return x; }
inline F Load(const float* p) { return *p; }
inline void Store(float* p, F x) { *p = x; }
inline F Add(F a, F b) { return a + b; }
inline F Mul(F a, F b) { return a * b; }
inline F MulAdd(F a, F b, F c) { return a * b + c; }
inline F Min(F a, F b) { return a < b ? a : b; }
inline F Max(F a, F b) { return a > b ? a : b; }
inline float Last(F a) { return a; }

inline F Fetch(const int16_t* s, uint64_t pos, const uint64_t*) {
    const uint32_t i = uint32_t(pos >> 32);
    const float w = float(uint32_t(pos) >> 8) * (1.0f / 16777216.0f);
    const float s0 = float(s[i]) * (1.0f / 32768.0f), s1 = float(s[i + 1u]) * (1.0f / 32768.0f);
    return s0 + (s1 - s0) * w;
}

#include "core/Kernel.inl"

}  // namespace scalar

RunFn ScalarRun() { return &scalar::Run; }

}  // namespace svms::core
