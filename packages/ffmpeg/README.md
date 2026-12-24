# ffmpeg

Audio and video files for Pion over the system FFmpeg libraries: describe a file, decode it to RGBA pictures and PCM16 samples, seek to an exact picture, and encode and mux a new one.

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

## Behaviour

- **Reader**: `Reader::open` (a file) or `open_bytes` (a copy of the bytes) decodes the best video and the best audio stream, or only one of them. Frames come in the order the input holds them, with times from its start. `seek` goes to any time, not only to keyframes: the next picture is the one shown then.
- **Pictures** are RGBA, converted with the matrix and range the stream names; without one, BT.709 from 720 lines up and BT.601 below. HDR is not tone-mapped. `StreamInfo.rotation` says how to turn pictures of phone recordings; they are given unturned.
- **Writer**: any container and encoder this FFmpeg build has (`has_encoder`). Without an encoder name the container's usual one is used, which depends on the build. `write_video` places a picture one frame after the last, `write_video_at` at the frame nearest to a time.
- **Not there**: network input, hardware frames, subtitles, filters, and copying streams without decoding them.

## Safety

- Handles are private, checked by generation and closed by draining: a call after `close`, on any thread, is `BadHandle`. Calls on one handle run one at a time; different handles run in parallel.
- A path is only ever a local file, never a URL. A file that names others (a playlist) can reach local files only, and one opened from bytes can reach nothing.
- Pictures above 2^28 pixels or 65,535 on a side are refused (`Limit`).
- FFmpeg decodes untrusted input in this process. Keep the copy you link up to date.

## Linking and licence

FFmpeg 5.1 or later, as shared libraries of the system:

| Target | Install |
| --- | --- |
| Linux | `apt install libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`, `apk add ffmpeg-dev` |
| macOS | `brew install ffmpeg` |
| Windows | `pacman -S mingw-w64-ucrt-x86_64-ffmpeg` in MSYS2, with the UCRT64 GCC that Pion links with; its `ucrt64/bin` on `PATH` to run |

There is no iOS or Android target yet: neither system has these libraries.

This package is MIT and contains no FFmpeg code. FFmpeg itself is LGPL 2.1 or later, and GPL when built with parts such as `libx264`, as Debian's and Homebrew's are. A program shipped together with it has to keep that licence; `license()` returns the one of the copy in use. The program does not start where the libraries are missing.
