// SSE2 render kernels.
//
// CPUs without AVX2 run the AVX2 kernel file itself, built a second time from
// SSE2 intrinsics (Avx2OnSse2.h): each 8-lane operation becomes two 4-lane
// ones, so these kernels produce what the AVX2 kernels produce. The XP build
// keeps the older SSE2 set below, which renders on the scalar path.

#include "render/RenderKernels.h"

#if !defined(SVMS_XP_COMPAT)

#include "render/Envelope.h"
#include "render/VoiceFilter.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <immintrin.h>
#include <vector>

#include "render/Avx2OnSse2.h"
#define SVMS_AVX2_ON_SSE2 1
#include "render/RenderKernelsAVX2.cpp"

namespace svms {

const RenderKernelSet& GetSSE2RenderKernelSet() {
    static const RenderKernelSet set = [] {
        RenderKernelSet result = sse2wide::GetAVX2RenderKernelSet();
        result.backend = RenderBackend::SSE2;
        result.name = "sse2";
        return result;
    }();
    return set;
}

} // namespace svms

#else

#include <algorithm>
#include <cmath>
#include <xmmintrin.h>

namespace svms {
namespace {

float HorizontalSum(__m128 value) {
    alignas(16) float lanes[4];
    _mm_store_ps(lanes, value);
    return (lanes[0] + lanes[1]) + (lanes[2] + lanes[3]);
}

bool RenderSustainedLoopSSE2(const RenderSpanContext& context,
                             const uint32_t* handles,
                             uint32_t handleCount) {
    VoiceSoA& v = *context.voices;
    if (context.frameCount == 0u || context.sampleData == nullptr) return true;
    // SSE2 has no gather instruction.  For 1-4 frame event spans, packing
    // four unrelated SoundFont cursors costs more than the tuned scalar
    // batch, particularly on the legacy CPUs this backend serves.  Keep the
    // backend boundary but deliberately select the faster scalar subkernel.
    if (context.frameCount <= 4u) {
        ScalarRenderSustainedLoopShortBatch(v, handles, handleCount,
            context.sampleData, context.hilbertData, context.sampleDataFrames,
            context.outputLeft,
            context.outputRight, context.frameStart, context.frameCount,
            context.channelBusLeft, context.channelBusRight);
        return true;
    }
    if (context.frameCount > 4u) {
        for (uint32_t i = 0; i < handleCount; ++i) {
            const RenderSpanContext vc = SelectVoiceDestination(
                context, v.channel[handles[i]]);
            ScalarRenderSustainedLoop(v, handles[i], vc.sampleData,
                vc.hilbertData, vc.sampleDataFrames,
                vc.outputLeft,
                vc.outputRight, vc.frameStart, vc.frameCount);
        }
        return true;
    }

    __m128 accumulatedLeft[4] = {
        _mm_setzero_ps(), _mm_setzero_ps(), _mm_setzero_ps(), _mm_setzero_ps()};
    __m128 accumulatedRight[4] = {
        _mm_setzero_ps(), _mm_setzero_ps(), _mm_setzero_ps(), _mm_setzero_ps()};
    uint32_t position = 0u;
    for (; position + 4u <= handleCount; position += 4u) {
        uint64_t pos[4], step[4];
        alignas(16) float gainL[4], gainR[4];
        alignas(16) float first[4], second[4], fraction[4];
        bool valid = true;
        for (uint32_t lane = 0; lane < 4u; ++lane) {
            const uint32_t h = handles[position + lane];
            pos[lane] = phasefx::Load(v, h);
            step[lane] = phasefx::FromFloat(v.phaseIncs[h]);
            gainL[lane] = v.renderGainL[h];
            gainR[lane] = v.renderGainR[h];
            const uint64_t loopLength = phasefx::Pack(v.relLoopE[h], 0u) -
                phasefx::Pack(v.relLoopS[h], 0u);
            valid = valid && v.relEnd[h] >= 2u && v.relLoopS[h] < v.relLoopE[h] &&
                v.sampleStart[h] < context.sampleDataFrames &&
                step[lane] < loopLength;
        }
        if (!valid) {
            for (uint32_t lane = 0; lane < 4u; ++lane) {
                ScalarRenderSustainedLoop(v, handles[position + lane],
                    context.sampleData, context.hilbertData,
                    context.sampleDataFrames,
                    context.outputLeft, context.outputRight,
                    context.frameStart, context.frameCount);
            }
            continue;
        }

        for (uint32_t frame = 0; frame < context.frameCount; ++frame) {
            for (uint32_t lane = 0; lane < 4u; ++lane) {
                const uint32_t h = handles[position + lane];
                pos[lane] = phasefx::Wrap(pos[lane],
                    phasefx::Pack(v.relLoopS[h], 0u),
                    phasefx::Pack(v.relLoopE[h], 0u));
                const uint32_t base = phasefx::Index(pos[lane]);
                uint32_t next = base + 1u;
                if (next >= v.relLoopE[h]) next = v.relLoopS[h];
                const uint32_t start = v.sampleStart[h];
                first[lane] = static_cast<float>(context.sampleData[start + base]) * (1.0f / 32768.0f);
                second[lane] = static_cast<float>(context.sampleData[start + next]) * (1.0f / 32768.0f);
                fraction[lane] = phasefx::Weight(phasefx::Frac(pos[lane]));
            }
            const __m128 a = _mm_load_ps(first);
            const __m128 sample = _mm_add_ps(
                a, _mm_mul_ps(_mm_sub_ps(_mm_load_ps(second), a),
                              _mm_load_ps(fraction)));
            accumulatedLeft[frame] = _mm_add_ps(accumulatedLeft[frame],
                _mm_mul_ps(sample, _mm_load_ps(gainL)));
            accumulatedRight[frame] = _mm_add_ps(accumulatedRight[frame],
                _mm_mul_ps(sample, _mm_load_ps(gainR)));
            for (uint32_t lane = 0; lane < 4u; ++lane) pos[lane] += step[lane];
        }
        for (uint32_t lane = 0; lane < 4u; ++lane)
            phasefx::Store(v, handles[position + lane], pos[lane]);
    }
    for (; position < handleCount; ++position) {
        ScalarRenderSustainedLoop(v, handles[position], context.sampleData,
            context.hilbertData, context.sampleDataFrames,
            context.outputLeft, context.outputRight,
            context.frameStart, context.frameCount);
    }
    for (uint32_t frame = 0; frame < context.frameCount; ++frame) {
        context.outputLeft[context.frameStart + frame] +=
            HorizontalSum(accumulatedLeft[frame]);
        context.outputRight[context.frameStart + frame] +=
            HorizontalSum(accumulatedRight[frame]);
    }
    return true;
}

} // namespace

const RenderKernelSet& GetSSE2RenderKernelSet() {
    static const RenderKernelSet set = [] {
        RenderKernelSet result{};
        result.kernels[static_cast<uint32_t>(VoiceRenderClass::SustainedLoop)] =
            RenderSustainedLoopSSE2;
        result.kernels[static_cast<uint32_t>(VoiceRenderClass::TransientLoop)] =
            ScalarRenderTransientLoopClass;
        result.backend = RenderBackend::SSE2;
        result.name = "sse2";
        return result;
    }();
    return set;
}

} // namespace svms

#endif
