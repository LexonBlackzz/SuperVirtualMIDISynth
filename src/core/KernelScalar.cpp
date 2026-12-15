// The v4 voice kernel, one frame at a time.
#include "core/Kernel.h"

namespace svms::core {
namespace scalar {

constexpr int kW = 1;

inline void Fetch(const int16_t* s, const uint32_t* idx, const float* w, float* x) {
    for (int k = 0; k < kW; ++k) {
        const float s0 = float(s[idx[k]]) * (1.0f / 32768.0f);
        const float s1 = float(s[idx[k] + 1u]) * (1.0f / 32768.0f);
        x[k] = s0 + (s1 - s0) * w[k];
    }
}

#include "core/Kernel.inl"

}  // namespace scalar

RunFn ScalarRun() { return &scalar::Run; }

}  // namespace svms::core
