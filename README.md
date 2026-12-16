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
| [`zstd`](packages/zstd) | `0.1.1` | MIT | Zstandard (RFC 8878) over the system `libzstd`: thread-safe one-shot compression (any level, explicit `window_log`, byte-identical to libzstd) and decompression with a hard `max_output` (no header-sized allocation, bomb-proof for frames with and without a recorded size, multi-frame and skippable input), plus streaming `Decoder` (input cut anywhere, frame boundaries, per-step output cap, `max_window_log`) and `Encoder` (`*_into` / `flush` / `finish` / `reset`). The native twin of the pure-Pion `pion-packages` `zstd` |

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

A is [`ad262fee`](https://github.com/AFK-surf/pion-native/commit/ad262fee447332e33a7cc690b497ed9cd941a67f)
with `pionc` `4dead7c2780eacdf6dbba65759176e81909e1d0f`, `quic` 0.3.13 and `iroh_endpoint` 0.3.6.
B0 updates `pionc` to `1c9c44f7d3a92360c327e982129c0a49d164cedf`, `quic` to 0.3.14
and `iroh_endpoint` to 0.3.7. Both tags resolve to `a4ca5429d17b99801ab8e17ad3ec7e0c88be1dca`.
B1 adds one reusable `quic::OutputBatch` per endpoint. It drains packets with their path
and ECN metadata, then connection events, then server endpoint events after each
`ingest_into` and `poll_into`. The send window and verification rules are unchanged.
A/B0 measures the three updates together. B0/B1 isolates batch reuse.

### Xeon

Linux 6.6.159+ x86_64, Intel(R) Xeon(R) CPU @ 2.20GHz, 12 logical CPUs.
The Pion builds used published Linux x86-64 toolchains with `--release` and GNU ld 2.44.
Rust used rustc 1.100.1, `--release --locked`, fat LTO and GNU ld 2.42.
The test host used SQLite 3.45.1, libzstd 1.5.5 and libopus 1.4.
One-minute load averages were 1.71 before and 1.81 after.
The cgroup recorded zero throttled periods before and after the run.
The RSS probe (`/bin/true`) measured 1,152 KiB.

All 32 server/client/group combinations passed. Each workload ran once to warm up,
then nine times, alternating A, B0, B1, Rust with the reverse order. All 280 runs
matched stdout within each workload. X means X25519 and PQ means X25519MLKEM768.
Times in ms show median [min, nearest-rank P95]. With nine rounds P95 is the maximum.
Each ratio shows the ratio of medians (change from 1), the paired median [min, P95]
and wins for the denominator. Ratios above 1 favor the denominator.
Process wall and CPU use the 0.01 ms round readings. A range spanning 1 is marginal.

**B1 is retained.** For 10,000 DATAGRAM echoes the median fell from 118.736 ms
(B0) to 116.779 ms (B1). The paired B0/B1 median was 1.0167× (+1.67%),
with eight wins out of nine and a range of 0.9931–1.0362×. That clears the
selection rule of 1% and seven wins. Both upload phases also cleared the
1.35× threshold against Rust in every pair. PQ upload was marginal against
B0 (ratio of medians 0.9957×, paired median 1.0022×).

DATAGRAM was the weakest of the five steady-state phases against Rust.
Rust/B1 was 1.0312× by medians and 1.0213× paired [1.0030, 1.0632], nine wins.
All five stayed above parity in every pair on this host. The isolated echo
and SQLite had higher median throughput than Rust but crossed parity by round.
B1 had lower median wall and CPU times than Rust on all seven workloads.
Relay setup and handshake took longer than Rust's, and both relay and storage
had higher median peak RSS.

Against A, B1 took longer on PQ handshakes, relay transfer, netwatch, file
operations and SQLite by median time. PQ upload and both handshake workloads
had higher median wall times, as did storage. Relay wall time tied at 207.66 ms. Storage used more peak memory
by median, DATAGRAM used less and five medians tied. Stripped size was unchanged.
No DATAGRAMs were resent. Upload and relay compressed to 967,499 and 2,010,425
bytes in Pion and 965,527 and 2,009,395 bytes in Rust.

### Phase times

| ms | A | B1 | Rust | A/B1 · paired · wins | Rust/B1 · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 101.1240 [99.5100, 102.7820] | 99.1120 [98.8780, 104.1570] | 147.4310 [144.3930, 148.3650] | 1.0203× (+2.03%) · 1.0186 [0.9554, 1.0370] · 8/9 | 1.4875× (+48.75%) · 1.4808 [1.4231, 1.4957] · 9/9 |
| Upload PQ | 101.3530 [98.4310, 103.2860] | 101.2890 [98.3440, 103.2830] | 146.9080 [144.3390, 148.8170] | 1.0006× (+0.06%) · 1.0073 [0.9562, 1.0440] · 5/9 | 1.4504× (+45.04%) · 1.4397 [1.4202, 1.4945] · 9/9 |
| 10,000 DATAGRAM echoes | 122.4400 [120.6200, 123.6000] | 116.7790 [115.7430, 118.2820] | 120.4230 [117.1290, 123.3790] | 1.0485× (+4.85%) · 1.0457 [1.0338, 1.0679] · 9/9 | 1.0312× (+3.12%) · 1.0213 [1.0030, 1.0632] · 9/9 |
| Echo + digest | 43.5160 [42.9650, 44.4920] | 43.0460 [42.7240, 43.6580] | 66.6670 [66.5710, 67.2780] | 1.0109× (+1.09%) · 1.0133 [0.9956, 1.0379] · 7/9 | 1.5487× (+54.87%) · 1.5529 [1.5270, 1.5590] · 9/9 |
| Digest | 38.1160 [37.9510, 38.9560] | 38.0890 [37.9670, 38.3090] | 61.4920 [61.3800, 61.7020] | 1.0007× (+0.07%) · 1.0017 [0.9913, 1.0240] · 5/9 | 1.6144× (+61.44%) · 1.6139 [1.6052, 1.6199] · 9/9 |
| Echo less digest | 5.3950 [5.0080, 5.7970] | 4.8250 [4.7570, 5.3490] | 5.1750 [5.0970, 5.6700] | 1.1181× (+11.81%) · 1.0920 [1.0264, 1.1474] · 9/9 | 1.0725× (+7.25%) · 1.0765 [0.9675, 1.1367] · 8/9 |
| 200 X handshakes | 110.0870 [109.0690, 112.3280] | 109.9920 [109.2660, 114.2680] | 121.1860 [120.4550, 123.8070] | 1.0009× (+0.09%) · 0.9970 [0.9552, 1.0086] · 3/9 | 1.1018× (+10.18%) · 1.0978 [1.0599, 1.1302] · 9/9 |
| 200 PQ handshakes | 151.0210 [150.6770, 151.9010] | 151.1120 [150.2440, 152.9510] | 157.6580 [155.7440, 161.1740] | 0.9994× (-0.06%) · 1.0044 [0.9861, 1.0089] · 5/9 | 1.0433× (+4.33%) · 1.0433 [1.0336, 1.0665] · 9/9 |
| Relay transfer | 199.8270 [196.4410, 209.9790] | 199.9960 [197.4850, 212.9380] | 294.4190 [289.0330, 303.9540] | 0.9992× (-0.08%) · 0.9915 [0.9363, 1.0633] · 4/9 | 1.4721× (+47.21%) · 1.4671 [1.3952, 1.4809] · 9/9 |
| Netwatch | 0.1577 [0.1460, 0.2009] | 0.1633 [0.1425, 0.1836] | 1.5062 [1.4700, 1.6112] | 0.9654× (-3.46%) · 0.9722 [0.8652, 1.3199] · 3/9 | 9.2213× (+822.13%) · 9.4281 [8.1509, 11.2481] · 9/9 |
| File operations | 358.1217 [340.4670, 378.8779] | 361.7424 [336.1461, 377.0316] | 372.6490 [365.5587, 386.4070] | 0.9900× (-1.00%) · 0.9890 [0.9323, 1.0769] · 4/9 | 1.0302× (+3.02%) · 1.0473 [1.0024, 1.0958] · 9/9 |
| SQLite | 30.1074 [29.1105, 30.8223] | 30.1810 [28.5249, 31.3737] | 30.5625 [29.3566, 32.9791] | 0.9976× (-0.24%) · 1.0006 [0.9665, 1.0312] · 5/9 | 1.0126× (+1.26%) · 1.0245 [0.9645, 1.1151] · 6/9 |
| Opus | 34.5722 [34.3689, 34.9689] | 34.4916 [34.3911, 35.1116] | 59.3123 [59.2079, 59.6716] | 1.0023× (+0.23%) · 1.0004 [0.9876, 1.0081] · 5/9 | 1.7196× (+71.96%) · 1.7182 [1.6995, 1.7270] · 9/9 |

### Size and peak memory

Peak RSS in decimal MB, median / maximum. Size in bytes after stripping.

| Workload | A | B0 | B1 | rust |
| --- | --- | --- | --- | --- |
| Upload X | 11.665408 / 11.796480 | 11.665408 / 11.796480 | 11.665408 / 11.796480 | 12.582912 / 12.713984 |
| Upload PQ | 11.665408 / 11.796480 | 11.665408 / 11.927552 | 11.665408 / 11.796480 | 12.713984 / 12.845056 |
| DATAGRAM | 5.898240 / 6.029312 | 5.898240 / 6.029312 | 5.767168 / 6.029312 | 7.864320 / 7.995392 |
| 200 X | 5.111808 / 5.111808 | 5.111808 / 5.242880 | 5.111808 / 5.242880 | 7.340032 / 7.471104 |
| 200 PQ | 5.111808 / 5.242880 | 5.111808 / 5.111808 | 5.111808 / 5.242880 | 7.471104 / 7.602176 |
| Relay | 12.058624 / 12.189696 | 12.058624 / 12.189696 | 12.058624 / 12.189696 | 10.878976 / 11.010048 |
| Storage | 9.003008 / 9.400320 | 9.142272 / 9.404416 | 9.015296 / 9.269248 | 8.912896 / 9.175040 |
| Stripped | 2172688 | 2172688 | 2172688 | 7488224 |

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
