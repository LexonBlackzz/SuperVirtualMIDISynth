// The few x86 helpers the engine calls outside its kernels, on 64-bit ARM.
#pragma once

#if defined(__aarch64__)

#include <cstdint>

#define _MM_HINT_T0 3
#define _mm_prefetch(address, hint) __builtin_prefetch(address)

static inline void _mm_pause() { __asm__ volatile("yield"); }

// Only differences of it are used, in statistics.
static inline uint64_t __rdtsc() {
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

// The one mode the engine sets: 0x8040 flushes denormals to zero, going in and
// coming out.  FPCR.FZ (bit 24) does both.
static inline unsigned _mm_getcsr() {
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return (fpcr >> 24) & 1u ? 0x8040u : 0u;
}
static inline void _mm_setcsr(unsigned csr) {
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr = csr & 0x8000u ? fpcr | (uint64_t(1u) << 24) : fpcr & ~(uint64_t(1u) << 24);
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
}

#endif
