# aio

[中文说明](README.zh.md) · [Every type and function, with its errors](API.md)

One interface for sockets, files and tasks, with exchangeable implementations, after Zig's `std.Io`
([compared here](ZIG.zh.md), in Chinese). A program takes
an `Io` and never asks how it works.

**On Linux and macOS, `Auto` runs tasks as [`Fibers`](#fibers) by default** (they wait with io_uring on Linux 6.1.7+ with `/proc`, epoll on older Linux or where io_uring is refused, and a kqueue on macOS),
so ordinary calls (`io.recv(c, buf)`) and tasks share the available cores without blocking a thread per task. A [`Batch`](#batch) goes by io_uring on Linux as before.
On Windows, iOS, and where `Fibers` cannot run (or with `PION_AIO_TASKS=threads`), `Uring`, `Epoll`, `Kqueue` and `Iocp`
drive [`Batch`](#batch) alone: ordinary calls block their thread and each task is a thread.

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

It takes [Pion 0.2.1](https://github.com/AFK-surf/pion/releases/tag/v0.2.1) or later (`pionc --version` tells), `git` and a C compiler with its headers (Debian and
Ubuntu: `apt install git gcc libc6-dev`). An older `pionc` says of `aio.pion` that `recv_via` is an "unknown method". Where `git` is missing, `pionc add`
says no more than `exit 127`. To build for another system than yours, `pionc` takes Zig where it finds one. That has to be 0.17.1 or later here:
0.16 ends with `unsupported linker arg: --wrap`.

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
| `Fibers` | tasks share the available cores (default of `Auto` on Linux and macOS; opt-in on Windows). They wait with io_uring, epoll, a kqueue or a completion port |
| `Fake` | no kernel, no network, no disk: the test decides what arrives and what finishes first |

Linux has `Uring`, `Epoll` and `Fibers` (x86-64 and arm64), macOS has `Kqueue` and `Fibers`, iOS has `Kqueue`, Windows (10 and later) has `Iocp` and,
in a program for x86-64 that MinGW or, since 0.14.1, `lld-link` links, `Fibers`, and all of them have `Threads` and `Single`; asking for one of
another system answers `Unsupported`, and `aio::Backend::Fibers.why_not()` says why in a sentence for a log. On Android the package builds and every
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
        let _ = io.start(g, fn() { echo(io, c) })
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
Close a file that you wrote with `io.close_file(f)`: [that can take long](#fibers).

Several things at once, and when one fails, the others stop:

```pion
let sizes = io.all(files, fn(f) { io.size(f) })?
```

`all` gives what each one returned, in the order of the items, however many there are. The first error stops the rest and comes
back once all of them have ended.

- `group` waits for every task started in it. Where the `Io` was shut down, or the system has no memory or descriptor left for a
  group, `g` is `None` (since 0.15.9). Then `async` runs `f` at once, and `start` and `concurrent` answer with an error. That stays
  so for this `g` when there is room again, though `busy()` says to try again: leave the group and open another one.
- `async(g, f)` may run `f` at once, before it returns, or side by side.
- `start(g, f)` runs a task that returns nothing, like `echo` above. The group waits for it. Use `cancel_group(g)` to ask
  all of them to stop. It can fail to start for the same reasons as `concurrent`.
- `concurrent(g, f)` runs `f` side by side with you, or answers `NoConcurrency`; `Os(11)` when the system has no thread
  left (`busy()`). Use `start` or `concurrent` whenever `f` may wait for you.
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

`tasks~` (1024 unless you say otherwise) limits how many tasks there are at once: the server above turns away 976 of 2000 clients
until you open its `Io` with more. With [`Fibers`](#fibers), which `Auto` takes on Linux and macOS, it can then serve thousands.
Where each task is a thread (Windows, iOS, or with `PION_AIO_TASKS=threads`) use a batch for that many connections.

### Several tasks send on one connection

**They may do so at once** (since 0.13.0), without a lock around it: each `send` goes out whole, in the order of the calls. Those
that had to wait go out together, in one call to the system, so it is also faster than a lock of your own.

- One message is one `send`. Between two of them another task's may come.
- After a cancel or a time limit **the message may still arrive**: either nothing of it was sent, or the rest goes out with
  the next one, in front of it. You are not told which, so whoever tries again may send it twice.
- When more than 1 MiB of it is left then, or there is no memory to keep the rest, nothing can be sent on that connection any
  more: each `send` fails with `Os(32)`. Close it.
- A `Batch` does not wait for these. Send on a connection with one or the other.
- `try_send(c, data)` (since 0.15.3) sends what fits right now and returns how many bytes went out (`Ok(0)` when another task is sending on `c` or there is no room), without waiting, leaving a remainder in `c`, or consuming a cancel. If a canceled or timed-out `send` left bytes on `c`, `try_send` sends those first and counts only its own bytes. Guard `try_send` together with queuing any remainder under one lock or one writer, and do not call `try_send` while a slow-writer queue is non-empty.
- With more than one core (since 0.13.1) a message does not wait for a task that computes at the thread of its sender, or of one in
  front of it; only the `send` itself comes back once its thread has time for it. The exceptions: the first one waits until the
  other side has made room, and just then a task begins to compute at its thread; that thread went from one task to the next while
  they waited, and only then came to the one that computes; one in front is no task of this `Io`, or is at a thread that opened
  another group; or the sender or one in front cannot [change its thread](#fibers), since it has a time limit, holds a
  `Mutex`, has a `Batch` or a group of its own open, or is in `aio::on_one_thread`.

| µs for each `send` on one connection, Linux | `io.lock` around it | without a lock |
| --- | --- | --- |
| One task alone | 5.6 | 5.7 |
| 100 tasks of `Fibers` on one core, 200 bytes each | 5.7 | 0.29 |
| 100 tasks of `Fibers` on one core, 3000 bytes each | 7.3 | 0.79 |
| 100 tasks of `Fibers` on four cores, 200 bytes each | 21.7 | 0.76 |
| 30 tasks that are threads, 8 bytes each | 19.4 | 8.6 |

The middle one of 6 machines of GitHub with 4 cores, Linux 6.8 and 7.0, `aio` 0.15.10, `bench/send.c`.

**Or one task sends for all others**, as in a server with many requests under way on each connection. They put theirs into a
channel, with `out.send(b.to_imm())`. It waits for the first one, takes along all that lie behind that, and sends them in one
call:

```pion
/// Sends what other tasks put into `out`, and in one call all that has come by then.
pub fn sends_for_all(io : aio::Io, c : aio::Conn, out : Channel[ImmBytes]) -> Result[Unit, aio::IoError] {
  while out.recv() is Some(first) {
    let all = [first]
    let _ = out.try_drain(all, 100)
    let mut size = 0
    for m in all {
      size = size + m.length()
    }
    let one = Bytes::new(size)
    let mut at = 0
    for m in all {
      m.blit_to(one, 0, at, m.length())
      at = at + m.length()
    }
    io.send(c, one)?
  }
  Ok(())
}
```

With 64 requests under way on each of 16 connections, a server answered 1.8 to 1.9 times as many in a second as when each task
sent its own answer. One that sends each message by itself is what to avoid: then it was less than half as many. (The middle one
of 4 machines of GitHub, Linux 6.8 and 7.0, one and two cores, 200 bytes each.)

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
cancel does not break it off. With `Fibers` they do not hold up the other tasks, nor do `open_file` and `close_file` (since 0.15.1).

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

## What the tasks wait for

When a program stops making progress, `io.tasks()` tells you what each task is waiting for. It returns a string.
For example, a server can include it in a diagnostic report, or you can print it once.

```pion
io_print(world, io.tasks())
```

Here two workers wait for work on a channel. The third task went to sleep holding a lock.

```text
3 tasks wait, 0 run

    2  aio::Io::take[Int]
       demo::worker +0x5e
       demo::run, closure 1.2 +0x14

    1  aio::Io::sleep
       a closure hbfab23bf +0x1e
       aio::Io::lock[Int, Unit] +0xa9
       demo::keeps_the_lock +0x37
       demo::run, closure 1.4 +0x14
```

Read each group from the top down. The number counts tasks with the same call stack. Next to it is what they wait
for, then the functions that called it. `+0x5e` is a byte offset in the function. There are no line numbers or
elapsed times. A program built with `--strip` has addresses in place of names. Keep a copy with the names to look them up.
One for Windows that `lld-link` linked has no names either, [unless it is told to keep them](#fibers-on-windows).

On Linux a Pion shared library gets the names from its own `.so` the first time you call `io.tasks()` or
register a signal. Keep that file readable. If the library was replaced or the program cannot find it through
`/proc/self/maps`, the report can still show addresses.

A closure is usually numbered within the function that made it. When the compiler shares code between closures,
the symbol can lose the name of that function. In that case, look up `a closure hbfab23bf` in the output of `nm`
by searching for `pion_clo_hbfab23bf`. The prefix helps tell different functions apart. It cannot distinguish
two places that use the very same code.

To ask from outside a program on Linux or macOS, import `os` and add this once at startup.

```pion
io.print_tasks_on(os::sigusr1())?
```

Send `kill -USR1` followed by the process ID. A separate thread writes the same report to standard error, even
when one task keeps all others from running. Several requests can produce one report. If the signal already has
a handler or is ignored, the call returns `Os(16)` and leaves it alone. As with other signals, delivery can make
C calls such as `sleep` or `poll` return early. A child of `fork` must register again.
On Windows use `io.tasks()` or a debugger. Windows has no `SIGUSR1`.

The report covers all `Io`s in the process. It shows call stacks for `Fibers`. Tasks with a thread each are counted
separately, since a debugger already shows their stacks. A thread waiting outside a task appears separately too.
At most 100 groups are shown, with counts of the remaining groups and tasks. The other threads keep running.
A task that moves during the read may be marked as running or left out. One that [keeps its thread](#a-task-that-keeps-its-thread)
counts as running until it is back with the others, also while it waits there by itself. `...` means the stack
could only be read in part. Calling `io.tasks()` occupies the caller's thread while it makes the report.

### From GDB or LLDB

If the program has already stopped making progress, you can ask where the tasks wait even if it never
calls `io.tasks()`. Stop all its threads in a debugger with Python 3, or open the executable and its core
file together. Load [aio_tasks.py](tools/aio_tasks.py) from the version of `aio` that built the program.
The commands below use paths from the root of this repository. If you installed the package with
`pionc add`, run `pionc fetch --locked --json` at the root of the project that built the program.
In `packages`, find the entry named `aio` and use its `dir` in place of `packages/aio` below.

```text
(gdb) source packages/aio/tools/aio_tasks.py
(gdb) aio-tasks
```

```text
(lldb) command script import packages/aio/tools/aio_tasks.py
(lldb) aio-tasks
```

The command only reads memory and symbols. It needs a build with support for `Fibers`. Use the debugger's
own backtrace for a task that is running. A task caught in a switch may be marked `switching`. A core with
pages missing can give an incomplete list. With names stripped, some stacks are shorter and addresses are
those of the loaded program. To see names, load the matching symbols in the debugger.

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
- `waker()` (since 0.15.4) returns a `BatchWaker` (`Send`, holds no strong reference) whose `wake()` wakes `wait` from any thread. Once `waker()` has been called, `wait` sleeps even with nothing in flight (honoring `timeout_ms`) until `wake()`, cancel, or close, and does not return `Full` when every buffer is lent. Multiple calls coalesce into one; no new event variant is added, so check your own queue after every `wait` regardless of what it returned. After close `wake()` returns `Closed`, and in a `fork` child `Os(9)`. Batches that never call `waker()` keep returning `[]` immediately when nothing is in flight.
- `close` waits until the system has let go of every buffer. What a receive had taken and no `wait` gave you is lost with it: to
  lose nothing, cancel the receive and wait for its event first.
- `ops` counts the operations without a buffer (`accept`, `connect`, `sync`, `timer`, `recv_all`), and there are as many
  buffers. So whoever holds a buffer can always start something with it.
- Of the buffers only what was used takes memory. On Linux (since 0.15.5, since 0.15.7 before Linux 5.8 too) a batch with buffers of more than
  4096 bytes asks for large pages with its first read or write of a file opened with `direct=true`, and then takes 2 MiB at a time: the kernel
  has to take hold of each page that such a read fills. One read of 64 KiB took 25 to 45 % less processor time, and one of 1 MiB 73 to 77 %.
- A program that starts others while such a read is under way loses nothing by it (since 0.15.7). What the disk brings goes into the page that lay
  there when the read began, and Linux gives the program another one as soon as it writes to a page that the child of a `fork` has as well.
  So the child gets none of the buffers, and direct calls read into pages of their own. Until then such a read could say that all had come, with
  what was there before in its place: on every Linux before 6.5, where something else lay on the same page and the program wrote to that.
  Should the rules of a container refuse `MADV_DONTFORK`, that still holds for buffers that are no whole number of pages (of 4096 bytes; on ARM
  Linux may have some of 16 or 64 KiB). Before Linux 5.8 a direct call takes such pages for itself and gives them back, four calls of the system
  more each time. For many small ones take a `Batch`, which keeps its buffers.
- `examples/echo` is a whole server, written three ways: `pionc run packages/aio/examples/echo -- auto standing 7000`

### One receive for the whole connection

`recv_all(c)` is submitted once and brings a `Received` for every piece that comes, each in a buffer of the batch.
A connection that waits holds no buffer. With io_uring and a thousand busy connections or more it takes 10 to 14% less processor time than a `recv`
for every message on Linux 7.0 and 6.8, and 10 to 13% more with a hundred ([the numbers](#what-was-measured)). On four machines with 6.12 it was from 7% less to 15% more, and with other implementations both cost the same. It is used in the same way with each:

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

## Fibers

```pion
let many = aio::Io::open(world, backend=aio::Backend::Fibers, tasks=20000, cores=1)?
```

With `Fibers` the server above, not a word of it changed, holds thousands of clients on one thread, and io_uring does all
its waiting; epoll where io_uring is refused, as in most containers (since 0.13.1; [what is different then](#what-differs)); a kqueue
on macOS (since 0.11.0), a completion port on [Windows](#fibers-on-windows) (since 0.13.0). Every task has a stack of its own. While it waits, others run: in a call of this library, and also in Pion's
own `Channel`, `Mutex`, `scope` and `sleep_ms`. On Linux and macOS, `Auto` takes `Fibers` by default where the program can have them ([what differs from `Fibers` by name](#auto-or-fibers-by-name)); on Windows it stays on `Iocp` unless [`PION_AIO_TASKS`](#pion_aio_tasks) asks for `fibers`. What to know:

- **Use Pion 0.2.1 or later for `Fibers`.** A task can wait even for a `Mutex` that another thread took before the first
  `Io` opened. With an older runtime, `open` for `Fibers` returns `Unsupported`, and `Auto` uses
  threads with `io.info().reason` saying that the runtime lacks `pion_mutex_try_lock`.
- **Use 0.13.0 or later.** Before that, on macOS, a `close` could now and then hang for good in a program with more than one
  thread, just after a cancel or a time limit had ended a wait for the same connection or listener. Killing such a program does
  not end it either, only the machine's next start does.
- In 0.12.0, if a thread changed its floating-point rounding mode, a task could use another thread's mode. This could happen
  when `Fibers` used more than one core, or inside `io.blocking` even on one core. The last bit of a result could change
  without warning. Since 0.12.1 a task uses the rounding mode of the caller that started it. If neither your program nor its
  libraries change the rounding mode, this rounding bug does not affect you.
- Up to 0.11.0 every group, `Batch` and `Io` opened a ring of its own, which Linux frees only a while
  after it is closed, with no program charged for it: one thread that opened a group after the other without a pause took 0.8 to
  5 GB of the machine's memory within two seconds. Up to 0.9.1 a task that waited for a `Channel` with `recv_timeout` could run twice,
  and the program's memory was damaged, when another thread sent to it just as some 255 operations of its thread had not gone to the system yet.
- **By default `Fibers` uses the cores available to the process** (`cores=0`). On Linux it takes account of CPU affinity and the container's CPU quota, rounded up. On macOS it uses the machine's logical cores, on Windows those that the program may run on, whatever processor time its container may have (since 0.14.1; before, one thread for each group). Threads start as needed and stay until `shutdown`. Use `cores=4` to allow up to four or `cores=1` to keep the tasks on the thread that opened the group, as in the example above (where `Auto` took `Fibers`, on [one beside it](#a-task-that-keeps-its-thread)). One core can be faster for [small tasks](#more-than-one-core) that do little work between waits.
- **With `Fibers` (and `Auto` where it uses `Fibers`), tasks go on in groups when very many are busy and grouping pays** (since 0.13.0 on one core; on multiple cores and with self-tuning, since 0.15.13). Once 700 others have a turn before a task has its next one,
  most of what it needs is no longer in the processor's cache. Each thread measures whether running 64 at a time (for 1 to 12 ms per crew, shortened when older waiters approach 240 ms; on Linux, setting `TCP_QUICKACK` to `0` after waits past 38 ms to favor piggybacking subsequent ACKs on replies) delivers at least 4% more requests per CPU second (~3.85% lower CPU time per receive) than one line; where it does, groups run and [some answers come later](#many-busy-connections-on-one-core), while threads that do not meet that threshold stay in one line.
  Up to 0.13.1 there were groups from 112 busy tasks on; up to 0.15.12 only explicit `Fibers` with `cores=1` used groups.
- **With more than one core a task may change its thread** (since 0.12.0), but only while it waits: in `recv` or `send` for its connection
  (on macOS and Windows in a `send` only while it waits for others that send there), in `sleep`, for a `Channel` without a time limit, in `io.take` or `io.put`, or for a lock. When those who are busy happen to be on
  one core, some of them go on at another. One that another task wakes goes on at the thread of that task, if that one does little after each wake
  (less than some 5 µs), since a word from core to core takes longer; and those who would have to wait there are taken by whichever thread
  has nothing to do. Should whoever woke it compute on for once, that takes some 40 ms at most, on macOS some 60. When its turn comes a new
  task goes where the fewest have begun, unless tasks of late were over without ever waiting; and a thread with nothing to do
  takes one that has not begun from a thread that does not get on. You need not know of it: a task that holds a `Mutex`, or has
  a `Batch` or a group of its own open, stays where it is ([one exception](#a-task-that-keeps-its-thread)). Only who writes a binding to a C library that keeps something per
  thread between two calls, as OpenGL does, puts both, with the wait in between, into `aio::on_one_thread`.
- **Whoever does not wait holds up the others on its thread**: a long computation (`io.check()` in it lets them go on), and a C library
  that sleeps, SQLite for instance. Put that into `io.blocking`, which gives it a thread meanwhile. When one task has kept its thread for 5 seconds, a line on stderr says so.
  [Another thread goes on with them](#a-task-that-keeps-its-thread) after some 40 ms: on Linux (with epoll, or io_uring on Linux 6.1.7 and later) and on macOS since 0.14.1, and on Windows since 0.14.2.
  With more than one core this also holds up a task that waited there and is woken by an ordinary thread, or by a task on a thread that opened another group:
  it goes on only where it waited.
- **Each task has its own `#thread_local` values**, even with `cores=1`, just as with `Threads`. A task keeps them when it
  changes threads and inside `io.blocking`. The body of a group keeps the caller's values. Tasks on the same thread still
  share the thread-local state of C libraries.
- **An object of a C library that waits as Pion lets go of it holds up its thread**, as with `Threads` (since 0.14.3). That is about the function that
  the library gave `pion_alloc` for it, and about what Pion itself waits with: `pion_sleep_ms`, `pion_chan_send`, `pion_chan_recv`, `pion_mutex_lock` and
  `pion_scope_end`. [Another thread goes on with the other tasks](#a-task-that-keeps-its-thread) after some 40 ms. Up to 0.14.2 one of these went on at the same
  thread meanwhile, and could write over the object. It takes `pionc` 0.3.0 or later as well: with an older one that still happens to an object that goes in the
  middle of a task, though not to one that goes with its task. Such a function must not use this library (`io.…`), nor wait for what only a task of its own thread can do.
  And let it wait for a `Channel` rather than ask again and again (`pion_chan_recv_timeout` with 0), or the other tasks may have to wait until it is through.
- **Tasks inherit the caller's floating-point controls**, even when they change threads or use `io.blocking`. If C code
  changes rounding, FTZ/DAZ, exception masks or x87 precision, it must restore them before calling any function in this
  library (including `io.check()`), waiting or returning. Otherwise another task on the thread may use the changed settings
  until the next check. Floating-point exception flags (read with `fetestexcept`) stay with the thread when a task moves.
  Only those of the x87 (`long double` on x86-64) are cleared when the next task has a trap enabled for one of them: it would
  otherwise get `SIGFPE` for what another task did.
- Another task may run wherever yours waits. A `Mutex` keeps them out all the same.
- **Whoever waited longest for a `Mutex` is called next** (since 0.15.0), be it a task or an ordinary thread, and keeps its place until it
  has the lock. While it is on its way others may take the lock: whoever comes along just then, and when it takes long, whoever stands
  behind it. So a lock that many want is never idle for long, and each of them has its turn. Up to 0.14.3 one that wanted it again and
  again could have it each time, and others never.
- A task has 8 MiB of stack, as a thread does, and only what it used takes memory. One that needs more ends the program with
  a message that says so, unless the program handles `SIGSEGV` (on macOS `SIGBUS`) itself. A C function with very large variables ends it the
  same way. On Linux that takes a Pion newer than 0.2.0: C that 0.2.0 or an older one compiled, and a library that came compiled without
  `-fstack-clash-protection`, may step over the guard below the stack, as on any thread. This guard is 1 MiB. Up to Linux 6.12 all of it is
  closed, so that takes a function whose own variables take more than 1 MiB. From Linux 6.13 on only its upper and its lower 32 KiB are closed
  (64 KiB on arm64), so a function with more variables than that may get past the upper end. Nobody uses what lies between the two, so
  nothing is overwritten there, but the program goes on without that message. Only what gets past the lower end as well writes into something else.
- A `Mutex` that somebody took while no `Io` with `Fibers` was open, and still has, is one this library knows nothing of: a
  task that wants it keeps its thread asleep until it is free. Open the `Io` first.
- Files: a read that the page cache can answer and a write of up to 64 KiB through the cache are done at once. The system may
  keep a write waiting when too much is not on the disk yet; when that kept the thread for more than 1 ms, twice in a row,
  writes go to one of the threads for files (below) for a hundred times as long, then it tries again. On Linux, `direct`
  reads and writes use kernel AIO (`io_submit`, falling back to those threads where needed), and everything else that would
  wait goes to those threads so no file operation runs on a thread's io_uring. Some file systems do not tell whether the page
  cache can answer: `tmpfs`, all of them on macOS and Windows, and often what a container sees as its own disk. There a small
  read is done at once as well, and goes to a thread for as long as such calls were seen to wait; larger ones always do.
- `stat_file` on Linux: when the system has all of the path in memory, and the file lies on this machine (ext4, XFS, Btrfs, `tmpfs` from
  Linux 6.1 on, and what a container lays over one of them), it is answered at once. Else one of those threads asks, as for all other calls
  on a name: when something has to come from the disk first, on NFS, SMB, FUSE and FAT, in `/proc`, before Linux 5.12, and where a container
  refuses `openat2` or `statx`. After eight such names in a row only one in 64 is still tried at once, until one is answered that way: the
  others go to a thread even when they are in memory. To ask at once takes a descriptor for a moment. Kernels without a fix of July 2024
  (it is in Linux 6.10, 6.6.39, 6.1.98 and 5.15.163) tell whoever watches the file or its directory with inotify that it was opened and
  closed (`IN_OPEN`, `IN_CLOSE_NOWRITE`). So a program that calls `stat_file` for a file each time it hears that goes round for ever there.
- `open_file` goes to those threads as well (since 0.15.1), since to open or make a file can take seconds while the disk is busy. Only on
  Linux, and only to read, a task opens at once what the system has in memory. The rules are those of `stat_file` but for one: whether the
  file lies on this machine shows only once it is open. So the first one on NFS, SMB or FUSE may hold up the others for as long as the server
  takes; after it only one in 64 is tried at once, until a file on this machine is opened that way. Each later one on a server is timed
  (since 0.15.7): for a hundred times as long as it took none is tried at once. With `write` a thread opens each file, since it may have to be
  made.
- An `Io` has 32 of those threads, for all its files and names together. So no more than 32 of these calls are under way at a time, however
  many tasks make one. A thread that is at the same call for longer than 0.1 s does not count (since 0.15.6): another one takes its place, up to
  512 in all. So while 40 tasks wait for a server that does not answer, a file on this machine is opened after 0.1 to 0.2 s, and behind 200 of
  them after 1 to 2.5 s, since the first 32 of what waits have the new threads each time. With 0.15.5 and before it waits until the server answers, and
  after that it still does behind 512 of them. So give the files of such a server an `Io` of their own.
- To close a file can take long as well. Where that is known `io.close_file(f)` has one of those threads do it (since 0.15.1). On Linux that is any file on NFS, SMB, 9P or FUSE, since the server is asked; one that had something in it before
  `truncate=true` emptied it, which ext4, XFS and Btrfs write to the disk then (on a machine of GitHub's 128 MiB took half a
  second, 4 KiB up to 60 ms); one opened with `write` where the system does not say that it lies on this machine, as on FAT;
  and one of 256 KiB or more that was deleted, or replaced by a `rename`, while it was open. On macOS it is any file on another
  machine. Of others nothing tells that before there, nor on Windows. So on macOS it is also each one opened with `write` that
  has 256 KiB or more, and on Windows each one opened with `write`. Any other one the task closes itself: in some µs as a rule, on a Mac in up to 0.1 ms. One of 64 or 128 KiB
  still held up the others for up to 50 ms there, once in a while. The way to that thread and back is
  the price: a task that did nothing but empty small files and write them anew, one after the other, got 9 % fewer done on
  ext4, 18 % on Windows. A file that is not closed that way, but by the last one that lets go of it, is closed by that one's
  own thread, whatever file it is. Until then the others there wait, for some 40 ms at most where
  [another thread goes on with them](#a-task-that-keeps-its-thread).
- A task has its stack from its first step to its last, so ten thousand that never wait need one, for all of them. Whoever
  starts a task may let others go first, once 64 it started have not begun.
  A thread keeps up to 64 idle stacks once others have gone unused for a while. What else is left of a task that is over, some 0.5 KB,
  its `Io` keeps for the next ones until `shutdown`, for up to 1024 of them (since 0.15.1), and each of its threads for up to 64 more (since 0.15.2).
- On Linux, `Fibers` gets stacks ready before tasks need them, up to 64 at a time: with several cores from a thread's fifth one on, and
  from Linux 6.13 on with one core too, as many as the thread has made so far. Such a batch goes back to the system as a whole, once none of it
  is in use, so there may be more stacks than the tasks need just then. Their page tables stay as long, about 4 KiB for each stack:
  one task that goes on for long can keep up to 256 KiB of them. 10,000 tasks at once took 40 MiB of page tables, and 19 to 40 MiB
  of that stayed for as long as one task in 64 went on. From Linux 6.13 on a batch is one memory mapping, whose guards
  one call closes (`MADV_GUARD_INSTALL`), and a stack in it that was not used yet takes 4 KiB. On Linux 7.0 we ran 500,000 tasks waiting on
  channels at once. Even with very little on each stack, the process and its page tables together took about 4 GiB. A task with a
  connection also needs two handles.
- Where the kernel does not know that call or refuses it, as for memory that the program locked (`mlockall`), `mprotect` closes each guard,
  at the cost of two memory mappings per stack. With `vm.max_map_count` at 65530, other mappings leave room for about 32,000 stacks. If
  `start` or `concurrent` reports `Os(12)`, check available memory and that limit. Use fewer tasks at once, raise the mapping limit if
  appropriate, or use a kernel with the new call. A task already accepted waits for a free stack. On macOS we tried 20,000 tasks at once, on
  Windows 10,000.
- A read or write of a file goes on to its end when its task is canceled, as with threads.
- If io_uring itself fails, or the epoll set, kqueue or completion port in its place, the program ends: with io_uring the kernel may still be
  writing to what the tasks gave it, and without the others no task could be told to go on.
- AddressSanitizer and ThreadSanitizer have to be told of each change of the stack. That is done where the C part is built
  with one of them (`-fsanitize=address` or `thread` of GCC or clang), and nothing is known of other such tools.
- **The linker needs the flags in this package's `pion.toml`** (`--wrap`, on macOS `-interposable`): they lead Pion's own waits to
  this library. `pionc` gives them by itself. If something else links your program, `cc` or Xcode for instance, give it all that
  stand there for your processor. With none of them `open` answers `Unsupported`, and with only some as well (since 0.14.0; before,
  such a program could hang). `open` cannot see all of it. Never leave out only some of those for the `Channel` (`pion_chan_...`):
  it would not work without `Fibers` either. And without the one for `pion_sleep_ms`, a task that calls Pion's `sleep_ms` puts its
  whole thread to sleep. Three kinds of programs get `Unsupported` although `pionc` links them. For Windows with `link.exe`, the
  linker of MSVC, which has no such flag. `lld-link` has it, and `pionc` takes that one unless the program's `flags` name another
  (since 0.14.1, with a `pionc` after 0.2.2; before, no program for MSVC had `Fibers`). For Windows with Zig, which drops the flags
  without a word (0.17.1 does, and the 0.18-dev of December 2026): `CC=x86_64-w64-mingw32-gcc` has `pionc` take MinGW instead. And
  for a macOS before 12 (`MACOSX_DEPLOYMENT_TARGET`), unless the program's own `pion.toml` adds `-Wl,-bind_at_load` to the `flags`
  of `[link.macos]`. Because of these flags a `Channel` is this library's own in every program that has them, also without
  `Fibers`: on Linux (x86-64 and arm64), macOS and Windows (x86-64). It does what Pion's does; between threads a value took 13 to
  37% less time than with Pion's (Linux, four of GitHub's machines). A call of a `Mutex` goes through this library: 2 to 4 ns more
  on Linux; on macOS and Windows neither was measured.
- **Not with a shadow stack**: some processors can keep a second list of where a program's calls return to, and end the program where
  the two differ. No task could have a stack of its own then, so `open` answers `Unsupported` in a program that has this turned on.
  Windows does that for a program when it is told to, and calls it "hardware-enforced stack protection". On Linux the C library or the
  program itself does (since 0.14.0; before, the first task ended such a program).

### `Auto` or `Fibers` by name

On Linux and macOS the tasks of `Auto`, the default, are `Fibers` too where the program can have them. What differs is who runs them, and that decides what
you get: a bound on how long one task can hold up the others, or the most that a core gets done.

| | `Auto` | `backend=aio::Backend::Fibers` |
| --- | --- | --- |
| Who runs the tasks | Other threads. The one that opened the `group` only waits for them | That one as well. With `cores=1` it is the only one |
| A task computes for long, or sleeps in a C library | The others there go on after [some 40 ms](#a-task-that-keeps-its-thread) (on Linux with io_uring, the first time takes a free file descriptor, for an epoll set) | **No bound** on the thread that opened the `group`: the others there wait until it is through, and with `cores=1` that is everybody. On the other threads they go on after some 40 ms (with io_uring only from Linux 6.1.7 on) |
| Thousands of busy connections | They go on [in groups](#many-busy-connections-on-one-core) when each thread measures that grouping saves CPU | Same: [in groups](#many-busy-connections-on-one-core) when grouping saves CPU |
| What tasks wait with on Linux | io_uring on Linux 6.1.7+ (with `/proc`), epoll otherwise | io_uring, or epoll where that is refused |
| Speed | On one core [less](#against-zio), above all where tasks talk to each other or many begin at once | The most on one core |

So leave it at `Auto` as long as you do not know how long each of your tasks computes. Name `Fibers` where every task soon waits again, or calls
`io.check()`, and what counts is how much gets done.

### An `Io` for each thread

An `Io` with several cores moves its tasks from thread to thread. Where clients have nothing to do with each other, each thread can
have an `Io`, a listener and connections of its own instead, and nothing goes from one thread to another. For that several may
listen on one port on Linux (since 0.15.5), here with the `serve` [from above](#direct-calls-and-tasks):

```pion
fn serve_apart(world : World, port : Int) -> Result[Unit, aio::IoError] {
  let io = aio::Io::open(world, backend=aio::Backend::Fibers, cores=1)?
  let l = io.listen("0.0.0.0", port, share_port=true)?
  let why = serve(io, l)
  io.shutdown()?
  Err(why)
}

fn on_threads(world : World, port : Int, threads : Int) -> Unit {
  scope(world, fn(s) {
    for _ in 0..<threads {
      spawn(s, fn() {
        if serve_apart(world, port) is Err(e) {
          io_eprintln(world, "port " + port.to_string() + ": " + e.message())
        }
      })
    }
  })
}
```

On four of GitHub's processors (EPYC 7763 and 9V45, Linux 7.0) a service with 128 clients that asks three others before each answer gave 8 to 11%
more answers this way than with one `Io` and `cores=4`, and 11 to 20% more beside programs that kept half of the processors busy.
On two processors, with clients who ask again at once, it gave 9 to 35% more over 5000 connections, where the slowest 1% waited four to six times as long, and
3 to 4% more HTTP requests over 512 ([the tables](#against-servers-written-by-hand)). With `Auto` it brought nothing there.

- **A client stays with the listener that it came to**, also while the thread there is busy and the others have nothing to do. Linux
  draws which one it is: of 128 clients the fullest of 4 listeners had 38 on average, and once 52. So this is for many clients that
  want little each. Where a few of them have a lot to do, or tasks compute for long, one `Io` with several cores is better.
- All who listen there have to say `share_port=true` and belong to the same user, else it is `Os(98)`. So a program that somebody
  starts twice by mistake runs twice, and each of the two has a part of the clients.
- They share clients only at the same address: one at `127.0.0.1` gets all who come to that address, and those at `0.0.0.0` none of
  these. With port 0 each gets a port of its own: so ask the first one for its port (`io.port`), and give that to the others.
- A listener gets its part of them from `listen` on, also when nobody calls `accept` there. When it closes, those whom it has not
  accepted yet are cut off, or go to the others where `net.ipv4.tcp_migrate_req` is 1 (Linux 5.14). The other listeners go on. The child
  of a `fork` has a copy of each. Close it there as well: else that copy may stay when the parent closes its own, and nobody answers
  the part of the clients that it gets.
- **On other systems `share_port=true` is `Unsupported`.** macOS lets several listen but gives all clients to one of them (27.3, each
  of 50 times: at `127.0.0.1` to the last one, at `0.0.0.0` to the first), and Windows has no such thing. Take one `Io` with several
  cores there; `serve` stays as it is.

### A task that keeps its thread

Threads get their turns from the system, whatever one of them does. A task has to give up its thread by itself, and one that
computes for long, or sleeps in a C library, does not. Another thread then goes on with the others: on Linux (with epoll, or
io_uring on Linux 6.1.7 and later) and on macOS since 0.14.1, and on Windows since 0.14.2. With io_uring on an older Linux not yet:

| One task keeps its thread | Linux (epoll, or io_uring on 6.1.7+), macOS and Windows | io_uring before Linux 6.1.7 |
| --- | --- | --- |
| The others there | wait for some 40 ms at most | wait until it waits itself |
| It goes round until another task there has done something | It comes to its end, as with `Threads` | It goes round for ever |

- The one that keeps its thread goes on there, beside the others. With its next call that may let others go first it goes to where they
  are by then.
- One that makes such calls again and again but never has to wait keeps its thread as well: it takes one value after the other out of a
  `Channel` that holds thousands, and computes for some µs with each. With `io.take`, `io.put` and `io.lock` it lets the others go first once
  it has had the thread for 1 ms or made 128 such calls (since 0.15.0; before, only the calls counted, however long it computed between them).
  It looks at the clock in such a call, so what it computes between two of them is never cut short; and where they were quick and suddenly
  lie far apart, it may keep the thread for those 40 ms once. With the `Channel`'s own `recv` and `send` that always takes those 40 ms: then
  the others go first with its next one. Several such tasks there take turns of some ms each (since 0.14.2; before, the others could wait
  until all of them were through).
- So behind any such call a task may be at another thread, also with a group of its own open, and also where it had nothing to wait
  for: `io.check()` is one, and so is a `recv` for which something is there. Only a `Mutex` that it holds, an open `Batch` and
  `aio::on_one_thread` keep it where it is. Where a C library keeps something for its thread from one call to the next, with such a call
  between them, both belong into `aio::on_one_thread`.
- The other thread blocks the signals that the first one did as it began (Windows has none). What else the system keeps for a thread, as its priority and
  the processors it may run on, it has from the one that opened a group while no other was open. On Windows it has what every new thread
  has there: normal priority, and all processors that the program may use.
- Where `Auto` took `Fibers` (the default on Linux and macOS; see [`PION_AIO_TASKS`](#pion_aio_tasks)) this holds for every task. So whoever opens a group there runs none of
  its tasks but only waits for them, and one thread more is started. On Linux 6.1.7+ (with `/proc`) those tasks begin with io_uring; the first time a
  thread is taken over or hands off its others because a task waits with a `Mutex`, an open `Batch` or `aio::on_one_thread`, that thread switches to
  epoll for good (paying the ring-drain cost below at most once) so every later takeover or bound handoff moves one descriptor instead of every
  waiting task. While a thread is on io_uring, switching it to epoll needs one free descriptor (if the process is out of descriptors, other tasks wait until the held one returns or a descriptor frees up, as below). Before Linux 6.1.7 or without `/proc` they start on epoll while batches keep io_uring where the kernel gives it.
- Where a program asks for `Fibers` by name, the thread that opened the group runs tasks as well, and nobody takes those over. With
  `cores=1` that is all of them. Else it holds for the other threads, but not while one of the others there waits with a `Mutex`,
  an open `Batch` or `aio::on_one_thread`, since that one cannot leave.
- With io_uring, the held thread keeps its old ring until it comes back to the library or ends. A TCP connection closed meanwhile
  that had an operation in that ring still shuts down at once so its peer sees EOF, while a closed UDP socket's port stays in use
  until that thread comes back. The first takeover or bound handoff on a thread with 10,000 waiting connections switches it from
  io_uring to epoll, costing some 15 to 30 ms of processor time once while each waiting operation is moved off the old ring and
  canceled there; every later takeover on that thread moves the epoll descriptor alone (under 1 ms).
  The kernel has a receive or send done by a thread of its own (`iou-wrk`) once it was woken 128 times for nothing, or when there is
  no memory to wait with. While one of the held thread's is there nobody takes over, and the others wait until that thread comes
  back (since 0.14.3). To see that, the other thread reads in `/proc` what still waits in that ring. When it cannot, since `/proc` is
  not there or the program has no descriptor left, nobody takes over either.
- Meanwhile such a task has a thread for itself, as with `Threads`. If the system has none left, or the program has no descriptor left for the
  epoll set that a thread with io_uring goes over to, the others go on waiting, and a line on stderr says so. For those who wait 40 ms are a long time all the same: what
  may take that long still belongs into `io.blocking`.

### `Fibers` on Windows

On Windows `Auto` gives each task a thread. Tasks share a few threads there too where whoever runs the program sets [`PION_AIO_TASKS=fibers`](#pion_aio_tasks), or where
the program names `Fibers`. It has to be one for x86-64 that MinGW or `lld-link` linked. **A server that never gets to rest then keeps hardly anybody waiting for long, but gives about a third
fewer answers**, so `Auto` does not do it by itself. The program stays the same there too, and `cores` means the same (since 0.14.1; before, one core served all tasks). What is particular to
it, beside what stands above:

- **Against a thread for each task.** An echo server on this library that is asked again as soon as it has answered, on two of the four processors of a GitHub
  machine with Windows Server 2025, its clients on the other two. Medians of 5 to 12 runs each, by turns, on three such machines on 28 and 29 December 2026:

  | Connections | | Answers a second | 99% took at most | The longest |
  | ---: | --- | ---: | ---: | ---: |
  | 2,048 | a thread for each task | 179,000 | 204 ms | 291 ms |
  | | `Fibers` | 125,000 | 48 ms | 55 ms |
  | | Go 1.26 | 114,000 | 42 ms | 55 ms |
  | 16,384 | a thread for each task | 171,000 | 975 ms | 3,086 ms |
  | | `Fibers` | 110,000 | 215 ms | 230 ms |
  | | Go 1.26 | 104,000 | 221 ms | 231 ms |

  Single runs differ. The longest answer of all of them with 16,384 connections took 1.04 s with `Fibers`, beside a service of the system that woke up (Go 0.55 s, a thread for each task 3.26 s).
  With little to do (20,000 questions a second over 2,048 connections, two runs each on one of these machines) half of the answers came within 0.026 ms with `Fibers`, 0.029 with a thread for each
  task and 0.027 with Go, 99% within 0.069, 0.058 and 0.081. `Fibers` took 31% fewer cycles of the processors for that than a thread for each task.
- **A program that computes all the time** on the same two processors gets three quarters of one beside a server like that with `Fibers`, nearly a whole one beside one in Go, and hardly anything where
  each task is a thread. For Windows lets a thread that waited for the network go first when something comes. With a thread for each task that is before nearly every answer; the few
  threads of `Fibers` have so much to do then that they hardly ever wait. With one such program and 2,048 connections `Fibers` gave 71,500 answers a second, a thread for each
  task 161,000, and Go 61,300; 99% took at most 84, 227 and 90 ms (medians of three or four runs). A server that is to go first has to say so: in a priority class
  one step up (`start /abovenormal server.exe`) it gave 118,000, 99% in 20 ms (one run).
- **Small programs**, those of [`bench/zio`](bench/zio/README.md) without HTTP, with all four processors of one of these machines, medians of 11 to 13 runs, of two where it says a second:

  | | A thread for each task | `Fibers` | Times as fast |
  | --- | ---: | ---: | ---: |
  | 10,000 tasks that do nothing, ms | 740 | 7.15 | 103.6× |
  | 10,000 that sleep for 10 ms, ms | 737 | 46.6 | 15.8× |
  | a value to and fro between two tasks, ms | 959 | 6.68 | 143.5× |
  | the same with 100 pairs, ms | 98.2 | 5.07 | 19.4× |
  | 1,000 tasks to one through a `Channel`, ms | 72.3 | 11.0 | 6.56× |
  | one to 1,000, ms | 175 | 11.9 | 14.7× |
  | 1,000 to one, with some computing, ms | 183 | 118 | 1.55× |
  | one to 1,000, with some computing, ms | 124 | 34.9 | 3.56× |
  | one connection, 4 KiB to and fro, messages/s | 35,469 | 35,395 | 1.00× |
  | 1,000 connections, 64 bytes, messages/s | 96,810 | 128,668 | 1.33× |
  | 64 connections, 16 messages on the way at once, messages/s | 245,057 | 297,134 | 1.21× |
  | one client sends, the server reads, GB/s | 5.14 | 3.95 | 0.77× |
  | eight clients send, GB/s | 8.17 | 9.40 | 1.15× |
  | the server sends to one client, GB/s | 4.92 | 5.25 | 1.07× |
  | the server sends to eight, GB/s | 9.62 | 11.5 | 1.19× |

  Clearly slower is only a single connection that brings the server as much as it can.
- **Tasks that compute** and never wait hold up the others there as on the [other systems](#a-task-that-keeps-its-thread). Beside 32 that compute for 1 ms at a time on four cores, one that sleeps for 1 ms
  went on up to 0.17 to 0.24 s late, with a thread for each task 0.05 to 0.2. Put what computes for long into `io.blocking`.
- **How fast it is.** An echo server on this library and what one writes for the same with Go 1.26 and with Tokio, each with its clients on
  the same machine and one message of 64 bytes at a time on each connection. Answers a second, medians of three of GitHub's machines with
  Windows Server 2025 (4 processors), measured on 27 December 2026:

  | Connections | Cores | `Fibers` | `Fibers` by AFD | Go | Tokio |
  | --- | --- | --- | --- | --- | --- |
  | 16 | 1 | 86,000 | 71,000 | 70,000 | 87,000 |
  | 256 | 1 | 104,000 | 71,000 | 76,000 | 78,000 |
  | 2048 | 1 | 87,000 | 65,000 | 59,000 | 45,000 |
  | 16 | 2 | 163,000 | 145,000 | 137,000 | 104,000 |
  | 256 | 2 | 177,000 | 153,000 | 141,000 | 96,000 |
  | 2048 | 2 | 150,000 | 129,000 | 121,000 | 82,000 |

  That is 10 to 56% more than Go. It is 3 to 15% less than Tokio with 16 connections and one core, and 14 to 90% more in all other rows.
  These percentages are from each machine by itself, so the medians above give somewhat different ones. Two cores give 1.6 to 2.0 times as
  many answers as one. With 2048 connections the slowest 1% wait 145 ms with one core (Go 75, Tokio 68), and 56 ms with two (Go 41, Tokio
  141).
- **How a task waits.** The socket itself tells the thread that something came or that there is room again. Windows can do that
  (`ProcessSocketNotifications`) from Windows 11 and Server 2022 on. On older ones `Fibers` asks AFD, the driver behind the sockets, as libuv
  and Rust's `mio` do everywhere, once for each wait. The column "by AFD" shows how fast that is, on the same three machines. It was the
  faster way in one case alone, by 4%: with 2048 connections and one core on an EPYC 7763. Older systems were not measured. Where tasks at
  several threads wait for the same connection, one of these threads is told by the socket, and the others ask AFD.
- **Small tasks**, all of one `io.all` as in the table [above](#more-than-one-core), µs for the whole call, medians of six of GitHub's
  machines, three with Server 2025 and three with Server 2022:

  | Tasks | Each computes | One core | `cores=2` | `cores=4` |
  | --- | --- | --- | --- | --- |
  | 1 | nothing | 0.8 | 1.4 | 1.4 |
  | 16 | nothing | 7.0 | 13.0 | 13.4 |
  | 4 | 2 µs | 10.1 | 12.4 | 12.4 |
  | 16 | 2 µs | 39.4 | 46.9 | 47.0 |
  | 2 | 5 µs | 11.3 | 10.1 | 15.0 |
  | 4 | 5 µs | 22.3 | 20.2 | 22.9 |
  | 16 | 5 µs | 88.0 | 56.0 | 67.2 |
  | 2 | 12 µs | 25.5 | 16.2 | 29.8 |
  | 4 | 12 µs | 50.5 | 32.5 | 35.2 |
  | 16 | 12 µs | 201 | 113 | 95.3 |

  To wake a thread takes 15 to 24 µs there, on Linux 5 to 12. So what takes less than about 5 µs is better not split up, and with four cores two tasks of 5 or of 12 µs take longer than with one.
  A thousand tasks of 20 µs take 48% less time with two cores and 73% less with four.
- **Two kinds of threads of the library go before all others** (since 0.14.2). Windows lets a thread that a timer woke, or a new one, wait until
  those that compute have had their time slice. So the one that looks whether a task keeps its thread runs with `THREAD_PRIORITY_TIME_CRITICAL`,
  for a few tens of microseconds each time, and so does each that it calls or starts for the other tasks, until that is there. Tasks never do.
  With that, and four tasks that computed for half a second on four processors, the others waited for 29, 49 and 98 ms at most in three
  runs. With a thread for each task it was 46.
- **What Windows keeps for a thread does not go along** when a task goes on at another one: a mutex of `CreateMutex` belongs to the
  thread that took it, COM is opened for each thread, and the messages of a window come to the thread that made it. Put the calls that belong
  together, with the waits between them, into `aio::on_one_thread`, or name `Fibers` and open with `cores=1`.
- Windows Server 2025 is what the tests run on (it is the same build as Windows 11 24H2); Windows Server 2022 passed them too, on 27 December 2026. **Windows 10 was never tried, and Windows 11 itself only on Arm.** There a program for x86-64 runs by an emulator, where `Auto` [never takes `Fibers`](#pion_aio_tasks): on 29 December 2026 it gave each task a thread. In a program for arm64, which nobody tried yet, `open` answers `Unsupported`.
- **MinGW or MSVC** (since 0.14.1; before, MinGW alone). A program that clang compiles for MSVC and `lld-link` links has `Fibers` and this
  library's own `Channel` as well, [with `link.exe`](#fibers) it has neither. Every number here is of programs by MinGW; with
  MSVC nothing was measured. `lld-link` leaves out what the functions are called, so `io.tasks()` shows addresses there. Set
  `LINK=-DEBUG:SYMTAB` in the environment while you build to have the names. The code stays the same, but the names take room: the
  program in `e2e/fibers` has 0.89 MB with them and 0.56 without.
- With more than 64 processors the default (`cores=0`) takes all of them from Windows 11 and Server 2022 on, and before that those of the
  program's own group, 64 at most, since the system itself lets a program run there and nowhere else. That follows Microsoft's documents and
  was tried on no such machine.
- A task that waits for a `Batch` of its own keeps a thread for as long as it waits; the other tasks go on. With no thread
  left `wait` answers `NoConcurrency`, and what is under way goes on.
- A time limit or a `sleep` of up to a second ended at most 0.6 ms late there; longer ones end up to a clock tick late (16 ms), as all do without
  `Fibers`.

### Tasks in a profiler

A profiler finds out who called whom in a task as it does in a thread: from the function that runs just then up to the first one of
the task. Nothing has to be added for that. So it is with `perf` on Linux, with Instruments and `sample` on macOS, and on both with
`pionc run --profile`, if Pion is newer than 0.2.0. Up to that one it knows only the innermost function of a task.

```sh
pionc run --profile .

pionc build --release -o server .
perf record --call-graph fp ./server
perf report
```

On Linux on x86-64 the C part of this library has no frame pointers, like most C there. So in `perf` the time that is spent in it, with
what the kernel does for it, stands in the picture by itself, and nothing tells for which task it was: about half of all samples in a
small server. Two lines in the `pion.toml` of the program connect that as well (`pionc run --profile` needs none). With them 99.8% of
all samples went up to the first function of a task:

```toml
[link.dep.aio]
cc_flags = ["-fno-omit-frame-pointer"]
```

It works without them, too. Then only the stretch through this library's C part is not connected.

- io_uring does in one go what several tasks asked for. All of that stands below the task that stopped last.
- `--call-graph dwarf` shows no more, and what it wrote was 40 to 57 times as large.
- On x86-64 the direct caller of a function that keeps no frame of its own is left out, as in any thread.

### What was measured of `Fibers`

Measured in January 2027 with `aio` 0.15.10, on Linux only: for each of two kernels two to four machines of GitHub with four virtual processors (x86-64, ext4), three to five
rounds on each. A number is the middle one of the machines, and everything stays on the loopback. [The programs, and how to run them](bench/README.md#the-tables-of-the-readme).

The same echo server each time:

- **By hand**: a loop over epoll in C that shares one buffer among all connections.
- **`Auto`**: an `Io` that asks for nothing. In 0.15.10, its tasks were `Fibers` on threads of the library and waited with epoll (on Linux 6.1.7+ with `/proc`, they now start with io_uring).
- **`Fibers`**: asked for by name. The tasks wait with io_uring, and the thread that opened the group runs them, too. [Nothing bounds](#auto-or-fibers-by-name) there how long
  one of them can hold up the others.
- **`Threads`**: a thread for each task. **`Batch`**: one thread without tasks, with `recv` and `Uring`.
- **Zig**: on `std.Io` of its standard library, as threads (`Threaded`) and as fibers (`Evented`, from the development version 0.18.0-dev.2074, since that of 0.17.1 does not compile on
  Linux; it has no sockets yet, so a thread takes the clients for it).

Processor time for one answer to 64 bytes, against the loop by hand. The server has one core, and clients who ask again at once keep it busy; in the last two rows all together
send 40,000 messages a second, which do not. "The same" is where the rounds do not tell which takes less:

| Connections | Linux | `Auto` | `Fibers` | `Threads` | `Batch`, `Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | the same | the same | **76% more** | the same | **61% more** | the same |
| 100 | 6.8 | the same | 14% less | **54% more** | 6% less | **34% more** | the same |
| 1000 | 7.0 | the same | the same | **40% more** | the same | **16% more** | the same |
| 1000 | 6.8 | the same | 14% less | **29% more** | the same | **13% more** | the same |
| 5000 | 7.0 | **24% more** | 10% less | **56% more** | the same | **38% more** | **31% more** |
| 5000 | 6.8 | **15% more** | 17% less | **57% more** | the same | **32% more** | **21% more** |
| 5000, not busy all the time | 7.0 | **14% more** | **12% more** | **50% more** | **15% more** | **33% more** | **15% more** |
| 5000, not busy all the time | 6.8 | **17% more** | **14% more** | **45% more** | 6% more | **43% more** | **14% more** |

With 5000 clients who talk without a pause:

| 5000 connections | Linux | By hand | `Auto` | `Fibers` | `Threads` | `Batch`, `Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| One core, answers a second | 7.0 | 71,000 | 57,000 | 78,000 | 45,000 | 70,000 | 51,000 | 54,000 |
| One core, answers a second | 6.8 | 66,000 | 57,000 | 80,000 | 43,000 | 65,000 | 50,000 | 54,000 |
| One core, half of the answers within | 7.0 | 71 ms | 88 ms | 0.8 ms | 45 ms | 72 ms | 83 ms | 94 ms |
| One core, half of the answers within | 6.8 | 76 ms | 86 ms | 0.8 ms | 108 ms | 77 ms | 78 ms | 90 ms |
| One core, the slowest 1% | 7.0 | 73 ms | 89 ms | 228 ms | 86 ms | 74 ms | 1329 ms | 96 ms |
| One core, the slowest 1% | 6.8 | 81 ms | 91 ms | 228 ms | 227 ms | 80 ms | 1307 ms | 765 ms |
| One core, 4000 come at once beside 1000: until all had an answer | 7.0 | 242 ms | 260 ms | 283 ms | more than 2 s | 146 ms | more than 2 s | 1748 ms |
| One core, 4000 come at once beside 1000: until all had an answer | 6.8 | 307 ms | 298 ms | 312 ms | more than 2 s | 257 ms | more than 2 s | 1806 ms |
| Two cores, answers a second | 7.0 | 181,000 | 146,000 | 158,000 | 97,000 |  | 103,000 | 108,000 |
| Two cores, answers a second | 6.8 | 159,000 | 111,000 | 148,000 | 87,000 |  | 93,000 | 102,000 |
| Memory, page tables too | 7.0 | 2 MB | 65 MB | 65 MB | 48 MB | 32 MB | 1299 MB | 80 MB |
| Memory, page tables too | 6.8 | 2 MB | 65 MB | 65 MB | 106 MB | 32 MB | 1206 MB | 80 MB |

- **`Auto` takes as much processor time as the loop by hand with up to 1000 connections**, and 15 to 24% more with 5000. `Fibers` by name take the same or up to 17% less. Where the
  server is not busy all the time, both take 12 to 17% more.
- **4000 clients who come at once**, beside 1000 who talk without a pause, all had an answer after 0.26 to 0.31 s, and after 0.24 to 0.31 s with the loop by hand. With a thread for each
  it took more than 2 s.
- **On two cores with 5000 busy connections it depends on 40 ms.** When an answer takes longer than that, Linux first tells the client in a packet of its own that the question has come, and
  the server gets some 30% less done. Two cores come close to that: with Linux 6.8 `Auto` was beyond it in 21 of 48 rounds and `Fibers` in 3, and with 7.0 neither ever was (measured before multi-core groups; when a crew waits past 38 ms on Linux, `TCP_QUICKACK` is also temporarily set to `0` on the next receive to favor piggybacking subsequent ACKs on replies, since 0.15.13). Zig's `Evented` was in
  78 of all 96. In a third of these rounds all clients talk, in a third only half of them, and in a third those that one core serves. The loop by hand was only measured where all do: it never was
  beyond in these 32, `Auto` in 8, `Fibers` in 3 and Zig in 26. With one core everybody is beyond it but `Fibers`.

Processor time for 4 KB of a file at random places, through the page cache unless it says `direct`. The tasks may use all four processors unless the row says `cores=1`.
Two machines for each kernel, four rounds on each:

| 4 KB each, µs | Linux | By hand, `pread`, `pwrite` | `Auto` | `Fibers` | `Threads` | `Batch`, `Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Read, in memory, one at a time | 7.0 | 0.9 | 1.2 | 1.2 | 1.1 | 1.6 | 1.0 | 1.4 |
| Read, in memory, one at a time | 6.8 | 1.3 | 1.7 | 1.9 | 1.5 | 2.2 | 1.4 | 1.9 |
| Read, in memory, 32 at a time | 7.0 | 1.2 | 1.7 | 1.8 | 1.4 | 1.1 | 1.3 | 1.5 |
| Read, in memory, 32 at a time | 6.8 | 1.7 | 2.2 | 2.1 | 1.9 | 1.2 | 1.8 | 1.6 |
| the same, `cores=1` | 7.0 |  | 1.3 | 1.2 |  |  |  |  |
| the same, `cores=1` | 6.8 |  | 1.7 | 1.6 |  |  |  |  |
| Write, one at a time | 7.0 | 1.4 | 1.6 | 1.6 | 1.5 | 14.3 | 1.5 | 16.4 |
| Write, one at a time | 6.8 | 1.9 | 2.3 | 2.4 | 2.1 | 16.7 | 2.1 | 15.4 |
| Write, 32 at a time | 7.0 | 5.9 | 6.1 | 6.1 | 6.0 | 3.1 | 6.0 | 6.3 |
| Write, 32 at a time | 6.8 | 6.4 | 8.8 | 9.0 | 6.4 | 3.9 | 6.4 | 8.6 |
| the same, `cores=1` | 7.0 |  | 1.7 | 1.7 |  |  |  |  |
| the same, `cores=1` | 6.8 |  | 2.3 | 2.3 |  |  |  |  |
| `direct` read, one at a time | 7.0 | 7.8 | 10.9 | 11.3 | 8.8 | 9.2 | 8.1 | 8.9 |
| `direct` read, one at a time | 6.8 | 9.3 | 14.2 | 13.6 | 10.2 | 10.8 | 10.1 | 10.2 |
| `direct` read, 32 at a time | 7.0 | 9.6 | 9.2 | 9.3 | 11.2 | 4.0 | 10.2 | 7.7 |
| `direct` read, 32 at a time | 6.8 | 13.0 | 13.1 | 13.3 | 14.5 | 5.5 | 13.4 | 9.2 |
| the same, `cores=1` | 7.0 |  | 5.7 | 5.6 |  |  |  |  |
| the same, `cores=1` | 6.8 |  | 6.6 | 7.6 |  |  |  |  |
| `direct` write, one at a time | 7.0 | 7.9 | 10.5 | 10.9 | 8.6 | 9.5 | 8.1 | 8.8 |
| `direct` write, one at a time | 6.8 | 9.2 | 12.3 | 13.3 | 10.2 | 10.3 | 9.6 | 9.2 |
| `direct` write, 32 at a time | 7.0 | 9.1 | 8.5 | 8.6 | 10.3 | 4.2 | 9.9 | 6.9 |
| `direct` write, 32 at a time | 6.8 | 13.4 | 11.2 | 11.4 | 14.8 | 5.1 | 14.2 | 8.2 |
| the same, `cores=1` | 7.0 |  | 5.3 | 5.0 |  |  |  |  |
| the same, `cores=1` | 6.8 |  | 7.0 | 6.2 |  |  |  |  |

- **32 tasks that write to one file at once** take as much as 32 threads, and with Linux 6.8 some 40% more. Linux lets one at a time write to a file, and on four cores the others use up
  their processors until it is their turn. With `cores=1` nobody waits for that, and a write takes 64 to 72% less than with threads.
- **Through the page cache** the way through this library costs 0.2 to 0.6 µs for each read or write.
- **`direct`, one at a time**, takes a task 3 to 5 µs more than a thread that calls `pread` or `pwrite` itself. 32 at a time take as much or up to 16% less, and with `cores=1` 40 to 54% less.
- **io_uring takes 14 to 17 µs for a write through the page cache that comes alone**, as the columns of `Batch` and Zig's `Evented` show. So tasks make such a write themselves, `Fibers` by
  name as well.

#### Many busy connections on one core

With `Fibers` (including `Auto` where it uses `Fibers`), on one core and across multiple cores, each thread checks whether running tasks [in groups of 64](#fibers) pays once 700 others have a turn between two of their own. Where groups save at least 4% thread CPU per request over one line they stay on; on large-cache processors where all connections fit in cache, the thread stays in one line and re-checks with exponential backoff.

- **In groups most answers come sooner, the slowest ones later.** With 5000 connections, as in the table above, half of the answers take less than 1 ms, where with `Auto` it is
  86 to 88 ms, and the slowest 1% take 228 ms, where it is 89 to 91.
- **Nobody waited for more than 0.3 s here, but that is no promise.** It is so as long as every task soon waits again and the core can serve everybody once in 0.15 s. With more to do than that somebody may wait for about as long as it takes to serve everybody twice. Where tasks compute for 0.3 ms or more at a time, whoever is next for a `Mutex` may wait for some 0.4 s, and for longer if another one takes it first and then waits, or lets others run, before it gives it back. And while one task computes for 10 s without a call of this library, everybody waits for 10 s, since nobody takes over the thread that opened the group. With [`Auto`](#auto-or-fibers-by-name) the others go on after some 40 ms then.
- **With fewer connections all take turns in order.** What a task needs is still in the cache then, and to go from one group to the next costs more than that saves. The border is
  where both ways were equally fast on six kinds of processors: about 900 connections with io_uring and 600 with epoll. 700 lies in between and is taken for both.
- Tasks that compute, wake each other or wait for a `Channel` go on in order, however many there are: groups begin when the system tells of something, as of what a client sent.

#### More than one core

The same server on two cores and Zig 0.18-dev `Evented` on the same two, answers a second. The last column is `Fibers` against Zig, and "the same" where the rounds do not tell:

| Clients | Who talks | Linux | `Auto` | `Fibers` | Zig 0.18-dev `Evented` |  |
| --- | --- | --- | --- | --- | --- | --- |
| 100 | all | 7.0 | 225,000 | 242,000 | 218,000 | 11% more |
| 100 | all | 6.8 | 175,000 | 183,000 | 180,000 | 2% more |
| 5000 | all | 7.0 | 146,000 | 158,000 | 108,000 | 37% more |
| 5000 | all | 6.8 | 111,000 | 148,000 | 102,000 | 40% more |
| 5000 | half of them, drawn at random | 7.0 | 144,000 | 160,000 | 112,000 | 36% more |
| 5000 | half of them, drawn at random | 6.8 | 113,000 | 148,000 | 103,000 | 45% more |
| 5000 | half of them, all on one core | 7.0 | 149,000 | 159,000 | 111,000 | 39% more |
| 5000 | half of them, all on one core | 6.8 | 134,000 | 146,000 | 106,000 | 40% more |

Drawn at random is what a program sees as a rule. All on one core is an accident: nobody knows beforehand which clients will
talk. Then some of those tasks go on at the other core, once a round over all of its tasks took one core half as long again as
the other, twice in a row; measuring that takes some 40 ms, up to 0.2 s with thousands of clients, and the numbers here are from after that.
Where a few tasks compute a lot, let them start new tasks for that: those go to whoever has time at once.

Small tasks that never wait, all of one `io.all` in a group that is open already, µs for the whole call with `Fibers` (medians of six machines of GitHub's, three for each kernel):

| Tasks | Each computes | One core | `cores=2` | `cores=4` |
| --- | --- | --- | --- | --- |
| 1 | nothing | 0.8 | 1.3 | 1.3 |
| 2 | nothing | 1.1 | 2.9 | 2.2 |
| 4 | nothing | 1.7 | 3.5 | 3.5 |
| 16 | nothing | 5.5 | 10.7 | 10.5 |
| 1 | 2 µs | 2.7 | 3.3 | 3.3 |
| 2 | 2 µs | 5.2 | 7.8 | 7.3 |
| 4 | 2 µs | 9.8 | 12.9 | 12.8 |
| 16 | 2 µs | 37.7 | 44.7 | 43.7 |
| 1 | 5 µs | 5.8 | 6.3 | 6.3 |
| 2 | 5 µs | 11.2 | 9.6 | 10.6 |
| 4 | 5 µs | 21.8 | 20.2 | 21.2 |
| 16 | 5 µs | 85.7 | 58.2 | 47.4 |
| 1 | 12 µs | 12.8 | 13.4 | 13.4 |
| 2 | 12 µs | 25.3 | 15.7 | 19.4 |
| 4 | 12 µs | 50.0 | 33.6 | 31.8 |
| 16 | 12 µs | 198 | 114 | 78.5 |

A group of its own around such a call adds 1 to 2 µs with one core. With `cores=4` it adds 2 to 4 µs to one task and 8 to 15 µs to 16. The first
group of a thread takes some 40 to 60 µs, since it opens a ring, and one after more than two seconds without any 90 to 150 µs, since that ring was closed.

So more cores are worth it for several tasks of some 10 µs or more at a time, for many of 5 µs, or with many connections. What takes less than
about 5 µs is better not split up: with several cores each task costs some 0.5 µs more than with one, and to wake a thread that is to help takes 5 to 12 µs, longer than such a task itself.

Where tasks last some 5 to 20 µs, a thread that is through with one stays awake for up to 10 µs for the next, but not on macOS, where that brought less than it cost.
Where such calls follow each other without a pause, that takes processor time: 21 to 24% more with two cores and 32 to 40% more with four. In a server that is half idle a request
takes as much as without it, to within 3%. Where each request hands four tasks of 5 µs to an `io.all`, half of the answers come 3 to 18% sooner and the slowest 1% 10 to 31%, for 9% less
to 11% more processor time.

A single task that is waited for at once, as here, begins on the thread that waits, without waking another one. One that you `start`
while you compute yourself goes to another core: 20 ms there and 20 ms here take 20 ms together with `cores=2`.

#### Against servers written by hand

How far is it to what somebody can write by hand for one purpose? Two benchmarks by others, each round with all three programs on the same machine, one behind the other.

[HttpArena](https://github.com/http-arena/HttpArena) has an HTTP server in C23 that uses io_uring and nothing else. Against it the same answers from a server in Pion (built with Pion 0.2.1), on four
machines of GitHub's with Linux 7.0, where the server has two of the four processors. In the last row each request waits on a timer before its answer:

| HTTP | By hand, requests a second | `Auto` | `Fibers` | By hand, the slowest 1% | `Auto` | `Fibers` |
| --- | --- | --- | --- | --- | --- | --- |
| 512 connections that stay | 239,000 | **−17 to −7%** | **−9 to −5%** | 2.6 ms | 2.9 ms | 2.8 ms |
| 512 connections, a new one after each 10 requests | 148,000 | 0 to +1% | +2 to +6% | 5.1 ms | 6.1 ms | 4.6 ms |
| 4096 connections, each answer after a pause | 91,000 | +41 to +86% | +53 to +87% | 59.3 ms | 37.4 ms | 32.6 ms |

[netbench](https://github.com/AFK-surf/netbench) (commit `66106b51`) has services of several processes each. By hand they are loops over epoll in Pion, with `aio` tasks that read as if each were
alone. Two machines for each row, with Linux 7.0:

| Services | By hand, a second | `Auto` | `Fibers` | By hand, the slowest 1% | `Auto` | `Fibers` |
| --- | --- | --- | --- | --- | --- | --- |
| A gateway before three services, 128 connections | 57,000 | −2 to +2% | 0 to +7% | 5.1 ms | 5.0 ms | 4.9 ms |
| the same, one request in 20 computes ten times as long | 15,000 | −2 to +1% | −2 to +2% | 22.2 ms | 22.5 ms | 22.1 ms |
| Keys and values in three parts, 256 connections | 83,000 | +7 to +11% | +16 to +19% | 7.7 ms | 7.1 ms | 6.6 ms |
| Three brokers that pass messages on to 600 receivers | 558,000 | +37 to +40% | +19 to +20% | 23.2 ms | 69.6 ms | 38.1 ms |
| A log written to two followers as well, 64 connections | 85,000 | **−3%** | 0% | 1.9 ms | 2.1 ms | 2.0 ms |

The same while four other programs compute without a pause on the same four processors:

| Services | By hand, a second | `Auto` | `Fibers` | By hand, the slowest 1% | `Auto` | `Fibers` |
| --- | --- | --- | --- | --- | --- | --- |
| A gateway before three services, 128 connections | 33,000 | −6 to +8% | −1 to +13% | 8.6 ms | 8.4 ms | 8.2 ms |
| the same, one request in 20 computes ten times as long | 9,000 | **−7 to −4%** | **−5%** | 40.7 ms | 43.8 ms | 42.7 ms |
| Keys and values in three parts, 256 connections | 73,000 | +2 to +7% | +17 to +19% | 8.7 ms | 8.2 ms | 7.8 ms |
| Three brokers that pass messages on to 600 receivers | 599,000 | −9 to +7% | +2 to +8% | 19.3 ms | 45.3 ms | 28.6 ms |
| A log written to two followers as well, 64 connections | 32,000 | **−20 to −16%** | **−22 to −17%** | 5.1 ms | 5.0 ms | 5.0 ms |

- **C by hand is ahead with connections that stay and always have a request**: `Fibers` answer 5 to 9% fewer requests a second and `Auto` 7 to 17%. With a new connection after each 10
  requests both are level or ahead, and where each answer waits for a timer they answer 41 to 87% more.
- **While nothing else needs the processors, both are as fast as loops over epoll by hand or faster**, except that the log with `Auto` takes 3% fewer entries. The brokers pass on 19 to 40%
  more messages, but the slowest 1% of these take longer: 38 ms with `Fibers` and 70 ms with `Auto` in place of 23 ms.
- **Beside programs that compute, the log falls behind**: it takes 16 to 22% fewer entries than by hand, and the gateway with heavy requests answers 4 to 7% fewer. The other three are
  between 9% behind and 19% ahead.
- **The log needs more threads beside such programs**, since whoever has more of them is given more of the processors. It is opened with `cores=3` here, and by hand it has six threads
  at work. By hand with three it takes 23 to 25% fewer entries as well. With `cores=6` `aio` takes 5 to 11% fewer, but 9 to 14% fewer while nothing else computes.

In all of that a process has one `Io`. With [an `Io` for each thread](#an-io-for-each-thread) `Fibers` answer more. Two of four processors serve here, each row is one machine, and the three servers take turns on it in
each round. The echo server [from above](#what-was-measured-of-fibers), while 5000 clients talk without a pause, against the loop over epoll in C with two threads, in eight rounds:

| 5000 connections | Linux | By hand, answers a second | One `Io` | An `Io` for each thread | By hand, the slowest 1% | One `Io` | An `Io` for each thread |
| --- | --- | --- | --- | --- | --- | --- | --- |
| EPYC 9V45 | 7.0 | 216,000 | **−12%** | +21% | 27 ms | 28 ms | 128 ms |
| EPYC 7763 | 7.0 | 168,000 | **−11%** | +2% | 35 ms | 37 ms | 142 ms |
| Xeon 8573C | 6.8 | 251,000 | **−21%** | +1% | 21 ms | 29 ms | 116 ms |
| Xeon 6973P-C | 6.8 | 399,000 | **−18%** | **−13%** | 21 ms | 18 ms | 111 ms |

The HTTP server against the one in C23, which has a ring and a listener for each of its threads as well. Fourteen rounds with Linux 7.0, and both of ours built with Pion 0.4.6:

| 512 connections that stay | By hand, requests a second | One `Io` | An `Io` for each thread | By hand, the slowest 1% | One `Io` | An `Io` for each thread |
| --- | --- | --- | --- | --- | --- | --- |
| EPYC 9V45 | 299,000 | **−6%** | **−3%** | 2.0 ms | 2.1 ms | 2.1 ms |
| EPYC 9V74 | 261,000 | **−5%** | **−2%** | 2.2 ms | 2.3 ms | 2.3 ms |
| Xeon 8370C | 250,000 | **−8%** | **−5%** | 2.5 ms | 2.7 ms | 2.6 ms |
| Xeon 8573C | 297,000 | **−10%** | **−6%** | 1.9 ms | 2.2 ms | 2.2 ms |

- **An `Io` for each thread answers more than one `Io` on all eight**: 9 to 35% more over 5000 connections, and 3 to 4% more with HTTP. Against the loop over epoll that is 21% more on one machine, about as many on two, and
  13% fewer on one. Against C over io_uring it is still 2 to 6% fewer.
- **Over 5000 connections the slowest 1% take longer**: 111 to 142 ms, where by hand it is 21 to 35 ms. Half of the answers come within 0.7 to 1.3 ms, where by hand it is 12 to 30 ms. Both come from the
  [groups of 64](#many-busy-connections-on-one-core) in which so many tasks go on when an `Io` has one core.
- **Elsewhere it changes little.** The echo server over 512 connections: −2 to +2% against by hand, and −5 to +1% with one `Io`. HTTP with a new connection after each 10 requests: +2 to +12%, and +1 to +12% with one `Io`. HTTP over
  4096 connections with a pause before each answer: +44 to +98%, and +48 to +99% with one `Io`, and there the slowest 1% take 43 to 72 ms, where it is 32 to 49 ms with one `Io` and 58 to 70 ms by hand.
- **With `Auto` (up to 0.15.12, when `Auto` used epoll and no groups) it brought nothing**: 17 to 28% fewer answers than by hand over 5000 connections, where one `Io` gave 17 to 23% fewer, and 8 to 16% fewer HTTP requests over connections that stay, where it was 8 to 15%. On Linux 6.1.7+ (since 0.15.13), `Auto` uses io_uring and self-tuning groups as well, while explicit `Fibers` avoids hired-thread handoff overhead when every task yields promptly.

How to run them: [HttpArena](bench/http-arena/README.md#after-a-change-to-aio), [the servers with an `Io` for each thread](bench/README.md#the-tables-of-the-readme), [netbench](https://github.com/AFK-surf/netbench/blob/main/docs/PION_AIO.md).

#### Against zio

[zio](https://github.com/lalinsky/zio) implements `std.Io` in Zig. We ran [its benchmarks](bench/zio/README.md) in January 2027 with `aio` 0.15.10, zio 0.20.1, Go 1.27.5 and Tokio 1.52.3 on
one and four cores of GitHub's x86-64 machines with Linux 6.8 and 7.0, with `Fibers` by name, which wait with io_uring.

How much more `Fibers` gets done in the same time than the others, from the machine where it does worst to the one where it does best, four machines for each row. **Bold** means behind
on every one:

|  | zio, one core | zio, four cores | Go, four cores | Tokio, four cores |
| --- | --- | --- | --- | --- |
| 10,000 tasks that do nothing, `start` | −13 to +33% | +161 to +390% | −40 to +18% | +71 to +281% |
| the same, `concurrent` | **−49 to −11%** | +56 to +157% | **−64 to −38%** | +2 to +100% |
| 10,000 tasks that sleep for 10 ms, `start` | 0 to +24% | +41 to +64% | **−42 to −28%** | **−58 to −49%** |
| the same, `concurrent` | −2 to +22% | +37 to +60% | **−43 to −30%** | **−59 to −51%** |
| Two tasks send a number to and fro | +27 to +136% | −4 to +28% | +207 to +221% | +309 to +359% |
| 100 such pairs | +23 to +97% | +9 to +29% | +48 to +136% | −5 to +49% |
| 1000 tasks send to one | −2 to +155% | +134 to +162% | +104 to +149% | +89 to +110% |
| One task sends to 1000 | +6 to +52% | +151 to +214% | +47 to +101% | +115 to +170% |
| 1000 send to one, which works on each number | +4 to +6% | +4 to +7% | −4 to +6% | +11 to +20% |
| One sends to 1000, which work on each number | −1 to +1% | +13 to +17% | **−12 to −5%** | −12 to +3% |
| 1 connection, 4 KB to and fro | −1 to +3% | 0 to +10% | +4 to +13% | −1 to +6% |
| 1000 connections, 64 bytes to and fro | −2 to +2% | −1 to 0% | +5 to +16% | −2 to +4% |
| 64 connections, 16 messages of 64 bytes at once | −3 to 0% | 0 to +3% | −3 to 0% | **−8 to −6%** |
| 1 connection, the server only receives | −4 to +2% | −2 to +1% | −1 to +7% | +1 to +4% |
| 8 connections, the server only receives | 0 to +16% | −2 to +1% | −5 to +1% | −8 to 0% |
| 1 connection, the server only sends | −5 to +2% | −3 to +8% | **−13 to −1%** | −11 to 0% |
| 8 connections, the server only sends | −2 to +4% | **−7 to −2%** | −11 to +1% | −7 to +4% |
| HTTP, 128 connections | −9 to +12% | −5 to +5% | +1 to +7% | −5 to +5% |
| HTTP, 512 connections | 0 to +7% | −2 to +2% | +1 to +5% | −4 to +2% |

- **With four cores `Fibers` start tasks and pass on messages faster than zio**, in all rows but two tasks that talk to each other, where it depends on the processor. With one core zio is
  ahead where tasks do nothing and each gives a Future.
- **Over the network the four are close together**, from 13% less to 16% more.
- **With four cores `Auto` is ahead of zio in the same rows, and level with it over the network. With one core in 0.15.10 it was behind in half of the rows** ([the numbers](bench/zio/README.md#with-auto)),
  since another thread has to run its tasks there and in 0.15.10 they waited with epoll: 10,000 tasks that do nothing take 2.3 to 3.1 times as long, 1000 that send to one pass on 32 to 39% less, 1000
  connections get up to 29% less done and HTTP 6 to 9%.
- **`concurrent` gives a Future that somebody may wait for, `start` does not.** Nor do the tasks of `zio` and Go, so the rows with `start` hold against these two, and those with
  `concurrent` against Tokio.
- [How it is measured](bench/zio/README.md), and what each machine gave.

Where it loses:

- **Tasks of up to some 2 µs take longer with several cores than with one**, and a few of 5 µs gain little, see [the table](#more-than-one-core).
- **Starting tasks with `concurrent`** gets 11 to 49% less done than zio on one core. With `start`, which gives no result, as with zio and Go, it is between 13% less and 33% more, and against Go
  on four cores between 40% less and 18% more.
- **10,000 tasks that sleep at once** get 28 to 42% less done than with Go and 51 to 59% less than with Tokio, since each has a stack of its own.
- **One task that sends to 1000 which compute** gets 5 to 12% less done than with Go on four cores.
- **Over the network with four cores** it is 2 to 7% less than with zio where the server sends to 8 connections, 1 to 13% less than with Go where it sends to one, and 6 to 8% less than with
  Tokio where 16 messages come at once.
- **Against a loop over epoll by hand** `Auto` takes 15 to 24% more with 5000 busy connections, both take 12 to 17% more where the server is not busy, and each connection takes some 13 KB
  where that loop needs nothing. Beside programs that compute, a log written to two followers takes 16 to 22% fewer entries. For this, and for C by hand over io_uring, see
  [above](#against-servers-written-by-hand).
- **One small read from memory** takes 0.3 to 0.6 µs more than `pread`, which is 30 to 42%, and a `direct` one that comes alone 3 to 5 µs more.
- One round differs from the next by 10 to 20%, so a few percent mean nothing.

## What every implementation guarantees

- Each operation ends exactly once. When a direct call has returned, or an event has given the buffer back, nobody
  touches that memory any more.
- The same errors, the same short reads (`recv`: at least one byte, 0 when the peer has finished; `read_at`: short only
  at the end of the file), the same results of cancel, close and time limits. `send` and `write_at` do all or fail, and what
  [several tasks send at once](#several-tasks-send-on-one-connection) never gets mixed up.
- A client that gives up before it is accepted is skipped.
- A connection, listener or file closes with the last one who has it; an operation of a batch and its event count, too.
- `close` never waits. The handle is over at once, calls under way on it end with `Closed`, and the descriptor is closed
  by the last one that uses it. File reads and writes under way finish. `close_file` may have to wait for the disk or a server
  ([more](#fibers)).
- Every handle carries a generation: one that is over answers `Closed` or `StaleBuffer`, and never reaches something
  newer.

## What differs

| | `Uring` | `Epoll` | `Kqueue` | `Iocp` | `Threads` | `Single` |
| --- | --- | --- | --- | --- | --- | --- |
| `async` | side by side; at once when there is no room | same | same | same | same | always at once |
| `start`, `concurrent` | yes, up to `tasks` | same | same | same | same | always `NoConcurrency` |
| Network operations of a batch | go on together | go on together | go on together | go on together | a thread each; `NoConcurrency` when there is no room | go on together |
| Files in a batch hold up the rest | no | no | no | no | no | yes |
| Buffers set aside while a `recv_all` is under way | up to half of them, 256 at most; none with `ops=1`, nor before Linux 6.12 (since 0.15.6, 6.14 until then); you cannot take these with `buf` before the last `recv_all` has ended | none | none | none | none | none |
| Threads of its own | none (the kernel may have some) | a pool, once a batch reads files that are not in memory | a pool, once a batch uses files | a pool, once a batch uses files; none for reads with `direct=true`, but for writes and `sync` also then | one for each waiting operation | none |

For the rules on floating-point controls and other differences with [`Fibers`](#fibers), see above.

Order, speed and what overtakes what differ everywhere. A program that needs two things to go on at once has to say so
with `start`, `concurrent` or a batch.

On Linux `Fibers` is like `Uring` here, or like `Epoll` where the kernel or a container refuses io_uring. `info()` tells: then the
reason is `epoll, since io_uring_setup: Operation not permitted`. Where `Auto` took `Fibers` on Linux 6.1.7+ (with `/proc`) it uses io_uring as well
(with an empty `reason`); before Linux 6.1.7 or without `/proc` the reason is `epoll, since io_uring cannot hand its ring over`: its tasks wait with epoll,
and its batches are like those of `Uring`.
Tasks do the same with both, except:

- With epoll, while other tasks keep a thread busy, what comes from the network is seen up to 10 µs later.
- Before Linux 6.1.7, a task that keeps its thread holds up the others there until it waits when io_uring is used directly,
  whereas with epoll (and with io_uring from Linux 6.1.7 on) another thread takes over after some 40 ms ([above](#a-task-that-keeps-its-thread)).

`io.take` and `io.put` hear of a cancel at once where the `Channel` is this library's own. Where it is Pion's they hear of it up to
50 ms late, and a `put` that waits for room looks once a millisecond. That is so on iOS, on Linux with another processor than x86-64
or arm64, on Windows with another one than x86-64, and in a program that was linked without
[the flags of this package](#fibers), as `link.exe` links one for Windows.

System errors carry Linux's numbers on every system (`Os(104)`: reset by the peer), so a program compares them once. What
has no such number is 20000 plus the system's own.

On macOS and iOS, whichever implementation runs:

- The system has no way to read or write a file that tells when it is done, so a batch gives every file operation to a
  thread, also when the data is in memory. At most 32 of them go on at once, not counting those that take longer than 0.1 s (since 0.15.6).
- `sync` waits until the drive itself has written the data (`F_FULLFSYNC`), which takes much longer than `fsync`.
- `direct=true` reads and writes past the cache, but the system may still use what the cache already holds.
- A block device cannot be opened (`Invalid`).
- A listener keeps at most 128 clients waiting, unless the system was told otherwise (`kern.ipc.somaxconn`).
- One port has one listener: with [`share_port=true`](#an-io-for-each-thread) `listen` is `Unsupported` (since 0.15.5).
- What was sent and not read yet is kept in memory that all programs share, 64 to 512 MB by how much the Mac has. When many
  peers do not read and there is none left, a `send` waits until there is some, within its time limit. Give `send` or `try_send` at most 64 KiB
  at once if that may happen: of more macOS does not say how much went, so such a call may end with `Os(105)`, and then
  nothing can be sent on that connection any more. Close it. On a connection that was full before, that may happen from 2 KiB on.

On Windows, whichever implementation runs:

- A `send` has ended once the system took the data. Windows takes all that it is given, however much, while there is any room
  in the connection's buffer: of a direct `send` or `try_send` that is 128 KiB at a time, of a batch the whole. So a peer that does not
  read is noticed a little later than on Linux.
- After a connection broke, `send` may say `Os(104)` or `Os(103)` where Linux says `Os(32)`.
- Time limits end up to a clock tick late (about 16 ms, unless the program asked the system for a finer one), except those of a task of `Fibers`.
- `sync` needs a file opened for writing, else `Os(9)`.
- `rename` never replaces a directory, not even an empty one, and may be refused while somebody has the file open that it
  would replace: `Os(13)`. A path longer than 259 characters needs Windows' own setting for long paths.
- One port has one listener: a second one is refused, never let in beside the first, and [`share_port=true`](#an-io-for-each-thread)
  is `Unsupported` (since 0.15.5). It opens files so that others may
  read, write, rename and delete them meanwhile, as on Linux.

**The library does not guess about deadlocks.** Two tasks that wait for each other wait for ever, unless you set a time
limit: an `Io` cannot know whether another thread will still wake one of them. `Stuck` has one meaning only: a task
called `shutdown` on the `Io` it runs in.

## Which one runs

On Linux and macOS, `Auto` takes [`Fibers`](#fibers) by default where the program can have them (on Linux 6.1.7+ with `/proc`,
its tasks start with io_uring and switch once to epoll on their first [thread takeover](#a-task-that-keeps-its-thread) or bound
handoff so later handoffs stay O(1); before 6.1.7, without `/proc`, or where io_uring is refused, its tasks wait with epoll while
its batches keep io_uring where it works; on macOS both go by a kqueue). Where `Fibers` or takeover is unavailable
(or with `PION_AIO_TASKS=threads`), `Auto` falls back to one thread per task: on Linux it tries io_uring with a real operation
and takes epoll where the kernel or a container refuses it (many containers do: the seccomp rules of Docker and others leave
io_uring out), and on macOS it takes `Kqueue`. On Windows `Auto` takes `Iocp` ([why not `Fibers`](#fibers-on-windows)), and on iOS `Kqueue`. `io.info()` tells which
one runs and why, and `why_not()` of a backend why it cannot be opened. Asking for `Uring` or `Fibers` by name fails instead
of quietly taking another. Explicit `Fibers` on Linux uses io_uring where it works and epoll where it is refused (since 0.13.1).

For batches `Auto` prefers io_uring on Linux, whether its tasks are `Fibers` or threads, because many `direct` reads at once cost a
fraction of what they cost with epoll and threads, and because it serves standing receives for the least processor time.

### `PION_AIO_TASKS`

Whoever runs a program can override what its tasks are to be, with this environment variable (since 0.14.0). It is there to
turn [`Fibers`](#fibers) off at once when something goes wrong, or to opt into them on Windows ([what that brings](#fibers-on-windows)), without a change to the program:

```sh
PION_AIO_TASKS=threads ./server
```

| `PION_AIO_TASKS` | What `Auto` takes | How `io.info().reason` begins |
| --- | --- | --- |
| unset or empty | `Fibers` on Linux and macOS where available (else threads, silently); `Iocp` on Windows, `Kqueue` on iOS | empty on Linux 6.1.7+ with `/proc` (`epoll, since ...` when falling back to epoll), empty on macOS/Windows/iOS, or why `Fibers` fell back |
| `fibers` | `Fibers`. By default it uses all available cores. Pass `cores=1` for one core | `PION_AIO_TASKS=fibers` |
| `fibers`, and this program cannot have them | threads (`Uring`/`Epoll`/`Kqueue`/`Iocp`) | `PION_AIO_TASKS=fibers, but`, then why |
| `threads` | threads (`Uring`/`Epoll`/`Kqueue`/`Iocp`) | `PION_AIO_TASKS=threads` |
| anything else | threads (`Uring`/`Epoll`/`Kqueue`/`Iocp`) | `PION_AIO_TASKS is "fibres", neither` and so on |

- Only `Auto` looks at it, each time that a program opens an `Io`. One that names its backend gets that.
- It says what a task is and nothing else: whether io_uring or epoll serves the network when falling back to threads is found out as ever.
- `Auto` takes `Fibers` only where another thread can go on with the others when one task
  [keeps its thread](#a-task-that-keeps-its-thread). On Linux that needs the call `membarrier`, of Linux 4.14, which a container may refuse.
  On Linux and Windows it needs a processor that runs the program itself: a container for amd64 on an arm64 machine has an emulator for that (QEMU, Rosetta),
  and so has Windows on Arm for a program for x86-64. On Linux 6.1.7+ with `/proc`, a thread's tasks begin with io_uring and switch
  once to epoll on its first takeover or bound handoff so later handoffs move one descriptor rather than every waiting task.
- `open` never fails for it. When `PION_AIO_TASKS` is unset or empty and `Fibers` falls back on Linux or macOS, `io.info().reason` records why without writing to stderr. In the third and the last row one line on stderr tells what runs instead, once in a process:

```text
aio: PION_AIO_TASKS is "fibres", neither `fibers` nor `threads`. So `Auto` took `Uring`, where each task has a thread
```

### What was measured

The echo server of [the tables above](#what-was-measured-of-fibers), on the same machines and at the same time, as a `Batch` in four ways. Processor time for one answer to 64 bytes,
against the loop over epoll by hand in C. One thread serves, and clients who ask again at once keep its processor busy; in the last two rows all together send 40,000 messages a second:

| Connections | Linux | `recv`, `Uring` | `recv`, `Epoll` | `recv_all`, `Uring` | `recv_all`, `Epoll` |
| --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | the same | the same | the same | the same |
| 100 | 6.8 | 6% less | the same | the same | the same |
| 1000 | 7.0 | the same | the same | the same | the same |
| 1000 | 6.8 | the same | the same | the same | the same |
| 5000 | 7.0 | the same | 3% less | 13% less | 5% less |
| 5000 | 6.8 | the same | the same | 9% less | the same |
| 5000, not busy all the time | 7.0 | **15% more** | 8% more | 7% more | 9% more |
| 5000, not busy all the time | 6.8 | 6% more | **12% more** | 8% more | **10% more** |

While the clients keep the processor busy, a `Batch` with `recv` takes as much as the loop by hand or a little less. With 1000 connections or more `recv_all` with `Uring` takes 10 to 14% less
than `recv`, with 100 it takes 10 to 13% more. Where the server is not busy all the time a `Batch` takes 6 to 15% more than the loop by hand, whichever way it receives.

Between 6.8 and 7.0 the kernel changed how much io_uring reads at once (6.14 or so); the library works differently on each side of that.

From 6.12 on the kernel puts what `recv_all` gets into the buffers itself (since 0.15.6, from 6.14 on until then), which saves a system
call for each message. Three machines of GitHub's with 6.12, one core for the server, answers a second:

| Connections | `recv_all` against before | against `recv` |
| --- | --- | --- |
| 10 | 2 to 15% more | 2 to 10% more |
| 100 | 3 to 15% more | from 1% less to 13% more |
| 1000 | 1 to 2% more | 4 to 6% more |
| 5000 | the same | from 5% less to 8% more |

With thousands of connections the library still reads most of them itself there, each in its turn.

Have several `accept` under way, 64 for instance. With a single one each new client waits until the one before was taken and the next `accept` was asked for.

On macOS only tasks that talk to each other were measured, in C: with `Fibers` on one core a value goes from one task to another and back in 0.13 to 0.16 µs,
and a task that does nothing takes 0.05 to 0.06 µs with its start (an M4 with macOS 27.2, and GitHub's virtual M1 with macOS 15). On Windows nothing was measured but what [stands above](#fibers-on-windows). What was checked there is that it works: the test suite
runs on GitHub's Windows Server 2025 and macOS 15 machines, for every change, the C part and a program in Pion on every
implementation, and ran on a Mac with macOS 27.3. `Fibers` runs in the same tests, on macOS on
arm64, on Windows on x86-64 with MinGW. A part of them also runs
there in a program that clang compiles for MSVC.

For a Mac with an Intel processor and for iOS each change is only compiled. The tests were run there by hand, in December 2026. On an Intel
Mac with macOS 15 all of the C part passed, and once more with AddressSanitizer and with ThreadSanitizer, and so did three programs in
Pion (`e2e/threads`, `e2e/fibers`, and `e2e/mix` for some minutes). In the simulator of iOS 27 the C part passed, and once more with
AddressSanitizer. On an iOS device nothing ever ran.

A program for an Intel Mac needs [Pion 0.4.6](https://github.com/AFK-surf/pion/releases/tag/v0.4.6) or later, with this library or without.
In one that an older Pion built, a `match` with many arms can go to a wrong one, or end the program with a crash
([pion#1970](https://github.com/AFK-surf/pion/pull/1970)).

## Limits

What only `Fibers` has is [above](#fibers).

- `ops` is 1 to 32000 a batch, `tasks` 1 to 1048574 an `Io`. This sets a limit. It reserves no handles or stacks.
- A process has 1,048,575 handles at most, for everything together: connections, listeners, files, UDP sockets, tasks, batches and
  `Io`s. Each further 65,536 at one time take about 3 MB, and up to 2 MB in each batch that uses them; the memory is not
  given back.
  A connection with a task of its own takes two. With none left, everything that opens something answers `Os(23)`
  (`busy()`), and new clients wait in the listener's queue instead of being taken and dropped; only those of an `accept`
  that was under way in a batch by then are lost.
- Direct calls for connections, listeners and UDP sockets take `timeout_ms`, which does not count while a name is looked up (see below). Those for files do not, and once they run they go to
  their end. A single operation of a batch has no limit of time either: use `timer` and `cancel`.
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
- When the system has no memory left, the calls of this library say so with an error that is `busy()`. A `Channel`, a `Mutex` and a
  `#thread_local` value of a task have no way to: where the memory that one of these needs is missing (a few bytes; 8 for each place where a `Channel` grows), the program ends with
  `out of memory`, as it does in Pion's own runtime. So does on Windows the first call of this library on a thread, where the program's DLLs took all 64
  of the thread-local words (`TlsAlloc`) that each thread has from the beginning, and there is no memory for more.
- With `direct=true` (past the page cache), positions and lengths have to be multiples of 512 bytes (4096 on some disks), else
  `Invalid`. A `Bytes` of your own may lie anywhere: what a direct call reads or writes is copied, in pieces of up to 1 MiB. The buffers
  of a batch always lie right, from 512 bytes up (whatever `buf_size` is).
- A task that waits holds one `eventfd` (none with `Fibers`; on macOS a kqueue, on Windows an event), so count two descriptors for each connection that has a task. On macOS and in gVisor a listener has a second descriptor too.
- With io_uring a thread keeps the ring of a `Batch` that was closed for its next one, and with `Fibers` that of a group: two
  descriptors each. They go when nobody took them for a second or two (at most 256 in a second), when the thread ends, with the last
  `Io`, and at once when this library gets no descriptor or no memory for something else. At most 64 stay, more only while hundreds
  are closed within a second.
- When io_uring itself fails under a batch, `wait` gives what had finished, then that error every time: close the batch
  and open another. It is none of those that `busy()` names, so do not wait for it to pass. `close` takes back all that was
  still under way. A connection on which something came or went that no event told of is closed with it, as is whatever the
  kernel does not give back: everyone who uses that gets `Closed` from then on, so nothing is ever missing without a word.
  Connect again then. Nobody can say whether the other side has what you sent last, so send it again only if it may come
  twice. On all other connections nothing came or went unheard. A write of a file that no event told of may be done or not:
  write the same at the same place again.
- In the child of a `fork` (Linux and macOS) only the task that called it goes on, as only the calling thread does. It can wait, start
  others and leave its groups, and when it is over the child ends with exit code 0. None of the other tasks is there, whichever
  thread ran them: a `Mutex` that one of them had stays locked, and to wait for the `Future` of one ends the child with a message. A
  `Channel` from before has what lay in it (since 0.15.5), a copy of the child's own, and nobody waits there; but one that another thread was
  just using at the `fork` is empty. A function in `io.blocking` that forks comes back into its task there only where each task has a thread of its own;
  with `Fibers`, and `Auto` that took them, that ends the child with a message, too. A `Batch` from before gives `Os(9)`, for what lay in its
  buffers as well (since 0.15.7). So let the child open what else it works with by itself, or `exec` a program. Connections, listeners and
  files from before it can use and close, which ends nothing for the parent. `shutdown_send` holds for both.

## Changed behaviour

What a program written for an older version may notice, and what to do about it.

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.15.13 | On Linux 6.1.7+ (with `/proc`), `Auto` used epoll for `Fibers` tasks (`epoll, since io_uring cannot hand its ring over`) while `Batch` used io_uring | `Auto` now begins `Fibers` tasks on io_uring on Linux 6.1.7+ with `/proc` (probing `DEFER_TASKRUN` and `fdinfo` `PollList:`), keeping the epoll fallback on older kernels, without `/proc`, where io_uring is refused, to the program or later to one of its threads, or once the shared 256/s ring-open budget (shared with probes and other internal ring opens) is exhausted, so fallback may occur before 256 hired-thread rings have opened; on a thread's first takeover or bound wait (`Mutex`, open `Batch`, or `aio::on_one_thread`), that thread switches once to epoll so later takeovers and bound handoffs move one descriptor in O(1) instead of draining waiting io_uring operations each time. With explicit `Fibers` on multiple cores, a thread also permanently leaves io_uring for epoll after its first stall takeover. While on io_uring, sends go through the ring as with explicit `Fibers` rather than epoll's immediate-send path. Against epoll on Linux 6.12 x86_64 bare metal (2 cores), keep-alive HTTP (512 connections) gains +21.5% throughput (p99 −25.4%, CPU −15.6%) and 4,096-connection async delay HTTP gains +9.2% (p99 +21.6%, CPU −9.8%), while short-lived HTTP (10 requests/connection) is about the same (−3.5%, p99 +18.5%, CPU −5.7%). For busy TCP echo, how much depends on what a system call costs: in a virtual machine where one takes 1.3 µs, 256 to 5,000 busy connections are answered 49% to 150% faster; on bare metal (0.28 to 0.36 µs) 256 to 512 are 9% to 17% faster on one core, 1,000 about the same, and 5,000 on one core 16% to 24% slower (−3% to −8% on two cores). On Linux 6.12, 5,000 or more connections that are all busy at once, and many tasks that each ask over a few shared connections, can be slower than with epoll (up to 17% on shared connections and 16% to 24% on 5,000 single-core echo; not seen on 6.18), and all-core inter-task channel benchmarks (`100 pairs` −6% to −5%, `fan_in` −17% to −6%, `fan_out` −14% to −9%) are slower on io_uring than epoll | Nothing for most programs; note that while a thread stays on io_uring, its first takeover or bound switch to epoll needs 1 free file descriptor (if the process hits `EMFILE`, other tasks wait until the held task finishes or a descriptor frees up, as with explicit `Fibers` on io_uring) |
| 0.15.13 | With `Backend::Fibers` by name and several cores: a task that kept its thread (it had a `Mutex` or a `Batch`, or was in `aio::on_one_thread`), so that another thread went on with the others there, and that then opened a `group`. What it started in it began only when another thread had nothing to do. Where each of these had a task that went round, as with `io.sleep(0)`, it never began, and the program stood still at full speed | It begins at that thread as well, or at whichever comes to it first | Nothing |
| 0.15.13 | Only explicit `Fibers` with `cores=1` grouped busy tasks into crews of 64 (for 1 to 4 ms), while multi-core `Fibers` and `Auto` always ran in one line | Both single-core and multi-core `Fibers` (including `Auto` where it uses `Fibers`) now support crews of 64 with concurrent-crew time scaling (`crews_clock`), rule-2 crew stay (`n <= 1000` uses 38 ms × 64 / n, else 240 ms × 64 / n, clamped to 1–12 ms and shortened further for older waiters, plus temporarily disabling `TCP_QUICKACK` (`0`) on Linux after waits past 38 ms to favor piggybacking subsequent ACKs on replies), and per-thread self-tuning (`worth`, comparing full-lap thread CPU per completed `QUESTION` receive in one line vs settled crews, requiring at least 4% more questions per CPU second / ~3.85% lower CPU time per receive, invalidating samples on sleep, with a 1.25× depth-mismatch retry guard, exponential backoff from 8 s up to 32×, and early >1.5× growth re-probe when in one line). Threads where grouping beats the CPU threshold gain on high-connection workloads while threads where one line is as fast stay in one line | Nothing; when grouping activates on thousands of busy connections, median latency drops while the slowest 1% can wait up to ~0.3 s (e.g., ~224 ms p99 at 5000/1c alongside +140% throughput) as with single-core groups before |
| 0.15.12 | With `Auto` on Linux and macOS, with `Fibers` on macOS and Windows, and where a container forbids io_uring: a task let all others of its thread go first before each `send`, also when it had just let them go first for the question that it answers. So a request took two rounds of all that had something to do. And on Linux a new task let them go first once more before its first `recv`, though it had stood in line to begin. With io_uring only a `send` with `timeout_ms=0` waited like that, and each one at a socket that the child of a `fork` shares with its parent | An answer goes at once: the first `send` of a task in the same turn in which its `recv` brought something, on a connection that no other task has used. On Linux so does the first `recv` of a new task. On one core of a Ryzen an echo server answers 24 to 31 % more requests a second with 5000 busy connections, 20 % more with 1000 and 10 % more with 256, and on two cores 14 to 16 % more with 1000 to 5000. On GitHub's shared machines with x86 processors it was 64 % with 5000 on one core, 13 % on two and 4 to 9 % with 1000 and 3000, but 4 % less with 256 on one core. On those with Neoverse it was 53, 22, 7 to 20 and 15 % more. All else lets the others go first as before, so that one call to the system takes along what many tasks have for one connection: each further `send` of a turn, each on a connection that a second task has used, and each of a task that has waited for something else since its `recv`. In return a round of all that have something to do takes longer, since the answers are in it too now. So a task that needs one turn only, as behind a `sleep`, may get it up to twice as late beside many busy connections: on one core a `sleep` of 1 ms ended 1.5 ms late instead of 0.8 beside 256 of them, and 18 instead of 9 beside 3000. And with several cores and few connections, each with many requests under way, 1 to 7 % fewer may be answered, since the connections are shared out less evenly | Nothing |
| 0.15.12 | On macOS, where one task received on a connection by a `Batch` while another thread received on the same one, the `Batch` could wait for good, although bytes or the end had come. For as long as one thread is inside of such a call, macOS told the others that nothing was there | It gets what is there | Nothing |
| 0.15.12 | On Windows, where several tasks received on one connection at the same moment, some bytes could come twice and others not at all, and nothing said so. It was so with `Auto`, with `Fibers` on several cores and with a `Batch`, wherever a `recv` took only a part of what had been sent together. Windows itself does that to threads that receive at one connection at the same moment | Each byte comes once, to one of them | Nothing. Whoever put a lock of their own around `recv` for this does not need it any more |
| 0.15.12 | On Linux with io_uring: when io_uring itself broke under a `Batch` while a `connect` was under way, the kernel could go on with it for a while after `b.close()`. If that took more than a second, it asked the other side once more, and by then somebody else could be at that port. They got a client that hung up at once | `b.close()` ends that `connect` as well | Nothing |
| 0.15.12 | Of several threads without tasks that waited for values of one `Channel` (those of `Backend::Threads` and of `Auto` on Windows, and your own), one was woken at a time, and only once it ran did it wake the next. So of a burst of values most waited for one wake after the other | Where these threads have some 10 µs or more to do with each value, every value wakes one at once. With a free processor for each of them the middle value of a burst is begun 67 to 92% sooner on Linux; on a Mac that had other work as well it was 8 to 75%. Each `send` that wakes one takes 2 to 4 µs longer, and where fewer processors than threads are free the whole burst may take longer, by up to some 40% | Nothing |
| 0.15.11 | On Linux with io_uring: when io_uring itself failed under a `Batch` (the kernel had no memory for a moment, for instance) while a `recv` was under way, `b.close()` left that `recv` to the kernel. It could take what came next on the connection, for nobody, so the next batch missed that part without a word. Each such batch also left three descriptors open. And the error could be `Os(11)`, for which `busy()` says to try again, though that batch never works again | `close` takes back what is under way first. A connection on which something came or went that no event told of is closed with the batch, as is whatever the kernel does not give back. All others go on, and nothing is missing there. The error is none that `busy()` names | Where you get `Closed` after such a failure, connect again. Whether the other side has what you sent last, only your protocol can tell |
| 0.15.11 | On Linux with io_uring, while the kernel had no memory for a moment: in a task of `Fibers`, and now and then of `Auto`, `b.close()` and a `b.wait()` without a limit of time could sleep until something else came for that `Batch`, or for good, though what they waited for was there. So they did when the kernel lost an answer for want of memory, before Linux 5.19 in a thread as well. With `Fibers` the program could end with `aio: io_uring failed`. And a thread that waited kept a core busy | Whoever waits asks the kernel again after a millisecond, and the tasks go on. When an answer is lost, `b.wait()` gives `Os(53)` behind all that is there, and `b.close()` waits a second at most for the rest. `Io::open` with `Uring` tries for a second before it gives `Os(12)` | Nothing |
| 0.15.11 | `b.wait()` on a `Batch` with nothing under way gave an empty answer after `io.shutdown()`, as if that `Io` were still open. With something under way, or after `b.waker()`, it gave `Closed` | It always gives `Closed` then, behind what this `Batch` had already got from the system | Nothing, unless you took the empty answer for the end: that is `Closed` now |
| 0.15.10 | When there was no room to watch a `Batch` for the task that waits for it (memory, or the user's `max_user_watches`), `b.wait()` failed: with `Fibers` where there is no io_uring, and with `Auto` when the system had no other thread just then, or while the task had a group of another `Io` open. A batch that uses io_uring went on to fail, also when there was room again. With any other one, `b.close()` with a file operation under way left the batch, its buffers, the file and the `Io` open for good, without a word | The task looks at its batch each millisecond until there is room, so `wait` brings what comes, and `close` goes on until the file is done with. Only when the batch itself has no room for what tells it of a cancel does `wait` still say so: nothing is lost then, and the program can wait again | Nothing |
| 0.15.10 | With `Fibers` by name, io_uring and more than one core, a task that received first waited to be told that something was there, also where it was there already. Before Linux 6.14, with more than 64 messages at once, each of them took a system call more for that | It takes at once what is there, as with one core. Only on a socket that a child process has as well, from a `fork`, it waits as before. On two cores with Linux 6.12 a server answers 13 to 20% more requests a second on 512 to 4,096 HTTP connections that stay open; with 512 each request takes 16% less processor time, and the slowest 1% come 26% sooner. Where clients connect anew all the time, it is as fast as before and takes 10% more memory. Where one answer takes more than 40 ms because so much is to be done (16,384 busy connections, or 4,096 with 20 µs of work for each request), it answers up to 10% fewer, and half of the answers take up to 22% longer | Nothing |
| 0.15.10 | With `Auto` on Linux and macOS, and with `Fibers` on several cores: two tasks that hand on a `Mutex` and compute for 10 ms each time that they have it went first again and again, while others could go on. Of 2,400 others that compute for 5 µs at a time the last one waited for up to 2.7 s on 1 core, and for up to 1 s on 2 or 4. And where hundreds wait for values of one `Channel` and compute for less than 0.3 ms with each, with `Fibers` on 1 core as well, those that had just had one took the next one too: the last one waited for up to 1.6 s | All others have a turn first. A value goes to whoever waits next, who is woken for it at once and goes on when its turn comes. In the programs that were measured nobody waits for more than 0.3 s any more with `Auto`, as long as the thread can serve all of them once in 0.15 s (0.29 s at most, on 1, 2 and 4 cores). The two have the `Mutex` up to 26% less often for that, and the others have more turns | Nothing |
| 0.15.9 | Any `len` below 0 meant all the rest of the buffer. So where a program computed a wrong one, `send`, `write_at` and the others sent or wrote what an earlier use had left in the buffer behind its data | Only -1 does, which is also what you get without `len`. Any other one below 0 is `Invalid` | If you pass another negative `len` to mean all the rest: leave it out |
| 0.15.9 | Where no group could be opened, since the `Io` was shut down or no memory or descriptor was left, the body of `io.group` got a `g` all the same. Inside a group of another `Io` that was the outer group: a task that the body started with the other `Io` and this `g` was still running when the inner `io.group` returned, and `cancel_group(g)` canceled all tasks of the outer one | `g` is `None` then. `async` runs `f` at once, `start` and `concurrent` answer `Closed` or `NoConcurrency`, and `cancel_group` cancels nothing | If you try again while `busy()` says so: with a `g` that is `None` that never helps, so open the group again. If you passed `None` to `cancel_group` and meant the group around you: pass its `g` |
| 0.15.9 | Where the system had no memory for what `Io::open` keeps of its threads, `Auto` on Linux and macOS opened all the same, and the first task ended the program with a crash. `Fibers` with several cores ran all its tasks on one and did not say so | `Io::open` answers `Os(12)` (`busy()`) | Nothing |
| 0.15.9 | On Linux with io_uring (each `Batch`, and tasks where a program names `Fibers`): if another thread was just opening or closing an `Io`, a `Batch` or a `group` at the moment of a `fork`, or was just coming back from a task that had held up others, the child kept one or several of its parent's rings open until it ended or started another program. Each of them is a descriptor, and some 200 KB of the kernel's memory | The child has closed them before `fork` returns there | Nothing |
| 0.15.8 | With `Fibers` by name on one core: two or more tasks hand on a `Mutex` and compute for 0.3 ms or more each time that they have it, beside a hundred or more that compute for some microseconds at a time and are ready again at once. No more than 32 of these had a turn before the two went first again. So 300 others waited for 0.35 s and 900 for 0.7 s where the two compute for 5 ms each time, and for 0.7 and 1 s where they do for 20 ms, though a turn of everybody takes no more than 0.04 s | More of them have a turn before the two go first again, up to all of them. In these four cases nobody waits for more than 0.17 s, and each of the others has 7 to 30 times as many turns. The two have up to 15 % fewer, and where one of the others computes for 25 ms or more at a time only a quarter to a half of what they had. Beside 600 others or more somebody may still wait for 0.4 to 0.7 s, above all where the two compute for less than 3 ms each time | Nothing |
| 0.15.8 | With `Auto` on Linux and macOS, and with `Fibers` on several cores: where one thread had too much to do and others had nothing, some of its tasks went to these after 40 to 65 ms at the earliest. In a server that passes on messages, with a task for each receiver that sends what others put into its `Channel`, most of these tasks came together at one thread again and again, and the other threads slept for half of the time | Some go after 2 to 5 ms, or after six turns of each task where that takes longer, if four or more wait for their turn at that thread and one of them has more to do than its turn allows. Where all of them wait for something behind each turn it is as before. Such a server with 200 receivers and 14 processors passes on 33 to 39 % more messages a second, and its middle message takes as long as before. With io_uring, which `Fibers` takes where the system allows it, it passes on 28 % more with 14 processors, 24 % more with 10 and 12 % more with 8. There the middle message takes longer: 9 % with 14, 33 % with 10 and 27 % with 8. The slowest 1 % come 6 % sooner with 14, and 6 to 7 % later with the other two | Nothing |
| 0.15.8 | With `Fibers` by name on one core, where tasks compute for 0.3 ms or more at a time: whoever put a value back into a `Channel` took it out again at once, though others waited for it. Of 24 tasks that wait for 5 values one had every turn for a whole second. Where each waits for an answer with such a value, as with a connection of a pool, and then computes for 10 ms, somebody waited for 0.8 s. And beside two that compute for 50 ms at a time the last of eight that wait for one `Channel` did so for 0.6 s, since each was only woken once the one before it had its turn. A task that had computed for long, and then waited for a `Mutex` that others take by turns, did not have it until these were through. Nor did one of a few that take a second `Mutex` by turns as well, or one beside tasks that also send each other values | The value goes to whoever waits next: all 24 have their turns, and nobody waits for more than some 0.3 s. The last of the eight goes on after 0.1 s, and the one that waits for the `Mutex` has it after 2 ms, or after 15 to 40 in the other two cases | Nothing |
| 0.15.8 | With `Fibers` by name on one core: two or more tasks hand on a `Mutex` and compute for 0.3 ms or more each time that they have it, beside others whose turns are short for a while and then take 0.3 ms or more, too. From then on whoever was next for that `Mutex` waited though nobody had it, and the longer the turns had been short the longer that was: 1 s behind one second of short turns, 4 s behind four and 12 s behind twelve | It waits for some 0.08 s, however long the turns had been short | Nothing |
| 0.15.8 | On Windows 11, and on Windows Server 2022 and later, with tasks at several threads: when a connection goes over from one thread to another just as something comes for it, the system may refuse for up to 0.2 ms to tell of it. If that thread had nothing else to do, the task that waited there went on only up to 5 s later, or failed with `TimedOut` if its limit was shorter, though its data were there. And after one refusal every wait for that connection asked AFD until it was closed, which is slower. No data were lost | The task goes on at once. That wait and the next one ask AFD, and then the connection tells of itself again | Nothing |
| 0.15.8 | On Windows: where one task or thread sent on a connection and another one called `shutdown_send` for it at the same moment, Windows gave up the whole connection now and then (some 4 of 1000 times in a program that did nothing else). From then on each call gave `Os(103)`, what the peer sent did not come any more, and the peer lost what it had not read yet | One of the two waits until the other one's call of the system is over, which takes some microseconds. The peer gets all that was sent, and then the end, and its answer still arrives | Nothing |
| 0.15.7 | With `Fibers` on Linux before 6.1, so with `Auto` as well: where files on a server (NFS, SMB, FUSE) were mounted after a `tmpfs` had been unmounted, and got its device number, `io.close_file` closed them on the thread of the task, and all other tasks of that thread waited for the server along with it. On any Linux the same held on a Btrfs that got such a number, for old files that `io.open_file` had emptied: there they waited for the disk | Another thread closes them, as with any other files on a server or a disk | Nothing |
| 0.15.7 | On Linux before 6.5 a read from a file opened with `direct=true` could say that all had come, and what was there before still lay in part of the buffer: when the program started another one (`fork`) while the read was under way, and wrote to something that lay on the same page. So it was with `read_at` of a task, and with a batch whose buffers are no multiple of 4096 bytes long | Nothing is lost ([more](#batch)). The child of a `fork` has none of a batch's buffers any more: there `copy_in` and `copy_out` give `Os(9)`, as the batch's operations did already. A batch asks for large pages before Linux 5.8, too | A child that read what lay in a buffer of its parent's batch has to be given it in another way: copy it into a `Bytes` before the `fork` |
| 0.15.7 | With `Fibers` on Linux, so with `Auto` as well: where many tasks opened files on a server (NFS, SMB, FUSE), one in 64 of these files held up the other tasks of its thread until it was open, and each one where files on this machine were opened in between | From the second one on each that does so is timed, and for a hundred times as long as it took other threads open all files ([more](#fibers)) | Nothing |
| 0.15.7 | With `Fibers` (so with `Auto` on Linux and macOS as well) and more than one core: the library looks at all locks every 20 ms. Where that came right between a task's unlock of a `Mutex` and the end of that call, which is likely only if what had been in it takes ms to go, the task that waited next stayed at the same thread. If the first one computed on, that was for up to 38 ms, or, where [no other thread goes on with the others](#a-task-that-keeps-its-thread), for as long as it computed, though other threads had nothing to do | Another thread goes on with it at once | Nothing |
| 0.15.7 | On Linux before 5.17 (Ubuntu 22.04 has 5.15) with io_uring, so with `Auto`, `Fibers` and `Uring`: a cancel in a `Batch` could get lost. That happened when a `sync`, a `write` or a `read` was just over and an `accept`, a `recv` or the like took its place, and rarely with a `recv`, a `send` or a `connect` that had been woken for nothing, on most of these kernels some 128 times. The operation went on waiting, and `close` of the batch waited for it, for ever if nothing came. A cancel or a time limit of a task could get lost in the same two ways, though hardly ever | Each cancel reaches the operation that it is for | Nothing |
| 0.15.7 | With `Auto` on Linux and macOS, and with `Fibers` on several cores: a task that woke many others in one turn, as one that sends to a hundred or a thousand receivers and never has to wait itself, called the thread of each of them, a system call for every value | If it computes for less than some 5 µs before each value, it calls each other thread once at most until it waits itself. All further ones lie where a thread with nothing to do takes several of them at once. With 12 cores (arm64, Linux 6.18) 20,000 values for 1000 receivers take 9 ms instead of 108, and 38 instead of 131 where the sender computes for 1 µs for each. 100 tasks that are woken at once for 10 µs each take 0.24 ms instead of 0.52 there, and as long as before with 4 cores or on macOS. A few receivers that do next to nothing with a value no longer keep a thread awake for each of them: that takes a sixth to a third less processor time, but a value may lie there for 30 to 100 µs, and two of them may be through up to a quarter later. Whoever receives with a time limit or with a `group` open looks on as before | Nothing |
| 0.15.6 | On Linux some waits went by the system's clock: where that was set back meanwhile, they took as much longer. One was `wait` with a `timeout_ms`, of a batch with `Fake` that has a `BatchWaker` and nothing in flight. The others are inside the library: how long it keeps a thread for the next call that needs one (10 s), and how soon a thread that waits for a `Mutex` looks at it again by itself | Nothing that waits here goes by that clock any more | Nothing |
| 0.15.6 | With `Fibers`, so with `Auto` on Linux and macOS as well: while 32 tasks waited for a file or a name on a server that did not answer, whatever else needed a thread for files waited along, also for a file on the same machine, until the server answered. So did the files of a batch with `Epoll`, `Kqueue` and `Iocp` | What takes such a thread for longer than 0.1 s does not count as one of the 32: another thread goes on with the rest, up to 512 in all. Beside 40 tasks that wait like that, a file on the same machine is opened after 0.1 to 0.2 s ([more](#fibers)) | Nothing. An `Io` of its own for such a server is still better, since behind hundreds of tasks that wait for it the others wait for a second or more. And beside exactly 31 of them a task that makes one file after the other is slower than before: 35,800 files in 2.5 s and not 63,400 |
| 0.15.6 | With `Uring` on Linux 6.12 and 6.13, `recv_all` set no buffers aside: `buf` gave each one that the program did not hold | As from 6.14 on, up to half of them, 256 at most, are set aside while a `recv_all` is under way, so `buf` says `Full` sooner. With up to 100 connections a server on one core gives 2 to 15% more answers ([more](#what-was-measured)) | Where a program holds more than half of the buffers at once, give the batch more `ops` |
| 0.15.6 | With `Uring` and `Fibers`, so with `Auto` on Linux as well: in the child of a `fork`, `recv_all` on a connection from before mixed up what came in, on Linux 6.14 to 6.17. The batch gave the same bytes again and again, others were lost, and then the child crashed | Each byte comes once and in order, as on every other kernel | Nothing |
| 0.15.5 | Where Linux gives large pages to every program (`/sys/kernel/mm/transparent_hugepage/enabled` says `always`), the first buffer that a `Batch` used took 2 MiB of memory, and so did each further 2 MiB of buffers of which one was used. Four processes that passed requests on to each other took 28 to 30 MiB. Before Linux 5.8 a `Batch` could lose data there: when the program started another one, or called `fork`, while a file opened with `direct=true` was read, such a read could say that all had come, and in its buffer was what lay there before. And where a program has to ask for large pages, as on Ubuntu, nobody did for such files, though most of the processor time of a large read goes into the single pages | Of the buffers only what was used takes memory: 14.5 MiB for those four. And from Linux 5.8 on a `Batch` with buffers of more than 4096 bytes asks for large pages with its first read or write of such a file. One read of 64 KiB takes 25 to 45 % less processor time, one of 1 MiB 73 to 77 %, and where the disk is no limit 1.8 times and 3 times as much was read. On an older Linux the buffers stay on small pages, and buffers of 4096 bytes, or of a multiple of that, lose nothing. Where every program had large pages, a large read takes more processor time there than before | Nothing |
| 0.15.5 | In the child of a `fork`, a `Channel` from before where somebody was waiting at that moment: what the child sent there went to that one, which is in the parent alone, and was lost. If it was a thread, as each task is with `Threads`, `Epoll`, `Uring` and `Kqueue`, the child wrote into memory that may have been somebody else's by then. And if a thread had just been woken there, or was just using it, the child could stand still for ever | The child has a copy of what lay in it, and nobody waits there: what it sends it can take out again, and its own tasks and threads use it like any other. Only one that another thread was just using is empty there | Nothing |
| 0.15.5 | Only one `Listener` could have a port. A program with an `Io` for each thread had to take all clients in one of them and hand them on | `Io::listen` takes `share_port=true`: on Linux several may then listen on one port, in one program or in several, and each client comes to one of them. `Unsupported` on other systems | Nothing. [What it is good for](#an-io-for-each-thread) |
| 0.15.4 | With `Fibers` (Linux, macOS), where a task called `wait` or `close` of a `Batch` whose own `Io` has `Threads`, or whoever has the group of such tasks open did so: no other task of that thread went on until something came for the batch, or its time was over. If one of them was to bring it, all of them stood still for ever | They go on meanwhile, as beside a `Batch` of any other kind of `Io` | Nothing |
| 0.15.4 | `Batch::wait` returned immediately with `[]` when nothing was in flight and had no way to wake from another thread | Added `BatchWaker` (`Batch::waker`, `BatchWaker::wake`). Calling `Batch::waker` makes `Batch::wait` sleep even with nothing in flight (honoring `timeout_ms`) until `BatchWaker::wake`, cancel, or close, and stop returning `Full` when every buffer is lent; multiple wakes coalesce into one `Ok([])` return (still polling the OS once non-blocking so socket events are not starved), and `wake` returns `Err(Closed)` after close or `Err(Os(9))` across `fork`. Batches that never call `Batch::waker` keep the existing behavior | Nothing |
| 0.15.4 | On Windows with `Iocp`, `Fibers` and `Auto`: as long as one of its file operations was over before each `wait`, a `Batch` gave only those and nothing from its sockets. With 8 `sync`s under way at a time, often none of 3,000 `wait`s told of a byte that had come | Each `wait` looks at the sockets as well | Nothing |
| 0.15.4 | On Linux with many cores: where thousands of tasks begin at once and wait, one thread at a time asks the system for the next 64 stacks, which takes 30 to 60 µs. Every other thread slept until these were there, even one that only gave a stack back | Only who finds no free stack waits for that. With `Auto` and 12 cores (arm64, Linux 6.18) 3000 tasks that sleep 1 ms each take 3 % less time and 8 % less processor time, and 10,000 that sleep 10 ms 3 and 12 % less. With 4 cores it is 1 % less time at most. In a program that was built for Linux on another system, tasks that wait take less memory: 4.6 KiB each instead of 8 where each had used 0.5 to 2 KiB of its stack | Nothing |
| 0.15.3 | A task that has a thread of its own (`Threads`, `Epoll`, `Uring`, `Kqueue`, `Iocp`), or with `Auto` one that keeps its thread for itself (it has a `Mutex` or a `Batch`, or is in `io.on_one_thread`): with a group of another `Io` open that has `Fibers`, it did not hear that it was canceled, or its own `Io` shut down, while it waited for something of its own. A sleep went on to its end, and a wait without a limit for ever | It ends at once | Nothing |
| 0.15.3 | With `Fibers`, a file that was opened only to read `io.close_file` closed at the task's own thread, and the other tasks there waited along where that takes long: one of 256 KiB or more that was deleted or replaced while it was open, since the system then gives back its room on the disk (Linux; 128 MiB on Btrfs took 13 to 23 ms), one served over 9P (Linux), and one on another machine (macOS) | A thread of the library closes it, and the other tasks go on | Nothing |
| 0.15.3 | In the child of a `fork`, with `Fibers`, so with `Auto` on Linux and macOS as well, the other tasks of the thread that called it were there, too, as copies of the parent's: what they had to do they did a second time. A task that had to wait in a group from before the `fork` ended the child with "a task would have to wait in the child of a `fork`", also the one that had called `fork`, or the child stood still for ever as that one was over. With every implementation but `Single`, to leave a group whose tasks had other threads, or `io.shutdown()`, took for ever there. And on macOS the child could write into memory that another thread of the parent had just given back | Only the task that called `fork` goes on, whatever the implementation, as only the calling thread does. It can wait, start others and leave its groups, and when it is over the child ends with exit code 0 ([more](#limits)) | Nothing if the child goes on by itself, or calls `exec` or `_exit`. If it counted on other tasks of its parent, start them there |
| 0.15.3 | No non-blocking send existed for callers that manage their own slow-writer queue | `Io::try_send` sends what fits without waiting, leaving a remainder on `Conn`, or consuming a cancel; if a canceled or timed-out `Io::send` left bytes on `Conn`, `Io::try_send` sends those first and counts only its own bytes. `Fake::conn` accepts `try_send_limit~` to cap bytes per `Io::try_send` | Nothing |
| 0.15.2 | With `Auto` on Linux and macOS, and with `Fibers` on several cores: where thousands of tasks had not begun, their thread gave them to the others one at a time, and whoever could go on again stood behind hundreds of new ones, each of which had a stack of its own by then | While more than 32 have not begun, up to 32 more go along with each that is given away, and of those that can go on at a thread at most a third are new ones. With `Auto`, 4 cores and Linux 7.0, 10,000 tasks that sleep 1 ms each take 11.7 ms instead of 15.8, and 1000 of them 3.8 instead of 4.2. With 16 cores (Linux 6.18) 10,000 take 10.0 ms instead of 21.4, but more of them are there at once, which takes a third to two thirds more memory (17 MiB instead of 12) | Nothing |
| 0.15.2 | With `Auto` on Linux and macOS, and with `Fibers` on several cores: a new task was given to the thread with the least to do, but the one that was woken for it was often another one, so two of them woke | The one that is woken is the one that gets it. A server that starts a task for each request, which then waits for 1 ms, takes 8 % less processor time with 10,000 requests a second (4 cores, Linux 6.18), and 4 % less with 50,000 | Nothing |
| 0.15.2 | On macOS with `Fibers`, and at times with `Auto`: a thread that had run tasks gave the memory of the stack for its signals back, but the system still knew of it. A later signal whose handler asks for such a stack (`io.print_tasks_on`, a crash reporter, another runtime) wrote over whatever had that memory by then | Behind its tasks a thread has its signals where it had them before. A group of `Fibers` with one task takes 2.1 µs instead of 1.7 there when a thread opens one after the other (Apple M5 Pro) | Nothing |
| 0.15.1 | With `Fibers`, `io.close_file` closed each file on the thread of the task that called it. For some files that takes the system long, and all other tasks of that thread waited along: a file that had something in it before `truncate=true` emptied it, which ext4, XFS and Btrfs write to the disk as it is closed (128 MiB for half a second on a machine of GitHub's), and on NFS, SMB and FUSE any file, since the server is asked | Where that is known, a thread of the library closes it, and the other tasks go on. On macOS and Windows nothing tells it before: so on macOS it is each file opened with `write=true` that has 256 KiB or more or lies on another machine, and on Windows each one opened with `write=true` ([more](#fibers)). The task that calls `close_file` still goes on only once it is closed. So a task that does nothing but write small files anew, one after the other, gets fewer done: 9 % on ext4, 18 % on Windows | Close a file that you wrote with `io.close_file(f)`. One that is closed because the last one lets go of it, is still closed by that one's own thread |
| 0.15.1 | With `Fibers`, so with `Auto` on Linux and macOS as well: in the child of a `fork`, if another thread of the parent woke a task while the system was making the child, as at the end of a `delete_file`, the child could stand still for ever or crash once it called something that lets other tasks go first (`io.check`) | There that task waits on, as if nobody had woken it, and in the parent it goes on | Nothing |
| 0.15.1 | With `Auto` on Linux and macOS, and with `Fibers` by name where a program has two cores or more: a task that computed for 0.3 to 0.6 ms each time that another one woke it could go in front of all others again and again. With one core of a Ryzen 7 7745HX each of a hundred others waited for 30 to 47 ms for its turn then, about a hundred times as long as that one computed. With several cores it took as many such tasks as there are cores | Within some 100 turns its thread knows that it takes long, and from then on it goes behind the others: each of them waits for 0.4 to 0.6 ms. One that computes for less each time goes in front each other turn as before (with 0.1 ms the hundred wait for 10 ms, with 0.2 for 20), and one that waits with `recv_timeout` or has a `Mutex` does so however long it computes. Where about as many tasks compute as stand in line, and only some of their turns take 0.3 ms or more, the others wait for up to four times as long as before: 16 ms instead of 4 beside 30 that compute for 0.1 ms and each sixth time for 0.35 | Nothing |
| 0.15.1 | With `Fibers`, a task opened each file by itself. While the disk was busy all others of its thread waited along, once for 2.4 s on one of our machines, and beside a task that opened one file after the other they had no turn at all. Btrfs and ext4 began to write a new file to the disk as it was closed, when it had been made with `truncate=true` | A thread of the library opens it, as it is with the other calls on a name, and the other tasks go on. Only on Linux, and only to read, a task still opens at once what the system has in memory ([more](#fibers)). It has a price where a task does nothing else: to open a file that is there with `write=true` takes 5 to 11 µs on Linux instead of 1 to 3.4, and 32 instead of 20 on a Mac with an M5 Pro, where to read it takes 33 instead of 12. And an `Io` opens no more than 32 files at a time that way, where each task that waited used to keep a thread of its own: from a server that takes 20 ms for each, 200 tasks on four cores open 1,800 files a second instead of 8,100. A new file stays in memory until the system writes it, with `truncate=true` as well | Nothing. A file that has to be on the disk needs `io.sync`, as before. Files on a server that may take long, or not answer at all, are better opened with an `Io` of their own |
| 0.15.1 | With `Auto` on Linux and macOS, and with `Fibers` on several cores: what was left of a task that was over went back to whoever starts the next ones one at a time, each through a lock, and whoever found such a lock taken went to sleep at once | It goes back 64 at a time, and a lock that is taken is tried for 1 µs first. With `Auto`, 4 cores and Linux 7.0, 10,000 empty tasks take 3.7 ms instead of 10.0, and 10,000 that sleep 1 ms each take 14.9 instead of 18.8. An `Io` keeps what is left of up to 1024 tasks for the next ones, some 0.5 MB, until its `shutdown` | Nothing |
| 0.15.1 | With `Auto` on Linux and macOS, and with `Fibers` by name: where many tasks go on one after the other, since each one wakes the next or all of them want the same `Mutex`, and each computes for 0.3 ms or more and is over then, the others hardly had a turn until all of these were through. Beside 200 such tasks of 2 ms each, on a Ryzen 7 7745HX, three others had no turn at all for 400 ms with one core. With two cores one of the three waited for up to 400 ms. By name and with one core they waited for some 70 ms, or 200 where all of these want one `Mutex` | The others have as much time as these tasks, as they had before beside tasks that go on afterwards: they wait for 4 to 9 ms. Where all of these want one `Mutex` they mostly wait for up to 40 ms by name (now and then up to 90 ms with two cores on an idle machine), and for up to 180 with `Auto` (now and then up to 199 ms); with several cores, or where other programs compute as well, now and then for 300 ms or more. So those 200 are all through later, after up to 900 ms instead of 360 to 430 | Nothing |
| 0.15.0 | With `PION_AIO_TASKS` unset, `Backend::Auto` gave each task a thread of its own on every system (`Uring`/`Epoll` on Linux, `Kqueue` on macOS and iOS, `Iocp` on Windows) and ignored `cores=1` for tasks | On Linux and macOS, `Auto` now takes `Fibers` by default where the program can have them (they wait with epoll on Linux and with a kqueue on macOS; a `Batch` goes by io_uring on Linux as before) and enforces `cores`, falling back silently to threads with `io.info().reason` recording why if unavailable. Windows stays on `Iocp` unless `PION_AIO_TASKS=fibers` is set. Across the 34-cell zio suite on Linux (Ryzen 7 7745HX, 16 shuffled layouts) against 0.14.3 `Auto`, split-core placement is 30 faster / 4 slower with +305.88% equal-weight geometric mean (tasks/channels +1595.98%, network +13.86%, 0 clear regressions; vs zio −1.80%), and shared-core placement is 25 faster / 9 slower with +223.31% geometric mean (tasks/channels +1136.42%, network −1.87%, 2 clear regressions, with `cores=1` now running on one core instead of all cores; vs zio −0.76%). Under heavy CPU contention (e.g. 8–32 busy compute tasks per core without yielding), a 1 ms sleeper waits longer than with one thread per task (0.16–0.19 s with 8 busy tasks on one core vs <32 ms with threads; where the others call `io.check()` after each 5 ms it still waits for a round of them, 41 ms on average against 0.5 ms; with 32 compute tasks per core doing 10 ms slices, cooperative queue waits can reach several hundred ms, e.g. 558–722 ms vs 7–35 ms with threads on four cores; and with 128 tasks on four cores doing 1–100 µs slices around `try_recv`, median longest wait is 213–216 ms vs 5–6 ms with threads); with a mostly-free `Mutex` beside long compute and an ordinary thread on four cores, average wait rises from 0.04–0.05 ms to 0.17–0.20 ms (longest wait unchanged) | Put what sleeps in a C library or computes for long into `io.blocking`. Before, each such task had a thread. Now no more of them go on at once than there are cores, and the others wait [20 to 40 ms](#a-task-that-keeps-its-thread) for another thread: a thousand that sleep for 5 ms each take 1.4 s with four cores, where they took 0.06 s. A task may go on at another thread after each wait, so where a C library keeps something for its thread from one call to the next, put both into `aio::on_one_thread`. `PION_AIO_TASKS=threads`, or `Uring`, `Epoll` or `Kqueue` by name in the program, keeps a thread for each task (useful as well for compute-heavy workloads) |
| 0.15.0 | Where `PION_AIO_TASKS=fibers` had `Auto` take `Fibers`: a task that had a `Mutex` and called `recv`, `send`, `accept`, `read_at`, `write_at`, `send_to` or `receive_from` had another thread go on with all other tasks of its own thread, each time, though most of these calls have nothing to wait for. So did one with an open `Batch`, or in `aio::on_one_thread`. On a Xeon 8581C that made such a call some 20 µs longer | The call tries first. The others go to another thread once it has to wait, or where they would wait too long for their turn. A `write_at` of up to 64 KiB that the disk holds up keeps them waiting, as without a lock. To read 100 bytes of a file that is in memory takes 0.7 µs instead of 22, and to send them on a TCP connection 2.4 instead of 32. `Fibers` that a program asks for by name never did that | Nothing |
| 0.15.0 | In the child of a `fork`, with `Fibers` on one core: when another thread of the parent had just woken a task, and the thread of that one had not looked yet, the child ended with "a task would have to wait in the child of a `fork`", though this one could go on | It goes on | Nothing |
| 0.15.0 | With `Fibers`, and where `PION_AIO_TASKS` had `Auto` take them: in the child of a `fork`, a task in a group from before it ended the child with a message once it had made some dozens of calls, though none of them had anything to wait for: `io.check`, to read or write a file that is in memory, `accept` with a limit of 0. Its first `sync`, its first change to a name (as `create_dir`) and its first read of what is not in memory did so at once | Only a task that has to wait there ends the child, as for a message, a time or `io.blocking`, and only once no other task there can go on. Whatever has to do with files and names works | Nothing |
| 0.15.0 | On Linux x86-64, in a library that `pionc` made (`--emit-cdylib`, `--emit-staticlib`) with GCC 16 or later, `ch.recv_timeout` could go wrong with `Fibers` when it was the first call of a task after [another thread went on with the others](#a-task-that-keeps-its-thread). It still used the data of the thread that the task had left: all tasks of its new thread stood still with it, or it went on in the place of another task, and the program hung or counted references wrongly. Programs, and libraries made with an older GCC or with clang, never did that | It waits as any other task does | Build such a library again |
| 0.15.0 | With `Fibers`: whoever let go of a `Mutex` and wanted it again at once mostly had it before the one that waited for it was there. So of 24 tasks that each had it for 1 ms again and again some did not get it once in 0.4 s, and beside an ordinary thread that did the same no task got it before that thread was through | Whoever waited longest is called next, tasks and ordinary threads in one line, and keeps its place until it has the lock. Only while that one is on its way may somebody else have it. On a Ryzen 7 7745HX and on an Apple M5 Pro each of those 24 tasks waits for some 30 ms at most, and all of them together have it as often as before. That costs something where tasks want a lock again and again for some µs only, beside others that compute for 10 ms at a time: one of them had it hundreds of times in a row, and without that all together have it 3 to 11 times less often. Where two cores want a lock for 1 µs each time, again and again, all together have it about a tenth less often on the M5 Pro, and nearly as often as before on the Ryzen, and the longest wait grows from 0.5 to 12 ms. With a lock that is mostly free, beside an ordinary thread that wants it too and tasks that compute for 5 ms at a time, a task waits for 0.8 instead of 0.2 ms on average. An ordinary thread that wants the same lock as many tasks has no more than its own share now | Nothing |
| 0.15.0 | With `Fibers`: `m.set(v)` and `m.unlock(v)` hung for good if a `Mutex` had held an object of a C library that waits, as Pion lets go of it, for whoever has the lock next, and that was a task in line for it. That task hung, too | The task is called up to 20 ms late, or up to a second late while no thread has a task to run, and both go on. With `Fibers` by name and `cores=1` two tasks still hang there: [no other thread goes on](#a-task-that-keeps-its-thread) with the one that is called | Nothing |
| 0.15.0 | Since 0.14.1 a program for Linux could not be built with musl (`--target x86_64-linux-musl`, `aarch64-linux-musl`), nor with glibc before 2.28: `statx` or `STATX_ATTR_NODUMP` was undeclared | It builds with both, with musl before 1.2.5 too | Nothing |
| 0.15.0 | With `Fibers`: a task that calls `io.take`, `io.put` or `io.lock` again and again and never has to wait there let the others go first only after 128 such calls, however long it computed between them. With 0.1 ms each that made 13 ms at a time, and of 24 tasks that all wanted one `Lock` on one core some did not get it once in 0.3 s | It lets the others go first after 1 ms, or after those 128 calls if that comes first. On an Apple M5 Pro and on a Ryzen 7 7745HX each of those 24 tasks has the `Lock` within 0.05 to 0.07 s. What a task computes between two calls is still never cut short | Nothing |
| 0.15.0 | On Linux arm64, a program that GCC built with AddressSanitizer or ThreadSanitizer went wrong with `Fibers` once a task computed for long and [another thread went on with the others](#a-task-that-keeps-its-thread): what it did next with a group counted for the group of another task. The program ended with a report of freed memory or of a leak, or crashed. Without these tools nothing was wrong | It goes on in its own group. ThreadSanitizer no longer reports a data race in `pool_comes` there either, which was none | Nothing |
| 0.14.3 | Where `PION_AIO_TASKS` had `Auto` take `Fibers`, and with `Fibers` on several cores, tasks that compute for some ms each time and wake each other went first so often that others that could go on waited for up to 1.3 s. So did the last of a hundred that were woken at once beside some that compute for as long | Everybody has a turn within 0.3 s, as long as the thread can serve all of them once in 0.15 s. With more to do nobody waits for more than about two such rounds. Beside many that compute, two that only talk to each other go there and back less often for that | Nothing |
| 0.14.3 | On Linux and Windows, where `PION_AIO_TASKS=fibers` had `Auto` take `Fibers` and the `Io` had one core, each use of a `Channel` took a lock, and a message took longer than with `Fibers` that a program asks for by name | Once tasks of that `Io` have tried 63 times to receive from a `Channel` since its first use (2,047 times on Windows), whether they got something or not, they need no lock for it. That is so as long as no other thread uses it, and not where one waits to send there at that moment. On a Xeon 6973P-C a thousand tasks send 100,000 messages to one in 2.3 ms instead of 9.1, and on a Xeon 8370C two tasks pass on 100,000 in 5.0 ms instead of 6.1. On an EPYC 7763, where a lock costs next to nothing, two tasks take as long as before. By name all of this is faster still, since these tasks may [go on at another thread](#a-task-that-keeps-its-thread). On macOS nothing changed | Nothing |
| 0.14.3 | With `Fibers`, where an object of a C library waits as Pion lets go of it, with what Pion itself waits with (`pion_sleep_ms`, `pion_chan_send`, `pion_chan_recv`, `pion_mutex_lock`, `pion_scope_end`), another task went on at that thread meanwhile. With one core that one could write over the object. With more the program ended with `rc on non-owning thread`, or most of such objects were never given back | It holds up its thread, as with `Threads`, and [another thread goes on with the other tasks](#a-task-that-keeps-its-thread). For an object that goes in the middle of a task that takes `pionc` 0.3.0 or later | Build with `pionc` 0.3.0 or later if you use such a library |
| 0.14.3 | Where a program asks for `Fibers` by name, with io_uring: a message could be lost when another thread went on with the tasks of one that was held up. That took a receive that the kernel did at a thread of its own (`iou-wrk`) just then, and yet another thread of the program that ended in the same moment. And once the program had such a thread of the kernel nobody took over any more, whichever thread was held up, for as long as the thread lived that it came for | No message is lost, and nobody takes over only while the kernel does a receive or send of the held thread itself that way ([details](#a-task-that-keeps-its-thread)). It takes Linux 6.1.7 to see that: with io_uring on 6.1.0 to 6.1.6 nobody takes over any more while others there wait for a connection | Nothing. On Linux 6.1.0 to 6.1.6 take a later 6.1 |
| 0.14.3 | Where a program asks for `Fibers` by name, with io_uring: when it had no descriptor left and a task kept its thread, the library tried every millisecond to have another thread go on with the others there. Each time the kernel made a ring for that in vain, up to 1,800 a second, and all of it took up to a tenth of a processor | It tries every 10 to 20 ms, asks for no ring without a descriptor, and takes a fiftieth of a processor for that. The line on stderr says that a descriptor may be what is lacking | Nothing |
| 0.14.3 | With `Fibers`: when a task had kept its thread for 5 s, or the system had no thread to go on with the others there, the line on stderr about it was written while no other thread could open a `group`, `fork` or come back from such a hold. With a stderr that nobody read any more, or into which the held task itself was writing, all of these waited, too | They go on. Only what waits for that line is still held up: nobody takes over tasks until it is through | Nothing |
| 0.14.3 | Where `PION_AIO_TASKS=fibers` had `Auto` take `Fibers`: a task that had a `Mutex` and called its `set`, as `m.with_lock(fn(v) { m.set(v + 1) })` does, had another thread go on with all other tasks of its own thread, once in each of its turns, though there was nothing to wait for. On a Xeon 8581C that took 19 to 26 µs | The task goes on at once and the others stay where they are: such a `with_lock` takes 0.1 to 0.2 µs. `Fibers` that a program asks for by name never did that. With one core this has a price, as those moves also let the others in: where tasks take one `Mutex` again and again and wait for nothing else, the longest wait is longer now. With 24 of them that each have it for 10 or 100 µs at a time it was 0.25 to 0.35 s in a run of 3 s and is 0.4 to 0.9 s (the middle of 4 to 6 runs each, two machines). With threads on one processor it is 0.3 to 0.4 s | Nothing. If such tasks are to take turns, use [`io.lock`](#waiting-for-other-tasks): with it the longest wait in such a run was 0.15 s |
| 0.14.2 | With `Fibers`, and where `PION_AIO_TASKS` had `Auto` take them, a thread asked the system only once in 32 turns whose time was over and what had come, however long these took, as long as it had something else to do. Beside two tasks that wake each other and compute for 10 to 19 ms each time, others went on late: by up to 1.8 s if they slept, and by up to 3.7 s if they waited for a message | Within some 40 ms the thread sees that turns take long, and then it asks at each of them. In the same case both go on at most about 0.3 s late, and 0.01 to 0.07 s on average | Nothing |
| 0.14.2 | With `Fibers`, and where `PION_AIO_TASKS` had `Auto` take them, a task that took one value after the other out of a `Channel` and computed for some µs with each kept its thread as long as there were any: another one there that slept for 1 ms went on 0.3 to 1 s late, or only once the first one was through. So did one that went round with `send`, `try_send` or `try_recv` | After some 40 ms the others go first with its next call. In the same cases they go on at most some 35 ms late, and a value takes as long as before | Nothing |
| 0.14.2 | Where `PION_AIO_TASKS` had `Auto` take `Fibers`, on more than one core: when a thread without tasks started ten thousand tasks that were over at once, one time in 15 that took 40 to 230 ms, and in the middle 10 (four CPUs of a Xeon 8581C) | It takes some 9 ms, and the slowest of 2,400 took 34 | Nothing |
| 0.14.2 | On Linux and Windows, with `Fibers` and `cores=1`, `recv_timeout(0)` of a task found nothing in a `Channel` with room for one or two although threads without tasks waited to send there, if these had been waiting since before the first task used it | It gets their values | Nothing |
| 0.14.2 | On Windows, where `PION_AIO_TASKS=fibers` had `Auto` take `Fibers` and the `Io` had one core, messages through a `Channel` and small tasks took as long as with `Fibers` that a program asks for by name | On an EPYC 9V45 a message from one task to another and back takes 109 ns instead of 69, and 105 instead of 79 with 64 such pairs: these tasks may [go on at another thread](#a-task-that-keeps-its-thread) now, so the `Channel` needs a lock. And to start 10,000 tasks that do nothing and wait for them takes whoever opened the `group` 4.4 ms instead of 0.7, since another thread runs them. On Linux and macOS both are so since 0.14.1 | Nothing. Where it counts, ask for them by name with one core: `Io::open(w, backend=aio::Backend::Fibers, cores=1)` is as fast as before, but there a task that keeps its thread holds up all others |
| 0.14.2 | On Windows with `Fibers`, a task that computed for long, or slept in a C library, held up all others of its thread, and for ever if it went round until one of them had done something. Where `PION_AIO_TASKS` had `Auto` take them, tasks ran at the thread that opened their `group` too | Another thread goes on with them after some 40 ms, as on Linux and macOS ([details](#a-task-that-keeps-its-thread)): for every task where `Auto` took `Fibers`, and where a program asks for them by name for those at the threads beside the one that opened the `group`. So a task that kept its thread for that long may be at another one behind its next call that waits or lets others go first, `io.check()` too. Where `Auto` took them, whoever opens a `group` runs none of its tasks | In a binding to a C library that keeps something for its thread between two calls, put both into `aio::on_one_thread`. What may take long still belongs into `io.blocking` |
| 0.14.2 | With `Fibers`, each file and each name that had to be waited for had a thread called for it, and so had those of a `Batch` where the system has no io_uring. On four cores of a Ryzen 7 7745HX 64 tasks made and deleted 98,000 files a second in `/dev/shm`, and got 240,000 answers for names in `/proc` | One thread is called for all that lie there, and looks on for a few µs before it sleeps again: 187,000 files and 900,000 names. On Windows 16 tasks that do nothing but ask, on four cores beside one that never waits, get a quarter fewer, and 64 that compute for 20 µs between two names 4 to 7% fewer | Nothing |
| 0.14.2 | On Windows a connect failed now and then with `Os(98)`, when the machine had given out some 16,000 TCP ports within two minutes | It is made once more with a new socket, which gets another port | Nothing |
| 0.14.2 | With `Fibers` on several cores, a few tasks that first waited for something and then computed for long had fewer threads than there are cores: eight of them had 3 to 8 on eight cores, and never got another one | Whenever a task could go on while all threads are busy, one more is started, up to `cores` of them. So far only a new task had one started | Nothing. A program may have more threads than before, but never more than `cores` allows |
| 0.14.1 | With `Fibers` that a program asks for by name, `spawn` of [`bench/zio`](bench/zio/README.md#what-each-cell-does), which starts 10,000 empty tasks, took 0.67 ms on one core of a Ryzen 7 8845HS and 1.62 ms on four | It takes 0.85 and 1.94 ms there, 26% and 19% longer, as the compiler orders the functions of that program. It is where they happen to lie: linked in 16 other orders it takes 0.75 ms in the middle (0.74 before) and 1.67 ms (1.74 before), and none of the 16 cells for tasks and channels takes over 3% longer. The cells for connections ran only once or twice there, beside other programs: 56% less to 45% more, which says nothing. On a Xeon 8581C eight of them ran 16 times by turns with 0.14.0, and no difference held up when measured again | Nothing |
| 0.14.1 | On Linux and macOS, where `PION_AIO_TASKS=fibers` had `Auto` take `Fibers` and the `Io` had one core, a message from one task to another through a `Channel` took as long as with `Fibers` that a program asks for by name | It takes 1.4 to 3.6 times as long: on a Xeon 8581C some 43 ns instead of 12 from one task to one other, and 75 instead of 40 with a thousand that send or take. Such tasks may [go on at another thread](#a-task-that-keeps-its-thread) now, so the `Channel` needs a lock. Between threads it is 100 ns to 2 µs there | Nothing. Where it counts, ask for them by name with one core: `Io::open(w, backend=aio::Backend::Fibers, cores=1)` is as fast as before, but there a task that keeps its thread holds up all others |
| 0.14.1 | With `PION_AIO_TASKS=fibers`, `Auto` took `Fibers` with io_uring on Linux, where the system allows it, and a `Batch` of that `Io` went through io_uring too | Both use epoll there, since with io_uring what already waits cannot go to another thread at once; `io.info().reason` says so. Over the network that is about as fast. Many `direct` reads at once in a `Batch` take 3 to 7 times the processor time, depending on the file system | Nothing. A program that wants io_uring asks for `Backend::Fibers` or `Backend::Uring` by name |
| 0.14.1 | With `Fibers` on several cores, short tasks that a thread had just started were left to it as long as it got on with its tasks, although one of these computed and only called `io.check()` now and then | Idle threads take them while a task of that thread has called `io.check()` and has not waited since. With io_uring and on macOS, each `io.check()` there also hands to the system at once what the other tasks of the thread have asked it for | Nothing |
| 0.14.1 | On Windows a `connect` that was canceled at the moment when its `Io` was shut down returned `Closed`, and no later call told of the cancel either | It returns `Canceled`, as on the other systems | Nothing |
| 0.14.1 | With `PION_AIO_TASKS=fibers`, `Auto` took `Fibers` under an emulator as well, as QEMU or Rosetta run a container for amd64 on an arm64 machine | `Auto` gives each task a thread there, since no other thread could go on with the tasks of one that is held up, and says so on stderr and in `io.info().reason` | Nothing. An image for arm64 has `Fibers`, and is faster |
| 0.14.1 | With `Fibers` on several cores, a thread on which two tasks mostly talked to each other passed its other tasks back and forth with another thread, up to 900 times a second. And one whose only task was always busy was given none of those that waited at another | How long tasks wait for their turn is measured right, so they move only where they have it sooner | Nothing |
| 0.14.1 | On Windows `Backend::Fibers` ran all tasks of a group on one core, whatever `cores=` said | As on the other systems, it uses all available cores by default and at most `cores=` of them. A task may go on at another thread after it waited. [What to know there](#fibers-on-windows) | Pass `cores=1` to stay on the thread that opened the group. In a binding to something that Windows keeps for a thread (a mutex of `CreateMutex`, COM, the messages of a window), put the calls that belong together into `aio::on_one_thread` |
| 0.14.1 | With `Fibers` and io_uring, what had to wait for a file or a name went through io_uring, any number at once: a read that is not in memory, a `direct` one, a large write, `sync`, `create_dir`, `rename`, `delete_file` and `delete_dir` | None of it does, so that another thread can go on with the tasks of one that is held up. A `direct` read or write goes by the kernel's older asynchronous I/O (`io_submit`), all else by threads of this library, at most 32 at once, as it was without io_uring. That takes more processor time: 1.4 to 2.4 times as much for a read that comes from the disk by way of the page cache, and up to 1.6 times for a `direct` one. One machine did up to 30% fewer such reads in a second. Up to a third fewer files are made and deleted in a second, and two thirds fewer by 64 tasks at once in `/dev/shm`. But 64 tasks on one core that write 256 KiB each get up to 6 times as much done | Nothing. Many reads at once cost the least in a `Batch`, which still goes through io_uring |
| 0.14.1 | In the child of a `fork`, closing a listener, a connection or a socket for datagrams from before it ended that for the parent as well, if something of the parent was waiting there at the moment of the `fork` (a call, a task or a `Batch`): its `accept` failed and no client came in any more, or the peer of a connection read its end. On macOS that was so for connections only | The child closes its own share and nothing else. Whoever waits there in the child gets `Closed`, the parent and the peers notice nothing | Nothing. The other way round it is as before: what the parent closes while somebody waits there ends for the child, too, so let the parent stop waiting first. `shutdown_send` still counts for both |
| 0.14.1 | With `Fibers` a task stayed at its thread while it had a `group` of its own open. Where `PION_AIO_TASKS` had `Auto` take them, tasks ran at the thread that opened their `group` too | On Linux (with epoll, or io_uring on Linux 6.1 and later) and on macOS one that kept its thread for some 40 ms may be at another one behind its next call that waits or lets others go first, `io.check()` too. Where `Auto` took `Fibers`, whoever opens a `group` runs none of its tasks | In a binding to a C library that keeps something for its thread between two calls, put both into `aio::on_one_thread`. All else stays as it is |
| 0.14.1 | With `Fibers`, a task that computed for long, or slept in a C library, held up all others of its thread, and for ever if it went round until one of them had done something | On Linux (with epoll, or with io_uring on Linux 6.1 and later) and on macOS another thread goes on with them after some 40 ms ([details](#a-task-that-keeps-its-thread)): for every task where `Auto` took `Fibers` (which uses epoll on Linux and kqueue on macOS), and where a program asks for them by name for those at the threads beside the one that opened the `group` | Nothing. What may take long still belongs into `io.blocking`; on Windows, and with io_uring before Linux 6.1, it is as before |
| 0.14.1 | With `Fibers` on several cores, and where `PION_AIO_TASKS` had `Auto` take them, two tasks that wake each other went on in front of all others for up to 64 turns once each of these began to take some milliseconds: at 10 ms each the others waited for up to 1.2 s | That is seen within some 40 ms, and from then on another one has its turn behind each of theirs. In the same case ten others wait for 0.1 to 0.2 s | Nothing |
| 0.14.1 | With `Fibers` on three or more cores, tasks that waited in line at one thread were at times not shared out for a second and longer, though others had room: one that used some 60 to 90 % of its time stood in the way | Such a thread is passed over, and the others get them within about a tenth of a second | Nothing |
| 0.14.1 | On Windows a batch heard of nothing while as many other threads as the machine has processors computed on behind a `wait` of their own, with batches of the same `Io` | It hears at once of what ended, as on the other systems | Nothing |
| 0.14.1 | With `Fibers` a task let all others of its thread go on before its `sleep` began, and stood in line behind them once more when it was over: beside a hundred others that compute for 60 µs at a time, 1 ms became 13.4 ms | It sleeps from the call on, and there 1 ms becomes 7.7 ms. Only the first time that a task waits the others still go first | Nothing. A loop that sleeps between two rounds goes round more often where its thread has much to do |
| 0.14.1 | Where `PION_AIO_TASKS` had `Auto` take `Fibers`, tasks that somebody started who is no task itself, as `main` in its `group`, could wait although a thread had nothing to do: one began each 5 ms, so a thousand of them took up to 5.6 s in a few of a hundred runs | They begin at once, at the thread with the least to do | Nothing |
| 0.14.1 | With `Fibers`, `stat_file` went through io_uring, and where that is refused, as in most containers, another thread asked. 64 tasks on four cores of a Ryzen 7 7745HX got 1,830,000 answers a second with io_uring and 259,000 without, in `/proc` 1,460,000 and 254,000. One task alone waited 4.9 µs for each with io_uring and 9.4 without | It never goes through io_uring. On Linux 5.12 and later it is answered at once when the system has all of the path in memory and the file lies on this machine ([where, and what else to know](#fibers)): 1,210,000 a second, which is 4.7 times what it was without io_uring and a third less than with it. One task alone waits 2.7 µs. Else another thread asks: 246,000 a second in `/proc`, about as many as before without io_uring, and a sixth of what it was with it | Nothing. A program that asks for very many names in `/proc` at once, or on a file system that is not on this machine, is faster with a thread for each task (`Auto`). And one that calls `stat_file` for a file whenever inotify tells that this one was opened or closed goes round for ever on kernels without a fix of July 2024 (it is in Linux 6.10, 6.6.39, 6.1.98 and 5.15.163): do not watch for `IN_OPEN` and `IN_CLOSE_NOWRITE` there |
| 0.14.1 | On Windows with `Fibers`, when one task waited to receive and another one to send at the same connection, only the one that began to wait first was told of anything. The other one could wait until its time was over, or for ever: a long `send` did not end, though the peer read all of it | Each goes on once there is what it waits for | Nothing |
| 0.14.1 | A program for Windows that was compiled for MSVC had no `Fibers` (`Unsupported`), and its `Channel` was that of Pion's runtime: `io.take` and `io.put` heard of a cancel up to 50 ms late there | Where `lld-link` links it, for x86-64, it has both as a program by MinGW does ([more](#fibers-on-windows)) | Build it with a `pionc` after 0.2.2, which hands the `--wrap` flags of this package to `lld-link`. With an older one, or with `link.exe`, it stays as it was. And raise this package before you take such a `pionc`: with it 0.14.0 and older do not link for MSVC any more (`undefined symbol: __wrap_pion_...`) |
| 0.14.0 | With `Fibers`, when several tasks of one thread waited to `send` on a full `Channel` and that thread then computed for long, only one of their values came through, and whoever wanted the next one had to wait until that thread was free | All of them can be taken at once | Nothing |
| 0.14.0 | When several threads `send` on a `Channel` with room for only one or two values, whoever took from it and found it empty slept until one of them had been woken and had its turn | It takes the next value at once, which is 2 to 5 times as fast | Nothing |
| 0.14.0 | `Fibers` used one core by default and tasks on one core shared Pion's `#thread_local` values | It uses all available cores by default on Linux and macOS. Each task keeps its own values even on one core and inside `io.blocking` | Pass `cores=1` to stay on the thread that opened the group. To share a value, pass it to the tasks explicitly |
| 0.14.0 | When a C program loaded a Pion shared library, `aio-tasks` could miss all the waits. A complete stack could also end in `...` after `main` | GDB and LLDB look for the code in the file with the task table and stop at the call to the program's `main` | Load the [updated script](#from-gdb-or-lldb) |
| 0.14.0 | A debugger could show a thread's stack but miss tasks waiting on other stacks | [`aio-tasks`](#from-gdb-or-lldb) in GDB or LLDB lists them in a stopped program or a core file | Nothing |
| 0.14.0 | Each call to `io.take` or `io.put` told the runtime separately that a cancel could end the wait | One call checks for a cancel and passes the value through the channel | Use Pion 0.2.1 or later. The calls in your program stay the same |
| 0.14.0 | With `cores=`, a few small tasks gained little from more cores, and often took longer than with one: whoever was through with one went to sleep, and to be called again takes as long as such a task. Two tasks of 5 µs in one `io.all` took 13 to 24 µs with two cores and 11 with one | Where tasks last some 5 to 20 µs, a thread stays awake for up to 10 µs for the next one, but not on macOS. On Linux with two cores two of 5 µs take 11 µs, 16 of 5 µs 61 where it was 98, 16 of 12 µs 118 where it was 159; one core is as fast as before. With four cores 2 or 4 tasks of 5 µs take 4 to 29% longer than before on Intel's processors, and less on AMD's. While such tasks run, Linux takes some 20% more processor time with two cores and a third more with four, macOS up to 7%. Tasks of 2 µs or less still take longer with several cores than with one | Nothing. Do not split up what takes less than about 5 µs |
| 0.14.0 | In the child of a `fork`, whoever left a group from before it could stay there for ever, with a whole core, if another thread of the parent had just woken a task of that group and was not done with that | It leaves | Nothing |
| 0.14.0 | With `Fibers` on one core, busy tasks went on in groups of 64 as soon as 112 of them could go on. With io_uring a receive first waited in the kernel, even if there was something already | Groups begin only where 700 others have a turn before a task has its next one. With fewer, all take turns in order, a receive takes at once what is there, and the kernel is asked once for a round of all instead of every 32 turns. An HTTP server on one core answers 5% more requests a second with 128 connections, and the slowest 1% take 44% less time. The middle one takes longer, since now all wait equally long. From 1000 connections on it is as before | Nothing |
| 0.14.0 | In gVisor, which some services run containers in, closing a `Listener` did not wake whoever waited in `accept` there: they waited for ever | They get `Closed` at once, as on Linux | Nothing |
| 0.14.0 | With `io.take` or `io.put` inlined, task reports could show `aio::Io::chan_recv` or `aio::Io::chan_send` | Both the program and the debugger show `aio::Io::take` or `aio::Io::put` | Rebuild and load the [updated script](#from-gdb-or-lldb) |
| 0.14.0 | A Pion shared library on Linux could show only addresses in task reports even when the library had names | Both `io.tasks()` and the signal report read names from the loaded library | Rebuild the library and keep its `.so` readable |
| 0.14.0 | On Linux with another processor than x86-64 or arm64, such as RISC-V, no program with this package could be linked: `undefined symbol: __wrap_pion_chan_new` | It links and runs. `Fibers` answers `Unsupported` there | Nothing |
| 0.14.0 | On macOS, whenever a thread only wanted to look whether the network had something for it and there was nothing, the system put it to sleep for some 14 µs. With `Fibers` that happened every few dozen switches between tasks, with a `Batch` behind nearly every message | It looks without sleeping, and tasks that only talk to each other do not look at all. A value between two tasks takes a tenth of the time, starting a task too, and a `Batch` that answers 50 connections less than half | Nothing |
| 0.14.0 | Every `Mutex` unlock paid for an atomic check even when no task had ever waited for a lock | On Linux and Windows, unlocks stay on the cheap path until the first task waits for a `Mutex`; after that, the wake-up path is enabled | Nothing |
| 0.14.0 | With `Fibers`, waiting for a `Mutex` that a thread took before the first such `Io` opened could stop every task on the waiting thread | The other tasks go on | Use Pion 0.2.1 or later for `Fibers` |
| 0.14.0 | When nobody read the program's stderr any more, a warning of `Fibers` (a task that holds up its thread, or changed the rounding mode) could end the program with `SIGPIPE`. Where `Fibers` had to end it, it ended with that as well and left no core | A warning ends no program, and one that has to end ends with `SIGABRT`, or with `SIGSEGV` (on macOS `SIGBUS`) where a stack is used up | Nothing |
| 0.14.0 | `pionc run --profile` showed of a task only the function that it was in just then, not who had called it, and did not name the functions that allocated memory in tasks | With a Pion newer than 0.2.0 it shows as much of a task as of a thread ([more](#tasks-in-a-profiler)) | Nothing |
| 0.14.0 | On Linux a program for which the processor keeps a shadow stack crashed with the first task of `Fibers` | `Fibers` answers `Unsupported`, `why_not()` says why, and with `PION_AIO_TASKS=fibers` `Auto` takes threads | Nothing |
| 0.14.0 | Two different closures could both appear as `a closure` in a task report | When the compiler shares code between closures, the report includes the first eight digits of the symbol's hash, as in `a closure hbfab23bf` | Nothing |
| 0.14.0 | A program that something else than `pionc` linked, with only some of the `--wrap` flags of this package, could open `Fibers` and then hang | `Fibers` answers `Unsupported`, `why_not()` says why, and with `PION_AIO_TASKS=fibers` `Auto` takes threads | Give the linker [all of these flags](#fibers) or none |
| 0.14.0 | On Linux `Fibers` closed the guard below each stack with a call of its own (`mprotect`), and a stack took up to two memory mappings | From Linux 6.13 on, one call closes those of up to 64 stacks (`MADV_GUARD_INSTALL`), which lie in one mapping. To start 10,000 tasks that each sleep 10 ms, and wait for them, takes 11 to 20% less time on one core and 4 to 9% less on four. A guard is still 1 MiB, but only its upper and its lower 32 KiB are closed (64 KiB on arm64). A stack takes 10 MiB of addresses instead of 9 | Nothing, except in two cases. If the program has a library that was compiled without `-fstack-clash-protection`, compile it with that flag: when a stack is used up, a function there whose own variables take more than 32 KiB may get past the upper end, and the program goes on without a message. If a filter for system calls (seccomp) ends the program for each call that it does not know, let `pidfd_open` and `process_madvise` through. One that only refuses them needs no change |
| 0.14.0 | On Linux arm64 with position-independent code, a complete stack in `io.tasks()` could end with `...` | Looking up a thread-local variable no longer looks like the start of a task. A malformed symbol name cannot shorten the preceding line either | Nothing |
| 0.14.0 | To try `Fibers` in a program that leaves the choice to `Auto`, or to go back, it had to be changed | The environment variable [`PION_AIO_TASKS`](#pion_aio_tasks) does it: with `fibers` `Auto` takes them where the program can have them, with `threads` it does not. `io.info()` tells what came of it | Nothing. Where the variable is not set, `Auto` takes what it took before |
| 0.14.0 | A program could not tell where its tasks were waiting | [`io.tasks()`](#what-the-tasks-wait-for) lists them, and on Linux and macOS `io.print_tasks_on` can print the list on a signal | Nothing |
| 0.14.0 | On a thread working for two or more `Io`s with several cores, tasks that kept waking each other could keep a ready task waiting for ever | The thread gives the tasks in line their turns even when several groups keep sending messages | Nothing |
| 0.14.0 | On Linux aio tries io_uring before it opens an `Io`. If the program stood still for a second just then, because the machine had far too much to do, that counted as no answer: `Auto` and `Fibers` went on with epoll, and `Uring` could not be opened (`Connection timed out`) | An answer that is there counts, however late the program looks | Nothing |
| 0.14.0 | On Windows with `Fibers`, when several tasks waited to read from one connection, only one might wake up even when there was enough data for all of them or the peer had closed | All of them get their turn to read | Nothing |
| 0.14.0 | On x86-64, once C code had enabled a floating-point trap (`feenableexcept`) for a task or its caller, `SIGFPE` could end the program for what another task on the same thread had done with `long double` while that trap was off | A trap comes only for what the task itself did | Nothing |
| 0.13.1 | When `Io::start`, `Io::concurrent`, `Io::async` or `Io::all` started a task, it put the closure in an array to pass it to C | C borrows the closure directly. Each task saves one array | Build with [Pion 0.2.0](https://github.com/AFK-surf/pion/releases/tag/v0.2.0) or later (`pionc --version` tells). An older one refuses this version and says that a parameter "has non-C-ABI type". The calls stay the same |
| 0.13.1 | With `cores=`, a task that waited for what another thread sends could keep its own thread busy with waiting, for up to 20 µs at a time, even while tasks lay there that had not begun. So of a few small tasks that `Io::all` started, the other thread did nearly all, one after the other | Its thread begins those tasks instead. With two cores `Io::all` takes 42 µs instead of 59 for 4 tasks of 12 µs, and 25 instead of 30 for 4 of 5 µs | Nothing |
| 0.13.1 | With `Fibers`, once tasks of more than 62 threads had waited for a `Channel`, a value for one of them could lie there until another thread had stopped computing | It goes to that task at once, however many threads there are or were | Nothing |
| 0.13.1 | Where Linux refused io_uring, `Backend::Fibers` failed to open with the system error, for example `Os(1)` when Docker denied permission | It opens there and waits with epoll, and `io.info()` says why in `reason`. [What is different then](#what-differs) | Nothing. A program that asks for `Fibers` first, and takes another backend where that is refused, now gets `Fibers` there too |
| 0.13.1 | In the child of a `fork`, a call of `aio` could stand still for ever if another thread of the parent was in the middle of one just then. On Linux the child could take away what a task or a `Batch` of the parent waited for. On macOS it could close a file of its own when it closed something from before the `fork` | What the child opens itself works. Only the parent goes on waiting for what it had begun: a task of the child that would have to wait in a group from before the `fork` ends the child with a message, and a `Batch` from before it gives an error. To close something from before it can still stand still if another thread of the parent was at that very thing just then | Open an `Io` of its own in the child |
| 0.13.1 | In a program that `launchd` started on macOS, as a service is, `sleep_ms` and `recv_timeout` outside the tasks of `Fibers` ended up to some 150 ms late. With `cores=`, a task that another one woke could wait there for 0.1 to 0.3 s while a thread had nothing to do, when whoever woke it computed on | They end 2 to 12 ms late, `recv_timeout` only from macOS 14.4 on: before that it ends as late as it did. Such a task waits some 40 ms, at most some 60 | Nothing |
| 0.13.1 | On macOS a `send` failed with `Os(105)` as soon as the system had no memory left for what all programs had sent and nobody had read yet, whatever its time limit. Of more than 64 KiB a part could have gone out by then | It waits until there is some, within its time limit. Only one of more than 64 KiB (on a connection that was full before, more than 2 KiB) may still end with `Os(105)`, and then nothing can be sent on that connection any more | Nothing. Close a connection that answers `Os(105)`, and send at most 64 KiB at once where many peers may not read |
| 0.13.1 | With `cores=`, where several tasks send on one connection, a message waited for a task that computed at the thread of its sender, or of one in front of it, until that one stopped | It no longer does, with [a few exceptions](#several-tasks-send-on-one-connection). Where 64 tasks send on and on, on four cores, while another one computes for 5 ms at a time, 1.08 million messages go out in a second instead of 0.42 million, and the slowest 1% of the calls to `send` take 0.27 ms instead of 5.0. While no task computes it is 4% fewer | Nothing. On macOS too a task may now be at another thread when `send` returns: who binds a C library that keeps something in the thread between two calls puts both into `aio::on_one_thread` |
| 0.13.1 | On Linux, threads starting many tasks at once could block one another while setting up stack guards | With several cores, `Fibers` prepares up to 64 stacks together. On four cores 100 pairs of tasks with 100,000 messages between them take 7 to 21% less time, and most of that is saved at their start. The memory mappings of a batch go back together with its last stack, so there may be more of them than the tasks need just then | Nothing |
| 0.13.1 | With several cores and no memory for another stack, a group could wait forever even after its tasks woke up | The woken tasks get their turns and can give their stacks to those that have yet to begin | Nothing |
| 0.13.0 | With `Fibers` on macOS, `close` could now and then hang for good in a program with more than one thread, just after a cancel or a time limit had ended a wait for the same connection or listener. Killing the program did not end it either, only the machine's next start | It always comes back | Nothing |
| 0.13.0 | When several tasks sent on one connection at once without a lock, their messages could get mixed | Each `send` goes out whole, in the order of the calls. After a cancel or a time limit the message may still arrive, and when more than 1 MiB of it is left by then, nothing can be sent there any more ([more](#several-tasks-send-on-one-connection)) | Nothing. A lock that is only there for this can go. Close a connection that answers `Os(32)` |
| 0.13.0 | With `cores=`, a task that another one woke went on at the thread where it had waited | It goes on at the thread of whoever woke it, or at one that has nothing to do. Two tasks that wake each other take 6% less time for it, 1000 that send to one 62% less | Nothing. A task still changes its thread only while it waits |
| 0.13.0 | With `Fibers` on one core, busy tasks took turns one by one | Once 112 can go on at once, they do so in groups of 64. With 500 to 5000 busy connections that gives 3 to 38% more answers a second, but the slowest 1% come up to 3.5 times as late, within 0.3 s ([more](#many-busy-connections-on-one-core)) | Nothing |
| 0.13.0 | `Backend::Fibers` did not open on Windows: `Unsupported` | It opens there, in a program for x86-64 that MinGW builds. It needs Windows 10 or Windows Server 2016 at least; Windows Server 2022 and 2025 were tried. **One core serves all tasks for now**, whatever `cores` says: `cores=4` is no error and changes nothing yet. [What else is particular there](#fibers-on-windows) | Nothing. A program that asks for `Fibers` first, and takes another backend where that is refused, now gets `Fibers` there too. `cores=` may stand as on the other systems: once Windows can use several cores, it counts there as well, and the program stays the same |
| 0.13.0 | On Windows, a program that uses this package had the `Channel` of Pion's runtime. `io.take` and `io.put` heard of a cancel up to 50 ms late there | Built with MinGW, it has this library's own, as on Linux and macOS, also without `Fibers`. That one does what Pion's does, and `io.take` and `io.put` hear of a cancel at once | Nothing |
| 0.13.0 | `tasks` was 32,768 at most | It may be up to 1,048,574. How many can wait at once with `Fibers` is up to the memory and the kernel ([more](#fibers)) | Nothing: it is still 1024 where you do not say |
| 0.13.0 | Without `Fibers`, `shutdown` could be back while a task still held the port that it had listened on | It waits until that is closed too | Nothing |
| 0.13.0 | On macOS a listener or a UDP socket at `::` that asked for any free port could get one that an IPv4 socket had already, and then heard nothing by IPv4 | It gets a port of its own | Nothing |

## Tests

```sh
sh scripts/c-suite.sh aio                 # C11 suite on every backend: -O2 -Werror, ASan+UBSan, TSan
pionc test --json packages/aio            # the Pion side, on the fake
pionc run packages/aio/e2e/threads        # one program on every implementation
pionc run packages/aio/e2e/least          # a program with next to nothing of Pion's runtime in it
pionc run packages/aio/e2e/fibers         # what `Fibers` has to keep: counts, locks, stacks, 10,000 tasks again and again
pionc run packages/aio/e2e/mix            # tasks that do everything at once, at random. Run by hand, its first lines say how: CI only type-checks it
pionc run packages/aio/e2e/docs           # API.md and the examples here against the code
python3 packages/aio/e2e/refused/run.py pionc /tmp   # that wrong uses of a buffer, a batch or a group do not compile
```

The programs behind the numbers above are in [`bench`](bench/README.md).

`PION_AIO_REQUIRE_URING=1` makes three things a failure instead of a note: a kernel that refuses io_uring, one that does not answer
`stat_file` from memory, and a machine where a user may not mount a file system.
