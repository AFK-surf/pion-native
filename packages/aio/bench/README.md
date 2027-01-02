# Measuring `aio`

The programs behind the numbers in the package's README. Linux only but for `small`, `fair` and `locked`, and everything stays on `127.0.0.1`.
[`tables/`](#the-tables-of-the-readme) makes the README's tables of an echo server and of reads and writes of a file.
[`zio/`](zio/README.md) runs the benchmarks of another library, zio, with `aio` beside Go, Tokio, Asio and Photon.
What tells which of two versions of `aio` is faster is there, too: `zio/compare.py`.
[`http-arena/`](http-arena/README.md) runs HttpArena, a comparison of HTTP servers, with one on `aio` among them.
[`small/`](#a-few-small-tasks) is for a few small tasks at a time, [`steady/`](#a-server-that-is-half-idle) for a server that is half idle, and
[`fair/`](#who-waits-for-how-long) tells who waits for how long, and [`locked/`](#a-call-made-with-a-lock) what a call costs that is made with a lock.

```sh
./run.sh                 # builds all five programs, then one short round at 100 connections
./run.sh 5000 5 0 1      # 5000 connections, 5 seconds, server on CPU 0, clients on CPU 1
```

- **`srv.c`**: echo servers.
  - `poller`: `epoll` by hand, on one thread or as many as `THREADS` says. `uring`: io_uring by hand. `uring-ms`: the same with multishot receives.
  - `pkg-uring`, `pkg-epoll`, `pkg-threads`, `pkg-single`: a `Batch` with `recv`. `all-uring`, `all-epoll`: with `recv_all`.
  - `dir`: a thread for each connection and direct calls, which is what a program with one task a connection does.
- **`load.c`**: starts the server, connects, sends 64 bytes on each connection, waits for the answer and sends again.
  `RATE=20000` sends that many requests a second instead of as many as it can, with `UNEVEN=1` some of them close together and
  some far apart, as from people who know nothing of each other.
  `HOT=1` lets only half of the clients go on talking, those that one thread of the server has; with `HOT=3` it is any half,
  drawn by `SEED`.
- **`file.c`**: reads of one file. `pread` (blocking, one thread for each read under way), `uring` (by hand),
  `pkg-direct`, `pkg-uring`, `pkg-epoll`, `pkg-single`, `pkg-threads`. With `write` in place of `rand`, `pread` writes, with `pwrite`.
- **`send.c`**: several tasks that send on one connection at once, with a lock of the program around each `send` or without.
  `send fibers 1 100 2000 200 lock`: 100 tasks of `Fibers` on one core, 2000 times 200 bytes each. It prints the time for each.
- **`names.c`**: tasks that ask for the size and the times of a file again and again (`stat_file`), each of one of its own. With `open` behind it
  they open and close it to read, with `write` to write, and with `make` they make one and delete it.
  `names auto 4 64 1000 /var/tmp`: 64 tasks on four cores for a second, with files that it makes in that directory. It prints how many a
  second are done, the processor time for each, and how late a task beside them was that sleeps for 1 ms again and again. With `/proc` instead of a directory it asks for what no system tells from memory, and so measures the threads that do it for the tasks.

`load` prints requests a second, the median and the 99th percentile, the server's CPU load, its CPU time for a
request, TCP segments and late acknowledgements for a request, its memory, page tables and threads, and after how many
milliseconds half and all of the connections had their first answer, how many had one when the measuring began (`in`), how
many got none while it lasted (`none`), the slowest answer, and how often a thread of the server went to sleep for a request. The last five
tell who is at the limit: the clients' CPU load and their CPU time for a request, for how long they could have gone on but had to wait for a CPU
(`clients-wait%`), and how much nobody used of the clients' CPUs (`clients-idle%`) and of the server's (`idle%`). As many requests as get answered says what the server
can do only where nothing is left of its CPUs. Where a single thread of clients runs on one of these and its load and its waits make 100% together, it says how the
system shares the CPUs out. `HOLD=30000` lets nobody ask twice until everybody was
answered once, or 30 s are over: without it a server that takes its clients slowly is measured with fewer of them. `file` prints MB/s, reads a second and CPU time for
a read; the three numbers behind them (system calls, instructions in the program and in the kernel) are -1 where `perf`
is not allowed.

Compare only numbers of the same run on the same machine, with server and clients on CPUs of their own that share no
core, and repeat: on a busy machine two runs of one program differ by more than most of the differences here.
Backends change with the kernel: before 6.14 io_uring's reads ahead cost more. On >700 busy connections, `Fibers` and `Auto` probe whether grouping pays during the first ~0.1–0.3 s per thread (then hold with exponential backoff from 8 s, re-probing early if ready depth grows >1.5× while in one line), so measure steady state after warmup.

## The tables of the README

`tables/` measures an echo server and 4 KB of a file at random places: written in Pion with `Auto`, `Fibers`, `Threads` and as a `Batch`, in C by hand
(`poller` of `srv.c`, `pread` of `file.c`), and in Zig on its own `std.Io` (`std_io.zig`), once with the newest release and once with a version that is not
released yet, since only that has an `Evented` that compiles on Linux. `run.sh` goes through all of it in another order each round.

```sh
tables/build.sh /tmp/built path/to/pionc             # x86-64. It fetches both versions of Zig
tables/run.sh /tmp/built 3 /tmp/data.bin > one.log   # three rounds, some 12 minutes, on a machine with four processors and nothing else to do
ONLY=file tables/run.sh /tmp/built 4 /tmp/data.bin > files.log   # more rounds of a part: `file`, or the server on `one` core or on `two`
python3 tables/table.py one.log another.log          # the tables, from as many machines as there are. `zh` behind that: in Chinese
```

What the README has of Linux was measured on 1 January 2027 with the code of 0.15.10 and Pion 0.4.6, but for the HTTP servers of run 53099246813, which are of Pion 0.2.1, and for `recv_all` with Linux 6.12. The
machines are GitHub's, with four processors, and GitHub keeps what they printed for 90 days.

| In the README | Run | Machines, and rounds on each |
| --- | --- | --- |
| The echo server on one core, `Batch` | [53097960754](https://github.com/AFK-surf/pion-native/actions/runs/53097960754) | two for each kernel, three rounds |
| The echo server on two cores | the same and [53100321106](https://github.com/AFK-surf/pion-native/actions/runs/53100321106) | four for each kernel, three or five rounds |
| 4 KB of a file | 53100321106 alone, since the first run has no `direct` with `cores=1` | two for each kernel, four rounds |
| Small tasks; several tasks that send on one connection | [53100489642](https://github.com/AFK-surf/pion-native/actions/runs/53100489642) | three for each kernel; 41 or 42 rounds, and five |
| A group of its own around a call | [53130228527](https://github.com/AFK-surf/pion-native/actions/runs/53130228527) | two for each kernel, three rounds |
| HTTP against C by hand | [53099246813](https://github.com/AFK-surf/pion-native/actions/runs/53099246813) | four, six rounds of 3 s |
| An `Io` for each thread, against servers by hand | [53131370722](https://github.com/AFK-surf/pion-native/actions/runs/53131370722) for the echo server, [53117662350](https://github.com/AFK-surf/pion-native/actions/runs/53117662350) for HTTP | four for each, eight rounds of 1.5 s, and fourteen of 2 s |
| netbench alone, and beside programs that compute | [53097967231](https://github.com/AFK-surf/pion-native/actions/runs/53097967231), [53104418228](https://github.com/AFK-surf/pion-native/actions/runs/53104418228) | two for each row |
| zio, Go and Tokio | [53098383802](https://github.com/AFK-surf/pion-native/actions/runs/53098383802), [53099769812](https://github.com/AFK-surf/pion-native/actions/runs/53099769812), [53100909637](https://github.com/AFK-surf/pion-native/actions/runs/53100909637) | four for each row |

`tables/table.py` writes the first three again from the `rows.log` of these runs, [`http-arena/compare.py`](http-arena/README.md#after-a-change-to-aio) and [`zio/compare.py`](zio/README.md) the
numbers of theirs. A round in which a server gave no answer is left out, and `table.py` says how many there were: none.

With an `Io` for each thread the servers are the other ones, with `cores=1`, `share_port=true` and two threads, as [the README writes it](../README.md#an-io-for-each-thread). Of the HTTP run the log has no numbers:
they are in its files `apart-m1` to `apart-m4`, which GitHub keeps for seven days.

## A few small tasks

`small CORES MS` measures `io.all` with 1, 2, 4 and 16 tasks that compute for 0, 2, 5 and 12 µs each, and prints how long the
whole call takes, in ns. With more than one core it also has two tasks answer each other from two threads where nothing else
lies. It runs on Linux, macOS and Windows. The program takes the `aio` it lies in, so to measure another version copy `small`
into the `bench` of that one.

```sh
pionc build --release -o /tmp/old OLD/packages/aio/bench/small
pionc build --release -o /tmp/new NEW/packages/aio/bench/small
python3 small/compare.py 300 old=/tmp/old new=/tmp/new again=/tmp/old   # 5 minutes, in µs
```

## A server that is half idle

With as many requests as a server can answer, its threads never have nothing to do, so nobody sees what they spend on looking for
something. `steady PORT CORES KIND TURNS` is a server for a fixed rate: `here` computes in the connection's own task, `task` starts one for each request,
`all` has four compute at the same time (`io.all`). What counts there is the processor time for a request. And two cells ask as fast as they get
answers, since a rule that is good at a fixed rate may be bad where all threads are busy: one of them took 4% of the answers. What the server can do tells the one with two
threads of clients, where nothing is left of the four CPUs. With a single one, on a CPU that a thread of the server wants too, up to half of a CPU may be left while that one
waits for its turn: a change took 5 to 8% of the answers from that cell on some machines, and none once the clients had a CPU to themselves.

```sh
cc -std=gnu11 -O2 load.c -lpthread -lm -o /tmp/load
pionc build --release -o /tmp/old OLD/packages/aio/bench/steady
pionc build --release -o /tmp/new NEW/packages/aio/bench/steady
python3 steady/compare.py 300 /tmp/load old=/tmp/old new=/tmp/new again=/tmp/old   # 5 minutes, four CPUs
```

## Who waits for how long

All of the above count what gets done, and that may stay as it is while one task waits for a second: when 8 tasks on one core only took values out of a queue, 1 µs of work for
each, whoever slept for 1 ms beside them went on up to 0.3 s late, and with the rule that changed that 37 ms, with as many values a second. So `fair CORES WAY US TASKS MS BETWEEN`
has TASKS tasks compute for US µs at a time and call the library in between, for MS ms. It prints how long somebody waited, and how many pieces the task with the fewest and the one with
the most got done.

| WAY | What each task does between two pieces | Whose wait it is |
| --- | --- | --- |
| `recv`, `try_recv`, `take`, `send`, `try_send`, `put` | that call, on a `Channel` where there is always a value, or room | One more task sleeps for 1 ms again and again: how late does it go on? |
| `bound` | `recv`, inside `aio::on_one_thread` | the same |
| `none` | nothing | the same |
| `locked` | `io.read_at`, 100 bytes of a file that is in memory: it has a `Mutex` of its own for that and for the piece | the same |
| `mutex`, `lock` | wants the one `Mutex` or `aio::Lock` that they all have, and computes while it has it | that of each, for the lock |
| `pool` | wants one of a few values in a queue, computes and puts it back | that of each, for a value |
| `room` | wants room in a queue for a few, computes and takes one out | that of each, for room |
| `ask` | asks over the one connection that they all share. At its other end a task for each question computes and answers | that of each, for its answer |
| `box` | the same, but at each end one task sends for all others: they leave what they have in a list | the same |

`ask` and `box` stand for all that has many requests under way on one connection, on both sides of it: HTTP/2, an RPC protocol, the client of a database. Either each task sends by itself or one
sends for all, and what decides about both is how often the system is asked to send: all that many tasks have at the same time can go in one call, or in one for each. So for these two ways
`compare.py` prints that too (`sends for a piece`; each piece has a question and an answer, and a single one under way takes 2). It hardly depends on the machine. A row is in bold there if a
version asks more than twice as often as the first one, and the exit code is 1 if it does by the middle of all rows of a way with as many cores. All other ways here have no connection, and
`load.c` and `http-arena` have one task for each: so nobody saw it when each message went by itself, twice, and half to a tenth as much got done. A version from before there were these two needs
this `fair` in its `bench`.

`compare.py` goes through pieces of 1 µs to 10 ms, 1, 2 and 4 cores and up to 32 tasks for each core, with each version, and with a thread for each task as well. In bold is where
somebody waited for more than 0.1 s, and for more than twice as long as with threads. A row where a run failed says so and does not count for that version, and the exit code is 1 then. With
`Fibers` more can get done than CORES do: a task that holds up others goes on beside them, on a thread of its own. It runs on Linux, macOS and Windows, and wants a machine that has nothing else to do.
Take two rounds or more, and go by how many rows are in bold, beside how many that are for the same version a second time. The longest wait of a row was more than twice as long, or less than
half as long, that second time in 55 of 360 rows of a single round, and in 5 of 84 by the middle of two.

```sh
pionc build --release -o /tmp/old OLD/packages/aio/bench/fair
pionc build --release -o /tmp/new NEW/packages/aio/bench/fair
python3 fair/compare.py 200 recv,mutex old=/tmp/old new=/tmp/new again=/tmp/old   # two rounds, some 4 minutes
python3 fair/compare.py 200 ask,box old=/tmp/old new=/tmp/new again=/tmp/old      # many tasks on one connection: the exit code says whether what they send still goes together
```

## A call made with a lock

What writes to a log has a `Mutex` while it does so, and what shares a connection has one too. Mostly nobody else wants it, and the call has its answer at once.
`locked CORES MS FILE` prints what such a call takes, in ns, with that lock and without it: 100 bytes of a file in memory, read and written, and 100 bytes sent on a TCP
connection, and sent and received. Three other tasks sleep for 1 ms again and again. It makes FILE and deletes it in the end. A task must not pay for the others there: with
`PION_AIO_TASKS=fibers` a lock once made each of these calls up to 40 times slower. It runs on Linux, macOS and Windows.

```sh
pionc build --release -o /tmp/locked packages/aio/bench/locked
PION_AIO_TASKS=fibers /tmp/locked 4 300 /tmp/locked.dat
PION_AIO_TASKS=threads /tmp/locked 4 300 /tmp/locked.dat
```
