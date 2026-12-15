# `bench/shell_e2e`: the whole native shell stack, end to end, against Rust

All eight `pion-native` packages (`udp`, `netwatch`, `fs_ops`, `sqlite`, `opus`, `keyring`,
`audio_loopback`, `zstd`), the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`,
`http1`, `http2`, `http_client`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`,
`portmapper`, `mdns`, `mainline_dht`, `adb_proto`, `updater`) and the standard library's `json`
and `dial` are linked into **one** Pion program (`pion/`). It runs on real OS sockets, files,
SQLite, libzstd, libopus and the system audio and keychain libraries. A Rust twin (`rust/`) does
the benchmarked workloads with the crates a Rust shell uses. Both print byte-identical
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
network access once and a `pionc` at least as new as `AFK-surf/pion@974cc451` (the revision
`pion-packages` CI pins; this repository's CI pins `c4545f3d`) that finds its standard library (`PION_SRC` pointing
at that checkout, or an installed `share/pion/std`). `pion/pion.toml` pins every package that tags
at different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE`, and `pion/pion.lock` lists each of its 23 git
packages once. `tls13` 0.6.5 and `crypto` 0.8.3 are tagged at one commit, and `asn1`, `mlkem768`,
`mlkem_core` and `sha3` are pinned at that commit too (`tls13` and `crypto_accel` both depend on
the last three; without those pins `crypto_accel` 0.1.11 brings a second copy of each);
`iroh_endpoint` 0.3.2 is tagged at a later commit, `crypto_accel` 0.1.11 and `quic` 0.3.6 at two
later ones still, and they take those six packages from these pins (none of the six changed between
the four commits); `quic` 0.3.6 takes `crypto_accel` from its pin (it did not change between the two
tags' commits).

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
- on the two `quic-hs` workloads every run must report `resumed` = 0 (no TLS session resumed,
  see "Handshake fairness");
- on Linux, before measuring, the trampoline must read `/bin/true`'s own peak RSS (under 16 MiB;
  1,152 KiB in the run below) and not the runner's;
- the report ends with a **North-Star** line for every implementation other than the baseline (in
  `--impl` order): the worst steady-state phase ratio, which workload and phase it is, and the
  range over all steady-state phases (in the JSON as `north_star_by_impl`; `north_star` keeps the
  first implementation's line); a steady-state phase without a positive median aborts the run.

## What runs

| command | Pion | Rust twin |
| --- | --- | --- |
| `quic-stream <group> <bytes>` | client and server in one process, each with its own loopback socket (`udp`: ECN on, Apple batched datapath, 32-slot receive, the whole queue drained before processing). The client streams the log corpus through `zstd` (the system libzstd; level 3, 2 MiB window, flushed into the QUIC stream as it is produced); the server decompresses it as it arrives and returns the SHA-256 of the plain text | `noq-proto` 1.7 + `noq-udp` 1.3, `rustls` 0.23 (aws-lc-rs), the bundled libzstd 1.6 (`zstd` 0.13), `sha2` |
| `quic-dgram <group> <n> <rebind_at> <echo>` | `n` 1000-byte DATAGRAMs echoed with up to 64 in flight. After `rebind_at` echoes the client moves to a new socket on a new port, without telling the connection (a NAT rebinding). The server must migrate exactly once. Then a 256 KiB echo stream runs | same |
| `quic-hs <group> <n>` | `n` sequential connections in one process, each a full TLS 1.3 handshake on a fresh server endpoint and fresh sockets (built before the connection's clock starts), closed as soon as the handshake is confirmed. Both TLS configurations are built once, in `setup`; `handshakes_us` sums the `n` handshake times. The Pion `tls13` server issues no session ticket and its client offers no PSK | same, with session resumption turned off on both rustls sides (see "Handshake fairness") |
| `relay-pipeline <messages> <size>` | iroh relay HTTP/1.1 upgrade (`iroh_relay` over `http1`, accept key via `websocket`). Per message: zstd stream-compress and flush 16 KiB of the corpus, wrap it in a client-to-relay datagram frame, send it as a masked WebSocket message. The relay decodes it and forwards it as an unmasked relay-to-client frame. The receiver decodes, decompresses and hashes it | `httparse` 1.10, `tungstenite` 0.27 frames, the same relay frame layout, libzstd |
| `storage <dir> <corpus>` | `netwatch` snapshot digest; `fs_ops`: exclusive `flock` (a second one must be refused), 64 × 64 KiB atomic writes (fsync + directory sync), 64 CoW clones (`clonefile`) read back and hashed; `sqlite`: 5,000 rows in one transaction (commit hook), one `query_all_binary` read-back, then a cross join that a 200,000-step budget must preempt; `opus`: decode 404 real packets (48 kHz stereo float) | `netwatch` 0.19.3 on a current-thread tokio runtime, `std::fs` + `libc` (same system calls), `rusqlite` 0.37 on the same system SQLite (commit hook, progress handler), `opus-rs` 0.1.42 |
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.11: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
| `serve [port]` / `connect <port> <group> <upload> <n> <rebind_at> <echo>` | one side per process, for the interop matrix | same |

Every QUIC connection uses TLS 1.3 with `TLS_AES_128_GCM_SHA256` and an Ed25519 certificate
checked against its CA. The client offers exactly one key-exchange group, so a completed
handshake proves that group was negotiated. The Pion server also logs the group it negotiated.

## Handshake fairness (TLS session resumption)

rustls turns session resumption on by default: a `ClientConfig` keeps an in-memory cache of 256
sessions and offers a PSK on the next connection to the same server name, and a `ServerConfig`
sends two NewSessionTickets after every handshake. The Pion side has neither (the `tls13` server
sends no ticket, the client never offers a PSK), so a Rust client that reused its configuration
across connections would run resumed handshakes (no certificate, no CertificateVerify) against
Pion's full ones and flatter Rust's handshake ratio.

What was checked and changed at the Wave 7 revision:

- **The existing workloads could not resume, before or after.** `quic-stream`, `quic-dgram`,
  `serve` / `connect` each build one `ClientConfig` and make exactly one connection per process,
  so the client never holds a ticket. The Rust server did send its two tickets, which only added
  work on the Rust side.
- **Both rustls sides now disable resumption explicitly** (`quic_e2e.rs`: client
  `resumption = Resumption::disabled()`, server `send_tls13_tickets = 0`), so both sides do the
  same handshake work, and a later change that reuses a configuration cannot turn it on unnoticed.
  In every workload only the client authenticates its peer (the server's Ed25519 certificate
  against the CA, plus its CertificateVerify); there is no client certificate on either side.
- **`quic-hs` reuses both configurations across its connections**, the case where resumption
  would matter. Every rustls server configuration (benchmark or not) stores its sessions through
  a counting wrapper: a lookup that finds a session (`get` / `take`, i.e. a client PSK the server
  knows) is a resumption candidate, and `quic-hs` reports their number as `resumed` (the Pion
  server has no session store and reports 0). `bench_compare.py` checks every `quic-hs` run,
  warm-up included, and refuses the result unless `resumed` is the integer 0.
- **Positive control:** `shell_e2e_rust quic-hs <group> 200 rustls-defaults` keeps the rustls
  defaults (tickets on, client session cache shared by the connections); the benchmark never runs
  it. On the benchmark host it resumes 199 of 200 connections for both groups (every connection
  after the first), so the counter does see resumption, while the benchmark configuration reports
  0 on both sides (logs: `resumption_posctrl.log`, `resumption_negctrl.log` in the evidence of
  the Wave 7 revision). Re-run at the Wave 8 revision with the same Rust twin (which later revisions
  did not change): 199 of 200 again for both groups, and 0 in the benchmark configuration (both in
  one log, `resumption_posctrl.log`, in that revision's evidence).

### Handshake end point (fixed at the Wave 7 revision)

Up to the revision before Wave 7 the two sides did not stop the handshake clock at the same point.
The Pion client stops it at `HandshakeConfirmed` (TLS done and `HANDSHAKE_DONE` received); the
Rust client stopped it at the first of `Connected` / `HandshakeConfirmed`, and `noq-proto` raises
`Connected` one step earlier, before `HANDSHAKE_DONE`. Both sides also used the time read at the
start of the loop turn, before the packet that ended the handshake was processed. Both sides now stop the clock only at `HandshakeConfirmed`, reading a
fresh monotonic time after the packet that confirmed it has been processed, and a `quic-hs`
connection that closes without a confirmed handshake fails the run. This moves Rust's handshake
times up (its single handshakes and `quic-hs`), so the handshake ratios of revisions before Wave 7
are not comparable with the ones below. With the old end point a first run of the Wave 7
`quic-hs` showed 0.35x–0.37x and single handshakes at 0.61x–0.69x; with the same end point on
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.88x–0.91x and 1.11x–1.17x
now (tables below).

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

Linux x86_64: a dedicated cloud VM, Intel Xeon @ 2.20 GHz (12 CPUs; AVX2, BMI2, ADX and AVX-512,
**no SHA extensions and no VAES**), kernel 6.6, Ubuntu 24.04 (system libzstd 1.5.5, libopus 1.4,
SQLite 3.45.1), otherwise idle (1-minute load average 0.95 before the measured rounds and 1.76
after; `bench_compare.py --max-load 1.0`, as `run_bench.sh` with `MAX_LOAD=1.0` passes it, refuses
to start at or above 1.0). `pionc` at `AFK-surf/pion@c4545f3d` (`--release`), `quic` 0.3.6,
`crypto_accel` 0.1.11, `iroh_endpoint` 0.3.2 and `udp` 0.1.1, the Rust twin with rustc 1.100.1
`--release` and fat LTO. Both sides use the same system SQLite; Pion uses the system libzstd and
decodes Opus with the system C `libopus`, Rust uses its bundled libzstd 1.6.0 and `opus-rs`.
1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is byte-identical
across the implementations (SHA-256 checked on every run). Ratios are Rust time (or size) divided
by Pion's: above 1.00x means Pion is faster or smaller, below 1.00x that Rust is.

The same run measured two more Pion builds of the same program as further implementations in the
same alternating rounds (each compiler bootstrapped from its own seed on that VM), which split the
change into its package part and its compiler part:

- **A**: the previous state, `AFK-surf/pion@254cd5c2` + `quic` 0.3.5 + `crypto_accel` 0.1.10 with
  the previous benchmark driver;
- **B**: `254cd5c2` + `quic` 0.3.6 + `crypto_accel` 0.1.11 with this revision's driver (the
  package and driver change alone);
- **C**: `c4545f3d` + `quic` 0.3.6 + `crypto_accel` 0.1.11 (this revision, the "Pion" columns
  below).

The driver change is one copy fewer per received datagram in `drain` (see
[A → B → C](#254cd5c2--c4545f3d-quic-036-crypto_accel-0111-three-way-ab)). Their medians are quoted in the tables as A and B. The
same script on a second VM type with SHA extensions and VAES is in
[A second host](#a-second-host-amd-epyc-with-sha-ni-and-vaes). Different VMs of one type put the
same Pion phase a few percent apart (A here reproduces the previous revision's C within 1.6%:
167.01 ms against 169.69 ms for the 10,000 DATAGRAM echoes, 109.62 ms against 109.24 ms for the
X25519 upload), so compare the columns of one run, not figures across revisions.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 115.2 ms | 202.8 ms | 1.76x | 109.8 ms | 201.7 ms | 1.84x | 10.3 MiB | 12.0 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 115.3 ms | 202.4 ms | 1.76x | 110.4 ms | 201.2 ms | 1.82x | 10.3 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 214.1 ms | 242.6 ms | 1.13x | 190.5 ms | 241.4 ms | 1.27x | 5.8 MiB | 7.4 MiB |
| QUIC 200 full handshakes, X25519 | 152.9 ms | 188.6 ms | 1.23x | 151.8 ms | 187.3 ms | 1.23x | 4.8 MiB | 7.0 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 200.0 ms | 227.6 ms | 1.14x | 198.8 ms | 226.4 ms | 1.14x | 4.9 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 218.8 ms | 293.4 ms | 1.34x | 217.6 ms | 292.2 ms | 1.34x | 10.3 MiB | 10.5 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 410.7 ms | 449.9 ms | 1.10x | 89.3 ms | 122.5 ms | 1.37x | 7.4 MiB | 8.1 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,152 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on all seven workloads (by 0.2 MiB on the
relay pipeline). A's whole-process wall times were 118.7, 118.8, 221.9, 156.2, 203.4, 217.1 and
414.5 ms (same order), B's 114.3, 114.4, 218.1, 152.7, 199.0, 217.7 and 410.7 ms; A's and B's
peak RSS were within 0.2 MiB of C's.

The Pion processes of the two QUIC data workloads use less CPU than their wall time: 23.6 ms less
for the DATAGRAM workload (Rust: 1.20 ms) and 4.9–5.4 ms for the uploads (A: 7.4–7.5 ms; Rust:
1.2–1.3 ms). The DATAGRAM one is idle time inside the DATAGRAM phase after the NAT rebinding; see
[Idle time after the NAT rebinding](#idle-time-after-the-nat-rebinding).

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion C (`c4545f3d`, `quic` 0.3.6, `crypto_accel` 0.1.11) | 2,465.9 KB (2.41 MiB) | **2,052.6 KB (2.00 MiB)** |
| Pion B (`254cd5c2`, same packages) | 2,469.9 KB (2.41 MiB) | 2,056.6 KB (2.01 MiB) |
| Pion A (`254cd5c2`, previous packages) | 2,417.3 KB (2.36 MiB) | 2,004.5 KB (1.96 MiB) |
| Rust `--release`, fat LTO | 7,921.0 KB (7.74 MiB) | 7,312.5 KB (7.14 MiB) |

The new packages add 53,344 B after `strip` (A → B; 51,016 B of `text`); the compiler makes the
program 4,096 B smaller (B → C; 1,632 B of `text`, the rest segment padding of GNU ld 2.42).

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.4–53.6 ms on this host (the rest is the sockets, the TLS configurations, the server
endpoint and the corpus). The Pion side has no such cost **because this benchmark gives it a
deterministic counter as its entropy source** (so runs are reproducible), not because it seeds a
CSPRNG faster: its whole `setup` is 0.03–4.56 ms. That one-time 51 ms is also why 200 X25519
handshakes come out at 1.23x for the whole process while the handshakes themselves run at 0.91x.
Read the phases below for the steady state.

### Phase by phase

Each program times its own phases with a monotonic clock and prints them on stderr; the table
gives the medians across the 9 rounds. `setup` is everything before the first handshake byte
(sockets, both TLS configurations, the server endpoint, the corpus; for the relay pipeline the
corpus, keys and codec state), `handshake` runs from the client's start to `HandshakeConfirmed`
(for the relay pipeline: the HTTP/1.1 upgrade), and the rest is steady state. Every phase listed
is required in every run (`bench_compare.py` aborts otherwise), and the report lists, for the
`quic-stream` and `quic-dgram` workloads, the largest number of datagrams any measured round
resent (0 for every implementation in each of them here; `quic-hs` does not report it).

Both sides close a phase with the time read when the event that ends it arrived. In `quic-dgram`
that is the last echo, so the SHA-256 over all 10,000 patterns that follows it (10 MB, the
`datagrams ... sha256=` line) is timed in the **256 KiB echo stream** phase on both sides, not in
the DATAGRAM phase; likewise the PCM SHA-256 is timed in the `opus` step.

| workload | phase | Pion (C) | Rust | Pion vs Rust | A (`254cd5c2`, old packages) | B (`254cd5c2`, new packages) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 4.56 ms | 53.60 ms | 11.75x | 4.22 ms | 4.51 ms |
|  | handshake | 0.94 ms | 1.07 ms | 1.13x | 0.92 ms | 0.93 ms |
|  | 16 MiB upload | 105.79 ms | 144.91 ms | **1.37x** | 109.62 ms (1.32x) | 105.05 ms (1.38x) |
| QUIC + zstd upload, X25519MLKEM768 | setup | 4.43 ms | 53.59 ms | 12.09x | 4.23 ms | 4.53 ms |
|  | handshake | 1.19 ms | 1.32 ms | 1.11x | 1.19 ms | 1.20 ms |
|  | 16 MiB upload | 105.63 ms | 144.29 ms | **1.37x** | 109.38 ms (1.32x) | 104.75 ms (1.38x) |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.23 ms | 51.83 ms | 230x | 0.22 ms | 0.23 ms |
|  | handshake | 0.92 ms | 1.08 ms | 1.17x | 0.94 ms | 0.92 ms |
|  | 10,000 DATAGRAM echoes | 161.52 ms | 119.58 ms | **0.74x** | 167.01 ms (0.72x) | 163.06 ms (0.73x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 47.02 ms | 66.79 ms | **1.42x** | 50.37 ms (1.33x) | 50.06 ms (1.33x) |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 51.41 ms | — | 0.03 ms | 0.03 ms |
|  | 200 handshakes | 133.10 ms | 120.77 ms | **0.91x** | 136.13 ms (0.89x) | 132.55 ms (0.91x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 51.37 ms | — | 0.03 ms | 0.03 ms |
|  | 200 handshakes | 178.43 ms | 157.73 ms | **0.88x** | 182.26 ms (0.87x) | 177.68 ms (0.89x) |
| relay pipeline | setup | 4.51 ms | 2.20 ms | 0.49x | 4.09 ms | 4.39 ms |
|  | HTTP/1.1 upgrade | 0.08 ms | 0.08 ms | 1.04x | 0.08 ms | 0.08 ms |
|  | 2,048 relay messages (32 MiB) | 210.20 ms | 288.02 ms | **1.37x** | 208.88 ms (1.38x) | 209.37 ms (1.38x) |
| storage + media | netwatch | 0.16 ms | 1.48 ms | 9.39x | 0.16 ms | 0.15 ms |
|  | fs_ops | 343.52 ms | 355.54 ms | 1.03x | 346.13 ms | 342.43 ms |
|  | sqlite | 29.48 ms | 30.06 ms | 1.02x | 29.11 ms | 29.23 ms |
|  | opus (404 packets, + the PCM digest) | 35.60 ms | 58.44 ms | 1.64x | 35.49 ms | 35.47 ms |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.74x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.74x–1.42x (A: 0.72x–1.38x; B: 0.73x–1.38x).
The `quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes
do. `bench_compare.py` prints one such line for every implementation other than the baseline.

With the same end point on both sides, one handshake in a fresh process takes 0.92–0.94 ms
(Pion) against 1.07–1.08 ms (Rust) with X25519 and 1.19 ms against 1.32 ms with X25519MLKEM768
(A: 0.92–0.94 ms and 1.19 ms). In `quic-hs`, with warm caches and the TLS configurations built
once, it takes 0.67 ms against 0.60 ms (X25519) and 0.89 ms against 0.79 ms (X25519MLKEM768):
Rust still gains more from the warm process than Pion does.

`setup` of the QUIC upload and relay workloads is 0.20–0.42 ms longer with B's and C's packages
than with A's (4.22 → 4.51–4.56 ms) on this host, as it was at the previous package change; on the
second host C's is 0.08–0.12 ms shorter than A's. The per-unit profiles below subtract it and the
CPU profiles barely sample it, so this revision does not attribute it.

What the running transcript hash (`tls13` 0.6.5) changed at Wave 8, against Wave 7, both on the
same kind of VM with `974cc451`:

| `quic-hs`, 200 handshakes (medians) | Wave 7 (`tls13` 0.6.4) | Wave 8 (`tls13` 0.6.5) | change | Pion vs Rust |
| --- | ---: | ---: | ---: | ---: |
| X25519 | 161.93 ms (0.81 ms each) | 155.80 ms (0.78 ms each) | −3.8% | 0.74x → 0.77x |
| X25519MLKEM768 | 236.35 ms (1.18 ms each) | 208.59 ms (1.04 ms each) | −11.7% | 0.66x → 0.75x |

The Rust side was unchanged (120.52 → 120.07 ms and 156.03 → 155.93 ms). The X25519MLKEM768 gain
(−27.8 ms over 200 handshakes, 0.14 ms per handshake) is larger than the 7% run-to-run spread
and follows the transcript: its ClientHello and ServerHello carry 2.3 KB more key share, which
`tls13` 0.6.4 hashed again four to five times per side and 0.6.5 hashes once. The X25519 gain
(−3.8%) is the size of the spread and is not claimed on its own.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 89.3 ms (Pion) and
  122.5 ms (Rust) of CPU against about 411–450 ms of wall time, and both sides make the same
  system calls. Read 1.03x as disk latency, not code speed.
- `netwatch` 9.39x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.64x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages; the step also hashes
  the PCM, which is why `crypto_accel` 0.1.10 made it 17% faster on this host.
- `sqlite` 1.02x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

## Where the Pion time goes (function-level attribution)

The tables of this section were measured two pins ago (`2055c1b7` → `ffc7c258`, with `quic`
0.3.3, `udp` 0.1.0 and `crypto_accel` 0.1.7); the same counts for A, B and C of this revision are
in [A → B → C](#254cd5c2--c4545f3d-quic-036-crypto_accel-0111-three-way-ab). Later revisions took them from 57.78 to 47.95
(`c8656519`, `udp` 0.1.1, `quic` 0.3.4), 41.11 (`254cd5c2`, `quic` 0.3.5: this revision's A,
which reproduces that count) and 38.98 heap objects per echo (this revision), and from 454.2 to
412.3, 305.9 and 308.1 RC operations.

`pionc run --release --profile=...` on the same VM as the tables above, same packages, once with
each compiler (`2055c1b7` → `ffc7c258`; the `2055c1b7` allocation and RC counts are exactly those
of the previous revision of this page). `profile_attr.py` (this directory) turns the reports into
the tables below:

- **Allocation and RC counts are exact and per unit.** Two `--profile=alloc,rc` runs of the same
  command differ only in the number of units (`quic-dgram x25519 0 -1 0` against
  `quic-dgram x25519 10000 5000 0`; `quic-hs <group> 0` against `quic-hs <group> 200`); their
  difference divided by the units removes the process start, the TLS configurations and (for the
  DATAGRAM echoes) the handshake. The totals cover every allocation and RC operation. The
  per-package and per-function figures cover only what the profiler attributes to one of the
  functions it lists (at most 200, each counted at its first Pion frame); the rest is given as a
  separate figure, never dropped.
- **CPU shares come from a separate `--profile=cpu` run** (`quic-dgram x25519 100000 50000 0`,
  `quic-hs <group> 3000`, 2,624–3,708 samples at 1 ms), because `--profile=rc` compiles RC
  operations out of line. The denominator is every sample of the process minus the profiler's own
  frames (`pion_prof_*`, 7–11% of the samples); samples of functions outside the listed 200 are a
  row of their own. The classes are `profile_attr.py`'s. They are shares of the Pion process's
  CPU, not a comparison with Rust, and are not converted into milliseconds.
- The reports asked for in `--profile=cpu,alloc,rc` form are reproduced with
  `pionc run --release --profile=cpu,alloc,rc --profile-out p.json bench/shell_e2e/pion -- quic-dgram x25519 10000 5000 262144`
  and `... -- quic-hs x25519 200`.

```sh
cd bench/shell_e2e/pion
pionc run --release --profile=alloc,rc --profile-out d0.json . -- quic-dgram x25519 0 -1 0
pionc run --release --profile=alloc,rc --profile-out d.json  . -- quic-dgram x25519 10000 5000 0
pionc run --release --profile=cpu      --profile-out dc.json . -- quic-dgram x25519 100000 50000 0
python3 ../profile_attr.py --base d0.json --run d.json --units 10000 --unit "DATAGRAM echo" --cpu dc.json
```

### Per DATAGRAM echo (one 1000-byte DATAGRAM client → server → client, both ends in the process)

| measure | `2055c1b7` | `ffc7c258` | change |
| --- | ---: | ---: | ---: |
| managed heap objects | 57.83 (3,214 B) | 57.78 (3,212 B) | −0.1% |
| payload (backing) allocations | 17.08 | 17.08 | 0 |
| RC operations | 535.74 (239.0 inc + 296.8 dec) | 454.20 (198.2 inc + 256.0 dec) | **−15.2%** |
| … attributed to listed functions / outside them | 308.14 / 227.60 | 243.18 / 211.02 | |
| `QuicConnection::make_packet` RC operations | 111.77 | 63.19 | **−43.5%** |
| boxed scalar tuples (`alloc:scalar_tuple`) | 2.04 | 2.00 | −2% |
| boxed `Option` (`alloc:option`) | 0.17 | 0.17 | 0 |

With both compilers, less than 0.01 heap objects per echo fall outside the listed functions.

| package (listed functions only, `ffc7c258`) | heap objects | RC ops |
| --- | ---: | ---: |
| `quic` | 27.64 (was 27.68) | 188.87 (was 253.83) |
| `shell_e2e` (this benchmark's driver) | 17.14 | 48.31 |
| `udp` (this repository) | 13.00 | 6.00 |
| outside the listed functions | <0.01 | 211.02 (was 227.60) |

Top functions (`ffc7c258`): heap objects — `drain` (driver) 8.09, `udp::RecvBuffers::meta`
8.00, `QuicConnection::send_datagram` 6.00, `decode_data_frame_into` 4.00 (all unchanged); RC
operations — `QuicConnection::make_packet` 63.19 (was 111.77), `receive_on` 20.01 (24.01),
`detect_loss` 19.31 (19.50), `drain` 16.00 (16.00), `ServerSide::turn` 15.09 (15.09),
`seal_packet` 12.25 (16.25), `PacketKeys::header_aad` 12.00 (12.00), `PacketSpace::take`
11.06 (11.00).

| CPU class (Pion process, `quic-dgram`) | `2055c1b7` | `ffc7c258` |
| --- | ---: | ---: |
| kernel / libc / `udp` bridge (`sendmsg` / `recvmmsg`, unresolved `[external]`) | 28.3% | 25.0% |
| SHA-256 / HMAC / HKDF (C; `compress` alone 23.0% and 24.0%) | 23.1% | 24.0% |
| benchmark driver Pion code (socket drain and send loops, `pattern`, `ClientSide::on_datagram`, ...) | 15.9% | 14.4% |
| AES-128-GCM + header protection (C) | 10.3% | 11.6% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers) | 10.1% | 10.4% |
| `quic` Pion code | 6.9% | 8.0% |
| allocator | 2.8% | 3.6% |
| other (runtime, `udp` / `crypto_accel` / `crypto` Pion code) | 2.6% | 2.9% |
| outside the listed functions | 0.0% | 0.0% |

The CPU runs counted 2,680 (`2055c1b7`) and 2,624 (`ffc7c258`) samples for 100,000 echoes
(266 and 288 of them the profiler's; 2,712 ms and 2,655 ms of wall time, profiler included).

Reading it:

- **Part of the Pion CPU in this phase is the benchmark's own work, not `quic`.** Each echo is
  compared byte by byte with `pattern(id)` (a 1000-byte loop, regenerated per echo), and after
  the last echo the client takes a SHA-256 over all the patterns (10 MB; 100 MB in the CPU run).
  The Rust twin does the same work; both sides time that digest in the echo-stream phase (see
  "Phase by phase"), but the CPU profile covers it. The SHA-256 row is almost all that digest: `compress` is
  `crypto_accel`'s portable C block function (its SHA-NI kernel never shows up, so this CPU has no
  SHA extensions; the Rust `sha2` crate also runs its software path here). The driver row holds
  the checking loops together with the driver's own socket receive and send loops (`drain`,
  `send_datagram`), which are I/O work every QUIC user has.
- **RC traffic fell by 82 operations per echo (−15%)**, most of it in `make_packet` (−48.6,
  [AFK-surf/pion#828](https://github.com/AFK-surf/pion/pull/828): no RC on `mut` locals, on
  pinned `mut` fields passed to calls or on `mut` match anchors). The RC share of the CPU stayed
  at about 10% (243 → 244 samples), and the 10,000 echoes got 2.7% faster in the head-to-head
  run. `make_packet` is still the largest RC site (63 per echo, 26% of the attributed RC
  operations). In a profile of the `quic` package's own DATAGRAM benchmark (200,000 datagrams),
  `PacketKeys::mask_ok` (header protection) now shows up among the listed functions with
  4,800,132 RC operations (24 per datagram), while `receive_packet` went from 2,400,101 to
  800,055. With `2055c1b7` `mask_ok` was not among the listed functions, so these profiles do not
  show whether it had no RC operations before or whether they were counted in its caller; whether
  inlining or #828 changed it is for the compiler side to check.
- **Boxed scalar tuples are not gone on this path.** #831 returns `Result` / `Option` of 2–3 word
  tuples through a wide result buffer, and removes almost all of them per handshake (below); the
  2.00 left per echo are one site, `udp::send_impl` (the profiler reports line 1046 of
  `udp.pion`; the tuple is `let (sfam, shi, slo) = match t.src_ip { ... }` at
  `udp.pion:1058`, built by a `match` expression into a local, not a returned value).
- `StringBuilder::write_bytes` ([AFK-surf/pion#812](https://github.com/AFK-surf/pion/issues/812))
  takes no samples here: `tls13` already encodes with block copies.

### Per handshake (`quic-hs`: one full QUIC + TLS 1.3 handshake, client and server)

`2055c1b7` → `ffc7c258`, same VM, same packages (`tls13` 0.6.5, `crypto_accel` 0.1.7,
`crypto` 0.8.3):

| measure | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| managed heap objects | 2,828 → 2,720 (197,880 → 193,560 B) | 2,963 → 2,837 (203,016 → 197,976 B) |
| … attributed to listed functions / outside them | 2,821.9 / 6.1 → 2,716.9 / 3.1 | 2,949.9 / 13.1 → 2,826.9 / 10.1 |
| payload (backing) allocations | 208 → 208 | 266 → 266 |
| RC operations | 9,540 → **8,814** (−7.6%) | 10,165 → **9,323** (−8.3%) |
| … attributed to listed functions / outside them | 7,710.3 / 1,829.7 → 7,075.3 / 1,738.7 | 8,133.3 / 2,031.7 → 7,394.3 / 1,928.7 |
| boxed scalar tuples (`alloc:scalar_tuple`, #831) | 118 → **10** (−91.5%) | 138 → **12** (−91.3%) |
| boxed `Result` / `Option` | 26 / 13 → 26 / 13 | 26 / 13 → 26 / 13 |

- The boxed scalar tuples per handshake were almost all `quic::read_varint` (100 per handshake
  with X25519, 116 with X25519MLKEM768); #831 returns them through the wide result buffer. The 10 and 12 left are
  `udp::send_impl`, the same site as on the DATAGRAM path.
- `make_packet` RC operations 548 → 360 (X25519) and 640 → 412 (X25519MLKEM768);
  `parse_client_hello` 165 → 133. Unchanged: `quic::PacketKeys::wipe` 736 and `KeyDirection::wipe`
  234 (zeroing retired keys), the driver's `run_handshakes` 412, `asn1::parse_x509_der_with_limits`
  378, `hkdf_sha256_expand_accel` 336, `decode_header_at` 280, `DerReader::read_sequence` 270.
- Per-package RC operations (X25519, listed functions): `quic` 3,968 → 3,433, `tls13`
  1,467 → 1,367, `asn1` 1,348 and the driver 759 unchanged. Heap objects: `quic` 1,183 → 1,076,
  the other packages unchanged.

| CPU class (Pion process, `quic-hs`) | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| Curve25519: X25519 key share + Ed25519 sign / verify (C) | 37.5% → 38.2% | 31.0% → 30.2% |
| SHA-256 / HMAC / HKDF (C) | 20.8% → 19.7% | 19.1% → 19.5% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers) | 10.7% → 10.0% | 10.6% → **8.7%** |
| kernel / libc / `udp` bridge | 10.2% → 10.3% | 11.3% → 10.4% |
| ML-KEM-768 (C) | — | 9.6% → 9.9% |
| `quic` + `tls13` + `crypto` + `asn1` Pion code | 9.6% → 9.8% | 7.7% → 9.6% |
| allocator | 4.3% → 3.6% | 4.0% → 3.5% |
| other (AES-GCM, runtime, driver, `udp`, `crypto_accel` Pion code) | 5.4% → 6.2% | 4.7% → 5.8% |
| outside the listed functions | 1.4% → 1.9% | 2.1% → 2.4% |

The CPU runs: 2,860 → 2,798 samples for X25519 (215 → 188 profiler samples left out, 38 → 50
outside the listed functions) and 3,708 → 3,645 for X25519MLKEM768 (277 → 261 left out, 72 → 81
outside), 3,000 handshakes each.

Reading it:

- **60–62% of the Pion handshake CPU is C crypto kernels in `crypto_accel`** (Curve25519,
  SHA-256, ML-KEM, AES-GCM); the Rust side's `aws-lc` kernels are assembly. Curve25519 (X25519
  and Ed25519) is the largest row in both groups (38.2% and 30.2%), then SHA-256 / HMAC / HKDF
  for the transcript's single pass and the key schedule (almost all in `crypto_accel`'s portable
  C block function `compress`; this CPU has no SHA extensions). This points at the libraries more
  than at code generation.
- 8% fewer RC operations and 91% fewer boxed scalar tuples per handshake left the 200 handshakes
  within noise in the head-to-head run (−1.0% X25519, −0.1% X25519MLKEM768): RC and allocation
  are 12–14% of this CPU, and the crypto kernels did not change.

### `254cd5c2` → `c4545f3d`, `quic` 0.3.6, `crypto_accel` 0.1.11: three-way A/B

A = `254cd5c2` + `quic` 0.3.5 + `crypto_accel` 0.1.10 with the previous driver (the previous
revision's C); B = `254cd5c2` + `quic` 0.3.6 + `crypto_accel` 0.1.11 with this revision's driver;
C = `c4545f3d` with B's packages and driver. Times are the medians of the head-to-head tables
above (one `bench_compare.py` run, A, B, C and Rust alternating in the same rounds on one VM).
Allocation and RC counts are exact per run (`profile_attr.py`, the commands at the top of the
attribution section) and quoted from the Xeon host: the per-handshake counts are the same on the
EPYC host, the per-echo and per-MiB counts differ slightly between the hosts (C per MiB of the
upload there: 24,634.5 heap objects, 327.75 payload allocations, 34,829.5 RC operations; per
echo 38.9955 heap objects and 308.1861 RC operations against 38.9809 and 308.0769). CPU shares are
from the Xeon host.

The package change: `quic` 0.3.6 paces with a token bucket that no longer holds a packet for less
than a millisecond, and wipes packet keys without RC; `crypto_accel` 0.1.11 computes GHASH in the
POLYVAL domain and X25519 on radix 2^64 with BMI2 + ADX (chosen at run time by CPUID; both hosts
have them). The driver change: `drain` (`quic_e2e.pion`) pushes the `Bytes` that
`RecvBuffers::payload_bytes` already copied out of the receive buffer when the datagram is one
whole packet (no GRO segment split, every packet of these loopback runs), instead of copying it a
second time with `slice`, so it copies each packet once, as the Rust twin does
(`BytesMut::from(&store[i][at..end])`). `c4545f3d` is 3 commits after `254cd5c2`; the one that
changes generated code is AFK-surf/pion#850 (`BytesView` / `ImmBytesView` / `StrView` loop
headers hoisted with their bounds checks, and no read-only test in proven `b[i] = v` loops).

| phase (medians) | A | B | C | A → B (packages + driver) | B → C (compiler) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 10,000 DATAGRAM echoes | 167.01 ms | 163.06 ms | 161.52 ms | −2.4% | −0.9% |
| 256 KiB echo stream (+ the 10 MB digest) | 50.37 ms | 50.06 ms | 47.02 ms | −0.6% | **−6.1%** |
| 200 handshakes, X25519 | 136.13 ms | 132.55 ms | 133.10 ms | −2.6% | +0.4% |
| 200 handshakes, X25519MLKEM768 | 182.26 ms | 177.68 ms | 178.43 ms | −2.5% | +0.4% |
| one handshake (fresh process), X25519 / X25519MLKEM768 | 0.92–0.94 / 1.19 ms | 0.92–0.93 / 1.20 ms | 0.92–0.94 / 1.19 ms | within noise | within noise |
| 16 MiB upload, X25519 | 109.62 ms | 105.05 ms | 105.79 ms | **−4.2%** | +0.7% |
| 16 MiB upload, X25519MLKEM768 | 109.38 ms | 104.75 ms | 105.63 ms | **−4.2%** | +0.8% |
| 2,048 relay messages (32 MiB) | 208.88 ms | 209.37 ms | 210.20 ms | +0.2% | +0.4% |
| storage: fs_ops / sqlite / opus (+ PCM digest) | 346.13 / 29.11 / 35.49 ms | 342.43 / 29.23 / 35.47 ms | 343.52 / 29.48 / 35.60 ms | within noise | within noise |
| stripped executable | 2,052,648 B | 2,105,992 B | 2,101,896 B | +53,344 B | −4,096 B |

Whole-process wall times of the 9 rounds: DATAGRAM workload A 220.5 ms at best (median 221.9),
B 215.0 (218.1), C 212.7 (214.1); X25519 upload A 116.9 (118.7), B 113.3 (114.3), C 113.3
(115.2).

Cold build of `pion/` (`pionc build --release` with an empty `PION_CACHE_DIR` and the git
dependencies already in `PION_GIT_CACHE_DIR`; the two compilers alternating, 3 builds each):

| host | `254cd5c2` | `c4545f3d` | change | no-op rebuild (same CAS) |
| --- | ---: | ---: | ---: | ---: |
| Xeon @ 2.20 GHz, 12 CPUs | 3,990 / 4,006 / 4,089 ms | 3,959 / 3,967 / 4,117 ms | −1.0% (medians), within noise | 154–163 → 156–159 ms |
| AMD EPYC 9B45, 48 CPUs | 1,177 / 1,229 / 1,234 ms | 1,170 / 1,176 / 1,207 ms | −4.3% (medians) | 43–45 → 43–45 ms |

Both compilers build this revision's `pion/` (B's and C's packages and driver).

Per DATAGRAM echo (`quic-dgram x25519 10000 5000 0` minus `... 0 -1 0`, per echo):

| measure | A | B | C |
| --- | ---: | ---: | ---: |
| managed heap objects | 41.11 (2,337 B) | **38.98 (2,234 B)** | 38.98 (2,234 B) |
| payload (backing) allocations | 16.75 | **14.57** | 14.57 |
| RC operations | 305.9 | 308.1 | 308.1 |
| tuples (`alloc:tuple`) | <0.001 | <0.001 | <0.001 |
| `QuicConnection::make_packet_raw` RC | 45.14 | **39.48** | 39.47 |
| driver `drain`: heap objects / RC | 6.09 / 10.00 | **4.08** / 12.00 | 4.08 / 12.00 |

Per handshake (`quic-hs <group> 200` minus `... 0`, per handshake):

| measure | A | B | C |
| --- | ---: | ---: | ---: |
| X25519: heap objects | 2,653 (190,360 B) | 2,643 (189,496 B) | 2,643 (189,496 B) |
| X25519: RC operations | 8,301 | **7,695** | 7,695 |
| X25519: `PacketKeys::wipe` / `KeyDirection::wipe` RC | 736 / 234 | **352 / 170** | 352 / 170 |
| X25519: tuples | 32 | 32 | 32 |
| X25519MLKEM768: heap objects | 2,758 (194,120 B) | 2,746 (193,160 B) | 2,746 (193,160 B) |
| X25519MLKEM768: RC operations | 8,706 | **8,102** | 8,102 |
| X25519MLKEM768: tuples | 36 | 36 | 36 |

Per MiB of the X25519 upload (`quic-stream x25519 4194304` minus `... 0`, per MiB): heap objects
24,745.00 (A) → 24,621.50 (B) → 24,608.50 (C), payload allocations 396.25 → **325.50** → 323.75,
RC operations 35,344.5 → 34,708.5 → 34,587.5, tuples 0.75 in all three.

| CPU class (Xeon host, Pion process) | A | B | C |
| --- | ---: | ---: | ---: |
| `quic-dgram`, 100,000 echoes: whole run (profiler included) | 2,236 ms | 2,263 ms | 2,056 ms |
| … kernel / libc / `udp` bridge | 29.4% | 30.5% | 35.0% |
| … benchmark driver Pion code (`pattern`, `ClientSide::on_datagram`, socket loops) | 21.6% | 23.3% | **15.7%** |
| … of which `ClientSide::on_datagram` / `pattern` (self) | 8.3% / 11.8% | 9.9% / 11.6% | **4.5% / 10.3%** |
| … SHA-256 / HMAC / HKDF (C, `sha256_avx2`) | 16.5% | 16.9% | 18.1% |
| … AES-128-GCM + header protection (C) | 11.1% | 9.3% | 7.9% |
| … RC runtime + allocator | 10.5% | 9.7% | 11.4% |
| … `quic` Pion code | 7.6% | 6.6% | 7.7% |
| `quic-hs x25519`, 3,000 handshakes: whole run | 2,617 ms | 2,609 ms | 2,624 ms |
| … Curve25519: X25519 + Ed25519 (C) | 41.2% | 38.1% | 38.5% |
| … of which X25519 itself (`pion_crypto_accel_x25519` → `x25519_fe64`, self) | 12.5% | 9.8% | 10.1% |
| … SHA-256 / HMAC / HKDF (C) | 14.9% | 15.9% | 16.6% |
| … RC runtime + allocator | 13.2% | 15.1% | 13.7% |
| `quic-stream x25519`, 16 MiB: SHA-256 / kernel + `udp` bridge | 51.4% / 40.4% | 41.9% / 51.3% | 51.8% / 39.5% |

The CPU runs: 2,205 / 2,232 / 2,026 DATAGRAM samples (170 / 192 / 185 profiler samples left out,
none outside the listed functions) and 2,608 / 2,600 / 2,614 handshake samples (193 / 219 / 228
left out; 51 / 42 / 27 outside). The 16 MiB upload profile has only 111–117 samples, so its shares
are coarse. Wall times taken under the profiler include its overhead and are not performance
figures.

Reading it:

- **The packages (A → B) make the upload 4.2% and the 200 handshakes 2.5–2.6% faster, the
  DATAGRAM echoes 2.4%.** On the handshake path `quic` 0.3.6 removes 7% of the RC operations
  (8,301 → 7,695 for X25519, 8,706 → 8,102 for X25519MLKEM768; the key wipes alone go from 970 to
  522) and `crypto_accel` 0.1.11's radix-2^64 X25519 takes X25519's own share from 12.5% to 9.8%
  of the `quic-hs` CPU. On the DATAGRAM path `quic` 0.3.6 takes 5.7 RC operations per echo out
  of `make_packet_raw` (45.14 → 39.48). A → B changes the packages and the driver together, so
  its count changes are their joint result: 2.18 fewer payload allocations and 2.13 fewer heap
  objects per echo (2.01 of them attributed to `drain`, whose single copy is the change there, with
  2 more RC operations in it), 308.1 RC operations per echo in all (+2.2), and 70.75 fewer payload
  allocations per MiB of the upload (396.25 → 325.50), which receives through the same `drain`.
- **The compiler (B → C) makes the echo stream 6.1% faster** (50.06 → 47.02 ms; 1.33x → 1.42x),
  the phase that carries the 10 MB DATAGRAM digest and the 256 KiB stream echo, and keeps the
  other four steady-state phases within +0.8% / −0.9% on this host (on the EPYC host: −3.5% on the
  echo stream, the others within +1.3% / −0.3%). It leaves the per-handshake counts unchanged. On the
  Xeon host, RC operations per echo move from 308.1232 to 308.0769, payload allocations per MiB
  from 325.50 to 323.75 and RC operations per MiB from 34,708.5 to 34,587.5; these runs do not
  isolate the cause of those small differences. In the CPU profile of the DATAGRAM process
  the driver's `ClientSide::on_datagram` falls from 9.9% to 4.5% self and `pattern` from 11.6% to
  10.3% (byte-by-byte comparisons and fills in `BytesView` / `Bytes` loops), but the 10,000
  echoes themselves move by only −0.9% (163.06 → 161.52 ms) because the phase also holds the
  idle time below. With no steady-state phase slower by 1% or more on this host and the echo
  stream 6.1% faster (on the EPYC host the DATAGRAM echoes are 1.3% slower, 82.58 → 83.67 ms, and
  the echo stream 3.5% faster), `c4545f3d` replaces `254cd5c2` as `PION_REV` of this repository's CI. It also makes the
  program 4,096 B smaller and builds it from an empty cache in the same time (−1.0%, within
  noise, on the Xeon; −4.3% on the EPYC).

### Idle time after the NAT rebinding

`quic` 0.3.6's pacing change did not remove the gap between wall time and CPU time of the
DATAGRAM workload. Each Pion process of that workload uses about 23.6 ms less CPU than its wall
time in A, B and C alike, on both hosts (Rust: 1.20 ms on the Xeon host, 0.52 ms on the EPYC
host). Variants of the same command on the
benchmark VMs, A, B, C and Rust interleaved, 1 warm-up + 6 runs each, medians
(`quic-dgram x25519 <n> <rebind_at> <echo>`, whole process; wall − CPU is the median wall time
minus the median CPU time; the voluntary context switches are each process's own `ru_nvcsw`):

| variant (Xeon host) | wall − CPU, A / B / C / Rust | voluntary context switches | DATAGRAM phase, C / Rust |
| --- | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 22.59 / 22.57 / 22.57 / 0.33 ms | 22 / 22 / 22 / 1 | 161.44 / 120.97 ms (0.75x) |
| 10,000 echoes, no rebinding, no echo stream | 0.36 / 0.33 / 0.30 / 0.34 ms | 1 / 1 / 1 / 1 | **140.75 / 118.25 ms (0.84x)** |
| handshake and close only | 0.22 / 0.17 / 0.16 / 0.22 ms | 1 | — |
| no DATAGRAM, 256 KiB echo stream | 0.23 / 0.20 / 0.22 / 0.22 ms | 1 | — |
| 16 MiB upload (`quic-stream`) | 6.08 / 3.85 / 3.48 / 0.33 ms | 7 / 4 / 4 / 1 | — |

On the EPYC host: 23.30 / 23.29 / 23.28 / 0.13 ms with the rebinding (23 context switches),
0.12–0.13 ms without; the 16 MiB upload 3.26 / 2.23 / 2.22 ms (Rust: 30.43 ms there).

So the idle time is the rebinding: an estimated 22.6 ms (Xeon) to 23.3 ms (EPYC), with 21–22
additional voluntary context switches (`ru_nvcsw` counts blocking waits, not an exact number of
timer sleeps), the same before and after the pacing change, while the upload's gap shrank from 6.1 to 3.5 ms with
`quic` 0.3.6. On a port-only rebinding `QuicConnection::migrate_to` (`conn_paths.pion`) calls
`reset_path_congestion`, which restarts the congestion controller from its initial window and the
RTT estimate from its initial value, as RFC 9000 §9.4 requires for a new peer address; §9.4 also
lets an endpoint keep both when only the port changed, which is what NAT rebinding is. In an
experimental build of `quic` 0.3.6 without that call (not part of this revision; a shared, loaded
development host, 7 runs each after a warm-up), the same 10,000 echoes with the rebinding ran
with 5.8 ms between wall time and CPU (23.4 ms with the call) and 1 voluntary context switch
(17); without the rebinding the two builds were the same (0.8 / 1.0 ms). The 0.74x of the
DATAGRAM phase therefore includes about 22.6 ms of waiting that the Rust twin's `noq-proto` does
not do; the echoes themselves run at 0.84x on this host. Keeping the congestion and RTT state on
a port-only rebinding belongs in `quic`, not in this benchmark.

- **Next highest-leverage items** (C, Xeon host; DATAGRAM 0.74x, handshakes 0.88x–0.91x):
  1. the idle time after a port-only rebinding (above): 22.6 ms of the 161.5 ms DATAGRAM phase;
  2. the DATAGRAM transmit / receive path: kernel / libc / `udp` bridge 35.0% of the DATAGRAM
     process CPU (`[external]` 32.9% self), one `sendmsg` per DATAGRAM (no GSO or `send_batch` in
     `quic`'s transmit queue or in the driver);
  3. Curve25519 for the handshakes: X25519 + Ed25519 sign / verify are 38.5% of the `quic-hs`
     CPU (`x25519_fe64` 10.1% self; the Ed25519 `ge_*` / `fe_*` group arithmetic, not yet on
     radix 2^64, most of the rest: `ge_p2_dbl` 5.2%, `ge_p1p1_to_p3` 4.5%, `ge_p1p1_to_p2` 4.1%,
     `ge_madd` 3.3%), against `aws-lc`'s assembly on the Rust side; then SHA-256 (`sha256_avx2`
     13.8% of the handshake CPU, 18.1% of the DATAGRAM CPU) and RC + allocator (13.7% of the
     handshake CPU, 11.4% of the DATAGRAM CPU; per handshake `asn1::parse_x509_der_with_limits` 378 RC operations, `PacketKeys::wipe`
     352, `make_packet_raw` 305, per echo `make_packet_raw` 39.5 and `receive_on` 20.0).
  The driver's own checking (`pattern` 10.3% self, `ClientSide::on_datagram` 4.5%) is work the
  Rust twin does too.

The previous revision's three-way run (`c8656519` → `254cd5c2`, `quic` 0.3.5, `crypto_accel`
0.1.10) made the 16 MiB upload, the 32 MiB relay and the echo stream 25–31% faster on this host
(AVX2 SHA-256), the 200 handshakes 7% and the DATAGRAM echoes 2.6% faster; its tables are in this
file's history.

### A second host: AMD EPYC with SHA-NI and VAES

The same script, the same three builds and the same rounds on a dedicated AMD EPYC 9B45 VM (48
CPUs; SHA-NI, VAES, AVX-512, BMI2, ADX; same Ubuntu image, libzstd and rustc; 1-minute load
average 0.94 before the measured rounds, 1.38 after). Its SHA-256 runs through `sha256_ni` in all
three builds (and through SHA-NI in the Rust `sha2`), and its AES-GCM through the VAES kernels:

| phase (medians) | A | B | C | Rust | C vs Rust | A → B | B → C |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 16 MiB upload, X25519 | 31.36 ms | 30.60 ms | 30.49 ms | 28.96 ms | 0.95x | −2.4% | −0.3% |
| 16 MiB upload, X25519MLKEM768 | 31.53 ms | 30.29 ms | 30.23 ms | 28.27 ms | 0.94x | −3.9% | −0.2% |
| 10,000 DATAGRAM echoes | 86.65 ms | 82.58 ms | 83.67 ms | 51.42 ms | **0.61x** | −4.7% | +1.3% |
| 256 KiB echo stream (+ the 10 MB digest) | 12.29 ms | 11.82 ms | 11.41 ms | 8.43 ms | 0.74x | −3.8% | −3.5% |
| 2,048 relay messages (32 MiB) | 58.07 ms | 57.92 ms | 58.16 ms | 56.34 ms | 0.97x | −0.3% | +0.4% |
| 200 handshakes, X25519 | 51.94 ms | 49.42 ms | 49.45 ms | 41.92 ms | 0.85x | −4.9% | +0.1% |
| 200 handshakes, X25519MLKEM768 | 65.28 ms | 63.07 ms | 62.83 ms | 53.07 ms | 0.84x | −3.4% | −0.4% |
| storage: fs_ops / sqlite / opus | 282.14 / 18.78 / 13.17 ms | 278.10 / 19.15 / 13.19 ms | 285.51 / 18.41 / 13.15 ms | 276.70 / 18.87 / 16.80 ms | 0.97x / 1.03x / 1.28x | within noise | within noise |

North-Star steady state on this host: C 0.61x–0.97x (A 0.59x–0.97x, B 0.62x–0.97x). Of the 83.67 ms
DATAGRAM phase about 23.3 ms is the same idle time after the rebinding as on the Xeon host
(without the rebinding the phase is 60.13 ms against Rust's 51.97 ms, 0.86x). The CPU profile of
C attributes the DATAGRAM process to the kernel / libc / `udp` bridge 36.7%, the driver 22.2%
(`pattern` 14.5% self, `ClientSide::on_datagram` 6.0%), AES-GCM 10.3%, `quic` 7.7%, RC 7.5% and
SHA-256 / HMAC / HKDF 7.3% (`sha256_ni` itself 7.1%); the handshakes to Curve25519 53.8%, SHA-256 9.6% and RC 8.3%.

### Same compression on both sides

Both encoders use zstd level 3 with a 2 MiB window (`window_log = 21`), and `bench_compare.py`
checks every run's output bytes (constant across rounds, within 5% of Rust's). On this host the
two libzstd versions differ slightly:

| workload | Pion (system libzstd 1.5.5) | Rust (bundled libzstd 1.6.0) |
| --- | ---: | ---: |
| 16 MiB QUIC upload | 967,499 B (+0.20%) | 965,527 B |
| 32 MiB relay pipeline | 2,010,425 B (+0.05%) | 2,009,395 B |

On a Debian 13 host (system libzstd 1.5.7) the Pion side produces exactly 965,527 B and
2,009,395 B, the same as the Rust crate. Before the revision that moved the Pion side to the libzstd bridge, it used the pure-Pion `zstd`
package (985,681 B and 1,982,190 B).

### Summary

- **Binary size:** Pion's stripped executable is 2.00 MiB against 7.14 MiB (72% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Peak RSS:** 4.8–10.3 MiB for Pion against 7.0–12.1 MiB for Rust; Pion is lower on all seven
  workloads.
- **Process start-up:** Pion needs 0.03–4.56 ms before the first handshake byte, Rust
  51.4–53.6 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state (Xeon without SHA extensions):** Pion is ahead on the phases that hash bulk data
  (upload 1.37x, relay 1.37x, echo stream with the DATAGRAM digest 1.42x); Rust is ahead on the
  QUIC DATAGRAM path (0.74x, of which about 22.6 ms is idle time after the NAT rebinding: 0.84x
  without the rebinding; part of the rest is the benchmark's own checking, done on both sides). On
  the EPYC host with SHA-NI on both sides: 0.61x–0.97x.
- **Handshakes:** one handshake in a fresh process is at 1.13–1.17x (X25519) and 1.11x
  (X25519MLKEM768); repeated in one process, 0.91x and 0.88x (EPYC: 0.85x and 0.84x).
- **This revision (A → B → C):** `quic` 0.3.6 + `crypto_accel` 0.1.11 and the single-copy `drain`
  make the 16 MiB upload 4.2% faster, the 200 handshakes 2.5–2.6% (EPYC 3.4–4.9%) and the 10,000
  DATAGRAM echoes 2.4% (EPYC 4.7%), take 7% of the RC operations per handshake (8,301 → 7,695) and
  2.13 heap objects per echo (41.11 → 38.98), and add 53,344 B to the stripped executable
  (51,016 B of `text`). The compiler
  `254cd5c2` → `c4545f3d` makes the echo stream 6.1% faster (EPYC 3.5%), keeps the other
  steady-state phases within +1.3% / −0.9% on both hosts, removes 4,096 B and builds in the same
  time; it is this repository's new CI pin. `quic` 0.3.6 did not remove the 22.6–23.3 ms of idle
  time after the NAT rebinding (it does shrink the upload's from 6.1 to 3.5 ms); that idle time
  comes from resetting congestion and RTT state on a port-only rebinding.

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
