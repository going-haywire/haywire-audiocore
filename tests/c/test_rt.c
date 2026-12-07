/*
 * The C unit tests, run by ctest: the ring (wraparound, a concurrent producer and consumer), the
 * ADC gaps from the shared table, fake devices driving the PortAudio and JACK callbacks, and the
 * mixer (the sum, a ring that runs dry, outputs joining and leaving while the device plays).
 *
 *     test_rt <path of adc_gaps.tsv>
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haywire_audiocore.h"
#include "rt_adc.h"
#include "rt_atomic.h"
#include "rt_ring.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HANDLE thread_t;
#else
#include <pthread.h>
typedef pthread_t thread_t;
#endif

/* A thread running `*fn`; joined by thread_join. */
typedef void (*thread_fn)(void);
#if defined(_WIN32)
static DWORD WINAPI thread_entry(LPVOID arg) {
    (*(thread_fn *)arg)();
    return 0;
}
static int thread_start(thread_t *t, thread_fn *fn) {
    *t = CreateThread(NULL, 0, thread_entry, fn, 0, NULL);
    return *t != NULL ? 0 : -1;
}
static void thread_join(thread_t t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
#else
static void *thread_entry(void *arg) {
    (*(thread_fn *)arg)();
    return NULL;
}
static int thread_start(thread_t *t, thread_fn *fn) {
    return pthread_create(t, NULL, thread_entry, fn);
}
static void thread_join(thread_t t) { pthread_join(t, NULL); }
#endif

static int failures = 0;
static const char *current = "";

#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            fprintf(stderr, "FAIL %s, %s:%d: %s\n", current, __FILE__, __LINE__, #cond); \
            failures++;                                                                \
        }                                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                     \
    do {                                                                                   \
        unsigned long long a_ = (unsigned long long)(a), b_ = (unsigned long long)(b);     \
        if (a_ != b_) {                                                                    \
            fprintf(stderr, "FAIL %s, %s:%d: %s == %s (%llu != %llu)\n", current, __FILE__, \
                    __LINE__, #a, #b, a_, b_);                                             \
            failures++;                                                                    \
        }                                                                                  \
    } while (0)

/* Frame f of channel c carries f * 10 + c. */
static float sample(uint32_t frame, uint32_t channel) { return (float)(frame * 10 + channel); }

static void fill(float *buf, uint32_t first, uint32_t frames, uint32_t channels) {
    for (uint32_t f = 0; f < frames; f++)
        for (uint32_t c = 0; c < channels; c++) buf[f * channels + c] = sample(first + f, c);
}

static int matches(const float *buf, uint32_t first, uint32_t frames, uint32_t channels) {
    for (uint32_t f = 0; f < frames; f++)
        for (uint32_t c = 0; c < channels; c++)
            if (buf[f * channels + c] != sample(first + f, c)) return 0;
    return 1;
}

/* -- the ring ----------------------------------------------------------------------------- */

static void test_ring_basics(void) {
    current = "ring basics";
    rt_ring ring;
    float in[2 * 10], out[2 * 10];
    CHECK(rt_ring_init(&ring, 8, 2) == 0);
    CHECK_EQ(rt_ring_read_available(&ring), 0);
    CHECK_EQ(rt_ring_write_available(&ring), 8);
    fill(in, 0, 10, 2);
    CHECK_EQ(rt_ring_write(&ring, in, 10), 8); /* full: the rest is refused */
    CHECK_EQ(rt_ring_write(&ring, in, 1), 0);
    CHECK_EQ(rt_ring_read_available(&ring), 8);
    CHECK_EQ(rt_ring_read(&ring, out, 3), 3);
    CHECK(matches(out, 0, 3, 2));
    CHECK_EQ(rt_ring_write_available(&ring), 3);
    rt_ring_reset(&ring);
    CHECK_EQ(rt_ring_read_available(&ring), 0);
    CHECK_EQ(rt_ring_read(&ring, out, 1), 0);
    rt_ring_free(&ring);
    CHECK(rt_ring_init(&ring, 0, 2) != 0);
}

static void test_ring_wraparound(void) {
    current = "ring wraparound";
    rt_ring ring;
    enum { CH = 3, CAP = 7 };
    float in[CH * 64], out[CH * 64];
    CHECK(rt_ring_init(&ring, CAP, CH) == 0);
    /* Interleaved: every offset of the wrap, every split of a write against it. */
    uint32_t written = 0, read = 0;
    for (int round = 0; round < 50; round++) {
        uint32_t n = 1 + (uint32_t)(round % CAP);
        fill(in, written, n, CH);
        CHECK_EQ(rt_ring_write(&ring, in, n), n);
        written += n;
        CHECK_EQ(rt_ring_read(&ring, out, n), n);
        CHECK(matches(out, read, n, CH));
        read += n;
    }
    /* Planar: interleave in across the wrap, de-interleave out across it. */
    float planes_in[CH][CAP], planes_out[CH][CAP];
    float *pin[CH], *pout[CH];
    for (int c = 0; c < CH; c++) {
        pin[c] = planes_in[c];
        pout[c] = planes_out[c];
    }
    for (int round = 0; round < 20; round++) {
        uint32_t n = 2 + (uint32_t)(round % (CAP - 1));
        for (uint32_t f = 0; f < n; f++)
            for (int c = 0; c < CH; c++) planes_in[c][f] = sample(written + f, (uint32_t)c);
        CHECK_EQ(rt_ring_write_planar(&ring, pin, n), n);
        written += n;
        CHECK_EQ(rt_ring_read_planar(&ring, pout, n), n);
        int ok = 1;
        for (uint32_t f = 0; f < n; f++)
            for (int c = 0; c < CH; c++) ok &= planes_out[c][f] == sample(read + f, (uint32_t)c);
        CHECK(ok);
        read += n;
    }
    /* A NULL plane is silence. */
    float *silent[CH] = {NULL, pin[1], NULL};
    CHECK_EQ(rt_ring_write_planar(&ring, silent, 2), 2);
    CHECK_EQ(rt_ring_read(&ring, out, 2), 2);
    CHECK(out[0] == 0.0f && out[2] == 0.0f && out[3] == 0.0f && out[5] == 0.0f);
    CHECK(out[1] == planes_in[1][0] && out[4] == planes_in[1][1]);
    rt_ring_free(&ring);
}

/* A producer and a consumer on two threads, in chunks of sizes that keep shifting the wrap. */
enum { CONC_CH = 2, CONC_CAP = 1000, CONC_FRAMES = 2000000 };
static rt_ring conc_ring;

static void produce(void) {
    float buf[CONC_CH * 300];
    uint32_t next = 0, n = 1;
    while (next < CONC_FRAMES) {
        uint32_t want = n < CONC_FRAMES - next ? n : CONC_FRAMES - next;
        fill(buf, next, want, CONC_CH);
        next += rt_ring_write(&conc_ring, buf, want);
        n = n % 299 + 1;
    }
}

static void test_ring_concurrent(void) {
    current = "ring concurrent";
    CHECK(rt_ring_init(&conc_ring, CONC_CAP, CONC_CH) == 0);
    thread_t producer;
    static thread_fn producer_fn = produce;
    CHECK(thread_start(&producer, &producer_fn) == 0);
    float buf[CONC_CH * 257];
    uint32_t next = 0, n = 257, wrong = 0;
    while (next < CONC_FRAMES) {
        uint32_t got = rt_ring_read(&conc_ring, buf, n);
        if (!matches(buf, next, got, CONC_CH)) wrong++;
        next += got;
        n = n > 1 ? n - 1 : 257;
    }
    thread_join(producer);
    CHECK_EQ(wrong, 0);
    CHECK_EQ(next, CONC_FRAMES);
    CHECK_EQ(rt_ring_read_available(&conc_ring), 0);
    rt_ring_free(&conc_ring);
}

/* -- ADC gaps from the shared table ------------------------------------------------------- */

/* Run every row of the table through rt_adc_missed and, beside it, through the PortAudio input
   callback of a stream at the same rate (the counter's delta). */
static void test_adc_table(const char *path) {
    current = "ADC-gap table";
    FILE *table = fopen(path, "r");
    CHECK(table != NULL);
    if (table == NULL) return;
    char line[512];
    int rows = 0, line_no = 0;
    rt_adc_gaps gaps;
    rt_stream *stream = NULL;
    float *block = NULL;
    while (fgets(line, sizeof line, table)) {
        line_no++;
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        if (strncmp(line, "new ", 4) == 0) {
            double rate = strtod(line + 4, NULL);
            rt_adc_init(&gaps, rate);
            rt_stream_free(stream);
            stream = rt_input_new(1, rate, 1 << 16, 1);
            CHECK(stream != NULL);
            continue;
        }
        if (strncmp(line, "reset", 5) == 0) {
            rt_adc_reset(&gaps);
            rt_stream_reset(stream);
            continue;
        }
        char *end;
        double adc = strtod(line, &end);
        unsigned long frames = strtoul(end, &end, 10);
        unsigned long long expected = strtoull(end, &end, 10);
        uint64_t got = rt_adc_missed(&gaps, adc, (uint32_t)frames);
        if (got != expected)
            fprintf(stderr, "  table line %d: %.17g %lu -> %llu, expected %llu\n", line_no, adc,
                    frames, (unsigned long long)got, expected);
        CHECK_EQ(got, expected);

        rt_counters before, after;
        rt_stream_counters(stream, &before);
        block = (float *)realloc(block, frames * sizeof(float));
        memset(block, 0, frames * sizeof(float));
        rt_pa_time_info time = {adc, 0.0, 0.0};
        rt_pa_input_callback(block, NULL, frames, &time, 0, stream);
        rt_stream_counters(stream, &after);
        CHECK_EQ(after.adc_missed_frames - before.adc_missed_frames, expected);
        float drain[1];
        while (rt_input_read(stream, drain, 1)) {
        }
        rows++;
    }
    fclose(table);
    free(block);
    rt_stream_free(stream);
    CHECK(rows >= 20);
}

/* -- fake devices ------------------------------------------------------------------------- */

static void test_pa_input(void) {
    current = "PortAudio input";
    enum { CH = 2 };
    rt_stream *s = rt_input_new(CH, 48000, 1024, 256);
    CHECK(s != NULL);
    float in[CH * 1024], out[CH * 1024];
    rt_pa_time_info time = {0.0, 0.0, 0.0}; /* no ADC time: no gaps */
    fill(in, 0, 300, CH);
    CHECK_EQ(rt_pa_input_callback(in, NULL, 300, &time, 0, s), RT_PA_CONTINUE);
    CHECK_EQ(rt_read_available(s), 300);
    CHECK_EQ(rt_input_read(s, out, 1000), 256); /* whole blocks only */
    CHECK(matches(out, 0, 256, CH));
    CHECK_EQ(rt_input_read(s, out, 1000), 0); /* 44 left: less than a block */
    fill(in, 300, 212, CH);
    rt_pa_input_callback(in, NULL, 212, &time, RT_PA_INPUT_OVERFLOW, s);
    CHECK_EQ(rt_input_read(s, out, 1000), 256);
    CHECK(matches(out, 256, 256, CH));
    CHECK_EQ(rt_input_read(s, out, 100), 0); /* asked for less than a block */

    rt_counters k;
    rt_stream_counters(s, &k);
    CHECK_EQ(k.frames_delivered, 512);
    CHECK_EQ(k.overflows, 1);
    CHECK_EQ(k.callbacks, 2);
    CHECK_EQ(k.period_frames, 212);
    CHECK_EQ(k.ring_dropped_frames, 0);
    CHECK_EQ(k.ring_high_water, 300);
    rt_stream_counters(s, &k);
    CHECK_EQ(k.ring_high_water, 0); /* the maxima start again */
    CHECK_EQ(k.cb_gap_max_ns, 0);

    /* A reader that held the GIL too long: the ring fills, and the rest is counted. */
    for (int i = 0; i < 5; i++) {
        fill(in, 0, 256, CH);
        rt_pa_input_callback(in, NULL, 256, &time, 0, s);
    }
    rt_stream_counters(s, &k);
    CHECK_EQ(rt_read_available(s), 1024);
    CHECK_EQ(k.ring_dropped_frames, 5 * 256 - 1024);
    CHECK_EQ(k.ring_high_water, 1024);

    /* No input buffer: silence keeps the timeline. */
    rt_stream_reset(s);
    CHECK_EQ(rt_read_available(s), 0);
    rt_pa_input_callback(NULL, NULL, 256, &time, 0, s);
    CHECK_EQ(rt_input_read(s, out, 256), 256);
    int silent = 1;
    for (int i = 0; i < CH * 256; i++) silent &= out[i] == 0.0f;
    CHECK(silent);
    rt_stream_free(s);

    CHECK(rt_input_new(0, 48000, 1024, 256) == NULL);
    CHECK(rt_input_new(2, 0, 1024, 256) == NULL);
}

static void test_pa_output(void) {
    current = "PortAudio output";
    enum { CH = 2 };
    rt_stream *s = rt_output_new(CH, 128);
    CHECK(s != NULL);
    float in[CH * 256], dev[CH * 64];
    /* Before anything played, an empty ring is no running dry. */
    memset(dev, 0xff, sizeof dev);
    rt_pa_output_callback(NULL, dev, 64, NULL, 0, s);
    CHECK(dev[0] == 0.0f && dev[CH * 64 - 1] == 0.0f);
    CHECK(!rt_output_ran_dry(s));

    CHECK_EQ(rt_write_available(s), 128);
    fill(in, 0, 200, CH);
    CHECK_EQ(rt_output_write(s, in, 200), 128); /* the ring's room */
    CHECK_EQ(rt_write_available(s), 0);
    rt_pa_output_callback(NULL, dev, 64, NULL, 0, s);
    CHECK(matches(dev, 0, 64, CH));
    CHECK(!rt_output_ran_dry(s));
    rt_pa_output_callback(NULL, dev, 64, NULL, RT_PA_OUTPUT_UNDERFLOW, s);
    CHECK(matches(dev, 64, 64, CH));
    CHECK(!rt_output_ran_dry(s));
    CHECK_EQ(rt_output_write(s, in, 36), 36);
    memset(dev, 0xff, sizeof dev);
    rt_pa_output_callback(NULL, dev, 64, NULL, 0, s);
    CHECK(matches(dev, 0, 36, CH));
    int zeros = 1;
    for (int i = CH * 36; i < CH * 64; i++) zeros &= dev[i] == 0.0f;
    CHECK(zeros);
    CHECK(rt_output_ran_dry(s));
    CHECK(!rt_output_ran_dry(s)); /* taken */

    rt_counters k;
    rt_stream_counters(s, &k);
    CHECK_EQ(k.frames_delivered, 4 * 64);
    CHECK_EQ(k.overflows, 1);
    CHECK_EQ(k.ring_high_water, 128);

    /* Started again: nothing from before plays, and the first dry callback is no running dry. */
    CHECK_EQ(rt_output_write(s, in, 10), 10);
    rt_stream_reset(s);
    CHECK_EQ(rt_read_available(s), 0);
    rt_pa_output_callback(NULL, dev, 64, NULL, 0, s);
    CHECK(!rt_output_ran_dry(s));
    rt_stream_free(s);
}

/* A fake libjack: one buffer per port, the port being a pointer to its buffer. */
static uint32_t asked_frames;
static void *fake_port_get_buffer(void *port, uint32_t nframes) {
    asked_frames = nframes;
    return port;
}

static void test_jack(void) {
    current = "JACK";
    enum { CH = 3, PERIOD = 128 };
    float bufs[CH][PERIOD];
    void *ports[CH];
    for (int c = 0; c < CH; c++) ports[c] = bufs[c];

    rt_stream *in = rt_input_new(CH, 48000, 4 * PERIOD, 64);
    rt_jack_attach(in, fake_port_get_buffer, ports);
    CHECK_EQ(rt_jack_buffer_size(PERIOD, in), 0);
    for (uint32_t f = 0; f < PERIOD; f++)
        for (int c = 0; c < CH; c++) bufs[c][f] = sample(f, (uint32_t)c);
    CHECK_EQ(rt_jack_input_process(PERIOD, in), 0);
    CHECK_EQ(asked_frames, PERIOD);
    float out[CH * PERIOD];
    CHECK_EQ(rt_input_read(in, out, PERIOD), PERIOD);
    CHECK(matches(out, 0, PERIOD, CH)); /* interleaved */
    rt_jack_xrun(in);
    rt_jack_xrun(in);
    rt_counters k;
    rt_stream_counters(in, &k);
    CHECK_EQ(k.overflows, 2);
    CHECK_EQ(k.frames_delivered, PERIOD);
    CHECK_EQ(k.period_frames, PERIOD);
    CHECK_EQ(rt_jack_buffer_size(256, in), 0);
    rt_stream_counters(in, &k);
    CHECK_EQ(k.period_frames, 256);
    rt_stream_free(in);

    rt_stream *outs = rt_output_new(CH, 4 * PERIOD);
    rt_jack_attach(outs, fake_port_get_buffer, ports);
    float src[CH * PERIOD];
    fill(src, 0, 100, CH);
    CHECK_EQ(rt_output_write(outs, src, 100), 100);
    for (int c = 0; c < CH; c++)
        for (int f = 0; f < PERIOD; f++) bufs[c][f] = -1.0f;
    CHECK_EQ(rt_jack_output_process(PERIOD, outs), 0);
    int ok = 1;
    for (uint32_t f = 0; f < PERIOD; f++)
        for (int c = 0; c < CH; c++)
            ok &= bufs[c][f] == (f < 100 ? sample(f, (uint32_t)c) : 0.0f);
    CHECK(ok); /* de-interleaved, then zeros */
    CHECK(!rt_output_ran_dry(outs)); /* short in the first period: nothing had played before */
    CHECK_EQ(rt_jack_output_process(PERIOD, outs), 0);
    CHECK(rt_output_ran_dry(outs));
    rt_stream_free(outs);
}

/* -- the mixer ---------------------------------------------------------------------------- */

/* Output i of a mixer test plays a constant: 2^i on channel 0, a quarter more on each next one. */
static float constant(uint32_t output, uint32_t channel) {
    return (float)(1u << output) + (float)channel * 0.25f;
}

static void write_constant(rt_stream *o, uint32_t output, uint32_t frames, uint32_t channels) {
    float buf[4 * 256];
    for (uint32_t f = 0; f < frames; f++)
        for (uint32_t c = 0; c < channels; c++) buf[f * channels + c] = constant(output, c);
    CHECK_EQ(rt_output_write(o, buf, frames), frames);
}

static void test_mixer_sum(void) {
    current = "mixer sum";
    enum { CH = 2, N = 64 };
    rt_stream *m = rt_mixer_new(CH, 4);
    CHECK(m != NULL);
    CHECK_EQ(rt_read_available(m), 0);
    CHECK_EQ(rt_write_available(m), 0);
    rt_stream *o[3];
    float in[CH * N], dev[CH * N];
    for (uint32_t i = 0; i < 3; i++) {
        o[i] = rt_output_new(CH, 4 * N);
        CHECK_EQ(rt_mixer_add(m, o[i]), 0);
    }
    /* Output 0 plays a ramp, 1 and 2 constants: the device gets their sum. */
    fill(in, 0, N, CH);
    CHECK_EQ(rt_output_write(o[0], in, N), N);
    write_constant(o[1], 1, N, CH);
    write_constant(o[2], 2, N, CH);
    memset(dev, 0xff, sizeof dev);
    CHECK_EQ(rt_pa_output_callback(NULL, dev, N, NULL, 0, m), RT_PA_CONTINUE);
    int ok = 1;
    for (uint32_t f = 0; f < N; f++)
        for (uint32_t c = 0; c < CH; c++)
            ok &= dev[f * CH + c] == sample(f, c) + constant(1, c) + constant(2, c);
    CHECK(ok);
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(rt_read_available(o[i]), 0);

    /* No outputs: silence. */
    for (uint32_t i = 0; i < 3; i++) CHECK_EQ(rt_mixer_remove(m, o[i]), 0);
    memset(dev, 0xff, sizeof dev);
    rt_pa_output_callback(NULL, dev, N, NULL, 0, m);
    int silent = 1;
    for (int i = 0; i < CH * N; i++) silent &= dev[i] == 0.0f;
    CHECK(silent);

    /* JACK: the same sum, de-interleaved into the ports. */
    float bufs[CH][N];
    void *ports[CH];
    for (int c = 0; c < CH; c++) ports[c] = bufs[c];
    rt_jack_attach(m, fake_port_get_buffer, ports);
    CHECK_EQ(rt_mixer_add(m, o[1]), 0);
    CHECK_EQ(rt_mixer_add(m, o[2]), 0);
    write_constant(o[1], 1, N, CH);
    write_constant(o[2], 2, N / 2, CH); /* half a period, then dry */
    for (int c = 0; c < CH; c++)
        for (int f = 0; f < N; f++) bufs[c][f] = -1.0f;
    CHECK_EQ(rt_jack_output_process(N, m), 0);
    ok = 1;
    for (uint32_t f = 0; f < N; f++)
        for (uint32_t c = 0; c < CH; c++)
            ok &= bufs[c][f] == constant(1, c) + (f < N / 2 ? constant(2, c) : 0.0f);
    CHECK(ok);
    for (uint32_t i = 0; i < 3; i++) {
        rt_mixer_remove(m, o[i]);
        rt_stream_free(o[i]);
    }
    rt_stream_free(m);
}

static void test_mixer_dry_output(void) {
    current = "mixer: one output runs dry";
    enum { CH = 2, N = 64 };
    rt_stream *m = rt_mixer_new(CH, 2);
    rt_stream *a = rt_output_new(CH, 8 * N), *b = rt_output_new(CH, 8 * N);
    CHECK_EQ(rt_mixer_add(m, a), 0);
    CHECK_EQ(rt_mixer_add(m, b), 0);
    float dev[CH * N];
    /* b has written nothing yet: its empty ring is no dropout, and a plays on. */
    write_constant(a, 0, 3 * N, CH);
    rt_pa_output_callback(NULL, dev, N, NULL, 0, m);
    CHECK(dev[0] == constant(0, 0) && dev[CH * N - 1] == constant(0, 1));
    CHECK(!rt_output_ran_dry(b));
    /* b plays a quarter period, then runs dry: a's sound is whole, b's dropout is b's alone. */
    write_constant(b, 1, N / 4, CH);
    rt_pa_output_callback(NULL, dev, N, NULL, RT_PA_OUTPUT_UNDERFLOW, m);
    int ok = 1;
    for (uint32_t f = 0; f < N; f++)
        for (uint32_t c = 0; c < CH; c++)
            ok &= dev[f * CH + c] == constant(0, c) + (f < N / 4 ? constant(1, c) : 0.0f);
    CHECK(ok);
    rt_pa_output_callback(NULL, dev, N, NULL, 0, m);
    CHECK(dev[0] == constant(0, 0) && dev[CH * N - 1] == constant(0, 1));
    CHECK(rt_output_ran_dry(b));
    CHECK(!rt_output_ran_dry(a));

    rt_counters ka, kb, km;
    rt_stream_counters(a, &ka);
    rt_stream_counters(b, &kb);
    rt_stream_counters(m, &km);
    CHECK_EQ(ka.ring_dropped_frames, 0);
    /* The rest of b's first period is no dropout (nothing had played before it); the next one is. */
    CHECK_EQ(kb.ring_dropped_frames, N);
    /* Each output counts the mixer's calls, period and frames; the device's flags are the mixer's. */
    CHECK_EQ(ka.callbacks, 3);
    CHECK_EQ(kb.callbacks, 3);
    CHECK_EQ(ka.frames_delivered, 3 * N);
    CHECK_EQ(ka.period_frames, N);
    CHECK_EQ(ka.overflows, 0);
    CHECK_EQ(ka.ring_high_water, 3 * N);
    CHECK_EQ(km.callbacks, 3);
    CHECK_EQ(km.frames_delivered, 3 * N);
    CHECK_EQ(km.period_frames, N);
    CHECK_EQ(km.overflows, 1);
    CHECK_EQ(km.ring_dropped_frames, 0);

    /* Taken out and added again: its first short period is no dropout. */
    CHECK_EQ(rt_mixer_remove(m, b), 0);
    CHECK_EQ(rt_mixer_add(m, b), 0);
    rt_pa_output_callback(NULL, dev, N, NULL, 0, m);
    CHECK(!rt_output_ran_dry(b));
    rt_stream_counters(b, &kb);
    CHECK_EQ(kb.ring_dropped_frames, N);

    rt_mixer_remove(m, a);
    rt_mixer_remove(m, b);
    rt_stream_free(a);
    rt_stream_free(b);
    rt_stream_free(m);
}

static void test_mixer_table(void) {
    current = "mixer table";
    rt_stream *m = rt_mixer_new(2, 2);
    rt_stream *a = rt_output_new(2, 16), *b = rt_output_new(2, 16), *c = rt_output_new(2, 16);
    rt_stream *mono = rt_output_new(1, 16), *in = rt_input_new(2, 48000, 16, 1);
    CHECK_EQ(rt_mixer_add(m, a), 0);
    CHECK_EQ(rt_mixer_add(m, a), -1);    /* in already */
    CHECK_EQ(rt_mixer_add(m, mono), -1); /* other channels */
    CHECK_EQ(rt_mixer_add(m, in), -1);   /* not an output */
    CHECK_EQ(rt_mixer_add(a, b), -1);    /* not a mixer */
    CHECK_EQ(rt_mixer_add(m, b), 0);
    CHECK_EQ(rt_mixer_add(m, c), -1);    /* full */
    CHECK_EQ(rt_mixer_remove(m, c), -1); /* not in it */
    CHECK_EQ(rt_mixer_remove(m, a), 0);
    CHECK_EQ(rt_mixer_remove(m, a), -1);
    CHECK_EQ(rt_mixer_add(m, c), 0); /* the freed slot */
    CHECK_EQ(rt_mixer_remove(a, b), -1);
    CHECK(rt_mixer_new(0, 2) == NULL);
    CHECK(rt_mixer_new(2, 0) == NULL);
    rt_stream_free(m);
    rt_stream_free(a);
    rt_stream_free(b);
    rt_stream_free(c);
    rt_stream_free(mono);
    rt_stream_free(in);
}

/* A fake device thread plays the mixer while the main thread keeps three outputs fed and
   replaces one at a time: taken out, freed, a new one made and added. Each output plays a
   constant (1, 2, 4 on the left), so every frame the device gets is the sum of some of them:
   anything else is a torn or stale read, and a read of a freed output is the sanitizers' to see. */
enum { LIVE_CH = 2, LIVE_PERIOD = 32, LIVE_ROUNDS = 3000 };
static rt_stream *live_mixer;
static rt_atomic_u64 live_stop, live_wrong, live_full, live_periods;

static void live_device(void) {
    float dev[LIVE_CH * LIVE_PERIOD];
    while (!rt_load_acquire(&live_stop)) {
        rt_pa_output_callback(NULL, dev, LIVE_PERIOD, NULL, 0, live_mixer);
        for (uint32_t f = 0; f < LIVE_PERIOD; f++) {
            float left = dev[f * LIVE_CH], right = dev[f * LIVE_CH + 1];
            if (!(left >= 0.0f && left <= 7.0f)) {
                rt_fetch_add(&live_wrong, 1);
                continue;
            }
            int voices = (int)left;
            int count = (voices & 1) + ((voices >> 1) & 1) + ((voices >> 2) & 1);
            if (left != (float)voices || right != left + 0.25f * (float)count)
                rt_fetch_add(&live_wrong, 1);
            if (voices == 7) rt_fetch_add(&live_full, 1);
        }
        rt_fetch_add(&live_periods, 1);
    }
}

static void test_mixer_live(void) {
    current = "mixer: outputs join and leave while the device plays";
    live_mixer = rt_mixer_new(LIVE_CH, 4);
    rt_store_relaxed(&live_stop, 0);
    rt_stream *o[3];
    for (uint32_t i = 0; i < 3; i++) {
        o[i] = rt_output_new(LIVE_CH, 4 * LIVE_PERIOD);
        CHECK_EQ(rt_mixer_add(live_mixer, o[i]), 0);
    }
    thread_t device;
    static thread_fn device_fn = live_device;
    CHECK(thread_start(&device, &device_fn) == 0);
    for (uint32_t round = 0; round < LIVE_ROUNDS; round++) {
        for (uint32_t k = 0; k < 50; k++)
            for (uint32_t i = 0; i < 3; i++) {
                uint32_t room = rt_write_available(o[i]);
                if (room) write_constant(o[i], i, room < 64 ? room : 64, LIVE_CH);
            }
        uint32_t i = round % 3;
        CHECK_EQ(rt_mixer_remove(live_mixer, o[i]), 0);
        rt_stream_free(o[i]);
        o[i] = rt_output_new(LIVE_CH, 4 * LIVE_PERIOD);
        write_constant(o[i], i, 2 * LIVE_PERIOD, LIVE_CH);
        CHECK_EQ(rt_mixer_add(live_mixer, o[i]), 0);
    }
    rt_store_release(&live_stop, 1);
    thread_join(device);
    CHECK_EQ(rt_load_relaxed(&live_wrong), 0);
    CHECK(rt_load_relaxed(&live_periods) > 0);
    CHECK(rt_load_relaxed(&live_full) > 0); /* the three did play together */
    for (uint32_t i = 0; i < 3; i++) {
        rt_mixer_remove(live_mixer, o[i]);
        rt_stream_free(o[i]);
    }
    rt_stream_free(live_mixer);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: test_rt <adc_gaps.tsv>\n");
        return 2;
    }
    current = "ABI";
    CHECK_EQ(rt_abi_version(), RT_ABI_VERSION);
    test_ring_basics();
    test_ring_wraparound();
    test_ring_concurrent();
    test_adc_table(argv[1]);
    test_pa_input();
    test_pa_output();
    test_jack();
    test_mixer_sum();
    test_mixer_dry_output();
    test_mixer_table();
    test_mixer_live();
    if (failures) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
