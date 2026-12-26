# whisper: every public type and function

<!-- Written from src/ by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, with examples: [README.md](README.md), [中文说明](README.zh.md).

## What there is

- **[Errors](#errors)**
  - Types: [`WhisperError`](#whispererror)
  - `WhisperError`: [`status`](#whispererrorstatus), [`message`](#whispererrormessage)

- **[Models](#models)**
  - Types: [`Model`](#model), [`ModelInfo`](#modelinfo)
  - Functions: [`check_model`](#check_model)
  - `Model`: [`open`](#modelopen), [`info`](#modelinfo-1), [`close`](#modelclose)

- **[Hearing](#hearing)**
  - Types: [`Options`](#options), [`Sentence`](#sentence), [`Next`](#next), [`Progress`](#progress), [`Job`](#job)
  - Functions: [`options`](#options-1), [`default_threads`](#default_threads)
  - `Model`: [`start`](#modelstart)
  - `Job`: [`send`](#jobsend), [`try_send`](#jobtry_send), [`end`](#jobend), [`next`](#jobnext), [`progress`](#jobprogress), [`cancel`](#jobcancel), [`close`](#jobclose)

- **[Loading models down](#loading-models-down)**
  - Types: [`DownloadError`](#downloaderror), [`KnownModel`](#knownmodel)
  - Functions: [`known_models`](#known_models), [`download_size`](#download_size), [`download_model`](#download_model), [`delete_model`](#delete_model)
  - Constants: [`MODELS_URL`](#models_url), [`MIRROR_URL`](#mirror_url)
  - `DownloadError`: [`message`](#downloaderrormessage)

## Errors

### `WhisperError`

```pion
pub enum WhisperError {
  /// An argument that cannot be: an empty path, half a sample, more than 256 threads.
  InvalidArg
  /// `close` is under way in another thread.
  Closed
  /// It was closed.
  BadHandle
  /// The engine library is of another version than this package. Take the one that `engine/prebuilt.tsv` names.
  Unsupported
  NoMemory
  /// 64 models and jobs are open at once.
  TableFull
  /// There is no such file, it cannot be read, or it is no regular file.
  NoFile
  /// The file is something else: no model for whisper.cpp, or one of a kind that is not supported.
  NotAModel
  /// A model of which a part is missing or wrong. Load it down again.
  Damaged
  /// A sound model, but none of the known ones. `other=true` allows it.
  UnknownModel
  /// There is no such language, or the model knows English alone.
  Language
  /// The engine gave up, mostly for want of memory.
  Engine
  /// `cancel` was called.
  Cancelled
  /// `end` was called before.
  Ended
  Other(Int)
}
```

### `WhisperError::status`

```pion
pub fn WhisperError::status(self : WhisperError) -> Int
```

The native number of this error.

### `WhisperError::message`

```pion
pub fn WhisperError::message(self : WhisperError) -> String
```

A short English description.

## Models

### `Model`

```pion
pub struct Model
```

A model in memory. `Send`; copies are the same model. Several jobs can run on it at once. It closes when nobody has it any more, neither the program nor a job.

### `check_model`

```pion
pub fn check_model(path : String, other : Bool = false) -> Result[Unit, WhisperError]
```

Is this file a model that `Model::open` takes? Reads all of it and loads nothing. For a file that was just loaded down.

### `Model::open`

```pion
pub fn Model::open(path : String, other : Bool = false, gpu : Bool = true) -> Result[Model, WhisperError]
```

Loads a model in the format of whisper.cpp (`ggml-*.bin`). The file need not be trusted: all of it is checked before the engine sees any. Nobody may write to it meanwhile, so load it down elsewhere and rename it when it is whole.

`other`: also one that is not among the known models, by its SHA-256. It has to have the shape of a Whisper model, with every part whole and only finite numbers; what it answers is its own affair.

`gpu`: use the graphics card where there is one for it (Metal on Apple's systems). Without one the processor does it.

Reads the whole file twice, which takes seconds for the large ones, so do it on a thread of its own where that matters. The first time a program does it on a Mac takes about 5 seconds more, whatever `gpu` says.

### `ModelInfo`

```pion
pub val struct ModelInfo {
  /// The name of a known model (`base-q5_1`), or empty.
  pub name : String
  /// It knows all languages and can translate. Otherwise English alone.
  pub multilingual : Bool
  /// It runs on the graphics card.
  pub on_gpu : Bool
}
```

What is known of a model.

### `Model::info`

```pion
pub fn Model::info(self : Model) -> Result[ModelInfo, WhisperError]
```

### `Model::close`

```pion
pub fn Model::close(self : Model) -> Result[Unit, WhisperError]
```

Lets go of the model now. Jobs that run go on, and its memory is free once the last of them is closed.

## Hearing

### `Options`

```pion
pub val struct Options {
  /// The code of the language: `en`, `zh`, `ja`, `de`. Empty: found out from the sound, anew every two minutes or so. Name
  /// it when you know it: a wrong guess spoils all the text.
  pub language : String
  /// Chinese in simplified characters, whatever the model writes. Other languages stay as they are.
  pub simplified : Bool
  /// Into English. The large models that end in `turbo` cannot do it and go on in the language they hear.
  pub translate : Bool
  /// Text as it could stand before the sound begins, at most 4096 bytes: names and words of the trade, spelled as they
  /// should come out.
  pub prompt : String
  /// Threads of the processor, 1 to 256. 0 takes `default_threads()`, which is right for one recording, and for any number of
  /// them on a graphics card. When the processor hears several at once, divide the cores among them, down to 1 each.
  pub threads : Int
}
```

How to hear. Make one with `options`.

### `options`

```pion
pub fn options() -> Options
```

The language is found out, the text stays as the model writes it.

### `default_threads`

```pion
pub fn default_threads() -> Int
```

Half of what the processor can run at once, at least 1 and at most 4.

### `Sentence`

```pion
pub val struct Sentence {
  /// From the first sample that was sent.
  pub start_us : Int64
  pub end_us : Int64
  /// Never empty, without spaces at its ends.
  pub text : String
}
```

One sentence, or a part of a long one.

### `Next`

```pion
pub enum Next {
  Sentence(Sentence)
  /// None within the time.
  Nothing
  /// All that was sent is heard.
  End
}
```

### `Progress`

```pion
pub val struct Progress {
  /// How much sound was sent.
  pub sent_us : Int64
  /// How much of it is heard. Never goes back.
  pub done_us : Int64
  /// The language, `zh` for example, once the first sentence is there.
  pub language : String
}
```

### `Job`

```pion
pub struct Job
```

One stream of sound that becomes text. `Send`; copies are the same job. It hears in a thread of its own, so nothing here takes longer than the time it is given. It closes when nobody has it any more.

### `Model::start`

```pion
pub fn Model::start(self : Model, options : Options) -> Result[Job, WhisperError]
```

Begins to hear.

### `Job::send`

```pion
pub fn Job::send(self : Job, pcm : Bytes) -> Result[Unit, WhisperError]
```

Sends sound: signed 16-bit samples, 16,000 a second, one channel. Pieces of any length. Two minutes of it wait at most; while there is no room this waits, but never for `next`: sentences wait without a limit.

### `Job::try_send`

```pion
pub fn Job::try_send(self : Job, pcm : Bytes, timeout_ms : Int = 0) -> Result[Int, WhisperError]
```

`send` that waits at most `timeout_ms` for room, by default not at all. The number of samples that were taken, from the beginning of `pcm`.

### `Job::end`

```pion
pub fn Job::end(self : Job) -> Result[Unit, WhisperError]
```

The sound is over. Without this the last sentences do not come.

### `Job::next`

```pion
pub fn Job::next(self : Job, timeout_ms : Int = -1) -> Result[Next, WhisperError]
```

The next sentence, in the order they were said. Waits at most `timeout_ms`, by default until there is one, and with 0 not at all.

The first comes once two minutes of sound were sent, or all of it.

### `Job::progress`

```pion
pub fn Job::progress(self : Job) -> Result[Progress, WhisperError]
```

### `Job::cancel`

```pion
pub fn Job::cancel(self : Job) -> Result[Unit, WhisperError]
```

Stops soon, from any thread, and waits for nothing. Calls that wait end with `Cancelled`, as all later ones do, and sentences that nobody took are lost.

### `Job::close`

```pion
pub fn Job::close(self : Job) -> Result[Unit, WhisperError]
```

Cancels, waits for the job's thread to stop and frees its memory. The engine finishes the step it is at, which takes less than a second as a rule, and longer with a large model on a slow processor.

## Loading models down

### `MODELS_URL`

```pion
pub let MODELS_URL : String = "https://huggingface.co/ggerganov/whisper.cpp/resolve/5359861c739e955e79d9a303bcbc70fb988958b1"
```

Where the models come from unless `from` says otherwise: https://huggingface.co/ggerganov/whisper.cpp as it was when this package took their checksums.

### `MIRROR_URL`

```pion
pub let MIRROR_URL : String = "https://hf-mirror.com/ggerganov/whisper.cpp/resolve/5359861c739e955e79d9a303bcbc70fb988958b1"
```

Where they come from when Hugging Face cannot be reached: the same files of the same day from https://hf-mirror.com, a mirror that others run and that is much used in China.

### `DownloadError`

```pion
pub enum DownloadError {
  /// None of `known_models()` is called that.
  NoSuchModel
  /// No connection, or it broke. What came is kept, and the next call goes on from there. The text says more.
  Network(String)
  /// The server answered with this HTTP status, 404 for example.
  Refused(Int)
  /// The folder cannot be written, the disk is full, or another program is at it. The text says more. What came before the
  /// disk was full is kept; `delete_model` deletes it.
  Disk(String)
  /// All of it came, but it is not that model. It is deleted.
  Damaged
  /// `stop` was used. What came is kept.
  Cancelled
}
```

### `DownloadError::message`

```pion
pub fn DownloadError::message(self : DownloadError) -> String
```

A short English description.

### `KnownModel`

```pion
pub val struct KnownModel {
  /// `tiny-q5_1`, `large-v3-turbo-q5_0`.
  pub name : String
  /// The length of its file.
  pub bytes : Int64
}
```

A model that `download_model` can fetch.

### `known_models`

```pion
pub fn known_models() -> Array[KnownModel]
```

All that can be fetched by name.

### `download_size`

```pion
pub fn download_size(world : World, name : String, dir : String = "") -> Result[Int64, DownloadError]
```

How many bytes `download_model` would still have to load, to ask the user first: 0 when the model is there, less than its whole length when a part of it is. Touches no network.

### `download_model`

```pion
pub fn download_model(
  world : World,
  name : String,
  dir : String = "",
  from : String = "",
  on_progress : (Int64, Int64) -> Unit = fn(_ : Int64, _ : Int64) -> Unit { () },
  stop : Option[fetch::Abort] = None,
  on_mirror : (String) -> Unit = fn(_ : String) -> Unit { () },
) -> Result[String, DownloadError]
```

The file of a known model (`tiny-q5_1`), for `Model::open`. The first time it is loaded down, which takes the network and as many bytes as `download_size` says; from then on it is there, and no network is needed.

What comes is checked by its SHA-256, and deleted when it is wrong. When the connection breaks it is tried again as long as that brings anything; after an error the next call goes on where this one ended. Two programs, or threads, that want the same model load it once: one waits for the other. Blocks all the while, so call it in a thread of its own.

`dir`: the folder for the models, made if need be. By default all programs of a user share `pion-whisper` in the system's folder for caches: `~/.cache` on Linux, `~/Library/Caches` on Apple's systems, `%LocalAppData%` on Windows. A program for Android has to name one.

It comes from Hugging Face (`MODELS_URL`). Where that does not answer for some seconds, or the connection breaks and cannot be made anew, the rest comes from a mirror (`MIRROR_URL`); an answer such as 404 does not lead there.

`from`: the only server to ask instead of these two, as an address to which `/ggml-<name>.bin` is added, with or without a `/` at its end. It has to have the same files, and need not be trusted. `from=MODELS_URL` keeps to Hugging Face.

`on_progress` gets the bytes that are there and the bytes of the whole model, a few times for each megabyte.

`stop`: `fetch::abort_cancel` ends this from another thread, at once as a rule.

`on_mirror` is called once when it turns to the mirror, with the mirror's address, to tell the user.

### `delete_model`

```pion
pub fn delete_model(world : World, name : String, dir : String = "") -> Result[Unit, DownloadError]
```

Deletes the file of a known model, and what there is of one that is not whole. For a user who wants the space back, or when `Model::open` finds the file `Damaged`: then `download_model` loads it anew.
