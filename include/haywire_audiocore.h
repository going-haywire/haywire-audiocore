/*
 * haywire-audiocore: realtime audio callbacks in C, without the GIL.
 *
 * A stream is a lock-free single-producer single-consumer ring of interleaved float32 frames
 * plus a few atomic counters. Its callbacks run on the sound system's realtime thread and only
 * copy: they never allocate, lock, log or call into Python.
 *
 *   input:  device buffer --(callback)--> ring --(rt_input_read, a Python reader thread)--> Line
 *   output: Line --(rt_output_write, a Python thread)--> ring --(callback)--> device buffer
 *
 * The library links neither PortAudio nor JACK. PortAudio's callbacks receive their buffers as
 * arguments; JACK's need jack_port_get_buffer, which Python hands over (rt_jack_attach) from the
 * libjack JACK-Client already loaded. The few PortAudio and JACK types the callbacks take are
 * mirrored below, layout for layout.
 *
 * Threads: a stream's callback runs on one thread (the producer of an input ring, the consumer
 * of an output ring); every other function runs on Python's side, one thread at a time per
 * stream. rt_stream_reset and rt_stream_free only while no callback runs (the stream stopped).
 *
 * Python reads this ABI through haywire_audiocore.CDEF, which must match it declaration for
 * declaration; RT_ABI_VERSION changes with any change to it.
 */
#ifndef HAYWIRE_AUDIOCORE_H
#define HAYWIRE_AUDIOCORE_H

#include <stdint.h>

#if defined(_WIN32)
#  if defined(RT_BUILDING)
#    define RT_API __declspec(dllexport)
#  else
#    define RT_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__)
#  define RT_API __attribute__((visibility("default")))
#else
#  define RT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The version of this ABI; a loader refuses a library whose version it does not know. */
#define RT_ABI_VERSION 1

typedef struct rt_stream rt_stream;

/* What a stream counted. Every field but the last three only grows: the reader takes deltas. */
typedef struct rt_counters {
    /* Frames the callback handled: input, frames the device delivered (the liveness count);
       output, frames the device asked for. */
    uint64_t frames_delivered;
    /* Input: frames dropped because the ring had no room (Python held the GIL longer than the
       ring is deep). */
    uint64_t ring_dropped_frames;
    /* Input through PortAudio: frames the device never delivered, from the gaps in the ADC
       time of consecutive blocks (as haybale-audio's AdcGaps counts them). */
    uint64_t adc_missed_frames;
    /* Device-reported trouble: PortAudio's input overflow and output underflow flags, JACK's
       xruns (rt_jack_xrun). */
    uint64_t overflows;
    /* Calls of the callback. */
    uint64_t callbacks;
    /* The longest callback, in nanoseconds, since the last rt_stream_counters. */
    uint64_t cb_max_ns;
    /* The longest gap between the starts of two callbacks, in nanoseconds, since the last
       rt_stream_counters. */
    uint64_t cb_gap_max_ns;
    /* The ring's highest fill in frames since the last rt_stream_counters. */
    uint64_t ring_high_water;
    /* The device period in frames: the last callback's, or JACK's buffer size callback's. */
    uint64_t period_frames;
} rt_counters;

/* PortAudio's PaStreamCallbackTimeInfo (PaTime is a double). */
typedef struct rt_pa_time_info {
    double inputBufferAdcTime;
    double currentTime;
    double outputBufferDacTime;
} rt_pa_time_info;

/* PortAudio's PaStreamCallbackFlags bits, and the callback's paContinue. */
#define RT_PA_INPUT_UNDERFLOW  0x00000001UL
#define RT_PA_INPUT_OVERFLOW   0x00000002UL
#define RT_PA_OUTPUT_UNDERFLOW 0x00000004UL
#define RT_PA_OUTPUT_OVERFLOW  0x00000008UL
#define RT_PA_CONTINUE 0

/* libjack's jack_port_get_buffer, with jack_port_t opaque. */
typedef void *(*rt_jack_port_get_buffer)(void *port, uint32_t nframes);

/* The ABI version this library implements (RT_ABI_VERSION). */
RT_API int rt_abi_version(void);

/* A new input stream of `channels` interleaved channels at `sample_rate`, with a ring of
   `ring_frames` frames, read in whole blocks of `block_frames` (1: any count). NULL when out of
   memory or an argument is 0. */
RT_API rt_stream *rt_input_new(uint32_t channels, double sample_rate, uint32_t ring_frames,
                               uint32_t block_frames);
/* A new output stream of `channels` interleaved channels with a ring of `ring_frames` frames. */
RT_API rt_stream *rt_output_new(uint32_t channels, uint32_t ring_frames);
RT_API void rt_stream_free(rt_stream *stream);
/* Empty the ring and forget the last block, for a stream started again after a pause: what the
   ring holds is from before it, and the gap is no loss. The counters keep counting. */
RT_API void rt_stream_reset(rt_stream *stream);
/* Copy the counters into `out`, and start the three maxima again. */
RT_API void rt_stream_counters(rt_stream *stream, rt_counters *out);

/* Frames the ring holds (input: to read; output: still to play). */
RT_API uint32_t rt_read_available(const rt_stream *stream);
/* Frames the ring has room for. */
RT_API uint32_t rt_write_available(const rt_stream *stream);

/* Input: move up to `max_frames` frames, whole blocks only, into `dst` (interleaved); return the
   frames moved. */
RT_API uint32_t rt_input_read(rt_stream *stream, float *dst, uint32_t max_frames);
/* Output: queue up to `frames` frames of `src` (interleaved); return the frames queued (less when
   the ring is full). */
RT_API uint32_t rt_output_write(rt_stream *stream, const float *src, uint32_t frames);
/* Output: whether the ring ran dry since the last call, after something had played; clears it. */
RT_API int rt_output_ran_dry(rt_stream *stream);

/* JACK: the stream's ports (one per channel, in channel order) and libjack's
   jack_port_get_buffer. Call before the client is activated. */
RT_API void rt_jack_attach(rt_stream *stream, rt_jack_port_get_buffer port_get_buffer,
                           void *const *ports);

/* PortAudio stream callbacks (PaStreamCallback); `user_data` is the rt_stream. Open the stream
   with paFloat32, interleaved, and the stream's channel count. */
RT_API int rt_pa_input_callback(const void *input, void *output, unsigned long frames,
                                const rt_pa_time_info *time_info, unsigned long status_flags,
                                void *user_data);
RT_API int rt_pa_output_callback(const void *input, void *output, unsigned long frames,
                                 const rt_pa_time_info *time_info, unsigned long status_flags,
                                 void *user_data);

/* JACK callbacks; `arg` is the rt_stream. Process (JackProcessCallback), xrun
   (JackXRunCallback), buffer size (JackBufferSizeCallback). */
RT_API int rt_jack_input_process(uint32_t nframes, void *arg);
RT_API int rt_jack_output_process(uint32_t nframes, void *arg);
RT_API int rt_jack_xrun(void *arg);
RT_API int rt_jack_buffer_size(uint32_t nframes, void *arg);

#ifdef __cplusplus
}
#endif

#endif /* HAYWIRE_AUDIOCORE_H */
