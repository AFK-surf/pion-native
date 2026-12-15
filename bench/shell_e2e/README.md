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
`iroh_endpoint` 0.3.2 is tagged at a later commit, `quic` 0.3.7 and `crypto_accel` 0.1.12 at two
later ones still, and they take those six packages from these pins (none of the six changed between
the four commits); `quic` 0.3.7 takes `crypto_accel` from its pin (its own commit has 0.1.11; the
0.1.12 tag is the next commit, which changes only `crypto_accel`).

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
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.93x–0.97x and 1.15x–1.22x
now on the Xeon host (tables below).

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
**no SHA extensions and no VAES**), kernel 6.6, Ubuntu 24.04 (system libzstd 1.5.5), otherwise
idle (1-minute load average 0.93 before the measured rounds and 1.43 after; `bench_compare.py
--max-load 1.0`, as `run_bench.sh` with `MAX_LOAD=1.0` passes it, refuses to start at or above
1.0). `pionc` at `AFK-surf/pion@d989effa` (`--release`), `quic` 0.3.7, `crypto_accel` 0.1.12,
`iroh_endpoint` 0.3.2 and `udp` 0.1.1, the Rust twin with rustc 1.100.1 `--release` and fat LTO.
Both sides use the same system SQLite; Pion uses the system libzstd and decodes Opus with the
system C `libopus`, Rust uses its bundled libzstd 1.6.0 and `opus-rs`. 1 warm-up + 9 alternating
rounds; medians across rounds; every run's stdout is byte-identical across the implementations
(SHA-256 checked on every run). Ratios are Rust time (or size) divided by Pion's: above 1.00x
means Pion is faster or smaller, below 1.00x that Rust is.

The same run measured two more Pion builds of the same program as further implementations in the
same alternating rounds (each compiler bootstrapped from its own seed on that VM), which split the
change into its package and driver part and its compiler part:

- **A**: the previous state, `AFK-surf/pion@c4545f3d` + `quic` 0.3.6 + `crypto_accel` 0.1.11 with
  the previous benchmark driver;
- **B**: `c4545f3d` + `quic` 0.3.7 + `crypto_accel` 0.1.12 with this revision's driver (the
  package and driver change alone);
- **C**: `d989effa` + `quic` 0.3.7 + `crypto_accel` 0.1.12 (this revision, the "Pion" columns
  below).

The driver change takes allocations out of the per-datagram send and receive paths (see
[A → B → C](#c4545f3d--d989effa-quic-037-crypto_accel-0112-four-way-abc)). Their medians are
quoted in the tables as A and B. The same script on a second VM type with SHA extensions and VAES
is in [A second host](#a-second-host-amd-epyc-with-sha-ni-and-vaes). Different VMs of one type put
the same Pion phase a few percent apart (A here is the previous revision's C: 156.50 ms against
161.52 ms for the 10,000 DATAGRAM echoes, 105.79 ms against 105.79 ms for the X25519 upload), so
compare the columns of one run, not figures across revisions.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 114.6 ms | 201.4 ms | 1.76x | 109.6 ms | 200.2 ms | 1.83x | 10.3 MiB | 12.1 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 115.1 ms | 202.6 ms | 1.76x | 110.0 ms | 201.4 ms | 1.83x | 10.3 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 181.7 ms | 241.3 ms | 1.33x | 180.5 ms | 240.2 ms | 1.33x | 5.8 MiB | 7.5 MiB |
| QUIC 200 full handshakes, X25519 | 145.1 ms | 189.2 ms | 1.30x | 144.0 ms | 188.1 ms | 1.31x | 4.9 MiB | 6.9 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 190.4 ms | 225.9 ms | 1.19x | 189.3 ms | 224.8 ms | 1.19x | 4.9 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 219.9 ms | 296.7 ms | 1.35x | 218.7 ms | 295.4 ms | 1.35x | 10.3 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 436.2 ms | 456.7 ms | 1.05x | 89.2 ms | 121.4 ms | 1.36x | 7.3 MiB | 8.2 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,152 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on all seven workloads (by 0.08 MiB on the
relay pipeline). A's whole-process wall times were 115.2, 116.5, 208.4, 154.0, 202.7, 219.7 and
414.7 ms (same order), B's 115.6, 115.6, 197.6, 145.4, 191.2, 218.2 and 427.2 ms; A's and B's
peak RSS were within 0.13 MiB of C's.

The Pion process of the DATAGRAM workload no longer waits after the NAT rebinding: its wall time
exceeds its CPU time by 1.1 ms in B and C, as in Rust (1.1 ms), against 23.5 ms in A; see
[The NAT rebinding no longer idles](#the-nat-rebinding-no-longer-idles). The uploads still use
5.0–5.1 ms less CPU than wall time in C (A: 4.4–5.0 ms; B: 4.7 ms; Rust: 1.1–1.2 ms).

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion C (`d989effa`, `quic` 0.3.7, `crypto_accel` 0.1.12) | 2,567,256 B (2.45 MiB) | **2,142,856 B (2.04 MiB)** |
| Pion B (`c4545f3d`, same packages and driver) | 2,567,216 B (2.45 MiB) | 2,142,856 B (2.04 MiB) |
| Pion A (`c4545f3d`, previous packages and driver) | 2,524,960 B (2.41 MiB) | 2,101,896 B (2.00 MiB) |
| Rust `--release`, fat LTO | 8,111,128 B (7.74 MiB) | 7,488,032 B (7.14 MiB) |

The new packages and driver add 40,960 B after `strip` (A → B; 41,504 B of `text`); the
compiler leaves the stripped file the same size (B → C; 73 B less `text`; GNU ld 2.42).

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.3–53.8 ms on this host (the rest is the sockets, the TLS configurations, the server
endpoint and the corpus). The Pion side has no such cost **because this benchmark gives it a
deterministic counter as its entropy source** (so runs are reproducible), not because it seeds a
CSPRNG faster: its whole `setup` is 0.03–4.41 ms. That one-time 51 ms is also why 200 X25519
handshakes come out at 1.30x for the whole process while the handshakes themselves run at 0.97x.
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

| workload | phase | Pion (C) | Rust | Pion vs Rust | A (`c4545f3d`, old packages and driver) | B (`c4545f3d`, new packages and driver) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | setup | 4.41 ms | 53.39 ms | 12.12x | 4.64 ms | 4.59 ms |
|  | handshake | 0.87 ms | 1.06 ms | 1.22x | 0.90 ms | 0.85 ms |
|  | 16 MiB upload | 105.58 ms | 143.92 ms | **1.36x** | 105.79 ms (1.36x) | 106.58 ms (1.35x) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | setup | 4.40 ms | 53.76 ms | 12.21x | 4.67 ms | 4.55 ms |
|  | handshake | 1.13 ms | 1.30 ms | 1.15x | 1.20 ms | 1.13 ms |
|  | 16 MiB upload | 105.66 ms | 143.80 ms | **1.36x** | 106.71 ms (1.35x) | 106.03 ms (1.36x) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | setup | 0.22 ms | 51.41 ms | — | 0.21 ms | 0.20 ms |
|  | handshake | 0.87 ms | 1.05 ms | 1.21x | 0.89 ms | 0.85 ms |
|  | 10,000 DATAGRAM echoes | 129.96 ms | 119.00 ms | **0.92x** | 156.50 ms (0.76x) | 145.48 ms (0.82x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 46.91 ms | 66.47 ms | **1.42x** | 46.97 ms (1.42x) | 47.09 ms (1.41x) |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 51.27 ms | — | 0.03 ms | 0.03 ms |
|  | 200 handshakes | 125.21 ms | 121.47 ms | **0.97x** | 134.06 ms (0.91x) | 125.60 ms (0.97x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 51.64 ms | — | 0.03 ms | 0.03 ms |
|  | 200 handshakes | 169.18 ms | 156.84 ms | **0.93x** | 180.85 ms (0.87x) | 169.82 ms (0.92x) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | setup | 4.35 ms | 2.21 ms | 0.51x | 4.57 ms | 4.47 ms |
|  | handshake | 0.08 ms | 0.08 ms | 1.08x | 0.08 ms | 0.08 ms |
|  | 2,048 relay messages (32 MiB) | 211.72 ms | 291.25 ms | **1.38x** | 211.45 ms (1.38x) | 209.75 ms (1.39x) |
| storage + media (netwatch, fs_ops, sqlite, opus) | netwatch | 0.15 ms | 1.47 ms | 9.81x | 0.15 ms | 0.16 ms |
|  | fs_ops | 359.51 ms | 361.88 ms | 1.01x | 347.50 ms | 359.06 ms |
|  | sqlite | 29.93 ms | 30.56 ms | 1.02x | 28.56 ms | 29.36 ms |
|  | opus (404 packets, + the PCM digest) | 35.48 ms | 58.43 ms | 1.65x | 35.47 ms | 35.49 ms |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.92x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.92x–1.42x (A: 0.76x–1.42x; B: 0.82x–1.41x).
The `quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes
do. `bench_compare.py` prints one such line for every implementation other than the baseline.

With the same end point on both sides, one handshake in a fresh process takes 0.87 ms (Pion)
against 1.05–1.06 ms (Rust) with X25519 and 1.13 ms against 1.30 ms with X25519MLKEM768 (A:
0.89–0.90 ms and 1.20 ms). In `quic-hs`, with warm caches and the TLS configurations built once,
it takes 0.63 ms against 0.61 ms (X25519) and 0.85 ms against 0.78 ms (X25519MLKEM768): Rust
still gains more from the warm process than Pion does, and the 200 handshakes stay below 1.00x
(0.97x and 0.93x).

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

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 89.2 ms (Pion) and
  121.4 ms (Rust) of CPU against 436.2 ms and 456.7 ms of wall time, and both sides make the same
  system calls. Read 1.01x as disk latency, not code speed; the same disk wait moves A, B and C
  by up to 3.5% between columns on this host (A → C; on the second host at most 1.3%).
- `netwatch` 9.81x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.65x compares two different decoders: the system C `libopus` on the Pion side against
  the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on stderr
  and not compared). It measures the libraries, not the languages; the step also hashes the PCM,
  which is why `crypto_accel` 0.1.10 made it 17% faster on this host.
- `sqlite` 1.02x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

## Where the Pion time goes (function-level attribution)

The tables of this section were measured three pins ago (`2055c1b7` → `ffc7c258`, with `quic`
0.3.3, `udp` 0.1.0 and `crypto_accel` 0.1.7); the same counts for A, B and C of this revision are
in [A → B → C](#c4545f3d--d989effa-quic-037-crypto_accel-0112-four-way-abc). Later revisions took
them from 57.78 to 47.95 (`c8656519`, `udp` 0.1.1, `quic` 0.3.4), 41.11 (`254cd5c2`, `quic`
0.3.5), 38.98 (`c4545f3d`, `quic` 0.3.6: this revision's A, which reproduces that count) and
27.83 heap objects per echo (this revision), and from 454.2 to 412.3, 305.9, 308.0 and 292.7 RC
operations.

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

### `c4545f3d` → `d989effa`, `quic` 0.3.7, `crypto_accel` 0.1.12: four-way A/B/C

A = `c4545f3d` + `quic` 0.3.6 + `crypto_accel` 0.1.11 with the previous driver (the previous
revision's C); B = `c4545f3d` + `quic` 0.3.7 + `crypto_accel` 0.1.12 with this revision's driver;
C = `d989effa` with B's packages and driver. Times are the medians of the head-to-head tables
above (one `bench_compare.py` run, A, B, C and Rust alternating in the same rounds on one VM).
Allocation and RC counts are exact per run (`profile_attr.py`, the commands at the top of the
attribution section) and quoted from the Xeon host: the per-handshake counts are the same on the
EPYC host, the per-echo and per-MiB counts differ slightly between the hosts (C per echo there:
27.83 heap objects and 292.70 RC operations, as here; per MiB of the upload 24,268.00 heap
objects, 327.75 payload allocations and 34,343.50 RC operations against 24,250.00, 323.75 and
34,111.50 here). CPU shares are from the Xeon host unless a host is named.

The package change: `quic` 0.3.7 keeps the congestion controller and the RTT estimate when only
the peer's port changes (RFC 9000 §9.4 allows it for a NAT rebinding; 0.3.6 reset both, see
[the next section](#the-nat-rebinding-no-longer-idles)); `crypto_accel` 0.1.12
computes Ed25519 (signing, verification and the fixed-base multiplication) on radix 2^64 with
BMI2 + ADX, chosen at run time by CPUID (both hosts have them), as 0.1.11 did for X25519. The
driver change (`quic_e2e.pion`), with the same work on the wire and the same checks:

- `send_datagram` sends an unmarked (`NotEct`) datagram with `UdpSocket::send_to_status`, which
  allocates nothing and makes the same `sendmsg` as a `Transmit` without ECN, source address,
  segment size or DSCP (still one datagram per call, as the Rust twin; no `send_batch` or GSO);
  an ECN-marked datagram still builds a `Transmit`;
- the server caches the last peer address and the `PathAddr` built from it, and the last transmit
  remote and the `SocketAddr` decoded from it (rebuilt only when the peer changes, which here
  is the one migration), where it encoded and decoded both for every datagram;
- `drain` passes on the `SocketAddr` `RecvBuffers::meta` already decoded instead of encoding it
  for every datagram (the client ignores it; the server encodes it only when it changes), and
  still empties the socket before any datagram is processed, so nothing is lost at the
  rebinding; the client builds its fixed `PathAddr` once instead of once per turn.

`d989effa` is 12 commits after `c4545f3d`. The ones that change generated code: match bindings
and certified borrows held beside `mut` arguments (`23c73378`), `#feff` aggregate noescape masks
closed over same-package calls (`e95cbef6`) and given to `.pionstub` dependencies (`71195f4a`),
POD `val struct` fields stored inline in concrete enum payloads (`4f856355`) and a runtime panic
hook (`03517447`); `d989effa` itself adds `[link.dep.<pkg>]` C flags to the manifest.

| phase (medians) | A | B | C | Rust | C vs Rust | A → B (packages + driver) | B → C (compiler) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 16 MiB upload, X25519 | 105.79 ms | 106.58 ms | 105.58 ms | 143.92 ms | 1.36x | +0.7% | −0.9% |
| 16 MiB upload, X25519MLKEM768 | 106.71 ms | 106.03 ms | 105.66 ms | 143.80 ms | 1.36x | −0.6% | −0.3% |
| 10,000 DATAGRAM echoes | 156.50 ms | 145.48 ms | 129.96 ms | 119.00 ms | 0.92x | −7.0% | −10.7% |
| 256 KiB echo stream (+ the 10 MB digest) | 46.97 ms | 47.09 ms | 46.91 ms | 66.47 ms | 1.42x | +0.3% | −0.4% |
| 200 handshakes, X25519 | 134.06 ms | 125.60 ms | 125.21 ms | 121.47 ms | 0.97x | −6.3% | −0.3% |
| 200 handshakes, X25519MLKEM768 | 180.85 ms | 169.82 ms | 169.18 ms | 156.84 ms | 0.93x | −6.1% | −0.4% |
| 2,048 relay messages (32 MiB) | 211.45 ms | 209.75 ms | 211.72 ms | 291.25 ms | 1.38x | −0.8% | +0.9% |
| storage: fs_ops | 347.50 ms | 359.06 ms | 359.51 ms | 361.88 ms | 1.01x | +3.3% | +0.1% |
| storage: sqlite | 28.56 ms | 29.36 ms | 29.93 ms | 30.56 ms | 1.02x | +2.8% | +2.0% |
| storage: opus (404 packets, + the PCM digest) | 35.47 ms | 35.49 ms | 35.48 ms | 58.43 ms | 1.65x | +0.1% | 0.0% |
| stripped executable | 2,101,896 B | 2,142,856 B | 2,142,856 B | 7,488,032 B | 3.49x | +40,960 B | 0 B |

Whole-process wall times of the 9 rounds: DATAGRAM workload A 206.6 ms at best (median 208.4),
B 196.3 (197.6), C 180.3 (181.7); X25519 handshakes A 152.9 (154.0), B 144.4 (145.4), C 144.0
(145.1).

Cold build of `pion/` (`pionc build --release` with an empty `PION_CACHE_DIR` and the git
dependencies already in `PION_GIT_CACHE_DIR`; the two compilers alternating, 3 builds each):

| host | `c4545f3d` | `d989effa` | change (medians) | no-op rebuild (same CAS) |
| --- | ---: | ---: | ---: | ---: |
| Xeon @ 2.20 GHz, 12 CPUs | 4,215 / 4,432 / 4,593 ms | 4,310 / 4,360 / 4,492 ms | −1.6%, within the spread of either | 148–151 → 152–156 ms |
| AMD EPYC 9B45, 48 CPUs | 1,341 / 1,347 / 1,354 ms | 1,345 / 1,347 / 1,354 ms | 0.0% | 41 → 40–41 ms |

Both compilers build this revision's `pion/` (B's and C's packages and driver).

Per DATAGRAM echo (`quic-dgram x25519 10000 5000 0` minus `... 0 -1 0`, per echo):

| measure | A | B | C |
| --- | ---: | ---: | ---: |
| managed heap objects | 38.98 (2,233 B) | **29.83 (1,754 B)** | **27.83 (1,594 B)** |
| … `alloc:runtime_internal` / `alloc:struct` / `alloc:enum` | 20.42 / 10.26 / 8.07 | 14.33 / 8.22 / 7.07 | 14.33 / **6.22** / 7.07 |
| … `alloc:val_struct` | 0.14 | 0.14 | 0.14 |
| payload (backing) allocations | 14.57 | 14.57 | 14.57 |
| RC operations | 308.0 | 302.7 | **292.7** |
| driver (`shell_e2e`): heap objects / RC | 13.12 / 37.27 | 7.11 / 23.18 | **5.11 / 13.18** |
| `udp`: heap objects | 3.14 | 0.14 | 0.14 |
| driver `drain`: heap objects / RC | 4.08 / 12.00 | 2.07 / 8.00 | 2.07 / 8.00 |
| driver `ServerSide::turn`: heap objects / RC | 3.00 / 10.08 | — | — |
| driver `send_datagram`: heap objects / RC | 2.00 / 10.00 | 2.00 / 10.00 | — |

(— : not among the functions the profiler lists, which hold every heap object counted here.)

Per handshake (`quic-hs <group> 200` minus `... 0`, per handshake):

| measure | A | B | C |
| --- | ---: | ---: | ---: |
| X25519: heap objects | 2,643 (189,496 B) | 2,600 (187,144 B) | **2,592 (186,520 B)** |
| X25519: `alloc:struct` / `alloc:val_struct` / `alloc:tuple` | 513 / 301 / 32 | 500 / 301 / 32 | 492 / 301 / 32 |
| X25519: RC operations | 7,695 | 7,662 | **7,630** |
| X25519MLKEM768: heap objects | 2,746 (193,160 B) | 2,692 (190,176 B) | **2,684 (189,552 B)** |
| X25519MLKEM768: `alloc:struct` / `alloc:val_struct` / `alloc:tuple` | 532 / 301 / 36 | 515 / 301 / 36 | 507 / 301 / 36 |
| X25519MLKEM768: RC operations | 8,102 | 8,054 | **8,022** |

Per MiB of the X25519 upload (`quic-stream x25519 4194304` minus `... 0`, per MiB): heap objects
24,621.50 (A) → 24,308.75 (B) → 24,250.00 (C), of them `alloc:struct` 491.50 → 427.25 → 368.50;
payload allocations 324.75 → 323.75 → 323.75, RC operations 34,708.50 → 34,405.25 → 34,111.50.

| CPU class (Xeon host, Pion process) | A | B | C |
| --- | ---: | ---: | ---: |
| `quic-dgram`, 100,000 echoes: whole run (profiler included) | 2,032 ms | 2,089 ms | 1,942 ms |
| … kernel / libc / `udp` bridge | 30.2% | 29.6% | 32.9% |
| … benchmark driver Pion code (`pattern`, `ClientSide::on_datagram`, socket loops) | 16.6% | 21.5% | 17.3% |
| … of which `ClientSide::on_datagram` / `pattern` (self) | 4.8% / 10.4% | **10.3%** / 9.8% | 6.0% / 9.8% |
| … SHA-256 / HMAC / HKDF (C, `sha256_avx2`) | 18.5% | 17.8% | 18.9% |
| … AES-128-GCM + header protection (C) | 10.3% | 9.5% | 9.7% |
| … RC runtime + allocator | 11.6% | 10.0% | 10.1% |
| … `quic` Pion code | 9.1% | 8.4% | 7.9% |
| `quic-hs x25519`, 3,000 handshakes: whole run | 2,574 ms | 2,449 ms | 2,437 ms |
| … Curve25519: X25519 + Ed25519 (C) | 39.6% | 37.0% | 36.6% |
| … of which X25519 itself (`x25519_fe64`, self) | 10.4% | 12.2% | 11.6% |
| … SHA-256 / HMAC / HKDF (C) | 16.2% | 16.4% | 18.8% |
| … RC runtime + allocator | 14.4% | 15.2% | 14.8% |
| `quic-stream x25519`, 16 MiB: SHA-256 / kernel + `udp` bridge | 46.3% / 47.2% | 59.5% / 34.2% | 57.7% / 36.9% |

The CPU runs: 2,002 / 2,081 / 1,936 DATAGRAM samples (169 / 155 / 147 profiler samples left out,
none outside the listed functions) and 2,565 / 2,441 / 2,428 handshake samples (186 / 186 / 209
left out; 41 / 35 / 39 outside). The 16 MiB upload profile has only 112–113 samples, so its shares
are coarse. Wall times taken under the profiler include its overhead and are not performance
figures.

Reading it:

- **The packages and the driver (A → B) remove the idle time after the NAT rebinding and make the
  handshakes 6.1–6.3% faster (EPYC 9.2–11.2%).** With `quic` 0.3.7 the DATAGRAM process uses as
  much CPU as wall time (next section); the 10,000 echoes go from 156.50 to 145.48 ms here (−7.0%)
  and from 82.48 to 58.28 ms on the EPYC host (−29.3%). `crypto_accel` 0.1.12's radix-2^64
  Ed25519 takes the Curve25519 share of the `quic-hs` CPU from 39.6% to 37.0% (EPYC: 55.2% to
  53.1%); the Ed25519 group functions are now its `ge64_*` versions (C: `ge64_p2_dbl` 4.0%,
  `ge64_madd` 3.3%, `ge64_p1p1_to_p3` 3.2%, `ge64_p1p1_to_p2` 2.8% self, against `ge_p2_dbl`
  5.3%, `ge_p1p1_to_p3` 4.1%, `ge_madd` 3.8%, `ge_p1p1_to_p2` 3.7% in A). The driver takes 9.14
  heap objects and 5.3 RC operations per echo out (38.98 → 29.83, 308.0 → 302.7): the server's
  per-datagram `PathAddr` and address decoding (`ServerSide::turn`, 3.00) and the per-datagram
  address encoding in `drain` (4.08 → 2.07) are gone, and so are 3.00 of `udp`'s heap objects
  (the unmarked datagrams no longer go through `send`). Per handshake 43 heap objects (X25519,
  2,643 → 2,600) and 33 RC operations fewer; per MiB of the upload 312.75 heap objects fewer.
- **On the Xeon host, B's echoes are slower than A's without the rebinding** (133.79 → 143.87 ms,
  +7.5%, in the variants below; on the EPYC host 58.92 → 58.39 ms, −0.9%). The CPU profile puts
  it in `ClientSide::on_datagram` (4.8% → 10.3% self), a function this revision does not change:
  its instructions in B and C are the same (`objdump -d`, addresses aside), and A's differ only
  in the field offsets of `ClientSide` (one field more). In C it is at 6.0% and the echoes take
  129.35 ms. These runs do not isolate the cause (code placement is the likely one: the three
  copies of the function start at different offsets), so B → C on this phase on this host
  (−10.7%) mixes the compiler's change with it.
- **The compiler (B → C) takes another 2.00 heap objects and 10.0 RC operations per echo out**
  (29.83 → 27.83, 302.7 → 292.7): the `Transmit` that `send_datagram` builds for ECN-marked
  datagrams is no longer allocated (`alloc:struct` 8.22 → 6.22; `send_datagram` leaves the list),
  and 8 heap objects and 32 RC operations per handshake, 58.75 heap objects and 293.75 RC
  operations per MiB of the upload. All of it is `alloc:struct`. Neither `alloc:flat_unbox` nor
  `alloc:val_struct` falls: `alloc:flat_unbox` is 1 allocation in a whole 10,000-echo run (0.0001
  per echo) with every build on both hosts and 0 per handshake and per MiB, and `alloc:val_struct`
  is 0.1434 per echo in B and C on both hosts and 301 per handshake in A, B and C. In time: the 200 handshakes −0.3% / −0.4% on this host and
  −4.4% / −3.5% on the EPYC host; the other steady-state phases within +0.9% / −0.9% on this host
  and +0.8% / −0.6% on the EPYC host. The stripped executable is the same size and the cold build
  takes the same time, so `d989effa` replaces `c4545f3d` as `PION_REV` of this repository's CI.

### The NAT rebinding no longer idles

In the previous revision every Pion process of the DATAGRAM workload used about 23 ms less CPU
than its wall time: `quic` 0.3.6's `QuicConnection::migrate_to` reset the congestion controller
and the RTT estimate on a port-only NAT rebinding, so the connection restarted from its initial
window and waited. `quic` 0.3.7 keeps both when only the peer's port changes. Variants of the
same command on the benchmark VMs, A, B, C and Rust interleaved, 1 warm-up + 6 runs each, medians
(`quic-dgram x25519 <n> <rebind_at> <echo>`, whole process; wall − CPU is the median wall time
minus the median CPU time; the voluntary context switches are each process's own `ru_nvcsw`; the
DATAGRAM phase is the program's own timing):

Xeon host:

| variant | wall − CPU, A / B / C / Rust | voluntary context switches, A / B / C / Rust | DATAGRAM phase, A / B / C / Rust |
| --- | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 22.55 / 0.24 / 0.26 / 0.27 ms | 22 / 1 / 1 / 1 | 157.41 / 144.27 / 129.11 / 119.37 ms |
| 10,000 echoes, no rebinding, no echo stream | 0.27 / 0.31 / 0.26 / 0.24 ms | 1 / 1 / 1 / 1 | 133.79 / 143.87 / 129.35 / 119.14 ms |
| handshake and close only | 0.20 / 0.13 / 0.12 / 0.15 ms | 1 / 1 / 1 / 1 | — |
| no DATAGRAM, 256 KiB echo stream | 0.20 / 0.17 / 0.15 / 0.19 ms | 1 / 1 / 1 / 1 | — |
| 10,000 echoes, rebinding at 5,000, 256 KiB echo stream (the benchmarked command) | 22.55 / 0.28 / 0.25 / 0.31 ms | 22 / 1 / 1 / 1 | 156.53 / 144.91 / 129.40 / 120.30 ms |
| 16 MiB upload (`quic-stream`) | 3.59 / 3.54 / 4.35 / 0.32 ms | 4 / 4 / 5 / 1 | — |

EPYC host:

| variant | wall − CPU, A / B / C / Rust | voluntary context switches, A / B / C / Rust | DATAGRAM phase, A / B / C / Rust |
| --- | ---: | ---: | ---: |
| 10,000 echoes, rebinding at 5,000, no echo stream | 23.25 / 0.10 / 0.09 / 0.09 ms | 23 / 1 / 1 / 1 | 82.48 / 58.17 / 58.08 / 51.95 ms |
| 10,000 echoes, no rebinding, no echo stream | 0.08 / 0.10 / 0.08 / 0.08 ms | 1 / 1 / 1 / 1 | 58.92 / 58.39 / 57.83 / 51.61 ms |
| handshake and close only | 0.07 / 0.07 / 0.07 / 0.08 ms | 1 / 1 / 1 / 1 | — |
| no DATAGRAM, 256 KiB echo stream | 0.09 / 0.09 / 0.09 / 0.09 ms | 1 / 1 / 1 / 1 | — |
| 10,000 echoes, rebinding at 5,000, 256 KiB echo stream (the benchmarked command) | 23.23 / 0.08 / 0.09 / 0.09 ms | 23 / 1 / 1 / 1 | 82.07 / 58.35 / 57.90 / 51.77 ms |
| 16 MiB upload (`quic-stream`) | 2.19 / 2.20 / 2.19 / 30.49 ms | 3 / 3 / 3 / 30 | — |

With the rebinding, wall − CPU falls from 22.55 ms to 0.24 ms (B) and 0.26 ms (C) on the Xeon
host and from 23.25 ms to 0.10 / 0.09 ms on the EPYC host, the same as Rust (0.27 and 0.09 ms),
and the voluntary context switches from 22 and 23 to 1. The DATAGRAM phase with and without the
rebinding is now the same within 0.25 ms in C (129.11 against 129.35 ms on the Xeon host, 58.08
against 57.83 ms on the EPYC host; B: +0.40 / −0.22 ms; Rust: 119.37 against 119.14 and 51.95
against 51.61 ms, +0.23 / +0.34 ms). The
16 MiB upload, which has no rebinding, keeps 3.5–4.4 ms (Xeon) and 2.2 ms (EPYC) of wall time
over CPU time in A, B and C alike (Rust: 0.32 ms and 30.49 ms).

### A second host: AMD EPYC with SHA-NI and VAES

The same script, the same three builds and the same rounds on a dedicated AMD EPYC 9B45 VM (48
CPUs; SHA-NI, VAES, AVX-512, BMI2, ADX; same Ubuntu image, libzstd and rustc; 1-minute load
average 0.95 before the measured rounds, 1.20 after). Its SHA-256 runs through `sha256_ni` in all
three builds (and through SHA-NI in the Rust `sha2`), and its AES-GCM through the VAES kernels:

| phase (medians) | A | B | C | Rust | C vs Rust | A → B (packages + driver) | B → C (compiler) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 16 MiB upload, X25519 | 30.44 ms | 30.22 ms | 30.19 ms | 28.33 ms | 0.94x | −0.7% | −0.1% |
| 16 MiB upload, X25519MLKEM768 | 30.28 ms | 30.12 ms | 30.37 ms | 28.21 ms | 0.93x | −0.5% | +0.8% |
| 10,000 DATAGRAM echoes | 82.48 ms | 58.28 ms | 57.95 ms | 52.19 ms | 0.90x | −29.3% | −0.6% |
| 256 KiB echo stream (+ the 10 MB digest) | 11.30 ms | 11.32 ms | 11.29 ms | 8.40 ms | 0.74x | +0.1% | −0.3% |
| 200 handshakes, X25519 | 55.22 ms | 49.04 ms | 46.86 ms | 42.00 ms | 0.90x | −11.2% | −4.4% |
| 200 handshakes, X25519MLKEM768 | 68.60 ms | 62.27 ms | 60.08 ms | 53.31 ms | 0.89x | −9.2% | −3.5% |
| 2,048 relay messages (32 MiB) | 58.26 ms | 58.48 ms | 58.30 ms | 56.80 ms | 0.97x | +0.4% | −0.3% |
| storage: fs_ops | 274.55 ms | 276.83 ms | 273.15 ms | 278.78 ms | 1.02x | +0.8% | −1.3% |
| storage: sqlite | 18.73 ms | 18.73 ms | 18.23 ms | 19.15 ms | 1.05x | +0.0% | −2.6% |
| storage: opus (404 packets, + the PCM digest) | 13.15 ms | 13.18 ms | 13.19 ms | 16.83 ms | 1.28x | +0.2% | +0.1% |

North-Star steady state on this host: C 0.74x–0.97x (A 0.63x–0.98x, B 0.74x–0.97x); the worst
phase is now the echo stream (0.74x in A, B and C), no longer the DATAGRAM echoes (A 0.63x, C
0.90x). One handshake in a fresh process: 0.39 ms against Rust's 0.39–0.41 ms with X25519 (C vs
Rust 1.00x–1.04x) and 0.48 ms against 0.46 ms with X25519MLKEM768 (0.96x; A: 0.43–0.45 and
0.53 ms). The CPU profile of C attributes the DATAGRAM process to the kernel / libc / `udp` bridge
32.7%, the driver 24.4% (`pattern` 17.9% self, `ClientSide::on_datagram` 4.9%), AES-GCM 11.4%,
`quic` 11.0%, RC 8.1% and SHA-256 / HMAC / HKDF 7.7%; the X25519 handshakes to Curve25519 51.4%
(`x25519_fe64` 15.7% self, then `ge64_p2_dbl` 5.3% and `ge64_p1p1_to_p2` 5.1%), the kernel /
libc / `udp` bridge 11.6%, RC 8.8% and SHA-256 / HMAC / HKDF 7.4%.

- **Next highest-leverage items** (C; Xeon: DATAGRAM 0.92x, handshakes 0.97x / 0.93x; EPYC:
  echo stream 0.74x, DATAGRAM 0.90x, handshakes 0.90x / 0.89x):
  1. the DATAGRAM transmit / receive path: the kernel / libc / `udp` bridge is 32.9% (Xeon) and
     32.7% (EPYC) of the DATAGRAM process CPU (`[external]` 31.0% self on the Xeon host), one
     `sendmsg` per datagram on both sides; per echo `make_packet_raw` still makes 39.40 RC
     operations, `receive_on` 20.01 and `seal_packet` 12.00, and `QuicConnection::send_datagram`
     allocates 6.00 heap objects;
  2. Curve25519 for the handshakes: 36.6% (Xeon) and 51.4% (EPYC) of the `quic-hs` CPU, now all
     on radix 2^64 (`x25519_fe64` 11.6% / 15.7% self, the `ge64_*` group functions most of the
     rest), against `aws-lc`'s assembly on the Rust side; then SHA-256 (`sha256_avx2` 15.8% of the
     Xeon handshake CPU) and RC + allocator (14.8% of the Xeon handshake CPU; per handshake the
     driver's `run_handshakes` 441 RC operations, `asn1::parse_x509_der_with_limits` 378,
     `PacketKeys::wipe` 352, `make_packet_raw` 305; heap objects: `asn1::decode_header_at` 280,
     `hkdf_sha256_expand_accel` and `hkdf_expand_label` 144 each, `aes_backend_new` 96);
  3. the echo stream on the EPYC host (0.74x in all three builds: 11.29 against 8.40 ms), which
     carries the 10 MB DATAGRAM digest and the 256 KiB stream echo.
  The driver's own checking (`pattern` 9.8% self on the Xeon host, 17.9% on the EPYC host,
  `ClientSide::on_datagram` 6.0% / 4.9%) is work the Rust twin does too.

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

- **Binary size:** Pion's stripped executable is 2,142,856 B (2.04 MiB) against 7,488,032 B
  (7.14 MiB), 71.4% smaller, and it also carries the `protocols` capabilities the Rust twin does
  not have.
- **Peak RSS:** 4.9–10.3 MiB for Pion against 6.9–12.1 MiB for Rust on the Xeon host (EPYC:
  4.5–10.4 against 7.1–12.4 MiB); Pion is lower on all seven workloads on both hosts.
- **Process start-up:** Pion needs 0.03–4.41 ms before the first handshake byte, Rust
  51.3–53.8 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state (Xeon without SHA extensions):** Pion is ahead on the phases that hash bulk data
  (upload 1.36x, relay 1.38x, echo stream with the DATAGRAM digest 1.42x); Rust is ahead on the
  QUIC DATAGRAM path (0.92x; the idle time after the NAT rebinding is gone). On the EPYC host with
  SHA-NI on both sides: 0.74x–0.97x (worst the echo stream; DATAGRAM echoes 0.90x).
- **Handshakes:** one handshake in a fresh process is at 1.21x–1.22x (X25519) and 1.15x
  (X25519MLKEM768) on the Xeon host, 1.00x–1.04x and 0.96x on the EPYC host; repeated in one
  process, 0.97x and 0.93x (EPYC: 0.90x and 0.89x), still below Rust.
- **This revision (A → B → C):** `quic` 0.3.7 removes the 22.6–23.3 ms of idle time after the NAT
  rebinding (wall − CPU 22.55 → 0.26 ms on the Xeon host, 23.25 → 0.09 ms on the EPYC host;
  voluntary context switches 22–23 → 1), `crypto_accel` 0.1.12's radix-2^64 Ed25519 and the
  driver's allocation-free unmarked send and cached peer addresses make the 200 handshakes
  6.1–6.3% faster (EPYC 9.2–11.2%) and take 9.14 heap objects per echo out (38.98 → 29.83), and add 40,960 B to the stripped executable. The
  compiler `c4545f3d` → `d989effa` takes 2.00 more heap objects and 10.0 RC operations per echo
  out (27.83 and 292.7 per echo; 2,592 heap objects and 7,630 RC operations per X25519
  handshake), makes the handshakes 0.3–0.4% (EPYC 3.5–4.4%) faster, keeps the other steady-state
  phases within +0.9% / −0.9% on both hosts apart from the Xeon DATAGRAM phase (−10.7%, see the
  code placement note above), leaves the stripped size unchanged and builds in the same time; it
  is this repository's new CI pin. A → C: the 10,000 DATAGRAM echoes −17.0% (Xeon, 0.76x → 0.92x)
  and −29.7% (EPYC, 0.63x → 0.90x), the 200 handshakes −6.6% / −6.5% (Xeon; X25519 /
  X25519MLKEM768) and −15.1% / −12.4% (EPYC).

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
