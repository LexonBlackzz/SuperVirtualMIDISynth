// The v4 voice kernel interface.  Kernel.inl holds the one body; the
// Kernel*.cpp files compile it for scalar, SSE2, AVX2, AVX-512 and NEON inside their own
// namespaces, so no inline function compiled for one instruction set can be
// picked by the linker for another.
#pragma once

#include "core/Voice.h"
#include "synth/Types.h"

#include <cstdint>
#include <utility>
#if defined(_MSC_VER)
#include <xmmintrin.h>
#endif

namespace svms::core {

struct RunArgs {
    const int16_t* samples = nullptr;   // the store, 8 frames padded
    const int16_t* hilbert = nullptr;   // non-null only for rotating voices
    VoiceRotationState* rot = nullptr;
    float* outL = nullptr;
    float* outR = nullptr;
    float mixL = 0.0f, mixR = 0.0f;     // pan × channel mix
    Twin* twin = nullptr;               // the pair's second half, with its own mix
    float twinL = 0.0f, twinR = 0.0f;
    uint32_t twinPhase = 0u;            // how far the twin reads past the cursor, in 1/2^32 frames
    float floor = 0.0f;                 // retire threshold
    bool mute = false;                  // decimated: advance, mix nothing
    uint32_t ahead = 0u;                // also mix this many frames past the end, leaving the voice at the end...
    bool* aheadDone = nullptr;          // ...set when that was done (only where they fit the last chunk)
    // Set to feed the row filter: the run stores the plain samples (in the
    // kernel's own unit) and the envelope's gains from index 0 on and mixes
    // nothing.  Whole chunks may write up to 16 values past the end.
    float* rawG = nullptr;
    float* rawX[2] = {nullptr, nullptr};   // the voice and its twin
};

// Renders up to `frames` frames of `v` into args.out*[0..) and returns the
// frames consumed.  A voice that finished is left in stage kDone (its last
// audible frame is counted).
using RunFn = uint32_t (*)(Voice& v, const RunArgs& args, uint32_t frames);

// A stored sample as a float, exact.  The vector kernels read samples in a unit
// of their own, another power of two (kUnit, Kernel.inl).
static inline float Pcm(int16_t x) { return float(x) * (1.0f / 32768.0f); }

static inline void Prefetch(const void* p) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
#elif defined(__GNUC__)
    __builtin_prefetch(p);
#else
    (void)p;
#endif
}

// Filtered voices that nothing happens to are filtered sixteen at a time, one
// per lane, where a voice alone has to shuffle its lanes for every frame.  A
// row is one voice, or one half of a stereo pair.
inline constexpr int kFilterRows = 16;
struct FilterRow {
    const float* x;             // samples and gains as RunArgs::rawX / rawG store them
    const float* g;
    float a0, b1, b2, z1, z2;
    float mixL, mixR;
};
// Filters `frames` frames of every row and adds them to L and R.
using FilterRowsFn = void (*)(FilterRow (&rows)[kFilterRows], uint32_t frames, float* L, float* R);
FilterRowsFn Sse2FilterRows();
FilterRowsFn Avx2FilterRows();
FilterRowsFn Avx512FilterRows();
FilterRowsFn NeonFilterRows();

RunFn ScalarRun();
RunFn Sse2Run();
RunFn Avx2Run();
RunFn Avx512Run();
RunFn NeonRun();

// Moves `v` into its first stage with a non-zero length, from `from` on
// (kAttack or later; a delay is set up by the launch).  Static: each kernel
// build keeps its own copy.
static inline void EnterStage(Voice& v, uint8_t from) {
    if (from <= kAttack && v.attack) { v.stage = kAttack; v.left = v.attack; return; }
    if (from <= kHold && v.hold) { v.stage = kHold; v.left = v.hold; v.gain = v.target; return; }
    if (from <= kDecay && v.decay) { v.stage = kDecay; v.left = v.decay; v.gain = v.target; return; }
    v.stage = kSustain;
    // Without a decay segment the voice holds its attack peak.
    if (from <= kDecay) v.gain = v.target;
    v.left = 0u;
}

}  // namespace svms::core
