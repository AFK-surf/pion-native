# zio's own benchmarks, with `aio` beside them

[lalinsky/zio-benchmarks](https://github.com/lalinsky/zio-benchmarks) compares zio with Go, Tokio, Asio and
PhotonLibOS. This runs it as it is, at a fixed commit, and adds rows for `aio` with `Backend::Fibers`.

On Ubuntu 24.04 or newer, x86-64, with Rust from [rustup.rs](https://rustup.rs):

```sh
sudo apt-get install build-essential cmake curl git perl python3 wrk xz-utils zlib1g-dev
./build.sh tree base photon zio zio-main aio=../..   # 15 minutes or so
ulimit -n 65536
python3 suite.py tree run.log                        # 9 rounds, more than an hour
python3 table.py run.log --compact aio               # one line for each case
python3 table.py run.log                             # all rows, as bench.py prints them
```

These tables say who is much faster. Each program is linked once for them, and where its functions happen to lie then
makes up to a third of its time. What tells smaller differences is in the [next section](#which-of-two-versions-is-faster).

To have other versions of `aio` in the tables, name more of them, each with a Pion toolchain of its own if it needs one (a
directory or a commit of Pion). Each has four rows: `NAME-st` (one core) and `NAME-mt` (all cores), and `NAME-epoll-st` and
`NAME-epoll-mt`, the same programs where the system refuses io_uring (`no_uring.c`), as in most containers. Leave out with
`--rows` what you do not need. A name must not begin with another runtime's and a dash, as `zio-` or `go-` do: `table.py`
tells by that whose row it is.

```sh
./build.sh tree old=/some/packages/aio new=/other/packages/aio@/some/pion-toolchain
python3 suite.py tree run.log --rows '^(old|new|zio|go)(-|$)'   # only these rows, which takes less time
python3 table.py run.log --compact old,new --others zio,go      # side by side, and how much faster new is
```

For `sleep`, versions with `Io::start` have two more rows, `NAME-start-st` and `NAME-start-mt`: `NAME` calls `io.concurrent`
and discards the Future, `NAME-start` calls `io.start`. Only that call differs.
Use `--compact old,new,new-start --others zio,zio-main` to see both calls side by side.

`table.py` takes the logs of several machines at once. A cell is then the median of their medians, but how much faster
one is than another is worked out within each machine first. `--by-cpu aio` gives each kind of processor a column.

## Which of two versions is faster

One command tells. It links each version 16 times, with its functions shuffled each time, runs all these programs by turns
on GitHub's machines and compares the middle ones:

```sh
python3 compare.py origin/main my-branch "1 pair,fan_in" --github   # 7 minutes
python3 compare.py zio main all --others go,tokio --machines 24 --github   # every cell: 50 minutes
```

A version is a commit, a directory (another `packages/aio`), `zio` or `zio-main`, both with io_uring as they choose by
themselves. `--others` puts further ones beside the two, such as `go`, `tokio` or commits of ours. Try just the affected
cells locally first (omit `--github`). Use `--show DIR` to read a table again. Save `all` on GitHub for the final comparison.

Our programs ask for `Backend::Fibers`. With `--auto` they ask for none, as most programs do. `--auto fibers` sets `PION_AIO_TASKS`, too. With one core
that is not the same as `Fibers` by name: another thread runs the tasks then, and one more may take them over.

With `--github`, sign in to `gh` with the right to push here. The same sources, toolchains and commands share a run for
24 hours, even across checkouts. Only the caller that pushes `tmp/zio-suite-...` deletes the branch and cancels the run
on Ctrl-C or SIGTERM. Each group runs on separate machines, odd numbers on `ubuntu-22.04` and even ones on
`ubuntu-latest` to cover both generations of system libraries. Each job has 3 minutes and up to 12 run at once (`--at-once`).

To fill gaps after a partial run, repeat the command with `--dir DIR` pointing to its results. To add machines,
raise `--machines` with that same directory. Only successful jobs count. For an independent set, use `--fresh` with a new
directory. `--help` lists the cells and options.

It prints a line for each cell, number of cores and kind of processor:

| Column | What it says |
|---|---|
| A, B | the middle one of the 16 layouts, with the fastest and the slowest in brackets |
| not shuffled | the one program that everybody else gets, whose functions stand in the order in which they came. That of zio is what `zig build` makes, but with a section for each function as the shuffled ones have it: without, 43 of its 655 functions lie elsewhere, and it is as fast |
| B is faster by | how far the middle ones lie apart, and between what that lies nineteen times in twenty |
| against itself | what the same run gives for no change at all: half of the layouts of a side against the other half |
| a † behind the number of machines | only one or two of this kind, or less than six where each ran a single layout of both sides: how much machines of one kind differ is hardly in the numbers then, so take it for a hint |

- **Two programs that were linked once each tell nothing about a small difference**, since every change moves all that lies
  behind it. One pair took 30 to 42% longer on the EPYC 9V74 as soon as a single function began at one of 8 places out of
  the 256 in a page.
- **Nothing smaller counts than what a version gives against itself.** More `--layouts` help the cells with tasks, and cost
  no more than the links. What helps TCP and HTTP, where a run takes seconds, is more `--machines`.
- **Each kind of processor stands for itself.** GitHub gives you other ones each time, so do not compare with a table of
  another day, and take no mean over kinds that disagree.
- **Gaps between the functions are not enough.** The linker can leave some at random (`--randomize-section-padding`), but
  that changes the distance between two functions by a hundred bytes or so: then all 16 share the luck of one order, and the
  table looks surer than it is. So the order is shuffled, too (`--shuffle-sections`). `compare.py` looks at each program
  and stops if these distances hardly change, or if more than a quarter of the functions stay behind the same one.
- **A layout can be made again**, since its number is the seed. For `b.23-st` in a log, with the same compiler, that is
  `ONLY=queue_ping_pong LAYOUTS=23 ./build.sh tree b=../..`. Then `python3 compare.py --differ tree` prints its checksum,
  which lies beside the logs for each program that ran.
- **What it does not move** is the code within a function, and where memory lies.

## What came out

On 1 January 2027 we ran `aio` 0.15.10 (commit `1df65c2b`, Pion 0.4.6) beside zio 0.20.1 (Zig 0.17.1), Go 1.27.5 and Tokio 1.52.3 on GitHub's
x86-64 machines with Linux 6.8 and 7.0. Each row was measured on four machines, and the programs that stand beside each other in it ran on the
same ones. +100% means that `aio` gets twice as much done in the same time, −50% half as much, and **bold** that it is behind.

### Tasks and channels

`aio` with `Backend::Fibers`, the middle one of 16 layouts on each machine ([the run](https://github.com/AFK-surf/pion-native/actions/runs/53098383802)):

```sh
V=1df65c2be481795e234a6e0a8417b6cb470f0b02@df6a9e964020692f7adae99fbf1f4fcbc715ed92   # of `aio` and of Pion
python3 compare.py zio $V "spawn,sleep,1 pair,100 pairs,fan_in,fan_out,fan_in-cpu,fan_out-cpu" --others go,tokio --machines 4 --minutes 1.5 --at-once 6 --github
```

Against zio on each kind of processor, of which there were one to three for a row. ≈ means that the 95% interval includes zero or that the difference is no larger than
one side's [difference from itself](#which-of-two-versions-is-faster). Against Go and Tokio from the machine where `aio` did worst to the one where it did best:

| cell | cores | EPYC 7763 | EPYC 9V74 | EPYC 9V45 | Xeon 8573C | Xeon 6973P-C | Go | Tokio |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `spawn`, `io.start` | one |  | **−12%** | +33% | +32% |  | +956 to +1527% | +207 to +489% |
| `spawn`, `io.start` | all |  | +330% | +162% | +209% |  | −40 to +18% | +71 to +281% |
| `spawn`, `io.concurrent` | one |  | **−48%** | **−11%** | **−18%** |  | +605 to +854% | +105 to +246% |
| `spawn`, `io.concurrent` | all |  | +129% | +56% | +90% |  | **−64 to −38%** | +2 to +100% |
| `sleep`, `io.start` | one |  | ≈ +11% | 0% | +10% |  | **−35 to −12%** | **−64 to −53%** |
| `sleep`, `io.start` | all |  | +54% | +41% | +52% |  | **−42 to −28%** | **−58 to −49%** |
| `sleep`, `io.concurrent` | one |  | ≈ +9% | **−1%** | +8% |  | **−35 to −13%** | **−64 to −54%** |
| `sleep`, `io.concurrent` | all |  | +50% | +37% | +46% |  | **−43 to −30%** | **−59 to −51%** |
| `1 pair` | one | +27% | +30% |  |  | +136% | +295 to +501% | +154 to +355% |
| `1 pair` | all | **−4%** | 0% |  |  | +28% | +207 to +221% | +309 to +359% |
| `100 pairs` | one | +27% | +38% |  |  | +97% | +136 to +287% | +69 to +203% |
| `100 pairs` | all | +15% | +23% |  |  | +29% | +48 to +136% | −5 to +49% |
| `fan_in` | one |  | ≈ −1% | +155% |  |  | +221 to +300% | +831 to +1888% |
| `fan_in` | all |  | +143% | +162% |  |  | +104 to +149% | +89 to +110% |
| `fan_out` | one |  | +33% | +52% |  |  | **−54 to −1%** | +44 to +443% |
| `fan_out` | all |  | +184% | +164% |  |  | +47 to +101% | +115 to +170% |
| `fan_in-cpu` | one | +6% | +6% | +4% |  |  | +1 to +14% | +2 to +7% |
| `fan_in-cpu` | all | +5% | +4% | +7% |  |  | −4 to +6% | +11 to +20% |
| `fan_out-cpu` | one | 0% | +1% | +1% | **−1%** |  | −6 to +8% | −6 to +2% |
| `fan_out-cpu` | all | +16% | +18% | +16% | +13% |  | **−12 to −5%** | −12 to +3% |

### Over the network

The same with one to three layouts on each machine, which is too few for a small difference, so here zio's column has the worst and the best machine as well
([the run](https://github.com/AFK-surf/pion-native/actions/runs/53099769812)). Go and Tokio had all four cores:

```sh
python3 compare.py zio $V "lat,many,pipe,send1,send8,recv1,recv8,c128,c512" --others go,tokio --machines 4 --minutes 1.5 --at-once 6 --github
```

| cell | cores | zio | Go | Tokio |
| --- | --- | --- | --- | --- |
| `lat` | one | −1 to +3% |  |  |
| `lat` | all | 0 to +10% | +4 to +13% | −1 to +6% |
| `many` | one | −2 to +2% |  |  |
| `many` | all | −1 to 0% | +5 to +16% | −2 to +4% |
| `pipe` | one | −3 to 0% |  |  |
| `pipe` | all | 0 to +3% | −3 to 0% | **−8 to −6%** |
| `send1` | one | −4 to +2% |  |  |
| `send1` | all | −2 to +1% | −1 to +7% | +1 to +4% |
| `send8` | one | 0 to +16% |  |  |
| `send8` | all | −2 to +1% | −5 to +1% | −8 to 0% |
| `recv1` | one | −5 to +2% |  |  |
| `recv1` | all | −3 to +8% | **−13 to −1%** | −11 to 0% |
| `recv8` | one | −2 to +4% |  |  |
| `recv8` | all | **−7 to −2%** | −11 to +1% | −7 to +4% |
| `c128` | one | −9 to +12% |  |  |
| `c128` | all | −5 to +5% | +1 to +7% | −5 to +5% |
| `c512` | one | 0 to +7% |  |  |
| `c512` | all | −2 to +2% | +1 to +5% | −4 to +2% |

### With `Auto`

An `Io` that is asked for nothing waits with epoll, and who opens a group runs none of its tasks: they are for another thread, so that
one can take over from it ([why](../../README.md#auto-or-fibers-by-name)). Against zio, which waits with io_uring, on four machines again
([the run](https://github.com/AFK-surf/pion-native/actions/runs/53100909637)):

```sh
python3 compare.py zio $V "spawn,sleep,1 pair,100 pairs,fan_in,fan_out,many,c128" --auto --machines 4 --minutes 1.5 --at-once 6 --github
```

| cell | cores | zio |
| --- | --- | --- |
| `spawn`, `io.start` | one | **−68 to −56%** |
| `spawn`, `io.start` | all | +95 to +156% |
| `spawn`, `io.concurrent` | one | **−78 to −62%** |
| `spawn`, `io.concurrent` | all | +63 to +105% |
| `sleep`, `io.start` | one | −3 to +20% |
| `sleep`, `io.start` | all | +48 to +78% |
| `sleep`, `io.concurrent` | one | −6 to +17% |
| `sleep`, `io.concurrent` | all | +47 to +75% |
| `1 pair` | one | +1 to +90% |
| `1 pair` | all | −5 to +31% |
| `100 pairs` | one | +2 to +69% |
| `100 pairs` | all | +15 to +49% |
| `fan_in` | one | **−39 to −32%** |
| `fan_in` | all | +117 to +167% |
| `fan_out` | one | −5 to +32% |
| `fan_out` | all | +189 to +270% |
| `many` | one | **−29 to −1%** |
| `many` | all | −10 to +3% |
| `c128` | one | **−9 to −6%** |
| `c128` | all | −1 to +4% |

### Where `aio` trails

- **Tasks that do nothing, on one core.** With `io.concurrent`, which also gives back a Future, it gets 11 to 49% less done than zio. With `io.start`, which like zio's `group.spawn` gives
  none, it is 12% behind on the EPYC 9V74 and a third ahead on the 9V45 and the Xeon 8573C.
- **Ten thousand tasks that sleep.** Each has a stack of its own, and most of the time goes into making new stacks. Go's `go` gives no result, as `io.start`: against that `aio` takes
  1.1 to 1.5 times as long on one core and 1.4 to 1.7 times on all. Tokio's `spawn` gives a handle, as `io.concurrent`: 2.2 to 2.8 times as long on one and 2.0 to 2.4 times on all.
- **One task that sends to a thousand.** On one core Go gets up to 2.2 times as much done, and on all cores 5 to 14% more where each of the thousand works on what it gets.
- **Two tasks that send a number to and fro on four cores**: 4% behind zio on the EPYC 7763.
- **The server sends.** To eight clients on four cores it gets 2 to 7% less out than zio, to a single one 1 to 13% less than Go.
- **Many small messages at once** (`pipe`): 6 to 8% less than Tokio.

With 0.14.0 it mattered how a program was linked: with its functions in their usual order `aio` got 21 to 25% less done with `1 pair` on four cores than in the middle of 16 other orders. Now
the program as everybody gets it takes at most 2% longer than that middle, in each row with tasks and channels.

## On one core it depends on the processor

In the earlier comparison (`aio` at `d9488c54`, Pion at `1a85c58f`), zio took the channel lock for each message even
on one thread. An `aio` channel used by one thread took no lock. These are instructions per message from `callgrind`
with the functions in their original order. We have not repeated the counts since.

| | `1 pair` | `100 pairs` | `fan_out` | `fan_in` |
|---|---|---|---|---|
| `aio` | 571 | 594 | 311 | 242 |
| zio | 540 | 519 | 282 | 327 |

And what a lock costs, though nobody else wants it, differs by a factor of three:

| | EPYC 9V74 | EPYC 7763 | EPYC 9V45 | Xeon 6973P-C | Xeon 8573C |
|---|---|---|---|---|---|
| one `lock cmpxchg`, ns | 2.1 | 2.4 | 4.7 to 5.6 | 4.7 | 6.2 |

So with `1 pair` on one core `aio` passes [27 and 30% more messages](#what-came-out) than zio on the 7763 and the 9V74, where such a lock costs least, and 136% more on
the Xeon 6973P-C, where it costs twice as much. With 0.14.0 it was 141% more on the 9V45.

## What is the same, and what is not

- `bench.py` runs unchanged: `suite.py` loads it, puts rows into its lists and writes down every single result. Order,
  arguments and time limits are its own. Rounds are run one by one, so that a long run can be ended between two.
- The programs in `pion/` do what the others do: as many tasks, queues as long, buffers as large, the same work for each
  item, and the clock starts once the `Io` is open. They use tasks and direct calls only, no `Batch`. The
  [next table](#what-each-cell-does) says which.
- The server in `pion/` takes as many clients as an `Io` can have tasks (`tasks=1048574`, which reserves no memory). The
  others have no limit of their own.
- `zig-0.17.patch` is the only change to their programs: zio 0.20 calls an error `Closed` that was `ChannelClosed`.
- zio is built for `x86-64-v3`, so that one build runs on every machine (`ZIG_CPU=native` for its default). The others
  and `aio` are built as they come, for any x86-64.
- `http` has no Asio or Photon: they have no such program there.
- A Pion toolchain needs a newer C library than Ubuntu 22.04 has. There, `suite.py` starts the programs in `pion/` with the
  one of the machine that built them. The others use the system's.
- A cell that takes longer than 3 s is run three times, not nine, and the table says so.

## What each cell does

| cell | | zio | `aio` |
|---|---|---|---|
| `spawn` | One task starts 10,000 that do nothing and waits for them. | `group.spawn` | `io.start`, and in a row of its own `io.concurrent` |
| `sleep` | The same, but each of them sleeps for 10 ms. | the same and `sleep` | the same and `io.sleep` |
| `1 pair`, `100 pairs` | Two tasks send a number to and fro through two queues of one place: 100,000 messages, of all pairs together. | `send` and `receive` of a `Channel` | `io.put` and `io.take` with a `Channel` |
| `fan_in`, `fan_out` | 1000 tasks put 100,000 numbers into one queue of 256 places and one takes them out, or one puts them in and 1000 take them out. | the same | the same |
| `fan_in-cpu`, `fan_out-cpu` | The same with 10,000 numbers, and whoever takes one out goes through 10,000 steps with it. | the same | the same |
| `lat` | A client sends 4 KiB and waits until they are back, 100,000 times. | `read` and `writeAll` of a stream | `io.recv` and `io.send` |
| `many` | 1000 clients do that with 64 bytes, 100 times each. | the same | the same |
| `pipe` | 64 clients do it with 64 bytes, 10,000 times each, 16 of them on their way at a time. | the same | the same |
| `send1`, `send8` | One client or eight send 8 GiB in all. The server only reads. | `read` | `io.recv` |
| `recv1`, `recv8` | The server only writes. One client or eight read 8 GiB in all. | `writeAll` | `io.send` |
| `c128`, `c512` | HTTP: `wrk` asks over 128 or 512 connections, and the answer is always the same one. | `read` and `writeAll` | `io.recv` and `io.send` |

Like `group.spawn` and Go's `go`, `io.start` gives no result. Compare zio with the `io.start` rows for `spawn` and `sleep`.
`io.concurrent` gives a Future, as Tokio's `spawn` gives a handle. In the `spawn` benchmark on one core, `io.concurrent`
took 1.4 to 1.8 times as long as `io.start`. Elsewhere `aio` uses `io.start` except for the consumers in the four tests
with a queue of 256. Each consumer returns a checksum. With zio it goes in an array, with `aio` in the Future.

## Whether a loss would show

Not everywhere, and not with everybody:

| | |
|---|---|
| `sleep` | `aio`, zio and Asio count the tasks that ran. Go, Tokio and Photon only wait for them. |
| `queue_ping_pong` | The number that goes to and fro ends the run: without it a pair waits for ever, and there is no result. `aio` counts too. |
| `fan_in-cpu`, `fan_out-cpu` | The checksum would be another one. `suite.py` compares it between all rows and leaves out a wrong one. |
| `fan_in`, `fan_out` | Only with `aio`, which counts. Without work the checksum is 0 for everybody, whatever arrived. |
| `lat`, `many`, `pipe`, `recv1`, `recv8` | The client ends only once it has all its bytes. It does not look at what they are. |
| `send1`, `send8` | No. The client counts what it wrote, not what the server read. |
| `http` | `wrk` counts the answers. What it says of errors is in the log. |
