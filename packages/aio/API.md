# aio: every public type and function

<!-- Written from src/aio.pion by `pionc run packages/aio/e2e/docs -- write`. Do not edit it here. -->

How they work together, what every implementation guarantees and what differs: [README.md](README.md), [中文说明](README.zh.md).

## Choosing an implementation

### `Backend`

```pion
pub enum Backend {
  /// The library chooses; `Io::info` tells what and why. On Linux and macOS it takes `Fibers` where the program can have them, and on Windows `Iocp`. Whoever runs the program can override that with `PION_AIO_TASKS` (`threads` keeps each task on its own thread; `fibers` asks for `Fibers` on Windows as well). The README tells more ("Which one runs").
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
  /// On Linux and macOS (x86-64 and arm64) and on Windows (x86-64, linked by MinGW or `lld-link`): tasks that are no threads, and io_uring, epoll, a kqueue or a completion port for direct calls too. Default of `Auto` on Linux and macOS; opt-in on Windows. Read what the README says of it first.
  /// Tasks inherit the caller's floating-point controls, even when they change threads or use `io.blocking`.
  /// If C code changes rounding, FTZ/DAZ, exception masks or x87 precision, it must restore them before calling any function in this library (including `io.check()`), waiting or returning. Otherwise another task on the thread may use the changed settings until the next check.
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

What an `Io` works with, as `Io::info` tells it, and why it did not take io_uring or `Fibers`: with `Auto` on Linux before 6.1.7 or without `/proc` "epoll, since io_uring cannot hand its ring over", with `Fibers` "epoll, since io_uring_setup: Operation not permitted", or with `PION_AIO_TASKS=threads` "PION_AIO_TASKS=threads; io_uring_setup: Operation not permitted". Where `Auto` went by `PION_AIO_TASKS` that stands first.

### `IoError`

```pion
pub enum IoError {
  /// The task or group was canceled; reported once, by the next call that waits.
  Canceled
  /// `timeout_ms` went by.
  TimedOut
  /// The handle was closed on this side, also while the call was under way.
  Closed
  /// `start`, `concurrent` or a `Batch` cannot run this work alongside the rest.
  NoConcurrency
  /// `shutdown` called by one of the tasks that it would have to wait for; nothing else gives it.
  Stuck
  /// A `Buf` that was handed over already.
  StaleBuffer
  /// The batch has `ops` operations under way, or no buffer left.
  Full
  /// An argument out of range, or a buffer or position not aligned for direct IO.
  Invalid
  /// This system has no implementation yet, or this program cannot have it: `Backend::why_not` says why.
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
pub fn Io::open(w : World, backend~ : Backend = Auto, tasks~ : Int = 1024, cores~ : Int = 0) -> Result[Io, IoError]
```

Opens an implementation. On Linux and macOS `Auto` takes `Fibers` where the program can have them (its tasks begin with io_uring on Linux 6.1.7 and later where that works and `/proc` is there, and a thread goes over to epoll once its tasks go to another one for the first time; else they wait with epoll, and with a kqueue on macOS), else io_uring where it works, else epoll, or `Kqueue` on macOS; on iOS `Kqueue`, on Windows `Iocp`. Each time it looks at the environment variable `PION_AIO_TASKS` first (`fibers` or `threads`), and nothing that stands there lets it fail. On Linux explicit `Fibers` takes io_uring where it works, else epoll. With epoll, what comes from the network is seen up to 10 µs later while other tasks keep the thread busy. `tasks`: how many may run at once, 1 to 1048574. Each task needs a free handle. The limit reserves no memory. `cores`: how many threads `Fibers` may use, 1 to 1024. By default (`cores=0`) it uses as many as the program may have (its CPU affinity, on Linux the limit of its container too, rounded up). With `cores=1` all tasks of a group run on the thread that opened it, or on one beside it where `Auto` took `Fibers`. Each task has its own `#thread_local` values in either case. Other backends ignore `cores`. With more than one, a task that another one woke through a `Channel` or a lock waits some 40 ms at most, on macOS some 60, while one of the threads that this `Io` started has nothing to do, even if whoever woke it computes on and on. Not so, until that one stops, for a task that has to stay at its thread (one with a group, a `Batch` or a `Mutex` of its own, or in `recv_timeout`), nor for those behind it that wait for the same `Channel` at the same thread. Tasks that `send` on one connection wait as little for one that computes; the README names the exceptions. On Linux (with epoll, or io_uring on Linux 6.1.7 and later), macOS and Windows another thread goes on with the others once a task has kept theirs for some 40 ms: with all of them where `Auto` took `Fibers`, else with those of the threads that this `Io` started ("A task that keeps its thread" in the README).

- **Errors**: `Invalid` (`tasks` or `cores` out of range, or `Scripted`), `Unsupported` (one of another system; on Android every one), `Os` (the system refuses it: no io_uring, descriptors or memory).

### `Backend::why_not`

```pion
pub fn Backend::why_not(self : Backend) -> String
```

Why `Io::open` fails for it here, in English for a log: another system's, a flag that is missing at the link, an io_uring that the system refuses. "" where nothing speaks against it.

### `Io::info`

```pion
pub fn Io::info(self : Io) -> Info
```

Which implementation runs, and why `Auto` or `Fibers` did not take `Fibers` or io_uring. Also what came of `PION_AIO_TASKS`, where `Auto` found it.

### `Io::tasks`

```pion
pub fn Io::tasks(self : Io) -> String
```

What the tasks of all `Io`s in this process are waiting for. For `Fibers`, tasks with the same call stack appear together. The report shows up to 100 groups and counts the rest. For tasks that have their own threads it gives a count. A debugger can show their stacks.

This occupies the caller's thread while other threads keep running. A task that moves during the read may appear as running or be left out.

### `Io::print_tasks_on`

```pion
pub fn Io::print_tasks_on(self : Io, signal : Int) -> Result[Unit, IoError]
```

Ask a separate thread to print the report of `tasks` to standard error on this signal. For example, register `os::sigusr1()` at startup, then use `kill -USR1` with the process ID even if a task has stopped yielding. Several signals may produce one report. A child of `fork` must register again.



- **Errors**: `Os(16)` if the program already handles or ignores the signal. Its disposition stays unchanged. `Invalid` for an invalid signal number, `SIGKILL`, `SIGSTOP` or a fault signal such as `SIGSEGV` or `SIGABRT`. `Unsupported` on Windows. `Os` with the system error number if a thread, memory or a descriptor is unavailable.

### `Io::shutdown`

```pion
pub fn Io::shutdown(self : Io) -> Result[Unit, IoError]
```

Cancels every task, closes every handle and waits for the tasks, also until what only they held is closed: a port that one of them listened on is free then. Batches are closed by the threads they belong to. A read or write that a thread of the library is in the middle of goes on to its end; what it uses is freed after that.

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

Runs `body`, then waits for every task started in it. Hand `g` to functions as it is. Pion's own `scope` opens no group: a task that is started with the `Scope` from there belongs to the innermost group around it, and without one `start` and `concurrent` answer `Invalid`. `g` is `None` where there can be no group: the `Io` was shut down, has no memory or no descriptor left for one, or is a `Fake` without `w`. Then `async` runs `f` at once, `cancel_group` cancels nothing, and `start` and `concurrent` answer with an error, also when there is room again: open another group.

### `Io::start`

```pion
pub fn Io::start(self : Io, g : Option[Scope], move f : () -> Unit) -> Result[Unit, IoError]
```

Runs `f` alongside the caller. The group waits for it and `cancel_group` asks it to stop. There is no `Future`.

- **Errors**: the same as `concurrent` (`NoConcurrency`, `Closed`, `Invalid`, `Os`). On error `f` did not run.

### `Io::concurrent`

```pion
pub fn Io::concurrent[T : Send](
  self : Io,
  g : Option[Scope],
  move f : () -> T,
) -> Result[Future[T], IoError]
```

Runs `f` side by side with the caller, or refuses with `NoConcurrency`.

- **Errors**: `NoConcurrency` (`tasks` of them run already, `g` is `None`, or the implementation runs one thing at a time), `Closed` (the `Io` was shut down), `Invalid` (`g` is a group of another `Io`), `Os` (no thread, memory or handles left, all of them `IoError::busy`). `f` was not run then.

### `Io::async`

```pion
pub fn Io::async[T : Send](self : Io, g : Option[Scope], move f : () -> T) -> Future[T]
```

May run `f` before it returns, or side by side. If it may wait for the caller, use `start` or `concurrent`.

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
pub fn Io::cancel_group(self : Io, g : Option[Scope]) -> Unit
```

Cancels every task of the innermost group, which is that of `g`, and waits for them. The group can be used again. With `None` there is nothing to cancel.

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

### `Io::take`

```pion
pub fn Io::take[T : Send](self : Io, ch : Channel[T]) -> Result[Option[T], IoError]
```

The next value of a Pion `Channel`, as its own `recv` gives it (`None`: closed, and nothing is left), but a cancel ends the wait. Nothing is lost then: the value stays in the channel. On iOS, and on Windows in a program that `link.exe` linked, the task hears of a cancel up to 50 ms late.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down).

### `Io::put`

```pion
pub fn Io::put[T : Send](self : Io, ch : Channel[T], v : T) -> Result[Bool, IoError]
```

Puts a value into a Pion `Channel`, as its own `send` does (`false`: it is closed), but a cancel ends the wait for room. The value is not in the channel then. On iOS, and on Windows in a program that `link.exe` linked, a task that waits looks for room every millisecond. In a program with this library a `Channel` holds up to 536,870,911 values; one more ends the program, as when its memory is used up.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down).

### `Lock`

```pion
pub struct Lock[T]
```

A value that one task at a time may use, like a Pion `Mutex`, but a cancel ends the wait for it: see `Io::lock`. `Send`.

### `Lock::new`

```pion
pub fn Lock::new[T : Send](v : T) -> Lock[T]
```

A lock around `v`, which nobody has yet.

### `Io::lock`

```pion
pub fn Io::lock[T : Send, R](self : Io, l : Lock[T], f : (T) -> (T, R)) -> Result[R, IoError]
```

Waits until nobody else has the value, and gives it to `f`, which returns the value to keep and what this call returns. `f` may wait in turn, but not for the same `Lock`: that would never end, except by a cancel.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down). `f` was not run then.

### `Io::blocking`

```pion
pub fn Io::blocking[T : Send](self : Io, move f : () -> T) -> Result[T, IoError]
```

Runs a blocking or stack-hungry call (SQLite, FFmpeg) where it holds nobody up: with `Fibers` on a thread that does nothing else meanwhile, else right here, since every task has a thread. Such a thread serves later calls too, so what a C library keeps for a thread may be there already, and may be gone in the next call. In `f` the task has the same `#thread_local` values it has outside, including those first made in `f`. Nothing cancels `f`, and calls of the `Io` inside it may not hear of a cancel either.

- **Errors**: `Canceled`, `Closed` (the `Io` was shut down). `f` was not run then.

### `on_one_thread`

```pion
pub fn on_one_thread[T](f : () -> T) -> T
```

Runs `f` with the whole of it at one thread. Only for who writes a binding to a C library that keeps something per thread from one call to the next, when a task waits in between: what is current (OpenGL, EGL), a set-up or a pool per thread (COM, autorelease pools), a lock the same thread has to unlock. With `Fibers` a task may otherwise be at another thread after any call that may let others go first, `io.check` too: with more than one core, and where `Auto` took `Fibers` also with one. Other tasks may still run at that thread while `f` waits, so make current again what they may change. Without `Fibers` it only calls `f`.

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

An open file. `Send`. It closes when nobody has it any more; `Io::close_file` closes it earlier, and is the better way for one that was written.

### `Io::listen`

```pion
pub fn Io::listen(self : Io, host : String, port : Int, share_port~ : Bool = false) -> Result[Listener, IoError]
```

Listens on an address or name of this machine. Port 0: the system chooses one, see `Io::port`. `share_port`: others may listen there as well if they say so too, in this program or in another one of the same user. Linux gives each client to one of them, at random, and there it stays: so each thread can have an `Io` and a listener of its own.

- **Errors**: `Invalid` (`host` empty, longer than 255 bytes or with a zero in it, `port` not 0 to 65535, or a `Fake`), `Closed`, `Unsupported` (`share_port` on another system than Linux), `Os` (98: the port is taken, also by one that does not share it; 13: not allowed; 113: no such name).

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

Sends all of that part. Several tasks may send on one connection at once: each part goes out whole and in the order of the calls, and those that had to wait go out together. After `Canceled` or `TimedOut` the part may still arrive: either nothing of it was sent, or the rest goes out with the next part, in front of it, and which of the two is not told. When more than 1 MiB of it is left, or there is no memory to keep it, nothing can be sent on this connection any more, and `Io::send` fails with `Os` (32). A `Batch` does not wait for these: send on a connection with one or the other.

- **Errors**: `Invalid` (the part is empty or outside of `data`), `Closed`, `Canceled`, `TimedOut`, `Os` (32 or 104: the peer is gone; 32 also: nothing can be sent here any more; 105, only on macOS: the system had no memory for all of it, and nothing can be sent here any more).
- **Buffer**: `data` stays yours. It is read before the call returns, never after.

### `Io::try_send`

```pion
pub fn Io::try_send(
  self : Io,
  c : Conn,
  data : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
) -> Result[Int, IoError]
```

Sends as much of `data` (from `from`, `len` bytes, or to the end when `len` is -1) as fits right now, without waiting. Returns how many bytes of this call went out: `Ok(0)` when another task is sending on `c` or the system has no room.

Never leaves the unsent rest in the connection: when `Ok(n)` has `n < len`, the caller owns the remaining bytes. On one connection, `try_send` together with queuing any remainder must sit under one lock or run from one writer, and must not be called while a slow-writer queue is non-empty, or bytes will interleave or reorder.

When a canceled or timed-out `send` left bytes on `c` and nobody is sending, `try_send` sends those first and counts only its own bytes in the returned `Ok(n)` (`Ok(0)` if the room only held part or all of what was left).

Never consumes a pending cancel: the next waiting call still reports `Canceled` once. Yields to sibling tasks on the same thread so a tight loop does not starve them. A `Batch` does not wait for these: send on a connection with one or the other.



- **Errors**: `Invalid` (the part is empty or outside of `data`), `Closed` (`c` or the `Io` was closed), `Os` (32 or 104: the peer is gone; 32 also: nothing can be sent here any more; 105, only on macOS: the system had no memory for all of it, and nothing can be sent here any more; or another system error).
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

Closes a file. The handle is over at once, for everybody. Reads and writes that are under way still run to their end, and the last of them closes the file itself. For some files that takes the system long: with `Fibers` a thread of the library does it then, and the other tasks go on. Where a file goes out of use without this call, they may have to wait.

### `Io::stat`

```pion
pub fn Io::stat(self : Io, f : File) -> Result[Stat, IoError]
```

The file as it is now: how long it is, and when it was changed. For a name, see `Io::stat_file`.

- **Errors**: `Closed`, `Os`.

## Names in the file system

Zig: `Io.Dir`, there always beside an open directory, here by path: absolute, or from where the program runs. None of these can be broken off, so a cancel counts only before it begins. With `Fibers` they hold up no other task. A `Fake` has no names: `Invalid`.

### `Kind`

```pion
pub enum Kind {
  Plain
  Directory
  /// A symbolic link; on Windows a junction too.
  Link
  /// A device, a pipe, a socket.
  Other
}
```

What a name stands for.

### `Stat`

```pion
pub struct Stat {
  kind : Kind
  size : Int64
  modified : Int64
  /// Also when its name, its rights or its owner changed.
  changed : Int64
  accessed : Int64
  inode : Int64
  links : Int64
}
```

What the file system knows of a file. The times are nanoseconds since 1970, in UTC; how exact they are, and whether `accessed` is kept at all, is the file system's affair. One before 1677 or after 2262 is the least or the greatest `Int64`. `inode` and `links` are 0 where it has none.

### `DirEntry`

```pion
pub struct DirEntry {
  name : String
  kind : Kind
}
```

One name in a directory. `kind` is that of the name itself, so a link is a `Link` wherever it leads.

### `Io::delete_file`

```pion
pub fn Io::delete_file(self : Io, path : String) -> Result[Unit, IoError]
```

Deletes a file, or a link and not what it leads to. Whoever has the file open can go on using it.

- **Errors**: `Invalid` (`path` empty or with a zero byte, or a `Fake`), `Closed` (the `Io` was shut down), `Canceled` (before it began), `Os` (2: not there; 21: a directory; 13: not allowed; 36: the path is longer than 4095 bytes).

### `Io::delete_dir`

```pion
pub fn Io::delete_dir(self : Io, path : String) -> Result[Unit, IoError]
```

Deletes an empty directory.

- **Errors**: as `Io::delete_file`, and `Os` (39: something is in it; 20: no directory).

### `Io::rename`

```pion
pub fn Io::rename(self : Io, from : String, to : String) -> Result[Unit, IoError]
```

Gives a file or directory another name in the same file system, at once: others see the old name or the new one, never none. A file that had the new name is replaced. After a crash the change may be lost, not half done.

- **Errors**: `Invalid` (a path empty or with a zero byte, or a `Fake`), `Closed` (the `Io` was shut down), `Canceled` (before it began), `Os` (2: not there; 18: the new name is in another file system, so copy it; 13: not allowed; 39 or 17: the new name is a directory with something in it).

### `Io::create_dir`

```pion
pub fn Io::create_dir(self : Io, path : String) -> Result[Unit, IoError]
```

Makes a directory in one that exists.

- **Errors**: as `Io::delete_file`, and `Os` (17: the name is taken; 2: the one it should be in is not there).

### `Io::create_dir_path`

```pion
pub fn Io::create_dir_path(self : Io, path : String) -> Result[Unit, IoError]
```

Makes a directory and all it should be in, as far as they are not there. It is no error if there is nothing to make.

- **Errors**: as `Io::delete_file`, and `Os` (20: a part of the way there is a file; 17: the name itself is one).

### `Io::stat_file`

```pion
pub fn Io::stat_file(self : Io, path : String, follow~ : Bool = true) -> Result[Stat, IoError]
```

What there is under a name. `follow=false`: of a link itself, not of what it leads to.

- **Errors**: as `Io::delete_file`; 21 does not come.

### `Io::list_dir`

```pion
pub fn Io::list_dir(self : Io, path : String) -> Result[Array[DirEntry], IoError]
```

The names in a directory without `.` and `..`, all at once and in no order. What comes or goes meanwhile may be among them or not.

- **Errors**: as `Io::delete_file`, and `Os` (20: no directory; 12: more than 2 GB of names).

## Addresses

### `Address`

```pion
pub struct Address
```

Where somebody can be reached: an IPv4 or IPv6 address and a port. `Send`, and cheap to keep and to compare.

### `Address::parse`

```pion
pub fn Address::parse(host : String, port : Int) -> Result[Address, IoError]
```

An address that is written out, as `127.0.0.1` or `::1`. It asks nobody; for a name see `Io::lookup`.

- **Errors**: `Invalid` (no address, or `port` not 0 to 65535).

### `Address::host`

```pion
pub fn Address::host(self : Address) -> String
```

The address without the port, as `127.0.0.1` or `fe80::1%2`.

### `Address::port`

```pion
pub fn Address::port(self : Address) -> Int
```

The port.

### `Address::is_ipv6`

```pion
pub fn Address::is_ipv6(self : Address) -> Bool
```

Whether it is one of IPv6.

### `Address::to_string`

```pion
pub fn Address::to_string(self : Address) -> String
```

Host and port as one writes them: `127.0.0.1:80`, `[::1]:80`.

### `Io::lookup`

```pion
pub fn Io::lookup(self : Io, host : String, port : Int) -> Result[Array[Address], IoError]
```

All addresses of a name, the best first, at most 64. The system looks it up, which can neither be canceled nor limited.

- **Errors**: `Invalid` (`host` empty, longer than 255 bytes or with a zero in it, `port` not 0 to 65535, or a `Fake`), `Closed` (the `Io` was shut down), `Canceled` (before it began), `Os` (113: no such name).

### `Io::peer_address`

```pion
pub fn Io::peer_address(self : Io, c : Conn) -> Result[Address, IoError]
```

Who is at the other end of a connection.

- **Errors**: `Closed`, `Invalid` (a `Fake`), `Os` (107: the peer is gone already).

### `Io::local_address`

```pion
pub fn Io::local_address(self : Io, c : Conn) -> Result[Address, IoError]
```

The address of this end of a connection.

- **Errors**: `Closed`, `Invalid` (a `Fake`), `Os`.

### `Io::shutdown_send`

```pion
pub fn Io::shutdown_send(self : Io, c : Conn) -> Result[Unit, IoError]
```

Says that nothing more will be sent: the peer reads what came before, and then the end (`recv` gives 0). What the peer sends still arrives. Afterwards `Io::send` fails with `Os` (32).

- **Errors**: `Closed`, `Os` (107: the peer is gone already).

## Datagrams (UDP)

### `Socket`

```pion
pub struct Socket
```

A socket for datagrams. `Send`: several tasks may send and receive on it at once. It closes when nobody has it any more; `Io::close_socket` closes it earlier.

### `Datagram`

```pion
pub struct Datagram {
  len : Int
  from : Address
  cut : Bool
}
```

A datagram that came: its first `len` bytes lie in the buffer. `cut`: it was longer, and the rest is gone.

### `Io::bind`

```pion
pub fn Io::bind(self : Io, host : String, port : Int) -> Result[Socket, IoError]
```

Opens a socket for datagrams on an address of this machine: `0.0.0.0` for all of IPv4, `::` for IPv4 and IPv6. Port 0: the system chooses one, see `Io::socket_address`.

- **Errors**: `Invalid` (`host` empty, longer than 255 bytes or with a zero in it, `port` not 0 to 65535, or a `Fake`), `Closed`, `Os` (98: the port is taken; 13: not allowed; 113: no such name).

### `Io::socket_address`

```pion
pub fn Io::socket_address(self : Io, s : Socket) -> Result[Address, IoError]
```

Its address on this machine.

- **Errors**: `Closed`, `Os`.

### `Io::send_to`

```pion
pub fn Io::send_to(
  self : Io,
  s : Socket,
  to : Address,
  data : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
  timeout_ms~ : Int64 = -1L,
) -> Result[Unit, IoError]
```

Sends that part of `data` as one datagram; an empty one is one too. Whether it arrives nobody says.

- **Errors**: `Invalid` (the part is outside of `data`), `Closed`, `Canceled`, `TimedOut`, `Os` (90: too long, a datagram holds at most 65507 bytes; 97: an IPv6 address on a socket of IPv4; 101 or 113: no way there).
- **Buffer**: `data` stays yours. It is read before the call returns, never after.

### `Io::receive_from`

```pion
pub fn Io::receive_from(
  self : Io,
  s : Socket,
  into : Bytes,
  from~ : Int = 0,
  len~ : Int = -1,
  timeout_ms~ : Int64 = -1L,
) -> Result[Datagram, IoError]
```

Waits for the next datagram, whoever sent it.

- **Errors**: `Invalid` (the part is empty or outside of `into`), `Closed`, `Canceled`, `TimedOut`, `Os`.
- **Buffer**: `into` stays yours. It is written before the call returns, never after.

### `Io::close_socket`

```pion
pub fn Io::close_socket(self : Io, s : Socket) -> Unit
```

As `Io::close`.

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

- **Errors**: `Invalid` (outside of `data` or of the buffer), `StaleBuffer`, `Closed`, `Os` (9: inherited across `fork`).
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

- **Errors**: `Invalid` (outside of the buffer or of `into`), `StaleBuffer`, `Closed`, `Os` (9: inherited across `fork`).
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

### `BatchWaker`

```pion
pub val struct BatchWaker
```

A handle that wakes a `Batch::wait` from any thread. It holds no strong reference and does not extend the lifetime of the `Batch` or its `Io`.

### `Batch::waker`

```pion
pub fn Batch::waker(self : Batch) -> BatchWaker
```

Returns a handle that can wake this batch's `wait` from any thread. Once called, `Batch::wait` sleeps even when no operations are in flight, honoring `timeout_ms`, until `BatchWaker::wake`, task cancel, or close, and does not return `Full` when every buffer is lent.

### `BatchWaker::wake`

```pion
pub fn BatchWaker::wake(self : BatchWaker) -> Result[Unit, IoError]
```

Wakes the batch's `Batch::wait`. Multiple calls before `wait` returns coalesce into one; calling before `wait` causes the next `wait` to return `Ok([])` immediately. No new event variant is added, so callers should check their own queue after every `wait` return regardless of what events it carried.

- **Errors**: `Closed` (the batch or its `Io` was closed), `Os` (9: inherited across `fork`).

### `Batch::wait`

```pion
pub fn Batch::wait(self : Batch, timeout_ms~ : Int64 = -1L) -> Result[Array[Done], IoError]
```

What has finished; waits for the first one. That comes before any error, and `Canceled` before `Closed`. Empty: nothing under way while the `Io` is open (unless `Batch::waker` was called), and that does not tell of a cancel; or, without either of these errors, the time is over, or `BatchWaker::wake` woke the wait. Always check your own queue after every return regardless of which events came back. It gives a few dozen at most, so that everyone has a turn: call it again for the rest.

- **Errors**: `Canceled` (the task that waits; its operations go on), `Closed` (also when the `Io` was shut down: the system is not asked again then, so an operation that it finished just before may go untold), `Full` (without a limit of time and only when `Batch::waker` was never called: receives of `Batch::recv_all` wait for a free buffer, and nothing else is under way), `NoConcurrency` (`Fibers` on Windows only, where a task needs a thread to wait here: there was none; its operations go on), `Os` (the waiting itself failed; when io_uring did, it stays so, and is none of `IoError::busy`: close the batch).
- **Buffer**: each event brings back the one of its operation.

### `Batch::close`

```pion
pub fn Batch::close(self : Batch) -> Unit
```

Cancels everything, waits until the system let go of every buffer, then frees them. Connections it accepted or made and did not report yet are closed. What it received and did not report yet is lost: to keep that, cancel the receive and wait for its event first. What it sent or wrote and did not report yet may be done, in part or not at all. When `wait` gave an error of io_uring itself before, a connection on which something came or went that was not reported is closed, too, as is whatever the kernel does not give back: everyone who uses that gets `Closed`.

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

`order`: which batch operations finish first, by number of submission (0, 1, ...); the others follow in the order they were submitted. Without `w` there are no threads. `start` and `concurrent` answer `NoConcurrency`.

### `Fake::io`

```pion
pub fn Fake::io(self : Fake) -> Io
```

The `Io` to hand to the code under test.

### `Fake::conn`

```pion
pub fn Fake::conn(self : Fake, incoming : Array[Feed], send_limit~ : Int = -1, try_send_limit~ : Int = -1) -> Conn
```

Each `recv` takes from the next piece only (short reads); after the last one the peer has finished. Sending fails with a lost connection after `send_limit` bytes. `try_send_limit`: at most so many bytes per `try_send` while `send_limit` allows (0: `Ok(0)` until `send_limit` is reached, then `Os(104)`; negative: unlimited).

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
