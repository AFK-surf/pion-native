# aio

[中文说明](README.zh.md) · [Every type and function, with its errors](API.md)

One interface for sockets, files and tasks, with exchangeable implementations, after Zig's `std.Io`
([compared here](ZIG.zh.md), in Chinese). A program takes
an `Io` and never asks how it works.

**What io_uring, epoll, kqueue and IOCP do here today is [`Batch`](#batch) alone.** Ordinary calls (`io.recv(c, buf)`) and tasks are
the same on all of these: a call that has to wait blocks its thread, and each task is a thread. Another one of them changes
neither their speed nor how many tasks a machine can hold. For thousands of connections write a batch. The one exception
is an experiment, [`Fibers`](#fibers-an-experiment).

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

It takes `pionc`, `git` and a C compiler with its headers (Debian and Ubuntu: `apt install git gcc libc6-dev`). Where `git` is
missing, `pionc add` says no more than `exit 127`.

```sh
pionc init --template cli demo
cd demo
pionc add aio --registry https://github.com/AFK-surf/pion-native.git
printf '\n[native]\nallow_deps = ["aio"]\n' >> pion.toml   # it brings C code, which a program has to allow
# put the program above into src/main.pion
pionc run .
```

Pion itself: [AFK-surf/pion](https://github.com/AFK-surf/pion).

What does the work is chosen in one place, where the `Io` is opened. Nothing else in a program changes (nor, for ordinary
calls and tasks, does their speed, see above):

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
| `Fibers` | an experiment on Linux and macOS: many tasks on one thread, or on several with `cores=`, and io_uring or a kqueue for everything that waits |
| `Fake` | no kernel, no network, no disk: the test decides what arrives and what finishes first |

Linux has `Uring`, `Epoll` and `Fibers` (x86-64 and arm64), macOS has `Kqueue` and `Fibers`, iOS has `Kqueue`, Windows (10 and later) has `Iocp`, and all of them have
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
        let _ = io.concurrent(g, fn() { echo(io, c) })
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
}
```

**Nothing has to be closed.** A connection, a listener or a file closes when nobody has it any more: no variable, no task, no
list, no operation under way. So an early `return` or `?` leaves nothing open. `io.close(c)` closes it earlier, for everybody.

Several things at once, and when one fails, the others stop:

```pion
let sizes = io.all(files, fn(f) { io.size(f) })?
```

`all` gives what each one returned, in the order of the items, however many there are. The first error stops the rest and comes
back once all of them have ended.

- `group` waits for every task started in it.
- `async(g, f)` may run `f` at once, before it returns, or side by side.
- `concurrent(g, f)` runs `f` side by side with you, or answers `NoConcurrency`; `Os(11)` when the system has no thread
  left (`busy()`). Use it whenever `f` may wait for you.
- `wait(future)` gives what the task returned, as it is and without a `Result` around it; `cancel(future)` asks the task to
  stop first and then gives the same: a task that can fail returns a `Result` itself. A cancel reaches the task as
  `Err(Canceled)` from the next call that waits, once; the task then returns as usual. Only calls on the task's own `Io`
  count.
- `e.busy()`: the machine is short of something for now, wait a little and try again. Any other error of `accept` ends
  the listener. One client that fails must never end the service.
- `blocking(f)` is for calls that block or need a deep stack (SQLite, FFmpeg), `check()` for long computations. Where a
  task is a thread they cost nothing. With `Fibers` the first runs `f` on another thread, as many as there are such
  calls at a time, and the second lets others go on. Up to 16 of those threads stay for the next calls, until nothing came
  for 10 seconds or the `Io` is shut down.
- `open_file(path, write=true)` keeps what is in the file already. To write one anew add `truncate=true`, or the end of a
  longer old one stays behind the new text.

**Today each task is a thread**, except with `Fibers`. `tasks~` (1024 unless you say otherwise) limits how many run at
once: the server above turns away 976 of 2000 clients until you open its `Io` with more. For thousands of connections use a batch.

## Files by name

```pion
pub fn save(io : aio::Io, dir : String, data : Bytes) -> Result[Unit, aio::IoError] {
  io.create_dir_path(dir)?
  let f = io.open_file(dir + "/state.new", write=true, truncate=true)?
  io.write_at(f, 0L, data)?
  io.sync(f)?
  io.close_file(f)
  io.rename(dir + "/state.new", dir + "/state")
}
```

`delete_file`, `delete_dir`, `rename`, `create_dir`, `create_dir_path` (with all above it), `stat_file` and `list_dir` take a
path: absolute, or from where the program runs. `stat(f)` asks about a file that is open. Once one of these has begun, a
cancel does not break it off. With `Fibers` they do not hold up the other tasks.

## Addresses and datagrams

- `peer_address(c)` and `local_address(c)` tell the two ends of a connection. An `Address` has `host()`, `port()` and
  `to_string()` (`[::1]:80`), and `==` compares two. `Address::parse` reads one that is written out, `lookup` asks for all of a name.
- `shutdown_send(c)` ends only the sending side: the peer reads the end, and its answer still arrives.

UDP goes through a `Socket`:

```pion
pub fn answer(io : aio::Io, port : Int) -> aio::IoError {
  let s = match io.bind("::", port) {
    Ok(s) => s
    Err(e) => return e
  }
  let buf = Bytes::new(2048)
  while true {
    match io.receive_from(s, buf) {
      Ok(d) => {
        let _ = io.send_to(s, d.from, buf, len=d.len)
      }
      Err(e) => return e
    }
  }
  aio::IoError::Closed
}
```

A datagram arrives whole, or not at all; `cut` says that it was longer than the buffer. `Batch` has no operations for them yet.

## Waiting for other tasks

**A wait that a cancel should end goes through `io`:** `io.take(channel)`, `io.put(channel, value)` and `io.lock(lock, f)`.
They return `Err(Canceled)` like any other call. The `recv` and `send` of a `Channel`, and a `Mutex`, know nothing of a cancel and wait on.

```pion
pub fn count_up(io : aio::Io, names : Channel[String], total : aio::Lock[Int64]) -> Result[Unit, aio::IoError] {
  while io.take(names)? is Some(name) {
    let size = io.stat_file(name)?.size
    io.lock(total, fn(t) { (t + size, ()) })?
  }
  Ok(())
}
```

A `Channel` is Pion's own, and others may use its `recv` and `send` at the same time. `Lock` is this library's: it holds the value it guards, `f` gets that and returns the new
one, together with what `io.lock` is to return.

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
- `ops` counts the operations without a buffer (`accept`, `connect`, `sync`, `timer`, `recv_all`), and there are as many
  buffers. So whoever holds a buffer can always start something with it.
- `examples/echo` is a whole server, written three ways: `pionc run packages/aio/examples/echo -- auto standing 7000`

### One receive for the whole connection

`recv_all(c)` is submitted once and brings a `Received` for every piece that comes, each in a buffer of the batch.
A connection that waits holds no buffer. With io_uring and a thousand connections or more it cost less processor time than a `recv`
for every message on Linux 7.0 and 6.8, but 15% more on a machine with 6.12 ([the numbers](#one-more-machine)); elsewhere it costs the same. It works the same on every implementation:

```pion
aio::Event::Received(c, buf, Ok(n)) if n > 0 => {
  if b.send(c, move buf, len=n) is Err(_) {
    io.close(c) // ends its receive as well
  }
}
// The client has finished: its connection closes after the last answer.
aio::Event::Received(_, _, _) => ()
aio::Event::Sent(c, buf, sent) => {
  b.free(move buf)
  if sent is Err(_) {
    io.close(c)
  }
}
```

- The last event brings no data: `Ok(0)` (the peer finished) or `Err`. Until then `pending()` counts the receive.
- **It runs ahead of your answers.** The end may come while a `send` is still on its way, and an `io.close(c)` there would
  cut that off. Leave it out, as here: the answers under way keep the connection open, and it closes after the last one.
- Give every buffer back. While none is free the receive pauses: nothing is lost, the peer just gets slower, and it goes
  on once one is back. When nothing else can wake a `wait` without a limit of time either, it answers `Full` instead of
  waiting for ever. The compiler does not notice a buffer that was forgotten.
- A second receive on the same connection meanwhile is refused (`Invalid`).
- After `cancel` or `close`, what was received by then still comes, then the end.

## Fibers, an experiment

```pion
let many = aio::Io::open(world, backend=aio::Backend::Fibers, tasks=20000)?
```

With this line the server above, not a word of it changed, holds thousands of clients on one thread, and io_uring does all
its waiting, on macOS (since 0.11.0) a kqueue. Every task has a stack of its own. While it waits, others run: in a call of this library, and also in Pion's
own `Channel`, `Mutex`, `scope` and `sleep_ms`. `Auto` never takes it, and it may change or go. What to know before you
try it:

- **Use 0.9.2 or later.** Up to 0.9.1 a task that waited for a `Channel` with `recv_timeout` could run twice, and the program's
  memory was damaged, when another thread sent to it just as some 255 operations of its thread had not gone to the system yet.
- **By itself it uses one core**: every task runs on the thread that opened its group. `open(.., cores=4)` lets it use up to
  four, `cores=0` as many as the process may use, by its affinity and by the limit of its container (`cpu.max`; on macOS all the machine has), and the
  program stays the same. The threads come when there is work for them and stay until `shutdown`. It is worth it for thousands
  of connections, or where each task computes for more than some 10 to 20 µs; [smaller ones](#more-than-one-core) get slower.
- **With many tasks that can go on, groups of them take turns**. While fewer than 128 can go on at once on a thread, each
  goes on in the order in which they became ready, as before. From there on 64 go on again and again for a while, then the next 64: what they need is
  still in the processor's cache, and a server with 5000 busy clients gives about a third more answers. The price: most answers come
  within a millisecond, but one request in six or so waits for a whole round, which is up to 0.3 s; with 500 clients it is 10 ms. Nobody waits longer than 0.3 s as long as the core
  can serve everybody once in that time; with 30,000 clients who never pause the longest wait was half a second. On average a
  request waits less than before, since more are answered. Where the core is not busy nothing changes. Whoever needs every answer within a few milliseconds has to leave
  the core room, or use more of them.
- **A task that has begun stays on its thread**, also with more than one core. When its turn comes a new one goes where the
  fewest have begun, unless tasks of late were over without ever waiting; and a thread with nothing to do takes one that has
  not begun from a thread that does not get on. So the connections of a server spread evenly, but not by how busy each one
  turns out to be: when all who talk happen to be on one core, the others cannot help it.
- **Whoever does not wait holds up the others on its thread**: a long computation (`io.check()` in it lets them go on), and a C library
  that sleeps, SQLite for instance. Put that into `io.blocking`, which gives it a thread meanwhile. When one task has kept its thread for 5 seconds, a line on stderr says so.
- A `#thread_local` value belongs to the thread, so the tasks there share it, as they share what a C library keeps there. Which
  tasks those are nobody can tell beforehand, unless there is one core: then it is all of a group.
- Another task may run wherever yours waits. A `Mutex` keeps them out all the same.
- A task has 8 MiB of stack, as a thread does, and only what it used takes memory. One that needs more ends the program with
  a message that says so, unless the program handles `SIGSEGV` (on macOS `SIGBUS`) itself. A single C function whose own variables take more than
  1 MiB may step over the guard below the stack and write into something else, as on any thread.
- A `Mutex` that somebody took while no `Io` with `Fibers` was open, and still has, is one this library knows nothing of: a
  task that wants it keeps its thread asleep until it is free. Open the `Io` first.
- Files: a read that the page cache can answer and a write of up to 64 KiB through the cache are done at once, since the ring
  takes some ten times as long for a small write. Everything else waits in the ring. The system may keep a write waiting when
  too much is not on the disk yet; when that kept the thread for more than 1 ms, twice in a row, writes go through the ring
  for a hundred times as long, then it tries again. On macOS nothing can wait for a file but a thread: a small read and a small
  write are done at once, and go to one of the threads for files (32 at most) for as long as such a call was seen to wait; large
  ones, `sync` and `direct` always do.
- A task has its stack from its first step to its last, so ten thousand that never wait need one, for all of them. Whoever
  starts a task may let others go first, once 64 it started have not begun. Every stack takes two mappings, of which Linux
  gives a process 65530 (`vm.max_map_count`): about 32,000 tasks that have begun. When the system has no memory for another
  stack, a new task waits for that of one that ends, and while the thread has none to spare `concurrent` answers `Os(12)`.
  macOS has no such limit; 20,000 tasks at once were tried there. Stacks that nobody needed for a while go back to the
  system, all but 64 of a thread.
- A read or write of a file goes on to its end when its task is canceled, as with threads.
- If io_uring itself fails, or on macOS the kqueue, the program ends: with io_uring the kernel may still be writing to
  what the tasks gave it, and without a kqueue no task could be told to go on.
- AddressSanitizer and ThreadSanitizer have to be told of each change of the stack. That is done where the C part is built
  with one of them (GCC's `-fsanitize=address` or `thread`), and nothing is known of other such tools.
- **It needs `pionc` to link the program.** Pion's own waits come to this library through the linker (`--wrap`, on macOS
  `-interposable`, in this package's `pion.toml`). A program that something else links gets `Unsupported` from `open`.
  So does one that is linked for a macOS before 12 (`MACOSX_DEPLOYMENT_TARGET`), unless its own `pion.toml` adds
  `-Wl,-bind_at_load` to the `flags` of `[link.macos]`. In every program with this package a `Channel` is
  this library's own on Linux and macOS because of that, also without `Fibers`, and does what Pion's does; between threads
  a value took 13 to 37% less time than with Pion's (Linux, four of GitHub's machines). A call of a `Mutex` goes through this
  library: 2 to 4 ns more on Linux; on macOS neither was measured.

### What was measured of `Fibers`

On Linux only, as [below](#what-was-measured): three idle machines of GitHub (ext4) for each of two kernels, one core for the server
unless a row says two, everything on the loopback, medians of nine rounds, those of `Fibers` and `zio` of 14 or more. The same echo server, written in Pion, on `Fibers`, on `Threads` and as a `Batch`, and
one written in Zig. The clock starts when all clients were taken and answered once. Processor time for one answer, against
a loop over epoll by hand in C; clients that answer at once keep the core busy, in the last two rows they send 40,000
messages a second. The numbers of `Fibers` are of 26 December 2026, on the same kinds of machines, the others from before:

| Connections | Linux | `Fibers` | `Threads` | `Batch`, `recv`, `Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | the same | **75% more** | the same | **45% more** | **19% more** |
| 100 | 6.8 | the same | **79% more** | 3% less | **77% more** | 8% more |
| 5000 | 7.0 | **20% less** | **80% more** | the same | **56% more** | **51% more** |
| 5000 | 6.8 | **14% less** | **56% more** | 6% more | **39% more** | **33% more** |
| 5000, not busy all the time | 7.0 | 7% more | **57% more** | **12% more** | **39% more** | **21% more** |
| 5000, not busy all the time | 6.8 | the same | **56% more** | 7% more | **45% more** | **12% more** |

With 5000 clients who talk without a pause:

| 5000 connections | Linux | By hand | `Fibers` | Zig 0.18-dev `Evented` | `zio` |
| --- | --- | --- | --- | --- | --- |
| One core, answers a second | 7.0 | 74,000 | 100,000 | 57,000 | 93,000 |
| One core, answers a second | 6.8 | 87,000 | 107,000 | 62,000 | 102,000 |
| One core, half of the answers take at most | 7.0 | 67 ms | 0.63 ms | 90 ms | 1.9 ms |
| One core, half of the answers take at most | 6.8 | 61 ms | 0.59 ms | 81 ms | 1.7 ms |
| One core, the slowest 1% | 7.0 | 71 ms | 290 ms | 94 ms | 328 ms |
| One core, the slowest 1% | 6.8 | 70 ms | 290 ms | 91 ms | 328 ms |
| One core, the longest wait | 7.0 | 72 ms | 291 ms | 94 ms | 1117 ms |
| One core, the longest wait | 6.8 | 71 ms | 291 ms | 92 ms | 970 ms |
| Two cores, answers a second | 7.0 |  | 196,000 | 108,000 | 207,000 |
| Two cores, answers a second | 6.8 |  | 168,000 | 158,000 | 161,000 |
| Two cores, half of the answers take at most | 7.0 |  | 25 ms | 48 ms | 2.1 ms |
| Two cores, half of the answers take at most | 6.8 |  | 30 ms | 37 ms | 28 ms |
| Two cores, the slowest 1% | 7.0 |  | 135 ms | 78 ms | 159 ms |
| Two cores, the slowest 1% | 6.8 |  | 34 ms | 59 ms | 47 ms |
| Two cores, the longest wait | 7.0 |  | 159 ms | 81 ms | 468 ms |
| Two cores, the longest wait | 6.8 |  | 37 ms | 65 ms | 153 ms |
| Memory, page tables too | 7.0 | 2 MB | 66 MB | 80 MB | 64 MB |
| Memory, page tables too | 6.8 | 2 MB | 66 MB | 80 MB | 64 MB |

The others, measured before that on other machines of the same kinds, so compare with the loop by hand of their own row:

| 5000 connections | Linux | By hand | `Threads` | `Batch`, `recv`, `Uring` | Zig 0.17.1 `Threaded` |
| --- | --- | --- | --- | --- | --- |
| One core, answers a second | 7.0 | 99,000 | 55,000 | 98,000 | 63,000 |
| One core, answers a second | 6.8 | 81,000 | 52,000 | 76,000 | 58,000 |
| One core, the slowest 1% | 7.0 | 52 ms | 180 ms | 52 ms | 181 ms |
| One core, the slowest 1% | 6.8 | 63 ms | 222 ms | 67 ms | 1201 ms |
| Two cores, answers a second | 7.0 |  | 96,000 |  | 107,000 |
| Two cores, answers a second | 6.8 |  | 115,000 |  | 127,000 |
| Memory, page tables too | 7.0 | 2 MB | 113 MB | 29 MB | 1332 MB |
| Memory, page tables too | 6.8 | 2 MB | 113 MB | 29 MB | 1332 MB |

Another machine gave other numbers in places, for the memory of Zig's `Evented` and for `Threads` above all: [see there](#one-more-machine).

Processor time for 4 KB of a file on ext4, through the page cache unless it says `direct`:

| 4 KB each, µs | Linux | `pread`, `pwrite` | `Fibers` | `Threads` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- |
| Read, in memory, one at a time | 7.0 | 0.6 | 0.9 | 0.8 | 0.7 | 1.1 |
| Read, in memory, one at a time | 6.8 | 0.9 | 1.1 | 1.0 | 1.0 | 1.3 |
| Read, in memory, 32 at a time | 7.0 | 0.9 | 0.9 | 1.0 | 1.0 | 1.1 |
| Read, in memory, 32 at a time | 6.8 | 1.4 | 1.1 | 1.6 | 1.5 | 1.7 |
| Write, one at a time | 7.0 | 3.5 | 3.5 | 3.3 | 3.2 | 16.5 |
| Write, one at a time | 6.8 | 1.4 | 1.4 | 1.4 | 1.5 | 16.7 |
| Write, 32 at a time | 7.0 | 12.7 | 3.5 | 12.9 | 13.0 | 13.9 |
| Write, 32 at a time | 6.8 | 5.7 | 1.5 | 5.7 | 5.6 | 6.8 |
| `direct` read, 32 at a time | 7.0 | 8.0 | 3.7 | 8.3 | 8.1 | 6.1 |
| `direct` read, 32 at a time | 6.8 | 11.7 | 5.0 | 12.6 | 11.5 | 9.0 |
| `direct` write, 32 at a time | 7.0 | 9.3 | 3.7 | 8.9 | 9.0 | 5.6 |
| `direct` write, 32 at a time | 6.8 | 14.9 | 3.8 | 13.0 | 14.7 | 7.7 |

#### More than one core

The same server with `cores=2` and Zig 0.18-dev `Evented` on the same two cores, answers a second, medians of 22 rounds
on two machines for each kernel. The last column is the median of what each round gave, so it can differ from what the two numbers before it say:

| Clients | Who talks | Linux | `Fibers` | Zig 0.18-dev `Evented` |  |
| --- | --- | --- | --- | --- | --- |
| 100 | all | 7.0 | 270,000 | 199,000 | **10% more** |
| 100 | all | 6.8 | 208,000 | 234,000 | 2% more |
| 100 | half of them, drawn at random | 7.0 | 207,000 | 201,000 | 9% more |
| 100 | half of them, drawn at random | 6.8 | 244,000 | 232,000 | 4% more |
| 100 | half of them, all on one core | 7.0 | 133,000 | 200,000 | **40% less** |
| 100 | half of them, all on one core | 6.8 | 151,000 | 234,000 | **31% less** |
| 5000 | all | 7.0 | 196,000 | 108,000 | **59% more** |
| 5000 | all | 6.8 | 168,000 | 158,000 | **49% more** |
| 5000 | half of them, drawn at random | 7.0 | 176,000 | 147,000 | **22% more** |
| 5000 | half of them, drawn at random | 6.8 | 223,000 | 191,000 | **15% more** |
| 5000 | half of them, all on one core | 7.0 | 151,000 | 149,000 | **18% less** |
| 5000 | half of them, all on one core | 6.8 | 126,000 | 183,000 | **22% less** |

Half of them, all on one core, is the worst there is: a task that has begun stays where it is, so one core does all the work and
the other sleeps. Zig moves tasks. Drawn at random is what a program sees as a rule. Where a few clients make most of the work,
let the handler start new tasks for what it computes: those do go to the other core. Several `Io`s with one core each help only
if the program itself decides which client goes where.

Small tasks that never wait, all of one `io.all` in a group that is open already, µs for the whole call:

| Tasks | Each computes | Linux | One core | `cores=2` | `cores=4` |
| --- | --- | --- | --- | --- | --- |
| 1 | nothing | 7.0 | 0.7 | 1.0 | 1.0 |
| 1 | nothing | 6.8 | 0.8 | 1.1 | 1.1 |
| 4 | nothing | 7.0 | 2.4 | 3.6 | 4.6 |
| 4 | nothing | 6.8 | 2.7 | 3.9 | 3.8 |
| 16 | nothing | 7.0 | 8.8 | 13.1 | 13.1 |
| 16 | nothing | 6.8 | 8.8 | 13.2 | 12.8 |
| 1 | 12 µs | 7.0 | 12.4 | 12.7 | 12.8 |
| 1 | 12 µs | 6.8 | 12.4 | 12.6 | 12.6 |
| 2 | 12 µs | 7.0 | 24.4 | 28.2 | 28.1 |
| 2 | 12 µs | 6.8 | 24.4 | 29.3 | 29.4 |
| 4 | 12 µs | 7.0 | 48.2 | 42.2 | 42.1 |
| 4 | 12 µs | 6.8 | 48.2 | 43.1 | 47.5 |
| 16 | 12 µs | 7.0 | 192 | 152 | 139 |
| 16 | 12 µs | 6.8 | 192 | 151 | 138 |

So more cores are worth it from some 10 to 20 µs in each task and several of them, or with many connections. A single
task that is waited for at once, as here, begins on the thread that waits, without waking another one. One that you `start`
while you compute yourself goes to another core: 20 ms there and 20 ms here take 20 ms together with `cores=2`.

#### Against zio

[zio](https://github.com/lalinsky/zio) is another `std.Io` written in Zig, here its release 0.20.1 built with Zig 0.17.1. Pinned means
`.scheduling = .pinned`: a task that has begun stays on its thread, as with `Fibers`. The rest is what zio does by default. Measured as above, 22 to 136 rounds
for each number; answers a second against `Fibers` in the same round, and "the same" where the rounds do not tell which is faster. Measured on 26 December 2026.

| Cores | Clients | Who talks | Linux | `zio` | `zio`, pinned | The slowest 1%: `Fibers` | `zio` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 100 | all | 7.0 | the same | 4% more | 1.1 ms | 1.1 ms |
| 1 | 100 | all | 6.8 | 9% more | the same | 1.0 ms | 0.94 ms |
| 1 | 100 | half of them, drawn at random | 7.0 | 5% more | 8% more | 0.53 ms | 0.47 ms |
| 1 | 100 | half of them, drawn at random | 6.8 | **11% more** | 9% more | 0.50 ms | 0.48 ms |
| 1 | 5000 | all | 7.0 | 7% less | **38% less** | 290 ms | 328 ms |
| 1 | 5000 | all | 6.8 | 5% less | **30% less** | 290 ms | 328 ms |
| 1 | 5000 | half of them, drawn at random | 7.0 | 8% less | **35% less** | 159 ms | 231 ms |
| 1 | 5000 | half of them, drawn at random | 6.8 | 4% less | **34% less** | 159 ms | 195 ms |
| 2 | 100 | all | 7.0 | 1% more | 3% more | 0.55 ms | 0.56 ms |
| 2 | 100 | all | 6.8 | the same | 4% more | 0.93 ms | 0.89 ms |
| 2 | 100 | half of them, drawn at random | 7.0 | the same | 3% more | 0.33 ms | 0.37 ms |
| 2 | 100 | half of them, drawn at random | 6.8 | the same | 1% more | 0.38 ms | 0.39 ms |
| 2 | 100 | half of them, all on one core | 7.0 | **74% more** | 9% more | 0.43 ms | 0.46 ms |
| 2 | 100 | half of them, all on one core | 6.8 | **40% more** | the same | 0.39 ms | 0.45 ms |
| 2 | 5000 | all | 7.0 | 5% less | **17% less** | 135 ms | 159 ms |
| 2 | 5000 | all | 6.8 | 5% less | **11% less** | 34 ms | 47 ms |
| 2 | 5000 | half of them, drawn at random | 7.0 | 4% more | **11% less** | 77 ms | 84 ms |
| 2 | 5000 | half of them, drawn at random | 6.8 | the same | the same | 70 ms | 74 ms |
| 2 | 5000 | half of them, all on one core | 7.0 | **46% more** | **17% less** | 154 ms | 75 ms |
| 2 | 5000 | half of them, all on one core | 6.8 | **47% more** | 7% less | 151 ms | 31 ms |

Processor time for 4 KB of a file, µs (ext4, through the page cache):

| | Cores | Linux | `Fibers` | `zio` |
| --- | --- | --- | --- | --- |
| Read, in memory, one at a time | 1 | 7.0 | **1.2** | 1.9 |
| Read, in memory, one at a time | 1 | 6.8 | **1.6** | 2.2 |
| Read, in memory, 32 at a time | 1 | 7.0 | 1.1 | 1.1 |
| Read, in memory, 32 at a time | 1 | 6.8 | 1.3 | 1.3 |
| Write, one at a time | 1 | 7.0 | **4.3** | 12.3 |
| Write, one at a time | 1 | 6.8 | **2.1** | 10.2 |
| Write, 32 at a time | 1 | 7.0 | **4.6** | 5.4 |
| Write, 32 at a time | 1 | 6.8 | **2.2** | 3.4 |
| Read, in memory, one at a time | 2 | 7.0 | **1.2** | 1.9 |
| Read, in memory, one at a time | 2 | 6.8 | **1.6** | 2.2 |
| Read, in memory, 32 at a time | 2 | 7.0 | 1.6 | **1.5** |
| Read, in memory, 32 at a time | 2 | 6.8 | 1.9 | **1.7** |
| Write, one at a time | 2 | 7.0 | **4.3** | 31.4 |
| Write, one at a time | 2 | 6.8 | **2.0** | 29.0 |
| Write, 32 at a time | 2 | 7.0 | **8.9** | 12.0 |
| Write, 32 at a time | 2 | 6.8 | **3.0** | 4.9 |

Built with a Pion from before 26 December 2026, a small read takes two to three times as long on an AMD EPYC 7763: large blocks of memory then began
16 bytes behind the start of a page, and this processor is slow to copy to just that place.

**Many clients on one core.** Both serve a group of clients again and again before the next one gets its turn: fast, since what they need is still in the
processor's cache. `zio` has a queue of 256 tasks at hand, and the rest wait in a shared one from which a busy core takes 3 at a time; `Fibers` lets 64 go on and
sees to it that the whole round takes no more than 0.3 s. So the longest wait is a third of `zio`'s, or less. Here with 5000 clients that wait a little after an answer before they send again:

| Sends again after | Linux | `zio` | Half of the answers take at most: `Fibers` | `zio` | The slowest 1%: `Fibers` | `zio` | The longest wait: `Fibers` | `zio` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| at once | 7.0 | 7% less | 0.63 ms | 1.9 ms | 290 ms | 328 ms | 291 ms | 1117 ms |
| at once | 6.8 | 5% less | 0.59 ms | 1.7 ms | 290 ms | 328 ms | 291 ms | 970 ms |
| 0.2 ms | 7.0 | 10% less | 0.26 ms | 1.3 ms | 290 ms | 324 ms | 291 ms | 959 ms |
| 0.2 ms | 6.8 | **11% less** | 0.23 ms | 1.1 ms | 288 ms | 323 ms | 291 ms | 805 ms |
| 1 ms | 7.0 | **10% less** | 0.46 ms | 0.75 ms | 286 ms | 336 ms | 291 ms | 970 ms |
| 1 ms | 6.8 | **13% less** | 0.46 ms | 0.70 ms | 287 ms | 284 ms | 290 ms | 772 ms |
| 5 ms | 7.0 | **11% less** | 0.46 ms | 0.87 ms | 267 ms | 323 ms | 291 ms | 952 ms |
| 5 ms | 6.8 | **12% less** | 0.59 ms | 0.77 ms | 263 ms | 314 ms | 290 ms | 791 ms |

And with other numbers of clients, who send again at once. 30,000 cannot all be served within 0.3 s: everybody gets a turn all the same, so the whole round takes longer. With 500 about half of the
answers come within a millisecond and the others after a whole round, so what half of them take at most is one or the other.

| Clients | Linux | `zio` | Half of the answers take at most: `Fibers` | `zio` | The longest wait: `Fibers` | `zio` |
| --- | --- | --- | --- | --- | --- | --- |
| 500 | 7.0 | 7% less | 8.2 ms | 2.1 ms | 10 ms | 83 ms |
| 500 | 6.8 | 7% less | 0.66 ms | 1.6 ms | 9 ms | 70 ms |
| 1000 | 7.0 | 5% less | 0.78 ms | 2.2 ms | 34 ms | 194 ms |
| 1000 | 6.8 | 4% less | 0.57 ms | 1.7 ms | 33 ms | 164 ms |
| 2000 | 7.0 | 6% less | 0.79 ms | 2.4 ms | 130 ms | 422 ms |
| 2000 | 6.8 | 7% less | 0.57 ms | 1.8 ms | 129 ms | 365 ms |
| 10000 | 7.0 | the same | 0.65 ms | 1.7 ms | 291 ms | 1955 ms |
| 10000 | 6.8 | the same | 0.64 ms | 1.7 ms | 291 ms | 1960 ms |
| 30000 | 7.0 | **13% more** | 449 ms | 1.6 ms | 471 ms | 4162 ms |
| 30000 | 6.8 | **15% more** | 429 ms | 1.6 ms | 456 ms | 4077 ms |

- **With 5000 busy clients on one core `Fibers` gives more answers a second than `zio`**, and nobody waits longer than 0.3 s, where `zio` lets some wait for nearly a second.
- **With 30,000 it is the other way round**: `zio` gives more, and lets some wait for 4 s, `Fibers` for half a second.
- **When the core is not busy `zio` takes 6 to 8% more processor time for an answer**, and there is next to no wait with either:

| 5000 clients, one core, messages a second in all | Linux | `Fibers`, one answer | `zio` |
| --- | --- | --- | --- |
| 30,000 | 7.0 | 18.2 µs | 7% more |
| 30,000 | 6.8 | 15.1 µs | 7% more |
| 40,000 | 7.0 | 18.1 µs | 8% more |
| 40,000 | 6.8 | 15.0 µs | 6% more |
| 50,000 | 7.0 | 16.0 µs | 7% more |
| 50,000 | 6.8 | 13.6 µs | 7% more |

#### One more machine

An AMD Ryzen 7 PRO 8845HS with Linux 6.12.122 and btrfs, medians of seven rounds, measured by somebody who did not write the
library. It does not agree with the tables above everywhere, so measure on yours. 5000 clients that talk without a pause, one
core for the server:

| | Answers a second | The slowest 1% | Memory, page tables too |
| --- | --- | --- | --- |
| A loop over epoll by hand, C | 167,000 | | |
| `Fibers` | 152,000 | | 66 MB |
| `Batch`, `recv`, `Uring` | 172,000 | | |
| `Batch`, `recv_all`, `Uring` | 144,000 | | |
| `Threads` | 63,000 | 546 ms | 114 MB |
| Zig 0.17 `Threaded` | 95,000 | 195 ms | 1522 MB |
| Zig 0.18-dev `Evented` | 112,000 | | 180 MB |

- **`Threads` gives a third fewer answers than Zig's threads**, where the machines of GitHub had 10 to 13% fewer.
  The time goes into how a task waits: it tries `recv`, then `poll`s its socket together with a word of a cancel, while Zig
  sleeps in one `recv` and breaks that off with a signal. On a third machine (6.12, noisy, medians of 7 runs) a C program
  that only waits like that gave 40,500 answers a second, the library 39,000, one that sleeps in `recv` 46,600, and Zig
  44,300, there with 9% of the clients left without any answer for 2 s.
- **`recv_all` costs 15% more than `recv`** (6.1 µs an answer against 5.3), where it had cost less on 6.8 and 7.0.
- With two cores `Fibers` gave 281,000 answers a second when all talk (Zig's `Evented`: 232,000), 276,000 when a half drawn at
  random does (260,000), and 123,000 when all who talk are on one core (250,000: **half of Zig's**).

Processor time for 4 KB of a file through the page cache, µs: btrfs does far more for a write than ext4, so there is less to gain.

| | `Fibers` | Zig 0.18-dev `Evented` |
| --- | --- | --- |
| Write, one at a time | 13.8 | 17.5 |
| Write, 32 at a time | 14.0 | **12.1** |
| Read, in memory, one at a time | 1.3 | |
| Read, in memory, 32 at a time | 1.0 | |

Where it loses:

- **More than one core, when those who talk happen to be on one of them**: a fifth to two fifths fewer answers than Zig's `Evented` in
  [the table](#more-than-one-core), half as many on [the other machine](#one-more-machine). Small tasks take longer with several cores than with one.
- **Against zio**: 29 to 43% fewer answers when those who talk are on one of two cores, and with 5000 clients the slowest 1% then wait two to five times
  as long; up to 10% fewer with 100 clients on one core; 11 to 13% fewer with 30,000 busy ones. See [the tables](#against-zio).
- **The slowest answers with many busy clients**: up to 0.3 s, where a loop by hand that serves everybody in turn takes some 70 ms for 5000 clients. See
  [what groups cost](#fibers-an-experiment).
- **Against a loop by hand** that serves everybody in turn it takes up to 7% more processor time when the core is not busy, and some 13 KB for each
  client where that takes nothing. With 5000 busy clients it takes less, since groups of them take turns.
- **One small read from memory** costs 0.2 to 0.3 µs more than `pread`, which is a sixth on Linux 6.8 and two fifths
  on 7.0.
- One round differs from the next by 10 to 20%, so a few percent mean nothing.

Zig's `Evented` of the development version 0.18.0-dev.2015 cannot listen yet; an ordinary thread took the clients for it. That
of the releases 0.17.0 and 0.17.1 does not compile on Linux.

## What every implementation guarantees

- Each operation ends exactly once. When a direct call has returned, or an event has given the buffer back, nobody
  touches that memory any more.
- The same errors, the same short reads (`recv`: at least one byte, 0 when the peer has finished; `read_at`: short only
  at the end of the file), the same results of cancel, close and time limits. `send` and `write_at` do all or fail.
- A client that gives up before it is accepted is skipped.
- A connection, listener or file closes with the last one who has it; an operation of a batch and its event count, too.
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
| Buffers set aside while a `recv_all` is under way | up to half of them, 256 at most (none with `ops=1`, nor before Linux 6.14); you cannot take these with `buf` before the last `recv_all` has ended | none | none | none | none | none |
| Threads of its own | none (the kernel may have some) | a pool, once a batch reads files that are not in memory | a pool, once a batch uses files | a pool, once a batch uses files; none for reads with `direct=true`, but for writes and `sync` also then | one for each waiting operation | none |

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
- Only on iOS, and where something else than `pionc` linked the program: `io.take` and `io.put` hear of a cancel up to 50 ms
  late, and a `put` that waits for room looks once a millisecond. On Windows that is always so.
- A listener keeps at most 128 clients waiting, unless the system was told otherwise (`kern.ipc.somaxconn`).

On Windows, whichever implementation runs:

- A `send` has ended once the system took the data. Windows takes a whole one, however large, while there is any room in
  the connection's buffer, so a peer that does not read is noticed a `send` or two later than on Linux.
- After a connection broke, `send` may say `Os(104)` or `Os(103)` where Linux says `Os(32)`.
- Time limits end up to a clock tick late (about 16 ms, unless the program asked the system for a finer one).
- `sync` needs a file opened for writing, else `Os(9)`.
- `rename` never replaces a directory, not even an empty one, and may be refused while somebody has the file open that it
  would replace: `Os(13)`. A path longer than 259 characters needs Windows' own setting for long paths.
- One port has one listener: a second one is refused, never let in beside the first. It opens files so that others may
  read, write, rename and delete them meanwhile, as on Linux.

**The library does not guess about deadlocks.** Two tasks that wait for each other wait for ever, unless you set a time
limit: an `Io` cannot know whether another thread will still wake one of them. `Stuck` has one meaning only: a task
called `shutdown` on the `Io` it runs in.

## Which one runs

`Auto` tries io_uring with a real operation, and takes epoll where the kernel or a container refuses it. Many containers do:
the rules that Docker and others have for system calls (seccomp) leave io_uring out. On Linux `Fibers` cannot be opened there. On Windows
it takes `Iocp`, on macOS and iOS `Kqueue`. `io.info()` tells which one runs and why. Asking for `Uring` by name fails instead of quietly taking another. Direct calls are the
same code on every backend: one thread that waits for one thing gains nothing from io_uring.

`Auto` prefers io_uring because many `direct` reads at once cost a fraction of what they cost with epoll and threads, and
because it serves standing receives for the least processor time.

### What was measured

On Linux only: three idle machines of GitHub for each of two kernels, 7.0 and 6.8 (4 virtual processors, ext4), one thread
serving, everything on the loopback; medians. "By hand" is a loop over epoll that shares one buffer among all connections, as `std/net` does it.

Processor time for one answer of an echo server with 64-byte messages, against the loop by hand. The clients send the next
message as soon as they have the answer, so the server's processor is always busy; only in the last row they send 40,000
messages a second, a third to two thirds of what it can do:

| Connections | Linux | `recv`, `Uring` | `recv`, `Epoll` | `recv_all`, `Uring` | `recv_all`, `Epoll` |
| --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | 5% less | **12% more** | 3% more | **13% more** |
| 100 | 6.8 | 15% less | **10% more** | **19% more** | **11% more** |
| 1000 | 7.0 | 11% less | 11% less | 20% less | 10% less |
| 1000 | 6.8 | the same | 17% less | 17% less | 19% less |
| 2500 | 7.0 | 1% less | 6% less | 14% less | 5% less |
| 2500 | 6.8 | the same | 10% less | 16% less | 10% less |
| 5000 | 7.0 | 3% less | 5% less | 16% less | 6% less |
| 5000 | 6.8 | 6% more | 4% less | 13% less | 7% less |
| 5000, not busy all the time | 7.0 | 8% more | 8% more | 3% more | the same |
| 5000, not busy all the time | 6.8 | **10% more** | 1% more | the same | 4% more |

These are numbers of the C part. The same server written in Pion, as `examples/echo` is:

| Connections | Linux | `recv`, `Uring` | `recv`, `Epoll` | `recv_all`, `Uring` | `recv_all`, `Epoll` |
| --- | --- | --- | --- | --- | --- |
| 1000 | 7.0 | 6% less | 7% less | 20% less | 3% less |
| 1000 | 6.8 | 1% less | 14% less | 14% less | 13% less |
| 5000 | 7.0 | 2% more | 1% less | 14% less | the same |
| 5000 | 6.8 | 2% more | 3% less | 9% less | 3% less |
| 5000, not busy all the time | 7.0 | **13% more** | **15% more** | 4% more | **10% more** |
| 5000, not busy all the time | 6.8 | 9% more | **12% more** | 6% more | 6% more |

One round differed from the next by 10 to 20%, with 100 connections by more, so a few percent mean nothing. With a single
connection the difference was smaller than that. So with many connections and the processor at its limit, `recv` costs
about what the loop by hand does, and `recv_all` with `Uring` less. With 100 connections, or with time to spare, a batch
mostly uses more. Between 6.8 and 7.0 the kernel changed how much io_uring reads at once (6.14 or so); the library works
differently on each side of that. In between there are only the numbers of [one machine with 6.12](#one-more-machine), where `recv_all`
was slower than `recv`.

5000 clients at once, all of whom talk without a pause: until the last one had its first answer.

| | Linux | `recv`, `Uring` | `recv`, `Epoll` | `recv_all`, `Uring` | `recv_all`, `Epoll` | By hand |
| --- | --- | --- | --- | --- | --- | --- |
| All connected, then all begin to talk | 7.0 | 0.09 s | 0.09 s | 0.07 s | 0.08 s | 0.09 s |
| All connected, then all begin to talk | 6.8 | 0.09 s | 0.09 s | 0.11 s | 0.08 s | 0.09 s |
| 1000 are talking, 4000 more come; 64 `accept` under way | 7.0 | 0.12 s | 0.13 s | 0.11 s | 0.13 s | 0.17 s |
| 1000 are talking, 4000 more come; 64 `accept` under way | 6.8 | 0.22 s | 0.18 s | 0.24 s | 0.17 s | 0.28 s |
| The same, written in Pion | 7.0 | 0.12 s | 0.13 s | 0.11 s | 0.13 s |  |
| The same, written in Pion | 6.8 | 0.21 s | 0.15 s | 0.18 s | 0.14 s |  |
| The same in C with one `accept` under way | 7.0 | 1.40 s | 0.80 s |  |  |  |
| The same in C with one `accept` under way | 6.8 | 0.79 s | 0.76 s |  |  |  |

Processor time for one read of 4 KB at a random place, in µs (range over three machines, Linux 7.0, ext4):

| | `pread` | `Uring` | `Epoll` |
| --- | --- | --- | --- |
| In memory, one at a time | 0.7 to 0.9 | 1.1 to 1.4 | 0.9 to 1.1 |
| In memory, 32 at a time | 1.1 | 0.8 to 0.9 | 0.9 to 1.0 |
| `direct`, one at a time | 6 to 11 | 6 to 11 | 20 to 31 |
| `direct`, 32 at a time | 9 to 10 | 3.5 to 4.2 | 27 to 29 |

Reading a file from front to back is no faster with io_uring. The numbers for reading are those of the C part;
the Pion side adds a little to each operation.

On Windows and macOS nothing about speed has been measured at all. What was checked there is that it works: the test suite
runs on GitHub's Windows Server 2025 and macOS 15 machines, for every change, the C part and a program in Pion on every
implementation, and ran on a Mac with macOS 27.3. `Fibers` runs in the same tests on macOS, on
arm64 alone; for a Mac with an Intel processor it was only compiled. For iOS the
C part was compiled, for devices and for the simulator; nothing ever ran there, neither on a device nor in the simulator.

## Limits

What only `Fibers` has is [above](#fibers-an-experiment).

- `ops` is 1 to 32000 a batch, `tasks` 1 to 32768 an `Io`.
- A process has 1,048,575 handles at most, for everything together: connections, listeners, files, UDP sockets, tasks, batches and
  `Io`s. Each further 65,536 at one time take about 3 MB, and up to 2 MB in each batch that uses them; the memory is not
  given back.
  A connection with a task of its own takes two. With none left, everything that opens something answers `Os(23)`
  (`busy()`), and new clients wait in the listener's queue instead of being taken and dropped; only those of an `accept`
  that was under way in a batch by then are lost.
- Direct calls take `timeout_ms`; a single operation of a batch has no limit of time: use `timer` and `cancel`.
- A cancel, and the end of an `Io`, wake what waits in a call of this library, not a task inside a `Channel`'s own `recv` or
  `send` or a `Mutex` (nor with `Fibers`): use [`io.take`, `io.put` and `io.lock`](#waiting-for-other-tasks).
- An `Io` and a `Batch` do not close by themselves, since that may have to wait: `io.shutdown()`, `b.close()`. What is
  still in a global or in a list that lives on, or what a task has that never ends, stays open as well. What a `match` looked at lives until the function returns, in
  a loop until the round is over: where the moment matters, give it a function of its own, or close it.
- A `Batch` belongs to the thread that opened it. `Io`, `Conn`, `Listener`, `File`, `Socket`, `Address` and `Lock` may go to any thread.
- Do not let another thread change a `Bytes` while a call works on it, for instance through a global. The compiler
  refuses the usual ways to do that, but not this one.
- `Io::connect`, `lookup` and `bind` look names up with the system's resolver, which nothing can cancel or limit. `Batch::connect` takes an
  address only.
- With `direct=true` (past the page cache), positions and lengths have to be multiples of 512 bytes (4096 on some disks), else
  `Invalid`. A `Bytes` of your own may lie anywhere; one that does not lie on a multiple of 4096 is copied, in pieces of up to 1 MiB. The buffers
  of a batch always lie right, from 512 bytes up (whatever `buf_size` is).
- A task that waits holds one `eventfd` (none with `Fibers`; on macOS a kqueue, on Windows an event), so count two descriptors for each connection that has a task. On macOS a listener has a second descriptor too.
- When io_uring itself fails under a batch, `wait` gives what had finished, then that error every time: close the batch
  and open another.

## Tests

```sh
sh scripts/c-suite.sh aio                 # C11 suite on every backend: -O2 -Werror, ASan+UBSan, TSan
pionc test --json packages/aio            # the Pion side, on the fake
pionc run packages/aio/e2e/threads        # one program on every implementation
pionc run packages/aio/e2e/least          # a program with next to nothing of Pion's runtime in it
pionc run packages/aio/e2e/fibers         # what `Fibers` has to keep: counts, locks, stacks, 10,000 tasks again and again
pionc run packages/aio/e2e/docs           # API.md and the examples here against the code
```

The programs behind the numbers above are in [`bench`](bench/README.md).

`PION_AIO_REQUIRE_URING=1` makes a kernel that refuses io_uring a failure instead of a note.
