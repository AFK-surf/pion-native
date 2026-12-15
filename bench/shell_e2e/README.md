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
`pion-packages` CI pins; this repository's CI pins `254cd5c2`) that finds its standard library (`PION_SRC` pointing
at that checkout, or an installed `share/pion/std`). `pion/pion.toml` pins every package that tags
at different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE`, and `pion/pion.lock` lists each of its 23 git
packages once. `tls13` 0.6.5 and `crypto` 0.8.3 are tagged at one commit, and `asn1`, `mlkem768`,
`mlkem_core` and `sha3` are pinned at that commit too (`tls13` and `crypto_accel` both depend on
the last three; without those pins `crypto_accel` 0.1.10 brings a second copy of each);
`iroh_endpoint` 0.3.2 is tagged at a later commit, and `quic` 0.3.5 and `crypto_accel` 0.1.10 at a
later one still, and they take those six packages from these pins (none of the six changed between
the three commits).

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
  1,280 KiB in the run below) and not the runner's;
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
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.10: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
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
  the Wave 7 revision). Re-run at this revision with the unchanged Rust twin: 199 of 200 again for
  both groups, and 0 in the benchmark configuration (both in one log, `resumption_posctrl.log`, in
  this revision's evidence).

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
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.85x–0.89x and 1.07x–1.17x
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

Linux x86_64: a dedicated cloud VM, Intel Xeon @ 2.20 GHz (12 CPUs; AVX2, BMI2 and AVX-512, **no
SHA extensions**), kernel 6.6, Ubuntu 24.04 (system libzstd 1.5.5, libopus 1.4, SQLite 3.45.1),
otherwise idle (1-minute load average 0.94 before the measured rounds and 1.41 after;
`bench_compare.py --max-load 1.0`, as `run_bench.sh` with `MAX_LOAD=1.0` passes it, refuses to
start at or above 1.0). `pionc` at `AFK-surf/pion@254cd5c2` (`--release`), `quic` 0.3.5,
`crypto_accel` 0.1.10, `iroh_endpoint` 0.3.2 and `udp` 0.1.1, the Rust twin with rustc 1.100.1
`--release` and fat LTO. Both sides use the same system SQLite; Pion uses the system libzstd and
decodes Opus with the system C `libopus`, Rust uses its bundled libzstd 1.6.0 and `opus-rs`.
1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is byte-identical
across the implementations (SHA-256 checked on every run). Ratios are Rust time (or size) divided
by Pion's: above 1.00x means Pion is faster or smaller, below 1.00x that Rust is.

The same run measured two more Pion builds of the same program as further implementations in the
same alternating rounds (each compiler bootstrapped from its own seed on that VM), which split the
change into its package part and its compiler part:

- **A**: the previous state, `AFK-surf/pion@c8656519` + `quic` 0.3.4 + `crypto_accel` 0.1.7;
- **B**: `c8656519` + `quic` 0.3.5 + `crypto_accel` 0.1.10 (the package change alone);
- **C**: `254cd5c2` + `quic` 0.3.5 + `crypto_accel` 0.1.10 (this revision, the "Pion" columns
  below).

Their medians are quoted in the tables as A and B, and the change is described in
[A → B → C](#c8656519--254cd5c2-quic-035-crypto_accel-0110-three-way-ab). The same script on a
second VM type with SHA extensions is in [A second host](#a-second-host-amd-epyc-with-sha-ni).
Different VMs of one type put the same Pion phase up to 7% apart (A here reproduces the previous
revision's C: 175.08 ms against 175.26 ms for the 10,000 DATAGRAM echoes, 146.67 ms against
145.06 ms for the X25519 upload), so compare the columns of one run, not figures across revisions.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 118.8 ms | 202.4 ms | 1.70x | 111.3 ms | 201.1 ms | 1.81x | 10.3 MiB | 12.1 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 118.7 ms | 202.6 ms | 1.71x | 111.2 ms | 201.5 ms | 1.81x | 10.3 MiB | 12.2 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 225.0 ms | 241.1 ms | 1.07x | 200.8 ms | 239.9 ms | 1.19x | 5.9 MiB | 7.5 MiB |
| QUIC 200 full handshakes, X25519 | 156.7 ms | 189.6 ms | 1.21x | 155.5 ms | 188.4 ms | 1.21x | 4.9 MiB | 7.0 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 204.6 ms | 224.9 ms | 1.10x | 203.5 ms | 223.7 ms | 1.10x | 4.8 MiB | 7.2 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 217.0 ms | 295.9 ms | 1.36x | 215.8 ms | 294.7 ms | 1.37x | 10.3 MiB | 10.5 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 411.5 ms | 435.3 ms | 1.06x | 89.5 ms | 122.0 ms | 1.36x | 7.5 MiB | 8.2 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,280 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on all seven workloads (by 0.2 MiB on the
relay pipeline). A's whole-process wall times were 155.9, 156.0, 254.1, 167.5, 218.7, 294.9 and
427.1 ms (same order), B's 118.8, 119.2, 226.4, 156.8, 205.1, 217.5 and 407.3 ms; A's and B's
peak RSS were within 0.2 MiB of C's.

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion C (`254cd5c2`, `quic` 0.3.5, `crypto_accel` 0.1.10) | 2,412.6 KB (2.36 MiB) | **1,999.2 KB (1.95 MiB)** |
| Pion B (`c8656519`, same packages) | 2,411.5 KB (2.36 MiB) | 1,998.1 KB (1.95 MiB) |
| Pion A (`c8656519`, previous packages) | 2,402.5 KB (2.35 MiB) | 1,990.2 KB (1.94 MiB) |
| Rust `--release`, fat LTO | 7,921.0 KB (7.74 MiB) | 7,312.5 KB (7.14 MiB) |

C is 1,152 B larger than B (the same 1,152 B of `text` as `size` reports for the two builds on a
Debian 13 host, where GNU ld 2.44 pads the segments so the files differ by 4,096 B); the new
packages add 9,176 B (A → B; 8,128 B after `strip`).

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.2–53.6 ms on this host (the rest is the sockets, the TLS configurations, the server
endpoint and the corpus). The Pion side has no such cost **because this benchmark gives it a
deterministic counter as its entropy source** (so runs are reproducible), not because it seeds a
CSPRNG faster: its whole `setup` is 0.03–4.58 ms. That one-time 51 ms is also why 200 X25519
handshakes come out at 1.21x for the whole process while the handshakes themselves run at 0.89x.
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

| workload | phase | Pion (C) | Rust | Pion vs Rust | A (`c8656519`, old packages) | B (`c8656519`, new packages) |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 4.58 ms | 53.58 ms | 11.71x | 4.28 ms | 4.56 ms |
|  | handshake | 0.95 ms | 1.07 ms | 1.13x | 0.97 ms | 0.93 ms |
|  | 16 MiB upload | 109.24 ms | 144.09 ms | **1.32x** | 146.67 ms (0.98x) | 109.36 ms (1.32x) |
| QUIC + zstd upload, X25519MLKEM768 | setup | 4.53 ms | 53.60 ms | 11.84x | 4.29 ms | 4.56 ms |
|  | handshake | 1.21 ms | 1.29 ms | 1.07x | 1.24 ms | 1.21 ms |
|  | 16 MiB upload | 109.08 ms | 144.51 ms | **1.32x** | 147.02 ms (0.98x) | 109.52 ms (1.32x) |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.22 ms | 51.35 ms | 230x | 0.21 ms | 0.23 ms |
|  | handshake | 0.92 ms | 1.07 ms | 1.17x | 0.96 ms | 0.93 ms |
|  | 10,000 DATAGRAM echoes | 169.69 ms | 119.12 ms | **0.70x** | 175.08 ms (0.68x) | 170.60 ms (0.70x) |
|  | 256 KiB echo stream (+ the 10 MB digest) | 50.54 ms | 66.53 ms | **1.32x** | 73.64 ms (0.90x) | 50.73 ms (1.31x) |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 51.22 ms | — | 0.03 ms | 0.03 ms |
|  | 200 handshakes | 136.80 ms | 121.41 ms | **0.89x** | 147.33 ms (0.82x) | 136.55 ms (0.89x) |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 51.35 ms | — | 0.03 ms | 0.03 ms |
|  | 200 handshakes | 182.56 ms | 156.03 ms | **0.85x** | 196.84 ms (0.79x) | 183.22 ms (0.85x) |
| relay pipeline | setup | 4.49 ms | 2.18 ms | 0.48x | 4.21 ms | 4.48 ms |
|  | HTTP/1.1 upgrade | 0.08 ms | 0.08 ms | 1.02x | 0.08 ms | 0.08 ms |
|  | 2,048 relay messages (32 MiB) | 208.67 ms | 290.65 ms | **1.39x** | 286.74 ms (1.01x) | 209.10 ms (1.39x) |
| storage + media | netwatch | 0.15 ms | 1.49 ms | 9.66x | 0.16 ms | 0.15 ms |
|  | fs_ops | 342.85 ms | 342.46 ms | 1.00x | 350.36 ms | 337.85 ms |
|  | sqlite | 28.83 ms | 30.14 ms | 1.05x | 29.90 ms | 28.81 ms |
|  | opus (404 packets, + the PCM digest) | 35.50 ms | 58.51 ms | 1.65x | 43.04 ms | 35.69 ms |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.70x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.70x–1.39x (A: 0.68x–1.01x; B: 0.70x–1.39x).
The `quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes
do. `bench_compare.py` prints one such line for every implementation other than the baseline.

With the same end point on both sides, one handshake in a fresh process takes 0.92–0.95 ms
(Pion) against 1.07 ms (Rust) with X25519 and 1.21 ms against 1.29 ms with X25519MLKEM768
(A: 0.96–0.97 ms and 1.24 ms). In `quic-hs`, with warm caches and the TLS configurations built
once, it takes 0.68 ms against 0.61 ms (X25519) and 0.91 ms against 0.78 ms (X25519MLKEM768):
Rust still gains more from the warm process than Pion does.

`setup` of the QUIC upload and relay workloads is 0.27–0.28 ms longer with the new packages (A →
B: 4.28 → 4.56 ms) on this host and within ±0.08 ms on the second one. The per-unit profiles
below subtract it and the CPU profiles barely sample it, so this revision does not attribute it.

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

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 89.5 ms (Pion) and
  122.0 ms (Rust) of CPU against about 411–435 ms of wall time, and both sides make the same
  system calls. Read 1.00x as disk latency, not code speed.
- `netwatch` 9.66x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.65x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages; the step also hashes
  the PCM, which is why `crypto_accel` 0.1.10 makes it 17% faster on this host.
- `sqlite` 1.05x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

## Where the Pion time goes (function-level attribution)

The tables of this section were measured two pins ago (`2055c1b7` → `ffc7c258`, with `quic`
0.3.3, `udp` 0.1.0 and `crypto_accel` 0.1.7); the same counts for A, B and C of this revision are
in [A → B → C](#c8656519--254cd5c2-quic-035-crypto_accel-0110-three-way-ab). The previous
revision took them from 57.78 to 47.95 heap objects and from 454.2 to 412.3 RC operations per echo
(`c8656519`, `udp` 0.1.1, `quic` 0.3.4: this revision's A, which reproduces those counts).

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

### `c8656519` → `254cd5c2`, `quic` 0.3.5, `crypto_accel` 0.1.10: three-way A/B

A = `c8656519` + `quic` 0.3.4 + `crypto_accel` 0.1.7 (the previous revision's C); B = `c8656519`
+ `quic` 0.3.5 + `crypto_accel` 0.1.10; C = `254cd5c2` with B's packages. Times are the medians of
the head-to-head tables above (one `bench_compare.py` run, A, B, C and Rust alternating in the same
rounds on one VM). Allocation and RC counts are exact (`profile_attr.py`, the commands at the top
of the attribution section) and identical on both hosts; CPU shares are from the Xeon host.

The package change: `quic` 0.3.5 builds and seals packets without a per-packet ACK frame object,
RC on `mut` buffers or boxed `Result`s; `crypto_accel` 0.1.8 adds AVX2 and SSSE3 SHA-256 kernels
for x86-64 CPUs without SHA extensions (chosen at run time by CPUID; the SHA-NI and ARMv8 kernels
are unchanged), 0.1.9 removes the 128-bit division from RSA key generation, and 0.1.10 adds the
AES-GCM forms that take the packet header in front of the payload as associated data and an AES
block encryption without `Result` or `mut` buffer, which `quic` 0.3.5 uses (no C source change). `254cd5c2` is 3
commits after `c8656519`: `1523ed30` (hardware `bswap` for `read_*_be` and one-branch wide bounds
checks), `51a6bf6d` (workspace `c_sources` compiled beside the package DAG, in parallel) and
`254cd5c2` (small tuples stored flat in arrays, like `val struct`s).

| phase (medians) | A | B | C | A → B (packages) | B → C (compiler) |
| --- | ---: | ---: | ---: | ---: | ---: |
| 10,000 DATAGRAM echoes | 175.08 ms | 170.60 ms | 169.69 ms | −2.6% | −0.5% |
| 256 KiB echo stream (+ the 10 MB digest) | 73.64 ms | 50.73 ms | 50.54 ms | **−31.1%** | −0.4% |
| 200 handshakes, X25519 | 147.33 ms | 136.55 ms | 136.80 ms | **−7.3%** | +0.2% |
| 200 handshakes, X25519MLKEM768 | 196.84 ms | 183.22 ms | 182.56 ms | **−6.9%** | −0.4% |
| one handshake (fresh process), X25519 / X25519MLKEM768 | 0.96–0.97 / 1.24 ms | 0.93 / 1.21 ms | 0.92–0.95 / 1.21 ms | within noise | within noise |
| 16 MiB upload, X25519 | 146.67 ms | 109.36 ms | 109.24 ms | **−25.4%** | −0.1% |
| 16 MiB upload, X25519MLKEM768 | 147.02 ms | 109.52 ms | 109.08 ms | **−25.5%** | −0.4% |
| 2,048 relay messages (32 MiB) | 286.74 ms | 209.10 ms | 208.67 ms | **−27.1%** | −0.2% |
| storage: fs_ops / sqlite / opus (+ PCM digest) | 350.36 / 29.90 / 43.04 ms | 337.85 / 28.81 / 35.69 ms | 342.85 / 28.83 / 35.50 ms | fs_ops, sqlite within noise; opus −17.1% | +1.5% (fs_ops, `fsync` wait) / +0.1% / −0.5% |
| stripped executable | 2,037,928 B | 2,046,056 B | 2,047,208 B | +8,128 B | +1,152 B |

Whole-process wall times of the 9 rounds: DATAGRAM workload A 252–256 ms, B 224–228 ms, C
222–229 ms; X25519 upload A 154–158 ms, B 116–120 ms, C 118–120 ms (the A ranges overlap with
neither).

Cold build of `pion/` (`pionc build --release` with an empty `PION_CACHE_DIR` and the git
dependencies already in `PION_GIT_CACHE_DIR`; B's and C's compilers alternating, 3 builds each):

| host | `c8656519` | `254cd5c2` | change | no-op rebuild (same CAS) |
| --- | ---: | ---: | ---: | ---: |
| Xeon @ 2.20 GHz, 12 CPUs | 4,393 / 4,495 / 4,594 ms | 3,369 / 3,548 / 3,591 ms | **−21%** (medians) | 156–157 → 150–153 ms |
| AMD EPYC 9B45, 48 CPUs | 1,584 / 1,587 / 1,603 ms | 962 / 962 / 971 ms | **−39%** | 42–43 → 44 ms |

Per DATAGRAM echo (`quic-dgram x25519 10000 5000 0` minus `... 0 -1 0`, per echo):

| measure | A | B | C |
| --- | ---: | ---: | ---: |
| managed heap objects | 47.94 (2,668 B) | 43.11 (2,433 B) | **41.11 (2,337 B)** |
| payload (backing) allocations | 17.08 | 16.75 | 16.75 |
| RC operations | 412.3 | **307.9** | 305.9 |
| tuples (`alloc:tuple`) | 2.00 | 2.00 | **0** |
| `QuicConnection::make_packet` (0.3.4) / `make_packet_raw` (0.3.5) RC | 63.22 | 45.14 | 45.14 |
| driver `drain`: heap objects | 8.09 | 8.09 | **6.09** |
| driver `ServerSide::turn` RC | 11.09 | 11.09 | 10.09 |

Per handshake (`quic-hs <group> 200` minus `... 0`, per handshake):

| measure | A | B | C |
| --- | ---: | ---: | ---: |
| X25519: heap objects | 2,692 (192,504 B) | 2,665 (190,920 B) | **2,653 (190,360 B)** |
| X25519: RC operations | 8,572 | **8,309** | 8,301 |
| X25519: tuples | 44 | 44 | **32** |
| X25519MLKEM768: heap objects | 2,799 (196,360 B) | 2,772 (194,776 B) | **2,758 (194,120 B)** |
| X25519MLKEM768: RC operations | 9,055 | **8,718** | 8,706 |
| X25519MLKEM768: tuples | 50 | 50 | **36** |

Per MiB of the X25519 upload (`quic-stream x25519 4194304` minus `... 0`, per MiB): heap objects
24,900.75 (A) → 24,800.00 (B) → **24,741.50** (C), RC operations 37,842.8 → **35,348.0** →
35,311.0, tuples 61.25 → 61.50 → **0.75**.

| CPU class (Xeon host, Pion process) | A | B | C |
| --- | ---: | ---: | ---: |
| `quic-dgram`, 100,000 echoes: whole run (profiler included) | 2,675 ms | 2,214 ms | 2,166 ms |
| … SHA-256 / HMAC / HKDF (C) | 23.0% (`compress`) | 17.5% (`sha256_avx2`) | 17.2% |
| … kernel / libc / `udp` bridge | 23.9% | 28.7% | 27.2% |
| … benchmark driver Pion code (`pattern`, `ClientSide::on_datagram`, socket loops) | 20.3% | 19.4% | 17.8% |
| … AES-128-GCM + header protection (C) | 12.1% | 13.3% | 13.8% |
| … RC runtime + allocator | 11.3% | 11.8% | 11.6% |
| … `quic` Pion code | 6.8% | 6.0% | 8.4% |
| `quic-hs x25519`, 3,000 handshakes: whole run | 2,801 ms | 2,621 ms | 2,659 ms |
| … Curve25519: X25519 + Ed25519 (C) | 36.3% | 41.6% | 38.9% |
| … SHA-256 / HMAC / HKDF (C) | 21.5% | 15.5% | 16.4% |
| … RC runtime + allocator | 13.6% | 13.6% | 15.3% |
| `quic-stream x25519`, 16 MiB: SHA-256 share | 60.5% | — | 51.8% |

Reading it:

- **The packages (A → B) are the whole timed gain on this host, and most of it is SHA-256.**
  `crypto_accel` 0.1.10 runs SHA-256 through its AVX2 kernel here (`sha256_avx2` replaces the
  portable `compress`): the 16 MiB upload (whose server hashes the plain text), the 32 MiB relay
  pipeline (whose receiver hashes every message) and the echo stream (which carries the 10 MB
  DATAGRAM digest) get 25–31% faster, the `opus` step (which hashes the PCM) 17.1%
  (43.04 → 35.69 ms), and the 200 handshakes 7% (transcript hash, HKDF). The upload is now 1.32x and the relay 1.39x
  faster than the Rust twin, whose `sha2` runs its software path on this CPU.
- **`quic` 0.3.5 (with `crypto_accel` 0.1.10's AEAD and header-protection forms) removes 25% of
  the RC operations per DATAGRAM echo** (412.3 → 307.9; −60.7% in `quic`'s own DATAGRAM
  benchmark, on the bare packet path) and 4.8 heap objects, but the 10,000 echoes
  get only 2.6% faster (175.08 → 170.60 ms): RC and the allocator are 11–12% of the CPU of the
  whole `quic-dgram` process (the CPU profile also covers the handshake and the final digest),
  and the RC operations removed are the cheap non-atomic ones. The DATAGRAM phase stays the worst
  steady-state ratio, 0.68x → 0.70x.
- **The compiler (B → C) keeps all five steady-state phases within 0.7% on both hosts** (largest
  change −0.54% on the Xeon, −0.65% on the EPYC; the single handshakes, which are not steady state,
  move by up to +1.8%, within their noise; fs_ops +1.5% is `fsync` wait) and
  builds this program 21–39% faster from an empty cache. In the counts it removes every tuple
  allocation on the DATAGRAM path (2 per echo: the driver's `drain` builds an
  `Array[(Bytes, Bytes, EcnCodepoint)]`, now stored flat, #847), 61 of 62 per MiB of the upload and
  12–14 of 44–50 per handshake, 2.00 heap objects per echo in all, at +1,152 B of code. With no
  steady-state phase moving by 0.7% or more in either direction, `254cd5c2` replaces
  `c8656519` as `PION_REV` of this repository's CI.
- **Next highest-leverage items** (C, Xeon host; DATAGRAM 0.70x, handshakes 0.85x–0.89x):
  1. the DATAGRAM transmit / receive path: kernel / libc / `udp` bridge 27.2% of the DATAGRAM
     process CPU, one `sendmsg` per DATAGRAM (no GSO or `send_batch` in `quic`'s transmit queue
     or in the driver);
  2. Curve25519 for the handshakes: X25519 + Ed25519 sign / verify are 38.9% of the `quic-hs`
     CPU (`pion_crypto_accel_x25519` 12.0% self, the `ge_*` / `fe_*` Ed25519 group arithmetic
     most of the rest), against `aws-lc`'s assembly on the Rust side;
  3. AES-128-GCM on the packet path: `pion_crypto_accel_{seal,open}_fused` + `ghash` 13.8% of
     the DATAGRAM CPU (this Xeon has AES-NI and PCLMULQDQ but no VAES). RC and the allocator are
     the next class (11.6%; `make_packet_raw` 45.1 RC operations per echo, `receive_on` 20.0;
     per handshake `PacketKeys::wipe` 736, `asn1::parse_x509_der_with_limits` 378).
  The driver's own checking (`pattern` 12.3% self, `ClientSide::on_datagram` 4.1%) is work the
  Rust twin does too.

### A second host: AMD EPYC with SHA-NI

The same script, the same three builds and the same rounds on a dedicated AMD EPYC 9B45 VM (48
CPUs; SHA-NI, VAES, AVX-512; same Ubuntu image, libzstd and rustc; 1-minute load average 0.94
before the measured rounds, 1.56 after). Its SHA-256 runs through `sha256_ni` in all three
builds (and through SHA-NI in the Rust `sha2`), so the `crypto_accel` change does not apply:

| phase (medians) | A | B | C | Rust | C vs Rust | A → B | B → C |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 16 MiB upload, X25519 | 31.55 ms | 31.52 ms | 31.32 ms | 28.71 ms | 0.92x | −0.1% | −0.7% |
| 16 MiB upload, X25519MLKEM768 | 31.33 ms | 31.23 ms | 31.24 ms | 28.59 ms | 0.92x | −0.3% | +0.0% |
| 10,000 DATAGRAM echoes | 90.17 ms | 86.93 ms | 86.98 ms | 52.83 ms | **0.61x** | −3.6% | +0.1% |
| 256 KiB echo stream (+ the 10 MB digest) | 12.50 ms | 12.23 ms | 12.20 ms | 8.47 ms | 0.69x | −2.2% | −0.3% |
| 2,048 relay messages (32 MiB) | 58.18 ms | 58.15 ms | 57.87 ms | 56.02 ms | 0.97x | −0.0% | −0.5% |
| 200 handshakes, X25519 | 53.81 ms | 52.30 ms | 52.32 ms | 42.05 ms | 0.80x | −2.8% | +0.0% |
| 200 handshakes, X25519MLKEM768 | 67.35 ms | 65.71 ms | 65.86 ms | 53.20 ms | 0.81x | −2.4% | +0.2% |
| storage: fs_ops / sqlite / opus | 324.57 / 20.09 / 13.17 ms | 329.90 / 19.93 / 13.16 ms | 326.57 / 20.39 / 13.16 ms | 323.92 / 20.54 / 16.81 ms | 0.99x / 1.01x / 1.28x | within noise | −1.0% / +2.3% / 0.0% |

North-Star steady state on this host: C 0.61x–0.97x (A 0.59x–0.96x, B 0.61x–0.96x). Here the
`quic` 0.3.5 RC reduction is the visible gain (DATAGRAM −3.6%, handshakes −2.4% to −2.8%), and
B → C is again within ±0.7% on every steady-state phase. The `sqlite` step (+2.3%, 0.46 ms) is
not steady state: it is the system SQLite under the bridge's lock, where the Xeon host shows
+0.1%. The CPU profile of C attributes the DATAGRAM process to the kernel / libc / `udp` bridge
32.4%, the driver 21.1% (`pattern` 16.6% self), RC 8.9%, `quic` 9.2%, SHA-256 (`sha256_ni`)
6.6% and AES-GCM 6.5%; the handshakes to Curve25519 57.4% and SHA-256 8.6%.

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

- **Binary size:** Pion's stripped executable is 1.95 MiB against 7.14 MiB (73% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Peak RSS:** 4.8–10.3 MiB for Pion against 7.0–12.2 MiB for Rust; Pion is lower on all seven
  workloads.
- **Process start-up:** Pion needs 0.03–4.58 ms before the first handshake byte, Rust
  51.2–53.6 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state (Xeon without SHA extensions):** Pion is ahead on the phases that hash bulk data
  (upload 1.32x, relay 1.39x, echo stream with the DATAGRAM digest 1.32x); Rust is ahead on the
  QUIC DATAGRAM path (0.70x; part of it is the benchmark's own checking, done on both sides). On
  the EPYC host with SHA-NI on both sides: 0.61x–0.97x.
- **Handshakes:** one handshake in a fresh process is at 1.13–1.17x (X25519) and 1.07x
  (X25519MLKEM768); repeated in one process, 0.89x and 0.85x (EPYC: 0.80x and 0.81x).
- **This revision (A → B → C):** `quic` 0.3.5 + `crypto_accel` 0.1.10 make the 16 MiB upload, the
  32 MiB relay and the echo stream (with the DATAGRAM digest) 25–31% faster on the Xeon host (AVX2
  SHA-256; upload 146.67 → 109.36 ms, relay 286.74 → 209.10 ms), the `opus` step (PCM digest)
  17.1% faster, the 200 handshakes 7% faster, and take 25% of the RC operations per
  DATAGRAM echo (412.3 → 307.9), which moves the 10,000 echoes by −2.6% (−3.6% on the EPYC host).
  The compiler `c8656519` → `254cd5c2` keeps all five steady-state phases within 0.7% on both hosts,
  removes the tuple allocations of the DATAGRAM path (41.11 heap objects per echo, −2.00), adds
  1,152 B of code, and builds this program 21–39% faster from an empty cache; it is this
  repository's new CI pin. The previous revision (`ffc7c258` → `c8656519`, `udp` 0.1.1,
  `quic` 0.3.4) had made the echoes 7.9% faster and every boxed scalar tuple go away.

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
