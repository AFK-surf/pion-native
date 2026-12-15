# pion-native

Official cross-platform native/FFI runtime bridge packages for [Pion](https://github.com/AFK-surf/pion).

## Architecture Boundary

- [`AFK-surf/pion`](https://github.com/AFK-surf/pion) (`std`) stays free of heavy third-party dependencies and keeps `libpionrt.a < 64 KB`.
- [`AFK-surf/pion-packages`](https://github.com/AFK-surf/pion-packages) stays 100% pure Pion, zero-C, and Wasm32-compatible.
- **`AFK-surf/pion-native`** hosts safe, auditable, cross-platform C11 FFI bindings to widely deployed native libraries, with generation-checked handle tables, per-connection synchronization, and opaque Pion handle types.

## Packages

| Package | Version | License | Description |
| --- | --- | --- | --- |
| [`sqlite`](packages/sqlite) | `0.4.0` | MIT | Safe cross-platform SQLite 3 runtime binding (`Db`, `Stmt`, prepared statements, transactions, nested savepoints, WAL checkpoints, busy timeout) plus one-call binary row frames (`query_all_binary`, `execute`), native commit / page-cache / statement counters, progress-handler budgets, cross-thread `interrupt`, deadlock-free online backup (`backup_to`, hot WAL snapshots), `db_filename`, and a bundled SQLite on Android that a host already linking its own SQLite can leave out (`PION_SQLITE_EXTERNAL`) |
| [`udp`](packages/udp) | `0.1.1` | MIT | QUIC-grade non-blocking UDP sockets: ECN, DSCP, destination address / interface reporting, source address selection, Linux GSO/GRO + `recvmmsg`/`sendmmsg`, Apple `sendmsg_x`/`recvmsg_x`, Windows `WSASendMsg`/`WSARecvMsg` |
| [`netwatch`](packages/netwatch) | `0.2.0` | MIT | Network interface snapshots (flags, MAC, IPv4/IPv6 prefixes, IPv6 scope ids and address flags), default route and gateway, handle-based change monitoring (Linux netlink, BSD/Darwin `getifaddrs` + `PF_ROUTE`, Windows IP Helper, no WMI), and the system DNS servers of the active network on five platforms (Android `ConnectivityManager` over JNI, Linux/BSD `resolv.conf`, macOS/iOS libresolv, Windows IP Helper) |
| [`fs_ops`](packages/fs_ops) | `0.2.0` | MIT | OS filesystem primitives: root-confined no-follow I/O (`openat` + `O_NOFOLLOW`), crash-safe atomic writes, no-replace publish (`renameatx_np` / `renameat2`), `flock` / `LockFileEx` locks, copy-on-write clones (`clonefile` / `FICLONE`), positional streaming handles, in-place log rotation, metadata, links, timestamps, OS random bytes, the user's home and standard directories (XDG / `~/Library` / Known Folders), Windows environment expansion and residue-free writability probes |
| [`keyring`](packages/keyring) | `0.2.0` | MIT | OS secret storage without UI dependencies: macOS / iOS Keychain (`SecItem*`, biometric `SecAccessControl` policies), Windows Credential Manager, Android Keystore AES-GCM over JNI, and a private `0600` atomic file backend (hashed entry names, no-follow, zeroed on delete) for Linux, headless hosts and tests; unsupported access policies are refused, never downgraded; legacy credentials (libsecret, DPAPI files, the macOS login keychain, Android Keystore aliases, older keyring names) read and migrated with verify-before-delete |
| [`audio_loopback`](packages/audio_loopback) | `0.2.0` | MIT | System audio loopback capture without UI dependencies: macOS 14.2+ Core Audio process taps (own process excluded, or the open refused), int16 / int32 / float32 interleaved and non-interleaved tap formats, Windows WASAPI loopback, the Linux PulseAudio / PipeWire monitor source through a run-time `dlopen` (no build-time library) with a bounded, cancellable open, as fixed 10–60 ms f32 / i16 PCM blocks at 16 / 24 / 48 kHz from an allocation-free, lock-free sequence-locked ring (drop-oldest with counters), plus a deterministic synthetic source for headless tests |
| [`opus`](packages/opus) | `0.1.0` | MIT | Opus (RFC 6716) over the system `libopus`: stateful decoders (PCM16 / float, allocation-free reused-buffer decode, loss concealment, in-band FEC, `reset`), stateless packet inspection, and an encoder (VoIP / audio / restricted low-delay, bitrate, bandwidth, FEC, DTX) |
| [`zstd`](packages/zstd) | `0.1.0` | MIT | Zstandard (RFC 8878) over the system `libzstd`: thread-safe one-shot compression (any level, explicit `window_log`, byte-identical to libzstd) and decompression with a hard `max_output` (no header-sized allocation, bomb-proof for frames with and without a recorded size, multi-frame and skippable input), plus streaming `Decoder` (input cut anywhere, frame boundaries, per-step output cap, `max_window_log`) and `Encoder` (`flush` / `finish` / `reset`). The native twin of the pure-Pion `pion-packages` `zstd` |

## Quick Start

Add `sqlite` from this Git-index registry:

```sh
pionc add sqlite --registry https://github.com/AFK-surf/pion-native.git
```

Or depend on it by path/git in `pion.toml`:

```toml
[dependencies]
sqlite = { git = "https://github.com/AFK-surf/pion-native.git", tag = "sqlite-v0.4.0", subdir = "packages/sqlite" }
```

### Example

```pion
import "sqlite"

fn run_example() -> Result[Int64, sqlite::SqliteError] {
  let db = match sqlite::Db::open_in_memory() {
    Ok(d) => d
    Err(e) => return Err(e)
  }
  let _ = db.exec("CREATE TABLE kv (k TEXT PRIMARY KEY, v INTEGER)")
  let ins = match db.prepare("INSERT INTO kv (k, v) VALUES (?, ?)") {
    Ok(s) => s
    Err(e) => {
      let _ = db.close()
      return Err(e)
    }
  }
  let _ = ins.bind_text(1, "answer")
  let _ = ins.bind_int64(2, 42L)
  let _ = ins.step()
  let _ = ins.finalize()
  let rowid = db.last_insert_rowid()
  let _ = db.close()
  rowid
}
```

## Platform Linking & System Requirements

`packages/sqlite` requires **SQLite >= 3.37.0** (for 64-bit `sqlite3_changes64` / `sqlite3_total_changes64`, enforced at compile time) and links against the platform's system SQLite library via `[link.<target>]` in `packages/sqlite/pion.toml`, except on Android, where it compiles the vendored SQLite amalgamation into the package:

| Target | Link config | System requirement |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["sqlite3"]` | System `libsqlite3` development library (`apt install libsqlite3-dev` / `dnf install sqlite-devel` / `apk add sqlite-dev`) |
| **macOS** (`[link.macos]`) | `libs = ["sqlite3"]` | Built-in macOS SDK `libsqlite3` (no extra install required) |
| **iOS** (`[link.ios]`) | `libs = ["sqlite3"]` | Built-in iOS SDK `libsqlite3.tbd` (no extra install required) |
| **Windows** (`[link.windows]`) | `libs = ["winsqlite3"]` | Built-in `winsqlite3.dll` (Windows 10+) and Windows SDK import library (Windows CI verification still planned) |
| **Android** (`[link.android]`, v0.3.0) | `c_sources` += `native/pion_sqlite_amalgamation.c` (the vendored `native/vendor/sqlite3.c`), `-DPION_SQLITE_BUNDLED` + SQLite compile options, `libs = ["m"]` | Nothing: the NDK ships no public `libsqlite3` for apps, so the public-domain SQLite 3.55.0 amalgamation is compiled in (`android_arm64`, `android_x64`). Other targets never compile it. See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). |

**Android link modes (v0.4.0).** The amalgamation is one translation unit,
`native/pion_sqlite_amalgamation.c`, so a build picks exactly one SQLite copy for the process:

| Mode | How | Who provides `sqlite3_*` |
| --- | --- | --- |
| embedded (default) | `[link.android]` as shipped | the amalgamation compiled into the package |
| external | add `-DPION_SQLITE_EXTERNAL` to the flags of both C sources (a host build that compiles `native/*.c` itself, or a fork of the manifest) | the host process (e.g. a binary that already links its own SQLite); `pion_sqlite_amalgamation.c` then defines no symbol, and `pion_sqlite.c` still compiles against `vendor/sqlite3.h` and refuses to open a connection when the provided library is older than 3.37.0 or built with `SQLITE_THREADSAFE=0` |

Two copies in one process would collide at link time (duplicate `sqlite3_*`) or, if one were
hidden, keep two lock tables for one file. `scripts/c-suite.sh` checks the three cases on every
CI host: embedded (the amalgamation is the only copy, no `-lsqlite3`), external (the
amalgamation unit has no `sqlite3_*` symbol; the C tests pass against a host-provided copy and
against the system library) and conflict (two copies fail to link). A Pion manifest cannot pass
a define to a dependency's C sources yet, so choosing the external mode from a consumer's
`pion.toml` needs a `pionc` link-option feature; until then it is a host-build switch.

`packages/opus` links the system `libopus` (1.1 or later; tested with 1.4 and 1.6.1):

| Target | Link config | System requirement |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["opus", "pthread"]` | `apt install libopus-dev` / `dnf install opus-devel` / `apk add opus-dev` |
| **macOS** (`[link.macos]`) | `libs = ["opus"]`, Homebrew include / library paths (`/opt/homebrew`, `/usr/local`) | `brew install opus` |
| **iOS** (`[link.ios]`) | `libs = ["opus"]` | A `libopus` built for the device / simulator SDK on the library search path |
| **Windows** (`[link.windows]`) | `libs = ["opus"]` | `opus.lib` / `opus.dll` (for example `vcpkg install opus`) on the include and library paths |

`packages/zstd` links the system `libzstd` (1.4.0 or later, stable API only; tested with 1.5.7):

| Target | Link config | System requirement |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["zstd", "pthread"]` | `apt install libzstd-dev` / `dnf install libzstd-devel` / `apk add zstd-dev` |
| **macOS** (`[link.macos]`) | `libs = ["zstd"]`, Homebrew include / library paths (`/opt/homebrew`, `/usr/local`) | `brew install zstd` |
| **iOS** (`[link.ios]`) | `libs = ["zstd"]` | A `libzstd` built for the device / simulator SDK on the library search path |
| **Windows** (`[link.windows]`) | `libs = ["zstd"]` | `zstd.lib` / `zstd.dll` (for example `vcpkg install zstd`) on the include and library paths |

`packages/keyring` needs no third-party library:

| Target | Link config | Backend |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["pthread"]` | `0600` file backend under `$XDG_DATA_HOME/pion-keyring` (or `~/.local/share/pion-keyring`); no D-Bus / Secret Service daemon. Legacy Secret Service items (v0.2.0) through `dlopen("libsecret-1.so.0")` only when migrating |
| **macOS / iOS** (`[link.macos]` / `[link.ios]`) | `frameworks = ["Security", "CoreFoundation"]` | Keychain; unentitled macOS processes use the login keychain for `Default` only |
| **Windows** (`[link.windows]`) | `libs = ["advapi32", "crypt32"]` | Credential Manager (system), DPAPI-sealed files (`Keyring::file`); legacy DPAPI blob files (v0.2.0) |
| **Android** (`[link.android]`) | — (JNI, host registers the `JavaVM` and a data directory) | Android Keystore AES-256-GCM key per entry, ciphertext in the file backend |

`packages/audio_loopback` needs no third-party library at build time:

| Target | Link config | Backend |
| --- | --- | --- |
| **macOS** (`[link.macos]`) | `frameworks = ["CoreAudio", "CoreFoundation"]`, `libs = ["objc"]` | Process tap (`CATapDescription` via the Objective-C runtime from C, `AudioHardwareCreateProcessTap`, private aggregate device, IOProc); macOS 14.2+, older releases report `Unsupported`. The host app needs `NSAudioCaptureUsageDescription`; the first open shows the system-audio-recording prompt |
| **Windows** (`[link.windows]`) | `libs = ["ole32"]` | WASAPI shared-mode loopback of the default render endpoint (`AUDCLNT_STREAMFLAGS_LOOPBACK`), capture thread |
| **Linux** (`[link.linux]`) | `libs = ["m", "dl", "pthread"]` | `dlopen("libpulse.so.0")`, records `@DEFAULT_MONITOR@` through a `pa_threaded_mainloop` stream (PulseAudio or PipeWire's Pulse server); missing library → `Unsupported`, no server → `DeviceUnavailable`, a server that does not answer within the open's timeout (500 ms by default) → `E_TIMED_OUT`, a cancelled `OpenCancel` → `E_CANCELLED`, with the mainloop thread and connection released either way |
| **iOS / Android** (`[link.ios]` / `[link.android]`) | — | `Unsupported` (the synthetic source still works) |

## Scope & Migration Boundary (v0.1.0)

`packages/sqlite` **v0.1.0** is a clean standalone runtime binding linking system `-lsqlite3` (Linux/macOS/iOS) and `winsqlite3` (Windows). It is **not** a drop-in replacement for:

- **`AFK-surf/monoid/pion/station`** (`sqlite_ffi` / `sql_db`): `monoid` links SQLite statically through host-embedded `libstillfail_shell.a` (bundled rusqlite); linking system `-lsqlite3` alongside a second in-process SQLite copy would risk POSIX `fcntl` lock corruption.
- **`AFK-surf/Cue/clients/pion/packages/comma_store`**: targets Android where no system `libsqlite3` exists in the NDK.

Android amalgamation support landed in **v0.3.0** (`[link.android]`); **v0.4.0** adds the external link mode (`-DPION_SQLITE_EXTERNAL`, see above) for hosts that already export `sqlite3_*`. Selecting it from a consumer's `pion.toml` (rather than a host build) and Windows CI verification are still open.

## Safety Model

- **Opaque handles**: `Db` and `Stmt` store `priv handle : Int64`, preventing external packages from forging handles or accessing raw pointers (`E_PRIVATE_FIELD`).
- **47-bit generation-checked tables & per-connection lock**: `native/pion_sqlite.c` maps handles through a table lock + condition variable and serializes all SQLite calls and borrowed-buffer copies (`column_text`, `column_blob`, `column_name`, `errmsg`) under each connection's `conn_lock`. `finalize` and `close` drain all in-flight operations before freeing SQLite resources, eliminating concurrent UAF and data races even when handles are shared across threads.
- **Strict API guards**: `OPEN_NO_MUTEX` is rejected (`SQLITE_OPEN_FULLMUTEX` is always enforced); embedded NUL bytes and multi-statement `prepare` strings are rejected; `column_*` value reads are guarded by `sqlite3_data_count`; OOM returns `SQLITE_NOMEM` without `abort()`.
- **Cascading cleanup on close**: `Db::close` drains in-flight ops and finalizes all remaining prepared statements in an intrusive per-connection list (zero heap allocation) before calling `sqlite3_close_v2`.
- **Transaction exclusivity**: `Db::transaction` / `Db::savepoint` callbacks require exclusive logical access to the connection for their duration.

## End-to-End Shell Stack (`bench/shell_e2e`)

All eight packages, together with the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`, `http1`, `http2`, `http_client`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`, `portmapper`, `mdns`, `mainline_dht`, `adb_proto`, `updater`) at their latest tags and the standard library's `json` and `dial`, run in one Pion program on real UDP and TCP sockets, files, SQLite, libzstd, libopus and the system audio and keychain libraries, with no duplicate package copies (`W_DUPLICATE_PACKAGE` / `W_STD_DUPLICATE`: 0). The same program is measured head to head against a Rust `--release` (fat LTO) twin: `noq-proto` + `noq-udp` + `rustls`, the `zstd` crate's libzstd, `httparse` + `tungstenite`, `rusqlite`, `std::fs` + `libc`, `opus-rs` and `netwatch`. Every run's stdout must be byte-identical across the two, every run must report every phase of its workload, and the zstd output bytes must be constant across rounds and within 5% of Rust's.

Real-UDP QUIC interop passes in both directions, Pion client with Rust server and Rust client with Pion server, over X25519 and X25519MLKEM768. Each run covers a zstd stream upload, DATAGRAM echoes across a NAT rebinding, and an echo stream after the migration.

Results on an idle cloud Linux x86_64 VM (a reused instance; Intel Xeon @ 2.20 GHz, 12 CPUs, AVX2, BMI2 and ADX without SHA extensions or VAES; idleness checked only by the 1-minute load average before the run, 0.98, and evened out by alternating rounds; `pionc` at `AFK-surf/pion@9ec77195` (the published toolchain, not rebuilt), `quic` 0.3.9, `tls13` 0.6.6, `crypto_accel` 0.1.13, `iroh_endpoint` 0.3.2, `udp` 0.1.1; 1 warm-up + 9 alternating rounds, medians), Pion compared with Rust (above 1.00x means Pion is faster or smaller). Each program times its own phases, so one-off process start-up is reported apart from steady-state work; peak RSS is each program's own:

| | Pion | Rust | Pion vs Rust |
| --- | ---: | ---: | ---: |
| stripped executable | 2,175,744 B (2.07 MiB) | 7,488,224 B (7.14 MiB) | 70.9% smaller |
| peak RSS (seven workloads) | 4.9–10.4 MiB | 6.9–12.1 MiB | 1.02x–1.46x |
| setup before the first handshake byte (QUIC workloads) | 0.06–4.51 ms | 51.2–53.6 ms | see below |
| X25519 / X25519MLKEM768 handshake (fresh process) | 0.79 / 1.07 ms | 1.05 / 1.30 ms | 1.33x / 1.22x |
| 200 sequential handshakes, X25519 / X25519MLKEM768 | 114.0 / 156.9 ms | 120.8 / 158.1 ms | **1.06x** / **1.01x** |
| QUIC + zstd upload, 16 MiB (steady state) | 104.4–104.5 ms | 145.0–145.2 ms | 1.39x |
| 10,000 QUIC DATAGRAM echoes / 256 KiB echo stream (+ the 10 MB DATAGRAM digest) | 126.4 / 46.8 ms | 119.2 / 66.7 ms | 0.94x / 1.43x |
| relay pipeline, 32 MiB (steady state) | 206.4 ms | 286.5 ms | 1.39x |
| storage: netwatch / fs_ops / sqlite / opus | 0.15 / 354 / 29.2 / 35.6 ms | 1.48 / 356 / 30.4 / 59.3 ms | 9.55x / 1.00x / 1.04x / 1.67x |

North-Star steady state: worst 0.94x (QUIC DATAGRAM echoes: 0.943x as the ratio of the medians, 0.950x as the median of the 9 paired per-round ratios, Rust ahead in every round), all five steady-state phases 0.94x–1.43x. The same rounds also ran the previous state built by the previous compiler (A: `4d56f1dd`, `pionc` `d989effa`, `quic` 0.3.8, `crypto_accel` 0.1.12: 0.93x–1.43x) and this revision's sources built by the previous compiler (B), so the packages (A → B) and the compiler (B → C) are measured apart. `quic` 0.3.9 takes 25.0% of the heap objects and 12.8% of the RC operations out of every DATAGRAM echo; `pionc` `9ec77195` (AFK-surf/pion#868: small arrays in a single allocation) takes 60.7% of the payload allocations out of every X25519 handshake (191 → 75) and, with #867, 3.0% of its RC operations. The 200 handshakes get 3.4% (X25519) and 2.6% (X25519MLKEM768) faster than A, and **200 X25519MLKEM768 handshakes now also run faster in Pion than in Rust on this host (1.01x; A: 0.98x)**; the DATAGRAM echoes get 1.6% faster than A (0.93x → 0.94x against Rust). B, the new packages with the previous compiler, is 6.2% slower than A on the DATAGRAM echoes: the CPU profiles put the difference in an unchanged driver function whose instructions are the same in A, B and C but start at a different address mod 32 in B, so it is most likely code placement (an inference: no hardware counters were read), and the B → C step there is not read as a compiler gain. The other steady-state phases stay within 1.1% of A; the stripped executable grows by 35,824 B (+1.7%) and a cold `--release` build takes 4.22 s against 4.30 s with the previous compiler. Every ratio of the single handshakes, the steady-state phases, the 200 handshakes and the `fs_ops`, `sqlite` and `opus` steps is also given as the median of the 9 paired per-round ratios (with min and P95) in the benchmark README; the two statistics agree within 0.8 points on every steady-state phase and on the 200 handshakes. The AMD EPYC cloud VM type (SHA-NI and VAES) could not be measured at this revision; its last measurement, of `4d56f1dd` (steady state 0.74x–0.96x, handshakes 0.95x / 0.93x, worst the 256 KiB echo stream at 0.74x, mostly the 10 MB DATAGRAM digest's byte-at-a-time `pattern` loop), is kept in the benchmark README and labelled as such. Whole-process wall time favours Pion on the QUIC workloads partly because the Rust side's first TLS RNG draw seeds the `aws-lc` DRBG from CPU jitter entropy (most of the Rust `setup` of 51.2–53.6 ms on this host), while the benchmark gives Pion a deterministic counter as its entropy source. Both sides compress with the C libzstd at level 3 with the same 2 MiB window (`window_log = 21`): with the same libzstd version the output is byte-for-byte the same size (965,527 B for the 16 MiB upload, 2,009,395 B for the 32 MiB relay); on the benchmark host the system libzstd 1.5.5 (Pion) and the crate's bundled 1.6.0 (Rust) differ by 0.20% and 0.05%. `fs_ops` is dominated by `fsync` wait, the Rust `netwatch` snapshot includes a tokio runtime start, and `opus` compares the system C `libopus` (Pion) with the pure-Rust `opus-rs` (and hashes the PCM). Full tables, methodology and reproduction commands are in [`bench/shell_e2e/README.md`](bench/shell_e2e/README.md).

## Development & Verification

```sh
pionc fmt --check .
pionc check --json .
pionc test --json .
sh scripts/c-suite.sh            # every package's C11 test: -O2 -Werror, ASan+UBSan, TSan (in parallel)
pionc run packages/sqlite/e2e/threads
pionc run packages/udp/e2e/threads
pionc run packages/netwatch/e2e/threads
pionc run packages/fs_ops/e2e/threads
pionc run packages/opus/e2e/threads
pionc run packages/keyring/e2e/threads   # PION_KEYRING_SYSTEM_PROBE=1 also exercises the platform store
pionc run packages/audio_loopback/e2e/threads   # synthetic streams + loopback -> Opus round trip
pionc run packages/zstd/e2e/threads
PIONC=/path/to/pionc sh packages/zstd/bench/run_bench.sh   # zstd head-to-head vs the Rust `zstd` crate (same libzstd)
PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh     # whole-stack end-to-end + Pion <-> Rust interop (needs network, cargo)
PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh   # whole-stack head-to-head vs Rust --release
```

## License

MIT — see [LICENSE](LICENSE).
