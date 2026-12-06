/*
 * The C unit tests, run by ctest: the ring (wraparound, a concurrent producer and consumer), the
 * ADC gaps from the shared table, and fake devices driving the PortAudio and JACK callbacks.
 *
 *     test_rt <path of adc_gaps.tsv>
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "haywire_audiocore.h"
#include "rt_adc.h"
#include "rt_ring.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef HANDLE thread_t;
static DWORD WINAPI thread_entry(LPVOID arg);
#else
#include <pthread.h>
typedef pthread_t thread_t;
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

#if defined(_WIN32)
static DWORD WINAPI thread_entry(LPVOID arg) {
    (void)arg;
    produce();
    return 0;
}
#else
static void *thread_entry(void *arg) {
    (void)arg;
    produce();
    return NULL;
}
#endif

static void test_ring_concurrent(void) {
    current = "ring concurrent";
    CHECK(rt_ring_init(&conc_ring, CONC_CAP, CONC_CH) == 0);
    thread_t producer;
#if defined(_WIN32)
    producer = CreateThread(NULL, 0, thread_entry, NULL, 0, NULL);
    CHECK(producer != NULL);
#else
    CHECK(pthread_create(&producer, NULL, thread_entry, NULL) == 0);
#endif
    float buf[CONC_CH * 257];
    uint32_t next = 0, n = 257, wrong = 0;
    while (next < CONC_FRAMES) {
        uint32_t got = rt_ring_read(&conc_ring, buf, n);
        if (!matches(buf, next, got, CONC_CH)) wrong++;
        next += got;
        n = n > 1 ? n - 1 : 257;
    }
#if defined(_WIN32)
    WaitForSingleObject(producer, INFINITE);
    CloseHandle(producer);
#else
    pthread_join(producer, NULL);
#endif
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
    if (failures) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
