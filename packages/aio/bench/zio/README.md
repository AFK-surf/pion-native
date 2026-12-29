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

On 27 December 2026 [we ran](https://github.com/AFK-surf/pion-native/actions/runs/52123198132) zio 0.20.1 (Zig 0.17.1) and `aio` 0.14.0
(Pion 0.2.1) on the same GitHub x86-64 machines, with Linux 6.8 and 7.0. The `aio` package at `12a5ce5c` was identical
to the release. We chose `Backend::Fibers` explicitly (at 0.14.0 `Backend::Auto` still gave each task a thread of its own; Linux, macOS and Windows now default `Auto` to `Fibers`).

```sh
python3 compare.py zio 12a5ce5cc1332e14f6846154b97602afec7f329f all --github --machines 24 --at-once 9
```

Each of the [17 workloads](#what-each-cell-does) ran on one core and on all four. For `spawn` and `sleep` we show both
`io.start` (like zio's `group.spawn`, it gives no result) and `io.concurrent` (it returns a Future). Of 240 jobs, 239 ran
the benchmarks. [One timed out downloading the programs](https://github.com/AFK-surf/pion-native/actions/runs/52123198132/job/161173020451),
so GitHub marked the run `cancelled`. That leaves 23 machines each for `send1` and `send8` and 24 for the rest.

On each machine we took the median of 16 layouts per side for tasks and channels, 2 to 8 for TCP and 2 for HTTP.
The table gives the geometric mean of the ratios on each kind of processor. +100% means `aio` gets twice as much
done in the same time, −50% half as much. **Bold** marks a loss. ≈ means the 95% interval includes zero or the
difference is no larger than one side's [difference from itself](#which-of-two-versions-is-faster). Parentheses give
the estimate and machine count where we had fewer than three machines. The Xeons 8370C and 6973P-C never reached three.

| cell | cores | EPYC 7763 | EPYC 9V74 | EPYC 9V45 | Xeon 8573C |
|---|---|---|---|---|---|
| `spawn`, `io.start` | one | **−4.1%** | +6.5% | +60% | +58% |
| `spawn`, `io.start` | all | +267% | +320% | +164% | +189% |
| `spawn`, `io.concurrent` | one | **−47%** | **−42%** | +13% | +3.2% |
| `spawn`, `io.concurrent` | all | +81% | +106% | +51% | +73% |
| `sleep`, `io.start` | one | +4.6% | +15% | +5.8% | +7.4% |
| `sleep`, `io.start` | all | +42% | +47% | +37% | +29% |
| `sleep`, `io.concurrent` | one | ≈ +3.1% | +13% | ≈ +4.2% | +5.3% |
| `sleep`, `io.concurrent` | all | +37% | +42% | +33% | +23% |
| `1 pair` | one | +30% | +31% | +141% | (+143%, 2) |
| `1 pair` | all | ≈ −0.9% | +3.0% | +24% | (+29%, 2) |
| `100 pairs` | one | +31% | +36% | +89% | (+106%, 2) |
| `100 pairs` | all | +18% | +12% | +9.5% | (+29%, 2) |
| `fan_in` | one | +14% | +17% | +220% | +195% |
| `fan_in` | all | +151% | +147% | +154% | +252% |
| `fan_out` | one | +20% | +38% | +47% | +50% |
| `fan_out` | all | +164% | +174% | +149% | +220% |
| `fan_in-cpu` | one | +5.4% | +5.6% | +4.1% | +3.7% |
| `fan_in-cpu` | all | +7.4% | +6.5% | +9.0% | +3.0% |
| `fan_out-cpu` | one | +1.2% | +1.4% | ≈ +0.4% | +0.9% |
| `fan_out-cpu` | all | +15% | +12% | +5.9% | +11% |
| `lat` | one | ≈ +0.8% | ≈ +0.4% | ≈ +1.4% | ≈ −0.5% |
| `lat` | all | ≈ +1.0% | ≈ +1.4% | ≈ +1.2% | +7.2% |
| `many` | one | ≈ +2.5% | ≈ −1.1% | ≈ −6.2% | **−2.8%** |
| `many` | all | ≈ +1.2% | ≈ −2.3% | ≈ −0.9% | ≈ −1.1% |
| `pipe` | one | ≈ +0.6% | ≈ −0.3% | ≈ +0.4% | ≈ +0.2% |
| `pipe` | all | ≈ +2.1% | ≈ +2.0% | ≈ +2.6% | +3.0% |
| `send1` | one | ≈ −0.8% | ≈ −0.2% | ≈ −2.1% | ≈ +0.2% |
| `send1` | all | ≈ −2.6% | ≈ −0.1% | ≈ −2.3% | ≈ −0.4% |
| `send8` | one | +6.0% | ≈ +0.4% | ≈ +1.8% | ≈ +1.6% |
| `send8` | all | ≈ −0.4% | ≈ −1.2% | ≈ −3.0% | ≈ −0.8% |
| `recv1` | one | ≈ +0.8% | ≈ −0.1% | ≈ +0.6% | ≈ +0.7% |
| `recv1` | all | ≈ −1.4% | ≈ +0.8% | ≈ +1.8% | ≈ −2.4% |
| `recv8` | one | ≈ −0.2% | ≈ −0.1% | ≈ −1.3% | ≈ +1.7% |
| `recv8` | all | **−7.5%** | ≈ −0.5% | ≈ −7.5% | ≈ −3.4% |
| `c128` | one | ≈ −3.9% | ≈ −1.7% | ≈ −5.8% | ≈ −2.1% |
| `c128` | all | ≈ +0.1% | +2.4% | ≈ −2.0% | ≈ +1.2% |
| `c512` | one | ≈ −1.0% | ≈ +1.2% | ≈ +6.2% | ≈ +7.8% |
| `c512` | all | +3.6% | +3.8% | ≈ +1.1% | +1.6% |

### Where `aio` trails zio

- On one core of the EPYC 7763, `io.start` falls 4.1% behind with `spawn`. With `io.concurrent`, which also gives back
  a Future, `aio` falls 47% behind on the 7763 and 42% on the 9V74.
- On one core of the Xeon 8573C, `many` falls 2.8% behind. Across all processors the interval includes zero.
- On four cores of the EPYC 7763, `recv8` (the server sends, eight clients receive) falls 7.5% behind. Across all
  processors it falls 5.1% behind. With `send1` (the server receives) the 1.4% gap shows up only when we take all
  the machines together.

For these network results we kept the pairs on each machine and combined all processor types, including the rare ones.
The rates are geometric means. The 95% intervals come from resampling both machines and layouts 500 times, as above.
The last column counts machines on which `aio` was slower. The mix of processors varies by workload.

| cell | cores | unit | zio | `aio` | difference | 95% interval | slower |
|---|---|---|---:|---:|---:|---:|---:|
| `recv8` | all | GB/s | 9.423 | 8.939 | **−5.1%** | −9.1 to −2.4% | 21/24 |
| `send1` | all | GB/s | 3.823 | 3.768 | **−1.4%** | −3.2 to −0.1% | 17/23 |
| `c128` | one | requests/s | 179,328 | 173,780 | ≈ −3.1% | −6.7 to +0.8% | 16/24 |
| `many` | one | messages/s | 124,852 | 122,940 | ≈ −1.5% | −4.6 to +0.9% | 16/24 |
| `send8` | all | GB/s | 9.381 | 9.275 | ≈ −1.1% | −4.2 to +0.7% | 15/23 |
| `c512` | all | requests/s | 200,308 | 206,104 | +2.9% | +1.2 to +4.1% | 1/24 |
| `pipe` | all | messages/s | 374,455 | 383,870 | +2.5% | +0.9 to +3.6% | 1/24 |
| `lat` | all | messages/s | 29,811 | 30,555 | +2.5% | +0.1 to +4.7% | 4/24 |

We also ran the same benchmarks with the functions in their usual order. On four cores with two tasks passing a message
back and forth (`1 pair`), `aio` trailed zio on **all 15 machines** with an EPYC 7763 or 9V74. On 12 of them that
`aio` program was slower than even the slowest of its 16 shuffled versions. We ran each version 101 to 149 times per machine.
The figures below compare throughput on the same machines. The last column counts losses with the usual order.

| cell | processor | median of 16 layouts | usual order | 95% interval for usual order | slower |
|---|---|---:|---:|---:|---:|
| `1 pair` | EPYC 7763 | ≈ −0.9% | **−21.4%** | −28.8 to −13.3% | 9/9 |
| `1 pair` | EPYC 9V74 | +3.0% | **−25.4%** | −29.6 to −20.3% | 6/6 |
| `100 pairs` | EPYC 7763 | +17.9% | +7.4% | +3.2 to +11.1% | 2/9 |
| `100 pairs` | EPYC 9V74 | +12.4% | ≈ +3.7% | −2.2 to +9.9% | 3/6 |

To get the intervals for the usual order we resampled machines, keeping each pair of programs together. We do not yet
know why [the order of the functions](#which-of-two-versions-is-faster) mattered so much here.

Of the 76 task and channel results with at least three machines, six changed the throughput ratio by more than 4%.
Besides these four, the other two were on the 7763. In the usual order `aio` led by 24% with `1 pair` on one core
and by 297% with `spawn` and `io.start` on four. In the eight network rows above, the difference moved by at most
about one percentage point.

### Go and Tokio

We last ran Go 1.27.5 and Tokio 1.52.3 on 26 and 27 December 2026 with these earlier builds of `aio`.

| cells | machines | layouts of each side on each of them | `main` | Pion |
|---|---|---|---|---|
| `spawn`, `sleep`, `fan_in-cpu`, `fan_out-cpu` | 24 | 16 | `d9488c54` | `1a85c58f` |
| `1 pair`, `100 pairs` | 48 | 16 | `d9488c54` | `1a85c58f` |
| `fan_in`, `fan_out` | 36 | 16 | `d9488c54` | `1a85c58f` |
| `lat`, `many`, `pipe`, `recv1`, `recv8` | 24 | 1 to 6 | `d9488c54` | `1a85c58f` |
| `send1`, `send8` | 24 | 2 or 3 | `720d1728` | `de69fb3e` |
| `c128`, `c512` | 72 | 1, on 48 of them 2 of `aio` | `720d1728` | `de69fb3e` |

The range runs from the kind of processor where `aio` did worst to the one where it did best. **Bold** means it was
slower on all of them. A single figure gives the result across all machines where no processor alone showed a clear
difference. The network tests here used all four cores.

| cell | cores | Go | Tokio |
|---|---|---|---|
| `spawn`, `io.start` | one | +1224 to +1851% | +290 to +513% |
| `spawn`, `io.start` | all | −32 to +16% | +95 to +234% |
| `spawn`, `io.concurrent` | one | +743 to +956% | +163 to +232% |
| `spawn`, `io.concurrent` | all | **−60 to −46%** | +13 to +54% |
| `sleep`, `io.start` | one | **−35 to −23%** | **−64 to −56%** |
| `sleep`, `io.start` | all | **−46 to −36%** | **−63 to −57%** |
| `sleep`, `io.concurrent` | one | **−36 to −24%** | **−64 to −57%** |
| `sleep`, `io.concurrent` | all | **−48 to −39%** | **−65 to −58%** |
| `1 pair` | one | +286 to +531% | +159 to +414% |
| `1 pair` | all | +167 to +213% | +300 to +432% |
| `100 pairs` | one | +125 to +320% | +70 to +237% |
| `100 pairs` | all | +43 to +112% | −5.6 to +48% |
| `fan_in` | one | +176 to +280% | +770 to +1679% |
| `fan_in` | all | +60 to +227% | +38 to +95% |
| `fan_out` | one | **−55 to −18%** | +41 to +307% |
| `fan_out` | all | +33 to +146% | +53 to +125% |
| `fan_in-cpu` | one | +1.2 to +14% | +2.1 to +6.7% |
| `fan_in-cpu` | all | −5.1 to +7.7% | +13 to +23% |
| `fan_out-cpu` | one | **−5.4 to −2.9%** | **−5.1 to −2.1%** |
| `fan_out-cpu` | all | **−11 to −7.9%** | −15 to +1.2% |
| `lat` | all | +5.9 to +13% | the same |
| `many` | all | +5.2 to +7.9% | the same |
| `pipe` | all | −1.9 to 0% | **−7.0 to −6.2%** |
| `send1` | all | −1.2 to +8.8% | 0 to +2.3% |
| `send8` | all | −7.4 to −1.8% | −8.0 to −3.8% |
| `recv1` | all | −6.3 to +0.9% | −4.9% |
| `recv8` | all | **−9.1 to −6.1%** | **−11 to −5.3%** |
| `c128` | all | +1.2 to +3.9% | −3.4 to +5.2% |
| `c512` | all | +3.6 to +6.6% | −2.1 to 0% |

- **`sleep` is where `aio` is furthest behind.** Each task has a stack of its own, ten thousand sleep at once, and most of the
  time goes into making new stacks. Go's `go` gives no result, as `io.start`: against that `aio` takes 1.3 to 1.5 times as long
  on one core and 1.6 to 1.9 times on all. Tokio's `spawn` gives a handle, as `io.concurrent`: 2.3 to 2.8 times as long on one
  and 2.4 to 2.9 times on all.
- With `fan_out` on one core Go gets 1.2 to 2.2 times as much done, and with `fan_out-cpu` on all cores 9 to 12% more.
- Many bytes through eight connections: Go sends (`recv8`) 7 to 10% more than `aio` and Tokio 6 to 13%. With `pipe` Tokio gets
  7% more done.

## On one core it depends on the processor

In the earlier comparison (`aio` at `d9488c54`, Pion at `1a85c58f`), zio took the channel lock for each message even
on one thread. An `aio` channel used by one thread took no lock. These are instructions per message from `callgrind`
with the functions in their original order. We have not repeated the counts for 0.14.0.

| | `1 pair` | `100 pairs` | `fan_out` | `fan_in` |
|---|---|---|---|---|
| `aio` | 571 | 594 | 311 | 242 |
| zio | 540 | 519 | 282 | 327 |

And what a lock costs, though nobody else wants it, differs by a factor of three:

| | EPYC 9V74 | EPYC 7763 | EPYC 9V45 | Xeon 6973P-C | Xeon 8573C |
|---|---|---|---|---|---|
| one `lock cmpxchg`, ns | 2.1 | 2.4 | 4.7 to 5.6 | 4.7 | 6.2 |

In the [0.14.0 run](#what-came-out), `aio` passed 30% and 31% more messages than zio with `1 pair` on one core of the
7763 and 9V74, and 141% more on the 9V45. Of these three processors the 9V45 had both the most expensive uncontended
lock and the largest lead for `aio`. Only two machines ran this test on the 8573C.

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
