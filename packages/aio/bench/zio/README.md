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
| not shuffled | the one program that everybody else gets, whose functions stand in the order in which they came |
| B is faster by | how far the middle ones lie apart, and between what that lies nineteen times in twenty |
| against itself | what the same run gives for no change at all: half of the layouts of a side against the other half |
| a † behind the number of machines | only one or two of this kind: how much two of them differ is not in the numbers, so take it for a hint |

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

## On one core it depends on the processor

Who passes messages faster on one core is not one answer. zio takes the lock of a channel for every message, also when all
tasks run on one thread. A channel of `aio` that only one thread uses takes none, but `aio` executes more instructions for
each message. And what a lock costs, though nobody else wants it, differs by a factor of three:

| | EPYC 9V74 | EPYC 7763 | EPYC 9V45 | Xeon 6973P-C | Xeon 8573C |
|---|---|---|---|---|---|
| one `lock cmpxchg`, ns | 2.1 | 2.4 | 4.7 to 5.6 | 4.7 | 6.2 |

So the dearer it is, the further `aio` is ahead. How far is being measured anew, since the table that stood here was of
an old version (`337040e`). Until it is back, ask for it:

```sh
python3 compare.py zio main "1 pair,100 pairs,fan_in,fan_out" --github
```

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
