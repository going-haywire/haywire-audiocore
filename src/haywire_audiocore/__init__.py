"""Where the haywire-audiocore library is, and what it exports.

The package has no Python API of its own: ``haybale-audio`` opens the library with cffi in ABI
mode, ``ffi.cdef(CDEF)`` then ``ffi.dlopen(library_path())``, and refuses it unless
``lib.rt_abi_version()`` is ``ABI_VERSION``. Nothing here imports cffi.

``adc_gaps.tsv`` beside this file is the ADC-gap table that the C library's tests and
haybale-audio's ``AdcGaps`` agree on (``importlib.resources``).
"""

from __future__ import annotations

import sys
from pathlib import Path

__all__ = ["ABI_VERSION", "CDEF", "library_path"]

#: The ABI this package's library implements and ``CDEF`` declares (``RT_ABI_VERSION``).
ABI_VERSION = 2

#: The library's declarations for ``cffi.FFI.cdef``: ``include/haywire_audiocore.h``, declaration
#: for declaration, without its comments and preprocessor lines.
CDEF = """
typedef struct rt_stream rt_stream;

typedef struct rt_counters {
    uint64_t frames_delivered;
    uint64_t ring_dropped_frames;
    uint64_t adc_missed_frames;
    uint64_t overflows;
    uint64_t callbacks;
    uint64_t cb_max_ns;
    uint64_t cb_gap_max_ns;
    uint64_t ring_high_water;
    uint64_t period_frames;
} rt_counters;

typedef struct rt_pa_time_info {
    double inputBufferAdcTime;
    double currentTime;
    double outputBufferDacTime;
} rt_pa_time_info;

typedef void *(*rt_jack_port_get_buffer)(void *port, uint32_t nframes);

int rt_abi_version(void);

rt_stream *rt_input_new(uint32_t channels, double sample_rate, uint32_t ring_frames,
                        uint32_t block_frames);
rt_stream *rt_output_new(uint32_t channels, uint32_t ring_frames);
rt_stream *rt_mixer_new(uint32_t channels, uint32_t max_outputs);
int rt_mixer_add(rt_stream *mixer, rt_stream *output);
int rt_mixer_remove(rt_stream *mixer, rt_stream *output);
void rt_stream_free(rt_stream *stream);
void rt_stream_reset(rt_stream *stream);
void rt_stream_counters(rt_stream *stream, rt_counters *out);

uint32_t rt_read_available(const rt_stream *stream);
uint32_t rt_write_available(const rt_stream *stream);
uint32_t rt_input_read(rt_stream *stream, float *dst, uint32_t max_frames);
uint32_t rt_output_write(rt_stream *stream, const float *src, uint32_t frames);
int rt_output_ran_dry(rt_stream *stream);

void rt_jack_attach(rt_stream *stream, rt_jack_port_get_buffer port_get_buffer,
                    void *const *ports);

int rt_pa_input_callback(const void *input, void *output, unsigned long frames,
                         const rt_pa_time_info *time_info, unsigned long status_flags,
                         void *user_data);
int rt_pa_output_callback(const void *input, void *output, unsigned long frames,
                          const rt_pa_time_info *time_info, unsigned long status_flags,
                          void *user_data);

int rt_jack_input_process(uint32_t nframes, void *arg);
int rt_jack_output_process(uint32_t nframes, void *arg);
int rt_jack_xrun(void *arg);
int rt_jack_buffer_size(uint32_t nframes, void *arg);
"""


def _library_name(platform: str) -> str:
    if platform == "win32":
        return "haywire_audiocore.dll"
    if platform == "darwin":
        return "libhaywire_audiocore.dylib"
    return "libhaywire_audiocore.so"


def library_path() -> str:
    """Return the path of the shared library this package installed.

    Raises:
        OSError: The library is not there (a source checkout that was never built).
    """
    name = _library_name(sys.platform)
    # Every folder of the package: an editable install keeps the built library in
    # site-packages and the Python files in the checkout.
    for folder in __path__:
        path = Path(folder) / name
        if path.is_file():
            return str(path)
    raise OSError(f"haywire-audiocore's library ({name}) is missing from {list(__path__)}")
