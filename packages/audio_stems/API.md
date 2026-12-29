# audio_stems: every public type and function

<!-- Written from src/ by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, with examples: [README.md](README.md), [中文说明](README.zh.md).

## What there is

- **[Errors](#errors)**
  - Types: [`StemsError`](#stemserror)
  - `StemsError`: [`message`](#stemserrormessage)

- **[Models](#models)**
  - Types: [`Model`](#model), [`ModelInfo`](#modelinfo)
  - `Model`: [`open`](#modelopen), [`info`](#modelinfo-1), [`close`](#modelclose)

- **[Separating](#separating)**
  - Types: [`Job`](#job), [`Piece`](#piece), [`Next`](#next), [`Progress`](#progress)
  - `Model`: [`start`](#modelstart)
  - `Job`: [`send`](#jobsend), [`wants_sound`](#jobwants_sound), [`end`](#jobend), [`next`](#jobnext), [`progress`](#jobprogress), [`cancel`](#jobcancel), [`close`](#jobclose)

## Errors

### `StemsError`

```pion
pub enum StemsError {
  /// An argument that cannot be: an empty path, half a sample, a sample that is no number.
  InvalidArg
  /// `close` is under way in another thread.
  Closed
  /// It was closed.
  BadHandle
  /// There is no engine for this system: it takes a Mac with one of Apple's processors.
  Unsupported
  NoMemory
  /// 64 models and jobs are open at once.
  TableFull
  /// There is no such file, it cannot be read, or it is no regular file.
  NoFile
  /// The file is none of the two models, or a part of it is missing or damaged. The text says what.
  BadModel(String)
  /// The graphics processor cannot do it, as in a virtual machine.
  NoGpu
  /// The graphics processor gave up, mostly for want of memory.
  Engine
  /// `cancel` was called.
  Cancelled
  /// `end` was called before.
  Ended
  Other(Int)
}
```

### `StemsError::message`

```pion
pub fn StemsError::message(self : StemsError) -> String
```

A short English description.

## Models

### `Model`

```pion
pub struct Model
```

A model in memory. `Send`; copies are the same model. It closes when nobody has it any more, neither the program nor a job.

### `ModelInfo`

```pion
pub struct ModelInfo {
  /// `Leap Xe Vocal` or `SubRoformer Perceptual`.
  pub name : String
  /// Samples a second of what it hears and gives: 44,100 or 48,000. Music at another rate has to be changed to this one.
  pub sample_rate : Int
  /// What it takes music apart into, in the order of `Piece::stems`: `vocals` and `instrumental`, or `vocals`, `bass`,
  /// `drums` and `other`.
  pub stems : ImmArray[String]
}
```

### `Model::open`

```pion
pub fn Model::open(path : String) -> Result[Model, StemsError]
```

Loads one of the two models, in the very file that its authors publish: a checkpoint of PyTorch (`.ckpt`) for Leap Xe, a `.safetensors` for SubRoformer. README.md says where they are. The name of the file does not matter.

The file need not be trusted: it is read as a list of names, sizes and numbers, and nothing in it is carried out. It has to have each part of the network in its size, no other part, and only finite numbers. Nobody may write to it meanwhile, so load it down elsewhere and rename it when it is whole.

This reads the whole file, so call it where nothing waits for the thread. The first time on a Mac it takes some seconds more, in which the system prepares the engine's programs for the graphics processor.

### `Model::info`

```pion
pub fn Model::info(self : Model) -> ModelInfo
```

### `Model::close`

```pion
pub fn Model::close(self : Model) -> Result[Unit, StemsError]
```

Lets go of the model now. Jobs that run go on, and its memory is free once the last of them is closed.

## Separating

### `Job`

```pion
pub struct Job
```

One stream of sound that is taken apart. `Send`; copies are the same job. The engine works in a thread of its own, one block after the other, and never on two at once in the whole program. It closes when nobody has it any more.

### `Piece`

```pion
pub struct Piece {
  /// Its first sample, counted from the beginning.
  pub start : Int64
  /// Samples of a channel, never 0.
  pub samples : Int
  /// One for each of `ModelInfo::stems`: 32-bit floats, left and right in turn, like what was sent. They may go beyond 1.
  pub stems : Array[Bytes]
}
```

The next stretch of sound, taken apart.

### `Next`

```pion
pub enum Next {
  Piece(Piece)
  /// None within the time.
  Nothing
  /// All that was sent is taken apart and was given out.
  End
}
```

### `Progress`

```pion
pub struct Progress {
  /// How much sound was sent, in samples of a channel.
  pub sent : Int64
  /// How much of it came out of `next`.
  pub done : Int64
}
```

### `Model::start`

```pion
pub fn Model::start(self : Model) -> Result[Job, StemsError]
```

Begins to take apart. Until its end the job has all the memory that it will need, and a block of sound at most waits in it, unless more is sent at once.

### `Job::send`

```pion
pub fn Job::send(self : Job, pcm : Bytes) -> Result[Unit, StemsError]
```

Sends sound: 32-bit floats, left and right in turn, `ModelInfo::sample_rate` a second; send one channel as both. Pieces of any length. This never waits, and what was sent waits in memory: send more while `wants_sound` says so.

### `Job::wants_sound`

```pion
pub fn Job::wants_sound(self : Job) -> Bool
```

Is there room for more? A program that sends only then never has more than some blocks in memory.

### `Job::end`

```pion
pub fn Job::end(self : Job) -> Result[Unit, StemsError]
```

The sound is over. Without this the last pieces do not come.

### `Job::next`

```pion
pub fn Job::next(self : Job, timeout_ms : Int = -1) -> Result[Next, StemsError]
```

The next stretch of sound, in order and without gaps. Waits at most `timeout_ms`, by default until there is one, and with 0 not at all.

One thread is enough for a whole job: it sends while `wants_sound` says so, calls `next`, and does both again until the `End`. README.md has that loop.

### `Job::progress`

```pion
pub fn Job::progress(self : Job) -> Progress
```

### `Job::cancel`

```pion
pub fn Job::cancel(self : Job) -> Result[Unit, StemsError]
```

Stops soon, from any thread, and waits for nothing. Calls that wait end with `Cancelled`, as all later ones do.

### `Job::close`

```pion
pub fn Job::close(self : Job) -> Result[Unit, StemsError]
```

Cancels, waits for the engine to stop, which takes less than a second as a rule, and frees its memory.
