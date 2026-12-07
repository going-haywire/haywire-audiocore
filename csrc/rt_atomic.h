/*
 * 64-bit atomics: GCC and Clang builtins, or MSVC's Interlocked functions (MSVC's C11 atomics
 * still need an experimental switch). All are lock-free on the platforms built (x86_64, arm64).
 *
 * Counters use relaxed order; the ring's indices acquire and release; a mixer's slots and its
 * callback's sequence are sequentially consistent (the handshake of rt_mixer_remove). MSVC's
 * functions are full barriers, stronger than asked.
 */
#ifndef RT_ATOMIC_H
#define RT_ATOMIC_H

#include <stdint.h>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>

typedef volatile __int64 rt_atomic_u64;

static __inline uint64_t rt_load_relaxed(const rt_atomic_u64 *p) {
    return (uint64_t)_InterlockedOr64((volatile __int64 *)p, 0);
}
static __inline uint64_t rt_load_acquire(const rt_atomic_u64 *p) { return rt_load_relaxed(p); }
static __inline void rt_store_relaxed(rt_atomic_u64 *p, uint64_t v) {
    _InterlockedExchange64(p, (__int64)v);
}
static __inline void rt_store_release(rt_atomic_u64 *p, uint64_t v) { rt_store_relaxed(p, v); }
static __inline uint64_t rt_fetch_add(rt_atomic_u64 *p, uint64_t v) {
    return (uint64_t)_InterlockedExchangeAdd64(p, (__int64)v);
}
static __inline uint64_t rt_exchange(rt_atomic_u64 *p, uint64_t v) {
    return (uint64_t)_InterlockedExchange64(p, (__int64)v);
}
static __inline uint64_t rt_load_seq(const rt_atomic_u64 *p) { return rt_load_relaxed(p); }
static __inline void rt_store_seq(rt_atomic_u64 *p, uint64_t v) { rt_store_relaxed(p, v); }
static __inline uint64_t rt_fetch_add_seq(rt_atomic_u64 *p, uint64_t v) { return rt_fetch_add(p, v); }
static __inline int rt_cas(rt_atomic_u64 *p, uint64_t *expected, uint64_t desired) {
    __int64 seen = _InterlockedCompareExchange64(p, (__int64)desired, (__int64)*expected);
    if ((uint64_t)seen == *expected) return 1;
    *expected = (uint64_t)seen;
    return 0;
}

#else

typedef uint64_t rt_atomic_u64;

static inline uint64_t rt_load_relaxed(const rt_atomic_u64 *p) {
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline uint64_t rt_load_acquire(const rt_atomic_u64 *p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline void rt_store_relaxed(rt_atomic_u64 *p, uint64_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}
static inline void rt_store_release(rt_atomic_u64 *p, uint64_t v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
static inline uint64_t rt_fetch_add(rt_atomic_u64 *p, uint64_t v) {
    return __atomic_fetch_add(p, v, __ATOMIC_RELAXED);
}
static inline uint64_t rt_exchange(rt_atomic_u64 *p, uint64_t v) {
    return __atomic_exchange_n(p, v, __ATOMIC_RELAXED);
}
static inline uint64_t rt_load_seq(const rt_atomic_u64 *p) {
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}
static inline void rt_store_seq(rt_atomic_u64 *p, uint64_t v) {
    __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
}
static inline uint64_t rt_fetch_add_seq(rt_atomic_u64 *p, uint64_t v) {
    return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}
static inline int rt_cas(rt_atomic_u64 *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 1, __ATOMIC_RELAXED,
                                       __ATOMIC_RELAXED);
}

#endif

/* Raise *p to v if v is larger. */
static inline void rt_fetch_max(rt_atomic_u64 *p, uint64_t v) {
    uint64_t seen = rt_load_relaxed(p);
    while (v > seen && !rt_cas(p, &seen, v)) {
    }
}

#endif /* RT_ATOMIC_H */
