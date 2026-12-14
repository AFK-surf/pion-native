# `bench/shell_e2e`: the whole native shell stack, end to end, against Rust

The five `pion-native` packages (`udp`, `netwatch`, `fs_ops`, `sqlite`, `opus`) and the
`pion-packages` protocol stacks (`quic`, `tls13`, `zstd`, `http1`, `websocket`, `iroh_relay`,
`mdns`, `mainline_dht`, `adb_proto`) are linked into **one** Pion program (`pion/`). It runs on
real OS sockets, files, SQLite and libopus. A Rust twin (`rust/`) does the same work with the
crates a Rust shell uses. Both print byte-identical stdout, and every run is checked for that.

This directory is not a workspace member. The default `pionc check|test .` and CI never build it.
The Pion side resolves `pion-packages` through its published git tags, so it needs network
access once and a `pionc` at least as new as the one `pion-packages` CI pins
(`AFK-surf/pion@835e38ca`). The `pionc` pinned by this repository's CI (`7a16438`) cannot
compile `tls13` 0.6.0 (`unknown type ImmBytes`).

```sh
PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh        # functional run + Pion <-> Rust interop matrix
PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh 9    # head-to-head, 1 warm-up + 9 alternating rounds
```

`build.sh` builds into a fresh temporary directory: `pionc build --release`, then
`cargo build --release --locked` (`opt-level = 3`, `lto = "fat"`, `codegen-units = 1`,
`panic = "abort"`). It also builds the 404-packet Opus corpus with `packages/opus/bench`.
Nothing is written inside the worktree.

## What runs

| command | Pion | Rust twin |
| --- | --- | --- |
| `quic-stream <group> <bytes>` | client and server in one process, each with its own loopback socket (`udp`: ECN on, Apple batched datapath, 32-slot receive, the whole queue drained before processing). The client streams the log corpus through `zstd` (level 3, flushed into the QUIC stream as it is produced); the server decompresses it as it arrives and returns the SHA-256 of the plain text | `noq-proto` 1.7 + `noq-udp` 1.3, `rustls` 0.23 (aws-lc-rs), libzstd 1.6 (`zstd` 0.13), `sha2` |
| `quic-dgram <group> <n> <rebind_at> <echo>` | `n` 1000-byte DATAGRAMs echoed with up to 64 in flight. After `rebind_at` echoes the client moves to a new socket on a new port, without telling the connection (a NAT rebinding). The server must migrate exactly once. Then a 256 KiB echo stream runs | same |
| `relay-pipeline <messages> <size>` | iroh relay HTTP/1.1 upgrade (`iroh_relay` over `http1`, accept key via `websocket`). Per message: zstd stream-compress and flush 16 KiB of the corpus, wrap it in a client-to-relay datagram frame, send it as a masked WebSocket message. The relay decodes it and forwards it as an unmasked relay-to-client frame. The receiver decodes, decompresses and hashes it | `httparse` 1.10, `tungstenite` 0.27 frames, the same relay frame layout, libzstd |
| `storage <dir> <corpus>` | `netwatch` snapshot digest; `fs_ops`: exclusive `flock` (a second one must be refused), 64 × 64 KiB atomic writes (fsync + directory sync), 64 CoW clones (`clonefile`) read back and hashed; `sqlite`: 5,000 rows in one transaction (commit hook), one `query_all_binary` read-back, then a cross join that a 200,000-step budget must preempt; `opus`: decode 404 real packets (48 kHz stereo float) | `netwatch` 0.19.3 on a current-thread tokio runtime, `std::fs` + `libc` (same system calls), `rusqlite` 0.37 on the same system SQLite (commit hook, progress handler), `opus-rs` 0.1.42 |
| `protocols` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded | Pion only (functional) |
| `serve [port]` / `connect <port> <group> <upload> <n> <rebind_at> <echo>` | one side per process, for the interop matrix | same |

Every QUIC connection uses TLS 1.3 with `TLS_AES_128_GCM_SHA256` and an Ed25519 certificate
checked against its CA. The client offers exactly one key-exchange group, so a completed
handshake proves that group was negotiated. The Pion server also logs the group it negotiated.

## Interoperability (real UDP, separate processes)

`interop.py` runs every server × client pair for each group. Each client does a 4 MiB zstd
upload, then 2,000 DATAGRAM echoes with a NAT rebind after 1,000, then a 1 MiB echo stream after
the rebind, then a close. On the macOS run below, all 8 runs passed (Pion↔Pion, Pion↔Rust,
Rust↔Pion and Rust↔Rust; `x25519` and `x25519mlkem768`):

- the client's stdout is byte-identical across all four pairs of a group;
- the server reported exactly one migration;
- each side's zstd output decodes on the other side (Pion zstd decoded by libzstd, and the
  reverse), and both recover the same plain-text SHA-256.

## Head-to-head results

macOS ARM64: Apple M5 Max (18 cores, 64 GB), macOS 27.0.1, Apple clang 21.0.0, Apple `ld`.
`pionc` at `AFK-surf/pion@835e38ca` (`--release`), `rustc` 1.100.1. System SQLite 3.54.0 and
Homebrew libopus 1.6.1 are shared by both sides, except that Rust decodes Opus with `opus-rs`.
The host was shared (load average 32–43 over 1/5/15 minutes during the run), so
CPU time (user + sys of the measured process itself, from `wait4`) is given next to wall time.
Peak RSS also comes from `wait4` on the measured process itself.
1 warm-up + 9 alternating rounds; medians; ratios above 1.00x mean Pion is faster or smaller.

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 104.2 ms | 73.2 ms | 0.70x | 96.9 ms | 70.6 ms | 0.73x | 11.3 MiB | 15.6 MiB (Pion −28%) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 106.5 ms | 71.1 ms | 0.67x | 98.2 ms | 70.0 ms | 0.71x | 11.4 MiB | 15.8 MiB (−28%) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 173.5 ms | 142.5 ms | 0.82x | 145.5 ms | 137.8 ms | 0.95x | 4.5 MiB | 10.5 MiB (−57%) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 143.3 ms | 98.0 ms | 0.68x | 142.6 ms | 97.1 ms | 0.68x | 9.7 MiB | 13.3 MiB (−27%) |
| storage + media (netwatch, fs_ops, sqlite, opus) | 71.3 ms | 71.4 ms | 1.00x | 59.7 ms | 59.9 ms | 1.00x | 6.6 MiB | 10.0 MiB (−34%) |

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion | 1,599.5 KB (1.56 MiB) | **1,429.1 KB (1.40 MiB)** |
| Rust `--release`, fat LTO | 4,838.2 KB (4.72 MiB) | 4,393.0 KB (4.29 MiB) |

Pion's stripped binary is 67% smaller than Rust's. Both sides wait for readiness the same way:
on the client's socket only, at most 1 ms at a time in the one-process runs, and up to 50 ms in
the one-socket `serve` / `connect` processes. With this, the X25519 handshake takes 4.4 ms
(Pion) and 20.6 ms (Rust); waiting up to 50 ms on the client's socket used to add a 50 ms
stall. Every run resent 0 datagrams on both sides. Both sides enable the Apple batched datapath
(`sendmsg_x` / `recvmsg_x`): `set_apple_fast_path(true)` in Pion and `set_apple_fast_path()`
in `noq-udp`. The Cargo feature `fast-apple-datapath` alone leaves it off.

### Where Pion is behind, and why

- **SHA-256 has no hardware path in Pion.** The plain-text digests every pipeline computes go
  through the pure-Pion streaming `crypto::Sha256`; `crypto_accel` has only a one-shot
  `sha256`. Rust's `sha2` uses the ARMv8 SHA-2 instructions. `pionc run --profile=cpu` puts
  SHA-256 at about 47% of the relay pipeline's CPU (`sha256_compress_w` 40.1% plus its block
  loader 7.3%) and at about 26% of the QUIC upload's CPU. Without the hash, both pipelines'
  CPU would roughly match Rust's.
  Fix: a streaming SHA-256 with the native kernel in `crypto_accel`.
- **The Pion zstd encoder compresses less at the same level number.** The 16 MiB log corpus
  becomes 2,066,856 bytes with `zstd` 0.2.0 at level 3, and 965,527 bytes with libzstd 1.6.0
  at level 3. The Pion side therefore encrypts and sends 2.1x as many bytes over QUIC.
- **DATAGRAM phase wall time:** 133 ms for Pion against 96 ms for Rust, at close CPU
  (0.95x). No datagram is lost or resent on either side. A NAT rebinding no longer drops
  echoes: each socket's receive queue is now drained in full before anything is processed, so
  closing the old socket cannot discard datagrams that had already arrived.

### Where Pion is level or ahead

- **Storage and media:** level, at 1.00x for both CPU and wall. The fs and SQLite work is the same system
  calls on the same system SQLite. Opus runs libopus 1.6.1 on the Pion side against `opus-rs`
  on the Rust side, so the PCM differs: the PCM SHA-256 is printed on stderr, not compared.
- **Peak RSS:** 27–57% lower on every workload.
- **Binary size:** 67% smaller.

## Downstream resolution notes

Taking the latest tag of every package with `pionc add --registry` resolves fine. Each tag,
however, brings its own sibling `../crypto` from its own commit: `stun-v0.1.1` brings
`crypto` 0.4.2, `disco-v0.1.2` brings 0.8.1, and the newer tags bring 0.8.2. Without a pin,
`tls13` and `mainline_dht` fail to type-check (`E_TYPE_MISMATCH` on `crypto::CryptoError`).
Pinning `crypto` (and `base64`, to avoid a duplicate copy) at the root, as `pion/pion.toml`
does, unifies them.
