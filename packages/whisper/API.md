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
  /// Threads of the processor, 1 to 256. 0 takes `default_threads()`. More are often slower, and all there are can be ten
  /// times slower, since each waits for the last.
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
