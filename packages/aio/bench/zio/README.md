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

To compare versions of `aio`, name more of them, each with a Pion toolchain of its own if it needs one (a directory or
a commit of Pion). Each has four rows: `NAME-st` (one core) and `NAME-mt` (all cores), and `NAME-epoll-st` and
`NAME-epoll-mt`, the same programs where the system refuses io_uring (`no_uring.c`), as in most containers. Leave out with
`--rows` what you do not need. A name must not begin with another runtime's and a dash, as `zio-` or `go-` do: `table.py`
tells by that whose row it is.

```sh
./build.sh tree old=/some/packages/aio new=/other/packages/aio@/some/pion-toolchain
python3 suite.py tree run.log --rows '^(old|new|zio|go)(-|$)'   # only these rows, which takes less time
python3 table.py run.log --compact old,new --others zio,go      # side by side, and how much faster new is
```

For `sleep`, versions with `Io::start` have two more rows, `NAME-start-st` and `NAME-start-mt`.
Use `--compact old,new,new-start --others zio,zio-main` to see both calls side by side.

`table.py` takes the logs of several machines at once. A cell is then the median of their medians, but how much faster
one is than another is worked out within each machine first. So compare versions in one run, not with a table of
another day: GitHub gives you other processors each time.

## On one core it depends on the processor

Who passes messages faster on one core is not one answer. zio takes the lock of a channel for every message, also when all
tasks run on one thread. A channel of `aio` that only one thread uses takes none, but `aio` executes more instructions for
each message. And what a lock costs, though nobody else wants it, differs by a factor of three. So where it is cheap zio is
ahead, and where it is dear `aio` is, with the same programs. This is how many times faster than zio 0.20.1 `aio` at
`337040e` was with one core, on 31 machines from GitHub in one run:

| | EPYC 9V74 (8) | EPYC 7763 (14) | EPYC 9V45 (3) | Xeon 6973P-C (1) | Xeon 8573C (5) |
|---|---|---|---|---|---|
| one `lock cmpxchg`, ns | 2.1 | 2.4 | 4.7 to 5.6 | 4.7 | 6.2 |
| 1 pair | 0.89 | 0.78 | 1.54 | 1.52 | 1.54 |
| 100 pairs | 0.94 | 0.86 | 1.29 | 1.46 | 1.41 |
| fan_in | 0.46 | 0.45 | 1.22 | 1.18 | 1.21 |
| fan_out | 0.89 | 0.86 | 1.11 | 1.14 | 1.17 |

A table over all machines hides that, and moves with the machines that GitHub happens to give. So never compare two
versions by such tables of two runs, and look at each kind of processor for itself:

```sh
python3 table.py *.log --by-cpu aio   # aio against the best row of zio, a column for each kind of processor
```

## What is the same, and what is not

- `bench.py` runs unchanged: `suite.py` loads it, puts rows into its lists and writes down every single result. Order,
  arguments and time limits are its own. Rounds are run one by one, so that a long run can be ended between two.
- The programs in `pion/` do what the others do: as many tasks, queues as long, buffers as large, the same work for each
  item, and the clock starts once the `Io` is open. They use tasks and direct calls only, no `Batch`.
- `zig-0.17.patch` is the only change to their programs: zio 0.20 calls an error `Closed` that was `ChannelClosed`.
- zio is built for `x86-64-v3`, so that one build runs on every machine (`ZIG_CPU=native` for its default). The others
  and `aio` are built as they come, for any x86-64.
- `http` has no Asio or Photon: they have no such program there.
- A Pion toolchain needs a newer C library than Ubuntu 22.04 has. There, `suite.py` starts the programs in `pion/` with the
  one of the machine that built them. The others use the system's.
- A cell that takes longer than 3 s is run three times, not nine, and the table says so.

## Whether a loss would show

Not everywhere, and not with everybody:

| | |
|---|---|
| `sleep` | `NAME` calls `io.concurrent` and discards the Future. `NAME-start` calls `io.start`, like zio's group call with no result. Only that call differs. `aio`, zio and Asio count the tasks that ran. Go, Tokio and Photon only wait for them. |
| `queue_ping_pong` | The number that goes to and fro ends the run: without it a pair waits for ever, and there is no result. `aio` counts too. |
| `fan_in-cpu`, `fan_out-cpu` | The checksum would be another one. `suite.py` compares it between all rows and leaves out a wrong one. |
| `fan_in`, `fan_out` | Only with `aio`, which counts. Without work the checksum is 0 for everybody, whatever arrived. |
| `lat`, `many`, `pipe`, `recv1`, `recv8` | The client ends only once it has all its bytes. It does not look at what they are. |
| `send1`, `send8` | No. The client counts what it wrote, not what the server read. |
| `http` | `wrk` counts the answers. What it says of errors is in the log. |
