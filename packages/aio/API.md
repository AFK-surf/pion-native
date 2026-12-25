# aio: every public type and function

<!-- Written from src/aio.pion by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, what every implementation guarantees and what differs: [README.md](README.md), [中文说明](README.zh.md).

## Choosing an implementation

### `Backend`

```pion
pub enum Backend {
  /// The library chooses; `Io::info` tells what and why.
  Auto
  /// Linux io_uring for batches. Opening fails where the system refuses it.
  Uring
  /// Linux epoll, with threads for files that are not in memory.
  Epoll
  /// The kqueue of macOS and iOS, with threads for files.
  Kqueue
  /// The completion port of Windows, with threads for files.
  Iocp
  /// A thread for every operation that waits.
  Threads
  /// The calling thread alone: nothing runs in the background.
  Single
  /// An experiment, on Linux only (x86-64 and arm64): tasks that are no threads, and io_uring for direct calls too. Read what the README says of it first.
  Fibers
  /// `Fake`. `Io::info` tells it; only `Fake::new` opens one.
  Scripted
}
```

How an `Io` does its work. The rest of a program never needs to know.

### `Info`

```pion
pub struct Info {
  pub backend : Backend
  pub reason : String
}
```

What an `Io` works with, as `Io::info` tells it, and why `Auto` did not take io_uring ("io_uring_setup: Operation not permitted").

### `IoError`

```pion
pub enum IoError {
  /// The task or group was canceled; reported once, by the next call that waits.
  Canceled
  /// `timeout_ms` went by.
  TimedOut
  /// The handle was closed on this side, also while the call was under way.
  Closed
  /// `concurrent` or a `Batch` cannot promise here that things go on side by side.
  NoConcurrency
  /// `shutdown` called by one of the tasks that it would have to wait for; nothing else gives it.
  Stuck
  /// A `Buf` that was handed over already.
  StaleBuffer
  /// The batch has `ops` operations under way, or no buffer left.
  Full
  /// An argument out of range, or a buffer or position not aligned for direct IO.
  Invalid
  /// This system has no implementation yet.
  Unsupported
  /// An `errno` of the system, with the numbers of Linux everywhere; what has none there is 20000 + the system's own.
  Os(Int)
}
```

Why something did not work. Every function here lists those it gives. The numbers in `Os` are the same on every system.

### `IoError::busy`

```pion
pub fn IoError::busy(self : IoError) -> Bool
```

The machine or a limit is short of something for now (descriptors, memory, tasks, buffers): wait a little and try again. Any other error of `accept` ends the listener.

### `IoError::message`

```pion
pub fn IoError::message(self : IoError) -> String
```

A few words for a log, in English.

### `Io`

```pion
pub struct Io
```

The interface itself. Immutable and `Send`: hand it to any function or task.

### `Io::open`

```pion
pub fn Io::open(w : World, backend~ : Backend = Auto, tasks~ : Int = 1024, cores~ : Int = 1) -> Result[Io, IoError]
```

Opens an implementation. `Auto` takes io_uring where it works, else epoll; `Kqueue` on macOS and iOS, `Iocp` on Windows. `tasks`: how many may run at once, 1 to 32768. `cores`: on how many threads `Fibers` runs them, 1 to 1024; 0 is as many as the program may use (its CPU affinity and the limit of its container, rounded up). The others take no notice of it.

- **Errors**: `Invalid` (`tasks` or `cores` out of range, or `Scripted`), `Unsupported` (one of another system; on Android every one), `Os` (the system refuses it: no io_uring, descriptors or memory).

### `Io::info`

```pion
pub fn Io::info(self : Io) -> Info
```

Which implementation runs, and why it is not io_uring where `Auto` could not take that.

### `Io::shutdown`

```pion
pub fn Io::shutdown(self : Io) -> Result[Unit, IoError]
```

Cancels every task, closes every handle and waits for the tasks. Batches are closed by the threads they belong to. A read or write that a thread of the library is in the middle of goes on to its end; what it uses is freed after that.

- **Errors**: `Stuck` (called by a task of this very `Io`; nothing is done), `Closed` (it was shut down already).

## Tasks

Zig: `Io.Group`, `async`, `concurrent`, `Future.await`, `Future.cancel`.

### `Future`

```pion
pub struct Future[T]
```

What a task will return.

### `Io::group`

```pion
pub fn Io::group[R](self : Io, body : (Option[Scope]) -> R) -> R
```

Runs `body`, then waits for every task started in it. Hand `g` to functions as it is.

### `Io::concurrent`

```pion
pub fn Io::concurrent[T : Send](
  self : Io,
  g : Option[Scope],
  move f : () -> T,
) -> Result[Future[T], IoError]
```

Runs `f` side by side with the caller, or refuses with `NoConcurrency`.

- **Errors**: `NoConcurrency` (`tasks` of them run already, or the implementation runs one thing at a time), `Closed` (the `Io` was shut down), `Invalid` (`g` is a group of another `Io`), `Os` (no thread, memory or handles left, all of them `IoError::busy`). `f` was not run then.

### `Io::async`

```pion
pub fn Io::async[T : Send](self : Io, g : Option[Scope], move f : () -> T) -> Future[T]
```

May run `f` before it returns, or side by side: for work that may wait for the caller, use `concurrent`.

### `Io::wait`

```pion
pub fn Io::wait[T : Send](_self : Io, f : Future[T]) -> T
```

What the task returned; may be asked again. Waits as long as it takes: a thread outside of this Io may still bring what the task waits for.

### `Io::all`

```pion
pub fn Io::all[A : Send, T : Send](
  self : Io,
  items : Array[A],
  move f : (A) -> Result[T, IoError],
) -> Result[Array[T], IoError]
```

Runs `f` for each of `items` side by side and gives what they returned, in the order of `items`. The first error stops the others, and is returned once all of them have ended. With no room for a task of its own, the next item waits until one is done; so no item may wait for one behind it. What the others had returned before an error is dropped.

- **Errors**: those of `f`, `Canceled`, `Closed` (the `Io` was shut down).

### `Io::cancel`

```pion
pub fn Io::cancel[T : Send](self : Io, f : Future[T]) -> T
```

Asks the task to stop, waits until it has returned, and gives what it returned.

### `Io::cancel_group`

```pion
pub fn Io::cancel_group(self : Io, _g : Option[Scope]) -> Unit
```

Cancels every task of the innermost group and waits for them. The group can be used again.

### `Io::check`

```pion
pub fn Io::check(self : Io) -> Result[Unit, IoError]
```

For long computations: reports a cancel, and lets other tasks go on.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down).

### `Io::sleep`

```pion
pub fn Io::sleep(self : Io, ms : Int64) -> Result[Unit, IoError]
```

Waits for that long; on `Fake` it returns at once.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down), `Os` (no descriptor left to wait with).

### `Io::blocking`

```pion
pub fn Io::blocking[T : Send](self : Io, move f : () -> T) -> Result[T, IoError]
```

Runs a blocking or stack-hungry call (SQLite, FFmpeg) where it holds nobody up: with `Fibers` on a thread of its own, else right here, since every task has a thread. Nothing cancels it, and calls of the `Io` inside `f` may not hear of a cancel either.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down). `f` was not run then.

## Direct calls

They return when done, and the buffer is the caller's own `Bytes`: nobody touches it any more once the call has returned, whatever the result. `from` and `len` choose a part of the buffer; by default all of it.

`timeout_ms`: negative is no limit, 0 tries once and does not wait. A handle of another `Io` is `Closed`.

### `Listener`

```pion
pub struct Listener
```

A socket that lets clients in. `Send`. It closes when nobody has it any more; `Io::close_listener` closes it earlier.

### `Conn`

```pion
pub struct Conn
```

A connection. `Send`. It closes when nobody has it any more; `Io::close` closes it earlier. An error does not close it.

### `File`

```pion
pub struct File
```

An open file. `Send`. It closes when nobody has it any more; `Io::close_file` closes it earlier.

### `Io::listen`

```pion
pub fn Io::listen(self : Io, host : String, port : Int) -> Result[Listener, IoError]
```

Listens on an address or name of this machine. Port 0: the system chooses one, see `Io::port`.

- **Errors**: `Invalid` (`host` empty, longer than 255 bytes or with a zero in it, `port` not 0 to 65535, or a `Fake`), `Closed`, `Os` (98: the port is taken; 13: not allowed; 113: no such name).

### `Io::port`

```pion
pub fn Io::port(self : Io, l : Listener) -> Result[Int, IoError]
```

The port it listens on; 0 for one of a `Fake`.

- **Errors**: `Closed`.

### `Io::accept`

```pion
pub fn Io::accept(self : Io, l : Listener, timeout_ms~ : Int64 = -1L) -> Result[Conn, IoError]
```

Waits for the next client. A client that gave up before it was accepted is skipped, not reported.

- **Errors**: `Closed` (the listener), `Canceled`, `TimedOut`, `Os`. After one with `IoError::busy` try again, any other ends the listener.

### `Io::connect`

```pion
pub fn Io::connect(
  self : Io,
  host : String,
  port : Int,
  timeout_ms~ : Int64 = -1L,
) -> Result[Conn, IoError]
```

Tries every address of `host`. Looking the name up can neither be canceled nor limited.

- **Errors**: `Invalid` (`host` empty, longer than 255 bytes or with a zero in it, `port` not 0 to 65535, or a `Fake`), `Closed` (the `Io` was shut down), `Canceled`, `TimedOut`, `Os` (that of the last address; 111: refused; 113: no such name, or no way there).

### `Io::recv`

```pion
pub fn Io::recv(
  self : Io,
  c : Conn,
  into : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
  timeout_ms~ : Int64 = -1L,
) -> Result[Int, IoError]
```

Waits for data and gives how much came: at least one byte; 0: the peer finished sending.

- **Errors**: `Invalid` (the part is empty or outside of `into`), `Closed`, `Canceled`, `TimedOut`, `Os` (104: the peer reset the connection).
- **Buffer**: `into` stays yours. It is written before the call returns, never after.

### `Io::send`

```pion
pub fn Io::send(
  self : Io,
  c : Conn,
  data : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
  timeout_ms~ : Int64 = -1L,
) -> Result[Unit, IoError]
```

Sends all of that part. After an error some of it may have been sent.

- **Errors**: `Invalid` (the part is empty or outside of `data`), `Closed`, `Canceled`, `TimedOut`, `Os` (32 or 104: the peer is gone).
- **Buffer**: `data` stays yours. It is read before the call returns, never after.

### `Io::open_file`

```pion
pub fn Io::open_file(
  self : Io,
  path : String,
  direct~ : Bool = false,
  write~ : Bool = false,
  truncate~ : Bool = false,
) -> Result[File, IoError]
```

Opens a file for reading. `write`: also for writing, and created when missing; what is in the file stays, so one that is written anew needs `truncate` too, which empties it first. `direct`: past the page cache; lengths and positions are then multiples of the sector size (512, or 4096 on some disks), while a `Bytes` may lie anywhere (it is copied when it does not lie on a multiple of 4096; the buffers of a `Batch` do).

- **Errors**: `Invalid` (`path` empty or with a zero byte, `truncate` without `write`, something that is no file, or a `Fake`), `Closed` (the `Io` was shut down), `Os` (2: not there; 13: not allowed; 21: a directory; 36: the path is longer than 4095 bytes).

### `Io::size`

```pion
pub fn Io::size(self : Io, f : File) -> Result[Int64, IoError]
```

How long the file is now, in bytes.

- **Errors**: `Closed`, `Os`.

### `Io::read_at`

```pion
pub fn Io::read_at(
  self : Io,
  f : File,
  at : Int64,
  into : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
) -> Result[Int, IoError]
```

Reads at a position and gives how much: fewer bytes than asked for only at the end of the file.

- **Errors**: `Invalid` (the part is empty or outside of `into`, `at` is negative, or it or the length is no multiple of a sector with `direct`), `Closed`, `Canceled` (before it began; once it runs it goes to its end), `Os`.
- **Buffer**: `into` stays yours. It is written before the call returns, never after.

### `Io::write_at`

```pion
pub fn Io::write_at(
  self : Io,
  f : File,
  at : Int64,
  data : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
) -> Result[Unit, IoError]
```

Writes all of that part at a position. After an error some of it may have been written.

- **Errors**: `Invalid` (the part is empty or outside of `data`, `at` is negative, or it or the length is no multiple of a sector with `direct`), `Closed`, `Canceled` (before it began), `Os` (9: not opened with `write`; 28: the disk is full).
- **Buffer**: `data` stays yours. It is read before the call returns, never after.

### `Io::sync`

```pion
pub fn Io::sync(self : Io, f : File) -> Result[Unit, IoError]
```

Returns once what was written is on the disk.

- **Errors**: `Closed`, `Canceled` (before it began), `Os`.

### `Io::close`

```pion
pub fn Io::close(self : Io, c : Conn) -> Unit
```

Closes a connection. Never waits. The handle is over at once, and calls under way on it end with `Closed`; the descriptor itself is closed when the last of them has let go of it.

### `Io::close_listener`

```pion
pub fn Io::close_listener(self : Io, l : Listener) -> Unit
```

As `Io::close`. Clients that were let in already stay connected.

### `Io::close_file`

```pion
pub fn Io::close_file(self : Io, f : File) -> Unit
```

As `Io::close`, but reads and writes that are under way still run to their end.

## Batch

Many operations under way in one thread. Zig: `Io.Batch`.

Starting an operation gives its `Op`, or an error at once: then no event comes, and the buffer handed over is free again. How an operation ended is in its event. On another thread than the one that opened the batch, and after `Batch::close`, everything that can fail answers `Closed` and the rest does nothing.

### `Buf`

```pion
pub struct Buf
```

A buffer the batch owns; this value is the right to use it. Handing it over makes this value useless; the event brings a new one. Give it back with `Batch::free`: one that is forgotten is missing until the batch is closed.

- **Buffer**: handed over with `move`, as in `b.free(move buf)`, a value cannot be used again: that does not compile. Without `move`, and where the compiler cannot see it, it is `StaleBuffer`.

### `Op`

```pion
pub struct Op
```

An operation that was started, for `Batch::cancel`.

### `Event`

```pion
pub enum Event {
  Accepted(Listener, Result[Conn, IoError])
  Connected(Result[Conn, IoError])
  /// How many bytes came, from the start of the part that was asked for; 0: the peer finished sending.
  Received(Conn, Buf, Result[Int, IoError])
  Sent(Conn, Buf, Result[Unit, IoError])
  /// The position, and how many bytes; fewer than asked for only at the end of the file.
  Read(File, Int64, Buf, Result[Int, IoError])
  /// The position.
  Wrote(File, Int64, Buf, Result[Unit, IoError])
  Synced(File, Result[Unit, IoError])
  /// A timer.
  Elapsed(Result[Unit, IoError])
}
```

What ended. Every event names what it was for, and gives its buffer back, whether it worked or not.

- **Errors**: `Canceled` (by `Batch::cancel`), `Closed` (the handle was closed meanwhile) and `Os`, the same as from the direct call.
- **Buffer**: the `Buf` in an event is yours again: hand it to the next operation, or `Batch::free` it.

### `Done`

```pion
pub struct Done {
  pub op : Op
  pub tag : Int64
  pub event : Event
}
```

An operation that ended. `tag` is the number given when it was submitted, for the program's own use.

### `Batch`

```pion
pub struct Batch
```

Belongs to the thread that opened it, and stays open until `Batch::close`, unlike what it works on. Operations of one direction on one connection run in the order they were submitted; everything else ends in any order.

### `Io::batch`

```pion
pub fn Io::batch(self : Io, ops~ : Int, buf_size~ : Int = 4096) -> Result[Batch, IoError]
```

Opens a batch. `ops`, 1 to 32000: how many buffers there are, and how many operations without one may be under way besides. So whoever holds a buffer can always start something with it.

- **Errors**: `Invalid` (`ops` out of range, `buf_size` below 1, or more than 1 TiB in all), `Closed` (the `Io` was shut down), `Os` (no memory or descriptors left).

### `Batch::buf`

```pion
pub fn Batch::buf(self : Batch) -> Result[Buf, IoError]
```

Takes a free buffer.

- **Errors**: `Full` (all are in use), `Closed`.
- **Buffer**: it is yours until you hand it to an operation or `Batch::free` it. What is in it is left from its last use.

### `Batch::free`

```pion
pub fn Batch::free(_self : Batch, move b : Buf) -> Unit
```

Gives a buffer back.

- **Buffer**: `b` is over, also one of another batch of this thread. One that was handed over already is left alone.

### `Batch::copy_in`

```pion
pub fn Batch::copy_in(
  self : Batch,
  b : Buf,
  data : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
  to~ : Int = 0,
) -> Result[Unit, IoError]
```

Copies `data[from, from + len)` into the buffer at `to`; `len` -1: the rest of `data`.

- **Errors**: `Invalid` (outside of `data` or of the buffer), `StaleBuffer`, `Closed`.
- **Buffer**: both stay yours.

### `Batch::copy_out`

```pion
pub fn Batch::copy_out(
  self : Batch,
  b : Buf,
  len : Int,
  into : Bytes,
  from~ : Int = 0,
  to~ : Int = 0,
) -> Result[Unit, IoError]
```

Copies `len` bytes of the buffer, starting at `from`, into `into` at `to`.

- **Errors**: `Invalid` (outside of the buffer or of `into`), `StaleBuffer`, `Closed`.
- **Buffer**: both stay yours.

### `Batch::accept`

```pion
pub fn Batch::accept(self : Batch, l : Listener, tag~ : Int64 = 0L) -> Result[Op, IoError]
```

Lets in one client: `Event::Accepted`.

- **Errors**: `Closed`, `Full`, `NoConcurrency` (`Threads` only: `tasks` run already).

### `Batch::connect`

```pion
pub fn Batch::connect(self : Batch, host : String, port : Int, tag~ : Int64 = 0L) -> Result[Op, IoError]
```

Makes a connection: `Event::Connected`. `host` is an address here, not a name.

- **Errors**: `Invalid` (`host` is a name, or `port` not 0 to 65535), `Closed`, `Full`, `NoConcurrency` (`Threads` only: `tasks` run already), `Os`.

### `Batch::recv`

```pion
pub fn Batch::recv(
  self : Batch,
  c : Conn,
  move b : Buf,
  from~ : Int = 0,
  len~ : Int = -1,
  tag~ : Int64 = 0L,
) -> Result[Op, IoError]
```

Waits for data on a connection: `Event::Received`.

- **Errors**: `StaleBuffer`, `Invalid` (the part is empty or outside of the buffer), `Closed`, `NoConcurrency` (`Threads` only: `tasks` run already).
- **Buffer**: `b` is the batch's until the event brings it back.

### `Batch::recv_all`

```pion
pub fn Batch::recv_all(self : Batch, c : Conn, tag~ : Int64 = 0L) -> Result[Op, IoError]
```

Receives again and again, until the peer finished sending or something goes wrong: an `Event::Received` for each piece. The last one brings no data (`Ok(0)` or `Err`), and nothing comes after it; a cancel and `Io::close` end it too, after what was received by then. While all buffers of the batch are in use it pauses: nothing is lost, and it goes on once one is free. A connection that waits holds no buffer.

- **Errors**: `Closed`, `Full`, `NoConcurrency` (`Threads` only: `tasks` run already). `Batch::recv` and `Batch::recv_all` on a connection that has a `recv_all` under way: `Invalid`; behind a `Batch::recv` it starts once that has ended.
- **Buffer**: every piece comes in one of the batch's own, yours from then on: hand it to `Batch::send` or `Batch::free` it. The `Buf` of the last event is empty: there is nothing to give back, and it is `StaleBuffer` elsewhere.

### `Batch::send`

```pion
pub fn Batch::send(
  self : Batch,
  c : Conn,
  move b : Buf,
  from~ : Int = 0,
  len~ : Int = -1,
  tag~ : Int64 = 0L,
) -> Result[Op, IoError]
```

Sends all of that part: `Event::Sent`. After an error some of it may have been sent.

- **Errors**: `StaleBuffer`, `Invalid` (the part is empty or outside of the buffer), `Closed`, `NoConcurrency` (`Threads` only: `tasks` run already).
- **Buffer**: `b` is the batch's until the event brings it back.

### `Batch::read_at`

```pion
pub fn Batch::read_at(
  self : Batch,
  f : File,
  at : Int64,
  move b : Buf,
  from~ : Int = 0,
  len~ : Int = -1,
  tag~ : Int64 = 0L,
) -> Result[Op, IoError]
```

Reads at a position: `Event::Read`.

- **Errors**: `StaleBuffer`, `Invalid` (the part is empty or outside of the buffer, `at` is negative, or it or the length is no multiple of a sector with `direct`), `Closed`, `NoConcurrency` (`Threads` only: `tasks` run already).
- **Buffer**: `b` is the batch's until the event brings it back.

### `Batch::write_at`

```pion
pub fn Batch::write_at(
  self : Batch,
  f : File,
  at : Int64,
  move b : Buf,
  from~ : Int = 0,
  len~ : Int = -1,
  tag~ : Int64 = 0L,
) -> Result[Op, IoError]
```

Writes all of that part at a position: `Event::Wrote`. After an error some of it may have been written.

- **Errors**: `StaleBuffer`, `Invalid` (the part is empty or outside of the buffer, `at` is negative, or it or the length is no multiple of a sector with `direct`), `Closed`, `NoConcurrency` (`Threads` only: `tasks` run already).
- **Buffer**: `b` is the batch's until the event brings it back.

### `Batch::sync`

```pion
pub fn Batch::sync(self : Batch, f : File, tag~ : Int64 = 0L) -> Result[Op, IoError]
```

Ends once what was written is on the disk: `Event::Synced`. It says nothing about writes that are still under way.

- **Errors**: `Closed`, `Full`, `NoConcurrency` (`Threads` only: `tasks` run already).

### `Batch::timer`

```pion
pub fn Batch::timer(self : Batch, ms : Int64, tag~ : Int64 = 0L) -> Result[Op, IoError]
```

Ends after that time: `Event::Elapsed`. On `Fake` no time passes: it ends when its turn comes, as `order` in `Fake::new` says, whatever `ms` and the `timeout_ms` of `wait` are.

- **Errors**: `Invalid` (`ms` is negative), `Closed` (also when the `Io` was shut down), `Full`.

### `Batch::cancel`

```pion
pub fn Batch::cancel(self : Batch, op : Op) -> Unit
```

Asks an operation to stop. It still completes once: with its result if it was faster, else with `Err(Canceled)`.

### `Batch::pending`

```pion
pub fn Batch::pending(self : Batch) -> Int
```

How many operations have not been reported yet.

### `Batch::wait`

```pion
pub fn Batch::wait(self : Batch, timeout_ms~ : Int64 = -1L) -> Result[Array[Done], IoError]
```

What has finished; waits for the first one. Empty: nothing under way, or the time is over. It gives a few dozen at most, so that everyone has a turn: call it again for the rest.

- **Errors**: `Canceled` (the task that waits; its operations go on), `Closed` (also when the `Io` was shut down), `Full` (without a limit of time only: receives of `Batch::recv_all` wait for a free buffer, and nothing else is under way), `Os` (the waiting itself failed; when io_uring did, it stays so: close the batch).
- **Buffer**: each event brings back the one of its operation.

### `Batch::close`

```pion
pub fn Batch::close(self : Batch) -> Unit
```

Cancels everything, waits until the system let go of every buffer, then frees them. Connections it accepted or made and did not report yet are closed.

- **Buffer**: every `Buf` of the batch is over, also those you hold.

## Fake

An implementation for tests. No kernel, no network, no disk; the test writes down what happens. What a test gets wrong in setting one up panics and says so. A `Fake` cannot connect: `Io::connect` gives `Invalid`, a batch `Os(111)`.

### `Feed`

```pion
pub enum Feed {
  Data(Bytes)
  Fails(IoError)
  /// Nothing comes from here on: only a limit, a cancel or a close ends the call.
  Hangs
}
```

What a `recv` on a connection of a `Fake` meets.

- **Buffer**: `Data` is copied when `Fake::conn` takes it. It may not be empty.

### `Fake`

```pion
pub struct Fake
```

A scripted `Io`, and what the test asks of it.

### `Fake::new`

```pion
pub fn Fake::new(w? : World, order~ : Array[Int] = [], tasks~ : Int = 64) -> Fake
```

`order`: which batch operations finish first, by number of submission (0, 1, ...); the others follow in the order they were submitted. Without `w` there are no threads: `concurrent` answers `NoConcurrency`.

### `Fake::io`

```pion
pub fn Fake::io(self : Fake) -> Io
```

The `Io` to hand to the code under test.

### `Fake::conn`

```pion
pub fn Fake::conn(self : Fake, incoming : Array[Feed], send_limit~ : Int = -1) -> Conn
```

Each `recv` takes from the next piece only (short reads); after the last one the peer has finished. Sending fails with a lost connection after `send_limit` bytes.

### `Fake::listener`

```pion
pub fn Fake::listener(self : Fake, clients : Array[Result[Conn, IoError]]) -> Listener
```

Gives these connections or errors one by one, then `Closed`.

### `Fake::file`

```pion
pub fn Fake::file(self : Fake, content : Bytes, bad_at~ : Int64 = -1L) -> File
```

A file with that content. Every access that touches the byte at `bad_at` fails with `Os(5)`.

- **Buffer**: `content` is copied.

### `Fake::sent`

```pion
pub fn Fake::sent(self : Fake, c : Conn) -> Bytes
```

What was sent on a connection so far, also after it was closed; empty after `shutdown`.

- **Buffer**: a copy, yours.

### `Fake::content`

```pion
pub fn Fake::content(self : Fake, f : File) -> Bytes
```

What a file holds now, also after it was closed; empty after `shutdown`.

- **Buffer**: a copy, yours.

### `Fake::is_open`

```pion
pub fn Fake::is_open(_self : Fake, c : Conn) -> Bool
```

Whether a connection was not closed yet: a test asks it to find one that was forgotten. One that came out of an accept closes when the code under test has let go of it, though the test still has what `Fake::conn` gave. One that the test hands over itself stays open until `Io::close`.
