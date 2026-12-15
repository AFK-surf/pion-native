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

All eight packages, together with the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`, `http1`, `http2`, `http_client`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`, `portmapper`, `mdns`, `mainline_dht`, `adb_proto`, `updater`) at pinned tags and the standard library's `json` and `dial`, run in one Pion program on real UDP and TCP sockets, files, SQLite, libzstd, libopus and the system audio and keychain libraries, with no duplicate package copies (`W_DUPLICATE_PACKAGE` / `W_STD_DUPLICATE`: 0). The same program is measured head to head against a Rust `--release` (fat LTO) twin: `noq-proto` + `noq-udp` + `rustls`, the `zstd` crate's libzstd, `httparse` + `tungstenite`, `rusqlite`, `std::fs` + `libc`, `opus-rs` and `netwatch`. Every run's stdout must be byte-identical across the two, every run must report every phase of its workload, and the zstd output bytes must be constant across rounds and within 5% of Rust's.

Real-UDP QUIC interop passes in both directions, Pion client with Rust server and Rust client with Pion server, over X25519 and X25519MLKEM768. Each run covers a zstd stream upload, DATAGRAM echoes across a NAT rebinding, and an echo stream after the migration.

A is `05021080` with `pionc` `c462ef48` and `crypto_accel` 0.1.13. B uses
`pionc` `19f9f746` and `crypto_accel` 0.1.14. Both use the same benchmark
as the previous revision. All 32 interop combinations passed. X denotes
X25519 and PQ denotes X25519MLKEM768.

### Xeon

The 256 KiB echo including the digest was faster in B than in A and Rust in
all nine rounds. The digest accounts for most of that clock. The stream alone
took 5.012 ms in B versus 4.623 ms in Rust. B also trailed Rust on DATAGRAM
echoes in eight rounds out of nine. All three implementations took 171–214 ms
in the first two rounds and 108–132 ms in the last seven. No retransmissions
were reported. The A and B medians differ by just 0.007 ms.

For 200 PQ handshakes the ratio of medians favors B over A (1.0461×), while
the paired median favors A (0.9922×). The same reversal appears in the stream
alone, netwatch and SQLite. Both uploads and relay beat Rust in every round.
B used more peak memory than Rust for relay and storage. The single
handshakes in both uploads and DATAGRAM took longer in B than in A.

The stripped Pion executable stayed at 2,163,080 bytes (2.163 MB) in A and B.
Rust occupied 7,488,224 bytes (7.488 MB). B saved 5,325,144 bytes (71.11%)
against Rust. Sizes use decimal MB.

Phase times are medians in ms after one warm-up and nine alternating rounds.
Each comparison shows the ratio of medians (percentage relative to 1), then
the paired median [min, P95]. Above 1 favors B.

| Workload | A | B | Rust | A/B | Rust/B |
|---|---:|---:|---:|---:|---:|
| Upload X · upload | 95.6370 | 92.9500 | 132.6610 | 1.0289× (+2.89%) · 1.0329 [0.9889, 1.1576] | 1.4272× (+42.72%) · 1.4360 [1.3828, 1.5860] |
| Upload PQ · upload | 99.0010 | 93.1460 | 134.3810 | 1.0629× (+6.29%) · 1.0647 [0.9287, 1.5104] | 1.4427× (+44.27%) · 1.4431 [1.0476, 1.5972] |
| DATAGRAM · 10,000 echoes | 116.3480 | 116.3550 | 113.3650 | 0.9999× (-0.01%) · 0.9933 [0.8847, 1.1036] | 0.9743× (-2.57%) · 0.9414 [0.8561, 1.0842] |
| DATAGRAM · echo + digest | 43.3450 | 40.9930 | 61.1400 | 1.0574× (+5.74%) · 1.0470 [1.0120, 1.1168] | 1.4915× (+49.15%) · 1.4995 [1.0737, 1.6605] |
| DATAGRAM · digest | 38.3690 | 35.8910 | 56.4280 | 1.0690× (+6.90%) · 1.0611 [0.9957, 1.1185] | 1.5722× (+57.22%) · 1.5687 [1.1603, 1.7693] |
| DATAGRAM · echo less digest | 5.0330 | 5.0120 | 4.6230 | 1.0042× (+0.42%) · 0.9964 [0.9198, 1.1341] | 0.9224× (-7.76%) · 0.9308 [0.5121, 1.0327] |
| 200 X · handshakes | 108.8640 | 107.5590 | 119.2520 | 1.0121× (+1.21%) · 1.0211 [0.9873, 1.0733] | 1.1087× (+10.87%) · 1.1149 [1.0653, 1.1781] |
| 200 PQ · handshakes | 163.4580 | 156.2580 | 164.7410 | 1.0461× (+4.61%) · 0.9922 [0.9001, 1.0597] | 1.0543× (+5.43%) · 1.0543 [0.7270, 1.3592] |
| Relay · transfer | 196.4920 | 190.5580 | 271.3910 | 1.0311× (+3.11%) · 1.0437 [0.8965, 1.2225] | 1.4242× (+42.42%) · 1.4280 [1.2447, 1.5336] |
| Storage · netwatch | 0.1444 | 0.1257 | 1.4546 | 1.1481× (+14.81%) · 0.9793 [0.5331, 1.4348] | 11.5682× (+1056.82%) · 11.0391 [2.9945, 13.5812] |
| Storage · fs_ops | 350.6258 | 346.7816 | 351.4273 | 1.0111× (+1.11%) · 1.0226 [0.9513, 1.2687] | 1.0134× (+1.34%) · 1.0122 [0.9212, 1.1494] |
| Storage · SQLite | 28.4439 | 28.3027 | 29.5178 | 1.0050× (+0.50%) · 0.9980 [0.9202, 1.1944] | 1.0429× (+4.29%) · 1.0503 [0.9183, 1.2442] |
| Storage · Opus | 31.8911 | 30.9299 | 54.1875 | 1.0311× (+3.11%) · 1.0263 [0.9653, 1.1504] | 1.7519× (+75.19%) · 1.7439 [1.6822, 2.1265] |

The latest AMD EPYC results remain those of `4d56f1dd`. No EPYC instance was available for this run.

See the [full results](bench/shell_e2e/README.md#head-to-head-results)
for process times, peak memory, phase boundaries, per-round DATAGRAM results
and CPU profiles.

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
