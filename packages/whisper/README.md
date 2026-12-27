# whisper

[中文说明](README.zh.md) · [Every type and function](API.md)

Speech to text on the user's own machine: sound in, sentences with their times out. It calls [whisper.cpp](https://github.com/ggml-org/whisper.cpp) 1.9.6 and needs no FFmpeg, and a network only to load a model down.

| You want to | Use |
| --- | --- |
| Get a model by its name | `download_model`; `download_size` says beforehand how large it is |
| Open a model | `Model::open` |
| Look at a model that came some other way | `check_model` |
| Begin to hear | `Model::start`, with `Options` |
| Send sound | `Job::send`, or `Job::try_send`, which does not wait; at last `Job::end` |
| Take the sentences | `Job::next` |
| Show how far it is | `Job::progress` |
| Stop | `Job::cancel` from any thread; `Job::close` also waits until its thread is gone |

| System | Runs on | Adds to the program |
| --- | --- | --- |
| macOS, arm64 | Metal, or the processor | 3.7 MB |
| iOS, arm64 | Metal, or the processor | 3.6 MB |
| Windows, x86-64 | The processor | 5.5 MB |
| Linux, x86-64 | The processor | 2.6 MB |
| Linux, arm64 | The processor | 2.2 MB |
| Android, arm64 | The processor | 2.0 MB |

There is no library for Macs with an Intel processor. A model comes on top.

## Start

First, once for each computer:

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
   pionc add whisper --registry https://github.com/AFK-surf/pion-native.git
   ```

3. Allow the C code of the package and its engine: add this to the end of `pion.toml`. Without it every build ends with `E_EXTERNAL_NATIVE_DENIED`.

   ```toml
   [native]
   allow_deps = ["whisper"]
   ```

4. Put this into `src/main.pion`. It prints what is said in a WAV file, each sentence with its times:

   ```pion
   import "whisper"

   /// The samples of a WAV file with 16,000 samples a second, one channel and 16 bits.
   fn samples(wav : Bytes) -> Result[Bytes, String] {
     if wav.length() < 12 || wav.slice(0, 4).to_string() != "RIFF" {
       return Err("this is no WAV file")
     }
     let mut at = 12 // a WAV file is a row of parts: a name, a length, what is in it
     let mut right = false
     while at + 8 <= wav.length() {
       let name = wav.slice(at, at + 4).to_string()
       let size = wav.read_u32_le(at + 4).to_int64()
       let left = (wav.length() - at - 8).to_int64()
       let length = if size < left { size.to_int() } else { left.to_int() }
       if name == "fmt " && length >= 16 {
         right = wav.read_u16_le(at + 8).to_int() == 1 && wav.read_u16_le(at + 10).to_int() == 1 && wav.read_u32_le(at + 12).to_int64() == 16000L && wav.read_u16_le(at + 22).to_int() == 16
       }
       if name == "data" {
         return if right { Ok(wav.slice(at + 8, at + 8 + length / 2 * 2)) } else { Err("the sound has to be 16,000 Hz, one channel, 16 bits") }
       }
       if size > left { break }
       at = at + 8 + length + length % 2
     }
     Err("no sound in this file")
   }

   fn hear(world : World, model_file : String, pcm : Bytes) -> Result[Unit, whisper::WhisperError] {
     let model = whisper::Model::open(model_file)?
     let job = model.start(whisper::options())?
     job.send(pcm)?
     job.end()?
     while true {
       match job.next()? {
         Sentence(s) => io_println(world, "\{s.start_us / 1000L} ms to \{s.end_us / 1000L} ms: \{s.text}")
         Nothing => ()
         End => break
       }
     }
     job.close()?
     model.close()
   }

   pub fn main(world : World) -> Int {
     let args = world_args(world)
     if args.length() != 3 {
       io_eprintln(world, "usage: hear MODEL SOUND.wav")
       return 2
     }
     let wav = match fs_read_bytes(world, args[2]) {
       Ok(b) => b
       Err(e) => {
         io_eprintln(world, args[2] + ": " + e)
         return 1
       }
     }
     let pcm = match samples(wav) {
       Ok(p) => p
       Err(e) => {
         io_eprintln(world, args[2] + ": " + e)
         return 1
       }
     }
     // It comes over the network the first time, and is there from then on.
     match whisper::download_size(world, args[1]) {
       Ok(0L) | Err(_) => ()
       Ok(bytes) => io_eprintln(world, "loading \{bytes / 1000000L} MB down")
     }
     let model = match whisper::download_model(world, args[1]) {
       Ok(path) => path
       Err(e) => {
         io_eprintln(world, args[1] + ": " + e.message())
         return 1
       }
     }
     match hear(world, model, pcm) {
       Ok(_) => 0
       Err(e) => {
         io_eprintln(world, e.message())
         1
       }
     }
   }
   ```

5. Load down something to hear. `jfk.wav` is 11 seconds of a speech in English:

   ```sh
   curl -fLO --retry 5 https://cdn.jsdelivr.net/gh/ggml-org/whisper.cpp@96ec4d9823e9d0211944172da35f9f29134af990/samples/jfk.wav
   ```

6. Run it. The first time, `pionc` loads down the engine for your system, about 1 MB, and the program its [model](#models), 32 MB. `tiny-q5_1` is enough to try:

   ```sh
   pionc run . -- tiny-q5_1 jfk.wav
   ```

   This prints (another processor may put a comma or a time a little differently):

   ```text
   0 ms to 10600 ms: And so my fellow Americans, ask not what your country can do for you, ask what you can do for your country.
   ```

To hear something of your own, make such a WAV file of it first, with the `ffmpeg` program for one:

```sh
ffmpeg -i film.mp4 -ar 16000 -ac 1 -c:a pcm_s16le sound.wav
```

A program that reads the sound of films itself is [below](#subtitles-for-a-film). For Chinese, see [Chinese](#chinese).

## Shipping it

```sh
pionc build -o dist/hear .
```

This puts the library of the engine and a folder `licenses/` beside the program. Both ship with it; the user installs nothing.

- **iOS**: `pionc` cannot put a framework into an app, so your project brings [the engine](engine/README.md) itself and says so:

  ```toml
  [link.dep.whisper.ios]
  prebuilt = "none"
  ```

- **The same line without `.ios`** is for a program that brings an engine of its own on every system.
- **Coming from 0.1.0**: you need a `pionc` of 24 December 2026 or later; an older one passes over the new table, and the link ends with `whisper_engine` not found. Take the `search_paths` and `rpaths` for `whisper-libs` out of `pion.toml`, and the library that you copied beside the program away.

## Loading models down

`download_model` gives the file of a model for `Model::open`. The first time it loads it from Hugging Face; from then on the file is there, and no network is needed. All programs of a user share the files, in `pion-whisper` within the system's folder for caches, or in a folder that you name (`dir`).

Ask the user first, since models have between 32 MB and 3.1 GB:

```pion
/// The file of a model. Asks before it loads anything down, and tells how far it is.
fn model_file(world : World, name : String, may_load : (Int64) -> Bool) -> Result[Option[String], whisper::DownloadError] {
  let bytes = whisper::download_size(world, name)? // needs no network; 0: the model is there
  if bytes > 0L && !may_load(bytes) {
    return Ok(None)
  }
  let shown = [0L]
  let path = whisper::download_model(world, name, on_progress=fn(have, all) {
    let percent = have * 100L / all
    if percent > shown[0] {
      shown[0] = percent
      io_eprintln(world, "\{percent}%")
    }
  })?
  Ok(Some(path))
}
```

- **It is checked** by the SHA-256 that this package knows, and deleted when it is wrong. So the server need not be trusted.
- **Where Hugging Face does not answer for 5 seconds** or cannot be reached, as in mainland China, the model comes from <https://hf-mirror.com>, a mirror that others run; so that server learns the user's address too. `on_mirror` is called when it does, to tell the user. `from` names the only server to ask instead: `from="https://hf-mirror.com/ggerganov/whisper.cpp/resolve/main"` goes there at once, `from=whisper::MODELS_URL` keeps to Hugging Face, and your own server with the same files will do as well.
- **When the connection breaks** it goes on where it was, by itself as long as anything comes, else with the next call. `stop` ends it from another thread; what came is kept then, too.
- **Two programs at once** load one model once: the other waits for it.
- **It blocks**, so give it a thread of its own in a program with a window.
- It uses the proxy that the system or the environment names.
- **A sandboxed Mac app** needs the entitlement `com.apple.security.network.client`.
- **Android**: name a folder of the app with `dir`, ask for the permission `INTERNET`, and hand the `JavaVM` to `tls::tls_android_set_jvm` once; Pion's HTTPS goes through it.
- `delete_model` frees the space. Call it also when `Model::open` says `Damaged` about such a file, then load it anew.

## Subtitles for a film

With the package `ffmpeg`, which reads the film's sound:

```pion
/// What is said in a film, as subtitles.
fn hear(path : String, model_file : String, language : String) -> Result[Array[ffmpeg::Cue], String] {
  let model = speech(whisper::Model::open(model_file))? // a damaged or another file ends here
  let job = speech(model.start(whisper::Options::{ ..whisper::options(), language, simplified: true }))?
  // 16,000 samples a second in one channel, whatever the film has.
  let options = ffmpeg::ReadOptions::{ ..ffmpeg::read_options(), video: false, sample_rate: 16000, channels: 1 }
  let reader = film(ffmpeg::Reader::open(path, options))?
  let mut begin = -1L // the sound of a film may start a little after its pictures
  while true {
    match film(reader.read_frame())? {
      Some(Audio(a)) => {
        if begin < 0L {
          begin = a.pts_us
        }
        speech(job.send(a.pcm))? // waits while two minutes of sound are still to be heard
      }
      Some(_) => ()
      None => break
    }
  }
  film(reader.close())?
  speech(job.end())?
  let cues : Array[ffmpeg::Cue] = []
  while true {
    match speech(job.next())? {
      Sentence(s) => cues.push(ffmpeg::cue(begin + s.start_us, begin + s.end_us, s.text))
      Nothing => ()
      End => break
    }
  }
  Ok(cues)
}
```

These are `ffmpeg`'s own subtitles, so they can go into a `.srt` and into the pictures:

```pion
fn subtitle(from : String, model : String, language : String, to : String) -> Result[Int, String] {
  let cues = hear(from, model, language)?
  film(ffmpeg::write_subtitles(to + ".srt", cues))?
  burn(from, to + ".srt", to)?
  Ok(cues.length())
}
```

The whole program, with `film` and `speech`, which turn the errors of both packages into text, and with `burn`, which draws the subtitles, is [`e2e/docs`](e2e/docs/src/main.pion).

To draw them, a program needs [the FFmpeg that draws text](../ffmpeg/README.md#which-ffmpeg-comes-along). Nothing has to be installed: two lines in `pion.toml` choose it, as in [this program](e2e/docs/pion.toml). The letters come from [the fonts of the system](../ffmpeg/README.md#fonts-of-drawn-subtitles). To read the sound and to write the `.srt`, none of this is needed.

## Sound

- 16,000 samples a second, one channel, signed 16 bits, little-endian. Pieces may have any length.
- Two minutes of sound are heard at a time, so the first sentences come once two minutes were sent, or after `end`. What is said across that border is heard again as a whole: nothing is cut or doubled there.
- `send` waits while two minutes of sound wait already. It never waits for `next`: sentences are kept without a limit, so one thread may send everything first and then take them.
- Times count from the first sample sent, in microseconds. They never go back and do not overlap. Whisper itself is right to about half a second.
- Whisper invents words where nobody speaks. Sentences in full silence (below -60 dB) are dropped, and long ones in the last moment of the sound; over music or noise some may stay.

## Threads

Each job hears in a thread of its own. `send`, `next` and `close` may wait; `try_send` and `next` with `timeout_ms=0`, `progress` and `cancel` never do, so they can be called where nothing may block, such as the loop of `aio`. `Model::open` reads the whole file twice and belongs on another thread there.

The first time a program opens a model on a Mac, the system translates the code for the graphics card: about 5 seconds, also with `gpu=false`. It keeps the result, so later it takes 0.1 seconds with `tiny-q5_1`.

`threads` is how many the engine calculates with. The default is half of what the processor can run at once, at least 1 and at most 4. That is right for one recording, **and for any number of them on a graphics card** (a Mac's, unless `gpu=false`): fewer threads make it slower there. **When the processor hears several at once, as on a server, divide the cores among them**: with 8 cores, 2 threads for each of 4 recordings, 1 for each of 8 or more. That pays when you know beforehand how many there will be: a job keeps its number to the end, so one with a single thread has no use for the cores that others have freed. More threads than cores only make it somewhat slower, since whoever has to wait for the others sleeps.

| One minute of Chinese each with `base`, Linux with 8 cores | 1 thread each | 2 threads each | 4 threads each |
| --- | --- | --- | --- |
| 1 recording | 12.5 s | 6.9 s | 4.2 s |
| 2 at once | 12.5 s | 7.2 s | 4.5 s |
| 4 at once | 13.6 s | 8.1 s | 9.6 s |
| 8 at once | 14.8 s | 17.1 s | 18.7 s |

On x86-64 the library contains its calculations twice, for processors with and without AVX2, and chooses when it is loaded. Without AVX2 it is about nine times slower.

## Models

These 33 files of <https://huggingface.co/ggerganov/whisper.cpp> are known by their SHA-256. `large-v3-turbo` hears nearly as well as `large-v3` and is much faster, but cannot translate.

| Model | Whole | `-q8_0` | `-q5_1` or `-q5_0` | English alone |
| --- | --- | --- | --- | --- |
| `tiny` | 78 MB | 44 MB | 32 MB | `tiny.en` |
| `base` | 148 MB | 82 MB | 60 MB | `base.en` |
| `small` | 488 MB | 264 MB | 190 MB | `small.en` |
| `medium` | 1.5 GB | 823 MB | 539 MB | `medium.en` |
| `large-v3-turbo` | 1.6 GB | 874 MB | 574 MB | |
| `large-v3` | 3.1 GB | | 1.1 GB | |
| `large-v2` | 3.1 GB | 1.7 GB | 1.1 GB | |
| `large-v1` | 3.1 GB | | | |

A model is checked before the engine sees any of it, because whisper.cpp itself ends the process over a damaged one, or goes on with a part missing:

- **By default** only the known files are taken. One that was changed or cut short is `Damaged` or `UnknownModel`, any other file `NotAModel`.
- **`other=true`** takes one that you trained or converted yourself, too. It must have the numbers of a Whisper model, each part once with its right shape, only finite numbers and nothing behind the end. What it then writes is up to whoever made it.

## Chinese

Whisper writes simplified and traditional characters as it likes, often both in one film. With `simplified: true` every sentence comes in simplified ones, by the tables of [OpenCC](https://github.com/BYVoid/OpenCC): words first (乾坤 stays), then single characters. Name the language too, `language: "zh"`: then Whisper is also led to write that way with punctuation. `simplified` changes nothing in any other language, so Japanese keeps its characters.

For Chinese take `large-v3-turbo-q5_0`. `small` is the least to try, with many wrong characters that sound alike. This is what three models made of a public recording of 5 seconds, in which someone says 「欢迎大家来体验达摩院推出的语音识别模型。」:

| Model | Size | Heard (wrong characters in bold) | Mac, M5 Pro | 4 CPU cores in the cloud |
|---|---|---|---|---|
| `tiny-q5_1` | 32 MB | 欢迎大家来体验**打**摩**袁**推出的**与石**别模型。 | 1 s | 9 s |
| `small-q5_1` | 190 MB | 欢迎大家来体验**打摸**院推出的语音识别模型。 | 2 s | 50 s |
| `large-v3-turbo-q5_0` | 574 MB | 欢迎大家来体验达摩院推出的语音识别模型。 | 4 s | 92 s |

The last two columns are the seconds for one minute of sound, loading the model included, from a lecture of 70 seconds. The Mac used its GPU. The cloud machine was an Intel Xeon 8370C without one, and there `large-v3-turbo-q5_0` is slower than the speech itself.

Only these two recordings were tried, so this is no error rate. In the lecture too `large-v3-turbo-q5_0` was much the best, with whole sentences and punctuation, but it wrote the same name as 昌学卡 once and as 仓学卡 later. Check names by hand.

## What the errors mean

| | What it means |
| --- | --- |
| `NoFile` | There is no such file, it cannot be read, or it is no regular file |
| `NotAModel` | The file is something else, or a kind of model that is not supported |
| `Damaged` | A part of the model is missing or wrong. Load it down again |
| `UnknownModel` | A sound model, but none of the known ones: `other=true` allows it |
| `Language` | There is no such language, or the model knows English alone |
| `Cancelled` | `cancel` was called |
| `Ended` | Sound was sent after `end` |
| `Closed` | Another thread is closing it |
| `BadHandle` | It is closed already |
| `InvalidArg` | An argument that cannot be: half a sample, more than 256 threads |
| `TableFull` | 64 models and jobs are open at once |
| `NoMemory` | The system gave no memory |
| `Engine` | The engine gave up, mostly for want of memory |
| `Unsupported` | The engine library belongs to another version of this package |
| `Other` | A number that this version does not know |

And these are the errors of `download_model`:

| | What it means |
| --- | --- |
| `NoSuchModel` | None of `known_models()` is called that |
| `Network` | No connection, or it broke. What came is kept |
| `Refused` | The server answered with this HTTP status |
| `Disk` | The folder cannot be written, or the disk is full. What came before it was full is kept; `delete_model` deletes it |
| `Damaged` | It is not that model, and was deleted |
| `Cancelled` | `stop` was used. What came is kept |

## What was tried on which system

| System | Tried | Not tried |
| --- | --- | --- |
| Linux, x86-64 | The steps of [Start](#start), from an empty Debian 13 to the printed sentence. CI hears with `tiny-q5_1`, and makes the film with subtitles | A graphics card: it is not used there |
| Linux, arm64 | CI hears with `tiny-q5_1`, from C | From Pion |
| macOS, arm64 | The same steps with an empty home folder: on a real Mac (M5 Pro, macOS 27), and on GitHub's macOS 15, a virtual machine. CI hears there too | |
| Windows, x86-64 | The steps in [Start](#start) from an empty directory on Windows Server 2022 with MSYS2 (GCC 16.2). CI runs the Pion example with `tiny-q5_1` | |
| iOS, Android | The library was built | Hearing anything, on a real device or a simulated one |

CI hears one English recording of 11 seconds. Loading a model down is tried there on Linux, macOS and Windows with a server of its own that breaks off, refuses and gives wrong files.

## Licences

This package is MIT. The engine contains whisper.cpp (MIT); its archive has a folder `licenses/`, which belongs into your program's notices. The table for simplified Chinese is made from OpenCC (Apache-2.0, [`native/OpenCC-LICENSE.txt`](native/OpenCC-LICENSE.txt)). OpenAI's models are MIT.

The engine loads no code at run time and reads no environment variables.
