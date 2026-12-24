# ffmpeg

Audio and video files for Pion over the system FFmpeg libraries: describe a file, decode it to RGBA pictures and PCM16 samples, seek to an exact picture, run both through filter graphs, and encode and mux a new one.

```sh
pionc add ffmpeg --registry https://github.com/AFK-surf/pion-native.git
```

## Use

```pion
import "ffmpeg"

// What is in it
let info = ffmpeg::probe("in.mp4")?

// One picture, 320 pixels wide
let thumb = ffmpeg::picture_at("in.mp4", 1500000L, width=320)?

// Everything, transcoded
let same = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), width: 1920, height: 1080, sample_rate: 48000, channels: 2 }
let r = ffmpeg::Reader::open("in.mp4", same)?
let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1920, 1080, 30), encoder: "libx264", options: [("crf", "20")] }
let w = ffmpeg::Writer::create("out.mp4", Some(video), Some(ffmpeg::audio_config(48000, 2)))?
while true {
  match r.read_frame()? {
    Some(Video(f)) => {
      let _ = w.write_video_at(f.rgba, f.pts_us)?
    }
    Some(Audio(f)) => w.write_audio(f.pcm)?
    None => break
  }
}
w.finish()?
w.close()?
r.close()?
```

The writer takes pictures of its configured size and samples of its configured rate and channels. Ask the reader for the same, as here: samples of another rate would play at the wrong speed.

A `Filter` goes between the two. This one scales, puts a logo on and doubles the speed:

```pion
let f = ffmpeg::Filter::open(
  "[in]scale=1280:-2[a];[a][logo]overlay=W-w-32:32,setpts=PTS/2,fps=30",
  [ffmpeg::video_input(1920, 1080, 30), ffmpeg::video_input(200, 80, 30, label="logo")],
)?
let size = f.output()? // width, height, frame rate: to configure the writer with
let _ = f.send(ffmpeg::Frame::Video(logo), input=1)?
f.end(input=1)?
while true {
  match f.receive()? {
    Out(frame) => use_it(frame)
    Needs(i) => { // input i: send its next frame, or `f.end(input=i)` when there is none
    }
    End => break
  }
}
f.close()?
```

A look-up table or burnt-in subtitles are files, so they have to be listed:

```pion
let look = ffmpeg::Filter::open(
  "lut3d=\{ffmpeg::filter_path(cube)},subtitles=\{ffmpeg::filter_path(srt)}",
  [ffmpeg::video_input(1920, 1080, 30)],
  files=[cube, srt], // absolute paths
)?
```

`filter_path` escapes what a path may have and the filter language reads in its own way: `:`, `=`, `'`, `,`, `[`, spaces and so on.

[`examples/transcode`](examples/transcode/src/main.pion) is the whole way, with sound: file, decoder, filters, encoder, MP4.

## Behaviour

- **Reader**: `Reader::open` (a file) or `open_bytes` (a copy of the bytes) decodes the best video and the best audio stream, or only one of them. Frames come in the order the input holds them, with times from its start. `seek` goes to any time, not only to keyframes: the next picture is the one shown then.
- **Pictures** are RGBA, converted with the matrix and range the stream names; without one, BT.709 from 720 lines up and BT.601 below. HDR is not tone-mapped. `StreamInfo.rotation` says how to turn pictures of phone recordings; they are given unturned.
- **Writer**: any container and encoder this FFmpeg build has (`has_encoder`). Without an encoder name the container's usual one is used, which depends on the build. `write_video` places a picture one frame after the last, `write_video_at` at the frame nearest to a time.
- **Filter**: a graph in FFmpeg's own [filter language](https://ffmpeg.org/ffmpeg-filters.html), with up to 64 inputs of RGBA pictures or PCM16 samples and one output of either. Times go in and come out in microseconds, so `setpts`, `atempo`, `fps` and `trim` do to them what they say. Which filters there are depends on the build: `eq` and `boxblur`, for two, only in GPL ones, `drawtext` only with FreeType, `subtitles` and `ass` only with libass (`NoFilter`).
- **Colours of ASS scripts**: from FFmpeg 8 on, `subtitles` and `ass` give the text of a script without `YCbCr Matrix: None` in its `[Script Info]` the colours of limited range, on RGBA pictures too: white comes out as 235, black as 16. Put `format=yuv444p,` in front of the filter, or that line into the script. SRT files are not affected.
- **Hardware encoders**: `h264_videotoolbox`, `h264_mf` and the like take pictures as any encoder does. One that only takes pictures in the device's memory (`h264_vaapi`) gets them copied there, on the system's default device; without such a device `Writer::create` fails. Encoding through VAAPI has not been tried on a real device yet.
- **Not there**: network input, decoding in hardware, subtitle streams, and copying streams without decoding them.

## Safety

- Handles are private, checked by generation and closed by draining: a call after `close`, on any thread, is `BadHandle`. Calls on one handle run one at a time; different handles run in parallel.
- A path is only ever a local file, never a URL. A file that names others (a playlist) can reach local files only, and one opened from bytes can reach nothing.
- A filter graph reads only the files whose absolute paths the caller lists in `Filter::open(.., files=[..])`, and without a list none. Only known filters are allowed, whatever way they are written, and each is checked before any of its code runs; the rest is `FilterRefused`:

  | What the graph names | |
  | --- | --- |
  | `lut3d`, `lut1d`, `subtitles`, `ass`, `movie`, `amovie`, `arnndn`; `fontfile` and `textfile` of `drawtext`, `psfile` of `curves` and `selectivecolor`, and the like | Listed files only. `.`, `..` and links are resolved before comparing, and FFmpeg gets the path of the list, not the one of the graph. |
  | `fontsdir` of `subtitles` and `ass` | The same, for a listed folder. Every file in it is read. |
  | A file for `movie` or `subtitles` that refers to others (HLS, DASH, concat lists, image sequences), a URL, `format_name` and `format_opts` of `movie` | Never |
  | Options that name a file to write: `stats_file` of `psnr`, `file` of `metadata`, `plot` of `curves`, ... | Never |
  | `sendcmd`, `zmq`, which change other filters while they run | Never |
  | `frei0r`, `ladspa`, `lv2`, which load code | Never |
  | What needs a device or the screen (`*_vulkan`, `*_cuda`, `ddagrab`, ...) | Never |
  | A codec by its name, which may be one of a device: `codec` of `uspp` | Never |
  | `realtime`, `arealtime`, `cue`, `acue`, which sleep until a time of the clock | Never |
  | Other filters that open files: `sofalizer`, `removelogo`, `libvmaf`, `vidstab*`, `dnn_*`, ... | Never |

  A listed path must be that of a regular file, or of a folder for `fontsdir`: `open` refuses a pipe or a device (`BadArg`), which could block it for ever. While the filter is in use, nobody you do not trust may be able to change or replace the listed files: some are checked first and then opened again by FFmpeg.

  The model file of `arnndn` is read whole before FFmpeg gets it, since versions before 9.1 go past the end of their arrays when its layers do not fit together; such a file is `InvalidData`.
- A graph must not have a loop, where something comes back to a filter it went through (`BadGraph`): with `amix` and `acrossfade`, for two, FFmpeg would hang or take all memory. That leaves out `feedback`, which needs one. At most 1024 filters (`Limit`).
- A graph may still take any time and memory it likes. Put numbers of strangers into one, never their text.
- Pictures above 2^28 pixels or 65,535 on a side are refused (`Limit`).
- FFmpeg decodes untrusted input in this process. Keep the copy you link up to date.

## Linking and licence

FFmpeg 5.1 or later, as shared libraries of the system:

| Target | Install |
| --- | --- |
| Linux | `apt install libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`, `apk add ffmpeg-dev` |
| macOS | `brew install ffmpeg` |
| Windows | `pacman -S mingw-w64-ucrt-x86_64-ffmpeg` in MSYS2, with the UCRT64 GCC that Pion links with; its `ucrt64/bin` on `PATH` to run |

iOS and Android have no such libraries. A program for them, or one that should not ask its users to install anything, ships its own: [`bundled/`](bundled/README.md) builds FFmpeg under the LGPL for that, and says what the program has to add to its `pion.toml` and do for the licence. The system's directories are searched last, so the program's own copy wins.

This package is MIT and contains no FFmpeg code. FFmpeg itself is LGPL 2.1 or later, as the builds of `bundled/` are, and GPL when built with parts such as `libx264`, as Debian's and Homebrew's are. A program shipped together with it has to keep that licence; `license()` returns the one of the copy in use. The program does not start where the libraries are missing.
