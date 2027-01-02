# ffmpeg

[中文说明](README.zh.md) · [Every type and function](API.md)

Audio and video files for Pion: see what is in a file, transcode, cut and join, filter, add subtitles, take pictures out, make a GIF. FFmpeg does the work, and it comes along: on Linux, macOS and Windows nobody has to install it, neither you nor who uses your program.

- **Decode** to RGBA pictures (8 or 16 bits a colour) and PCM sound (16-bit integers or 32-bit floats), from any picture on.
- **Filter** pictures and sound with FFmpeg's filters.
- **Encode** into a new file, or into memory.
- **Without encoding again**: change the container, cut and join, about as fast as copying a file and with the quality it had. A container is what MP4 and MKV are: it holds pictures, sound and subtitles, already encoded, each as a stream of its own.

**Before you cut a video:** without encoding again, video can only start at a keyframe (a picture that can be decoded alone, while the others need those around them), so a cut begins at the one *before* the time you ask for. Of 1.5 s to 4.5 s you may get 0 s to 4.5 s, 4.5 seconds long, and a few pictures after the end may stay, too. `hide_before_start` makes players begin at 1.5 s, but **what comes before is only hidden: it is still in the file, and anyone can take it out. Never cut something private away like that**. To really remove it, encode the piece you keep again (`transcode` with `start_us` and `end_us`).

## What to use

| To do this | Use |
| --- | --- |
| See what is in a file: length, size, codecs, its sound and subtitles | `probe` |
| Transcode: another codec, size or bit rate (encodes again, which costs some quality as a rule) | `transcode`, or `Transcoder` for several inputs and outputs, progress and cancelling: [Commands that you know](#commands-that-you-know) |
| Encode only the pictures, or only the sound, and keep the other without loss | `transcode` with the encoder `"copy"` for what stays |
| Another container, without encoding | `remux` |
| Cut, or join several pieces, without encoding (starts at keyframes only) | `remux` with a `Clip` for each; `Remuxer` to show progress and to cancel |
| Cut at an exact picture, and really remove what comes before | `transcode` with `start_us` and `end_us`: encodes again |
| A picture as JPEG, PNG or WebP | `picture_at`, then `encode_image` |
| A GIF, or an animated PNG | `transcode` into a name that ends with `.gif`; of pictures that your program makes: `Writer` with the `format` `gif` or `apng` |
| The sound alone | Copied: `remux` with `Streams::Audio`. Encoded again: `transcode` with `map`. As samples: `Reader` with `video: false` in `ReadOptions` |
| Other music, or another language beside it | `remux` with a `Track` |
| Scale, crop, watermark, change the speed, mix sound, and other filters | `filter`, `audio_filter` and `graph` of `transcode` and `Transcoder`; on pictures that your program has: `Filter` |
| Several sizes and thumbnails, decoded only once | `Transcoder` with several `Output`s; for your program: `outputs` of a `Filter` |
| Bring sound to an even loudness; find silence, black pictures and cuts | `Filter`, and `note` for what it found |
| Read and write subtitle files | `read_subtitles`, `write_subtitles` |
| Subtitles in a video that viewers turn on and off | A film that is there: `remux` with a `Track`. One being written: `SubtitlesConfig` |
| Subtitles or text drawn into the picture | The filters `subtitles` and `drawtext`, in `transcode` or a `Filter`, with the line [`prebuilt = "text"`](#which-ffmpeg-comes-along) in your `pion.toml`; [which font they take](#fonts-of-drawn-subtitles) |
| Change the volume, a colour or a text while the film runs | `Filter::command` |
| Subtitles of a Blu-ray or DVD, which are pictures, drawn into the film | `SubtitleReader`, `Filter::send_subtitle`: a whole program is in [`examples/burn`](examples/burn/src/main.pion) |
| Those subtitles one by one, as pictures with times | `SubtitleReader` |
| The closed captions of American television, which lie within the data of the pictures | `read_captions` |
| HDR: turn it into SDR, or keep it | Reading: `ReadOptions.hdr`. Writing: `VideoConfig.transfer` and `VideoConfig.light` |
| Encode and decode in hardware | `VideoConfig.encoder` (`h264_videotoolbox`, `h264_nvenc`), `ReadOptions.hardware`, `Clip.hardware` / `transcode(..., hardware=Hardware::Auto)` |
| Show decoded pictures straight from the video hardware's memory, neither copied nor converted (macOS, iOS) | [`ReadOptions.surfaces` and `Reader::read_decoded`](#pictures-that-stay-in-the-video-hardwares-memory-surfaces) |
| Go somewhere else before a jump has decoded its picture, or show one on the way: what a slider needs that is dragged along the film | `Reader::read_step`, `Reader::read_passed` |
| Read the next sound while the picture queue is full | `Reader::read_sound`, `NextSound` |
| Tell which of several joined recordings a picture or a sound is of | `Reader::recording` |
| A file of about a given size | Two passes: `measure`, then `transcode`; with a `Writer`: `Writer::measure` |
| Play a film | [`ffmpeg_player`](../ffmpeg_player/README.md); sound alone, on a loudspeaker: [`audio_out`](../audio_out/README.md) |
| What is said in it, as text or subtitles | [`whisper`](../whisper/README.md) |
| Play HLS and DASH (films cut into small pieces, to be played over the network) | [`ffmpeg_stream`](../ffmpeg_stream) |
| Write HLS or DASH into a local folder | `Writer::open` with the `format` `hls` or `dash` (encodes; `remux` cannot) |
| Change the title, tags, chapters and cover | `metadata` of `remux`, `WriterConfig.metadata` for a new file |
| Read pictures or samples without a header (YUV, PCM), or wrap them in a container as they are | [`raw_video`, `raw_audio`](#saying-what-an-input-is-input-raw_video-raw_audio) as `input` of `ReadOptions`, or of a `Clip` or `Track` |
| Make a film of numbered pictures | `Reader` with `input("image2", ..)`, then `Writer` |
| Correct what a stream says of its colours, pixel shape and so on, without encoding | [`bsf` of `remux`](#changing-packets-while-copying-bsf) |
| Say which sound or subtitles are the default, forced, a commentary and so on | [`dispositions`](#marks-attachments-and-timecode-dispositions-attachments) of `remux` and `WriterConfig` |
| Set the four-letter codec tag of a stream (`-tag` / `-vtag` / `-atag` / `-stag`) | [`codec_tags`](#marks-attachments-and-timecode-dispositions-attachments) of `remux` and `WriterConfig`; `StreamInfo.codec_tag` |
| Put fonts for subtitles into a Matroska file, or take them out | [`attachments`](#marks-attachments-and-timecode-dispositions-attachments) of `remux` and `WriterConfig`; `read_attachment` |
| Read from memory, write into memory | `Reader::open_imm`, `Reader::open_bytes`; `Writer::open_memory` |
| Have the output while it is still being encoded, to send it straight to a web page, for one | [`Writer::open_outlet`](#output-while-it-is-made-outlet-writeropen_outlet) |
| Read a network camera or a live stream, send a live broadcast | `Reader::open_url`, `Writer::open_url` |
| Record from a camera, a microphone or the screen | [`ffmpeg_devices`](../ffmpeg_devices) (Linux, Windows, macOS) |
| Record a camera or a live stream, or hand it on to a web page, without encoding | [`Remuxer::open_url`](#copying-what-an-address-gives-remuxeropen_url) |
| Send a film on in another container while it is being copied | [`Remuxer::create_outlet`](#output-while-it-is-made-outlet-writeropen_outlet) |
| Read a file from the network | Its address is your own: `Reader::open_url`. It came from other people: `Feed`, for which the program fetches the data |
| Read what is no local file for another reason | `Feed` (the size is known, any part can be asked for) or `Parts` (from the first byte to the last): the program fetches the data |
| Inspect each packet (with optional raw bytes and side data) and each decoded frame | [`PacketReader` and `FrameReader`](#packets-and-frames) |

**Not there yet** (what is marked "in work" is being written):

- Smooth playing of 4K and HDR on Linux and Windows (in work): [`ffmpeg_player`](../ffmpeg_player/README.md#4k-and-hdr-pictures-that-stay-on-the-graphics-card) does it on macOS only
- Tracks of other data: positions and sensors of cameras (`gpmd` of GoPro), KLV. They are neither read nor copied

## Start

1. Install [Pion](https://github.com/AFK-surf/pion). FFmpeg needs no installing on Linux, macOS and Windows: the first build downloads it (9 to 15 MB) and puts its libraries beside your program ([when that does not come through](#when-the-download-does-not-come-through)). The system's FFmpeg instead, a smaller one, iOS and Android: [Installing and licence](#installing-and-licence).

2. Make a project and add the package. It is not in the default index, so name this one:

   ```sh
   pionc init app
   cd app
   pionc add ffmpeg --registry https://github.com/AFK-surf/pion-native.git
   ```

3. Allow its C code: add this to the end of `pion.toml`. Without it every build ends with `E_EXTERNAL_NATIVE_DENIED`.

   ```toml
   [native]
   allow_deps = ["ffmpeg"]
   ```

4. Put this into `src/main.pion`. It makes any film into another, in the format that the name of the new one ends with:

   ```pion
   import "ffmpeg"

   pub fn main(world : World) -> Int {
     let args = world_args(world)
     if args.length() != 3 {
       io_eprintln(world, "usage: app IN OUT")
       return 2
     }
     match ffmpeg::transcode(args[1], args[2]) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, "failed: " + e.message())
         1
       }
     }
   }
   ```

5. Run it: `pionc run . -- in.mov out.mp4`

   Nothing has to be said: size, frame rate, depth of colour, HDR, channels, tags and chapters stay as they were, and recordings of phones are turned upright. It is `ffmpeg -i in.mov out.mp4`, but for the encoder of H.264: [what that means for quality and size](#h264-without-x264).

## Commands that you know

What `ffmpeg` does on the command line, and what does the same here. With [the system's FFmpeg](#the-systems-ffmpeg) each pair gives the same pictures and sound, byte for byte ([how that is checked](e2e/transcode/compare.sh)). With the FFmpeg that comes along it holds for all but H.264: `ffmpeg` most likely encodes that with x264, which is GPL and therefore not in there, so the same line gives a film that looks alike but [is not the same file](#h264-without-x264). Three of the lines below need [another build](#which-ffmpeg-comes-along), which a line in your `pion.toml` chooses: `prebuilt = "text"` for the one that draws subtitles, `prebuilt = "gpl"` for the two that name `libx264`.

| To do this | The command | In Pion |
| --- | --- | --- |
| Another format | `ffmpeg -i in.mov out.mp4` | `ffmpeg::transcode("in.mov", "out.mp4")` |
| Smaller, with the encoder and quality you say | `ffmpeg -i in.mp4 -vf scale=-2:720 -c:v libx264 -crf 20 out.mp4` | `let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "libx264", options: [("crf", "20")] }`<br>`ffmpeg::transcode("in.mp4", "out.mp4", filter="scale=-2:720", video=Some(video))` |
| A part, exact to the picture | `ffmpeg -ss 1.5 -to 3 -i in.mp4 out.mp4` | `ffmpeg::transcode("in.mp4", "out.mp4", start_us=1500000L, end_us=Some(3000000L))` |
| Two joined | `ffmpeg -i a.mp4 -i b.mp4 -filter_complex "[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1" out.mp4` | `let clips = [ffmpeg::clip("a.mp4"), ffmpeg::clip("b.mp4")]`<br>`let graph = "[0:v][0:a][1:v][1:a]concat=n=2:v=1:a=1"`<br>`ffmpeg::Transcoder::open(clips, [ffmpeg::output("out.mp4")], graph=graph)?.run()` |
| Subtitles drawn on the pictures | `ffmpeg -i in.mp4 -vf subtitles=subs.srt out.mp4` | `ffmpeg::transcode("in.mp4", "out.mp4", filter="subtitles=subs.srt", files=["subs.srt"])` |
| Other sound | `ffmpeg -i in.mp4 -i music.mp3 -map 0:v -map 1:a out.mp4` | `let clips = [ffmpeg::clip("in.mp4"), ffmpeg::clip("music.mp3")]`<br>`ffmpeg::Transcoder::open(clips, [ffmpeg::output("out.mp4", map=["0:v", "1:a"])])?.run()` |
| A GIF, with the best 256 colours for each picture | `ffmpeg -i in.mp4 -vf "fps=10,scale=320:-2,format=rgba,split[a][b];[a]palettegen=stats_mode=single[p];[b][p]paletteuse=new=1" out.gif` | `ffmpeg::transcode("in.mp4", "out.gif", filter="fps=10,scale=320:-2")` |
| A size that you say, in two passes | `ffmpeg -i in.mp4 -c:v libx264 -b:v 1M -pass 1 -an -f mp4 /dev/null`<br>`ffmpeg -i in.mp4 -c:v libx264 -b:v 1M -pass 2 out.mp4` | `let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "libx264", bit_rate: 1000000L }`<br>`ffmpeg::measure("in.mp4", "stats.log", video)?`<br>`ffmpeg::transcode("in.mp4", "out.mp4", video=Some(ffmpeg::VideoConfig::{ ..video, measured: "stats.log" }))` |
| Two files from one, decoded once | `ffmpeg -i in.mp4 -vf scale=-2:720 big.mp4 -vf scale=-2:360 small.mp4` | `let big = ffmpeg::output("big.mp4", filter="scale=-2:720")`<br>`let small = ffmpeg::output("small.mp4", filter="scale=-2:360")`<br>`ffmpeg::Transcoder::open([ffmpeg::clip("in.mp4")], [big, small])?.run()` |
| Only the sound | `ffmpeg -i in.mp4 -vn out.m4a` | `ffmpeg::transcode("in.mp4", "out.m4a", map=["0:a"])` |
| Smaller, with the sound as it is | `ffmpeg -i in.mp4 -vf scale=-2:720 -c:a copy out.mp4` | `let same = ffmpeg::AudioConfig::{ ..ffmpeg::audio_config(), encoder: "copy" }`<br>`ffmpeg::transcode("in.mp4", "out.mp4", filter="scale=-2:720", audio=Some(same))` |
| Even loudness, with the pictures as they are | `ffmpeg -i in.mp4 -c:v copy -af loudnorm out.mp4` | `let kept = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "copy" }`<br>`ffmpeg::transcode("in.mp4", "out.mp4", video=Some(kept), audio_filter="loudnorm")` |

The Pion lines, here and below, go into a function that returns `Result[.., ffmpeg::FfmpegError]`.

Every option of `ffmpeg`, `ffprobe` and `ffplay`, one by one, with what to write here or why it is missing: [OPTIONS.md](OPTIONS.md).

`-filter_complex` is `graph`, with the same names: `[0:v]` is the video of the first input, `[1:a:0]` the first sound of the second. `-map` is `map`, `-vf` is `filter`, `-af` is `audio_filter`; options of an encoder go into `VideoConfig.options` and `AudioConfig.options`, those of a container into `WriterConfig.options`. A file that a filter reads has to be listed in `files`. A full path on Windows has a colon in it, so write it into the filter with `filter_path`: `filter="subtitles=\{ffmpeg::filter_path(srt)}", files=[srt]`.

With progress and a way to cancel, and with several inputs and outputs:

```pion
let small = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(width=640), bit_rate: 800000L }
let outputs = [
  ffmpeg::output("full.mp4", map=["[v]", "0:a"]),
  ffmpeg::output("small.mp4", map=["0:v"], config=ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(small) }),
]
let marked = "[0:v][1:v]overlay=x=W-w-32:y=32[v]"
let t = ffmpeg::Transcoder::open([ffmpeg::clip("in.mp4"), ffmpeg::clip("logo.png")], outputs, graph=marked)?
while true {
  let p = t.step()? // `t.close()`, on any thread, cancels it
  if p.done {
    break
  }
  io_println(world, "\{p.copied_us / 1000000L} of \{p.total_us / 1000000L} s")
}
t.close()?
```

What the pictures go through never passes through your program, so this is as fast as the command. When you want to see or change the pixels, see [Every picture yourself](#every-picture-yourself).

## Use

```pion
// What is in it
let info = ffmpeg::probe("in.mp4")?

// One picture, 320 pixels wide, as players show it
let thumb = ffmpeg::picture_at("in.mp4", 1500000L, width=320, upright=true)?

// It as a file: JPEG, PNG or WebP
match thumb {
  Some(picture) => {
    let jpeg = ffmpeg::encode_image(picture, "jpeg", quality=85)?
  }
  None => () // the file ends before 1.5 s
}

// Pictures and sound of another size and rate, for a writer that is configured like that
let same = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), width: 1920, height: 1080, sample_rate: 48000, channels: 2 }
let r = ffmpeg::Reader::open("in.mp4", same)?

// An encoder of your choice, with its options
let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1920, 1080, 30), encoder: "libx264", options: [("crf", "20")] }
let w = ffmpeg::Writer::create("out.mp4", Some(video), Some(ffmpeg::audio_config(48000, 2)))?
```

A GIF, given back as bytes instead of a file. Each picture gets the 256 colours that suit it best, and is see-through where its alpha is below half:

```pion
let config = ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(ffmpeg::video_config(320, 180, 10)), format: "gif" }
let w = ffmpeg::Writer::open_memory(config)?
w.write_video(rgba)? // and the others
let gif = w.finish_bytes()?
w.close()?
```

`open_memory` takes every format that is one file, `mp4` and `webm` too, but not `index_first`. Moving pictures with all colours: `format: "apng"` with `pixel_format: "rgba"`, or `format: "webp"` with `encoder: "libwebp_anim"` and `pixel_format: "bgra"` where FFmpeg has it. JPEG and WebP know one matrix only, BT.601, and are written with it at every size. Before 0.5.2, pictures of 720 lines and more got that of BT.709 and so showed slightly wrong colours: the same picture now gives other bytes.

Several tracks of sound, each with its language, and an MP4 that a web page can play before it has all of it:

```pion
let track = fn(language : String) -> ffmpeg::AudioConfig {
  ffmpeg::AudioConfig::{ ..ffmpeg::audio_config(48000, 2), tags: [("language", language)] }
}
let both = ffmpeg::Writer::open(
  "out.mp4",
  ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(video), audio: [track("eng"), track("fra")], index_first: true },
)?
both.write_audio(english)?
both.write_audio(french, track=1)?

// The French sound of a file, whatever its place
let info = ffmpeg::probe("out.mp4")?
for s in info.streams {
  if s.kind == ffmpeg::StreamKind::Audio && s.tag("language") == Some("fra") {
    let r = ffmpeg::Reader::open("out.mp4", ffmpeg::ReadOptions::{ ..same, audio_streams: [s.index] })?
  }
}
```

With several `audio_streams`, `read_from` gives the frame and the index of the stream it is of.

A title, chapters and a cover. The same `Metadata` goes to a writer (`WriterConfig.metadata`) and to a copy:

```pion
let about = ffmpeg::Metadata::{
  tags: [("title", "A walk"), ("artist", "Somebody")],
  chapters: [
    ffmpeg::Chapter::{ start_us: 0L, end_us: 60000000L, title: "Uphill" },
    ffmpeg::Chapter::{ start_us: 60000000L, end_us: 90000000L, title: "The view" },
  ],
  cover: Some(jpeg), // the bytes of a JPEG or PNG file
}
ffmpeg::remux("walk.mp4", [ffmpeg::clip("out.mp4")], metadata=Some(about))?

// What a file says, and its cover as a picture file
let info = ffmpeg::probe("walk.mp4")?
let title = info.tag("title")
let picture = ffmpeg::cover("walk.mp4")?

// Another title, the rest as it was
let retitled = ffmpeg::Metadata::{ tags: [("title", "Our walk")], chapters: info.chapters, cover: picture }
ffmpeg::remux("ours.mp4", [ffmpeg::clip("walk.mp4")], metadata=Some(retitled))?
```

Subtitles as text and times:

```pion
let cues = ffmpeg::read_subtitles(ffmpeg::Source::File("in.mkv"))? // or a .srt, .vtt or .ass file
for c in cues {
  io_println(world, "\{c.start_us} \{c.end_us} \{c.text}")
}
ffmpeg::write_subtitles("words.vtt", cues)? // .srt, .ass; the styles that both know stay

// Into an MP4 that is there, without encoding the picture again
ffmpeg::write_subtitles("words.mp4", cues)?
let words = ffmpeg::Track::{ ..ffmpeg::track("words.mp4"), tags: [("language", "eng")] }
ffmpeg::remux("out.mp4", [ffmpeg::clip("in.mp4")], tracks=[words])?

// Into a new file with a `Writer`
let own = [ffmpeg::cue(0L, 2000000L, "Hello"), ffmpeg::cue(2500000L, 4000000L, "two\nlines")]
let config = ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(video), subtitles: [ffmpeg::subtitles_config(own)] }
```

The writer takes pictures of its configured size and samples of its configured rate and channels. Ask the reader for the same, as here: samples of another rate would play at the wrong speed. Without `upright`, pictures come as they are stored: videos of phones on their side.

Without encoding again, at about the speed of copying the file:

```pion
// Another container; only the sound
ffmpeg::remux("out.mp4", [ffmpeg::clip("in.mkv")])?
ffmpeg::remux("sound.m4a", [ffmpeg::clip("in.mp4")], streams=ffmpeg::Streams::Audio)?

// 5.5 s to 12.3 s, really from the keyframe before 5.5 s: `starts[0]`
let piece = ffmpeg::Clip::{ ..ffmpeg::clip("in.mp4"), start_us: 5500000L, end_us: Some(12300000L) }
let starts = ffmpeg::remux("piece.mp4", [piece])?
// Played from 5.5 s, for a web page. The pictures from the keyframe on stay in the file: see below
let exact = ffmpeg::Clip::{ ..piece, hide_before_start: true }
ffmpeg::remux("exact.mp4", [exact], index_first=true)?
let snap = ffmpeg::keyframes(ffmpeg::Source::File("in.mp4"), from_us=0L, to_us=Some(60000000L))?

// Several, with progress; `close` before `done` cancels
let m = ffmpeg::Remuxer::create("joined.mp4", [piece, ffmpeg::clip("in.mp4")])?
while true {
  let p = m.step()?
  if p.done {
    break
  }
}
m.close()?

// A recording that broke off (a crash, an empty battery): what can be read of it, in a whole file
let saved = ffmpeg::remux_keep_cut("saved.mp4", [ffmpeg::clip("broken.mkv")])?
let is_short = saved.cut // its end is missing
```

With streams of other files beside those of the clips:

```pion
// Other music in place of the sound, from 2 s on
let music = ffmpeg::Track::{ ..ffmpeg::track("music.m4a"), offset_us: 2000000L }
ffmpeg::remux("music.mp4", [ffmpeg::clip("in.mp4")], streams=ffmpeg::Streams::Video, tracks=[music])?

// Another language and subtitles as well
let german = ffmpeg::Track::{ ..ffmpeg::track("german.m4a"), tags: [("language", "ger")] }
let words = ffmpeg::Track::{ ..ffmpeg::track("words.srt"), tags: [("language", "eng")] }
ffmpeg::remux("both.mkv", [ffmpeg::clip("in.mp4")], tracks=[german, words])?
```

To encode only the sound again (louder, mixed, another codec) and copy the picture: read the file with `video: false`, write the sound with a `Writer` into a file of its own (`.m4a` for AAC), and put that beside the picture as the music above.

`examples/cut` is that as a program: `pionc run examples/cut -- out.mp4 in.mp4@5.5-12.3 in.mp4@20-30`.

FFmpeg can also connect by itself, to read a camera or to send a live stream:

```pion
let camera = ffmpeg::Reader::open_url("rtsp://192.168.1.20/stream", ffmpeg::read_options())?

let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1280, 720, 30), encoder: "h264_nvenc", bit_rate: 4000000L }
let config = ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video: Some(video), audio: [ffmpeg::audio_config(48000, 2)] }
let live = ffmpeg::Writer::open_url("rtmps://live.example.com/app/key", config)?
```

To record a camera, copy it; nothing is decoded:

```pion
let m = ffmpeg::Remuxer::open_url("rtsp://192.168.1.20/stream", ffmpeg::CopyTo::File("today.mp4"))?
while is_recording() { // yours
  match m.step() {
    Ok(p) if !p.done => ()
    _ => break // the camera is gone
  }
}
m.stop()? // what came by then becomes a whole film
while !m.step()?.done {
}
m.close()?
```

To have it smaller, or in another format, take this in place of the first line and leave the rest as it is; `InvalidData` from a step is then only a damaged piece, behind which the next step goes on:

```pion
let t = ffmpeg::Transcoder::open_url("rtsp://192.168.1.20/stream", [ffmpeg::output("today.mp4", filter="scale=-2:480")])?
```

`ffmpeg::network(..)` sets which protocols it may use, how long it waits, the options of the protocol and a `Cancel`. Which way to take depends on who gave the address:

| The address comes from | Take |
| --- | --- |
| Your own program or its settings: a camera, your streaming server | `Reader::open_url`, `Writer::open_url`, `Remuxer::open_url`, `Transcoder::open_url` |
| Other people: a link that somebody pasted | A `Feed` for a file, [`ffmpeg_stream`](../ffmpeg_stream) for HLS and DASH: the program connects, so it can check whom it asks |

What is no local file and not to be left to FFmpeg is read through a `Feed`: one thread fetches the ranges that the reader asks for, so a picture from the middle of a film takes a few hundred kilobytes, not the film.

```pion
let feed = ffmpeg::Feed::new(size)? // bytes in all
scope(world, fn(s : Scope) -> Unit {
  spawn(s, fn() -> Unit {
    while true {
      match feed.next() {
        Some(range) => fetch(world, range, feed) // yours: calls `feed.give(offset, bytes)` as they come
        None => break
      }
    }
  })
  read(feed) // `ffmpeg::Reader::open_feed(feed, ffmpeg::read_options())`, then as any reader
  let _ = feed.close() // ends the thread, whatever happened
})
```

[`examples/remote`](examples/remote/src/main.pion) does that with a web server. Take over how it connects when URLs come from other people: it allows HTTPS only, looks a name up once, and connects to the very address that it found to be a public one, after a redirect too. To check the name and then connect to the name is not enough: the second lookup can answer something else.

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

A graph may have several outputs. The film is then decoded once, and only what differs is done for each: two sizes and a thumbnail of every second here, all with one `Reader`.

```pion
let f = ffmpeg::Filter::open(
  "[in]split=3[a][b][c];[a]scale=-2:1080[hd];[b]scale=-2:720[sd];[c]fps=1,scale=320:-2[thumbs]",
  [ffmpeg::video_input(v.width, v.height, v.fps_num, fps_den=v.fps_den)],
  outputs=["hd", "sd", "thumbs"], // their order gives the numbers below
)?
let small = f.output(index=1)? // to configure the second writer with
while true {
  match f.receive_any()? {
    Out(0, Video(p)) => { let _ = hd.write_video_at(p.rgba, p.pts_us)? }
    Out(1, Video(p)) => { let _ = sd.write_video_at(p.rgba, p.pts_us)? }
    Out(_, Video(p)) => save(ffmpeg::encode_image(p, "jpeg")?)
    Needs(i) => { // as above
    }
    End => break // all of them
    _ => () // `OutputEnd(n)`: that one has no more, the others may
  }
}
```

[`examples/outputs`](examples/outputs/src/main.pion) is the whole program, with the sound. On a 4-vCPU x86_64 Linux VM with FFmpeg 7.1.6, encoding a 10 s 1080p25 MPEG-4 + AAC input into 1080p, 720p and ten 320×180 JPEGs took 21.4 s wall / 26.2 s CPU (median of 3 runs) in one graph versus 36.1 s wall / 45.2 s CPU across three separate runs (40.6% less wall time, 42.0% less CPU).

Filters that measure write what they find on the frames that pass. `f.note(name)`, called behind `receive` or `receive_any`, reads it from the frame that came out last, whichever output that was; `f.notes()` gives all of them. Sound of an even loudness (-16 LUFS here) takes two rounds, the first to measure:

```pion
let meter = ffmpeg::Filter::open("ebur128=metadata=1", [ffmpeg::audio_input(48000, 2)])?
// Send all the sound, and behind each frame that comes out:
match meter.note("lavfi.r128.I")? { // LUFS up to there, so the last one counts
  Some(value) => loudness = value
  None => ()
}
// Then once more through this, into the writer; the limiter catches what gets too loud:
let even = ffmpeg::Filter::open(
  "volume='pow(10,(-16-(\{loudness}))/20)',alimiter=limit=0.89:level=false",
  [ffmpeg::audio_input(48000, 2)],
)?
```

| What | Filter | Notes |
|---|---|---|
| Silence | `silencedetect=noise=-50dB:d=0.5` | `lavfi.silence_start`, `lavfi.silence_end` (`.1`, `.2`, ... behind them with `mono=true`) |
| Black pictures | `blackdetect=d=0.2` | `lavfi.black_start`, `lavfi.black_end` |
| Cuts | `scdet=threshold=10` | `lavfi.scd.time` |
| Black borders ([GPL builds only](#which-ffmpeg-comes-along)) | `cropdetect` | `lavfi.cropdetect.w`, `.h`, `.x`, `.y` |

These four write seconds or pixels. Silence or black that goes on to the end has a beginning and no end. `volumedetect` and `loudnorm` write only to FFmpeg's log: take `astats=metadata=1` and `ebur128`.

A look-up table or burnt-in subtitles (these with [`prebuilt = "text"`](#which-ffmpeg-comes-along)) are files, so they have to be listed:

```pion
let look = ffmpeg::Filter::open(
  "lut3d=\{ffmpeg::filter_path(cube)},subtitles=\{ffmpeg::filter_path(srt)}",
  [ffmpeg::video_input(1920, 1080, 30)],
  files=[cube, srt],
)?
```

`filter_path` escapes what a path may have and the filter language reads in its own way: `:`, `=`, `'`, `,`, `[`, spaces and so on. A relative path, in `files` as in the graph, starts at the folder that the program is in when it opens the filter.

[`examples/transcode`](examples/transcode/src/main.pion) is the whole way, with sound: file, decoder, filters, encoder, MP4.

### Fonts of drawn subtitles

The builds `text` and `gpl` bring no fonts, they take those of the system. Where the font that the subtitles ask for is not there, cannot be drawn or lacks characters, one that has them stands in, so Chinese needs no name of a font:

| | Is there a Chinese font |
| --- | --- |
| Windows, macOS | yes, it is drawn as it is. Only a container of Windows Server Core has none, it has Lucida Console alone: bring a font there |
| Linux | when one is installed: on Debian and Ubuntu `apt install fonts-noto-cjk` has English, Chinese, Japanese and Korean, `fonts-noto-core` nearly all other scripts and all letters with accents. Slim containers often have no font at all |

Where no font at all is found, `transcode`, `Transcoder` and `Filter` fail with `Other(ffmpeg::NO_FONT)`, and `message()` says what to install: nobody gets a film without its subtitles.

`transcode` in one line, and `measure`, fail like this too when no font has one of the letters, since a row of boxes is no subtitle either; `message()` names the letters. A letter is any character of a script, a Chinese one as well. An emoji or another sign that no font has stops nothing.

- **One font by its name**: add `:force_style='FontName=Noto Sans CJK SC'` behind `subtitles=…`.
- **Which shapes Chinese characters have**: on Linux without a language (`LANG`) Noto CJK draws them as Japanese writes them, some of them differ. The name as above, or `LANG=zh_CN.UTF-8`, gives the Chinese ones.
- **The same on every machine**: bring the font. Put it into a folder, add `:fontsdir=/opt/app/fonts:force_style='FontName=…'`, and list the folder in `files` too.

A `Transcoder` goes on as FFmpeg does, which draws a box in the place of such a letter, or nothing: take one to get the film all the same. Once all is drawn, ask it what no font had, signs too, and which fonts were taken:

```pion
let graph = "subtitles=\{ffmpeg::filter_path(srt)}"
let t = ffmpeg::Transcoder::open([ffmpeg::clip("in.mp4")], [ffmpeg::output("out.mp4", filter=graph)], files=[srt])?
while !t.step()?.done {
}
for m in t.missing_text()? {
  if m.what is Characters(text) {
    io_println(world, "no font has \{text}")
  }
}
for f in t.fonts()? {
  io_println(world, "\{f.asked} was drawn with \{f.used}")
}
t.close()?
```

Who goes through every picture with a `Filter` opens it with `check_text=true` and asks its `missing_text()` once the last one came out.

`drawtext` writes with the one font that you name in it. What that lacks is never an error, only `missing_text()` tells it.

### Every picture yourself

For programs that look at the pixels or change them. This also makes a film into another, but each picture comes as RGBA and goes back so, which is more work, most of all with fast encoders and films that are easy to decode, and costs the colours a little. One measurement: 1.15 times the processor time of the `ffmpeg` command with the preset `veryfast` of `libx264`, 1.34 times with `ultrafast` (a grainy H.264 film of 1920 x 1080, 29 Mbit/s, at the same size; Linux, x86-64, FFmpeg 7.1, mean of three runs). The program has to say the size, the rate and the bits, too:

```pion
// Writes the pictures that the filter has ready.
fn write_ready(f : ffmpeg::Filter, w : ffmpeg::Writer) -> Result[Unit, ffmpeg::FfmpegError] {
  while true {
    match f.receive()? {
      Out(Video(v)) => {
        let _ = w.write_video_at(v.rgba, v.pts_us)?
      }
      Out(Audio(_)) => ()
      Needs(_) => break
      End => break
    }
  }
  Ok(())
}

fn each_picture(from : String, to : String) -> Result[Unit, ffmpeg::FfmpegError] {
  let r = ffmpeg::Reader::open(from, ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), upright: true })?
  let info = r.info()?
  let v = match info.video {
    Some(i) => info.streams[i]
    None => panic("no video in " + from)
  }
  let even = ffmpeg::Filter::open(
    "scale=round(iw/2)*2:round(ih/2)*2", // most encoders want even sizes
    [ffmpeg::video_input(v.width, v.height, v.fps_num, fps_den=v.fps_den)],
  )?
  let size = even.output()?
  let video = ffmpeg::VideoConfig::{
    ..ffmpeg::video_config(size.width, size.height, size.fps_num),
    fps_den: size.fps_den,
    bit_rate: 4000000L,
  }
  let audio = match info.audio {
    Some(i) => Some(ffmpeg::audio_config(info.streams[i].sample_rate, info.streams[i].channels))
    None => None
  }
  let w = ffmpeg::Writer::create(to, Some(video), audio)?
  while true {
    match r.read_frame()? {
      Some(Video(f)) => {
        let _ = even.send(ffmpeg::Frame::Video(f))?
        write_ready(even, w)?
      }
      Some(Audio(f)) => w.write_audio(f.pcm)?
      None => break
    }
  }
  even.end()?
  write_ready(even, w)?
  w.finish()?
  w.close()?
  even.close()?
  r.close()
}
```

## Behaviour

- **Errors, and nothing printed**: what went wrong is in the error, and `message()` says it in words, with FFmpeg's own behind the kind of error where it gave any: `Invalid argument: crop: Invalid too big or non positive size for width '6400' or height '10'`. Ask on the thread that got the error, before the next call. FFmpeg itself prints nothing to stderr; `set_log_level(ffmpeg::LogLevel::Error)` shows everything it has to say while you look for something.
  - Two encoders print by themselves, past FFmpeg: `libx265` is quiet with the option `x265-params=log-level=none`, `libsvtav1` where the environment has `SVT_LOG=0`.
  - FFmpeg has one log callback for the whole process. The first call that opens something puts one there, which hands all on to FFmpeg's own; one that the program had set before is replaced. FFmpeg reads it without a lock, so if other code of the program uses FFmpeg on other threads, open something here first. A callback that the program sets afterwards stays, and `message()` then lacks FFmpeg's words. Three things put this package's back: a connection, the format `tee`, and a graph with `subtitles` or `ass` (only libass's log says that there is no font).
- **Reader**: `Reader::open` is for a file. `open_imm` is for a film in memory that stays as it is: it takes an `ImmBytes` or a piece of one, and copies nothing. `open_bytes` is for one in memory that the program may still change: it takes a `Bytes`, and copies it. Each decodes the best video and the best audio stream, or only one of them, or those that `video_stream` and `audio_streams` list (up to 32 of sound). One that is listed and not there is `NoStream`. Frames come in the order the input holds them, with times from its start. `seek` goes to any time, not only to keyframes: the next picture is the one shown then, and the sound begins there too, even where the file has it up to 10 s before the pictures of its time, as many a WMV does.
  - In a recording (MPEG-PS, including DVD, or MPEG-TS) and some old AVI files, a seek may land in the middle of an MP2 or AC-3 frame. A VOB file may even start there. `Reader` and `FrameReader` look for the next whole frame in the first 64 packets of each sound. A piece may look like several packets. In an old AVI the sound can still come a frame late. If the decoder rejects a packet the size of a whole frame, or no sound follows where some is due, the read fails. `PacketReader` gives the packets as they come, pieces too.
  - `Bytes::take_imm` makes an `ImmBytes`. It copies when anything else still holds the `Bytes`, and the `Result` that it came in counts, so take it within the `match`: `Ok(b) => Reader::open_imm(b.take_imm(), options)`.
- **Pictures** are RGBA, converted with the matrix and range the stream names; without one, BT.709 from 720 lines up and BT.601 below, and full range for grey. HDR (PQ and HLG) comes as SDR, for sRGB screens: up to about 100 cd/m² as bright as it was, HDR's white (203 cd/m²) at 90 % of full, highlights squeezed in above, and colours that SDR does not have paler. The peak is the one the file names, else 1,000 cd/m². `hdr: ffmpeg::Hdr::Keep` in `ReadOptions` gives the colours as they are stored, as every version before 0.5.0 did: for programs that convert them themselves. `StreamInfo.hdr` tells what the source is. Dolby Vision is read without its own data, so profile 5, which has no picture for others, has wrong colours; HDR10+ is read as HDR10. The conversion takes time, on top of decoding (about 6 to 13 ms for a picture of 1920 x 1080 on one core, 15 to 40 ms with `Rgba16`): ask for a smaller size where you need no more, since it comes after scaling. Without a conversion of HDR, pictures of 3840 x 2160 with 8 bits a colour cost about as much processor time as with `ffmpeg -vf format=rgba`, decoding included: at most 6 % more on six Linux machines, made by one thread. On Windows each of that size takes 4 to 11 ms more, for new memory. `ReadOptions.upright` (and `upright=true` of `picture_at`) gives them as players show them: turned and mirrored as the recording says, with square pixels (the side that is too short for that gets longer; above the limit the other one gets shorter); `Reader::info` then tells that size and a `rotation` of 0. A film that a phone took upright costs about as much processor time as with the `ffmpeg` command, which turns it too: on one Linux machine 3 % more for 3840 x 2160 with 8 bits a colour, decoding included, and 41 % less where HDR becomes SDR. `Rgba16` takes longer, since there each picture is made whole and turned after that. A photo says so in its EXIF data, which is followed too, but `info` does not know it beforehand. It is off by default: a program that turns pictures by `StreamInfo.rotation` itself would turn them twice. Turned at an angle that is no quarter, they are left as they are, and `rotation` says it.
  - **A large picture by several threads**: where a program has cores to spare, up to four threads make one picture of `Rgba8` together. That holds for HDR that becomes SDR from about 1 million pixels on, with 4 cores or more, and for all others from about 4 million on, with 6 or more; only cores count that the program may use. The bytes are the same. On a Mac with 18 cores a film of 3840 x 2160 was read at 109 pictures a second instead of 38 with HDR, and at 269 instead of 116 without, for 16 % and 19 % more processor time (27 % and 37 % where they are turned as well). Three threads at most help, however many films are read: they sleep between two pictures, and end with the last `Reader` that may use them. Films that are read at the same time divide them, and with four or more each picture is made by the thread that asked for it. `threads: 1` in `ReadOptions` keeps decoding and this on the thread that reads.
- **Deep colour and HDR out**: `pixels: ffmpeg::Pixels::Rgba16`, in `ReadOptions`, `VideoConfig`, `video_input` and `Filter::open`, each for itself, gives and takes pictures with 16 bits a colour (8 bytes a pixel). Choose it all the way: where one step has 8 bits and the next 16, FFmpeg's filters convert with an error of up to one or two steps of 8 bits. The encoder then writes 10 bits where it can; H.264 with 10 bits is shown by few players, so name `pixel_format: "yuv420p"` for that one. To write HDR, say so with `VideoConfig.transfer`: a film read with `Hdr::Keep` and written with the `StreamInfo.transfer` it had stays the HDR10 or HLG it was. Nothing is converted by it: pictures of SDR do not become HDR. An encoder without 10 bits is refused (`NO_DEPTH`). `StreamInfo.light` tells how bright a film gets (MaxCLL, MaxFALL) and what screen it was made on, and `VideoConfig.light` writes the same: pass it on, or televisions have to guess. Nothing is measured: after a change of brightness, or for pictures made by the program, give your own numbers or `None`. Matroska, WebM, MP4 and MOV keep it. In MPEG-TS and bare HEVC files it is only within the pictures, so there `StreamInfo.light` is known once the first one was read, and it is written only with FFmpeg 7.1 or later and an encoder that puts it there (`libx264`, `libx265`, `libsvtav1`).
- **Two passes**, for a file of a given size: `Writer::measure(stats, video)` takes all pictures once and writes only how hard they are to encode, to the file `stats`; then write the film with the same `video` and `measured: stats`. The encoder has to be named, and `bit_rate` given. One pass guesses, and in a test whose second half was the hard one `mpeg4` and `mpeg2video` missed the size by about 20 %, with two passes by 3 %. Where the quality matters and not the size, one pass with `crf` does as well in half the time. `libx264`, `libx265`, `libvpx`, `libvpx-vp9`, `libaom-av1`, `mpeg4`, `mpeg2video` and `mpeg1video` can do it; others are refused (`NO_PASSES`), hardware too. `libx264` and `libx265` put a second file beside `stats`, so use a folder of your own and remove it afterwards.
- **AV1**: `encoder: "libsvtav1"`, with `options: [("crf", "35"), ("preset", "8")]` for one. Every FFmpeg that comes along has it but `slim`, and so have most systems'. Without it the error is `NoCodec`, whose `message()` says what to take. All of them decode AV1. At the same quality `preset` 8 gave files 22% smaller than x264 `medium` for a 1080p clip from a camera, 36% for an animated film, and less than half the size for two screen recordings. For films it is also faster, for screens slower ([numbers](bundled/README.md#av1)); do not go to 10 for screens. With 12 threads it takes about 1 GB of memory for 1080p; `("svtav1-params", "lp=2")` brings that down to about 490 MB, at a bit less than half the speed. A picture has to have at least 4096 pixels (64 x 64, or 128 x 32), else it is `BadArgument`; before version 4 SVT-AV1 wants 64 each way. Leave out `resize-*` and `superres-*` in `svtav1-params`: at some sizes the encoder hangs or crashes with them ([more](bundled/README.md#av1)).
- **Sound** is 16-bit PCM, and with `sample_format: ffmpeg::SampleFormat::F32` 32-bit floats: in `ReadOptions`, `AudioConfig`, `audio_input` and `Filter::open`, each for itself, so choose it all the way. Nothing louder than full scale is then cut off between two steps, and 24-bit recordings keep their quiet parts. What is written in the end depends on the encoder: `aac` takes floats, `flac` gets 24 bits, WAV needs `pcm_s24le` or `pcm_f32le` for more than 16.
- **Writer**: any container and encoder this FFmpeg build has (`has_encoder`). Without an encoder name the container's usual one is used, which depends on the build (H.264 in an MP4: [which one](#h264-without-x264)). `write_video` places a picture one frame after the last, `write_video_at` at the frame nearest to a time, or exactly there with `VideoConfig.variable_rate`: for the recording of a screen, slides, or a film whose own rate changes. Each picture then stays until the next one, the last for one frame of the rate; write it once more to keep it for longer. MP4 and MOV hold none for longer than about nine hours (`BadArg`), and with pictures out of order (B-frames) no few that last so long together. That shows only when the encoder hands them on: the answer is `COPY_CONTAINER`, and the writer is over. A GIF shows one for at most 655 s, and at most 100 a second. `Writer::open` takes a `WriterConfig`: several tracks of sound (as many as the container holds; FLV, WAV and others hold one), tags of each stream, options of the container and `index_first`; `Writer::create` is the short form for one track. An encoder or an option that is refused leaves a file at the path as it was. What the container itself refuses shows only once that file is replaced.
- **Writing WMV, WMA or ASF** (`asf`, `asf_stream`). Leave `audio_preload` out of the container options or set it to `0`. Writing sound before earlier pictures can make FFmpeg end the process. `Writer`, `Remuxer` and `Transcoder` return `BadOption` before they touch the file. A `Writer` checks the ASF outputs of `tee` and `segment` too. Use a literal `0` in an output's own options (`[...]` or `segment_format_options`).
- **What this FFmpeg has**: `has_encoder`, `has_decoder`, `has_protocol` and `has_bsf` ask by name; `demuxers()`, `muxers()`, `filters()`, `pixel_formats()`, `sample_formats()`, `channel_layouts()` and `hwaccels()` list what the linked FFmpeg build has and this package allows, sorted by name.
- **Tags, chapters and covers**: read by `probe` and `cover`, written with `Metadata`. Covers are JPEG or PNG and go into MP4, M4A, MP3, FLAC and Matroska; elsewhere, MOV included, one that is asked for is refused (`COPY_CONTAINER`). Tags and chapters are dropped where the container has no place for them: MP4 keeps the names it knows (`title`, `artist`, `album`, `date`, `comment`, `genre`, ...; any with the option `movflags=+use_metadata_tags`), FLAC and MPEG-TS keep no chapters. Chapters count towards the length of an MP4: one that ends behind the pictures makes the file longer.
- **Filter**: a graph in FFmpeg's own [filter language](https://ffmpeg.org/ffmpeg-filters.html), with up to 64 inputs of RGBA pictures or PCM samples and one output of either, or up to 64 that `outputs` names. Times go in and come out in microseconds, so `setpts`, `atempo`, `fps` and `trim` do to them what they say. Which filters there are depends on [the build](#which-ffmpeg-comes-along): `drawtext`, `subtitles` and `ass` come with `text` and `gpl`, `eq` and `boxblur`, for two, only with `gpl`. One that is not there is `NoFilter`, whose `message()` says which line to write.
- **Several outputs of a filter** (`outputs`): every open end of the graph has to be named, once (`BadGraph` otherwise), and their order gives the numbers that `output`, `receive`, `receive_any` and `close_output` take (`BadArg` for one that is not there). `receive()` alone is the first. `sample_format` and `pixels` hold for all.
  - `receive_any` gives what has come out of any before it asks for more, so nothing piles up. `receive(output=n)` waits for that one, and what comes out of the others meanwhile is kept, up to 256 MiB of frames in all. Then it fails with `Other(OUTPUT_FULL)`, before the next picture and without losing one: take from the others, or say `close_output(n)`, and go on. The last frames may go a little beyond the limit. It counts what came out; what a filter collects inside (`reverse`, or `overlay` whose other input lags behind) nobody counts, as with one output.
  - `close_output` frees what waits and drops what comes. That saves memory, not work, except where an input led nowhere else: that one is then over, and `send` answers `false`.
  - An output that ends early (`trim`) ends alone. When something in the graph fails, the frames that had come out can still be taken, and then every output gives that same error.
  - Pictures that the graph makes itself have no input to wait for. While FFmpeg looks for the next frame of one output it does not come back before it has it, and what a `movie` or `testsrc` sends to another output meanwhile is neither counted nor stopped by this package: `movie=a.mkv,split[x][y];[x]select=0[none]` reads the whole film into memory. So read files with a `Reader` and `send` the frames, as any other input, and give `testsrc`, `color` and the like a `duration` or a `trim` behind them.
- **Characters that no font has** (`Transcoder::missing_text`, and `Filter::missing_text` of one that was opened with `check_text=true`): for `subtitles` and `ass` it is what libass says while it draws, so of the lines that were on in the pictures made so far; fonts that stand in for the one asked for count as well. For `drawtext`, which says nothing itself, the text it has when you ask is looked up in `fontfile`: not what `%{...}` stands for, nor `%Y` and the like with `expansion=strftime`. A `timecode` counts as all ten digits. Without a `fontfile` (some systems look for one themselves), with one whose table of characters is damaged, or with `text_source`, the answer is `Unknown`. While `subtitles` and `ass` draw, this package's log callback is in place (above), also where the program has set its own. If another thread sets one in the middle of a picture, the answer is `Unknown`, with no font named. To a `Filter` with `check_text=true` it is no error (`NO_FONT`) that there is no font at all: `missing_text` answers `Everything` then, and the lines are not in the pictures.
- **Letters that no font has** (`transcode`, `measure`): `NO_FONT`, as soon as the first of them is to be drawn, out of what `missing_text` would tell of `subtitles` and `ass`. No letters are emojis, symbols, arrows, punctuation, and what Unicode leaves to everybody's own use. An accent that is a character of its own (`e` and U+0301 for `é`) is none either where libass draws both as one, as with the builds that come along; with `shaping=simple`, and with `subtitles` of the system's FFmpeg before 9, it is drawn apart, and counts. Where the answer would be `Unknown` there is no error.
- **Which fonts were taken** (`Transcoder::fonts`, `Filter::fonts`): `asked` is the name that the subtitles ask for, `Arial` when an SRT file names none, `used` the one they got, by its PostScript name, and `file` its file, empty for those out of the subtitles or `fontsdir` and on Windows. One name may have several lines: one for Latin letters, another for the Chinese ones that the first lacks.
- **Subtitles**: `read_subtitles` gives plain text and, in `styled`, the same with the codes of ASS (italics, colours, places) where there are any; the writers turn these into what the format has. Lost on the way through cues are the styles, fonts and comments of an ASS script, and all but one of a line's fields: copy the stream to keep them. SubRip and WebVTT end a cue at an empty line, so empty lines are left out there (in SubRip those of spaces, too). SubRip has no way to write a literal `<b>`: it is read as bold again. MP4 shows one cue at a time: where some overlap, it gets one with the text of all. A cue that began before its file does starts with the file, and one that was over by then is left out. Subtitles alone need at least one that shows text, else there is no file (`COPY_EMPTY`). ASS keeps times to 10 ms, SubRip and WebVTT to 1 ms. Text has to be UTF-8 (or UTF-16 with a byte order mark), else `InvalidData`. Closed captions within the data of the pictures are read by [`read_captions`](#closed-captions-read_captions).
- **Colours of ASS scripts**: from FFmpeg 8 on, `subtitles` and `ass` give the text of a script without `YCbCr Matrix: None` in its `[Script Info]` the colours of limited range, on RGBA pictures too: white comes out as 235, black as 16. Put `format=yuv444p,` in front of the filter, or that line into the script. SRT files are not affected.
- **Hardware encoders**: `h264_videotoolbox`, `h264_mf` and the like take pictures as any encoder does. On Windows, `h264_mf` is chosen by itself only after it has opened once in this process; where it cannot, `libopenh264` takes its place. On a Mac, H.264 that the chip does not take goes to Apple's software encoder by itself, also when you name `h264_videotoolbox`: pictures wider or taller than 4096, all of them where there is no such chip, as in a virtual machine, and those for which it has no room: it takes some 30 films at once, of all programs together. It is slower and knows no quality, only a bit rate. With `options: [("allow_sw", "0")]` such pictures are an error instead. HEVC goes to Apple's software only with `options: [("allow_sw", "1")]`, and is that error without it. One that only takes pictures in the device's memory (`h264_vaapi`) gets them copied there, on the system's default device; without such a device `Writer::create` fails. On [NVIDIA cards](#graphics-cards-of-nvidia), use `h264_nvenc` or `hevc_nvenc`. Newer cards can also encode AV1 with `av1_nvenc`. Encoding through VAAPI has not been tried on a real device yet.
- **Hardware decoding**: `hardware: ffmpeg::Hardware::Auto` in `ReadOptions` gives the pictures to VideoToolbox, VAAPI, Direct3D 11 or CUDA where there is such a device and FFmpeg can use it for the stream, and to FFmpeg's own decoder otherwise; `Reader::uses_hardware` tells whether a chip or a graphics card decodes: it is `false` for FFmpeg's own decoder, and for Apple's software, which VideoToolbox puts to work on HEVC where the Mac has no chip for it, as in a virtual machine. H.264 and HEVC whose stream cuts something off at the left or the top (few films do) go to FFmpeg's own decoder on Apple's systems, since VideoToolbox gives the wrong part of their pictures. On macOS, seeking in open-GOP H.264 reopens the VideoToolbox decoder so stale reference frames do not corrupt the picture. How long a jump to any place takes until its picture is decoded, on a Mac mini with an M4, in films of 3840 x 2160 with 60 pictures and 40 Mbit a second and a keyframe every second: 266 ms for such H.264 and 124 with FFmpeg's own decoder, but 76 and 205 for HEVC with 10 bits (the middle of 12 jumps each). So leave `hardware` off when scrubbing in H.264. When the device fails in the middle of a film, FFmpeg's own decoder goes on from the last keyframe, for the rest of the film; no picture is missing or comes twice, but the next one takes as long as decoding from that keyframe. For this the reader keeps the packets since that keyframe, at most 64 MiB; with more between two keyframes `Reader::read_frame` fails with the device's error. Tested with VideoToolbox and with CUDA (a Tesla T4, with FFmpeg 6.1 and with the one that comes along). From the T4, H.264, VP9 and HEVC with 8 and 10 bits were the pictures of FFmpeg's own decoder to the last bit, and those of MPEG-2 and Motion JPEG up to 11 of 255 off in single dots. Its failures were real ones there, made in the middle of the film, and pretended ones with VideoToolbox. VAAPI and Direct3D 11 have not been tried on a real device. It is off by default: what it saves is the processor's work, more than time. On an Apple M5 Max that was busy with other things, 10 s of 3840 x 2160 at 30 pictures a second to RGBA took 0.9 s of processor time instead of 8.0 for H.264, and 12.9 instead of 26.2 for 10-bit HEVC, but H.264 was not done any sooner. Pictures come back into ordinary memory, since frames are `Bytes`; on Apple's systems they [can stay where they are](#pictures-that-stay-in-the-video-hardwares-memory-surfaces). On Android nothing changes: MediaCodec is not one of these.
- **Network** (`open_url`): nothing but these calls of `Reader`, `Writer`, `Remuxer` and `Transcoder` connects to anyone, and they use only the protocols of one list, also where a playlist, a redirect or `tee` leads. Without a list the address decides: `https` for one never leads to `http`.
  - Each call that waits gives up after `timeout_ms` (10 s unless given, 0 = never) with `NET_TIMEOUT`. `Cancel` ends the opening from another thread, `close` everything later.
  - A connection that broke is an error of the call that found out and of all later ones, never the end of the film. Two protocols do not tell the end from a break: a reader that listens for RTMP gets `Other(-5)` when the sender is done, and SRT gives an error too. The last pictures may be missing then, and what a writer sent just before `close` may be lost with SRT and UDP.
  - An MP4 or MOV has its index at the end, unless it was made otherwise. A server that gives no ranges (`python3 -m http.server` is one) sends a file from its beginning only, so the pictures and the sound have gone by when the index comes: the film opens, and `info` says what the index does (of H.263 and MPEG-4 Part 2 not the size, which is 0), but whatever reads the film fails with `Other(INDEX_LAST)`. Download the file first, or have the index put in front: `index_first` here, `-movflags +faststart` with the `ffmpeg` command.
  - A server that says "redirect" is followed within the list. Before FFmpeg 8.1 one from `https` to `http` is refused only once the `http` address has been asked.
  - A writer to `tee` fails with `OUTPUT_FAILED` when one of its outputs does, at the start or in the middle, and the message says which and why. Write `[onfail=ignore]` before one that may fail: the others go on, also when it only got stuck, once `timeout_ms` is over. When all have failed the writer fails too.
  - Errors, and what FFmpeg logs during such a call, name an address by its host alone: no password, no stream key.
  - Ask `has_protocol("srt")` which protocols this build can use. All four builds brought by the package can send and receive RTMP. All but `slim` have RTSP. On macOS and Windows they also have TLS, so you can use `https`, `rtmps` and, with RTSP, `rtsps`. The Linux builds have no TLS. None has SRT or RIST. With a custom FFmpeg, `has_protocol` counts a protocol if it can be used in at least one direction. RTMP needs an FLV demuxer to read and an FLV muxer to write. If the direction you need is missing, `open_url` returns `NET_NO_PROTOCOL` before connecting.
  - Not in the browser.
- **Feed**: here FFmpeg connects to nobody, so whom to ask stays the program's own decision. A playlist in a feed is refused as it is from memory: [`ffmpeg_stream`](../ffmpeg_stream) plays HLS and DASH in the same way. The size has to be known. `Reader::open_feed`, `read_frame` and `seek` wait for the serving thread: never call them on that thread, nor on one that must not wait. When the thread is gone or stuck, they fail with `FEED_TIMEOUT` once nothing they asked for came for `timeout_ms` (30 s unless given; any wanted byte starts that time again); after `Feed::fail` at once with `FEED_FAILED`. What fails so is never taken for the end of the film, and the reader stays failed. Not in the browser.
- **Reading sound ahead of pictures**. A player with a single reader can call `read_sound(max_bytes, false)` when it has enough pictures. The reader keeps the packets for the pictures compressed until the next call for a picture. Allow for 1024 extra bytes per packet and for the last packet to take the total over `max_bytes`. `Later` means that the input has to supply more bytes. `Full` means the player must take some pictures first. With `true` the call waits for input and, except on a `Feed`, can give silence when the packets fill up. After 10 seconds of pictures without sound (2 seconds with `true` except on a `Feed`, where it remains 10 seconds however fast the pieces arrive) it can also give silence. Sound that comes too late for those times is skipped. When the input is several recordings one behind the other and one of them has no sound, silence for all of it comes before the sound of the next, so each sound is heard with its own pictures. Their times begin anew with each recording, so ask `Reader::recording` behind each picture and each sound which one it is of. `Over` ends the sound alone. A seek discards the waiting packets except with `Parts`, which can only go forward. Native only.
- **Parts**: for an input that comes from the first byte to the last and whose size nobody knows, as the segments of a stream one behind the other: `Parts::give` takes the pieces, `Reader::open_parts` reads them (MPEG-TS, fragmented MP4, ADTS, MP3, and with `input` data without a header). It never waits, so look at `Parts::waiting` to keep the memory within bounds; the `Bell` rings when a piece is used up. `seek` only goes forward there, and `info` knows no duration. `ffmpeg_stream` is made of these.
- **On the way to a place**: behind a `seek` every picture from the keyframe on has to be decoded, which can take more than a second in 4K, and `read_frame` and `read_decoded` come back only with the one that is shown there. `Reader::read_step` also comes back for each picture before it, with `Step::Passed(pts_us, duration_us)`, and has neither copied nor converted it. So a player whose user drags a slider can `seek` on at once, and show the picture that was passed last meanwhile: `Reader::read_passed` gives it. Behind a `seek` past the end, once `read_step` is `None`, that is the last picture of the film.
- **Skipping late video frames**: `Reader::set_video_skip_before(Some(min_pts_us))` drops decoded video frames whose end (`pts_us + duration_us`) is at or before `min_pts_us` before GPU download, colour conversion, and RGBA allocation, while keeping audio untouched and reference frames intact (and preserving the most recently skipped frame so EOF still ends on the final picture). `None` or `seek` clears the threshold. On a `Feed`, a picture that starts more than a second before the previous one ends clears it too, so the next recording can start at zero. `Reader::take_skipped_video()` returns and resets the skipped count. When decoding itself falls behind real-time, `Reader::set_video_discard(VideoDiscard::NonRef)` skips non-reference frames inside the decoder (VP9 and AV1 have almost no non-reference frames, so use `seek_keyframe_after` directly there; `seek` resets to `Default`), and `Reader::seek_keyframe_after(min_pts_us)` jumps directly to the first keyframe at or after `min_pts_us` without frame-accurate catch-up (returning `Ok(false)` without moving when none exists or the input is not seekable).
- **Not there**: the text of subtitles that are pictures (PGS, DVD, DVB), since nothing here recognizes characters. They can be [drawn into the film and read as pictures](#subtitles-that-are-pictures-subtitlereader), and copied as they are.

### Films from films (`transcode`, `Transcoder`)

- **What stays**: size, frame rate, also an uneven one, depth of colour and 4:2:2 or 4:4:4 where the encoder takes them, colour marks and HDR10, interlacing, the shape of pixels that are not square, the layout of the channels, languages, tags and chapters. Only the turn of a phone is taken away, since the pictures are turned. A tag with the place of a recording (`location`) stays too: `keep_metadata: false` in `Output` leaves all of them out.
- **Streams as they are**: the encoder `"copy"`, for the video, for the sound or for one track of it, hands them on without loss while the others are encoded. A size, a rate, options or a filter for such a stream are `BadArg`, and `COPY_CONTAINER` says that the format has no place for its codec. When pictures are copied, a cut can only start at a keyframe, as with `remux`: the whole film then starts at the one before `start_us`. `hide_before_start` in the `Clip` has players begin at the moment asked for all the same (MP4 and MOV); what is hidden is still in the file.
- **Subtitles, cover, attachments**: without `map` the first subtitles that the format can hold go along with the pictures, converted if need be; in Matroska and WebM they go along with sound alone too, as with `ffmpeg`. None do where the output has some in its own `config`, comes from joined films (`concat`) or goes into an `Outlet`. With a `map`, name them (`"0:s"`). The cover goes along where the format has one, attached fonts together with ASS subtitles. `keep_metadata: false` leaves cover and attachments out.
- **What is left out**: other data of the inputs. Outputs of many files (`hls`, `dash`) are `BadArg`: use a `Writer`.
- **To encode on a card of NVIDIA, write `h264_nvenc`**: 30 s of film from 1080p to 720p then take 1.7 s instead of 14.3 (a Tesla T4 and two processor cores). `Hardware::Auto` alone leaves the encoder as it is, and the card only decodes ([more](#graphics-cards-of-nvidia)).
- **Hardware transcoding**: set `hardware: ffmpeg::Hardware::Auto` on a `Clip` (or `hardware=ffmpeg::Hardware::Auto` on `transcode`) and name a hardware encoder on `VideoConfig.encoder` — for example:
  - macOS: `ffmpeg::transcode("in.mp4", "out.mp4", video=Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(), encoder: "hevc_videotoolbox" }), hardware=ffmpeg::Hardware::Auto)`
  - [NVIDIA](#graphics-cards-of-nvidia), on Linux and Windows: `ffmpeg::transcode("in.mp4", "out.mp4", video=Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(width=1920, height=1080), encoder: "h264_nvenc" }), hardware=ffmpeg::Hardware::Auto)`
  When decoder and encoder share a device and no user filter, rotation, cropping, or colour conversion intervenes, pictures stay in GPU memory without a CPU round-trip (`scale_cuda` and `scale_vaapi` also run in GPU memory; macOS downloads to CPU for scaling so sub-pixel alignment stays within `< 0.1 px`). On macOS (Apple M5 Max), `Hardware::Auto` saves 66%–95% CPU time: same-size 4K H.264 → 4K HEVC is roughly as fast (1.04×) and 4K 10-bit HEVC → 1080p H.264 is 1.75× faster, while 1080p H.264 → 720p H.264 takes 41% longer (802 → 570 fps) because scaling downloads to CPU RAM (so `Hardware::Off` remains the default). If the hardware decoder fails mid-stream, it falls back seamlessly to software decoding with identical frames and timestamps. `Transcoder::hardware()` reports `{ decode, scale, encode, zero_copy }`. `decode` and `encode` say who did the work, whatever the decoder or the encoder is called: they are `false` where Apple's software does what the chip does not take, and `encode` is `false` for `h264_mf`, which on Windows is Microsoft's software. With `options: [("hw_encoding", "1")]` `h264_mf` takes the encoder of a graphics card, or fails where there is none; this has not been tried on a Windows with a graphics card.
- **Which streams**: without `map`, the largest video and the sound with the most channels, as `ffmpeg` takes them.
- **Quality**: without a `bit_rate` or an option of the encoder its own default counts, as with `ffmpeg`. `mpeg4`, `libopenh264` and the encoders of systems and graphics cards would take one small rate for every size; these get one that goes with the size and the frame rate, or keep to a quality ([H.264](#h264-without-x264)).
- **Encoders that are not there**: without `encoder` it takes what FFmpeg prefers for that container, and `NoCodec` says that this build lacks it. The FFmpeg that comes along takes H.264 and AAC where the container's own choice is not in it, as for sound in Matroska with the slim build.
- **Odd sizes**: H.264 and HEVC with the usual colours want even ones and refuse others. `scale=-2:720` gives an even width; `crop=trunc(iw/2)*2:trunc(ih/2)*2` cuts off a line.
- **Uneven times** are put on the frame rate that FFmpeg finds, which moves a picture by two places at most; in an MP4, FFmpeg before 7.0 fills gaps by showing the last picture again. `variable_rate: true` keeps the times exactly.
- **Files**: each output is written beside its path and takes its place once all are whole. After an error, `close` or a full disk nothing is left, and a file that was there stays as it was; so with the statistics of `Transcoder::measure`. An output for which nothing came, for instance since its filter took all away, is an error too (`COPY_EMPTY`), and then none is kept. `stop` ends the film where it is, as a whole file.
- **Damage**: `step` gives `InvalidData` once a decoder refuses a piece; call it again to go on without that piece, as the `ffmpeg` command does. `transcode` and `run` end there. What the decoders hide is no error. Several damaged pieces close together may be told as one. What comes before the first whole picture of a recording is passed over.
- **An input that breaks off** is an error, but only once all that is whole is encoded: `step` then gives `INPUT_CUT`, `close` leaves nothing and `stop` keeps it ([more](#files-that-break-off-input_cut-keep_cut)). `transcode` and `run` end there, without a file.
- **An address as the input** (`Transcoder::open_url`): one, asked once and read as it comes, so a piece in the middle cannot be asked for. What is under way starts at the first keyframe that comes, at time 0. `step` never waits longer than its budget. When the connection breaks, or nothing came for `timeout_ms`, all that came is encoded first; then each `step` fails with the reason, until `stop`: the steps after it finish the files. `close` in its place removes them. `stop` before that ends the reading, and the steps after it encode what had come by then; with a filter that has no end (`apad`, `tpad`, `loop`, `aloop`, one that makes its own frames) the files end with what is encoded at that moment. How the end and a break are told apart, and what holds for chapters, is as [for a copy](#copying-what-an-address-gives-remuxeropen_url).
- **Work and memory**: it reads and filters on two threads of its own, and encodes in `step`. Eight pictures at most wait before the filters and eight before the encoders, however long the film is. While nobody calls `step` nothing goes on.
- **Not the same as `ffmpeg`** in four things: subtitles go into MP4 and MOV by themselves, where the command wants `-c:s mov_text`, MP4 marks of the input (`major_brand`) are not copied into a Matroska file, a piece of sound cut out of MPEG-TS is exact to the last bit, where the command is off by one now and then, and a piece out of the middle has all its sound also where the file has that before the pictures of its time, as many a WMV does: the command (`-ss`) loses it there, up to seconds at the start. The files were compared byte by byte with FFmpeg 7.1. With 6.1, 8.0 and 9.1 every packet and every time was the same too; only the FLAC packets of the 9.1 command are shorter. A small gap at a cut is the same as well: with FFmpeg 9.0, which comes along, sound cut out of AAC begins up to 21 ms late (measured with 9.0.3; with 8.1 only out of Matroska, with 6.1, 8.0 and 9.1 not at all), and out of Opus up to 7 ms with each of these, since FFmpeg's decoder leaves out there what it should leave out at the beginning of the file only.
- Not in the browser.

### H.264 without x264

Most `ffmpeg` commands encode H.264 with x264. It is GPL, so a program that ships it has to be GPL too, and by default this package brings an FFmpeg without it. If your program may be GPL, [take the one with it](#which-ffmpeg-comes-along), `prebuilt = "gpl"`: then x264 encodes H.264 here too, and you can skip this section. In the others, when you name no encoder, H.264 comes from:

| System | Encoder |
| --- | --- |
| macOS | `h264_videotoolbox`, the system's |
| Windows | `h264_mf`, the system's (Media Foundation), or `libopenh264` where the system has none, as on Windows Server and the N editions |
| Linux | `libopenh264` |

A graphics card encodes only when you name its encoder: `h264_vaapi` on Linux, [`h264_nvenc`](#graphics-cards-of-nvidia) on Linux and Windows.

At the same size most of these look worse than x264, so by default they get more bits. Measured against what `ffmpeg -i in out.mp4` makes with x264 (three films at 1920x1080, 5 to 10 s long; VMAF says how much of the original's quality is left, 100 is all of it):

| VMAF, size against x264 | animation | people running, much detail | tractor |
| --- | ---: | ---: | ---: |
| x264 | 96.0 | 93.4 | 100.0 |
| `h264_videotoolbox` | 93.3, 1.4 x | 99.3, 2.8 x | 100.0, 1.7 x |
| `libopenh264` | 94.2, 1.6 x | 90.3, 1.2 x | 100.0, 1.8 x |
| `h264_mf` | 92.6, 1.8 x | 99.6, 2.7 x | 99.9, 1.8 x |
| `h264_nvenc` | 96.2, 1.4 x | 91.9, 0.9 x | 99.9, 0.9 x |

So a film is 1.2 to 2.8 times as large, with `h264_nvenc` 0.9 to 1.4 times, and looks within 4 points of x264, or better. For the `h264_nvenc` run on a Tesla T4, a fresh x264 encode of the animation scored 96.1. `h264_videotoolbox` was measured on a Mac with Apple's processor; Macs with Intel's cannot keep to a quality and get a bit rate for size and frame rate, which was not measured. To choose yourself, set `VideoConfig.bit_rate`. For the smallest files take [AV1](bundled/README.md#av1), `encoder: "libsvtav1"`, which is in all of them but `slim`, or x264 if your program may be GPL.

**How large the pictures may be**: on a Mac, those wider or taller than 4096 are encoded by Apple's software and not by the chip, by a bit rate and more slowly (tried up to 7680x4320). As HEVC the chip takes them, `encoder: "hevc_videotoolbox"`: 3 s of 5120x2880 with 60 pictures a second took 4 s that way, 22 and 27 s as H.264 by Apple's software, and 15 and 14 s by x264 with its own defaults (tried twice, on an Apple M5 Pro that was busy with other things). On Windows they may be up to 8192x4320, upright too (measured on Windows 11 and on Windows Server 2022 and 2025; an older one may take less). On Linux, and on a Windows without an encoder of its own, they may have as many pixels as 4096x2304 has, upright too. Larger ones, on Linux a screen recorded in 5K or a film in 8K, are an error that says what to do: make them smaller, `filter="scale=3840:-2"`; or take AV1, `encoder: "libsvtav1"` (not in `slim`); or take x264, which has no such limit, with [`prebuilt = "gpl"`](#which-ffmpeg-comes-along) or from [the system's FFmpeg](#the-systems-ffmpeg). Small ones: `libopenh264` takes nothing below 16x16, `h264_mf` nothing of 32 pixels or fewer either way, and then the error says to name `libopenh264`.

### Graphics cards of NVIDIA

On Linux and Windows the FFmpeg that comes along decodes, encodes and scales on such a card too. There is nothing to install but NVIDIA's own driver, for encoding 520.56.06 or newer on Linux, 522.25 or newer on Windows. The package looks for it only when a program asks for hardware or for one of these encoders. Where there is no card, or it or its driver is too old, films are decoded and encoded on the processor as ever, and nothing is printed.

```pion
// The card where there is one that encodes H.264, else what this system has
let encoder = if ffmpeg::has_encoder("h264_nvenc") { "h264_nvenc" } else { "" }
let video = ffmpeg::VideoConfig::{ ..ffmpeg::video_config(width=1280, height=720), encoder }
ffmpeg::transcode("in.mp4", "out.mp4", video=Some(video), hardware=ffmpeg::Hardware::Auto)?
```

- **Encoding**: only when you name the encoder: `h264_nvenc`, `hevc_nvenc` or, on newer cards, `av1_nvenc`. `has_encoder` says whether the card of this machine does it: it opens the encoder once to find out, which takes about half a second, and remembers a yes. When you name one that does not work here, the error says why, and no other encoder takes its place.
- **Quality and colours**: without a `bit_rate` they keep to a quality. What `h264_nvenc` came to stands [in the table](#h264-without-x264). `hevc_nvenc` came to 95.5, 86.9 and 99.5 with the same films, at 0.9, 0.7 and 0.7 times the size of x264's. That is up to 7 points below x264, and 3 to 4 above what `ffmpeg -c:v libx265` makes by itself, in files that are 1.2 to 2.3 times as large. For a better picture set `bit_rate`, or `options: [("cq", "24")]`, where a lower number is better. For an HDR film name `hevc_nvenc` or `av1_nvenc`, which keep its 10 bits; `h264_nvenc` makes 8 of them.
- On an NVIDIA L4, **`av1_nvenc`** at its default quality (`cq=32`) scored 96.6, 89.8 and 99.9 in VMAF on the same three films. The files were 99%, 73% and 71% as large as x264's. On the film of people running, that saved 27% in size at a cost of 3.6 points.
- **Decoding**: `Hardware::Auto` gives the card the films that no other device of the machine takes (VAAPI and Direct3D 11 are asked first), or all of them when you name one of its encoders. It decodes H.264, H.265, VP8, VP9, MPEG-2, MPEG-4, VC-1 and Motion JPEG, as far as the card can. AV1 is always decoded on the processor.
- **Both together** are fastest, since the pictures then stay in the card's memory and are scaled there. From 1920x1080 to 1280x720, 30 s of film with 30 pictures a second took 1.7 s on a Tesla T4, and 20.4 s on the two cores of the machine that it is in. The very first film that is scaled there takes about 1 s longer: the driver compiles the program for it then, and keeps it. For one picture a card does not pay: the first one came after 0.44 s, and without the card after 0.10 s.
- **Several films at once**: many cards encode only a few at a time, those of all programs counted together. One more is an error that says so.
- **In a container** the card's driver has to be there with the parts for video, `NVIDIA_DRIVER_CAPABILITIES=compute,video,utility` for Docker. Without them the encoders count as missing.
- **Licence**: four source files in it are NVIDIA's own, the headers `dynlink_cuviddec.h`, `dynlink_nvcuvid.h` and `nvEncodeAPI.h`, and `vf_scale_cuda.c` of FFmpeg. All four are under the MIT licence: anybody may use them, change them and pass them on, in closed programs too, as long as the text of the licence goes along. `pionc build` puts it beside your program, in `licenses/ffmpeg/nvidia.txt`. The driver is not in it.
- We tested H.264 and HEVC on Linux x86-64 with a Tesla T4 and an L4. The T4 cannot encode AV1. On the L4, both `full` and `slim` encoded AV1, including 10-bit PQ and HLG. We have not tested NVIDIA cards on Windows or Linux arm64.

### Copying without encoding (`Remuxer`, `remux`)

- **Output**: written to `<path>.<random>.part` beside it, and renamed once complete. After a cancel or a failure that file is gone and what was at the path is untouched; only a killed process leaves the `.part` file. The output may be one of the inputs. A symbolic link at the path is replaced by the file, and what it points to stays as it is; one to something other than a file is refused.
- **Start of a clip**: video can only start at a keyframe, as a rule at the last one shown by the time asked for, and the sound with it; `starts` says where. `keyframes` lists the visible keyframes, and `keyframe_before` returns the one needed to decode the picture at a time, even when an MP4/MOV edit hides it. In an MP4/MOV with several edits, or a file whose pictures are shown before their decode time, a copy can start at another keyframe: go by `starts`. Pictures of an open GOP that are shown before that keyframe are left out: they need what was cut off.
- **Exact start** (`hide_before_start`, off by default): the file still begins with the keyframe, and an MP4 edit list tells players to begin with the picture shown at `start_us`, and the sound with it. **What comes before stays in the file. It is hidden from the audience, not removed: anyone can take it out again, and a player that ignores edit lists shows it. Never use this to cut something private away; encode the piece again for that.** Only the first clip can do it (`COPY_HIDE_LATER`: an edit list for the middle of a file would stop at every join), and only MP4 and MOV (`COPY_MP4_ONLY`); it never falls back to the keyframe silently. When `start_us` falls inside the last picture of an edit in an MP4/MOV file, the output may start at the first picture of the next edit, up to 100 ms later; `Remuxer::starts` reports where.
- **Several videos in one file** (since 0.41.4): the first one decides where a clip starts. With `hide_before_start` every other one shows from the start on what it shows in the input: the keyframe that its first picture needs goes along, hidden like that of the first video. Where it shows nothing at the start, its first picture may come up to 100 ms early. Only where that one comes later still, or where an edit list of the input hides pictures behind the keyframe, does it begin with its next keyframe. Without `hide_before_start` nothing goes along that is over when the clip starts, so every other video begins with its own first keyframe from there on, which can be later. A keyframe that is still on at the start counts, as in a film of slides, and is shown from there on: in the first clip of an MP4 or MOV, out of an MP4, MOV or Matroska file. **A video that shows pictures in a clip but has no keyframe to begin with is an error**, `COPY_NO_KEYFRAME` from `step` or `run`, and no file is left. A picture that came before the clip and is still on there counts too, also where FFmpeg has another one on than the edit list. Then set `hide_before_start` (the first clip of an MP4 or MOV), start or end the clip elsewhere, leave that stream out (`Streams::Only`) or encode it. All of this holds for `"copy"` in a `Transcoder` too.
- **End of a clip**: pictures shown from `end_us` on are left out, except those up to the next one that a B-frame before the end is decoded from (1 to 3, as a rule).
- **How far a file is read** (since 0.41.4): as a rule from the keyframe with which a clip starts to the end of the clip. But an encoder that looks ahead (x264, SVT-AV1) gives out its pictures late, so in a Matroska file those of a stream that has one a second or fewer lie up to a minute behind the sound of their time. There a copy reads on until each stream has given all that it has in the clip, so even a short clip can take much reading.
- **Joining**: every clip needs the streams of the first, with the same codec, size, format, colour tags, rotation, sound format (speaker layouts are compared where both files name one) and codec headers; otherwise a `JOIN_*` code says what differs and nothing is written. That fits clips of one recording, one camera setting or one export. A later clip of H.264 or HEVC must also start at an IDR picture: at the keyframe of an open GOP the decoder would go on with pictures of the clip before (`JOIN_OPEN_GOP`).
- **Sound and subtitles of other files** (`tracks`): lie beside all the clips, behind their streams in the new file, from `offset_us` on, and end where the last clip does. With a negative `offset_us`, subtitles are read from the beginning of their file, since one that began long before may still be on. Players start with the clips' own sound where there is any: `streams=Streams::Video` leaves it out. Nothing repeats, fades or is mixed: encode the sound for that, as shown above.
- **Times**: start at 0 in every container that allows it, whatever the input's clock (also an MPEG-TS clock that starts again after 26.5 hours). Where clips meet, the next one starts with the end of the picture, and the sound goes on without a gap; it moves against the picture by less than half a packet (11 ms for AAC), and not more with every clip. An input whose decode times jump back by more than a second within a clip, or whose times would make a file of more than 35 years, is refused as `InvalidData`. **A clock that was set back is not always found by that**: the usual step from one picture to the next hides as much of the jump, and Matroska stores no decode times, so they are worked out from the times shown. With pictures seconds apart (slides, time lapse, some surveillance cameras) the copy can succeed and pictures lie over each other: by 9.2 s in an MPEG-TS file with pictures 1 to 12 s apart whose clock went back 11 s, by 3.1 s in a Matroska file with a picture every 3 s and 6.1 s back. A gap in the sound stays where it is; only for codecs in MP4 or MOV whose packets do not say how long they are (QCELP, EVRC, DTS without a plain core), a clip that starts inside one can get its sound seconds late.
- **Kept**: rotation, colour tags, HDR metadata, pixel shape, languages and other stream tags, title and other tags the output container knows, and chapters, cut and moved with the clips. Covers in MP4, M4A, MP3, FLAC and Matroska. With `metadata`, what is given there takes the place of the clips' own tags, chapters and covers. Subtitles where the container takes their format (no conversion; MPEG-TS takes DVB subtitles and teletext); one that is on when its clip ends ends with it, and none moves the next clip. Where another clip follows, they end with the picture and sound that are copied, also when those are over before the end asked for. That is read from the packets around that end when the next clip is added; where they do not tell (a live recording that states no length), from the whole clip once more. PGS subtitles (Blu-ray) are the exception: an empty one behind each takes it off the screen, and when a clip ends between the two, the subtitle stays until the next one comes, also over the next clip.
- **Lost**: covers in other containers, tracks of other data unless `copy_unknown=true` or listed in `Streams::Only` (the timecode stays either way, [see below](#marks-attachments-and-timecode-dispositions-attachments)), attached files outside Matroska, tags the output container has no place for (QuickTime's own keys, `com.apple.*`), tags and covers of all clips but the first. `metadata=Some(..)` leaves nothing of what the file said of itself, but the streams keep their tags. Chapters of the clips behind one whose length its file does not tell for certain (a live recording in Matroska, some MPEG-TS): where they belong is not known when they are written. Matroska rounds times to milliseconds. FFmpeg 5.1 writes no rotation into Matroska (6.1 does).
- **Hidden beginnings and edit lists**: pictures that an MP4 edit list hides at the beginning stay hidden when the output is MP4 or MOV and they come first. In `Remuxer`, copying such a beginning into another container (such as Matroska or MPEG-TS) shows those opening pictures and reports `starts` below 0; in `Transcoder` (which has no `starts`), stream-copying a hidden beginning into anything other than MP4 or MOV is refused with `COPY_EDITS`, including for single-edit films, unless nothing of that video is shown in the clip: then the rest is copied without it. Where the edit list hides every picture of a clip, as at the start of a film whose sound begins before its picture, `Remuxer` copies the sound alone and the next clip begins behind it: with the first clip when the output is MP4 or MOV, with later clips in every container. Without sound that is `COPY_EMPTY`. In a film of several edits (or a clip after the first), a range that stays within one edit — or crosses an edit boundary without exposing permanently hidden pictures or stepping backward in presentation time — copies as usual; any range that would expose permanently hidden pictures between edits (or in a later joined clip) or jump backward across an edit boundary is refused with `COPY_EDITS` in both `Remuxer` and `Transcoder` when `step` or `run` reaches that point (the unfinished file is removed). Decode and encode such a range to get what players show. One hidden picture is no error: where an edit ends among B-frames and the clip shows nothing more of that video, the later picture that the last ones are decoded with is kept so they decode; an MP4 or MOV with an edit list and no clip behind it hides it (since 0.41.5; if a caller passes `movie_timescale`, it may be raised to a multiple of itself to match the stream's ticks), except where a track has fewer than 1000 ticks a second (such as `video_track_timescale=600`, where it stays for one tick) or has no edit list (fragments, `use_editlist=0`, where it stays to the end). In other containers or before the next clip it is on for the last tick of the clip — or, in `Transcoder` into Matroska or MPEG-TS while longer sound runs on, and before a clip whose pictures begin later, until that ends.
- **Refused**: raw H.264 with B-frames, and MPEG-4 and MPEG-2 with B-frames in an AVI, whose packets have no times (`COPY_NO_TIMES`; H.264 and HEVC in an AVI can be copied (since 0.41.2)); part of a FLAC stream in a `.flac` file, whose frames are numbered (`COPY_CONTAINER`: use `.mka` or `.mp4`); an MP4/MOV copy whose edit list hides pictures inside the range or jumps backward across edits (`COPY_EDITS`: decode and encode instead); a video that shows pictures in a clip but has no keyframe to begin with (`COPY_NO_KEYFRAME`, see above); a file whose streams lie so far apart that more than 64 MiB would have to wait in memory for the end of the picture (`Limit`; the file itself may be fine).
- **Index of an MP4**: at the end, as FFmpeg does by default, so a web page has to ask for the end of the file before it can play, and `open_url` cannot read it from a server that gives no ranges (`INDEX_LAST`). `index_first` puts it at the beginning: the file is then written twice, the second time in the last `step`, which can take as long as copying it (a `close` stops that too). MP4 and MOV only (`COPY_MP4_ONLY`).

### Files that break off (`INPUT_CUT`, `keep_cut`)

A program crashed while it recorded, a battery ran out, a download ended early: the file lacks its end. FFmpeg takes that place for the end of the film and says nothing. Here all ways to read it say `Other(INPUT_CUT)`:

- **`Reader`** first gives every picture and all sound that is whole, then `INPUT_CUT` in place of `None`, and again at each further call. After a `seek` back it reads on as before. A packet that is only half there is left out: FFmpeg would decode it to a damaged picture.
- **`remux` and `Remuxer`** fail with `INPUT_CUT` and write nothing; `message()` says which clip or track it is.
- **`remux_keep_cut`**, or `Remuxer::create(.., keep_cut=true)`, copies up to the last whole packet and finishes the file as ever. `Remuxed.cut` and `CopyProgress.cut` then say that something is missing. Chapters behind that place are left out. Of joined clips each goes as far as it can, and the next one follows.
- **Only what is needed counts**: a clip that ends before that place is copied without an error, and so is the sound alone when only pictures are missing.
- **`Transcoder`** first encodes everything that is whole, of the other inputs too. Then `step` gives `INPUT_CUT`, again and again, and `message()` says which clip it is. `close` leaves nothing; `stop` keeps it, and `CopyProgress.cut` is `true` then. **`transcode`** fails and leaves no file.

To keep what can still be encoded:

```pion
let t = ffmpeg::Transcoder::open([ffmpeg::clip("broken.mp4")], [ffmpeg::output("kept.mp4")])?
while match t.step() {
  Err(ffmpeg::FfmpegError::Other(ffmpeg::INPUT_CUT)) => t.stop().is_ok() // the steps from here on finish the file
  p => !p?.done
} {}
t.close()?
```

| Format | When it is known |
| --- | --- |
| MP4, MOV with the index at the beginning (`index_first`), Matroska and WebM that say how long they are | Always |
| MP4 and MOV in fragments | When it breaks off within the data of a fragment. Between two fragments, or within the description of the next one, it looks like a whole file; in the latter case FFmpeg 9.1 may not open it at all (`InvalidData`) |
| AVI, FLV | When it breaks off within a packet |
| Raw pictures and samples (`raw_video`, `raw_audio`) | When it breaks off within a picture or sample |
| MPEG-TS, Matroska written as it was recorded (no length in it), MP3, AAC, FLAC, Ogg, WAV | Never: it looks like a shorter film that is whole |

An MP4 or MOV with its index at the end, which is the usual place, cannot be opened at all once that is lost, and `keep_cut` cannot help. For recordings that must outlive a crash, write Matroska, or MP4 in fragments (`movflags=+frag_keyframe`).

With an address (`Remuxer::open_url`) there is no `keep_cut`: a film that is broken off on the server fails the `step` like a connection that breaks ([below](#copying-what-an-address-gives-remuxeropen_url)), and `stop` keeps what came. It is read forward only, so there Matroska is one that nobody can tell.

### Copying what an address gives (`Remuxer::open_url`)

- **One input**, asked once and read as it comes: no joining, no `Clip` and no `Track`. It goes to a file or into an `Outlet` (`CopyTo`). What holds for `Reader::open_url` holds here: whose addresses to trust, `network`, the errors.
- **Start**: a stream that is under way starts with the first keyframe that comes, at time 0; pictures before it are left out, and sound that came more than 2 s before it. What a server gives from its beginning keeps that. `starts` is empty.
- **End**: a camera has none. `Remuxer::stop` ends the copy from any thread, also while a `step` waits for the other side; the steps after it write the rest, and the last is `done`. Stopped before the first picture was copied (of sound alone: before any), `step` fails with `COPY_EMPTY`. `close` in place of `stop` removes the file.
- **A connection that breaks**, or brings nothing for `timeout_ms`, fails the `step`, and no later one goes on. What was copied until then is not lost: call `stop`, then `step` until `done`. So a recording is lost only by `close`, or when the process ends: MP4 has its index at the end, while a Matroska or MPEG-TS file plays as far as it goes, but lies there as `.part`.
- **The end or a break?** A server that says how long the film is ends it with `done`. With HTTP that does not say so, with SRT and with an RTMP sender nobody can tell the two apart, so it is an error there: `stop` keeps the film.
- **Chapters** of a film that a server gives are copied. Of a copy that was stopped early, MP4 and MOV get those that were reached; Matroska has them all, since it writes them first.
- **`dispositions`, `attachments`, `bsf`, `options` and `metadata`** work as for files. A timecode stays as the server says it, also where the copy starts later than the film: the output begins before that keyframe is known.

### Changing packets while copying (`bsf`)

FFmpeg's bitstream filters, as its `-bsf` option takes them: they change the packets, and nothing is decoded or encoded. `remux` and `Remuxer::create` take a list of which streams of the new file, and their filters.

```pion
// A file that says the wrong colours (here: it is HDR10), without its SEI messages
let hdr = "h264_metadata=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9"
ffmpeg::remux("right.mp4", [ffmpeg::clip("in.mp4")], bsf=[("v", hdr + ",filter_units=remove_types=6")])?

// The bare H.264 of a file, and an MPEG-TS
ffmpeg::remux("out.h264", [ffmpeg::clip("in.mp4")], streams=ffmpeg::Streams::Video, bsf=[("v", "h264_mp4toannexb")])?
ffmpeg::remux("out.ts", [ffmpeg::clip("in.mp4")])? // what a container needs happens by itself, as ever
```

- **Which streams**: `""` is all, `v`, `a` and `s` those of a kind, `a:1` the second one of sound, `2` the third stream, counted in the new file. Where several fit a stream, the last one counts. One that fits none is an error (`BSF_STREAM`). Covers are never filtered and do not count.
- **The filters**: `name=option=value:option=value,name`, with FFmpeg's quotes and backslashes, at most 16 for a stream. `has_bsf` says whether the linked FFmpeg has one.
- **Clips that are joined**: one chain runs through the whole stream, from the first clip to the last. So `N` of `setts` counts on, and its times are in the ticks of the first clip. Whether clips fit together is asked before the filters: they cannot make two fit that differ.
- **Times**: the clips are cut and laid one behind the other first, and the filters get those times, rounded to what the container can hold (Matroska: milliseconds). They may move or drop packets, but one without a time, one shown before it is decoded, and one set back by more than a second is an error (`BSF_FAILED`), and so is a stream of which nothing is left. A packet without data goes past the filters, which would take it for the end; with one that changes times or waits for more packets (`setts`, `dts2pts`, `pcm_rechunk`, the merging ones) it is an error.
- **What the container says** changes along with the stream, since players believe an MP4's own words first. The `*_metadata` filters for video take along: primaries, transfer, matrix and range of the colours, the shape of a pixel (`sample_aspect_ratio`, for MPEG-2 `display_aspect_ratio`), and for H.264 and HEVC the size of the picture after `crop_*`. Every other option (level, profile, frame rate, ...) changes the stream alone.
- **Errors** are `Other` with `BSF_REFUSED`, `BSF_MISSING`, `BSF_OPTION`, `BSF_STREAM` or `BSF_FAILED`, and `message()` names the filter, option or stream. All but the last come before there is a file, and none leaves one.

Which filters there are. The source of each was read in FFmpeg 5.1 to 9.1: none opens a file or a connection, loads code, looks for a codec by its name or needs a device. Any other name is `BSF_REFUSED`.

| Filters | What they do, and what their options can be |
| --- | --- |
| `apv_metadata`, `av1_metadata`, `h264_metadata`, `hevc_metadata`, `lcevc_metadata`, `mpeg2_metadata`, `opus_metadata`, `prores_metadata`, `vp9_metadata`, `vvc_metadata` | Write into the headers. Numbers; `sei_user_data` is text for the stream itself |
| `aac_adtstoasc`, `h264_mp4toannexb`, `hevc_mp4toannexb`, `vvc_mp4toannexb`, `dump_extra`, `remove_extra`, `extract_extradata`, `av1_frame_merge`, `av1_frame_split`, `evc_frame_merge`, `vp9_superframe`, `vp9_superframe_split`, `vvc_frame_merge`, ... | The same data packed another way: start codes or lengths, headers in the packets or beside them. Numbers and flags |
| `filter_units`, `h264_redundant_pps`, `chomp`, `dca_core`, `eac3_core`, `truehd_core`, `vp9_raw_reorder`, `mpeg4_unpack_bframes`, `pgs_frame_merge`, `dovi_rpu`, ... | Leave parts out, or put them in order. Numbers |
| `mjpeg2jpeg`, `mjpegadump`, `imxdump`, `mov2textsub`, `text2movsub`, `media100_to_mjpegb`, `ahx_to_mp2`, `mp3decomp`, ... | From one form of a codec into another. The container is asked about the new one: with `mov2textsub`, subtitles of an MP4 go into Matroska |
| `setts`, `dts2pts` | Times. Arithmetic only |
| `noise`, `null`, `showinfo`, `trace_headers`, `dv_error_marker` | Damage on purpose, do nothing, or write to FFmpeg's log |
| Not allowed: `lcevc_merge`, which takes two streams; `eia608_to_smpte436m` and `smpte436m_to_eia608`, one side of which is a data stream | |

Compared with the `ffmpeg` command (7.1.6, both with the same libraries): 31 commands with `-c copy -bsf`, among H.264, HEVC, VP9, AV1, MPEG-2 and AAC, in MP4, Matroska, WebM, IVF, MPEG-TS and bare streams. The packets are the same byte for byte, and so are their times but for 1 ms in some sound from MPEG-TS to Matroska. On purpose, five things are not:

| | `ffmpeg` | Here |
| --- | --- | --- |
| A filter that fails on a packet | Goes on, and leaves a file without those packets; the exit code can be 0 | `BSF_FAILED`, and no file |
| Filters for a stream that is not there | Left out without a word | `BSF_STREAM` |
| Colours, shape and size in the container | Colours and size follow in some versions and for some filters, the shape of a pixel does not | As the stream says |
| `h264_metadata` or another filter that gives start codes, from MP4 or Matroska into MPEG-TS or a bare stream, without `h264_mp4toannexb` before it | A file without the codec headers, unless the packets had them: nothing plays it | `h264_mp4toannexb` (`hevc_`, `vvc_`) comes first by itself |
| `mov2textsub`, `text2movsub` | Take any stream and leave the codec's name as it was: the file says MP4 subtitles and holds plain text | Take subtitles of that format only, and the file says what it holds |

MPEG-TS packs sound another way than the command does by default, with or without filters: one packet of sound in each PES packet, as with its `-muxdelay 0`. The sound is the same.

### Marks, attachments and timecode (`dispositions`, `attachments`)

```pion
// The second sound is a commentary, the first subtitles are on by themselves, the fonts they need go in
let font = ffmpeg::attachment("Noto Sans.ttf", bytes) // its MIME type is told by the name; otherwise mime="..."
ffmpeg::remux("film.mkv", [ffmpeg::clip("in.mkv")], dispositions=[("a:1", "comment"), ("s", "0"), ("s:0", "default+forced")], attachments=[font])?

// What a file has
for s in ffmpeg::probe("film.mkv")?.streams {
  io_println(world, "\{s.index}: \{s.dispositions.to_array().join(", ")}")
}
for a in ffmpeg::attachments(ffmpeg::Source::File("film.mkv"))? {
  let data = ffmpeg::read_attachment(ffmpeg::Source::File("film.mkv"), a.index)? // never write to a path made of a.name
}
```

**Codec tags** (`codec_tags`, as FFmpeg's `-tag` / `-vtag` / `-atag` / `-stag`) set the four-character tag written in the container for matching streams (`[("v", "hvc1")]`, `[("v:0", "XVID")]`, `[("a", "mp4a")]`, or `"0"` for the container's default), across `Writer`, `Transcoder` (encoded or `"copy"`) and `Remuxer`. A tag the container does not accept for that codec fails with `COPY_CONTAINER` before the output file is created; `StreamInfo.codec_tag` reads it back.

**Dispositions** are FFmpeg's word for how a file marks a stream, and are written as for its option `-disposition`: names joined by `+`; `+dub` adds one to those of the input and `-dub` takes it away; `0` is none. Which streams is said as for `bsf`, by their place in the new file (`v`, `a:1`, `s`, `2`, or `""` for all); the last rule that fits counts. Without a rule a stream keeps its own, as far as the container has a place for them. Asked for by name, one that the container does not keep is `DISPOSITION_FORMAT`, where the `ffmpeg` command drops it without a word:

| Container | Keeps |
| --- | --- |
| Matroska | `default`, `forced`, `dub`, `original`, `comment`, `hearing_impaired`, `visual_impaired`; for subtitles `descriptions` too |
| WebM | `default`, `forced`; for subtitles `captions`, `descriptions` and `metadata` too |
| MP4 | `default`, `forced`, `dub`, `comment`, `hearing_impaired`, `visual_impaired`, `captions`, `descriptions` |
| MOV, M4A, 3GP | `default` |
| MPEG-TS | For sound: `hearing_impaired`, `visual_impaired`, `clean_effects` |
| NUT | `default`, `dub`, `original`, `comment`, `lyrics`, `karaoke` |
| All others | None |

- MP4 and MOV always have a default: where no stream of a kind is marked, FFmpeg marks the first. In MP4 `hearing_impaired` and `captions` are one mark, as are `visual_impaired` and `descriptions`, so both come back. FFmpeg 5.1 writes `descriptions` for WebVTT in Matroska, but does not read it there, so a copy made with 5.1 loses it.
- Only one of these at a time, and asking for a second is `DISPOSITION_FORMAT`: `dub` and `original` in Matroska (FFmpeg writes neither when a stream has both); the three of MPEG-TS; `captions`, `descriptions` and `metadata` in WebM.
- `attached_pic`, `timed_thumbnails` and `still_image` say what a stream is and cannot be given (`DISPOSITION_NAME`). A cover goes in with `Metadata.cover`.
- `tee`, `hls` and `segment` keep none by this table, whatever their pieces are: rules that take away work, others are `DISPOSITION_FORMAT`.

**Attachments** are files inside a Matroska file, fonts as a rule; other containers hold none (`ATTACHMENT_REFUSED`).

- From Matroska into Matroska they go along, those of every clip and track, as long as `streams` is `Streams::All`. The same file, by name and every byte, goes in once; of two with the same name and other bytes both stay, one behind the other, and which one a player takes is its own affair. `Streams::Only` takes those of the first clip whose numbers it lists, `Video` and `Audio` none.
- New ones go in behind those. `mime` may be left out where the name ends with `.ttf`, `.ttc`, `.otf` or `.otc`; with any other it is needed.
- At most 256 MiB and 1000 of them in a file; beyond that nothing is written, and `ATTACHMENT_LIMIT` names the one that was too much.
- **The name comes from the file and may be anything**, `../../.bashrc` too: never write to a path made of it. `read_attachment` gives at most `max_bytes`, 64 MiB unless said otherwise. Pictures come back as covers, not as attachments: that is how FFmpeg reads them.

**Timecode**: a clip that begins later than its file gets the timecode of the picture that the new file begins with. That is the keyframe the clip really starts at, or with `hide_before_start` the moment asked for. It stays what it was in the file: a track of its own in MOV and MP4, a tag in Matroska. Numbers left out at 29.97 and 59.94 pictures a second (drop frame, `;` before the last two digits) are counted as SMPTE does, and after 23:59:59 comes 00:00:00. Joined clips have that of the first. In Matroska it goes with the other tags where `metadata=Some(..)` takes their place. What is no timecode stays as it is, and so does the one that some MPEG-2 and H.264 have within their pictures.

Compared with the `ffmpeg` command (7.1.6, the same libraries; 12 values of `-disposition` on sound and subtitles in five containers, attachments copied and added, timecode): 54 files say the same of every stream, with the same packets and attachments. Two were refused here, `original` in MP4 and `forced` in MOV, where the command leaves the mark out and says nothing. Cut at 1.5 s, a file with timecode 10:00:00:00 keeps that with the command, though its first picture is the one of 10:00:01:11; here it says 10:00:01:11.

### Saying what an input is (`input`, `raw_video`, `raw_audio`)

What the `ffmpeg` command takes before `-i`: the format of data that does not say itself what it is, and options of FFmpeg's demuxers by FFmpeg's names. It goes into `ReadOptions`, `Clip` and `Track` as `input`.

```pion
// Pictures and samples without any header
let yuv = ffmpeg::raw_video("yuv420p", 1920, 1080, 30000, fps_den=1001)
let film = ffmpeg::Reader::open("camera.yuv", ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), input: Some(yuv) })?
let pcm = ffmpeg::raw_audio("s16le", 48000, 2) // more than two channels: layout="5.1"

// Both into one file, as they are
ffmpeg::remux("both.mkv", [ffmpeg::Clip::{ ..ffmpeg::clip("camera.yuv"), input: Some(yuv) }], tracks=[ffmpeg::Track::{ ..ffmpeg::track("mic.pcm"), input: Some(pcm) }])?

// Options of a format, whose name may be left out where the file says it
let deaf = ffmpeg::input("", [("ignore_editlist", "1"), ("probesize", "10000000")])

// Numbered pictures: shot0001.png, shot0002.png, ...
let shots = ffmpeg::input("image2", [("framerate", "25"), ("start_number", "1")])
let row = ffmpeg::Reader::open("shot%04d.png", ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), input: Some(shots) })?
```

- **Without a header** (`rawvideo` and the bare PCM formats) size, pixel format and frame rate, or sample rate and channels, have to be given: FFmpeg would take 25 pictures a second or 44,100 Hz without a word, here it is `INPUT_OPTION`. Rows are read without a gap between them. What is wrong but fits the length cannot be found: such data has nothing to compare it with.
- **Data that is not whole** is an error, `INPUT_CUT`, where FFmpeg makes a short packet of the rest: of a file, bytes or a `Feed`, whose length is known, when it is opened; of `Parts` or a pipe only at the end, behind all pictures and samples that are whole. A copy with `keep_cut` takes it all the same, up to the last whole one.
- **Every option is checked before anything is opened**: one that no format has, that this format does not have, that is there twice or cannot have that value is `INPUT_OPTION`; a format this FFmpeg does not have, or that cannot read from this source, `INPUT_FORMAT`. All are `Other`, and `message()` names the option.
- **Numbered pictures** go from the first number, which has to be within `start_number` and the four behind it (`start_number_range`), up to the next one that is missing: a gap in the row is its end. A picture that is there when the row is counted and gone when its turn comes is an error. No `glob`, and no times by the date of the files (`ts_from_file`).
- **With `open_url` of `Reader`, `Remuxer` and `Transcoder`** each option has one place: what is about the data goes into `input`, what is about the connection into `network(options=..)`, which are the options of the protocol, those of RTSP, and how a playlist is fetched (`http_persistent`, `allowed_extensions`). In the wrong place it is an error that names the right one, and what is refused below is refused there too. The formats `rtsp`, `rtp` and `sdp` come from the address, never from `input`.
- `keyframes`, `keyframe_before` and `read_subtitles` take no `input`.

What is refused (`INPUT_REFUSED`; `message()` says why and what to do instead). The options of every demuxer in FFmpeg 5.1 to 9.1 were read in its source; one that is new, or that a build added, is refused until somebody has looked at it.

| | |
| --- | --- |
| Open other files, or say which may be opened: `enable_drefs`, `use_absolute_path`, `safe`, `sub_name`, `assetmaps`, `seg_format_options`, `allowed_extensions`, `extension_picky`, ... | Put the files where the format looks for them |
| Connect, or say how: `rtsp_transport`, `rtsp_flags`, `http_persistent`, `user_agent`, `timeout`, `listen_timeout`, `cert_file`, ... and the formats `rtsp`, `rtp`, `sdp` | `Reader::open_url`, `Remuxer::open_url`, `Transcoder::open_url` |
| What the package decides: `protocol_whitelist`, `format_whitelist`, `codec_whitelist`, `avioflags`, `seek2any` | |
| Devices, `lavfi`, `dvdvideo`, `vapoursynth` and others that open their input themselves | |

Compared with the `ffmpeg` command (7.1.6, both with the same libraries): 45 commands with `-c copy`, with eight pixel formats, ten of PCM, 5.1, numbered PNG and JPEG, and options of MP4, Matroska, MPEG-TS, HLS and concat lists. In 42 the packets and their times are the same byte for byte. In the other three they differ by the rules of `remux`, not by the input: two begin with pictures shown before the first keyframe, which are left out here, and in one the first packet of AAC says that it is shorter. Two kinds are refused here that the command writes: `mulaw` and `alaw`, and PNG, in Matroska (`COPY_CONTAINER`).

### Files in pieces (HLS, DASH, `segment`, `image2`)

`Writer::open` writes them with the options that FFmpeg's muxers have. [`examples/pieces`](examples/pieces) does each of these, and makes a film of numbered pictures:

```pion
let hls = ffmpeg::WriterConfig::{
  ..ffmpeg::writer_config(),
  format: "hls",
  options: [("hls_time", "6"), ("hls_playlist_type", "vod"), ("hls_segment_filename", "out/film%03d.ts")],
  video: Some(ffmpeg::VideoConfig::{ ..ffmpeg::video_config(1920, 1080, 25), options: [("g", "150")] }), // a keyframe for each piece
  audio: [ffmpeg::audio_config(48000, 2)],
}
let w = ffmpeg::Writer::open("out/film.m3u8", hls)?
```

- The folder has to be there. A piece can only begin with a keyframe, so give the encoder their distance — or set `keyframes: Keyframes::Every(6_000_000L)`. If `Every` and `hls_time` / `seg_duration` do not divide evenly, FFmpeg's muxer still waits for the next keyframe at or after the segment duration: the muxer sets the minimum length and `Every` decides where cuts can land.
- **Every piece counts**: one that could not be opened, written or closed (a full disk, say) is an error of the next `write_*` or of `finish`. So is one that is whole but could not be renamed (`hls_flags=temp_file` and others write `<name>.tmp` first), at the latest in `finish`: a playlist gets another chance with each piece. FFmpeg's `hls` and `dash` themselves go on without a word; with their option `ignore_io_errors` that is so here too. Pieces that are there already stay.
- In pieces of MPEG-TS, use H.264, HEVC or MPEG-2. `mpeg4` needs `hls_segment_type=fmp4`: FFmpeg leaves its headers out of the `.ts` files, and nothing plays them.
- Reading a playlist, FFmpeg goes on behind a piece that is missing, with a line in its log; only when none can be opened is it an error. And its `dash` reader finds the pieces of a relative path only when that has no folder in it: give the whole path.

### Subtitles that are pictures (`SubtitleReader`)

Those of Blu-rays (PGS), DVDs and DVB broadcasts are small pictures with times and places, no text. This reads them one at a time and puts them into a film for players that cannot show them:

```pion
let s = ffmpeg::SubtitleReader::open(ffmpeg::Source::File("film.mkv"))? // or a .sup, or the .idx of a DVD
let f = ffmpeg::Filter::open(
  "[in][sub]overlay=eof_action=pass:format=gbrp",
  [ffmpeg::video_input(1920, 1080, 24), ffmpeg::video_input(1920, 1080, 24, label="sub")],
)?
// Whenever `f.receive()` says `Needs(1)`:
match s.next()? {
  Some(sub) => {
    let _ = f.send_subtitle(sub, input=1)?
  }
  None => f.end(input=1)?
}
```

[`examples/burn`](examples/burn/src/main.pion) is the whole program, with sound, HDR and subtitles of another size than the film: `pionc run examples/burn -- in.mkv film.sup out.mp4`.

- **What comes**: `next` gives what is on from `start_us` to `end_us`, with one or more rectangles at once. `rgba` has rows of exactly `width * 4` bytes, and colours that are not multiplied with alpha. `end_us` is `None` only for a last one that nothing ends. DVB broadcasts name a time after which one goes at the latest; FFmpeg's own encoder writes 30 s.
- **Places** belong to a picture of `width` by `height`, which the subtitles name, not always the size of the video. Those that name none (some DVDs) get that of the video in the same file; without one it is `Other(NO_CANVAS)`.
- **Which ones**: without `stream`, the default one of those that are pictures, or else the first of them. Is there only text, it is `Other(NO_BITMAPS)`, and `NoStream` when there are no subtitles at all.
- **Times** are by the same clock as the pictures that a `Reader` gives of that file. In a file with nothing but subtitles they are as written there, so that a `.sup` or `.idx` fits the film it was made for.
- **`seek`** makes `next` begin with the subtitle that is on at that time, with its real start. For that it reads from 10 seconds before, and as long as nothing there says what is on, from twice as far back each time, down to the beginning.
- **Damage** is an error (`InvalidData`), also where FFmpeg only logs it and goes on. The next `next` goes on behind it. It comes before the subtitle that was on by then, which waits for its end and still comes.
- **HDR**: with `transfer` (that of the film, from `StreamInfo`) the colours are converted from BT.709 to BT.2020 and to PQ or HLG, with white at 203 cd/m² as BT.2408 has it. Read the film with `Hdr::Keep` and `Rgba16`, and let `overlay` work in `format=yuv444p10`: outside the subtitles the film then stays the same to 1 of 1024 steps. FFmpeg knows that format there from 6.1 on. Before, `yuv422p10` is the best it has, which changes hard edges between colours by up to 9 of 1024 all over the picture.
- **`eof_action=pass`** ends the film with its last picture. Without it `overlay` repeats that picture once more where a subtitle ends or begins later than the film.
- **Same as `ffmpeg`**: `ffmpeg -filter_complex overlay` (7.1) gives the same pictures to 1 of 255 steps at the same times, but for three things. It leaves out a subtitle that starts at 0 s in the first picture, it can keep one that ends at the very time of a picture for that picture, and without `eof_action=pass` it adds a picture at the end.
- **Cost**: other streams are passed over without decoding. Opening a Matroska file of 1 GB (400 s) took 12 ms at most and reading all its 134 subtitles 0.8 to 1.0 s, on a busy 8-core x86_64 Linux machine with the file in memory: the file is read once from end to end.
- **Limits**: no text comes out of them, that needs a program for character recognition. FFmpeg does not cut PGS pictures where the disc asks for that (rare), so they show whole. A DVB stream that carries several services in one gives them all together, as with `ffmpeg`. An `.idx` needs its `.sub` beside it, so it opens as `File` only. `send_subtitle` leaves out what lies outside the picture; `ffmpeg` leaves out that whole rectangle.

### Changing a filter while it runs (`Filter::command`)

A slider for the brightness, a clock in the corner, music that gets quieter under a voice: `command` gives an option of a filter another value without a new graph.

```pion
let f = ffmpeg::Filter::open(
  "eq=brightness=0,drawtext=fontfile=\{ffmpeg::filter_path(font)}:text=0\\:00:x=20:y=20",
  [ffmpeg::video_input(1280, 720, 30)],
  files=[font],
)?
// Whenever `f.receive()` says `Needs(_)`, so that it holds from the next picture on:
f.command("eq", "brightness", "0.2")?
f.command("drawtext", "text", "0:01")? // not escaped
```

- **From when on**: it holds for every frame that the filter takes after the call. `receive` gives all that is there before it says `Needs`, so a change made then begins with the next frame sent. Filters that collect frames, and `threads`, move that by what they hold.
- **Which filter**: its name, if the graph has only one of them. Otherwise name it in the graph, `volume@music=0.5`, and say `"music"` or `"volume@music"`. None or several of that name is `Other(COMMAND_TARGET)`.
- **A value** is what the graph would say, without its escapes. One that cannot be is `Other(COMMAND_VALUE)`, and the filter goes on with the one it had. An option the filter does not have is `BadFilterOption`.
- **On and off**: `f.command("negate", "enable", "0")`, for all filters that FFmpeg gives `enable` (it skips them then).
- **Only what is listed here**, else `FilterRefused`. FFmpeg would take more, but with 5.1 to 9.1 some of it ends the process or reads past the end of memory. The size of a picture cannot change, since nobody tells the filters behind; send the frames through a new `Filter` for that.
- **`drawtext`**: `x`, `y`, `fontsize` and the other numbers have to be plain numbers here, no expressions such as `w/2`, and within limits: `fontsize` 1 to 1000, `borderw` 0 to 100, `alpha` 0 to 1, `x` and `y` up to ±16384, the shadow and `line_spacing` up to ±1000. FFmpeg before 9.1 loses a few hundred bytes with some of the changes, before 6.1 with each: for a text that changes many times a second for hours, `%{pts}` and the like are better.
- **`atempo`** goes no higher than 2, and one that started higher stays as it is.
- **`streamselect`, `astreamselect`**: only between inputs of the same size and format.
- **`curves`**: the points of a colour, not `preset` or a file.
- **`gblur`**: while `sigma` and `sigmaV` are the same, a change of `sigma` changes both, even if the graph gave both. Set `sigmaV` again after it to keep another one.
- **`crop`**: with `exact=1` in formats with half the columns of colour and two bytes or more per colour (`nv12`, `yuv420p10`), changing `x` to an odd number or an expression that varies per picture is `Other(COMMAND_VALUE)` unless the graph already opened with one.

<details>
<summary>What can be changed</summary>

| Sound | Options |
|---|---|
| `acompressor`, `sidechaincompress` | `level_in`, `threshold`, `ratio`, `attack`, `release`, `makeup`, `knee`, `mix` |
| `acrusher` | `level_in`, `level_out`, `bits`, `mix` |
| `aexciter` | `level_in`, `level_out`, `amount`, `drive`, `blend` |
| `afftdn` | `noise_reduction`, `noise_floor` |
| `agate`, `sidechaingate` | `level_in`, `range`, `ratio`, `makeup` |
| `alimiter` | `level_in`, `level_out`, `limit` |
| `allpass`, `bandpass`, `bandreject`, `highpass`, `lowpass` | `frequency`, `width`, `mix` |
| `amix` | `weights` |
| `asubboost` | `dry`, `wet`, `boost`, `decay`, `feedback`, `cutoff`, `slope` |
| `atempo` | `tempo` |
| `bass`, `equalizer`, `highshelf`, `lowshelf`, `tiltshelf`, `treble` | `frequency`, `width`, `gain`, `mix` |
| `crossfeed` | `strength`, `range`, `slope`, `level_in`, `level_out` |
| `crystalizer` | `i` |
| `dialoguenhance` | `original`, `enhance`, `voice` |
| `extrastereo` | `m` |
| `stereotools` | `level_in`, `level_out`, `balance_in`, `balance_out`, `slev`, `sbal`, `mlev`, `mpan`, `base` |
| `stereowiden` | `feedback`, `crossfeed`, `drymix` |
| `virtualbass` | `strength` |
| `volume` | `volume` |

| Pictures | Options |
|---|---|
| `backgroundkey` | `threshold`, `similarity`, `blend` |
| `blend` | `all_opacity`, `c0_opacity`, `c1_opacity`, `c2_opacity`, `c3_opacity` |
| `cas` | `strength` |
| `chromahold`, `chromakey`, `colorhold`, `colorkey` | `color`, `similarity`, `blend` |
| `chromashift` | `cbh`, `cbv`, `crh`, `crv` |
| `colorbalance` | `rs`, `gs`, `bs`, `rm`, `gm`, `bm`, `rh`, `gh`, `bh` |
| `colorchannelmixer` | `rr`, `rg`, `rb`, `ra`, `gr`, `gg`, `gb`, `ga`, `br`, `bg`, `bb`, `ba`, `ar`, `ag`, `ab`, `aa` |
| `colorcontrast` | `rc`, `gm`, `by`, `rcw`, `gmw`, `byw`, `pl` |
| `colorize` | `hue`, `saturation`, `lightness`, `mix` |
| `colorlevels` | `rimin`, `gimin`, `bimin`, `aimin`, `rimax`, `gimax`, `bimax`, `aimax`, `romin`, `gomin`, `bomin`, `aomin`, `romax`, `gomax`, `bomax`, `aomax` |
| `colortemperature` | `temperature`, `mix`, `pl` |
| `crop`, `overlay` | `x`, `y` |
| `curves` | `master`, `red`, `green`, `blue` |
| `despill` | `mix`, `expand`, `red`, `green`, `blue`, `brightness` |
| `drawbox`, `drawgrid` | `x`, `y`, `width`, `height`, `color`, `thickness` |
| `drawtext` | `text`, `x`, `y`, `alpha`, `fontsize`, `fontcolor`, `boxcolor`, `box`, `bordercolor`, `borderw`, `shadowcolor`, `shadowx`, `shadowy`, `line_spacing` |
| `eq` | `contrast`, `brightness`, `saturation`, `gamma`, `gamma_r`, `gamma_g`, `gamma_b`, `gamma_weight` |
| `exposure` | `exposure`, `black` |
| `gblur` | `sigma`, `sigmaV` |
| `hsvhold`, `hsvkey` | `hue`, `sat`, `val`, `similarity`, `blend` |
| `hue` | `h`, `s`, `H`, `b` |
| `huesaturation` | `hue`, `saturation`, `intensity`, `strength` |
| `lagfun` | `decay` |
| `lenscorrection` | `cx`, `cy`, `k1`, `k2` |
| `lumakey` | `threshold`, `tolerance`, `softness` |
| `monochrome` | `cb`, `cr`, `size`, `high` |
| `negate` | `negate_alpha` |
| `pixelize` | `width`, `height` |
| `rgbashift` | `rh`, `rv`, `gh`, `gv`, `bh`, `bv`, `ah`, `av` |
| `rotate` | `angle` |
| `scroll` | `horizontal`, `vertical` |
| `shear` | `shx`, `shy` |
| `streamselect`, `astreamselect` | `map` |
| `vibrance` | `intensity`, `rbal`, `gbal`, `bbal`, `rlum`, `glum`, `blum` |

Another name of the same option, such as `f` for `frequency`, goes as well. Which filters there are, and which of these options, depends on the FFmpeg that is linked.

</details>

### Closed captions (`read_captions`)

North American television, and films made for it, keep subtitles within the data of the pictures (CEA-608, inside the packets of H.264, HEVC or MPEG-2), where no list of streams shows them. This reads them (`cues`, from the channel `channel`) as the same cues that `read_subtitles` gives, so that they can be written into any file of subtitles:

```pion
let found = ffmpeg::read_captions(ffmpeg::Source::File("show.ts"))? // the channel that says something first
let missing = found.damaged // look at this first: some of them may be missing
ffmpeg::write_subtitles("show.srt", found.cues)?
let spanish = ffmpeg::read_captions(ffmpeg::Source::File("show.ts"), channel=Some(3))? // CC3
```

- **Channels**: `channel` is 1 to 4, for CC1 to CC4. Most films have CC1 alone; a second language is often in CC3. Without it, it is the one that says something first. What the others say, text services and data about the programme are left out.
- **When there are none**: `Other(NO_CAPTIONS)`, also when only the channel asked for has none. The list is never empty. `Other(CAPTIONS_708)` when there is nothing but the newer form, CEA-708, which FFmpeg cannot read. Most films that have it carry the older one as well, and that is read.
- **Times** are by the same clock as the pictures that a `Reader` gives of that file. The `ffmpeg` command counts from the first picture it can show, so with a recording that begins in the middle all its times are earlier by the same bit. One that is still on at the end, or where the clock of a recording is set back, ends with the last picture there.
- **Damage** is left out, and reading goes on behind it. Only where nothing at all could be read and something was damaged is it `InvalidData`. Look at `damaged` first: it is true where something was left out, or where the file breaks off before its end. The second cannot always be told: FFmpeg says nothing of it for Matroska and MPEG-TS, and for MP4 not where the cut is right between two pictures. Nor does anybody see it when bytes of the pictures are wrong but the packets around them are in order.
- **Which stream**: without `stream`, a track of nothing but captions (`c608`, as QuickTime has it), or the best video when there is none, or it is empty. Scenarist files (`.scc`) are such a track too. `read_subtitles` does not read them. Of a track with both fields FFmpeg 6.1 gives those of the second as if they were of the first.
- **Same as `ffmpeg`**: a film with one channel gives the same texts as `ffmpeg -f lavfi -i "movie=show.ts[out+subcc]" -map 0:s out.srt` (7.1), at the same times to 1 ms, but for the start above and one that is still on at the end: there the command guesses how long, and leaves out lines that rolled up. With several channels in a field the command mixes them into one text.
- **Cost**: pictures of H.264 and HEVC are not decoded. A film of 1 GB (400 s, 1080p) took 0.5 to 1.1 s as MP4 and 3.5 s as MPEG-TS, on a busy 8-core x86_64 Linux machine with the file in memory. Other codecs, raw streams (`.h264`) and AVI are decoded, which takes as long as that does.
- **Limits**: it is one call, which cannot be cancelled, and reads the file to its end. Places and colours stay only as far as FFmpeg puts them into `styled`.

### Output while it is made (`Outlet`, `Writer::open_outlet`)

For a page that plays the film while it is still being encoded, or any connection the program has itself. One thread writes, another one takes the pieces and sends them:

```pion
let outlet = ffmpeg::Outlet::new()?
// The encoder's thread, with `write_video`, `write_audio` and `finish` as for a file:
let w = ffmpeg::Writer::open_outlet(outlet, ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), format: "mp4", video, audio })?
// The other one:
match outlet.next()? {
  Piece(p) => send(p.data)
  Nothing => () // only with `timeout_ms`
  End => () // the film is whole
}
```

[`examples/live`](examples/live/src/main.pion) is the whole program: an encoder on its own thread, and `aio` that sends each piece to the browser (`pionc run examples/live -- film.mov`).

- **Formats**: `mpegts`, `flv`, `mp4`, `mov`, `matroska`, `webm`; others are `BadArg`, and so are options that go back in the file (`index_first`, `global_sidx`, `hybrid_fragmented`, `add_keyframe_index`, `cues_to_front`, `reserve_index_space`). MP4 and MOV come in fragments, one for each keyframe, or each second where there are no pictures. So nothing comes before the second keyframe: set the encoder's `g` to a second of pictures or less. `movflags`, `frag_duration` and `frag_size` cut elsewhere.
- **Who comes late** gets all `Header` pieces, then everything from any `Start` on. MPEG-TS has no `Header`, since its tables come again before each `Start`. In Matroska and WebM the pictures from the last keyframe on have no `Start` of their own, and with an FFmpeg before 6.1 nothing there has one (it forgets to say so): take MP4 or MPEG-TS. The times stay those of the film, so for such a viewer it does not begin at 0.
- **Memory**: a call of the writer that finds `max_bytes` (16 MiB unless given) or more waiting waits until less is there. So at most that and what one call makes ever waits; give long sound in pieces. When nobody took anything for `timeout_ms` (30 s unless given) the writer fails with `Other(OUTLET_FULL)`. Neither can be 0 or less: `BadArg`. A program that must not wait, as with a live picture, asks `waiting` and leaves pictures out.
- **One thread for both** works as well: after each call of the writer take with `next(timeout_ms=Some(0L))` until `Nothing`. It then never waits, whatever `max_bytes` is.
- **With `aio`**: encode in `io.blocking`, since a writer waits in C, where `aio` cannot let another task go on. In a task it would hold up the others of its thread, the one that takes from it among them: for 20 to 40 ms each time where `Auto` took `Fibers` (Linux and macOS), until `timeout_ms` is over with `Backend::Fibers` and `cores=1`.
- **The end**: `finish` says that everything is in the outlet, not that it was taken. Only `End` means a whole film. A writer that failed, was closed before `finish` or could not even be opened ends the outlet with `Other(OUTLET_BROKEN)`, behind the pieces that were made. Hand that on to the viewer, as the example does by leaving out the last chunk of HTTP.
- **Either side may leave** at any time: `Outlet::close` ends the wait of the writer, and that of a `next` on another thread (`Other(OUTLET_CLOSED)` for both; calls of `next` after it are `BadHandle`). `Writer::close` ends that of `next` as well (`Other(OUTLET_BROKEN)`). An outlet takes one writer, once.
- In MP4 with AAC the first picture is shown some 20 ms longer, by which the sound begins earlier. In a copy whose sound begins later than the pictures, or the other way round, the first packet of the later one lies at time 0, and all after it where they belong. `movflags=+delay_moov` avoids both, and the header then comes with the first fragment.
- A cover goes into Matroska only: in fragments of MP4 FFmpeg would leave it out without a word, so it is `Other(COPY_CONTAINER)`. With subtitles all of it comes about a second later, and in MP4 with AC-3, E-AC-3 or TrueHD beside them nothing before the first cue.
- Tags, `dispositions` and `attachments` go in as into a file; attachments are part of the `Header`, so everybody who comes gets them.
- **Copies too**: `Remuxer::create_outlet` for files, `Remuxer::open_url` with `CopyTo::Outlet` for an address. All of the above holds for them, with `step` as the call that waits and is refused, and `close` before `done` as what breaks the outlet. `Outlet::close` also ends a `step` that waits for the server, at once and with `Other(OUTLET_CLOSED)`: a viewer who leaves keeps no thread until `timeout_ms`. A copy cannot choose where keyframes lie, so a fragment of MP4 is as long as the film has it; `options=[("movflags", "+frag_every_frame")]` gives each picture at once.
- Not in the browser.

### Pictures that stay in the video hardware's memory (`surfaces`)

**Always `close` a `Surface`.** It is not freed by itself: one of 3840 x 2160 that is forgotten keeps 25 MB of video memory (12 MB with 8 bits a colour) until the program ends. `Reader::surfaces_held` says how many are not closed yet.

For a player, or any program that gives decoded pictures to a layer of the system or to the graphics card: they are neither copied nor converted to RGBA.

```pion
let options = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), hardware: ffmpeg::Hardware::Auto, upright: true, surfaces: 4 }
let r = ffmpeg::Reader::open("film.mov", options)?
while let Some(decoded) = r.read_decoded()? {
  match decoded {
    Surface(s) => {
      // A native function of the program's own, which gives the `CVPixelBufferRef` to a layer
      s.with_pixel_buffer(fn(picture) { unsafe { show(picture.ptr(), s.rotation, s.mirrored) } })?
      s.close()?
    }
    Frame(Video(f)) => send(f.rgba) // Ready to be shown
    Frame(Audio(f)) => send(f.pcm)
  }
}
r.close()?
```

- **Where**: on macOS and iOS, through VideoToolbox. It compiles for iOS but has not been tried on a device. Pictures of other systems, those that FFmpeg decodes itself, and those of films whose stream cuts something off at the left or the top come as a `Frame`, in RGBA, as from `read_frame`. This can change in the middle of a film, for one when the hardware fails, so a program has to be ready for both. Which of them comes only `read_decoded` says, not `Reader::uses_hardware`: HEVC in a virtual machine on a Mac comes as a `Surface` too, though Apple's software decodes it.
- **How it lies**: a surface is the picture as it is stored, and phones store it lying down. To show it, mirror it left to right if `mirrored`, then turn it clockwise by `rotation`, to the size `shown_width` x `shown_height`, which also makes its pixels square. A layer or a shader does all that at next to no cost. `upright` and `hdr` are only about RGBA: with `upright` a `Frame` is ready to be shown, and only a surface is left to turn.
- **Colours** are said on the object itself, where the system looks for them (`kCVImageBufferTransferFunctionKey` and the like, and for HDR how bright the film gets), also when only the container says them. Of HEVC the latter needs FFmpeg 8.1 or later, such as the one that comes along. When nobody says them it is BT.709, with the matrix that RGBA is made with.
- **Room**: at most `surfaces` pictures are held at once, and that is at most 64. Each counts from `read_decoded` to its `close`, whoever still uses it. With all of them held `read_decoded` is `Other(SURFACES_HELD)`, never RGBA instead: close one and call again, and nothing is lost. The sound behind that picture waits as well, so take one or two more than you show and keep ready.
- **A still**: `Surface::rgba()` gives this very picture as `read_frame` would have, with `upright` and `hdr`: while the film is paused, or where it cannot be shown as it is.
- **Threads**: any thread may use a surface or close it. Its reader may read on, `seek` or be closed meanwhile; the picture stays as it is.
- **The object** (`PixelBuffer::ptr`, a `CVPixelBufferRef`) is lent for one call of `with_pixel_buffer`, and is null afterwards. Native code that needs it for longer retains it (`CVPixelBufferRetain`), as a `CALayer` does with its `contents`. The picture then stays as it is until that is released, also after `close`, but no longer counts as held. Never write into it: the decoder may still need it.
- `width`, `height` and `Rgba16` are about RGBA alone and are `BadArg` with `surfaces`, and so are `surfaces` without `Hardware::Auto`. `read_frame` gives RGBA on such a reader too.
- Not in the browser.

## Packets and frames

`PacketReader` and `FrameReader` stream per-packet and per-frame metadata one item at a time in constant memory (without copying RGBA or PCM buffers), for files of any length. `StreamInfo` also carries `profile` (empty when unset), `level` (`None` when unset, never `-99`), and `color_primaries` / `color_transfer` / `color_space` / `color_range` (empty when unspecified); `MediaInfo.programs` lists MPEG-TS programs and their streams.

```pion
let pr = ffmpeg::PacketReader::open(ffmpeg::Source::File("in.mp4"), stream=Some(0), start_us=Some(1000000L), end_us=Some(5000000L))?
while true {
  match pr.next()? {
    Some(pkt) => { let _ = (pkt.pts_us, pkt.dts_us, pkt.size, pkt.keyframe, pkt.discard) }
    None => break
  }
}
pr.close()?

let fr = ffmpeg::FrameReader::open(ffmpeg::Source::File("in.mp4"), stream=Some(0), start_us=Some(1000000L), end_us=Some(5000000L), threads=0)?
while true {
  match fr.next()? {
    Some(frm) => { let _ = (frm.best_effort_pts_us, frm.pict_type, frm.format, frm.light, frm.interlaced, frm.top_field_first) }
    None => break
  }
}
fr.close()?
```

- **Raw packet bytes and codec headers**: pass `data=true` to `PacketReader::open` to receive an owned copy of each packet's compressed bytes in `PacketInfo.data` and its packet side data in `PacketInfo.side_data` (both are fetched under the same handle lock as the metadata, so concurrent callers never mix fields from different packets, and the returned `Bytes` stay valid after reading further packets or calling `close`). `PacketReader::codec_data(stream)` returns the stream's codec extradata (`avcC`, `hvcC`, AAC `AudioSpecificConfig`, and so on) separately so large font attachments are not loaded into `StreamInfo`. Together they are enough to write a custom muxer or extract an Annex B H.264/HEVC elementary stream.
- **Per-frame HDR light and side data**: `FrameInfo.light` carries per-frame `Light` (`ContentLightLevel` and `MasteringDisplayMetadata`) parsed into portable values. Pass `side_data=true` to `FrameReader::open` to also receive raw `(name, bytes)` entries named by `av_frame_side_data_name` (and `av_packet_side_data_name` on packets). Byte-stream side data such as ATSC A53 closed captions (`ATSC A53 Part 4 Closed Captions`), `H.26[45] User Data Unregistered SEI message`, and `ICC profile` can be parsed directly; structured entries (such as `Mastering display metadata`, `Content light level metadata`, `Motion vectors`, `AVDynamicHDRPlus`) are raw FFmpeg C structs whose layout depends on CPU architecture and FFmpeg version—prefer `FrameInfo.light` where a typed field exists.
- **Clock and errors**: both readers expose `clock_us()` (same origin as `Reader::clock_us`, so `pts_us + clock_us()` matches `ffprobe`'s `pts_time`) and `packets_read()`. With multi-threaded decoding (`threads != 1`), `FrameReader::packets_read()` is approximate because the decoder may buffer several packets ahead of the frame that failed, and mid-stream picture corruption may be delivered with `FrameInfo.corrupt = true` rather than returning an error (check `FrameInfo.corrupt` or pass `threads=1` for strict decode errors; note that a partially damaged first H.264 frame may also be reported as `corrupt = true` even with `threads=1`, and on FFmpeg 5.1 multi-threaded decoding may omit `corrupt`). When a stream ends in a decode or truncation error, frames already decoded before the error are delivered first and the error follows.
- **Truncation detection**: truncated MP4/MOV/M4A (including `faststart` files cut inside `mdat`, with or without a time range), truncated fragmented MP4/FLV when index or container metadata reveals the cut, and truncated Matroska/WebM files with a known `Segment` size return `INPUT_CUT` (`FfmpegError::Other(INPUT_CUT)`) at EOF instead of succeeding silently. Streaming formats without an authoritative container length—MPEG-TS, MP3, ADTS AAC, FLAC, OGG, WAV, raw bitstreams, and live/piped Matroska with unknown `Segment` size—cannot be distinguished from a normal short stream by `PacketReader` alone (though WAV marks a partial final packet with `corrupt=true`, and `FrameReader` catches truncated bitstreams during decoding).
- **`start_us`**: `PacketReader` seeks to the nearest keyframe at or before `start_us` and yields packets from that keyframe on (so they can be fed straight to a decoder; when reading all streams and audio starts earlier than the first video keyframe, audio before that keyframe is skipped, matching `ffmpeg -ss`; some films, many a WMV among them, have seconds of sound there that belong to later pictures: `stream=Some(..)` gives the sound alone, with nothing missing). `FrameReader` decodes from the same keyframe (ignoring undecodable open-GOP leading frames before the first valid picture; on intra-refresh streams starting mid-file, frames before recovery completes are not available) and yields only frames at or after `start_us`, the sound among them also where the file has it up to 10 s before that keyframe, or before the other sounds where no pictures are read. Streams without timestamps (such as raw H.264) return `BadArg` when `start_us` or `end_us` is given. Unlike `ffprobe -read_intervals`, which may start mid-GOP or stop on the first packet past the end, both readers start from a decodable keyframe and check `end_us` per stream by DTS.
- **`end_us`**: tracked per stream by `dts_us >= end_us`, so B-frames whose PTS precedes `end_us` behind a higher-PTS reference frame, and tracks interleaved far apart in file order, are not cut off. Once a stream passes `end_us`, its later packets are skipped; reading stops once all streams finish, or for sparse tracks (such as subtitles, including when selected alone with `stream=Some(..)`) once another stream is 10 s past `end_us` (`INSPECT_SPARSE_SLACK_US`).
- **Undated packets and `ffprobe` differences**: an AVI does not say when a picture is shown. H.264 and HEVC packets with B-frames there have the `pts_us` that `Reader` shows their pictures at (since 0.41.2), where `ffprobe` has none. Where such H.264 is interlaced and has a chunk for each field, the two of a picture are one packet here and two for `ffprobe` (since 0.41.2). When a time range is given on a dated stream, occasional packets without PTS or DTS follow the inclusion state of the previous dated packet on the same stream. Embedded cover art (`attached_pic`) is skipped by `FrameReader`; audio frames without a container duration have their duration derived from `samples / sample_rate`. Late-appearing streams in FLV or MPEG-TS are tracked dynamically as they appear.

## Safety

- Handles are private, checked by generation and closed by draining: a call after `close`, on any thread, is `BadHandle`. Calls on one handle run one at a time; different handles run in parallel.
- A path is only ever a local file, never a URL; so is that of a writer, with everything its format opens. A file that names others (a playlist) can reach local files only, and one opened from bytes can reach nothing. FFmpeg connects in `Reader::open_url`, `Writer::open_url`, `Remuxer::open_url` and `Transcoder::open_url` alone.
- The list of `open_url` says which protocols, not whom: an address from a stranger, or a playlist behind it, can still lead to a machine in your own network. Take a `Feed` or `ffmpeg_stream` for those, as `examples/remote` and `examples/play` do. The system's look-up of a name cannot be interrupted: `timeout_ms`, `Cancel` and `close` take effect after it.
- Certificates are checked, and that they are for this server. An FFmpeg before 8.0 built with OpenSSL cannot do that, nor can any before 8.0 for `rtsps`: there `open_url` fails with `NET_UNVERIFIED`: this FFmpeg cannot check, which says nothing against the server. `options=[("tls_verify", "0")]` connects all the same, without knowing to whom. One built with mbedTLS needs `("ca_file", path)`, a file of the authorities that you trust.
- With an FFmpeg before 8.0 a DASH manifest at an address needs all of `protocols=["file", "http", "https", "tls", "tcp"]` and `("tls_verify", "0")`, else it is `NET_UNGUARDED`: those versions do not hold what it names to anything less. `ffmpeg_stream` has no such trouble.
- DASH manifests (`.mpd`) are not opened at all with an FFmpeg before 8.0 (`DASH_REFUSED`): some of those versions connect to whatever a manifest names. [`ffmpeg_stream`](../ffmpeg_stream) plays them. Versions of this package before 0.11.0 do open them, so there a file from a stranger can make the program connect to any address, those of the own network too, with FFmpeg 5.1.0 to 5.1.6, 6.0.0 to 6.0.1, 6.1.0 to 6.1.2, 7.0.0 to 7.0.2 and 7.1.0. Ubuntu 24.04 has such a one (6.1.1). The browser build is not affected.
- AviSynth scripts (`.avs`) are never opened (`SCRIPT_REFUSED`): FFmpeg would run them, and a script can load libraries. Only an FFmpeg built with AviSynth knows them, as many ready-made ones for Windows are; before 0.11.0 this package let them through.
- A filter graph reads only the files that the caller lists in `Filter::open(.., files=[..])`, and without a list none. Only known filters are allowed, whatever way they are written, and each is checked before any of its code runs; the rest is `FilterRefused`:

  | What the graph names | |
  | --- | --- |
  | `lut3d`, `lut1d`, `subtitles`, `ass`, `movie`, `amovie`, `arnndn`; `fontfile` and `textfile` of `drawtext`, `psfile` of `curves` and `selectivecolor`, and the like | Listed files only. Relative paths, `.`, `..` and links are resolved before comparing, and FFmpeg gets the path of the list, made absolute, not the one of the graph. |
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
- `gblur` draws very small pictures on x86-64 right for a single step in integer formats, and refuses them (`Limit`) with more steps, floating point, or an FFmpeg build lacking `tile` or `fillborders`: from 68x8 on every picture works.
- Filters that crash or draw wrong in FFmpeg 5.1 to 9.1 beside `vflip` or `vectorscope`, behind `crop` or `untile` in floating point (`lut3d`, `haldclut`), with odd sizes in subsampled or packed colour formats (`vstack`, `hstack`, `xstack`, `framepack=lines`, `colormatrix`, `tinterlace`, `kerndeint`, `waveform` with `lowpass`), with `crop=exact=1` at an odd `x`, or with opacity of `ya8`/`ya16` (`alphaextract`, `extractplanes`) are worked around where the picture comes out right, and refused with what to write instead where the FFmpeg build lacks the helper filters.
- Where a graph cannot be worked around, it is refused and `message()` says what to write instead:

  | Filter | Refused | What works |
  | --- | --- | --- |
  | `crop` | `exact=1` at an odd or varying `x` in `nv12`/`yuv420p10` when any expression uses `hsub`/`vsub` (`BadGraph`) | `format=yuv444p` (or `yuv444p10`) before it with numbers instead of `hsub`/`vsub` |
  | `framepack` | Pictures with opacity, except with `frameseq` and `columns` (`BadGraph`) | `format=yuv420p` or `format=gbrp` before each input |
  | `kerndeint` | Fewer than 4 rows of colour (`Limit`) | At least 7 rows in `yuv420p`, or more |
  | `waveform` | `lowpass` with `display=parade` and more than one component at an odd subsampled width or height (`BadGraph`) | `scale=W:H` as `message()` names |
  | `minterpolate` | `mc_mode=aobmc` where the size is no multiple of its blocks (16), as with 1920x1080, before FFmpeg 5.1.11, 6.1.7, 7.1.6, 8.0.4, 8.1.4 and 9.0.3 (`BadGraph`) | `mc_mode=obmc`, or `me_mode=bidir` |
  | `ahistogram` | `hmode=sign` with an even width, as its own size has, unless with `ascale=lin`; `dmode=separate` with `rheight=1` or a single row (`BadGraph`) | `size=1281x720,scale=1280:720`; `rheight=0.9` |
  | `datascope` | `axis=1` in a picture without room for the numbers (`Limit`) | The size that `message()` names |
  | `avsynctest` | Smaller than 2x17, or less than one picture a second (`Limit`) | `size=2x17` and `framerate=1`, or more |
- Options of an input (`input`) stay with the data given: what opens other files, connects or takes one of these checks away is refused. They can still take time and memory (`probesize`, `loop`), so put numbers of strangers into them, never their text.
- `WriterConfig.options`, `format` and the options of encoders are the program's own: never put what strangers write there. Some name more files to write (`hls`, `segment`, `tee`).
- `Surface::with_pixel_buffer` is the only call that gives a program a pointer. This package cannot check what native code does with it: use it only within the call, or retain it, and never write to it.
- FFmpeg decodes untrusted input in this process. Keep the copy you link up to date.

## Changed behaviour

What a program written for an older version may notice, and what to do about it.

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.41.8 | Opening some high-bitrate MPEG-TS recordings repeated stream discovery with a probe budget to check the end; on the web, probing decoded H.264/HEVC frames in software and export re-planned copies from scratch | When the tracks are known, the reader first tries scanning the tail directly, and if it must reopen it can skip decoding known video tracks again; on the web, probing can avoid software frame decoding when H.264/HEVC headers suffice, and export can reuse an eligible matching copy plan | Nothing |
| 0.41.7 | An MPEG-TS file of a high bit rate had no sound, without an error, when its first sound lay more than 5 MB into the file (at 80 Mbit/s half a second), and its duration ended before the last pictures when these began more than 250 KB before the end, so that a cut up to the duration lacked them | Sound that begins within the first 64 MiB and the first 7 seconds is found, and the end within about the last second (4 to 32 MiB). With an FFmpeg of the system before 7.1 the duration may still end before the last pictures | Nothing. Whoever sets `probesize` or `duration_probesize` keeps what they set |
| 0.41.6 | After a jump back, an H.264 or HEVC AVI joined of parts showed its earlier pictures one or more pictures too late, and a seek landed on the wrong one, if a later part had been read whose pictures wait for more others than those at the beginning | A jump back gives the same pictures with the same times as reading straight through | No change needed |
| 0.41.6 | In 0.41.5, a jump back to the beginning of an AVI without text subtitles lost picture subtitles (XSUB) that a damaged index lacks. Opening an AVI with text subtitles from a server fetched up to 5 MB more for each of them. Where a text had a clock that begins later than the film, the subtitles of a text could be missing, or a picture or a piece of sound came out wrong. Raw 8-bit AVI pictures with more than one `BottomUp` marker behind their palette showed wrong colours behind a jump | The picture subtitles are there again as in 0.41.4, opening fetches only what it needs, and every picture, sound, subtitle and colour comes out right | No change needed |
| 0.41.6 | Where an MP4 or MOV edit ends among B-frames and the sound goes on for much longer, the last few pictures of a copy by `Remuxer` or `Transcoder` lay behind sound that plays seconds later (since 0.41.5): a player that reads the file as it comes had to read all of that first | They lie beside the sound of their time, except before a later clip and in what `Remuxer` writes into other containers than MP4 and MOV | No change needed |
| 0.41.6 | When a copied H.264 or HEVC stream changed picture size mid-stream on the way into an MP4 or MOV, FFmpeg kept a single `stsd` sample description (or wrote the first size into every description when `extract_extradata` added more), causing Apple's players to stop at the size change or crop and stretch the rest of the film to the first size | On FFmpeg 8.0 and later, `Remuxer` and `Transcoder` stream copy emit a new `stsd` sample description with its own width and height at each mid-stream H.264 or HEVC size change into non-fragmented MP4 and MOV (writing `pasp` 1:1 when the source has no pixel aspect ratio so FFmpeg-based players keep the right shape, and preserving the source's NAL length size), while keeping parameter sets in-band in the packets. Note: GStreamer still computes a stretched pixel aspect ratio for parts behind a size change in multi-`stsd` MP4/MOV files even with `pasp` present | No change needed |
| 0.41.5 | On an AVI whose default stream starts late or has no leading keyframe, a `Reader` opened for audio alone failed with an error when seeking to `0` or before the default stream's first packet | Seeking back to `0` or before the default stream's first packet rewinds cleanly to the earliest selected audio track's first chunk and returns the same samples as reading straight through | No change needed |
| 0.41.5 | An AVI that has subtitles as text in it (SRT or ASS in a stream of their own, as AVI-Mux GUI writes them) gave its beginning wrongly, however it was read: one chunk of a stream was lost and another came in its place. The pictures were wrong up to the next keyframe, often for seconds, or a piece of the sound or a subtitle that is a picture (XSUB) was missing, that one also behind each `seek` back to the beginning. FFmpeg's own programs do the same. In an AVI of raw pictures with up to 256 colours, all pictures were of one colour behind a `seek` before the first read, and so in each clip taken out of the middle | Everything comes as it is in the file, wherever the text lies: in `Reader`, `FrameReader`, `PacketReader`, `Remuxer`, `Transcoder` and for subtitles. The pictures have their colours behind each `seek` | No change needed. Make anew what came out of the beginning of such files |
| 0.41.5 | Where an MP4 or MOV edit ends among B-frames and a clip copied by `Remuxer` or `Transcoder` shows nothing more of that video, the hidden reference picture that the last B-frames need was shown behind them until the next clip or the end of the file | An MP4 or MOV copy with no clip behind it hides that reference picture; in other containers or before the next clip it is on for only the last tick of the clip | No change needed |
| 0.41.5 | A copy by `Remuxer` of the sound alone could go on for up to 10 s behind the end of its clip, without an error, where the times of the packets are rounded for the new file: Opus into Matroska, or the sound of an MPEG-TS file into MP4 or Matroska | The clip ends with the packet that is playing at the end asked for | No change needed |
| 0.41.4 | In a Matroska file from an encoder that looks ahead (x264, SVT-AV1), the pictures of a stream that has one a second or fewer lie up to a minute behind the sound of their time. A copy by `Remuxer` or `Transcoder` could lose such pictures, or the sound of a clip, without an error, or be refused with `InvalidData`, and with B-frames of H.264 `Transcoder` could give them wrong times. Where such a stream began a few ms before the sound, a copy from the beginning did not show its first picture, and all others came early | The file is read until each stream has given all that it has in the clip, so a short clip of such a film can take longer. The times are those of the film, and the first picture is shown from the start on | No change needed |
| 0.41.4 | Where a later edit of an MP4 or MOV shows the pictures of a clip, a copy by `Transcoder` could lose all of them without an error or refuse them with `COPY_EDITS`, and a join by `Remuxer` could be refused as well. Pictures of a later edit in the middle of a clip could be missing without an error. Where the first stream of pictures shows nothing in the clip, `Transcoder` told of a progress of 0 of 0 | These copies are made, or refused with `COPY_EDITS` where they would show what the film hides, and the progress goes by the streams that have something there. A copy by `Transcoder` that has nothing to show or to play is `COPY_EMPTY` | No change needed |
| 0.41.4 | With `hide_before_start` and `"copy"` in a `Transcoder`, the picture that was on at the start was not shown where it had begun before that, and all that follows came early by as long as it was still on: by seconds in a film of slides, of which nothing was left when no other picture came. In a join by `Remuxer` a clip that ends within a slide went on until that slide was over, without sound, and only then the next one began | That picture is shown from the start on, and everything else at its time. A slide ends with its clip where another one follows | No change needed |
| 0.41.4 | In a film with several streams of pictures a copy by `Remuxer` or `Transcoder` could lose all that one of them shows in a clip, without an error, mostly where its last keyframe lies before the clip. With `hide_before_start` such a stream began late, with its next keyframe, or not at all | With `hide_before_start` it shows from the start of the clip on: the keyframe that it needs goes along, hidden like that of the first stream, unless an edit list hides pictures behind that one. In other cuts it begins with its own first keyframe from where the first stream starts, or with one that is still on there, as in a film of slides. A stream that shows pictures in a clip but has no keyframe to begin with, the only one too, ends the copy with `COPY_NO_KEYFRAME` from `step` or `run`, and no file is left | After `COPY_NO_KEYFRAME` set `hide_before_start` (the first clip of an MP4 or MOV), start or end the clip elsewhere, leave that stream out (`Streams::Only`) or encode it |
| 0.41.3 | HEVC with start codes whose parameter sets are damaged at the beginning, as in a recording that begins badly: a copy (`Remuxer`, `copy` in `Transcoder`) into MP4, MOV, Matroska or FLV could keep FFmpeg busy for hours, and one into MP4, MOV or FLV could end well with a file that nothing plays. With the filter `extract_extradata` damaged ones that come later could keep FFmpeg busy too | The copy is refused at once with `InvalidData`, and the text says why. Damaged ones that come later are no reason to refuse it. They stay in the pictures, as with FFmpeg 7.1: FFmpeg goes on with the set before, while Apple's players leave out the pictures up to the next keyframe with a whole one. What that filter says of them is left out | No change needed. Encode such a film anew, or copy it into MPEG-TS |
| 0.41.3 | In a copy (`Remuxer`, `copy` in `Transcoder`) of HEVC with start codes, as MPEG-TS has it, into MP4 or MOV, the pictures behind a change of the stream's settings were broken or missing, as where two recordings had been joined into one file. FFmpeg 8.0 and later, such as the one that comes along, left the new parameter sets (VPS, SPS, PPS) out | They stay in the pictures, as with FFmpeg 7.1, and every picture is right. A film that has a transparent layer or a second view besides is copied as before. Apple's players may still stop at such a change: at another size of the picture, with H.264 as well, and with HEVC also at another depth of the samples, another size of the coding blocks or a higher level. With the filter `extract_extradata` on the HEVC stream each new set also gets a description of its own in the file, as before, and they go on, but show pictures of another size cut to the first one | No change needed. Copy such films again from their originals: what was left out is not in the old copies |
| 0.41.3 | In a copy (`Remuxer`, `copy` in `Transcoder`) of a film with a transparent layer (HEVC with alpha, as Apple's programs write it into MOV), the parameter sets of that layer were missing with FFmpeg 7.1 and later: in MP4 and MOV those of films with 8 bits a colour, in Matroska those of all. Of such an MP4 or MOV Apple's players show nothing, not even the pictures without the transparency. Films with 10 bits have these sets in a box of their own in MP4 and MOV (`lhvC`), which FFmpeg copies from 7.1 on, so those copies were right | With FFmpeg 8.0 and later, such as the one that comes along, they stay in the header, and the copy plays with its transparency | No change needed. Copy the films whose sets were missing again from their originals |
| 0.41.2 | `Remuxer` and `Transcoder` refused to copy H.264 or HEVC with B-frames out of an AVI (`COPY_NO_TIMES`), and `PacketReader` gave such packets without `pts_us` | Each packet says when its picture is shown, at the time that `Reader` gives it, and can be copied, cut and joined like any other. Where interlaced H.264 has a chunk for each field, the two of a picture come as one packet | No change needed. Some packets still have no `pts_us`: where the B-frames begin only behind what FFmpeg reads to open the file, and where the stream counts its pictures anew without a keyframe, up to the next one |
| 0.41.2 | In an AVI with B-frames whose sound is no longer than its pictures, the last pictures (one of MPEG-4 and MPEG-2, one or more of H.264 and HEVC) were shown behind the end that `Reader::info` gives. Who played or cut the film up to there lacked them, `seek_keyframe_after` found no keyframe among them, and a clip of `Remuxer` that begins with them was `COPY_EMPTY` | `duration_us` goes to the end of the last picture | No change needed |
| 0.41.2 | Subtitles that are pictures (XSUB) came late out of an AVI, each by as much more as there were subtitles before it, and behind a `seek` they had another time or did not come | They come at the time that they say themselves, wherever the reading begins | No change needed |
| 0.41.1 | In an AVI that holds a picture by empty chunks, what was read behind a jump could be dated too late: packets of `PacketReader`, pictures of `FrameReader` and of a second stream in `Reader`. So a cut by `Transcoder` could begin or end one picture early, and a copy by `Remuxer` or `Transcoder` could have gaps, lose step with its sound or end at another picture | All of these have the times of a read from the beginning, and a cut has the pictures that were asked for | No change needed |
| 0.41.1 | In an AVI whose H.264 or HEVC has B pictures, a jump to one of the last pictures before a keyframe gave a picture one or two later, so a cut there lacked its first pictures | `Reader`, `FrameReader` and `Transcoder` go to the keyframe that the picture needs, and give that picture | No change needed |
| 0.41.1 | In a join by `Remuxer`, a later clip was refused when an MP4 edit list hides all its pictures, as at the start of a film whose sound begins before its picture: with `COPY_EDITS` since 0.41.0, else with `JOIN_OPEN_GOP`. A clip from the middle of that sound that ends before the film's first keyframe was refused with `COPY_EMPTY`, also as the first one of an MP4 or MOV. Behind less than 50 ms of such sound the next clip began too early, on top of it | The sound of that clip is copied, and the next clip begins behind it. Without sound there is nothing to copy (`COPY_EMPTY`) | No change needed |
| 0.41.1 | In a film with two streams of pictures, the first clip of a copy by `Remuxer` into MP4 or MOV could lose all that the second stream shows, without an error (since 0.40.6): where the clip ends before the first stream shows a picture, as in a film whose sound begins before its pictures, and where the edit list of the first stream hides pictures at the beginning of the clip | In most of these clips the second stream is copied, from its own first keyframe there on. Where it has none there, and in a few others, it is still lost without an error. Where the copy would show what its own edit list hides, it is refused with `COPY_EDITS` | No change needed. After `COPY_EDITS` decode and encode that range |
| 0.41.1 | In MPEG-TS and AVI files whose MP2 frames lie across the packets, a jump could fail with `InvalidData`; in such an AVI, with MP2 or AC-3, the sound behind a jump could also begin late or with a damaged first frame | `Reader` and `FrameReader` pass over the pieces of frames, and in an AVI they start far enough before the requested time | No change needed |
| 0.41.0 | Stream-copying an MP4/MOV across an edit boundary in `Remuxer` or `Transcoder` kept up to a second of hidden priming audio packets at each joint (or failed with `InvalidData` in `Remuxer` when the jump back reached 1 s), inflating the decoded audio duration | Both `Remuxer` and `Transcoder` now drop hidden priming audio packets whose decode time does not advance past already-written audio at edit joints, so copied audio keeps the true duration of the edits | Expect the decoded audio duration of cross-edit MOV copies to match the edit list instead of adding up to 1 s per joint |
| 0.41.0 | Stream-copying an MP4/MOV with edit lists in `Remuxer` or `Transcoder` could copy and show pictures permanently hidden between edits (or in `Transcoder`, a hidden opening into a non-MP4/MOV container), clamp backward-jumping edit timestamps onto adjacent ticks, or drop a later edit's keyframe | Both `Remuxer` and `Transcoder` now refuse video stream copies that would expose permanently hidden pictures outside the output's leading MP4/MOV edit list (preserving `Remuxer`'s clip-0 non-MP4/MOV `starts < 0` opening), clamp presentation times forward across an edit boundary, or drop a later edit's keyframe, returning `FfmpegError::Other(COPY_EDITS)` (`-10046`) from `step`/`run` when the copy reaches that point (note: `Transcoder` also refuses a hidden opening into non-MP4/MOV containers, even for single-edit films; single-edit copies into MP4/MOV and clean inter-edit ranges copy as before) | Catch `FfmpegError::Other(COPY_EDITS)` and re-encode those ranges instead of stream-copying |
| 0.40.6 | After a jump in AVI, the wrong picture could appear, the sound could begin late or damaged (MP3 most often, but also AAC, AC-3 and MP2, and any sound where the pictures begin later than it), or an extra preceding group of pictures could be decoded | The reader accounts for empty video chunks and the display order of MPEG pictures, and starts every sound far enough before the cut, when several are read too, without decoding the preceding picture group | No change needed |
| 0.40.6 | Stream-copying an MP4/MOV file with edit lists into an MP4/MOV output via `Remuxer` or `Transcoder` could show permanently hidden pictures at the start of the output; `Remuxer` could also fail with `InvalidData` on a cut across several edits | The first clip of an MP4/MOV output hides such pictures behind its edit list, and the sound stays aligned, in both `Remuxer` and `Transcoder`. `Remuxer` makes most of those cuts; one where a later edit goes back in the file can still fail with `InvalidData` | No change needed |
| 0.40.6 | After a seek, a buffered HEVC picture could affect the times of the next pictures | The reader clears the old picture's timing after discarding it | No change needed |
| 0.40.6 | `keyframes` and `keyframe_before` could miss a keyframe shown before its decode time, list keyframes hidden by an MP4/MOV edit list, or return the wrong keyframe across overlapping edits | `keyframes` lists only visible keyframes in ascending order and handles negative composition offsets and repeated MOV index entries; `keyframe_before` returns the keyframe needed to decode the picture at `pos_us`, even when hidden by an edit | To know where a copy starts, use `Remuxer::starts`, not `keyframe_before` |
| 0.40.5 | Joining non-CFR video clips whose final packet has zero duration fell back to the container duration `fmt->duration` when `AVStream.duration` was unset, letting a longer subtitle track or a dropped audio track push the next clip's start past the video end (e.g. from `1182 ms` to `3000 ms`) | Non-CFR seam extension prefers the selected video stream's own `DURATION` metadata tag (`HH:MM:SS` / `HH:MM:SS.fffffffff`) over `fmt->duration`, only reads `fmt->duration` for single-stream containers (`nb_streams == 1`), and keeps extending via retained audio lanes under `Streams::All` | Nothing |
| 0.40.4 | Concatenating CFR video clips in Matroska still rounded packet timestamps twice (±1 ms jitter, e.g. frame 5 at 84 ms instead of 83 ms for 60 fps `3×4` and ±1 ms on NTSC rates), only corrected `end_us` upward (causing +6 ms drift over 90 fps `18×6` and +4 ms over `30000/1001` `28×16`), and could repeat the seam PTS when joining VFR Matroska clips whose final packet has zero duration | CFR video on coarse timebases computes each packet's timestamp from its global frame index in one rounding step (synchronizing `last_dts` and `end`), corrects `end_us` bidirectionally within two ticks and writes the exact CFR `end_us`, and non-CFR whole clips ending with zero duration advance `end_us` to the container duration or a positive frame step so seam timestamps strictly increase (without affecting B-frame reordering, audio, subtitles, or packet bytes) | Nothing |
| 0.40.3 | Concatenating CFR video clips in Matroska accumulated up to 1 ms of timestamp drift per clip (e.g. 7 ms over twelve 1-frame 60 fps clips), and remuxing Matroska `png` video streams failed with `COPY_CONTAINER` | CFR video on coarse timebases tracks exact microsecond end times across whole clips without changing VFR, audio, subtitles, or packet bytes, and Matroska accepts `png` video streams when remuxing | Nothing |
| 0.40.2 | Seeking in an MPEG program stream could fail on MP2 sound split at both ends of a packet | The reader can now start at the requested sound | No change needed |
| 0.40.2 | A seek back to the start of an MP4 with several video edits and earlier sound could skip the first pictures | The reader keeps the first video edit even if a later edit needs a keyframe dated before the first sound packet | No change needed |
| 0.40.2 | Single-threaded HEVC decoding (`threads = 1`) could return a stale pre-seek picture immediately after `Reader::seek` or `Reader::seek_keyframe_after`, and single-piece MP4/MOV files with out-of-order `mdat` chunk offsets could trigger edit-list decoder flushes and drop open-GOP frames | `flush_decoder` now drains any lingering output frame after `avcodec_flush_buffers`, and `Reader` inspects the MP4/MOV video track's `elst` box on open (`mov_has_multi_edit`) so edit-list decoder flushes only fire when the track actually has multiple non-empty edit pieces (or when edit-list inspection is unavailable) | Nothing; single-threaded HEVC seeks return the target frame cleanly, and single-piece MP4/MOV files with reordered chunks decode without spurious flushes or dropped frames |
| 0.40.2 | If an MP4 or MOV edit hides a keyframe in an open GOP, `Reader::seek` past the last picture of that edit could reach the end without returning a picture | It returns the last picture visible at the requested time | No change needed |
| 0.40.2 | Seeking in sound alone could leave a second track or the start of DTS or Matroska Vorbis late or quiet | The reader starts decoding early enough for all selected tracks, including DTS and Vorbis in Matroska and WebM | No change needed |
| 0.40.2 | When seeking before the first picture of an MP4 or MOV, a later edit could cause the reader to skip sound up to that picture | The reader keeps the sound from the requested time | No change needed |
| 0.40.2 | Seeking in sound alone could leave silence or weak sound just after the cut | The reader decodes some earlier packets for AAC, AC-3, E-AC-3, MP2, MP3 and Opus | No change needed |
| 0.40.1 | Multi-piece MP4/MOV edit lists could drop open-GOP frames (such as HEVC CRA/RASL) across edit-boundary jumps (both backward and forward with empty edits) due to stale decoder DPB state, and monotonic-timestamp multi-piece edits could still be treated as single-piece in-order indexes | `Reader` now drains and flushes the video decoder at MOV/MP4 edit-list discontinuities (backward/repeated decode time or file position, or following a piece-closing discarded keyframe), and `is_in_order` also rejects non-monotonic file positions and mid-stream hidden preroll keyframes. Note: system-installed older FFmpeg (such as `5.1.9`, `8.0.1`, or `9.0.2`) can still emit extra frames on mid-stream empty edits (`media_time == -1`) due to an upstream `libavformat/mov.c` (`mov_fix_index`) bug fixed in `7.1.6` / `8.1.4` / `9.0.3` (prebuilt native `9.0.3` and the `8.1.4` web engine are unaffected) | Nothing; multi-piece MP4/MOV edit lists decode cleanly across edit boundaries without dropped frames, and monotonic-timestamp multi-piece edits no longer take the single-piece in-order seek fast path |
| 0.40.0 | In an MP4 or MOV of several pieces that an edit list puts together, as a phone or QuickTime leaves it when a film is cut without encoding it anew, a `seek` to a place shortly before the end of a piece could go into the next one: the picture of that time never came, only the first one of the next piece | It gives the picture that is shown at that time | Nothing |
| 0.40.0 | Seeking to or before the start of a late-starting Matroska Opus track (such as a second audio track muxed by `mkvmerge` with `Cues` recorded before `CodecDelay` subtraction) skipped its first block and stripped `CodecDelay` from the following packet when reading that track alone in `Reader` or `FrameReader` | `to_beginning` now seeks via another stream's nearest keyframe index entry strictly before the track's first cue minus `CodecDelay` (`matroska_before`) with `AVSEEK_FLAG_ANY`, so the demuxer lands at or before the cluster without filtering out the track's first block | Nothing |
| 0.40.0 | A `seek` in an MP4 or MOV decoded up to two stretches between keyframes more than it needs, for some places near a keyframe: in a film that was trimmed without encoding it anew just behind each, by up to some pictures, and with open GOPs just before each | It decodes from the last keyframe on that is shown by then | Nothing; such a `seek` takes less time, in a large film by seconds |
| 0.40.0 | Since 0.39.3 a scope right behind `vectorscope` (`waveform`, `histogram`, `thistogram`, `extractplanes`, `vectorscope`) could draw another picture than before, and some graphs of several scopes no longer opened | They come out as before 0.39.3 | Nothing |
| 0.40.0 | After `Reader::seek` in an MPEG-TS or MPEG-PS of several recordings one behind the other, each later recording came without the pictures and the sound that lie before the sought time by its own clock | Every recording behind the one in which the time was found comes whole | No change to make |
| 0.40.0 | Where an input is several recordings one behind the other and one of them has no sound, `Reader::read_sound` gave the sound of the next one at once, so a player heard it with the pictures of the silent one | Silence for all of the silent recording comes first: `Silence` from `Reader::read_sound`, and from then on an `AudioFrame` of zeros where `read_frame` meets it. So each sound is heard with its own pictures | No change to make. `Reader::recording` says which recording a picture or a sound is of |
| 0.40.0 | An earlier error recorded by `bsf_says` on the same thread (for example an invalid display rotation or codec tag with `BadArg`) could remain in `strerror` and replace a newer `why_says` / FFmpeg error message that had the same status code | Recording a message in either thread-local error store (`why_says`, `WHY`, `why_is`, or `bsf_says`) clears a message of the same code in the other, and `strerror` checks `why` before `bsf_why`, so a newer error message is never shadowed by an older one | Nothing |
| 0.40.0 | Finishing a transcode (either cleanly or with a different error code) overwrote the calling thread's remembered `bsf_says` error message (`t_bsf`) with the worker thread's empty state | `Transcoder` now transfers worker-thread `t_why` / `t_bsf` messages only on failure and only clears matching-code entries on the calling thread, leaving unrelated remembered messages intact | Nothing |
| 0.40.0 | Decoders that buffer across packet boundaries (such as WMA Pro in ASF/WMV) emit their initial audio frames after open or seek without timestamps (`AV_NOPTS_VALUE`), causing readers and cuts to drop or stamp them at the wrong time (by up to several seconds after a seek) | `undated_receive` buffers initial undated audio frames up to `UNDATED_MAX` (128) and back-dates them from the first dated frame using exact sample counts before handing them out (flushing as-is on EOF or cap and bypassing `AVFMT_NOTIMESTAMPS` or capture inputs), fixing `Reader`, `FrameReader`, `Transcoder`, and the web engine together | No change to make |
| 0.40.0 | In an MPEG-PS / VOB file, an AC-3 frame whose 7-byte header was split across two PES packs got the next pack's timestamp from FFmpeg (32 ms late, duplicating the following frame), which shifted cuts starting there late and dropped up to 32 ms at cuts ending there | `read_on` peeks ahead to the next packet of the same AC-3 stream and steps the split-header frame back by one frame duration when both share the same pack offset and timestamp, fixing `Reader`, `FrameReader`, `PacketReader`, `Transcoder`, `Remuxer`, and the web engine together | No change to make |
| 0.40.0 | Bit-reservoir WMAv1/WMAv2 streams in ASF/WMV get a fixed +2-block timestamp on the first decoded superframe after open or seek (1 block late at the start, pushing whole-file playback 32–64 ms late, or 1 block early after a seek into a partial frame) | `undated_receive` holds that first superframe and back-dates it from the second superframe when contiguous (preserving real multi-second silence gaps and single-packet EOF), keeping open, seek, and cut audio aligned across `Reader`, `FrameReader`, `Transcoder`, and the web engine | No change to make |
| 0.39.3 | Many graphs with `vflip`, `vectorscope`, `gblur` on small pictures, `vstack`/`hstack`/`xstack`/`framepack=lines`/`colormatrix`/`tinterlace`/`kerndeint`/`waveform` at odd subsampled sizes, `crop=exact=1` at odd `x`, `alphaextract`/`extractplanes` on `ya8`/`ya16`, or float `lut3d`/`haldclut` behind `crop` either crashed, drew wrong, or were refused | They open and draw right by putting helper filters around them where possible; graphs that cannot be worked around (`waveform` `lowpass` multi-component `parade` at odd subsampled sizes, `kerndeint` under 4 chroma rows, `crop=exact=1` at odd `x` with `hsub`/`vsub`, or missing required helper filters including `null`/`copy`) are refused with what to write instead, and runtime commands changing `crop=exact=1`'s `x` to an odd or varying value (or using `hsub`/`vsub` after widening for an odd `x`) in `nv12`/`yuv420p10` return `Other(COMMAND_VALUE)` | Nothing, except where a graph depended on being refused before, used `hsub`/`vsub` with an odd `x` in `nv12`/`yuv420p10` `crop=exact=1`, or sent an odd `x` or `hsub`/`vsub` command there |
| 0.39.3 | `FrameReader` seeking into the middle of an Opus or FFmpeg 8.1+ audio track in Matroska or WebM applied the encoder's initial delay a second time, shortening the first returned frame (for Opus, from 960 to 648 samples) and shifting it ~7 ms late | `FrameReader` strips the encoder delay only on the stream's true first packet (`take_delay` / `inspect_delay`), matching linear reads across FFmpeg 5.1 to 9.1 | No change to make |
| 0.39.3 | `Reader::seek_keyframe_after` could pass over the next keyframe, or answer `false` although there was one. In MP4 and MOV that happened with pictures that are stored in another order than they are shown (B-frames), or where the time between decoding and showing changes in the middle of a film. In a fragmented MP4, in MPEG-TS, MPEG-PS, ASF and NUT, and in Matroska whose index leaves out some keyframes, it happened with any pictures, and nearly always in an MP4 that says where its fragments lie (`sidx`). For the very time of a keyframe it could happen in every container, since that is rounded to a microsecond. In an MP4 or MOV with an edit list it could also stop at a hidden keyframe, or pass over a visible one at a join | It goes to the first keyframe that is shown at that time or later, and answers `false` only when there is none | Nothing |
| 0.39.3 | After a seek in MPEG-PS, MPEG-TS or some old AVI files, the first read could give a decode error even with good sound | `Reader` and `FrameReader` resume at the next whole frame of MP2 or AC-3. A VOB file may start in a frame too | No change to make. `PacketReader` still gives the packets as they come |
| 0.39.2 | On a `Feed`, skipping late pictures could skip the next recording too | A picture that starts more than a second before the last one ends clears the threshold set by `Reader::set_video_skip_before` | Nothing |
| 0.39.1 | Writing WMV, WMA or ASF with `audio_preload` greater than zero could end the process | `Writer`, `Remuxer` and `Transcoder` refuse the option with `BadOption` before opening the file. `Writer` checks ASF outputs of `tee` and `segment` too | Omit `audio_preload` or set it to `0` |
| 0.39.0 | A reader had to decode all the pictures on the way to the next sound | `Reader::read_sound` keeps the packets for those pictures compressed until the program asks for pictures again | Nothing. Use the new call when one reader supplies both pictures and sound and the picture queue is full |
| 0.38.4 | In an MPEG-4 Part 2 film, a seek past the end could make `read_step` report the last picture again with an earlier time (FFmpeg 6.1 and 7.1) | `read_passed` gives that picture at the same time as when reading from the beginning | Nothing |
| 0.38.3 | In 0.38.0–0.38.2, `histogram`, `thistogram` and `vectorscope` after `showcqt,scale` measured RGB instead of YUV. After `showwaves` with or without `scale` they measured YUV instead of RGB. `extractplanes` also used the wrong colour model after `scale`. In 0.37.0 these graphs with `scale` failed to open | The scopes and `extractplanes` use YUV for `showcqt` and RGB for `showwaves`. This also corrects the pixels from `showwaves,scale,alphaextract` and, on FFmpeg 5.1.9, `showwaves,scale,waveform` | Some graphs that opened in 0.38.0–0.38.2 now fail. For `extractplanes` after `showcqt,scale` use `y`, `u` or `v`. After `showwaves,scale` use `r`, `g` or `b` |
| 0.38.2 | `slim` reported RTMP support but lacked FLV. A build with RTSP and no TLS reported support for `rtsps` | `slim` can send and receive RTMP. `has_protocol` checks for FLV with RTMP and for TLS with `rtmps` and `rtsps`. A missing part gives `NET_NO_PROTOCOL` on open | Nothing |
| 0.38.1 | Some films have their sound in the file up to seconds before the pictures of its time: many a WMV, and FLV, Matroska, MPEG-TS and NUT that were sent live or have sound and pictures in turns. There so much sound was missing behind each `seek` of `Reader`, and at the start of what `Remuxer` or `Transcoder` took out of the middle; sometimes a clip had none at all. `FrameReader` with a `start_us` lacked it in MP4, MOV and AVI too, and `PacketReader` for the sound of a WMV alone. Where several sounds were read without pictures, all but the first could lack as much in every container but MP4, MOV and AVI, and all of them once the first was over. In WMA up to 0.14 s was missing behind any `seek` | Each sound begins where the `seek` went to or the clip starts. It may lie in the file up to 10 s before the pictures, or the other sounds, of its time | Nothing. What `Transcoder` takes out of the middle of such a film is no longer the same as from `ffmpeg -ss`, which loses that sound |
| 0.38.0 | `h264_nvenc` failed for a 10-bit film and for pictures of 16 bits on a card that encodes H.264 in 8 bits only, as all but the newest do | It makes 8 bits there. `hevc_nvenc` keeps 10 | Nothing |
| 0.38.0 | `h264_nvenc`, `hevc_nvenc` and `av1_nvenc`, which took the system's FFmpeg, made about 2 Mbit/s of every size in `Writer` when no `bit_rate` was given, and in `Transcoder` a bit rate for size and frame rate | They keep to a quality and take the bits they need for that ([measured](#h264-without-x264)) | To have it as before, `bit_rate: 2000000L` |
| 0.38.0 | On Linux and Windows the FFmpeg that came along could do nothing with a card of NVIDIA; that took the system's (`prebuilt = "none"`) | It decodes, encodes and scales on one ([more](#graphics-cards-of-nvidia)). Without a card all is as before. With one, `Hardware::Auto` also decodes on it what no other device of the machine takes. The libraries beside the program are 0.2 MB larger for it; the download for Linux changes by −0.8% to +1.2%, that for Windows shrinks by 1.9% to 3.1%, since the archives are packed harder | Name `h264_nvenc` or `hevc_nvenc` to encode on it, where `has_encoder` says yes. `prebuilt = "none"` can go if it was there for this alone |
| 0.38.0 | `waveform` drew wrong colours in some graphs, as the `ffmpeg` command does: for pictures in RGB with `filter=flat`, `aflat`, `chroma`, `xflat` or `yflat` (`format=gbrp,waveform=filter=flat`), and with some versions of FFmpeg for YUV of more than 8 bits behind filters that work in RGB (`format=yuv420p10,curves=vintage,waveform`). So did `histogram`, `thistogram` and `vectorscope` behind `extractplanes` or `alphaextract` for more than 8 bits | The colours are right | Behind such a `waveform` the picture is YUV now: write `extractplanes=y` there, `g` is an error |
| 0.38.0 | In every version and with any FFmpeg, a film or picture with opacity ended the program where `waveform` drew its lines (`waveform=g=green`) or the opacity (`waveform=c=8`) and nothing behind it takes opacity, like an encoder for H.264. So did `histogram=c=15:d=overlay` and `thistogram=c=15` | They draw | Nothing |
| 0.38.0 | With FFmpeg 7.0 and later, so with the one of the package too, some graphs ended the program as they were opened. In 0.30.1 to 0.37.0 `waveform` did so behind a filter that takes almost any format (`drawbox`, `drawgrid`, `negate`, `curves`, `fade`, `colorbalance`, `oscilloscope`, `pixscope`, `datascope`) for pictures in RGB, as a `Filter` is given them: `drawbox,waveform`. In every version `thistogram` did, behind such a filter too, and `alphaextract` behind one for pictures like those of `nv12`. And right behind the input `waveform` was `BadGraph`, and with 16 bits `histogram` and `vectorscope` as well | They draw, whatever stands before them (`alphaextract` for pictures without opacity is an error, as it was elsewhere). Such a graph takes 1 to 5 ms longer to open, any other as long as before | Nothing. Who wrote `format=yuv444p` before `waveform`, as `message()` said, can leave it out: it shows red, green and blue then, not brightness and colour |
| 0.37.0 | On a Mac with the system's FFmpeg (`prebuilt = "none"`) from 6.1 to 7.0, films with HDR from `hevc_videotoolbox` had wrong red and green in MP4, MOV and Matroska, and those from `prores_videotoolbox` were read as films without HDR | The colours are right | Nothing. The mistake is in the files, so make such films again |
| 0.37.0 | With the system's FFmpeg 7.0 (`prebuilt = "none"`) the package did not compile: `AV_PKT_DATA_FRAME_CROPPING` was not known | It compiles | Nothing |
| 0.36.0 | Where the sound of a film begins before its pictures, `seek(0)`, and every `seek` to a place before the first picture, went to that picture, and the sound up to there was lost: in MP4, MOV, MPEG-TS and NUT, in WMV except with `seek(0)`, and in Matroska when the pictures begin more than about 5 s after it. In `.mpg` and `.vob` the next call mostly failed with `InvalidData` | The sound begins where the `seek` went to, as it does elsewhere in the film | Nothing |
| 0.36.0 | A listed file that is not there, or cannot be read, was refused without that reason. Of a file listed twice, under its own name and as a link, a filter got the name that stood first, and `lut3d` goes by how it ends | `message()` says that it is not there, or what the system says. The filter gets the very name that stands in its description | Nothing |
| 0.36.0 | `Transcoder::hardware()` went by the name of the encoder: with one of the system `encode` was `true`, and on a Mac often `zero_copy` too, also where software did the work. So it was with `h264_mf` on Windows, and up to 0.35.0 on a Mac with H.264 wider or taller than 4096, with all H.264 in a virtual machine, and with the option `require_sw`. `decode`, and `Reader::uses_hardware()` as well, were `true` for HEVC in a virtual machine on a Mac, which Apple's software decodes | They say who did the work, and are `false` in all these cases, and so is `zero_copy` ([more](#films-from-films-transcode-transcoder)) | Nothing. A program that chooses its way by one of them may take another one now |
| 0.35.1 | On a Mac with more than some 30 encoders open at once, those of other programs counted too, a film of H.264 could be made, without any error, that nothing plays: the chip had written its header, and Apple's software its pictures. So it was in 0.27.1 to 0.35.0, with HEVC only where `allow_sw=1` was given. And each film opened a second encoder only to see whether the chip takes it | One encoder makes both: the chip, which is asked once more when it has no room, or else Apple's software | Nothing. A film that was made in such a moment has to be made again: `Reader` gives `InvalidData` for it |
| 0.35.1 | Where a graph of `Filter` ends in YUV, as with `overlay`, `hue` and `chromakey`, FFmpeg's own `scale` made RGBA of its pictures (`Rgba8`), which took longer than all the rest of the graph | The loops do it that make the pictures of `Reader`. A small picture laid over 1080p with `overlay` takes half the processor time. In films more than 99 % of the samples are the same and the others 1 or 2 apart; the opacity is the same. Opening such a graph takes nearly twice as long: with `overlay` 1.6 ms instead of 0.9 | Nothing, unless a program compares pictures with stored ones byte for byte |
| 0.35.0 | `transcode` drew a letter of the subtitles that no font has as a box, and called it a success. With Latin fonts alone, as many a Linux has them, Chinese subtitles were nothing but boxes | What came out before is an error now: `transcode` and `measure` fail with `Other(ffmpeg::NO_FONT)`; `message()` names the letters and says what to install. `measure` does so that the first of two passes tells it, not the second one hours later. An emoji or another sign that no font has is no error, as before, nor is what a `drawtext` lacks ([fonts](#fonts-of-drawn-subtitles)) | Install a font that has them, or bring one. Who wants the film all the same takes a `Transcoder`: nothing changes there |
| 0.35.0 | Some graphs that FFmpeg gets wrong were opened, and then the program crashed or the picture was wrong: with `vstack`, `xstack`, `framepack`, `minterpolate`, `ahistogram`, `datascope` or `avsynctest`, for example `vstack` of two pictures in `yuv420p` that are 241 rows high | What opened before is an error now: such a graph is refused with `BadGraph` or `Limit`, and `message()` says what to write instead ([which](#safety)) | What `message()` says: for `vstack` and `xstack` even heights (`scale=640:-2` before each input), for `framepack` no opacity (`format=yuv420p` there), for `minterpolate` `mc_mode=obmc` |
| 0.35.0 | Every picture became RGBA on the thread that asked for it, and `threads` in `ReadOptions` was about decoding alone | Up to four threads share a large one where there are cores to spare ([more](#behaviour)), never more than `threads` says. The bytes are the same | Nothing. With `threads: 1` all is done on the thread that reads, as before |
| 0.34.0 | `Clip` had no `hardware` field and `transcode` always decoded on the CPU | Added `Clip.hardware` (`Hardware::Off` in `clip()`), `hardware` on `transcode` / `Transcoder::open_url` / `measure`, and `Transcoder::hardware()` | Programs writing `Clip::{ .. }` in full add `hardware: Hardware::Off`; callers using `clip()` or `..clip(..)` need no change |
| 0.33.0 | `files` took absolute paths only: a relative one was `BadArg`, and `message()` did not say why | Relative ones too, from the folder that the program is in when it opens the filter ([more](#safety)). Where a listed file is not there or cannot be used, `message()` names it, and where a relative path leads | Nothing |
| 0.32.0 | After `seek(0)` a Matroska film (MKV, WebM) did not sound as when it was opened. Where its sound begins before its pictures, that up to the first picture was missing: 13.5 ms with Opus, more where the pictures begin later. Of several tracks read without pictures, what the others have before the first one begins was missing. Opus read without pictures began with what its encoder had put before it (6.5 ms with libopus), and so did, with FFmpeg from 8.1 on, all sound that begins later than the pictures (21 ms with AAC). With these versions the first 12 ms of AAC were wrong as well | The sound is the same as when the film was opened, unless the pictures begin more than about 5 s after it | Nothing |
| 0.32.0 | After a `seek` straight after opening, before any of the sound had come, it began late: with Opus by what its encoder puts before the beginning (6.5 ms with libopus), and with AAC by up to 21 ms, with FFmpeg 9.0 (the one that comes along) and, out of Matroska, with 8.1 | It begins where it does after a `seek` later on. One exception: a track that begins more than about 5 s after the others has up to 21 ms too much at its beginning, namely what its encoder put before it, when that `seek` or `seek_keyframe` goes to a place before the track | Nothing |
| 0.31.0 | An MP4 with its index at the end, from a server that gives no ranges or out of a pipe: `Reader` and `Remuxer` failed with `Other(-5)` (`Input/output error`), `Transcoder` with `InvalidData`; with pictures in H.263 or MPEG-4 Part 2, `Remuxer` with `Other(-22)` and `Transcoder` with `NoStream` | `Other(INDEX_LAST)`, whose message says why and what to do ([more](#behaviour)); after it `seek`, which used to succeed, fails with the same | Nothing |
| 0.31.0 | To draw Chinese subtitles with `text` or `gpl` a program had to bring the font. On Linux the system's fonts were not looked at: without `fontsdir` nothing was drawn, and no error said so. macOS (15, 26 and 27) drew boxes. And where the subtitles named a font that this Mac lacks and Apple offers for download, the program stood still behind a window that asked for it | The system's fonts are taken on Windows, macOS and Linux. Where the one asked for is not there, cannot be drawn or lacks characters, one that has them stands in, and no window opens ([fonts](#fonts-of-drawn-subtitles)) | Nothing: `fontsdir` and `FontName` work as before |
| 0.31.0 | Without any font `subtitles` and `ass` left the lines out and called it a success, with the system's FFmpeg too | `Other(ffmpeg::NO_FONT)`, whose `message()` says what to install | Install a font, or bring one. Who wants the pictures without their text takes a `Filter` with `check_text=true` |
| 0.31.0 | A log callback that the program had set after its first call stayed while `subtitles` or `ass` drew | Whenever one of the two draws, this package's takes its place again: only libass's log says that there is no font | Nothing. Who needs all that FFmpeg logs sets theirs again once the graph is closed |
| 0.30.0 | `Input` had no `decoders` field and `input` required two arguments | Added `Input.decoders` (`-c` before `-i`) and defaults on `input()` | Programs writing `Input::{ .. }` directly switch to `input()`; callers of `input(format, options)` need no change |
| 0.30.0 | `VideoConfig` had no `rotation` / `mirrored` and `StreamInfo` had no `mirrored` | Both are fields on `VideoConfig` (for `encoder = "copy"`) and `StreamInfo.mirrored` is read back | Code that writes `VideoConfig::{ .. }` in full adds `rotation: None, mirrored: None`; code using `..video_config()` needs no change |
| 0.30.0 | `VideoConfig` had no `keyframes` field | Added `VideoConfig.keyframes` (`Keyframes::Auto` in `video_config()`) | Programs writing `VideoConfig` in full add `keyframes: Keyframes::Auto`; those using `..video_config()` need no change |
| 0.29.0 | To draw text on pictures (`subtitles`, `ass`, `drawtext`) or to encode with x264 or x265, a program had to link the system's FFmpeg or a build of its own, and the errors said so | Both come along ready made, by the line `prebuilt = "text"` or `prebuilt = "gpl"` ([which has what](#which-ffmpeg-comes-along)), and the errors say which line | Nothing. Who wrote `prebuilt = "none"` for these alone can write `"text"` now, or `"gpl"` if the program is GPL |
| 0.29.0 | On a Windows whose own `tar` cannot read xz, such as Windows Server 2022, the first build ended with an error, or stood still where some other program had put an `xz` into the `PATH` | The archives for Windows are `.tar.gz`, which every `tar` of Windows reads, and there is nothing to install. The download is 3 MB larger | Nothing |
| 0.29.0 | When only the container said with which matrix the colours of an SDR film are made, and not the stream, as can be with HEVC, pictures were made with the usual one for their height | They are made with the container's; for HEVC that takes FFmpeg 8.1 or later, such as the one that comes along. Colours change a little where the two differ, as for BT.709 below 720 lines | Nothing |
| 0.28.0 | H.264 and HEVC whose stream cuts something off at the left or the top came wrong. VideoToolbox gave the right size but the wrong part: what was to be cut off was there, and as much was missing at the right or the bottom. From VAAPI, Direct3D 11 and CUDA all of it was still there, and from FFmpeg's own decoder up to 62 pixels at the left | The part that the stream says, in the size that `info` says | Nothing |
| 0.27.1 | On a Mac, pictures wider or taller than 4096 (a screen recorded in 5K) did not become H.264, nor did any in a virtual machine; the error says `Cannot create compression session` | Apple's software encodes them, [by a bit rate and more slowly](#h264-without-x264) | Nothing. Who would rather have the error writes `options: [("allow_sw", "0")]` |
| 0.27.1 | Pictures of a size that the encoder of H.264 does not take (on Linux more pixels than 4096x2304, on Windows larger than 8192x4320, and tiny ones) were `Other(..)`, which did not say what to do | It is `BadArg` and says [how large they may be, and the ways out](#h264-without-x264) | A program that looks for `Other(..)` looks for `BadArg` |
| 0.27.0 | A program linked the system's FFmpeg, which had to be installed | On Linux (x86-64, arm64), macOS and Windows it gets one that comes along, LGPL and without x264: H.264 comes from another encoder, so the same line makes [another file](#h264-without-x264); `libx264`, `libx265`, SRT, `subtitles`, `drawtext` and, on Linux, `https` are missing. The first build downloads it (9 to 12 MB, so it needs the network), and `pionc build` puts six libraries (28 to 37 MB, `slim` 11 to 15) and `licenses/ffmpeg/` beside the program; a file of the same name there that it did not write stops it with `E_PREBUILT_FETCH` | Nothing, if that is fine, but ship the libraries [with the program](#installing-and-licence). For the system's FFmpeg as before, or one of your own, add `[link.dep.ffmpeg]` with `prebuilt = "none"` to the program's `pion.toml` ([how](#the-systems-ffmpeg)) |
| 0.27.0 | A program for iOS, Android, Alpine or another processor brought its own FFmpeg with `cc_flags` alone | `pionc` stops with `E_PREBUILT_SELECT` | The same `prebuilt = "none"` |
| 0.27.0 | A program with `ffmpeg` and `ffmpeg_devices` on Linux or Windows linked without more | It does not link, and the linker's message names `prebuilt_none` | `ffmpeg_devices` 0.3.0 or later, which has this check, and the same `prebuilt = "none"` |
| 0.27.0 | `h264_mf` and `hevc_mf` without `bit_rate` made about 1 Mbit/s, whatever the size of the picture | `h264_mf` keeps to a quality and takes the bits it needs for that ([measured](#h264-without-x264)); `hevc_mf` gets a bit rate for size and frame rate | To have it as before, `bit_rate: 1000000L` |
| 0.27.0 | `libopenh264`, the system's too, without `bit_rate`, `g` and `profile` made about 2 Mbit/s of every size, one keyframe for a film without cuts, and Baseline | It gets a bit rate for size and frame rate with `qmin=24`, a keyframe at least every 250 pictures, and High ([measured](#h264-without-x264)) | To have it as before, `bit_rate: 2000000L` and the options `profile=constrained_baseline` and `g` with a large number |
| 0.27.0 | `h264_videotoolbox` and `hevc_videotoolbox` without `bit_rate` made 200 kbit/s in `Writer`, and in `Transcoder` a bit rate for size and frame rate, too low for films with much movement | On Macs with Apple's processor both keep to a quality ([measured](#h264-without-x264)); on other Macs and on iOS they get a bit rate for size and frame rate | To choose yourself, `bit_rate` |
| 0.26.0 | `Transcoder` and `transcode` made a shorter film of an MP4, MOV, Matroska, AVI or FLV file that breaks off and called it a success | `INPUT_CUT` once all of it is encoded ([which files](#files-that-break-off-input_cut-keep_cut)); `transcode` leaves no file | To keep what is there: `stop` after that error, then `step` until `done` |
| 0.26.0 | A grey film (`gray`, `gray10le`, `ya8`, ...) marked as of limited range came as if it were of full range: black was 16 and white 235 | Black is 0 and white 255, as players show it; the `ffmpeg` command leaves the numbers as they are | A program that stretched them itself has to stop that |
| 0.26.0 | Of the grey films that `Writer` made, those in HEVC and AV1 counted as of limited range, though their numbers are of full range, and those in H.264 came back as YUV of limited range: players showed them with too much contrast | They say that they are of full range | Nothing for new ones. An older one is put right by a copy with the [bitstream filter](#changing-packets-while-copying-bsf) `hevc_metadata=video_full_range_flag=1`, `h264_metadata=video_full_range_flag=1` or `av1_metadata=color_range=pc` |
| 0.26.0 | Pictures in `xyz12` (digital cinema) of 720 lines or more came with wrong colours, green by up to 12 %, and were written with wrong ones; with `Rgba16` all of them were up to 0.4 % too bright, scaled ones up to 12 % off | Each colour is within one step of 8 bits, as with the `ffmpeg` command | Nothing |
| 0.26.0 | Raw video declared as `xyzp12` (CIE XYZ in three planes, new in FFmpeg 9.1) was read as if it were YUV: wrong colours, and no error. Only 0.25.0 did that | `Other(-38)`, and `message()` names the format, which FFmpeg itself cannot convert | Another pixel format for the raw video. What 0.25.0 made of it is wrong |
| 0.26.0 | Pictures of HDR as SDR with 8 bits a colour (`Rgba8`) were made by swscale first, and then pixel by pixel | They are made from the video's own numbers, nearer to the formulas, in a fifth to a third of the time | Nothing, unless a program compares pictures with stored ones byte for byte |
| 0.26.0 | Pictures in NV16 with FFmpeg 5.1, and in NV20 with any before 8.0, could not be read: `Other(-38)`, "Function not implemented" | They come at every size and depth, as with a newer FFmpeg | Nothing |
| 0.26.0 | For a pixel format that the FFmpeg in use cannot convert, `message()` of that `Other(-38)` said "Function not implemented" | It names the format and the version of FFmpeg, and what to do | Nothing |
| 0.25.0 | Pictures of 8 bits a colour (`Rgba8`) from the usual YUV formats were made by swscale: single pixels were far off where neighbours differ sharply, and 10-bit pictures of the full range were 0.35 of a step too dark on average | Each colour is within one step of the exact value at the size of the video, and a `Reader` that gives RGBA takes far less processor time: 9.9 ms a picture instead of 27.2 (Linux, x86-64), 4.3 instead of 10.9 (Apple M5 Pro), decoding included, for H.264 of 1920 x 1080. In 4K (8 bits, no HDR to convert) a picture takes at most 6 % more than with the `ffmpeg` command, on six Linux machines | Nothing, unless a program compares pictures with stored ones byte for byte: most films differ by one step in a few pixels |
| 0.25.0 | FFmpeg printed its errors to the program's stderr, for a file that breaks off hundreds of lines | It prints nothing by itself, and `message()` has the reason ([more](#behaviour)) | Nothing. `set_log_level(ffmpeg::LogLevel::Error)` for the old way |
| 0.25.0 | Only `check_text` and connections replaced a log callback that the program had set | The first call that opens something does | Set yours after that call |
| 0.25.0 | With FFmpeg 9.1, a Matroska film (MKV, WebM) sounded from about -21 ms on after `seek(0)`: what the sound's encoder had put before the beginning | It begins at 0 as when it was opened | Nothing |
| 0.24.0 | `Reader` ended with `None` where an MP4, MOV, Matroska, AVI or FLV file breaks off, sometimes behind a damaged picture | It ends with `Err(Other(INPUT_CUT))`, behind everything that is whole ([which files](#files-that-break-off-input_cut-keep_cut)) | To take it for the end as before, treat that error like `None` |
| 0.24.0 | `picture_at` gave `None` behind the place where such a file breaks off | `Err(Other(INPUT_CUT))` | The same |
| 0.24.0 | `remux` and `Remuxer` made a shorter film of such a file and called it a success, with half a packet at its end | They fail with `INPUT_CUT` and write nothing | To keep what is there: `remux_keep_cut`, or `Remuxer::create(.., keep_cut=true)`, which also say that something is missing |
| 0.24.0 | `Remuxer::open_url` ended with `done` where an MP4, MOV, AVI or FLV file on the server is itself broken off | `step` fails with `INPUT_CUT` | `stop`, then `step` until `done`, keeps what came, as after a connection that breaks |
| 0.21.1 | An indexed constant-rate video with a few uneven frame intervals (such as at splice seams) could report a multiple of its true frame rate (60, 120 or 240 fps instead of 30) | When `av_guess_frame_rate` exceeds `avg_frame_rate` by more than 25% on a stream with a full packet index and at least 90% of intervals lie within ±10% of the median, `Reader::info` and frame durations report the inverse mean of those intervals (genuine variable-rate clips and unindexed streams stay unchanged) | Nothing |
| 0.20.0 | `Remuxer` left out pictures without a word where the clock of an MPEG-TS file was set back by less than a second, to before the clip began, between two keyframes: all of them up to the next keyframe | They are all there. Files whose clock only goes forward are copied as before | Nothing |
| 0.19.0 | Copying from Matroska into Matroska left the attached files (fonts) out | They go along with `Streams::All`, so the new file is larger by them, and has more streams | Nothing. Without them: `Streams::Only` with the streams wanted |
| 0.19.0 | A clip that begins later than its file kept the timecode of the file's beginning | It has the timecode of its own first picture | Nothing, unless a program moved it on itself |
| 0.16.0 | `Writer` marked H.265 in MP4 and MOV, and in the MP4 pieces of HLS, DASH and segments, as `hev1`, which iPhones and QuickTime refuse to play | It is `hvc1`, as from `Remuxer` before. Only an encoder that does not put its parameter sets in the header (VPS, SPS, PPS) still gives `hev1`. Parameter sets that change on the way in a copied stream (MPEG-TS) stay in its pictures, also under `hvc1` | Nothing. `ffmpeg -i old.mp4 -c copy -tag:v hvc1 new.mp4` mends files made before |
| 0.15.0 | A `Writer` of `hls`, `dash`, `segment` or `image2` that could not write one of its pieces, on a full disk for one, often said nothing: `finish` succeeded and the piece was missing or cut | That error comes from the next `write_*` or from `finish` | Nothing, or the option `ignore_io_errors=1` of `hls` and `dash` to go on without the piece |
| 0.15.0 | `network(options=..)` of `Reader::open_url` took options of the demuxer too (`probesize`, `analyzeduration`, `fflags`, `max_delay`), `enable_drefs`, `safe` and the like among them | `Other(INPUT_OPTION)`, or `Other(INPUT_REFUSED)` for those that no input may have, before anything is asked | Give the first to `ReadOptions.input`: `ffmpeg::input("", [("probesize", "100000")])` |
| 0.15.0 | `segment` had no usual encoder: `NoCodec` without a name | The usual ones of the pieces' own format | Nothing |
| 0.14.0 | A writer to a local file could reach the network through its format: `tee` with an address among its outputs, `hls_segment_filename` | `Other(NET_NOT_ALLOWED)` | `Writer::open_url` with `network(protocols=["file", ..])` |
| 0.14.0 | The formats `fifo`, `rtsp` and `sap` of a writer to a local file, and `use_fifo` or `fifo_options` of `tee`: FFmpeg opens their outputs in a way that nobody can check | `BadArg` | `Writer::open_url` for RTSP. An output of `tee` that is slow holds the others up; give it a writer of its own on another thread |
| 0.14.0 | `tee` with FFmpeg before 8.1 went on without an output that failed, and nobody was told (7.1.6 is repaired) | The writer fails with `Other(OUTPUT_FAILED)`, with every FFmpeg | Write `onfail=ignore` among the options of an output that may fail |
| 0.11.0 | A DASH manifest was opened with any FFmpeg, and some before 8.0 connected to what it names | With FFmpeg before 8.0 it is `Other(DASH_REFUSED)`, from a file, bytes or a feed; from 8.0 on nothing changes | Play it with `ffmpeg_stream` |
| 0.11.0 | An AviSynth script was run, where FFmpeg was built with AviSynth | `Other(SCRIPT_REFUSED)` | Run the script with AviSynth's own tools, and open the video they write |
| 0.7.2 | A file of a variable rate with an encoder of NVIDIA (`h264_nvenc`, `hevc_nvenc`) failed with `Other(-22)` before FFmpeg 7.1 | It works; those versions then encode without B-frames, whose times they get wrong | Nothing |
| 0.7.2 | When a card of NVIDIA failed while a picture came back from it, that picture could be garbage: FFmpeg before 9 does not tell | FFmpeg's own decoder gives that picture too, as after every other failure | Nothing |
| 0.7.2 | A film with an odd width or height came from a card of NVIDIA one column or line larger than `Reader::info` says, and with an odd height in slightly wrong colours | It has the size of the film. One with an odd height goes to FFmpeg's own decoder | Nothing |
| 0.7.1 | `open_memory` of `f4v` and `psp` with the option `movflags=+faststart` failed in `finish_bytes`, as `mp4` did before 0.6.0 | `BadArg` from `open_memory` | Leave the option out, or write to a file |
| 0.7.0 | With `upright`, a picture whose pixels are narrower than high was made narrower | It gets higher, so no line of it is lost. Where that is more than the limit it gets narrower, as before | Take the size from `Reader::info` or the picture, and round it to even numbers for an encoder |
| 0.6.0 | `video: false` with a negative `video_stream`: the number was ignored | `BadArg` | Leave `video_stream` at `None` |
| 0.6.0 | A second pass (`measured`) without an `encoder` used the container's usual one | `BadArg` | Name the encoder, the same as for `Writer::measure` |
| 0.6.0 | `Filter::send` took sound whose `samples` did not fit the length of `pcm`, and went by the length | `BadArg` | Give the real number per channel, or 0 for as many as `pcm` holds |
| 0.6.0 | `open_memory` with the option `movflags=+faststart` failed in `finish_bytes` | `BadArg` from `open_memory` | Leave the option out, or write to a file |
| 0.6.0 | With `Pixels::Rgba16`, white was 65472 from 10-bit grey and from 10-bit RGB that is scaled; an alpha between 0 and full was up to 0.2 % off | White is 65535, the alpha is right | Nothing, unless a program compares exact numbers or made up for it itself. `Rgba8` is as before |
| 0.6.0 | With `upright`, a picture whose wide pixels would make it larger than the limit kept its stored size, so its shape was wrong | It keeps its width and gets lower | Take the size from `Reader::info` or the picture, not from a constant |
| 0.6.0 | `\h` in `Cue.styled` was written as these two characters into SubRip, WebVTT and MP4 | A space that does not break (U+00A0) | Nothing; a program that replaced it itself need not any more |
| 0.5.0 | HDR pictures came with their colours as stored | They come as SDR | `hdr: ffmpeg::Hdr::Keep` for the old way |

## Installing and licence

You do not need to install FFmpeg on Linux, macOS or Windows. The first time you run `pionc build`, it downloads FFmpeg 9.0.3 from this repository's releases and checks the SHA-256 against the one in this package. It puts six libraries beside your program and their licences in `licenses/ffmpeg/`. Ship them together.

Pion 0.2.0 and later unpack `.tar.xz` files without an external `xz` command. With an older Pion on a minimal Debian or Ubuntu image, run `apt install xz-utils` first.

On Windows, a program built with Pion 0.2.1 or later and the default MinGW settings no longer needs a separate `libwinpthread-1.dll`. Older builds may need it if you used MinGW GCC before 16 with POSIX threads. Run `pionc diag deps app.exe` to check. If it lists that DLL, ship the matching DLL beside the program or rebuild with Pion 0.2.1 or later.

### Which FFmpeg comes along

You choose, by a line in the `pion.toml` of your program:

```toml
[link.dep.ffmpeg]
prebuilt = "text"
```

| The line | What licence your program may have | What is in it | For whom |
| --- | --- | --- | --- |
| no line | Any, closed ones too (this FFmpeg is LGPL 2.1 or later) | FFmpeg's own decoders and filters, all but the filters that are GPL. Encoders for H.264 ([not x264](#h264-without-x264)), H.265 (macOS, Windows and, on Linux, NVIDIA or VAAPI), AV1, VP8, VP9, Opus, MP3, AAC and more. It cannot draw text on pictures | Most programs |
| `prebuilt = "text"` | Any, closed ones too (this one is LGPL 3) | The same, and the filters `subtitles`, `ass` and `drawtext` | Programs that put subtitles, titles or a written watermark on the pictures |
| `prebuilt = "gpl"` | **Only the GPL: a program that you ship with it has to be GPL itself, with its source open.** One that runs on your own machines only, and is handed to nobody, is not concerned | The same as `text`, and x264, x265 and the filters of FFmpeg that are GPL, such as `eq`, `boxblur`, `hqdn3d`, `delogo` and `cropdetect` | Programs that are GPL anyway, and services on servers of your own |
| `prebuilt = "slim"` | Any, closed ones too (LGPL 2.1 or later, like the first) | What common films need ([the list](bundled/README.md#what-is-in-it)), including FLV and RTMP. No RTSP, text on pictures or software AV1 encoder. On Linux and Windows it has `av1_nvenc` for cards that can encode AV1 | Programs that have to be small |
| `prebuilt = "none"` | That of [the system's FFmpeg](#the-systems-ffmpeg), which is GPL on Debian and with Homebrew | What the system's maker put in | Programs that open `https` addresses on Linux, use SRT, or record with `ffmpeg_devices` on Linux or Windows |

In MB, what is downloaded and what then lies beside your program, licences included:

| System | no line | `text` | `gpl` | `slim` |
| --- | ---: | ---: | ---: | ---: |
| Linux x86-64 | 11.7, 34 | 12.5, 37 | 14.5, 52 | 4.9, 16 |
| Linux arm64 | 10.1, 27 | 10.9, 30 | 13.0, 38 | 4.2, 12 |
| macOS arm64 | 9.4, 28 | 10.1, 30 | 11.6, 38 | 3.5, 11 |
| macOS x86-64 | 12.1, 37 | 13.0, 39 | 14.8, 53 | 4.6, 15 |
| Windows x86-64 | 14.3, 34 | 15.4, 37 | 18.4, 52 | 6.0, 15 |

### When the download does not come through

`pionc` goes on where a download broke off, by itself and then with the next build. Where GitHub is hard to reach, as it often is from mainland China, a proxy helps most: `pionc` uses the one in `https_proxy`, and so does `git`, with which `pionc add` gets this package. For FFmpeg alone a mirror will do, which stands in place of the `https://` of the address:

```sh
export PION_PREBUILT_MIRROR=https://gh-proxy.com/
```

On 26 December 2026 GitHub answered 35 of 46 requests from there, and this mirror 45. It is not ours and may go away, but it cannot pass off another file: the SHA-256 is compared all the same. In PowerShell the line is `$env:PION_PREBUILT_MIRROR = "https://gh-proxy.com/"`.

Where neither helps, bring the archive of your system from [the release](https://github.com/AFK-surf/pion-native/releases/tag/ffmpeg-bundled-9.0.3-9) there some other way, and put it into a folder under its whole address. The one with `-full` in its name is what you get without a line, `-full-text` is `text`, `-full-gpl` is `gpl` and `-slim` is `slim`. With `/srv/mirror` as that folder:

```sh
mkdir -p /srv/mirror/github.com/AFK-surf/pion-native/releases/download/ffmpeg-bundled-9.0.3-9
cp ffmpeg-linux-x86_64-full.tar.xz /srv/mirror/github.com/AFK-surf/pion-native/releases/download/ffmpeg-bundled-9.0.3-9/
export PION_PREBUILT_MIRROR=file:///srv/mirror/
```

Resuming downloads and using `PION_PREBUILT_MIRROR` require Pion 0.2.0 or later.

### The system's FFmpeg

For `https` on Linux, SRT, or any part that none of the above has, link the FFmpeg of the system, 5.1 or later. The errors say so where one of these is missing. Add this to your program's `pion.toml`:

```toml
[link.dep.ffmpeg]
prebuilt = "none"
```

and install it, here and wherever the program runs:

| System | Install |
| --- | --- |
| Linux | `apt install libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`, `apk add ffmpeg-dev` |
| macOS | `brew install ffmpeg` |
| Windows | `pacman -S mingw-w64-ucrt-x86_64-ffmpeg` in MSYS2, with the UCRT64 GCC that Pion links with; its `ucrt64/bin` on `PATH` to run |

Two pixel formats need a later one where FFmpeg itself has to convert them, so in a `Filter` or a `Transcoder` that scales or changes the format: NV16 needs 6.0, NV20 needs 8.0. `Reader` gives their pictures with 5.1 too.

A program that also uses [`ffmpeg_devices`](../ffmpeg_devices/README.md) on Linux or Windows needs these two lines as well: recording takes the system's FFmpeg, and two of them do not go into one program. Without the lines it does not link, and the linker's message contains `ERROR_two_ffmpegs_write__link_dep_ffmpeg__prebuilt_none`.

### Other systems, and your own build

For iOS, Android, Alpine and other processors no FFmpeg comes along, and `pionc` stops with `E_PREBUILT_SELECT` until the program's `pion.toml` has `prebuilt = "none"` as above. [`bundled/`](bundled/README.md) builds one for iOS and Android, and says what else to add there; those with `-text` in their name can draw subtitles and text too, for about 2.5 MB more. The system's directories are searched last, so the program's own copy wins. Should another dependency bring in an FFmpeg of another major version all the same, every open fails with `Other(ffmpeg::LIBRARY_VERSION)`, whose `message` names the library and both versions.

### Licence

This package is MIT. The FFmpeg that you get without a line, and `slim`, are LGPL 2.1 or later: you may ship them with a program under any licence, closed ones too, if you [do what the LGPL asks for](bundled/README.md#what-a-program-that-ships-them-has-to-do), which is mostly to say so, to pass on `licenses/` and to leave the libraries as files of their own. **`text` goes by LGPL 3**, and asks for the same: read strictly, the licence of FreeType, which it contains, does not go together with LGPL 2.1 ([more](bundled/README.md#text-and-subtitles)). **`gpl` is GPL 2 or later: the whole program that you ship with it has to be GPL, and come with its source** ([more](bundled/README.md#x264-and-x265)). The same goes for the system's FFmpeg when it was built with parts such as `libx264`, as Debian's and Homebrew's are. `license()` returns the licence of the copy in use, for `text` too "LGPL version 2.1 or later", since that is what FFmpeg itself says.

None of these licences covers patents. H.264, H.265 and AAC are under patents in some countries, also when the system does the encoding ([more](bundled/README.md#patents-not-legal-advice)). Have commercial distribution checked.
