/* Streams: a ring, the counters, and the device callbacks. See haywire_audiocore.h. */
#include "haywire_audiocore.h"

#include <stdlib.h>
#include <string.h>

#include "rt_adc.h"
#include "rt_atomic.h"
#include "rt_clock.h"
#include "rt_ring.h"

enum { RT_INPUT = 1, RT_OUTPUT = 2 };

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

static rt_stream *stream_new(int direction, uint32_t channels, double sample_rate,
                             uint32_t ring_frames, uint32_t block_frames) {
    if (channels == 0 || ring_frames == 0 || block_frames == 0) return NULL;
    rt_stream *s = (rt_stream *)calloc(1, sizeof *s);
    if (s == NULL) return NULL;
    s->direction = direction;
    s->channels = channels;
    s->block_frames = block_frames;
    rt_adc_init(&s->gaps, sample_rate);
    s->ports = (void **)calloc(channels, sizeof(void *));
    s->planes = (float **)calloc(channels, sizeof(float *));
    if (s->ports == NULL || s->planes == NULL || rt_ring_init(&s->ring, ring_frames, channels)) {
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

void rt_stream_free(rt_stream *s) {
    if (s == NULL) return;
    rt_ring_free(&s->ring);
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

/* Output: zeros after the frames that played, and ran dry if that was after something played. */
static void output_played(rt_stream *s, uint32_t frames, uint32_t played) {
    if (played < frames && s->played) rt_store_relaxed(&s->ran_dry, 1);
    if (played > 0) s->played = 1;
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
    uint32_t played = rt_ring_read(&s->ring, out, n);
    memset(out + (size_t)played * s->channels, 0, (size_t)(n - played) * s->channels * sizeof(float));
    output_played(s, n, played);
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
    uint32_t played = rt_ring_read_planar(&s->ring, s->planes, nframes);
    for (uint32_t c = 0; c < s->channels; c++)
        memset(s->planes[c] + played, 0, (size_t)(nframes - played) * sizeof(float));
    output_played(s, nframes, played);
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
