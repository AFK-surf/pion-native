# ffmpeg_player

[中文说明](README.zh.md) · [Every type and function](API.md)

A film player without a window: it reads, decodes, plays the sound, and says which picture belongs on the screen now. Your program draws that picture, with whatever it draws with. It is built on [`ffmpeg`](../ffmpeg), [`ffmpeg_stream`](../ffmpeg_stream) and [`audio_out`](../audio_out).

- **Pictures go by the sound**: a picture is due when its sound is heard. A film without sound goes by the clock of the computer.
- **Play, pause, jump, faster and slower** (0.25 to 4 times, at the same pitch), volume, another sound track, subtitles.
- **Nothing makes the window wait**: every call but `open` returns at once, `close` too. Reading and decoding happen in threads of their own.
- **From a file, from memory, from the network** (`Feed`, HLS and DASH).

**Before you build on it:** on Windows and Linux it was tried only on machines without a sound card. What was tried is in [the last table](#what-was-tried-on-which-system).

## What to use

| To do this | Use |
| --- | --- |
| Open a film | `Player::open` for a file, `Player::open_bytes` / `Player::open_imm` for one in memory |
| Play from the network | `Player::open_stream` for HLS and DASH, `Player::open_feed` for data that your program fetches |
| Play, pause | `play`, `pause` |
| Know what to draw now | `picture`: `New` is a new one, `Unchanged` means keep the last one, `Empty` that there is none yet |
| Know what to draw at the next refresh of the screen | `picture`, with its time as `at_mono_us` |
| Show a film in 4K or HDR without copying its pictures (macOS) | `surfaces` of `PlayerOptions`, and [`picture_decoded`](#4k-and-hdr-pictures-that-stay-on-the-graphics-card) in place of `picture` |
| Show where it is, how long it is, and whether it waits for data | `state` |
| Jump, for one while the user drags a slider | `seek` |
| Faster and slower, louder and quieter | `set_rate`, `set_volume` |
| Another sound track, subtitles | `select_audio`, `select_subtitles`, then `subtitle` for the text to show now. Not with a `Feed` or a stream |
| A smaller picture than the film has | `width` and `height` of `PlayerOptions` |
| Test without a sound card | `audio_out` of `PlayerOptions` with `AudioOut::open_fake`, or `audio_sink` with a `FakeAudioOut`, whose time is only counted |

**Not there yet**:

- A window: the player hands you pictures, and your program shows them
- iOS and Android, since `audio_out` does not play there
- Pictures that stay in the graphics card's memory on Linux and Windows. Decoding uses the card there where it can, but each picture is copied out

## Start

First, once for each computer. FFmpeg comes with the package:

| System | Install |
| --- | --- |
| Linux (Debian, Ubuntu) | `sudo apt update && sudo apt install git curl python3 build-essential procps` |
| macOS, arm64 | `xcode-select --install` |
| Windows, x86-64 | [MSYS2](https://www.msys2.org), and in its UCRT64 window `pacman -S git python mingw-w64-ucrt-x86_64-gcc` |

1. Install [Pion](https://github.com/AFK-surf/pion). It compiles itself, which takes a minute or two:

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion
   (cd pion && sh scripts/install.sh)
   export PATH="$HOME/.pion/bin:$PATH"
   ```

2. Make a project and add the package. It is not in the default index, so name this one:

   ```sh
   pionc init app
   cd app
   pionc add ffmpeg_player --registry https://github.com/AFK-surf/pion-native.git
   ```

3. Allow the C code of the package and of those it uses: add this to the end of `pion.toml`. Without it every build ends with `E_EXTERNAL_NATIVE_DENIED`.

   ```toml
   [native]
   allow_deps = ["audio_out", "ffmpeg", "ffmpeg_player", "fs_ops"]
   ```

4. Put this into `src/main.pion`. It plays a film to its end, with sound but without a window, and tells how well the pictures kept up:

   ```pion
   import "ffmpeg_player"

   /// Plays a film to its end, as a window would: it asks every 5 ms whether there is a new picture.
   fn play(world : World, path : String) -> Result[Unit, ffmpeg_player::PlayerError] {
     let p = ffmpeg_player::Player::open(path)?
     p.play()?
     let mut pictures = 0
     let mut sum = 0L
     let mut most = 0L
     while true {
       match p.picture_imm() {
         New(f) => {
           // Here a window hands `f.rgba` (`ImmBytes`, f.width x f.height) to the graphics card.
           let late = p.state().position_us - f.pts_us // how far the sound is ahead of this picture
           if pictures > 0 { // the first one is shown before the sound begins
             sum = sum + late
             if late > most { most = late }
           }
           pictures = pictures + 1
         }
         Unchanged => () // go on showing the last one
         Empty => () // nothing to show yet
       }
       match p.state().status {
         Ended => break
         Failed => break
         _ => sleep_ms(world, 5)
       }
     }
     let s = p.state()
     p.close()
     match s.error {
       Some(e) => return Err(e)
       None => ()
     }
     io_println(world, "played \{s.position_us / 1000L} ms of \{s.duration_us.unwrap_or(0L) / 1000L} ms")
     io_println(world, "\{pictures} pictures shown, \{s.dropped_frames} left out because they were late")
     if pictures > 1 {
       io_println(world, "the pictures came \{sum / (pictures - 1).to_int64() / 1000L} ms after their sound on average, \{most / 1000L} ms at most")
     }
     if s.no_audio_device {
       io_println(world, "there is no sound card here: it played in silence, in the same time")
     }
     Ok(())
   }

   pub fn main(world : World) -> Int {
     let args = world_args(world)
     if args.length() != 2 {
       io_eprintln(world, "usage: play FILM")
       return 2
     }
     match play(world, args[1]) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, args[1] + ": " + e.message())
         1
       }
     }
   }
   ```

5. Get a film, if you have none at hand. This is a trailer of 52 seconds with sound, 4 MB:

   ```sh
   curl -fL --retry 5 -o film.mp4 https://download.blender.org/durian/trailer/sintel_trailer-480p.mp4
   ```

6. Run it:

   ```sh
   pionc run . -- film.mp4
   ```

   On a computer without a sound card this printed:

   ```text
   played 52170 ms of 52208 ms
   1253 pictures shown, 0 left out because they were late
   the pictures came 2 ms after their sound on average, 5 ms at most
   there is no sound card here: it played in silence, in the same time
   ```

   The last times are by the player's own clock; nobody recorded the sound. On a Mac start it from a Terminal, and it shows every picture. What a background service starts, such as a CI job, may leave some out: macOS may then make its sleep of 5 ms longer than 40 ms. A window does not sleep, it asks at each refresh of the screen.

Your users install nothing either: FFmpeg lies beside the program that you build, and both have to be handed on together. How that is done, and how to use the system's FFmpeg instead: see [Installing and licence](../ffmpeg/README.md#installing-and-licence) of `ffmpeg`.

## In a window

Call `picture_imm` each time the window draws, and hand `f.rgba` (`ImmBytes`, zero-copy from the decode queue) to the graphics card when it is `New` (use `picture` only when a caller needs mutable `Bytes`). It never waits, so it can be called in the window's own thread. All other calls there are the same.

- **What comes late is left out.** When video decoding or colour conversion is slower than real-time (or the window stopped calling `picture` while hidden), overdue frames are skipped before colour conversion, non-reference frames are discarded when lagging past 300 ms, and seekable inputs (`File` / `Bytes`) jump forward to the latest due keyframe when lagging past 600 ms (never jumping into the future, keeping audio uninterrupted and lag bounded to roughly one GOP; `Feed` and local MPEG-TS/PS use non-reference discard and pre-conversion skip). Skipped frames are counted in `dropped_frames`, and the final video frame before EOF is always preserved.
- **When data runs short**, `status` is `Buffering` and resumes once 150 ms are buffered (`buffer_high_ms`). When audio is present, `Buffering` is driven by the audio buffer alone so slow video never stalls sound; streaming video-only (`Feed` / `Stream`) still enters `Buffering` on video underrun.
- **Jumps**: of many in a row only the last is carried out, so a slider can call `seek` at each step. The exact picture comes last. Until it is decoded a file or a film in memory may give others, each nearer to the target than the one shown: the picture of an earlier jump, and the last one before the target that can be decoded alone. That one comes when it lies more than 2 seconds back, and while a slider is dragged from a quarter of a second on.
- **At the end** `status` is `Ended` and the last picture stays. `play` then starts anew.
- **Without a sound card**, or when it is pulled out, the film goes on in silence at the same speed, and `no_audio_device` is true.
- **A damaged film** ends in `Failed`; `error` says at which time. `seek` goes on behind it.
- `close` ends the sound at once and lets go of the sound card in a thread of its own, since that can take a second or two with Bluetooth headphones on a Mac.

## 4K and HDR: pictures that stay on the graphics card

As RGBA a picture in 4K is 33 MB, and to make one out of an HDR film takes about 28 ms on a Mac with an M4: too long for 60 pictures a second, and hardly fast enough for 30. On macOS the picture can stay where the card decoded it. Your program hands it to a layer of the system (`AVSampleBufferDisplayLayer`), which shows it in the colours of the film, HDR too.

Open the film with `ffmpeg_player::PlayerOptions::{ ..ffmpeg_player::player_options(), surfaces: true }`, then:

```pion
/// Shows what belongs on the screen now: call it each time the window draws. `show` and `upload` are the program's own; the
/// first is a native function that gives a `CVPixelBufferRef` to the layer.
fn show_now(p : ffmpeg_player::Player) -> Unit {
  match p.picture_decoded() {
    Surface(s) => {
      let _ = s.with_pixel_buffer(fn(picture) { unsafe { show(picture.ptr(), s.rotation, s.mirrored) } })
      let _ = s.close() // always, or its memory is never given back
    }
    Rgba(f) => upload(f.rgba, f.width, f.height)
    Unchanged => () // go on showing the last one
    Empty => () // nothing to show yet
  }
}
```

A window made with [Invar](https://github.com/AFK-surf/invar) needs no `show` of its own: from its commit `4bd94909` on, a `ui::Stream` made with `layer=true` has `show_pixel_buffer(picture.ptr(), ts, turn=s.rotation, mirrored=s.mirrored)`, which hands the picture to the system's layer and turns it the right way; `ts` is `s.pts_us` in milliseconds. Where it answers `false`, the picture was not shown and has to go another way. Call `play` when the window draws its first frame, or the beginning of the film goes by before anybody sees it.

- **Be ready for both.** What cannot stay on the card comes as `Rgba`, and that may change in the middle of a film: pictures that the card cannot decode, some of a `Feed` that lie seconds before their sound, everything from `open_stream`, and everything on Linux and Windows. `on_surface` of `state` says which of the two came last.
- **Turn it yourself.** On the card a picture lies as the film has it, and phones store it lying down: mirror it left to right if `mirrored`, then turn it clockwise by `rotation`. `Rgba` is upright already, and SDR.
- **Close each one** once it was handed on; the layer holds on to what it shows. Once your program keeps about 64 of them, the film ends in `Failed`.
- `width`, `height` and `Hardware::Off` are `BadArg` together with `surfaces`.

Three films in 3840 x 2160, ten seconds each, on a Mac mini with an M4, from the file until your program has the picture, without a window (three runs each; the processor in shares of one core):

| Film | As RGBA | On the graphics card |
| --- | --- | --- |
| HDR (HEVC), 30 pictures a second | 26 shown a second, 30 to 39 of 300 left out; processor 91% | all 30; processor 2% |
| SDR (H.264), 60 pictures a second | all 60; processor 47% | all 60; processor 3% |
| HDR (HEVC), 60 pictures a second | 26 shown a second, about 340 of 600 left out; processor 88% | all 60; processor 2% |

In a window of 1280 x 720 on a Mac with an M5 Pro, the last film shows all 60 on the card, and the whole program takes 17% of a core. As RGBA it shows 32 and takes 120%.

What else can be done with a `Surface`, a still of it for one, is written [in the README of `ffmpeg`](../ffmpeg/README.md#pictures-that-stay-in-the-video-hardwares-memory-surfaces).

## Memory

The queue of decoded pictures has a budget of 128 MiB by default (`max_video_queue_bytes`). At 3840 × 2160 that is four RGBA pictures or five pictures on the graphics card, counted at three bytes a pixel. The queue always allows two pictures, however large. It estimates the size of the next picture from the last one, so a change to a larger size can take it over budget.

A file or a film in memory usually has separate readers for pictures and sound. A `Feed`, or a local MPEG-TS or MPEG-PS film with pictures, has just one so concatenated recordings with resetting clocks stay aligned. When the queue is full it can still read ahead for sound, keeping up to 32 MiB of compressed picture packets separately (including 1024 bytes per packet, plus the packet that crosses the limit). The player normally queues a second of sound. While waiting for a picture it can hold up to ten seconds, or more if the requested buffer is larger. If ten seconds of pictures come without sound, [the reader](../ffmpeg) can supply silence for the gap.

When the compressed packets and the decoded pictures both fill their queues, the player can leave buffering early. If the audio device runs dry during playback, the player sends silence just until it can show another picture and free some space. It skips sound that arrives for time already played. If the next recording sets the clock back by more than a second, the player finishes the pictures and sound of the first recording before switching clocks. [The reader](../ffmpeg) tells it which recording each picture and each sound is of, so a recording without sound stays silent, and the sound of the one behind it waits for its own pictures.

An HLS or DASH stream can still exceed the picture budget while reading ahead for sound.

These limits cover the queues. The decoder, the input, the current picture and any pictures the program holds also use memory.

## What was tried on which system

| System | Tried | Not tried |
| --- | --- | --- |
| Linux, x86-64 | The steps of [Start](#start), from an empty Debian 13 to the end of the film, without a sound card. CI runs the tests of the package on a pretended sound device | A real sound card |
| macOS, arm64 | The same steps with an empty home folder. On a real Mac (M5 Pro, macOS 27) through its own speakers, with FFmpeg not from Homebrew: from a Terminal it showed all 1253 pictures each time (three runs), at most 7 ms after their sound. Started by a background service at the same moment, it left out 33, 41 and 13 of them, because the system had made waits of 5 ms longer than 40 ms. On GitHub's macOS 15, a virtual machine where a service starts everything, up to 18 were left out. With `surfaces`: the three films [above](#4k-and-hdr-pictures-that-stay-on-the-graphics-card), without a window and in one. A still of the HDR film there is the same at every pixel as in the system's own player | Bluetooth headphones, a screen that can show HDR |
| Windows, x86-64 | The same steps on GitHub's Windows Server 2022: a virtual machine without a sound card, and the GCC 16 of MSYS2. The film was played three times, 1253 pictures each: twice all of them came, once 2 were left out, and they were at most 30 ms after the sound. With `seek` called 180 times in a row, as when a slider is dragged, 112 to 116 pictures came on the way, and the exact one at the end | A sound card, Windows 10 and 11 |

The tests keep sound and pictures within 40 ms of each other for ten minutes of film, in time that is only counted. They cover jumps, changes of speed, gaps in the sound, sound that begins late or ends early, HLS and damaged films. Not tried: hours of playing, and a stream from a real server.

## Changed behaviour

What a program written for an older version may notice, and what to do about it.

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.3.7 | It did not compile with Pion 0.3.0: `url` and `crypto`, which come with `ffmpeg_stream`, still said `#verify` | It takes versions of them that do not | Nothing |
| 0.3.5 | Where a local MPEG-TS or MPEG-PS file or buffer (`Player::open`, `open_bytes`, `open_imm`) holds several recordings one behind the other, each starting its clock anew, pictures could be dropped or stall and the sound of a later recording could play early over a silent one | Local MPEG-TS and MPEG-PS inputs with video read pictures and sound through one reader, keeping joined recordings aligned, silent segments silent, and all pictures shown | No change to make |
| 0.3.4 | Where a `Feed` is several recordings one behind the other and one of them has no sound, the sound of the next one was played with the pictures of the silent one, and was over before its own came. Behind a recording of a second or two some of the next pictures could be left out | The silent recording is silent, each sound is played with its own pictures, and all pictures are shown | No change to make |
| 0.3.3 | A `Feed` could queue decoded pictures for the rest of the film while looking for more sound | The player respects the [picture budget](#memory) for feeds and keeps compressed packets separately. If the sound comes very late it can play silence in its place. The next recording can restart at zero even if the first still has sound playing | Nothing. The budget covers the queue of decoded pictures only |
| 0.3.0 | While a slider was dragged, mostly no picture came until it rested: one that was ready only after the program had called `seek` again was thrown away. A film in memory gave no other than the exact one | A file or a film in memory gives pictures on the way, each nearer to the target than the one shown, and the exact one comes last ([more](#in-a-window)). A `seek` to the place that the last `seek` is still going to changes nothing | Nothing. A program that takes the first `New` after a `seek` for the exact picture should look at its `pts_us` |

## Licence

This package is MIT. FFmpeg, which it calls, has its own licence: see [Installing and licence](../ffmpeg/README.md#installing-and-licence) of `ffmpeg`.
