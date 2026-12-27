# `ffmpeg` library vs. `ffmpeg` CLI benchmark results

Head-to-head measurements of the `packages/ffmpeg` Pion library against the `ffmpeg` / `ffprobe` CLI over the same shared FFmpeg libraries (`against.sh` verifies identical shared library paths between `against` and `ffmpeg` via `ldd` / `otool -L` before running; `ffprobe` is not checked by the script).

- **Commit**: `11e1d8c3` (`main`, 2026-12-27)
- **Source film**: 1080p 30 fps H.264 + stereo audio (~10 min, derived from Big Buck Bunny; `against.py` generates all helper clips once under `$OUT_DIR/films`)
- **Method**: 3 alternating rounds per side (`AB, BA, AB` — 6 runs per job, `--rounds 3`), `--threads 4` passed to `against.sh` (applied to jobs that take a thread count; `pick-each` uses automatic thread count on the library side), taking the median of processor time (CPU s), wall-clock time (Clock s), and peak resident memory (RSS MB).
- **Ratio & percentage**: `library / CLI` and `(library / CLI - 1) * 100%`. Values `< 1.00x` (negative `%`) mean the library used less time or memory. Values `>= 1.20x` are shown in **bold** (for memory, only when the difference also exceeds 20 MB).
- **Scope not covered here**: hardware encode/decode, Windows, 4K inputs.

### How to reproduce

```sh
# Linux (all 41 jobs, pinned to 4 cores, --threads 4, 3 alternating rounds per side):
sh packages/ffmpeg/bench/against.sh /path/to/1080p-10min.mp4 --cores 0-3 --threads 4 --rounds 3

# macOS (the 38 jobs run below, omitting av1-yuv, av1-rgba, and opus where the FFmpeg build lacks libsvtav1/libopus; omit --only on builds that include them):
sh packages/ffmpeg/bench/against.sh /path/to/1080p-10min.mp4 --threads 4 --rounds 3 \
  --only show,packets,sound,look,yuv,rgba,phone,pick,pick-each,thumbs,scale,overlay,subtitles,four,tempo,loudness,h264-yuv,h264-rgba,aac,transcode,copy,cut,join,take-sound,swap-sound,copy-2h,cut-2h,join-2h,take-sound-2h,hls,gif,shots-in,shots-out,from-file,from-memory,from-feed,from-http,take-subtitles
```

---

## Linux x86-64 (41 of 41 jobs)

- **Hardware**: AMD Ryzen 7 PRO 8845HS (16 logical CPUs; both sides pinned to cores `0-3` via `--cores 0-3`)
- **OS**: Debian GNU/Linux 13 (trixie), kernel `6.12.122+deb13-amd64`
- **FFmpeg**: `7.1.6-0+deb13u1` (GCC `14.2.0-19`, shared `libavfilter 10.5.100`, `libavcodec 61.19.101`, `libavformat 61.7.103`, `libswscale 8.3.100`, `libswresample 5.3.100`, `libavutil 59.39.100`)
- **Pion compiler**: `pionc` (`amd64_sysv`, `pionc-v0.50`, `--release`)
- **Machine load**: shared host, load `37.0` at start → `12.3` at end (alternating `AB, BA, AB` pairs keep comparisons balanced, though short wall-clock runs still carry host noise)
- **Summary across all 41 jobs**: median CPU **0.70x** (-30%), median wall clock **0.85x** (-15%), median peak RSS **0.87x** (-13%). **0 of 41** jobs exceed `1.20x` CPU; **7 of 41** exceed `1.20x` wall clock (`overlay`, `subtitles`, `scale`, `hls`, `four`, `h264-rgba`, `aac`); **1 of 41** exceeds `1.20x` and `+20 MB` RSS (`from-memory`).

| Job | What | CPU s (CLI) | CPU s (lib) | CPU ratio (%) | Clock s (CLI) | Clock s (lib) | Clock ratio (%) | RSS MB (CLI) | RSS MB (lib) | RSS ratio (%) | Output |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **Inspecting** | | | | | | | | | | | |
| `show` | what is in a file of two hours, 20 times | 4.00 | 3.58 | 0.90x (-10%) | 4.70 | 4.30 | 0.91x (-9%) | 81 | 76 | 0.94x (-6%) | not compared |
| `packets` | every packet of two hours | 2.71 | 0.95 | 0.35x (-65%) | 3.07 | 1.11 | 0.36x (-64%) | 79 | 73 | 0.93x (-7%) | same (553512) |
| `look` | 1080p H.264 decoded, pictures not taken | 2.08 | 1.93 | 0.93x (-7%) | 2.64 | 2.16 | 0.82x (-18%) | 110 | 101 | 0.91x (-9%) | not compared |
| **Decoding and single pictures** | | | | | | | | | | | |
| `sound` | 10 min of AAC to 16-bit samples | 1.39 | 0.52 | 0.37x (-63%) | 1.75 | 0.67 | 0.38x (-62%) | 62 | 55 | 0.88x (-12%) | same |
| `yuv` | 1080p H.264 to a raw YUV file | 3.12 | 2.91 | 0.93x (-7%) | 3.39 | 3.28 | 0.97x (-3%) | 223 | 192 | 0.86x (-14%) | same |
| `rgba` | 1080p H.264 to RGBA | 4.07 | 2.69 | 0.66x (-34%) | 2.67 | 2.01 | 0.75x (-25%) | 321 | 110 | 0.34x (-66%) | colour flags (43.9 dB; same flags: 69.0 dB, at most 3 apart) |
| `phone` | HEVC of 10 bits, turned, to RGBA | 3.85 | 2.69 | 0.70x (-30%) | 1.84 | 1.68 | 0.91x (-9%) | 272 | 142 | 0.52x (-48%) | colour flags (47.7 dB; same flags: 69.5 dB, at most 1 apart) |
| `pick` | 50 pictures from anywhere in 10 min, one reader (the command starts 50 times) | 44.07 | 30.56 | 0.69x (-31%) | 57.29 | 38.26 | 0.67x (-33%) | 147 | 112 | 0.77x (-23%) | colour flags (43.9 dB; same flags: 69.7 dB, at most 2 apart) |
| `pick-each` | the same, opening the file for each (threads of the library: automatic; the command starts 50 times) | 43.13 | 33.36 | 0.77x (-23%) | 58.64 | 45.06 | 0.77x (-23%) | 137 | 116 | 0.84x (-16%) | colour flags (43.9 dB; same flags: 69.7 dB, at most 2 apart) |
| `thumbs` | 100 thumbnails of 10 min, 160 wide (the command starts 100 times) | 81.54 | 58.23 | 0.71x (-29%) | 75.27 | 40.81 | 0.54x (-46%) | 121 | 105 | 0.87x (-13%) | colour flags (32.6 dB; same flags: 70.2 dB, at most 1 apart) |
| `shots-in` | 30 numbered PNG of 1080p to RGBA | 0.93 | 0.87 | 0.93x (-7%) | 0.43 | 0.37 | 0.86x (-14%) | 197 | 121 | 0.61x (-39%) | same |
| **Filters (RGBA to RGBA, and sound)** | | | | | | | | | | | |
| `scale` | scale 1080p to 720p | 4.04 | 4.20 | 1.04x (+4%) | 1.63 | 2.21 | **1.36x (+36%)** | 273 | 90 | 0.33x (-67%) | same |
| `overlay` | crop, and a small picture over a large one | 2.57 | 2.70 | 1.05x (+5%) | 1.06 | 1.93 | **1.82x (+82%)** | 523 | 106 | 0.20x (-80%) | colour flags (43.5 dB; same flags: 70.2 dB, at most 2 apart) |
| `subtitles` | subtitles burnt in | 1.28 | 1.00 | 0.78x (-22%) | 0.58 | 1.00 | **1.73x (+73%)** | 176 | 89 | 0.51x (-49%) | same |
| `four` | four films side by side | 1.91 | 1.30 | 0.68x (-32%) | 0.70 | 0.92 | **1.32x (+32%)** | 276 | 87 | 0.31x (-69%) | same |
| `tempo` | 10 min of sound, 1.25 times as fast | 0.94 | 0.66 | 0.70x (-30%) | 0.69 | 0.66 | 0.95x (-5%) | 53 | 46 | 0.87x (-13%) | same |
| `loudness` | 10 min of sound to -16 LUFS | 16.13 | 13.95 | 0.86x (-14%) | 15.48 | 14.07 | 0.91x (-9%) | 160 | 145 | 0.91x (-9%) | same |
| **Encoding** | | | | | | | | | | | |
| `h264-yuv` | raw YUV 1080p to H.264 | 2.74 | 2.85 | 1.04x (+4%) | 0.98 | 1.07 | 1.10x (+10%) | 407 | 358 | 0.88x (-12%) | same (150) |
| `h264-rgba` | raw RGBA 1080p to H.264 | 1.66 | 1.60 | 0.96x (-4%) | 0.59 | 0.76 | **1.28x (+28%)** | 537 | 341 | 0.64x (-36%) | colour flags (to source: 41.28 vs 41.16 dB; 652 vs 649 KB) |
| `av1-yuv` | raw YUV 1080p to AV1 | 3.89 | 3.85 | 0.99x (-1%) | 1.48 | 1.39 | 0.94x (-6%) | 1135 | 1090 | 0.96x (-4%) | same (150) |
| `av1-rgba` | raw RGBA 1080p to AV1 | 2.54 | 2.42 | 0.96x (-4%) | 1.13 | 1.19 | 1.05x (+5%) | 1106 | 991 | 0.90x (-10%) | colour flags (to source: 39.99 vs 39.94 dB; 353 vs 351 KB) |
| `aac` | 10 min of samples to AAC | 8.95 | 9.81 | 1.10x (+10%) | 7.92 | 9.83 | **1.24x (+24%)** | 55 | 47 | 0.86x (-14%) | same (28126) |
| `opus` | 10 min of samples to Opus | 5.91 | 3.53 | 0.60x (-40%) | 5.54 | 3.53 | 0.64x (-36%) | 54 | 46 | 0.84x (-16%) | same (30001) |
| `hls` | raw RGBA 1080p to HLS | 1.66 | 1.48 | 0.89x (-11%) | 0.81 | 1.08 | **1.34x (+34%)** | 325 | 134 | 0.41x (-59%) | colour flags (to source: 41.06 vs 41.01 dB; 1435 vs 1430 KB) |
| `gif` | 480x270 to GIF, colours for each picture | 5.77 | 5.22 | 0.91x (-9%) | 5.67 | 5.25 | 0.93x (-7%) | 71 | 55 | 0.77x (-23%) | same (36.02 dB; 6235 KB) |
| `shots-out` | RGBA 1080p to 60 numbered PNG | 9.24 | 6.63 | 0.72x (-28%) | 2.62 | 1.89 | 0.72x (-28%) | 352 | 151 | 0.43x (-57%) | same pixels (111.4 vs 104.1 MB, -6.5%) |
| `transcode` | 1080p film to 720p, H.264 and AAC | 6.11 | 5.55 | 0.91x (-9%) | 2.50 | 2.05 | 0.82x (-18%) | 254 | 247 | 0.97x (-3%) | same (769) |
| **Copying without decoding** | | | | | | | | | | | |
| `copy` | 10 min of 1080p to Matroska | 0.65 | 0.41 | 0.63x (-37%) | 0.55 | 0.41 | 0.74x (-26%) | 64 | 56 | 0.88x (-12%) | same (46126) |
| `copy-2h` | two hours to Matroska | 3.95 | 1.42 | 0.36x (-64%) | 3.36 | 1.42 | 0.42x (-58%) | 77 | 79 | 1.01x (+1%) | same (553512) |
| `cut` | a piece of 10 min of 1080p | 0.29 | 0.16 | 0.54x (-46%) | 0.24 | 0.16 | 0.67x (-33%) | 64 | 56 | 0.88x (-12%) | expected audio boundary / end-packet difference |
| `cut-2h` | a piece of two hours | 2.40 | 0.89 | 0.37x (-63%) | 1.70 | 0.90 | 0.53x (-47%) | 106 | 112 | 1.06x (+6%) | expected audio boundary / end-packet difference |
| `join` | 10 min of 1080p three times over | 2.36 | 1.08 | 0.46x (-54%) | 1.78 | 1.09 | 0.61x (-39%) | 78 | 61 | 0.78x (-22%) | expected keyframe parameter sets & AAC priming difference |
| `join-2h` | two hours three times over | 12.71 | 3.16 | 0.25x (-75%) | 9.15 | 3.50 | 0.38x (-62%) | 217 | 180 | 0.83x (-17%) | same packet data; expected timestamp/duration difference |
| `take-sound` | the sound of 10 min of 1080p | 0.29 | 0.22 | 0.77x (-23%) | 0.24 | 0.22 | 0.94x (-6%) | 60 | 55 | 0.92x (-8%) | same (28126) |
| `take-sound-2h` | the sound of two hours | 2.12 | 0.96 | 0.45x (-55%) | 1.68 | 0.97 | 0.58x (-42%) | 105 | 115 | 1.10x (+10%) | same (337512) |
| `swap-sound` | other sound for 10 min of 1080p | 0.66 | 0.40 | 0.62x (-38%) | 0.56 | 0.41 | 0.73x (-27%) | 61 | 54 | 0.88x (-12%) | same (46126) |
| `take-subtitles` | 3600 subtitles out of two hours | 0.44 | 0.26 | 0.60x (-40%) | 0.31 | 0.27 | 0.85x (-15%) | 54 | 49 | 0.90x (-10%) | same (14399) |
| **Input sources (270 MB Matroska)** | | | | | | | | | | | |
| `from-file` | sound of a 270 MB file | 1.48 | 0.59 | 0.40x (-60%) | 1.04 | 0.60 | 0.57x (-43%) | 57 | 51 | 0.89x (-11%) | same |
| `from-memory` | the same out of memory (the command reads the file) | 1.28 | 0.59 | 0.46x (-54%) | 0.59 | 0.59 | 1.01x (+1%) | 58 | **284** | **4.87x (+387%)** | same |
| `from-feed` | the same out of a `Feed` (the command reads the file) | 1.42 | 0.52 | 0.37x (-63%) | 0.71 | 0.45 | 0.63x (-37%) | 58 | 65 | 1.12x (+12%) | same |
| `from-http` | the same from a server on this machine | 1.46 | 0.64 | 0.44x (-56%) | 0.71 | 0.65 | 0.92x (-8%) | 59 | 51 | 0.86x (-14%) | same |

---

## macOS arm64 (38 of 41 jobs)

- **Hardware**: Apple M5 Pro (18 logical CPUs, unpinned)
- **OS**: macOS 27.3 (`26C62`)
- **FFmpeg**: `9.0.3` (Apple clang `21.0.0`, shared libraries with `libx264` and `libass`; `av1-yuv`, `av1-rgba`, and `opus` were not run because this build omits `libsvtav1` and `libopus`)
- **Pion compiler**: `pionc` (`arm64_apple`, `pionc-v0.50`, `--release`)
- **Machine load**: shared host, load `16.7` at start (peaking near `30` during `rgba`–`thumbs`) → `13.5` at end
- **Summary across all 38 jobs**: median CPU **0.82x** (-18%), median wall clock **0.93x** (-7%), median peak RSS **0.99x** (-1%). **1 of 38** jobs exceeds `1.20x` CPU (`overlay` at `1.30x`); **7 of 38** exceed `1.20x` wall clock (`overlay`, `rgba`, `hls`, `four`, `subtitles`, `h264-rgba`, `take-sound`); **3 of 38** exceed `1.20x` and `+20 MB` RSS (`from-memory`, `pick-each`, `thumbs`).

| Job | What | CPU s (CLI) | CPU s (lib) | CPU ratio (%) | Clock s (CLI) | Clock s (lib) | Clock ratio (%) | RSS MB (CLI) | RSS MB (lib) | RSS ratio (%) | Output |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **Inspecting** | | | | | | | | | | | |
| `show` | what is in a file of two hours, 20 times | 0.94 | 1.11 | 1.18x (+18%) | 1.15 | 1.28 | 1.11x (+11%) | 49 | 52 | 1.06x (+6%) | not compared |
| `packets` | every packet of two hours | 2.17 | 0.54 | 0.25x (-75%) | 3.28 | 0.66 | 0.20x (-80%) | 58 | 58 | 1.00x (0%) | same (553512) |
| `look` | 1080p H.264 decoded, pictures not taken | 1.27 | 1.25 | 0.98x (-2%) | 0.66 | 0.60 | 0.91x (-9%) | 68 | 63 | 0.92x (-8%) | not compared |
| **Decoding and single pictures** | | | | | | | | | | | |
| `sound` | 10 min of AAC to 16-bit samples | 1.66 | 0.48 | 0.29x (-71%) | 0.79 | 0.55 | 0.69x (-31%) | 21 | 19 | 0.89x (-11%) | same |
| `yuv` | 1080p H.264 to a raw YUV file | 1.53 | 1.54 | 1.00x (0%) | 0.88 | 0.90 | 1.02x (+2%) | 119 | 104 | 0.87x (-13%) | same |
| `rgba` | 1080p H.264 to RGBA | 1.85 | 1.96 | 1.06x (+6%) | 0.96 | 2.36 | **2.45x (+145%)** | 167 | 75 | 0.45x (-55%) | colour flags (46.8 dB; same flags: 69.0 dB, at most 4 apart) |
| `phone` | HEVC of 10 bits, turned, to RGBA | 3.55 | 1.71 | 0.48x (-52%) | 1.27 | 0.99 | 0.78x (-22%) | 155 | 101 | 0.65x (-35%) | colour flags (41.5 dB; same flags: 69.5 dB, at most 1 apart) |
| `pick` | 50 pictures from anywhere in 10 min, one reader (the command starts 50 times) | 22.98 | 19.53 | 0.85x (-15%) | 13.11 | 10.57 | 0.81x (-19%) | 100 | 97 | 0.97x (-3%) | colour flags (46.7 dB; same flags: 69.7 dB, at most 2 apart) |
| `pick-each` | the same, opening the file for each (threads of the library: automatic; the command starts 50 times) | 23.13 | 23.14 | 1.00x (0%) | 13.16 | 5.94 | 0.45x (-55%) | 99 | **290** | **2.94x (+194%)** | colour flags (46.7 dB; same flags: 69.7 dB, at most 2 apart) |
| `thumbs` | 100 thumbnails of 10 min, 160 wide (the command starts 100 times) | 47.33 | 41.73 | 0.88x (-12%) | 27.04 | 28.52 | 1.05x (+5%) | 79 | **103** | **1.31x (+31%)** | colour flags (36.0 dB; same flags: 70.2 dB, at most 1 apart) |
| `shots-in` | 30 numbered PNG of 1080p to RGBA | 1.32 | 1.17 | 0.88x (-12%) | 0.55 | 0.60 | 1.09x (+9%) | 162 | 87 | 0.54x (-46%) | same |
| **Filters (RGBA to RGBA, and sound)** | | | | | | | | | | | |
| `scale` | scale 1080p to 720p | 4.32 | 4.34 | 1.00x (0%) | 1.54 | 1.62 | 1.06x (+6%) | 130 | 51 | 0.39x (-61%) | same |
| `overlay` | crop, and a small picture over a large one | 1.32 | 1.72 | **1.30x (+30%)** | 0.45 | 1.24 | **2.78x (+178%)** | 250 | 77 | 0.31x (-69%) | colour flags (46.9 dB; same flags: 70.4 dB, at most 2 apart) |
| `subtitles` | subtitles burnt in | 0.41 | 0.41 | 0.99x (-1%) | 0.24 | 0.48 | **1.98x (+98%)** | 140 | 53 | 0.37x (-63%) | same |
| `four` | four films side by side | 0.60 | 0.41 | 0.69x (-31%) | 0.18 | 0.38 | **2.08x (+108%)** | 244 | 63 | 0.26x (-74%) | same |
| `tempo` | 10 min of sound, 1.25 times as fast | 1.21 | 0.94 | 0.78x (-22%) | 1.26 | 1.00 | 0.79x (-21%) | 12 | 12 | 0.97x (-3%) | same |
| `loudness` | 10 min of sound to -16 LUFS | 27.13 | 26.03 | 0.96x (-4%) | 30.74 | 36.25 | 1.18x (+18%) | 116 | 116 | 1.01x (+1%) | same |
| **Encoding** | | | | | | | | | | | |
| `h264-yuv` | raw YUV 1080p to H.264 | 2.50 | 2.51 | 1.00x (0%) | 0.88 | 0.89 | 1.02x (+2%) | 280 | 285 | 1.02x (+2%) | same (150) |
| `h264-rgba` | raw RGBA 1080p to H.264 | 1.33 | 1.37 | 1.03x (+3%) | 0.45 | 0.59 | **1.30x (+30%)** | 387 | 283 | 0.73x (-27%) | colour flags (to source: 42.70 vs 42.50 dB; 671 vs 668 KB) |
| `aac` | 10 min of samples to AAC | 9.59 | 8.57 | 0.89x (-11%) | 8.98 | 8.58 | 0.96x (-4%) | 16 | 14 | 0.92x (-8%) | same (28126) |
| `hls` | raw RGBA 1080p to HLS | 0.92 | 0.95 | 1.04x (+4%) | 0.19 | 0.43 | **2.31x (+131%)** | 209 | 112 | 0.54x (-46%) | colour flags (to source: 42.46 vs 42.35 dB; 1439 vs 1435 KB) |
| `gif` | 480x270 to GIF, colours for each picture | 4.10 | 4.23 | 1.03x (+3%) | 3.94 | 4.30 | 1.09x (+9%) | 33 | 20 | 0.61x (-39%) | same (36.03 dB; 6084 KB) |
| `shots-out` | RGBA 1080p to 60 numbered PNG | 18.49 | 14.77 | 0.80x (-20%) | 5.22 | 4.07 | 0.78x (-22%) | 222 | 108 | 0.49x (-51%) | same pixels (81.5 vs 74.0 MB, -9.2%) |
| `transcode` | 1080p film to 720p, H.264 and AAC | 4.79 | 4.71 | 0.98x (-2%) | 1.28 | 1.36 | 1.06x (+6%) | 189 | 209 | 1.11x (+11%) | same (770) |
| **Copying without decoding** | | | | | | | | | | | |
| `copy` | 10 min of 1080p to Matroska | 0.28 | 0.17 | 0.61x (-39%) | 0.21 | 0.17 | 0.84x (-16%) | 29 | 31 | 1.06x (+6%) | same (46126) |
| `copy-2h` | two hours to Matroska | 2.45 | 0.75 | 0.31x (-69%) | 1.76 | 0.75 | 0.43x (-57%) | 57 | 63 | 1.12x (+12%) | same packet data; 11 audio packet durations differ (FFmpeg 9 muxer) |
| `cut` | a piece of 10 min of 1080p | 0.13 | 0.08 | 0.65x (-35%) | 0.10 | 0.09 | 0.90x (-10%) | 24 | 24 | 1.01x (+1%) | expected audio boundary / end-packet difference |
| `cut-2h` | a piece of two hours | 1.56 | 0.52 | 0.34x (-66%) | 1.12 | 0.54 | 0.48x (-52%) | 86 | 90 | 1.05x (+5%) | expected audio boundary / end-packet difference |
| `join` | 10 min of 1080p three times over | 1.02 | 0.41 | 0.40x (-60%) | 0.67 | 0.42 | 0.63x (-37%) | 41 | 42 | 1.02x (+2%) | expected keyframe parameter sets & AAC priming difference |
| `join-2h` | two hours three times over | 9.70 | 2.10 | 0.22x (-78%) | 6.57 | 2.13 | 0.32x (-68%) | 203 | 218 | 1.08x (+8%) | same packet data; expected timestamp/duration difference |
| `take-sound` | the sound of 10 min of 1080p | 0.11 | 0.09 | 0.89x (-11%) | 0.08 | 0.10 | **1.22x (+22%)** | 24 | 26 | 1.09x (+9%) | same (28126) |
| `take-sound-2h` | the sound of two hours | 0.92 | 0.55 | 0.60x (-40%) | 0.66 | 0.56 | 0.85x (-15%) | 80 | 86 | 1.08x (+8%) | same (337512) |
| `swap-sound` | other sound for 10 min of 1080p | 0.29 | 0.16 | 0.53x (-47%) | 0.17 | 0.16 | 0.95x (-5%) | 25 | 29 | 1.14x (+14%) | same (46126) |
| `take-subtitles` | 3600 subtitles out of two hours | 0.27 | 0.18 | 0.67x (-33%) | 0.18 | 0.18 | 1.01x (+1%) | 14 | 16 | 1.17x (+17%) | same (14399) |
| **Input sources (270 MB Matroska)** | | | | | | | | | | | |
| `from-file` | sound of a 270 MB file | 1.41 | 0.44 | 0.31x (-69%) | 0.58 | 0.44 | 0.76x (-24%) | 21 | 18 | 0.88x (-12%) | same |
| `from-memory` | the same out of memory (the command reads the file) | 1.66 | 0.52 | 0.31x (-69%) | 0.65 | 0.52 | 0.81x (-19%) | 21 | **251** | **11.82x (+1082%)** | same |
| `from-feed` | the same out of a `Feed` (the command reads the file) | 1.68 | 0.52 | 0.31x (-69%) | 0.82 | 0.50 | 0.60x (-40%) | 21 | 37 | 1.77x (+77%) | same |
| `from-http` | the same from a server on this machine | 1.46 | 0.50 | 0.34x (-66%) | 0.59 | 0.51 | 0.87x (-13%) | 21 | 19 | 0.90x (-10%) | same |

---

## Notes on remaining differences

### Where wall clock, CPU, or memory is above `1.20x`

- **Single-thread per-frame `Filter` and `Writer` calls (`overlay`, `subtitles`, `scale`, `four`, `h264-rgba`, `hls`, `aac`)**: the `ffmpeg` CLI pipelines demuxing, filtering, colour conversion, and encoding across separate threads, whereas `Filter` and `Writer` run synchronously on the caller's thread so callers control each frame. On Linux all of these stay at `0.68x–1.10x` CPU (and use `14%–80%` less peak RSS than the CLI); when full-pipeline concurrency is wanted, `Transcoder` (`transcode`) pipelines across threads and runs at `0.91x` CPU / `0.82x` wall clock on Linux (`0.98x` / `1.06x` on macOS).
- **`overlay` CPU on macOS (`1.30x`)**: this is not host load. Four more runs on the same kind of Mac (Apple M5 Pro, macOS 27.3, FFmpeg 9.0.3, `--threads 4`, 5 rounds each, `62–66%` idle) gave `1.28x–1.33x` CPU; the two that counted them gave `1.49x` the instructions and `1.29x` the cycles. One run of 5 rounds on an Apple M5 Max (macOS 27.0.1, FFmpeg 9.0.2, load `24.5 → 22.4`) gave `1.12x`. All five used a `testsrc2` film in place of the source film. Memory stays `69%` lower (`77` vs. `250 MB`). The C bridge alone takes `1.47 s` of CPU for 120 frames on the M5 Pro, `0.38 s` more than with the command's flags and swscale's own last conversion (`1.09 s`):
  1. `+0.19 s`: `SCALE_OPTIONS` (`pion_ffmpeg_yuv.h`, handed to the graph as `scale_sws_opts` in `pion_ffmpeg.c`) converts both inputs from `rgba` to `yuva420p` with `accurate_rnd+full_chroma_int+full_chroma_inp` on top of the command's `bicubic`.
  2. `+0.18 s`: the library makes RGBA of what `overlay` gives in loops of its own (`end_in_yuv` and `yuva_convert` in `pion_ffmpeg_yuv.h`), where the command takes swscale's fast path. With the library's flags swscale would need `3.07 s` more than these loops do.
- **`rgba` (`2.45x`) and `take-sound` (`1.22x`) wall clock on macOS**: `rgba` uses nearly identical CPU (`1.06x`) and `55%` less memory (`75` vs. `167 MB`), with higher wall clock likely driven by sequential decode-then-convert on the caller thread and host load (`26.8`). `take-sound` is a lossless audio stream copy (`-vn -c copy` vs. `remux` with `Streams::Audio`) finishing in `0.08 s` vs. `0.10 s` (CPU `0.89x`), where a `0.02 s` short-run host-noise gap exceeds `1.20x`.
- **`from-memory` peak RSS (`284` vs. `58 MB` on Linux, `251` vs. `21 MB` on macOS)**: the `ffmpeg` CLI reads the 270 MB file from disk, whereas `from-memory` loads the 270 MB file into the caller's process memory first and passes it to `Reader::open_imm` without making a second copy.
- **`pick-each` (`290` vs. `99 MB`) and `thumbs` (`103` vs. `79 MB`) peak RSS on macOS**: `picture_at` (`pick-each`) uses automatic decoder thread count rather than `--threads 4`, which can scale up to all 18 logical CPUs on macOS (holding more decoder frame buffers while halving wall clock to `0.45x`). `thumbs` passes `--threads 4` explicitly on both sides, so its `+24 MB` RSS difference on macOS reflects per-process buffer overhead on FFmpeg 9.0.3 rather than automatic thread scaling. When both sides are pinned to 4 cores on Linux, `pick-each` uses `116` vs. `137 MB` (`0.84x`) and `thumbs` uses `105` vs. `121 MB` (`0.87x`).

### Expected output differences

- **RGBA decode & filter paths (`rgba`, `phone`, `pick`, `pick-each`, `thumbs`, `overlay`)**: the library uses higher-precision YUV/RGBA colour conversion flags (`bicubic+accurate_rnd+full_chroma_int`); when the CLI is given the same flags, PSNR is `69.0–70.4 dB` with a maximum channel difference of `1–4` (out of 255).
- **RGBA-to-encoded paths (`h264-rgba`, `av1-rgba`, `hls`)**: same colour-conversion rounding before encoding; PSNR against the raw RGBA source differs by `0.05–0.20 dB` and encoded sizes differ by `0.3%–0.6%`.
- **Lossless cut (`cut`, `cut-2h`)**: the CLI starts audio at the preceding video keyframe and marks the extra `45–46` audio packets as discarded, while the library starts audio at the requested timestamp per the package documentation; endpoints also differ by `1–5` packets and timestamps shift by a constant offset.
- **Lossless join (`join`, `join-2h`)**: on `join`, the CLI inserts 40-byte parameter sets into 417 keyframes and the library marks the 1024-sample AAC priming delay as skipped; on `join-2h`, packet payloads are identical and only timestamps and packet durations differ (`2` audio packet durations on Linux FFmpeg 7.1.6; `2` video and `2` audio packet durations on macOS FFmpeg 9.0.3).
- **PNG encoding (`shots-out`)**: decoded pixels are bit-identical (`inf dB`), while the library writes `6.5%–9.2%` smaller PNGs (`104.1` vs. `111.4 MiB` on Linux, `74.0` vs. `81.5 MiB` on macOS).
