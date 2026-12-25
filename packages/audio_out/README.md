# `audio_out`

PCM audio playback for Pion, with a clock that says which frame is heard right now. No UI framework needed.

| System | Plays through |
|---|---|
| macOS | Core Audio's default output unit |
| Windows | WASAPI, shared mode (links only `ole32`) |
| Linux | `libpulse.so.0` (PulseAudio, PipeWire), else ALSA's `default` (`libasound.so.2`); both are loaded at run time, nothing has to be there to build |
| iOS, Android | not supported: `Err(AudioOutError::Unsupported)` |

## Quick Start (440 Hz Sine Wave)

```pion
import "audio_out"

fn approx_sin(x0 : Double) -> Double {
  let pi = 3.141592653589793
  let two_pi = 2.0 * pi
  let k = (x0 / two_pi).to_int64()
  let mut x = x0 - k.to_double() * two_pi
  if x > pi {
    x = x - two_pi
  }
  if x < -pi {
    x = x + two_pi
  }
  let x2 = x * x
  let mut term = x
  let mut sum = x
  for n in 1..<9 {
    term = -term * x2 / ((2 * n).to_double() * (2 * n + 1).to_double())
    sum = sum + term
  }
  sum
}

pub fn main(world : World) -> Int {
  let opts = audio_out::default_options() // 48 kHz, stereo, 40 ms buffer
  let ao = match audio_out::AudioOut::open(opts) {
    Ok(x) => x
    Err(e) => {
      io_println(world, "no sound: \{e.message()}")
      return 1
    }
  }

  // Generate 0.5 s of 440 Hz stereo sine wave (24,000 frames).
  let mut phase = 0.0
  let step = 2.0 * 3.141592653589793 * 440.0 / 48000.0
  let mut remaining = 24000
  while remaining > 0 {
    let n = if remaining > 480 { 480 } else { remaining }
    let samples : Array[Double] = []
    for _ in 0..<n {
      let s = approx_sin(phase) * 0.2
      samples.push(s)
      samples.push(s)
      phase = phase + step
    }
    let chunk = audio_out::f32_bytes(samples)
    let mut off = 0
    while off < chunk.length() {
      match ao.write_f32_bytes(chunk.slice(off, chunk.length()), timeout_ms=50) {
        Ok(wrote) => off = off + wrote * 8
        Err(_) => break
      }
    }
    remaining = remaining - n
  }
  // `close` stops at once, so first wait until all of it was heard.
  let _ = ao.drain(5000)
  let _ = ao.close()
  0
}
```

## The clock

`clock()` is worked out for the moment of the call: ask it before every picture, and draw what belongs to
`position_frames`. It waits for no device and no writer. For another moment, such as the next refresh, there is
`position_at`:

```pion
let c = ao.clock()?
let frame = c.position_at(next_refresh_us) // on the clock of `audio_out::mono_us()`
```

- While `advancing`, `position_at(t)` is `position_frames + (t - at_mono_us) * sample_rate / 1000000`, never beyond
  `limit_frames` and never before `start_frames`, where the sound heard now began. So a moment before `at_mono_us`,
  like the last refresh, gives what was heard then, but nothing from before a seek or a gap.
- Otherwise (a pause has reached the speaker, a gap, the end) it is `position_frames` for every moment.
- Frames count up from 0 in the order they were written, and `flush` does not start again. To seek: `flush()`, then
  read `written_frames` while no other thread writes; that is the number of the next frame written. About one buffer
  of the old sound is still heard, and `position_frames` stays below that number until then.
- `position_frames` never goes back. When the sound moves to a device that is further behind, it waits for the sound.
- When the machine wakes up from sleep the position goes on from where it was, whether or not the system's clock ran
  meanwhile. It is ahead by what the device held (about one buffer) at most.
- The speed of a film is the player's business: frames are those that were written.

## No device

With no device, or one that is unplugged, or a sound server that ends or stops answering, a silent device takes the
frames in real time, and about every second the system is asked again. Nothing above changes its meaning, so a player
needs no other code for it; `no_device` is there to tell the user. What the lost device had not yet played, about one
buffer, may never be heard. `open` returns within about half a second; a system that takes longer is waited for in the
background, and the position stands still or the silent device plays until then.

`device_changes` counts moves to another device and returns after a loss. `underruns` counts how often the sound ran
out; the end counts once.

## Writing

- `write_f32_bytes` and `write_i16_bytes` take interleaved little-endian samples and return how many frames there was
  room for. The queue holds four device buffers, at least 200 ms.
- `drain(timeout_ms)` waits until everything written so far was heard. `close` stops at once, but
  waits for the system to let go of the device: starting a Bluetooth headset on macOS can take a second or two, so close
  on a thread of your own where that matters.
- `pause`, `flush` and `set_volume` act on what was not yet handed to the device, so within about one buffer.

| Channels | Order |
|---|---|
| 1 | mono |
| 2 | left, right |
| 3 | left, right, centre |
| 4 | left, right, back left, back right |
| 5 | left, right, centre, back left, back right |
| 6 | left, right, centre, LFE, back left, back right |
| 7 | left, right, centre, LFE, back centre, side left, side right |
| 8 | left, right, centre, LFE, back left, back right, side left, side right |

## Tests

`AudioOut::open_fake` plays on a device that moves only when told to (`fake_advance`), says how late it is before it
takes frames, and holds silence as well as sound. The rest of the code is the same.

CI has no sound card. The clock was compared with what a sound server's monitor recorded, frame by frame:

| Played through | Clock against sound |
|---|---|
| PulseAudio 17, buffers of 40, 200 and 2000 ms | within 8 ms on a busy machine, mostly under 1 ms |
| the same, player held up for 0.1 to 1 s | within 20 ms |
| the same, 10 minutes with 40 ms | within 21 ms, except next to gaps of the sound, see below |
| ALSA's `pulse` plugin | mostly within 4 ms; the plugin's delay drifted in two of ten runs, by up to 27 ms, and was 31 ms off once for a moment |
| WASAPI under Wine | within 16 ms on a quiet machine; up to 130 ms behind the sound on a busy one |

- When a busy machine keeps the sound server itself from running for a moment, the sound has a gap, and nobody can know
  of it before the server runs again. Until then the clock goes on, at most to the end of what the server held: up to
  30 ms ahead of the sound with a buffer of 40 ms, and once 41 ms behind it. In two runs of 10 minutes 256 of 517790
  readings were more than 20 ms off. It does not add up: after 100 stops in a row the clock was as right as after one.
  This was a server without a sound card, whose sound stops when the machine does.
- On macOS, Core Audio's own times were checked, not the sound in the air.
- PipeWire: no verdict. It plays, but the recorder's own times were too far off there to measure the clock.
- Not tried: a real Windows machine, Bluetooth headsets, sound cards on Linux. ALSA knows no order for 7 channels, so
  there they go out as they come.
