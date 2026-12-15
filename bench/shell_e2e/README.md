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
`pion-packages` CI pins; this repository's CI pins `d989effa`) that finds its standard library (`PION_SRC` pointing
at that checkout, or an installed `share/pion/std`). `pion/pion.toml` pins every package that tags
at different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE`, and `pion/pion.lock` lists each of its 23 git
packages once. `tls13` 0.6.5 and `crypto` 0.8.3 are tagged at one commit, and `asn1`, `mlkem768`,
`mlkem_core` and `sha3` are pinned at that commit too (`tls13` and `crypto_accel` both depend on
the last three; without those pins `crypto_accel` 0.1.12 brings a second copy of each);
`iroh_endpoint` 0.3.2 is tagged at a later commit, `crypto_accel` 0.1.12 at a later one still, and
`tls13` 0.6.6 and `quic` 0.3.8 at one commit after that; they all take `crypto`, `asn1`,
`mlkem768`, `mlkem_core` and `sha3` from these pins (none of them changed between these commits),
and `quic` 0.3.8 takes `crypto_accel` from its pin (unchanged between the 0.1.12 tag and its own
commit).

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
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.12: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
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
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.97x–1.04x and 1.17x–1.29x
now on the Xeon host (tables below).

## Interoperability (real UDP, separate processes)

`interop.py` runs every server × client pair for each group. Each client does a 4 MiB zstd
upload, then 2,000 DATAGRAM echoes with a NAT rebind after 1,000, then a 1 MiB echo stream after
the rebind, then a close. On Linux x86_64 (both benchmark hosts below, at this revision) all 18
runs passed: three implementations (Pion A, Pion B and Rust) as server and as client, 9 pairs for
each of `x25519` and `x25519mlkem768`; the macOS ARM64 matrix was last run with the earlier
pure-Pion `zstd` and has not been re-run with the libzstd bridge:

- the client's stdout is byte-identical across all nine pairs of a group;
- the server reported exactly one migration;
- each side's zstd output decodes on the other side (the system libzstd's frames decoded by the
  Rust crate's libzstd, and the reverse), and both recover the same plain-text SHA-256.

## Head-to-head results

Linux x86_64: an idle cloud VM (a reused instance, not a freshly booted one: up 6 minutes when the
measurement script started), Intel Xeon @ 2.20 GHz (12 CPUs; AVX2, BMI2, ADX and AVX-512,
**no SHA extensions and no VAES**), kernel 6.6, Ubuntu 24.04 (system libzstd 1.5.5). Idleness
is checked only by the 1-minute load average before the measured rounds (0.99; 1.57 after;
`bench_compare.py --max-load 1.0`, as `run_bench.sh` with `MAX_LOAD=1.0` passes it, refuses to
start at or above 1.0) and evened out by the alternating rounds. `pionc` at `AFK-surf/pion@d989effa` (`--release`; one prebuilt compiler for every Pion
build of this page, not rebuilt on the VM), `quic` 0.3.8, `tls13` 0.6.6, `crypto_accel` 0.1.12,
`iroh_endpoint` 0.3.2 and `udp` 0.1.1, the Rust twin with rustc 1.100.1 `--release` and fat LTO.
Both sides use the same system SQLite; Pion uses the system libzstd and decodes Opus with the
system C `libopus`, Rust uses its bundled libzstd 1.6.0 and `opus-rs`. 1 warm-up + 9 alternating
rounds; medians across rounds; every run's stdout is byte-identical across the implementations
(SHA-256 checked on every run). Ratios are Rust time (or size) divided by Pion's: above 1.00x
means Pion is faster or smaller, below 1.00x that Rust is.

The same rounds also measured the previous state of this directory as a third implementation,
built by the same compiler on the same VM:

- **A**: `b603ac20` (`quic` 0.3.7, `tls13` 0.6.5, the client verifying the server's chain
  against `TrustAnchor::SingleCaDer`);
- **B**: this revision (`quic` 0.3.8, `tls13` 0.6.6, the client's CA parsed once into a
  `tls13::RootStore` and verified through `TrustAnchor::Roots`), the "Pion" columns below.

`bench_compare.py` now also keeps every measured round's own timing object (`rounds_own` in the
JSON), so the ratios of the phases tabled in
[A → B](#b603ac20--quic-038-tls13-066-and-a-pre-parsed-trust-anchor-ab) (single handshakes,
steady-state phases, the 200 handshakes and the storage steps) are given two ways there: as the
ratio of the medians and as the median (with min and P95) of the 9 per-round ratios (A, B and
Rust alternate within a round). The whole-process, `setup`, relay handshake and `netwatch`
ratios are given as ratios of medians only (their paired values are in the evidence's
`calc.txt`). The same script on a second VM type with SHA extensions and VAES is in
[A second host](#a-second-host-amd-epyc-with-sha-ni-and-vaes). Different VMs of one type put
the same Pion phase a few percent apart (A here reproduces the previous revision's C at 128.35
against 129.96 ms for the 10,000 DATAGRAM echoes and 125.03 against 125.21 ms for 200 X25519
handshakes), so compare the columns of one run, not figures across revisions.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 112.5 ms | 200.9 ms | 1.79x | 108.3 ms | 199.8 ms | 1.84x | 10.1 MiB | 12.0 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 112.8 ms | 201.8 ms | 1.79x | 108.3 ms | 200.6 ms | 1.85x | 10.3 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 180.0 ms | 242.7 ms | 1.35x | 178.9 ms | 241.6 ms | 1.35x | 5.8 MiB | 7.4 MiB |
| QUIC 200 full handshakes, X25519 | 136.0 ms | 189.9 ms | 1.40x | 135.1 ms | 188.8 ms | 1.40x | 4.9 MiB | 7.0 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 181.1 ms | 224.4 ms | 1.24x | 180.0 ms | 223.3 ms | 1.24x | 4.9 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 212.9 ms | 290.1 ms | 1.36x | 211.8 ms | 289.0 ms | 1.36x | 10.3 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 445.7 ms | 477.5 ms | 1.07x | 87.9 ms | 121.3 ms | 1.38x | 7.3 MiB | 8.5 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,152 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on all seven workloads (by 0.08 MiB on the
relay pipeline). A's whole-process wall times were 112.3, 112.9, 179.8, 144.7, 190.1, 213.5 and
440.4 ms (same order), and A's peak RSS was within 0.13 MiB of B's.

The DATAGRAM process's wall time exceeds its CPU time by 1.1 ms in A, B and Rust alike (1.13 /
1.08 / 1.14 ms); the uploads use 4.2–4.5 ms less CPU than wall time in A and B (Rust: 1.1–1.2
ms), as in the previous revision (see [the NAT rebinding](#the-nat-rebinding-no-longer-idles)).

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion B (`quic` 0.3.8, `tls13` 0.6.6, `RootStore`) | 2,571,560 B (2.45 MiB) | **2,146,952 B (2.05 MiB)** |
| Pion A (`b603ac20`) | 2,567,256 B (2.45 MiB) | 2,142,856 B (2.04 MiB) |
| Rust `--release`, fat LTO | 8,111,320 B (7.74 MiB) | 7,488,224 B (7.14 MiB) |

A → B adds 4,096 B after `strip` (704 B of `text`, rounded up to a page by GNU ld 2.42).

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.2–53.5 ms on this host (the rest is the sockets, the TLS configurations, the server
endpoint and the corpus). The Pion side has no such cost **because this benchmark gives it a
deterministic counter as its entropy source** (so runs are reproducible), not because it seeds a
CSPRNG faster: its whole `setup` is 0.05–4.42 ms. That one-time 51 ms is also why 200 X25519MLKEM768
handshakes come out at 1.24x for the whole process while the handshakes themselves run at 0.97x.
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
the DATAGRAM phase; likewise the PCM SHA-256 is timed in the `opus` step. Both programs now also
report that digest's own time as `digest_us` (a part of `echo_us`, read around the digest loop;
not a phase of its own): [the echo phase split](#the-echo-phase-split-digest-and-stream).

| workload | phase | Pion (B) | Rust | Pion vs Rust | A (`b603ac20`) |
| --- | --- | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | setup | 4.41 ms | 53.45 ms | 12.12x | 4.38 ms |
|  | handshake | 0.79 ms | 0.99 ms | 1.25x | 0.84 ms |
|  | 16 MiB upload | 103.71 ms | 143.30 ms | **1.38x** | 103.35 ms (1.39x) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | setup | 4.42 ms | 53.43 ms | 12.08x | 4.38 ms |
|  | handshake | 1.05 ms | 1.23 ms | 1.17x | 1.09 ms |
|  | 16 MiB upload | 103.58 ms | 143.88 ms | **1.39x** | 103.64 ms (1.39x) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | setup | 0.24 ms | 51.33 ms | — | 0.22 ms |
|  | handshake | 0.78 ms | 1.01 ms | 1.29x | 0.84 ms |
|  | 10,000 DATAGRAM echoes | 128.41 ms | 120.29 ms | **0.94x** | 128.35 ms (0.94x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 46.49 ms | 66.75 ms | **1.44x** | 46.64 ms (1.43x) |
| QUIC 200 full handshakes, X25519 | setup | 0.05 ms | 51.24 ms | — | 0.02 ms |
|  | 200 handshakes | 117.28 ms | 122.13 ms | **1.04x** | 125.03 ms (0.98x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.05 ms | 51.20 ms | — | 0.03 ms |
|  | 200 handshakes | 160.64 ms | 156.01 ms | **0.97x** | 168.66 ms (0.93x) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | setup | 4.33 ms | 2.23 ms | 0.51x | 4.33 ms |
|  | handshake | 0.07 ms | 0.08 ms | 1.11x | 0.07 ms |
|  | 2,048 relay messages (32 MiB) | 204.74 ms | 285.00 ms | **1.39x** | 205.39 ms (1.39x) |
| storage + media (netwatch, fs_ops, sqlite, opus) | netwatch | 0.15 ms | 1.43 ms | 9.78x | 0.15 ms |
|  | fs_ops | 376.56 ms | 383.59 ms | 1.02x | 372.93 ms |
|  | sqlite | 29.78 ms | 31.36 ms | 1.05x | 29.74 ms |
|  | opus (404 packets, + the PCM digest) | 35.48 ms | 59.37 ms | 1.67x | 35.41 ms |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.94x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.94x–1.44x (A: 0.94x–1.43x).
The `quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes
do. `bench_compare.py` prints one such line for every implementation other than the baseline.

**200 sequential X25519 handshakes are now faster in Pion than in Rust on this host: 117.28
against 122.13 ms (1.04x; paired per-round median 1.036x, min 1.000x, P95 1.078x)**, from 0.98x
in A; X25519MLKEM768 goes from 0.93x to 0.97x (160.64 against 156.01 ms). One handshake in a
fresh process takes 0.78–0.79 ms (Pion) against 0.99–1.01 ms (Rust) with X25519 and 1.05 ms
against 1.23 ms with X25519MLKEM768 (A: 0.84 and 1.09 ms). In `quic-hs`, with warm caches and the
TLS configurations built once, one handshake takes 0.59 ms against 0.61 ms (X25519) and 0.80 ms
against 0.78 ms (X25519MLKEM768). B's `quic-hs` `setup` is 0.05 ms against A's 0.02–0.03 ms:
the CA is now parsed once there instead of in every handshake.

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

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 87.9 ms (Pion) and
  121.3 ms (Rust) of CPU against 445.7 ms and 477.5 ms of wall time, and both sides make the same
  system calls. Read 1.02x as disk latency, not code speed; the same disk wait moves A and B by
  1.0% between columns on this host (0.5% on the second host), with per-round A / B ratios from
  0.918 to 1.030 here.
- `netwatch` 9.78x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.67x compares two different decoders: the system C `libopus` on the Pion side against
  the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on stderr
  and not compared). It measures the libraries, not the languages; the step also hashes the PCM,
  which is why `crypto_accel` 0.1.10 made it 17% faster on this host.
- `sqlite` 1.05x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

## Where the Pion time goes (function-level attribution)

The tables of this section were measured four pins ago (`2055c1b7` → `ffc7c258`, with `quic`
0.3.3, `udp` 0.1.0 and `crypto_accel` 0.1.7); the same counts for A and B of this revision are
in [A → B](#b603ac20--quic-038-tls13-066-and-a-pre-parsed-trust-anchor-ab). Later revisions took
them from 57.78 to 47.95 (`c8656519`, `udp` 0.1.1, `quic` 0.3.4), 41.11 (`254cd5c2`, `quic`
0.3.5), 38.98 (`c4545f3d`, `quic` 0.3.6), 27.83 (`d989effa` with `quic` 0.3.7: this revision's
A, which reproduces that count) and 27.83 heap objects per echo (this revision), and from 454.2
to 412.3, 305.9, 308.0, 292.7 and 288.6 RC operations.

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

### `b603ac20` → `quic` 0.3.8, `tls13` 0.6.6 and a pre-parsed trust anchor: A/B

A = `b603ac20` (`quic` 0.3.7, `tls13` 0.6.5, `TrustAnchor::SingleCaDer`); B = this revision.
Both built by the same `pionc` (`d989effa`) and measured in the same alternating rounds as Rust.
The change has two parts:

- **Packages**: `quic` 0.3.8 derives the next 1-RTT key update's keys on demand
  (`KeyDirection::ensure_next`) instead of preparing them when a key phase is installed, and
  `tls13` 0.6.6 computes HKDF-Expand outputs of at most one hash block without the general
  multi-block path (`hkdf_first_block`, `hkdf_label_buffer`).
- **Driver** (`quic_e2e.pion`, `client_config`): the client's CA is parsed once into a
  `tls13::RootStore` (`RootStore::single`) and verified through `TrustAnchor::Roots`, as the Rust
  twin builds its `RootCertStore` once in `client_config`. With `SingleCaDer`, `tls13` parsed the
  CA certificate again in every handshake (`verify_chain_with_anchor` builds a one-anchor
  `RootStore` per call). The checks are the same: `verify_server_chain` and
  `verify_chain_with_anchor` share `verify_path` (every signature on the path, every validity
  period including the anchor's, CA constraints, the leaf's SAN identity and `serverAuth` EKU,
  unknown critical extensions, name constraints); `SingleCaDer` additionally rejects an expired
  anchor before path building, which `Roots` reports when the path reaches it. The parse moves
  into `setup` (B's `quic-hs` `setup` 0.05 ms against A's 0.02–0.03 ms on the Xeon host).

Every ratio in the two tables below is given two ways: **of medians** (median(A) / median(B), median(Rust) /
median(B)) and **paired** (the median of the 9 per-round ratios A_r / B_r and Rust_r / B_r, with
their min and P95, nearest rank). Above 1.000x: B faster. ⚑ marks a difference of more than 2
percentage points between the two; every one is explained under the tables.

Xeon host:

| phase | A | B | Rust | A → B | A / B: of medians | A / B: paired median [min, P95] | Rust / B: of medians | Rust / B: paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| one handshake (fresh process), X25519, upload workload | 0.84 ms | 0.79 ms | 0.99 ms | −5.7% | 1.061x | 1.065x [1.029, 1.090] | 1.253x | 1.249x [1.154, 1.319] |
| 16 MiB upload, X25519 | 103.35 ms | 103.71 ms | 143.30 ms | +0.3% | 0.997x | 1.003x [0.972, 1.024] | 1.382x | 1.380x [1.351, 1.413] |
| one handshake (fresh process), X25519MLKEM768, upload workload | 1.09 ms | 1.05 ms | 1.23 ms | −3.6% | 1.037x | 1.046x [1.008, 1.108] | 1.172x | 1.194x [1.111, 1.224] ⚑ |
| 16 MiB upload, X25519MLKEM768 | 103.64 ms | 103.58 ms | 143.88 ms | −0.1% | 1.001x | 1.002x [0.992, 1.017] | 1.389x | 1.389x [1.374, 1.449] |
| one handshake (fresh process), X25519, DATAGRAM workload | 0.84 ms | 0.78 ms | 1.01 ms | −7.2% | 1.078x | 1.080x [0.990, 1.113] | 1.291x | 1.296x [1.249, 1.355] |
| 10,000 DATAGRAM echoes | 128.35 ms | 128.41 ms | 120.29 ms | +0.1% | 0.999x | 0.998x [0.990, 1.017] | 0.937x | 0.936x [0.924, 0.952] |
| 256 KiB echo stream (+ the 10 MB digest) | 46.64 ms | 46.49 ms | 66.75 ms | −0.3% | 1.003x | 1.003x [0.991, 1.029] | 1.436x | 1.434x [1.427, 1.450] |
| 200 handshakes, X25519 | 125.03 ms | 117.28 ms | 122.13 ms | −6.2% | 1.066x | 1.068x [1.033, 1.098] | 1.041x | 1.036x [1.000, 1.078] |
| 200 handshakes, X25519MLKEM768 | 168.66 ms | 160.64 ms | 156.01 ms | −4.8% | 1.050x | 1.051x [1.038, 1.061] | 0.971x | 0.972x [0.961, 0.986] |
| 2,048 relay messages (32 MiB) | 205.39 ms | 204.74 ms | 285.00 ms | −0.3% | 1.003x | 1.003x [0.975, 1.040] | 1.392x | 1.386x [1.368, 1.411] |
| storage: fs_ops | 372.93 ms | 376.56 ms | 383.59 ms | +1.0% | 0.990x | 0.992x [0.918, 1.030] | 1.019x | 1.009x [0.968, 1.049] |
| storage: sqlite | 29.74 ms | 29.78 ms | 31.36 ms | +0.1% | 0.999x | 1.004x [0.926, 1.069] | 1.053x | 1.052x [1.004, 1.144] |
| storage: opus (404 packets, + the PCM digest) | 35.41 ms | 35.48 ms | 59.37 ms | +0.2% | 0.998x | 1.002x [0.990, 1.052] | 1.673x | 1.673x [1.660, 1.682] |

EPYC host (SHA-NI, VAES):

| phase | A | B | Rust | A → B | A / B: of medians | A / B: paired median [min, P95] | Rust / B: of medians | Rust / B: paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| one handshake (fresh process), X25519, upload workload | 0.38 ms | 0.38 ms | 0.49 ms | 0.0% | 1.000x | 1.015x [0.877, 1.167] | 1.274x | 1.259x [1.018, 1.493] |
| 16 MiB upload, X25519 | 30.28 ms | 30.45 ms | 28.90 ms | +0.5% | 0.995x | 1.002x [0.991, 1.007] | 0.949x | 0.949x [0.934, 1.982] |
| one handshake (fresh process), X25519MLKEM768, upload workload | 0.50 ms | 0.46 ms | 0.56 ms | −8.6% | 1.095x | 1.047x [0.910, 1.206] ⚑ | 1.229x | 1.182x [0.989, 1.396] ⚑ |
| 16 MiB upload, X25519MLKEM768 | 30.34 ms | 30.32 ms | 28.75 ms | 0.0% | 1.000x | 1.000x [0.991, 1.023] | 0.948x | 0.948x [0.935, 1.955] |
| one handshake (fresh process), X25519, DATAGRAM workload | 0.45 ms | 0.39 ms | 0.46 ms | −12.8% | 1.147x | 1.125x [0.869, 1.410] ⚑ | 1.175x | 1.138x [1.023, 1.337] ⚑ |
| 10,000 DATAGRAM echoes | 58.01 ms | 57.45 ms | 51.54 ms | −1.0% | 1.010x | 1.010x [1.002, 1.021] | 0.897x | 0.897x [0.889, 0.901] |
| 256 KiB echo stream (+ the 10 MB digest) | 11.40 ms | 11.37 ms | 8.43 ms | −0.3% | 1.003x | 1.004x [0.976, 1.013] | 0.742x | 0.742x [0.716, 0.749] |
| 200 handshakes, X25519 | 46.92 ms | 44.40 ms | 42.21 ms | −5.4% | 1.057x | 1.054x [1.043, 1.066] | 0.951x | 0.948x [0.940, 0.957] |
| 200 handshakes, X25519MLKEM768 | 60.29 ms | 57.83 ms | 53.54 ms | −4.1% | 1.043x | 1.042x [1.034, 1.050] | 0.926x | 0.926x [0.916, 0.931] |
| 2,048 relay messages (32 MiB) | 58.10 ms | 58.42 ms | 56.21 ms | +0.6% | 0.994x | 0.995x [0.989, 1.002] | 0.962x | 0.967x [0.960, 0.981] |
| storage: fs_ops | 288.67 ms | 290.10 ms | 290.44 ms | +0.5% | 0.995x | 1.019x [0.919, 1.125] ⚑ | 1.001x | 1.018x [0.902, 1.063] |
| storage: sqlite | 19.37 ms | 19.28 ms | 19.88 ms | −0.5% | 1.005x | 1.007x [0.936, 1.057] | 1.031x | 1.010x [0.914, 1.081] ⚑ |
| storage: opus (404 packets, + the PCM digest) | 13.15 ms | 13.15 ms | 16.84 ms | 0.0% | 1.000x | 1.002x [0.990, 1.008] | 1.281x | 1.281x [1.262, 1.286] |

The flagged rows (⚑) and the other phases where the two statistics differ by more than 2 points
(all listed in the evidence's `calc.txt`):

- **Single handshakes** (medians 0.38–1.23 ms for A, B and Rust, read once per process): A, B and Rust do not move together
  from round to round, so the median of the per-round ratios is not the ratio of the medians.
  EPYC X25519MLKEM768 (upload workload): B's rounds span 0.442–0.525 ms, A's 0.455–0.533 ms and
  Rust's 0.446–0.633 ms; Xeon X25519MLKEM768 (Rust / B 1.172x of medians, 1.194x paired): Rust
  1.180–1.262 ms against B 1.010–1.067 ms. The direction is the same in both statistics for every
  flagged single handshake, and both put B ahead of Rust.
- **`setup` phases** (not in the table): the QUIC `setup` ratios against Rust are 12x–985x, where a
  2-point gap is under 1% of the ratio; B's and A's `quic-hs` `setup` is 11–77 µs per round
  (medians 16–53 µs), read with a 1 µs clock (A / B 0.42x–0.57x: the CA parse that moved there).
- **`storage: fs_ops` and `sqlite` on the EPYC host**: fsync-bound (`fs_ops`: per-round values
  256.6–327.6 ms) and with per-round ratios between 0.902 and 1.125, so the two statistics part by
  2.1–2.4 points; neither moves outside the spread.
- Also over 2 points, and not in the table: the relay pipeline's `setup` and HTTP/1.1 upgrade on
  the EPYC host (0.04–1.56 ms), `netwatch` (0.09–1.43 ms; Rust's includes a tokio runtime start)
  and the whole storage process's wall time on the EPYC host (A / B 0.996x of medians, 1.018x
  paired: the `fs_ops` spread).
- The steady-state phases and the 200 handshakes agree within 0.8 points on both hosts.

Reading it:

- **The handshakes are where B gains, and they gain on both hosts by 4.1–6.2%:** 200 handshakes
  A → B −6.2% (X25519) / −4.8% (X25519MLKEM768) on the Xeon host and −5.4% / −4.1% on the EPYC
  host, paired per-round A / B ratios 1.033–1.098 (Xeon) and 1.034–1.066 (EPYC), so every one of
  the 36 paired rounds has B faster. Against Rust: Xeon X25519 0.98x → **1.04x** (paired 1.036x,
  min 1.000x), X25519MLKEM768 0.93x → 0.97x; EPYC 0.90x → 0.95x and 0.89x → 0.93x.
- **The steady-state phases did not move** (A / B 0.994–1.010 of medians, 0.995–1.010 paired, on
  both hosts). Per DATAGRAM echo the heap objects are the same (27.83) and the RC operations 1.4%
  fewer (292.67 → 288.65; 1.81 of the 4.02 in `QuicConnection::make_packet_raw`, the rest outside the listed functions); per MiB
  of the upload 4.50 heap objects (0.02%) and 58 RC operations (0.17%) fewer.
- **Per handshake (exact counts, `profile_attr.py` on the Xeon host; per handshake the EPYC host counts exactly the same):**

  | unit (Xeon host) | heap objects A → B | change | RC operations A → B | change | payload allocations A → B |
  | --- | ---: | ---: | ---: | ---: | ---: |
  | per DATAGRAM echo | 27.83 (1,594 B) → 27.83 (1,594 B) | 0.0% | 292.67 → 288.65 | −1.4% | 14.57 → 14.57 |
  | per handshake, X25519 | 2,592.00 (186,520 B) → 1,985.00 (145,888 B) | −23.4% | 7,630.01 → 6,297.01 | −17.5% | 204.00 → 192.00 |
  | per handshake, X25519MLKEM768 | 2,684.00 (189,552 B) → 2,077.00 (148,920 B) | −22.6% | 8,022.01 → 6,689.01 | −16.6% | 260.00 → 248.00 |
  | per MiB of the X25519 upload | 24,250.00 (1,415,876 B) → 24,245.50 (1,415,618 B) | 0.0% | 34,111.50 → 34,053.50 | −0.2% | 323.75 → 322.25 |
  | per KiB of the echo stream | 34.14 (2,737 B) → 34.30 (2,745 B) | +0.5% | 374.95 → 377.34 | +0.6% | 9.06 → 9.06 |

  By package (X25519, listed functions): `quic` 1,044.99 → 676.99 heap objects and 2,489.99 →
  1,693.98 RC operations (`hkdf_sha256_expand_accel` −144 / −240, `hkdf_expand` −66 / −110,
  `PacketKeys::wipe` −48 / −352, `hkdf_expand_label` and `hkdf_expand_label_bytes` −22 / −22 each,
  `derive_updated_1rtt_keys` −8 / −44; new: `hkdf_label_buffer` +58 heap objects,
  `hkdf_first_block` +36 / +36, `KeyDirection::install` +4 / +60, `LevelKeys::new` +36 RC,
  `KeyDirection::wipe` +28 RC); `asn1` 522 → 361 heap objects and 1,348 → 932.27 RC operations
  (the CA parse that is gone: `decode_header_at` −88 / −88, `DerReader::read_sequence` −16 / −80,
  `parse_x509_der_with_limits` −15 / −112, `parse_distinguished_name` −6 / −30); `tls13`
  553.91 → 523.99 and 1,316.99 → 1,188.96; `crypto_accel` 285 → 237 (`aes_backend_new` −24);
  the driver 80.89 → 80.97 heap objects and 593.76 → 604.97 RC operations. So of the 607 heap
  objects per handshake fewer, 161 are the driver's pre-parsed CA (`asn1`) and the rest the
  packages (`quic` 368, `tls13` 30, `crypto_accel` 48). `alloc:val_struct` falls from 301 to 207
  per handshake, `alloc:runtime_internal` from 1,569 to 1,141.
- **CPU (Xeon host, 3,000 handshakes):** X25519 2,429 → 2,242 samples (2,437.5 → 2,249.9 ms of wall
  time and 2,437.0 → 2,249.1 ms of CPU time under the profiler, profiler frames 228 → 146), Curve25519 37.3% → 40.6% of the rest, SHA-256 / HMAC /
  HKDF 17.8% → 15.1%, RC 10.7% → 9.5%, allocator 4.1% → 3.9%; X25519MLKEM768 3,164 → 2,937
  samples. The handshake CPU is now even more the C Curve25519 kernels (`x25519_fe64` 12.7% self,
  the largest function), against `aws-lc`'s assembly on the Rust side. On the EPYC host (887 → 844 samples) Curve25519 is 53.3% → 55.9%, RC 8.8% → 7.3% and the allocator 4.0% → 2.3%.
- Stripped executable +4,096 B (704 B of `text`); peak RSS within 0.13 MiB (Xeon) and 0.38 MiB
  (EPYC) of A's on every workload.

### The echo phase split: digest and stream

The worst steady-state phase on the EPYC host is the 256 KiB echo stream at 0.74x (11.37 against
8.43 ms in B; A 0.74x too). The phase clock starts at the last DATAGRAM echo, so it holds two
things on both sides: the client's digest of all 10,000 echoed payloads (each regenerated with
`pattern(k, 1000)` and fed to SHA-256: 10 MB) and the 256 KiB stream echo itself. Both drivers
now time the digest loop on its own as `digest_us` (the work is unchanged). Its bounds: the clock
is read right before and right after the 10,000-iteration loop of `pattern` + `update`, so
`digest_us` excludes the `finalize`, the hex encoding and the `datagrams ...` line; on the Rust
side it includes `Sha256::new()`, on the Pion side the hasher (`dgram_hash`) is built with the
client. The remainder `echo_us − digest_us` (per round) is therefore the 256 KiB stream echo plus
that `finalize` and formatting. Medians of the 9 benchmark rounds (the medians of the parts do not
add up exactly to the median of the whole):

EPYC host:

| part of `echo_us` | Pion (B) | Rust | Pion − Rust | Rust / Pion: of medians | paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: |
| 10 MB DATAGRAM digest (`pattern` + SHA-256, `digest_us`) | 9.45 ms | 7.11 ms | +2.34 ms | 0.753x | 0.753x [0.734, 0.755] |
| remainder: 256 KiB stream echo + digest `finalize` / formatting (`echo_us` − `digest_us`) | 1.90 ms | 1.32 ms | +0.58 ms | 0.696x | 0.702x [0.633, 0.722] |
| whole echo phase (`echo_us`) | 11.37 ms | 8.43 ms | +2.94 ms | 0.742x | 0.742x [0.716, 0.749] |

Xeon host:

| part of `echo_us` | Pion (B) | Rust | Pion − Rust | Rust / Pion: of medians | paired median [min, P95] |
| --- | ---: | ---: | ---: | ---: | ---: |
| 10 MB DATAGRAM digest (`pattern` + SHA-256, `digest_us`) | 41.38 ms | 61.54 ms | −20.16 ms | 1.487x | 1.488x [1.477, 1.499] |
| remainder: 256 KiB stream echo + digest `finalize` / formatting (`echo_us` − `digest_us`) | 5.12 ms | 5.25 ms | −0.13 ms | 1.025x | 1.024x [0.957, 1.065] |
| whole echo phase (`echo_us`) | 46.49 ms | 66.75 ms | −20.26 ms | 1.436x | 1.434x [1.427, 1.450] |

**Measured in the 9 benchmark rounds on the EPYC host: the `echo_us` medians differ by 2.94 ms
(11.37 against 8.43 ms), the `digest_us` medians by 2.34 ms (9.45 against 7.11 ms; 79.7% of the
`echo_us` difference), and the medians of the per-round remainder by 0.58 ms (1.90 against
1.32 ms, 0.70x).** To split the digest further, `digest/` in the evidence holds two small
diagnostic programs, separate from the benchmark, that run the driver's exact `pattern` and the
same SHA-256 implementation as each side (`crypto_accel`'s `Sha256Accel`; the `sha2` crate
0.10.9), three ways, 21 rounds per process, three processes alternating per side, on the same VMs
right after the benchmark (both print the benchmark's `datagrams ... sha256=2a74240c...` digest).
The full and SHA-256-only timings cover the whole job, hasher creation and `finalize` included
(unlike `digest_us`):

EPYC host (median of 63 rounds per side):

| part | Pion | Rust | Pion − Rust | Rust / Pion |
| --- | ---: | ---: | ---: | ---: |
| `pattern` + SHA-256 update, as the driver does it | 9.43 ms | 7.00 ms | +2.43 ms | 0.742x |
| 10,000 × `pattern(k, 1000)` alone | 4.48 ms | 2.03 ms | +2.45 ms | 0.454x |
| SHA-256 of the 10,000 prebuilt patterns alone | 5.12 ms | 5.03 ms | +0.09 ms | 0.982x |

Xeon host:

| part | Pion | Rust | Pion − Rust | Rust / Pion |
| --- | ---: | ---: | ---: | ---: |
| `pattern` + SHA-256 update, as the driver does it | 41.37 ms | 60.99 ms | −19.62 ms | 1.474x |
| 10,000 × `pattern(k, 1000)` alone | 6.85 ms | 4.03 ms | +2.82 ms | 0.588x |
| SHA-256 of the 10,000 prebuilt patterns alone | 34.52 ms | 57.01 ms | −22.49 ms | 1.652x |

- **In the diagnostic, the EPYC difference is in `pattern`, not in SHA-256.** With SHA-NI on
  both sides SHA-256 alone takes 5.12 against 5.03 ms for 10 MB (+0.09 ms, 0.98x), the 10,000
  patterns alone 4.48 ms in Pion against 2.03 ms in Rust (+2.45 ms), and the two together, as the
  driver runs them, 9.43 against 7.00 ms (+2.43 ms). These are separate processes and loops from
  the benchmark's, so they show where the benchmark's 2.34 ms `digest_us` difference comes from
  but do not divide it exactly. `pattern` is a byte-at-a-time loop (`out[i] = ((id * 131 + i * 7 + 13) & 255)`) over a
  fresh 1000-byte buffer. In B's executable it is scalar: the bounds check is hoisted out of the
  loop, which is unrolled four times with one multiply and one byte store per byte (`objdump` of
  `shell_e2e_fn_pattern`; Pion does not auto-vectorize, by design). The Rust one runs 2.2x
  (EPYC) and 1.7x (Xeon) faster; its machine code was not inspected here. It is also 17.4–20.9% of the EPYC
  DATAGRAM process's CPU (self, the largest Pion function there), where the driver regenerates
  each pattern to send it and again to check its echo.
- **On the Xeon host the same digest favours Pion by 20 ms** because there neither side has SHA
  extensions and `crypto_accel`'s AVX2 SHA-256 (`sha256_avx2`) beats the `sha2` crate's software
  path (34.52 against 57.01 ms); `pattern` costs Pion 2.82 ms more there too.
- **The remainder** (the 256 KiB stream echo plus the digest's `finalize` and formatting) is
  1.90 against 1.32 ms on the EPYC host and 5.12 against 5.25 ms (1.03x) on the Xeon host. The
  no-DATAGRAM variant below, whose echo phase has no digest, gives EPYC 1.99 against 1.53 ms. In
  a CPU profile of the Pion side only, of a 16 MiB echo without DATAGRAMs (`quic-dgram x25519 0 -1
  16777216`; there is no comparable breakdown of the Rust side), the driver's
  `ClientSide::pump` is 72.3–81.9% of the process, self (both hosts, A and B): it fills each 64 KiB
  chunk byte by byte with `echo_byte(i) = (i * 31 + i / 257) & 255` and, when the stream takes
  only part of it, builds the next chunk again from the first unsent byte. The Rust twin runs the
  same loop (`.collect()` of the same expression); how many bytes each side regenerates depends on
  how much each QUIC stack accepts per write, which these runs do not count.
- So most of the EPYC echo-phase difference is the digest, and the diagnostic puts the digest's
  difference in `pattern`, a driver loop both twins run the same way. How the 0.58 ms remainder
  splits between the QUIC stream and the driver's `echo_byte` generation is not measured on the
  Rust side. Those loops are not changed here (it would change what every earlier revision
  measured).

### The NAT rebinding no longer idles

`quic` 0.3.7 (A here) already keeps the congestion controller and the RTT estimate when only the
peer's port changes; this revision changes nothing there. The same variants as at the previous
revision, A, B and Rust interleaved, 1 warm-up + 6 runs each, medians (`quic-dgram x25519 <n>
<rebind_at> <echo>`, whole process; wall − CPU is the median wall time minus the median CPU time;
the voluntary context switches are each process's own `ru_nvcsw`; the DATAGRAM and echo phases are
the program's own timing):

Xeon host:

| variant | wall − CPU, A / B / Rust | voluntary context switches, A / B / Rust | DATAGRAM phase, A / B / Rust | echo phase, A / B / Rust |
| --- | ---: | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 0.25 / 0.26 / 0.30 ms | 1 / 1 / 1 | 128.31 / 128.60 / 119.97 ms | — |
| 10,000 echoes, no rebinding, no echo stream | 0.26 / 0.27 / 0.30 ms | 1 / 1 / 1 | 129.08 / 128.02 / 119.45 ms | — |
| handshake and close only | 0.18 / 0.14 / 0.17 ms | 1 / 1 / 1 | — | — |
| no DATAGRAM, 256 KiB echo stream | 0.15 / 0.12 / 0.18 ms | 1 / 1 / 1 | — | 4.81 / 4.79 / 4.57 ms |
| 10,000 echoes, rebinding at 5,000, 256 KiB echo stream (the benchmarked command) | 0.25 / 0.26 / 0.30 ms | 1 / 1 / 1 | 127.92 / 128.58 / 120.67 ms | 46.50 / 46.82 / 66.62 ms |
| 16 MiB upload (`quic-stream`) | 3.42 / 3.43 / 0.25 ms | 4 / 4 / 1 | — | — |

EPYC host:

| variant | wall − CPU, A / B / Rust | voluntary context switches, A / B / Rust | DATAGRAM phase, A / B / Rust | echo phase, A / B / Rust |
| --- | ---: | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 0.10 / 0.11 / 0.10 ms | 1 / 1 / 1 | 58.00 / 57.38 / 51.96 ms | — |
| 10,000 echoes, no rebinding, no echo stream | 0.11 / 0.11 / 0.11 ms | 1 / 1 / 1 | 57.86 / 57.45 / 51.91 ms | — |
| handshake and close only | 0.12 / 0.09 / 0.09 ms | 1 / 1 / 1 | — | — |
| no DATAGRAM, 256 KiB echo stream | 0.11 / 0.09 / 0.11 ms | 1 / 1 / 1 | — | 1.90 / 1.99 / 1.53 ms |
| 10,000 echoes, rebinding at 5,000, 256 KiB echo stream (the benchmarked command) | 0.10 / 0.09 / 0.11 ms | 1 / 1 / 1 | 57.93 / 57.39 / 52.13 ms | 11.43 / 11.51 / 8.47 ms |
| 16 MiB upload (`quic-stream`) | 2.21 / 2.21 / 15.35 ms | 3 / 3 / 15.5 | — | — |

With and without the rebinding the DATAGRAM phase is the same within 0.8 ms on both hosts (Xeon
A 128.31 / 129.08, B 128.60 / 128.02, Rust 119.97 / 119.45 ms; EPYC A 58.00 / 57.86, B 57.38 /
57.45, Rust 51.96 / 51.91 ms), and every DATAGRAM process waits 0.25–0.30 ms (Xeon) or 0.09–0.11 ms
(EPYC) in all, with one voluntary context switch. **The previous revision's Xeon anomaly (B 7.5%
slower than A without the rebinding, in a function the change did not touch) does not reappear**:
A and B are within 0.8% (Xeon) and 1.1% (EPYC) of each other in each DATAGRAM variant here, with `ClientSide::on_datagram` at
0x163670 (A) and 0x163810 (B). The 16 MiB upload keeps 3.4 ms (Xeon) and 2.2 ms (EPYC) of wall
time over CPU time in A and B; Rust's EPYC upload waited 15.35 ms (15.5 voluntary context switches)
in this diagnostic, against 0.61–0.67 ms in the benchmark medians (see the EPYC section).

### A second host: AMD EPYC with SHA-NI and VAES

The same script, the same builds and the same rounds on an idle AMD EPYC 9B45 cloud VM (a reused
instance, up 2 h 07 min when the measurement script started; 48 CPUs; SHA-NI, VAES, AVX-512, BMI2, ADX; same
Ubuntu image, libzstd and rustc). Idleness is checked only by the 1-minute load average before the
measured rounds (0.93; 1.56 after; its 5- and 15-minute averages were still 4.63 and 11.66) and
evened out by the alternating rounds. Its SHA-256 runs through `sha256_ni` in A and B
(and through SHA-NI in the Rust `sha2`), and its AES-GCM through the VAES kernels:

| workload | phase | Pion (B) | Rust | Pion vs Rust | A (`b603ac20`) |
| --- | --- | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | setup | 1.51 ms | 23.09 ms | 15.30x | 1.60 ms |
|  | handshake | 0.38 ms | 0.49 ms | 1.27x | 0.38 ms |
|  | 16 MiB upload | 30.45 ms | 28.90 ms | **0.95x** | 30.28 ms (0.95x) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | setup | 1.52 ms | 23.11 ms | 15.23x | 1.61 ms |
|  | handshake | 0.46 ms | 0.56 ms | 1.23x | 0.50 ms |
|  | 16 MiB upload | 30.32 ms | 28.75 ms | **0.95x** | 30.34 ms (0.95x) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | setup | 0.10 ms | 22.19 ms | — | 0.09 ms |
|  | handshake | 0.39 ms | 0.46 ms | 1.18x | 0.45 ms |
|  | 10,000 DATAGRAM echoes | 57.45 ms | 51.54 ms | **0.90x** | 58.01 ms (0.89x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 11.37 ms | 8.43 ms | **0.74x** | 11.40 ms (0.74x) |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 22.19 ms | — | 0.02 ms |
|  | 200 handshakes | 44.40 ms | 42.21 ms | **0.95x** | 46.92 ms (0.90x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 22.20 ms | — | 0.02 ms |
|  | 200 handshakes | 57.83 ms | 53.54 ms | **0.93x** | 60.29 ms (0.89x) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | setup | 1.56 ms | 0.82 ms | 0.53x | 1.53 ms |
|  | handshake | 0.04 ms | 0.04 ms | 1.05x | 0.04 ms |
|  | 2,048 relay messages (32 MiB) | 58.42 ms | 56.21 ms | **0.96x** | 58.10 ms (0.97x) |
| storage + media (netwatch, fs_ops, sqlite, opus) | netwatch | 0.09 ms | 0.72 ms | 7.80x | 0.10 ms |
|  | fs_ops | 290.10 ms | 290.44 ms | 1.00x | 288.67 ms |
|  | sqlite | 19.28 ms | 19.88 ms | 1.03x | 19.37 ms |
|  | opus (404 packets, + the PCM digest) | 13.15 ms | 16.84 ms | 1.28x | 13.15 ms |

North-Star steady state on this host: B 0.74x–0.96x (A 0.74x–0.97x); the worst phase is the echo
stream (0.74x in A and B; [split above](#the-echo-phase-split-digest-and-stream): the `digest_us`
medians differ by 2.34 ms of the 2.94 ms, and a separate diagnostic puts the digest's difference
in its `pattern` loop), then the DATAGRAM echoes (0.90x). Pion's
peak RSS is lower on all seven workloads (4.5–10.0 against 7.1–12.4 MiB). The CPU profile of B
attributes the X25519 handshakes to Curve25519 55.9% (A 53.3%; `x25519_fe64` 21.3% self), the
kernel / libc / `udp` bridge 10.1%, SHA-256 / HMAC / HKDF 8.9% and RC 7.3% (A 8.8%), the
allocator 2.3% (A 4.0%); the DATAGRAM process to the kernel / libc / `udp` bridge 35.1%, the
driver 25.6% (`pattern` 17.4% self, `ClientSide::on_datagram` 6.6%), `quic` 9.9%, AES-GCM 9.4%,
SHA-256 7.8% and RC 6.5%. The allocation and RC counts per handshake are the same as on the Xeon
host (2,592 → 1,985 heap objects, 7,630 → 6,297 RC operations with X25519); per echo 27.83 heap
objects and 292.69 → 288.64 RC operations.

**The Rust uploads on this host are bimodal:** each round's `upload` phase is either 28.1–29.0 ms
or 59.2–59.5 ms, and 4 (X25519) and 2 (X25519MLKEM768) of the 9 rounds took the slow mode (whole
process about 31 ms longer, as CPU-idle wall time: median wall minus median CPU time 15.35 ms and
a median of 15.5 voluntary context switches in the 6 diagnostic runs of the NAT section, against
0.61–0.67 ms in the benchmark medians). The medians (28.90 and 28.75 ms) are the fast mode, so the 0.95x of the
EPYC uploads compares Pion with Rust's fast rounds (paired P95 1.955x–1.982x shows the slow ones).
No Pion round of either upload took longer than 31 ms.

- **Next highest-leverage items** (B; Xeon: DATAGRAM 0.94x, X25519MLKEM768 handshakes 0.97x;
  EPYC: echo stream 0.74x, DATAGRAM 0.90x, upload 0.95x, handshakes 0.95x / 0.93x):
  1. byte-at-a-time generation loops in the driver (`pattern` 17.4% of the EPYC and 10.4% of the
     Xeon DATAGRAM CPU, self; `ClientSide::pump` 72.3–81.9% of a 16 MiB echo, Pion side only):
     in the separate diagnostic `pattern` alone takes 2.45 ms more in Pion on the EPYC host. Work
     both twins do, compiled scalar on the Pion side;
  2. the DATAGRAM transmit / receive path: the kernel / libc / `udp` bridge is 33.6% (Xeon) and
     35.1% (EPYC) of the DATAGRAM process CPU, one `sendmsg` per datagram on both sides;
  3. Curve25519 for the handshakes: 40.6% (Xeon) and 55.9% (EPYC) of the X25519 `quic-hs` CPU,
     on radix 2^64 C against `aws-lc`'s assembly; after this revision RC + allocator are 13.4%
     (Xeon) and 9.6% (EPYC) of it, and per handshake the largest remaining sites are `asn1`
     (361 heap objects, 932 RC operations: the server certificate's parse), `quic` (677 / 1,694)
     and `tls13` (524 / 1,189).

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

- **Binary size:** Pion's stripped executable is 2,146,952 B (2.05 MiB) against 7,488,224 B
  (7.14 MiB), 71.3% smaller, and it also carries the `protocols` capabilities the Rust twin does
  not have.
- **Peak RSS:** 4.9–10.3 MiB for Pion against 7.0–12.1 MiB for Rust on the Xeon host (EPYC:
  4.5–10.0 against 7.1–12.4 MiB); Pion is lower on all seven workloads on both hosts.
- **Process start-up:** Pion needs 0.05–4.42 ms before the first handshake byte, Rust
  51.2–53.5 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state (Xeon without SHA extensions):** Pion is ahead on the phases that hash bulk data
  (upload 1.38x–1.39x, relay 1.39x, echo stream with the DATAGRAM digest 1.44x); Rust is ahead on
  the QUIC DATAGRAM path (0.94x). On the EPYC host with SHA-NI on both sides: 0.74x–0.96x (worst
  the echo stream, where the `digest_us` medians account for 2.34 of the 2.94 ms and a separate
  diagnostic puts the digest's difference in `pattern`; DATAGRAM echoes 0.90x).
- **Handshakes:** one handshake in a fresh process is at 1.25x–1.29x (X25519) and 1.17x
  (X25519MLKEM768) on the Xeon host, 1.18x–1.27x and 1.23x on the EPYC host; repeated in one
  process, **1.04x** and 0.97x (EPYC: 0.95x and 0.93x).
- **This revision (A → B):** `quic` 0.3.8, `tls13` 0.6.6 and the driver's pre-parsed trust
  anchor take 607 heap objects (−23.4%) and 1,333 RC operations (−17.5%) out of every X25519
  handshake (161 of the heap objects are the CA parse) and make the 200 handshakes 6.2% / 4.8%
  (Xeon; X25519 / X25519MLKEM768) and 5.4% / 4.1% (EPYC) faster, every one of the 36 paired
  rounds with B ahead; 200 X25519 handshakes pass Rust on the Xeon host (0.98x → 1.04x). The
  steady-state phases stay within 1% of A on both hosts, and the stripped executable grows by
  4,096 B.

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
