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
network access once and a `pionc` at least as new as `AFK-surf/pion@974cc451` (the revision this
repository's CI and `pion-packages` CI pin) that finds its standard library (`PION_SRC` pointing
at that checkout, or an installed `share/pion/std`). `pion/pion.toml` pins every package that tags
at different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE`, and `pion/pion.lock` lists each of its 20 git
packages once. `quic` 0.3.3, `tls13` 0.6.4, `iroh_endpoint` 0.3.1 and `crypto_accel` 0.1.6 are
tagged at one commit, and `asn1` is pinned at that commit too.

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
- the report ends with a **North-Star** line: the worst steady-state phase ratio, which workload
  and phase it is, and the range over all steady-state phases (also in the JSON as `north_star`).

## What runs

| command | Pion | Rust twin |
| --- | --- | --- |
| `quic-stream <group> <bytes>` | client and server in one process, each with its own loopback socket (`udp`: ECN on, Apple batched datapath, 32-slot receive, the whole queue drained before processing). The client streams the log corpus through `zstd` (the system libzstd; level 3, 2 MiB window, flushed into the QUIC stream as it is produced); the server decompresses it as it arrives and returns the SHA-256 of the plain text | `noq-proto` 1.7 + `noq-udp` 1.3, `rustls` 0.23 (aws-lc-rs), the bundled libzstd 1.6 (`zstd` 0.13), `sha2` |
| `quic-dgram <group> <n> <rebind_at> <echo>` | `n` 1000-byte DATAGRAMs echoed with up to 64 in flight. After `rebind_at` echoes the client moves to a new socket on a new port, without telling the connection (a NAT rebinding). The server must migrate exactly once. Then a 256 KiB echo stream runs | same |
| `quic-hs <group> <n>` | `n` sequential connections in one process, each a full TLS 1.3 handshake on a fresh server endpoint and fresh sockets (built before the connection's clock starts), closed as soon as the handshake is confirmed. Both TLS configurations are built once, in `setup`; `handshakes_us` sums the `n` handshake times. The Pion `tls13` server issues no session ticket and its client offers no PSK | same, with session resumption turned off on both rustls sides (see "Handshake fairness") |
| `relay-pipeline <messages> <size>` | iroh relay HTTP/1.1 upgrade (`iroh_relay` over `http1`, accept key via `websocket`). Per message: zstd stream-compress and flush 16 KiB of the corpus, wrap it in a client-to-relay datagram frame, send it as a masked WebSocket message. The relay decodes it and forwards it as an unmasked relay-to-client frame. The receiver decodes, decompresses and hashes it | `httparse` 1.10, `tungstenite` 0.27 frames, the same relay frame layout, libzstd |
| `storage <dir> <corpus>` | `netwatch` snapshot digest; `fs_ops`: exclusive `flock` (a second one must be refused), 64 × 64 KiB atomic writes (fsync + directory sync), 64 CoW clones (`clonefile`) read back and hashed; `sqlite`: 5,000 rows in one transaction (commit hook), one `query_all_binary` read-back, then a cross join that a 200,000-step budget must preempt; `opus`: decode 404 real packets (48 kHz stereo float) | `netwatch` 0.19.3 on a current-thread tokio runtime, `std::fs` + `libc` (same system calls), `rusqlite` 0.37 on the same system SQLite (commit hook, progress handler), `opus-rs` 0.1.42 |
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.6: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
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

What was checked and changed at this revision:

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
  this revision).

### Handshake end point (fixed at this revision)

Up to the previous revision the two sides did not stop the handshake clock at the same point.
The Pion client stops it at `HandshakeConfirmed` (TLS done and `HANDSHAKE_DONE` received); the
Rust client stopped it at the first of `Connected` / `HandshakeConfirmed`, and `noq-proto` raises
`Connected` one step earlier, before `HANDSHAKE_DONE`. Both sides also used the time read at the
start of the loop turn, before the packet that ended the handshake was processed. Both sides now stop the clock only at `HandshakeConfirmed`, reading a
fresh monotonic time after the packet that confirmed it has been processed, and a `quic-hs`
connection that closes without a confirmed handshake fails the run. This moves Rust's handshake
times up (its single handshakes and `quic-hs`), so the handshake ratios of earlier revisions of
this README are not comparable with the ones below. With the old end point a first run of this
revision's `quic-hs` showed 0.35x–0.37x and single handshakes at 0.61x–0.69x; with the same end point on
both sides they are 0.66x–0.74x and 0.87x–1.00x (tables below).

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
(system libzstd 1.5.5, libopus 1.4, SQLite 3.45.1), otherwise idle (1-minute load average 0.97
before the measured rounds and 1.43 after; `run_bench.sh` with `MAX_LOAD=1.0` refuses to start
at or above 1.0). `pionc` at `AFK-surf/pion@974cc451` (`--release`), the Rust twin with rustc
1.100.1 `--release` and fat LTO. Both sides use the same system SQLite; Pion uses the system
libzstd and decodes Opus with the system C `libopus`, Rust uses its bundled libzstd 1.6.0 and
`opus-rs`. 1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is
byte-identical across the two sides (SHA-256 checked on every run). Ratios are Rust time (or size)
divided by Pion's: above 1.00x means Pion is faster or smaller, below 1.00x that Rust is.

The previous revision of this table ran on the same kind of VM (same CPU model and count, same
kernel and libraries), with `quic` 0.3.2, `tls13` 0.6.3, `iroh_endpoint` 0.3.0 and
`crypto_accel` 0.1.5, without `quic-hs`, and with the Rust handshake clock stopping too early
(see "Handshake end point"); its ratios are quoted below as "before" where they are comparable.
Two full runs of this revision on two fresh VMs of that kind (the one below and one made before
the handshake end point was fixed) put the same Pion phase up to 7% apart (10,000 DATAGRAM
echoes: 187.7 ms and 201.5 ms), so differences of a few percent between runs are noise.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 158.0 ms | 201.4 ms | 1.27x | 151.3 ms | 200.3 ms | 1.32x | 10.3 MiB | 12.0 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 158.7 ms | 201.3 ms | 1.27x | 151.1 ms | 200.1 ms | 1.32x | 10.4 MiB | 12.2 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 265.9 ms | 239.8 ms | 0.90x | 241.5 ms | 238.6 ms | 0.99x | 6.0 MiB | 7.5 MiB |
| QUIC 200 full handshakes, X25519 | 183.0 ms | 187.9 ms | 1.03x | 181.9 ms | 186.8 ms | 1.03x | 5.0 MiB | 6.9 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 259.1 ms | 224.4 ms | 0.87x | 257.9 ms | 223.3 ms | 0.87x | 5.0 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 294.1 ms | 293.1 ms | 1.00x | 292.9 ms | 291.9 ms | 1.00x | 10.7 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 457.7 ms | 465.8 ms | 1.02x | 107.5 ms | 121.7 ms | 1.13x | 7.7 MiB | 8.4 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,280 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on six of the seven workloads and 0.3 MiB
higher on the relay pipeline.

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion | 2,380.4 KB (2.32 MiB) | **2,088.5 KB (2.04 MiB)** |
| Rust `--release`, fat LTO | 7,921.0 KB (7.74 MiB) | 7,312.5 KB (7.14 MiB) |

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy, 51.1–53.7 ms on
this host; the twin does that draw in `setup` (`warm_rng`), before the first handshake byte. The
Pion side has no such cost **because this benchmark gives it a deterministic counter as its
entropy source** (so runs are reproducible), not because it seeds a CSPRNG faster: its whole
`setup` is 0.03–5.45 ms. That one-time 51 ms is also why 200 X25519 handshakes come out at 1.03x
for the whole process while the handshakes themselves run at 0.74x. Read the phases below for the
steady state.

### Phase by phase

Each program times its own phases with a monotonic clock and prints them on stderr; the table
gives the medians across the 9 rounds. `setup` is everything before the first handshake byte
(sockets, both TLS configurations, the server endpoint, the corpus; for the relay pipeline the
corpus, keys and codec state), `handshake` runs from the client's start to `HandshakeConfirmed`
(for the relay pipeline: the HTTP/1.1 upgrade), and the rest is steady state. Every phase listed
is required in every run (`bench_compare.py` aborts otherwise), and the report lists, for the
`quic-stream` and `quic-dgram` workloads, the largest number of datagrams any measured round
resent (0 on both sides in each of them here; `quic-hs` does not report it).

| workload | phase | Pion | Rust | Pion vs Rust | before |
| --- | --- | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 5.45 ms | 53.42 ms | 9.81x | 10.44x |
| | handshake | 1.05 ms | 1.03 ms | **0.98x** | not comparable |
| | 16 MiB upload | 147.50 ms | 143.52 ms | **0.97x** | 1.00x |
| QUIC + zstd upload, X25519MLKEM768 | setup | 5.43 ms | 53.67 ms | 9.88x | 10.39x |
| | handshake | 1.44 ms | 1.25 ms | **0.87x** | not comparable |
| | 16 MiB upload | 147.97 ms | 143.19 ms | **0.97x** | 0.98x |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.21 ms | 51.35 ms | 240x | 230x |
| | handshake | 1.04 ms | 1.04 ms | 1.00x | not comparable |
| | 10,000 DATAGRAM echoes | 187.73 ms | 117.67 ms | **0.63x** | 0.59x |
| | 256 KiB echo stream | 73.37 ms | 66.46 ms | **0.91x** | 0.90x |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 51.28 ms | — | new |
| | 200 handshakes | 161.93 ms | 120.52 ms | **0.74x** | new |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 51.08 ms | — | new |
| | 200 handshakes | 236.35 ms | 156.03 ms | **0.66x** | new |
| relay pipeline | setup | 5.35 ms | 2.21 ms | 0.41x | 0.44x |
| | HTTP/1.1 upgrade | 0.08 ms | 0.08 ms | 0.99x | 1.07x |
| | 2,048 relay messages (32 MiB) | 284.70 ms | 287.77 ms | **1.01x** | 1.01x |
| storage + media | netwatch | 0.14 ms | 1.49 ms | 10.30x | 9.83x |
| | fs_ops | 379.83 ms | 372.04 ms | 0.98x | 0.99x |
| | sqlite | 30.95 ms | 30.93 ms | 1.00x | 1.06x |
| | opus (404 packets) | 43.00 ms | 58.53 ms | 1.36x | 1.36x |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.63x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.63x–1.01x (before: 0.59x–1.01x). The
`quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes do.

With the same end point on both sides, one handshake in a fresh process takes 1.04–1.05 ms
(Pion) against 1.03–1.04 ms (Rust) with X25519 and 1.44 ms against 1.25 ms with X25519MLKEM768.
In `quic-hs`, with warm caches and the TLS configurations built once, it takes 0.81 ms against
0.60 ms (X25519) and 1.18 ms against 0.78 ms (X25519MLKEM768): Rust gains more from the warm
process than Pion does.

The Wave 7 libraries (`quic` 0.3.3, `tls13` 0.6.4, `iroh_endpoint` 0.3.1, `crypto_accel` 0.1.6:
fewer heap objects per packet, ACKs without copies, block-copy TLS encoding) moved the DATAGRAM
echoes from 204.26 ms (0.59x) at the previous revision to 187.73 ms (0.63x) here and 201.51 ms in
the other run of this revision: within the run-to-run spread above, so no end-to-end gain is
claimed. The uploads and the echo stream are within noise too.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 107.5 ms (Pion) and
  121.7 ms (Rust) of CPU against about 460 ms of wall time, and both sides make the same system
  calls. Read 0.98x as disk latency, not code speed.
- `netwatch` 10.30x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.36x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages.
- `sqlite` 1.00x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

## Where the Pion time goes (function-level attribution)

`pionc run --release --profile=...` on the same VM, same compiler (`974cc451`), same packages.
`profile_attr.py` (this directory) turns the reports into the tables below:

- **Allocation and RC counts are exact and per unit.** Two `--profile=alloc,rc` runs of the same
  command differ only in the number of units (`quic-dgram x25519 0 -1 0` against
  `quic-dgram x25519 10000 5000 0`; `quic-hs <group> 0` against `quic-hs <group> 200`); their
  difference divided by the units removes the process start, the TLS configurations and (for the
  DATAGRAM echoes) the handshake. The totals cover every allocation and RC operation. The
  per-package and per-function figures cover only what the profiler attributes to one of the
  functions it lists (at most 200, each counted at its first Pion frame); the rest is given as a
  separate figure, never dropped.
- **CPU shares come from a separate `--profile=cpu` run** (`quic-dgram x25519 100000 50000 0`,
  `quic-hs <group> 3000`, 2,800–4,400 samples at 1 ms), because `--profile=rc` compiles RC
  operations out of line. The denominator is every sample of the process minus the profiler's own
  frames (`pion_prof_*`, 7–13% of the samples); samples of functions outside the listed 200 are a
  row of their own. They are shares of the Pion process's CPU, not a comparison with Rust, and are
  not converted into milliseconds.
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

| measure | per echo |
| --- | ---: |
| managed heap objects | 59.0 (3,215 B) |
| payload (backing) allocations | 23.3 |
| RC operations | 778.7 (359.8 inc + 418.9 dec) |
| boxed scalar results (`alloc:scalar_tuple` 2.05 + `alloc:option` 1.20) | 3.25 |

Attribution: of the 59.0 heap objects, 59.0 fall in listed functions; of the 778.7 RC
operations, 333.4 do and 445.3 are outside the listed functions or have no Pion frame to be
attributed to.

| package (listed functions only) | heap objects | RC ops |
| --- | ---: | ---: |
| `quic` | 28.9 | 279.1 |
| `shell_e2e` (this benchmark's driver) | 17.2 | 48.3 |
| `udp` (this repository) | 13.0 | 6.0 |
| outside the listed functions | 0.0 | 445.3 |

Top functions: heap objects — `drain` (driver) 8.1, `udp::RecvBuffers::meta` 8.0,
`QuicConnection::send_datagram` 6.0, `decode_data_frame_into` 4.0; RC operations —
`QuicConnection::make_packet` 112.1, `seal_packet` 40.6, `receive_on` 24.0, `detect_loss` 19.9,
`drain` 16.0, `ServerSide::turn` 15.1.

| CPU class (Pion process, `quic-dgram`) | share |
| --- | ---: |
| SHA-256 (C `compress`) | 22.6% |
| kernel / libc / `udp` bridge (`sendmsg` / `recvmmsg`, unresolved `[external]`) | 22.5% |
| benchmark driver Pion code (socket drain and send loops, `pattern`, `ClientSide::on_datagram`, ...) | 14.5% |
| RC `pion_rc_inc` / `pion_rc_dec` / `pion_destroy` | 13.9% |
| AES-128-GCM seal / open + GHASH (C) | 11.3% |
| `quic` Pion code | 8.7% |
| allocator | 3.6% |
| other | 2.9% |
| outside the listed functions | 0.0% |

Reading it:

- **Part of the Pion CPU in this phase is the benchmark's own work, not `quic`.** Each echo is
  compared byte by byte with `pattern(id)` (a 1000-byte loop, regenerated per echo), and the phase
  ends with a SHA-256 over all the patterns (10 MB; 100 MB in the CPU run). The Rust twin does the
  same work inside its timed phase. The SHA-256 row (22.6%) is almost all that final digest:
  `compress` is `crypto_accel`'s portable C block function (its SHA-NI kernel never shows up, so
  this CPU has no SHA extensions; the Rust `sha2` crate also runs its software path here). The
  driver row (14.5%) holds the checking loops together with the driver's own socket receive and
  send loops (`drain`, `send_datagram`), which are I/O work every QUIC user has.
- **RC traffic is the largest compiler-side cost: 779 RC operations per echo, 13.9% of the
  CPU**. Of the 333.4 attributed to listed functions, 176.8 (53%; 23% of all 778.7) are in
  `make_packet` / `seal_packet` / `receive_on`, passing borrowed `Bytes` and struct fields down to the AEAD and header-protection wrappers:
  [AFK-surf/pion#811](https://github.com/AFK-surf/pion/issues/811) (no RC inc/dec on borrowed
  arguments and field loads).
- **Allocation:** 59 heap objects and 23 payload buffers per echo, 3.6% of the CPU in the
  allocator itself plus the matching `pion_destroy` / `pion_rc_dec` work. 3.25 of the objects are
  boxed scalar `Result` / `Option` / tuple returns:
  [AFK-surf/pion#813](https://github.com/AFK-surf/pion/issues/813). 30 of the 59 come from outside
  `quic`: this benchmark's driver (17.2) and `udp::RecvBuffers::meta` (8.0, one metadata record
  per received datagram).
- `StringBuilder::write_bytes` ([AFK-surf/pion#812](https://github.com/AFK-surf/pion/issues/812))
  takes no samples here: `tls13` 0.6.4 already encodes with block copies.

### Per handshake (`quic-hs`: one full QUIC + TLS 1.3 handshake, client and server)

| measure | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| managed heap objects | 2,894 (154,008 B) | 3,032 (161,008 B) |
| … attributed to listed functions / outside them | 2,885.9 / 8.1 | 3,016.9 / 15.1 |
| payload (backing) allocations | 1,087 | 1,145 |
| RC operations | 14,346 | 15,354 |
| … attributed to listed functions / outside them | 9,339.3 / 5,006.7 | 9,803.3 / 5,550.7 |
| boxed scalar `Result` / `Option` / tuples (#813) | 198 | 221 |

Per-package heap objects (X25519, listed functions): `quic` 1,186, `tls13` 582, `asn1` 522
(certificate parsing), `crypto_accel` 317, driver 134 (the per-connection endpoint and sockets),
`udp` 86, `crypto` 60. Top RC sites: `quic::PacketKeys::wipe` 1,088 and `KeyDirection::wipe` 362
(zeroing retired keys), `hkdf_sha256_expand_accel` 912 and `hkdf_expand_label` 432,
`make_packet` 548, `asn1::parse_x509_der_with_limits` 378.

| CPU class (Pion process, `quic-hs`) | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| Curve25519: X25519 key share + Ed25519 sign / verify (C) | 34.7% | 26.7% |
| SHA-256 / HMAC / HKDF (C) | 21.1% | 26.7% |
| RC `pion_rc_inc` / `pion_rc_dec` / `pion_destroy` (#811) | 12.0% | 10.2% |
| kernel / libc / `udp` bridge | 10.9% | 8.0% |
| ML-KEM-768 (C) | — | 10.6% |
| `quic` + `tls13` + `crypto` + `asn1` Pion code | 9.4% | 7.2% |
| allocator | 4.5% | 3.9% |
| other (AES-GCM, runtime, driver, `udp`, `crypto_accel` Pion code) | 5.3% | 5.0% |
| outside the listed functions | 2.0% | 1.8% |

Reading it:

- **57–65% of the Pion handshake CPU is C crypto kernels in `crypto_accel`** (Curve25519,
  SHA-256, ML-KEM, AES-GCM); the Rust side's `aws-lc` kernels are assembly. This points at the
  libraries more than at code generation; the profiles alone do not say how fast the same
  operations are on the Rust side.
- **SHA-256 grows from 21% to 27% with the 2.3 KB larger X25519MLKEM768 key shares**: `tls13`
  (`ByteBuf::hash`, `transcript_hash`) hashes the whole transcript from the start every time it
  needs `Hash(transcript)`, four to five times per side, instead of forking a running hash; on a
  CPU without SHA extensions this runs through the portable C block function.
- RC traffic (#811) is 10–12% and the allocator 4–5%; boxed scalar returns (#813) are 198 and 221
  of the 2,894 and 3,032 heap objects.

### `AFK-surf/pion` `974cc451` → `46d9a29d`: A/B

`46d9a29d` is 13 commits after the pinned `974cc451`. Those that change generated programs are
#809 (`Bytes` of up to 464 B stored inline in one allocation, the change this A/B is about) and,
smaller, weak `.rodata` string literals, weak `vmap` / `int_to_str_radix` helpers and
`pion_rt_trim()`; the rest are compiler-speed, standard-library and CI changes. So this compares
the two compilers, not #809 alone. Same VM, same `shell_e2e` sources and packages, compiled once
with each (`pionc` built from its seed); `bench_compare.py` with three implementations,
1 warm-up + 9 alternating rounds, run on both VMs of this revision. The tables above and this
repository's CI stay on `974cc451`.

| phase (medians) | `974cc451` | `46d9a29d` | change | other run: `974cc451` → `46d9a29d` |
| --- | ---: | ---: | ---: | ---: |
| 10,000 DATAGRAM echoes | 189.40 ms | 198.27 ms | +4.7% | 200.74 → 185.02 ms (−7.8%) |
| 256 KiB echo stream | 73.65 ms | 73.60 ms | −0.1% | 73.52 → 73.25 ms (−0.4%) |
| 200 handshakes, X25519 | 161.97 ms | 159.43 ms | −1.6% | 158.93 → 157.19 ms (−1.1%) |
| 200 handshakes, X25519MLKEM768 | 237.18 ms | 233.34 ms | −1.6% | 232.22 → 230.71 ms (−0.7%) |
| 16 MiB upload, X25519 | 148.47 ms | 148.19 ms | −0.2% | 146.44 → 147.29 ms (+0.6%) |
| 16 MiB upload, X25519MLKEM768 | 149.53 ms | 148.23 ms | −0.9% | 147.73 → 147.80 ms (+0.0%) |
| 2,048 relay messages (32 MiB) | 284.28 ms | 284.49 ms | +0.1% | 286.81 → 288.23 ms (+0.5%) |
| stripped executable | 2,088.5 KB | 2,084.5 KB | −4.0 KB | 2,088.5 → 2,080.5 KB |

- **No wall-clock gain is established.** The DATAGRAM phase moved −7.8% in one run and +4.7% in
  the other, the same size as the run-to-run spread; the handshakes are 0.7–1.6% faster in both
  runs; the uploads, the echo stream and the relay pipeline are within noise.
- **The allocation change is exact:** per DATAGRAM echo, `46d9a29d` cuts the payload allocations
  from 23.3 to 17.2 (−26%); the heap objects (59.0 → 59.1) and the RC operations (778.7 → 779.3)
  are essentially unchanged.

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

- **Binary size:** Pion's stripped executable is 2.04 MiB against 7.14 MiB (71% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Peak RSS:** 5.0–10.7 MiB for Pion against 6.9–12.2 MiB for Rust; Pion is lower on six of
  the seven workloads and 0.3 MiB higher on the relay pipeline.
- **Process start-up:** Pion needs 0.03–5.45 ms before the first handshake byte, Rust
  51.1–53.7 ms, almost all of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state:** at parity on the zstd-heavy phases (upload 0.97x, relay 1.01x); Rust is ahead
  on the QUIC datagram path (0.63x; part of it is the benchmark's own checking, done on both
  sides) and the echo stream (0.91x). One handshake in a fresh process is at 0.98x–1.00x
  (X25519) and 0.87x (X25519MLKEM768); repeated in one process, 0.74x and 0.66x. The handshake
  profile is dominated by `crypto_accel`'s C kernels and the transcript re-hashing in `tls13`; on
  the datagram path RC traffic (#811) is the largest compiler-side item.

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
