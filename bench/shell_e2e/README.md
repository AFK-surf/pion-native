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
  both groups, and 0 in the benchmark configuration (same two logs in this revision's evidence).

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
(system libzstd 1.5.5, libopus 1.4, SQLite 3.45.1), otherwise idle (1-minute load average 0.98
before the measured rounds and 1.50 after; `run_bench.sh` with `MAX_LOAD=1.0` refuses to start
at or above 1.0). `pionc` at `AFK-surf/pion@974cc451` (`--release`), the Rust twin with rustc
1.100.1 `--release` and fat LTO. Both sides use the same system SQLite; Pion uses the system
libzstd and decodes Opus with the system C `libopus`, Rust uses its bundled libzstd 1.6.0 and
`opus-rs`. 1 warm-up + 9 alternating rounds; medians across rounds; every run's stdout is
byte-identical across the two sides (SHA-256 checked on every run). Ratios are Rust time (or size)
divided by Pion's: above 1.00x means Pion is faster or smaller, below 1.00x that Rust is.

The previous revision of this table (Wave 7) ran on the same kind of VM (same CPU model and
count, same kernel and libraries) with the same compiler, the same Rust twin and the same
packages except `tls13` 0.6.4, `crypto_accel` 0.1.6 and `crypto` 0.8.2; its ratios are quoted
below as "before". This revision changes only those three packages: `tls13` 0.6.5 keeps a
running SHA-256 transcript (`crypto_accel::Sha256Accel`) and reads its digest without consuming
the hasher, instead of hashing the whole transcript again each time it needs `Hash(transcript)`
(hasher clones serve only `hash_with`, used by ECH, and the software / SHA-384 path). Two full Wave 7 runs on two fresh
VMs of that kind put the same Pion phase up to 7% apart (10,000 DATAGRAM echoes: 187.7 ms and
201.5 ms), so differences of a few percent between runs are noise.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 156.6 ms | 201.1 ms | 1.28x | 150.0 ms | 199.8 ms | 1.33x | 10.3 MiB | 12.0 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 159.5 ms | 201.2 ms | 1.26x | 152.1 ms | 200.1 ms | 1.32x | 10.4 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 268.5 ms | 240.5 ms | 0.90x | 243.9 ms | 239.4 ms | 0.98x | 6.0 MiB | 7.5 MiB |
| QUIC 200 full handshakes, X25519 | 177.0 ms | 187.4 ms | 1.06x | 175.8 ms | 186.2 ms | 1.06x | 5.0 MiB | 7.0 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 231.5 ms | 224.4 ms | 0.97x | 230.4 ms | 223.2 ms | 0.97x | 5.0 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 293.5 ms | 291.6 ms | 0.99x | 292.3 ms | 290.2 ms | 0.99x | 10.7 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 445.9 ms | 464.3 ms | 1.04x | 106.6 ms | 119.7 ms | 1.12x | 7.7 MiB | 8.1 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,152 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on six of the seven workloads and 0.3 MiB
higher on the relay pipeline.

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion | 2,380.9 KB (2.33 MiB) | **2,088.5 KB (2.04 MiB)** |
| Rust `--release`, fat LTO | 7,921.0 KB (7.74 MiB) | 7,312.5 KB (7.14 MiB) |

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy, 51.1–53.5 ms on
this host; the twin does that draw in `setup` (`warm_rng`), before the first handshake byte. The
Pion side has no such cost **because this benchmark gives it a deterministic counter as its
entropy source** (so runs are reproducible), not because it seeds a CSPRNG faster: its whole
`setup` is 0.03–5.52 ms. That one-time 51 ms is also why 200 X25519 handshakes come out at 1.06x
for the whole process while the handshakes themselves run at 0.77x. Read the phases below for the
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
| QUIC + zstd upload, X25519 | setup | 5.49 ms | 53.46 ms | 9.74x | 9.81x |
| | handshake | 1.00 ms | 1.04 ms | **1.05x** | 0.98x |
| | 16 MiB upload | 146.17 ms | 143.32 ms | **0.98x** | 0.97x |
| QUIC + zstd upload, X25519MLKEM768 | setup | 5.52 ms | 53.40 ms | 9.68x | 9.88x |
| | handshake | 1.32 ms | 1.26 ms | **0.96x** | 0.87x |
| | 16 MiB upload | 149.10 ms | 143.43 ms | **0.96x** | 0.97x |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.22 ms | 51.35 ms | 238x | 240x |
| | handshake | 0.99 ms | 1.04 ms | 1.05x | 1.00x |
| | 10,000 DATAGRAM echoes | 189.84 ms | 118.43 ms | **0.62x** | 0.63x |
| | 256 KiB echo stream | 73.70 ms | 66.34 ms | **0.90x** | 0.91x |
| QUIC 200 full handshakes, X25519 | setup | 0.03 ms | 51.24 ms | — | — |
| | 200 handshakes | 155.80 ms | 120.07 ms | **0.77x** | 0.74x |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.03 ms | 51.14 ms | — | — |
| | 200 handshakes | 208.59 ms | 155.93 ms | **0.75x** | 0.66x |
| relay pipeline | setup | 5.38 ms | 2.21 ms | 0.41x | 0.41x |
| | HTTP/1.1 upgrade | 0.08 ms | 0.08 ms | 1.01x | 0.99x |
| | 2,048 relay messages (32 MiB) | 284.12 ms | 285.98 ms | **1.01x** | 1.01x |
| storage + media | netwatch | 0.15 ms | 1.50 ms | 10.09x | 10.30x |
| | fs_ops | 368.70 ms | 369.29 ms | 1.00x | 0.98x |
| | sqlite | 30.25 ms | 30.71 ms | 1.02x | 1.00x |
| | opus (404 packets) | 42.97 ms | 58.50 ms | 1.36x | 1.36x |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.62x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.62x–1.01x (before: 0.63x–1.01x). The
`quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes do.

With the same end point on both sides, one handshake in a fresh process takes 0.99–1.00 ms
(Pion) against 1.04 ms (Rust) with X25519 and 1.32 ms against 1.26 ms with X25519MLKEM768
(Wave 7: 1.04–1.05 ms against 1.03–1.04 ms, and 1.44 ms against 1.25 ms). In `quic-hs`, with
warm caches and the TLS configurations built once, it takes 0.78 ms against 0.60 ms (X25519) and
1.04 ms against 0.78 ms (X25519MLKEM768): Rust still gains more from the warm process than Pion
does.

What the running transcript hash (`tls13` 0.6.5) changed, against Wave 7 on the same kind of VM:

| `quic-hs`, 200 handshakes (medians) | Wave 7 (`tls13` 0.6.4) | this revision (`tls13` 0.6.5) | change | Pion vs Rust |
| --- | ---: | ---: | ---: | ---: |
| X25519 | 161.93 ms (0.81 ms each) | 155.80 ms (0.78 ms each) | −3.8% | 0.74x → 0.77x |
| X25519MLKEM768 | 236.35 ms (1.18 ms each) | 208.59 ms (1.04 ms each) | −11.7% | 0.66x → 0.75x |

The Rust side is unchanged (120.52 → 120.07 ms and 156.03 → 155.93 ms). The X25519MLKEM768 gain
(−27.8 ms over 200 handshakes, 0.14 ms per handshake) is larger than the 7% run-to-run spread
and follows the transcript: its ClientHello and ServerHello carry 2.3 KB more key share, which
`tls13` 0.6.4 hashed again four to five times per side and 0.6.5 hashes once. The X25519 gain
(−3.8%) is the size of the spread and is not claimed on its own. The single handshakes move the
same way (X25519MLKEM768 0.87x → 0.96x), with one handshake per process.

The DATAGRAM echoes (187.73 ms at Wave 7, 189.84 ms here), the uploads, the echo stream and the
relay pipeline do not use the transcript and stay within noise.

Notes on the storage sub-steps:

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 106.6 ms (Pion) and
  119.7 ms (Rust) of CPU against about 450 ms of wall time, and both sides make the same system
  calls. Read 1.00x as disk latency, not code speed.
- `netwatch` 10.09x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.36x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages.
- `sqlite` 1.02x: both sides drive the same system SQLite (`rusqlite` on the Rust side).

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
  `quic-hs <group> 3000`, 2,855–3,952 samples at 1 ms), because `--profile=rc` compiles RC
  operations out of line. The denominator is every sample of the process minus the profiler's own
  frames (`pion_prof_*`, 8–13% of the samples); samples of functions outside the listed 200 are a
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
| managed heap objects | 59.1 (3,222 B) |
| payload (backing) allocations | 23.3 |
| RC operations | 780.5 (360.7 inc + 419.8 dec) |
| boxed scalar results (`alloc:scalar_tuple` 2.05 + `alloc:option` 1.21) | 3.26 |

Attribution: of the 59.1 heap objects, 59.1 fall in listed functions; of the 780.5 RC
operations, 336.0 do and 444.5 are outside the listed functions or have no Pion frame to be
attributed to.

| package (listed functions only) | heap objects | RC ops |
| --- | ---: | ---: |
| `quic` | 29.0 | 281.6 |
| `shell_e2e` (this benchmark's driver) | 17.2 | 48.4 |
| `udp` (this repository) | 13.0 | 6.0 |
| outside the listed functions | 0.0 | 444.5 |

Top functions: heap objects — `drain` (driver) 8.1, `udp::RecvBuffers::meta` 8.0,
`QuicConnection::send_datagram` 6.0, `decode_data_frame_into` 4.0; RC operations —
`QuicConnection::make_packet` 112.4, `seal_packet` 40.7, `receive_on` 24.0, `detect_loss` 19.7,
`drain` 16.0, `ServerSide::turn` 15.1.

| CPU class (Pion process, `quic-dgram`) | share |
| --- | ---: |
| kernel / libc / `udp` bridge (`sendmsg` / `recvmmsg`, unresolved `[external]`) | 23.0% |
| SHA-256 (C `compress`) | 22.8% |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers) | 14.6% |
| benchmark driver Pion code (socket drain and send loops, `pattern`, `ClientSide::on_datagram`, ...) | 13.7% |
| AES-128-GCM seal / open + GHASH (C) | 10.7% |
| `quic` Pion code | 8.6% |
| allocator | 3.3% |
| other | 3.3% |
| outside the listed functions | 0.0% |

Reading it:

- **Part of the Pion CPU in this phase is the benchmark's own work, not `quic`.** Each echo is
  compared byte by byte with `pattern(id)` (a 1000-byte loop, regenerated per echo), and the phase
  ends with a SHA-256 over all the patterns (10 MB; 100 MB in the CPU run). The Rust twin does the
  same work inside its timed phase. The SHA-256 row (22.8%) is almost all that final digest:
  `compress` is `crypto_accel`'s portable C block function (its SHA-NI kernel never shows up, so
  this CPU has no SHA extensions; the Rust `sha2` crate also runs its software path here). The
  driver row (13.7%) holds the checking loops together with the driver's own socket receive and
  send loops (`drain`, `send_datagram`), which are I/O work every QUIC user has.
- **RC traffic is the largest compiler-side cost: 780 RC operations per echo, 14.6% of the
  CPU**. Of the 336.0 attributed to listed functions, 177.1 (53%; 23% of all 780.5) are in
  `make_packet` / `seal_packet` / `receive_on`, passing borrowed `Bytes` and struct fields down to
  the AEAD and header-protection wrappers:
  [AFK-surf/pion#811](https://github.com/AFK-surf/pion/issues/811) (no RC inc/dec on borrowed
  arguments and field loads).
- **Allocation:** 59 heap objects and 23 payload buffers per echo, 3.3% of the CPU in the
  allocator itself plus the matching `pion_destroy` / `pion_rc_dec` work. 3.26 of the objects are
  boxed scalar `Result` / `Option` / tuple returns:
  [AFK-surf/pion#813](https://github.com/AFK-surf/pion/issues/813). 30 of the 59 come from outside
  `quic`: this benchmark's driver (17.2) and `udp` (13.0, of which `udp::RecvBuffers::meta` 8.0,
  one metadata record per received datagram).
- `StringBuilder::write_bytes` ([AFK-surf/pion#812](https://github.com/AFK-surf/pion/issues/812))
  takes no samples here: `tls13` already encodes with block copies.
- None of this path changed with the Wave 8 packages (the transcript is hashed only during the
  handshake): against Wave 7 the per-echo counts moved by at most 1.8 RC operations (778.7 →
  780.5) and 0.1 heap objects (59.0 → 59.1), and the CPU classes by at most 1 percentage point.

### Per handshake (`quic-hs`: one full QUIC + TLS 1.3 handshake, client and server)

Wave 7 (`tls13` 0.6.4, `crypto_accel` 0.1.6, `crypto` 0.8.2) → this revision (`tls13` 0.6.5,
`crypto_accel` 0.1.7, `crypto` 0.8.3), same compiler and VM kind:

| measure | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| managed heap objects | 2,894 → 2,869 (154,008 → 152,880 B) | 3,032 → 3,007 (161,008 → 159,880 B) |
| … attributed to listed functions / outside them | 2,859.9 / 9.1 | 2,990.9 / 16.1 |
| payload (backing) allocations | 1,087 → 1,071 | 1,145 → 1,129 |
| RC operations | 14,346 → 14,353 | 15,354 → 15,361 |
| … attributed to listed functions / outside them | 9,373.3 / 4,979.7 | 9,841.3 / 5,519.7 |
| boxed scalar `Result` / `Option` / tuples (#813) | 198 → 198 | 221 → 221 |

The running hash saves 25 heap objects, 1,128 B and 16 payload buffers per handshake in both
groups (`crypto_accel` 317 → 285 heap objects, `tls13` 582 → 588) and adds 7 RC
operations. Per-package heap objects (X25519, listed functions): `quic` 1,186, `tls13` 588,
`asn1` 522 (certificate parsing), `crypto_accel` 285, driver 134 (the per-connection endpoint and
sockets), `udp` 86, `crypto` 60. Top RC sites (unchanged): `quic::PacketKeys::wipe` 1,088 and
`KeyDirection::wipe` 362 (zeroing retired keys), `hkdf_sha256_expand_accel` 912 and
`hkdf_expand_label` 432, `make_packet` 548, `asn1::parse_x509_der_with_limits` 378.

| CPU class (Pion process, `quic-hs`) | X25519 | X25519MLKEM768 |
| --- | ---: | ---: |
| Curve25519: X25519 key share + Ed25519 sign / verify (C) | 34.7% → 36.3% | 26.7% → 29.7% |
| SHA-256 / HMAC / HKDF (C) | 21.1% → **18.7%** | 26.7% → **17.4%** |
| RC runtime (`pion_rc_inc` / `pion_rc_dec` / `pion_destroy`, including mask helpers; #811) | 12.0% → 11.5% | 10.2% → 10.9% |
| kernel / libc / `udp` bridge | 10.9% → 10.6% | 8.0% → 9.2% |
| ML-KEM-768 (C) | — | 10.6% → 12.0% |
| `quic` + `tls13` + `crypto` + `asn1` Pion code | 9.4% → 10.3% | 7.2% → 8.7% |
| allocator | 4.5% → 5.0% | 3.9% → 4.2% |
| other (AES-GCM, runtime, driver, `udp`, `crypto_accel` Pion code) | 5.3% → 6.3% | 5.0% → 5.0% |
| outside the listed functions | 2.0% → 1.2% | 1.8% → 2.8% |

This revision's CPU run: 3,058 samples for X25519 (311 profiler samples left out, 2,747
counted, 34 outside the listed functions) and 3,952 for X25519MLKEM768 (322 left out, 3,630
counted, 103 outside), 3,000 handshakes each.

Reading it:

- **The SHA-256 share no longer grows with the key-share size.** At Wave 7 it rose from 21% to
  27% with the 2.3 KB larger X25519MLKEM768 key shares, because `tls13` hashed the whole
  transcript from the start every time it needed `Hash(transcript)`. `tls13` 0.6.5 keeps a
  running SHA-256 transcript (`crypto_accel::Sha256Accel`) and reads its digest without
  consuming the hasher, so every transcript byte is hashed once; the share is now 18.7% (X25519) and 17.4% (X25519MLKEM768). In samples, SHA-256 / HMAC /
  HKDF is 515 per 3,000 X25519 handshakes and 633 per 3,000 X25519MLKEM768 handshakes (shares
  of the profiled process, not converted into milliseconds). What remains is the transcript's single pass
  and the key schedule (the HMAC / HKDF calls of `tls13` and of `quic`'s packet-key derivation,
  `hkdf_expand_label` / `hkdf_sha256_expand_accel`), all on `crypto_accel`'s portable C block function `compress`
  (15.5% and 14.8% of the process on its own; this CPU has no SHA extensions). The profile does not
  split `compress` by caller, so how much of it is still the transcript is not given.
  `crypto`'s Pion `sha256_compress_w` takes another 1.0% and 0.7% (in the `crypto` Pion-code
  row).
- **56–60% of the Pion handshake CPU is C crypto kernels in `crypto_accel`** (Curve25519,
  SHA-256, ML-KEM, AES-GCM; 57–65% at Wave 7); the Rust side's `aws-lc` kernels are assembly.
  With less SHA-256, Curve25519 (X25519 and Ed25519) is now the largest row in both groups
  (36.3% and 29.7%) and ML-KEM-768 is 12.0%. This points at the libraries more than at code
  generation; the profiles alone do not say how fast the same operations are on the Rust side.
- RC traffic (#811) is 11–12% and the allocator 4–5%; boxed scalar returns (#813) are 198 and 221
  of the 2,869 and 3,007 heap objects. 1.2% and 2.8% of the samples fall outside the 200 listed
  functions and are counted as such.

### `AFK-surf/pion` `974cc451` → `46d9a29d`: A/B

`46d9a29d` is 13 commits after the pinned `974cc451`. Those that change generated programs are
#809 (`Bytes` of up to 464 B stored inline in one allocation, the change this A/B is about) and,
smaller, weak `.rodata` string literals, weak `vmap` / `int_to_str_radix` helpers and
`pion_rt_trim()`; the rest are compiler-speed, standard-library and CI changes. So this compares
the two compilers, not #809 alone. Same VM, same `shell_e2e` sources and packages, compiled once
with each (`pionc` built from its seed); `bench_compare.py` with three implementations,
1 warm-up + 9 alternating rounds, run on both VMs of the Wave 7 revision, that is with
`tls13` 0.6.4, `crypto_accel` 0.1.6 and `crypto` 0.8.2 (not re-run with this revision's
packages; its handshake rows are therefore Wave 7 figures). The tables above and this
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
- **Peak RSS:** 5.0–10.7 MiB for Pion against 7.0–12.1 MiB for Rust; Pion is lower on six of
  the seven workloads and 0.3 MiB higher on the relay pipeline.
- **Process start-up:** Pion needs 0.03–5.52 ms before the first handshake byte, Rust
  51.1–53.5 ms, almost all of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state:** at parity on the zstd-heavy phases (upload 0.96x–0.98x, relay 1.01x); Rust
  is ahead on the QUIC datagram path (0.62x; part of it is the benchmark's own checking, done on
  both sides) and the echo stream (0.90x).
- **Handshakes:** one handshake in a fresh process is at 1.05x (X25519) and 0.96x
  (X25519MLKEM768); repeated in one process, 0.77x and 0.75x (Wave 7: 0.74x and 0.66x). The
  running transcript hash in `tls13` 0.6.5 cut 200 X25519MLKEM768 handshakes from 236.35 ms to
  208.59 ms (−11.7%) and took SHA-256 from 26.7% to 17.4% of their CPU. The handshake profile is
  now led by `crypto_accel`'s C Curve25519 kernels (30–36%), then SHA-256 / HMAC / HKDF for the
  key schedule (17–19%) and RC traffic (#811, 11–12%); on the datagram path RC traffic is the
  largest compiler-side item.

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
