# The FFmpeg that comes along

Builds of FFmpeg 9.0.3 that a program ships, so that its users install nothing. On Linux, macOS and Windows a program gets one of them without saying anything. They are shared libraries, without devices, programs or anything nonfree. All but one are under LGPL 2.1 or later, those with `-text` under LGPL 3 ([why](#text-and-subtitles)), and have no GPL part; `ffmpeg::license()` returns `LGPL version 2.1 or later` for them.

**`full-gpl` is under GPL 2 or later, and so has to be every program that is passed on with it** ([more](#x264-and-x265)). There `ffmpeg::license()` returns `GPL version 2 or later`.

## Use

| Target of `pionc` | A program that says nothing | `prebuilt = "text"` | `prebuilt = "gpl"` | `prebuilt = "slim"` |
| --- | --- | --- | --- | --- |
| Linux x86_64, arm64 (glibc 2.31 or later); macOS arm64, x86_64 (11 or later); Windows x86_64 | `full` | `full-text` | `full-gpl` | `slim` |

`pionc` downloads the archive, checks its SHA-256 against the one in [`pion.toml`](../pion.toml) and puts the libraries beside the program and the licences in `licenses/ffmpeg/`. `prebuilt.tsv` lists the same archives, with the commit and the compiler used to build each one.

The Windows archives use `.tar.gz` for compatibility with Pion before 0.2.0. They are about 25% larger than they would be with `.tar.xz`. Older versions of `pionc` used the system's `tar`, which cannot read xz on Windows Server 2022.

For iOS, Android and the other flavours below, or a build of your own, build it as [described](#build) and unpack it with `FFMPEG_ARCHIVE=<archive> sh bundled/fetch.sh <target> <flavour> ffmpeg-libs`. Then in the program's own `pion.toml` (a whole one: [`e2e/bundled/pion.toml`](../e2e/bundled/pion.toml)):

```toml
[link.linux]
search_paths = ["ffmpeg-libs/lib"]
rpaths = ["$ORIGIN/lib"]            # macOS: "@executable_path/lib"

[link.dep.ffmpeg]
prebuilt = "none"                   # not the one that comes along
cc_flags = ["-Iffmpeg-libs/include"]
```

and copy the libraries next to the program, into the directory that `rpaths` names. On Windows the DLLs go beside the `.exe`; on Android into `jniLibs/arm64-v8a`; on iOS each `.framework` is embedded and signed with the app. With `prebuilt = "none"` alone the package links the system's FFmpeg.

**Check before a release which libraries the program really uses**: `otool -L <program>` on macOS has to show all six under `@rpath`, `ldd <program>` on Linux in the program's own directory. The compiler searches the `search_paths` of dependencies before the program's, so a package that names a system directory there makes the program link the FFmpeg in it. The packages of this repository do not; another one may. If its FFmpeg has another major version than the headers, every open fails with `Other(ffmpeg::LIBRARY_VERSION)` and `message` says which library it is; one of the same major version goes unnoticed.

## What is in it

| | `full` | `slim` |
| --- | --- | --- |
| Decoders | all of FFmpeg's, and AV1 through dav1d | H.264, H.265, AV1, VP8, VP9, MPEG-2, MPEG-4, FLV1, AAC, MP3, Opus, Vorbis, FLAC, ALAC, AC-3, PCM, common images, raw pictures, subtitles as text and as pictures (PGS, DVD, DVB), closed captions |
| Encoders without hardware | FFmpeg's own, AV1 (SVT-AV1), VP8 / VP9 (libvpx), Opus (libopus), MP3 (LAME) | MPEG-4, MPEG-2, FLV1, FFV1, raw pictures, AAC, MP2, FLAC, PCM, images, subtitles |
| Files | all | mp4, m4a, mov, 3gp, mkv, mka, webm, ts, flv, mp3, aac, wav, flac, ogg, gif, avi, images, subtitles (srt, ass, vtt, sup, idx), raw H.264, H.265, pictures and PCM; written only: DASH, segments |
| Filters | all that LGPL allows | about 110 common ones |
| Addresses (`open_url`) | `http`, `rtmp`, `rtsp`, `tcp`, `udp` and others. With system TLS on macOS, iOS and Windows, also `https`, `rtmps` and `rtsps`. No TLS on Linux or Android. No SRT or RIST | `http`, `rtmp`, `tcp`, `udp` and, where `full` has TLS, `https` and `rtmps`. No RTSP or `tee` |
| [Cards of NVIDIA](#nvidia), on Linux and Windows | decode, encode and scale | the same, but for MPEG-1 |

All of these builds decode AV1. On Linux and Windows even `slim` can encode it with `av1_nvenc` on a card that supports it. `slim-av1` adds the software encoder of `full` (see [AV1](#av1)).

Neither can write text into pictures. `full-text` and `slim-text` can, and are the same otherwise; see [Text and subtitles](#text-and-subtitles). `full-gpl` is `full-text` with x264, x265 and the filters of FFmpeg that are GPL; see [x264 and x265](#x264-and-x265).

FFmpeg has no H.264 or H.265 encoder of its own, and the usual ones, x264 and x265, are GPL and only in `full-gpl`. In the other builds these do it instead:

| System | Encoder |
| --- | --- |
| macOS, iOS | `h264_videotoolbox`, `hevc_videotoolbox` |
| Windows | `h264_mf`, `hevc_mf`; `libopenh264` where Windows has no H.264 encoder, as on Windows Server without Media Foundation and the N editions. By name also `h264_nvenc`, `hevc_nvenc` and `av1_nvenc`, on [a card of NVIDIA](#nvidia) |
| Android | `h264_mediacodec`, `hevc_mediacodec` |
| Linux | `libopenh264` (H.264 only). By name also `h264_vaapi`, `hevc_vaapi`, where the machine has libva, a driver and a device for it (not tried on one yet), and `h264_nvenc`, `hevc_nvenc` and `av1_nvenc`, on [a card of NVIDIA](#nvidia) |

`has_encoder` says whether a build contains an encoder, not whether this machine can run it: only `Writer::create` tells. For those of NVIDIA it says whether they work here, since nearly every machine is without. On Android it can also fail on a machine that is too busy: the system gives a codec 1.5 s for each step of its start, and ends it after that.

How far each target is proven:

| Target | |
| --- | --- |
| Linux x86_64 | the package's C and Pion tests, and the example in a container without FFmpeg, encoding H.264 with the `libopenh264` in it, and with Cisco's in its place |
| macOS arm64 | the same tests, and the example encoding H.264 with VideoToolbox |
| macOS x86_64 | the C tests and the example under Rosetta; not on an Intel Mac |
| iOS simulator arm64 (iOS 27) | the C tests and the example, encoding H.264 with VideoToolbox |
| Android arm64 | the C tests and the example on an emulator (Android 15), encoding H.264 with its software codec; no real device |
| iOS arm64 | the tests and the example link; not run |
| Windows x86_64 | the C tests on Windows Server, encoding H.264 with Media Foundation in software: `slim` in CI, `full` in one separate run, with the example; no graphics card |
| Linux arm64 | the C tests, those of connections included, and a program that `pionc` builds with it, on Ubuntu 24.04: `full`, `slim`, and the two of the next row |
| `full-text`, `full-gpl` | the C tests, those of connections and Chinese drawn by `subtitles` and `drawtext` included, on Linux x86_64, macOS arm64, and macOS x86_64 under Rosetta. Linux arm64: the same, on Ubuntu 24.04. Windows x86_64, on Windows Server 2022 and 2025: the C tests without those of connections, and a program built by `pionc` that draws Chinese and encodes H.264 |
| The system's own fonts, in the same two | two Chinese characters drawn without naming a font, and the pictures looked at. By CI: Ubuntu 26.04 with fontconfig, and a container without it; macOS 15 and 26; Windows Server 2022. By hand: Debian 12, Ubuntu 20.04 and 24.04, Fedora, macOS 27 |
| `slim-text` | Linux x86_64: all of the tests above, and Chinese drawn by `subtitles` and `drawtext`. macOS arm64: the C tests, Chinese included. Windows x86_64: the same under wine, but for one refusal that wine words otherwise. iOS, Android, Linux arm64: built; not run, nor is `full-text` for iOS and Android |
| AV1 encoding with SVT-AV1 (`full`, `slim-av1`) | Linux x86_64, macOS arm64: the C tests with both. Windows x86_64: the same under wine. macOS x86_64: the same under Rosetta. Linux arm64: the C tests with `full`. iOS, Android: `full` built; not run |
| Cards of NVIDIA | Linux x86_64, driver 580.82.07. On a Tesla T4 and an L4 the C tests checked `h264_nvenc` and `hevc_nvenc` picture by picture, including decoding and scaling, 4K, 10-bit HEVC and two films at once. On the T4 we also tested a card that fails in the middle. On the L4, `full` and `slim` both encoded AV1 with `av1_nvenc`. We checked the pictures and their times, including 10-bit PQ and HLG. CI tests machines without a card and simulates a driver with the system's FFmpeg. Windows and Linux arm64 with a card remain untested. |
| VAAPI encoding | not verified on a device; copying pictures to one and back is tested with a mock libva, as before 2.21 (Debian 12, Ubuntu 24.04) and newer |

libva is loaded when it is first used, so a Linux program starts without it. The Linux libraries need glibc 2.31 or later.

### AV1

Every build decodes AV1, with dav1d. `full` and `slim-av1` (`slim-text-av1` with text) also encode it, with [SVT-AV1](https://gitlab.com/AOMediaCodec/SVT-AV1) 4.3.0: `encoder: "libsvtav1"`. In a build without it `Writer` answers `NoCodec`, and `message()` says which build to take.

What it adds, in KB (1024 bytes), to the six libraries and to the packed archive:

| | Without | With AV1 | More | The packed archive |
| --- | ---: | ---: | ---: | ---: |
| Linux x86_64, `slim` | 14,804 | 19,667 | +4,863 (+33%) | +1,630 |
| Linux x86_64, `full` | 29,112 | 33,975 | +4,863 (+17%) | +1,615 |
| Windows x86_64, `slim` | 14,246 | 19,130 | +4,884 (+34%) | +1,586 |
| Windows x86_64, `full` | 28,798 | 33,680 | +4,882 (+17%) | +1,575 |
| macOS arm64, `slim` | 11,320 | 14,406 | +3,086 (+27%) | +1,009 |
| macOS arm64, `full` | 24,773 | 27,859 | +3,086 (+12%) | +978 |
| Android arm64, `slim` | 11,177 | 14,459 | +3,282 (+29%) | +1,158 |

That is why `slim` goes without. For Windows the packed archive is a `.tar.xz` here, and in the table [below](#text-and-subtitles) too; in the `.tar.gz` that it is now, the same takes about a quarter more.

How it compares, with one real clip (`tractor_1080p25`, 1920x1080, 690 pictures) on 12 threads of an Intel Xeon at 2.2 GHz under Linux. x264 and x265 are GPL and only in `full-gpl`; they are here to compare with. The quality is VMAF 95 for all, sizes and speeds there interpolated between four values of `crf`; one core and memory were measured at `crf` 35 for AV1, 23 for x264 and 26 for x265.

| | Size | Against x264 | Pictures/s, 12 threads | Pictures/s, one core | Memory |
| --- | ---: | ---: | ---: | ---: | ---: |
| `libsvtav1`, `preset` 6 | 9.7 MB | -37% | 28 | 4.8 | 1,585 MB |
| `libsvtav1`, `preset` 8 | 12.1 MB | -22% | 65 | 10.4 | 1,038 MB |
| `libsvtav1`, `preset` 10 | 15.2 MB | -2% | 131 | 21.0 | 1,002 MB |
| `libsvtav1`, `preset` 12 | 17.6 MB | +13% | 137 | 22.7 | 996 MB |
| x264, `medium` | 15.5 MB | | 42 | 5.9 | 836 MB |
| x265, `medium` | 12.5 MB | -19% | 17 | 2.6 | 661 MB |

What the pictures show changes a lot, so here are three clips more, on the same machine: size against x264 `medium` at the same VMAF, and pictures/s on 12 threads.

| | VMAF | `preset` 8 | `preset` 10 | Pictures/s: 8, 10, x264 |
| --- | ---: | ---: | ---: | --- |
| Camera, `tractor` | 95 | -22% | -2% | 65, 131, 42 |
| Animation, the trailer of Sintel, 690 pictures | 95 | -36% | -8% | 97, 196, 59 |
| Screen, reading and scrolling a web page, 130 pictures | 97.5 | -86% | -63% | 52, 165, 79 |
| Screen, stepping through code in a debugger, 130 pictures | 95 | -58% | **+32%** | 69, 190, 121 |

- **`preset`**: 8 to begin with, whatever the pictures show: it was the smallest of the three for each clip. 6 for still smaller files, 10 where it has to be fast. Not 12: it is hardly faster than 10, and SVT-AV1 itself warns of visible faults from 10 on.
- **Screen recordings**: stay at 8. It is slower than x264 there, but the files are less than half the size. 10 can make them larger than x264 does.
- **Memory** is about 1 GB at `preset` 8 for 1920x1080 and goes by the number of threads. `("svtav1-params", "lp=2")` holds it down: at `preset` 8, `lp=1` takes 373 MB (11 pictures/s), `lp=2` 486 MB (28), `lp=4` 841 MB (58). The file is the same to the byte.
- These are four clips, and VMAF was made for films, not for text on a screen. Try your own.

The clips are from <https://media.xiph.org/video/>: `tractor_1080p25`, pictures 250 to 939 of `sintel_trailer_2k_1080p24` (© Blender Foundation, CC BY 3.0), and the first 130 of `Wikipedia_1920x1080p30` (CC0) and `Debugging_1920x1080_30fps_8bit_420` (Netflix, CC BY 4.0).

Two buffers of SVT-AV1 4.3.0 are made larger than in its release (`build_svtav1` in `build.sh`). It writes the header of a picture beyond the first one when the picture is tiny, and with AVX2 it reads 8 bytes behind the second one at some widths, 854 and 1048 among them. The bytes it encodes stay the same. A system's SVT-AV1 has both faults. `Writer` therefore refuses tiny pictures with every build; the 8 bytes that are read are not used.

No option in `svtav1-params` names a file: they are all numbers, switches and names of a mode, so none of them opens one. (Checked in the source of 4.3.0.) But **do not take `resize-*` and `superres-*` from a user**: they make the encoder shrink the pictures, and SVT-AV1 4.3.0 then hangs or crashes at some sizes, with `resize-mode=1:resize-denom=16` for example at 90 x 480, 256 x 1000 and 1000 x 1000. 1920 x 1080, 1080 x 1920 and 720 x 1280 worked, but that is no promise for others. `Writer` passes them on as they are. To make a film smaller, give the encoder smaller pictures.

An option that SVT-AV1 does not know, or a value that it cannot take, is `BadOption`; the `ffmpeg` command only warns and goes on without it.

The encoder lies in `avcodec`, so there is no further library to ship. What it would write to the program's stderr is compiled out, and with it the log file that the environment variable `SVT_LOG_FILE` names otherwise.

| Part of SVT-AV1 | Licence |
| --- | --- |
| itself | BSD 3-Clause Clear, older parts BSD 2-Clause, both with the Alliance for Open Media Patent License 1.0 |
| assembly from dav1d | BSD 2-Clause |
| `fastfeat` | BSD 3-Clause |
| `x86inc.asm` | ISC |
| `safestringlib`, `vector` | MIT |

All the texts, the patent licence among them, are in `licenses/svt-av1.txt`. FFmpeg's configure counts SVT-AV1 neither as GPL nor as nonfree, nor asks for LGPL 3 because of it. These licences ask only that their notices go along (the FSF lists the Clear BSD licence as compatible with GPL 2 and 3), and the patent licence is a grant beside them, not a condition on copying. So the six libraries stay under LGPL 2.1 or later, and what a program has to do is [the same](#what-a-program-that-ships-them-has-to-do) as without the encoder.

### Text and subtitles

`full-text` and `slim-text` have three filters more: `subtitles` and `ass` burn a subtitle file into the pictures, `drawtext` writes a line of text. Shaping (Arabic, Indic scripts), text from right to left and lines of Chinese or Japanese that have no space to end at are in. Colour emoji are not. The subtitle file has to be UTF-8.

A font is never part of it:

| | Where fonts come from |
| --- | --- |
| `subtitles`, `ass` on Windows, macOS, iOS, Linux | what the subtitle file brings, the folder `fontsdir` if one is given, and the system's |
| `subtitles`, `ass` on Android | only the first two |
| `drawtext` everywhere | the file `fontfile`, which has to be named. Of a `.ttc` with several fonts it takes the first, which in `NotoSansCJK-Regular.ttc` is the Japanese one: for Chinese shapes name a file with that font alone |

An SRT file asks for Arial, an ASS script for what its styles name. Where that font is not there, cannot be drawn or lacks characters, another one that has them stands in:

- **Windows** (DirectWrite) and **macOS, iOS** (Core Text) have fonts for nearly every script and say which one to take, but a container of Windows Server Core has Lucida Console alone. For Chinese newer systems of Apple name PingFang, whose outlines nobody else can draw (boxes, on macOS 15, 26 and 27), so the next one in their list is taken. A font that Apple only offers for download is not fetched: that opens a window, and the program waits until somebody clicks.
- **Linux** has the fonts that are installed. The system's fontconfig says which one to take; it is opened when a program first draws a text, so a program starts without it too. Where there is none, or no configuration for it, as in slim containers, the package looks itself: in `~/.local/share/fonts`, `~/.fonts`, `/usr/local/share/fonts` and `/usr/share/fonts`. One package has Latin, Chinese, Japanese and Korean: `fonts-noto-cjk` on Debian and Ubuntu, `google-noto-sans-cjk-vf-fonts` on Fedora. Where fontconfig finds no folder to keep its list of the fonts in (a container whose user has no home), it writes `Fontconfig error: No writable cache directories` to stderr and goes through all of them anew in every program: that takes longer, and the text is drawn all the same.

Without any font for a text the filter fails with `NO_FONT`, which FFmpeg itself does not: it leaves the text out. A letter that no font has is that error too in the one line of `transcode`; with a `Transcoder` it is none, `missing_text` names it, and `fonts` says which fonts were taken ([more](../README.md#fonts-of-drawn-subtitles)). To have the same pictures on every machine, bring the font and name it. The styles of an ASS script name their own, and `force_style` replaces those too:

```pion
let fonts = "/opt/app/fonts" // with NotoSansCJK-Regular.ttc in it, for example
let text = ffmpeg::filter_path(srt)
let graph = "subtitles=\{text}:fontsdir=\{ffmpeg::filter_path(fonts)}:force_style='FontName=Noto Sans CJK SC'"
let f = ffmpeg::Filter::open(graph, [video], files=[srt, fonts], check_text=true)?
```

What they add, in KB (1024 bytes):

| | The six libraries | With text | More | The packed archive |
| --- | ---: | ---: | ---: | ---: |
| Linux x86_64, `slim` | 14,640 | 17,235 | +2,595 (+18%) | +881 |
| Linux x86_64, `full` | 29,112 | 31,703 | +2,591 (+9%) | +880 |
| Linux arm64, `slim` | 11,220 | 13,678 | +2,459 (+22%) | +827 |
| Windows x86_64, `slim` | 14,090 | 16,546 | +2,456 (+17%) | +837 |
| Windows x86_64, `full` | 28,798 | 31,252 | +2,454 (+9%) | +873 |
| macOS arm64, `slim` | 11,172 | 13,465 | +2,293 (+21%) | +708 |
| macOS arm64, `full` | 24,773 | 27,049 | +2,276 (+9%) | +690 |
| iOS arm64, `slim` | 10,963 | 13,190 | +2,227 (+20%) | +693 |
| Android arm64, `slim` | 11,027 | 13,480 | +2,453 (+22%) | +750 |

The builds without `-text` are as before.

The table was made with 0.12. What `slim` got since (subtitles that are pictures, closed captions, raw streams, DASH, segments) adds 147 KB to the six libraries on macOS arm64, 156 on Windows and 164 on Linux. Finding the fonts of the system adds 12 KB more to the builds with text on Linux, and less than 1 on macOS and Windows.

| Library | Version | Licence |
| --- | --- | --- |
| libass | 0.17.5 | ISC |
| FreeType | 2.15.0 | FreeType Licence (its other choice, GPL 2, is not taken) |
| HarfBuzz | 15.2.0 | "Old MIT" |
| FriBidi | 1.0.18 | LGPL 2.1 or later |
| libunibreak | 8.0.1 | zlib |
| fontconfig, on Linux | 2.15.0 | its own, like MIT. Only its headers are used: the library is the system's |

FFmpeg's configure counts none of them as GPL or nonfree, nor asks for LGPL 3 because of one. FriBidi asks for the same as FFmpeg does, and since it lies in `avfilter`, which the user can replace, the same steps satisfy it. The others ask only that their notices go along: they are in `licenses/`, with those of single files that have their own.

FreeType's licence asks for one thing more, that the program's documentation names it: "Portions of this software are copyright © 2026 The FreeType Project (https://freetype.org). All rights reserved." For this condition FreeType itself and the FSF call the licence compatible with GPL 3, but not with GPL 2. LGPL 2.1 forbids further restrictions in words like those of GPL 2, so read strictly it does not go together with FreeType's licence either. FFmpeg and FriBidi are under LGPL 2.1 *or later*, so **the `-text` builds are passed on under LGPL 3**: their `licenses/` contain its text and that of GPL 3, which it adds to, and `SOURCE.txt` says so. That is our reading, not legal advice: have it checked before you sell a program with them.

### x264 and x265

`full-gpl` has what FFmpeg offers under the GPL only: [x264](https://www.videolan.org/developers/x264.html) for H.264 and [x265](https://www.x265.org/) for H.265, both with 8 and 10 bits, and 28 filters, among them `eq`, `boxblur`, `hqdn3d`, `delogo`, `cropdetect`, `perspective`, `stereo3d` and `tinterlace`. It can write text into pictures like `full-text`. When a program names no encoder, H.264 comes from `libx264`, with the same settings as from the `ffmpeg` command. There is one for Linux, Windows and macOS, none for iOS and Android.

**A program that is passed on with it has to be under the GPL itself, as a whole and with its source.** That is why nobody gets it without writing `prebuilt = "gpl"`. Running a program on machines of one's own is not passing it on, so a service on one's own servers is free to use it. [What there is to do](#what-a-program-that-ships-them-has-to-do).

What it has more than `full-text`, in KB (1024 bytes):

| | `full-text` | `full-gpl` | More | The packed archive |
| --- | ---: | ---: | ---: | ---: |
| Linux x86_64 | 37,655 | 52,998 | +15,343 (+41%) | +2,007 |
| Linux arm64 | 30,282 | 38,344 | +8,062 (+27%) | +2,145 |
| macOS arm64 | 30,413 | 38,306 | +7,893 (+26%) | +1,529 |
| macOS x86_64 | 39,898 | 54,512 | +14,614 (+37%) | +1,849 |
| Windows x86_64 | 37,210 | 52,840 | +15,630 (+42%) | +3,227 |

| Library | Version | Licence |
| --- | --- | --- |
| x264 | 0.165 (commit `b35605a`) | GPL 2 or later |
| x265 | 4.2 | GPL 2 or later |
| FreeType, in this build | 2.15.0 | GPL 2, the other one of its two choices: its own licence does not go together with GPL 2 |

x265 is written in C++. What it needs of the C++ runtime lies in `avcodec` on Linux and Windows (GCC's, under the GCC Runtime Library Exception), so no system has to have one, and is the system's on macOS.

### OpenH264

The builds for Linux and Windows contain [OpenH264](https://github.com/cisco/openh264) 2.7.0, built here from Cisco's source, which is under the BSD licence (`licenses/openh264.txt`). It adds 0.7 MB to `avcodec`. At the same quality its files are one and a half times to twice as large as x264's, so a film gets more bits by default ([measured](../README.md#h264-without-x264)).

**It comes without Cisco's patent licence.** Cisco pays the H.264 patent fees for the binary that Cisco itself hands out, and for no other. For the one in here whoever publishes the program is responsible.

A program that would rather use Cisco's calls `ffmpeg::load_openh264("/absolute/path/libopenh264-2.7.0-linux64.8.so")` once, on Linux, before it encodes; `libopenh264` is that one from then on. The version has to be 2.7, and a process can load only one such file. Cisco's terms ([text](https://www.openh264.org/BINARY_LICENSE.txt)) forbid shipping it with a program, so this package neither contains nor downloads it, and the program has to:

1. have the user's machine download the binary from Cisco, separately from the program;
2. let the user switch its use on and off;
3. show "OpenH264 Video Codec provided by Cisco Systems, Inc." where that switch is;
4. reproduce the text of Cisco's licence, with these conditions, where it shows licences.

Cisco's patent licence covers personal use and other unpaid use only.

### NVIDIA

The builds for Linux and Windows decode, encode and scale on [cards of NVIDIA](../README.md#graphics-cards-of-nvidia), with the driver that the machine has.

**What is NVIDIA's in here, and on what terms**: four source files, the headers `dynlink_cuviddec.h`, `dynlink_nvcuvid.h` and `nvEncodeAPI.h` and FFmpeg's filter `vf_scale_cuda.c`, all under the MIT licence: anybody may use them, change them and pass them on, in closed programs too, as long as the text of the licence goes along, which is in `licenses/nvidia.txt`.

- **The headers** come from [nv-codec-headers](https://github.com/FFmpeg/nv-codec-headers) 12.0.16.2, which FFmpeg's developers keep for this. Two more of its files go in, `dynlink_cuda.h` and `dynlink_loader.h`, under the same licence. All five only say how to call the driver; nothing of the driver is in them.
- **Nothing here is nonfree**, and `build.sh` never says `--enable-nonfree`. FFmpeg's configure asks for that with NVIDIA's own compiler and its SDK (`--enable-cuda-nvcc`, `--enable-cuda-sdk`). Neither is used: clang compiles the scaling for the card (`--enable-cuda-llvm`), and the headers take the place of the SDK. So the licences of the builds are the same as before.
- **The driver is not part of it.** It comes with the card, from NVIDIA, under NVIDIA's own terms. Nothing links to it: a program starts without it, and loads it out of the system when it is needed (`libcuda.so.1`, `libnvcuvid.so.1`, `libnvidia-encode.so.1`; `nvcuda.dll`, `nvcuvid.dll`, `nvEncodeAPI64.dll`).
- **The oldest driver that encodes** is 520.56.06 on Linux and 522.25 on Windows, as the headers say. Newer headers would ask for a newer driver, those of version 13.0 for 570, and have nothing that is used here.
- **Of FFmpeg's `scale_cuda`** only what the package asks for is in here: `bicubic`, to the format of the pictures or to NV12. The driver compiles the whole of it when the first film is scaled. With all of FFmpeg's 624 parts that took it 10 s beside a Tesla T4, with the 66 that are left about 1 s.

What NVIDIA added from the seventh build to the eighth, in KB (1024 bytes)

| | The six libraries before | With NVIDIA | More | The packed archive |
| --- | ---: | ---: | ---: | ---: |
| Linux x86_64, `slim` | 15,697 | 15,913 | +216 (+1.4%) | +28 |
| Linux x86_64, `full` | 35,047 | 35,260 | +213 (+0.6%) | -100 |
| Linux arm64, `slim` | 12,124 | 12,328 | +204 (+1.7%) | +51 |
| Linux arm64, `full` | 27,811 | 28,020 | +209 (+0.8%) | -51 |
| Windows x86_64, `slim` | 15,155 | 15,350 | +195 (+1.3%) | -121 |
| Windows x86_64, `full` | 34,755 | 34,954 | +199 (+0.6%) | -431 |

With these builds the archives are packed harder too (`xz -9`, and `libdeflate-gzip -12` for Windows), which makes up for most of it.

## Build

```sh
podman build -t pion-ffmpeg-build bundled                                      # Linux and Windows targets
podman run --rm -v "$PWD/bundled:/src:ro" -v "$PWD/out:/out" pion-ffmpeg-build sh /src/build.sh linux-x86_64 full /out   # or slim, slim-av1, full-text, slim-text, slim-text-av1, full-gpl
sh bundled/build.sh macos-arm64 full out                                       # Apple targets, on a Mac
ANDROID_NDK=... sh bundled/build.sh android-arm64 full out
PIONC=... sh bundled/test.sh linux-x86_64 full out/ffmpeg-linux-x86_64-full.tar.xz
```

`sources.tsv` pins every source by SHA-256, `Containerfile` the compilers. Each archive holds the headers, the libraries, and in `licenses/` the licences, `SOURCE.txt`, `sources.tsv` and `BUILD.txt` with the compiler and the configure line. `build.sh` fails when FFmpeg's configure does not report LGPL 2.1 or later (for `full-gpl`: GPL 2 or later), or when a library needs one that is not part of the system.

## What a program that ships them has to do

**With `full-gpl`** the whole program is under the GPL, version 2 or later ([text](https://www.gnu.org/licenses/old-licenses/gpl-2.0.html)). Whoever gets it gets its source too, with the sources of these libraries (the archives of `sources.tsv` and this directory) and the files in `licenses/`, and may pass all that on. Nothing may be linked into it whose licence does not go together with the GPL. Of the list below, which is for all other builds, it is point 5 that holds here too.

In the others the licence is LGPL 2.1 ([text](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html)), for a `-text` build LGPL 3 ([text](https://www.gnu.org/licenses/lgpl-3.0.html)); FFmpeg's own checklist is at <https://ffmpeg.org/legal.html>. The form chosen here is section 6(b) of LGPL 2.1, 4(d)(1) of LGPL 3: shared libraries that the user can replace. Linking them statically would oblige every program to hand out its object files (section 6(a)).

1. Say that the program uses FFmpeg under the LGPL 2.1, or 3 for a `-text` build, and ship the files in `licenses/`, which also say where the source is. Where the program shows copyright notices, show FFmpeg's among them.
2. Offer the exact sources where the program is offered: the archives of `sources.tsv` and this directory (`build.sh`, `shims/`, `Containerfile`).
3. Allow in the terms of use that users modify the program for their own use, and reverse engineer it to debug such changes.
4. Leave the libraries as separate files under their names, and do not stop a user's own build of them from loading. On macOS the hardened runtime does stop it: such a program needs the `com.apple.security.cs.disable-library-validation` entitlement.
5. Credit the Independent JPEG Group in the program's documentation: a few files of FFmpeg are based on its work. With a `-text` build credit FreeType there too, in the words [above](#text-and-subtitles).
6. On iOS users cannot replace a library in a signed app: also offer what is needed to link and sign the app again with a changed FFmpeg. Whether the App Store's terms agree with the LGPL is disputed; ask a lawyer first.
7. With a `-text` build in a device for consumers, or sold with one: LGPL 3 (section 4e) also asks for what the user needs to install a changed FFmpeg there.

### Patents (not legal advice)

These licences grant no third party's patents. H.264, H.265 and AAC are covered by patent pools in some countries, decoding included, and using the system's encoder is no promise of a licence. The OpenH264 in the builds for Linux and Windows was compiled here, so [Cisco's patent licence does not cover it](#openh264), and x264 and x265 come without any: whoever publishes the program is responsible. Have commercial distribution checked.
