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

`sh build.sh <target> <out-dir>` builds one of them. `licenses/` of each archive goes along with the program.

## What it changes in whisper.cpp

`build.sh` takes the release that `source.tsv` names and compiles it with its own command line, not with CMake:

- **No code from elsewhere.** `left_out.cpp` stands in for the two files that load libraries.
- **No environment variables.** Every `getenv` answers that there is none, except the one that keeps ggml from starting a debugger.
- **Threads sleep while they wait for each other.** ggml lets them turn in place until the last one is there, and when there are more threads than processors, that is often the one that has none. `wait.patch` puts [`pion_whisper_wait.h`](../native/pion_whisper_wait.h) in the place of that: a thread turns for a moment, then it sleeps, and the last one wakes it. Linux, Android and Apple's systems do it with a mutex and a condition of pthread, Windows with `SRWLOCK` and `CONDITION_VARIABLE`.
- **Recordings that are heard at once share the processor.** ggml makes its threads anew for each piece of the work: 30 s of sound, then one word or a part of one after the other. `share.patch` has it ask [`pion_whisper_share.h`](../native/pion_whisper_share.h) each time how many there may be: the processors, divided by the pieces that are under way.
- **The numbers are the same with any number of threads.** For a single word ggml cuts the sound into as many parts as there are threads and adds up what comes of each, and with floating point another cut gives another sum. `share.patch` turns that off; ggml then divides that work as it does for several words.
- **The processor's code twice.** For Linux, Windows and Android all of `ggml-cpu` is compiled a second time for newer processors, and every name in it gets a prefix. `cpu.cpp` chooses when the library is loaded.
- **Nothing is taken down when the program ends.** A program may leave while a job is at work, or without closing its model; ggml-metal would abort over that.
- **Smaller shaders.** The Metal shaders lie in the library without comments and without tables for formats that Whisper's models do not use.
- **Only `pwe_*` is visible**, so it gets along with another whisper.cpp or ggml in the same program. The build stops when anything else is.

## A new version

1. Name the release and its SHA-256 in `source.tsv`, build every target, and run `native/pion_whisper_real_test.c` with each. Both patches are made for release 1.9.6, and the build stops when one does not fit any more. Then make it anew:
   - `wait.patch`: how does the new release wait at the end of a step (`ggml_barrier`) and for work (`ggml_graph_compute_poll_for_work`)?
   - `share.patch`: where does a piece of the work begin and end (`ggml_graph_compute`), and does anything there cut its work by the number of threads and add up the parts (in 1.9.6 `use_split_kv_path` alone)? Compare what `whisper_get_logits_from_state` gives with 1, 2, 3 and 4 threads, bit by bit.
2. Read what changed in `whisper_model_load` and hold `native/pion_whisper_model.h` against it.
3. Put the archives on a release page of their own, and their SHA-256 into `prebuilt.tsv` and `../pion.toml`; CI compares the two. Never change an archive that is there already.
