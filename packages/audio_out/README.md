# audio_out

[中文说明](README.zh.md) · [Every type and function](API.md)

Plays sound and says which part of it is heard right now, so that pictures can keep step with it. It needs no UI framework. The sound is PCM: samples that are not compressed, as [`ffmpeg`](../ffmpeg) gives them, for one.

- **Play**: 1 to 8 channels, 8 to 192 kHz, 16-bit integers or 32-bit floats, on the device that the system uses.
- **A clock**: which frame is heard at this moment, or will be when the next picture appears. It never goes back.
- **Control**: pause, jump, volume, and wait until all was heard.
- **No device is no error**: without one, or when it is unplugged, playback goes on silently at the right speed, and is heard again once there is one.

**Before you rely on it:** it has not been tried on a real Windows machine, nor on a sound card under Linux. What was tried where: [What was tried on which system](#what-was-tried-on-which-system).

## What to use

| You want to | Use |
| --- | --- |
| Play sound | `AudioOut::open`, then `write_f32_bytes` or `write_i16_bytes` |
| Hear it to the end | `drain`, then `close` |
| Show the picture that belongs to the sound | `clock`, then `position_at` |
| Pause, go on | `pause` |
| Jump elsewhere | `flush`, then write from there |
| Change the volume | `set_volume` |
| Tell the user that there is no device | `no_device` of `clock` |
| Test without a sound card | `AudioOut::open_fake`, then `fake_advance` |

| System | Plays through |
| --- | --- |
| macOS | Core Audio's default output |
| Windows | WASAPI, shared mode |
| Linux | PulseAudio, or PipeWire, which answers as PulseAudio does; without either, ALSA. Both are loaded at run time, so nothing has to be installed to build |
| iOS, Android | Not supported: `Unsupported` |

**Not there yet:**

- iOS and Android
- Choosing a device: it plays where the system plays, and moves along when that changes
- Playing at another speed: the player has to stretch the sound itself

## Start

1. Install [Pion](https://github.com/AFK-surf/pion). Make a project and add this package. It is not in the default index, so say where it is:

   ```sh
   pionc init app
   cd app
   pionc add audio_out --registry https://github.com/AFK-surf/pion-native.git
   ```

2. Allow its C code, at the end of `pion.toml`. Without it every build ends with `E_EXTERNAL_NATIVE_DENIED`:

   ```toml
   [native]
   allow_deps = ["audio_out"]
   ```

3. Put this into `src/main.pion`. It plays half a second of 440 Hz:

   ```pion
   import "audio_out"

   /// Half a second of 440 Hz.
   fn play_tone(ao : audio_out::AudioOut) -> Result[Unit, audio_out::AudioOutError] {
     let samples : Array[Double] = []
     for i in 0..<24000 {
       let s = (i.to_double() * 2.0 * 3.141592653589793 * 440.0 / 48000.0).sin() * 0.2
       samples.push(s) // left
       samples.push(s) // right
     }
     let pcm = audio_out::f32_bytes(samples)
     let mut at = 0
     while at < pcm.length() {
       // Takes what there is room for, and waits up to 50 ms for some.
       let frames = ao.write_f32_bytes(pcm.slice(at, pcm.length()), timeout_ms=50)?
       at = at + frames * 8 // two channels of 4 bytes
     }
     let _ = ao.drain(5000)? // `close` stops at once, so first wait until all of it was heard
     Ok(())
   }

   fn play() -> Result[Unit, audio_out::AudioOutError] {
     let ao = audio_out::AudioOut::open(audio_out::default_options())? // 48 kHz, stereo, 40 ms buffer
     let played = play_tone(ao)
     ao.close()?
     played
   }

   pub fn main(world : World) -> Int {
     match play() {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, "no sound: \{e.message()}")
         1
       }
     }
   }
   ```

4. Run it: `pionc run .`

## Sound and picture in step

Ask `clock` before every picture. It is worked out for the moment of the call and waits for nobody. `position_frames` is the frame that is heard now; `position_at` gives the one of another moment, such as the next refresh:

```pion
/// The frame of the sound that is heard when the next picture appears.
fn frame_at(ao : audio_out::AudioOut, next_refresh_us : Int64) -> Result[Int64, audio_out::AudioOutError] {
  let c = ao.clock()?
  Ok(c.position_at(next_refresh_us)) // a time on the clock of `audio_out::mono_us()`
}
```

- Frames are counted from 0 in the order they were written. `position_frames` never goes back, not even when the sound moves to a device that is further behind: then it waits for the sound.
- While `advancing`, `position_at(t)` is `position_frames + (t - at_mono_us) * sample_rate / 1000000`, but never beyond `limit_frames` (what lies behind it is not written yet, or it is not certain that it follows without a gap) and never before `start_frames` (where the sound heard now began).
- Otherwise nothing is heard: a pause, a gap or the end. Then `position_at` is `position_frames` for every moment.
- When the machine wakes up from sleep, the position goes on from where it was, at most one buffer further.
- For a film at another speed the player does the sum itself: frames are those that were written.

To jump, for example when the user drags the bar:

```pion
/// Goes on elsewhere. Gives the number of the first new frame.
fn seek(ao : audio_out::AudioOut, pcm : Bytes) -> Result[Int64, audio_out::AudioOutError] {
  ao.flush()?
  let first = ao.clock()?.written_frames // while no other thread writes
  let _ = ao.write_f32_bytes(pcm)?
  Ok(first)
}
```

`flush` does not start the count again. About one buffer of the old sound is still heard, and `position_frames` stays below the number of the first new frame until then.

## Writing

- A frame is one sample for each channel, interleaved, little-endian: `f32` from -1.0 to 1.0, or `i16`. Both may be mixed.
- A write takes what there is room for and says how many frames that was. The queue holds four buffers of the device, and at least 200 ms.
- `pause`, `flush` and `set_volume` act on what the device does not have yet, so they are heard after about one buffer. With `buffer_ms` 40 a jump is heard soonest; 200 and more survive a busier machine.
- `drain` waits until everything written so far was heard. `close` stops at once.
- On macOS, starting a Bluetooth headset can take a second or two, and `close` waits for that. Close on a thread of your own where it matters.

| Channels | Order |
| --- | --- |
| 1 | mono |
| 2 | left, right |
| 3 | left, right, centre |
| 4 | left, right, back left, back right |
| 5 | left, right, centre, back left, back right |
| 6 | left, right, centre, LFE, back left, back right |
| 7 | left, right, centre, LFE, back centre, side left, side right |
| 8 | left, right, centre, LFE, back left, back right, side left, side right |

ALSA knows no order for 7 channels, so there they go out as they come.

## Without a device

With no device, or one that is unplugged, or a sound server that ends or stops answering, a silent device takes the frames in real time. About every second the system is asked again, and the sound comes back by itself. `clock` means the same all the while, so a player needs no other code for it.

- What the lost device had not yet played, about one buffer, may never be heard.
- `open` returns within about half a second. A system that takes longer is waited for in the background.
- `device_changes` counts moves to another device and returns after a loss. `underruns` counts how often the sound ran out; the end counts once.

## What the errors mean

| | What it means |
| --- | --- |
| `InvalidArg` | An argument that cannot be: a sample rate or a number of channels that is not supported, or half a frame |
| `Closed` | `close` was called on another thread while this call waited |
| `BadHandle` | It is closed already |
| `Unsupported` | iOS or Android |
| `NoMem` | The system gave no memory |
| `TableFull` | Too many are open at once. Close those that are done with: nothing closes by itself |
| `Internal` | The system refused something it should not have |
| `Other` | A number that this version does not know |

That there is no device is no error: see above.

## How exact it is

CI has no sound card. By hand, the clock was compared with what the sound server put out, frame by frame:

| Played through | Clock against sound |
| --- | --- |
| PulseAudio 17, buffers of 40, 200 and 2000 ms | Within 8 ms on a busy machine, mostly under 1 ms |
| The same, the program held up for 0.1 to 1 s | Within 20 ms |
| The same, 10 minutes with 40 ms | Within 21 ms, except next to gaps of the sound: see below |
| ALSA's `pulse` plugin | Mostly within 4 ms. The plugin's delay drifted in two of ten runs, by up to 27 ms, and was 31 ms off once for a moment |
| WASAPI under Wine | Within 16 ms on a quiet machine, up to 130 ms behind the sound on a busy one |

- **Next to gaps up to 30 ms ahead.** When a busy machine keeps the sound server from running for a moment, the sound has a gap, and nobody can know of it before the server runs again. Until then the clock goes on, at most to the end of what the server held. With a buffer of 40 ms that was up to 30 ms ahead, and once 41 ms behind: 256 of 517790 readings in two runs of 10 minutes were more than 20 ms off. It does not add up: after 100 stops in a row the clock was as right as after one. This server had no sound card, so its sound stops when the machine does.

## What was tried on which system

| System | Tried | Not tried |
| --- | --- | --- |
| macOS | Played through Core Audio. Its own times were checked, not the sound in the air | Bluetooth headsets |
| Windows | Under Wine only, a program that runs Windows programs on Linux (table above). In CI the tests in C, without a sound card | A real Windows machine |
| Linux | PulseAudio and ALSA's `pulse` plugin (table above), on a server without a sound card | A real sound card, ALSA straight to one, Bluetooth headsets |
| Linux with PipeWire | It plays | How exact the clock is: the recorder's own times were too far off there to measure it |

CI has no sound card on any system. It runs the tests in C, and the examples of this page on a made-up device. By hand, on a sound server under Linux: pause, jump, another default device, a device that goes away, and a server that is ended, started anew or hangs.
