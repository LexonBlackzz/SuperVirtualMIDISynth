// The few x86 helpers the engine calls outside its kernels, on ARM.
#pragma once

#if defined(__aarch64__) || defined(__arm__)

#include <cstdint>
#if defined(__arm__)
#include <time.h>
#endif

#define _MM_HINT_T0 3
#define _mm_prefetch(address, hint) __builtin_prefetch(address)

static inline void _mm_pause() { __asm__ volatile("yield"); }

// Only differences of it are used, in statistics.
static inline uint64_t __rdtsc() {
#if defined(__arm__)   // a Cortex-A9 has no counter a program may read
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000000000u + uint64_t(now.tv_nsec);
#else
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
#endif
}

// The one mode the engine sets: 0x8040 flushes denormals to zero, going in and
// coming out.  FPCR.FZ (bit 24) does both; 32-bit ARM calls it FPSCR (and its
// NEON always flushes).
#if defined(__arm__)
static inline unsigned _mm_getcsr() {
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    return (fpscr >> 24) & 1u ? 0x8040u : 0u;
}
static inline void _mm_setcsr(unsigned csr) {
    uint32_t fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    fpscr = csr & 0x8000u ? fpscr | (1u << 24) : fpscr & ~(1u << 24);
    __asm__ volatile("vmsr fpscr, %0" : : "r"(fpscr));
}
#else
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

#endif
