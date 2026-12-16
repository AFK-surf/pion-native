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

A is [`e39f1a51`](https://github.com/AFK-surf/pion-native/commit/e39f1a513240d3c62ea7f13d1316392ca0b92c6c)
with `pionc` `d73fd5ede15833656a488865c54849404eab517a`, `quic` 0.3.11 and `iroh_endpoint` 0.3.5.
B uses `pionc` `4dead7c2780eacdf6dbba65759176e81909e1d0f`, `quic` 0.3.13 and `iroh_endpoint` 0.3.6.
Both new tags resolve to `fd3d2b70560b07282b788d03f7ae9af0157158f5`.
The benchmark sources, `crypto_accel` 0.1.15 and Rust twin are unchanged.
A/B measures the three updates together. The default end-to-end run passed
all eight pairings. On the same Xeon, all 32 combinations passed for the four builds
(A, B, Rust and a stripped copy of A) across both key exchange groups.
Local checks passed for 142 Pion tests, 24 C runs, SQLite link modes and eight thread suites.
X means X25519 and PQ means X25519MLKEM768.

### Xeon

B took 123.075 ms for 10,000 DATAGRAM echoes versus 123.481 ms in A and
120.492 ms in Rust. B beat A in six rounds and lost to Rust in all nine.
No implementation resent a DATAGRAM. B also trailed Rust on the isolated
256 KiB echo. B had lower median wall time than Rust on all seven workloads,
including setup. Relay and storage used more median peak memory than Rust.

Against A, B improved median wall time on the X upload, DATAGRAM and both
handshake groups. PQ upload, relay and storage took longer. Relay transfer
lost eight rounds. The digest, combined echo, isolated echo, netwatch and
file operations also had higher medians. All 13 phase comparisons against A
changed direction at least once. Median peak RSS tied on four workloads,
and the maximum for X upload rose by 0.131072 MB. Stripping removed the
size difference between A and the batch experiment, while B saved 4,096 bytes.

Each Pion build compressed the upload to 967,499 bytes and the relay to
2,010,425 bytes. Rust produced 965,527 and 2,009,395 bytes respectively.

Linux 6.6.159+ x86-64, Intel(R) Xeon(R) CPU @ 2.20GHz, 12 logical CPUs.
GNU ld 2.42, rustc 1.100.1, SQLite 3.45.1, system libzstd 1.5.5 and libopus 1.4.
One-minute load averages were 2.02 before and 1.92 after.
The cgroup recorded zero throttled periods before and after timing.
The RSS probe (`/bin/true`) measured 1,152 KiB.

One warm-up and nine alternating rounds per workload produced matching stdout
in all 210 runs. Times are medians [min, nearest-rank P95] in ms. Ratios show
the ratio of medians (change from 1), paired median [min, P95] and B's wins.
Above 1 favors B. Wall and CPU use the 0.01 ms round readings.

| Workload · ms | A | B | rust | A/B · paired · wins | rust/B · paired · wins |
|---|---:|---:|---:|---:|---:|
| Upload X · upload | 102.2130 [100.3520, 104.3860] | 101.2020 [100.6340, 102.5660] | 145.5460 [144.8460, 147.6570] | 1.0100× (+1.00%) · 1.0089 [0.9923, 1.0177] · 7/9 | 1.4382× (+43.82%) · 1.4357 [1.4184, 1.4588] · 9/9 |
| Upload PQ · upload | 100.8970 [100.2180, 103.1860] | 102.3760 [100.0450, 105.7410] | 146.6150 [143.5490, 148.7300] | 0.9856× (-1.44%) · 0.9887 [0.9516, 1.0122] · 4/9 | 1.4321× (+43.21%) · 1.4339 [1.3884, 1.4478] · 9/9 |
| DATAGRAM · 10,000 echoes | 123.4810 [122.1450, 126.0060] | 123.0750 [121.5690, 124.9740] | 120.4920 [118.4570, 123.6200] | 1.0033× (+0.33%) · 1.0076 [0.9812, 1.0238] · 6/9 | 0.9790× (-2.10%) · 0.9807 [0.9529, 0.9995] · 0/9 |
| DATAGRAM · echo + digest | 44.0360 [43.8760, 44.1410] | 44.1120 [43.8560, 44.6560] | 66.6670 [66.5030, 67.1720] | 0.9983× (-0.17%) · 0.9981 [0.9839, 1.0057] · 3/9 | 1.5113× (+51.13%) · 1.5165 [1.4899, 1.5290] · 9/9 |
| DATAGRAM · digest | 38.7190 [38.6670, 38.7890] | 38.7890 [38.7470, 39.1230] | 61.4890 [61.3800, 62.0720] | 0.9982× (-0.18%) · 0.9970 [0.9897, 1.0007] · 1/9 | 1.5852× (+58.52%) · 1.5846 [1.5689, 1.6013] · 9/9 |
| DATAGRAM · echo less digest | 5.2520 [5.1920, 5.4680] | 5.3490 [5.0990, 5.5480] | 5.1520 [5.0900, 5.4030] | 0.9819× (-1.81%) · 0.9911 [0.9429, 1.0715] · 4/9 | 0.9632× (-3.68%) · 0.9561 [0.9263, 1.0596] · 4/9 |
| 200 X · handshakes | 112.1190 [110.0990, 115.9930] | 111.1380 [110.0300, 114.9810] | 122.9370 [120.7440, 128.2140] | 1.0088× (+0.88%) · 1.0069 [0.9762, 1.0208] · 7/9 | 1.1062× (+10.62%) · 1.1056 [1.0501, 1.1536] · 9/9 |
| 200 PQ · handshakes | 156.1330 [155.5480, 157.6190] | 155.3630 [154.7880, 156.9060] | 157.1020 [155.8830, 158.6730] | 1.0050× (+0.50%) · 1.0047 [0.9951, 1.0146] · 6/9 | 1.0112× (+1.12%) · 1.0081 [0.9978, 1.0251] · 8/9 |
| Relay · transfer | 201.0280 [199.0480, 207.6090] | 202.2860 [200.2830, 209.7130] | 290.4970 [287.8550, 298.3540] | 0.9938× (-0.62%) · 0.9925 [0.9829, 1.0366] · 1/9 | 1.4361× (+43.61%) · 1.4370 [1.3838, 1.4632] · 9/9 |
| Storage · netwatch | 0.1494 [0.1474, 0.1709] | 0.1499 [0.1444, 0.1640] | 1.4915 [1.4482, 1.6286] | 0.9969× (-0.31%) · 1.0027 [0.9012, 1.1572] · 5/9 | 9.9509× (+895.09%) · 10.0022 [9.0930, 11.2768] · 9/9 |
| Storage · fs_ops | 346.5683 [336.9464, 394.7324] | 352.9341 [327.7891, 419.3958] | 361.2919 [353.1247, 388.8617] | 0.9820× (-1.80%) · 0.9907 [0.9412, 1.0530] · 3/9 | 1.0237× (+2.37%) · 1.0095 [0.9272, 1.1494] · 8/9 |
| Storage · SQLite | 30.0068 [28.7460, 31.5133] | 29.5591 [28.4499, 32.2877] | 30.3721 [29.3323, 35.0336] | 1.0151× (+1.51%) · 1.0151 [0.9401, 1.0748] · 6/9 | 1.0275× (+2.75%) · 1.0427 [0.9485, 1.1182] · 8/9 |
| Storage · Opus | 34.8344 [34.6647, 35.3613] | 34.7572 [34.5917, 35.4377] | 59.3613 [59.1540, 61.4307] | 1.0022× (+0.22%) · 1.0021 [0.9812, 1.0139] · 7/9 | 1.7079× (+70.79%) · 1.7043 [1.6813, 1.7716] · 9/9 |

| Workload · ms | A | B | rust | A/B · paired · wins | rust/B · paired · wins |
|---|---:|---:|---:|---:|---:|
| Upload X · WALL | 111.1400 [109.1900, 113.4800] | 109.9000 [109.7600, 111.2600] | 204.1400 [203.0200, 207.8700] | 1.0113× (+1.13%) · 1.0079 [0.9937, 1.0202] · 7/9 | 1.8575× (+85.75%) · 1.8498 [1.8276, 1.8923] · 9/9 |
| Upload PQ · WALL | 110.0300 [109.2900, 112.6300] | 111.4300 [108.9600, 114.7900] | 204.9200 [201.5200, 206.8200] | 0.9874× (-1.26%) · 0.9900 [0.9564, 1.0146] · 4/9 | 1.8390× (+83.90%) · 1.8419 [1.7852, 1.8600] · 9/9 |
| DATAGRAM · WALL | 172.2800 [170.9800, 175.1000] | 171.8100 [170.3000, 174.3900] | 243.4800 [240.8100, 245.7100] | 1.0027× (+0.27%) · 1.0041 [0.9847, 1.0191] · 6/9 | 1.4171× (+41.71%) · 1.4171 [1.3855, 1.4367] · 9/9 |
| 200 X · WALL | 131.3500 [128.9800, 135.9900] | 130.2700 [129.4700, 135.1600] | 191.0900 [188.7100, 197.0200] | 1.0083× (+0.83%) · 1.0068 [0.9729, 1.0163] · 7/9 | 1.4669× (+46.69%) · 1.4630 [1.3962, 1.5124] · 9/9 |
| 200 PQ · WALL | 176.8300 [176.1200, 178.5500] | 176.0800 [175.3100, 178.2900] | 226.0100 [224.6700, 227.8300] | 1.0043× (+0.43%) · 1.0015 [0.9947, 1.0160] · 6/9 | 1.2836× (+28.36%) · 1.2844 [1.2680, 1.2996] · 9/9 |
| Relay · WALL | 208.8700 [207.1800, 215.4100] | 210.2200 [208.1700, 217.6600] | 295.8300 [293.3300, 303.9100] | 0.9936× (-0.64%) · 0.9928 [0.9859, 1.0348] · 1/9 | 1.4072× (+40.72%) · 1.4089 [1.3584, 1.4354] · 9/9 |
| Storage · WALL | 415.6000 [404.3200, 464.4300] | 420.5300 [395.1400, 490.5200] | 455.6000 [446.5100, 488.2100] | 0.9883× (-1.17%) · 0.9950 [0.9468, 1.0481] · 4/9 | 1.0834× (+8.34%) · 1.0713 [0.9864, 1.1890] · 8/9 |

| Decimal MB | A | B | Rust | A/B | Rust/B |
|---|---:|---:|---:|---:|---:|
| Stripped | 2.175368 | 2.171272 | 7.488224 | 1.0019× (+0.19%) | 3.4488× (+244.88%) |
| Upload X · median peak RSS | 11.665408 | 11.665408 | 12.582912 | 1.0000× (+0.00%) | 1.0787× (+7.87%) |
| Upload X · max peak RSS | 11.796480 | 11.927552 | 12.713984 | 0.9890× (-1.10%) | 1.0659× (+6.59%) |
| Upload PQ · median peak RSS | 11.927552 | 11.665408 | 12.713984 | 1.0225× (+2.25%) | 1.0899× (+8.99%) |
| Upload PQ · max peak RSS | 11.927552 | 11.796480 | 12.845056 | 1.0111× (+1.11%) | 1.0889× (+8.89%) |
| DATAGRAM · median peak RSS | 6.029312 | 5.898240 | 7.864320 | 1.0222× (+2.22%) | 1.3333× (+33.33%) |
| DATAGRAM · max peak RSS | 6.029312 | 6.029312 | 7.995392 | 1.0000× (+0.00%) | 1.3261× (+32.61%) |
| 200 X · median peak RSS | 5.111808 | 5.111808 | 7.340032 | 1.0000× (+0.00%) | 1.4359× (+43.59%) |
| 200 X · max peak RSS | 5.242880 | 5.242880 | 7.471104 | 1.0000× (+0.00%) | 1.4250× (+42.50%) |
| 200 PQ · median peak RSS | 5.111808 | 5.111808 | 7.471104 | 1.0000× (+0.00%) | 1.4615× (+46.15%) |
| 200 PQ · max peak RSS | 5.242880 | 5.242880 | 7.602176 | 1.0000× (+0.00%) | 1.4500× (+45.00%) |
| Relay · median peak RSS | 12.058624 | 12.058624 | 10.878976 | 1.0000× (+0.00%) | 0.9022× (-9.78%) |
| Relay · max peak RSS | 12.058624 | 12.058624 | 11.141120 | 1.0000× (+0.00%) | 0.9239× (-7.61%) |
| Storage · median peak RSS | 9.134080 | 9.015296 | 8.519680 | 1.0132× (+1.32%) | 0.9450× (-5.50%) |
| Storage · max peak RSS | 9.392128 | 9.146368 | 8.781824 | 1.0269× (+2.69%) | 0.9601× (-3.99%) |

### Reusing QUIC output batches

B0 is the pin update alone. B1 also gave each side a reusable `quic::OutputBatch`
in its turn loop. It consumed packets, connection events and endpoint events in
order and left the server's per-connection settle loop unchanged. One warm-up
and five alternating rounds with A, B0 and B1 produced matching stdout in all
126 runs. Wins here count B1. The B0/B1 ratio of medians was 1.0214× for
DATAGRAM, but B1 lost four of five X uploads and three of five PQ uploads.
Neither handshake group showed a consistent benefit. Stripped size grew from
2.171272 to 2.175368 MB. We kept B0 as B.

| Workload · ms | B0 | B1 | A | B0/B1 · paired · wins | A/B1 · paired · wins |
|---|---:|---:|---:|---:|---:|
| Upload X · upload | 102.0980 [101.3990, 102.7310] | 102.3170 [101.7950, 104.8080] | 102.3560 [101.8850, 103.1930] | 0.9979× (-0.21%) · 0.9961 [0.9741, 1.0076] · 1/5 | 1.0004× (+0.04%) · 1.0004 [0.9747, 1.0137] · 3/5 |
| Upload PQ · upload | 101.4000 [100.4770, 104.0500] | 103.5870 [102.6840, 103.9880] | 103.0890 [102.3630, 104.8060] | 0.9789× (-2.11%) · 0.9875 [0.9688, 1.0022] · 2/5 | 0.9952× (-0.48%) · 0.9969 [0.9917, 1.0079] · 2/5 |
| DATAGRAM · 10,000 echoes | 124.4820 [122.3190, 126.4590] | 121.8740 [121.7040, 122.3870] | 124.8810 [123.4100, 129.7860] | 1.0214× (+2.14%) · 1.0193 [1.0037, 1.0391] · 5/5 | 1.0247× (+2.47%) · 1.0236 [1.0084, 1.0658] · 5/5 |
| 200 X · handshakes | 111.3670 [110.4710, 115.3390] | 111.6710 [110.5490, 111.7710] | 111.7730 [110.4230, 114.7230] | 0.9973× (-0.27%) · 1.0009 [0.9884, 1.0325] · 3/5 | 1.0009× (+0.09%) · 1.0062 [0.9885, 1.0264] · 4/5 |
| 200 PQ · handshakes | 156.3610 [155.8230, 157.7140] | 156.5200 [155.2660, 157.8240] | 157.1280 [156.0080, 157.3910] | 0.9990× (-0.10%) · 1.0032 [0.9907, 1.0076] · 3/5 | 1.0039× (+0.39%) · 0.9981 [0.9958, 1.0137] · 2/5 |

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
