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
`pion-packages` CI pins; this repository's CI pins `2055c1b7`) that finds its standard library (`PION_SRC` pointing
at that checkout, or an installed `share/pion/std`). `pion/pion.toml` pins every package that tags
at different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE`, and `pion/pion.lock` lists each of its 20 git
packages once. `tls13` 0.6.5, `crypto_accel` 0.1.7 and `crypto` 0.8.3 are tagged at one commit,
and `asn1` is pinned at that commit too; `quic` 0.3.3 and `iroh_endpoint` 0.3.1 are tagged at an
earlier one and take `tls13`, `crypto_accel`, `crypto` and `asn1` from these pins.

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
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused. `netwatch` 0.2: `system_dns_servers()`, every entry a valid IP address (only the verdict is printed: the servers differ per machine). `crypto_accel` 0.1.7: RSA-2048 key generation from a fixed seed (the package's known answer), parsed by `crypto`, an RS256 signature verified and a tampered one refused. `http_client` 0.1 + `std/dial`: two GETs through the pool on real loopback TCP (`dial::tcp_connect_timeout` to a listener in the process, answered with `http1`) must reuse one keep-alive connection (1 dial, 1 accept, 2 sends); eight GETs on an `h2` origin (in memory, answered with `http2`) must run as 8 concurrent streams of 1 connection. `iroh_endpoint` 0.3 multipath (in memory, raw public keys, Disco off): dialed over a custom transport while UDP is down, NAT traversal moves it to a direct UDP path once UDP is up, and it falls back to the custom transport when UDP dies, with a stream arriving whole in each phase. Each line is compared with its exact expected text (`expected_lines` in `protocols.pion`: every count and verdict exact, `#` only for a positive platform-dependent number such as libopus packet bytes); any difference fails the run | Pion only (functional) |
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
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.75x–0.77x and 0.96x–1.05x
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

Linux x86_64: a dedicated cloud VM, Intel Xeon @ 2.20 GHz (12 CPUs), kernel 6.6, Ubuntu 24.04
(system libzstd 1.5.5, libopus 1.4, SQLite 3.45.1), otherwise idle (1-minute load average 0.95
before the measured rounds and 1.62 after; `bench_compare.py --max-load 1.0`, as `run_bench.sh`
with `MAX_LOAD=1.0` passes it, refuses to start at or above 1.0). `pionc` at
`AFK-surf/pion@2055c1b7` (`--release`), the Rust twin with rustc 1.100.1 `--release` and fat LTO.
Both sides use the same system SQLite; Pion uses the system libzstd and decodes Opus with the
system C `libopus`, Rust uses its bundled libzstd 1.6.0 and `opus-rs`. 1 warm-up + 9 alternating
rounds; medians across rounds; every run's stdout is byte-identical across the implementations
(SHA-256 checked on every run). Ratios are Rust time (or size) divided by Pion's: above 1.00x
means Pion is faster or smaller, below 1.00x that Rust is.

The same run also measured the same Pion program built with the previous pinned compiler,
`AFK-surf/pion@974cc451`, as a third implementation in the same alternating rounds (each
compiler bootstrapped from its own seed, same sources and packages); its ratios are quoted below
as "before", and the compiler change is described in
[`974cc451` → `2055c1b7`](#afk-surfpion-974cc451--2055c1b7-ab). Those `974cc451` figures agree
with the previous revision of this table (Wave 8, another VM of the same kind with the same
compiler, Rust twin and packages): 10,000 DATAGRAM echoes 190.15 ms against 189.84 ms, 200
handshakes 156.36 / 208.73 ms against 155.80 / 208.59 ms, every steady-state ratio within 0.01x.
Two full Wave 7 runs on two fresh VMs of that kind put the same Pion phase up to 7% apart
(10,000 DATAGRAM echoes: 187.7 ms and 201.5 ms), so differences of a few percent between runs on
different VMs are noise; the "before" column here comes from the same VM and the same rounds.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 156.1 ms | 201.9 ms | 1.29x | 149.5 ms | 200.8 ms | 1.34x | 10.4 MiB | 12.0 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 156.2 ms | 202.7 ms | 1.30x | 148.7 ms | 201.5 ms | 1.36x | 10.4 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 258.6 ms | 241.5 ms | 0.93x | 234.0 ms | 240.4 ms | 1.03x | 6.0 MiB | 7.4 MiB |
| QUIC 200 full handshakes, X25519 | 168.8 ms | 189.2 ms | 1.12x | 167.7 ms | 188.0 ms | 1.12x | 4.9 MiB | 7.0 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 218.6 ms | 224.5 ms | 1.03x | 217.5 ms | 223.3 ms | 1.03x | 5.0 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 291.1 ms | 292.2 ms | 1.00x | 289.9 ms | 291.0 ms | 1.00x | 10.7 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 424.2 ms | 434.0 ms | 1.02x | 104.8 ms | 119.1 ms | 1.14x | 7.6 MiB | 8.2 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,280 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on six of the seven workloads and 0.3 MiB
higher on the relay pipeline. With `974cc451` the whole-process wall times were 156.7, 159.1,
268.9, 177.7, 231.6, 293.2 and 425.5 ms (same order), and the peak RSS the same to within
0.13 MiB.

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion (`2055c1b7`) | 2,439.3 KB (2.38 MiB) | **2,024.5 KB (1.98 MiB)** |
| Pion (`974cc451`, before) | 2,380.9 KB (2.33 MiB) | 2,088.5 KB (2.04 MiB) |
| Rust `--release`, fat LTO | 7,921.0 KB (7.74 MiB) | 7,312.5 KB (7.14 MiB) |

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.2–53.9 ms on this host (the rest is the sockets, the TLS configurations, the server endpoint and the corpus). The
Pion side has no such cost **because this benchmark gives it a deterministic counter as its
entropy source** (so runs are reproducible), not because it seeds a CSPRNG faster: its whole
`setup` is 0.02–4.37 ms. That one-time 51 ms is also why 200 X25519 handshakes come out at 1.12x
for the whole process while the handshakes themselves run at 0.82x. Read the phases below for the
steady state.

### Phase by phase

Each program times its own phases with a monotonic clock and prints them on stderr; the table
gives the medians across the 9 rounds. `setup` is everything before the first handshake byte
(sockets, both TLS configurations, the server endpoint, the corpus; for the relay pipeline the
corpus, keys and codec state), `handshake` runs from the client's start to `HandshakeConfirmed`
(for the relay pipeline: the HTTP/1.1 upgrade), and the rest is steady state. Every phase listed
is required in every run (`bench_compare.py` aborts otherwise), and the report lists, for the
`quic-stream` and `quic-dgram` workloads, the largest number of datagrams any measured round
resent (0 for every implementation in each of them here; `quic-hs` does not report it).

| workload | phase | Pion | Rust | Pion vs Rust | before (`974cc451`) |
| --- | --- | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 4.37 ms | 53.78 ms | 12.31x | 9.81x |
| | handshake | 0.97 ms | 1.06 ms | 1.09x | 1.05x |
| | 16 MiB upload | 146.66 ms | 143.62 ms | **0.98x** | 0.98x |
| QUIC + zstd upload, X25519MLKEM768 | setup | 4.28 ms | 53.90 ms | 12.59x | 9.77x |
| | handshake | 1.23 ms | 1.29 ms | 1.05x | 1.00x |
| | 16 MiB upload | 147.20 ms | 144.26 ms | **0.98x** | 0.97x |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.20 ms | 51.33 ms | 255x | 239x |
| | handshake | 0.96 ms | 1.05 ms | 1.10x | 1.06x |
| | 10,000 DATAGRAM echoes | 180.46 ms | 119.82 ms | **0.66x** | 0.63x |
| | 256 KiB echo stream | 73.25 ms | 66.48 ms | **0.91x** | 0.90x |
| QUIC 200 full handshakes, X25519 | setup | 0.02 ms | 51.21 ms | — | — |
| | 200 handshakes | 148.61 ms | 121.89 ms | **0.82x** | 0.78x |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.02 ms | 51.23 ms | — | — |
| | 200 handshakes | 197.12 ms | 156.25 ms | **0.79x** | 0.75x |
| relay pipeline | setup | 4.28 ms | 2.22 ms | 0.52x | 0.41x |
| | HTTP/1.1 upgrade | 0.08 ms | 0.08 ms | 1.05x | 1.04x |
| | 2,048 relay messages (32 MiB) | 283.03 ms | 286.89 ms | **1.01x** | 1.01x |
| storage + media | netwatch | 0.15 ms | 1.49 ms | 10.16x | 10.34x |
| | fs_ops | 348.68 ms | 340.79 ms | 0.98x | 0.97x |
| | sqlite | 28.66 ms | 29.43 ms | 1.03x | 1.00x |
| | opus (404 packets) | 42.96 ms | 58.46 ms | 1.36x | 1.36x |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.66x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.66x–1.01x (before: 0.63x–1.01x). The
`quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes do.

With the same end point on both sides, one handshake in a fresh process takes 0.96–0.97 ms
(Pion) against 1.05–1.06 ms (Rust) with X25519 and 1.23 ms against 1.29 ms with X25519MLKEM768
(`974cc451`: 0.99–1.02 ms and 1.30 ms). In `quic-hs`, with warm caches and the TLS
configurations built once, it takes 0.74 ms against 0.61 ms (X25519) and 0.99 ms against
0.78 ms (X25519MLKEM768): Rust still gains more from the warm process than Pion does.

What the running transcript hash (`tls13` 0.6.5) changed at the previous revision (Wave 8),
against Wave 7, both on the same kind of VM with `974cc451`:

| `quic-hs`, 200 handshakes (medians) | Wave 7 (`tls13` 0.6.4) | Wave 8 (`tls13` 0.6.5) | change | Pion vs Rust |
| --- | ---: | ---: | ---: | ---: |
| X25519 | 161.93 ms (0.81 ms each) | 155.80 ms (0.78 ms each) | −3.8% | 0.74x → 0.77x |
| X25519MLKEM768 | 236.35 ms (1.18 ms each) | 208.59 ms (1.04 ms each) | −11.7% | 0.66x → 0.75x |

The Rust side was unchanged (120.52 → 120.07 ms and 156.03 → 155.93 ms). The X25519MLKEM768 gain
(−27.8 ms over 200 handshakes, 0.14 ms per handshake) is larger than the 7% run-to-run spread
and follows the transcript: its ClientHello and ServerHello carry 2.3 KB more key share, which
`tls13` 0.6.4 hashed again four to five times per side and 0.6.5 hashes once. The X25519 gain
(−3.8%) is the size of the spread and is not claimed on its own. The single handshakes moved the
same way (X25519MLKEM768 0.87x → 0.96x), with one handshake per process. The DATAGRAM echoes,
the uploads, the echo stream and the relay pipeline do not use the transcript and stayed within
noise.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 104.8 ms (Pion) and
  119.1 ms (Rust) of CPU against about 425–435 ms of wall time, and both sides make the same
  system calls. Read 0.98x as disk latency, not code speed.
- `netwatch` 10.16x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.36x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages.
- `sqlite` 1.03x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

## Where the Pion time goes (function-level attribution)

`pionc run --release --profile=...` on the same VM as the tables above, same packages, once with
each compiler (`974cc451` → `2055c1b7`; the `974cc451` figures agree with the Wave 8 ones to
within 0.7 RC operations and 0.03 heap objects per DATAGRAM echo, and exactly per handshake).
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
  `quic-hs <group> 3000`, 2,657–3,956 samples at 1 ms), because `--profile=rc` compiles RC
  operations out of line. The denominator is every sample of the process minus the profiler's own
  frames (`pion_prof_*`, 7–12% of the samples); samples of functions outside the listed 200 are a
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

| measure | `974cc451` | `2055c1b7` | change |
| --- | ---: | ---: | ---: |
| managed heap objects | 59.13 (3,221 B) | 57.82 (3,214 B) | −2.2% |
| payload (backing) allocations | 23.32 | 17.08 | **−26.8%** |
| RC operations | 779.86 (360.4 inc + 419.5 dec) | 535.71 (238.9 inc + 296.8 dec) | **−31.3%** |
| … attributed to listed functions / outside them | 332.56 / 447.30 | 308.11 / 227.60 | |
| boxed scalar results (`alloc:scalar_tuple` + `alloc:option`) | 3.26 (2.05 + 1.21) | 2.21 (2.04 + 0.17) | −32% |

With both compilers, less than 0.01 heap objects per echo fall outside the listed functions.

| package (listed functions only, `2055c1b7`) | heap objects | RC ops |
| --- | ---: | ---: |
| `quic` | 27.68 (was 28.97) | 253.81 (was 278.21) |
| `shell_e2e` (this benchmark's driver) | 17.14 | 48.31 |
| `udp` (this repository) | 13.00 | 6.00 |
| outside the listed functions | <0.01 | 227.60 (was 447.30) |

Each row is rounded on its own, so the RC rows add up to 0.01 more than the attributed total above.

Top functions (`2055c1b7`): heap objects — `drain` (driver) 8.09, `udp::RecvBuffers::meta`
8.00, `QuicConnection::send_datagram` 6.00, `decode_data_frame_into` 4.00 (`drain` was 8.10, the others unchanged); RC
operations — `QuicConnection::make_packet` 111.75 (was 112.35), `receive_on` 24.01 (24.01),
`detect_loss` 19.47 (19.94), `seal_packet` 16.25 (40.68), `drain` 16.00 (16.00),
`ServerSide::turn` 15.09 (15.10), `PacketSpace::take` 11.02 (6.50).

| CPU class (Pion process, `quic-dgram`) | `974cc451` | `2055c1b7` |
| --- | ---: | ---: |
| kernel / libc / `udp` bridge (`sendmsg` / `recvmmsg`, unresolved `[external]`) | 23.2% | 32.0% |
| SHA-256 / HMAC / HKDF (C; `compress` alone 21.5% and 22.9%) | 21.7% | 23.1% |
| benchmark driver Pion code (socket drain and send loops, `pattern`, `ClientSide::on_datagram`, ...) | 15.1% | 14.7% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers) | 14.1% | **9.2%** |
| AES-128-GCM seal / open + GHASH (C) | 11.8% | 8.8% |
| `quic` Pion code | 7.6% | 5.9% |
| allocator | 3.2% | 2.9% |
| other (runtime, `udp` / `crypto_accel` / `crypto` Pion code) | 3.2% | 3.5% |
| outside the listed functions | 0.0% | 0.0% |

The CPU runs counted 2,516 (`974cc451`) and 2,403 (`2055c1b7`) samples for 100,000 echoes
(2,894 ms and 2,688 ms of wall time, profiler included).

Reading it:

- **Part of the Pion CPU in this phase is the benchmark's own work, not `quic`.** Each echo is
  compared byte by byte with `pattern(id)` (a 1000-byte loop, regenerated per echo), and the phase
  ends with a SHA-256 over all the patterns (10 MB; 100 MB in the CPU run). The Rust twin does the
  same work inside its timed phase. The SHA-256 row is almost all that final digest: `compress` is
  `crypto_accel`'s portable C block function (its SHA-NI kernel never shows up, so this CPU has no
  SHA extensions; the Rust `sha2` crate also runs its software path here). The driver row holds
  the checking loops together with the driver's own socket receive and send loops (`drain`,
  `send_datagram`), which are I/O work every QUIC user has.
- **RC traffic fell by 244 operations per echo (−31%) and from 14.1% to 9.2% of the CPU**
  ([AFK-surf/pion#811](https://github.com/AFK-surf/pion/issues/811): `mut` arguments passed in
  place, no RC on forwarded borrows). Most of the drop (219.7 of 244.2) is in operations the
  profiler cannot attribute to a listed function; among the listed ones, `seal_packet` went from
  40.68 to 16.25. **`QuicConnection::make_packet` is unchanged at 112 per echo and is now 36% of
  the attributed RC operations**; `PacketSpace::take` went up from 6.50 to 11.02. Those two are
  what #811 does not cover yet.
- **Allocation:** payload buffers fell from 23.3 to 17.1 per echo (#809: `Bytes` of up to 464 B
  stored inline in their object); heap objects barely moved (59.1 → 57.8). Boxed `Option`
  returns fell from 1.21 to 0.17 per echo
  ([AFK-surf/pion#813](https://github.com/AFK-surf/pion/issues/813)), while boxed scalar tuples
  (`alloc:scalar_tuple`, 2.05 → 2.04) are untouched and are now 92% of the boxed scalar results.
  30 of the 58 objects come from outside `quic`: this benchmark's driver (17.1) and `udp` (13.0, of
  which `udp::RecvBuffers::meta` 8.0, one metadata record per received datagram).
- The kernel / `udp` row went up in samples too (583 → 769), not only in share; the profile does
  not say why (unresolved `[external]` frames), and the wall-clock phase got faster (190.15 →
  180.46 ms), so it is reported here and not explained.
- `StringBuilder::write_bytes` ([AFK-surf/pion#812](https://github.com/AFK-surf/pion/issues/812))
  takes no samples here: `tls13` already encodes with block copies.

### Per handshake (`quic-hs`: one full QUIC + TLS 1.3 handshake, client and server)

`974cc451` → `2055c1b7`, same VM, same packages (`tls13` 0.6.5, `crypto_accel` 0.1.7,
`crypto` 0.8.3):

| measure | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| managed heap objects | 2,869 → 2,828 (152,880 → 197,880 B) | 3,007 → 2,963 (159,880 → 203,016 B) |
| … attributed to listed functions / outside them | 2,859.9 / 9.1 → 2,821.9 / 6.1 | 2,990.9 / 16.1 → 2,949.9 / 13.1 |
| payload (backing) allocations | 1,071 → **208** (−80.6%) | 1,129 → **266** (−76.4%) |
| RC operations | 14,353 → **9,540** (−33.5%) | 15,361 → **10,165** (−33.8%) |
| … attributed to listed functions / outside them | 9,373.3 / 4,979.7 → 7,710.3 / 1,829.7 | 9,841.3 / 5,519.7 → 8,133.3 / 2,031.7 |
| boxed scalar `Result` / `Option` / tuples (#813) | 198 → 157 | 221 → 177 |
| … of which `alloc:scalar_tuple` | 118 → 118 | 138 → 138 |

- **Managed bytes went up 27–29%:** with #809, `Bytes` of up to 464 B are stored inline in their
  object, so their payload bytes are counted as managed bytes; per handshake there are 863 fewer
  separate payload allocations in both groups. Peak RSS is 4.9–5.0 MiB (`974cc451`: 5.0 MiB).
- Boxed `Result` returns fell from 64 to 26 (X25519) and 66 to 26 (X25519MLKEM768), boxed
  `Option` from 16 to 13 and 17 to 13; boxed scalar tuples did not move.
- Per-package heap objects (X25519, listed functions): `quic` 1,183, `tls13` 553 (was 588),
  `asn1` 522 (certificate parsing), `crypto_accel` 285, driver 134 (the per-connection endpoint
  and sockets), `udp` 86, `crypto` 60. RC operations per package: `quic` 5,559 → 3,968, `tls13`
  1,539 → 1,467, `asn1` 1,348 and the driver 759 unchanged.
- Top RC sites: `quic::PacketKeys::wipe` 1,088 → 736 and `KeyDirection::wipe` 362 → 234
  (zeroing retired keys), `hkdf_sha256_expand_accel` 912 → 336 and `hkdf_expand_label`
  432 → 240; unchanged: `make_packet` 548 (640 with X25519MLKEM768), the driver's
  `run_handshakes` 412, `asn1::parse_x509_der_with_limits` 378, `decode_header_at` 280,
  `DerReader::read_sequence` 270.

| CPU class (Pion process, `quic-hs`) | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| Curve25519: X25519 key share + Ed25519 sign / verify (C) | 35.6% → 37.0% | 31.8% → 30.0% |
| SHA-256 / HMAC / HKDF (C) | 20.3% → 20.5% | 17.5% → 18.5% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers; #811) | 13.0% → **11.2%** | 10.1% → 10.2% |
| kernel / libc / `udp` bridge | 10.5% → 9.5% | 8.6% → 9.6% |
| ML-KEM-768 (C) | — | 11.4% → 10.6% |
| `quic` + `tls13` + `crypto` + `asn1` Pion code | 9.6% → 10.3% | 8.3% → 8.9% |
| allocator | 4.5% → 4.2% | 4.8% → 3.6% |
| other (AES-GCM, runtime, driver, `udp`, `crypto_accel` Pion code) | 4.9% → 6.0% | 5.4% → 5.9% |
| outside the listed functions | 1.6% → 1.3% | 2.1% → 2.7% |

The `2055c1b7` CPU runs: 2,875 samples for X25519 (241 profiler samples left out, 2,634
counted, 35 outside the listed functions; `974cc451`: 3,113, 311, 2,802, 44) and 3,700 for
X25519MLKEM768 (280 left out, 3,420 counted, 92 outside; `974cc451`: 3,956, 335, 3,621, 76),
3,000 handshakes each.

Reading it:

- **A third fewer RC operations moved the RC share less than on the datagram path** (13.0% →
  11.2% and 10.1% → 10.2%): `pion_destroy` (3.9% → 4.5% of the X25519 process) and
  `pion_alloc_uninit` (2.9% → 3.5%) now take a larger part of the RC and allocator rows, because
  the objects themselves are still created and destroyed. The 200 handshakes got 5.0% and 5.6%
  faster in the head-to-head run.
- **59–61% of the Pion handshake CPU is C crypto kernels in `crypto_accel`** (Curve25519,
  SHA-256, ML-KEM, AES-GCM); the Rust side's `aws-lc` kernels are assembly. Curve25519 (X25519
  and Ed25519) is the largest row in both groups (37.0% and 30.0%), then SHA-256 / HMAC / HKDF
  for the transcript's single pass and the key schedule (540 and 633 samples per 3,000
  handshakes, almost all in `crypto_accel`'s portable C block function `compress`, 17.0% and
  15.6% of the process; this CPU has no SHA extensions). This points at the libraries more than
  at code generation; the profiles alone do not say how fast the same operations are on the Rust
  side.

### `AFK-surf/pion` `974cc451` → `2055c1b7`: A/B

`2055c1b7` is 21 commits after `974cc451`. Those that change generated programs are #809
(`Bytes` of up to 464 B stored inline in one allocation), #811 (`mut` arguments passed in place,
no RC on forwarded borrows), #812 (`StringBuilder::write_bytes` as one bulk copy), #813 (boxed
`Option` returned through a hidden result pointer, scalar `Result` / `Option` locals kept on the
stack) and, smaller, weak `.rodata` string literals, weak `vmap` / `int_to_str_radix` helpers and
`pion_rt_trim()`; #818 and the rest speed up the compiler itself or change the standard library
and CI. Same VM, same `shell_e2e` sources and packages, each compiler bootstrapped from its own
seed; the medians are those of the tables above (one `bench_compare.py` run with three
implementations, 1 warm-up + 9 alternating rounds).

| phase (medians) | `974cc451` | `2055c1b7` | change |
| --- | ---: | ---: | ---: |
| 10,000 DATAGRAM echoes | 190.15 ms | 180.46 ms | **−5.1%** |
| 256 KiB echo stream | 73.82 ms | 73.25 ms | −0.8% |
| 200 handshakes, X25519 | 156.36 ms | 148.61 ms | **−5.0%** |
| 200 handshakes, X25519MLKEM768 | 208.73 ms | 197.12 ms | **−5.6%** |
| one handshake (fresh process), X25519 / X25519MLKEM768 | 1.02 / 1.30 ms | 0.97 / 1.23 ms | −4.5% / −4.9% |
| 16 MiB upload, X25519 | 146.13 ms | 146.66 ms | +0.4% |
| 16 MiB upload, X25519MLKEM768 | 148.48 ms | 147.20 ms | −0.9% |
| 2,048 relay messages (32 MiB) | 283.74 ms | 283.03 ms | −0.3% |
| setup, QUIC upload / relay pipeline | 5.48 / 5.40 ms | 4.37 / 4.28 ms | −20% / −21% |
| storage: fs_ops / sqlite / opus | 349.89 / 29.55 / 43.00 ms | 348.68 / 28.66 / 42.96 ms | −0.3% / −3.0% / −0.1% |
| unstripped / stripped executable | 2,438,048 / 2,138,664 B | 2,497,840 / 2,073,128 B | +59,792 B / **−65,536 B** |
| `pionc build --release` of `pion/`, empty build cache (3 alternating runs, median) | 4.501 s (22.48 s CPU, 21.31 s user) | 4.294 s (22.37 s CPU, 21.23 s user) | −4.6% wall |

- **The DATAGRAM echoes and the repeated handshakes are 5–6% faster**, following the
  allocation and RC counts above (per echo: 31% fewer RC operations, 27% fewer payload buffers;
  per handshake: 34% fewer RC operations, 76–81% fewer payload buffers). This is one run, but
  the two compilers alternate in the same rounds on the same VM, so the spread between VMs does
  not enter it; the uploads, the echo stream and the relay pipeline stay within noise. The three
  setups that build the corpus are 1.1–1.2 ms shorter (X25519 upload −1.11 ms, X25519MLKEM768
  upload −1.24 ms, relay pipeline −1.12 ms); the other QUIC setups take 0.02–0.20 ms.
- **Stripped, the executable is 64 KiB smaller** (65,536 B), while the unstripped one is
  59,792 B larger: the increase is entirely in what `strip` removes (not broken down by section
  here).
- **The cold build of this program is 4.6% faster in wall time** with the same CPU time
  (−0.5%, 12 CPUs); the compiler-speed changes matter more on larger builds than on this
  4-second one. The first cold build of each compiler is byte-identical to the benchmarked
  executable.
- **What the new compiler does not cover yet:** `make_packet`'s 112 RC operations per echo (548 /
  640 per handshake), `PacketSpace::take` (6.5 → 11.0 per echo), and boxed scalar tuples
  (`alloc:scalar_tuple`: 2.04 per echo, 118 / 138 per handshake).
- **Code placement is not stable between the two compilers.** On the same VM the `pion-packages`
  `iroh_endpoint` benchmark (9 and 15 alternating rounds) runs its datagram demultiplexer 9% slower
  (241.40 → 263.63 ms for 20,000,000 datagrams) and its mesh router 2.6–2.8% slower with
  `2055c1b7`, while its endpoint transfers (single-path and multipath) and the `quic` package's own
  bulk and DATAGRAM benchmarks run 10–13% faster. The demultiplexer's two hot
  functions are instruction-for-instruction identical in both executables (90 and 376
  instructions, only RIP-relative offsets differ), and their alignment to 16 bytes did not change
  (the classifier starts at 9 modulo 16 and the loop function at 0 in both). What moved is their
  offset within a 64-byte cache line: the classifier from 25 to 57, the loop head from 32 to 48.
  The leading hypothesis, not yet checked with hardware counters, is that this placement, not
  the generated code, explains the 9%. Across the whole executable about 60% of the Pion
  functions (988 of 1,635 and 986 of 1,634 `pion_pkg_*` symbols) do not start on a 16-byte
  boundary, so the placement of small hot loops changes whenever unrelated code before them
  changes size.

An earlier A/B on this page compared `974cc451` with `46d9a29d` (#809 alone, on the Wave 7
packages) and found no wall-clock gain beyond the run-to-run spread, only the payload-allocation
cut (23.3 → 17.2 per echo); this one supersedes it.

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

- **Binary size:** Pion's stripped executable is 1.98 MiB against 7.14 MiB (72% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Peak RSS:** 4.9–10.7 MiB for Pion against 7.0–12.1 MiB for Rust; Pion is lower on six of
  the seven workloads and 0.3 MiB higher on the relay pipeline.
- **Process start-up:** Pion needs 0.02–4.37 ms before the first handshake byte, Rust
  51.2–53.9 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state:** at parity on the zstd-heavy phases (upload 0.98x, relay 1.01x); Rust is ahead
  on the QUIC datagram path (0.66x; part of it is the benchmark's own checking, done on both
  sides) and the echo stream (0.91x).
- **Handshakes:** one handshake in a fresh process is at 1.09x (X25519) and 1.05x
  (X25519MLKEM768); repeated in one process, 0.82x and 0.79x (`974cc451`: 0.78x and 0.75x). The
  handshake profile is led by `crypto_accel`'s C Curve25519 kernels (30–37%), then SHA-256 /
  HMAC / HKDF for the key schedule (18–21%) and RC traffic (#811, 10–11%).
- **Compiler (`974cc451` → `2055c1b7`):** 31–34% fewer RC operations and 27–81% fewer payload
  allocations per unit; the DATAGRAM echoes and the repeated handshakes 5–6% faster; everything
  else within noise; 64 KiB smaller stripped. On the datagram path RC traffic is still the
  largest compiler-side item, led by `make_packet`.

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
