# HttpArena, with `aio` among its entries

[HttpArena](https://github.com/http-arena/HttpArena) sends the same requests to many HTTP servers. `pion-aio/` is an entry
for it, of the type `engine`: HTTP/1.1 on `aio` with `Backend::Fibers`, the heads parsed by the package `http1`.
`run.sh` runs HttpArena's own scripts at a fixed commit, over this entry and twelve others by turns.

```sh
MODE=split ./run.sh > split.log     # a good two hours
MODE=shared ./run.sh > shared.log
python3 table.py split.log shared.log
```

It needs Linux on x86-64, four CPUs, sudo, Docker with BuildKit, git, curl and Python 3; GitHub's runners have all of that.
`PROFILES`, `ENTRIES` and `ROUNDS` make a run shorter, and `VALIDATE=1` has HttpArena check the answers of `pion-aio`
first. `table.py` takes the logs of several machines at once, each with a `MACHINE` name of its own.

**Compare only numbers of one run.** What HttpArena publishes comes from a machine with 64 cores and says nothing about
these, nor these about it.

## What is the same, and what is not

- No file of HttpArena is changed. `run.sh` adds the entry and two descriptions of a machine (`hosts/`).
- `shared` is HttpArena's `benchmark-lite.sh`: nothing is pinned. `split` gives the server CPUs 0 and 1 and the load
  generator 2 and 3. Where a core has two threads, as on GitHub's runners, each side then has one core.
- Profiles: `baseline` and `limited-conn` with 512 connections, `async` with 4096 (as HttpArena does on four CPUs),
  `latency-10k` and `latency-1m` with 1024. `pion-aio` takes no part in those with TLS, a database, compression,
  WebSocket, HTTP/2 or 3, large answers (`8gbit`) or a million connections.
- Four CPUs do not hold the rate of `latency-1m`. "Rate held" says how much of it an entry answered.
- HttpArena runs a test three times in a row (`RUNS`), rests 30 s before each test (`COOLDOWN_TEST`) and keeps the best
  run. Here a test runs once, after 3 s, and comes again in each of the five rounds, every time with the entries in
  another order: what the machine does meanwhile meets all of them. `table.py` takes the median.
- `benchmark.sh` sets the kernel up and restarts Docker before each run. Here that happens once, at the start. At the end
  the MTU of the loopback is put back, as HttpArena does; what it leaves (the CPU governor, the limits for sockets) lasts
  until the machine starts again.
- The load generator of the first three profiles, and the entry `httparena-io_uring`, need a kernel that lends buffers to
  the ring (`IORING_REGISTER_PBUF_RING`). The one of GitHub's `ubuntu-22.04` refuses that, `ubuntu-24.04` does not.

## After a change to `aio`

```sh
./compare.sh old=/some/packages/aio new=../.. > compare.log
python3 compare.py compare.log
```

This builds the server once with each copy of `packages/aio` and lets them take turns, with HttpArena's requests,
connections and CPUs of `split`, but without its scripts around each run: a measurement takes 3 s, not 15. The server runs
outside of the container that built it, so the machine's C library must be no older than that of Ubuntu 24.04. All copies
use the Pion release in `pion-aio/Dockerfile` (0.2.1), and each takes the place of the `aio` that `pion-aio/pion.toml` names (0.13.0). When `aio` needs a newer one, update `PION_VERSION` and `PION_SHA256` together.
`WHERE="new"` adds where the time goes in that copy, by function and by line of the source. `OTHERS="velvet tokio"` lets
other entries take turns with them, and `PROFILES="async async-8192"` has the second one with 8192 connections: what
helps at one number may cost at another.

The server asks for `Backend::Fibers`. `AUTO="NAME.."` builds it for these copies with an `Io` that is given no backend. So this
compares both with the entry that was written by hand in C23 on io_uring:

```sh
AUTO=auto OTHERS=httparena-io_uring ./compare.sh fibers=../.. auto=../.. > hand.log
python3 compare.py --against httparena-io_uring hand.log
```

`compare.py` counts an answer as wrong when its status is not 2xx, and looks at nothing else in it. Where there are such, or where a server
gave no answer or has no numbers in a round that others have, it says so and exits with 1. HttpArena's own check of what lies in the answers is `VALIDATE=1 ./run.sh`.
This is a quick comparison of copies of `aio` and no place in HttpArena's own list.
