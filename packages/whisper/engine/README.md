# The engine

whisper.cpp as one shared library with ten functions of its own ([`pion_whisper_engine.h`](../native/pion_whisper_engine.h)), for programs to ship. `pionc` gets the one of the system it builds for by itself, except for iOS: `[prebuilt.default.*]` in this package's `pion.toml` names it with its SHA-256. `fetch.sh` gets any of them by hand, checked too. It lies in this folder, next to `prebuilt.tsv`, which it needs:

```sh
sh fetch.sh <target> whisper-libs
```

| Target | File in `lib/` | Built with |
| --- | --- | --- |
| `linux-x86_64`, `linux-arm64` | `libwhisper_engine.so`, for glibc 2.31 and later | The image of the `Containerfile` |
| `windows-x86_64` | `whisper_engine.dll`; `libwhisper_engine.dll.a` and `whisper_engine.lib` are for the linker | The same |
| `android-arm64` | `libwhisper_engine.so`, for Android 7 (API 24) and later | NDK r27 |
| `macos-arm64` | `libwhisper_engine.dylib`, for macOS 11 and later | A Mac |
| `ios-arm64` | `libwhisper_engine.framework`, for iOS 16 and later: embed and sign it. `libwhisper_engine.dylib` is for the linker | A Mac with Xcode |

`sh build.sh <target> <out-dir>` builds one of them. Ship the archive's `licenses/` directory with the program. The Windows archive uses `.tar.gz` for compatibility with Pion before 0.2.0. Older versions of `pionc` used the system's `tar`, which cannot read xz on Windows Server 2022.

## What it changes in whisper.cpp

`build.sh` takes the release that `source.tsv` names and compiles it with its own command line, not with CMake:

- **No code from elsewhere.** `left_out.cpp` stands in for the two files that load libraries.
- **No environment variables.** Every `getenv` answers that there is none, except the one that keeps ggml from starting a debugger.
- **Threads sleep while they wait for each other.** ggml lets them turn in place until the last one is there, and when there are more threads than processors, that is often the one that has none. `wait.patch` puts [`pion_whisper_wait.h`](../native/pion_whisper_wait.h) in the place of that: a thread turns for a moment, then it sleeps, and the last one wakes it. Linux, Android and Apple's systems do it with a mutex and a condition of pthread, Windows with `SRWLOCK` and `CONDITION_VARIABLE`. The patch is made for release 1.9.6.
- **The processor's code twice.** For Linux, Windows and Android all of `ggml-cpu` is compiled a second time for newer processors, and every name in it gets a prefix. `cpu.cpp` chooses when the library is loaded.
- **Nothing is taken down when the program ends.** A program may leave while a job is at work, or without closing its model; ggml-metal would abort over that.
- **Smaller shaders.** The Metal shaders lie in the library without comments and without tables for formats that Whisper's models do not use.
- **Only `pwe_*` is visible**, so it gets along with another whisper.cpp or ggml in the same program. The build stops when anything else is.

## A new version

1. Name the release and its SHA-256 in `source.tsv`, build every target, and run `native/pion_whisper_real_test.c` with each. The build stops when `wait.patch` does not fit any more: then see how the new release waits at the end of a step (`ggml_barrier`) and for work (`ggml_graph_compute_poll_for_work`), and make it anew.
2. Read what changed in `whisper_model_load` and hold `native/pion_whisper_model.h` against it.
3. Put the archives on a release page of their own, and their SHA-256 into `prebuilt.tsv` and `../pion.toml`; CI compares the two. Never change an archive that is there already.
