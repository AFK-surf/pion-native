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
themselves. `--others` puts further ones beside the two: `go`, `tokio`, or commits of ours. `--github` needs `gh`, signed in
with the right to push here: it pushes a branch `tmp/zio-suite-...`, waits, fetches the results and deletes the branch. If
you stop it (Ctrl-C, or a SIGTERM), it cancels the run and deletes the branch as well. No job there takes longer than 3
minutes, and 12 of them run at a time (`--at-once`), since others need these machines too. Without `--github` everything
runs on this machine, which is good for a first look if nothing else runs there. `--help` names the cells and the rest.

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

Measured is `Backend::Fibers`, which a program has to choose: `Backend::Auto`, the default, still gives each task a thread of
its own. On one core and on all four of GitHub's machines, half of them with Linux 6.8 and half with 7.0, against zio 0.20.1
(Zig 0.17.1), Go 1.27.5 and Tokio 1.52.3, with [`compare.py`](#which-of-two-versions-is-faster), on 26 and 27 December 2026:

| cells | machines | layouts of each side on each of them | `main` | Pion |
|---|---|---|---|---|
| `spawn`, `sleep`, `fan_in-cpu`, `fan_out-cpu` | 24 | 16 | `d9488c54` | `1a85c58f` |
| `1 pair`, `100 pairs` | 48 | 16 | `d9488c54` | `1a85c58f` |
| `fan_in`, `fan_out` | 36 | 16 | `d9488c54` | `1a85c58f` |
| `lat`, `many`, `pipe`, `recv1`, `recv8` | 24 | 1 to 6 | `d9488c54` | `1a85c58f` |
| `send1`, `send8` | 24 | 2 or 3 | `720d1728` | `de69fb3e` |
| `c128`, `c512` | 72 | 1, on 48 of them 2 of `aio` | `720d1728` | `de69fb3e` |

So with tasks the middle one of 16 layouts counts on each machine. With a network there was time for a few only, and what is
said there rests on the number of machines.

How much more `aio` gets done in the same time than zio ([what each cell does](#what-each-cell-does)): +100% is twice as much,
−50% half as much. **Bold** is where it is slower. ≈ is where the machines do not tell who is faster, or no more than a side
differs from itself: up to 4% with `spawn`, 2.5% with other tasks, 7% with a network. In brackets, with their number, stand
kinds of which only one or two machines came: a hint, no result. The Xeons 8370C and 6973P-C came too seldom for a column.

| cell | cores | EPYC 7763 | EPYC 9V74 | EPYC 9V45 | Xeon 8573C |
|---|---|---|---|---|---|
| `spawn`, `io.start` | one | **−4.1%** | +8.2% | +57% | +60% |
| `spawn`, `io.start` | all | +269% | +354% | +170% | +189% |
| `spawn`, `io.concurrent` | one | **−47%** | **−41%** | +12% | +4.2% |
| `spawn`, `io.concurrent` | all | +77% | +109% | +58% | +68% |
| `sleep`, `io.start` | one | ≈0 | **−1.2%** | ≈0 | ≈ −0.5% |
| `sleep`, `io.start` | all | +37% | +36% | +33% | +22% |
| `sleep`, `io.concurrent` | one | **−1.4%** | **−2.6%** | ≈ −1.1% | **−2.5%** |
| `sleep`, `io.concurrent` | all | +32% | +31% | +28% | +16% |
| `1 pair` | one | +28% | +26% | +130% | +145% |
| `1 pair` | all | **−6.9%** | **−2.8%** | +18% | +21% |
| `100 pairs` | one | +22% | +24% | +73% | +104% |
| `100 pairs` | all | +4.2% | +1.4% | +1.7% | +24% |
| `fan_in` | one | **−15%** | **−11%** | +128% | +136% |
| `fan_in` | all | +119% | +120% | +126% | +231% |
| `fan_out` | one | +2.7% | ≈0 | +27% | +35% |
| `fan_out` | all | +132% | +119% | +127% | +200% |
| `fan_in-cpu` | one | +5.9% | +5.3% | +4.1% | +3.8% |
| `fan_in-cpu` | all | +5.2% | +6.5% | +8.0% | +1.2% |
| `fan_out-cpu` | one | ≈0 | (0%, 1) | ≈0 | ≈0 |
| `fan_out-cpu` | all | +12% | (+8.9%, 1) | +6.4% | +10% |
| `lat` | one | ≈ +2.0% | ≈ +1.0% | ≈ +1.0% | ≈ +2.0% |
| `lat` | all | ≈0 | ≈ +1.5% | ≈ +1.3% | +6.2% |
| `many` | one | ≈0 | ≈ −3.3% | ≈ −5.2% | **−3.5%** |
| `many` | all | ≈ −1.1% | ≈ −2.2% | ≈ −2.5% | ≈0 |
| `pipe` | one | ≈ +1.4% | ≈0 | ≈ −0.7% | ≈ −0.7% |
| `pipe` | all | +2.6% | +2.5% | +3.1% | ≈ +2.5% |
| `send1` | one | ≈ −2.8% | ≈0 | ≈ −2.6% | ≈ +0.9% |
| `send1` | all | ≈ −1.0% | ≈0 | ≈ −2.8% | ≈0 |
| `send8` | one | ≈ +1.9% | ≈ +2.5% | ≈ +5.1% | ≈0 |
| `send8` | all | ≈ +0.9% | ≈ −1.0% | ≈ −4.3% | **−3.1%** |
| `recv1` | one | ≈ +2.9% | ≈ −2.8% | (−1.3%, 2) | ≈ +4.9% |
| `recv1` | all | ≈ +2.2% | ≈ +2.2% | (+1.4%, 2) | ≈ +2.2% |
| `recv8` | one | ≈ +1.6% | ≈0 | (0%, 2) | ≈ +0.6% |
| `recv8` | all | ≈ −5.2% | ≈ −8.2% | (−5.9%, 2) | ≈ −4.7% |
| `c128` | one | ≈ +1.8% | ≈0 | ≈ −5.4% | ≈ −3.6% |
| `c128` | all | ≈ +1.2% | +3.1% | ≈ −0.7% | ≈ −1.0% |
| `c512` | one | ≈ +0.7% | ≈ +0.8% | ≈ +3.5% | ≈ +6.2% |
| `c512` | all | +4.1% | +4.6% | ≈ +1.7% | ≈ +1.4% |

All machines together, whatever their processor, tell a little more:

- `many` on one core: 2.8% behind zio (between 0.6 and 7.0%), on 19 of 24 machines.
- `recv8` on all cores: 6.0% behind (2.8 to 10.3%), on 22 of 24.
- `c512` on all cores: 3.0% ahead (1.9 to 4.1%), on 65 of 72.
- `c128` on one core: behind on 43 of 72 machines, by 1.7% in the middle. That may as well be none (4.5% behind to 0.9% ahead).

Where `aio` is behind zio:

- **`fan_in` on one core, on the EPYC 7763 and 9V74, by 15 and 11%**, though it executes a quarter fewer instructions there.
  Why is not known.
- **`spawn` with `io.concurrent` on one core, on the same two, by nearly a half.** That is not the same work, since zio's
  `group.spawn` gives no result. `io.start` does not either, and is 4% behind on the 7763 alone.
- `1 pair` on all cores, again on these two, by 7 and 3%.
- `sleep` on one core, by 1 to 3%: with `io.concurrent` on three of the four, with `io.start` on the 9V74 alone.
- `recv8` on all cores and `many` on one, as above, and `send8` on all cores by 3% on the Xeon 8573C.

The same against Go and Tokio, from the kind of processor where `aio` does worst to the one where it does best. **Bold** is
where it is certainly slower on all of them. One number alone is that of all machines together, where no kind tells by itself.
With a network these two only ran on all cores:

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
  and 2.4 to 2.9 times on all. zio, which also gives each task a stack, takes as long as `aio` on one core and longer on all.
- With `fan_out` on one core Go gets 1.2 to 2.2 times as much done, and with `fan_out-cpu` on all cores 9 to 12% more.
- Many bytes through eight connections: Go sends (`recv8`) 7 to 10% more than `aio` and Tokio 6 to 13%. With `pipe` Tokio gets
  7% more done.

The programs that nobody shuffled, which is what everybody else gets, ran beside the others. With tasks what they say lies
within 4% of the first table, but for five of its 78 entries: `spawn` four times, by up to 11%, and `fan_in` on one core of the
9V74, where they are 6% behind zio instead of 11. With HTTP they are 2.8% behind on one core with 128 connections (1.4 to 4.3%)
and 3.5% ahead with 512 (2.1 to 5.1%).

## On one core it depends on the processor

Who passes messages faster on one core is not one answer. zio takes the lock of a channel for every message, also when all
tasks run on one thread. A channel of `aio` that only one thread uses takes none. How many instructions both execute for each
message, counted with `callgrind` in the programs that nobody shuffled:

| | `1 pair` | `100 pairs` | `fan_out` | `fan_in` |
|---|---|---|---|---|
| `aio` | 571 | 594 | 311 | 242 |
| zio | 540 | 519 | 282 | 327 |

And what a lock costs, though nobody else wants it, differs by a factor of three:

| | EPYC 9V74 | EPYC 7763 | EPYC 9V45 | Xeon 6973P-C | Xeon 8573C |
|---|---|---|---|---|---|
| one `lock cmpxchg`, ns | 2.1 | 2.4 | 4.7 to 5.6 | 4.7 | 6.2 |

So the dearer it is, the further `aio` is ahead ([above](#what-came-out)): with `1 pair` by a quarter on the two where it is
cheap, and by more than twice on the 9V45 and the 8573C.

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

`io.start` is what `group.spawn` is, and Go's `go`: nobody can ask such a task for a result. `io.concurrent` gives a Future,
as Tokio's `spawn` gives a handle, and takes 1.4 to 1.9 times as long for that on one core. So in `spawn` and `sleep` hold
the rows with `io.start` against zio. In all other cells `aio` calls `io.start` too, but for the consumers of the four with
a queue of 256: each of them hands back a checksum, with zio in an array of the program, with `aio` in its Future.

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
