# ffmpeg_devices

[中文说明](README.zh.md) · [Every type and function](API.md)

Reads cameras, microphones and the screen with [`ffmpeg`](../ffmpeg): lists what there is, says whether the program may use it, and opens a picture and a sound on one clock. What `open` gives is an ordinary `ffmpeg::Reader`, so everything behind it is the same as for a file: filters, encoding into a file, or sending a live stream.

Under Linux and Windows FFmpeg's `libavdevice` does the reading; under macOS this package reads through the system's AVFoundation itself. It is a package of its own, so that programs which only work on files need not link any of that.

| System | Camera | Microphone | Screen |
| --- | --- | --- | --- |
| Linux | V4L2 | PulseAudio, and PipeWire, which answers as PulseAudio does; without either, ALSA | X11 |
| Windows | DirectShow | DirectShow | GDI |
| macOS | AVFoundation | AVFoundation | AVFoundation |

Under macOS the screen is read with `AVCaptureScreenInput`, not with the newer ScreenCaptureKit: no SDK up to macOS 26 marks it as deprecated, and it gives pictures while nothing on the screen changes, too.

**Not supported:** a screen of Wayland (`Unsupported`, never a black picture), iOS, Android, the browser, and, except under macOS, the slim FFmpeg builds of [`bundled/`](../ffmpeg/bundled/README.md), which have no `libavdevice`.

## Start

1. Install [Pion](https://github.com/AFK-surf/pion) and FFmpeg's libraries. Debian, Ubuntu: `apt install libavdevice-dev libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`. Windows: MSYS2's `mingw-w64-ucrt-x86_64-ffmpeg`, or another build that has `avdevice`. macOS: `brew install ffmpeg`. More on that, and on shipping it: [Installing and licence](../ffmpeg/README.md#installing-and-licence).

2. Add both packages to your project:

   ```sh
   pionc add ffmpeg --registry https://github.com/AFK-surf/pion-native.git
   pionc add ffmpeg_devices --registry https://github.com/AFK-surf/pion-native.git
   ```

3. Allow their C code, at the end of `pion.toml`:

   ```toml
   [native]
   allow_deps = ["ffmpeg", "ffmpeg_devices"]
   ```

4. This records the screen and the microphone into an MP4:

   ```pion
   /// The one the system prefers, else the first.
   fn preferred(kind : ffmpeg_devices::Kind) -> Result[Option[String], ffmpeg::FfmpegError] {
     let mut id : Option[String] = None
     for d in ffmpeg_devices::list(kind)? {
       if id.is_none() || d.is_default {
         id = Some(d.id)
       }
     }
     Ok(id)
   }

   /// Records the screen and the microphone.
   fn record(path : String, seconds : Int) -> Result[Unit, ffmpeg::FfmpegError] {
     let screen = preferred(ffmpeg_devices::Kind::Screen)?
     let microphone = preferred(ffmpeg_devices::Kind::Microphone)?
     let r = ffmpeg_devices::open(ffmpeg_devices::device_options(0, 0, 30), video=screen, audio=microphone)?
     let mut video : Option[ffmpeg::VideoConfig] = None
     let sound : Array[ffmpeg::AudioConfig] = []
     for s in r.info()?.streams {
       if s.kind == ffmpeg::StreamKind::Video {
         video = Some(ffmpeg::video_config(s.width, s.height, 30))
       } else {
         sound.push(ffmpeg::audio_config(s.sample_rate, s.channels))
       }
     }
     let w = ffmpeg::Writer::open(path, ffmpeg::WriterConfig::{ ..ffmpeg::writer_config(), video, audio: sound })?
     let mut is_ending = false
     while true {
       match r.read_frame()? {
         Some(Video(v)) => {
           let _ = w.write_video_at(v.rgba, v.pts_us)? // with its time, since a device may leave a picture out
           if v.pts_us >= seconds.to_int64() * 1000000L && !is_ending {
             is_ending = true
             r.end_capture()? // what was taken until now still comes, then `None`
           }
         }
         Some(Audio(a)) => w.write_audio(a.pcm)?
         None => break
       }
     }
     r.close()?
     w.finish()?
     w.close()
   }
   ```

For a live stream take `Writer::open_url` in place of `Writer::open`; the rest stays. [`examples/record`](examples/record/src/main.pion) does both, picks devices by name, and keeps the recording when a device goes away.

## Choosing a device

- `list` gives the devices of a kind that are there now. Show people the `name`, give `open` the `id`. An `id` is not made for being stored: the numbers of cameras under Linux change when they are plugged in another way.
- A camera or a screen, a microphone, or one of each go into one `open`. For more, open several readers: `CaptureStats.started_mono_us` says when time 0 of each was, by one clock for the whole machine.
- A camera that cannot give the size or the rate asked for is the error `DEVICE_MODE`. It never gives another one instead. With 0 it chooses itself, and `Reader::info` says what that was.
- Under macOS a microphone gives one or two channels; more is `DEVICE_MODE`.
- A screen has its colours in sRGB. macOS gives them out in those of video, so they are turned back there; on the test machines each value came back at most 1 off, and near black at most 2.
- `width`, `height`, `x` and `y` take a part of a screen. With `width` and `height` 0 it is all of the screen, less the last column or row where the size is odd: H.264 and most others only take even numbers.

## Permission

`access` asks nobody and shows no window. `open` asks the same first, so a camera or a microphone that is switched off is an error at once, not a black or silent recording.

```pion
fn why_not(kind : ffmpeg_devices::Kind) -> Option[String] {
  match ffmpeg_devices::access(kind) {
    Allowed => None
    NotAsked => match ffmpeg_devices::ask_access(kind) { // macOS shows its question; look at `access` again later
      Ok(_) => Some("waiting for an answer")
      Err(e) => Some(e.message())
    }
    Denied => Some(ffmpeg::FfmpegError::Other(ffmpeg::NO_ACCESS).message()) // says where to change it
    Unsupported => Some(ffmpeg::FfmpegError::Other(ffmpeg::NO_CAPTURE).message())
  }
}
```

| System | What `Denied` means |
| --- | --- |
| Linux | The user may not open `/dev/video*`: as a rule they have to be in the group `video` |
| Windows | Camera or microphone is switched off in Settings, Privacy & security, for the machine or for desktop programs |
| macOS | Somebody said no, or, for the screen, nobody was asked yet. It is changed in System Settings, Privacy & Security |

Nothing in Linux with X11 or in Windows asks before a program reads the screen, so there `access` is always `Allowed`.

macOS asks the person at the machine, once for each kind of device:

- `NotAsked` means that nobody was asked yet. `ask_access` shows the question and returns at once; look at `access` again to learn the answer. `open` never asks: until the answer is yes, it is the error `NO_ACCESS`.
- **An app has to say what it wants them for**, in its `Info.plist`: `NSCameraUsageDescription` and `NSMicrophoneUsageDescription`. Without them `ask_access` is the error `NO_PURPOSE`, since macOS may end an app that asks without.
- **The screen** knows no `NotAsked`: macOS does not tell. So when it is `Denied`, call `ask_access` once. A program that was then allowed has to be started anew before it can read the screen.
- A program started in a terminal has no permission of its own. The question, and the answer, are about the terminal.

## Sound and picture stay together

Every device has a clock of its own, and a sound card's runs a little faster or slower than the computer's. In ten minutes that can grow beyond what people notice. So all times are put on one clock, and the sound is stretched or pressed a little all the time: by as much as its clock is wrong, which is learned while recording (0.2 % at most), and by up to 0.07 % more while a difference is made good. Nobody hears that. Where 25 ms of sound or more are missing, silence takes their place within half a second or so, and what is too much is cut out, so what follows stays right.

Measured with a flash and a beep that come together, in the finished MP4 or in what `read_frame` gives:

| | Sound against picture |
| --- | --- |
| Three recordings of ten minutes, Linux, screen at 30 pictures a second and PulseAudio | On average 5.0, 5.4 and -10.6 ms in the first minute; 4.6, 5.0 and -12.6 ms in the last. It stays the same within a recording, and how much it is depends on where the flash falls between two pictures. Of the single ones, 2 of 601 were a picture (33 ms) off that on a quiet machine; on a busy one 30 of 1194 were more than 10 ms off, the worst 75 ms |
| Three recordings of 40 seconds on GitHub's virtual machines, macOS 15 and 26, screen at 30 pictures a second and BlackHole, a sound device that gives back what is played | The sound on average 9 ms before the picture on macOS 15, 15 and 20 ms on macOS 26. Single pictures came up to 0.2 s late there |
| Ten minutes of made-up devices: a sound card 0.02 % fast or slow, times that jump by 10 ms, an hour's change of the time of day | At most 20 ms; the pitch of a tone is off by at most 0.09 % |
| The same, the sound card 0.1 % fast or slow | At most 37 ms, in the first minutes; the pitch is off by at most 0.17 % until the speed of the card is known |
| 45 to 150 ms of sound missing or given twice | At most 20 ms from a second later on |

- **A camera** needs some time from the light to the picture, often 30 to 100 ms, and does not say how much. `audio_delay_ms` gives the sound that much later. Measure it once for a camera, by clapping hands.
- **A screen** is only looked at so many times a second, so what changes is seen half a picture later on average. The times are moved by that half: single pictures are off by up to half a picture both ways, 17 ms at 30 a second, 33 ms at 15.
- **PulseAudio, ALSA and DirectShow** do not say rightly in the first second when the sound was: they can be 0.2 s off. That second is kept until the times are good, then given with the right ones: so `read_frame` gives the first sound about a second late. None of it is lost.

## When something gets lost

A thread for each device reads all the time and puts what comes into a queue, so a program that stops for a moment loses nothing. If it is too slow for longer, the oldest pictures go first. `Reader::capture_stats` counts:

| | |
| --- | --- |
| `dropped_frames`, `dropped_samples` | The program was too slow and the queue was full. Exact; samples by the rate of the device |
| `damaged_frames` | The device said that a picture was damaged. Exact |
| `missing_frames` | Pictures that should have come by the rate, and did not. An estimate: a camera that takes fewer in the dark counts too |
| `missing_samples` | Sound that never came, by the rate of the `Reader`. Silence takes its place. Less than 25 ms at once is made good without silence and does not count |
| `surplus_samples` | Sound that the microphone gave beyond the time that went by, cut out |

The queue holds half a second of pictures and 5 seconds of sound, and at most 256 MB of each. For pictures of 1920x1080 at 60 a second that is just the half second (8.3 MB each); for 3840x2160 at 30 a second it is a quarter of a second (33 MB each). When nobody read for 2 seconds, the queue took 261 MB of 1920x1080 and 284 MB of 3840x2160, with the one or two pictures being copied.

## The end, and devices that go away

- **`end_capture`** ends a recording. `read_frame` still gives what was taken until that moment, sound and picture to the same time, then `None`. Go on reading until there: sound comes later than pictures, so whoever stops at once loses the last of it. On the test machines that took 7 to 31 ms under Linux, and 17 to 132 ms under macOS. In the first second of a microphone it can take up to a second.
- **`close`** throws away what was not read. It works from any thread, and a `read_frame` that waits ends at once. When it returns the devices are free and can be opened again.
- **A device that is unplugged**, or a sound server or a screen that ends: `read_frame` gives what came until then, of the other device too, and then `DEVICE_GONE`. `video_error` and `audio_error` of `CaptureStats` say which device it was. `finish` the writer then, and the file is whole up to there.
- **A camera or microphone that gives nothing** for 5 seconds (`silent_ms`) is `DEVICE_SILENT`, also when it hangs in its driver while the other one goes on. `video_error` and `audio_error` say which it was.
- One exception: a sound server that hangs. FFmpeg cannot be called back from there, so `close` waits for 5 seconds at most, and the device is let go once the server answers.

## What the machine plays

Under Linux the list of microphones has the "monitors" too: the sound that goes to the loudspeaker. Open one like a microphone.

Elsewhere [`audio_loopback`](../audio_loopback) records what the machine plays, but it gives the sound without times. So this package cannot keep it beside the pictures: a program can write it as a sound track of its own, and has to work out itself where it begins, and over long recordings the two drift apart.

## How fast

Windows' GDI is slow. GitHub's test machine, which has no graphics card, gave at most, over several runs:

| Size | Pictures a second |
| --- | ---: |
| 1920x1080 | 25 to 34 |
| 1280x720 | 39 to 45 |
| 640x360 | 47 to 52 |

The `ffmpeg` command gave the same there: 30 and 34 in two of these runs, as the package did. **So do not count on 60 a second in 1920x1080 on Windows**; `missing_frames` says how many were left out. A faster way (`ddagrab`, on the graphics card) is planned.

## Tested

- Linux, in CI: a screen of `Xvfb` with changing pictures, and a PulseAudio sink with beeps; both are looked for in what `read_frame` gives. By hand: the screen, the sound server and the sink taken away during a recording.
- Windows, in CI: the screen, on GitHub's machine.
- macOS, in CI: the screen with changing pictures, and that the microphone gives as much sound as time goes by; it hears nothing there. By hand, on macOS 15 and 26, also on GitHub's virtual machines: picture and sound together (above), and a screen that stands still for 40 seconds, which went on giving 30 pictures a second.
- Everywhere: made-up devices that drift, stop, hang, come late or give damaged pictures.
- **Not tried on a real device:** cameras (V4L2, DirectShow, AVFoundation), microphones on Windows and macOS, ALSA, a real display of a Mac (Retina, turned, or more than one), and devices whose name has a colon or Chinese characters. Nobody has answered macOS's questions for permission in a test either. No machine with them was at hand.
