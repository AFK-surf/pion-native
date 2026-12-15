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
`pion-packages` CI pins; this repository's CI pins `ffc7c258`) that finds its standard library (`PION_SRC` pointing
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
both sides they were 0.66x–0.74x and 0.87x–1.00x at Wave 7, and are 0.79x–0.82x and 1.05x–1.12x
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
(system libzstd 1.5.5, libopus 1.4, SQLite 3.45.1), otherwise idle (1-minute load average 0.93
before the measured rounds and 1.31 after; `bench_compare.py --max-load 1.0`, as `run_bench.sh`
with `MAX_LOAD=1.0` passes it, refuses to start at or above 1.0). `pionc` at
`AFK-surf/pion@ffc7c258` (`--release`), the Rust twin with rustc 1.100.1 `--release` and fat LTO.
Both sides use the same system SQLite; Pion uses the system libzstd and decodes Opus with the
system C `libopus`, Rust uses its bundled libzstd 1.6.0 and `opus-rs`. 1 warm-up + 9 alternating
rounds; medians across rounds; every run's stdout is byte-identical across the implementations
(SHA-256 checked on every run). Ratios are Rust time (or size) divided by Pion's: above 1.00x
means Pion is faster or smaller, below 1.00x that Rust is.

The same run also measured the same Pion program built with the previous pinned compiler,
`AFK-surf/pion@2055c1b7`, as a third implementation in the same alternating rounds (each
compiler bootstrapped from its own seed, same sources and packages); its ratios are quoted below
as "before", and the compiler change is described in
[`2055c1b7` → `ffc7c258`](#afk-surfpion-2055c1b7--ffc7c258-ab). Those `2055c1b7` figures agree
with the previous revision of this table (another VM of the same kind with the same compiler,
Rust twin and packages): 10,000 DATAGRAM echoes 181.84 ms against 180.46 ms, 200 handshakes
149.28 / 197.83 ms against 148.61 / 197.12 ms, every steady-state ratio within 0.01x, and the
allocation and RC counts of the profiles below exactly. Two full Wave 7 runs on two fresh VMs of
that kind put the same Pion phase up to 7% apart (10,000 DATAGRAM echoes: 187.7 ms and
201.5 ms), so differences of a few percent between runs on different VMs are noise; the "before"
column here comes from the same VM and the same rounds.

### Whole process

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 155.6 ms | 201.6 ms | 1.30x | 149.2 ms | 200.5 ms | 1.34x | 10.3 MiB | 12.1 MiB |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 155.1 ms | 201.7 ms | 1.30x | 147.9 ms | 200.5 ms | 1.36x | 10.3 MiB | 12.1 MiB |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 254.9 ms | 241.9 ms | 0.95x | 230.5 ms | 240.7 ms | 1.04x | 6.0 MiB | 7.4 MiB |
| QUIC 200 full handshakes, X25519 | 167.6 ms | 188.4 ms | 1.12x | 166.5 ms | 187.2 ms | 1.12x | 4.9 MiB | 6.9 MiB |
| QUIC 200 full handshakes, X25519MLKEM768 | 219.2 ms | 225.4 ms | 1.03x | 218.1 ms | 224.3 ms | 1.03x | 4.9 MiB | 7.1 MiB |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 292.4 ms | 292.7 ms | 1.00x | 291.2 ms | 291.4 ms | 1.00x | 10.7 MiB | 10.4 MiB |
| storage + media (netwatch, fs_ops, sqlite, opus) | 433.5 ms | 446.5 ms | 1.03x | 104.6 ms | 119.1 ms | 1.14x | 7.7 MiB | 8.1 MiB |

Peak RSS is each program's own `ru_maxrss` (medians across rounds), read through `rss_spawn.c`
(on Linux a process keeps its parent's peak RSS across `execve`; the trampoline reads 1,280 KiB
for `/bin/true` on this host). Pion's peak RSS is lower on six of the seven workloads and 0.3 MiB
higher on the relay pipeline. With `2055c1b7` the whole-process wall times were 155.1, 155.5,
259.9, 169.6, 219.5, 292.8 and 433.9 ms (same order), and the peak RSS the same to within
0.125 MiB.

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion (`ffc7c258`) | 2,431.2 KB (2.37 MiB) | **2,016.5 KB (1.97 MiB)** |
| Pion (`2055c1b7`, before) | 2,439.3 KB (2.38 MiB) | 2,024.5 KB (1.98 MiB) |
| Rust `--release`, fat LTO | 7,921.0 KB (7.74 MiB) | 7,312.5 KB (7.14 MiB) |

The Pion executable also carries everything `protocols` runs, which the Rust twin does not
(`http_client` + `http2` + `url`, multipath `iroh_endpoint`, RSA key generation, `mdns`,
`mainline_dht`, `adb_proto`, `updater`, ...). Pion links the system libzstd as a shared library;
the Rust binary links its bundled libzstd statically, so its size includes it.

**The whole-process QUIC wall times overstate Pion.** On the Rust side the first draw from the
TLS provider's RNG in a process seeds the `aws-lc` DRBG from CPU jitter entropy; the twin does
that draw in `setup` (`warm_rng`), before the first handshake byte, and it is most of the Rust
`setup` of 51.3–53.6 ms on this host (the rest is the sockets, the TLS configurations, the server endpoint and the corpus). The
Pion side has no such cost **because this benchmark gives it a deterministic counter as its
entropy source** (so runs are reproducible), not because it seeds a CSPRNG faster: its whole
`setup` is 0.02–4.23 ms. That one-time 51 ms is also why 200 X25519 handshakes come out at 1.12x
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

| workload | phase | Pion | Rust | Pion vs Rust | before (`2055c1b7`) |
| --- | --- | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | setup | 4.23 ms | 53.59 ms | 12.66x | 12.12x |
| | handshake | 0.95 ms | 1.06 ms | 1.12x | 1.10x |
| | 16 MiB upload | 146.46 ms | 143.87 ms | **0.98x** | 0.99x |
| QUIC + zstd upload, X25519MLKEM768 | setup | 4.20 ms | 53.63 ms | 12.76x | 12.15x |
| | handshake | 1.24 ms | 1.30 ms | 1.05x | 1.03x |
| | 16 MiB upload | 145.81 ms | 143.36 ms | **0.98x** | 0.98x |
| QUIC DATAGRAM + rebind + echo (X25519) | setup | 0.21 ms | 51.49 ms | 244x | 245x |
| | handshake | 0.96 ms | 1.08 ms | 1.12x | 1.10x |
| | 10,000 DATAGRAM echoes | 177.03 ms | 119.69 ms | **0.68x** | 0.66x |
| | 256 KiB echo stream | 73.06 ms | 66.79 ms | **0.91x** | 0.91x |
| QUIC 200 full handshakes, X25519 | setup | 0.02 ms | 51.30 ms | — | — |
| | 200 handshakes | 147.72 ms | 121.05 ms | **0.82x** | 0.81x |
| QUIC 200 full handshakes, X25519MLKEM768 | setup | 0.02 ms | 51.33 ms | — | — |
| | 200 handshakes | 197.65 ms | 156.95 ms | **0.79x** | 0.79x |
| relay pipeline | setup | 4.04 ms | 2.24 ms | 0.55x | 0.52x |
| | HTTP/1.1 upgrade | 0.08 ms | 0.09 ms | 1.10x | 1.10x |
| | 2,048 relay messages (32 MiB) | 284.29 ms | 287.04 ms | **1.01x** | 1.01x |
| storage + media | netwatch | 0.14 ms | 1.47 ms | 10.28x | 10.30x |
| | fs_ops | 356.70 ms | 353.05 ms | 0.99x | 0.99x |
| | sqlite | 30.09 ms | 30.39 ms | 1.01x | 1.04x |
| | opus (404 packets) | 42.97 ms | 58.44 ms | 1.36x | 1.36x |

**North-Star steady state (Pion vs Rust, above 1.00x = Pion faster):** worst 0.68x (QUIC
10,000 DATAGRAM echoes); all 5 steady-state phases 0.68x–1.01x (before: 0.66x–1.01x). The
`quic-hs` handshakes are not steady state and stay out of this line, as the single handshakes do.
`bench_compare.py` prints one such line for every implementation other than the baseline.

With the same end point on both sides, one handshake in a fresh process takes 0.95–0.96 ms
(Pion) against 1.06–1.08 ms (Rust) with X25519 and 1.24 ms against 1.30 ms with X25519MLKEM768
(`2055c1b7`: 0.97–0.98 ms and 1.26 ms). In `quic-hs`, with warm caches and the TLS
configurations built once, it takes 0.74 ms against 0.61 ms (X25519) and 0.99 ms against
0.78 ms (X25519MLKEM768): Rust still gains more from the warm process than Pion does.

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

- `fs_ops` is almost all `fsync` wait: the whole storage process uses 104.6 ms (Pion) and
  119.1 ms (Rust) of CPU against about 434–447 ms of wall time, and both sides make the same
  system calls. Read 0.99x as disk latency, not code speed.
- `netwatch` 10.28x: the Rust `netwatch` crate takes its snapshot on a current-thread tokio
  runtime, whose start-up is inside the measured step.
- `opus` 1.36x compares two different decoders: the system C `libopus` 1.4 on the Pion side
  against the pure-Rust `opus-rs` on the Rust side (the PCM differs, so its SHA-256 is printed on
  stderr and not compared). It measures the libraries, not the languages.
- `sqlite` 1.01x: both sides drive the same system SQLite (`rusqlite` on the Rust side); the
  1.04x → 1.01x move is within this step's round-to-round spread (the code it runs did not
  change).

## Where the Pion time goes (function-level attribution)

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
  compared byte by byte with `pattern(id)` (a 1000-byte loop, regenerated per echo), and the phase
  ends with a SHA-256 over all the patterns (10 MB; 100 MB in the CPU run). The Rust twin does the
  same work inside its timed phase. The SHA-256 row is almost all that final digest: `compress` is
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

### `AFK-surf/pion` `2055c1b7` → `ffc7c258`: A/B

`ffc7c258` is 11 commits after `2055c1b7`. Those that change generated programs are #822
(amd64 ELF64 function entries of branchy or ≥ 64-byte functions aligned to 16 bytes), #828 (no
RC on `mut` locals, on pinned `mut` fields passed to calls or on `mut` match anchors), #831
(`Result` / `Option` of 2–3 word tuples returned through a wide result buffer) and #824 (libm
wrappers moved into their own runtime object, `-lm` linked as needed on ELF); #821, #823, #829
and the rest speed up the compiler itself or change the standard library and CI. Same VM, same
`shell_e2e` sources and packages, each compiler bootstrapped from its own seed; the medians are
those of the tables above (one `bench_compare.py` run with three implementations, 1 warm-up + 9
alternating rounds).

| phase (medians) | `2055c1b7` | `ffc7c258` | change |
| --- | ---: | ---: | ---: |
| 10,000 DATAGRAM echoes | 181.84 ms | 177.03 ms | **−2.7%** |
| 256 KiB echo stream | 73.17 ms | 73.06 ms | −0.2% |
| 200 handshakes, X25519 | 149.28 ms | 147.72 ms | −1.0% |
| 200 handshakes, X25519MLKEM768 | 197.83 ms | 197.65 ms | −0.1% |
| one handshake (fresh process), X25519 / X25519MLKEM768 | 0.97 / 1.26 ms | 0.95 / 1.24 ms | −2.0% / −1.5% |
| 16 MiB upload, X25519 | 145.84 ms | 146.46 ms | +0.4% |
| 16 MiB upload, X25519MLKEM768 | 146.16 ms | 145.81 ms | −0.2% |
| 2,048 relay messages (32 MiB) | 284.83 ms | 284.29 ms | −0.2% |
| setup, QUIC upload / relay pipeline | 4.42 / 4.32 ms | 4.23 / 4.04 ms | −4% / −6% |
| storage: fs_ops / sqlite / opus | 357.95 / 29.30 / 43.03 ms | 356.70 / 30.09 / 42.97 ms | −0.3% / +2.7% / −0.2% |
| unstripped / stripped executable | 2,497,840 / 2,073,128 B | 2,489,600 / 2,064,936 B | −8,240 B / **−8,192 B** |
| `pionc build --release` of `pion/`, empty build cache (3 alternating runs, median) | 4.461 s (21.21 s user) | 4.445 s (21.31 s user) | −0.4% wall |

- **The DATAGRAM echoes are 2.7% faster**, following 15% fewer RC operations per echo; this is
  one run, but the two compilers alternate in the same rounds on the same VM. Everything else is
  within noise: the repeated handshakes (−1.0% / −0.1%) despite 8% fewer RC operations and 91%
  fewer boxed scalar tuples, the uploads, the echo stream and the relay pipeline. The `sqlite`
  step (+2.7%, 0.8 ms) runs the same SQLite calls and is within its round-to-round spread.
- **Stripped, the executable is 8 KiB smaller** (8,192 B).
- **The cold build of this 4-second program did not get faster** (4.461 → 4.445 s wall, user
  time +0.4%; 12 CPUs): the compiler-speed changes do not show at this size. The first cold
  build of each compiler is byte-identical to the benchmarked executable.
- **What the new compiler does not cover yet:** `make_packet` is still the largest RC site
  (63 per echo, 360 / 412 per handshake), `PacketSpace::take` stays at 11 per echo, the boxed
  tuple built by a `match` in `udp::send_impl` (2 per echo) and, in the `iroh_endpoint` mesh
  router, tuples used as map keys and array elements (814,728 boxed per 6,000-step run, unchanged;
  782,990 of them, 96.1%, at three sites in `routing.pion`: `CircuitRouter::tick` lines 1268 and
  1289 and `CircuitRouter::on_discover` line 1354).
- **Code placement:** with #822 the share of `iroh_endpoint` benchmark functions starting on a
  16-byte boundary went from 40% to 89% (648 → 1,452 of 1,634 `pion_pkg_*` symbols). The
  datagram demultiplexer that ran 9% slower with `2055c1b7` than with `974cc451` did not get its
  time back: 262.2 → 263.8 ms in 15 alternating rounds (+0.6%, within noise; Rust 99.7 ms),
  although its classifier now starts on a 16-byte boundary (offset 16 in its 64-byte line, was 57)
  and its loop function on a 64-byte one (the loop function is also 349 instructions instead of
  376). So the earlier hypothesis that function placement
  alone explains that 9% is not supported; the cause is not known. The mesh router got 4.7%
  faster (759.4 → 723.5 ms in 15 rounds; Rust 606.8 ms), with 9.7% fewer RC operations.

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

- **Binary size:** Pion's stripped executable is 1.97 MiB against 7.14 MiB (72% smaller), and it
  also carries the `protocols` capabilities the Rust twin does not have.
- **Peak RSS:** 4.9–10.7 MiB for Pion against 6.9–12.1 MiB for Rust; Pion is lower on six of
  the seven workloads and 0.3 MiB higher on the relay pipeline.
- **Process start-up:** Pion needs 0.02–4.23 ms before the first handshake byte, Rust
  51.3–53.6 ms, most of it the `aws-lc` DRBG seeding, which the Pion side skips here
  (deterministic counter entropy). It decides the whole-process QUIC results and should not be
  read as a Pion advantage.
- **Steady state:** at parity on the zstd-heavy phases (upload 0.98x, relay 1.01x); Rust is ahead
  on the QUIC datagram path (0.68x; part of it is the benchmark's own checking, done on both
  sides) and the echo stream (0.91x).
- **Handshakes:** one handshake in a fresh process is at 1.12x (X25519) and 1.05x
  (X25519MLKEM768); repeated in one process, 0.82x and 0.79x. The handshake profile is led by
  `crypto_accel`'s C Curve25519 kernels (30–38%), then SHA-256 / HMAC / HKDF for the key schedule
  (about 20%) and RC traffic (9–10%).
- **Compiler (`2055c1b7` → `ffc7c258`):** 15% fewer RC operations per DATAGRAM echo (`make_packet`
  −43%) and 8% per handshake, 91% fewer boxed scalar tuples per handshake; the DATAGRAM echoes
  2.7% faster, everything else within noise; 8 KiB smaller stripped. On the datagram path RC
  traffic is still the largest compiler-side item, led by `make_packet`. (`974cc451` →
  `2055c1b7`, the previous pin change: 31–34% fewer RC operations, DATAGRAM echoes and repeated
  handshakes 5–6% faster, 64 KiB smaller stripped.)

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
