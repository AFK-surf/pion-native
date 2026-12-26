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
a commit of Pion). Each becomes two rows, `NAME-st` (one core) and `NAME-mt` (all cores). A name must not begin with
another runtime's and a dash, as `zio-` or `go-` do: `table.py` tells by that whose row it is.

```sh
./build.sh tree old=/some/packages/aio new=/other/packages/aio@/some/pion-toolchain
python3 suite.py tree run.log --rows '^(old|new|zio|go)(-|$)'   # only these rows, which takes less time
python3 table.py run.log --compact old,new --others zio,go      # side by side, and how much faster new is
```

`table.py` takes the logs of several machines at once. A cell is then the median of their medians, but how much faster
one is than another is worked out within each machine first. So compare versions in one run, not with a table of
another day: GitHub gives you other processors each time.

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
| `sleep` | `aio`, zio and Asio count the tasks that ran. Go, Tokio and Photon only wait for them. |
| `queue_ping_pong` | The number that goes to and fro ends the run: without it a pair waits for ever, and there is no result. `aio` counts too. |
| `fan_in-cpu`, `fan_out-cpu` | The checksum would be another one. `suite.py` compares it between all rows and leaves out a wrong one. |
| `fan_in`, `fan_out` | Only with `aio`, which counts. Without work the checksum is 0 for everybody, whatever arrived. |
| `lat`, `many`, `pipe`, `recv1`, `recv8` | The client ends only once it has all its bytes. It does not look at what they are. |
| `send1`, `send8` | No. The client counts what it wrote, not what the server read. |
| `http` | `wrk` counts the answers. What it says of errors is in the log. |
