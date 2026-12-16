// Layout and constants shared by the v4 GPU stage's host code (Gpu.cpp) and its
// shader (Gpu.comp).  Plain #defines so both C++ and GLSL read them; Gpu.cpp
// checks every one against the CPU definitions (Voice.h, Kernel.h, Core.cpp),
// so a change to the voice record or its rules fails the build instead of
// leaving the shader behind.
#ifndef SVMS_CORE_GPU_LAYOUT_H
#define SVMS_CORE_GPU_LAYOUT_H

// Word offsets of the Voice fields (Voice.h).
#define GV_POS 0           // uint64, two words
#define GV_STEP 2
#define GV_BASESTEP 3
#define GV_BENDSCALE 4
#define GV_GAIN 5
#define GV_TARGET 6
#define GV_SUSTAIN 7
#define GV_ATTACKSTEP 8
#define GV_DECAYSLOPE 9
#define GV_RELEASEDECAY 10
#define GV_LEFT 11
#define GV_RELLEFT 12
#define GV_ATTACK 13
#define GV_HOLD 14
#define GV_DECAY 15
#define GV_START 16
#define GV_END 17
#define GV_LOOPSTART 18
#define GV_LOOPEND 19
#define GV_GAINL 20
#define GV_GAINR 21
#define GV_FA0 22
#define GV_FB1 23
#define GV_FB2 24
#define GV_Z1 25
#define GV_Z2 26
#define GV_LEVEL 27
#define GV_BYTES 28        // stage | loop << 8 | channel << 16 | flags << 24
#define GV_VOICE_WORDS 32  // sizeof(Voice) / 4
// The GPU record is a Voice followed by the vibrato fields of VoiceCold.
#define GV_VIBCENTS 32
#define GV_VIBSTEP 33
#define GV_VIBPHASE 34
#define GV_VIBDELAY 35
#define GV_WORDS 36

// Envelope stages (Voice.h Stage) and the flags the render reads.
#define GS_DELAY 0u
#define GS_ATTACK 1u
#define GS_HOLD 2u
#define GS_DECAY 3u
#define GS_SUSTAIN 4u
#define GS_RELEASE 5u
#define GS_DONE 6u
#define GF_FILTER 1u
#define GF_RELEASE_KILLS_LOOP 16u

#define G_NONE 0xffffffffu
#define G_GHOST_FADE 64u        // kGhostFadeFrames
#define G_VIBRATO_WINDOW 64u    // kVibratoWindow

// Per block input, in words.  An item is a voice slot or a ghost; items with
// events this block (and every ghost) come first with an 8-word record, the
// rest are bare slot numbers.
#define GI_EXT_WORDS 8          // index | GI_GHOST, start, startOrdinal, release, end, fadeLeft, flags, 0
#define GI_GHOST 0x80000000u
#define GI_FAST 1u
#define GI_KILL 2u
#define GI_MUTE 4u
// Ghost sources: a voice slot, GI_GHOST | last block's ghost, or GI_INLINE |
// an upload record (a voice launched this block, not on the GPU yet).
#define GI_INLINE 0x40000000u
// Upload records: slot (GI_PATCH | slot = gains only; G_NONE = a ghost
// source only), then GV_WORDS words.
#define GI_PATCH 0x80000000u
#define GI_UPLOAD_WORDS 37
// Channel state (ChanState: semis, ratio, mixL, mixR, depth) and ops (Op:
// frame, ordinal, ChanState).
#define GI_CHAN_WORDS 5
#define GI_OP_WORDS 7
#define G_CHANNELS 16u

// Read back per item: level (float bits), stage | alive << 8.
#define GO_WORDS 2

#define G_GROUP 256u            // threads per workgroup
#define G_TILE 16u              // frames per partial flush
#define G_MAX_SUBGROUPS 8u      // G_GROUP / 32: subgroups must be 32 wide or wider

#endif
