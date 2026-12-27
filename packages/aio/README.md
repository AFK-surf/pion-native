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

It takes [Pion 0.2.0](https://github.com/AFK-surf/pion/releases/tag/v0.2.0) or later (`pionc --version` tells), `git` and a C compiler with its headers (Debian and
Ubuntu: `apt install git gcc libc6-dev`). An older `pionc` says that a parameter in `aio.pion` "has non-C-ABI type". Where `git` is missing, `pionc add`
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
| `Fibers` | an experiment on Linux, macOS and Windows: many tasks on one thread, or on several with `cores=` (not on Windows yet), and io_uring, epoll, a kqueue or a completion port for everything that waits |
| `Fake` | no kernel, no network, no disk: the test decides what arrives and what finishes first |

Linux has `Uring`, `Epoll` and `Fibers` (x86-64 and arm64), macOS has `Kqueue` and `Fibers`, iOS has `Kqueue`, Windows (10 and later) has `Iocp` and,
in a program for x86-64 that MinGW builds, `Fibers`, and all of them have `Threads` and `Single`; asking for one of another system answers
`Unsupported`, and `aio::Backend::Fibers.why_not()` says why in a sentence for a log. On Android the package builds and every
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

Several things at once, and when one fails, the others stop:

```pion
let sizes = io.all(files, fn(f) { io.size(f) })?
```

`all` gives what each one returned, in the order of the items, however many there are. The first error stops the rest and comes
back once all of them have ended.

- `group` waits for every task started in it.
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

**Today each task is a thread**, except with `Fibers`. `tasks~` (1024 unless you say otherwise) limits how many run at
once: the server above turns away 976 of 2000 clients until you open its `Io` with more. For thousands of connections use a batch.

### Several tasks send on one connection

**They may do so at once** (since 0.13.0), without a lock around it: each `send` goes out whole, in the order of the calls. Those
that had to wait go out together, in one call to the system, so it is also faster than a lock of your own.

- One message is one `send`. Between two of them another task's may come.
- After a cancel or a time limit **the message may still arrive**: either nothing of it was sent, or the rest goes out with
  the next one, in front of it. You are not told which, so whoever tries again may send it twice.
- When more than 1 MiB of it is left then, nothing can be sent on that connection any more: each `send` fails with
  `Os(32)`. Close it.
- A `Batch` does not wait for these. Send on a connection with one or the other.
- With more than one core (since 0.13.1) a message does not wait for a task that computes at the thread of its sender, or of one in
  front of it; only the `send` itself comes back once its thread has time for it. The exceptions: the first one waits until the
  other side has made room, and just then a task begins to compute at its thread; that thread went from one task to the next while
  they waited, and only then came to the one that computes; one in front is no task of this `Io`, or is at a thread that opened
  another group; or the sender or one in front cannot [change its thread](#fibers-an-experiment), since it has a time limit, holds a
  `Mutex`, has a `Batch` or a group of its own open, or is in `aio::on_one_thread`.

| µs for each `send` on one connection, Linux | `io.lock` around it, 0.12.1 | 0.13.0 |
| --- | --- | --- |
| One task alone | 5.6 | 5.7 |
| 100 tasks of `Fibers` on one core, 200 bytes each | 5.6 | 0.30 |
| 100 tasks of `Fibers` on one core, 3000 bytes each | 6.8 | 0.69 |
| 100 tasks of `Fibers` on four cores, 200 bytes each | 23.3 | 0.76 |
| 30 tasks that are threads, 8 bytes each | 20.1 | 8.3 |

The middle one of 8 machines of GitHub with 4 cores, Linux 6.8 and 7.0, `bench/send.c`.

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
its waiting; epoll where io_uring is refused, as in most containers (since 0.13.1; [what is different then](#what-differs)); a kqueue
on macOS (since 0.11.0), a completion port on [Windows](#fibers-on-windows) (since 0.13.0). Every task has a stack of its own. While it waits, others run: in a call of this library, and also in Pion's
own `Channel`, `Mutex`, `scope` and `sleep_ms`. `Auto` takes it only where [`PION_AIO_TASKS`](#pion_aio_tasks) says so, and it may
change or go. What to know before you try it:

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
- **By itself it uses one core**: every task runs on the thread that opened its group. `open(.., cores=4)` lets it use up to
  four, `cores=0` as many as the process may use, by its affinity and by the limit of its container (`cpu.max`; on macOS all the machine has), and the
  program stays the same. On Windows it is one for now, whatever `cores` says. The threads come when there is work for them and stay until `shutdown`. It is worth it for thousands
  of connections, or where each task computes for more than some 10 to 20 µs; [smaller ones](#more-than-one-core) get slower.
- **On one core, tasks go on in groups when very many are busy** (since 0.13.0). Once 700 others have a turn before a task has its next one,
  most of what it needs is no longer in the processor's cache. So 64 of them go on again and again for 1 to 4 ms, then the next ones. Where the next turn comes
  sooner, all take turns in order. With 1000 to 5000 busy connections groups give 17 to 42% more answers a second, and [some come later](#many-busy-connections-on-one-core).
  Up to 0.13.1 there were groups from 112 busy tasks on. With `cores=` all take turns in order, as before.
- **With more than one core a task may change its thread** (since 0.12.0), but only while it waits: in `recv` or `send` for its connection
  (on macOS in a `send` only while it waits for others that send there, since 0.13.1), in `sleep`, for a `Channel` without a time limit, in `io.take` or `io.put`, or for a lock. When those who are busy happen to be on
  one core, some of them go on at another. One that another task wakes goes on at the thread of that task, if that one does little after each wake
  (less than some 5 µs), since a word from core to core takes longer; and those who would have to wait there are taken by whichever thread
  has nothing to do. Should whoever woke it compute on for once, that takes some 40 ms at most, on macOS some 60. When its turn comes a new
  task goes where the fewest have begun, unless tasks of late were over without ever waiting; and a thread with nothing to do
  takes one that has not begun from a thread that does not get on. You need not know of it: a task that holds a `Mutex`, or has
  a `Batch` or a group of its own open, stays where it is. Only who writes a binding to a C library that keeps something per
  thread between two calls, as OpenGL does, puts both, with the wait in between, into `aio::on_one_thread`.
- **Whoever does not wait holds up the others on its thread**: a long computation (`io.check()` in it lets them go on), and a C library
  that sleeps, SQLite for instance. Put that into `io.blocking`, which gives it a thread meanwhile. When one task has kept its thread for 5 seconds, a line on stderr says so.
  With more than one core this also holds up a task that waited there and is woken by an ordinary thread, or by a task on a thread that opened another group:
  it goes on only where it waited.
- **With one core all tasks of a group share a `#thread_local` value; with more each task has its own**, as each has with
  `Threads`. What a C library keeps for a thread is shared by the tasks that happen to be there.
- **Tasks inherit the caller's floating-point controls**, even when they change threads or use `io.blocking`. If C code
  changes rounding, FTZ/DAZ, exception masks or x87 precision, it must restore them before calling any function in this
  library (including `io.check()`), waiting or returning. Otherwise another task on the thread may use the changed settings
  until the next check. Floating-point exception flags (read with `fetestexcept`) stay with the thread when a task moves.
  Only those of the x87 (`long double` on x86-64) are cleared when the next task has a trap enabled for one of them: it would
  otherwise get `SIGFPE` for what another task did.
- Another task may run wherever yours waits. A `Mutex` keeps them out all the same.
- A task has 8 MiB of stack, as a thread does, and only what it used takes memory. One that needs more ends the program with
  a message that says so, unless the program handles `SIGSEGV` (on macOS `SIGBUS`) itself. A C function with very large variables ends it the
  same way. On Linux that takes a Pion newer than 0.2.0: in C that 0.2.0 or an older one compiled, and in a library that came compiled without
  `-fstack-clash-protection`, a function whose own variables take more than 1 MiB may step over the guard below the stack and write into
  something else, as on any thread.
- A `Mutex` that somebody took while no `Io` with `Fibers` was open, and still has, is one this library knows nothing of: a
  task that wants it keeps its thread asleep until it is free. Open the `Io` first.
- Files: a read that the page cache can answer and a write of up to 64 KiB through the cache are done at once, since the ring
  takes some ten times as long for a small write. Everything else waits in the ring. The system may keep a write waiting when
  too much is not on the disk yet; when that kept the thread for more than 1 ms, twice in a row, writes go through the ring
  for a hundred times as long, then it tries again. Without io_uring nothing can wait for a file but a thread, so one of the
  threads for files (32 at most) does what the ring would. Some file systems do not tell whether the page cache can answer:
  `tmpfs`, all of them on macOS and Windows, and often what a container sees as its own disk. There a small read is done at once as well, and goes
  to a thread for as long as such calls were seen to wait; larger ones always do.
- A task has its stack from its first step to its last, so ten thousand that never wait need one, for all of them. Whoever
  starts a task may let others go first, once 64 it started have not begun.
  A thread keeps up to 64 idle stacks once others have gone unused for a while.
- On Linux, `mprotect` gives each stack a guard at the cost of two memory mappings per stack. With several cores,
  after the first few stacks, `Fibers` prepares up to 64 at a time. The mappings of such a batch go back together with
  its last stack, so there may be more of them than the tasks need just then. From Linux 6.13 on, `Fibers` can use
  `MADV_GUARD_INSTALL` for some of the guards, and for all new stacks once about 16,000 have a guard from `mprotect`.
  It protects the same 1 MiB without splitting
  the mapping. On Linux 7.0 we ran 500,000 tasks waiting on channels at once. Even with very little on each stack, the
  process and its page tables together took about 5 GiB. A task with a connection also needs two handles.
- Where the kernel refuses that call, `Fibers` keeps using `mprotect`. With `vm.max_map_count` at 65530, other mappings
  leave room for about 32,000 stacks. If `start` or `concurrent` reports `Os(12)`, check available memory and that limit.
  Use fewer tasks at once, raise the mapping limit if appropriate, or use a kernel with the new call. A task already
  accepted waits for a free stack. On macOS we tried 20,000 tasks at once, on Windows 10,000.
- A read or write of a file goes on to its end when its task is canceled, as with threads.
- If io_uring itself fails, or the epoll set, kqueue or completion port in its place, the program ends: with io_uring the kernel may still be
  writing to what the tasks gave it, and without the others no task could be told to go on.
- AddressSanitizer and ThreadSanitizer have to be told of each change of the stack. That is done where the C part is built
  with one of them (GCC's `-fsanitize=address` or `thread`), and nothing is known of other such tools.
- **The linker needs the flags in this package's `pion.toml`** (`--wrap`, on macOS `-interposable`): they lead Pion's own waits to
  this library. `pionc` gives them by itself. If something else links your program, `cc` or Xcode for instance, give it all that
  stand there for your processor. With none of them `open` answers `Unsupported`, and with only some as well (after 0.13.1; before,
  such a program could hang). `open` cannot see all of it. Never leave out only some of those for the `Channel` (`pion_chan_...`):
  it would not work without `Fibers` either. And without the one for `pion_sleep_ms`, a task that calls Pion's `sleep_ms` puts its
  whole thread to sleep. Three kinds of programs get `Unsupported` although `pionc` links them. For Windows with MSVC, since that
  linker has no such flag. For Windows with Zig, which drops the flags without a word (0.17.1 does, and the 0.18-dev of December
  2026): `CC=x86_64-w64-mingw32-gcc` has `pionc` take MinGW instead. And for a macOS before 12 (`MACOSX_DEPLOYMENT_TARGET`), unless
  the program's own `pion.toml` adds `-Wl,-bind_at_load` to the `flags` of `[link.macos]`. Because of these flags a `Channel` is this
  library's own in every program with this package, also without `Fibers`: on Linux (x86-64 and arm64), macOS and Windows (with
  MinGW). It does what Pion's does; between threads a value took 13 to 37% less time than with Pion's (Linux, four of GitHub's
  machines). A call of a `Mutex` goes through this library: 2 to 4 ns more on Linux; on macOS and Windows neither was measured.
- **Not with a shadow stack**: some processors can keep a second list of where a program's calls return to, and end the program where
  the two differ. No task could have a stack of its own then, so `open` answers `Unsupported` in a program that has this turned on.
  Windows does that for a program when it is told to, and calls it "hardware-enforced stack protection". On Linux the C library or the
  program itself does (after 0.13.1; before, the first task ended such a program).

### `Fibers` on Windows

The program stays the same there too. What is particular to it, beside what stands above:

- **It is slower than Go or `zio` there for now**, by some 10 to 20% with small messages. A task waits for its socket by a question
  to AFD, the driver behind Windows' sockets, as libuv and Rust's `mio` do. An echo server in C that waits that way gave 7.5% fewer answers with 16
  connections, 13% with 256 and 19% with 2048 than one that waits as Go and `zio` do (medians of six of GitHub's
  machines, one core serving). A program on this library was not measured yet. The next step is to wait by `ProcessSocketNotifications`:
  in that echo server it gave 9% and 11% more answers than theirs with 16 and 256 connections, and 5% fewer with 2048. Microsoft has a document for that
  one and none for AFD, which then stays for older systems.
- Windows Server 2025 is what the tests run on; Windows Server 2022 passed them too, on 26 December 2026. **Nothing was tried on Windows 10 or 11**, nor on arm64, where `open` answers `Unsupported`.
- One core serves all tasks for now.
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

On Linux only, as [below](#what-was-measured): three idle machines of GitHub (ext4) for each of two kernels, one core for the server
unless a row says two, everything on the loopback, medians of nine rounds. The same echo server, written in Pion, on `Fibers`, on `Threads` and as a `Batch`, and
one written in Zig. The clock starts when all clients were taken and answered once. Processor time for one answer, against
a loop over epoll by hand in C; clients that answer at once keep the core busy, in the last two rows they send 40,000
messages a second:

| Connections | Linux | `Fibers` | `Threads` | `Batch`, `recv`, `Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | 10% less | **75% more** | the same | **45% more** | **19% more** |
| 100 | 6.8 | 7% less | **79% more** | 3% less | **77% more** | 8% more |
| 5000 | 7.0 | 7% more | **80% more** | the same | **56% more** | **51% more** |
| 5000 | 6.8 | 7% more | **56% more** | 6% more | **39% more** | **33% more** |
| 5000, not busy all the time | 7.0 | **15% more** | **57% more** | **12% more** | **39% more** | **21% more** |
| 5000, not busy all the time | 6.8 | 1% more | **56% more** | 7% more | **45% more** | **12% more** |

With 5000 clients who talk without a pause:

| 5000 connections | Linux | By hand | `Fibers` | `Threads` | `Batch`, `recv`, `Uring` | Zig 0.17.1 `Threaded` | Zig 0.18-dev `Evented` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| One core, answers a second | 7.0 | 99,000 | 92,000 | 55,000 | 98,000 | 63,000 | 64,000 |
| One core, answers a second | 6.8 | 81,000 | 75,000 | 52,000 | 76,000 | 58,000 | 59,000 |
| One core, the slowest 1% | 7.0 | 52 ms | 56 ms | 180 ms | 52 ms | 181 ms | 81 ms |
| One core, the slowest 1% | 6.8 | 63 ms | 68 ms | 222 ms | 67 ms | 1201 ms | 88 ms |
| Two cores, answers a second | 7.0 |  | 176,000 with `cores=2` | 96,000 |  | 107,000 | 112,000 |
| Two cores, answers a second | 6.8 |  | 209,000 with `cores=2` | 115,000 |  | 127,000 | 161,000 |
| Memory, page tables too | 7.0 | 2 MB | 65 MB | 113 MB | 29 MB | 1332 MB | 80 MB |
| Memory, page tables too | 6.8 | 2 MB | 65 MB | 113 MB | 29 MB | 1332 MB | 80 MB |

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

#### Many busy connections on one core

An echo server on one core (the one of [zio's benchmarks](bench/zio/README.md), 64 bytes to and fro, `bench/load.c`), all clients without a pause, on four machines of GitHub, two for
each kernel: with all in order, as before 0.13.0; with groups from 112 busy tasks on, as 0.13.0 and 0.13.1 had them; and as it is now. By turns on the same machine, 16 rounds, each with the
functions of the program in another order. "More" is against in order. The tables above and those below are from before there were groups.

| Connections | Linux | Answers a second: 0.13.0 and 0.13.1 | now | The slowest 1%: in order | 0.13.0 and 0.13.1 | now | The longest wait now |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 100 | 7.0 | the same | 7% more | 0.9 ms | 0.9 ms | 0.8 ms | 3.0 ms |
| 100 | 6.8 | the same | 20% more | 1.2 ms | 1.2 ms | 0.8 ms | 2.6 ms |
| 128 | 7.0 | 5% more | 6% more | 1.3 ms | 1.8 ms | 1.1 ms | 2.9 ms |
| 128 | 6.8 | 14% more | 20% more | 1.6 ms | 1.9 ms | 1.2 ms | 3.5 ms |
| 500 | 7.0 | 4% more | 5% more | 4.8 ms | 9.8 ms | 4.8 ms | 6.6 ms |
| 500 | 6.8 | 13% more | 16% more | 4.5 ms | 8.8 ms | 4.1 ms | 5.5 ms |
| 1000 | 7.0 | 18% more | 17% more | 12 ms | 34 ms | 34 ms | 35 ms |
| 1000 | 6.8 | 22% more | 21% more | 9.0 ms | 32 ms | 33 ms | 34 ms |
| 5000 | 7.0 | 31% more | 30% more | 55 ms | 227 ms | 227 ms | 230 ms |
| 5000 | 6.8 | 44% more | 42% more | 49 ms | 219 ms | 221 ms | 226 ms |

- **In groups most answers come sooner, the slowest ones later.** With 5000 connections half of them take less than 1 ms, where it is 46 ms in order, and the slowest 1% take more than four times as long.
- **Nobody who has something to do waits for more than 0.3 s**, as long as the core can serve everybody once in that time. With more to do than that all wait longer, as before.
- **With fewer connections all take turns in order.** What a task needs is still in the cache then, and to go from one group to the next costs more than that saves. The border is
  where both ways were equally fast on six kinds of processors: about 900 connections with io_uring and 600 with epoll. 700 lies in between and is taken for both.
- Tasks that compute, wake each other or wait for a `Channel` go on in order, however many there are: groups begin when the system tells of something, as of what a client sent.
- [Without io_uring](#without-io_uring) groups help, too: with epoll 5 to 23% more answers a second with 1000 connections and 66 to 96% with 5000, and the slowest ones take about as long as above.

#### More than one core

The same server with `cores=2` and Zig 0.18-dev `Evented` on the same two cores, answers a second, medians of 27 rounds
on three machines for each kernel. "The same" is where the rounds do not tell which is faster:

| Clients | Who talks | Linux | `Fibers` | Zig 0.18-dev `Evented` | |
| --- | --- | --- | --- | --- | --- |
| 100 | all | 7.0 | 272,000 | 251,000 | 10% more |
| 100 | all | 6.8 | 238,000 | 239,000 | the same |
| 100 | half of them, drawn at random | 7.0 | 271,000 | 256,000 | 7% more |
| 100 | half of them, drawn at random | 6.8 | 236,000 | 238,000 | the same |
| 100 | half of them, all on one core | 7.0 | 269,000 | 255,000 | 7% more |
| 100 | half of them, all on one core | 6.8 | 236,000 | 238,000 | the same |
| 5000 | all | 7.0 | 189,000 | 144,000 | 35% more |
| 5000 | all | 6.8 | 168,000 | 130,000 | 35% more |
| 5000 | half of them, drawn at random | 7.0 | 222,000 | 189,000 | 15% more |
| 5000 | half of them, drawn at random | 6.8 | 173,000 | 168,000 | the same |
| 5000 | half of them, all on one core | 7.0 | 218,000 | 206,000 | 11% more |
| 5000 | half of them, all on one core | 6.8 | 176,000 | 170,000 | the same |

Drawn at random is what a program sees as a rule. All on one core is an accident: nobody knows beforehand which clients will
talk. Then some of those tasks go on at the other core, once a round over all of its tasks took one core half as long again as
the other, twice in a row; measuring that takes some 40 ms, up to 0.2 s with thousands of clients, and the numbers here are from after that.
Where a few tasks compute a lot, let them start new tasks for that: those go to whoever has time at once.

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

A group of its own around such a call adds 0.5 to 2 µs (up to 0.11.0 26 to 96 µs each time). The first one of a thread takes some 110 to
200 µs, and so does one after a second or two without any, since it opens a ring.

So more cores are worth it from some 10 to 20 µs in each task and several of them, or with many connections. A single
task that is waited for at once, as here, begins on the thread that waits, without waking another one. One that you `start`
while you compute yourself goes to another core: 20 ms there and 20 ms here take 20 ms together with `cores=2`.

#### Against zio

[zio](https://github.com/lalinsky/zio) is another `std.Io` written in Zig, here its release 0.20.1 built with Zig 0.17.1. Pinned means
`.scheduling = .pinned`: a task that has begun stays on its thread, as with `Fibers` before 0.12.0. The rest is what zio does by default. Measured as above, 18 or 36 rounds
for each number; answers a second against `Fibers` in the same round, and "the same" where the rounds do not tell which is faster. Measured on 26 December 2026,
before tasks went on [in groups](#many-busy-connections-on-one-core): that changes the rows with 5000 clients on one core most.

| Cores | Clients | Who talks | Linux | `zio` | `zio`, pinned | The slowest 1%: `Fibers` | `zio` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 100 | all | 7.0 | the same | the same | 0.84 ms | 0.85 ms |
| 1 | 100 | all | 6.8 | **16% more** | **13% more** | 1.2 ms | 1.12 ms |
| 1 | 100 | half of them, drawn at random | 7.0 | **10% more** | 8% more | 0.4 ms | 0.37 ms |
| 1 | 100 | half of them, drawn at random | 6.8 | 4% more | 9% more | 0.54 ms | 0.52 ms |
| 1 | 5000 | all | 7.0 | **27% more** | 19% less | 64 ms | 326 ms |
| 1 | 5000 | all | 6.8 | **25% more** | 7% less | 83 ms | 481 ms |
| 1 | 5000 | half of them, drawn at random | 7.0 | **25% more** | 3% less | 34 ms | 158 ms |
| 1 | 5000 | half of them, drawn at random | 6.8 | **19% more** | 15% less | 41 ms | 232 ms |
| 2 | 100 | all | 7.0 | the same | 2% more | 0.59 ms | 0.53 ms |
| 2 | 100 | all | 6.8 | the same | 1% more | 1.04 ms | 0.98 ms |
| 2 | 100 | half of them, drawn at random | 7.0 | the same | 1% more | 0.31 ms | 0.27 ms |
| 2 | 100 | half of them, drawn at random | 6.8 | the same | the same | 0.54 ms | 0.51 ms |
| 2 | 100 | half of them, all on one core | 7.0 | **60% more** | 7% more | 0.33 ms | 0.3 ms |
| 2 | 100 | half of them, all on one core | 6.8 | **40% more** | 3% less | 0.5 ms | 0.64 ms |
| 2 | 5000 | all | 7.0 | the same | 9% less | 29 ms | 115 ms |
| 2 | 5000 | all | 6.8 | 3% more | the same | 42 ms | 43 ms |
| 2 | 5000 | half of them, drawn at random | 7.0 | **15% more** | 4% less | 14 ms | 74 ms |
| 2 | 5000 | half of them, drawn at random | 6.8 | 4% more | 4% more | 18 ms | 93 ms |
| 2 | 5000 | half of them, all on one core | 7.0 | **96% more** | 2% more | 22 ms | 74 ms |
| 2 | 5000 | half of them, all on one core | 6.8 | **63% more** | 6% more | 26 ms | 29 ms |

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

**Where the lead of `zio` with 5000 clients on one core comes from.** The queue at its hand holds 256 tasks. The rest wait in a shared one, from which
a busy core takes 3 at a time. So it serves the same few clients again and again: fast, since what they need is still in the processor's
cache, while the others wait. With a queue that holds everybody, so that all take turns, it is slower than `Fibers`, where all did too when this was
measured. By now `Fibers` also lets some go on again and again, but nobody waits for more than 0.3 s. Here with clients that wait a little after an answer before they send again:

| Sends again after | Linux | `zio` | `zio` taking turns | The slowest 1%: `Fibers` | `zio` | The longest wait: `Fibers` | `zio` |
| --- | --- | --- | --- | --- | --- | --- | --- |
| at once | 7.0 | **26% more** | 18% less | 64 ms | 326 ms | 65 ms | 960 ms |
| at once | 6.8 | **19% more** | 8% less | 57 ms | 326 ms | 58 ms | 961 ms |
| 0.2 ms | 7.0 | **27% more** | 27% less | 54 ms | 324 ms | 55 ms | 806 ms |
| 0.2 ms | 6.8 | 9% more | 3% less | 43 ms | 324 ms | 44 ms | 810 ms |
| 1 ms | 7.0 | **13% more** | 28% less | 53 ms | 336 ms | 54 ms | 834 ms |
| 1 ms | 6.8 | 5% more | 6% less | 44 ms | 245 ms | 45 ms | 644 ms |
| 5 ms | 7.0 | 3% more | 25% less | 50 ms | 318 ms | 51 ms | 817 ms |
| 5 ms | 6.8 | 6% less | 7% less | 41 ms | 296 ms | 45 ms | 753 ms |

- **With a busy core and clients that send again within 1 ms, `zio` gives 5 to 27% more answers a second.**
- **The slowest 1% then wait 5 to 8 times as long, and the longest wait comes close to a second.**
- **When the core is not busy it takes 5 to 8% more processor time for an answer**, and both answer 99% of the messages within 1 ms:

| 5000 clients, one core, messages a second in all | Linux | `Fibers`, one answer | `zio` | `zio`, pinned |
| --- | --- | --- | --- | --- |
| 30,000 | 7.0 | 18.2 µs | 6% more | 6% more |
| 30,000 | 6.8 | 12.4 µs | 7% more | 8% more |
| 50,000 | 7.0 | 16.9 µs | 5% more | 6% more |
| 50,000 | 6.8 | 11.1 µs | 6% more | 5% more |

#### Passing messages on four cores

In [zio's queue benchmark](bench/zio/README.md), 100 pairs of tasks pass 100,000 messages in all. The clock includes
starting the tasks and waiting for them to finish. Preparing stack guards together saves time at the start, so the
saving is smaller when the same tasks go on for longer: with a million messages it was 2 to 5%.

Time in milliseconds on four logical CPUs, with release builds and the default alignment, on 26 December 2026.
Each machine ran each version of `Fibers` 108 times and both versions of the zio 0.20.1 program 54 times each.
We took the median for each program and the faster of the two for zio. The last two columns compare times on
the same machine. Each row gives the median across machines of that kind. A positive difference means `Fibers` took longer.

| Processor | Linux | Machines | Before | Now | zio | Change | Against zio |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Xeon 6973P-C | 6.8 | 2 | 4.26 | 3.81 | 4.44 | −10.6% | −14.3% |
| EPYC 7763 | 6.8 | 2 | 7.21 | 6.11 | 6.12 | −15.2% | 0.0% |
| EPYC 9V74 | 6.8 | 4 | 5.16 | 4.78 | 4.71 | −7.3% | −0.7% |
| EPYC 7763 | 7.0 | 1 | 6.56 | 5.16 | 5.37 | −21.4% | −4.0% |
| Xeon 8573C | 7.0 | 3 | 5.14 | 4.59 | 5.39 | −10.2% | −14.8% |
| EPYC 9V45 | 7.0 | 2 | 3.93 | 3.46 | 3.27 | −11.8% | +5.8% |
| EPYC 9V74 | 7.0 | 1 | 4.60 | 3.98 | 3.95 | −13.5% | +0.9% |

#### Without io_uring

Where the system refuses io_uring, as in most containers, `Fibers` waits with epoll. The servers of [zio's benchmarks](bench/zio/README.md) with
all four cores of a machine of GitHub's (x86-64): how much others get done in a second against `Fibers` with epoll in the same round, and "the same"
where the rounds do not tell which is faster. `zio` uses epoll here, too. The mean of 8 machines (HTTP: 12), half of them with Linux 6.8 and half with
7.0, for each the median of 9 to 14 rounds; Go 1.27.5, Tokio 1.52.3, `zio` 0.20.1. Measured on 26 December 2026.

| | `Fibers` with io_uring | Go | Tokio | `zio` |
| --- | --- | --- | --- | --- |
| 1 connection, 4 KB to and fro | the same | 9% less | the same | 1% less |
| 1000 connections, 64 bytes to and fro | 5% more | the same | 10% more | the same |
| 64 connections, 16 messages of 64 bytes at once | 2% more | 3% more | 9% more | 2% less |
| 1 connection, the server only sends | 3% less | 3% less | 2% more | 4% less |
| 8 connections, the server only sends | 6% less | the same | 2% more | 1% less |
| 1 connection, the server only receives | 2% more | 4% less | 1% more | the same |
| 8 connections, the server only receives | 2% less | 1% more | 4% more | the same |
| HTTP, 128 connections | the same | 3% less | the same | 2% less |
| HTTP, 512 connections | 1% more | 4% less | 2% more | 1% less |

With one core io_uring gets more done where many clients ask for little: 10% with 1000 connections or with HTTP and 128, 11% with HTTP and 512. That is 1 to
15% with Linux 7.0 or on an Intel Xeon 8573C, and 10 to 28% on AMD's processors with Linux 6.8: with epoll each receive and each send is a system call of its
own, and io_uring is given many at once. The other rows are within 3% there. Tasks that only talk to each other, begin, end or sleep take as long as with
io_uring on one core, and up to 10% less time on all four.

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
  random does (260,000), and 123,000 when all who talk are on one core (250,000: **half of Zig's**). That was before 0.12.0,
  when a task never changed its core; nobody has measured it there since.

Processor time for 4 KB of a file through the page cache, µs: btrfs does far more for a write than ext4, so there is less to gain.

| | `Fibers` | Zig 0.18-dev `Evented` |
| --- | --- | --- |
| Write, one at a time | 13.8 | 17.5 |
| Write, 32 at a time | 14.0 | **12.1** |
| Read, in memory, one at a time | 1.3 | |
| Read, in memory, 32 at a time | 1.0 | |

Where it loses:

- **Small tasks take longer with several cores than with one**, see [the table](#more-than-one-core).
- **Against zio**: a third to a half fewer answers when those who talk are on one of two cores (before 0.12.0, when no task changed its core; not measured again since); 16 to 21% fewer with 5000 busy clients on one core, where
  zio lets some of them wait far longer (before tasks went on in groups, not measured again since); up to 14% fewer with 100 clients on one core. See [the tables](#against-zio).
- **Against a loop by hand** it takes some 7% more with 5000 busy clients, up to 15% more when they are not busy, and
  some 13 KB for each client where that takes nothing.
- **One small read from memory** costs 0.2 to 0.3 µs more than `pread`, which is a sixth on Linux 6.8 and two fifths
  on 7.0.
- One round differs from the next by 10 to 20%, so a few percent mean nothing. On Linux 6.8 the 7% more with 5000 busy clients
  are the middle of rounds from 10% less to 59% more; the three machines by themselves gave 6, 6 and 24% more.

Zig's `Evented` of the development version 0.18.0-dev.2015 cannot listen yet; an ordinary thread took the clients for it. That
of the releases 0.17.0 and 0.17.1 does not compile on Linux.

## What every implementation guarantees

- Each operation ends exactly once. When a direct call has returned, or an event has given the buffer back, nobody
  touches that memory any more.
- The same errors, the same short reads (`recv`: at least one byte, 0 when the peer has finished; `read_at`: short only
  at the end of the file), the same results of cancel, close and time limits. `send` and `write_at` do all or fail, and what
  [several tasks send at once](#several-tasks-send-on-one-connection) never gets mixed up.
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
| `start`, `concurrent` | yes, up to `tasks` | same | same | same | same | always `NoConcurrency` |
| Network operations of a batch | go on together | go on together | go on together | go on together | a thread each; `NoConcurrency` when there is no room | go on together |
| Files in a batch hold up the rest | no | no | no | no | no | yes |
| Buffers set aside while a `recv_all` is under way | up to half of them, 256 at most (none with `ops=1`, nor before Linux 6.14); you cannot take these with `buf` before the last `recv_all` has ended | none | none | none | none | none |
| Threads of its own | none (the kernel may have some) | a pool, once a batch reads files that are not in memory | a pool, once a batch uses files | a pool, once a batch uses files; none for reads with `direct=true`, but for writes and `sync` also then | one for each waiting operation | none |

For the rules on floating-point controls and other differences with [`Fibers`](#fibers-an-experiment), see above.

Order, speed and what overtakes what differ everywhere. A program that needs two things to go on at once has to say so
with `start`, `concurrent` or a batch.

On Linux `Fibers` is like `Uring` here, or like `Epoll` where the kernel or a container refuses io_uring. `info()` tells: then the
reason is `epoll, since io_uring_setup: Operation not permitted`, for instance. Tasks do the same with both, except:

- What cannot be done at once with a file goes to a thread, and at most 32 of them go on at once. io_uring has no such limit.
- While other tasks keep a thread busy, what comes from the network is seen up to 10 µs later.

`io.take` and `io.put` hear of a cancel at once where the `Channel` is this library's own. Where it is Pion's they hear of it up to
50 ms late, and a `put` that waits for room looks once a millisecond. That is so on iOS, on Linux with another processor than x86-64
or arm64, in a program for Windows that is built with MSVC, and in one that was linked without
[the flags of this package](#fibers-an-experiment).

System errors carry Linux's numbers on every system (`Os(104)`: reset by the peer), so a program compares them once. What
has no such number is 20000 plus the system's own.

On macOS and iOS, whichever implementation runs:

- The system has no way to read or write a file that tells when it is done, so a batch gives every file operation to a
  thread, also when the data is in memory. At most 32 of them go on at once.
- `sync` waits until the drive itself has written the data (`F_FULLFSYNC`), which takes much longer than `fsync`.
- `direct=true` reads and writes past the cache, but the system may still use what the cache already holds.
- A block device cannot be opened (`Invalid`).
- A listener keeps at most 128 clients waiting, unless the system was told otherwise (`kern.ipc.somaxconn`).
- What was sent and not read yet is kept in memory that all programs share, 64 to 512 MB by how much the Mac has. When many
  peers do not read and there is none left, a `send` waits until there is some, within its time limit. Give it at most 64 KiB
  at once if that may happen: of more macOS does not say how much went, so such a `send` may end with `Os(105)`, and then
  nothing can be sent on that connection any more. Close it. On a connection that was full before, that may happen from 2 KiB on.

On Windows, whichever implementation runs:

- A `send` has ended once the system took the data. Windows takes all that it is given, however much, while there is any room
  in the connection's buffer: of a direct `send` that is 128 KiB at a time, of a batch the whole. So a peer that does not
  read is noticed a little later than on Linux.
- After a connection broke, `send` may say `Os(104)` or `Os(103)` where Linux says `Os(32)`.
- Time limits end up to a clock tick late (about 16 ms, unless the program asked the system for a finer one), except those of a task of `Fibers`.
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
the rules that Docker and others have for system calls (seccomp) leave io_uring out. `Fibers` works there as well, with epoll (since 0.13.1). On Windows
`Auto` takes `Iocp`, on macOS and iOS `Kqueue`. `io.info()` tells which one runs and why, and `why_not()` of a backend why it cannot be opened. Asking for `Uring` by name fails instead of quietly taking another. Direct calls are the
same code on every backend: one thread that waits for one thing gains nothing from io_uring.

`Auto` prefers io_uring because many `direct` reads at once cost a fraction of what they cost with epoll and threads, and
because it serves standing receives for the least processor time.

### `PION_AIO_TASKS`

Whoever runs a program can say what its tasks are to be, with this environment variable (after 0.13.1). It is there to try
[`Fibers`](#fibers-an-experiment), and to get away from them at once when something goes wrong, without a change to the program:

```sh
PION_AIO_TASKS=fibers ./server
```

| `PION_AIO_TASKS` | What `Auto` takes | How `io.info().reason` begins |
| --- | --- | --- |
| `fibers` | `Fibers`, on one core unless the program says `cores` | `PION_AIO_TASKS=fibers` |
| `fibers`, and this program cannot have them | the same as without the variable | `PION_AIO_TASKS=fibers, but`, then why |
| `threads` | the same as without the variable. Should a later version choose `Fibers` by itself, this keeps it from that | `PION_AIO_TASKS=threads` |
| anything else | the same as without the variable | `PION_AIO_TASKS is "fibres", neither` and so on |

- Only `Auto` looks at it, each time that a program opens an `Io`. One that names its backend gets that.
- It says what a task is and nothing else: whether io_uring or epoll serves the network is found out as ever.
- `open` never fails for it. In the second and the last case one line on stderr tells what runs instead, once in a process:

```text
aio: PION_AIO_TASKS is "fibres", neither `fibers` nor `threads`. So `Auto` took `Uring`, where each task has a thread
```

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

On macOS only tasks that talk to each other were measured, in C: with `Fibers` on one core a value goes from one task to another and back in 0.13 to 0.16 µs,
and a task that does nothing takes 0.05 to 0.06 µs with its start (an M4 with macOS 27.2, and GitHub's virtual M1 with macOS 15). On Windows nothing was measured but what [stands above](#fibers-on-windows). What was checked there is that it works: the test suite
runs on GitHub's Windows Server 2025 and macOS 15 machines, for every change, the C part and a program in Pion on every
implementation, and ran on a Mac with macOS 27.3. `Fibers` runs in the same tests, on macOS on
arm64 alone (for a Mac with an Intel processor it was only compiled), on Windows on x86-64 with MinGW. For iOS the
C part was compiled, for devices and for the simulator; nothing ever ran there, neither on a device nor in the simulator.

## Limits

What only `Fibers` has is [above](#fibers-an-experiment).

- `ops` is 1 to 32000 a batch, `tasks` 1 to 1048574 an `Io`. This sets a limit. It reserves no handles or stacks.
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
- A task that waits holds one `eventfd` (none with `Fibers`; on macOS a kqueue, on Windows an event), so count two descriptors for each connection that has a task. On macOS and in gVisor a listener has a second descriptor too.
- With io_uring a thread keeps the ring of a `Batch` that was closed for its next one, and with `Fibers` that of a group: two
  descriptors each. They go when nobody took them for a second or two (at most 256 in a second), when the thread ends, with the last
  `Io`, and at once when this library gets no descriptor or no memory for something else. At most 64 stay, more only while hundreds
  are closed within a second.
- When io_uring itself fails under a batch, `wait` gives what had finished, then that error every time: close the batch
  and open another.

## Changed behaviour

What a program written for an older version may notice, and what to do about it.

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.13.1 | When `Io::start`, `Io::concurrent`, `Io::async` or `Io::all` started a task, it put the closure in an array to pass it to C | C borrows the closure directly. Each task saves one array | Build with [Pion 0.2.0](https://github.com/AFK-surf/pion/releases/tag/v0.2.0) or later (`pionc --version` tells). An older one refuses this version and says that a parameter "has non-C-ABI type". The calls stay the same |
| 0.13.1 | With `cores=`, a task that waited for what another thread sends could keep its own thread busy with waiting, for up to 20 µs at a time, even while tasks lay there that had not begun. So of a few small tasks that `Io::all` started, the other thread did nearly all, one after the other | Its thread begins those tasks instead. With two cores `Io::all` takes 42 µs instead of 59 for 4 tasks of 12 µs, and 25 instead of 30 for 4 of 5 µs | Nothing |
| 0.13.1 | With `Fibers`, once tasks of more than 62 threads had waited for a `Channel`, a value for one of them could lie there until another thread had stopped computing | It goes to that task at once, however many threads there are or were | Nothing |
| 0.13.1 | Where Linux refuses io_uring, as in most containers, `Backend::Fibers` did not open: `Unsupported` | It opens there and waits with epoll, and `io.info()` says why in `reason`. [What is different then](#what-differs) | Nothing. A program that asks for `Fibers` first, and takes another backend where that is refused, now gets `Fibers` there too |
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
| 0.13.0 | `tasks` was 32,768 at most | It may be up to 1,048,574. How many can wait at once with `Fibers` is up to the memory and the kernel ([more](#fibers-an-experiment)) | Nothing: it is still 1024 where you do not say |
| 0.13.0 | Without `Fibers`, `shutdown` could be back while a task still held the port that it had listened on | It waits until that is closed too | Nothing |
| 0.13.0 | On macOS a listener or a UDP socket at `::` that asked for any free port could get one that an IPv4 socket had already, and then heard nothing by IPv4 | It gets a port of its own | Nothing |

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
