# ffmpeg_player

[中文说明](README.zh.md) · [Every type and function](API.md)

A film player without a window: it reads, decodes, plays the sound, and says which picture belongs on the screen now. Your program draws that picture, with whatever it draws with. It is built on [`ffmpeg`](../ffmpeg), [`ffmpeg_stream`](../ffmpeg_stream) and [`audio_out`](../audio_out).

- **Pictures go by the sound**: a picture is due when its sound is heard. A film without sound goes by the clock of the computer.
- **Play, pause, jump, faster and slower** (0.25 to 4 times, at the same pitch), volume, another sound track, subtitles.
- **Nothing makes the window wait**: every call but `open` returns at once, `close` too. Reading and decoding happen in threads of their own.
- **From a file, from memory, from the network** (`Feed`, HLS and DASH).

**Before you build on it:** nobody has tried it on Windows yet, nor with a real sound card on Linux. What was tried is in [the last table](#what-was-tried-on-which-system).

## What to use

| To do this | Use |
| --- | --- |
| Open a film | `Player::open` for a file, `Player::open_bytes` for one in memory |
| Play from the network | `Player::open_stream` for HLS and DASH, `Player::open_feed` for data that your program fetches |
| Play, pause | `play`, `pause` |
| Know what to draw now | `picture`: `New` is a new one, `Unchanged` means keep the last one, `Empty` that there is none yet |
| Know what to draw at the next refresh of the screen | `picture`, with its time as `at_mono_us` |
| Show where it is, how long it is, and whether it waits for data | `state` |
| Jump, for one while the user drags a slider | `seek` |
| Faster and slower, louder and quieter | `set_rate`, `set_volume` |
| Another sound track, subtitles | `select_audio`, `select_subtitles`, then `subtitle` for the text to show now. Not with a `Feed` or a stream |
| A smaller picture than the film has | `width` and `height` of `PlayerOptions` |
| Test without a sound card | `audio_out` of `PlayerOptions` with `AudioOut::open_fake`, or `audio_sink` with a `FakeAudioOut`, whose time is only counted |

**Not there yet**:

- A window: the player hands you pictures as RGBA in memory
- iOS and Android, since `audio_out` does not play there
- Pictures that stay in the graphics card's memory. Decoding uses the card where it can, but each picture is copied out

## Start

First, once for each computer. FFmpeg's libraries have to be there to build and to run:

| System | Install |
| --- | --- |
| Linux (Debian, Ubuntu) | `sudo apt update && sudo apt install git curl python3 build-essential procps libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev` |
| macOS, arm64 | `xcode-select --install`, then `brew install ffmpeg` ([Homebrew](https://brew.sh)) |
| Windows, x86-64 | [MSYS2](https://www.msys2.org), and in its UCRT64 window `pacman -S git python mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-ffmpeg`. Not tried yet |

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

   The last times are by the player's own clock; nobody recorded the sound. FFmpeg may write `Cannot load libcuda.so.1` before it: it looked for a card of NVIDIA, found none, and decodes without one. On a Mac some pictures may be left out: the system may let a program sleep much longer than the 5 ms it asked for. A window does not sleep, it asks at each refresh of the screen.

A program that ships its own FFmpeg, so that its users install nothing: see [Installing and licence](../ffmpeg/README.md#installing-and-licence) of `ffmpeg`.

## In a window

Call `picture_imm` each time the window draws, and hand `f.rgba` (`ImmBytes`, zero-copy from the decode queue) to the graphics card when it is `New` (use `picture` only when a caller needs mutable `Bytes`). It never waits, so it can be called in the window's own thread. All other calls there are the same.

- **What comes late is left out.** When video decoding or colour conversion is slower than real-time (or the window stopped calling `picture` while hidden), overdue frames are skipped before colour conversion, non-reference frames are discarded when lagging past 300 ms, and seekable inputs (`File` / `Bytes`) jump forward to the latest due keyframe when lagging past 600 ms (never jumping into the future, keeping audio uninterrupted and lag bounded to roughly one GOP; `Feed` uses non-reference discard and pre-conversion skip). Skipped frames are counted in `dropped_frames`, and the final video frame before EOF is always preserved.
- **When data runs short**, `status` is `Buffering` and resumes once 150 ms are buffered (`buffer_high_ms`). When audio is present, `Buffering` is driven by the audio buffer alone so slow video never stalls sound; streaming video-only (`Feed` / `Stream`) still enters `Buffering` on video underrun.
- **Jumps**: of many in a row only the last is carried out. Where the pictures that can be decoded alone lie more than 2 seconds apart, a file shows the one before the target at once, and the exact one as soon as it is decoded.
- **At the end** `status` is `Ended` and the last picture stays. `play` then starts anew.
- **Without a sound card**, or when it is pulled out, the film goes on in silence at the same speed, and `no_audio_device` is true.
- **A damaged film** ends in `Failed`; `error` says at which time. `seek` goes on behind it.
- `close` ends the sound at once and lets go of the sound card in a thread of its own, since that can take a second or two with Bluetooth headphones on a Mac.

## Memory

Decoded pictures wait in memory until they are due: at most 128 MiB (`max_video_queue_bytes`), but always two of them, however large. A picture in 4K takes 33 MB.

A file and a film in memory are read by two threads, one for the pictures and one for the sound, so that neither has to wait for the other. A `Feed` or a stream is read by one; when its sound runs short, more pictures may wait, up to the same limit.

## What was tried on which system

| System | Tried | Not tried |
| --- | --- | --- |
| Linux, x86-64 | The steps of [Start](#start), from an empty Debian 13 to the end of the film, without a sound card. CI runs the tests of the package on a pretended sound device | A real sound card |
| macOS, arm64 | The same steps with an empty home folder. On a real Mac (M5 Pro, macOS 27) through its own speakers, with FFmpeg not from Homebrew, and on GitHub's macOS 15, a virtual machine: up to 18 of 1253 pictures were late. On the real Mac each of them fell into a wait of 5 ms that the system had made longer than 40 ms | Bluetooth headphones |
| Windows, x86-64 | | Everything |

The tests keep sound and pictures within 40 ms of each other for ten minutes of film, in time that is only counted. They cover jumps, changes of speed, gaps in the sound, sound that begins late or ends early, HLS and damaged films. Not tried: a film in 4K or HDR, hours of playing, a stream from a real server, and a real window.

## Licence

This package is MIT. FFmpeg, which it calls, has its own licence: see [Installing and licence](../ffmpeg/README.md#installing-and-licence) of `ffmpeg`.
