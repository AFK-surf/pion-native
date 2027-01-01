#ifndef PION_NATIVE_FS_OPS_H
#define PION_NATIVE_FS_OPS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge for operating-system filesystem primitives (Linux/Android,
// macOS/iOS, other POSIX, Windows): root-confined no-follow path walks (`openat` + `O_NOFOLLOW`
// + `O_DIRECTORY` / held `CreateFileW` parent handles), crash-safe atomic writes, no-replace
// publishes (`renameatx_np(RENAME_EXCL)` / `renameat2(RENAME_NOREPLACE)` / `MoveFileExW`),
// cross-process advisory locks (`flock` / `LockFileEx`), copy-on-write clones (`clonefile` /
// `FICLONE`), positional streaming file handles, in-place log rotation, metadata, links,
// timestamps and OS random bytes.
//
// Handles (open files and held locks) encode a 16-bit slot index and a 47-bit monotonic
// generation (never a raw fd/HANDLE). Every handle operation validates the handle and bumps the
// slot's in-flight count with one compare-and-swap on a packed `generation | closing | inflight`
// word; `close` / `unlock` marks the slot closing, waits on the table condition variable until
// every in-flight operation has drained, and only then closes the descriptor, so a racing
// `pread` never touches a reused descriptor. Slots retire instead of wrapping their generation.
//
// Every path crosses the boundary as `(ptr, len)`: `ptr` must be NUL-terminated at `ptr[len]`
// and hold no NUL before it (PION_FS_OPS_E_INVALID_INPUT otherwise). Bytes are passed through
// unchanged on POSIX (non-UTF-8 names work); Windows converts strict UTF-8 to UTF-16, makes the path
// absolute and gives it the `\\?\` (`\\?\UNC\`) prefix, so that paths may be longer than MAX_PATH. A
// path that has a prefix already is used as it is.

// Negative status codes. Unmapped OS errors are `PION_FS_OPS_E_OS_BASE - errno`
// (Windows: `PION_FS_OPS_E_OS_BASE - GetLastError()`).
#define PION_FS_OPS_E_BUSY            (-1)   // in use elsewhere: a lock (EWOULDBLOCK / ERROR_LOCK_VIOLATION),
                                              // or a file open without sharing (ERROR_SHARING_VIOLATION)
#define PION_FS_OPS_E_NOT_FOUND       (-2)   // ENOENT, ENOTDIR on a path component
#define PION_FS_OPS_E_PERMISSION      (-3)   // EACCES, EPERM, EROFS
#define PION_FS_OPS_E_IS_DIR          (-4)   // a directory where a file was required
#define PION_FS_OPS_E_SYMLINK_LOOP    (-5)   // a symbolic link / reparse point refused (ELOOP)
#define PION_FS_OPS_E_INVALID_INPUT   (-6)   // bad argument, embedded NUL, `..`/absolute relative path
#define PION_FS_OPS_E_ALREADY_EXISTS  (-7)   // EEXIST
#define PION_FS_OPS_E_UNSUPPORTED     (-8)   // feature missing on this platform / filesystem
#define PION_FS_OPS_E_BAD_HANDLE      (-9)   // forged, stale, closed or wrong-kind handle
#define PION_FS_OPS_E_NOMEM           (-10)  // allocation failure (never abort())
#define PION_FS_OPS_E_TABLE_FULL      (-11)  // handle table exhausted
#define PION_FS_OPS_E_NOT_REGULAR     (-12)  // FIFO, socket, device or other non-regular file
#define PION_FS_OPS_E_NOT_EMPTY       (-13)  // ENOTEMPTY
#define PION_FS_OPS_E_TOO_LARGE       (-14)  // a read cap was exceeded
#define PION_FS_OPS_E_NOT_DIR         (-15)  // a non-directory where a directory was required
#define PION_FS_OPS_E_OS_BASE         (-1000)

// Entry kinds (`stat`, `read_dir`).
#define PION_FS_OPS_KIND_FILE  0
#define PION_FS_OPS_KIND_DIR   1
#define PION_FS_OPS_KIND_LINK  2
#define PION_FS_OPS_KIND_OTHER 3

// `pion_fs_ops_clone_file` success values.
#define PION_FS_OPS_CLONE_COW  1
#define PION_FS_OPS_CLONE_COPY 2

// `pion_fs_ops_link_or_copy` success values.
#define PION_FS_OPS_LINK_HARD 1
#define PION_FS_OPS_LINK_COPY 2

// `pion_fs_ops_stat` writes one PION_FS_OPS_STAT_SIZE-byte record:
//   0  i32 kind        4  u32 mode (st_mode & 07777)   8  i64 size
//   16 u64 dev         24 u64 ino
//   32 f64 mtime_ms    40 f64 ctime_ms    48 f64 atime_ms   (sec * 1e3 + nsec / 1e6, signed)
//   56 i32 uid (-1 on Windows)            60 u32 nlink
#define PION_FS_OPS_STAT_SIZE 64

// StatEx: 0 i32 kind, 4 u32 mode, 8 i64 size, 16 u64 dev, 24 u64 ino,
// 32 u64 nlink, 40 i64 blocks (512 bytes), 48/56/64 i64 mtime/ctime/atime seconds,
// 72/76/80 i32 corresponding nanoseconds, 84 i32 uid. No floating-point conversion.
#define PION_FS_OPS_STAT_EX_SIZE 88
// read_dir_stat[_under]: i32 name length, StatEx, name bytes, NUL. Free with
// pion_fs_ops_free. Omit vanished entries, fail the scan on other lookup errors.
#define PION_FS_OPS_DIRENT_STAT_HEADER (4 + PION_FS_OPS_STAT_EX_SIZE)
int32_t pion_fs_ops_stat_ex(const char *path, int64_t path_len, int32_t follow, uint8_t *out);
int32_t pion_fs_ops_stat_ex_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, uint8_t *out);
void *pion_fs_ops_read_dir_stat(const char *path, int64_t path_len, int32_t sorted, int64_t *out_len, int32_t *out_status);
void *pion_fs_ops_read_dir_stat_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t sorted, int64_t *out_len, int32_t *out_status);


// `read_dir` / `read_dir_under` return a malloc'd frame of records, each
//   0 i32 name_len    4 i32 kind    8 u32 mode (read_dir_under only, else 0)
//   12 name bytes, then one NUL (record size 12 + name_len + 1)
#define PION_FS_OPS_DIRENT_HEADER 12

// ---- OS random bytes (arc4random_buf / getrandom / BCryptGenRandom) ------------------------
int32_t pion_fs_ops_random_bytes(uint8_t *buf, int64_t len);

// ---- Metadata, links, times ----------------------------------------------------------------
// `follow` 0 = lstat (a link describes itself), 1 = stat.
int32_t pion_fs_ops_stat(const char *path, int64_t path_len, int32_t follow, uint8_t *out);
// Node-style realpath: the path made absolute and `.`/`..` removed lexically, then every
// component looked at with lstat from the root and a link replaced by its target (resolved
// against the components before it); more than 256 links is PION_FS_OPS_E_SYMLINK_LOOP.
void *pion_fs_ops_realpath(const char *path, int64_t path_len, int64_t *out_len, int32_t *out_status);
void *pion_fs_ops_readlink(const char *path, int64_t path_len, int64_t *out_len, int32_t *out_status);
// `is_dir` only matters on Windows (directory symbolic link).
int32_t pion_fs_ops_symlink(const char *target, int64_t target_len, const char *link, int64_t link_len, int32_t is_dir);
int32_t pion_fs_ops_hard_link(const char *from, int64_t from_len, const char *to, int64_t to_len);
// Links regular file `from` to `to` (never following a symlink at the source leaf, never
// overwriting an existing `to`; component-by-component parent-directory symlink confinement is the
// contract of `*_under` operations). Falls back to streaming copy into an exclusive sibling
// temporary + atomic no-replace publish ONLY when hard linking fails due to cross-device (EXDEV /
// ERROR_NOT_SAME_DEVICE), unsupported filesystem (EOPNOTSUPP / ENOTSUP / ENOSYS /
// ERROR_NOT_SUPPORTED / ERROR_INVALID_FUNCTION), or link-count limit (EMLINK /
// ERROR_TOO_MANY_LINKS). Returns PION_FS_OPS_LINK_HARD, PION_FS_OPS_LINK_COPY or a negative status.
int32_t pion_fs_ops_link_or_copy(const char *from, int64_t from_len, const char *to, int64_t to_len);
int32_t pion_fs_ops_chmod(const char *path, int64_t path_len, int32_t mode);
// Times are signed fractional Unix milliseconds; `nofollow` changes a link itself.
int32_t pion_fs_ops_utimes(const char *path, int64_t path_len, double atime_ms, double mtime_ms, int32_t nofollow);
// The same with signed Unix nanoseconds, which lose nothing on the way (what a filesystem keeps is
// its own matter: NTFS 100 ns, others coarser).
int32_t pion_fs_ops_utimes_ns(const char *path, int64_t path_len, int64_t atime_ns, int64_t mtime_ns, int32_t nofollow);
// Cuts a regular file to `size` in place (same inode); FIFOs and devices are refused.
int32_t pion_fs_ops_truncate(const char *path, int64_t path_len, int64_t size);
// `sorted` 1 orders entries by their name bytes, 0 keeps the order the filesystem gives.
void *pion_fs_ops_read_dir(const char *path, int64_t path_len, int32_t sorted, int64_t *out_len, int32_t *out_status);
// flags bit 0: recursive (`mkdir -p`; an existing directory is success). Otherwise exclusive
// (an existing entry is PION_FS_OPS_E_ALREADY_EXISTS). `mode <= 0` means 0755 recursive, 0700 single.
int32_t pion_fs_ops_mkdir(const char *path, int64_t path_len, int32_t mode, int32_t flags);
// Removes a file, link or empty directory; `recursive` removes a tree without following links.
// Nothing there is success.
int32_t pion_fs_ops_remove(const char *path, int64_t path_len, int32_t recursive);
// Compares two existing paths' volumes, following symbolic links. Returns 1, 0, or a negative error.
int32_t pion_fs_ops_same_volume(const char *a, int64_t a_len, const char *b, int64_t b_len);
// Exchanges two existing directory entries atomically, or returns UNSUPPORTED if unavailable.
int32_t pion_fs_ops_swap_paths(const char *a, int64_t a_len, const char *b, int64_t b_len);

// `sync_dir` fsyncs the destination (and source) parent directories after the rename.
int32_t pion_fs_ops_rename(const char *from, int64_t from_len, const char *to, int64_t to_len, int32_t sync_dir);

// ---- Whole-file reads, atomic writes, rotation, clones -------------------------------------
// Reads a regular file (opened O_NONBLOCK so a FIFO never blocks), at most `max_bytes`
// (PION_FS_OPS_E_TOO_LARGE past it, never truncated). Returns malloc'd bytes.
void *pion_fs_ops_read_file(const char *path, int64_t path_len, int64_t max_bytes, int64_t *out_len, int32_t *out_status);
// Crash-safe replace: exclusive no-follow temporary in the same directory, explicit fchmod
// (`mode < 0` keeps 0666 & ~umask), write_all + fsync, rename, then (with `sync_dir`) fsync of the
// parent directory, ignoring EINVAL/EROFS/ENOTSUP/EOPNOTSUPP/ENOSYS/EPERM/EACCES/EBADF there but
// passing EIO/ENOSPC/EDQUOT and every other error up.
int32_t pion_fs_ops_write_file_atomic(const char *path, int64_t path_len, const uint8_t *data, int64_t len, int32_t mode, int32_t sync_dir);
// Rotates a log other processes append to once it is larger than `cap`: its last `keep` bytes
// are streamed into a fresh random temporary beside it (exclusive, no-follow, 0600), renamed to
// `<path>.1`, then `<path>` is truncated to 0 in place (same inode) through the one descriptor it
// was read from. Returns 1 rotated, 0 when it is missing or not over `cap`, else a status (an
// unreadable log or a non-regular file is an error, not "nothing to do").
int32_t pion_fs_ops_rotate_in_place(const char *path, int64_t path_len, int64_t cap, int64_t keep);
// Clones a regular file (the source is never followed). macOS: clonefile(CLONE_NOFOLLOW);
// Linux: ioctl(FICLONE); a byte copy only with `allow_copy_fallback`. `excl` refuses an existing
// destination (PION_FS_OPS_E_ALREADY_EXISTS), otherwise it is replaced atomically. Returns
// PION_FS_OPS_CLONE_COW, PION_FS_OPS_CLONE_COPY or a status (PION_FS_OPS_E_UNSUPPORTED without fallback).
int32_t pion_fs_ops_clone_file(const char *from, int64_t from_len, const char *to, int64_t to_len, int32_t excl, int32_t allow_copy_fallback);

// ---- Root-confined no-follow operations ----------------------------------------------------
// `rel` is relative to `root` (`/` or `\` separated, at most 128 components; no empty (`a//b`),
// `.` or `..` component; no trailing separator except one on the directory operations
// `rmdir_under`, `mkdir_under`, `ensure_dir_mode_under`, `read_dir_under`, `sync_dir_under`, and on
// `stat_under`). `root` must be a
// directory, not a link (trailing separators are stripped before it is opened no-follow); no
// component of `rel` is followed if it is a link (PION_FS_OPS_E_SYMLINK_LOOP). Operations marked
// (mk) create missing parent directories 0755.
//
// `sync_dir` makes the change to the names itself last: once it happened, every directory whose
// entries changed is fsynced (also the parent of each directory made on the way), with the errors
// `pion_fs_ops_write_file_atomic` ignores there ignored here too. An error of that fsync is returned
// though the change has happened. Windows moves with MOVEFILE_WRITE_THROUGH instead. Whoever makes
// many changes passes 0 and calls `pion_fs_ops_sync_dir_under` once for each directory at the end.

// Reads up to `max_bytes` from `offset` of a regular file; `*out_size` is the file size.
// flags bit 0: refuse a file with no group/other permission bits (owner-only).
void *pion_fs_ops_read_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                         int64_t offset, int64_t max_bytes, int32_t flags,
                         int64_t *out_len, int64_t *out_size, int32_t *out_status);
// (mk) Opens (or, at `offset` 0 only, creates with `mode`, `<= 0`: 0600) and writes at `offset`
// (<= current size; a missing file with `offset > 0` is INVALID_INPUT and nothing is created);
// `truncate_end` cuts the file at `offset + len`.
int32_t pion_fs_ops_write_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                            const uint8_t *data, int64_t len, int64_t offset, int32_t mode, int32_t truncate_end);
// (mk) Creates an empty file exclusively.
int32_t pion_fs_ops_create_excl_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode);
// Writes into an existing regular file at `offset`, then fsyncs it with `sync`.
int32_t pion_fs_ops_write_at_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                               const uint8_t *data, int64_t len, int64_t offset, int32_t sync);
// (mk for dst) Moves regular file `src` to `dst` only if `dst` does not exist. What the file holds is
// the caller's to fsync before.
int32_t pion_fs_ops_publish_noreplace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                        const char *dst, int64_t dst_len, int32_t sync_dir);
// (mk for dst) Atomically moves a directory to an absent name. Occupied destinations, including
// symlinks, return ALREADY_EXISTS. The caller must control the staging leaf until the move.
int32_t pion_fs_ops_publish_dir_noreplace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                               const char *dst, int64_t dst_len);
// (mk for dst) Moves regular file `src` over `dst` (which must be absent or a regular file).
int32_t pion_fs_ops_publish_replace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                      const char *dst, int64_t dst_len, int32_t sync_dir);
// Exchanges two existing regular files atomically: at any moment both names lead to one of them.
// UNSUPPORTED, with nothing changed, where the system (Windows) or the filesystem cannot.
int32_t pion_fs_ops_exchange_under(const char *root, int64_t root_len, const char *a, int64_t a_len, const char *b,
                                   int64_t b_len, int32_t sync_dir);
// (mk) Atomic temp + fsync + rename inside the confined parent; `mode <= 0`: 0600.
int32_t pion_fs_ops_write_atomic_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                   const uint8_t *data, int64_t len, int32_t mode, int32_t sync_dir);
int32_t pion_fs_ops_unlink_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len);
int32_t pion_fs_ops_rmdir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len);
// (mk) Creates the directory if missing, then fchmods it (no-follow) to `mode & 0777`.
int32_t pion_fs_ops_ensure_dir_mode_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode);
// Creates the directory `rel`. `recursive` 0: its parent must exist and it must not
// (PION_FS_OPS_E_ALREADY_EXISTS); 1: (mk), and a directory that is there is success, a link
// PION_FS_OPS_E_SYMLINK_LOOP. `mode <= 0` means 0755 recursive, 0700 single; the umask applies.
int32_t pion_fs_ops_mkdir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode,
                            int32_t recursive, int32_t sync_dir);
// (mk) Creates the symbolic link `rel` (never over an existing entry). `target` is stored as given
// (Windows: with `\` for `/`) and never looked at, so it may name anything, also outside `root`;
// following it is what the other `_under` operations refuse. `is_dir` only matters on Windows.
int32_t pion_fs_ops_symlink_under(const char *root, int64_t root_len, const char *target, int64_t target_len,
                              const char *rel, int64_t rel_len, int32_t is_dir, int32_t sync_dir);
// The target of the link `rel`, malloc'd (PION_FS_OPS_E_INVALID_INPUT when it is no link).
void *pion_fs_ops_readlink_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_len,
                             int32_t *out_status);
// Sets the mode (0..=07777, -1 keeps it) and the modification time (signed Unix nanoseconds) of a
// regular file or directory, keeps its access time, and writes what the system made of them to the 16
// bytes at `out` (mode, then nanoseconds; Int64 each, no alignment needed), read back through the same
// descriptor. A filesystem may round the time and drop mode bits, so compare. A link is
// PION_FS_OPS_E_SYMLINK_LOOP. Only where a file its owner may not open cannot be held otherwise
// (Apple's systems, Linux without /proc) it goes by name, no-follow, and a name that turns out to mean
// another file afterwards is PION_FS_OPS_E_SYMLINK_LOOP too. Windows keeps of the mode the owner's write
// bit, and that for files only. Not flushed, and after an error the mode may have changed already.
int32_t pion_fs_ops_set_meta_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode,
                               int64_t mtime_ns, uint8_t *out);
// Flushes the entries of the directory `rel` (empty `rel` or `.`: the root). `full` also flushes the
// drive's cache, as `pion_fs_ops_file_full_fsync` does. Every error is returned;
// PION_FS_OPS_E_UNSUPPORTED means the filesystem cannot do it.
int32_t pion_fs_ops_sync_dir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t full);
// Lists the directory at `rel` (empty `rel` or `.`: the root), each entry lstat'd on the one
// directory descriptor (records carry the mode).
void *pion_fs_ops_read_dir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                             int64_t *out_len, int32_t *out_status);
// Writes the `pion_fs_ops_stat` record of `rel` (empty `rel` or `.`: the root itself) without
// opening it for reading. lstat semantics: a final link describes itself (kind
// PION_FS_OPS_KIND_LINK, `fstatat(.., AT_SYMLINK_NOFOLLOW)`; Windows: a name-surrogate reparse
// point opened with FILE_FLAG_OPEN_REPARSE_POINT) and its target is never looked at; a link
// among the parent components is PION_FS_OPS_E_SYMLINK_LOOP. One trailing separator is accepted
// and requires a directory: a link there is PION_FS_OPS_E_SYMLINK_LOOP, anything else
// PION_FS_OPS_E_NOT_DIR.
int32_t pion_fs_ops_stat_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, uint8_t *out);

// ---- Streaming handles ---------------------------------------------------------------------
// Opens a regular file read-only (`nofollow` refuses a final link) and returns a handle (> 0) or
// a status; `*out_size` receives its size at open.
int64_t pion_fs_ops_open_ro(const char *path, int64_t path_len, int32_t nofollow, int64_t *out_size);
int64_t pion_fs_ops_open_ro_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_size);
// (mk) Exclusive create (`mode <= 0`: 0600), returns a read-write handle.
int64_t pion_fs_ops_create_excl_open_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode);
// Reads up to `len` bytes at 64-bit `offset` into `buf` (short only at end of file); returns
// the count or a status.
int64_t pion_fs_ops_file_pread(int64_t handle, uint8_t *buf, int64_t len, int64_t offset);
// Writes all `len` bytes at `offset` (read-write handles only).
int32_t pion_fs_ops_file_pwrite(int64_t handle, const uint8_t *data, int64_t len, int64_t offset);
// fsync(2) (Windows: FlushFileBuffers, nothing for a read-only handle). On Apple's systems that hands
// the data to the drive, whose own cache can still lose it with the power.
int32_t pion_fs_ops_file_fsync(int64_t handle);
// Flushes the file and the drive's cache: fcntl(F_FULLFSYNC) on Apple's systems, where it takes
// milliseconds and covers everything the drive was given before (so once for a whole batch, after an
// fsync of each file), fsync(2) / FlushFileBuffers elsewhere. PION_FS_OPS_E_UNSUPPORTED where the
// filesystem has no F_FULLFSYNC: nothing weaker is done in its place, that is up to the caller.
int32_t pion_fs_ops_file_full_fsync(int64_t handle);
int64_t pion_fs_ops_file_size(int64_t handle);
// The size the file had when it was opened (no system call).
int64_t pion_fs_ops_file_size_at_open(int64_t handle);
// Closes a file handle after draining in-flight operations; a second close is BAD_HANDLE.
int32_t pion_fs_ops_file_close(int64_t handle);

// ---- Cross-process advisory locks (released when the handle closes) ------------------------
// Non-blocking exclusive lock. `nofollow` refuses a link (and opens O_NONBLOCK, regular files
// only); `create` makes a missing lock file 0600. Returns a handle, PION_FS_OPS_E_BUSY or a status.
int64_t pion_fs_ops_flock_try_exclusive(const char *path, int64_t path_len, int32_t nofollow, int32_t create);
// Non-blocking shared lock on an existing regular file, never through a link.
int64_t pion_fs_ops_flock_try_shared(const char *path, int64_t path_len);
int32_t pion_fs_ops_flock_unlock(int64_t handle);

// ---- User directories, environment expansion, writability probe (v0.2.0) --------------------
// `pion_fs_ops_known_dir` selectors.
#define PION_FS_OPS_DIR_HOME      0
#define PION_FS_OPS_DIR_DATA      1
#define PION_FS_OPS_DIR_CACHE     2
#define PION_FS_OPS_DIR_CONFIG    3
#define PION_FS_OPS_DIR_DOWNLOADS 4
#define PION_FS_OPS_DIR_TEMP      5

// The user's home directory (malloc'd, no trailing separator). POSIX: `HOME` when it is an
// absolute path, else the passwd entry of the effective uid (`getpwuid_r`); Windows:
// `SHGetKnownFolderPath(FOLDERID_Profile)`, else `USERPROFILE`, else `HOMEDRIVE` + `HOMEPATH`.
// PION_FS_OPS_E_NOT_FOUND when nothing names one. The directory is not required to exist.
void *pion_fs_ops_home_dir(int64_t *out_len, int32_t *out_status);
// A standard per-user directory (malloc'd, no trailing separator; it may not exist yet):
//   Linux / BSD (XDG): Data `$XDG_DATA_HOME` | `~/.local/share`, Cache `$XDG_CACHE_HOME` | `~/.cache`,
//     Config `$XDG_CONFIG_HOME` | `~/.config` (relative XDG values are ignored, as the spec says),
//     Downloads `XDG_DOWNLOAD_DIR` of `<config>/user-dirs.dirs` | `~/Downloads`, Temp `$TMPDIR` | `/tmp`.
//   macOS: Data and Config `~/Library/Application Support`, Cache `~/Library/Caches`, Downloads
//     `~/Downloads`, Temp `$TMPDIR` | `confstr(_CS_DARWIN_USER_TEMP_DIR)`. iOS: Downloads is UNSUPPORTED.
//   Windows: Data and Config FOLDERID_RoamingAppData, Cache FOLDERID_LocalAppData, Downloads
//     FOLDERID_Downloads (all `SHGetKnownFolderPath`), Temp `GetTempPathW`.
//   Android: only what `HOME` / `XDG_*` name (UNSUPPORTED without `HOME`); Temp `$TMPDIR` | `/data/local/tmp`.
// An unknown selector is PION_FS_OPS_E_INVALID_INPUT.
void *pion_fs_ops_known_dir(int32_t which, int64_t *out_len, int32_t *out_status);
// Windows: `ExpandEnvironmentStringsW` (`%NAME%` references; an unknown one stays as written),
// buffer grown to the size it reports until the result fits (never truncated; results longer than
// MAX_PATH are fine). POSIX: no expansion at all, the input comes back unchanged (no `$NAME` / `~`
// handling: that is shell syntax, not path syntax). Empty input gives an empty result.
void *pion_fs_ops_expand_env(const char *s, int64_t len, int64_t *out_len, int32_t *out_status);
// 0 when a file can be created in directory `dir` right now. `dir` is opened no-follow (a link,
// or a reparse point on Windows, is PION_FS_OPS_E_SYMLINK_LOOP; a non-directory NOT_DIR); a random
// `.pion-probe-*` name is created exclusively inside it (POSIX `O_CREAT | O_EXCL | O_NOFOLLOW` and
// unlinked at once; Windows `CREATE_NEW | FILE_FLAG_DELETE_ON_CLOSE`), so nothing is left behind.
// A read-only directory or filesystem is PION_FS_OPS_E_PERMISSION.
int32_t pion_fs_ops_probe_writable(const char *dir, int64_t dir_len);

// ---- Recursive root-confined filesystem watcher --------------------------------------------
// Watch event kinds in `pion_fs_ops_watch_poll` frames.
#define PION_FS_OPS_WATCH_MODIFIED  0
#define PION_FS_OPS_WATCH_CREATED   1
#define PION_FS_OPS_WATCH_REMOVED   2
#define PION_FS_OPS_WATCH_RENAMED   3
#define PION_FS_OPS_WATCH_METADATA  4
#define PION_FS_OPS_WATCH_OVERFLOW  5

// `pion_fs_ops_watch_poll` returns a malloc'd frame (free with `pion_fs_ops_free`):
//   0  u32 flags       (bit 0: overflow, bit 1: has_token)
//   4  u32 token_len   (0 when !has_token)
//   8  u32 event_count
//   12 token_len bytes of next_token
//   then `event_count` records, each:
//     0  i32 kind (PION_FS_OPS_WATCH_*)
//     4  i32 path_len
//     8  path_len bytes of rel_path (unified `/` separator, relative to root), then one NUL
#define PION_FS_OPS_WATCH_FRAME_HEADER 12
#define PION_FS_OPS_WATCH_FLAG_OVERFLOW 1u
#define PION_FS_OPS_WATCH_FLAG_TOKEN    2u

// Opens a recursive watcher confined to directory `root` (no-follow: a symlink/reparse root is
// PION_FS_OPS_E_SYMLINK_LOOP, a non-directory PION_FS_OPS_E_NOT_DIR). `since_token` may be NULL
// with `since_token_len == 0`. Returns a handle (> 0) or a negative status. Platforms without a
// watcher (iOS, BSDs) answer PION_FS_OPS_E_UNSUPPORTED to every valid argument: scan instead.
int64_t pion_fs_ops_watch_open(const char *root, int64_t root_len,
                               const uint8_t *since_token, int64_t since_token_len);
// Blocks up to `timeout_ms` (< 0: until event, wake or close; 0: non-blocking check) and returns
// a malloc'd event batch frame (`*out_status == 0`), or NULL with `*out_status < 0`.
void *pion_fs_ops_watch_poll(int64_t handle, int32_t timeout_ms, int64_t *out_len, int32_t *out_status);
// Wakes a thread blocked in `pion_fs_ops_watch_poll` (thread-safe; returns 0 or BAD_HANDLE).
int32_t pion_fs_ops_watch_wake(int64_t handle);
// Idempotently closes a watcher, waking any blocked `poll` and draining in-flight calls before
// releasing OS handles and background queues/threads. Returns 0 (or BAD_HANDLE for wrong kind).
int32_t pion_fs_ops_watch_close(int64_t handle);

// ---- Misc ------------------------------------------------------------------------------------
int64_t pion_fs_ops_monotonic_ns(void);
// Wall clock: nanoseconds since 1970-01-01 UTC. The system can step it either way. Times that do not
// fit saturate at INT64_MIN / INT64_MAX. 0 when the system cannot read its clock.
int64_t pion_fs_ops_unix_time_ns(void);
// Returns 1 when `status` is this platform's cross-device OS error (POSIX EXDEV, Windows
// ERROR_NOT_SAME_DEVICE), else 0.
int32_t pion_fs_ops_is_cross_device_status(int32_t status);
// Human-readable message for a status code (malloc'd, free with pion_fs_ops_free).
void *pion_fs_ops_strerror(int32_t code, int64_t *out_len);
void pion_fs_ops_free(void *ptr);

#ifdef PION_FS_OPS_TESTING
// ---- Test hooks (C test builds only, -DPION_FS_OPS_TESTING; not part of the Pion API) -------
// st_blocks for `bytes` of allocation, rounded up to whole 512-byte blocks (0 for bytes <= 0).
int64_t pion_fs_ops_test_blocks_512(int64_t bytes);
// The conversions behind pion_fs_ops_unix_time_ns, POSIX and Windows, on every platform.
int64_t pion_fs_ops_test_unix_ns_from_timespec(int64_t sec, int64_t nsec);
int64_t pion_fs_ops_test_unix_ns_from_filetime(uint64_t ticks);
uint64_t pion_fs_ops_test_filetime_from_unix_ns(int64_t ns);
// What Windows builds make of a GetLastError() code and of a path (UTF-16 code units, `out` has room
// for n + 6): the status, the long-path form, the length of the volume part, and the length without
// trailing separators.
int32_t pion_fs_ops_test_status_of_win(uint32_t code);
int32_t pion_fs_ops_test_is_cross_device_win(uint32_t code);
int32_t pion_fs_ops_test_link_fallback_win(uint32_t code);
size_t pion_fs_ops_test_verbatim_path(const uint16_t *p, size_t n, uint16_t *out);
size_t pion_fs_ops_test_root_units(const uint16_t *p, size_t n);
size_t pion_fs_ops_test_trimmed_units(const uint16_t *p, size_t n);
// Directory fsyncs asked for, and full flushes done, by this thread (POSIX), and the errno its next
// one fails with instead (0: none).
int64_t pion_fs_ops_test_dir_syncs(void);
int64_t pion_fs_ops_test_full_syncs(void);
void pion_fs_ops_test_fail_next_sync(int32_t dir_error, int32_t full_error);
// The errno the next exchange of this thread fails with, with nothing changed.
void pion_fs_ops_test_fail_next_exchange(int32_t error);
// The errno / Win32 error the next hard-link attempt inside pion_fs_ops_link_or_copy fails with.
void pion_fs_ops_test_fail_next_link(int32_t error);
// One-shot hook invoked right before atomic no-replace publish in pion_fs_ops_link_or_copy's fallback.
void pion_fs_ops_test_set_link_before_publish(void (*hook)(void));
// One-shot hook invoked right after linkat commits in publish_noreplace_at and before unlinkat.
void pion_fs_ops_test_set_link_after_commit(void (*hook)(void));
// One-shot fault controls for pion_fs_ops_link_or_copy: `force_fallback_publish` skips renameat2 /
// renameatx_np to exercise the linkat+unlinkat publish path; `copy_error` fails the copy mid-flight;
// `force_stage` skips /proc/self/fd to exercise staged hard-link verification; `tmp_fstat_error`
// fails the initial fstat of the copy temporary.
void pion_fs_ops_test_link_faults(int32_t force_fallback_publish, int32_t copy_error, int32_t force_stage,
                                  int32_t tmp_fstat_error);
#if !defined(_WIN32)
// pion_fs_ops_unix_time_ns read from another clock id.
int64_t pion_fs_ops_test_unix_ns_of_clock(int32_t clock);
// For this thread's pion_fs_ops_set_meta_under calls: `flags` 1 has the first open refused, 2 has /proc
// missing; `hook` runs once, between the look at such a file and its change.
void pion_fs_ops_test_set_meta(int32_t flags, void (*hook)(void));
#endif
// Entries this thread's Darwin listings described from bulk attributes without a per-entry
// lookup (always 0 elsewhere).
int64_t pion_fs_ops_test_bulk_records(void);
// Injects a synthetic queue overflow + watch-tree rescan into a live watcher (test builds only).
int32_t pion_fs_ops_test_watch_inject_overflow(int64_t handle);
#endif

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_FS_OPS_H
