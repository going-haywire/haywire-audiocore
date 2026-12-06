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

## License

MIT, see [LICENSE](LICENSE).
