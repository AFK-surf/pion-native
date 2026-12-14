# `bench/shell_e2e`: the whole native shell stack, end to end, against Rust

All eight `pion-native` packages (`udp`, `netwatch`, `fs_ops`, `sqlite`, `opus`, `keyring`,
`audio_loopback`, `zstd`), the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`,
`http1`, `http2`, `http_client`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`,
`portmapper`, `mdns`, `mainline_dht`, `adb_proto`, `updater`) and the standard library's `json`
and `dial` are linked into **one** Pion program (`pion/`). It runs on real OS sockets, files,
SQLite, libzstd, libopus and the system audio and keychain libraries. A Rust twin (`rust/`) does
the five benchmarked workloads with the crates a Rust shell uses. Both print byte-identical
stdout, and every run is checked for that.

Compression goes through the C libzstd on both sides: `zstd` from this repository on the Pion side
(the system library), the `zstd` crate on the Rust side (which builds the libzstd it bundles,
1.6.0 for `zstd-sys` 2.2.0). Both use level 3 with a 2 MiB window (`window_log = 21`). With the
same libzstd version the compressed bytes are identical (965,527 B for the 16 MiB upload and
2,009,395 B for the relay pipeline on a host with libzstd 1.5.7); the benchmark host below has the
system libzstd 1.5.5, whose output differs by 0.20% and 0.05% (see "Same compression on both
sides"). Each side decodes the other's output in the interop matrix.

This directory is not a workspace member. The default `pionc check|test .` and CI never build it.
The Pion side resolves `pion-packages` through their latest published git tags, so it needs
network access once and a `pionc` at least as new as `AFK-surf/pion@974cc451` (the revision this
repository's CI and `pion-packages` CI pin) that finds its standard library (`PION_SRC` pointing
at that checkout, or an installed `share/pion/std`). `pion/pion.toml` pins every package that tags
at different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE` (dropping the `asn1` pin brings back
`W_DUPLICATE_PACKAGE`: `tls13` 0.6.3 and `iroh_endpoint` 0.3.0 tag it at two commits).

```sh
PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh        # functional run + Pion <-> Rust interop matrix
PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh 9    # head-to-head, 1 warm-up + 9 alternating rounds
```

`build.sh` builds into a fresh temporary directory: `pionc build --release`, then
`cargo build --release --locked` (`opt-level = 3`, `lto = "fat"`, `codegen-units = 1`,
`panic = "abort"`). It also builds the 404-packet Opus corpus with `packages/opus/bench`.
Nothing is written inside the worktree. On Linux, `bench_compare.py` also builds `rss_spawn.c` (a
fork + exec trampoline) in a temporary directory to read each program's own peak RSS.

`bench_compare.py` refuses to report a run that does not hold up:

- every run of every implementation must print every phase its workload declares (`WORKLOADS`);
  a missing phase aborts the run instead of dropping a table row;
- on the two compression workloads every run must report its zstd output bytes, the same count in
  every round of an implementation, between 1 byte and the plain bytes moved, and within 5%
  (`--max-compressed-skew`) of the Rust count, so both sides provably do the same work;
- on Linux, before measuring, the trampoline must read `/bin/true`'s own peak RSS (under 16 MiB;
  1,152 KiB in the run below) and not the runner's;
- the report ends with a **North-Star** line: the worst steady-state phase ratio, which workload
  and phase it is, and the range over all steady-state phases (also in the JSON as `north_star`).

## What runs

| command | Pion | Rust twin |
| --- | --- | --- |
| `quic-stream <group> <bytes>` | client and server in one process, each with its own loopback socket (`udp`: ECN on, Apple batched datapath, 32-slot receive, the whole queue drained before processing). The client streams the log corpus through `zstd` (the system libzstd; level 3, 2 MiB window, flushed into the QUIC stream as it is produced); the server decompresses it as it arrives and returns the SHA-256 of the plain text | `noq-proto` 1.7 + `noq-udp` 1.3, `rustls` 0.23 (aws-lc-rs), the bundled libzstd 1.6 (`zstd` 0.13), `sha2` |
| `quic-dgram <group> <n> <rebind_at> <echo>` | `n` 1000-byte DATAGRAMs echoed with up to 64 in flight. After `rebind_at` echoes the client moves to a new socket on a new port, without telling the connection (a NAT rebinding). The server must migrate exactly once. Then a 256 KiB echo stream runs | same |
| `relay-pipeline <messages> <size>` | iroh relay HTTP/1.1 upgrade (`iroh_relay` over `http1`, accept key via `websocket`). Per message: zstd stream-compress and flush 16 KiB of the corpus, wrap it in a client-to-relay datagram frame, send it as a masked WebSocket message. The relay decodes it and forwards it as an unmasked relay-to-client frame. The receiver decodes, decompresses and hashes it | `httparse` 1.10, `tungstenite` 0.27 frames, the same relay frame layout, libzstd |
| `storage <dir> <corpus>` | `netwatch` snapshot digest; `fs_ops`: exclusive `flock` (a second one must be refused), 64 × 64 KiB atomic writes (fsync + directory sync), 64 CoW clones (`clonefile`) read back and hashed; `sqlite`: 5,000 rows in one transaction (commit hook), one `query_all_binary` read-back, then a cross join that a 200,000-step budget must preempt; `opus`: decode 404 real packets (48 kHz stereo float) | `netwatch` 0.19.3 on a current-thread tokio runtime, `std::fs` + `libc` (same system calls), `rusqlite` 0.37 on the same system SQLite (commit hook, progress handler), `opus-rs` 0.1.42 |
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.5: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
| `serve [port]` / `connect <port> <group> <upload> <n> <rebind_at> <echo>` | one side per process, for the interop matrix | same |

Every QUIC connection uses TLS 1.3 with `TLS_AES_128_GCM_SHA256` and an Ed25519 certificate
checked against its CA. The client offers exactly one key-exchange group, so a completed
handshake proves that group was negotiated. The Pion server also logs the group it negotiated.

## Interoperability (real UDP, separate processes)

`interop.py` runs every server × client pair for each group. Each client does a 4 MiB zstd
upload, then 2,000 DATAGRAM echoes with a NAT rebind after 1,000, then a 1 MiB echo stream after
the rebind, then a close. On Linux x86_64 (the benchmark host below, at this revision) all 8 runs
passed (Pion↔Pion, Pion↔Rust, Rust↔Pion and Rust↔Rust; `x25519` and `x25519mlkem768`); the
macOS ARM64 matrix was last run with the earlier pure-Pion `zstd` and has not been re-run with the
libzstd bridge:

- the client's stdout is byte-identical across all four pairs of a group;
- the server reported exactly one migration;
- each side's zstd output decodes on the other side (the system libzstd's frames decoded by the
  Rust crate's libzstd, and the reverse), and both recover the same plain-text SHA-256.

## Head-to-head results

Linux x86_64: a dedicated cloud VM, Intel Xeon @ 2.20 GHz (12 CPUs), kernel 6.6, Ubuntu 24.04
(system libzstd 1.5.5, libopus 1.4, SQLite 3.45.1), otherwise idle (1-minute load average 0.93
before the measured rounds and 1.41 after; `run_bench.sh` with `MAX_LOAD=1.0` refuses to start
at or above 1.0). `pionc` at `AFK-surf/pion@974cc451` (`--release`), the Rust twin with rustc
1.100.1 `--release` and fat LTO. Both sides use the same system SQLite; Pion uses the system
libzstd and decodes Opus with the system C `libopus`, Rust uses its bundled libzstd 1.6.0 and
`opus-rs`. 1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is
byte-identical across the two sides (SHA-256 checked on every run). Ratios are Rust time (or size)
divided by Pion's: above 1.00x means Pion is faster or smaller, below 1.00x that Rust is.

These numbers come from a different host than the previous revision of this table (AMD EPYC
9B45, 48 CPUs), so compare ratios, not milliseconds, across the two.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 158.0 ms | 204.8 ms | 1.30x | 151.4 ms | 203.5 ms | 1.34x | 10.3 MiB | 12.0 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 159.6 ms | 203.6 ms | 1.28x | 152.6 ms | 202.4 ms | 1.33x | 10.4 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 283.3 ms | 242.9 ms | 0.86x | 258.9 ms | 241.7 ms | 0.93x | 6.0 MiB | 7.4 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 300.3 ms | 299.1 ms | 1.00x | 299.0 ms | 297.6 ms | 1.00x | 10.7 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 462.8 ms | 478.1 ms | 1.03x | 107.9 ms | 122.8 ms | 1.14x | 7.6 MiB | 8.1 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`:
on Linux a process keeps its parent's peak RSS across `execve`, so the previous revision of this
table, whose runner spawned the programs straight from Python, read the runner's own 20.2 MiB on
every row and left the column out. The trampoline reads 1,152 KiB for `/bin/true` on this host.
Pion's peak RSS is 0.97x–1.23x of Rust's (Rust divided by Pion): lower on four workloads, 0.3 MiB
higher on the relay pipeline.

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion | 2,382.4 KB (2.33 MiB) | **2,092.5 KB (2.04 MiB)** |
| Rust `--release`, fat LTO | 7,912.4 KB (7.73 MiB) | 7,306.5 KB (7.14 MiB) |

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). It grew from 1,607.3 KB stripped at the previous
revision as `protocols` gained the `http_client` + `http2` + `url` checks, the `iroh_endpoint` 0.3
multipath check and the RSA key generation check. Pion links the system libzstd as a shared
library; the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times still overstate Pion.** On the Rust side the first draw from
the TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy, 51.4–53.7 ms
on this host; the twin does that draw in `setup` (`warm_rng`), before the first handshake byte.
The Pion side has no such cost **because this benchmark gives it a deterministic counter as its
entropy source** (so runs are reproducible), not because it seeds a CSPRNG faster: its whole
`setup` is 0.22–5.17 ms. Read the phases below for the steady state.

### Phase by phase

Each program times its own phases with a monotonic clock and prints them on stderr; the table
gives the medians across the 9 rounds. `setup` is everything before the first handshake byte
(sockets, both TLS configurations, the server endpoint, the corpus; for the relay pipeline the
corpus, keys and codec state), `handshake` runs from the client's start to handshake
confirmation (for the relay pipeline: the HTTP/1.1 upgrade), and the rest is steady state.
Every phase listed is required in every run (`bench_compare.py` aborts otherwise).

| workload | phase | Pion | Rust | Pion vs Rust |
| --- | --- | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 5.12 ms | 53.46 ms | 10.44x |
| | handshake | 1.04 ms | 0.68 ms | **0.65x** |
| | 16 MiB upload | 147.72 ms | 147.15 ms | **1.00x** |
| QUIC + zstd upload, X25519MLKEM768 | setup | 5.17 ms | 53.69 ms | 10.39x |
| | handshake | 1.47 ms | 0.85 ms | **0.58x** |
| | 16 MiB upload | 148.99 ms | 146.07 ms | **0.98x** |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.22 ms | 51.38 ms | 230x |
| | handshake | 1.03 ms | 0.69 ms | 0.67x |
| | 10,000 DATAGRAM echoes | 204.26 ms | 120.58 ms | **0.59x** |
| | 256 KiB echo stream | 74.24 ms | 66.63 ms | **0.90x** |
| relay pipeline | setup | 4.97 ms | 2.21 ms | 0.44x |
| | HTTP/1.1 upgrade | 0.09 ms | 0.09 ms | 1.07x |
| | 2,048 relay messages (32 MiB) | 291.18 ms | 293.42 ms | **1.01x** |
| storage + media | netwatch | 0.15 ms | 1.47 ms | 9.83x |
| | fs_ops | 384.83 ms | 381.90 ms | 0.99x |
| | sqlite | 30.97 ms | 32.68 ms | 1.06x |
| | opus (404 packets) | 43.14 ms | 58.83 ms | 1.36x |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.59x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.59x–1.01x.

What changed against the previous revision (0.53x–0.73x on the steady-state phases there, on the
other host; ratios only):

- **zstd now runs in libzstd on both sides.** The upload went from 0.69x–0.70x to 0.98x–1.00x
  and the relay pipeline from 0.73x to 1.01x: most of the old gap was the pure-Pion zstd encoder
  and decoder, not QUIC, TLS or the relay framing.
- **The remaining gap is the QUIC datagram path and the handshake.** 10,000 DATAGRAM echoes run
  at 0.59x (204 ms against 121 ms). Over the whole process system time is the same (51 ms Pion,
  52 ms Rust) while user time is 209 ms against 189 ms, about 51 ms of the latter being Rust's
  DRBG seeding: the extra time is user-space work per datagram on the Pion side of `quic` /
  `tls13` / `udp`, with the same system calls. The echo stream after
  the migration at 0.90x and the handshakes at 0.58x–0.67x (0.4–0.6 ms more per handshake, the
  larger with X25519MLKEM768). This run does not attribute that user-space time to functions;
  the next step is a `pionc run --profile=cpu,alloc,rc` of `quic-dgram` to tell code generation
  apart from per-datagram allocation and reference counting in the libraries.
- Every run resent 0 datagrams on both sides.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 107.9 ms (Pion) and
  122.8 ms (Rust) of CPU against about 470 ms of wall time, and both sides make the same system
  calls. Read 0.99x as disk latency, not code speed.
- `netwatch` 9.83x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.36x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages.
- `sqlite` 1.06x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

### Same compression on both sides

Both encoders use zstd level 3 with a 2 MiB window (`window_log = 21`), and `bench_compare.py`
checks every run's output bytes (constant across rounds, within 5% of Rust's). On this host the
two libzstd versions differ slightly:

| workload | Pion (system libzstd 1.5.5) | Rust (bundled libzstd 1.6.0) |
| --- | ---: | ---: |
| 16 MiB QUIC upload | 967,499 B (+0.20%) | 965,527 B |
| 32 MiB relay pipeline | 2,010,425 B (+0.05%) | 2,009,395 B |

On a Debian 13 host (system libzstd 1.5.7) the Pion side produces exactly 965,527 B and
2,009,395 B, the same as the Rust crate. At the previous revision the Pion side used the
pure-Pion `zstd` package (985,681 B and 1,982,190 B).

### Summary

- **Binary size:** Pion's stripped executable is 2.04 MiB against 7.14 MiB (71% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Peak RSS:** 6.0–10.7 MiB for Pion against 7.4–12.1 MiB for Rust; Pion is lower on four of
  the five workloads and 0.3 MiB higher on the relay pipeline.
- **Process start-up:** Pion needs 0.22–5.17 ms before the first handshake byte, Rust
  51.4–53.7 ms, almost all of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC upload results and should not
  be read as a Pion advantage.
- **Steady state:** at parity on the zstd-heavy phases (upload 0.98x–1.00x, relay 1.01x) now
  that both sides run libzstd; Rust is still ahead on the QUIC datagram path (0.59x), the echo
  stream (0.90x) and the handshakes (0.58x–0.67x). That is the work still to do on the Pion side.

An earlier revision of this README published a macOS ARM64 run (shared host, load 13–22) in which
Pion was ahead on four of the five whole-process wall times. That run timed whole processes only,
with the Rust TLS start-up inside them and with the Pion zstd window smaller than libzstd's, so
its ratios are not comparable with the steady-state phases above and are no longer quoted.

## Downstream resolution notes

Taking the latest tag of every package with `pionc add --registry` resolves fine. Each tag,
however, brings its own siblings (`../crypto`, `../netaddr`, `../crypto_accel`, ...) from its own
commit. Without a pin, `tls13` and `mainline_dht` fail to type-check (`E_TYPE_MISMATCH` on
`crypto::CryptoError`), and packages such as `asn1` are linked once per commit
(`W_DUPLICATE_PACKAGE`). Pinning those packages at the root, as `pion/pion.toml` does, unifies
them; `json = { std = true }` makes the root and `updater` 0.2 share the standard library's copy,
and `dial = { std = true }` gives the `http_client` check the standard library's TCP connect.
