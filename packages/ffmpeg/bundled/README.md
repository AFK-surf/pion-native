# A program's own FFmpeg

Builds of FFmpeg 9.0.3 that a program ships, so that its users install nothing. They are shared libraries under LGPL 2.1 or later: no GPL or nonfree part, no network, no devices, no programs. `ffmpeg::license()` returns `LGPL version 2.1 or later`.

## Use

```sh
sh bundled/fetch.sh windows-x86_64 slim ffmpeg-libs   # checked against the SHA-256 in prebuilt.tsv
```

`prebuilt.tsv` names the archives that are published. So far that is `windows-x86_64 slim` alone, in a prerelease made for this repository's CI, which may be removed again. The licences of the MinGW-w64 and GCC runtime, parts of which are in the DLLs, are missing from that archive: ship `licenses/windows-runtime/` from the `licenses.tar.gz` on the same release page with it. Archives that `build.sh` makes now contain them. Build any other as below and name it with `FFMPEG_ARCHIVE=<archive>`.

Then in the program's own `pion.toml` (a whole one: [`e2e/bundled/pion.toml`](../e2e/bundled/pion.toml)):

```toml
[link.linux]
search_paths = ["ffmpeg-libs/lib"]
rpaths = ["$ORIGIN/lib"]            # macOS: "@executable_path/lib"

[link.dep.ffmpeg]
cc_flags = ["-Iffmpeg-libs/include"]
```

and copy the libraries next to the program, into the directory that `rpaths` names. On Windows the DLLs go beside the `.exe`; on Android into `jniLibs/arm64-v8a`; on iOS each `.framework` is embedded and signed with the app. Without these lines the package links the system's FFmpeg as before.

**Check before a release which libraries the program really uses**: `otool -L <program>` on macOS has to show all six under `@rpath`, `ldd <program>` on Linux in the program's own directory. The compiler searches the `search_paths` of dependencies before the program's, so a package that names a system directory there makes the program link the FFmpeg in it. The packages of this repository do not; another one may. If its FFmpeg has another major version than the headers, every open fails with `Other(ffmpeg::LIBRARY_VERSION)` and `message` says which library it is; one of the same major version goes unnoticed.

## What is in it

| | `full` | `slim` |
| --- | --- | --- |
| Decoders | all of FFmpeg's, and AV1 through dav1d | H.264, H.265, AV1, VP8, VP9, MPEG-2, MPEG-4, AAC, MP3, Opus, Vorbis, FLAC, ALAC, AC-3, PCM, common images |
| Encoders without hardware | FFmpeg's own, VP8 / VP9 (libvpx), Opus (libopus), MP3 (LAME) | MPEG-4, MPEG-2, FFV1, AAC, MP2, FLAC, PCM, images |
| Files | all | mp4, m4a, mov, 3gp, mkv, mka, webm, ts, mp3, aac, wav, flac, ogg, gif, avi, images |
| Filters | all that LGPL allows | about 110 common ones |

FFmpeg has no H.264 or H.265 encoder of its own, and the usual ones are GPL. The system's encoder does it instead:

| System | Encoder |
| --- | --- |
| macOS, iOS | `h264_videotoolbox`, `hevc_videotoolbox` |
| Windows | `h264_mf`, `hevc_mf` |
| Android | `h264_mediacodec`, `hevc_mediacodec` |
| Linux | `h264_vaapi`, `hevc_vaapi`, where the machine has libva, a driver and a device for it (not tried on one yet) |

`has_encoder` says whether a build contains an encoder, not whether this machine can run it: only `Writer::create` tells. On Android it can also fail on a machine that is too busy: the system gives a codec 1.5 s for each step of its start, and ends it after that.

How far each target is proven:

| Target | |
| --- | --- |
| Linux x86_64 | the package's C and Pion tests, and the example in a container without FFmpeg; `libopenh264` with Cisco's library |
| macOS arm64 | the same tests, and the example encoding H.264 with VideoToolbox |
| macOS x86_64 | the C tests and the example under Rosetta; not on an Intel Mac |
| iOS simulator arm64 (iOS 27) | the C tests and the example, encoding H.264 with VideoToolbox |
| Android arm64 | the C tests and the example on an emulator (Android 15), encoding H.264 with its software codec; no real device |
| iOS arm64 | the tests and the example link; not run |
| Windows x86_64 | the C tests on Windows Server, encoding H.264 with Media Foundation in software: `slim` in CI, `full` in one separate run, with the example; no graphics card |
| Linux arm64 | built; not run |
| VAAPI encoding | not verified on a device; copying pictures to one and back is tested with a mock libva, as before 2.21 (Debian 12, Ubuntu 24.04) and newer |

libva is loaded when it is first used, so a Linux program starts without it. `libopenh264` is there for Linux machines without such a device; see below. The Linux libraries need glibc 2.31 or later.

### OpenH264 on Linux

Cisco pays the H.264 patent fees for its own binary of OpenH264, on terms ([text](https://www.openh264.org/BINARY_LICENSE.txt)) that forbid shipping it with a program. So this package neither contains nor downloads it. A program that wants it calls `ffmpeg::load_openh264("/absolute/path/libopenh264-2.7.0-linux64.8.so")` once and then uses the encoder `libopenh264`. The version has to be 2.7, and a process can load only one such file. The program has to:

1. have the user's machine download the binary from Cisco, separately from the program;
2. let the user switch its use on and off;
3. show "OpenH264 Video Codec provided by Cisco Systems, Inc." where that switch is;
4. reproduce the text of Cisco's licence, with these conditions, where it shows licences.

Cisco's patent licence covers personal use and other unpaid use only. OpenH264 built from source is under the BSD licence, without the patent licence.

## Build

```sh
podman build -t pion-ffmpeg-build bundled                                      # Linux and Windows targets
podman run --rm -v "$PWD/bundled:/src:ro" -v "$PWD/out:/out" pion-ffmpeg-build sh /src/build.sh linux-x86_64 full /out
sh bundled/build.sh macos-arm64 full out                                       # Apple targets, on a Mac
ANDROID_NDK=... sh bundled/build.sh android-arm64 full out
PIONC=... sh bundled/test.sh linux-x86_64 full out/ffmpeg-linux-x86_64-full.tar.xz
```

`sources.tsv` pins every source by SHA-256, `Containerfile` the compilers. Each archive holds the headers, the libraries, and in `licenses/` the licences, `SOURCE.txt`, `sources.tsv` and `BUILD.txt` with the compiler and the configure line. `build.sh` fails when FFmpeg's configure does not report LGPL 2.1, or when a library needs one that is not part of the system.

## What a program that ships them has to do

The licence is LGPL 2.1 ([text](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html)); FFmpeg's own checklist is at <https://ffmpeg.org/legal.html>. The form chosen here is section 6(b): shared libraries that the user can replace. Linking them statically would oblige every program to hand out its object files (section 6(a)).

1. Say that the program uses FFmpeg under the LGPL 2.1, and ship the files in `licenses/`, which also say where the source is. Where the program shows copyright notices, show FFmpeg's among them.
2. Offer the exact sources where the program is offered: the archives of `sources.tsv` and this directory (`build.sh`, `shims/`, `Containerfile`).
3. Allow in the terms of use that users modify the program for their own use, and reverse engineer it to debug such changes.
4. Leave the libraries as separate files under their names, and do not stop a user's own build of them from loading. On macOS the hardened runtime does stop it: such a program needs the `com.apple.security.cs.disable-library-validation` entitlement.
5. Credit the Independent JPEG Group in the program's documentation: a few files of FFmpeg are based on its work.
6. On iOS users cannot replace a library in a signed app: also offer what is needed to link and sign the app again with a changed FFmpeg. Whether the App Store's terms agree with the LGPL is disputed; ask a lawyer first.

### Patents (not legal advice)

These licences grant no third party's patents. H.264, H.265 and AAC are covered by patent pools in some countries, decoding included, and using the system's encoder is no promise of a licence. Have commercial distribution checked.
