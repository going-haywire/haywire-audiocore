#include "rt_ring.h"

#include <stdlib.h>
#include <string.h>

int rt_ring_init(rt_ring *ring, uint32_t capacity, uint32_t channels) {
    memset(ring, 0, sizeof *ring);
    if (capacity == 0 || channels == 0) return -1;
    ring->data = (float *)calloc((size_t)capacity * channels, sizeof(float));
    if (ring->data == NULL) return -1;
    ring->capacity = capacity;
    ring->channels = channels;
    return 0;
}

void rt_ring_free(rt_ring *ring) {
    free(ring->data);
    ring->data = NULL;
}

void rt_ring_reset(rt_ring *ring) {
    rt_store_release(&ring->read, rt_load_acquire(&ring->write));
}

uint32_t rt_ring_read_available(const rt_ring *ring) {
    uint64_t read = rt_load_acquire(&ring->read);
    uint64_t write = rt_load_acquire(&ring->write);
    return (uint32_t)(write - read);
}

uint32_t rt_ring_write_available(const rt_ring *ring) {
    return ring->capacity - rt_ring_read_available(ring);
}

/* The frames of the ring from index `start`, `frames` long, as up to two runs of the buffer. */
typedef struct rt_span {
    float *first;
    uint32_t first_frames;
    float *second; /* the buffer's start, after the wraparound */
    uint32_t second_frames;
} rt_span;

static rt_span span(const rt_ring *ring, uint64_t start, uint32_t frames) {
    rt_span s;
    uint32_t at = (uint32_t)(start % ring->capacity);
    uint32_t to_end = ring->capacity - at;
    s.first = ring->data + (size_t)at * ring->channels;
    s.first_frames = frames < to_end ? frames : to_end;
    s.second = ring->data;
    s.second_frames = frames - s.first_frames;
    return s;
}

uint32_t rt_ring_write(rt_ring *ring, const float *src, uint32_t frames) {
    uint64_t write = rt_load_relaxed(&ring->write);
    uint64_t read = rt_load_acquire(&ring->read);
    uint32_t room = ring->capacity - (uint32_t)(write - read);
    if (frames > room) frames = room;
    if (frames == 0) return 0;
    rt_span s = span(ring, write, frames);
    size_t frame_bytes = (size_t)ring->channels * sizeof(float);
    memcpy(s.first, src, s.first_frames * frame_bytes);
    if (s.second_frames)
        memcpy(s.second, src + (size_t)s.first_frames * ring->channels,
               s.second_frames * frame_bytes);
    rt_store_release(&ring->write, write + frames);
    return frames;
}

static void interleave(float *dst, float *const *planes, uint32_t channels, uint32_t offset,
                       uint32_t frames) {
    for (uint32_t c = 0; c < channels; c++) {
        const float *plane = planes[c];
        float *out = dst + c;
        if (plane == NULL) {
            for (uint32_t f = 0; f < frames; f++, out += channels) *out = 0.0f;
        } else {
            plane += offset;
            for (uint32_t f = 0; f < frames; f++, out += channels) *out = plane[f];
        }
    }
}

uint32_t rt_ring_write_planar(rt_ring *ring, float *const *planes, uint32_t frames) {
    uint64_t write = rt_load_relaxed(&ring->write);
    uint64_t read = rt_load_acquire(&ring->read);
    uint32_t room = ring->capacity - (uint32_t)(write - read);
    if (frames > room) frames = room;
    if (frames == 0) return 0;
    rt_span s = span(ring, write, frames);
    interleave(s.first, planes, ring->channels, 0, s.first_frames);
    if (s.second_frames)
        interleave(s.second, planes, ring->channels, s.first_frames, s.second_frames);
    rt_store_release(&ring->write, write + frames);
    return frames;
}

uint32_t rt_ring_read(rt_ring *ring, float *dst, uint32_t frames) {
    uint64_t read = rt_load_relaxed(&ring->read);
    uint64_t write = rt_load_acquire(&ring->write);
    uint32_t held = (uint32_t)(write - read);
    if (frames > held) frames = held;
    if (frames == 0) return 0;
    rt_span s = span(ring, read, frames);
    size_t frame_bytes = (size_t)ring->channels * sizeof(float);
    memcpy(dst, s.first, s.first_frames * frame_bytes);
    if (s.second_frames)
        memcpy(dst + (size_t)s.first_frames * ring->channels, s.second,
               s.second_frames * frame_bytes);
    rt_store_release(&ring->read, read + frames);
    return frames;
}

static void deinterleave(float *const *planes, const float *src, uint32_t channels,
                         uint32_t offset, uint32_t frames) {
    for (uint32_t c = 0; c < channels; c++) {
        float *plane = planes[c] + offset;
        const float *in = src + c;
        for (uint32_t f = 0; f < frames; f++, in += channels) plane[f] = *in;
    }
}

uint32_t rt_ring_read_planar(rt_ring *ring, float *const *planes, uint32_t frames) {
    uint64_t read = rt_load_relaxed(&ring->read);
    uint64_t write = rt_load_acquire(&ring->write);
    uint32_t held = (uint32_t)(write - read);
    if (frames > held) frames = held;
    if (frames == 0) return 0;
    rt_span s = span(ring, read, frames);
    deinterleave(planes, s.first, ring->channels, 0, s.first_frames);
    if (s.second_frames)
        deinterleave(planes, s.second, ring->channels, s.first_frames, s.second_frames);
    rt_store_release(&ring->read, read + frames);
    return frames;
}

static void add_into(float *dst, const float *src, size_t samples) {
    for (size_t i = 0; i < samples; i++) dst[i] += src[i];
}

uint32_t rt_ring_read_add(rt_ring *ring, float *dst, uint32_t frames) {
    uint64_t read = rt_load_relaxed(&ring->read);
    uint64_t write = rt_load_acquire(&ring->write);
    uint32_t held = (uint32_t)(write - read);
    if (frames > held) frames = held;
    if (frames == 0) return 0;
    rt_span s = span(ring, read, frames);
    add_into(dst, s.first, (size_t)s.first_frames * ring->channels);
    if (s.second_frames)
        add_into(dst + (size_t)s.first_frames * ring->channels, s.second,
                 (size_t)s.second_frames * ring->channels);
    rt_store_release(&ring->read, read + frames);
    return frames;
}

static void deinterleave_add(float *const *planes, const float *src, uint32_t channels,
                             uint32_t offset, uint32_t frames) {
    for (uint32_t c = 0; c < channels; c++) {
        float *plane = planes[c] + offset;
        const float *in = src + c;
        for (uint32_t f = 0; f < frames; f++, in += channels) plane[f] += *in;
    }
}

uint32_t rt_ring_read_add_planar(rt_ring *ring, float *const *planes, uint32_t frames) {
    uint64_t read = rt_load_relaxed(&ring->read);
    uint64_t write = rt_load_acquire(&ring->write);
    uint32_t held = (uint32_t)(write - read);
    if (frames > held) frames = held;
    if (frames == 0) return 0;
    rt_span s = span(ring, read, frames);
    deinterleave_add(planes, s.first, ring->channels, 0, s.first_frames);
    if (s.second_frames)
        deinterleave_add(planes, s.second, ring->channels, s.first_frames, s.second_frames);
    rt_store_release(&ring->read, read + frames);
    return frames;
}
