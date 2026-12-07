/* A monotonic clock in nanoseconds, safe on a realtime thread (no lock, no allocation). */
#ifndef RT_CLOCK_H
#define RT_CLOCK_H

#include <stdint.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static inline uint64_t rt_now_ns(void) {
    static LARGE_INTEGER frequency; /* constant after boot; a race writes the same value */
    LARGE_INTEGER now;
    if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    uint64_t f = (uint64_t)frequency.QuadPart;
    uint64_t t = (uint64_t)now.QuadPart;
    return (t / f) * 1000000000ULL + (t % f) * 1000000000ULL / f;
}

#else
#include <time.h>

static inline uint64_t rt_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

#endif

#endif /* RT_CLOCK_H */
