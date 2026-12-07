"""The installed library loads through cffi in ABI mode, as haybale-audio will load it."""

from __future__ import annotations

import re
from importlib.resources import files
from pathlib import Path

import cffi
import pytest

import haywire_audiocore

HEADER = Path(__file__).parents[1] / "include" / "haywire_audiocore.h"


@pytest.fixture(scope="module")
def rt():
    ffi = cffi.FFI()
    ffi.cdef(haywire_audiocore.CDEF)
    return ffi, ffi.dlopen(haywire_audiocore.library_path())


def _declared(text: str) -> set[str]:
    return set(re.findall(r"\b(rt_\w+)\s*\(", text)) - {"rt_jack_port_get_buffer"}


def test_abi_version(rt):
    _, lib = rt
    assert lib.rt_abi_version() == haywire_audiocore.ABI_VERSION


def test_every_declared_function_is_exported(rt):
    ffi, lib = rt
    names = _declared(haywire_audiocore.CDEF)
    assert len(names) == 21
    for name in sorted(names):
        assert getattr(lib, name) is not None, name


@pytest.mark.skipif(not HEADER.is_file(), reason="the header is not beside the tests")
def test_cdef_declares_what_the_header_does():
    assert _declared(haywire_audiocore.CDEF) == _declared(HEADER.read_text())


def test_the_callbacks_are_function_pointers(rt):
    """haybale-audio hands these to Pa_OpenStream and jack_set_process_callback."""
    ffi, lib = rt
    for name in (
        "rt_pa_input_callback",
        "rt_pa_output_callback",
        "rt_jack_input_process",
        "rt_jack_output_process",
        "rt_jack_xrun",
    ):
        pointer = ffi.addressof(lib, name)
        assert ffi.cast("uintptr_t", pointer) != 0


def test_a_block_goes_through_the_ring(rt):
    ffi, lib = rt
    stream = ffi.gc(lib.rt_input_new(2, 48000.0, 1024, 256), lib.rt_stream_free)
    block = ffi.new("float[]", [float(i) for i in range(2 * 256)])
    time = ffi.new("rt_pa_time_info *", {"inputBufferAdcTime": 1.0})
    assert lib.rt_pa_input_callback(block, ffi.NULL, 256, time, 0, stream) == 0
    out = ffi.new("float[]", 2 * 256)
    assert lib.rt_input_read(stream, out, 1024) == 256
    assert list(out) == list(block)
    counters = ffi.new("rt_counters *")
    lib.rt_stream_counters(stream, counters)
    assert (counters.frames_delivered, counters.ring_dropped_frames) == (256, 0)


def test_a_mixer_plays_the_sum_of_its_outputs(rt):
    """ABI 2: one ring per Device Out, summed by the device's callback; a dry one counts alone."""
    ffi, lib = rt
    mixer = ffi.gc(lib.rt_mixer_new(2, 4), lib.rt_stream_free)
    outputs = [ffi.gc(lib.rt_output_new(2, 1024), lib.rt_stream_free) for _ in range(2)]
    for output in outputs:
        assert lib.rt_mixer_add(mixer, output) == 0
    full = ffi.new("float[]", [0.5] * (2 * 256))
    half = ffi.new("float[]", [0.25] * (2 * 128))
    assert lib.rt_output_write(outputs[0], full, 256) == 256
    assert lib.rt_output_write(outputs[1], half, 128) == 128
    device = ffi.new("float[]", 2 * 256)
    assert lib.rt_pa_output_callback(ffi.NULL, device, 256, ffi.NULL, 0, mixer) == 0
    assert list(device[0 : 2 * 128]) == [0.75] * (2 * 128)
    assert list(device[2 * 128 : 2 * 256]) == [0.5] * (2 * 128)
    # The second period: output 1's ring is dry after it had played, a whole period of dropout.
    assert lib.rt_pa_output_callback(ffi.NULL, device, 256, ffi.NULL, 0, mixer) == 0
    counters = ffi.new("rt_counters *")
    lib.rt_stream_counters(outputs[1], counters)
    assert (counters.callbacks, counters.period_frames, counters.ring_dropped_frames) == (2, 256, 256)
    lib.rt_stream_counters(mixer, counters)
    assert (counters.callbacks, counters.frames_delivered) == (2, 512)
    for output in outputs:
        assert lib.rt_mixer_remove(mixer, output) == 0
    assert lib.rt_mixer_remove(mixer, outputs[0]) == -1


def test_the_adc_gap_table_through_the_callback(rt):
    """The shared table, row by row, through the exported PortAudio callback."""
    ffi, lib = rt
    table = files(haywire_audiocore).joinpath("adc_gaps.tsv").read_text()
    counters = ffi.new("rt_counters *")
    time = ffi.new("rt_pa_time_info *")
    stream = None
    rows = 0
    for line in table.splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        if line.startswith("new "):
            stream = ffi.gc(lib.rt_input_new(1, float(line.split()[1]), 1 << 16, 1), lib.rt_stream_free)
            continue
        if line == "reset":
            lib.rt_stream_reset(stream)
            continue
        adc, frames, expected = line.split()
        lib.rt_stream_counters(stream, counters)
        before = counters.adc_missed_frames
        time.inputBufferAdcTime = float(adc)
        block = ffi.new("float[]", int(frames))
        lib.rt_pa_input_callback(block, ffi.NULL, int(frames), time, 0, stream)
        lib.rt_stream_counters(stream, counters)
        assert counters.adc_missed_frames - before == int(expected), line
        lib.rt_input_read(stream, block, int(frames))
        rows += 1
    assert rows >= 20
