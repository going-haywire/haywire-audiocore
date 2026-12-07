/*
 * A lock-free single-producer single-consumer ring of interleaved float32 frames.
 *
 * The indices count frames written and read since the ring was made (64-bit, so they never
 * wrap in practice); a frame's place is its index modulo the capacity, which needs not be a
 * power of two. The producer alone stores `write`, the consumer alone stores `read`; each
 * publishes with release and reads the other's with acquire, so the frames a release covers are
 * in place before the index that announces them.
 */
#ifndef RT_RING_H
#define RT_RING_H

#include <stdint.h>

#include "rt_atomic.h"

typedef struct rt_ring {
    float *data;
    uint32_t capacity; /* frames */
    uint32_t channels;
    rt_atomic_u64 write; /* frames written, stored by the producer */
    rt_atomic_u64 read;  /* frames read, stored by the consumer */
} rt_ring;

/* Allocate the ring's memory; 0 on success. */
int rt_ring_init(rt_ring *ring, uint32_t capacity, uint32_t channels);
void rt_ring_free(rt_ring *ring);
/* Empty the ring. Neither side may run meanwhile. */
void rt_ring_reset(rt_ring *ring);

uint32_t rt_ring_read_available(const rt_ring *ring);
uint32_t rt_ring_write_available(const rt_ring *ring);

/* Producer: copy up to `frames` interleaved frames in; return the frames copied. */
uint32_t rt_ring_write(rt_ring *ring, const float *src, uint32_t frames);
/* Producer: interleave up to `frames` frames from one buffer per channel (NULL: silence). */
uint32_t rt_ring_write_planar(rt_ring *ring, float *const *planes, uint32_t frames);
/* Consumer: copy up to `frames` interleaved frames out; return the frames copied. */
uint32_t rt_ring_read(rt_ring *ring, float *dst, uint32_t frames);
/* Consumer: de-interleave up to `frames` frames into one buffer per channel. */
uint32_t rt_ring_read_planar(rt_ring *ring, float *const *planes, uint32_t frames);
/* Consumer: add up to `frames` interleaved frames into `dst` (a mix); return the frames added. */
uint32_t rt_ring_read_add(rt_ring *ring, float *dst, uint32_t frames);
/* Consumer: add up to `frames` frames into one buffer per channel. */
uint32_t rt_ring_read_add_planar(rt_ring *ring, float *const *planes, uint32_t frames);

#endif /* RT_RING_H */
