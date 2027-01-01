# pion-native

Official cross-platform native/FFI runtime bridge packages for [Pion](https://github.com/AFK-surf/pion).

## Architecture Boundary

- [`AFK-surf/pion`](https://github.com/AFK-surf/pion) (`std`) stays free of heavy third-party dependencies and keeps `libpionrt.a < 64 KB`.
- [`AFK-surf/pion-packages`](https://github.com/AFK-surf/pion-packages) stays 100% pure Pion, zero-C, and Wasm32-compatible.
- **`AFK-surf/pion-native`** hosts safe, auditable, cross-platform C11 FFI bindings to widely deployed native libraries, with generation-checked handle tables, per-connection synchronization, and opaque Pion handle types.

## Packages

| Package | Version | License | Description |
| --- | --- | --- | --- |
| [`sqlite`](packages/sqlite) | `0.5.2` | MIT | Safe cross-platform SQLite 3 runtime binding (`Db`, `Stmt`, prepared statements, transactions, nested savepoints, WAL checkpoints, busy timeout) plus one-call binary row frames (`query_all_binary`, `execute`), a bounded statement cache, reusable column buffers, throttled WAL checkpoints, memory release and sampling, native commit / page-cache / statement counters, progress-handler budgets, cross-thread `interrupt`, deadlock-free online backup (`backup_to`, hot WAL snapshots), `db_filename`, and a bundled SQLite 3.55.0 amalgamation on Android and Windows that a host already linking its own SQLite can leave out (`PION_SQLITE_EXTERNAL`) |
| [`udp`](packages/udp) | `0.1.11` | MIT | QUIC-grade non-blocking UDP sockets: multi-socket poller with cross-thread wake, shared-port IPv4/IPv6 multicast, ECN, DSCP, destination address / interface reporting, source address selection, Linux GSO/GRO + `recvmmsg`/`sendmmsg`, Apple `sendmsg_x`/`recvmsg_x`, Windows `WSASendMsg`/`WSARecvMsg` |
| [`tcp`](packages/tcp) | `0.1.4` | MIT | Non-blocking TCP client streams without a `World`: background dials that try IPv4 and IPv6 addresses 250 ms apart (RFC 8305) and name lookups, both cancellable at once even while the system resolver hangs, a multi-stream poller with cross-thread wake, `TCP_NODELAY`, no `SIGPIPE`, and a check for a local address lost in a network change |
| [`aio`](packages/aio) | `0.15.10` | MIT | One IO interface for sockets, files and tasks with exchangeable implementations, after Zig's `std.Io`: io_uring, epoll with a thread pool, IOCP on Windows, kqueue on macOS and iOS, threads or a single thread, and a scripted fake for tests; files by name, addresses and UDP; groups, cancel and time limits, and batches with many operations under way in one thread, where one standing receive serves a whole connection. Linux, Windows (since v0.2.0), macOS and iOS (since v0.3.0), all but Linux checked for correctness only, not yet measured, and iOS only compiled; on Android `Io::open` answers `Unsupported` |
| [`netwatch`](packages/netwatch) | `0.3.3` | MIT | Network interface snapshots (flags, MAC, IPv4/IPv6 prefixes, IPv6 scope ids and address flags), default route and gateway, handle-based change monitoring (Linux netlink, BSD/Darwin `getifaddrs` + `PF_ROUTE`, Windows IP Helper, no WMI), and the system DNS servers of the active network on five platforms (Android `ConnectivityManager` over JNI, Linux/BSD `resolv.conf`, macOS/iOS libresolv, Windows IP Helper). Windows display names can be queried by the stable adapter name. |
| [`fs_ops`](packages/fs_ops) | `0.5.1` | MIT | OS filesystem primitives: root-confined no-follow I/O (`openat` + `O_NOFOLLOW`), crash-safe atomic writes, no-replace publish (`renameatx_np` / `renameat2`) with directory flushes one by one or by batch, `F_FULLFSYNC`, Windows paths past `MAX_PATH`, `flock` / `LockFileEx` locks, copy-on-write clones (`clonefile` / `FICLONE`), positional streaming handles, in-place log rotation, nanosecond timestamps and allocation counts, directory listings with no-follow metadata, links, timestamps, OS random bytes, monotonic and wall clocks, the user's home and standard directories (XDG / `~/Library` / Known Folders), Windows environment expansion and residue-free writability probes, volume comparison, and atomic path exchange where supported |
| [`sysproxy`](packages/sysproxy) | `0.1.1` | MIT | Read-only system proxy snapshots (manual endpoints, bypass entries, PAC URL and discovery flag) on macOS, Windows and Linux |
| [`keyring`](packages/keyring) | `0.3.2` | MIT | OS secret storage without UI dependencies: macOS / iOS Keychain (`SecItem*`, biometric `SecAccessControl` policies), Windows Credential Manager, Android Keystore AES-GCM over JNI, and a private `0600` atomic file backend (hashed entry names, no-follow, zeroed on delete) for Linux, headless hosts and tests; unsupported access policies are refused, never downgraded; legacy credentials (libsecret, Windows Credential Manager targets, DPAPI files, the macOS login keychain, Android Keystore aliases, older keyring names) read and migrated with verify-before-delete |
| [`audio_loopback`](packages/audio_loopback) | `0.2.1` | MIT | System audio loopback capture without UI dependencies: macOS 14.2+ Core Audio process taps (own process excluded, or the open refused), int16 / int32 / float32 interleaved and non-interleaved tap formats, Windows WASAPI loopback, the Linux PulseAudio / PipeWire monitor source through a run-time `dlopen` (no build-time library) with a bounded, cancellable open, as fixed 10–60 ms f32 / i16 PCM blocks at 16 / 24 / 48 kHz from an allocation-free, lock-free sequence-locked ring (drop-oldest with counters), plus a deterministic synthetic source for headless tests |
| [`audio_out`](packages/audio_out) | `0.1.1` | MIT | PCM audio playback with a clock of what is heard right now (for pictures in step with sound): Core Audio on macOS, WASAPI on Windows, PulseAudio / PipeWire or ALSA loaded at run time on Linux; float32 and 16-bit samples, pause, seek, volume, `drain`; follows the default device, and plays on silently in real time while there is none; a fake device for tests |
| [`whisper`](packages/whisper) | `0.2.3` | MIT | Speech to text on the user's own machine with whisper.cpp 1.9.6: 16 kHz sound in, sentences with their times out, heard in a thread of its own, with progress and cancel; models are loaded down by their name and checked before the engine sees them, Chinese comes in simplified characters when asked; Metal on macOS and iOS, the processor on Linux, Windows and Android; the engine is a prebuilt library that the program ships |
| [`audio_stems`](packages/audio_stems) | `0.1.1` | MIT | Takes music apart on the user's own Mac, without Python: the voice and the rest with Leap Xe Vocal, or voice, bass, drums and the rest with SubRoformer, on the graphics processor of a Mac with one of Apple's processors (macOS 11 or later); a song of any length, sent and taken in pieces, with progress and cancel. What comes out is within 0.002 % of what the authors' own programs give with 64 bits (0.01 % where a stem is as good as silent), and a model's file is read as data, never carried out. The engine is a prebuilt library that the program ships, the models are loaded down by the user; elsewhere `Model::open` says `Unsupported`. [Every type and function](packages/audio_stems/API.md), [中文说明](packages/audio_stems/README.zh.md) |
| [`opus`](packages/opus) | `0.2.1` | MIT AND BSD-3-Clause | Opus (RFC 6716) with libopus 1.6.1 built in on every target (nothing to install or ship): stateful decoders (PCM16 / float, allocation-free reused-buffer decode, loss concealment, in-band FEC, `reset`), stateless packet inspection, and an encoder (VoIP / audio / restricted low-delay, bitrate, bandwidth, FEC, DTX) |
| [`zstd`](packages/zstd) | `0.1.3` | MIT | Zstandard (RFC 8878) over the system `libzstd`: thread-safe one-shot compression (any level, explicit `window_log`, byte-identical to libzstd) and decompression with a hard `max_output` (no header-sized allocation, bomb-proof for frames with and without a recorded size, multi-frame and skippable input), plus streaming `Decoder` (input cut anywhere, frame boundaries, per-step output cap, `max_window_log`) and `Encoder` (`*_into` / `flush` / `finish` / `reset`). The native twin of the pure-Pion `pion-packages` `zstd` |
| [`ffmpeg`](packages/ffmpeg) | `0.41.8` | MIT | **One line turns a film into another, as the `ffmpeg` command does, and nothing has to be installed.** Audio and video files over the FFmpeg that comes along (one line gets the one that draws text, or the one with x264 and x265), or the system's (5.1 or later): probe, stream per-packet and per-frame metadata, decode to RGBA (8 or 16 bits, HDR kept or as SDR) / PCM (16-bit or float) with scaling and resampling, seek to the exact picture, run filter graphs with one or several outputs, read subtitles as text or pictures, closed captions too, and burn them in, encode and mux to any container and encoder of that build, change the container, trim at keyframes, join and run bitstream filters without encoding again, read pictures and samples without a header, mark streams as default, forced and so on, put fonts into Matroska files and take them out; local files, bytes, ranges that the program fetches itself, and, only where the program says so, addresses (RTSP, RTMP, SRT, HTTP) to read from and send to. **[In the browser too](packages/ffmpeg/web)**: a package for JavaScript that opens, plays, cuts and exports films on the page. [Every type and function](packages/ffmpeg/API.md), [中文说明](packages/ffmpeg/README.zh.md) |
| [`ffmpeg_stream`](packages/ffmpeg_stream) | `0.3.3` | MIT | HLS (RFC 8216) and DASH (ISO/IEC 23009-1), recordings and live streams, played with `ffmpeg`: it says which address it needs and the program fetches it or refuses, so it opens no connection itself; seeking, choice of quality and of sound, `AES-128`, retries and holes that the program decides about, bounds on what is asked for and kept. [Every type and function](packages/ffmpeg_stream/API.md), [中文说明](packages/ffmpeg_stream/README.zh.md) |
| [`ffmpeg_devices`](packages/ffmpeg_devices) | `0.3.0` | MIT | Cameras, microphones and screens as input of `ffmpeg`: Linux (V4L2, PulseAudio or ALSA, X11) and Windows (DirectShow, GDI) over FFmpeg's `libavdevice`, macOS over AVFoundation; lists them, checks permission first, gives a picture and a sound on one clock that stay together over long recordings, and counts what was lost. |
| [`ffmpeg_player`](packages/ffmpeg_player) | `0.3.7` | MIT | Local audio and video player over `ffmpeg`, `ffmpeg_stream` and `audio_out`: audio-master clock (monotonic system clock for video-only), dual-thread file/bytes decoding, single-reader `Feed` / HLS & DASH `Stream` playback, `atempo` speed control (0.25x–4.0x), coalesced accurate seeking with keyframe preview, audio/subtitle track switching, non-blocking UI frame polling, and on macOS pictures that stay on the graphics card, for 4K and HDR. [中文说明](packages/ffmpeg_player/README.zh.md) |
| [`apple_network`](packages/apple_network) | `0.1.0` | MIT | macOS TLS connections with in-memory identities, Bonjour browse and advertising, and DNS-SD SRV queries. A bounded blocking event pump delivers asynchronous completions. Other platforms validate inputs and return `Unsupported`. |
| [`win_ops`](packages/win_ops) | `0.4.2` | MIT | Generic Windows OS primitives: Authenticode verification of PE files (`WinVerifyTrust`, no UI, whole-chain, offline or no revocation) with the verified signer's identity taken from the verified state (leaf certificate SHA-1 / SHA-256, issuer SHA-256, CN / O / L / C, subject DN, timestamp countersignature), UAC-elevated runs with exit codes and bounded waits (`ShellExecuteExW` `runas`, an argument list or a raw parameter string), `CommandLineToArgvW`-exact argument quoting, `IsUserAnAdmin`, Known Folders, named mutexes behind generation-checked handles, single-handle path security checks (no reparse point, local fixed volume, administrator owner + DACL policy) and admin-only or managed parent directory creation, SCM service management and hosting, `MoveFileExW`, HKLM / HKCU string / DWORD registry access, `SHChangeNotify(SHCNE_ASSOCCHANGED)`, waiting for a process by id, the raw command line (`GetCommandLineW`), `CreateProcessW` with a verbatim command line and a bounded wait, `.lnk` shortcuts read / written through `IShellLinkW` + `IPropertyStore` (AppUserModelID; balanced STA COM), `ShellExecuteW` `open`, `MessageBoxW` error boxes, `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)` and `GetSystemDirectoryW`; other platforms validate and return `Unsupported` |
| [`updater_sys`](packages/updater_sys) | `0.1.0` | MIT | What a program needs of the system to update itself on macOS, Linux and Windows: exchanging an app bundle in one step (`RENAME_SWAP`), crash-safe writes, an updater lock, code signature checks, starting and watching programs, HTTPS downloads, and telling whether a package manager, a store or a container manages the install |
| [`updater_cli`](packages/updater_cli) | `0.1.2` | MIT | The helper program that updates an app: signed manifests, a fixed `current` / `lkg` / `staged` layout on Windows, bundle exchange on macOS, versioned slots on Linux, a watched first start with rollback and quarantine, a migration barrier, and crash recovery |
| [`gpu`](packages/gpu) | `0.10.0` | MIT | Cross-platform offscreen 3D GPU access: buffers (vertex / 16- and 32-bit index / uniform), RGBA8 / sRGB / RG16F / RGBA16F / RGBA32F textures with mipmaps (all six minification filters, `generate_mipmaps`), samplers (wrap, filters, depth compare), render targets with depth and 4x MSAA (color and depth resolved, sampleable), depth-only shadow targets with sampleable depth and hardware compare samplers, pipelines (GLSL ES 3.00, MSL or HLSL, vertex layout, cull, depth, blend, polygon offset, up to 8 vertex streams with per-instance stepping; all-or-nothing batch creation, compiled concurrently on Metal with a per-device MSL library cache) and instanced and render passes, over OpenGL ES 3.0 (Linux / Android, EGL surfaceless, `dlopen`ed: no build-time library), Metal (macOS / iOS) and Direct3D 11 (Windows, hardware with WARP fallback); generation-checked handles, every vertex / index / uniform range and binding validated before a draw, and one top-left-origin convention with top-down RGBA8 / RGBA16F readback on every backend |
| [`seep_runtime`](packages/seep_runtime) | `0.4.1` | MIT | Cross-platform host runtime for Seep: `HttpHop` TLS/HTTP/1.1 Keep-Alive client, `meet/1` pairing and TCP/WebSocket relay host, and share host |
| [`seep_p2p`](packages/seep_p2p) | `0.2.1` | MIT | Pure native QUIC, WebSocket relay, and LAN network driver for Seep over `seep_quic`, `seep_lan`, `udp`, `tcp`, and `netwatch` |
| [`seep_node`](packages/seep_node) | `0.1.2` | MIT | Multi-group Seep sync node multiplexing per-group `SeepEngine` instances over a shared `seep_p2p::NetDriver` with generic SQLite storage and pluggable `GroupHost` backends |
| [`seep_fs_host`](packages/seep_fs_host) | `0.2.2` | MIT | Crash-safe, incremental native filesystem storage host for Seep synchronization over `fs_ops` and `sqlite` |
| [`seep_blind_host`](packages/seep_blind_host) | `0.2.1` | MIT | Native passive-storage host for Seep: streaming S3 (`SigV4`), WebDAV (`PUT+MOVE`), and relay mailbox (`seep_mailbox`) adapters over `seep_runtime::HttpHop`, durable SQLite row persistence (`BlindStateDb`) with atomic epoch-isolated rotation, bounded concurrency, incremental batch publishing, two-step garbage collection, and retired layout cleanup |
| [`pion_release`](packages/pion_release) | `0.2.0` | MIT | Publish signed desktop update feeds and optional SFDELTA1 patches over S3-compatible storage or GitHub Releases |

## Quick Start

Add `sqlite` from this Git-index registry:

```sh
pionc add sqlite --registry https://github.com/AFK-surf/pion-native.git
```

Or depend on it by path/git in `pion.toml`:

```toml
[dependencies]
sqlite = { git = "https://github.com/AFK-surf/pion-native.git", tag = "sqlite-v0.5.2", subdir = "packages/sqlite" }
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

`packages/sqlite` requires **SQLite >= 3.37.0** (for 64-bit `sqlite3_changes64` / `sqlite3_total_changes64`, enforced at compile time). Linux, macOS and iOS link against the platform's system SQLite library via `[link.<target>]` in `packages/sqlite/pion.toml`, while Android and Windows compile the vendored SQLite 3.55.0 amalgamation into the package:

| Target | Link config | System requirement |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["sqlite3"]` | System `libsqlite3` development library (`apt install libsqlite3-dev` / `dnf install sqlite-devel` / `apk add sqlite-dev`) |
| **macOS** (`[link.macos]`) | `libs = ["sqlite3"]` | Built-in macOS SDK `libsqlite3` (no extra install required) |
| **iOS** (`[link.ios]`) | `libs = ["sqlite3"]` | Built-in iOS SDK `libsqlite3.tbd` (no extra install required) |
| **Windows** (`[link.windows]`, v0.5.1) | `c_sources` += `native/pion_sqlite_amalgamation.c` (the vendored `native/vendor/sqlite3.c`), `-DPION_SQLITE_BUNDLED` + SQLite compile options (no `-DHAVE_USLEEP=1`, no `winsqlite3`) | Nothing: MinGW lacks `sqlite3.h` and older Windows `winsqlite3.dll` (< 3.37) lacks `RETURNING` / `sqlite3_changes64`, so the public-domain SQLite 3.55.0 amalgamation is compiled in (verified in Windows x86_64 CI). Supports `-DPION_SQLITE_EXTERNAL` when a host provides its own SQLite. See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). |
| **Android** (`[link.android]`, v0.3.0) | `c_sources` += `native/pion_sqlite_amalgamation.c` (the vendored `native/vendor/sqlite3.c`), `-DPION_SQLITE_BUNDLED` + SQLite compile options, `libs = ["m"]` | Nothing: the NDK ships no public `libsqlite3` for apps, so the public-domain SQLite 3.55.0 amalgamation is compiled in (`android_arm64`, `android_x64`). Supports `-DPION_SQLITE_EXTERNAL` when a host provides its own SQLite. See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). |

**Bundled link modes (Android and Windows; v0.4.0 / v0.5.1).** The amalgamation is one translation unit,
`native/pion_sqlite_amalgamation.c`, so a build picks exactly one SQLite copy for the process:

| Mode | How | Who provides `sqlite3_*` |
| --- | --- | --- |
| embedded (default) | `[link.android]` and `[link.windows]` as shipped | the amalgamation compiled into the package |
| external | `[link.dep.sqlite]` `cc_flags = ["-DPION_SQLITE_EXTERNAL"]` in the consumer's `pion.toml`; a host build that compiles `native/*.c` itself passes the define to both C sources | the host process (e.g. a binary that already links its own SQLite); `pion_sqlite_amalgamation.c` then defines no symbol, and `pion_sqlite.c` still compiles against `vendor/sqlite3.h` and refuses to open a connection when the provided library is older than 3.37.0 or built with `SQLITE_THREADSAFE=0` |

Two copies in one process would collide at link time (duplicate `sqlite3_*`) or, if one were
hidden, keep two lock tables for one file. `scripts/c-suite.sh` checks the three cases on every
CI host: embedded (the amalgamation is the only copy, no `-lsqlite3`), external (the
amalgamation unit has no `sqlite3_*` symbol; the C tests pass against a host-provided copy and
against the system library) and conflict (two copies fail to link). A consumer's `pion.toml`
chooses the external mode with `[link.dep.sqlite]` `cc_flags = ["-DPION_SQLITE_EXTERNAL"]`.

`packages/opus` has libopus 1.6.1 built in (v0.2.0; `native/vendor/`, unmodified) and needs no
third-party library:

| Target | Link config |
| --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["m", "pthread"]` |
| **Android** (`[link.android]`) | `libs = ["m"]` |
| **macOS / iOS / Windows** (`[link.macos]` / `[link.ios]` / `[link.windows]`) | `c_sources` only, no library |

A host that links its own libopus leaves the built-in one out with `[link.dep.opus]`
`cc_flags = ["-DPION_OPUS_EXTERNAL"]` (see the [package README](packages/opus/README.md)).

`packages/ffmpeg` brings its own FFmpeg on Linux (x86-64, arm64; glibc 2.31 or later), macOS and Windows (x86-64): `pionc` downloads it and puts it beside the program. One line in the program's `pion.toml`, below `[link.dep.ffmpeg]`, takes another one: `prebuilt = "text"` also draws subtitles and text into pictures, `"gpl"` also has x264 and x265, and then a program that is passed on with it has to be GPL, `"slim"` is the smallest. With `prebuilt = "none"`, as `packages/ffmpeg_devices` needs on Linux and Windows and all other targets do, it links the system's, 5.1 or later (`libavfilter`, `libavformat`, `libavcodec`, `libswscale`, `libswresample`, `libavutil`): `apt install libavfilter-dev libavformat-dev libavcodec-dev libswscale-dev libswresample-dev`, `brew install ffmpeg`, or on Windows MSYS2's `pacman -S mingw-w64-ucrt-x86_64-ffmpeg`. See [its README](packages/ffmpeg/README.md) for what that means for the licence of a program that ships them.

`packages/zstd` links the system `libzstd` (1.4.0 or later, stable API only; tested with 1.5.7):

| Target | Link config | System requirement |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["zstd", "pthread"]` | `apt install libzstd-dev` / `dnf install libzstd-devel` / `apk add zstd-dev` |
| **macOS** (`[link.macos]`) | `libs = ["zstd"]`, Homebrew include / library paths (`/opt/homebrew`, `/usr/local`), searched after the program's own | `brew install zstd` |
| **iOS** (`[link.ios]`) | `libs = ["zstd"]` | A `libzstd` built for the device / simulator SDK on the library search path |
| **Windows** (`[link.windows]`) | `libs = ["zstd"]` | `zstd.lib` / `zstd.dll` (for example `vcpkg install zstd`) on the include and library paths |

`packages/keyring` needs no third-party library:

| Target | Link config | Backend |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["pthread"]` | `0600` file backend under `$XDG_DATA_HOME/pion-keyring` (or `~/.local/share/pion-keyring`); no D-Bus / Secret Service daemon. Legacy Secret Service items (v0.2.0) through `dlopen("libsecret-1.so.0")` only when migrating |
| **macOS / iOS** (`[link.macos]` / `[link.ios]`) | `frameworks = ["Security", "CoreFoundation"]` | Keychain; unentitled macOS processes use the login keychain for `Default` only. `Keyring::apple_data_protection()` selects only the data-protection keychain |
| **Windows** (`[link.windows]`) | `libs = ["advapi32", "crypt32"]` | Credential Manager (system), DPAPI-sealed files (`Keyring::file`); legacy DPAPI blob files and raw Credential Manager targets |
| **Android** (`[link.android]`) | — (JNI, host registers the `JavaVM` and a data directory) | Android Keystore AES-256-GCM key per entry, ciphertext in the file backend |

`packages/audio_loopback` needs no third-party library at build time:

| Target | Link config | Backend |
| --- | --- | --- |
| **macOS** (`[link.macos]`) | `frameworks = ["CoreAudio", "CoreFoundation"]`, `libs = ["objc"]` | Process tap (`CATapDescription` via the Objective-C runtime from C, `AudioHardwareCreateProcessTap`, private aggregate device, IOProc); macOS 14.2+, older releases report `Unsupported`. The host app needs `NSAudioCaptureUsageDescription`; the first open shows the system-audio-recording prompt |
| **Windows** (`[link.windows]`) | `libs = ["ole32"]` | WASAPI shared-mode loopback of the default render endpoint (`AUDCLNT_STREAMFLAGS_LOOPBACK`), capture thread |
| **Linux** (`[link.linux]`) | `libs = ["m", "dl", "pthread"]` | `dlopen("libpulse.so.0")`, records `@DEFAULT_MONITOR@` through a `pa_threaded_mainloop` stream (PulseAudio or PipeWire's Pulse server); missing library → `Unsupported`, no server → `DeviceUnavailable`, a server that does not answer within the open's timeout (500 ms by default) → `E_TIMED_OUT`, a cancelled `OpenCancel` → `E_CANCELLED`, with the mainloop thread and connection released either way |
| **iOS / Android** (`[link.ios]` / `[link.android]`) | — | `Unsupported` (the synthetic source still works) |

`packages/win_ops` needs no third-party library:

| Target | Link config | Backend |
| --- | --- | --- |
| **Windows** (`[link.windows]`) | `libs = ["wintrust", "crypt32", "shell32", "advapi32", "ole32", "user32"]` (no `uuid` / `propsys`: local GUID copies) | `WinVerifyTrust` + `WTHelper*` + `CertGetNameStringW` / `CertNameToStrW`; `ShellExecuteExW` `runas` + `WaitForSingleObject` + `GetExitCodeProcess`; `IsUserAnAdmin`, `SHGetKnownFolderPath` + `CoTaskMemFree`, `SHChangeNotify`; `CreateMutexW`; `CreateFileW` + `GetFinalPathNameByHandleW` + `GetDriveTypeW` + `QueryDosDeviceW` + `GetSecurityInfo`; `MoveFileExW`; `Reg*W`; `OpenProcess`; v0.3: `GetCommandLineW`, `CreateProcessW`, `CoInitializeEx` + `IShellLinkW` / `IPersistFile` / `IPropertyStore`, `ShellExecuteW`, `MessageBoxW`, `SetDefaultDllDirectories`, `GetSystemDirectoryW`, SCM and SDDL via advapi32 |
| **Linux / macOS / iOS / Android** | `c_sources` only, no system library | Arguments validated as on Windows, then `Unsupported`; `quote_windows_args` works everywhere |

`packages/updater_sys` needs no third-party library at build time (`updater_cli` has no C of its own):

| Target | Link config | Backend |
| --- | --- | --- |
| **macOS** (`[link.macos]`) | `frameworks = ["AppKit", "Foundation", "Security"]`, `libs = ["objc"]` | `renamex_np(RENAME_SWAP)`, `SecStaticCodeCheckValidity`, `NSWorkspace`, `NSURLSession` |
| **Linux** (`[link.linux]`) | `libs = ["pthread", "m", "dl"]` | POSIX; `http_download` runs the `curl` program |
| **Windows** (`[link.windows]`) | `libs = ["winhttp", "bcrypt", "userenv", "advapi32", "shell32", "kernel32"]` | `MoveFileExW`, named mutexes, WinHTTP, BCrypt |
| **iOS / Android** | none | Not supported: a store updates the app |

`packages/gpu` loads its Linux / Android libraries at run time and links nothing else:

| Target | Link config | Backend |
| --- | --- | --- |
| **Linux** (`[link.linux]`) | `libs = ["dl", "m", "pthread"]` | OpenGL ES 3.0 through `dlopen("libEGL.so.1")` + `dlopen("libGLESv2.so.2")`: Mesa's surfaceless EGL platform when present (no X / Wayland), else the default display; one context per device, made current per call. Headless machines need the runtime packages only (Debian / Ubuntu `libegl1 libegl-mesa0 libgles2 libgl1-mesa-dri`; llvmpipe renders without a GPU); missing → `Unsupported` |
| **Android** (`[link.android]`) | `libs = ["dl", "m"]` | The same backend over `libEGL.so` + `libGLESv3.so` |
| **macOS / iOS** (`[link.macos]` / `[link.ios]`) | `frameworks = ["Metal", "Foundation"]`, `cc_flags = ["-fobjc-arc", "-O2"]` | `MTLCreateSystemDefaultDevice`, private-storage targets, RGBA8 (never BGRA) colors, Depth32Float depth, vertex data at `[[buffer(16)]]` |
| **Windows** (`[link.windows]`) | `c_sources` only | `Unsupported` ("windows backend pending"; a Direct3D 11 backend is planned) |

## SQLite integration

Use one SQLite library per process. A second statically linked copy can keep a separate POSIX
file lock table, which risks corruption when both copies access the same file.

Android amalgamation support landed in **v0.3.0** (`[link.android]`), **v0.4.0** added the external link mode (`-DPION_SQLITE_EXTERNAL`, see above) for hosts that already export `sqlite3_*`, and **v0.5.1** switched `[link.windows]` to the same bundled amalgamation (with Windows x86_64 CI coverage).

## Safety Model

- **Opaque handles**: `Db` and `Stmt` store `priv handle : Int64`, preventing external packages from forging handles or accessing raw pointers (`E_PRIVATE_FIELD`).
- **47-bit generation-checked tables & per-connection lock**: `native/pion_sqlite.c` maps handles through a table lock + condition variable and serializes all SQLite calls and borrowed-buffer copies (`column_text`, `column_blob`, `column_name`, `errmsg`) under each connection's `conn_lock`. `finalize` and `close` drain all in-flight operations before freeing SQLite resources, eliminating concurrent UAF and data races even when handles are shared across threads.
- **Strict API guards**: `OPEN_NO_MUTEX` is rejected (`SQLITE_OPEN_FULLMUTEX` is always enforced); embedded NUL bytes and multi-statement `prepare` strings are rejected; `column_*` value reads are guarded by `sqlite3_data_count`; OOM returns `SQLITE_NOMEM` without `abort()`.
- **Cascading cleanup on close**: `Db::close` drains in-flight ops and finalizes all remaining prepared statements in an intrusive per-connection list (zero heap allocation) before calling `sqlite3_close_v2`.
- **Transaction exclusivity**: `Db::transaction` / `Db::savepoint` callbacks require exclusive logical access to the connection for their duration.

## End-to-End Shell Stack (`bench/shell_e2e`)

All eight packages, together with the `pion-packages` protocol stacks (`quic`, `tls13`, `crypto_accel`, `http1`, `http2`, `http_client`, `websocket`, `iroh_relay`, `iroh_endpoint`, `disco`, `stun`, `portmapper`, `mdns`, `mainline_dht`, `adb_proto`, `updater`) at pinned tags and the standard library's `json` and `dial`, run in one Pion program on real UDP and TCP sockets, files, SQLite, libzstd, libopus and the system audio and keychain libraries, with no duplicate package copies (`W_DUPLICATE_PACKAGE` / `W_STD_DUPLICATE`: 0). The same program is measured head to head against a Rust `--release` (fat LTO) twin: `noq-proto` + `noq-udp` + `rustls`, the `zstd` crate's libzstd, `httparse` + `tungstenite`, `rusqlite`, `std::fs` + `libc`, `opus-rs` and `netwatch`. Every run's stdout must be byte-identical across the two, every run must report every phase of its workload, and the zstd output bytes must be constant across rounds and within 5% of Rust's.

Real-UDP QUIC interop passes in both directions, Pion client with Rust server and Rust client with Pion server, over X25519 and X25519MLKEM768. Each run covers a zstd stream upload, DATAGRAM echoes across a NAT rebinding, and an echo stream after the migration.

A is [`add93c5b`](https://github.com/AFK-surf/pion-native/commit/add93c5bc0d4ffd2697f69058b4e8bbc27f4d513).
B keeps the same shell code and `zstd` 0.1.1. It updates `crypto_accel` 0.1.15 → 0.1.16,
`quic` 0.3.14 → 0.3.15 and `iroh_endpoint` 0.3.7 → 0.3.8 together at
[`5c1192e9`](https://github.com/AFK-surf/pion-packages/commit/5c1192e9b4bb595fae8a9549aee8c7961339e0f6).
These timings measure the combined change. X means X25519 and PQ means X25519MLKEM768.

Both Linux x86-64 hosts ran byte-identical copies of each executable.
A and B used the published `pionc` `1c9c44f7d3a92360c327e982129c0a49d164cedf`
with `--release` and GNU ld 2.42. Rust used rustc 1.100.1, LLD 23.1.5,
`--release --locked`, fat LTO and one codegen unit. On each host all 18 UDP
server/client/group combinations passed. Each workload ran once to warm up, then
nine times in alternating A, B, Rust and reverse order. All 210 runs per host
matched stdout within each workload. No sessions resumed or DATAGRAMs needed retries.
Upload and relay compressed to 967,499 and 2,010,425 bytes in both Pion builds,
versus 965,527 and 2,009,395 bytes in Rust.

Values are medians [min, nearest-rank P95] across nine rounds, so P95 is the maximum.
Each comparison gives the ratio of medians (percent above or below 1), the median
[min, P95] of within-round ratios and B's strict wins. Above 1 favors B.
Ranges crossing 1 show mixed outcomes. Process times use the runner's 0.01 ms
readings. Peak RSS and stripped size use decimal MB and KB. Size is measured once.
The echo clock includes the digest, which is subtracted within each round for
the stream alone. The 13 rows overlap and should not be summed.

### Intel Xeon at 2.20 GHz

Linux 6.6.159+, 12 logical CPUs. One-minute load went from 2.61 to 2.12,
`nr_throttled` stayed at zero and the RSS probe read 1,280 KiB.

B beat Rust on all 13 phase medians and all seven process wall and CPU medians.
Relative to A, 200 X saved 0.529 ms and 200 PQ saved 4.514 ms. DATAGRAM echoes,
echo including digest, netwatch and file operations took longer. DATAGRAM and
storage also took longer by both process clocks. Relay and storage used more
peak memory than Rust.

#### Phase times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 101.9070 [100.1710, 107.6220] | 101.8690 [99.5160, 109.8370] | 145.2450 [144.0350, 150.2970] | 1.0004× (+0.04%) · 1.0031 [0.9491, 1.0365] · 5/9 | 1.4258× (+42.58%) · 1.4291 [1.3539, 1.4581] · 9/9 |
| Upload PQ | 100.6900 [99.0350, 112.6640] | 99.7560 [99.3010, 102.6670] | 143.9250 [143.0800, 146.4650] | 1.0094× (+0.94%) · 1.0068 [0.9913, 1.1334] · 6/9 | 1.4428× (+44.28%) · 1.4403 [1.4199, 1.4560] · 9/9 |
| 10,000 DATAGRAM echoes | 118.2040 [116.7870, 120.9460] | 118.9060 [117.0040, 121.5600] | 121.5630 [117.9710, 129.3740] | 0.9941× (-0.59%) · 0.9981 [0.9834, 1.0143] · 3/9 | 1.0223× (+2.23%) · 1.0208 [0.9718, 1.0946] · 8/9 |
| Echo + digest | 43.6870 [43.5290, 44.5420] | 43.6970 [43.4390, 44.0000] | 66.6330 [66.1620, 67.5140] | 0.9998× (-0.02%) · 1.0001 [0.9923, 1.0224] · 5/9 | 1.5249× (+52.49%) · 1.5249 [1.5102, 1.5452] · 9/9 |
| Digest | 38.7500 [38.5600, 39.4700] | 38.6860 [38.6300, 39.0220] | 61.4490 [61.0450, 62.5490] | 1.0017× (+0.17%) · 1.0005 [0.9926, 1.0211] · 5/9 | 1.5884× (+58.84%) · 1.5875 [1.5781, 1.6047] · 9/9 |
| Echo less digest | 4.9860 [4.8480, 5.2570] | 4.9780 [4.7590, 5.2090] | 5.1360 [4.9650, 5.4270] | 1.0016× (+0.16%) · 0.9940 [0.9480, 1.0904] · 4/9 | 1.0317× (+3.17%) · 1.0489 [0.9965, 1.0852] · 7/9 |
| 200 X | 110.6830 [109.9320, 111.6990] | 110.1540 [109.5260, 111.2850] | 121.7390 [120.2740, 123.4980] | 1.0048× (+0.48%) · 1.0057 [0.9954, 1.0087] · 8/9 | 1.1052× (+10.52%) · 1.1078 [1.0919, 1.1211] · 9/9 |
| 200 PQ | 152.8750 [151.5420, 153.8010] | 148.3610 [147.4590, 149.9550] | 157.0790 [155.3380, 163.1910] | 1.0304× (+3.04%) · 1.0274 [1.0209, 1.0376] · 9/9 | 1.0588× (+5.88%) · 1.0571 [1.0473, 1.0910] · 9/9 |
| Relay transfer | 200.7620 [197.0130, 208.5190] | 198.3110 [196.7710, 216.0230] | 288.8790 [286.5790, 304.4490] | 1.0124× (+1.24%) · 0.9953 [0.9502, 1.0203] · 3/9 | 1.4567× (+45.67%) · 1.4513 [1.3598, 1.4931] · 9/9 |
| Netwatch | 0.1499 [0.1427, 0.1630] | 0.1502 [0.1446, 0.1638] | 1.5045 [1.4517, 1.6933] | 0.9979× (-0.21%) · 0.9957 [0.9488, 1.1243] · 3/9 | 10.0143× (+901.43%) · 10.0733 [9.2195, 11.7114] · 9/9 |
| File operations | 373.3198 [363.2684, 385.4633] | 381.0751 [367.0496, 394.0936] | 385.7439 [380.8796, 397.6868] | 0.9796× (-2.04%) · 0.9781 [0.9404, 1.0422] · 3/9 | 1.0123× (+1.23%) · 1.0175 [0.9811, 1.0509] · 8/9 |
| SQLite | 31.0069 [29.5131, 43.7673] | 30.1319 [29.2862, 31.2266] | 31.5436 [30.7807, 34.1556] | 1.0290× (+2.90%) · 1.0171 [0.9809, 1.4583] · 7/9 | 1.0469× (+4.69%) · 1.0536 [1.0100, 1.1254] · 9/9 |
| Opus | 34.7425 [34.5952, 36.7528] | 34.7271 [34.6541, 35.3278] | 59.2139 [58.9674, 59.9570] | 1.0004× (+0.04%) · 1.0018 [0.9824, 1.0572] · 5/9 | 1.7051× (+70.51%) · 1.7038 [1.6793, 1.7302] · 9/9 |

#### Process times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X WALL | 111.1500 [109.5800, 116.8300] | 111.0100 [108.6000, 119.2000] | 205.8300 [201.8300, 208.2900] | 1.0013× (+0.13%) · 1.0042 [0.9523, 1.0345] · 5/9 | 1.8542× (+85.42%) · 1.8444 [1.7391, 1.8649] · 9/9 |
| Upload X CPU | 106.8200 [105.1400, 112.4500] | 105.9700 [104.2700, 114.9300] | 204.5300 [200.6400, 207.1100] | 1.0080× (+0.80%) · 1.0045 [0.9498, 1.0355] · 7/9 | 1.9301× (+93.01%) · 1.9103 [1.7933, 1.9493] · 9/9 |
| Upload PQ WALL | 110.0800 [108.1900, 121.9500] | 108.9700 [108.5100, 111.6600] | 202.0500 [201.0100, 205.1600] | 1.0102× (+1.02%) · 1.0089 [0.9949, 1.1225] · 6/9 | 1.8542× (+85.42%) · 1.8523 [1.8329, 1.8727] · 9/9 |
| Upload PQ CPU | 105.7400 [103.8600, 116.5900] | 104.3600 [104.1500, 106.2100] | 200.8600 [199.8900, 203.9700] | 1.0132× (+1.32%) · 1.0087 [0.9963, 1.1180] · 6/9 | 1.9247× (+92.47%) · 1.9204 [1.9140, 1.9390] · 9/9 |
| DATAGRAM WALL | 166.9500 [165.1800, 169.6700] | 167.8100 [165.3300, 170.0100] | 244.1900 [240.3400, 255.4900] | 0.9949× (-0.51%) · 0.9991 [0.9883, 1.0088] · 4/9 | 1.4552× (+45.52%) · 1.4563 [1.4144, 1.5325] · 9/9 |
| DATAGRAM CPU | 165.8000 [164.0000, 168.5200] | 166.6200 [164.2200, 168.8400] | 243.0900 [239.1700, 254.2900] | 0.9951× (-0.49%) · 0.9987 [0.9896, 1.0087] · 4/9 | 1.4589× (+45.89%) · 1.4591 [1.4177, 1.5359] · 9/9 |
| 200 X WALL | 129.8100 [128.8100, 131.2700] | 126.7700 [125.9300, 128.4600] | 189.7300 [187.7100, 192.0000] | 1.0240× (+2.40%) · 1.0228 [1.0127, 1.0276] · 9/9 | 1.4966× (+49.66%) · 1.4940 [1.4807, 1.5138] · 9/9 |
| 200 X CPU | 128.5300 [127.6400, 130.0700] | 125.5200 [124.7600, 127.2000] | 188.6000 [186.4700, 190.7900] | 1.0240× (+2.40%) · 1.0240 [1.0126, 1.0282] · 9/9 | 1.5025× (+50.25%) · 1.5032 [1.4856, 1.5179] · 9/9 |
| 200 PQ WALL | 173.7200 [172.0900, 174.8700] | 166.4800 [165.2800, 168.1400] | 226.4500 [223.9300, 233.7600] | 1.0435× (+4.35%) · 1.0399 [1.0345, 1.0515] · 9/9 | 1.3602× (+36.02%) · 1.3596 [1.3450, 1.3928] · 9/9 |
| 200 PQ CPU | 172.4900 [170.8400, 173.7200] | 165.3200 [164.1300, 167.0100] | 225.2600 [222.6400, 232.4600] | 1.0434× (+4.34%) · 1.0402 [1.0347, 1.0521] · 9/9 | 1.3626× (+36.26%) · 1.3622 [1.3470, 1.3945] · 9/9 |
| Relay WALL | 208.9700 [205.3300, 217.0100] | 206.4700 [204.8700, 224.3300] | 294.3900 [291.8300, 309.8600] | 1.0121× (+1.21%) · 0.9966 [0.9516, 1.0200] · 3/9 | 1.4258× (+42.58%) · 1.4205 [1.3315, 1.4603] · 9/9 |
| Relay CPU | 207.8200 [204.0900, 215.8800] | 205.2800 [203.7500, 223.0500] | 293.0600 [290.6100, 308.7100] | 1.0124× (+1.24%) · 0.9962 [0.9521, 1.0203] · 3/9 | 1.4276× (+42.76%) · 1.4227 [1.3348, 1.4626] · 9/9 |
| Storage WALL | 441.2400 [432.5200, 462.4700] | 448.8600 [434.7600, 463.5800] | 481.7700 [476.0300, 495.1700] | 0.9830× (-1.70%) · 0.9893 [0.9486, 1.0351] · 4/9 | 1.0733× (+7.33%) · 1.0784 [1.0392, 1.1041] · 9/9 |
| Storage CPU | 87.4500 [86.7300, 92.1400] | 87.7900 [86.0600, 89.4300] | 122.8100 [120.5900, 123.5500] | 0.9961× (-0.39%) · 0.9973 [0.9710, 1.0455] · 4/9 | 1.3989× (+39.89%) · 1.3995 [1.3700, 1.4106] · 9/9 |

#### Peak RSS and stripped size

| MB | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 11.6654 [11.5343, 11.7965] | 11.6654 [11.5343, 11.7965] | 12.5829 [12.4518, 12.8451] | 1.0000× (+0.00%) · 1.0000 [0.9888, 1.0114] · 4/9 | 1.0787× (+7.87%) · 1.0787 [1.0556, 1.1011] · 9/9 |
| Upload PQ | 11.7965 [11.6654, 11.9276] | 11.6654 [11.5343, 11.9276] | 12.8451 [12.7099, 12.8451] | 1.0112× (+1.12%) · 1.0111 [0.9780, 1.0227] · 5/9 | 1.1011× (+10.11%) · 1.1011 [1.0769, 1.1136] · 9/9 |
| DATAGRAM | 5.8982 [5.7672, 6.0293] | 5.7672 [5.7672, 5.8982] | 7.8643 [7.7332, 7.9954] | 1.0227× (+2.27%) · 1.0227 [1.0000, 1.0455] · 6/9 | 1.3636× (+36.36%) · 1.3409 [1.3111, 1.3864] · 9/9 |
| 200 X | 5.1118 [4.9807, 5.2429] | 4.9807 [4.8497, 5.1118] | 7.2090 [7.0779, 7.3400] | 1.0263× (+2.63%) · 1.0256 [0.9744, 1.0541] · 5/9 | 1.4474× (+44.74%) · 1.4474 [1.3846, 1.4865] · 9/9 |
| 200 PQ | 5.1118 [4.9807, 5.2429] | 4.9807 [4.8497, 5.1118] | 7.4711 [7.3359, 7.6022] | 1.0263× (+2.63%) · 1.0256 [0.9744, 1.0541] · 5/9 | 1.5000× (+50.00%) · 1.5000 [1.4351, 1.5263] · 9/9 |
| Relay | 12.0586 [11.9276, 12.1897] | 12.0586 [11.9276, 12.1897] | 11.0100 [10.7479, 11.1411] | 1.0000× (+0.00%) · 1.0109 [0.9891, 1.0220] · 5/9 | 0.9130× (-8.70%) · 0.9130 [0.8913, 0.9239] · 0/9 |
| Storage | 9.0767 [8.8146, 9.2692] | 9.1382 [8.6835, 9.2692] | 8.6508 [8.3886, 8.7818] | 0.9933× (-0.67%) · 1.0009 [0.9514, 1.0524] · 5/9 | 0.9467× (-5.33%) · 0.9474 [0.9180, 0.9962] · 0/9 |
| Stripped KB | 2175.368 | 2175.368 | 7488.224 | 1.0000× (+0.00%) | 3.4423× (+244.23%) |

### AMD EPYC 9B45

Linux 6.6.159+, 48 logical CPUs. One-minute load went from 3.58 to 3.01,
`nr_throttled` stayed at zero and the RSS probe read 1,152 KiB.

For 200 PQ, Rust/A was 0.9764× and Rust/B reached 1.0217×. For 200 X the
lead grew from 1.0092× to 1.0161×. B beat Rust in all nine pairs for both.
B led on 6 of 13 phase medians. Upload X, DATAGRAM echoes, all three echo
and digest rows, relay and SQLite took longer than Rust. Rust's PQ upload
split between 28.016–28.101 ms (three rounds) and 58.956–59.472 ms (six),
so the large median advantage there varied by round. Relay trailed Rust on
both process clocks. Relay and storage used more peak memory than Rust.

#### Phase times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 30.0950 [29.8880, 30.5200] | 30.0760 [29.7570, 30.6120] | 28.4460 [28.1150, 59.6180] | 1.0006× (+0.06%) · 0.9990 [0.9822, 1.0256] · 4/9 | 0.9458× (-5.42%) · 0.9417 [0.9307, 1.9985] · 3/9 |
| Upload PQ | 30.1270 [29.6190, 30.6130] | 30.0100 [29.6400, 30.6660] | 59.1280 [28.0160, 59.4720] | 1.0039× (+0.39%) · 1.0014 [0.9838, 1.0123] · 5/9 | 1.9703× (+97.03%) · 1.9614 [0.9164, 1.9867] · 6/9 |
| 10,000 DATAGRAM echoes | 52.8610 [52.3590, 53.2020] | 52.6090 [52.2500, 53.3860] | 51.3980 [51.0240, 51.8340] | 1.0048× (+0.48%) · 1.0015 [0.9871, 1.0122] · 6/9 | 0.9770× (-2.30%) · 0.9760 [0.9635, 0.9920] · 0/9 |
| Echo + digest | 11.1070 [11.0590, 11.3160] | 11.1390 [11.0890, 11.2840] | 8.3930 [8.3640, 8.4490] | 0.9971× (-0.29%) · 0.9982 [0.9801, 1.0205] · 4/9 | 0.7535× (-24.65%) · 0.7554 [0.7426, 0.7589] · 0/9 |
| Digest | 9.4490 [9.4060, 9.4950] | 9.4560 [9.4230, 9.5010] | 7.0770 [7.0510, 7.1080] | 0.9993× (-0.07%) · 0.9993 [0.9900, 1.0044] · 4/9 | 0.7484× (-25.16%) · 0.7480 [0.7427, 0.7518] · 0/9 |
| Echo less digest | 1.6700 [1.6320, 1.8210] | 1.6750 [1.6360, 1.7830] | 1.3140 [1.3070, 1.3640] | 0.9970× (-0.30%) · 1.0158 [0.9271, 1.1131] · 5/9 | 0.7845× (-21.55%) · 0.7850 [0.7420, 0.8337] · 0/9 |
| 200 X | 41.5940 [41.3420, 42.1610] | 41.3110 [41.2320, 41.9570] | 41.9770 [41.7470, 42.6120] | 1.0069× (+0.69%) · 1.0070 [0.9913, 1.0214] · 8/9 | 1.0161× (+1.61%) · 1.0145 [1.0069, 1.0328] · 9/9 |
| 200 PQ | 54.8440 [54.6610, 55.1540] | 52.4130 [52.1090, 53.2190] | 53.5520 [53.3600, 53.7040] | 1.0464× (+4.64%) · 1.0431 [1.0305, 1.0573] · 9/9 | 1.0217× (+2.17%) · 1.0213 [1.0063, 1.0259] · 9/9 |
| Relay transfer | 57.9320 [57.6350, 58.8800] | 57.9300 [57.7820, 58.5210] | 56.6830 [56.1420, 57.2290] | 1.0000× (+0.00%) · 0.9996 [0.9874, 1.0163] · 4/9 | 0.9785× (-2.15%) · 0.9728 [0.9626, 0.9883] · 0/9 |
| Netwatch | 0.0828 [0.0707, 0.1066] | 0.0799 [0.0721, 0.1178] | 0.7149 [0.6094, 0.7734] | 1.0364× (+3.64%) · 1.0292 [0.8918, 1.1678] · 5/9 | 8.9504× (+795.04%) · 8.4655 [5.7385, 10.7330] · 9/9 |
| File operations | 297.1809 [283.9498, 316.3467] | 281.7337 [264.8709, 312.8512] | 292.0277 [277.4582, 322.7713] | 1.0548× (+5.48%) · 1.0129 [0.9499, 1.1568] · 7/9 | 1.0365× (+3.65%) · 1.0317 [0.9364, 1.0820] · 6/9 |
| SQLite | 19.0610 [17.0925, 21.0750] | 19.5956 [18.8958, 23.7747] | 18.9861 [17.2876, 22.3411] | 0.9727× (-2.73%) · 0.9443 [0.8179, 1.0517] · 1/9 | 0.9689× (-3.11%) · 0.9454 [0.8575, 1.0908] · 2/9 |
| Opus | 13.1278 [13.0617, 13.2532] | 13.1451 [13.1141, 13.2079] | 16.7716 [16.7614, 16.8348] | 0.9987× (-0.13%) · 0.9988 [0.9942, 1.0044] · 4/9 | 1.2759× (+27.59%) · 1.2757 [1.2698, 1.2815] · 9/9 |

#### Process times

| ms | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X WALL | 33.7200 [33.2300, 34.3200] | 33.6000 [33.1100, 34.5100] | 53.2000 [52.6900, 84.6400] | 1.0036× (+0.36%) · 0.9952 [0.9696, 1.0356] · 4/9 | 1.5833× (+58.33%) · 1.5768 [1.5445, 2.5463] · 9/9 |
| Upload X CPU | 31.1600 [30.6600, 31.7800] | 31.0000 [30.5400, 31.8700] | 52.6900 [52.1700, 53.6700] | 1.0052× (+0.52%) · 0.9958 [0.9708, 1.0386] · 4/9 | 1.6997× (+69.97%) · 1.6922 [1.6586, 1.7533] · 9/9 |
| Upload PQ WALL | 33.7500 [33.0300, 34.5300] | 33.6200 [33.0600, 34.5100] | 84.1300 [52.7100, 84.5000] | 1.0039× (+0.39%) · 1.0006 [0.9797, 1.0119] · 5/9 | 2.5024× (+150.24%) · 2.4802 [1.5297, 2.5180] · 9/9 |
| Upload PQ CPU | 31.1100 [30.4700, 31.9500] | 31.1200 [30.4900, 31.9600] | 53.0900 [52.2300, 53.5100] | 0.9997× (-0.03%) · 0.9997 [0.9774, 1.0184] · 4/9 | 1.7060× (+70.60%) · 1.7079 [1.6374, 1.7237] · 9/9 |
| DATAGRAM WALL | 66.2600 [65.5700, 66.7200] | 65.9600 [65.5400, 66.7700] | 83.7700 [83.4700, 85.0100] | 1.0045× (+0.45%) · 0.9995 [0.9879, 1.0138] · 4/9 | 1.2700× (+27.00%) · 1.2700 [1.2576, 1.2917] · 9/9 |
| DATAGRAM CPU | 65.8200 [65.1200, 66.1100] | 65.4800 [65.0700, 66.3200] | 83.3100 [82.9300, 84.4900] | 1.0052× (+0.52%) · 0.9997 [0.9881, 1.0129] · 4/9 | 1.2723× (+27.23%) · 1.2723 [1.2587, 1.2945] · 9/9 |
| 200 X WALL | 47.9900 [47.6000, 48.6700] | 46.6400 [46.5000, 47.3700] | 69.3700 [69.0100, 70.4800] | 1.0289× (+2.89%) · 1.0292 [1.0131, 1.0411] · 9/9 | 1.4873× (+48.73%) · 1.4843 [1.4674, 1.5157] · 9/9 |
| 200 X CPU | 47.5100 [47.0800, 48.1200] | 46.0700 [45.9500, 46.8600] | 68.8300 [68.4800, 69.9700] | 1.0313× (+3.13%) · 1.0295 [1.0139, 1.0431] · 9/9 | 1.4940× (+49.40%) · 1.4910 [1.4731, 1.5227] · 9/9 |
| 200 PQ WALL | 61.4900 [61.1900, 62.0200] | 57.9700 [57.4600, 58.9200] | 81.1200 [81.0000, 81.6200] | 1.0607× (+6.07%) · 1.0588 [1.0421, 1.0755] · 9/9 | 1.3993× (+39.93%) · 1.4041 [1.3832, 1.4104] · 9/9 |
| 200 PQ CPU | 61.0100 [60.7100, 61.5300] | 57.4200 [56.9800, 58.3800] | 80.6200 [80.4700, 81.1100] | 1.0625× (+6.25%) · 1.0596 [1.0437, 1.0753] · 9/9 | 1.4040× (+40.40%) · 1.4075 [1.3868, 1.4122] · 9/9 |
| Relay WALL | 60.9200 [60.5800, 62.0200] | 60.9700 [60.7600, 61.8200] | 58.8200 [58.1000, 59.3400] | 0.9992× (-0.08%) · 0.9995 [0.9823, 1.0172] · 3/9 | 0.9647× (-3.53%) · 0.9584 [0.9478, 0.9739] · 0/9 |
| Relay CPU | 60.4400 [60.1000, 61.5500] | 60.5000 [60.2700, 61.3400] | 58.3800 [57.6500, 58.8700] | 0.9990× (-0.10%) · 0.9995 [0.9827, 1.0174] · 3/9 | 0.9650× (-3.50%) · 0.9579 [0.9476, 0.9737] · 0/9 |
| Storage WALL | 331.4000 [317.8800, 352.2600] | 315.6700 [299.2700, 348.2900] | 330.0100 [314.4600, 364.0700] | 1.0498× (+4.98%) · 1.0139 [0.9515, 1.1323] · 7/9 | 1.0454× (+4.54%) · 1.0453 [0.9532, 1.0791] · 6/9 |
| Storage CPU | 29.0800 [28.1100, 29.7000] | 28.8900 [28.3700, 29.0300] | 32.7000 [32.1000, 32.9600] | 1.0066× (+0.66%) · 1.0066 [0.9720, 1.0252] · 5/9 | 1.1319× (+13.19%) · 1.1302 [1.1169, 1.1526] · 9/9 |

#### Peak RSS and stripped size

| MB | A | B | Rust | A/B · paired · wins | Rust/B · paired · wins |
| --- | --- | --- | --- | --- | --- |
| Upload X | 11.8497 [11.4319, 11.8538] | 11.4565 [11.4033, 11.9194] | 12.9761 [12.5829, 12.9761] | 1.0343× (+3.43%) · 1.0343 [0.9942, 1.0392] · 6/9 | 1.1326× (+13.26%) · 1.1326 [1.0887, 1.1379] · 9/9 |
| Upload PQ | 11.8907 [11.4033, 12.0545] | 11.6654 [11.4033, 11.9603] | 12.9761 [12.9761, 12.9761] | 1.0193× (+1.93%) · 1.0193 [0.9669, 1.0424] · 6/9 | 1.1124× (+11.24%) · 1.1124 [1.0849, 1.1379] · 9/9 |
| DATAGRAM | 5.8982 [5.5050, 6.2915] | 5.8982 [5.8982, 5.8982] | 7.8643 [7.4711, 8.2575] | 1.0000× (+0.00%) · 1.0000 [0.9333, 1.0667] · 1/9 | 1.3333× (+33.33%) · 1.3333 [1.2667, 1.4000] · 9/9 |
| 200 X | 4.7186 [4.7186, 5.1118] | 4.7186 [4.7186, 4.7186] | 7.4711 [7.4711, 7.4711] | 1.0000× (+0.00%) · 1.0000 [1.0000, 1.0833] · 2/9 | 1.5833× (+58.33%) · 1.5833 [1.5833, 1.5833] · 9/9 |
| 200 PQ | 4.7186 [4.3254, 5.1118] | 4.7186 [4.7186, 4.7186] | 7.4711 [7.4711, 7.8643] | 1.0000× (+0.00%) · 1.0000 [0.9167, 1.0833] · 1/9 | 1.5833× (+58.33%) · 1.5833 [1.5833, 1.6667] · 9/9 |
| Relay | 11.7965 [11.4033, 11.7965] | 11.7965 [11.4033, 11.7965] | 10.6168 [10.6168, 11.0100] | 1.0000× (+0.00%) · 1.0000 [0.9667, 1.0345] · 2/9 | 0.9000× (-10.00%) · 0.9310 [0.9000, 0.9333] · 0/9 |
| Storage | 9.0440 [8.2575, 9.0440] | 9.0440 [9.0440, 9.0440] | 8.2575 [7.8643, 8.6508] | 1.0000× (+0.00%) · 1.0000 [0.9130, 1.0000] · 0/9 | 0.9130× (-8.70%) · 0.9130 [0.8696, 0.9565] · 0/9 |
| Stripped KB | 2175.368 | 2175.368 | 7488.224 | 1.0000× (+0.00%) | 3.4423× (+244.23%) |

See the [benchmark notes](bench/shell_e2e/README.md#head-to-head-results) for reproduction steps and phase boundaries.

## Development & Verification

```sh
pionc fmt --check .
pionc check --json .
pionc test --json .
sh scripts/c-suite.sh            # every package's C11 test: -O2 -Werror, ASan+UBSan, TSan (in parallel)
pionc run packages/sqlite/e2e/threads
pionc run packages/udp/e2e/threads
pionc run packages/tcp/e2e/threads
pionc run packages/aio/e2e/threads       # one program on every implementation
pionc run packages/aio/e2e/docs          # API.md and the READMEs of aio and the FFmpeg packages against the code
pionc run packages/netwatch/e2e/threads
pionc run packages/fs_ops/e2e/threads
pionc run packages/opus/e2e/threads
pionc run packages/keyring/e2e/threads   # PION_KEYRING_SYSTEM_PROBE=1 also exercises the platform store
pionc run packages/audio_loopback/e2e/threads   # synthetic streams + loopback -> Opus round trip
pionc run packages/zstd/e2e/threads
pionc test packages/ffmpeg                # needs the FFmpeg libraries, so it is no workspace member
pionc test packages/ffmpeg_stream         # the same
pionc test packages/ffmpeg_devices        # the same, with libavdevice except on macOS; reads no device
pionc run packages/win_ops/e2e/threads   # quoting round trips + v0.1 through v0.4 validation, 8 threads (never elevates, spawns, shows UI or writes)
PIONC=/path/to/pionc sh packages/zstd/bench/run_bench.sh   # zstd head-to-head vs the Rust `zstd` crate (same libzstd)
PIONC=/path/to/pionc sh bench/shell_e2e/run_e2e.sh     # whole-stack end-to-end + Pion <-> Rust interop (needs network, cargo)
PIONC=/path/to/pionc sh bench/shell_e2e/run_bench.sh   # whole-stack head-to-head vs Rust --release
```

## License

MIT — see [LICENSE](LICENSE) and, for the vendored SQLite and libopus sources, [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
