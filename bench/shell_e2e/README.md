# `bench/shell_e2e`: the whole native shell stack, end to end, against Rust

All seven `pion-native` packages (`udp`, `netwatch`, `fs_ops`, `sqlite`, `opus`, `keyring`,
`audio_loopback`), the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`, `zstd`,
`http1`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`, `portmapper`, `mdns`,
`mainline_dht`, `adb_proto`, `updater`) and the standard library's `json` are linked into **one**
Pion program (`pion/`). It runs on real OS sockets, files, SQLite, libopus and the system audio
and keychain libraries. A Rust twin (`rust/`) does the five benchmarked workloads with the crates a
Rust shell uses. Both print byte-identical stdout, and every run is checked for that.

This directory is not a workspace member. The default `pionc check|test .` and CI never build it.
The Pion side resolves `pion-packages` through their latest published git tags, so it needs
network access once and a `pionc` at least as new as `AFK-surf/pion@974cc451` (the revision this
repository's CI and `pion-packages` CI pin). `pion/pion.toml` pins every package that tags at
different commits share, so `pionc check --json` and `pionc lint --json` on `pion/` report no
`W_DUPLICATE_PACKAGE` and no `W_STD_DUPLICATE` (dropping the `netaddr` and `crypto_accel` pins
brings back `W_DUPLICATE_PACKAGE` for both: five and three copies).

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
| `protocols <dir>` | `mdns`: B publishes, A subscribes and discovers it, using real DNS packets on a simulated subnet. `mainline_dht`: KRPC `find_node` query and response via bencode, answered from a 64-node routing table. `adb_proto`: a shell stream opened and answered through `StreamMux`, every packet encoded and decoded. `iroh_endpoint`: two endpoints dial with RFC 7250 raw public keys in both directions (in memory) and each authenticates the other's endpoint id. `updater` + `std/json`: a `#derive(Json)` enum (`tag` / `content` / `rename_all`) is encoded, signed as an RFC 8785 canonical envelope, verified and decoded back; a tampered envelope is refused. `keyring`: file backend set / get / delete under a private directory. `audio_loopback` → `opus`: 50 synthetic 20 ms 48 kHz stereo blocks encoded and decoded. `sqlite`: `Db::backup_to` of a live database in several steps, same rows after. `fs_ops`: `stat_under_nofollow` of a file, a directory and a symbolic link (not followed), `..` refused | Pion only (functional) |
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
`pionc` at `AFK-surf/pion@974cc451` (`--release`), `rustc` 1.100.1. System SQLite 3.54.0 and
Homebrew libopus 1.6.1 are shared by both sides, except that Rust decodes Opus with `opus-rs`.
The host was shared (load average 13–22 over 1/5/15 minutes during the run), so
CPU time (user + sys of the measured process itself, from `wait4`) is given next to wall time.
Peak RSS also comes from `wait4` on the measured process itself.
1 warm-up + 9 alternating rounds; medians; ratios above 1.00x mean Pion is faster or smaller.

| workload | Pion wall | Rust wall | wall Pion vs Rust | Pion CPU | Rust CPU | CPU Pion vs Rust | Pion peak RSS | Rust peak RSS |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, 16 MiB, X25519 | 64.1 ms | 71.9 ms | 1.12x | 57.0 ms | 69.6 ms | 1.22x | 15.5 MiB | 15.5 MiB (level) |
| QUIC + zstd upload, 16 MiB, X25519MLKEM768 | 64.3 ms | 71.5 ms | 1.11x | 57.1 ms | 69.4 ms | 1.21x | 15.6 MiB | 15.8 MiB (−1%) |
| QUIC 10,000 DATAGRAM echoes + NAT rebind + 256 KiB echo | 144.5 ms | 141.3 ms | 0.98x | 116.5 ms | 136.4 ms | 1.17x | 8.7 MiB | 10.5 MiB (−17%) |
| HTTP/1.1 + WebSocket + relay frames + zstd, 2,048 × 16 KiB (32 MiB) | 60.8 ms | 94.4 ms | 1.55x | 60.0 ms | 93.7 ms | 1.56x | 13.8 MiB | 13.3 MiB (+4%) |
| storage + media (netwatch, fs_ops, sqlite, opus) | 51.9 ms | 70.1 ms | 1.35x | 40.1 ms | 58.3 ms | 1.45x | 10.8 MiB | 10.0 MiB (+8%) |

| single executable (all of the above) | size | stripped (`strip`) |
| --- | ---: | ---: |
| Pion | 1,851.8 KB (1.81 MiB) | **1,636.1 KB (1.60 MiB)** |
| Rust `--release`, fat LTO | 4,838.2 KB (4.72 MiB) | 4,393.0 KB (4.29 MiB) |

Pion's stripped binary is 63% smaller than Rust's, although it now also carries the six
capabilities of `protocols` that the Rust twin does not have (raw-public-key `iroh_endpoint`,
`updater` with `std/json`, `keyring`, `audio_loopback`, SQLite online backup, `fs_ops`
`stat_under_nofollow`). Both sides wait for readiness the same way: on the client's socket only,
at most 1 ms at a time in the one-process runs, and up to 50 ms in the one-socket `serve` /
`connect` processes. The X25519 handshake takes 4.4 ms (Pion) and 19.6 ms (Rust). Every run
resent 0 datagrams on both sides. Both sides enable the Apple batched datapath
(`sendmsg_x` / `recvmsg_x`): `set_apple_fast_path(true)` in Pion and `set_apple_fast_path()`
in `noq-udp`. The Cargo feature `fast-apple-datapath` alone leaves it off.

### Before and after: streaming SHA-256 on the native kernel, latest tags

Every plain-text digest the pipelines compute (QUIC upload and echo streams, DATAGRAM payloads,
relay messages, files, SQLite frames, PCM) now goes through `crypto_accel::Sha256Accel`
(`crypto_accel` 0.1.4: ARMv8 SHA-256 instructions, the same digests as `crypto::Sha256`, so
stdout is unchanged and still byte-identical to Rust). "Before" is the previous revision of this
directory (pure-Pion `crypto::Sha256`, the earlier tags) built with the same `pionc@974cc451`
on the same host, minutes before the "after" run, same rounds; the first column is the table
this README published at `AFK-surf/pion@835e38ca`.

| workload | Pion wall, published (`835e38ca`) | Pion wall, before | Pion wall, after | Pion CPU, before → after | CPU Pion vs Rust, before → after | Pion peak RSS, before → after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| QUIC + zstd upload, X25519 | 104.2 ms | 102.3 ms | **64.1 ms** | 96.1 → 57.0 ms | 0.74x → **1.22x** | 11.3 → 15.5 MiB |
| QUIC + zstd upload, X25519MLKEM768 | 106.5 ms | 101.0 ms | **64.3 ms** | 94.6 → 57.1 ms | 0.74x → **1.21x** | 11.3 → 15.6 MiB |
| QUIC DATAGRAM echoes + rebind + echo | 173.5 ms | 168.3 ms | **144.5 ms** | 142.8 → 116.5 ms | 0.97x → **1.17x** | 4.4 → 8.7 MiB |
| relay pipeline, 32 MiB | 143.3 ms | 136.8 ms | **60.8 ms** | 136.1 → 60.0 ms | 0.69x → **1.56x** | 9.7 → 13.8 MiB |
| storage + media | 71.3 ms | 68.1 ms | **51.9 ms** | 57.3 → 40.1 ms | 1.03x → **1.45x** | 6.6 → 10.8 MiB |

| Pion executable | size | stripped |
| --- | ---: | ---: |
| published (`835e38ca`) | 1,599.5 KB | 1,429.1 KB |
| before (`974cc451`) | 1,518.8 KB | 1,348.4 KB |
| after (`974cc451`, seven `pion-native` packages, 18 tags + `std/json`) | 1,851.8 KB | 1,636.1 KB |

The Rust side did not change (71.9 / 71.5 / 141.3 / 94.4 / 70.1 ms wall after, against
72.7 / 71.7 / 143.3 / 95.2 / 70.0 ms before).

### Where Pion is behind, and why

- **Peak RSS rose by about 4.2 MiB on every workload, and is now level with Rust or above it on
  three.** This is a fixed start-up cost, not the workloads: `audio_loopback` links Core Audio,
  Core Foundation and the Objective-C runtime and `keyring` links Security, so `dyld` maps and
  initializes those frameworks before `main`. A run that only prints the usage line peaks at
  6.6 MiB (31.6 M instructions) against 2.4 MiB (21.7 M instructions) before; the Rust twin
  links neither library. A program that needs neither capability does not pay it.
- **The Pion zstd encoder compresses less at the same level number.** The 16 MiB log corpus
  becomes 2,066,856 bytes with `zstd` 0.2.0 at level 3, and 965,527 bytes with libzstd 1.6.0
  at level 3. The Pion side therefore encrypts and sends 2.1x as many bytes over QUIC, and is
  still ahead.
- **DATAGRAM phase wall time:** 0.98x at 1.17x CPU: 129 ms of DATAGRAM phase for Pion against
  97 ms for Rust, while Pion's handshake is 17 ms shorter. No datagram is lost or resent on
  either side; the system time of both sides is the same (73.5 ms against 73.7 ms).

### Where Pion is level or ahead

- **CPU time:** ahead on all five workloads (1.17x–1.56x), and wall time on four of them.
- **Storage and media:** 1.35x wall, 1.45x CPU. The fs and SQLite work is the same system calls
  on the same system SQLite; the difference is the file, frame and PCM hashing. Opus runs
  libopus 1.6.1 on the Pion side against `opus-rs` on the Rust side, so the PCM differs: the PCM
  SHA-256 is printed on stderr, not compared.
- **Binary size:** 63% smaller, with more in it.

## Downstream resolution notes

Taking the latest tag of every package with `pionc add --registry` resolves fine. Each tag,
however, brings its own siblings (`../crypto`, `../netaddr`, `../crypto_accel`, ...) from its own
commit. Without a pin, `tls13` and `mainline_dht` fail to type-check (`E_TYPE_MISMATCH` on
`crypto::CryptoError`), and packages such as `netaddr` are linked once per commit
(`W_DUPLICATE_PACKAGE`). Pinning those packages at the root, as `pion/pion.toml` does, unifies
them; `json = { std = true }` makes the root and `updater` 0.2 share the standard library's copy.
