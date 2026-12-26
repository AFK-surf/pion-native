# whisper

[中文说明](README.zh.md) · [Every type and function](API.md)

Speech to text on the user's own machine: sound in, sentences with their times out. It calls [whisper.cpp](https://github.com/ggml-org/whisper.cpp) 1.9.6 and needs neither FFmpeg nor a network.

| You want to | Use |
| --- | --- |
| Load a model | `Model::open` |
| Look at a model that was just loaded down | `check_model` |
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

1. Add the package to your project:

   ```sh
   pionc add whisper --registry https://github.com/AFK-surf/pion-native.git
   ```

2. Get the engine, a library that your program ships. `fetch.sh` lies in [`engine/`](engine/README.md) of this package and checks what it loads:

   ```sh
   sh engine/fetch.sh linux-x86_64 whisper-libs
   ```

3. Say so at the end of `pion.toml`, and put the library into `lib/` beside the program (on Windows: beside the program itself):

   ```toml
   [native]
   allow_deps = ["whisper"]

   [link.linux]
   search_paths = ["whisper-libs/lib"]
   rpaths = ["$ORIGIN/lib"]

   [link.macos]
   search_paths = ["whisper-libs/lib"]
   rpaths = ["@executable_path/lib"]

   [link.windows]
   search_paths = ["whisper-libs/lib"]
   ```

4. Load down a [model](#models). `tiny-q5_1` is enough to try:

   ```sh
   curl -LO https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-tiny-q5_1.bin
   ```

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
  burn(from, to + ".srt", to)? // `to` is absolute: a filter opens no other path
  Ok(cues.length())
}
```

The whole program, with `film` and `speech`, which turn the errors of both packages into text, and with `burn`, which draws the subtitles, is [`e2e/docs`](e2e/docs/src/main.pion).

## Sound

- 16,000 samples a second, one channel, signed 16 bits, little-endian. Pieces may have any length.
- Two minutes of sound are heard at a time, so the first sentences come once two minutes were sent, or after `end`. What is said across that border is heard again as a whole: nothing is cut or doubled there.
- `send` waits while two minutes of sound wait already. It never waits for `next`: sentences are kept without a limit, so one thread may send everything first and then take them.
- Times count from the first sample sent, in microseconds. They never go back and do not overlap. Whisper itself is right to about half a second.
- Whisper invents words where nobody speaks. Sentences in full silence (below -60 dB) are dropped, and long ones in the last moment of the sound; over music or noise some may stay.

## Threads

Each job hears in a thread of its own. `send`, `next` and `close` may wait; `try_send` and `next` with `timeout_ms=0`, `progress` and `cancel` never do, so they can be called where nothing may block, such as the loop of `aio`. `Model::open` reads the whole file twice and belongs on another thread there.

The first time a program opens a model on a Mac, the system translates the code for the graphics card: about 5 seconds, also with `gpu=false`. It keeps the result, so later it takes 0.1 seconds with `tiny-q5_1`.

`threads` is how many the engine calculates with. The default is half of what the processor can run at once, at least 1 and at most 4. **Do not take all there are**: each thread waits for the slowest one, and on a machine that does anything else, that made it nine times slower:

| One minute of Chinese with `base` | Seconds |
| --- | --- |
| Mac with 15 cores, 4 threads | 0.8 |
| The same, 15 threads | 7.3 |
| Linux with 4 cores, 2 threads | 5.0 |
| The same, 4 threads | More than 100, then stopped |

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

`base` makes many mistakes in Chinese. Take `small` or larger.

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

## Licences

This package is MIT. The engine contains whisper.cpp (MIT); its archive has a folder `licenses/`, which belongs into your program's notices. The table for simplified Chinese is made from OpenCC (Apache-2.0, [`native/OpenCC-LICENSE.txt`](native/OpenCC-LICENSE.txt)). OpenAI's models are MIT.

The engine loads no code at run time and reads no environment variables.
