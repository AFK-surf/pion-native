# `fs_ops` — operating-system filesystem primitives for Pion

The filesystem system calls a long-running Pion service needs beyond `World` file I/O, behind a
safe Pion API. The native layer (`native/pion_fs_ops.{h,c}`, C11) talks to the OS directly:

| Capability | Linux / Android | macOS / iOS / BSD | Windows |
| --- | --- | --- | --- |
| Root-confined no-follow walks | `openat(O_DIRECTORY \| O_NOFOLLOW)` per component | same | held parent `CreateFileW` handles (no `FILE_SHARE_DELETE`, `FILE_FLAG_OPEN_REPARSE_POINT`) |
| No-replace publish | `renameat2(RENAME_NOREPLACE)`, `linkat` + `unlinkat` fallback | `renameatx_np(RENAME_EXCL)`, `linkat` fallback | `MoveFileExW` without `MOVEFILE_REPLACE_EXISTING` |
| Directory flush | `fsync` of the directory | same | `MOVEFILE_WRITE_THROUGH`; `FlushFileBuffers` on the directory by itself |
| Flush through the drive's cache | `fsync` | `fcntl(F_FULLFSYNC)` on Apple's systems, else `fsync` | `FlushFileBuffers` |
| Copy-on-write clone | `ioctl(FICLONE)` (Btrfs, XFS reflink, ...) | `clonefile(CLONE_NOFOLLOW)` (APFS) | byte copy only (`Unsupported` without fallback) |
| Advisory locks | `flock(LOCK_EX/LOCK_SH \| LOCK_NB)` | same | `LockFileEx(LOCKFILE_FAIL_IMMEDIATELY)` |
| Times | `utimensat` (`AT_SYMLINK_NOFOLLOW`) | same | `SetFileTime` + `FILE_FLAG_BACKUP_SEMANTICS` |
| Long paths | as the system | as the system | every path made absolute and given the `\\?\` or `\\?\UNC\` prefix |
| `FsWatch` | `inotify` | FSEvents on macOS; `Unsupported` on iOS and BSD | `ReadDirectoryChangesW` |
| Random bytes | `getrandom` | `arc4random_buf` | `BCryptGenRandom` |
| Wall clock | `clock_gettime(CLOCK_REALTIME)` | same | `GetSystemTimePreciseAsFileTime` |

`[link.linux]` links `pthread`, `[link.windows]` links `bcrypt`; nothing else needs a library.
Windows 8 or later: the package imports `GetSystemTimePreciseAsFileTime`.

## API

```pion
import "fs_ops"

fn publish(root : String, data : Bytes) -> Result[Unit, fs_ops::FsError] {
  // Stage, then publish only if nothing is there yet; no `..`, no link is ever followed.
  let f = match fs_ops::create_excl_open_under_nofollow(root, "incoming/blob.part", mode=384) {
    Ok(f) => f
    Err(e) => return Err(e)
  }
  match f.pwrite(data, 0L) {
    Ok(_) => ()
    Err(e) => return Err(e)
  }
  let _ = f.fsync()
  let _ = f.close()
  fs_ops::publish_noreplace_under_nofollow(root, "incoming/blob.part", "store/blob")
}
```

- **Errors**: `FsError` — `Busy`, `NotFound`, `PermissionDenied`, `IsDirectory`, `SymlinkLoop`
  (a link refused by a no-follow operation, or a link loop), `InvalidInput`, `AlreadyExists`,
  `Unsupported`, `BadHandle`, `NoMemory`, `TableFull`, `NotRegular` (FIFO, socket, device),
  `NotEmpty`, `TooLarge`, `NotDirectory`, `Os(errno)` (EIO, ENOSPC, EDQUOT, ...);
  `status`, `from_status`, `os_code`, `message`.
- **Metadata**: `stat` / `lstat` → `FileStat { kind, mode, size, dev, ino, mtime_ms, ctime_ms,
  atime_ms, uid, nlink }` (signed fractional Unix ms, `sec * 1e3 + nsec / 1e6`); allocation-free
  `stat_into` / `lstat_into` with a reusable `StatBuf`. `realpath` (Node-style: lexical `.`/`..`,
  then every component lstat'ed from the root, a link replaced by its target, 256-link cap),
  `readlink`, `symlink`, `hard_link`, `chmod`, `utimes(nofollow?)`, `truncate_in_place`.
- **Exact metadata (v0.3.0)** — `stat_ex(path, follow=true)` and `stat_ex_under(root, rel)`
  return `StatEx`. Each of mtime, ctime and atime has signed Unix seconds (`_sec`) and
  a fraction (`_nsec`, 0 through 999999999). Use `mtime_ns()` and `ctime_ns()` for dates
  fitting signed 64-bit Unix nanoseconds. `dir_stamp()` compares device, inode, mtime,
  ctime, size and link count without narrowing timestamps. `blocks` counts allocated
  512-byte units, rounded up when the allocation is not a multiple of 512 (as `st_blocks`
  is; Darwin bulk listings and the Windows allocation size round the same way, v0.3.1).
  The original `StatBuf` is unchanged.
- **Listings with metadata (v0.3.0)** — `read_dir_stat(path, sorted=true)` and
  `read_dir_stat_under(root, rel, sorted=true)` return `Array[DirEntryStat]` with `name`
  and `stat` in one native scan. Sorting compares name bytes. Set `sorted=false` for native
  order. Dot entries are excluded. Each link describes itself. A name that vanishes before
  lookup (ENOENT) is skipped. Other lookup errors fail the scan. Concurrent changes can
  be observed during enumeration. Both extended `_under` APIs follow the same rules as
  their no-follow counterparts below. POSIX uses descriptor-relative lookups. On Darwin,
  bulk records for uncompressed regular files on the same device with complete attributes
  avoid individual lookups. Unsupported bulk scans restart with ordinary enumeration.
- **Durability (v0.5.0)**: `publish_noreplace_under_nofollow`, `publish_replace_under_nofollow` and
  `write_atomic_under_nofollow` take `sync_dir` (default `true`): after the move they fsync the
  directories whose entries changed, and the parent of each directory they made. For many files pass
  `false` and call `sync_dir_under_nofollow(root, rel, full=false)` once for each directory at the
  end. An error of the flush after a move is returned though the move happened; where the
  filesystem cannot flush a directory (EINVAL, ENOTSUP, ...) a move ignores that as `rename` does,
  but `sync_dir_under_nofollow` answers `Unsupported`. On Apple's systems `fsync` stops at the
  drive, whose cache can still lose the data with the power: `File::full_fsync` and
  `sync_dir_under_nofollow(full=true)` go through it (`F_FULLFSYNC`), and one such call covers all
  that was fsynced before. Where that is not supported they answer `Unsupported` and do nothing
  weaker instead, so the caller decides whether `fsync` will do. On Windows `File::full_fsync`
  needs a writable handle.
- **Exact times (v0.5.0)**: `set_meta_under_nofollow(root, rel, mode, mtime_ns)` sets both on a
  regular file or directory (mode -1 keeps it) and returns `FileMeta { mode, mtime_ns }` read back
  through the same descriptor, so a filesystem that rounds times or drops mode bits shows at once.
  `utimes_ns` is `utimes` in `Int64` nanoseconds. A `Double` of milliseconds is exact only to some
  200 ns today; `StatEx::mtime_ns` reads every digit.
- **Directories**: `read_dir(sorted?)` → `Array[DirEntry { name, kind, mode }]` (byte order or disk
  order), `mkdir_p(mode?)`, `mkdir_exclusive`, `mkdir_mode`, `remove(recursive?)` (a tree is removed
  without following links), `rename(sync_dir?)`.
- **Whole files**: `read_file(max_bytes?)` (non-blocking open, regular files only, `TooLarge` past
  the cap, never truncated); `write_file_atomic(mode?, sync_dir?)` (exclusive no-follow temporary,
  explicit `fchmod`, write + fsync, rename, then a parent-directory fsync that ignores
  EINVAL/EROFS/ENOTSUP/EOPNOTSUPP/ENOSYS/EPERM/EACCES/EBADF but returns EIO/ENOSPC/EDQUOT);
  `rotate_in_place(cap, keep?)` (log tail to `<path>.1` through a random exclusive no-follow 0600
  temporary, then the log truncated in place through the descriptor it was read from, keeping its
  inode for appenders); `clone_file(excl?, allow_copy_fallback?)`
  → `CloneKind::{Cow, Copy}`.
- **Root-confined, no-follow** (`rel` is relative: `/` or `\` separated, at most 128 components,
  no empty (`a//b`), `.` or `..` component, no trailing separator except one on the directory
  operations; neither `root` (with or without trailing separators) nor any component may be a
  link):
  `read_under_nofollow(offset?, max_bytes?)` / `read_public_under_nofollow` (refuses owner-only
  files) → `UnderRead { data, size }`, `write_under_nofollow`, `create_excl_under_nofollow`,
  `write_at_under_nofollow(sync?)`, `publish_noreplace_under_nofollow`,
  `publish_replace_under_nofollow` (never over a link or directory), `exchange_under_nofollow`
  (two regular files trade names in one step; `Unsupported` on Windows and on filesystems
  without it), `write_atomic_under_nofollow`,
  `unlink_under_nofollow`, `rmdir_under_nofollow`, `ensure_dir_mode_under_nofollow`,
  `mkdir_under_nofollow` / `mkdir_p_under_nofollow` (with missing parents), `symlink_under_nofollow`
  (the target is stored as given and may name anything: no operation here ever follows it),
  `readlink_under_nofollow` (these four since v0.5.0),
  `read_dir_under_nofollow` (entries lstat'ed on the one directory descriptor, with modes),
  `stat_under_nofollow` / allocation-free `stat_under_nofollow_into(StatBuf)` (since v0.1.1: the
  `lstat` record of `rel` without opening it; `""` or `"."` is the root itself, a final link is
  `FileKind::Link` and never followed, a link among the parents is `SymlinkLoop`, and one trailing
  separator requires a directory — `SymlinkLoop` for a link, `NotDirectory` otherwise).
- **Streaming handles**: `open_ro(nofollow?)`, `open_ro_under_nofollow`,
  `create_excl_open_under_nofollow` → `File` with `pread` / `pread_status` (into a caller buffer,
  allocation-free), `read_at`, `pwrite`, `fsync`, `size`, `size_at_open`, `close`. Offsets are
  64-bit (files past 4 GiB work).
- **Locks**: `flock_try_exclusive(nofollow?, create?)`, `flock_try_shared_nofollow` →
  `Option[FileLock]` (`None` while another holder has it); `FileLock::unlock`.
- `random_bytes` / `random_fill`, `monotonic_ns`.
- **Wall clock (v0.4.0)**: `unix_time_ns` / `unix_time_ms`, time since the Unix epoch without a
  `World`. The system can set it back or forward, so time durations with `monotonic_ns`. Times that
  do not fit `Int64` nanoseconds saturate; 0 means the system could not read its clock.

Paths are `String`s passed byte-for-byte: on POSIX a `String` holding non-UTF-8 bytes (built with
`StringBuilder::write_byte`) names a non-UTF-8 file, and names read back keep their bytes. Windows
converts strict UTF-8 to UTF-16 (`MB_ERR_INVALID_CHARS`). An embedded NUL is `InvalidInput`.
Since v0.5.0 Windows paths may be longer than `MAX_PATH` without any setting of the system or the
program; one that starts with `\\?\` or `\\.\` is used unchanged. Since then a file that another
process holds without sharing it (`ERROR_SHARING_VIOLATION`) is `Busy` rather than
`PermissionDenied`, like a locked range: both can end by themselves.

`FsWatch::open` answers `Unsupported` exactly where the platform has no watcher; every other error
is about that one directory. Callers then poll, or go without.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.5.2 | No-replace publish accepts regular files | `publish_dir_noreplace_under_nofollow` publishes a staged directory under a root in one rename and returns `AlreadyExists` for occupied destinations | Use the directory operation for staged trees |

## Safety model

- **Opaque, generation-checked handles**: `File` and `FileLock` hold `priv handle : Int64`. The C
  table encodes `generation << 16 | slot + 1` (16-bit slot, 47-bit generation; slots retire instead
  of wrapping) and packs `generation | closing | inflight` into one atomic word, so `pread` /
  `pwrite` / `fsync` pin a handle with one CAS and run concurrently. `close` / `unlock` mark the slot
  closing under the table lock, wait on its condition variable until every in-flight call has
  drained, and only then close the descriptor: a racing `pread` gets the data or `BadHandle`, never
  a reused descriptor. Each slot records its kind, so a lock handle is never accepted as a file
  handle and a read-only handle refuses `pwrite`.
- **Confinement**: every `*_under` operation acts through the descriptor of the leaf's parent
  directory, reached component by component with `O_NOFOLLOW | O_DIRECTORY`; a link anywhere on the
  way (or as the leaf, for everything but `unlink`) is `SymlinkLoop`, so neither a planted link nor
  a concurrent rename of an ancestor redirects a write outside `root`. Atomic writes re-check that
  the temporary is still the inode they wrote before renaming it.
- **Never blocks on special files**: regular-file opens use `O_NONBLOCK` and check `S_ISREG` on the
  opened descriptor (FIFOs, sockets, devices are `NotRegular`).
- **No `abort()`**: allocation failure is `NoMemory`; every native buffer is freed with
  `pion_fs_ops_free`.
- **Symbols**: `pion_fs_ops_*` (the Pion runtime owns the `pion_fs_*` namespace).

## Verification

```sh
pionc test --json packages/fs_ops                 # Pion integration tests
pionc run packages/fs_ops/e2e/threads             # shared-handle pwrite/pread, flock contention, close race, batched publish
cc -std=c11 -O2 -Wall -Wextra -Werror packages/fs_ops/native/pion_fs_ops.c packages/fs_ops/native/pion_fs_ops_test.c -lpthread -o /tmp/t && /tmp/t
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/fs_ops/native/pion_fs_ops.c packages/fs_ops/native/pion_fs_ops_test.c -lpthread -o /tmp/a && /tmp/a
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/fs_ops/native/pion_fs_ops.c packages/fs_ops/native/pion_fs_ops_test.c -lpthread -o /tmp/ts && /tmp/ts
zig cc -target x86_64-windows-gnu -std=c11 -O2 -Wall -Wextra -Werror -c packages/fs_ops/native/pion_fs_ops.c -o /tmp/w.o
```

On Linux kernels with `vm.mmap_rnd_bits` above 28, the TSan runtime itself can abort at start-up
(`FATAL: ThreadSanitizer: unexpected memory mapping`); run the TSan binary under
`setarch "$(uname -m)" -R`.

## Benchmark

`bench/run_bench.sh [rounds] [workdir]` builds `bench/pion` (`pionc build --release`) and a Rust
twin `bench/rust` (`std::fs` + `libc`, `--release`, fat LTO) that issues the same system calls in
the same order (e.g. `fsync(2)` rather than macOS `F_FULLFSYNC`, the same `openat` walk, the same
temporary-name scheme), and `bench/bench_compare.py` runs them in alternating rounds on a fresh
directory per run, refusing any run whose stdout (counts and SHA-256 of the bytes read, written and
listed) differs between the two. Medians of per-operation time; "Pion speed" is Rust time / Pion
time (above 1.0 means Pion is faster).

### macOS ARM64 (Apple M4, macOS 27.2, APFS: clones are copy-on-write), 11 rounds

| Workload | Pion median / op | Rust median / op | Pion speed vs Rust |
|---|---:|---:|---:|
| lstat x50,000 | 1.00 µs | 995 ns | 0.995x |
| no-follow root open_ro + pread 4 KiB + close x20,000 | 26.88 µs | 27.29 µs | 1.015x |
| flock exclusive try-lock + unlock x20,000 | 14.14 µs | 14.07 µs | 0.995x |
| write_file_atomic 4 KiB sync_dir=false x2,000 | 152.60 µs | 153.54 µs | 1.006x |
| write_file_atomic 4 KiB sync_dir=true x200 | 168.53 µs | 170.43 µs | 1.011x |
| clone_file 1 MiB x1,000 | 161.37 µs | 159.72 µs | 0.990x |
| read_dir 1,000 entries sorted x500 | 341.61 µs | 339.49 µs | 0.994x |

### Linux x86_64 (dedicated 12-vCPU VM, kernel 6.6, overlayfs: clones fall back to a byte copy), 11 rounds

| Workload | Pion median / op | Rust median / op | Pion speed vs Rust |
|---|---:|---:|---:|
| lstat x50,000 | 1.44 µs | 1.44 µs | 0.996x |
| no-follow root open_ro + pread 4 KiB + close x20,000 | 9.68 µs | 9.26 µs | 0.957x |
| flock exclusive try-lock + unlock x20,000 | 5.05 µs | 4.89 µs | 0.967x |
| write_file_atomic 4 KiB sync_dir=false x2,000 | 2.25 ms | 2.27 ms | 1.011x |
| write_file_atomic 4 KiB sync_dir=true x200 | 4.25 ms | 4.30 ms | 1.010x |
| clone_file 1 MiB x1,000 | 805.58 µs | 809.59 µs | 1.005x |
| read_dir 1,000 entries sorted x500 | 476.51 µs | 466.96 µs | 0.980x |

Both twins print byte-identical stdout for every workload (e.g. `read_dir`: `readdir n=500 entries=500000
sha256=172acf8a…`), checked on every run by `bench_compare.py`. Two fixes came out of these runs:
`read_dir` built each entry with three allocations and two copies on the Pion side and sorted with
`qsort` (glibc's alone cost ~165 µs of a 465 µs listing); it now fills one name arena, sorts compact
`(8-byte big-endian prefix, index)` keys with an inlined introsort, and copies each name once
(`cstr_to_str`) into an inline `val struct DirEntry` (0.711x → 0.980x on Linux). `File` / `FileLock`
are `val struct`s and the size at open lives in the native slot, so opening a file or taking a lock
allocates nothing on the Pion side.
