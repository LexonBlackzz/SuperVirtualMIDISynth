// Part of RenderScalar.h; included from there inside namespace svms. Not standalone.
//
// GPU render stage glue (see render/GpuStage.h).  A block that qualifies has
// its eligible rows listed in the stage (sustained and envelope lists) and
// rendered by the GPU while the worker pool renders
// everything else.  Sustained-loop rows run the kernel of the scalar fast
// branch; every other plain whole-block row (release tails, attack/decay,
// one-shots) runs the scalar generic span machine, retire frames included.
// Rows are eligible only when the plan left them a plain whole-block segment,
// so event timing, release frames, ops and the retirement order never involve
// the GPU; a late or failed GPU falls back to the exact CPU kernels with the
// SoA still holding the pre-block state.

#if defined(SVMS_GPU_STAGE)

// Prefetch distance of the scatter pass, in rows.
constexpr uint32_t kGpuScatterAhead = 16u;

struct RenderScalar::GpuPassContext {
    RenderScalar* renderer;
    VoiceManager* voices;
    GpuStage* stage;
    uint32_t pass;          // 1 classify, 2 pack, 3 scatter results
    uint32_t jobCount;      // jobs the handle range is split into (passes 1, 2)
    uint32_t capacity;      // handle capacity: passes 1 and 2 walk [0, capacity)
    uint32_t jobFirst;      // pass 2: the jobs [jobFirst, jobEnd) of one part
    uint32_t jobEnd;
    uint32_t partSBase;     // pass 3: the part's slice of the two lists
    uint32_t partEBase;
    uint32_t activeCount;
    uint32_t cpuCount;
    uint32_t sustainedCount;
    uint32_t envCount;
    uint32_t storeFrames;
    uint32_t frames;        // the block's frame count (sort keys, passes 2 and 3)
    float retireFloor;      // VoiceRetireThreshold() (sort keys, passes 2 and 3)
    bool stagedPending;
    bool timelineOk;        // the backend honors start/release frames
    uint32_t gpuBase[GpuStage::kMaxJobs];
    uint32_t envBase[GpuStage::kMaxJobs];
    // Sort passes 4..7 (SortGpuRows): the handle-order list being sorted, the
    // submit-order list it is written to, the result positions, and scratch.
    uint32_t sortCount;
    uint32_t sortBase;
    const uint32_t* sortSrc;
    uint32_t* sortDst;
    uint32_t* sortInv;
    uint64_t* sortA;
    uint64_t* sortB;
    uint32_t* sortHist;     // sort jobs x GpuStage::kSortBuckets counters
    const uint32_t* sortKeys;
};

// The frame an envelope row is expected to stop on in a block of `frames`
// frames, rendered from `start`: the end of its sample (no loop), or its
// release tail falling to the retire floor (a released row, or one released
// at `release` inside the block), else the block end.  It only orders rows for
// the kernel (GpuStage::EnvKey), so it may be off.
inline uint32_t GpuEnvEndFrame(const VoiceSoA& v, uint32_t h, uint32_t start,
                               uint32_t release, uint32_t frames, float floor) {
    const auto tail = [&]() -> float {
        const float gain = v.currentGain[h];
        const float decay = v.releaseDecay[h];
        if (!(gain > floor)) return 0.0f;
        if (!(decay > 0.0f && decay < 1.0f)) return static_cast<float>(frames);
        return std::log(floor / gain) / std::log(decay);
    };
    float end = static_cast<float>(frames);
    if (v.state[h] == static_cast<uint8_t>(VoiceState::Releasing)) {
        float len = tail();
        const uint32_t remaining = v.releaseSamplesRemaining[h];
        if (remaining != UINT32_MAX)
            len = (std::min)(len, static_cast<float>(remaining));
        end = static_cast<float>(start) + len;
    } else if (release != UINT32_MAX) {
        end = static_cast<float>(release) + tail();
    }
    if (v.loopEnabled[h] == 0u && v.phaseIncs[h] > 0.0f) {
        const uint32_t left = v.relEnd[h] > v.phaseIdx[h] ? v.relEnd[h] - v.phaseIdx[h] : 0u;
        end = (std::min)(end, static_cast<float>(start) +
                                  static_cast<float>(left) / v.phaseIncs[h]);
    }
    return end < static_cast<float>(frames) ? static_cast<uint32_t>(end) : frames;
}

// Which GPU kernel (if any) renders the row's block exactly like the CPU:
// GpuStage::kKindSustained for a plain sustained-loop segment (the fast branch
// of RenderSustainedLoopSpan), kKindEnvelope for any other sample-backed,
// unfaded, unrotated class (the generic span machine), 0 for the CPU.  A row
// with a start and/or release frame in the block (timelineOk: the backend
// splits the block there itself) is always an envelope row: the envelope
// kernel runs the held sustained loop up to the release frame, then the
// released machine.
inline bool RenderScalar::GpuRowBlockOk(const VoiceSoA& v, uint32_t h,
                                        bool stagedPending,
                                        bool timelineOk) const {
    if (!timelineOk && GpuRowHasTimeline(h)) return false;
    if (stagedPending && v.staged[h] != 0u) return false;
    if (gpuChanCheck_) {
        // Only blocks with channel ops or vibrato read the row's channel.
        const uint8_t channelRaw = v.channel[h];
        const uint32_t channel = channelRaw < kChannelCount ? channelRaw
                                                            : kChannelCount;
        if (wvChanOpStart_[channel] != wvChanOpStart_[channel + 1u] ||
            (channel < kChannelCount && wvChanVibratoActive_[channel])) {
            return false;
        }
    }
    if (wvExciteHead_ != nullptr && h < wvExciteCapacity_ &&
        wvExciteHead_[h] != UINT32_MAX) {
        return false;
    }
    return true;
}

inline uint8_t RenderScalar::GpuRowKind(const VoiceSoA& v, uint32_t h,
                                        bool stagedPending,
                                        uint32_t storeFrames,
                                        bool timelineOk) const {
    if (!GpuRowBlockOk(v, h, stagedPending, timelineOk)) return 0u;
    const VoiceRenderClass renderClass = ClassifyWholeVoiceRow(v, h);
    if (renderClass == VoiceRenderClass::Generic) return 0u;
    const uint32_t sampleStart = v.sampleStart[h];
    const uint32_t relEnd = v.relEnd[h];
    if (sampleStart >= storeFrames || relEnd > storeFrames - sampleStart)
        return 0u;
    const float step = v.phaseIncs[h];
    if (renderClass == VoiceRenderClass::SustainedLoop) {
        if (sampleStart >= gpu::kFilterFlag) return 0u;
        if (!(step > 0.0f && step < v.relLoopEF[h] - v.relLoopSF[h])) return 0u;
        return GpuRowHasTimeline(h) ? GpuStage::kKindEnvelope
                                    : GpuStage::kKindSustained;
    }
    if (!(step >= 0.0f)) return 0u;
    return GpuStage::kKindEnvelope;
}

inline void RenderScalar::GpuPassThunk(uint32_t localJob, const IndexedJobMix&,
                                       uint32_t, void* userData) {
    GpuPassContext& c = *static_cast<GpuPassContext*>(userData);
    // Passes 1 and 2 split the handle range [0, capacity) into jobCount ranges
    // and walk the block's active rows in it in ascending handle order, so the
    // pool's columns are read front to back instead of in the active list's
    // (scrambled) order (passes 1 and 2 run part by part); pass 3 splits one
    // part's slice of the handle-order lists.
    if (c.pass >= 4u) {
        // Parallel radix sort (two 12-bit digits) of c.sortSrc[0, c.sortCount)
        // into c.sortDst: each job owns one contiguous chunk of the input of
        // every pass.
        const uint32_t jobs = c.jobEnd - c.jobFirst;
        const uint32_t begin = c.sortCount * localJob / jobs;
        const uint32_t end = c.sortCount * (localJob + 1u) / jobs;
        uint32_t* hist = c.sortHist + localJob * GpuStage::kSortBuckets;
        constexpr uint32_t kMask = GpuStage::kSortBuckets - 1u;
        if (c.pass == 4u) {
            std::memset(hist, 0, GpuStage::kSortBuckets * sizeof(uint32_t));
            for (uint32_t i = begin; i < end; ++i) {
                const uint64_t e = GpuStage::SortEntry(i, c.sortKeys[i]);
                c.sortA[i] = e;
                ++hist[(e >> 32) & kMask];
            }
        } else if (c.pass == 5u) {
            for (uint32_t i = begin; i < end; ++i)
                c.sortB[hist[(c.sortA[i] >> 32) & kMask]++] = c.sortA[i];
        } else if (c.pass == 6u) {
            std::memset(hist, 0, GpuStage::kSortBuckets * sizeof(uint32_t));
            for (uint32_t i = begin; i < end; ++i)
                ++hist[(c.sortB[i] >> 44) & kMask];
        } else {
            for (uint32_t i = begin; i < end; ++i) {
                const uint32_t p = hist[(c.sortB[i] >> 44) & kMask]++;
                const uint32_t k = static_cast<uint32_t>(c.sortB[i]);
                c.sortDst[p] = c.sortSrc[k];
                c.sortInv[k] = c.sortBase + p;
            }
        }
        return;
    }
    const uint32_t job = c.pass == 3u ? localJob : c.jobFirst + localJob;
    RenderScalar* renderer = c.renderer;
    VoiceSoA& v = c.voices->v;
    GpuStage& stage = *c.stage;
    if (c.pass == 3u) {
        // Scatter the read-back dynamic state into the SoA, in handle order
        // (each row's result sits at its submit-order position).
        {
            const uint32_t begin = c.partSBase + c.sustainedCount * job / c.jobCount;
            const uint32_t end = c.partSBase + c.sustainedCount * (job + 1u) / c.jobCount;
            const uint32_t* list = stage.Order();
            // Results at their submit position (inv) or, when the backend
            // sorted, at the handle-order position itself.
            const uint32_t* inv = stage.DeviceSorts() ? nullptr : stage.Inv();
            const gpu::DynOut* dyn = stage.Dyn();
            uint32_t* keys = stage.SortByRegion() ? stage.KeyCache() : nullptr;
            for (uint32_t k = begin; k < end; ++k) {
                const uint32_t h = list[k];
                if (k + kGpuScatterAhead < end) {
                    const uint32_t a = k + kGpuScatterAhead;
                    _mm_prefetch(reinterpret_cast<const char*>(
                                     &dyn[inv ? inv[a] : a]), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(
                                     &v.state[list[a]]), _MM_HINT_T0);
                }
                const gpu::DynOut& d = dyn[inv ? inv[k] : k];
                v.phaseIdx[h] = d.phaseIdx;
                v.phaseFrac[h] = d.phaseFrac;
                if (v.filterEnabled[h] != 0u) {
                    v.filterZ1[h] = d.z1;
                    v.filterZ2[h] = d.z2;
                }
                if (keys != nullptr)
                    keys[h] = GpuStage::RegionKey(v.sampleStart[h], d.phaseIdx);
            }
        }
        const uint32_t begin = c.partEBase + c.envCount * job / c.jobCount;
        const uint32_t end = c.partEBase + c.envCount * (job + 1u) / c.jobCount;
        const uint32_t* list = stage.EnvOrder();
        const uint32_t* inv = stage.DeviceSorts() ? nullptr : stage.EnvInv();
        const gpu::EnvDynOut* dyn = stage.EnvDyn();
        GpuStage::RetireRec* retire = stage.RetireScratch() + begin;
        uint32_t* cross = stage.CrossScratch() + begin;
        uint32_t* keys = stage.SortByRegion() ? stage.KeyCache() : nullptr;
        const uint32_t* resident = stage.Resident();
        uint32_t retired = 0u;
        uint32_t crossed = 0u;
        for (uint32_t k = begin; k < end; ++k) {
            const uint32_t h = list[k];
            if (k + kGpuScatterAhead < end) {
                // The read-back record was written by the GPU (no CPU cache
                // holds it) and sits at a random submit-order position; the
                // row's hot line was last written on another core.
                const uint32_t a = k + kGpuScatterAhead;
                const gpu::EnvDynOut* ahead = &dyn[inv ? inv[a] : a];
                _mm_prefetch(reinterpret_cast<const char*>(ahead), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(ahead) + 47, _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(
                                 &v.state[list[k + kGpuScatterAhead]]), _MM_HINT_T0);
            }
            // The SoA still holds the pre-block lifecycle (it is rewritten
            // below), so the stage the kernel started from is read here.
            const uint32_t stageBefore =
                v.state[h] == static_cast<uint8_t>(VoiceState::Releasing)
                    ? 0u : v.envelopeStage[h];
            const gpu::EnvDynOut& d = dyn[inv ? inv[k] : k];
            // Only the fields the kernel can change for this lifecycle stage.
            v.phaseIdx[h] = d.phaseIdx;
            v.phaseFrac[h] = d.phaseFrac;
            if (v.filterEnabled[h] != 0u) {
                // The kernel leaves an unfiltered row's delay line alone.
                v.filterZ1[h] = d.z1;
                v.filterZ2[h] = d.z2;
            }
            const bool timeline = renderer->GpuRowHasTimeline(h);
            if (stageBefore == 0u) {
                v.currentGain[h] = d.gain;
                v.releaseSamplesRemaining[h] = d.releaseRem;
            } else if (stageBefore != 3u || timeline) {
                v.currentGain[h] = d.gain;
                // A row that flipped to its release inside the block reports
                // the stage it had at the flip; one that left its sustain
                // stage there reports its gain at the flip in attackRem.
                const bool flipped = (d.stageRetire & gpu::kEnvFlipped) != 0u;
                const uint32_t stageAfter = (d.stageRetire >> 24) & 0xFu;
                const bool gainSlot = flipped && stageAfter == 3u;
                v.envelopeStage[h] = static_cast<uint8_t>(stageAfter);
                v.attackSamplesRemaining[h] = gainSlot ? 0u : d.attackRem;
                v.decaySamplesRemaining[h] = gainSlot ? 0u : d.decayRem;
                float bakeGain = d.gain;
                if (gainSlot) std::memcpy(&bakeGain, &d.attackRem, sizeof(float));
                if (flipped) {
                    // The exact-frame release flip the CPU's row timeline does.
                    v.releaseSamplesRemaining[h] = d.releaseRem;
                    v.state[h] = static_cast<uint8_t>(VoiceState::Releasing);
                    if (v.loopMode[h] == 3u) v.loopEnabled[h] = 0u;
                    stage.Resident()[h] = UINT32_MAX;
                    cross[crossed++] = h;
                }
                if (stageAfter == 3u && stageBefore != 3u) {
                    // Transient -> sustained crossing (before the release, if
                    // there is one): the sustained kernels read renderGain,
                    // which the launch left at its pre-envelope value (same
                    // bake as the CPU batch path, at the crossing's vintage).
                    // The render class moves with it, and the GPU copy of
                    // the row (envelope kind) no longer fits the new class.
                    v.renderGainL[h] = bakeGain * v.mixGainL[h];
                    v.renderGainR[h] = bakeGain * v.mixGainR[h];
                    if (!flipped) {
                        stage.Resident()[h] = UINT32_MAX;
                        cross[crossed++] = h;
                    }
                }
            }
            const uint32_t frame = d.stageRetire & 0xFFFFFFu;
            if (frame != gpu::kEnvNoRetire) {
                retire[retired++] = {h, frame};
            } else if (keys != nullptr && resident[h] != UINT32_MAX) {
                // Next block's key, as pass 2 computes it for a resident row
                // (no start or release frame).
                keys[h] = GpuStage::EnvKey(
                    0u, GpuEnvEndFrame(v, h, 0u, UINT32_MAX, c.frames, c.retireFloor),
                    c.frames, v.sampleStart[h], d.phaseIdx);
            }
        }
        stage.JobRetireCount()[job] = retired;
        stage.JobCrossCount()[job] = crossed;
        return;
    }
    const uint32_t begin = static_cast<uint32_t>(
        static_cast<uint64_t>(c.capacity) * job / c.jobCount);
    const uint32_t end = static_cast<uint32_t>(
        static_cast<uint64_t>(c.capacity) * (job + 1u) / c.jobCount);
    uint8_t* flags = stage.Flags();
    if (c.pass == 1u) {
        uint32_t members = 0u;
        uint32_t sustained = 0u;
        uint32_t envelope = 0u;
        uint32_t* resident = stage.Resident();
        const uint8_t* residentKind = stage.ResidentKind();
        const uint32_t* stamps = c.voices->PlayStamps();
        for (uint32_t h = begin; h < end; ++h) {
            if ((flags[h] & GpuStage::kMember) == 0u) continue;
            ++members;
            const uint32_t stamp = stamps != nullptr ? stamps[h] : v.playIndex[h];
            uint8_t kind;
            uint8_t mark = 0u;
            // A resident row whose lifecycle still matches the kind it was
            // uploaded as keeps that kind (its statics, class and envelope
            // can only move through events that change the play index or the
            // lifecycle state, or through a render, which invalidates it).
            const uint8_t rk = residentKind[h];
            const uint8_t st = v.state[h];
            // A row with a start or release frame in this block changes every
            // block: it never keeps a resident copy.
            const bool timeline = c.timelineOk && renderer->GpuRowHasTimeline(h);
            if (!timeline && stamp != UINT32_MAX && resident[h] == stamp &&
                rk != 0u &&
                ((rk == 3u && st == static_cast<uint8_t>(VoiceState::Releasing)) ||
                 (rk != 3u && st == static_cast<uint8_t>(VoiceState::Active)))) {
                kind = renderer->GpuRowBlockOk(v, h, c.stagedPending,
                                               c.timelineOk)
                    ? (rk == 1u ? GpuStage::kKindSustained
                                : GpuStage::kKindEnvelope)
                    : 0u;
            } else {
                kind = renderer->GpuRowKind(v, h, c.stagedPending, c.storeFrames,
                                            c.timelineOk);
                mark = GpuStage::kNeedsCheck;
            }
            if (kind == 0u && resident[h] != UINT32_MAX) resident[h] = UINT32_MAX;
            flags[h] = static_cast<uint8_t>(GpuStage::kMember | kind | mark);
            sustained += kind == GpuStage::kKindSustained ? 1u : 0u;
            envelope += kind == GpuStage::kKindEnvelope ? 1u : 0u;
        }
        stage.JobMemberCount()[job] = members;
        stage.JobGpuCount()[job] = sustained;
        stage.JobEnvCount()[job] = envelope;
        return;
    }
    // Pass 2: compact the two GPU lists (handle order) and pack what the GPU
    // is missing.  The CPU rows are listed afterwards, in active-list order.
    uint32_t* resident = stage.Resident();
    uint8_t* residentKind = stage.ResidentKind();
    gpu::UploadRecord* scratch = stage.UploadScratch() + begin;
    gpu::EnvUploadRecord* envScratch = stage.EnvUploadScratch() + begin;
    uint32_t* listOut = stage.Order() + c.gpuBase[job];
    uint32_t* envListOut = stage.EnvOrder() + c.envBase[job];
    uint32_t* keyOut = stage.OrderKey() + c.gpuBase[job];
    uint32_t* envKeyOut = stage.EnvOrderKey() + c.envBase[job];
    const bool sorting = stage.SortByRegion();
    const uint32_t* keyCache = stage.KeyCache();
    uint32_t uploads = 0u;
    uint32_t envUploads = 0u;
    uint32_t timelineRows = 0u;
    uint32_t* const keyFirst = keyOut;
    uint32_t* const envKeyFirst = envKeyOut;
    for (uint32_t h = begin; h < end; ++h) {
        const uint8_t f = flags[h];
        const uint8_t kind = f & 3u;
        if ((f & GpuStage::kMember) == 0u || kind == 0u) continue;
        if (sorting && (f & GpuStage::kNeedsCheck) == 0u) {
            // Resident: the key the scatter pass left.
            if (kind == GpuStage::kKindSustained) {
                *keyOut++ = keyCache[h];
            } else {
                *envKeyOut++ = keyCache[h];
            }
        } else if (sorting) {
            if (kind == GpuStage::kKindSustained) {
                *keyOut++ = GpuStage::RegionKey(v.sampleStart[h], v.phaseIdx[h]);
            } else {
                const uint32_t startFrame = renderer->wvStartFrame_[h];
                const uint32_t start = startFrame == UINT32_MAX ? 0u : startFrame;
                *envKeyOut++ = GpuStage::EnvKey(
                    start,
                    GpuEnvEndFrame(v, h, start, renderer->wvReleaseFrame_[h],
                                   c.frames, c.retireFloor),
                    c.frames, v.sampleStart[h], v.phaseIdx[h]);
            }
        }
        if ((f & GpuStage::kNeedsCheck) == 0u) {
            // Resident and still valid: the list is all the GPU needs.
            if (kind == GpuStage::kKindSustained) {
                *listOut++ = h;
            } else {
                *envListOut++ = h;
            }
            continue;
        }
        // A row without a play index (UINT32_MAX) can't be told apart from its
        // successor on the same handle, so it re-uploads every block.  The
        // kind also keys residency: held and released envelope rows carry
        // different statics under one play index.
        const uint32_t stamp = v.playIndex[h];
        if (kind == GpuStage::kKindSustained) {
            *listOut++ = h;
            if (stamp != UINT32_MAX && resident[h] == stamp &&
                residentKind[h] == kind) {
                continue;
            }
            resident[h] = stamp;
            residentKind[h] = kind;
            gpu::UploadRecord& r = scratch[uploads++];
            r.handle = h;
            r.words[0] = v.sampleStart[h] |
                         (v.filterEnabled[h] != 0u ? gpu::kFilterFlag : 0u);
            r.words[1] = v.relLoopS[h];
            r.words[2] = v.relLoopE[h];
            const uint64_t stepFx = phasefx::FromFloat(v.phaseIncs[h]);
            r.words[3] = phasefx::Index(stepFx);
            r.words[4] = phasefx::Frac(stepFx);
            r.words[5] = v.phaseFrac[h];
            r.phaseIdx = v.phaseIdx[h];
            r.z1 = v.filterZ1[h];
            r.z2 = v.filterZ2[h];
            r.words[6] = 0u;
            std::memcpy(&r.words[7], &v.renderGainL[h], sizeof(float));
            std::memcpy(&r.words[8], &v.renderGainR[h], sizeof(float));
            std::memcpy(&r.words[9], &v.filterA0[h], sizeof(float));
            std::memcpy(&r.words[10], &v.filterB1[h], sizeof(float));
            std::memcpy(&r.words[11], &v.filterB2[h], sizeof(float));
            continue;
        }
        const bool released =
            v.state[h] == static_cast<uint8_t>(VoiceState::Releasing);
        const uint32_t stage0 = released ? 0u : v.envelopeStage[h];
        *envListOut++ = h;
        const uint8_t envKind = released ? 3u : 2u;
        const bool timeline = c.timelineOk && renderer->GpuRowHasTimeline(h);
        if (!timeline && stamp != UINT32_MAX && resident[h] == stamp &&
            residentKind[h] == envKind) {
            continue;
        }
        // A row with a timeline is uploaded every block and never resident.
        resident[h] = timeline ? UINT32_MAX : stamp;
        residentKind[h] = envKind;
        gpu::EnvUploadRecord& r = envScratch[envUploads++];
        r.handle = h;
        r.dyn[0] = v.phaseIdx[h];
        r.dyn[8] = v.phaseFrac[h];
        std::memcpy(&r.dyn[1], &v.filterZ1[h], sizeof(float));
        std::memcpy(&r.dyn[2], &v.filterZ2[h], sizeof(float));
        std::memcpy(&r.dyn[3], &v.currentGain[h], sizeof(float));
        r.dyn[4] = stage0;
        r.dyn[5] = v.attackSamplesRemaining[h];
        r.dyn[6] = v.decaySamplesRemaining[h];
        r.dyn[7] = v.releaseSamplesRemaining[h];
        r.words[0] = v.sampleStart[h];
        r.words[1] = (v.filterEnabled[h] != 0u ? gpu::kEnvFlagFilter : 0u) |
                     (v.loopEnabled[h] != 0u ? gpu::kEnvFlagLoop : 0u);
        r.words[2] = v.relEnd[h];
        r.words[3] = v.relLoopS[h];
        r.words[4] = v.relLoopE[h];
        {
            const uint64_t stepFx = phasefx::FromFloat(v.phaseIncs[h]);
            r.words[5] = phasefx::Index(stepFx);
            r.words[6] = phasefx::Frac(stepFx);
        }
        r.words[7] = 0u;
        std::memcpy(&r.words[8], &v.mixGainL[h], sizeof(float));
        std::memcpy(&r.words[9], &v.mixGainR[h], sizeof(float));
        std::memcpy(&r.words[10], &v.targetGain[h], sizeof(float));
        std::memcpy(&r.words[11], &v.sustainLevel[h], sizeof(float));
        std::memcpy(&r.words[12], &v.attackGainStep[h], sizeof(float));
        std::memcpy(&r.words[13], &v.decaySlope[h], sizeof(float));
        std::memcpy(&r.words[14], &v.releaseDecay[h], sizeof(float));
        std::memcpy(&r.words[15], &v.filterA0[h], sizeof(float));
        std::memcpy(&r.words[16], &v.filterB1[h], sizeof(float));
        std::memcpy(&r.words[17], &v.filterB2[h], sizeof(float));
        r.words[18] = 0u;
        r.words[19] = 0u;
        r.timeline[0] = 0u;
        r.timeline[1] = gpu::kNoReleaseFrame;
        r.timeline[2] = 0u;
        if (timeline) {
            // Frames before the start render nothing; at the release frame
            // the row flips to its release.  A held sustained loop renders as
            // the sustained span until then.
            ++timelineRows;
            const uint32_t startFrame = renderer->wvStartFrame_[h];
            r.timeline[0] = startFrame == UINT32_MAX ? 0u : startFrame;
            r.timeline[1] = renderer->wvReleaseFrame_[h] == UINT32_MAX
                ? gpu::kNoReleaseFrame : renderer->wvReleaseFrame_[h];
            uint32_t tlFlags = gpu::kTlActive;
            if (ClassifyWholeVoiceRow(v, h) == VoiceRenderClass::SustainedLoop) {
                tlFlags |= gpu::kTlPreSustained;
                std::memcpy(&r.words[18], &v.renderGainL[h], sizeof(float));
                std::memcpy(&r.words[19], &v.renderGainR[h], sizeof(float));
            }
            if (v.loopMode[h] == 3u) tlFlags |= gpu::kTlClearLoop;
            r.timeline[2] = tlFlags;
        }
    }
    uint32_t* bits = stage.JobKeyBits(job);
    bits[0] = bits[2] = 0xFFFFFFFFu;
    bits[1] = bits[3] = 0u;
    for (const uint32_t* k = keyFirst; k < keyOut; ++k) {
        bits[0] &= *k;
        bits[1] |= *k;
    }
    for (const uint32_t* k = envKeyFirst; k < envKeyOut; ++k) {
        bits[2] &= *k;
        bits[3] |= *k;
    }
    stage.JobUploadCount()[job] = uploads;
    stage.JobEnvUploadCount()[job] = envUploads;
    stage.JobTimelineCount()[job] = timelineRows;
}

// Runs one pass over the pool (or inline when the pool refuses).
inline void RenderScalar::RunGpuPass(GpuPassContext& ctx, float* outputLeft,
                                     float* outputRight) {
    bool dispatched = false;
    const uint32_t jobs = ctx.jobEnd - ctx.jobFirst;
    if (jobs >= 2u && workerPool_ != nullptr) {
        dispatched = workerPool_->ExecuteIndexed(
            jobs, 1u, outputLeft, outputRight, &GpuPassThunk, &ctx,
            nullptr, nullptr);
    }
    if (!dispatched) {
        for (uint32_t job = 0u; job < jobs; ++job)
            GpuPassThunk(job, IndexedJobMix{}, 1u, &ctx);
    }
}

// Writes the handle-order rows[0, count) to dst in submit order, ordered by
// their keys (pass 2 wrote them; see GpuStage::RegionKey and EnvKey), and
// inv[k] = base + the position row k landed at.  Big lists go through the
// worker pool: four short dispatches (keys + digit-0 histogram, scatter,
// digit-1 histogram, scatter) with a serial prefix over jobs x 4096 counters
// between them.  Small lists, sorting off and a missing pool use
// GpuStage::SortRows.  Stable, so equal keys keep handle order.
inline void RenderScalar::SortGpuRows(GpuPassContext& ctx, const uint32_t* rows,
                                      const uint32_t* keys, uint32_t* dst,
                                      uint32_t* inv, uint32_t base, uint32_t count,
                                      float* outputLeft, float* outputRight) {
    GpuStage& stage = *ctx.stage;
    uint32_t jobs = 1u;
    if (workerPool_ != nullptr) {
        jobs = (std::min)((std::min)(workerPool_->GetThreadCount(),
                                     workerPool_->GetJobCapacity()),
                          GpuStage::kMaxJobs);
        jobs = (std::min)(jobs, count / 8192u);
    }
    if (jobs < 2u || !stage.SortByRegion() || count > stage.SortCapacity()) {
        stage.SortRows(rows, keys, dst, inv, base, count);
        return;
    }
    const uint64_t start = GpuStage::NowMicros();
    ctx.jobFirst = 0u;
    ctx.jobEnd = jobs;
    ctx.sortCount = count;
    ctx.sortBase = base;
    ctx.sortSrc = rows;
    ctx.sortDst = dst;
    ctx.sortInv = inv;
    ctx.sortA = stage.SortA();
    ctx.sortB = stage.SortB();
    ctx.sortHist = stage.SortHist();
    ctx.sortKeys = keys;
    // Turns the per-job counts into start offsets: bucket-major, job-minor, so
    // earlier jobs' elements precede later jobs' within a bucket (stable).
    auto prefix = [&]() {
        uint32_t total = 0u;
        for (uint32_t d = 0u; d < GpuStage::kSortBuckets; ++d) {
            for (uint32_t j = 0u; j < jobs; ++j) {
                uint32_t& c = ctx.sortHist[j * GpuStage::kSortBuckets + d];
                const uint32_t n = c;
                c = total;
                total += n;
            }
        }
    };
    ctx.pass = 4u;
    RunGpuPass(ctx, outputLeft, outputRight);
    prefix();
    ctx.pass = 5u;
    RunGpuPass(ctx, outputLeft, outputRight);
    ctx.pass = 6u;
    RunGpuPass(ctx, outputLeft, outputRight);
    prefix();
    ctx.pass = 7u;
    RunGpuPass(ctx, outputLeft, outputRight);
    stage.AddSortMicros(GpuStage::NowMicros() - start);
}

// Lists the block's GPU rows (the CPU keeps the rest in wvItemHandles_) and
// starts the GPU.  Returns the number of rows the GPU owns this block (0 = CPU only).
// `submitted` is false when rows were partitioned but the submit failed; the
// caller then renders them on the CPU like a late block.
inline uint32_t RenderScalar::TryGpuSubmit(VoiceManager& voices,
                                           const int16_t* sampleData,
                                           uint32_t sampleDataFrames,
                                           float* outputLeft,
                                           float* outputRight,
                                           uint32_t numFrames,
                                           uint32_t activeCount,
                                           float* const* channelBusLeft,
                                           bool& submitted) {
    submitted = false;
    gpuSustainedRows_ = 0u;
    gpuEnvRows_ = 0u;
    gpuSkipRefresh_ = 0u;
    gpuRefreshHandles_.clear();
    GpuStage& stage = *gpuStage_;
    if (!stage.Enabled()) return 0u;
    if (voices.StaticEpoch() != gpuVoiceEpoch_) {
        // Row statics were rewritten outside the plan's op log.
        gpuVoiceEpoch_ = voices.StaticEpoch();
        stage.BumpEpoch();
    }
    GpuStageStats& counters = stage.MutableStats();
    ++counters.considered;
    uint32_t declineReason = 8u;
    if (sampleData == nullptr || numFrames < (std::max)(8u, stage.MinimumFrames()))
        declineReason = 0u;
    else if (channelBusLeft != nullptr) declineReason = 1u;
    else if (voices.v.rot != nullptr) declineReason = 2u;
    else if (wvDecimating_ || wvScalarVibrato_) declineReason = 3u;
    else if (!stage.Prepare(sampleData, sampleDataFrames,
                            voices.v.GetCapacity(), numFrames)) declineReason = 5u;
    // Prepare runs for every block, empty ones included: it binds the context
    // to this thread, sizes the buffers and uploads the sample store, which
    // takes long enough to be heard when it waits for the first note (a shard
    // that is silent for a while paid it on its first note-on).  Once armed it
    // only compares a few fields.
    else if (activeCount < stage.MinimumVoices()) declineReason = 4u;
    if (declineReason != 8u) {
        // CPU-only block: rows may change under a resident copy.
        ++counters.declined[declineReason];
        counters.declinedRows += activeCount;
        // An empty block has no row a resident copy could go stale under.
        if (activeCount != 0u) stage.BumpEpoch();
        return 0u;
    }
    // The residency check reads play indices from the compact copy.
    voices.EnablePlayStamps();
    stage.LatchStaging();
    gpuChanCheck_ = wvChanOpStart_[0] != wvChanOpStart_[kChannelCount + 1u];
    for (uint32_t ch = 0u; ch < kChannelCount; ++ch)
        gpuChanCheck_ = gpuChanCheck_ || wvChanVibratoActive_[ch];
    GpuPassContext ctx{};
    ctx.renderer = this;
    ctx.voices = &voices;
    ctx.stage = &stage;
    ctx.activeCount = activeCount;
    ctx.storeFrames = sampleDataFrames;
    ctx.stagedPending = voices.StagedPending();
    ctx.timelineOk = stage.SupportsTimeline();
    ctx.frames = numFrames;
    ctx.retireFloor = VoiceRetireThreshold();
    ctx.capacity = voices.v.GetCapacity();
    // Mark the block's rows by handle: the passes walk handles in ascending
    // order and pick these out.
    {
        uint8_t* flags = stage.Flags();
        std::memset(flags, 0, ctx.capacity);
        const uint32_t* active = voices.activeList_;
        for (uint32_t i = 0u; i < activeCount; ++i)
            flags[active[i]] = GpuStage::kMember;
    }
    // A big block is classified, packed and submitted part by part: the GPU
    // starts on part 0 after a fraction of the CPU passes and the CPU keeps
    // packing the next part (and scattering the previous one) while it runs.
    // Part p owns the jobs [p * jobsPerPart, (p + 1) * jobsPerPart) of the
    // handle range; the jobs' outputs are contiguous in every list, so a part
    // is a slice of each.
    const uint32_t parts = activeCount >= stage.SplitMinRows() ? stage.Parts(activeCount) : 1u;
    uint32_t jobsPerPart = 1u;
    if (workerPool_ != nullptr) {
        jobsPerPart = (std::min)(workerPool_->GetThreadCount() * 2u,
                                 workerPool_->GetJobCapacity());
        jobsPerPart = (std::min)(jobsPerPart,
                                 (std::max)(1u, activeCount / parts / 2048u));
    }
    while (parts * jobsPerPart > GpuStage::kMaxJobs) --jobsPerPart;
    ctx.jobCount = parts * jobsPerPart;

    gpuPartCount_ = 0u;
    gpuSubmittedParts_ = 0u;
    uint32_t cpuRun = 0u;
    uint32_t gpuRun = 0u;
    uint32_t envRun = 0u;
    for (uint32_t part = 0u; part < parts; ++part) {
        const uint32_t j0 = part * jobsPerPart;
        const uint32_t j1 = j0 + jobsPerPart;
        const bool last = part + 1u == parts;
        const uint64_t classifyStart = GpuStage::NowMicros();
        ctx.pass = 1u;
        ctx.jobFirst = j0;
        ctx.jobEnd = j1;
        RunGpuPass(ctx, outputLeft, outputRight);
        stage.MutableStats().classifyMicros += GpuStage::NowMicros() - classifyStart;
        const uint32_t sStart = gpuRun;
        const uint32_t eStart = envRun;
        uint32_t partRows = 0u;
        for (uint32_t job = j0; job < j1; ++job) {
            ctx.gpuBase[job] = gpuRun;
            ctx.envBase[job] = envRun;
            partRows += stage.JobMemberCount()[job];
            cpuRun += stage.JobMemberCount()[job] - stage.JobGpuCount()[job] -
                      stage.JobEnvCount()[job];
            gpuRun += stage.JobGpuCount()[job];
            envRun += stage.JobEnvCount()[job];
        }
        // The first part stands for the block: extrapolate its GPU share.
        if (part == 0u && partRows != 0u &&
            static_cast<uint64_t>(gpuRun + envRun) * activeCount / partRows <
                stage.MinimumVoices()) {
            // Too little for the GPU to pay off: everything stays on the CPU.
            ++counters.declined[6];
            counters.declinedRows += activeCount;
            stage.BumpEpoch();
            return 0u;
        }
        gpuPart_[part] = {sStart, gpuRun - sStart, eStart, envRun - eStart};

        const uint64_t packStart = GpuStage::NowMicros();
        ctx.pass = 2u;
        RunGpuPass(ctx, outputLeft, outputRight);
        stage.MutableStats().packMicros += GpuStage::NowMicros() - packStart;

        const uint64_t uploadStart = GpuStage::NowMicros();
        uint32_t uploads = 0u;
        uint32_t envUploads = 0u;
        bool ok = true;
        for (uint32_t job = j0; job < j1 && ok; ++job) {
            const uint32_t begin = static_cast<uint32_t>(
                static_cast<uint64_t>(ctx.capacity) * job / ctx.jobCount);
            const uint32_t count = stage.JobUploadCount()[job];
            const uint32_t envCount = stage.JobEnvUploadCount()[job];
            uploads += count;
            envUploads += envCount;
            stage.MutableStats().timelineRows += stage.JobTimelineCount()[job];
            ok = stage.UploadRows(stage.UploadScratch() + begin, count) &&
                 stage.UploadEnvRows(stage.EnvUploadScratch() + begin, envCount);
        }
        stage.MutableStats().uploadMicros += GpuStage::NowMicros() - uploadStart;
        if (ok && !stage.DeviceSorts()) {
            SortGpuRows(ctx, stage.Order() + sStart, stage.OrderKey() + sStart,
                        stage.List() + sStart,
                        stage.Inv() + sStart, sStart, gpuRun - sStart,
                        outputLeft, outputRight);
            SortGpuRows(ctx, stage.EnvOrder() + eStart, stage.EnvOrderKey() + eStart,
                        stage.EnvList() + eStart,
                        stage.EnvInv() + eStart, eStart, envRun - eStart,
                        outputLeft, outputRight);
        }
        uint32_t keyBits[4] = {0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0u};
        for (uint32_t job = j0; job < j1; ++job) {
            const uint32_t* bits = stage.JobKeyBits(job);
            keyBits[0] &= bits[0];
            keyBits[1] |= bits[1];
            keyBits[2] &= bits[2];
            keyBits[3] |= bits[3];
        }
        ok = ok && stage.SubmitPart(sStart, gpuRun - sStart, eStart,
                                    envRun - eStart, numFrames, uploads,
                                    envUploads, VoiceRetireThreshold(),
                                    part == 0u, last, keyBits[1] & ~keyBits[0],
                                    keyBits[3] & ~keyBits[2]);
        if (!ok) {
            // Nothing has been folded into the SoA yet, so the whole block
            // simply stays on the CPU.
            ++counters.declined[7];
            counters.declinedRows += activeCount;
            stage.Abandon();
            stage.BumpEpoch();
            return 0u;
        }
        ++gpuPartCount_;
        ++gpuSubmittedParts_;
    }
    // The CPU rows, in active-list order (the order they render and mix in
    // without the stage).
    {
        const uint8_t* flags = stage.Flags();
        const uint32_t* active = voices.activeList_;
        uint32_t* cpuOut = stage.CpuRows();
        for (uint32_t i = 0u; i < activeCount; ++i) {
            const uint32_t h = active[i];
            if ((flags[h] & 3u) == 0u) *cpuOut++ = h;
        }
    }
    submitted = true;
    counters.cpuRows += cpuRun;
    gpuSustainedRows_ = gpuRun;
    gpuEnvRows_ = envRun;
    wvItemHandles_ = stage.CpuRows();
    return gpuRun + envRun;
}

// Waits for the GPU part by part and folds its rows into the block (scattering
// one part while the GPU still runs the next), or renders the rows of a late,
// lost or never-submitted part on the CPU.  `cpuCount` is where the GPU rows
// start in wvSliceHandles_: all sustained rows, then all envelope rows.
inline void RenderScalar::FinishGpuRows(VoiceManager& voices,
                                        const int16_t* sampleData,
                                        uint32_t sampleDataFrames,
                                        float* outputLeft, float* outputRight,
                                        uint32_t numFrames, uint32_t gpuCount,
                                        uint32_t cpuCount, bool submitted) {
    (void)submitted;
    (void)cpuCount;
    GpuStage& stage = *gpuStage_;
    VoiceSoA& v = voices.v;
    bool failed = false;
    for (uint32_t part = 0u; part < gpuPartCount_; ++part) {
        const GpuPart& info = gpuPart_[part];
        if (!failed && part < gpuSubmittedParts_ &&
            stage.Collect(numFrames, part) == gpu::Result::Ok) {
            const float* mix = stage.Mix();
            for (uint32_t frame = 0u; frame < numFrames; ++frame) {
                outputLeft[frame] += mix[frame * 2u];
                outputRight[frame] += mix[frame * 2u + 1u];
            }
            const uint64_t scatterStart = GpuStage::NowMicros();
            GpuPassContext ctx{};
            ctx.renderer = this;
            ctx.voices = &voices;
            ctx.stage = &stage;
            ctx.pass = 3u;
            ctx.frames = numFrames;
            ctx.retireFloor = VoiceRetireThreshold();
            ctx.activeCount = cpuCount + gpuCount;
            ctx.cpuCount = cpuCount;
            ctx.sustainedCount = info.sCount;
            ctx.envCount = info.eCount;
            ctx.partSBase = info.sBase;
            ctx.partEBase = info.eBase;
            const uint32_t rows = info.sCount + info.eCount;
            uint32_t jobs = 1u;
            if (workerPool_ != nullptr) {
                jobs = (std::min)((std::min)(workerPool_->GetThreadCount() * 2u,
                                             workerPool_->GetJobCapacity()),
                                  GpuStage::kMaxJobs);
                jobs = (std::min)(jobs, (std::max)(1u, rows / 2048u));
            }
            ctx.jobCount = jobs < 2u ? 1u : jobs;
            ctx.jobFirst = 0u;
            ctx.jobEnd = ctx.jobCount;
            RunGpuPass(ctx, outputLeft, outputRight);
            // Retire frames the envelope kernel found join the block's
            // retirement list (job slot 0; the list is sorted by frame and
            // active position afterwards, so the slot does not matter).
            if (info.eCount != 0u) {
                SpanRetirement* retBuf = wvJobRetirements_;
                uint32_t& retCount = wvJobRetireCounts_[0];
                for (uint32_t job = 0u; job < ctx.jobCount; ++job) {
                    const uint32_t begin =
                        info.eBase + info.eCount * job / ctx.jobCount;
                    const GpuStage::RetireRec* recs =
                        stage.RetireScratch() + begin;
                    const uint32_t n = stage.JobRetireCount()[job];
                    for (uint32_t i = 0u; i < n && retCount < scratchCapacity_;
                         ++i) {
                        retBuf[retCount++] = {
                            recs[i].handle, recs[i].frame,
                            voices.activePosition_[recs[i].handle]};
                    }
                    const uint32_t* crossed = stage.CrossScratch() + begin;
                    gpuRefreshHandles_.insert(gpuRefreshHandles_.end(), crossed,
                                              crossed + stage.JobCrossCount()[job]);
                }
            }
            stage.MutableStats().scatterMicros +=
                GpuStage::NowMicros() - scatterStart;
            continue;
        }
        if (!failed) {
            // Late, lost or never submitted: parts already folded in stay (the
            // SoA holds their new state); this part and every later one still
            // hold the pre-block state, so the CPU kernels reproduce them
            // exactly.  The GPU copy of every row is now one block ahead of
            // (or unrelated to) the SoA, so nothing stays resident.
            failed = true;
            stage.Abandon();
            stage.BumpEpoch();
        }
        const IndexedJobMix mix{outputLeft, outputRight, nullptr, nullptr};
        const bool device = stage.DeviceSorts();
        const uint32_t* sRows = (device ? stage.Order() : stage.List()) + info.sBase;
        for (uint32_t offset = 0u; offset < info.sCount; offset += 256u) {
            const uint32_t n = (std::min)(256u, info.sCount - offset);
            if (RenderWholeVoiceBatch(v, voices, sRows + offset, n,
                                      VoiceRenderClass::SustainedLoop, sampleData,
                                      sampleDataFrames, mix, 0u, numFrames, 0u)) {
                continue;
            }
            for (uint32_t i = 0u; i < n; ++i) {
                RenderWholeVoiceSegment(v, &voices, sRows[offset + i], sampleData,
                                        sampleDataFrames, outputLeft, outputRight,
                                        0u, numFrames, true, 0u, 0.0f, 1.0f, false);
            }
        }
        const uint32_t* eRows = (device ? stage.EnvOrder() : stage.EnvList()) + info.eBase;
        for (uint32_t i = 0u; i < info.eCount; ++i) {
            if (GpuRowHasTimeline(eRows[i])) {
                // Start/release frames split the block: the CPU row timeline
                // renders it (retirements join job slot 0's list).
                RenderWholeVoiceRow(voices, eRows[i], sampleData,
                                    sampleDataFrames, outputLeft, outputRight,
                                    numFrames, 0u);
                continue;
            }
            RenderWholeVoiceSegment(v, &voices, eRows[i], sampleData,
                                    sampleDataFrames, outputLeft, outputRight,
                                    0u, numFrames, true, 0u, 0.0f, 1.0f, false);
        }
    }
    if (failed) {
        // Crossings of folded parts are covered by refreshing every row.
        gpuRefreshHandles_.clear();
        gpuSkipRefresh_ = 0u;
        wvItemHandles_ = wvSliceHandles_;
    } else {
        gpuSkipRefresh_ = gpuCount;
    }
}

#endif  // SVMS_GPU_STAGE
