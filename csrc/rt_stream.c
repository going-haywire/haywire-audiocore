/* Streams: a ring, the counters, and the device callbacks. See haywire_audiocore.h. */
#include "haywire_audiocore.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static void yield_thread(void) { SwitchToThread(); }
#else
#include <sched.h>
static void yield_thread(void) { sched_yield(); }
#endif

#include "rt_adc.h"
#include "rt_atomic.h"
#include "rt_clock.h"
#include "rt_ring.h"

enum { RT_INPUT = 1, RT_OUTPUT = 2, RT_MIXER = 3 };

struct rt_stream {
    int direction;
    uint32_t channels;
    uint32_t block_frames; /* input: frames rt_input_read moves at a time */
    rt_ring ring;

    /* The callback's own state: only the callback touches it while the stream runs. */
    rt_adc_gaps gaps;
    uint64_t last_start_ns; /* 0 before a first callback */
    int played;             /* output: something played since the start */

    /* JACK */
    rt_jack_port_get_buffer port_get_buffer;
    void **ports;   /* one per channel */
    float **planes; /* the callback's scratch: one buffer per channel */

    rt_atomic_u64 ran_dry; /* output: set by the callback, taken by rt_output_ran_dry */

    /* Mixer: a fixed table of output streams (their addresses, 0 for a free slot), and the
       callback's sequence, odd while a callback runs (rt_mixer_remove waits on it). */
    uint32_t slot_count;
    rt_atomic_u64 *slots;
    rt_atomic_u64 sequence;

    rt_atomic_u64 frames_delivered;
    rt_atomic_u64 ring_dropped_frames;
    rt_atomic_u64 adc_missed_frames;
    rt_atomic_u64 overflows;
    rt_atomic_u64 callbacks;
    rt_atomic_u64 cb_max_ns;
    rt_atomic_u64 cb_gap_max_ns;
    rt_atomic_u64 ring_high_water;
    rt_atomic_u64 period_frames;
};

int rt_abi_version(void) { return RT_ABI_VERSION; }

/* A stream; a mixer (ring_frames 0) has no ring: its ring stays empty, with no room. */
static rt_stream *stream_new(int direction, uint32_t channels, double sample_rate,
                             uint32_t ring_frames, uint32_t block_frames) {
    if (channels == 0 || block_frames == 0) return NULL;
    if (ring_frames == 0 && direction != RT_MIXER) return NULL;
    rt_stream *s = (rt_stream *)calloc(1, sizeof *s);
    if (s == NULL) return NULL;
    s->direction = direction;
    s->channels = channels;
    s->block_frames = block_frames;
    rt_adc_init(&s->gaps, sample_rate);
    s->ports = (void **)calloc(channels, sizeof(void *));
    s->planes = (float **)calloc(channels, sizeof(float *));
    if (s->ports == NULL || s->planes == NULL ||
        (direction != RT_MIXER && rt_ring_init(&s->ring, ring_frames, channels))) {
        rt_stream_free(s);
        return NULL;
    }
    return s;
}

rt_stream *rt_input_new(uint32_t channels, double sample_rate, uint32_t ring_frames,
                        uint32_t block_frames) {
    if (!(sample_rate > 0)) return NULL;
    return stream_new(RT_INPUT, channels, sample_rate, ring_frames, block_frames);
}

rt_stream *rt_output_new(uint32_t channels, uint32_t ring_frames) {
    return stream_new(RT_OUTPUT, channels, 1.0, ring_frames, 1);
}

rt_stream *rt_mixer_new(uint32_t channels, uint32_t max_outputs) {
    if (max_outputs == 0) return NULL;
    rt_stream *s = stream_new(RT_MIXER, channels, 1.0, 0, 1);
    if (s == NULL) return NULL;
    s->slots = (rt_atomic_u64 *)calloc(max_outputs, sizeof(rt_atomic_u64));
    if (s->slots == NULL) {
        rt_stream_free(s);
        return NULL;
    }
    s->slot_count = max_outputs;
    return s;
}

int rt_mixer_add(rt_stream *mixer, rt_stream *output) {
    if (mixer == NULL || output == NULL || mixer->direction != RT_MIXER ||
        output->direction != RT_OUTPUT || output->channels != mixer->channels)
        return -1;
    uint64_t address = (uint64_t)(uintptr_t)output;
    uint32_t free_slot = mixer->slot_count;
    for (uint32_t i = 0; i < mixer->slot_count; i++) {
        uint64_t held = rt_load_seq(&mixer->slots[i]);
        if (held == address) return -1;
        if (held == 0 && free_slot == mixer->slot_count) free_slot = i;
    }
    if (free_slot == mixer->slot_count) return -1;
    /* Nothing from a time before this mixer plays it: the first short period is no running dry. */
    output->played = 0;
    rt_store_seq(&mixer->slots[free_slot], address);
    return 0;
}

int rt_mixer_remove(rt_stream *mixer, rt_stream *output) {
    if (mixer == NULL || output == NULL || mixer->direction != RT_MIXER) return -1;
    uint64_t address = (uint64_t)(uintptr_t)output;
    uint32_t i = 0;
    while (i < mixer->slot_count && rt_load_seq(&mixer->slots[i]) != address) i++;
    if (i == mixer->slot_count) return -1;
    rt_store_seq(&mixer->slots[i], 0);
    /* A callback that began before the slot was cleared may still read the output: wait for it
       to end. One that begins after sees the slot empty. (Both sides are sequentially consistent:
       either this load sees the callback's begin, or the callback's load sees the cleared slot.) */
    uint64_t seen = rt_load_seq(&mixer->sequence);
    if (seen & 1)
        while (rt_load_seq(&mixer->sequence) == seen) yield_thread();
    return 0;
}

void rt_stream_free(rt_stream *s) {
    if (s == NULL) return;
    rt_ring_free(&s->ring);
    free(s->slots);
    free(s->ports);
    free(s->planes);
    free(s);
}

void rt_stream_reset(rt_stream *s) {
    rt_ring_reset(&s->ring);
    rt_adc_reset(&s->gaps);
    s->last_start_ns = 0;
    s->played = 0;
    rt_store_relaxed(&s->ran_dry, 0);
}

void rt_stream_counters(rt_stream *s, rt_counters *out) {
    out->frames_delivered = rt_load_relaxed(&s->frames_delivered);
    out->ring_dropped_frames = rt_load_relaxed(&s->ring_dropped_frames);
    out->adc_missed_frames = rt_load_relaxed(&s->adc_missed_frames);
    out->overflows = rt_load_relaxed(&s->overflows);
    out->callbacks = rt_load_relaxed(&s->callbacks);
    out->cb_max_ns = rt_exchange(&s->cb_max_ns, 0);
    out->cb_gap_max_ns = rt_exchange(&s->cb_gap_max_ns, 0);
    out->ring_high_water = rt_exchange(&s->ring_high_water, 0);
    out->period_frames = rt_load_relaxed(&s->period_frames);
}

uint32_t rt_read_available(const rt_stream *s) { return rt_ring_read_available(&s->ring); }

uint32_t rt_write_available(const rt_stream *s) { return rt_ring_write_available(&s->ring); }

uint32_t rt_input_read(rt_stream *s, float *dst, uint32_t max_frames) {
    uint32_t frames = rt_ring_read_available(&s->ring);
    if (frames > max_frames) frames = max_frames;
    frames -= frames % s->block_frames;
    return rt_ring_read(&s->ring, dst, frames);
}

uint32_t rt_output_write(rt_stream *s, const float *src, uint32_t frames) {
    uint32_t written = rt_ring_write(&s->ring, src, frames);
    rt_fetch_max(&s->ring_high_water, rt_ring_read_available(&s->ring));
    return written;
}

int rt_output_ran_dry(rt_stream *s) { return rt_exchange(&s->ran_dry, 0) != 0; }

void rt_jack_attach(rt_stream *s, rt_jack_port_get_buffer port_get_buffer, void *const *ports) {
    s->port_get_buffer = port_get_buffer;
    memcpy(s->ports, ports, s->channels * sizeof(void *));
}

/* -- the callbacks: copies and atomics, nothing that waits ------------------------------------ */

/* At a callback's start: its count, its period, and the gap since the last one's start. */
static uint64_t callback_begins(rt_stream *s, uint32_t frames) {
    uint64_t now = rt_now_ns();
    if (s->last_start_ns) rt_fetch_max(&s->cb_gap_max_ns, now - s->last_start_ns);
    s->last_start_ns = now;
    rt_fetch_add(&s->callbacks, 1);
    rt_store_relaxed(&s->period_frames, frames);
    rt_fetch_add(&s->frames_delivered, frames);
    return now;
}

static void callback_ends(rt_stream *s, uint64_t start) {
    rt_fetch_max(&s->cb_max_ns, rt_now_ns() - start);
}

/* Input: what the ring took, and the rest counted as dropped. */
static void input_stored(rt_stream *s, uint32_t frames, uint32_t stored) {
    if (stored < frames) rt_fetch_add(&s->ring_dropped_frames, frames - stored);
    rt_fetch_max(&s->ring_high_water, rt_ring_read_available(&s->ring));
}

/* Output: zeros after the frames that played, and ran dry if that was after something played;
   the frames it lacked then are counted. */
static void output_played(rt_stream *s, uint32_t frames, uint32_t played) {
    if (played < frames && s->played) {
        rt_store_relaxed(&s->ran_dry, 1);
        rt_fetch_add(&s->ring_dropped_frames, frames - played);
    }
    if (played > 0) s->played = 1;
}

/* A mixer's output, at the mixer's callback: its count, its period, and what the device asked. */
static void mixed_output_begins(rt_stream *o, uint32_t frames) {
    rt_fetch_add(&o->callbacks, 1);
    rt_store_relaxed(&o->period_frames, frames);
    rt_fetch_add(&o->frames_delivered, frames);
}

/* Mixer: the sum of its outputs into `out` (interleaved, zeroed), each as much as its ring holds.
   Between the sequence's two steps the callback may read the outputs in the slots. */
static void mix_interleaved(rt_stream *m, float *out, uint32_t frames) {
    rt_fetch_add_seq(&m->sequence, 1);
    for (uint32_t i = 0; i < m->slot_count; i++) {
        rt_stream *o = (rt_stream *)(uintptr_t)rt_load_seq(&m->slots[i]);
        if (o == NULL) continue;
        mixed_output_begins(o, frames);
        output_played(o, frames, rt_ring_read_add(&o->ring, out, frames));
    }
    rt_fetch_add_seq(&m->sequence, 1);
}

static void mix_planar(rt_stream *m, float *const *planes, uint32_t frames) {
    rt_fetch_add_seq(&m->sequence, 1);
    for (uint32_t i = 0; i < m->slot_count; i++) {
        rt_stream *o = (rt_stream *)(uintptr_t)rt_load_seq(&m->slots[i]);
        if (o == NULL) continue;
        mixed_output_begins(o, frames);
        output_played(o, frames, rt_ring_read_add_planar(&o->ring, planes, frames));
    }
    rt_fetch_add_seq(&m->sequence, 1);
}

int rt_pa_input_callback(const void *input, void *output, unsigned long frames,
                         const rt_pa_time_info *time_info, unsigned long status_flags,
                         void *user_data) {
    rt_stream *s = (rt_stream *)user_data;
    uint32_t n = (uint32_t)frames;
    uint64_t start = callback_begins(s, n);
    (void)output;
    uint32_t stored;
    if (input != NULL) {
        stored = rt_ring_write(&s->ring, (const float *)input, n);
    } else { /* no input buffer: silence keeps the timeline */
        for (uint32_t c = 0; c < s->channels; c++) s->planes[c] = NULL;
        stored = rt_ring_write_planar(&s->ring, s->planes, n);
    }
    input_stored(s, n, stored);
    if (time_info != NULL) {
        uint64_t missed = rt_adc_missed(&s->gaps, time_info->inputBufferAdcTime, n);
        if (missed) rt_fetch_add(&s->adc_missed_frames, missed);
    }
    if (status_flags & RT_PA_INPUT_OVERFLOW) rt_fetch_add(&s->overflows, 1);
    callback_ends(s, start);
    return RT_PA_CONTINUE;
}

int rt_pa_output_callback(const void *input, void *output, unsigned long frames,
                          const rt_pa_time_info *time_info, unsigned long status_flags,
                          void *user_data) {
    rt_stream *s = (rt_stream *)user_data;
    uint32_t n = (uint32_t)frames;
    uint64_t start = callback_begins(s, n);
    (void)input;
    (void)time_info;
    float *out = (float *)output;
    if (s->direction == RT_MIXER) {
        memset(out, 0, (size_t)n * s->channels * sizeof(float));
        mix_interleaved(s, out, n);
    } else {
        uint32_t played = rt_ring_read(&s->ring, out, n);
        memset(out + (size_t)played * s->channels, 0,
               (size_t)(n - played) * s->channels * sizeof(float));
        output_played(s, n, played);
    }
    if (status_flags & RT_PA_OUTPUT_UNDERFLOW) rt_fetch_add(&s->overflows, 1);
    callback_ends(s, start);
    return RT_PA_CONTINUE;
}

int rt_jack_input_process(uint32_t nframes, void *arg) {
    rt_stream *s = (rt_stream *)arg;
    uint64_t start = callback_begins(s, nframes);
    for (uint32_t c = 0; c < s->channels; c++)
        s->planes[c] = (float *)s->port_get_buffer(s->ports[c], nframes);
    input_stored(s, nframes, rt_ring_write_planar(&s->ring, s->planes, nframes));
    callback_ends(s, start);
    return 0;
}

int rt_jack_output_process(uint32_t nframes, void *arg) {
    rt_stream *s = (rt_stream *)arg;
    uint64_t start = callback_begins(s, nframes);
    for (uint32_t c = 0; c < s->channels; c++)
        s->planes[c] = (float *)s->port_get_buffer(s->ports[c], nframes);
    if (s->direction == RT_MIXER) {
        for (uint32_t c = 0; c < s->channels; c++)
            memset(s->planes[c], 0, (size_t)nframes * sizeof(float));
        mix_planar(s, s->planes, nframes);
    } else {
        uint32_t played = rt_ring_read_planar(&s->ring, s->planes, nframes);
        for (uint32_t c = 0; c < s->channels; c++)
            memset(s->planes[c] + played, 0, (size_t)(nframes - played) * sizeof(float));
        output_played(s, nframes, played);
    }
    callback_ends(s, start);
    return 0;
}

int rt_jack_xrun(void *arg) {
    rt_fetch_add(&((rt_stream *)arg)->overflows, 1);
    return 0;
}

int rt_jack_buffer_size(uint32_t nframes, void *arg) {
    rt_store_relaxed(&((rt_stream *)arg)->period_frames, nframes);
    return 0;
}
