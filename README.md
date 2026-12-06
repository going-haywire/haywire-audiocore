# haywire-audiocore

The realtime part of [Haywire](https://github.com/going-haywire/haywire)'s live audio, in C: the
device callbacks that copy audio between the sound card and lock-free rings, so that no Python
(and no GIL) runs on the audio thread.

- **A plain C shared library**, with no Python API. `haybale-audio` loads it through
  [cffi](https://cffi.readthedocs.io/) in ABI mode; the Python package here only says where the
  library is and what it exports.
- **It links neither PortAudio nor JACK.** It uses the libraries that `sounddevice` and
  `JACK-Client` already loaded, from function pointers Python hands it.
- **One wheel per platform** (`py3-none-<platform>`): macOS arm64 and x86_64, manylinux x86_64
  and aarch64, Windows amd64. Elsewhere `haybale-audio` runs its Python callbacks, as before.
- **Not a Haywire library**: it holds no haybale, and nothing in Haywire loads it but
  `haybale-audio`.

Why and how: the design plan in core,
[`workbench/plans/2026-12-05-audio-c-callbacks-design.md`](https://github.com/going-haywire/haywire/blob/master/workbench/plans/2026-12-05-audio-c-callbacks-design.md)
([going-haywire/haywire#323](https://github.com/going-haywire/haywire/issues/323)).

## What it exports

`include/haywire_audiocore.h` is the whole ABI, and `haywire_audiocore.CDEF` declares it for cffi:

```python
import cffi
import haywire_audiocore

ffi = cffi.FFI()
ffi.cdef(haywire_audiocore.CDEF)
lib = ffi.dlopen(haywire_audiocore.library_path())
assert lib.rt_abi_version() == haywire_audiocore.ABI_VERSION
```

A stream is a lock-free ring and a few atomic counters. Its callbacks (PortAudio's
`rt_pa_input_callback` / `rt_pa_output_callback`, JACK's `rt_jack_*`) only copy: they never take
the GIL, allocate, lock or log. A Python thread drains an input ring (`rt_input_read`) or fills an
output ring (`rt_output_write`), and reads the counters (`rt_stream_counters`).

## Development

Needs CMake 3.20 or newer and a C compiler.

```sh
cmake -S . -B build && cmake --build build && ctest --test-dir build   # the C tests
uv sync && uv run pytest                                                 # build, load through cffi
```

`src/haywire_audiocore/adc_gaps.tsv` is the ADC-gap table the C tests and haybale-audio's
`AdcGaps` agree on. CI (`.github/workflows/ci.yml`) runs the C tests on every platform and under
the sanitizers, and builds and tests every wheel with cibuildwheel; `publish.yml` publishes them
to PyPI.

## Releasing

Open a release PR that only bumps `version` in `pyproject.toml`. Its merge into `main` publishes:
`publish.yml` builds and tests every wheel, tags the merge commit `vX.Y.Z` and uploads the
wheels to PyPI, in one run. Never tag by hand. To retry a failed run:
`gh workflow run publish.yml --ref vX.Y.Z` (or `--ref main` when the tag was never made).

## License

MIT, see [LICENSE](LICENSE).
