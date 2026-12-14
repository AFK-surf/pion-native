# `bench/shell_e2e`: the whole native shell stack, end to end, against Rust

All seven `pion-native` packages (`udp`, `netwatch`, `fs_ops`, `sqlite`, `opus`, `keyring`,
`audio_loopback`), the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`, `zstd`,
`http1`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`, `portmapper`, `mdns`,
`mainline_dht`, `adb_proto`, `updater`) and the standard library's `json` are linked into **one**
Pion program (`pion/`). It runs on real OS sockets, files, SQLite, libopus and the system audio
and keychain libraries. A Rust twin (`rust/`) does the five benchmarked workloads with the crates a
Rust shell uses. Both print byte-identical stdout, and every run is checked for that.

This directory is not a workspace member. The default `pionc check|test .` and CI never build it.
The Pion side resolves `pion-packages` through their latest published git tags, so it needs
network access once and a `pionc` at least as new as `AFK-surf/pion@974cc451` (the revision this
repository's CI and `pion-packages` CI pin). `pion/pion.toml` pins every package that tags at
different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE` (dropping the `netaddr` and `crypto_accel` pins
brings back `W_DUPLICATE_PACKAGE` for both: five and three copies).

```sh
PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh        # functional run + Pion <-> Rust interop matrix
PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh 9    # head-to-head, 1 warm-up + 9 alternating rounds
```

`build.sh` builds into a fresh temporary directory: `pionc build --release`, then
`cargo build --release --locked` (`opt-level = 3`, `lto = "fat"`, `codegen-units = 1`,
`panic = "abort"`). It also builds the 404-packet Opus corpus with `packages/opus/bench`.
Nothing is written inside the worktree. On Linux, `bench_compare.py` also builds `rss_spawn.c` (a
fork + exec trampoline) in a temporary directory to read each program's own peak RSS.

## What runs

| command | Pion | Rust twin |
| --- | --- | --- |
| `quic-stream <group> <bytes>` | client and server in one process, each with its own loopback socket (`udp`: ECN on, Apple batched datapath, 32-slot receive, the whole queue drained before processing). The client streams the log corpus through `zstd` (level 3, flushed into the QUIC stream as it is produced); the server decompresses it as it arrives and returns the SHA-256 of the plain text | `noq-proto` 1.7 + `noq-udp` 1.3, `rustls` 0.23 (aws-lc-rs), libzstd 1.6 (`zstd` 0.13), `sha2` |
| `quic-dgram <group> <n> <rebind_at> <echo>` | `n` 1000-byte DATAGRAMs echoed with up to 64 in flight. After `rebind_at` echoes the client moves to a new socket on a new port, without telling the connection (a NAT rebinding). The server must migrate exactly once. Then a 256 KiB echo stream runs | same |
| `relay-pipeline <messages> <size>` | iroh relay HTTP/1.1 upgrade (`iroh_relay` over `http1`, accept key via `websocket`). Per message: zstd stream-compress and flush 16 KiB of the corpus, wrap it in a client-to-relay datagram frame, send it as a masked WebSocket message. The relay decodes it and forwards it as an unmasked relay-to-client frame. The receiver decodes, decompresses and hashes it | `httparse` 1.10, `tungstenite` 0.27 frames, the same relay frame layout, libzstd |
| `storage <dir> <corpus>` | `netwatch` snapshot digest; `fs_ops`: exclusive `flock` (a second one must be refused), 64 × 64 KiB atomic writes (fsync + directory sync), 64 CoW clones (`clonefile`) read back and hashed; `sqlite`: 5,000 rows in one transaction (commit hook), one `query_all_binary` read-back, then a cross join that a 200,000-step budget must preempt; `opus`: decode 404 real packets (48 kHz stereo float) | `netwatch` 0.19.3 on a current-thread tokio runtime, `std::fs` + `libc` (same system calls), `rusqlite` 0.37 on the same system SQLite (commit hook, progress handler), `opus-rs` 0.1.42 |
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine) | Pion only (functional) |
| `serve [port]` / `connect <port> <group> <upload> <n> <rebind_at> <echo>` | one side per process, for the interop matrix | same |

Every QUIC connection uses TLS 1.3 with `TLS_AES_128_GCM_SHA256` and an Ed25519 certificate
checked against its CA. The client offers exactly one key-exchange group, so a completed
handshake proves that group was negotiated. The Pion server also logs the group it negotiated.

## Interoperability (real UDP, separate processes)

`interop.py` runs every server × client pair for each group. Each client does a 4 MiB zstd
upload, then 2,000 DATAGRAM echoes with a NAT rebind after 1,000, then a 1 MiB echo stream after
the rebind, then a close. On macOS ARM64 and on Linux x86_64, all 8 runs passed (Pion↔Pion, Pion↔Rust,
Rust↔Pion and Rust↔Rust; `x25519` and `x25519mlkem768`):

- the client's stdout is byte-identical across all four pairs of a group;
- the server reported exactly one migration;
- each side's zstd output decodes on the other side (Pion zstd decoded by libzstd, and the
  reverse), and both recover the same plain-text SHA-256.

## Head-to-head results

Linux x86_64: AMD EPYC 9B45 (48 CPUs), kernel 6.6, an otherwise idle host (1-minute load average
0.97 before the run and 1.13 after; `run_bench.sh` with `MAX_LOAD=1.0` refuses to start above it).
`pionc` at `AFK-surf/pion@974cc451` (`--release`), the Rust twin `--release` with fat LTO. Both
sides use the same system SQLite and libzstd; Pion decodes Opus with the system C `libopus`, Rust
with `opus-rs`. 1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is
byte-identical across the two sides (SHA-256 checked on every run). Ratios are Rust time divided
by Pion time: above 1.00x means Pion is faster or smaller, below 1.00x that Rust is.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 45.2 ms | 52.8 ms | 1.17x | 40.9 ms | 52.7 ms | 1.29x |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 46.6 ms | 54.1 ms | 1.16x | 41.2 ms | 53.0 ms | 1.29x |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 111.5 ms | 83.7 ms | 0.75x | 88.3 ms | 83.6 ms | 0.95x |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 80.9 ms | 58.8 ms | 0.73x | 80.9 ms | 58.7 ms | 0.73x |
| storage + media (netwatch, fs_ops, sqlite, opus) | 412.0 ms | 378.0 ms | 0.92x | 29.2 ms | 32.3 ms | 1.11x |

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion | 1,854.0 KB (1.81 MiB) | **1,607.3 KB (1.57 MiB)** |
| Rust `--release`, fat LTO | 7,911.6 KB (7.73 MiB) | 7,306.1 KB (7.13 MiB) |

**These whole-process numbers overstate Pion on the QUIC workloads.** On the Rust side the
first draw from the TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter
entropy, 22.3–23.1 ms of CPU; the twin does that draw in `setup` (`warm_rng`), before the first
handshake byte. The Pion side has no such cost **because this benchmark gives it a deterministic
counter as its entropy source** (so runs are reproducible), not because it seeds a CSPRNG faster:
its whole `setup` is 0.06–2.04 ms. That one-off cost is larger than the whole gap: once it is
taken out, Rust is faster in every steady-state QUIC and relay phase (next table).

Peak RSS is not reported for this run: on Linux a process keeps its parent's peak RSS across
`execve`, and the runner then spawned the programs straight from Python, so every row read the
runner's own 20.2 MiB. `bench_compare.py` now starts each program through `rss_spawn.c`, which
reads the program's own peak (checked: `/bin/true` spawned from a 300 MiB Python process reads
316,140 KiB directly and 1,228 KiB through the trampoline). macOS was never affected.

### Phase by phase

Each program times its own phases with a monotonic clock and prints them on stderr; the table
gives the medians across the 9 rounds. `setup` is everything before the first handshake byte
(sockets, both TLS configurations, the server endpoint, the corpus; for the relay pipeline the
corpus, keys and codec state), `handshake` runs from the client's start to handshake
confirmation (for the relay pipeline: the HTTP/1.1 upgrade), and the rest is steady state.

| workload | phase | Pion | Rust | Pion vs Rust |
| --- | --- | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 1.97 ms | 23.05 ms | 11.73x |
| | handshake | 0.46 ms | 0.27 ms | **0.60x** |
| | 16 MiB upload | 41.79 ms | 28.70 ms | **0.69x** |
| QUIC + zstd upload, X25519MLKEM768 | setup | 2.04 ms | 23.04 ms | 11.28x |
| | handshake | 0.81 ms | 0.35 ms | **0.43x** |
| | 16 MiB upload | 42.82 ms | 29.88 ms | **0.70x** |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.06 ms | 22.29 ms | 391x |
| | handshake | 0.46 ms | 0.28 ms | 0.61x |
| | 10,000 DATAGRAM echoes | 97.45 ms | 51.69 ms | **0.53x** |
| | 256 KiB echo stream | 12.71 ms | 8.69 ms | **0.68x** |
| relay pipeline | setup | 1.97 ms | 0.86 ms | 0.44x |
| | HTTP/1.1 upgrade | 0.04 ms | 0.04 ms | 0.96x |
| | 2,048 relay messages (32 MiB) | 78.03 ms | 57.04 ms | **0.73x** |
| storage + media | netwatch | 0.08 ms | 0.71 ms | 8.57x |
| | fs_ops | 371.20 ms | 338.83 ms | 0.91x |
| | sqlite | 24.75 ms | 21.88 ms | 0.88x |
| | opus (404 packets) | 13.19 ms | 16.86 ms | 1.28x |

Steady state, Rust is ahead: 0.69x–0.70x on the QUIC + zstd upload, 0.53x on the DATAGRAM
echoes and 0.68x on the echo stream after the migration, 0.73x on the relay pipeline, and the
handshake takes 0.60x (X25519) and 0.43x (X25519MLKEM768) of Rust's speed. Every run resent 0
datagrams on both sides.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 29.2 ms (Pion) and 32.3 ms
  (Rust) of CPU against about 400 ms of wall time, both sides make the same system calls, and the
  fastest rounds are 339.1 ms and 329.3 ms. Read 0.91x as disk latency, not code speed.
- `netwatch` 8.57x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.28x compares two different decoders: the system C `libopus` 1.x on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed
  on stderr and not compared). It measures the libraries, not the languages.
- `sqlite` 0.88x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

### Same compression on both sides

Both encoders now use zstd level 3 with a 2 MiB window (`window_log = 21`, libzstd's own window
for level 3 on input of unknown size), so neither side sends more bytes than the other. Before,
the Pion side used a smaller window and turned the 16 MiB upload into 2,066,856 bytes against
965,527 for libzstd, so it encrypted and sent 2.1x as many bytes and the comparison was not
like for like.

| workload | Pion zstd output | Rust (libzstd) output |
| --- | ---: | ---: |
| 16 MiB QUIC upload | 985,681 B | 965,527 B (−2.0%) |
| 32 MiB relay pipeline | 1,982,190 B | 2,009,395 B (+1.4%) |

### Summary

- **Binary size:** Pion's stripped executable is 1.57 MiB against 7.13 MiB (78% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Process start-up:** Pion needs 0.06–2.04 ms before the first handshake byte, Rust 22.3–23.1 ms,
  almost all of it the `aws-lc` DRBG seeding, which the Pion side skips here (deterministic
  counter entropy). It decides the whole-process result of these short runs and should not be
  read as a Pion advantage.
- **Steady-state throughput and handshakes:** Rust is faster, 0.43x–0.73x on every QUIC and
  relay phase. That is the work still to do on the Pion side.

An earlier revision of this README published a macOS ARM64 run (shared host, load 13–22) in which
Pion was ahead on four of the five whole-process wall times. That run timed whole processes only,
with the Rust TLS start-up inside them and with the Pion zstd window smaller than libzstd's, so
its ratios are not comparable with the steady-state phases above and are no longer quoted.
Its interop results and the `run_e2e.sh` functional run still pass on macOS ARM64 at this
revision, `netwatch::system_dns_servers()` included.

## Downstream resolution notes

Taking the latest tag of every package with `pionc add --registry` resolves fine. Each tag,
however, brings its own siblings (`../crypto`, `../netaddr`, `../crypto_accel`, ...) from its own
commit. Without a pin, `tls13` and `mainline_dht` fail to type-check (`E_TYPE_MISMATCH` on
`crypto::CryptoError`), and packages such as `netaddr` are linked once per commit
(`W_DUPLICATE_PACKAGE`). Pinning those packages at the root, as `pion/pion.toml` does, unifies
them; `json = { std = true }` makes the root and `updater` 0.2 share the standard library's copy.
