# The engine

Leap Xe Vocal and SubRoformer Perceptual on the graphics processor of a Mac, over ggml, as one shared library with six functions of its own ([`pion_audio_stems_engine.h`](../native/pion_audio_stems_engine.h)). It is for Apple's processors and macOS 11 or later. `pionc` gets it by itself for a program: `[prebuilt.default.arm64_apple]` in this package's `pion.toml` names the archive with its SHA-256. The models are not in it.

`sh build.sh macos-arm64 <out-dir>` builds and packs it on a Mac with Xcode's command line tools. Ship the archive's `licenses/` directory with the program, as `pionc` does.

| File | What it is |
| --- | --- |
| `leap.cpp`, `stft.h` | Leap Xe Vocal and its transform, which is computed in 64 bits: above 16.5 kHz most songs hold nothing but the rounding of that transform, and this network turns it up until it can be heard |
| `subroformer.cpp`, `bands.h` | SubRoformer Perceptual and its filters, all of them in one transform of a whole block |
| `net.h`, `net.cpp` | What both networks are made of: layers, memory, and the way they run |
| `engine.cpp` | The six functions |
| `ggml.patch`, `left_out.h`, `left_out.cpp` | What changes in ggml |
| `source.tsv` | Where ggml comes from: a release of whisper.cpp, the same as that of [`whisper`](../../whisper/engine/README.md) |

## What it changes in ggml

`build.sh` compiles ggml with its own command line, not with CMake:

- **32 bits stay 32 bits.** ggml's shaders round both sides of a product, and what attention reads, to 16 bits. Here they stay as they are, on the matrix units of M5 and later as well as on older processors, and the positions are turned with Metal's exact functions.
- **A product and its bias in one pass**, and attention that needs no copy of keys and values on the matrix units.
- **A failure is told.** ggml answers that all went well when the graphics processor gave up in the middle: `ggml_backend_metal_has_error` says what happened.
- **Ten files of shaders in place of 36.** Metal compiles all of them when a model is opened. Their comments are left out as well.
- **No code from elsewhere, and no environment variable is read**: `left_out.cpp` stands in for the file that loads libraries, and `left_out.h` answers every `getenv`. One is still *set*, for the whole process and once the first model is opened: ggml sets `AGX_RELAX_CDM_CTXSTORE_TIMEOUT` so that macOS does not break off work that keeps the graphics processor busy for long.
- **A graphics processor that cannot do it is refused.** ggml takes any with Metal 3 for one that can multiply matrices, and ends the process once it finds no shader for it. `net.h` asks for the family of the M1 (Apple7) first. That of a virtual machine is an older one.
- **No thread for a model that is only open.** ggml keeps one that holds the model's memory in place. Nothing gets slower without it.
- **Nothing is taken down when the program ends**, since it may leave while a job is at work.
- **Only `pase_*` is visible, and the one Objective-C class has a name of its own**, so it gets along with the ggml of `whisper` in the same program. The build stops when anything else is to be seen.

## A new version

1. Name the release and its SHA-256 in `source.tsv` and build. The build stops when `ggml.patch` does not fit any more: then see what became of each of the points above, and make it anew.
2. A shader that the networks need and the list in `ggml.patch` lacks ends the process, so run both models, each also with `PASE_PLAIN`, which leaves the matrix units out as on M1 to M4. Hold what comes out against the official models: [`bench/`](../bench/README.md) says how, and what it was.
3. Put the archive on a release page of its own, and its address and SHA-256 into `../pion.toml`. Never change an archive that is there already.
