# aio

[中文说明](README.zh.md) · [Every type and function, with its errors](API.md)

One interface for sockets, files and tasks, with exchangeable implementations, after Zig's `std.Io`. A program takes
an `Io` and never asks how it works.

## Start here

A whole program: it connects to itself, sends "hello" and prints what came.

```pion
import "aio"

fn hello(world : World) -> Result[Unit, aio::IoError] {
  let io = aio::Io::open(world)?
  let l = io.listen("127.0.0.1", 0)?
  let client = io.connect("127.0.0.1", io.port(l)?)?
  let server = io.accept(l)?
  io.send(client, "hello".to_bytes())?
  let buf = Bytes::new(64)
  let n = io.recv(server, buf)?
  io_println(world, buf.slice(0, n).to_string())
  io.shutdown()
}

pub fn main(world : World) -> Int {
  match hello(world) {
    Ok(_) => 0
    Err(e) => {
      io_eprintln(world, e.message())
      1
    }
  }
}
```

```sh
pionc init --template cli demo
cd demo
pionc add aio --registry https://github.com/AFK-surf/pion-native.git
printf '\n[native]\nallow_deps = ["aio"]\n' >> pion.toml   # it brings C code, which a program has to allow
# put the program above into src/main.pion
pionc run .
```

Pion itself: [AFK-surf/pion](https://github.com/AFK-surf/pion).

What does the work is chosen in one place, where the `Io` is opened. Nothing else in a program changes:

```pion
let chosen = aio::Io::open(world)? // the library chooses
let yours = aio::Io::open(world, backend=aio::Backend::Epoll)? // or you do
let scripted = aio::Fake::new().io() // or a test writes down what happens
```

| Backend | How it works |
| --- | --- |
| `Uring` | Linux io_uring for batches |
| `Epoll` | epoll for batches, and a thread pool for files that are not in memory |
| `Kqueue` | kqueue of macOS and iOS for batches, and a thread pool for files |
| `Iocp` | the I/O completion port of Windows for batches, and a thread pool for files |
| `Threads` | a thread for every operation that waits |
| `Single` | the calling thread alone; nothing runs in the background |
| `Fake` | no kernel, no network, no disk: the test decides what arrives and what finishes first |

Linux has `Uring` and `Epoll`, macOS and iOS have `Kqueue`, Windows (10 and later) has `Iocp`, and all of them have
`Threads` and `Single`; asking for one of another system answers `Unsupported`. On Android the package builds and every
`Io::open` answers that; `Fake::new` panics there and says so. A program cannot plug in an implementation of its own yet.

## Direct calls and tasks

A call returns when it is done and works on your own `Bytes`:

```pion
fn serve(io : aio::Io, l : aio::Listener) -> aio::IoError {
  io.group(fn(g) {
    let why = accept_loop(io, l, g)
    io.cancel_group(g)
    why
  })
}

fn accept_loop(io : aio::Io, l : aio::Listener, g : Option[Scope]) -> aio::IoError {
  while true {
    match io.accept(l) {
      Ok(c) => {
        // No room for another task: this client is turned away, the others go on.
        if io.concurrent(g, fn() { echo(io, c) }) is Err(_) {
          io.close(c)
        }
      }
      Err(e) => {
        // Out of descriptors or memory for now; anything else ends the service.
        if !e.busy() || io.sleep(50L) is Err(_) {
          return e
        }
      }
    }
  }
  aio::IoError::Closed
}

fn echo(io : aio::Io, c : aio::Conn) -> Unit {
  let buf = Bytes::new(4096)
  while io.recv(c, buf) is Ok(n) && n > 0 {
    if io.send(c, buf, len=n) is Err(_) {
      break
    }
  }
  io.close(c)
}
```

- `group` waits for every task started in it.
- `async(g, f)` may run `f` at once, before it returns, or side by side.
- `concurrent(g, f)` runs `f` side by side with you, or answers `NoConcurrency`. Use it whenever `f` may wait for you.
- `wait(future)` gives the result, `cancel(future)` asks the task to stop first. A cancel reaches the task as
  `Err(Canceled)` from the next call that waits, once; the task then returns as usual. Only calls on the task's own `Io`
  count.
- `e.busy()`: the machine is short of something for now, wait a little and try again. Any other error of `accept` ends
  the listener. One client that fails must never end the service.
- `blocking(f)` is for calls that block or need a deep stack (SQLite, FFmpeg), `check()` for long computations. Use
  them now: today they cost nothing, and they keep a program right when tasks are no longer threads.

**Today each task is a thread.** `tasks~` (1024 unless you say otherwise) limits how many run at once. For thousands
of connections use a batch.

## Batch

Many operations under way in one thread. The batch owns the buffers: handing one over ends your value, and the event
brings it back, also when the operation failed.

```pion
let b = io.batch(ops=64, buf_size=16384)?
let _ = b.read_at(file, 0L, b.buf()?, tag=1L)?
let _ = b.read_at(file, 16384L, b.buf()?, tag=2L)?
while b.pending() > 0 {
  for d in b.wait()? {
    match d.event {
      aio::Event::Read(_, at, buf, Ok(n)) => {
        b.copy_out(buf, n, into, to=at.to_int())?
        b.free(move buf)
      }
      aio::Event::Read(_, _, buf, Err(_)) => b.free(move buf)
      _ => ()
    }
  }
}
b.close()
```

- Operations of one direction on one connection run in the order you submitted them. Everything else ends in any order.
- One `accept` lets in one client. Have as many of them under way as you want to let in at a time, 64 for instance: they
  end together when a crowd comes, and `wait` gives them by turns with everything else, so that nobody waits at the door
  behind all the work of those inside.
- `cancel(op)`: the operation still reports once, with its result if it was faster.
- `close` waits until the system has let go of every buffer.
- `examples/echo` is a whole server, written both ways: `pionc run packages/aio/examples/echo -- auto batch 7000`

## What every implementation guarantees

- Each operation ends exactly once. When a direct call has returned, or an event has given the buffer back, nobody
  touches that memory any more.
- The same errors, the same short reads (`recv`: at least one byte, 0 when the peer has finished; `read_at`: short only
  at the end of the file), the same results of cancel, close and time limits. `send` and `write_at` do all or fail.
- A client that gives up before it is accepted is skipped.
- `close` never waits. The handle is over at once, calls under way on it end with `Closed`, and the descriptor is closed
  by the last one that uses it. File reads and writes under way finish.
- Every handle carries a generation: one that is over answers `Closed` or `StaleBuffer`, and never reaches something
  newer.

## What differs

| | `Uring` | `Epoll` | `Kqueue` | `Iocp` | `Threads` | `Single` |
| --- | --- | --- | --- | --- | --- | --- |
| `async` | side by side; at once when there is no room | same | same | same | same | always at once |
| `concurrent` | yes, up to `tasks` | same | same | same | same | always `NoConcurrency` |
| Network operations of a batch | go on together | go on together | go on together | go on together | a thread each; `NoConcurrency` when there is no room | go on together |
| Files in a batch hold up the rest | no | no | no | no | no | yes |
| Threads of its own | none (the kernel may have some) | a pool, once a batch reads files that are not in memory | a pool, once a batch uses files | a pool, once a batch uses files; none for reads with `direct=true` | one for each waiting operation | none |

Order, speed and what overtakes what differ everywhere. A program that needs two things to go on at once has to say so
with `concurrent` or a batch.

System errors carry Linux's numbers on every system (`Os(104)`: reset by the peer), so a program compares them once. What
has no such number is 20000 plus the system's own.

On macOS and iOS, whichever implementation runs:

- The system has no way to read or write a file that tells when it is done, so a batch gives every file operation to a
  thread, also when the data is in memory. At most 32 of them go on at once.
- `sync` waits until the drive itself has written the data (`F_FULLFSYNC`), which takes much longer than `fsync`.
- `direct=true` reads and writes past the cache, but the system may still use what the cache already holds.
- A block device cannot be opened (`Invalid`).
- A listener keeps at most 128 clients waiting, unless the system was told otherwise (`kern.ipc.somaxconn`).

On Windows, whichever implementation runs:

- A `send` has ended once the system took the data. Windows takes a whole one, however large, while there is any room in
  the connection's buffer, so a peer that does not read is noticed a `send` or two later than on Linux.
- After a connection broke, `send` may say `Os(104)` or `Os(103)` where Linux says `Os(32)`.
- Time limits end up to a clock tick late (about 16 ms, unless the program asked the system for a finer one).
- `sync` needs a file opened for writing, else `Os(9)`.
- One port has one listener: a second one is refused, never let in beside the first. It opens files so that others may
  read, write, rename and delete them meanwhile, as on Linux.

**The library does not guess about deadlocks.** Two tasks that wait for each other wait for ever, unless you set a time
limit: an `Io` cannot know whether another thread will still wake one of them. `Stuck` has one meaning only: a task
called `shutdown` on the `Io` it runs in.

## Which one runs

`Auto` tries io_uring with a real operation, and takes epoll where the kernel or a container refuses it; on Windows
it takes `Iocp`, on macOS and iOS `Kqueue`. `io.info()` tells which one runs and why. Asking for `Uring` by name fails instead of quietly taking another. Direct calls are the
same code on every backend: one thread that waits for one thing gains nothing from io_uring.

`Auto` prefers io_uring because many `direct` reads at once cost a fraction of what they cost with epoll and threads, and
because serving connections costs no more with it than with epoll.

### What was measured

On Linux only: three idle machines of GitHub (4 virtual processors, AMD EPYC, Linux 7.0), one thread serving, everything on
the loopback; medians. "By hand" is a loop over epoll that shares one buffer among all connections, as `std/net` does it.

Processor time for one answer of an echo server with 64-byte messages, against the loop by hand:

| Connections | `Uring` | `Epoll` |
| --- | --- | --- |
| 1 | 10% more | 3% more |
| 100 | no difference beyond the noise | no difference beyond the noise |
| 5000 | **30% more** | **37% more** |

With 100 connections one round differed from the next by up to 30%, more than the servers from each other. Thousands of busy connections cost more here than by hand; a program that needs the last bit there should not use a batch.

5000 clients at once, all of whom talk without a pause: until the last one had its first answer.

| | `Uring` | `Epoll` | By hand |
| --- | --- | --- | --- |
| All connected, then all begin to talk | 0.11 s | 0.10 s | 0.10 s |
| 1000 are talking, 4000 more come; 64 `accept` under way | 0.13 s | 0.14 s | 0.20 s |
| The same with one `accept` under way | 0.88 s | 1.00 s | |

Processor time for one read of 4 KB at a random place, in µs (range over the three machines):

| | `pread` | `Uring` | `Epoll` |
| --- | --- | --- | --- |
| In memory, one at a time | 0.7 to 0.9 | 1.1 to 1.4 | 0.9 to 1.1 |
| In memory, 32 at a time | 1.1 | 0.8 to 0.9 | 0.9 to 1.0 |
| `direct`, one at a time | 6 to 11 | 6 to 11 | 20 to 31 |
| `direct`, 32 at a time | 9 to 10 | 3.5 to 4.2 | 27 to 29 |

Reading a file from front to back is no faster with io_uring. These are numbers of the C part; the Pion side adds a little
to each operation.

On Windows and macOS nothing about speed has been measured at all. What was checked there is that it works: the test suite
runs on GitHub's Windows Server 2025 and macOS 15 machines, for every change, and ran on a Mac with macOS 27.3. For iOS the
C part was compiled, for devices and for the simulator; nothing ever ran there, neither on a device nor in the simulator.

## Limits

- `ops` is 1 to 32000 a batch, `tasks` 1 to 32768 an `Io`.
- A `Batch` belongs to the thread that opened it. `Io`, `Conn`, `Listener` and `File` may go to any thread.
- Do not let another thread change a `Bytes` while a call works on it, for instance through a global. The compiler
  refuses the usual ways to do that, but not this one.
- `Io::connect` looks names up with the system's resolver, which nothing can cancel or limit. `Batch::connect` takes an
  address only.
- With `direct=true` (past the page cache), positions, lengths and buffers have to be aligned to 512 bytes, else
  `Invalid`. The buffers of a batch are, from 512 bytes up (whatever `buf_size` is); a `Bytes` of your own may not be.
- A task that waits holds one `eventfd` (on macOS a kqueue, on Windows an event), so count two descriptors for each connection that has a task. On macOS a listener has a second descriptor too.
- When io_uring itself fails under a batch, `wait` gives what had finished, then that error every time: close the batch
  and open another.

## Tests

```sh
sh scripts/c-suite.sh aio                 # C11 suite on every backend: -O2 -Werror, ASan+UBSan, TSan
pionc test --json packages/aio            # the Pion side, on the fake
pionc run packages/aio/e2e/threads        # one program on every implementation
pionc run packages/aio/e2e/docs           # API.md and the examples here against the code
```

`PION_AIO_REQUIRE_URING=1` makes a kernel that refuses io_uring a failure instead of a note.
