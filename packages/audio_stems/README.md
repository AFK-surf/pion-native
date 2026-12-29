# audio_stems

[中文说明](README.zh.md) · [Every type and function](API.md)

Takes music apart on the user's own Mac: a song goes in, the voice and the instruments come out, each as a sound of its own. Two models do that on the graphics processor. There is no Python in it, and it needs no network.

| Model | What comes out | It works at | Its file |
| --- | --- | --- | --- |
| Leap Xe Vocal | `vocals`, `instrumental` | 44,100 Hz | 267 MB |
| SubRoformer Perceptual | `vocals`, `bass`, `drums`, `other` | 48,000 Hz | 415 MB |

| You want to | Use |
| --- | --- |
| Take a song apart, without a program of your own | [`examples/stems`](#start) |
| Open a model, and see which one it is | `Model::open`, `Model::info` |
| Begin | `Model::start` |
| Send sound | `Job::send`, while `Job::wants_sound` says so; at last `Job::end` |
| Take what came out | `Job::next` |
| Show how far it is | `Job::progress` |
| Stop | `Job::cancel` from any thread; `Job::close` also waits until the engine has stopped |

It takes a Mac with one of Apple's processors and macOS 11 or later. A program with this package can also be built for Intel Macs, Linux, Windows, iOS and Android, with [two more tables](#in-your-own-program) in its `pion.toml`. There `Model::open` says `Unsupported`, whatever the file is.

## Start

1. Install [Pion](https://github.com/AFK-surf/pion), and before it Apple's command line tools (`xcode-select --install`). Pion compiles itself, which takes a minute or two:

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion
   (cd pion && sh scripts/install.sh)
   export PATH="$HOME/.pion/bin:$PATH"
   ```

2. Get this repository. The program is in it:

   ```sh
   git clone --depth 1 https://github.com/AFK-surf/pion-native
   ```

3. Load the models down, or the one that you want. They do not come with this package; see [what their authors allow](#licences):

   ```sh
   curl -fL --retry 5 -o leap.ckpt https://huggingface.co/pcunwa/BS-Roformer-Leap/resolve/4e47d6662ae82eaa8b4ac4329fe66099a843b48e/Xe/bs_leap_xe_voc.ckpt
   curl -fL --retry 5 -o subroformer.safetensors https://huggingface.co/archimickey/SubRoformer/resolve/52aec5eb034f06b897421de603b09622d83a9548/checkpoints/subroformer_base_4stem_1400000_ema_perceptual_finetuned_200000.safetensors
   ```

4. Take a song apart. Any file will do that FFmpeg can read, a film too. FFmpeg and the engine come along by themselves, 10 MB the first time:

   ```sh
   pionc run --release pion-native/packages/audio_stems/examples/stems -- song.mp3 out leap.ckpt subroformer.safetensors
   ```

Now `out` has six files, each as long as the song: `leap-vocals.wav` and `leap-instrumental.wav`, and `subroformer-vocals.wav`, `subroformer-bass.wav`, `subroformer-drums.wav` and `subroformer-other.wav`. With one model on the command line there are only its own. They hold 32-bit floats, since a stem may be louder than the song, and as 16 bits its peaks would be cut off.

Each model hears the song itself. With `--chain` SubRoformer hears `leap-instrumental.wav` in its place, so that its bass, drums and the rest come from a song without the voice that Leap found:

```sh
pionc run --release pion-native/packages/audio_stems/examples/stems -- --chain song.mp3 out leap.ckpt subroformer.safetensors
```

## In your own program

It is not in the default index, so name this one:

```sh
pionc add audio_stems --registry https://github.com/AFK-surf/pion-native.git
```

Allow the C code of the package and its engine: add this to `pion.toml`. Without it every build ends with `E_EXTERNAL_NATIVE_DENIED`.

```toml
[native]
allow_deps = ["audio_stems"]
```

There is an engine for Apple's processors alone. A program that is built for other systems too says so, or its builds for them end with `E_PREBUILT_SELECT`:

```toml
[link.dep.audio_stems]
prebuilt = "none"

[link.dep.audio_stems.arm64_apple]
prebuilt = "default"
```

Open a model with `audio_stems::Model::open(path)`. One thread is enough for all the rest:

```pion
/// Sends a sound through a model: asks `more` for the next piece of it, and hands on what comes out.
fn separate(
  model : audio_stems::Model,
  more : () -> Result[Option[Bytes], String],
  take : (audio_stems::Piece) -> Result[Unit, String],
) -> Result[Unit, String] {
  let job = of_model(model.start())?
  let mut has_ended = false
  while true {
    while !has_ended && job.wants_sound() {
      match more()? {
        Some(pcm) => of_model(job.send(pcm))?
        None => {
          of_model(job.end())?
          has_ended = true
        }
      }
    }
    match of_model(job.next())? {
      Piece(p) => take(p)?
      Nothing => ()
      End => break
    }
  }
  of_model(job.close())
}
```

`more` gives the sound in pieces of any length, and `None` at its end. `take` gets a `Piece` at a time: `p.stems` has one `Bytes` for each name in `model.info().stems`. `of_model` turns an error into text. The whole program, which reads any music file and writes WAV files, is [`examples/stems`](examples/stems/src/main.pion).

## Sound

- What goes in and what comes out are 32-bit floats, little-endian, left and right in turn. A sound with one channel is sent as both.
- **The rate has to be that of the model** (`model.info().sample_rate`). A sound at any other one has to be changed first, as below.
- All stems have exactly as many samples as were sent, and begin where the sound begins.
- `instrumental` is the sound without `vocals`, sample for sample, so the two add up to it again. The four of SubRoformer are found one by one, and add up to nearly the same.
- Leap gives out 10 seconds of music at a time and SubRoformer half a second. Before the first piece comes Leap needs 20 seconds of sound, or its end, and SubRoformer 2.
- As long as you send only while `wants_sound` says so, the length of a song does not matter for the memory.

The package `ffmpeg` reads a file at the rate that a model wants:

```pion
/// The sound of `path`, whatever it is in, as 32-bit floats in two channels, `rate` samples a second.
fn open_sound(path : String, rate : Int) -> Result[Sound, ffmpeg::FfmpegError] {
  let options = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), video: false, sample_format: ffmpeg::SampleFormat::F32 }
  let reader = ffmpeg::Reader::open(path, options)?
  let info = reader.info()?
  let stream = match info.audio {
    Some(i) => info.streams[i]
    None => return Err(ffmpeg::FfmpegError::NoStream)
  }
  let steps : Array[String] = []
  if stream.channels == 1 {
    steps.push("pan=stereo|c0=c0|c1=c0") // left to itself FFmpeg makes both 3 dB quieter
  } else if stream.channels > 2 {
    steps.push("aformat=channel_layouts=stereo")
  }
  if stream.sample_rate != rate {
    // Eight times as long as FFmpeg's usual filter, which already takes something away from 17 kHz on. This one leaves
    // 95 % of what the lower one of the two rates can hold as it is. FFmpeg counts `cutoff` from the new rate.
    let lower = if stream.sample_rate < rate { stream.sample_rate.to_double() / rate.to_double() } else { 1.0 }
    steps.push("aresample=\{rate}:filter_size=256:cutoff=\{0.975 * lower}:kaiser_beta=10")
  }
  let graph = ffmpeg::Filter::open(
    if steps.is_empty() { "anull" } else { steps.join(",") },
    [ffmpeg::audio_input(stream.sample_rate, stream.channels, sample_format=ffmpeg::SampleFormat::F32)],
    sample_format=ffmpeg::SampleFormat::F32,
  )?
  let us = info.duration_us.unwrap_or(0L)
  Ok(Sound::{ reader, graph, length: us / 1000L * rate.to_int64() / 1000L })
}
```

Between 44,100 and 48,000 Hz, either way, this filter changes nothing that can be heard: up to 20.5 kHz it is flat within 0.0001 dB, and nothing is folded back above −104 dB. `Sound::next`, which hands the sound on, stands [beside it](examples/stems/src/sound.pion).

## As the authors' programs do it

What comes out is what the authors' own programs give, when they calculate with 64 bits: over whole files the difference is at most 0.002 % of the stem itself, and 0.01 % where a stem is as good as silent (−85 dB and below). Every song is cut and joined again as they do it, so there is no seam and no silent end.

Those programs calculate with 32 bits by default. Then Leap turns the rounding of its own first step up into a noise, up to 3 % of the voice, wherever a song has nothing above some 16 kHz, as many compressed files do. This package has not got that noise. With a lossless recording all of them agree again. [`bench/`](bench/README.md) has every number, and how to measure them again.

## How long it takes

| One minute of music on | Leap | SubRoformer |
| --- | ---: | ---: |
| M5 Max, 40 graphics cores | 17 s | 17 s |
| M5 Pro, 20 graphics cores | 37 s | 40 s |
| M5 Pro, 16 graphics cores | 43 s | 52 s |
| M4, 10 graphics cores | **119 s** | **92 s** |

- **An M4 is slower than the music**: for one minute of it Leap takes two there, and SubRoformer one and a half. Nobody has measured an M1, M2 or M3.
- These are the times of the whole program, from reading the file to writing the stems, on Macs that had other work as well.
- On the M5 Pro with 20 graphics cores, PyTorch takes 1.7 times as long for a block of Leap, and 1.5 times for one of SubRoformer.
- **The very first start** on a Mac takes 2 to 7 seconds more, once: the system prepares the engine's programs for the graphics processor.
- The program took at most 0.7 GB of memory with Leap, 0.9 GB with SubRoformer and 1.4 GB with both.
- Several jobs may be under way at once. The engine takes one block after the other, whoever it is from, so together they take as long as one behind the other.
- The library adds 1.1 MB to a program.

## Threads

Each job works in a thread of its own. `Job::next` waits until something came out, at most `timeout_ms`; with `timeout_ms=0`, and in `send`, `wants_sound`, `progress` and `cancel`, nothing waits. `Model::open` reads the whole file, which takes up to some seconds, so in a program with a window it belongs on another thread. `Job::close` waits until the engine has stopped: at most 0.15 s on an M5 Pro, and 0.4 s on an M4.

## The models

| | File | SHA-256 |
| --- | --- | --- |
| Leap Xe Vocal | [`Xe/bs_leap_xe_voc.ckpt`](https://huggingface.co/pcunwa/BS-Roformer-Leap/tree/4e47d6662ae82eaa8b4ac4329fe66099a843b48e/Xe) of `pcunwa/BS-Roformer-Leap` | `b739c1d2d87a81cd3dd3844ed9ad0bd678708c7a0a761a03a1aaff9af79a096d` |
| SubRoformer Perceptual | [`checkpoints/subroformer_base_4stem_1400000_ema_perceptual_finetuned_200000.safetensors`](https://huggingface.co/archimickey/SubRoformer/tree/52aec5eb034f06b897421de603b09622d83a9548/checkpoints) of `archimickey/SubRoformer` | `7b3a681353a343dd5248bc7cc9dff4bd99b0b1cff37ff2fe534ce01c0c63c9d8` |

- **A model's file need not be trusted.** A `.ckpt` is a program for Python, which can do anything when PyTorch opens it. This package does not carry it out: it reads the list of tensors in it, by a list of the few things that may stand there, and refuses all else.
- A file must have every part of its network in the right size, no other part, and only finite numbers, and the filters of SubRoformer must lie within the sound. One that broke off, or that belongs to another model, is `BadModel`, with the reason. So a model with the same network that somebody trained on opens as well; how good it is nobody here has tried.
- Files with 16-bit numbers and the GGUF files that others offer are refused.

## What the errors mean

| | What it means |
| --- | --- |
| `NoFile` | There is no such file, it cannot be read, or it is no regular file |
| `BadModel` | The file is none of the two models, or a part of it is missing or damaged. The text says what |
| `Unsupported` | This is no Mac with one of Apple's processors |
| `NoGpu` | The graphics processor cannot do it, as in a virtual machine |
| `Engine` | The graphics processor gave up, mostly for want of memory |
| `NoMemory` | The system gave no memory |
| `InvalidArg` | An argument that cannot be: an empty path, half a sample, a sample that is no number |
| `Ended` | Sound was sent after `end` |
| `Cancelled` | `cancel` was called |
| `Closed` | Another thread is closing it |
| `BadHandle` | It is closed already |
| `TableFull` | 64 models and jobs are open at once |
| `Other` | A number that this version does not know |

## What was tried on which system

| System | Tried | Not tried |
| --- | --- | --- |
| Mac, M5 Pro, macOS 27.2.1 and 27.3 | Whole files against the authors' programs, both models in one program, and beside `whisper` in the same process | |
| Mac, M5 Max, macOS 27.0.1 | Two short files against the authors' programs, one for each model and at the other rate, both models in one program, and one minute of music | Longer files |
| Mac, M4, macOS 27.2 | The same as on the M5 Max | Longer files |
| Mac, M1 to M3 | Nothing on a real one. They take the same way through the engine as the M4, which was also held against the authors' programs on the M5 Pro | All of it |
| macOS 11 to 26 | That the engine's shaders compile in the version of Metal's language that each of them has | To run anything on them |
| Linux | Everything around the engine, with one that only plays its part | The engine: there is none |
| Windows, iOS, Android, Intel Macs | A small program was built for each. Under Wine and under Rosetta it says `Unsupported`, as it should | To run it on a real one |

CI has no Mac with a graphics processor that can do this. So it tests all but the engine, and the engine is tried by hand ([how](bench/README.md)).

## Shipping it

```sh
pionc build --release -o dist/stems pion-native/packages/audio_stems/examples/stems
```

This puts the engine's library, those of FFmpeg and a folder `licenses/` beside the program. All of it ships with the program, and the user installs nothing. The models are not in it.

## Licences

This package is MIT, and so is ggml, which the engine contains; its archive has a folder `licenses/`, which belongs into your program's notices.

- **SubRoformer** is MIT, its weights too.
- **Leap Xe names no licence.** So this package neither contains it nor passes it on, and neither may a program that uses it: ask its author, or let the user load it down.

The engine loads no code at run time and reads no environment variables. It sets one for the whole program when the first model is opened, `AGX_RELAX_CDM_CTXSTORE_TIMEOUT`, so that macOS does not break off what keeps the graphics processor busy for long.
