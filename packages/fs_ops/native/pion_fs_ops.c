// Cross-platform C11 FFI bridge for operating-system filesystem primitives (see pion_fs_ops.h).
//
// Handle safety: handles are `generation << 16 | (slot + 1)`; each slot carries one atomic word
// `generation << 17 | closing << 16 | inflight` so the hot path validates and pins a handle with a
// single compare-and-swap. `close` sets `closing` under `g_table_lock`, waits on the table
// condition variable until `inflight` drains, then closes the descriptor. Slots retire instead
// of wrapping their generation. A slot also records its kind (read-only file, read-write file,
// lock) so a handle of one kind is never accepted where another is expected.
//
// Confinement: every `*_under` entry point opens `root` (O_DIRECTORY | O_NOFOLLOW) and then each
// directory component of `rel` with `openat(.., O_DIRECTORY | O_NOFOLLOW)`, acting only through
// the last directory descriptor and the leaf name, so neither a link nor a concurrent rename of
// an ancestor can redirect the operation outside `root`. Windows holds a handle on every parent
// (no FILE_SHARE_DELETE, FILE_FLAG_OPEN_REPARSE_POINT) for the duration of the operation and
// refuses reparse points.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if (defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)) && \
    !defined(__BSD_VISIBLE)
#define __BSD_VISIBLE 1
#endif

#include "pion_fs_ops.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------------------------
// Platform layer: locks, atomics
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <objbase.h>
#include <shlobj.h>

typedef HANDLE pion_fs_ops_fd_t;
#define PION_FS_OPS_BAD_FD INVALID_HANDLE_VALUE
typedef SRWLOCK pion_fs_ops_lock_t;
typedef CONDITION_VARIABLE pion_fs_ops_cond_t;
#define PION_FS_OPS_LOCK_INIT SRWLOCK_INIT
#define PION_FS_OPS_COND_INIT CONDITION_VARIABLE_INIT
static void pion_fs_ops_lock(pion_fs_ops_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_fs_ops_unlock(pion_fs_ops_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_fs_ops_cond_wait(pion_fs_ops_cond_t *c, pion_fs_ops_lock_t *l) { SleepConditionVariableSRW(c, l, INFINITE, 0); }
static void pion_fs_ops_cond_broadcast(pion_fs_ops_cond_t *c) { WakeAllConditionVariable(c); }

#else // POSIX

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#if TARGET_OS_OSX
#include <CoreFoundation/CoreFoundation.h>
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <sys/param.h>
#endif
#endif
#if defined(__linux__)
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#endif

typedef int pion_fs_ops_fd_t;
#define PION_FS_OPS_BAD_FD (-1)
typedef pthread_mutex_t pion_fs_ops_lock_t;
typedef pthread_cond_t pion_fs_ops_cond_t;
#define PION_FS_OPS_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_FS_OPS_COND_INIT PTHREAD_COND_INITIALIZER
static void pion_fs_ops_lock(pion_fs_ops_lock_t *l) { pthread_mutex_lock(l); }
static void pion_fs_ops_unlock(pion_fs_ops_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_fs_ops_cond_wait(pion_fs_ops_cond_t *c, pion_fs_ops_lock_t *l) { pthread_cond_wait(c, l); }
static void pion_fs_ops_cond_broadcast(pion_fs_ops_cond_t *c) { pthread_cond_broadcast(c); }

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

#endif // _WIN32

#if defined(_MSC_VER) && !defined(__clang__)
static uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static void a_store64(volatile uint64_t *p, uint64_t v) { InterlockedExchange64((volatile LONG64 *)p, (LONG64)v); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    LONG64 prev = InterlockedCompareExchange64((volatile LONG64 *)p, (LONG64)desired, (LONG64)*expected);
    if ((uint64_t)prev == *expected) {
        return 1;
    }
    *expected = (uint64_t)prev;
    return 0;
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, -(LONG64)v);
}
static uint64_t a_fetch_add64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)v);
}
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static int a_cas64(volatile uint64_t *p, uint64_t *expected, uint64_t desired) {
    return __atomic_compare_exchange_n(p, expected, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static uint64_t a_fetch_sub64(volatile uint64_t *p, uint64_t v) { return __atomic_fetch_sub(p, v, __ATOMIC_ACQ_REL); }
static uint64_t a_fetch_add64(volatile uint64_t *p, uint64_t v) { return __atomic_fetch_add(p, v, __ATOMIC_RELAXED); }
#endif

#if defined(__APPLE__) || defined(_WIN32) || defined(PION_FS_OPS_TESTING)
// 512-byte blocks covering `bytes` of allocation, rounded up as st_blocks is (never overflows).
static int64_t blocks_512(int64_t bytes) { return bytes <= 0 ? 0 : (bytes - 1) / 512 + 1; }
#endif

// A Unix time as nanoseconds, saturating at the Int64 limits (1677-09-21 and 2262-04-11).
static int64_t unix_ns_from_timespec(int64_t sec, int64_t nsec) {
    // INT64_MAX is 9223372036 s + 854775807 ns, INT64_MIN is -9223372037 s + 145224192 ns.
    nsec = nsec < 0 ? 0 : nsec > 999999999 ? 999999999 : nsec;
    if (sec > 9223372036LL || (sec == 9223372036LL && nsec > 854775807)) {
        return INT64_MAX;
    }
    if (sec < -9223372037LL || (sec == -9223372037LL && nsec < 145224192)) {
        return INT64_MIN;
    }
    // Near INT64_MIN the seconds alone do not fit: take one of them from the nanoseconds.
    return sec < 0 ? (sec + 1) * 1000000000LL + (nsec - 1000000000LL) : sec * 1000000000LL + nsec;
}

#if defined(_WIN32) || defined(PION_FS_OPS_TESTING)
// FILETIME ticks (100 ns from 1601-01-01) as Unix nanoseconds, saturating at the Int64 limits.
static int64_t unix_ns_from_filetime(uint64_t ticks) {
    const uint64_t epoch = 116444736000000000ULL; // 1970-01-01
    const uint64_t most = (uint64_t)INT64_MAX / 100u;
    if (ticks >= epoch) {
        uint64_t d = ticks - epoch;
        return d > most ? INT64_MAX : (int64_t)d * 100;
    }
    uint64_t d = epoch - ticks;
    return d > most ? INT64_MIN : -((int64_t)d * 100);
}

// Unix nanoseconds as FILETIME ticks, rounded down to 100 ns. Every Int64 fits (1677 to 2262).
static uint64_t filetime_from_unix_ns(int64_t ns) {
    int64_t ticks = ns / 100 - (ns % 100 < 0 ? 1 : 0);
    return (uint64_t)(ticks + 116444736000000000LL);
}

// The status of a GetLastError() code. The numbers are spelled out so that every platform's test
// build can check the mapping.
static int32_t status_of_win(uint32_t e) {
    switch (e) {
    case 2:   // ERROR_FILE_NOT_FOUND
    case 3:   // ERROR_PATH_NOT_FOUND
    case 53:  // ERROR_BAD_NETPATH
    case 123: // ERROR_INVALID_NAME
        return PION_FS_OPS_E_NOT_FOUND;
    case 5:    // ERROR_ACCESS_DENIED
    case 19:   // ERROR_WRITE_PROTECT
    case 1314: // ERROR_PRIVILEGE_NOT_HELD
        return PION_FS_OPS_E_PERMISSION;
    case 32: // ERROR_SHARING_VIOLATION: another handle is open without the sharing this needs
    case 33: // ERROR_LOCK_VIOLATION
        return PION_FS_OPS_E_BUSY;
    case 267: // ERROR_DIRECTORY
        return PION_FS_OPS_E_NOT_DIR;
    case 681:  // ERROR_STOPPED_ON_SYMLINK
    case 1921: // ERROR_CANT_RESOLVE_FILENAME
        return PION_FS_OPS_E_SYMLINK_LOOP;
    case 80:  // ERROR_FILE_EXISTS
    case 183: // ERROR_ALREADY_EXISTS
        return PION_FS_OPS_E_ALREADY_EXISTS;
    case 145: // ERROR_DIR_NOT_EMPTY
        return PION_FS_OPS_E_NOT_EMPTY;
    case 8:  // ERROR_NOT_ENOUGH_MEMORY
    case 14: // ERROR_OUTOFMEMORY
        return PION_FS_OPS_E_NOMEM;
    case 1:  // ERROR_INVALID_FUNCTION
    case 50: // ERROR_NOT_SUPPORTED
        return PION_FS_OPS_E_UNSUPPORTED;
    default:
        if (e == 0 || e > 100000) {
            return PION_FS_OPS_E_OS_BASE - 1;
        }
        return PION_FS_OPS_E_OS_BASE - (int32_t)e;
    }
}

// Whether a Win32 GetLastError() code is a cross-device error (ERROR_NOT_SAME_DEVICE).
static int32_t is_cross_device_win(uint32_t e) { return e == 17u ? 1 : 0; }

// Whether a CreateHardLinkW error warrants falling back to streaming copy + no-replace publish:
// cross-device, unsupported filesystem, or too many links.
static int32_t link_fallback_win(uint32_t e) {
    switch (e) {
    case 17u:   // ERROR_NOT_SAME_DEVICE
    case 1u:    // ERROR_INVALID_FUNCTION
    case 50u:   // ERROR_NOT_SUPPORTED
    case 1142u: // ERROR_TOO_MANY_LINKS
        return 1;
    default:
        return 0;
    }
}

// Paths as UTF-16 code units (`wchar_t` on Windows).
static int is_sep16(uint16_t c) { return c == '/' || c == '\\'; }
static int is_drive16(const uint16_t *p, size_t n) {
    return n >= 2 && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':';
}
// `\\?\` and `\\.\`: names the system takes without its MAX_PATH limit, or devices.
static int is_device16(const uint16_t *p, size_t n) {
    return n >= 4 && is_sep16(p[0]) && is_sep16(p[1]) && (p[2] == '?' || p[2] == '.') && is_sep16(p[3]);
}

#define VERBATIM_EXTRA 6 // units `verbatim_path` can add

// Writes the long-path form of the absolute path `p[0..n)` to `out` (room for n + VERBATIM_EXTRA
// units) and returns its length: `C:\x` is `\\?\C:\x`, `\\server\share\x` is
// `\\?\UNC\server\share\x`, `/` turns into `\`. Any other path (`\\?\`, `\\.\`, relative) is copied
// as it is. `.` and `..` must be resolved before: the system does not do it behind the prefix.
static size_t verbatim_path(const uint16_t *p, size_t n, uint16_t *out) {
    static const char unc[] = "\\\\?\\UNC";
    size_t at = 0, from = 0;
    if (n >= 3 && is_drive16(p, n) && is_sep16(p[2])) {
        at = 4;
    } else if (n >= 3 && is_sep16(p[0]) && is_sep16(p[1]) && !is_sep16(p[2]) && !is_device16(p, n)) {
        at = 7;
        from = 1; // one of the two leading separators
    } else {
        memcpy(out, p, n * sizeof(*p));
        return n;
    }
    for (size_t i = 0; i < at; i++) {
        out[i] = (uint16_t)unc[i];
    }
    for (size_t i = from; i < n; i++) {
        out[at++] = p[i] == '/' ? (uint16_t)'\\' : p[i];
    }
    return at;
}

// Units of the part of a path that names its volume, the separator behind it included: 3 for
// `C:\x`, 7 for `\\?\C:\x`, all of `\\server\share\`, 1 for `\x`, 0 for a relative path.
static size_t root_units(const uint16_t *p, size_t n) {
    size_t i = 0;
    int parts = 0; // components that belong to the root
    if (is_device16(p, n)) {
        i = 4;
        parts = 1;
        if (n >= 8 && (p[4] | 32) == 'u' && (p[5] | 32) == 'n' && (p[6] | 32) == 'c' && is_sep16(p[7])) {
            i = 8;
            parts = 2;
        }
    } else if (is_drive16(p, n)) {
        return n >= 3 && is_sep16(p[2]) ? 3 : 2;
    } else if (n >= 2 && is_sep16(p[0]) && is_sep16(p[1])) {
        i = 2;
        parts = 2;
    } else {
        return n >= 1 && is_sep16(p[0]) ? 1 : 0;
    }
    while (i < n && parts > 0) {
        parts -= is_sep16(p[i++]);
    }
    return i;
}

// Length of `p[0..n)` without its trailing separators, the root's own kept.
static size_t trimmed_units(const uint16_t *p, size_t n) {
    size_t root = root_units(p, n);
    while (n > root && n > 1 && is_sep16(p[n - 1])) {
        n--;
    }
    return n;
}
#endif

#ifdef PION_FS_OPS_TESTING
// Entries this thread's listings described from bulk directory attributes (test builds only).
static _Thread_local int64_t t_bulk_records = 0;
// What this thread flushed, and the errno its next flush of that kind fails with (0: none).
static _Thread_local int64_t t_dir_syncs = 0;
static _Thread_local int64_t t_full_syncs = 0;
static _Thread_local int32_t t_dir_sync_error = 0;
static _Thread_local int32_t t_full_sync_error = 0;
// The errno this thread's next exchange of two names fails with (0: none).
static _Thread_local int32_t t_exchange_error = 0;
// The errno / Win32 error this thread's next hard-link attempt in link_or_copy fails with (0: none).
static _Thread_local int32_t t_link_error = 0;
// One-shot hook invoked right before atomic no-replace publish in link_or_copy's copy fallback.
static _Thread_local void (*t_link_before_publish)(void) = NULL;
// One-shot hook invoked right after linkat commits in publish_noreplace_at and before unlinkat.
static _Thread_local void (*t_link_after_commit)(void) = NULL;
// One-shot flag to skip renameat2/renameatx_np in publish_noreplace_at (exercises linkat+unlinkat).
static _Thread_local int32_t t_link_force_fallback_publish = 0;
// One-shot errno / Win32 error injected mid-copy in link_or_copy.
static _Thread_local int32_t t_link_copy_error = 0;
// One-shot flag to skip /proc/self/fd in link_or_copy (exercises staged hard-link verification).
static _Thread_local int32_t t_link_force_stage = 0;
// One-shot errno injected on the initial fstat of the copy temporary in link_or_copy.
static _Thread_local int32_t t_link_tmp_fstat_error = 0;
#endif

// ---------------------------------------------------------------------------------------------
// Handle table
// ---------------------------------------------------------------------------------------------

#define PION_FS_OPS_MAX_HANDLES  16384u
#define PION_FS_OPS_MAX_GEN      (((uint64_t)1u << 47) - 1u)
#define PION_FS_OPS_ST_CLOSING   ((uint64_t)1u << 16)
#define PION_FS_OPS_ST_INFLIGHT  ((uint64_t)0xFFFFu)
#define PION_FS_OPS_ST_GEN_SHIFT 17

#define KIND_RO    1
#define KIND_RW    2
#define KIND_LOCK  3
#define KIND_WATCH 4

typedef struct pion_fs_ops_slot {
    volatile uint64_t state; // generation << 17 | closing << 16 | inflight
    pion_fs_ops_fd_t fd;
    void *watch;             // non-NULL for KIND_WATCH
    int32_t kind;            // KIND_*
    int64_t opened_size;     // size when opened (files)
    uint64_t gen;            // last generation handed out (g_table_lock)
    uint8_t in_use;          // g_table_lock
    uint8_t retired;         // g_table_lock
} pion_fs_ops_slot_t;

static pion_fs_ops_lock_t g_table_lock = PION_FS_OPS_LOCK_INIT;
static pion_fs_ops_cond_t g_table_cond = PION_FS_OPS_COND_INIT;
static pion_fs_ops_slot_t g_slots[PION_FS_OPS_MAX_HANDLES];
// Lowest slot index that may be free (a hint only; publish scans from it under g_table_lock).
static uint32_t g_free_hint = 0;

static int64_t encode_handle(uint32_t slot, uint64_t gen) { return (int64_t)((gen << 16) | (uint64_t)(slot + 1u)); }

static int decode_handle(int64_t h, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot == 0 || raw_slot > PION_FS_OPS_MAX_HANDLES || gen == 0 || gen > PION_FS_OPS_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

// Pins a live handle of one of the kinds in `kinds` (bit mask of 1 << KIND_*), one CAS.
static pion_fs_ops_slot_t *acquire(int64_t h, int kinds) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return NULL;
    }
    pion_fs_ops_slot_t *s = &g_slots[idx];
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if ((st >> PION_FS_OPS_ST_GEN_SHIFT) != gen || (st & PION_FS_OPS_ST_CLOSING) != 0 ||
            (st & PION_FS_OPS_ST_INFLIGHT) == PION_FS_OPS_ST_INFLIGHT) {
            return NULL;
        }
        if (a_cas64(&s->state, &st, st + 1u)) {
            break;
        }
    }
    // `kind` is written before the generation is published (release) and never changes while
    // the slot holds this generation, so it is stable once pinned.
    if ((kinds & (1 << s->kind)) == 0) {
        uint64_t prev = a_fetch_sub64(&s->state, 1u);
        if ((prev & PION_FS_OPS_ST_CLOSING) != 0 && (prev & PION_FS_OPS_ST_INFLIGHT) == 1u) {
            pion_fs_ops_lock(&g_table_lock);
            pion_fs_ops_cond_broadcast(&g_table_cond);
            pion_fs_ops_unlock(&g_table_lock);
        }
        return NULL;
    }
    return s;
}

static void release(pion_fs_ops_slot_t *s) {
    uint64_t prev = a_fetch_sub64(&s->state, 1u);
    if ((prev & PION_FS_OPS_ST_CLOSING) != 0 && (prev & PION_FS_OPS_ST_INFLIGHT) == 1u) {
        // The closer re-reads `inflight` under g_table_lock before waiting, so broadcasting
        // under the same lock after the decrement cannot lose the wakeup.
        pion_fs_ops_lock(&g_table_lock);
        pion_fs_ops_cond_broadcast(&g_table_cond);
        pion_fs_ops_unlock(&g_table_lock);
    }
}

int64_t pion_fs_ops_file_size_at_open(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, (1 << KIND_RO) | (1 << KIND_RW));
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int64_t v = s->opened_size;
    release(s);
    return v;
}

// Publishes `fd` as a new handle of `kind`, or returns PION_FS_OPS_E_TABLE_FULL (caller closes fd).
static int64_t publish(pion_fs_ops_fd_t fd, int32_t kind, int64_t opened_size) {
    int64_t handle = PION_FS_OPS_E_TABLE_FULL;
    pion_fs_ops_lock(&g_table_lock);
    for (uint32_t n = 0; n < PION_FS_OPS_MAX_HANDLES; n++) {
        uint32_t i = (g_free_hint + n) % PION_FS_OPS_MAX_HANDLES;
        pion_fs_ops_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->fd = fd;
        s->watch = NULL;
        s->kind = kind;
        s->opened_size = opened_size;
        s->in_use = 1;
        a_store64(&s->state, gen << PION_FS_OPS_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        g_free_hint = (i + 1u) % PION_FS_OPS_MAX_HANDLES;
        break;
    }
    pion_fs_ops_unlock(&g_table_lock);
    return handle;
}

// PION_FS_OPS_NO_WATCH builds the fallback of platforms without a watcher anywhere (tests).
#if !defined(PION_FS_OPS_NO_WATCH) && \
    (defined(__linux__) || (defined(__APPLE__) && TARGET_OS_OSX) || defined(_WIN32))
#define PION_FS_OPS_HAS_WATCH 1
#else
#define PION_FS_OPS_HAS_WATCH 0
#endif

#if PION_FS_OPS_HAS_WATCH
static int64_t publish_watch(void *watch) {
    int64_t handle = PION_FS_OPS_E_TABLE_FULL;
    pion_fs_ops_lock(&g_table_lock);
    for (uint32_t n = 0; n < PION_FS_OPS_MAX_HANDLES; n++) {
        uint32_t i = (g_free_hint + n) % PION_FS_OPS_MAX_HANDLES;
        pion_fs_ops_slot_t *s = &g_slots[i];
        if (s->in_use || s->retired) {
            continue;
        }
        uint64_t gen = s->gen + 1u;
        s->gen = gen;
        s->fd = PION_FS_OPS_BAD_FD;
        s->watch = watch;
        s->kind = KIND_WATCH;
        s->opened_size = 0;
        s->in_use = 1;
        a_store64(&s->state, gen << PION_FS_OPS_ST_GEN_SHIFT);
        handle = encode_handle(i, gen);
        g_free_hint = (i + 1u) % PION_FS_OPS_MAX_HANDLES;
        break;
    }
    pion_fs_ops_unlock(&g_table_lock);
    return handle;
}
#endif

// Marks the slot closing, drains in-flight operations and detaches its descriptor.
static int32_t retire_handle(int64_t h, int kinds, pion_fs_ops_fd_t *out_fd) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(h, &idx, &gen)) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    pion_fs_ops_slot_t *s = &g_slots[idx];
    pion_fs_ops_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || (st >> PION_FS_OPS_ST_GEN_SHIFT) != gen || (st & PION_FS_OPS_ST_CLOSING) != 0 ||
            (kinds & (1 << s->kind)) == 0) {
            pion_fs_ops_unlock(&g_table_lock);
            return PION_FS_OPS_E_BAD_HANDLE;
        }
        if (a_cas64(&s->state, &st, st | PION_FS_OPS_ST_CLOSING)) {
            break;
        }
    }
    while ((a_load64(&s->state) & PION_FS_OPS_ST_INFLIGHT) != 0) {
        pion_fs_ops_cond_wait(&g_table_cond, &g_table_lock);
    }
    *out_fd = s->fd;
    s->fd = PION_FS_OPS_BAD_FD;
    s->in_use = 0;
    if (gen >= PION_FS_OPS_MAX_GEN) {
        s->retired = 1;
    } else if (idx < g_free_hint) {
        g_free_hint = idx;
    }
    pion_fs_ops_unlock(&g_table_lock);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------------------------

static void set64(int64_t *p, int64_t v) {
    if (p != NULL) {
        *p = v;
    }
}
static void set32(int32_t *p, int32_t v) {
    if (p != NULL) {
        *p = v;
    }
}

// A path argument: non-NULL, 1..=65535 bytes, NUL exactly at p[len].
static int path_ok(const char *p, int64_t len) {
    return p != NULL && len > 0 && len <= 65535 && memchr(p, 0, (size_t)len) == NULL && p[len] == 0;
}
// A relative path argument may be empty (read_dir_under lists the root).
static int rel_ok(const char *p, int64_t len) {
    return p != NULL && len >= 0 && len <= 65535 && (len == 0 || memchr(p, 0, (size_t)len) == NULL) && p[len] == 0;
}

static void *dup_bytes(const void *data, size_t len, int64_t *out_len) {
    char *out = (char *)malloc(len + 1u);
    if (out == NULL) {
        set64(out_len, 0);
        return NULL;
    }
    if (len > 0) {
        memcpy(out, data, len);
    }
    out[len] = 0;
    set64(out_len, (int64_t)len);
    return out;
}

static int is_sep(char c) { return c == '/' || c == '\\'; }

// Splits `rel` into components. Refused (-1): an absolute path, an empty component (`a//b`), a
// `.` or `..` component, a component over 255 bytes, more than PION_FS_OPS_MAX_DEPTH of them, and
// a trailing separator unless `dir_ok` (directory operations accept exactly one). Fills
// offsets/lengths; returns the count.
#define PION_FS_OPS_MAX_DEPTH 128
#define WALK_MK 1  // create missing intermediate directories (0755)
#define WALK_DIR 2 // the leaf is a directory: one trailing separator is accepted
#define WALK_SYNC 4 // with WALK_MK: fsync the parent of every directory made (nothing to do on Windows)
static int split_rel(const char *rel, int64_t len, int64_t *offs, int64_t *lens, int dir_ok) {
    if (len <= 0 || is_sep(rel[0])) {
        return -1;
    }
    int n = 0;
    int64_t i = 0;
    while (i < len) {
        int64_t s = i;
        while (i < len && !is_sep(rel[i])) {
            i++;
        }
        int64_t l = i - s;
        if (l == 0 || l > 255 || (l == 1 && rel[s] == '.') || (l == 2 && rel[s] == '.' && rel[s + 1] == '.')) {
            return -1;
        }
#if defined(_WIN32)
        if (memchr(rel + s, ':', (size_t)l) != NULL) {
            return -1;
        }
#endif
        if (n >= PION_FS_OPS_MAX_DEPTH) {
            return -1;
        }
        offs[n] = s;
        lens[n] = l;
        n++;
        if (i < len) {
            i++; // the separator
            if (i == len && !dir_ok) {
                return -1;
            }
        }
    }
    return n;
}

typedef struct dirent_rec {
    size_t name_off;  // into dir_list_t.arena
    const char *name; // arena + name_off, set once the arena stops growing
    int32_t name_len;
    int32_t kind;
    uint32_t mode;
} dirent_rec_t;

// Entries plus one arena holding every name back to back (one allocation per growth, never
// one per entry).
typedef struct dir_list {
    dirent_rec_t *items;
    size_t count;
    size_t cap;
    char *arena;
    size_t arena_len;
    size_t arena_cap;
    int extended; // each name in the arena is followed by its StatEx record
} dir_list_t;

static int dir_list_push(dir_list_t *l, const char *name, size_t name_len, int32_t kind, uint32_t mode,
                         const uint8_t *record) {
    size_t extra = record ? PION_FS_OPS_STAT_EX_SIZE : 0;
    if (name_len > INT32_MAX - 128 || l->arena_len > SIZE_MAX - name_len - extra) {
        return 0;
    }
    if (l->count == l->cap) {
        if (l->cap > (SIZE_MAX / sizeof(dirent_rec_t)) / 2 || l->count >= UINT32_MAX) {
            return 0;
        }
        size_t cap = l->cap == 0 ? 64 : l->cap * 2;
        dirent_rec_t *n = (dirent_rec_t *)realloc(l->items, cap * sizeof(*n));
        if (n == NULL) {
            return 0;
        }
        l->items = n;
        l->cap = cap;
    }
    if (l->arena_len + name_len + extra > l->arena_cap) {
        size_t cap = l->arena_cap == 0 ? 4096 : l->arena_cap;
        while (cap < l->arena_len + name_len + extra) {
            if (cap > SIZE_MAX / 2) {
                return 0; // never wraps around into an endless loop
            }
            cap *= 2;
        }
        char *n = (char *)realloc(l->arena, cap);
        if (n == NULL) {
            return 0;
        }
        l->arena = n;
        l->arena_cap = cap;
    }
    memcpy(l->arena + l->arena_len, name, name_len);
    l->items[l->count].name_off = l->arena_len;
    l->items[l->count].name_len = (int32_t)name_len;
    l->items[l->count].kind = kind;
    l->items[l->count].mode = mode;
    l->arena_len += name_len;
    if (record) {
        l->extended = 1;
        memcpy(l->arena + l->arena_len, record, extra);
        l->arena_len += extra;
    }
    l->count++;
    return 1;
}

static void dir_list_free(dir_list_t *l) {
    free(l->items);
    free(l->arena);
    memset(l, 0, sizeof(*l));
}

// Name-byte ordering without qsort: glibc's qsort (indirect calls, merge buffer) cost more than
// the readdir loop itself on 1,000 entries. Entries are sorted as compact 16-byte keys whose
// first word is the name's first 8 bytes big-endian (one integer compare decides most pairs),
// with an inlined introsort (median-of-3 quicksort, insertion sort below 16, heapsort past the
// depth limit).
typedef struct sort_key {
    uint64_t prefix;
    uint32_t idx;
} sort_key_t;

static int key_less(const sort_key_t *a, const sort_key_t *b, const dirent_rec_t *items) {
    if (a->prefix != b->prefix) {
        return a->prefix < b->prefix;
    }
    const dirent_rec_t *x = &items[a->idx];
    const dirent_rec_t *y = &items[b->idx];
    if (x->name_len <= 8 || y->name_len <= 8) {
        return x->name_len < y->name_len; // equal 8-byte prefixes, one name ends there
    }
    int32_t n = (x->name_len < y->name_len ? x->name_len : y->name_len) - 8;
    int c = memcmp(x->name + 8, y->name + 8, (size_t)n);
    if (c != 0) {
        return c < 0;
    }
    return x->name_len < y->name_len;
}

static void key_swap(sort_key_t *a, sort_key_t *b) {
    sort_key_t t = *a;
    *a = *b;
    *b = t;
}

static void key_sift(sort_key_t *k, size_t start, size_t n, const dirent_rec_t *items) {
    size_t root = start;
    for (;;) {
        size_t child = 2 * root + 1;
        if (child >= n) {
            return;
        }
        if (child + 1 < n && key_less(&k[child], &k[child + 1], items)) {
            child++;
        }
        if (!key_less(&k[root], &k[child], items)) {
            return;
        }
        key_swap(&k[root], &k[child]);
        root = child;
    }
}

static void key_introsort(sort_key_t *k, size_t n, int depth, const dirent_rec_t *items) {
    while (n > 16) {
        if (depth-- == 0) {
            for (size_t i = n / 2; i-- > 0;) {
                key_sift(k, i, n, items);
            }
            for (size_t end = n - 1; end > 0; end--) {
                key_swap(&k[0], &k[end]);
                key_sift(k, 0, end, items);
            }
            return;
        }
        size_t mid = n / 2;
        if (key_less(&k[mid], &k[0], items)) {
            key_swap(&k[mid], &k[0]);
        }
        if (key_less(&k[n - 1], &k[0], items)) {
            key_swap(&k[n - 1], &k[0]);
        }
        if (key_less(&k[n - 1], &k[mid], items)) {
            key_swap(&k[n - 1], &k[mid]);
        }
        sort_key_t pivot = k[mid];
        size_t i = 0, j = n - 1;
        for (;;) {
            while (key_less(&k[i], &pivot, items)) {
                i++;
            }
            while (key_less(&pivot, &k[j], items)) {
                j--;
            }
            if (i >= j) {
                break;
            }
            key_swap(&k[i], &k[j]);
            i++;
            j--;
        }
        // Recurse into the smaller side, loop on the larger (bounded stack).
        size_t left = j + 1;
        if (left < n - left) {
            key_introsort(k, left, depth, items);
            k += left;
            n -= left;
        } else {
            key_introsort(k + left, n - left, depth, items);
            n = left;
        }
    }
    for (size_t i = 1; i < n; i++) {
        sort_key_t v = k[i];
        size_t j = i;
        while (j > 0 && key_less(&v, &k[j - 1], items)) {
            k[j] = k[j - 1];
            j--;
        }
        k[j] = v;
    }
}

static void put_i32(uint8_t *p, int32_t v) { memcpy(p, &v, 4); }
static void put_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_i64(uint8_t *p, int64_t v) { memcpy(p, &v, 8); }
static void put_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void put_f64(uint8_t *p, double v) { memcpy(p, &v, 8); }

// Serializes (and frees) a listing into one malloc'd frame: per entry a 12- or 92-byte header, the
// name and a NUL (so the Pion side copies each name straight out of native memory).
static void *dir_list_finish(dir_list_t *l, int sorted, int64_t *out_len, int32_t *out_status) {
    sort_key_t *keys = NULL;
    for (size_t i = 0; i < l->count; i++) {
        l->items[i].name = l->arena + l->items[i].name_off;
    }
    if (sorted && l->count > 1) {
        if (l->count > UINT32_MAX || (keys = (sort_key_t *)malloc(l->count * sizeof(sort_key_t))) == NULL) {
            dir_list_free(l);
            set32(out_status, PION_FS_OPS_E_NOMEM);
            return NULL;
        }
        for (size_t i = 0; i < l->count; i++) {
            const unsigned char *nm = (const unsigned char *)l->items[i].name;
            int32_t nl = l->items[i].name_len;
            uint64_t pfx = 0;
            for (int b = 0; b < 8; b++) {
                pfx = (pfx << 8) | (b < nl ? nm[b] : 0u);
            }
            keys[i].prefix = pfx;
            keys[i].idx = (uint32_t)i;
        }
        int depth = 0;
        for (size_t n = l->count; n > 1; n >>= 1) {
            depth += 2;
        }
        key_introsort(keys, l->count, depth, l->items);
    }
    size_t overhead = l->extended ? 5 : PION_FS_OPS_DIRENT_HEADER + 1;
    if (l->count > (SIZE_MAX - l->arena_len) / overhead) {
        free(keys);
        dir_list_free(l);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    size_t bytes = l->count * overhead + l->arena_len;
    uint8_t *out = (uint8_t *)malloc(bytes == 0 ? 1 : bytes);
    if (out == NULL) {
        free(keys);
        dir_list_free(l);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    size_t at = 0;
    for (size_t i = 0; i < l->count; i++) {
        dirent_rec_t *e = &l->items[keys != NULL ? keys[i].idx : i];
        put_i32(out + at, e->name_len);
        if (l->extended) {
            memcpy(out + at + 4, e->name + e->name_len, PION_FS_OPS_STAT_EX_SIZE);
            at += PION_FS_OPS_DIRENT_STAT_HEADER;
        } else {
            put_i32(out + at + 4, e->kind);
            put_u32(out + at + 8, e->mode);
            at += PION_FS_OPS_DIRENT_HEADER;
        }
        memcpy(out + at, e->name, (size_t)e->name_len);
        at += (size_t)e->name_len;
        out[at++] = 0;
    }
    free(keys);
    set64(out_len, (int64_t)at);
    set32(out_status, 0);
    dir_list_free(l);
    return out;
}

// Signed fractional Unix milliseconds (sec * 1e3 + nsec / 1e6, as Node/libuv report them).
static double ts_ms(int64_t sec, int64_t nsec) { return (double)sec * 1e3 + (double)nsec / 1e6; }

// Splits milliseconds into floor seconds + nanoseconds in [0, 1e9).
static int ms_split(double ms, int64_t *sec, int64_t *nsec) {
    // (no libm: floor and round by hand; NaN fails both comparisons)
    if (!(ms <= 9.0e15 && ms >= -9.0e15)) {
        return 0;
    }
    double q = ms / 1000.0;
    int64_t s = (int64_t)q;
    if ((double)s > q) {
        s -= 1;
    }
    double frac_ns = (ms - (double)s * 1000.0) * 1000000.0;
    int64_t ns = (int64_t)(frac_ns + 0.5);
    if (ns >= 1000000000) {
        s += 1;
        ns -= 1000000000;
    } else if (ns < 0) {
        s -= 1;
        ns += 1000000000;
    }
    *sec = s;
    *nsec = ns;
    return 1;
}

static uint64_t g_rand_counter = 0;

#if !defined(_WIN32)
// =============================================================================================
// POSIX implementation
// =============================================================================================

static int32_t map_errno(int e) {
    switch (e) {
    case ENOENT:
    case ENOTDIR:
        return PION_FS_OPS_E_NOT_FOUND;
    case EACCES:
    case EPERM:
    case EROFS:
        return PION_FS_OPS_E_PERMISSION;
    case EISDIR:
        return PION_FS_OPS_E_IS_DIR;
    case ELOOP:
        return PION_FS_OPS_E_SYMLINK_LOOP;
    case EEXIST:
        return PION_FS_OPS_E_ALREADY_EXISTS;
    case ENOTEMPTY:
        return PION_FS_OPS_E_NOT_EMPTY;
    case ENOMEM:
        return PION_FS_OPS_E_NOMEM;
    case ENXIO:
        return PION_FS_OPS_E_NOT_REGULAR;
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
    case EAGAIN:
        return PION_FS_OPS_E_BUSY;
    default:
        if (e <= 0 || e > 100000) {
            return PION_FS_OPS_E_OS_BASE - 5; // EIO
        }
        return PION_FS_OPS_E_OS_BASE - (int32_t)e;
    }
}

static int retry_open(const char *p, int flags, mode_t mode) {
    int fd;
    do {
        fd = open(p, flags, mode);
    } while (fd < 0 && errno == EINTR);
    return fd;
}
static int retry_openat(int dfd, const char *p, int flags, mode_t mode) {
    int fd;
    do {
        fd = openat(dfd, p, flags, mode);
    } while (fd < 0 && errno == EINTR);
    return fd;
}
static int retry_fsync(int fd) {
    int rc;
    do {
        rc = fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return rc;
}
// The status of a flush the caller asked for by itself: what the filesystem cannot do is
// PION_FS_OPS_E_UNSUPPORTED, never success.
static int32_t flush_status(int e) {
    return e == EINVAL || e == ENOTSUP || e == EOPNOTSUPP || e == ENOSYS || e == ENOTTY ? PION_FS_OPS_E_UNSUPPORTED
                                                                                      : map_errno(e);
}
// Flushes `fd` through the drive's own cache. Apple's fsync(2) stops at the drive, only
// F_FULLFSYNC goes on; elsewhere fsync(2) does both.
static int32_t full_sync_fd(int fd) {
#ifdef PION_FS_OPS_TESTING
    if (t_full_sync_error != 0) {
        int e = t_full_sync_error;
        t_full_sync_error = 0;
        return flush_status(e);
    }
#endif
#if defined(__APPLE__)
    int rc;
    do {
        rc = fcntl(fd, F_FULLFSYNC);
    } while (rc == -1 && errno == EINTR);
    if (rc == -1) {
        return flush_status(errno);
    }
#else
    if (retry_fsync(fd) != 0) {
        return flush_status(errno);
    }
#endif
#ifdef PION_FS_OPS_TESTING
    t_full_syncs++;
#endif
    return 0;
}
static int retry_ftruncate(int fd, off_t n) {
    int rc;
    do {
        rc = ftruncate(fd, n);
    } while (rc != 0 && errno == EINTR);
    return rc;
}

static int32_t kind_of(mode_t m) {
    if (S_ISREG(m)) {
        return PION_FS_OPS_KIND_FILE;
    }
    if (S_ISDIR(m)) {
        return PION_FS_OPS_KIND_DIR;
    }
    if (S_ISLNK(m)) {
        return PION_FS_OPS_KIND_LINK;
    }
    return PION_FS_OPS_KIND_OTHER;
}

// Status for a non-regular file found where a regular one is required.
static int32_t nonreg_status(mode_t m) {
    if (S_ISDIR(m)) {
        return PION_FS_OPS_E_IS_DIR;
    }
    if (S_ISLNK(m)) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    return PION_FS_OPS_E_NOT_REGULAR;
}

#if defined(__APPLE__)
#define ST_MTIM_NS(st) ((st).st_mtimespec.tv_nsec)
#define ST_CTIM_NS(st) ((st).st_ctimespec.tv_nsec)
#define ST_ATIM_NS(st) ((st).st_atimespec.tv_nsec)
#else
#define ST_MTIM_NS(st) ((st).st_mtim.tv_nsec)
#define ST_CTIM_NS(st) ((st).st_ctim.tv_nsec)
#define ST_ATIM_NS(st) ((st).st_atim.tv_nsec)
#endif

static void fill_stat(const struct stat *st, uint8_t *out, int extended) {
    memset(out, 0, PION_FS_OPS_STAT_SIZE);
    put_i32(out, kind_of(st->st_mode));
    put_u32(out + 4, (uint32_t)(st->st_mode & 07777));
    put_i64(out + 8, (int64_t)st->st_size);
    put_u64(out + 16, (uint64_t)st->st_dev);
    put_u64(out + 24, (uint64_t)st->st_ino);
    if (extended) {
        put_u64(out + 32, st->st_nlink);
        put_i64(out + 40, st->st_blocks);
        put_i64(out + 48, st->st_mtime);
        put_i64(out + 56, st->st_ctime);
        put_i64(out + 64, st->st_atime);
        put_i32(out + 72, ST_MTIM_NS(*st));
        put_i32(out + 76, ST_CTIM_NS(*st));
        put_i32(out + 80, ST_ATIM_NS(*st));
        put_i32(out + 84, (int32_t)st->st_uid);
        return;
    }
    put_f64(out + 32, ts_ms((int64_t)st->st_mtime, (int64_t)ST_MTIM_NS(*st)));
    put_f64(out + 40, ts_ms((int64_t)st->st_ctime, (int64_t)ST_CTIM_NS(*st)));
    put_f64(out + 48, ts_ms((int64_t)st->st_atime, (int64_t)ST_ATIM_NS(*st)));
    put_i32(out + 56, (int32_t)st->st_uid);
    put_u32(out + 60, (uint32_t)st->st_nlink);
}

static ssize_t pread_all(int fd, uint8_t *buf, size_t want, int64_t off) {
    size_t tot = 0;
    while (tot < want) {
        ssize_t n = pread(fd, buf + tot, want - tot, (off_t)(off + (int64_t)tot));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break;
        }
        tot += (size_t)n;
    }
    return (ssize_t)tot;
}

static int pwrite_all(int fd, const uint8_t *data, size_t len, int64_t off) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, data + done, len - done, (off_t)(off + (int64_t)done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int write_all(int fd, const uint8_t *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

// ---- random ---------------------------------------------------------------------------------

int32_t pion_fs_ops_random_bytes(uint8_t *buf, int64_t len) {
    if (len < 0 || (len > 0 && buf == NULL)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    if (len == 0) {
        return 0;
    }
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    arc4random_buf(buf, (size_t)len);
    return 0;
#elif defined(__linux__) && defined(SYS_getrandom)
    size_t got = 0;
    while (got < (size_t)len) {
        long n = syscall(SYS_getrandom, buf + got, (size_t)len - got, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return map_errno(errno);
        }
        got += (size_t)n;
    }
    return 0;
#else
    int fd = retry_open("/dev/urandom", O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) {
        return map_errno(errno);
    }
    ssize_t n = pread_all(fd, buf, (size_t)len, 0);
    int e = errno;
    close(fd);
    if (n != (ssize_t)len) {
        return map_errno(n < 0 ? e : EIO);
    }
    return 0;
#endif
}

// 16 lowercase hex characters of OS randomness (falls back to pid + counter + clock).
static void rand_hex16(char out[17]) {
    uint8_t r[8];
    if (pion_fs_ops_random_bytes(r, 8) != 0) {
        uint64_t v = ((uint64_t)getpid() << 32) ^ a_fetch_add64(&g_rand_counter, 1u) ^ (uint64_t)time(NULL);
        memcpy(r, &v, 8);
    }
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        out[2 * i] = hx[r[i] >> 4];
        out[2 * i + 1] = hx[r[i] & 15];
    }
    out[16] = 0;
}

// ---- metadata ---------------------------------------------------------------------------------

static int32_t stat_impl(const char *path, int64_t path_len, int32_t follow, uint8_t *out, int extended) {
    if (!path_ok(path, path_len) || out == NULL) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    struct stat st;
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) {
        return map_errno(errno);
    }
    fill_stat(&st, out, extended);
    return 0;
}

// The target of the link `path` (relative to directory `dfd`), malloc'd.
static void *read_link_at(int dfd, const char *path, int64_t *out_len, int32_t *out_status) {
    size_t cap = 256;
    for (;;) {
        char *buf = (char *)malloc(cap + 1);
        if (buf == NULL) {
            set32(out_status, PION_FS_OPS_E_NOMEM);
            return NULL;
        }
        ssize_t n = readlinkat(dfd, path, buf, cap);
        if (n < 0) {
            int e = errno;
            free(buf);
            set32(out_status, e == EINVAL ? PION_FS_OPS_E_INVALID_INPUT : map_errno(e));
            return NULL;
        }
        if ((size_t)n < cap) {
            buf[n] = 0;
            set64(out_len, (int64_t)n);
            set32(out_status, 0);
            return buf;
        }
        free(buf);
        if (cap >= (1u << 20)) {
            set32(out_status, PION_FS_OPS_E_TOO_LARGE);
            return NULL;
        }
        cap *= 4;
    }
}

void *pion_fs_ops_readlink(const char *path, int64_t path_len, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (!path_ok(path, path_len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    return read_link_at(AT_FDCWD, path, out_len, out_status);
}

// A growable byte string for path assembly.
typedef struct sbuf {
    char *p;
    size_t len;
    size_t cap;
} sbuf_t;

static int sb_reserve(sbuf_t *b, size_t extra) {
    // Overflow check first: `b->len + extra + 1` below must not wrap.
    if (extra > SIZE_MAX - b->len - 1) {
        return 0;
    }
    if (b->len + extra + 1 <= b->cap) {
        return 1;
    }
    size_t cap = b->cap == 0 ? 256 : b->cap;
    while (cap < b->len + extra + 1) {
        if (cap > SIZE_MAX / 2) {
            return 0;
        }
        cap *= 2;
    }
    char *n = (char *)realloc(b->p, cap);
    if (n == NULL) {
        return 0;
    }
    b->p = n;
    b->cap = cap;
    return 1;
}
static int sb_put(sbuf_t *b, const char *s, size_t n) {
    if (!sb_reserve(b, n)) {
        return 0;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
    return 1;
}

// Appends `src` (n bytes) to the absolute path `out`, resolving `.` / `..` lexically.
static int lexical_push(sbuf_t *out, const char *src, size_t n) {
    size_t i = 0;
    while (i < n) {
        while (i < n && src[i] == '/') {
            i++;
        }
        size_t s = i;
        while (i < n && src[i] != '/') {
            i++;
        }
        size_t l = i - s;
        if (l == 0 || (l == 1 && src[s] == '.')) {
            continue;
        }
        if (l == 2 && src[s] == '.' && src[s + 1] == '.') {
            while (out->len > 1 && out->p[out->len - 1] != '/') {
                out->len--;
            }
            if (out->len > 1) {
                out->len--; // drop the separator too (never the root '/')
            }
            out->p[out->len] = 0;
            continue;
        }
        if (out->len > 1 && !sb_put(out, "/", 1)) {
            return 0;
        }
        if (!sb_put(out, src + s, l)) {
            return 0;
        }
    }
    return 1;
}

void *pion_fs_ops_realpath(const char *path, int64_t path_len, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (!path_ok(path, path_len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    sbuf_t cur = {0};
    sbuf_t next = {0};
    sbuf_t done = {0};
    int32_t status = PION_FS_OPS_E_NOMEM;
    if (!sb_put(&cur, "/", 1)) {
        goto out;
    }
    if (path[0] != '/') {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) == NULL) {
            status = map_errno(errno);
            goto out;
        }
        if (!lexical_push(&cur, cwd, strlen(cwd))) {
            goto out;
        }
    }
    if (!lexical_push(&cur, path, (size_t)path_len)) {
        goto out;
    }
    int links = 0;
    for (;;) {
        // Walk the components of `cur` from the root, lstat'ing each prefix.
        done.len = 0;
        if (!sb_put(&done, "/", 1)) {
            goto out;
        }
        size_t i = 1;
        int restarted = 0;
        while (i < cur.len) {
            size_t s = i;
            while (i < cur.len && cur.p[i] != '/') {
                i++;
            }
            size_t mark = done.len;
            if ((done.len > 1 && !sb_put(&done, "/", 1)) || !sb_put(&done, cur.p + s, i - s)) {
                goto out;
            }
            struct stat st;
            if (lstat(done.p, &st) != 0) {
                status = map_errno(errno);
                goto out;
            }
            if (S_ISLNK(st.st_mode)) {
                if (++links > 256) {
                    status = PION_FS_OPS_E_SYMLINK_LOOP;
                    goto out;
                }
                int64_t tl = 0;
                int32_t ts = 0;
                char *target = (char *)pion_fs_ops_readlink(done.p, (int64_t)done.len, &tl, &ts);
                if (target == NULL) {
                    status = ts;
                    goto out;
                }
                // next = lexical(parent-of-link + target) + rest-of-cur
                next.len = 0;
                if (!sb_put(&next, "/", 1)) {
                    free(target);
                    goto out;
                }
                if (target[0] != '/') {
                    if (!lexical_push(&next, done.p, mark)) {
                        free(target);
                        goto out;
                    }
                }
                int ok = lexical_push(&next, target, (size_t)tl);
                free(target);
                if (!ok || !lexical_push(&next, cur.p + i, cur.len - i)) {
                    goto out;
                }
                sbuf_t t = cur;
                cur = next;
                next = t;
                restarted = 1;
                break;
            }
            if (i < cur.len) {
                i++; // skip '/'
            }
        }
        if (!restarted) {
            break;
        }
    }
    {
        void *res = dup_bytes(done.p, done.len, out_len);
        status = res == NULL ? PION_FS_OPS_E_NOMEM : 0;
        free(cur.p);
        free(next.p);
        free(done.p);
        set32(out_status, status);
        return res;
    }
out:
    free(cur.p);
    free(next.p);
    free(done.p);
    set32(out_status, status);
    return NULL;
}

int32_t pion_fs_ops_symlink(const char *target, int64_t target_len, const char *link, int64_t link_len, int32_t is_dir) {
    (void)is_dir;
    if (!path_ok(target, target_len) || !path_ok(link, link_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    return symlink(target, link) == 0 ? 0 : map_errno(errno);
}

int32_t pion_fs_ops_hard_link(const char *from, int64_t from_len, const char *to, int64_t to_len) {
    if (!path_ok(from, from_len) || !path_ok(to, to_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    return linkat(AT_FDCWD, from, AT_FDCWD, to, 0) == 0 ? 0 : map_errno(errno);
}

int32_t pion_fs_ops_chmod(const char *path, int64_t path_len, int32_t mode) {
    if (!path_ok(path, path_len) || mode < 0 || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    return chmod(path, (mode_t)mode) == 0 ? 0 : map_errno(errno);
}

int32_t pion_fs_ops_utimes(const char *path, int64_t path_len, double atime_ms, double mtime_ms, int32_t nofollow) {
    if (!path_ok(path, path_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int64_t as = 0, an = 0, ms = 0, mn = 0;
    if (!ms_split(atime_ms, &as, &an) || !ms_split(mtime_ms, &ms, &mn)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    struct timespec ts[2];
    ts[0].tv_sec = (time_t)as;
    ts[0].tv_nsec = (long)an;
    ts[1].tv_sec = (time_t)ms;
    ts[1].tv_nsec = (long)mn;
    if (utimensat(AT_FDCWD, path, ts, nofollow ? AT_SYMLINK_NOFOLLOW : 0) != 0) {
        return map_errno(errno);
    }
    return 0;
}

// Unix nanoseconds as a timespec (floor seconds); 0 when they do not fit this system's time_t.
static int ns_split(int64_t ns, struct timespec *ts) {
    int64_t sec = ns / 1000000000LL;
    int64_t rem = ns % 1000000000LL;
    if (rem < 0) {
        sec -= 1;
        rem += 1000000000LL;
    }
    ts->tv_sec = (time_t)sec;
    ts->tv_nsec = (long)rem;
    return (int64_t)ts->tv_sec == sec;
}

int32_t pion_fs_ops_utimes_ns(const char *path, int64_t path_len, int64_t atime_ns, int64_t mtime_ns, int32_t nofollow) {
    struct timespec ts[2];
    if (!path_ok(path, path_len) || !ns_split(atime_ns, &ts[0]) || !ns_split(mtime_ns, &ts[1])) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    return utimensat(AT_FDCWD, path, ts, nofollow ? AT_SYMLINK_NOFOLLOW : 0) == 0 ? 0 : map_errno(errno);
}

int32_t pion_fs_ops_truncate(const char *path, int64_t path_len, int64_t size) {
    if (!path_ok(path, path_len) || size < 0) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int fd = retry_open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) {
        return map_errno(errno);
    }
    struct stat st;
    int32_t rc = 0;
    if (fstat(fd, &st) != 0) {
        rc = map_errno(errno);
    } else if (!S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    } else if (retry_ftruncate(fd, (off_t)size) != 0) {
        rc = map_errno(errno);
    }
    if (close(fd) != 0 && rc == 0) {
        rc = map_errno(errno);
    }
    return rc;
}

#if defined(DT_UNKNOWN)
static int32_t kind_of_dtype(unsigned char t) {
    switch (t) {
    case DT_REG:
        return PION_FS_OPS_KIND_FILE;
    case DT_DIR:
        return PION_FS_OPS_KIND_DIR;
    case DT_LNK:
        return PION_FS_OPS_KIND_LINK;
    case DT_UNKNOWN:
        return -1;
    default:
        return PION_FS_OPS_KIND_OTHER;
    }
}
#endif

static int32_t append_stat(dir_list_t *l, int dfd, const char *name) {
    struct stat st;
    if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? 0 : map_errno(errno);
    }
    uint8_t rec[PION_FS_OPS_STAT_EX_SIZE];
    fill_stat(&st, rec, 1);
    return dir_list_push(l, name, strlen(name), 0, 0, rec) ? 0 : PION_FS_OPS_E_NOMEM;
}

#if defined(__APPLE__)
#if defined(__has_include)
#if __has_include(<sys/vnode.h>)
#include <sys/vnode.h>
#define PION_FS_OPS_HAS_VNODE_H 1
#endif
#elif !(defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE)
#include <sys/vnode.h>
#define PION_FS_OPS_HAS_VNODE_H 1
#endif

#if defined(PION_FS_OPS_HAS_VNODE_H)
// Verify the macOS header matches the iOS fallback constant below.
_Static_assert(VREG == 1, "Darwin VREG ABI constant must be 1");
#define PION_FS_OPS_VREG VREG
#else
// iOS SDKs omit <sys/vnode.h> even though getattrlistbulk and ATTR_CMN_OBJTYPE
// are part of the public SDK; VREG == 1 is the fixed XNU enum vtype ABI value.
#define PION_FS_OPS_VREG 1
#endif

// Darwin packs attributes in bitmap order at four-byte alignment. NAME is the
// first variable reference even when later attributes are missing.
#pragma pack(push, 4)
typedef struct {
    uint32_t length;
    attribute_set_t returned;
    attrreference_t name;
    dev_t dev;
    fsobj_type_t type;
    struct timespec modified, changed, accessed;
    uid_t uid;
    uint32_t mode, flags;
    uint64_t ino;
    uint32_t links;
    off_t allocated, data_length;
} bulk_entry_t;
#pragma pack(pop)

// 1 means discard the partial list and restart with readdir. Negative errors
// from the precise lookup or allocation are final.
static int32_t list_bulk(int dfd, dir_list_t *list) {
    struct stat parent;
    if (fstat(dfd, &parent) != 0) {
        return 1;
    }
    struct attrlist attrs = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE |
                      ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_OWNERID |
                      ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_FILEID,
        .fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE | ATTR_FILE_DATALENGTH,
    };
    _Alignas(8) uint8_t buf[32768];
#ifdef PION_FS_OPS_TESTING
    int64_t hits = 0;
#endif
    for (;;) {
        int count = getattrlistbulk(dfd, &attrs, buf, sizeof(buf), FSOPT_NOFOLLOW);
        if (count == 0) {
#ifdef PION_FS_OPS_TESTING
            t_bulk_records += hits;
#endif
            return 0;
        }
        if (count < 0) {
            return 1;
        }
        size_t at = 0;
        for (int i = 0; i < count; i++) {
            bulk_entry_t e;
            size_t prefix = offsetof(bulk_entry_t, dev);
            if (sizeof(buf) - at < prefix) {
                return 1;
            }
            memcpy(&e, buf + at, prefix);
            if (e.length < prefix || e.length > sizeof(buf) - at ||
                !(e.returned.commonattr & ATTR_CMN_NAME) || e.name.attr_dataoffset < 0) {
                return 1;
            }
            size_t off = offsetof(bulk_entry_t, name) + (size_t)e.name.attr_dataoffset;
            size_t n = e.name.attr_length;
            if (off < prefix || off > e.length || n < 2 || n > e.length - off) {
                return 1;
            }
            const char *name = (const char *)buf + at + off;
            if (name[n - 1] || memchr(name, 0, n - 1) || memchr(name, '/', n - 1)) {
                return 1;
            }
            if (off >= sizeof(e)) {
                memcpy(&e, buf + at, sizeof(e));
            }
            at += e.length;
            if (!strcmp(name, ".") || !strcmp(name, "..")) {
                continue;
            }
            // Directories (including mount points), links and special files
            // always use the descriptor-relative no-follow lookup.
            if (off < sizeof(e) || e.returned.commonattr != attrs.commonattr ||
                e.returned.fileattr != attrs.fileattr || e.type != PION_FS_OPS_VREG ||
                e.dev != parent.st_dev || (e.flags & UF_COMPRESSED)) {
                int32_t rc = append_stat(list, dfd, name);
                if (rc != 0) {
                    return rc;
                }
                continue;
            }
            struct stat st = {0};
            st.st_mode = S_IFREG | (e.mode & 07777);
            st.st_size = e.data_length;
            st.st_dev = e.dev;
            st.st_ino = e.ino;
            st.st_nlink = e.links;
            st.st_blocks = blocks_512((int64_t)e.allocated);
            st.st_uid = e.uid;
            st.st_mtimespec = e.modified;
            st.st_ctimespec = e.changed;
            st.st_atimespec = e.accessed;
            uint8_t rec[PION_FS_OPS_STAT_EX_SIZE];
            fill_stat(&st, rec, 1);
            if (!dir_list_push(list, name, n - 1, 0, 0, rec)) {
                return PION_FS_OPS_E_NOMEM;
            }
#ifdef PION_FS_OPS_TESTING
            hits++;
#endif
        }
    }
}
#endif

// Lists `dfd` (consumed: closed on return). `with_mode` lstat's every entry for its mode.
static void *list_dirfd(int dfd, int sorted, int with_mode, int extended, int64_t *out_len, int32_t *out_status) {
#if defined(__APPLE__)
    if (extended) {
        dir_list_t bulk = {0};
        int32_t rc = list_bulk(dfd, &bulk);
        if (rc == 0) {
            close(dfd);
            return dir_list_finish(&bulk, sorted, out_len, out_status);
        }
        dir_list_free(&bulk);
        if (rc < 0) {
            close(dfd);
            set32(out_status, rc);
            return NULL;
        }
        // A partial bulk scan advanced the directory offset. Restart on the same object.
        int fresh = retry_openat(dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
        int e = errno;
        close(dfd);
        if (fresh < 0) {
            set32(out_status, map_errno(e));
            return NULL;
        }
        dfd = fresh;
    }
#endif
    DIR *d = fdopendir(dfd); // takes the descriptor; entries are lstat'ed through dirfd(d)
    if (d == NULL) {
        int e = errno;
        close(dfd);
        set32(out_status, map_errno(e));
        return NULL;
    }
    dir_list_t l = {0};
    int32_t status = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (ent == NULL) {
            if (errno != 0) {
                status = map_errno(errno);
            }
            break;
        }
        const char *nm = ent->d_name;
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) {
            continue;
        }
        if (extended) {
            status = append_stat(&l, dirfd(d), nm);
            if (status != 0) {
                break;
            }
            continue;
        }
        int32_t kind = -1;
        uint32_t mode = 0;
#if defined(DT_UNKNOWN)
        if (!with_mode) {
            kind = kind_of_dtype(ent->d_type);
        }
#endif
        if (kind < 0) {
            struct stat st;
            if (fstatat(dirfd(d), nm, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                if (with_mode) {
                    continue; // gone between readdir and fstatat
                }
                kind = PION_FS_OPS_KIND_OTHER;
            } else {
                kind = kind_of(st.st_mode);
                mode = with_mode ? (uint32_t)(st.st_mode & 07777) : 0;
            }
        }
        if (!dir_list_push(&l, nm, strlen(nm), kind, mode, NULL)) {
            status = PION_FS_OPS_E_NOMEM;
            break;
        }
    }
    closedir(d);
    if (status != 0) {
        dir_list_free(&l);
        set32(out_status, status);
        return NULL;
    }
    return dir_list_finish(&l, sorted, out_len, out_status);
}

static void *read_dir_impl(const char *path, int64_t path_len, int32_t sorted, int64_t *out_len, int32_t *out_status, int extended) {
    set64(out_len, 0);
    if (!path_ok(path, path_len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    int dfd = retry_open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dfd < 0) {
        set32(out_status, errno == ENOTDIR ? PION_FS_OPS_E_NOT_DIR : map_errno(errno));
        return NULL;
    }
    return list_dirfd(dfd, sorted, 0, extended, out_len, out_status);
}

static int32_t mkdir_one(const char *p, mode_t mode, int exist_ok) {
    if (mkdir(p, mode) == 0) {
        return 0;
    }
    int e = errno;
    if (e == EEXIST && exist_ok) {
        struct stat st;
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            return 0;
        }
        return PION_FS_OPS_E_NOT_DIR;
    }
    return map_errno(e);
}

int32_t pion_fs_ops_mkdir(const char *path, int64_t path_len, int32_t mode, int32_t flags) {
    if (!path_ok(path, path_len) || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int recursive = (flags & 1) != 0;
    mode_t m = (mode_t)(mode > 0 ? mode : (recursive ? 0755 : 0700));
    if (!recursive) {
        return mkdir_one(path, m, 0);
    }
    struct stat st;
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode) ? 0 : PION_FS_OPS_E_NOT_DIR;
    }
    char *buf = (char *)malloc((size_t)path_len + 1);
    if (buf == NULL) {
        return PION_FS_OPS_E_NOMEM;
    }
    memcpy(buf, path, (size_t)path_len + 1);
    int32_t rc = 0;
    for (int64_t i = 1; i <= path_len; i++) {
        if (i == path_len || buf[i] == '/') {
            if (buf[i - 1] == '/') {
                continue;
            }
            char saved = buf[i];
            buf[i] = 0;
            rc = mkdir_one(buf, m, 1);
            buf[i] = saved;
            if (rc != 0) {
                break;
            }
        }
    }
    free(buf);
    return rc;
}

// Removes everything inside directory `dfd` (consumed), never following a link.
static int32_t clear_dirfd(int dfd, int depth) {
    if (depth > 256) {
        close(dfd);
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    DIR *d = fdopendir(dfd);
    if (d == NULL) {
        int e = errno;
        close(dfd);
        return map_errno(e);
    }
    int32_t rc = 0;
    for (;;) {
        errno = 0;
        struct dirent *ent = readdir(d);
        if (ent == NULL) {
            if (errno != 0) {
                rc = map_errno(errno);
            }
            break;
        }
        const char *nm = ent->d_name;
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) {
            continue;
        }
        if (unlinkat(dirfd(d), nm, 0) == 0) {
            continue;
        }
        int e = errno;
        if (e == ENOENT) {
            continue;
        }
        if (e != EISDIR && e != EPERM) {
            rc = map_errno(e);
            break;
        }
        int sub = openat(dirfd(d), nm, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (sub < 0) {
            if (errno == ENOENT) {
                continue; // removed meanwhile
            }
            rc = map_errno(errno);
            break;
        }
        rc = clear_dirfd(sub, depth + 1);
        if (rc != 0) {
            break;
        }
        if (unlinkat(dirfd(d), nm, AT_REMOVEDIR) != 0 && errno != ENOENT) {
            rc = map_errno(errno);
            break;
        }
    }
    closedir(d);
    return rc;
}

int32_t pion_fs_ops_remove(const char *path, int64_t path_len, int32_t recursive) {
    if (!path_ok(path, path_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? 0 : map_errno(errno);
    }
    if (!S_ISDIR(st.st_mode)) {
        return (unlink(path) == 0 || errno == ENOENT) ? 0 : map_errno(errno);
    }
    if (recursive) {
        int dfd = retry_open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
        if (dfd < 0) {
            return map_errno(errno);
        }
        int32_t rc = clear_dirfd(dfd, 0);
        if (rc != 0) {
            return rc;
        }
    }
    return (rmdir(path) == 0 || errno == ENOENT) ? 0 : map_errno(errno);
}

int32_t pion_fs_ops_same_volume(const char *a, int64_t a_len, const char *b, int64_t b_len) {
    if (!path_ok(a, a_len) || !path_ok(b, b_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    struct stat left, right;
    if (stat(a, &left) != 0 || stat(b, &right) != 0) {
        return map_errno(errno);
    }
    return left.st_dev == right.st_dev;
}

// fsync of `path`'s parent directory after a rename; permission / unsupported errors from
// write-only or virtual mounts are ignored (the rename already happened), real storage errors
// (EIO, ENOSPC, EDQUOT, ...) are returned.
static int dir_sync_ignorable(int e) {
    return e == EINVAL || e == EROFS || e == EBADF || e == ENOTSUP || e == EOPNOTSUPP || e == ENOSYS ||
           e == EPERM || e == EACCES;
}
// fsync of an open directory: 0 or the errno.
static int dir_fsync(int dfd) {
#ifdef PION_FS_OPS_TESTING
    t_dir_syncs++;
    if (t_dir_sync_error != 0) {
        int e = t_dir_sync_error;
        t_dir_sync_error = 0;
        return e;
    }
#endif
    return retry_fsync(dfd) == 0 ? 0 : errno;
}
// The same after a change that already happened.
static int32_t sync_changed_dir(int dfd) {
    int e = dir_fsync(dfd);
    return e == 0 || dir_sync_ignorable(e) ? 0 : map_errno(e);
}
static int32_t sync_parent_dir(const char *path, size_t len) {
    while (len > 1 && path[len - 1] == '/') {
        len--; // the parent of `a/b/` is `a`
    }
    size_t cut = len;
    while (cut > 0 && path[cut - 1] != '/') {
        cut--;
    }
    char small[512];
    char *dir = small;
    if (cut == 0) {
        strcpy(small, ".");
    } else {
        size_t dl = cut == 1 ? 1 : cut - 1; // keep "/" for a root parent
        if (dl + 1 > sizeof(small)) {
            dir = (char *)malloc(dl + 1);
            if (dir == NULL) {
                return PION_FS_OPS_E_NOMEM;
            }
        }
        memcpy(dir, path, dl);
        dir[dl] = 0;
    }
    int32_t rc = 0;
    int fd = retry_open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (fd < 0) {
        rc = dir_sync_ignorable(errno) ? 0 : map_errno(errno);
    } else {
        rc = sync_changed_dir(fd);
        close(fd);
    }
    if (dir != small) {
        free(dir);
    }
    return rc;
}

int32_t pion_fs_ops_rename(const char *from, int64_t from_len, const char *to, int64_t to_len, int32_t sync_dir) {
    if (!path_ok(from, from_len) || !path_ok(to, to_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    if (rename(from, to) != 0) {
        return map_errno(errno);
    }
    if (sync_dir) {
        int32_t rc = sync_parent_dir(to, (size_t)to_len);
        if (rc != 0) {
            return rc;
        }
        return sync_parent_dir(from, (size_t)from_len);
    }
    return 0;
}

// ---- whole-file I/O -----------------------------------------------------------------------------

void *pion_fs_ops_read_file(const char *path, int64_t path_len, int64_t max_bytes, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (!path_ok(path, path_len) || max_bytes < 0 || (uint64_t)max_bytes > (uint64_t)SIZE_MAX / 2) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    int fd = retry_open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) {
        set32(out_status, map_errno(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        set32(out_status, map_errno(e));
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        set32(out_status, nonreg_status(st.st_mode));
        return NULL;
    }
    if ((int64_t)st.st_size > max_bytes) {
        close(fd);
        set32(out_status, PION_FS_OPS_E_TOO_LARGE);
        return NULL;
    }
    // Size from fstat, plus one byte to notice growth past it (never more than max + 1).
    size_t cap = (size_t)st.st_size + 1u;
    if (cap > (size_t)max_bytes + 1u) {
        cap = (size_t)max_bytes + 1u;
    }
    if (cap < 64) {
        cap = (size_t)max_bytes + 1u < 64 ? (size_t)max_bytes + 1u : 64;
    }
    uint8_t *buf = (uint8_t *)malloc(cap + 1);
    if (buf == NULL) {
        close(fd);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    size_t off = 0;
    int32_t status = 0;
    for (;;) {
        if (off == cap) {
            if (cap > (size_t)max_bytes) {
                status = PION_FS_OPS_E_TOO_LARGE;
                break;
            }
            size_t ncap = cap * 2;
            if (ncap > (size_t)max_bytes + 1u) {
                ncap = (size_t)max_bytes + 1u;
            }
            uint8_t *nb = (uint8_t *)realloc(buf, ncap + 1);
            if (nb == NULL) {
                status = PION_FS_OPS_E_NOMEM;
                break;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(fd, buf + off, cap - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            status = map_errno(errno);
            break;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
        if (off > (size_t)max_bytes) {
            status = PION_FS_OPS_E_TOO_LARGE;
            break;
        }
    }
    close(fd);
    if (status != 0) {
        free(buf);
        set32(out_status, status);
        return NULL;
    }
    buf[off] = 0;
    set64(out_len, (int64_t)off);
    set32(out_status, 0);
    return buf;
}

// `<dir-of-path>/.pion-fs.<pid>.<hex16>.tmp` (fits NAME_MAX for any basename).
static char *sibling_tmp(const char *path, size_t len, const char *tag) {
    size_t cut = len;
    while (cut > 0 && path[cut - 1] != '/') {
        cut--;
    }
    char hex[17];
    rand_hex16(hex);
    char name[96];
    snprintf(name, sizeof(name), ".pion-fs-%s.%ld.%s", tag, (long)getpid(), hex);
    size_t nl = strlen(name);
    char *out = (char *)malloc(cut + nl + 1);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, path, cut);
    memcpy(out + cut, name, nl + 1);
    return out;
}

int32_t pion_fs_ops_write_file_atomic(const char *path, int64_t path_len, const uint8_t *data, int64_t len, int32_t mode,
                                  int32_t sync_dir) {
    if (!path_ok(path, path_len) || len < 0 || (len > 0 && data == NULL) || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int enforce = mode >= 0;
    mode_t open_mode = enforce ? (mode_t)(mode & 07777) : 0666;
    char *tmp = NULL;
    int fd = -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        tmp = sibling_tmp(path, (size_t)path_len, "tmp");
        if (tmp == NULL) {
            return PION_FS_OPS_E_NOMEM;
        }
        fd = retry_open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, open_mode);
        if (fd >= 0) {
            break;
        }
        int e = errno;
        free(tmp);
        tmp = NULL;
        if (e != EEXIST) {
            return map_errno(e);
        }
    }
    if (fd < 0) {
        return PION_FS_OPS_E_ALREADY_EXISTS;
    }
    int32_t rc = 0;
    // The mode is set explicitly (the umask never narrows it), after the data and before the fsync.
    if (write_all(fd, data, (size_t)len) != 0 || (enforce && fchmod(fd, open_mode) != 0) || retry_fsync(fd) != 0) {
        rc = map_errno(errno);
        close(fd);
        unlink(tmp);
        free(tmp);
        return rc;
    }
    if (close(fd) != 0 || rename(tmp, path) != 0) {
        rc = map_errno(errno);
        unlink(tmp);
        free(tmp);
        return rc;
    }
    free(tmp);
    return sync_dir ? sync_parent_dir(path, (size_t)path_len) : 0;
}

int32_t pion_fs_ops_rotate_in_place(const char *path, int64_t path_len, int64_t cap, int64_t keep) {
    if (!path_ok(path, path_len) || cap < 0 || keep < 0 || path_len > 65535 - 8) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    // One descriptor for reading the tail and truncating: the file truncated is the file copied,
    // whatever is renamed or linked into `path` meanwhile.
    int from = retry_open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC, 0);
    if (from < 0) {
        return errno == ENOENT ? 0 : map_errno(errno);
    }
    struct stat st;
    if (fstat(from, &st) != 0) {
        int e = errno;
        close(from);
        return map_errno(e);
    }
    if (!S_ISREG(st.st_mode)) {
        close(from);
        return nonreg_status(st.st_mode);
    }
    if ((int64_t)st.st_size <= cap) {
        close(from);
        return 0;
    }
    // The copy goes to a fresh random name made exclusively and no-follow (a link planted at
    // a predictable temporary name is never written through), then is renamed to `<path>.1`.
    char *tmp = sibling_tmp(path, (size_t)path_len, "rot");
    char *bak = (char *)malloc((size_t)path_len + 3);
    uint8_t *buf = (uint8_t *)malloc(64 * 1024);
    if (tmp == NULL || bak == NULL || buf == NULL) {
        free(tmp);
        free(bak);
        free(buf);
        close(from);
        return PION_FS_OPS_E_NOMEM;
    }
    memcpy(bak, path, (size_t)path_len);
    memcpy(bak + path_len, ".1", 3);
    int32_t rc = 0;
    int to = retry_open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (to < 0) {
        rc = map_errno(errno);
        close(from);
        free(tmp);
        free(bak);
        free(buf);
        return rc;
    }
    if (fchmod(to, 0600) != 0) {
        rc = map_errno(errno);
        goto fail;
    }
    {
        int64_t size = (int64_t)st.st_size;
        int64_t at = size > keep ? size - keep : 0;
        // Two passes: whatever was appended while the first ran is copied too.
        for (int pass = 0; pass < 2; pass++) {
            while (at < size) {
                size_t want = (size_t)(size - at) < 64 * 1024 ? (size_t)(size - at) : 64 * 1024;
                ssize_t n = pread_all(from, buf, want, at);
                if (n < 0) {
                    rc = map_errno(errno);
                    goto fail;
                }
                if (n == 0) {
                    break;
                }
                if (write_all(to, buf, (size_t)n) != 0) {
                    rc = map_errno(errno);
                    goto fail;
                }
                at += n;
            }
            struct stat st2;
            if (fstat(from, &st2) != 0) {
                rc = map_errno(errno);
                goto fail;
            }
            size = (int64_t)st2.st_size;
        }
    }
    if (close(to) != 0) {
        to = -1;
        rc = map_errno(errno);
        goto fail;
    }
    to = -1;
    if (rename(tmp, bak) != 0) {
        rc = map_errno(errno);
        goto fail;
    }
    if (retry_ftruncate(from, 0) != 0) {
        rc = map_errno(errno);
    }
    close(from);
    free(tmp);
    free(bak);
    free(buf);
    return rc == 0 ? 1 : rc;
fail:
    if (to >= 0) {
        close(to);
    }
    (void)unlink(tmp);
    close(from);
    free(tmp);
    free(bak);
    free(buf);
    return rc;
}

static int32_t copy_fd(int sfd, int dfd) {
    uint8_t *buf = (uint8_t *)malloc(256 * 1024);
    if (buf == NULL) {
        return PION_FS_OPS_E_NOMEM;
    }
    int32_t rc = 0;
    for (;;) {
        ssize_t n = read(sfd, buf, 256 * 1024);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = map_errno(errno);
            break;
        }
        if (n == 0) {
            break;
        }
        if (write_all(dfd, buf, (size_t)n) != 0) {
            rc = map_errno(errno);
            break;
        }
#ifdef PION_FS_OPS_TESTING
        if (t_link_copy_error != 0) {
            int ce = t_link_copy_error;
            t_link_copy_error = 0;
            rc = map_errno(ce);
            break;
        }
#endif
    }
    free(buf);
    return rc;
}

static int clone_unsupported_errno(int e) {
    return e == EXDEV || e == ENOTSUP || e == EOPNOTSUPP || e == EINVAL || e == ENOSYS || e == ENOTTY ||
           e == EPERM;
}

#if defined(__linux__) && !defined(FICLONE)
#define FICLONE _IOW(0x94, 9, int)
#endif

int32_t pion_fs_ops_clone_file(const char *from, int64_t from_len, const char *to, int64_t to_len, int32_t excl,
                           int32_t allow_copy_fallback) {
    if (!path_ok(from, from_len) || !path_ok(to, to_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    struct stat sst;
    if (lstat(from, &sst) != 0) {
        return map_errno(errno);
    }
    if (!S_ISREG(sst.st_mode)) {
        return nonreg_status(sst.st_mode);
    }
    if (!excl) {
        struct stat dst;
        if (lstat(to, &dst) == 0 && S_ISDIR(dst.st_mode)) {
            return PION_FS_OPS_E_IS_DIR;
        }
    }
    mode_t fmode = sst.st_mode & 0777;
#if defined(__APPLE__)
    if (excl) {
        if (clonefile(from, to, CLONE_NOFOLLOW) == 0) {
            (void)utimes(to, NULL);
            return PION_FS_OPS_CLONE_COW;
        }
        int ce = errno;
        if (ce == EEXIST) {
            return PION_FS_OPS_E_ALREADY_EXISTS;
        }
        if (!clone_unsupported_errno(ce)) {
            return map_errno(ce);
        }
    } else {
        for (int attempt = 0; attempt < 8; attempt++) {
            char *tc = sibling_tmp(to, (size_t)to_len, "clone");
            if (tc == NULL) {
                return PION_FS_OPS_E_NOMEM;
            }
            if (clonefile(from, tc, CLONE_NOFOLLOW) == 0) {
                (void)utimes(tc, NULL);
                if (rename(tc, to) != 0) {
                    int e = errno;
                    unlink(tc);
                    free(tc);
                    return map_errno(e);
                }
                free(tc);
                return PION_FS_OPS_CLONE_COW;
            }
            int ce = errno;
            free(tc);
            if (ce == EEXIST) {
                continue;
            }
            if (clone_unsupported_errno(ce)) {
                break;
            }
            return map_errno(ce);
        }
    }
    if (!allow_copy_fallback) {
        return PION_FS_OPS_E_UNSUPPORTED;
    }
#endif
    int sfd = retry_open(from, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (sfd < 0) {
        return map_errno(errno);
    }
    struct stat fst;
    if (fstat(sfd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
        close(sfd);
        return PION_FS_OPS_E_NOT_REGULAR;
    }
    char *tc = NULL;
    int dfd = -1;
    if (excl) {
        dfd = retry_open(to, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, fmode);
        if (dfd < 0) {
            int e = errno;
            close(sfd);
            return map_errno(e);
        }
    } else {
        for (int attempt = 0; attempt < 8 && dfd < 0; attempt++) {
            tc = sibling_tmp(to, (size_t)to_len, "clone");
            if (tc == NULL) {
                close(sfd);
                return PION_FS_OPS_E_NOMEM;
            }
            dfd = retry_open(tc, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, fmode);
            if (dfd < 0) {
                int e = errno;
                free(tc);
                tc = NULL;
                if (e != EEXIST) {
                    close(sfd);
                    return map_errno(e);
                }
            }
        }
        if (dfd < 0) {
            close(sfd);
            return PION_FS_OPS_E_ALREADY_EXISTS;
        }
    }
    const char *made = tc != NULL ? tc : to;
    (void)fchmod(dfd, fmode);
    int32_t kind = PION_FS_OPS_CLONE_COPY;
    int32_t rc = 0;
#if defined(__linux__)
    if (ioctl(dfd, FICLONE, sfd) == 0) {
        kind = PION_FS_OPS_CLONE_COW;
    } else if (!clone_unsupported_errno(errno)) {
        rc = map_errno(errno);
    } else if (!allow_copy_fallback) {
        rc = PION_FS_OPS_E_UNSUPPORTED;
    }
#elif !defined(__APPLE__)
    if (!allow_copy_fallback) {
        rc = PION_FS_OPS_E_UNSUPPORTED;
    }
#endif
    if (rc == 0 && kind == PION_FS_OPS_CLONE_COPY) {
        rc = copy_fd(sfd, dfd);
    }
    if (close(dfd) != 0 && rc == 0) {
        rc = map_errno(errno);
    }
    close(sfd);
    if (rc == 0 && tc != NULL && rename(tc, to) != 0) {
        rc = map_errno(errno);
    }
    if (rc != 0) {
        (void)unlink(made); // never leave a half-written target behind
        free(tc);
        return rc;
    }
    free(tc);
    return kind;
}

static int link_fallback_errno(int e) {
    return e == EXDEV || e == EOPNOTSUPP
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
           || e == ENOTSUP
#endif
           || e == ENOSYS || e == EMLINK;
}

static int32_t verify_tmp_at(int dirfd, const char *tmp_name, const struct stat *want) {
    struct stat ps;
    if (fstatat(dirfd, tmp_name, &ps, AT_SYMLINK_NOFOLLOW) != 0) {
        int e = errno;
        return e == ENOENT ? PION_FS_OPS_E_SYMLINK_LOOP : map_errno(e);
    }
    if (!S_ISREG(ps.st_mode) || ps.st_dev != want->st_dev || ps.st_ino != want->st_ino) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    return 0;
}

// Publishes `tmp_name` to `dst_name` inside `dirfd` without overwriting an existing `dst_name`.
// Sets `*committed = 1` once `dst_name` is published (so the caller never unlinks `dst_name`).
static int32_t publish_noreplace_at(int dirfd, const char *tmp_name, const char *dst_name,
                                    const struct stat *want_tmp, int *committed) {
    int done = 0;
    int32_t rc = 0;
    int skip_rename = 0;
    *committed = 0;
#ifdef PION_FS_OPS_TESTING
    if (t_link_force_fallback_publish != 0) {
        skip_rename = 1;
        t_link_force_fallback_publish = 0;
    }
#endif
    if (!skip_rename) {
#if defined(__APPLE__) && defined(RENAME_EXCL)
        if (renameatx_np(dirfd, tmp_name, dirfd, dst_name, RENAME_EXCL) == 0) {
            done = 1;
            *committed = 1;
        } else if (errno != ENOTSUP && errno != EINVAL) {
            rc = map_errno(errno);
        }
#elif defined(__linux__) && defined(SYS_renameat2)
        if (syscall(SYS_renameat2, dirfd, tmp_name, dirfd, dst_name, 1 /* RENAME_NOREPLACE */) == 0) {
            done = 1;
            *committed = 1;
        } else if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP && errno != EOPNOTSUPP) {
            rc = map_errno(errno);
        }
#endif
    }
    if (!done && rc == 0) {
        if (linkat(dirfd, tmp_name, dirfd, dst_name, 0) != 0) {
            int e = errno;
            rc = (e == EOPNOTSUPP || e == ENOSYS
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
                  || e == ENOTSUP
#endif
                  )
                     ? PION_FS_OPS_E_UNSUPPORTED
                     : map_errno(e);
        } else {
            // Commit point: `dst_name` is now visible; never unlink `dst_name` on cleanup error,
            // and verify `tmp_name` still refers to our inode before unlinking it.
            *committed = 1;
#ifdef PION_FS_OPS_TESTING
            if (t_link_after_commit != NULL) {
                void (*hook)(void) = t_link_after_commit;
                t_link_after_commit = NULL;
                hook();
            }
#endif
            int32_t vrc = verify_tmp_at(dirfd, tmp_name, want_tmp);
            if (vrc == 0) {
                if (unlinkat(dirfd, tmp_name, 0) != 0 && errno != ENOENT) {
                    rc = map_errno(errno);
                }
            } else if (vrc != PION_FS_OPS_E_SYMLINK_LOOP) {
                rc = vrc;
            }
        }
    }
    return rc;
}

// Opens the parent directory of `path` and sets `*leaf_out` to the non-empty basename.
static int open_parent_dir(const char *path, size_t len, const char **leaf_out, int32_t *st) {
    if (len == 0 || path[len - 1] == '/') {
        *st = PION_FS_OPS_E_INVALID_INPUT;
        return -1;
    }
    size_t cut = len;
    while (cut > 0 && path[cut - 1] != '/') {
        cut--;
    }
    const char *leaf = path + cut;
    if (leaf[0] == '\0' || (leaf[0] == '.' && (leaf[1] == '\0' || (leaf[1] == '.' && leaf[2] == '\0')))) {
        *st = PION_FS_OPS_E_INVALID_INPUT;
        return -1;
    }
    *leaf_out = leaf;
    if (cut == 0) {
        int dfd = retry_open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
        if (dfd < 0) {
            *st = map_errno(errno);
        }
        return dfd;
    }
    size_t dir_len = cut == 1 ? 1 : cut - 1;
    char small[512];
    char *own = dir_len < sizeof(small) ? small : (char *)malloc(dir_len + 1);
    if (own == NULL) {
        *st = PION_FS_OPS_E_NOMEM;
        return -1;
    }
    memcpy(own, path, dir_len);
    own[dir_len] = '\0';
    int dfd = retry_open(own, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dfd < 0) {
        *st = map_errno(errno);
    }
    if (own != small) {
        free(own);
    }
    return dfd;
}

int32_t pion_fs_ops_link_or_copy(const char *from, int64_t from_len, const char *to, int64_t to_len) {
    if (!path_ok(from, from_len) || !path_ok(to, to_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    // Open `from` once (no-follow, non-blocking) so both hard-link identity verification and
    // fallback copy operate on the exact same regular-file inode without reopening `from`.
    int sfd = retry_open(from, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (sfd < 0) {
        int e = errno;
        struct stat ls;
        if ((e == ELOOP || e == EMLINK) && lstat(from, &ls) == 0 && S_ISLNK(ls.st_mode)) {
            return PION_FS_OPS_E_SYMLINK_LOOP;
        }
        return map_errno(e);
    }
    struct stat sst;
    if (fstat(sfd, &sst) != 0) {
        int e = errno;
        close(sfd);
        return map_errno(e);
    }
    if (!S_ISREG(sst.st_mode)) {
        close(sfd);
        return nonreg_status(sst.st_mode);
    }
    const char *dst_leaf = NULL;
    int32_t dir_st = 0;
    int dirfd = open_parent_dir(to, (size_t)to_len, &dst_leaf, &dir_st);
    if (dirfd < 0) {
        close(sfd);
        return dir_st;
    }

    int link_err = 0;
    int linked = 0;
#ifdef PION_FS_OPS_TESTING
    if (t_link_error != 0) {
        link_err = t_link_error;
        t_link_error = 0;
    } else
#endif
    {
        int tried_proc = 0;
#if defined(__linux__)
        int skip_proc = 0;
#ifdef PION_FS_OPS_TESTING
        if (t_link_force_stage != 0) {
            skip_proc = 1;
            t_link_force_stage = 0;
        }
#endif
        if (!skip_proc) {
            char proc_fd[64];
            snprintf(proc_fd, sizeof(proc_fd), "/proc/self/fd/%d", sfd);
            if (linkat(AT_FDCWD, proc_fd, dirfd, dst_leaf, AT_SYMLINK_FOLLOW) == 0) {
                linked = 1;
                tried_proc = 1;
            } else if (errno != ENOENT && errno != ENOTDIR && errno != EACCES && errno != EPERM) {
                link_err = errno;
                tried_proc = 1;
            }
        }
#endif
        if (!tried_proc) {
            // Stage through a random sibling name and verify `(st_dev, st_ino)` before publishing
            // to `dst_leaf`, so an unverified object is never exposed at the final destination.
            struct stat pre_dst;
            if (fstatat(dirfd, dst_leaf, &pre_dst, AT_SYMLINK_NOFOLLOW) == 0) {
                close(dirfd);
                close(sfd);
                return PION_FS_OPS_E_ALREADY_EXISTS;
            } else if (errno != ENOENT) {
                int e = errno;
                close(dirfd);
                close(sfd);
                return map_errno(e);
            }
            char stage[96];
            int staged = 0;
            for (int attempt = 0; attempt < 8 && !staged; attempt++) {
                char hex[17];
                rand_hex16(hex);
                snprintf(stage, sizeof(stage), ".pion-fs-link.%ld.%s", (long)getpid(), hex);
                if (linkat(AT_FDCWD, from, dirfd, stage, 0) == 0) {
                    staged = 1;
                } else {
                    link_err = errno;
                    if (link_err != EEXIST) {
                        break;
                    }
                }
            }
            if (staged) {
#ifdef PION_FS_OPS_TESTING
                if (t_link_before_publish != NULL) {
                    void (*hook)(void) = t_link_before_publish;
                    t_link_before_publish = NULL;
                    hook();
                }
#endif
                int32_t vrc = verify_tmp_at(dirfd, stage, &sst);
                if (vrc != 0) {
                    // Ownership unverified: never blindly unlink `stage`.
                    close(dirfd);
                    close(sfd);
                    return vrc;
                }
                int stage_committed = 0;
                int32_t prc = publish_noreplace_at(dirfd, stage, dst_leaf, &sst, &stage_committed);
                if (prc != 0 && !stage_committed && verify_tmp_at(dirfd, stage, &sst) == 0) {
                    (void)unlinkat(dirfd, stage, 0);
                }
                close(dirfd);
                close(sfd);
                return prc == 0 ? PION_FS_OPS_LINK_HARD : prc;
            }
        }
    }
    if (linked) {
        close(dirfd);
        close(sfd);
        return PION_FS_OPS_LINK_HARD;
    }
    if (!link_fallback_errno(link_err)) {
        close(dirfd);
        close(sfd);
        return map_errno(link_err);
    }

    // Fast-path existence check before streaming copy: proceed ONLY on explicit ENOENT.
    struct stat dst_st;
    if (fstatat(dirfd, dst_leaf, &dst_st, AT_SYMLINK_NOFOLLOW) == 0) {
        close(dirfd);
        close(sfd);
        return PION_FS_OPS_E_ALREADY_EXISTS;
    } else if (errno != ENOENT) {
        int e = errno;
        close(dirfd);
        close(sfd);
        return map_errno(e);
    }

    mode_t fmode = sst.st_mode & 0777;
    char tmp_name[96];
    int dfd = -1;
    for (int attempt = 0; attempt < 8 && dfd < 0; attempt++) {
        char hex[17];
        rand_hex16(hex);
        snprintf(tmp_name, sizeof(tmp_name), ".pion-fs-link.%ld.%s", (long)getpid(), hex);
        dfd = retry_openat(dirfd, tmp_name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, fmode);
        if (dfd < 0 && errno != EEXIST) {
            int e = errno;
            close(dirfd);
            close(sfd);
            return map_errno(e);
        }
    }
    if (dfd < 0) {
        close(dirfd);
        close(sfd);
        return PION_FS_OPS_E_ALREADY_EXISTS;
    }
    struct stat tmp_fs;
    int has_tmp_id = 0;
    int32_t rc = 0;
#ifdef PION_FS_OPS_TESTING
    if (t_link_tmp_fstat_error != 0) {
        int fe = t_link_tmp_fstat_error;
        t_link_tmp_fstat_error = 0;
        rc = map_errno(fe);
    } else
#endif
    {
        if (fstat(dfd, &tmp_fs) == 0) {
            has_tmp_id = 1;
        } else {
            rc = map_errno(errno);
        }
    }
    if (rc == 0) {
        rc = copy_fd(sfd, dfd);
    }
    if (rc == 0 && fchmod(dfd, fmode) != 0) {
        rc = map_errno(errno);
    }
    close(sfd);
#ifdef PION_FS_OPS_TESTING
    if (rc == 0 && t_link_before_publish != NULL) {
        void (*hook)(void) = t_link_before_publish;
        t_link_before_publish = NULL;
        hook();
    }
#endif
    // Keep `dfd` open across verification, publish, and error cleanup so the kernel cannot
    // recycle `tmp_fs.st_ino` if `tmp_name` is unlinked and replaced concurrently.
    int committed = 0;
    if (rc == 0) {
        rc = verify_tmp_at(dirfd, tmp_name, &tmp_fs);
        if (rc == 0) {
            rc = publish_noreplace_at(dirfd, tmp_name, dst_leaf, &tmp_fs, &committed);
        }
    }
    if (rc != 0 && !committed && has_tmp_id && verify_tmp_at(dirfd, tmp_name, &tmp_fs) == 0) {
        (void)unlinkat(dirfd, tmp_name, 0);
    }
    if (close(dfd) != 0 && rc == 0) {
        rc = map_errno(errno);
    }
    close(dirfd);
    return rc == 0 ? PION_FS_OPS_LINK_COPY : rc;
}

// ---- root-confined walks ------------------------------------------------------------------------

// Opens a confinement root: a directory, never through a final link. Trailing separators are
// stripped first: `open("dir/", O_NOFOLLOW)` resolves a link named `dir` before O_NOFOLLOW is
// looked at, which would let a linked root through.
static int open_root(const char *root, int64_t root_len, int32_t *st) {
    int64_t n = root_len;
    while (n > 1 && root[n - 1] == '/') {
        n--;
    }
    char small[512];
    char *own = NULL;
    const char *p = root;
    if (n != root_len) {
        own = n < (int64_t)sizeof(small) ? small : (char *)malloc((size_t)n + 1);
        if (own == NULL) {
            *st = PION_FS_OPS_E_NOMEM;
            return -1;
        }
        memcpy(own, root, (size_t)n);
        own[n] = 0;
        p = own;
    }
    int dfd = retry_open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (dfd < 0) {
        int e = errno;
        struct stat ls;
        if (lstat(p, &ls) == 0) {
            *st = S_ISLNK(ls.st_mode) ? PION_FS_OPS_E_SYMLINK_LOOP : (S_ISDIR(ls.st_mode) ? map_errno(e) : PION_FS_OPS_E_NOT_DIR);
        } else {
            *st = map_errno(errno);
        }
    }
    if (own != NULL && own != small) {
        free(own);
    }
    return dfd;
}

// Opens directory `name` of `dfd`, never through a link.
static int open_dir_at(int dfd, const char *name, int32_t *st) {
    int fd = retry_openat(dfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (fd < 0) {
        int32_t rc = map_errno(errno);
        struct stat ls;
        if (fstatat(dfd, name, &ls, AT_SYMLINK_NOFOLLOW) == 0) {
            rc = S_ISLNK(ls.st_mode) ? PION_FS_OPS_E_SYMLINK_LOOP : (S_ISDIR(ls.st_mode) ? rc : PION_FS_OPS_E_NOT_DIR);
        }
        *st = rc;
    }
    return fd;
}

typedef struct walk {
    int dfd;        // the leaf's parent directory
    char leaf[256]; // the leaf name
} walk_t;

// Opens `root` and every directory component of `rel` but the last, no-follow; WALK_MK creates
// missing ones (0755), WALK_DIR accepts one trailing separator (directory leaves). On success the caller owns `w->dfd`.
static int32_t walk_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int flags, walk_t *w) {
    int64_t offs[PION_FS_OPS_MAX_DEPTH];
    int64_t lens[PION_FS_OPS_MAX_DEPTH];
    if (!path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int n = split_rel(rel, rel_len, offs, lens, (flags & WALK_DIR) != 0);
    if (n < 0) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int32_t rst = 0;
    int dfd = open_root(root, root_len, &rst);
    if (dfd < 0) {
        return rst;
    }
    char seg[256];
    for (int i = 0; i + 1 < n; i++) {
        memcpy(seg, rel + offs[i], (size_t)lens[i]);
        seg[lens[i]] = 0;
        if ((flags & WALK_MK) != 0 && mkdirat(dfd, seg, 0755) == 0 && (flags & WALK_SYNC) != 0) {
            int32_t rc = sync_changed_dir(dfd);
            if (rc != 0) {
                close(dfd);
                return rc;
            }
        }
        int32_t rc = 0;
        int next = open_dir_at(dfd, seg, &rc);
        if (next < 0) {
            close(dfd);
            return rc;
        }
        close(dfd);
        dfd = next;
    }
    memcpy(w->leaf, rel + offs[n - 1], (size_t)lens[n - 1]);
    w->leaf[lens[n - 1]] = 0;
    w->dfd = dfd;
    return 0;
}

// Error for a failed open of the leaf: a link is SYMLINK_LOOP whatever errno the OS chose.
static int32_t leaf_open_status(int dfd, const char *leaf, int e) {
    if (e == ELOOP || e == EMLINK) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    struct stat st;
    if ((e == ENOTDIR || e == EISDIR || e == ENXIO) && fstatat(dfd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        return nonreg_status(st.st_mode);
    }
    return map_errno(e);
}

void *pion_fs_ops_read_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t offset,
                         int64_t max_bytes, int32_t flags, int64_t *out_len, int64_t *out_size, int32_t *out_status) {
    set64(out_len, 0);
    set64(out_size, 0);
    if (offset < 0 || max_bytes < 0 || (uint64_t)max_bytes > (uint64_t)SIZE_MAX / 2) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    int fd = retry_openat(w.dfd, w.leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) {
        rc = leaf_open_status(w.dfd, w.leaf, errno);
        close(w.dfd);
        set32(out_status, rc);
        return NULL;
    }
    close(w.dfd);
    struct stat st;
    if (fstat(fd, &st) != 0) {
        rc = map_errno(errno);
    } else if (!S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    } else if ((flags & 1) != 0 && (st.st_mode & 077) == 0) {
        rc = PION_FS_OPS_E_PERMISSION;
    } else if (offset > (int64_t)st.st_size) {
        rc = PION_FS_OPS_E_INVALID_INPUT;
    }
    if (rc != 0) {
        close(fd);
        set32(out_status, rc);
        return NULL;
    }
    set64(out_size, (int64_t)st.st_size);
    int64_t want = (int64_t)st.st_size - offset;
    if (want > max_bytes) {
        want = max_bytes;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)want + 1);
    if (buf == NULL) {
        close(fd);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    ssize_t got = pread_all(fd, buf, (size_t)want, offset);
    int e = errno;
    close(fd);
    if (got < 0) {
        free(buf);
        set32(out_status, map_errno(e));
        return NULL;
    }
    buf[got] = 0;
    set64(out_len, (int64_t)got);
    set32(out_status, 0);
    return buf;
}

static int32_t check_reg_fd(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return map_errno(errno);
    }
    return S_ISREG(st.st_mode) ? 0 : nonreg_status(st.st_mode);
}

int32_t pion_fs_ops_write_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, const uint8_t *data,
                            int64_t len, int64_t offset, int32_t mode, int32_t truncate_end) {
    if (len < 0 || offset < 0 || (len > 0 && data == NULL) || offset > INT64_MAX - len || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    // Only a write at offset 0 may create the file (and its parents): one past the end of a file
    // that is not there fails without leaving an empty file behind.
    int create = offset == 0;
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, create ? WALK_MK : 0, &w);
    if (rc != 0) {
        return rc == PION_FS_OPS_E_NOT_FOUND && !create ? PION_FS_OPS_E_INVALID_INPUT : rc;
    }
    mode_t m = (mode_t)(mode > 0 ? mode : 0600);
    int fd = retry_openat(w.dfd, w.leaf, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | (create ? O_CREAT : 0), m);
    if (fd < 0) {
        int e = errno;
        rc = (e == ENOENT && !create) ? PION_FS_OPS_E_INVALID_INPUT : leaf_open_status(w.dfd, w.leaf, e);
        close(w.dfd);
        return rc;
    }
    close(w.dfd);
    struct stat st;
    if (fstat(fd, &st) != 0) {
        rc = map_errno(errno);
    } else if (!S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    } else if (offset > (int64_t)st.st_size) {
        rc = PION_FS_OPS_E_INVALID_INPUT;
    } else if (pwrite_all(fd, data, (size_t)len, offset) != 0) {
        rc = map_errno(errno);
    } else if (truncate_end && retry_ftruncate(fd, (off_t)(offset + len)) != 0) {
        rc = map_errno(errno);
    }
    if (close(fd) != 0 && rc == 0) {
        rc = map_errno(errno);
    }
    return rc;
}

int32_t pion_fs_ops_create_excl_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode) {
    if (mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK, &w);
    if (rc != 0) {
        return rc;
    }
    int fd = retry_openat(w.dfd, w.leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC,
                          (mode_t)(mode > 0 ? mode : 0600));
    if (fd < 0) {
        rc = leaf_open_status(w.dfd, w.leaf, errno);
        close(w.dfd);
        return rc;
    }
    close(w.dfd);
    return close(fd) == 0 ? 0 : map_errno(errno);
}

int32_t pion_fs_ops_write_at_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                               const uint8_t *data, int64_t len, int64_t offset, int32_t sync) {
    if (len < 0 || offset < 0 || (len > 0 && data == NULL) || offset > INT64_MAX - len) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    int fd = retry_openat(w.dfd, w.leaf, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) {
        rc = leaf_open_status(w.dfd, w.leaf, errno);
        close(w.dfd);
        return rc;
    }
    close(w.dfd);
    rc = check_reg_fd(fd);
    if (rc == 0 && pwrite_all(fd, data, (size_t)len, offset) != 0) {
        rc = map_errno(errno);
    }
    if (rc == 0 && sync && retry_fsync(fd) != 0) {
        rc = map_errno(errno);
    }
    if (close(fd) != 0 && rc == 0) {
        rc = map_errno(errno);
    }
    return rc;
}

static int32_t lstat_at(int dfd, const char *leaf, struct stat *st) {
    return fstatat(dfd, leaf, st, AT_SYMLINK_NOFOLLOW) == 0 ? 0 : map_errno(errno);
}

// After a move: the directory that got the name first, then the one that lost it (once if they are
// the same), so that a crash in between leaves both names rather than none.
static int32_t sync_moved(int from, int to) {
    int32_t rc = sync_changed_dir(to);
    struct stat a, b;
    if (rc == 0 && (fstat(from, &a) != 0 || fstat(to, &b) != 0 || a.st_dev != b.st_dev || a.st_ino != b.st_ino)) {
        rc = sync_changed_dir(from);
    }
    return rc;
}

int32_t pion_fs_ops_publish_noreplace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                        const char *dst, int64_t dst_len, int32_t sync_dir) {
    walk_t s, d;
    int32_t rc = walk_under(root, root_len, src, src_len, 0, &s);
    if (rc != 0) {
        return rc;
    }
    rc = walk_under(root, root_len, dst, dst_len, WALK_MK | (sync_dir ? WALK_SYNC : 0), &d);
    if (rc != 0) {
        close(s.dfd);
        return rc;
    }
    struct stat st;
    rc = lstat_at(s.dfd, s.leaf, &st);
    if (rc == 0 && !S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    }
    if (rc == 0) {
        int done = 0;
#if defined(__APPLE__) && defined(RENAME_EXCL)
        if (renameatx_np(s.dfd, s.leaf, d.dfd, d.leaf, RENAME_EXCL) == 0) {
            done = 1;
        } else if (errno != ENOTSUP && errno != EINVAL) {
            rc = map_errno(errno);
        }
#elif defined(__linux__) && defined(SYS_renameat2)
        if (syscall(SYS_renameat2, s.dfd, s.leaf, d.dfd, d.leaf, 1 /* RENAME_NOREPLACE */) == 0) {
            done = 1;
        } else if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP) {
            rc = map_errno(errno);
        }
#endif
        if (!done && rc == 0) {
            // Filesystems without an atomic no-replace rename: link (fails on EEXIST), unlink.
            if (linkat(s.dfd, s.leaf, d.dfd, d.leaf, 0) != 0) {
                rc = map_errno(errno);
            } else if (unlinkat(s.dfd, s.leaf, 0) != 0) {
                rc = map_errno(errno);
                (void)unlinkat(d.dfd, d.leaf, 0); // undo: the source stays the only name
            }
        }
    }
    if (rc == 0 && sync_dir) {
        rc = sync_moved(s.dfd, d.dfd);
    }
    close(d.dfd);
    close(s.dfd);
    return rc;
}

int32_t pion_fs_ops_publish_dir_noreplace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                               const char *dst, int64_t dst_len) {
    walk_t s, d;
    int32_t rc = walk_under(root, root_len, src, src_len, 0, &s);
    if (rc != 0) {
        return rc;
    }
    struct stat st;
    rc = lstat_at(s.dfd, s.leaf, &st);
    if (rc == 0 && !S_ISDIR(st.st_mode)) {
        rc = S_ISLNK(st.st_mode) ? PION_FS_OPS_E_SYMLINK_LOOP : PION_FS_OPS_E_NOT_DIR;
    }
    if (rc == 0) {
        rc = walk_under(root, root_len, dst, dst_len, WALK_MK, &d);
    }
    if (rc == 0) {
#if (defined(__APPLE__) && defined(RENAME_EXCL)) || (defined(__linux__) && defined(SYS_renameat2))
#if defined(__APPLE__)
        int moved = renameatx_np(s.dfd, s.leaf, d.dfd, d.leaf, RENAME_EXCL);
#else
        long moved = syscall(SYS_renameat2, s.dfd, s.leaf, d.dfd, d.leaf, 1 /* RENAME_NOREPLACE */);
#endif
        if (moved != 0) {
            int e = errno;
            if (e == EEXIST || e == ENOTEMPTY ||
                ((e == ENOTDIR || e == EISDIR) && lstat_at(d.dfd, d.leaf, &st) == 0)) {
                rc = PION_FS_OPS_E_ALREADY_EXISTS;
            } else if (e == ENOSYS || e == ENOTSUP) {
                rc = PION_FS_OPS_E_UNSUPPORTED;
            } else {
                rc = map_errno(e);
            }
        }
#else
        rc = PION_FS_OPS_E_UNSUPPORTED;
#endif
        close(d.dfd);
    }
    close(s.dfd);
    return rc;
}

int32_t pion_fs_ops_publish_replace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                      const char *dst, int64_t dst_len, int32_t sync_dir) {
    walk_t s, d;
    int32_t rc = walk_under(root, root_len, src, src_len, 0, &s);
    if (rc != 0) {
        return rc;
    }
    rc = walk_under(root, root_len, dst, dst_len, WALK_MK | (sync_dir ? WALK_SYNC : 0), &d);
    if (rc != 0) {
        close(s.dfd);
        return rc;
    }
    struct stat st;
    rc = lstat_at(s.dfd, s.leaf, &st);
    if (rc == 0 && !S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    }
    if (rc == 0) {
        struct stat dt;
        if (fstatat(d.dfd, d.leaf, &dt, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(dt.st_mode)) {
            rc = nonreg_status(dt.st_mode);
        }
    }
    if (rc == 0 && renameat(s.dfd, s.leaf, d.dfd, d.leaf) != 0) {
        rc = map_errno(errno);
    }
    if (rc == 0 && sync_dir) {
        rc = sync_moved(s.dfd, d.dfd);
    }
    close(d.dfd);
    close(s.dfd);
    return rc;
}

// Two regular files trade names in one step. Every errno that says the kernel, its filter of system calls or the
// filesystem has no such step is UNSUPPORTED (both are regular files, so EINVAL can only mean that too): the
// caller then goes another way, and would try the same again for ever after any other error.
static int32_t exchange_names(int xfd, const char *x, int yfd, const char *y) {
    int e = ENOSYS;
#ifdef PION_FS_OPS_TESTING
    if (t_exchange_error != 0) {
        e = t_exchange_error;
        t_exchange_error = 0;
    } else
#endif
    {
#if defined(__APPLE__) && defined(RENAME_SWAP)
        e = renameatx_np(xfd, x, yfd, y, RENAME_SWAP) == 0 ? 0 : errno;
#elif defined(__linux__) && defined(SYS_renameat2)
        e = syscall(SYS_renameat2, xfd, x, yfd, y, 2 /* RENAME_EXCHANGE */) == 0 ? 0 : errno;
#else
        (void)xfd, (void)x, (void)yfd, (void)y;
#endif
    }
    if (e == 0) {
        return 0;
    }
    return e == EINVAL || e == ENOSYS || e == ENOTSUP || e == EOPNOTSUPP ? PION_FS_OPS_E_UNSUPPORTED : map_errno(e);
}

int32_t pion_fs_ops_exchange_under(const char *root, int64_t root_len, const char *a, int64_t a_len, const char *b,
                                   int64_t b_len, int32_t sync_dir) {
    walk_t x, y;
    int32_t rc = walk_under(root, root_len, a, a_len, 0, &x);
    if (rc != 0) {
        return rc;
    }
    rc = walk_under(root, root_len, b, b_len, 0, &y);
    if (rc != 0) {
        close(x.dfd);
        return rc;
    }
    struct stat st;
    rc = lstat_at(x.dfd, x.leaf, &st);
    if (rc == 0 && !S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    }
    if (rc == 0) {
        rc = lstat_at(y.dfd, y.leaf, &st);
    }
    if (rc == 0 && !S_ISREG(st.st_mode)) {
        rc = nonreg_status(st.st_mode);
    }
    if (rc == 0) {
        rc = exchange_names(x.dfd, x.leaf, y.dfd, y.leaf);
    }
    if (rc == 0 && sync_dir) {
        rc = sync_moved(x.dfd, y.dfd);
    }
    close(y.dfd);
    close(x.dfd);
    return rc;
}

int32_t pion_fs_ops_write_atomic_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                   const uint8_t *data, int64_t len, int32_t mode, int32_t sync_dir) {
    if (len < 0 || (len > 0 && data == NULL) || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK | (sync_dir ? WALK_SYNC : 0), &w);
    if (rc != 0) {
        return rc;
    }
    struct stat dst;
    if (fstatat(w.dfd, w.leaf, &dst, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISREG(dst.st_mode)) {
        close(w.dfd);
        return nonreg_status(dst.st_mode);
    }
    char hex[17];
    rand_hex16(hex);
    char tmp[64];
    snprintf(tmp, sizeof(tmp), ".pion-fs-atom-%s", hex);
    mode_t eff = (mode_t)(mode > 0 ? (mode & 07777) : 0600);
    int fd = retry_openat(w.dfd, tmp, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        rc = map_errno(errno);
        close(w.dfd);
        return rc;
    }
    // fchmod always: the umask may have taken bits even from 0600 (e.g. umask 0277).
    if (write_all(fd, data, (size_t)len) != 0 || fchmod(fd, eff) != 0 || retry_fsync(fd) != 0) {
        rc = map_errno(errno);
        close(fd);
        (void)unlinkat(w.dfd, tmp, 0);
        close(w.dfd);
        return rc;
    }
    // The temporary must still be ours (same inode) before it is renamed into place.
    struct stat fs, ps;
    if (fstat(fd, &fs) != 0 || fstatat(w.dfd, tmp, &ps, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(ps.st_mode) ||
        ps.st_dev != fs.st_dev || ps.st_ino != fs.st_ino) {
        close(fd);
        close(w.dfd);
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    if (close(fd) != 0) {
        rc = map_errno(errno);
        (void)unlinkat(w.dfd, tmp, 0);
        close(w.dfd);
        return rc;
    }
    if (renameat(w.dfd, tmp, w.dfd, w.leaf) != 0) {
        rc = map_errno(errno);
        (void)unlinkat(w.dfd, tmp, 0);
        close(w.dfd);
        return rc;
    }
    rc = sync_dir ? sync_changed_dir(w.dfd) : 0;
    close(w.dfd);
    return rc;
}

int32_t pion_fs_ops_unlink_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len) {
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    if (unlinkat(w.dfd, w.leaf, 0) != 0) {
        rc = errno == EPERM || errno == EISDIR ? leaf_open_status(w.dfd, w.leaf, EISDIR) : map_errno(errno);
    }
    close(w.dfd);
    return rc;
}

int32_t pion_fs_ops_rmdir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len) {
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    if (rc != 0) {
        return rc;
    }
    if (unlinkat(w.dfd, w.leaf, AT_REMOVEDIR) != 0) {
        int e = errno;
        struct stat st;
        if (e == ENOTDIR && fstatat(w.dfd, w.leaf, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            rc = S_ISLNK(st.st_mode) ? PION_FS_OPS_E_SYMLINK_LOOP : PION_FS_OPS_E_NOT_DIR;
        } else if (e == EEXIST) {
            rc = PION_FS_OPS_E_NOT_EMPTY;
        } else {
            rc = map_errno(e);
        }
    }
    close(w.dfd);
    return rc;
}

int32_t pion_fs_ops_ensure_dir_mode_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                      int32_t mode) {
    if (mode < 0 || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK | WALK_DIR, &w);
    if (rc != 0) {
        return rc;
    }
    mode_t m = (mode_t)(mode & 0777);
    if (mkdirat(w.dfd, w.leaf, m) != 0 && errno != EEXIST) {
        rc = map_errno(errno);
        close(w.dfd);
        return rc;
    }
    int cfd = open_dir_at(w.dfd, w.leaf, &rc);
    close(w.dfd);
    if (cfd < 0) {
        return rc;
    }
    rc = fchmod(cfd, m) == 0 ? 0 : map_errno(errno);
    close(cfd);
    return rc;
}

// Opens the directory at `rel` (empty or `.`: the root itself).
static int open_dir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t *st) {
    if (rel_len == 0 || (rel_len == 1 && rel[0] == '.')) {
        return open_root(root, root_len, st);
    }
    walk_t w;
    *st = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    if (*st != 0) {
        return -1;
    }
    int dfd = open_dir_at(w.dfd, w.leaf, st);
    close(w.dfd);
    return dfd;
}

int32_t pion_fs_ops_sync_dir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t full) {
    if (!path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int32_t rc = 0;
    int dfd = open_dir_under(root, root_len, rel, rel_len, &rc);
    if (dfd < 0) {
        return rc;
    }
    if (full) {
        rc = full_sync_fd(dfd);
    } else {
        int e = dir_fsync(dfd);
        rc = e == 0 ? 0 : flush_status(e);
    }
    close(dfd);
    return rc;
}

int32_t pion_fs_ops_mkdir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode,
                            int32_t recursive, int32_t sync_dir) {
    if (mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len,
                            WALK_DIR | (recursive ? WALK_MK : 0) | (sync_dir ? WALK_SYNC : 0), &w);
    if (rc != 0) {
        return rc;
    }
    if (mkdirat(w.dfd, w.leaf, (mode_t)(mode > 0 ? mode : (recursive ? 0755 : 0700))) == 0) {
        rc = sync_dir ? sync_changed_dir(w.dfd) : 0;
    } else {
        int e = errno;
        struct stat st;
        rc = map_errno(e);
        if (e == EEXIST && recursive && fstatat(w.dfd, w.leaf, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            rc = S_ISDIR(st.st_mode) ? 0 : (S_ISLNK(st.st_mode) ? PION_FS_OPS_E_SYMLINK_LOOP : PION_FS_OPS_E_NOT_DIR);
        }
    }
    close(w.dfd);
    return rc;
}

int32_t pion_fs_ops_symlink_under(const char *root, int64_t root_len, const char *target, int64_t target_len,
                              const char *rel, int64_t rel_len, int32_t is_dir, int32_t sync_dir) {
    (void)is_dir;
    if (!path_ok(target, target_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK | (sync_dir ? WALK_SYNC : 0), &w);
    if (rc != 0) {
        return rc;
    }
    if (symlinkat(target, w.dfd, w.leaf) != 0) {
        rc = map_errno(errno);
    } else if (sync_dir) {
        rc = sync_changed_dir(w.dfd);
    }
    close(w.dfd);
    return rc;
}

void *pion_fs_ops_readlink_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_len,
                             int32_t *out_status) {
    set64(out_len, 0);
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    void *p = read_link_at(w.dfd, w.leaf, out_len, out_status);
    close(w.dfd);
    return p;
}

// Test builds may have the first open refused, /proc missing, and something happen to the name between
// the look at a file and its change.
#ifdef PION_FS_OPS_TESTING
static _Thread_local int32_t t_set_meta_flags = 0;
static _Thread_local void (*t_set_meta_hook)(void) = NULL;
#define SET_META_REFUSED 1
#define SET_META_NO_PROC 2
#define SET_META_TEST(flag) ((t_set_meta_flags & (flag)) != 0)

static void set_meta_hook(void) {
    void (*hook)(void) = t_set_meta_hook;
    t_set_meta_hook = NULL;
    if (hook != NULL) {
        hook();
    }
}
#define SET_META_HOOK() set_meta_hook()

void pion_fs_ops_test_set_meta(int32_t flags, void (*hook)(void)) {
    t_set_meta_flags = flags;
    t_set_meta_hook = hook;
}
#else
#define SET_META_TEST(flag) 0
#define SET_META_HOOK() ((void)0)
#endif

static int32_t chmod_status(int e) {
    return e == ENOTSUP || e == EOPNOTSUPP ? PION_FS_OPS_E_UNSUPPORTED : map_errno(e);
}

static int same_node(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && (S_ISREG(b->st_mode) || S_ISDIR(b->st_mode));
}

// Mode, time and read-back through one descriptor open for reading. `st` holds what it has now.
static int32_t set_meta_fd(int fd, int32_t mode, const struct timespec ts[2], struct stat *st) {
    if (mode >= 0 && fchmod(fd, (mode_t)mode) != 0) {
        return chmod_status(errno);
    }
    return futimens(fd, ts) == 0 && fstat(fd, st) == 0 ? 0 : map_errno(errno);
}

#if defined(__linux__) && defined(O_PATH)
// For a file its owner may not open: O_PATH asks for no permission on the file, and its entry in /proc
// leads chmod and utimensat to exactly the file it holds, whatever happens to the name meanwhile.
// Bionic has no fchmodat(.., AT_SYMLINK_NOFOLLOW) that works, so this is also the only way there.
// `*no_proc` is set, nothing was changed and `st` holds the file looked at when /proc is not mounted.
static int32_t set_meta_pinned(const walk_t *w, int32_t mode, const struct timespec ts[2], struct stat *st, int *no_proc) {
    int fd = retry_openat(w->dfd, w->leaf, O_PATH | O_NOFOLLOW | O_CLOEXEC, 0);
    if (fd < 0) {
        return map_errno(errno);
    }
    char proc[40];
    snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
    int32_t rc = 0;
    if (fstat(fd, st) != 0) {
        rc = map_errno(errno);
    } else if (!S_ISREG(st->st_mode) && !S_ISDIR(st->st_mode)) {
        rc = nonreg_status(st->st_mode);
    } else {
        if (SET_META_TEST(SET_META_NO_PROC)) {
            close(fd);
            *no_proc = 1;
            return 0;
        }
        SET_META_HOOK();
        if (mode >= 0 && chmod(proc, (mode_t)mode) != 0) {
            *no_proc = errno == ENOENT;
            rc = chmod_status(errno);
        } else if (utimensat(AT_FDCWD, proc, ts, 0) != 0) {
            *no_proc = mode < 0 && errno == ENOENT;
            rc = map_errno(errno);
        } else if (fstat(fd, st) != 0) {
            rc = map_errno(errno);
        }
    }
    close(fd);
    return rc;
}
#endif

// The same by name, never through a link, where nothing else is left. Once the new mode lets the owner
// read, the rest goes through a descriptor. A name that means another file by the end, or already now
// than `seen` (NULL: not looked at yet), is SYMLINK_LOOP.
static int32_t set_meta_by_name(const walk_t *w, int32_t mode, const struct timespec ts[2], const struct stat *seen,
                                struct stat *st) {
    struct stat was;
    if (fstatat(w->dfd, w->leaf, &was, AT_SYMLINK_NOFOLLOW) != 0) {
        return map_errno(errno);
    }
    if (!S_ISREG(was.st_mode) && !S_ISDIR(was.st_mode)) {
        return nonreg_status(was.st_mode);
    }
    if (seen != NULL && !same_node(seen, &was)) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    SET_META_HOOK();
    int32_t rc = 0;
    if (mode >= 0 && fchmodat(w->dfd, w->leaf, (mode_t)mode, AT_SYMLINK_NOFOLLOW) != 0) {
        rc = chmod_status(errno);
    } else {
        int fd = -1;
        if (mode >= 0 && (mode & 0400) != 0) {
            fd = retry_openat(w->dfd, w->leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
        }
        if (fd >= 0) {
            if (fstat(fd, st) != 0) {
                rc = map_errno(errno);
            } else {
                rc = same_node(&was, st) ? set_meta_fd(fd, -1, ts, st) : PION_FS_OPS_E_SYMLINK_LOOP;
            }
            close(fd);
            return rc;
        }
        if (utimensat(w->dfd, w->leaf, ts, AT_SYMLINK_NOFOLLOW) != 0) {
            rc = map_errno(errno);
        }
    }
    if (fstatat(w->dfd, w->leaf, st, AT_SYMLINK_NOFOLLOW) != 0) {
        return rc != 0 ? rc : map_errno(errno);
    }
    return same_node(&was, st) ? rc : PION_FS_OPS_E_SYMLINK_LOOP;
}

int32_t pion_fs_ops_set_meta_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode,
                               int64_t mtime_ns, uint8_t *out) {
    struct timespec ts[2];
    if (out == NULL || mode < -1 || mode > 07777 || !ns_split(mtime_ns, &ts[1])) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    ts[0].tv_sec = 0;
    ts[0].tv_nsec = UTIME_OMIT; // the access time stays
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    struct stat st;
    int fd = -1;
    int e = EACCES;
    if (!SET_META_TEST(SET_META_REFUSED)) {
        fd = retry_openat(w.dfd, w.leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
        e = errno;
    }
    if (fd >= 0) {
        if (fstat(fd, &st) != 0) {
            rc = map_errno(errno);
        } else if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
            rc = nonreg_status(st.st_mode);
        } else {
            rc = set_meta_fd(fd, mode, ts, &st);
        }
        close(fd);
    } else if (e != EACCES) {
        rc = leaf_open_status(w.dfd, w.leaf, e);
    } else { // an owner may change a file that its mode does not let them open
#if defined(__linux__) && defined(O_PATH)
        int no_proc = 0;
        rc = set_meta_pinned(&w, mode, ts, &st, &no_proc);
        if (no_proc) {
            struct stat seen = st;
            rc = set_meta_by_name(&w, mode, ts, &seen, &st);
        }
#else
        rc = set_meta_by_name(&w, mode, ts, NULL, &st);
#endif
    }
    close(w.dfd);
    if (rc == 0) {
        put_i64(out, (int64_t)(st.st_mode & 07777));
        put_i64(out + 8, unix_ns_from_timespec((int64_t)st.st_mtime, (int64_t)ST_MTIM_NS(st)));
    }
    return rc;
}

static void *read_dir_under_impl(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t sorted, int64_t *out_len, int32_t *out_status, int extended) {
    set64(out_len, 0);
    if (!path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    int32_t rc = 0;
    int dfd = open_dir_under(root, root_len, rel, rel_len, &rc);
    if (dfd < 0) {
        set32(out_status, rc);
        return NULL;
    }
    return list_dirfd(dfd, sorted, 1, extended, out_len, out_status);
}

static int32_t stat_under_impl(const char *root, int64_t root_len, const char *rel, int64_t rel_len, uint8_t *out, int extended) {
    if (out == NULL || !path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    struct stat st;
    if (rel_len == 0 || (rel_len == 1 && rel[0] == '.')) {
        int32_t rst = 0;
        int dfd = open_root(root, root_len, &rst);
        if (dfd < 0) {
            return rst;
        }
        int32_t rc = fstat(dfd, &st) == 0 ? 0 : map_errno(errno);
        close(dfd);
        if (rc == 0) {
            fill_stat(&st, out, extended);
        }
        return rc;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    if (rc != 0) {
        return rc;
    }
    // AT_SYMLINK_NOFOLLOW: a final link describes itself (lstat), its target is never looked at.
    if (fstatat(w.dfd, w.leaf, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        rc = map_errno(errno);
    } else if (is_sep(rel[rel_len - 1]) && !S_ISDIR(st.st_mode)) {
        rc = S_ISLNK(st.st_mode) ? PION_FS_OPS_E_SYMLINK_LOOP : PION_FS_OPS_E_NOT_DIR;
    }
    close(w.dfd);
    if (rc == 0) {
        fill_stat(&st, out, extended);
    }
    return rc;
}

// ---- handles ---------------------------------------------------------------------------------

static int64_t finish_open(int fd, int32_t kind, int64_t *out_size) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return map_errno(e);
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return nonreg_status(st.st_mode);
    }
    int64_t h = publish(fd, kind, (int64_t)st.st_size);
    if (h < 0) {
        close(fd);
        return h;
    }
    set64(out_size, (int64_t)st.st_size);
    return h;
}

int64_t pion_fs_ops_open_ro(const char *path, int64_t path_len, int32_t nofollow, int64_t *out_size) {
    set64(out_size, 0);
    if (!path_ok(path, path_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int fd = retry_open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0), 0);
    if (fd < 0) {
        int e = errno;
        if (nofollow && e != ENOENT && e != EACCES) {
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
                return PION_FS_OPS_E_SYMLINK_LOOP;
            }
        }
        return map_errno(e);
    }
    return finish_open(fd, KIND_RO, out_size);
}

int64_t pion_fs_ops_open_ro_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_size) {
    set64(out_size, 0);
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    int fd = retry_openat(w.dfd, w.leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0);
    if (fd < 0) {
        rc = leaf_open_status(w.dfd, w.leaf, errno);
        close(w.dfd);
        return rc;
    }
    close(w.dfd);
    return finish_open(fd, KIND_RO, out_size);
}

int64_t pion_fs_ops_create_excl_open_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                       int32_t mode) {
    if (mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK, &w);
    if (rc != 0) {
        return rc;
    }
    int fd = retry_openat(w.dfd, w.leaf, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC,
                          (mode_t)(mode > 0 ? mode : 0600));
    if (fd < 0) {
        rc = leaf_open_status(w.dfd, w.leaf, errno);
        close(w.dfd);
        return rc;
    }
    close(w.dfd);
    return finish_open(fd, KIND_RW, NULL);
}

#define FILE_KINDS ((1 << KIND_RO) | (1 << KIND_RW))

int64_t pion_fs_ops_file_pread(int64_t handle, uint8_t *buf, int64_t len, int64_t offset) {
    if (len < 0 || offset < 0 || (len > 0 && buf == NULL) || offset > INT64_MAX - len) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    ssize_t n = len == 0 ? 0 : pread_all(s->fd, buf, (size_t)len, offset);
    int64_t rc = n < 0 ? (int64_t)map_errno(errno) : (int64_t)n;
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_pwrite(int64_t handle, const uint8_t *data, int64_t len, int64_t offset) {
    if (len < 0 || offset < 0 || (len > 0 && data == NULL) || offset > INT64_MAX - len) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    pion_fs_ops_slot_t *s = acquire(handle, 1 << KIND_RW);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int32_t rc = pwrite_all(s->fd, data, (size_t)len, offset) == 0 ? 0 : map_errno(errno);
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_fsync(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int32_t rc = retry_fsync(s->fd) == 0 ? 0 : map_errno(errno);
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_full_fsync(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int32_t rc = full_sync_fd(s->fd);
    release(s);
    return rc;
}

int64_t pion_fs_ops_file_size(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    struct stat st;
    int64_t rc = fstat(s->fd, &st) == 0 ? (int64_t)st.st_size : (int64_t)map_errno(errno);
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_close(int64_t handle) {
    int fd = -1;
    int32_t rc = retire_handle(handle, FILE_KINDS, &fd);
    if (rc != 0) {
        return rc;
    }
    return close(fd) == 0 ? 0 : map_errno(errno);
}

// ---- locks ----------------------------------------------------------------------------------------

static int64_t lock_fd(int fd, int op) {
    int r;
    do {
        r = flock(fd, op | LOCK_NB);
    } while (r != 0 && errno == EINTR);
    if (r != 0) {
        int e = errno;
        close(fd);
        return (e == EWOULDBLOCK || e == EAGAIN) ? PION_FS_OPS_E_BUSY : map_errno(e);
    }
    int64_t h = publish(fd, KIND_LOCK, 0);
    if (h < 0) {
        close(fd); // releases the lock
    }
    return h;
}

int64_t pion_fs_ops_flock_try_exclusive(const char *path, int64_t path_len, int32_t nofollow, int32_t create) {
    if (!path_ok(path, path_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int flags = O_RDWR | O_APPEND | O_CLOEXEC | (create ? O_CREAT : 0) | (nofollow ? (O_NOFOLLOW | O_NONBLOCK) : 0);
    int fd = retry_open(path, flags, 0600);
    if (fd < 0) {
        int e = errno;
        if (nofollow && e != ENOENT) {
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
                return PION_FS_OPS_E_SYMLINK_LOOP;
            }
        }
        return map_errno(e);
    }
    if (nofollow) {
        int32_t rc = check_reg_fd(fd);
        if (rc != 0) {
            close(fd);
            return rc;
        }
    }
    return lock_fd(fd, LOCK_EX);
}

int64_t pion_fs_ops_flock_try_shared(const char *path, int64_t path_len) {
    if (!path_ok(path, path_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int fd = retry_open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT) {
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
                return PION_FS_OPS_E_SYMLINK_LOOP;
            }
        }
        return map_errno(e);
    }
    int32_t rc = check_reg_fd(fd);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    return lock_fd(fd, LOCK_SH);
}

int32_t pion_fs_ops_flock_unlock(int64_t handle) {
    int fd = -1;
    int32_t rc = retire_handle(handle, 1 << KIND_LOCK, &fd);
    if (rc != 0) {
        return rc;
    }
    (void)flock(fd, LOCK_UN);
    return close(fd) == 0 ? 0 : map_errno(errno);
}

int64_t pion_fs_ops_monotonic_ns(void) {
#if defined(__APPLE__)
    // CLOCK_MONOTONIC is microsecond-granular on Darwin; CLOCK_UPTIME_RAW is what Rust's Instant uses.
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + (int64_t)ts.tv_nsec;
#endif
}

static int64_t unix_ns_of_clock(clockid_t clock) {
    struct timespec ts = {0, 0};
    if (clock_gettime(clock, &ts) != 0) {
        return 0;
    }
    return unix_ns_from_timespec((int64_t)ts.tv_sec, (int64_t)ts.tv_nsec);
}

int64_t pion_fs_ops_unix_time_ns(void) { return unix_ns_of_clock(CLOCK_REALTIME); }

#ifdef PION_FS_OPS_TESTING
int64_t pion_fs_ops_test_unix_ns_of_clock(int32_t clock) { return unix_ns_of_clock((clockid_t)clock); }
#endif

// ---- user directories, environment expansion, writability probe (v0.2.0) ------------------------

// The value of environment variable `name` when it is an absolute path (starts with `/`), else
// NULL: an empty or relative `HOME` / `XDG_*` / `TMPDIR` is ignored, as the XDG spec requires.
static const char *abs_env(const char *name) {
    const char *v = getenv(name);
    if (v == NULL || v[0] != '/') {
        return NULL;
    }
    return v;
}

// A malloc'd copy of `p[0..n)` with trailing `/` removed (but never the root itself).
static void *dup_dir(const char *p, size_t n, int64_t *out_len, int32_t *st) {
    while (n > 1 && p[n - 1] == '/') {
        n--;
    }
    if (n == 0 || n > 65535 || memchr(p, 0, n) != NULL) {
        *st = PION_FS_OPS_E_NOT_FOUND;
        return NULL;
    }
    void *out = dup_bytes(p, n, out_len);
    if (out == NULL) {
        *st = PION_FS_OPS_E_NOMEM;
    }
    return out;
}

// `base` (no trailing `/`) + `/` + `rest`, malloc'd.
static void *join_dir(const char *base, size_t bn, const char *rest, int64_t *out_len, int32_t *st) {
    while (bn > 1 && base[bn - 1] == '/') {
        bn--;
    }
    size_t rn = strlen(rest);
    size_t sep = (bn == 1 && base[0] == '/') ? 0u : 1u;
    char *buf = (char *)malloc(bn + sep + rn + 1u);
    if (buf == NULL) {
        *st = PION_FS_OPS_E_NOMEM;
        return NULL;
    }
    memcpy(buf, base, bn);
    if (sep != 0) {
        buf[bn] = '/';
    }
    memcpy(buf + bn + sep, rest, rn);
    void *out = dup_dir(buf, bn + sep + rn, out_len, st);
    free(buf);
    return out;
}

// The passwd entry's home directory of the effective uid (getpwuid_r, buffer grown on ERANGE).
static void *home_from_passwd(int64_t *out_len, int32_t *st) {
    long hint = sysconf(_SC_GETPW_R_SIZE_MAX);
    size_t cap = (hint > 0 && hint < 65536) ? (size_t)hint : 4096u;
    for (;;) {
        char *buf = (char *)malloc(cap);
        if (buf == NULL) {
            *st = PION_FS_OPS_E_NOMEM;
            return NULL;
        }
        struct passwd pw;
        struct passwd *res = NULL;
        int rc;
        do {
            rc = getpwuid_r(geteuid(), &pw, buf, cap, &res);
        } while (rc == EINTR);
        if (rc == ERANGE && cap < ((size_t)1 << 20)) {
            free(buf);
            cap *= 2u;
            continue;
        }
        void *out = NULL;
        if (rc == 0 && res != NULL && res->pw_dir != NULL && res->pw_dir[0] == '/') {
            out = dup_dir(res->pw_dir, strlen(res->pw_dir), out_len, st);
        } else {
            *st = rc != 0 && rc != ENOENT && rc != ESRCH ? map_errno(rc) : PION_FS_OPS_E_NOT_FOUND;
        }
        free(buf);
        return out;
    }
}

void *pion_fs_ops_home_dir(int64_t *out_len, int32_t *out_status) {
    int32_t st = 0;
    set64(out_len, 0);
    set32(out_status, 0);
    const char *h = abs_env("HOME");
    void *out = h != NULL ? dup_dir(h, strlen(h), out_len, &st) : home_from_passwd(out_len, &st);
    set32(out_status, out == NULL ? (st < 0 ? st : PION_FS_OPS_E_NOT_FOUND) : 0);
    return out;
}

#if !defined(__APPLE__)
// `XDG_DOWNLOAD_DIR` from `<config>/user-dirs.dirs` (the xdg-user-dirs file: `KEY="$HOME/rel"` or
// `KEY="/abs"` lines). NULL (status untouched) when the file, the key or a usable value is missing.
static void *xdg_user_download(const char *home, size_t hn, int64_t *out_len, int32_t *st) {
    int32_t cst = 0;
    int64_t cl = 0;
    char *cfg = NULL;
    const char *x = abs_env("XDG_CONFIG_HOME");
    cfg = x != NULL ? (char *)join_dir(x, strlen(x), "user-dirs.dirs", &cl, &cst)
                    : (char *)join_dir(home, hn, ".config/user-dirs.dirs", &cl, &cst);
    if (cfg == NULL) {
        return NULL;
    }
    int fd = retry_open(cfg, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
    free(cfg);
    if (fd < 0) {
        return NULL;
    }
    struct stat sb;
    char text[16384];
    ssize_t n = -1;
    if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode)) {
        n = pread_all(fd, (uint8_t *)text, sizeof(text) - 1u, 0);
    }
    close(fd);
    if (n <= 0) {
        return NULL;
    }
    text[n] = 0;
    static const char key[] = "XDG_DOWNLOAD_DIR=";
    for (char *line = text; line != NULL && *line != 0;) {
        char *nl = strchr(line, '\n');
        if (nl != NULL) {
            *nl = 0;
        }
        while (*line == ' ' || *line == '\t') {
            line++;
        }
        if (strncmp(line, key, sizeof(key) - 1u) == 0) {
            char *v = line + sizeof(key) - 1u;
            char val[4096];
            size_t vn = 0;
            int quoted = *v == '"';
            if (quoted) {
                v++;
            }
            for (; *v != 0 && vn + 1u < sizeof(val); v++) {
                if (quoted && *v == '"') {
                    break;
                }
                if (!quoted && (*v == ' ' || *v == '\t' || *v == '\r' || *v == '#')) {
                    break;
                }
                if (*v == '\\' && v[1] != 0) {
                    v++;
                }
                val[vn++] = *v;
            }
            val[vn] = 0;
            // `$HOME` alone means the directory is disabled: fall back to the default.
            if (strncmp(val, "$HOME/", 6) == 0 && val[6] != 0) {
                char *full = (char *)malloc(hn + vn + 1u);
                if (full == NULL) {
                    *st = PION_FS_OPS_E_NOMEM;
                    return NULL;
                }
                memcpy(full, home, hn);
                memcpy(full + hn, val + 5, vn - 5u + 1u);
                void *out = dup_dir(full, hn + vn - 5u, out_len, st);
                free(full);
                return out;
            }
            if (val[0] == '/') {
                return dup_dir(val, vn, out_len, st);
            }
            return NULL;
        }
        line = nl != NULL ? nl + 1 : NULL;
    }
    return NULL;
}
#endif

void *pion_fs_ops_known_dir(int32_t which, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    set32(out_status, 0);
    if (which < PION_FS_OPS_DIR_HOME || which > PION_FS_OPS_DIR_TEMP) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    int32_t st = 0;
    void *out = NULL;
    if (which == PION_FS_OPS_DIR_TEMP) {
        const char *t = abs_env("TMPDIR");
        if (t != NULL) {
            out = dup_dir(t, strlen(t), out_len, &st);
        } else {
#if defined(__APPLE__) && defined(_CS_DARWIN_USER_TEMP_DIR)
            char buf[1024];
            size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, buf, sizeof(buf));
            if (n > 1 && n <= sizeof(buf) && buf[0] == '/') {
                out = dup_dir(buf, n - 1u, out_len, &st);
            } else {
                out = dup_dir("/tmp", 4, out_len, &st);
            }
#elif defined(__ANDROID__)
            out = dup_dir("/data/local/tmp", 15, out_len, &st);
#else
            out = dup_dir("/tmp", 4, out_len, &st);
#endif
        }
        set32(out_status, out == NULL ? (st < 0 ? st : PION_FS_OPS_E_NOT_FOUND) : 0);
        return out;
    }
#if defined(__ANDROID__)
    // An app has no meaningful passwd home: only what the environment names is reported.
    const char *hv = abs_env("HOME");
    if (hv == NULL) {
        set32(out_status, PION_FS_OPS_E_UNSUPPORTED);
        return NULL;
    }
    int64_t hl = 0;
    char *home = (char *)dup_dir(hv, strlen(hv), &hl, &st);
#else
    int64_t hl = 0;
    char *home = (char *)pion_fs_ops_home_dir(&hl, &st);
#endif
    if (home == NULL) {
        set32(out_status, st < 0 ? st : PION_FS_OPS_E_NOT_FOUND);
        return NULL;
    }
    size_t hn = (size_t)hl;
    const char *xdg = NULL;
    const char *rel = NULL;
    switch (which) {
    case PION_FS_OPS_DIR_HOME:
        set64(out_len, hl);
        return home;
#if defined(__APPLE__)
    case PION_FS_OPS_DIR_DATA:
    case PION_FS_OPS_DIR_CONFIG:
        rel = "Library/Application Support";
        break;
    case PION_FS_OPS_DIR_CACHE:
        rel = "Library/Caches";
        break;
    default: // PION_FS_OPS_DIR_DOWNLOADS
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
        free(home);
        set32(out_status, PION_FS_OPS_E_UNSUPPORTED);
        return NULL;
#else
        rel = "Downloads";
        break;
#endif
#else
    case PION_FS_OPS_DIR_DATA:
        xdg = "XDG_DATA_HOME";
        rel = ".local/share";
        break;
    case PION_FS_OPS_DIR_CACHE:
        xdg = "XDG_CACHE_HOME";
        rel = ".cache";
        break;
    case PION_FS_OPS_DIR_CONFIG:
        xdg = "XDG_CONFIG_HOME";
        rel = ".config";
        break;
    default: // PION_FS_OPS_DIR_DOWNLOADS
        out = xdg_user_download(home, hn, out_len, &st);
        if (out == NULL && st == 0) {
            out = join_dir(home, hn, "Downloads", out_len, &st);
        }
        free(home);
        set32(out_status, out == NULL ? (st < 0 ? st : PION_FS_OPS_E_NOT_FOUND) : 0);
        return out;
#endif
    }
    const char *xv = xdg != NULL ? abs_env(xdg) : NULL;
    out = xv != NULL ? dup_dir(xv, strlen(xv), out_len, &st) : join_dir(home, hn, rel, out_len, &st);
    free(home);
    set32(out_status, out == NULL ? (st < 0 ? st : PION_FS_OPS_E_NOT_FOUND) : 0);
    return out;
}

// POSIX has no shell-free environment expansion in paths: the input comes back unchanged.
void *pion_fs_ops_expand_env(const char *s, int64_t len, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (!rel_ok(s, len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    void *out = dup_bytes(s, (size_t)len, out_len);
    set32(out_status, out == NULL ? PION_FS_OPS_E_NOMEM : 0);
    return out;
}

int32_t pion_fs_ops_probe_writable(const char *dir, int64_t dir_len) {
    if (!path_ok(dir, dir_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int32_t st = 0;
    int dfd = open_root(dir, dir_len, &st);
    if (dfd < 0) {
        return st;
    }
    int32_t rc = PION_FS_OPS_E_ALREADY_EXISTS;
    for (int attempt = 0; attempt < 8; attempt++) {
        char name[32];
        char hex[17];
        rand_hex16(hex);
        snprintf(name, sizeof(name), ".pion-probe-%s", hex);
        int fd = retry_openat(dfd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            int e = errno;
            if (e == EEXIST) {
                continue;
            }
            rc = map_errno(e);
            break;
        }
        // Unlinked before anything else: nothing is left behind even if close fails.
        rc = unlinkat(dfd, name, 0) == 0 ? 0 : map_errno(errno);
        close(fd);
        break;
    }
    close(dfd);
    return rc;
}

static void os_message(int32_t os, char *buf, size_t cap);

#else
// =============================================================================================
// Windows implementation (Wide API)
// =============================================================================================

#ifndef SYMBOLIC_LINK_FLAG_DIRECTORY
#define SYMBOLIC_LINK_FLAG_DIRECTORY 0x1
#endif
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif
#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000CL
#endif
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT 0xA0000003L
#endif
#ifndef FSCTL_GET_REPARSE_POINT
#define FSCTL_GET_REPARSE_POINT 0x000900A8
#endif
#ifndef MAXIMUM_REPARSE_DATA_BUFFER_SIZE
#define MAXIMUM_REPARSE_DATA_BUFFER_SIZE (16 * 1024)
#endif
#ifndef BCRYPT_USE_SYSTEM_PREFERRED_RNG
#define BCRYPT_USE_SYSTEM_PREFERRED_RNG 0x00000002
#endif

#define SH_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
#define SH_RW (FILE_SHARE_READ | FILE_SHARE_WRITE)

#if ERROR_SHARING_VIOLATION != 32 || ERROR_LOCK_VIOLATION != 33 || ERROR_CANT_RESOLVE_FILENAME != 1921 || \
    ERROR_NOT_SAME_DEVICE != 17 || ERROR_INVALID_FUNCTION != 1 || ERROR_NOT_SUPPORTED != 50 ||            \
    ERROR_TOO_MANY_LINKS != 1142
#error "status_of_win / link_fallback_win spell out other numbers than the Windows headers"
#endif
static int32_t map_win(DWORD e) { return status_of_win((uint32_t)e); }
static int32_t last_win(void) { return map_win(GetLastError()); }

// Strict UTF-8 -> NUL-terminated UTF-16 (malloc'd); NULL on invalid UTF-8 or OOM (*st set).
static wchar_t *widen(const char *s, int64_t len, int32_t *st) {
    if (len == 0) {
        wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t));
        if (w == NULL) {
            *st = PION_FS_OPS_E_NOMEM;
            return NULL;
        }
        w[0] = 0;
        return w;
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)len, NULL, 0);
    if (n <= 0) {
        *st = PION_FS_OPS_E_INVALID_INPUT;
        return NULL;
    }
    wchar_t *w = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t));
    if (w == NULL) {
        *st = PION_FS_OPS_E_NOMEM;
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)len, w, n) != n) {
        free(w);
        *st = PION_FS_OPS_E_INVALID_INPUT;
        return NULL;
    }
    w[n] = 0;
    return w;
}

// A path argument as the system takes it at any length: made absolute and normalized as Windows
// does for every path, then with the `\\?\` or `\\?\UNC\` prefix. One that already has a prefix is
// passed on unchanged.
static wchar_t *widen_path(const char *s, int64_t len, int32_t *st) {
    wchar_t *w = widen(s, len, st);
    if (w == NULL || is_device16(w, wcslen(w))) {
        return w;
    }
    wchar_t *full = NULL;
    DWORD cap = (DWORD)wcslen(w) + MAX_PATH;
    DWORD n = 0;
    for (;;) {
        full = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (full == NULL) {
            *st = PION_FS_OPS_E_NOMEM;
            break;
        }
        n = GetFullPathNameW(w, cap, full, NULL);
        if (n > 0 && n < cap) {
            break;
        }
        if (n == 0) {
            *st = last_win();
        }
        free(full);
        full = NULL;
        if (n == 0) {
            break;
        }
        cap = n + 1; // the current directory changed meanwhile, or is a long one
    }
    free(w);
    if (full == NULL) {
        return NULL;
    }
    wchar_t *out = (wchar_t *)malloc(((size_t)n + VERBATIM_EXTRA + 1) * sizeof(wchar_t));
    if (out == NULL) {
        *st = PION_FS_OPS_E_NOMEM;
    } else {
        out[verbatim_path(full, n, out)] = 0;
    }
    free(full);
    return out;
}

// A confinement root: without trailing separators, so that a link is seen as one.
static wchar_t *widen_root(const char *s, int64_t len, int32_t *st) {
    wchar_t *w = widen_path(s, len, st);
    if (w != NULL) {
        w[trimmed_units(w, wcslen(w))] = 0;
    }
    return w;
}

// UTF-16 (n units) -> malloc'd UTF-8.
static char *narrow(const wchar_t *w, int n, int64_t *out_len) {
    int m = n == 0 ? 0 : WideCharToMultiByte(CP_UTF8, 0, w, n, NULL, 0, NULL, NULL);
    if (n != 0 && m <= 0) {
        return NULL;
    }
    char *s = (char *)malloc((size_t)m + 1);
    if (s == NULL) {
        return NULL;
    }
    if (m > 0 && WideCharToMultiByte(CP_UTF8, 0, w, n, s, m, NULL, NULL) != m) {
        free(s);
        return NULL;
    }
    s[m] = 0;
    set64(out_len, m);
    return s;
}

#define WPATH(var, p, n)                                                                                               \
    int32_t var##_st = PION_FS_OPS_E_INVALID_INPUT;                                                                        \
    wchar_t *var = path_ok(p, n) ? widen_path(p, n, &var##_st) : NULL

static const uint64_t EPOCH_DIFF_100NS = 116444736000000000ULL;

static double ft_ms(FILETIME f) {
    int64_t v = (int64_t)((((uint64_t)f.dwHighDateTime) << 32) | f.dwLowDateTime) - (int64_t)EPOCH_DIFF_100NS;
    // floor-borrowed seconds as POSIX timespec, then sec * 1e3 + nsec / 1e6
    int64_t sec = v / 10000000;
    int64_t rem = v % 10000000;
    if (rem < 0) {
        sec -= 1;
        rem += 10000000;
    }
    return ts_ms(sec, rem * 100);
}

static int ms_to_ft(double ms, FILETIME *out) {
    int64_t s = 0, ns = 0;
    // FILETIME counts 100 ns from 1601: seconds outside [1601, ~30828] do not fit (and the
    // multiplication below would overflow).
    if (!ms_split(ms, &s, &ns) || s < -11644473600LL || s > 900000000000LL) {
        return 0;
    }
    int64_t v = s * 10000000 + ns / 100 + (int64_t)EPOCH_DIFF_100NS;
    if (v < 0) {
        return 0;
    }
    out->dwLowDateTime = (DWORD)((uint64_t)v & 0xFFFFFFFFu);
    out->dwHighDateTime = (DWORD)((uint64_t)v >> 32);
    return 1;
}

static int is_name_surrogate(DWORD attrs, DWORD tag) {
    return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && (tag & 0x20000000u) != 0;
}

static int get_tag(HANDLE h, FILE_ATTRIBUTE_TAG_INFO *t) {
    return GetFileInformationByHandleEx(h, FileAttributeTagInfo, t, sizeof(*t)) != 0;
}

int32_t pion_fs_ops_random_bytes(uint8_t *buf, int64_t len) {
    if (len < 0 || (len > 0 && buf == NULL)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    while (len > 0) {
        ULONG chunk = len > 0x40000000 ? 0x40000000u : (ULONG)len;
        if (BCryptGenRandom(NULL, buf, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            return PION_FS_OPS_E_OS_BASE - 1;
        }
        buf += chunk;
        len -= chunk;
    }
    return 0;
}

static void rand_hex16(char out[17]) {
    uint8_t r[8];
    if (pion_fs_ops_random_bytes(r, 8) != 0) {
        uint64_t v = ((uint64_t)GetCurrentProcessId() << 32) ^ a_fetch_add64(&g_rand_counter, 1u) ^ GetTickCount64();
        memcpy(r, &v, 8);
    }
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        out[2 * i] = hx[r[i] >> 4];
        out[2 * i + 1] = hx[r[i] & 15];
    }
    out[16] = 0;
}

static HANDLE open_meta(const wchar_t *w, int follow, DWORD access) {
    return CreateFileW(w, access, SH_ALL, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), NULL);
}

static void put_filetime(uint8_t *out, int i, FILETIME ft) {
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    put_i64(out + 48 + 8 * i, (int64_t)(ticks / 10000000) - 11644473600LL);
    put_i32(out + 72 + 4 * i, (int32_t)(ticks % 10000000) * 100);
}

static int32_t stat_h(HANDLE h, uint8_t *out, int extended) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        return last_win();
    }
    const BY_HANDLE_FILE_INFORMATION *bi = &info;
    FILE_ATTRIBUTE_TAG_INFO tag;
    memset(&tag, 0, sizeof(tag));
    int32_t kind;
    int tagged = get_tag(h, &tag);
    if (!tagged && extended && (bi->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return last_win();
    }
    if (tagged && is_name_surrogate(tag.FileAttributes, tag.ReparseTag)) {
        kind = PION_FS_OPS_KIND_LINK;
    } else if ((bi->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        kind = PION_FS_OPS_KIND_DIR;
    } else if (GetFileType(h) == FILE_TYPE_DISK) {
        kind = PION_FS_OPS_KIND_FILE;
    } else {
        kind = PION_FS_OPS_KIND_OTHER;
    }
    FILE_BASIC_INFO basic;
    memset(&basic, 0, sizeof(basic));
    FILETIME ct = bi->ftLastWriteTime;
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic))) {
        ct.dwLowDateTime = (DWORD)((uint64_t)basic.ChangeTime.QuadPart & 0xFFFFFFFFu);
        ct.dwHighDateTime = (DWORD)((uint64_t)basic.ChangeTime.QuadPart >> 32);
    } else if (extended) {
        return last_win();
    }
    uint32_t mode = (bi->dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666;
    if (kind == PION_FS_OPS_KIND_DIR) {
        mode |= 0111;
    }
    memset(out, 0, PION_FS_OPS_STAT_SIZE);
    put_i32(out, kind);
    put_u32(out + 4, mode);
    put_i64(out + 8, (int64_t)(((uint64_t)bi->nFileSizeHigh << 32) | bi->nFileSizeLow));
    put_u64(out + 16, (uint64_t)bi->dwVolumeSerialNumber);
    put_u64(out + 24, ((uint64_t)bi->nFileIndexHigh << 32) | bi->nFileIndexLow);
    if (extended) {
        FILE_STANDARD_INFO standard;
        if (!GetFileInformationByHandleEx(h, FileStandardInfo, &standard, sizeof(standard))) {
            return last_win();
        }
        put_u64(out + 32, bi->nNumberOfLinks);
        put_i64(out + 40, blocks_512(standard.AllocationSize.QuadPart));
        put_filetime(out, 0, bi->ftLastWriteTime);
        put_filetime(out, 1, ct);
        put_filetime(out, 2, bi->ftLastAccessTime);
        put_i32(out + 84, -1);
        return 0;
    }
    put_f64(out + 32, ft_ms(bi->ftLastWriteTime));
    put_f64(out + 40, ft_ms(ct));
    put_f64(out + 48, ft_ms(bi->ftLastAccessTime));
    put_i32(out + 56, -1);
    put_u32(out + 60, (uint32_t)bi->nNumberOfLinks);
    return 0;
}

static int32_t stat_impl(const char *path, int64_t path_len, int32_t follow, uint8_t *out, int extended) {
    if (out == NULL) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    HANDLE h = open_meta(w, follow, FILE_READ_ATTRIBUTES);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    int32_t rc = stat_h(h, out, extended);
    CloseHandle(h);
    return rc;
}

// Strips `\\?\` / `\\?\UNC\` as libuv does.
static char *plain_final(const wchar_t *b, int n, int64_t *out_len) {
    if (n >= 8 && (wcsncmp(b, L"\\\\?\\UNC\\", 8) == 0 || wcsncmp(b, L"\\??\\UNC\\", 8) == 0)) {
        wchar_t *t = (wchar_t *)malloc(((size_t)n - 6 + 1) * sizeof(wchar_t));
        if (t == NULL) {
            return NULL;
        }
        t[0] = L'\\';
        t[1] = L'\\';
        memcpy(t + 2, b + 8, ((size_t)n - 8) * sizeof(wchar_t));
        char *s = narrow(t, n - 6, out_len);
        free(t);
        return s;
    }
    if (n >= 4 && (wcsncmp(b, L"\\\\?\\", 4) == 0 || wcsncmp(b, L"\\??\\", 4) == 0)) {
        return narrow(b + 4, n - 4, out_len);
    }
    return narrow(b, n, out_len);
}

void *pion_fs_ops_realpath(const char *path, int64_t path_len, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    WPATH(w, path, path_len);
    if (w == NULL) {
        set32(out_status, w_st);
        return NULL;
    }
    HANDLE h = open_meta(w, 1, 0);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        set32(out_status, last_win());
        return NULL;
    }
    DWORD need = GetFinalPathNameByHandleW(h, NULL, 0, 0);
    if (need == 0) {
        set32(out_status, last_win());
        CloseHandle(h);
        return NULL;
    }
    wchar_t *b = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (b == NULL) {
        CloseHandle(h);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    DWORD got = GetFinalPathNameByHandleW(h, b, need + 1, 0);
    int32_t err = last_win();
    CloseHandle(h);
    if (got == 0 || got > need) {
        free(b);
        set32(out_status, err);
        return NULL;
    }
    char *s = plain_final(b, (int)got, out_len);
    free(b);
    set32(out_status, s == NULL ? PION_FS_OPS_E_NOMEM : 0);
    return s;
}

typedef struct {
    ULONG ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
} pion_reparse_head_t;

// The target of the link open as `h` (closed here), malloc'd.
static void *read_link_h(HANDLE h, int64_t *out_len, int32_t *out_status) {
    uint8_t *buf = (uint8_t *)malloc(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    if (buf == NULL) {
        CloseHandle(h);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    DWORD got = 0;
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, buf, MAXIMUM_REPARSE_DATA_BUFFER_SIZE, &got, NULL)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        free(buf);
        set32(out_status, e == ERROR_NOT_A_REPARSE_POINT ? PION_FS_OPS_E_INVALID_INPUT : map_win(e));
        return NULL;
    }
    CloseHandle(h);
    pion_reparse_head_t head;
    if (got < sizeof(head)) {
        free(buf);
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    memcpy(&head, buf, sizeof(head));
    size_t path_base;
    if (head.ReparseTag == IO_REPARSE_TAG_SYMLINK) {
        path_base = sizeof(head) + 4; // + ULONG Flags
    } else if (head.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT) {
        path_base = sizeof(head);
    } else {
        free(buf);
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    // Prefer the print name; fall back to the substitute name. Every length is checked against
    // the bytes the kernel returned.
    USHORT off = head.PrintNameLength != 0 ? head.PrintNameOffset : head.SubstituteNameOffset;
    USHORT ln = head.PrintNameLength != 0 ? head.PrintNameLength : head.SubstituteNameLength;
    if ((size_t)path_base + off + ln > got || (ln & 1u) != 0) {
        free(buf);
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    int n = ln / 2;
    wchar_t *t = (wchar_t *)malloc(((size_t)n + 1) * sizeof(wchar_t));
    if (t == NULL) {
        free(buf);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    memcpy(t, buf + path_base + off, ln);
    t[n] = 0;
    free(buf);
    char *s = plain_final(t, n, out_len);
    free(t);
    set32(out_status, s == NULL ? PION_FS_OPS_E_NOMEM : 0);
    return s;
}

void *pion_fs_ops_readlink(const char *path, int64_t path_len, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    WPATH(w, path, path_len);
    if (w == NULL) {
        set32(out_status, w_st);
        return NULL;
    }
    HANDLE h = open_meta(w, 0, 0);
    int32_t rc = h == INVALID_HANDLE_VALUE ? last_win() : 0;
    free(w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    return read_link_h(h, out_len, out_status);
}

// Makes the link `at`. The target is stored as given but for `/`, which Windows does not follow
// in one; it gets no prefix, since that would turn a relative target into nonsense.
static int32_t symlink_w(const char *target, int64_t target_len, const wchar_t *at, int32_t is_dir) {
    int32_t rc = PION_FS_OPS_E_INVALID_INPUT;
    wchar_t *t = path_ok(target, target_len) ? widen(target, target_len, &rc) : NULL;
    if (t == NULL) {
        return rc;
    }
    for (wchar_t *c = t; *c; c++) {
        if (*c == L'/') {
            *c = L'\\';
        }
    }
    DWORD flags = is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    BOOLEAN ok = CreateSymbolicLinkW(at, t, flags | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
    if (!ok && GetLastError() == ERROR_INVALID_PARAMETER) {
        ok = CreateSymbolicLinkW(at, t, flags);
    }
    rc = ok ? 0 : last_win();
    // A file link where a directory (or a link to one) is: Windows says ERROR_ACCESS_DENIED.
    if (rc == PION_FS_OPS_E_PERMISSION && GetFileAttributesW(at) != INVALID_FILE_ATTRIBUTES) {
        rc = PION_FS_OPS_E_ALREADY_EXISTS;
    }
    free(t);
    return rc;
}

int32_t pion_fs_ops_symlink(const char *target, int64_t target_len, const char *link, int64_t link_len, int32_t is_dir) {
    WPATH(l, link, link_len);
    if (l == NULL) {
        return l_st;
    }
    int32_t rc = symlink_w(target, target_len, l, is_dir);
    free(l);
    return rc;
}

int32_t pion_fs_ops_hard_link(const char *from, int64_t from_len, const char *to, int64_t to_len) {
    WPATH(f, from, from_len);
    if (f == NULL) {
        return f_st;
    }
    WPATH(t, to, to_len);
    if (t == NULL) {
        free(f);
        return t_st;
    }
    int32_t rc = CreateHardLinkW(t, f, NULL) ? 0 : last_win();
    free(f);
    free(t);
    return rc;
}

int32_t pion_fs_ops_chmod(const char *path, int64_t path_len, int32_t mode) {
    if (mode < 0 || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    DWORD a = GetFileAttributesW(w);
    int32_t rc = 0;
    if (a == INVALID_FILE_ATTRIBUTES) {
        rc = last_win();
    } else {
        DWORD na = (mode & 0200) ? (a & ~(DWORD)FILE_ATTRIBUTE_READONLY) : (a | FILE_ATTRIBUTE_READONLY);
        if (na != a && !SetFileAttributesW(w, na)) {
            rc = last_win();
        }
    }
    free(w);
    return rc;
}

static FILETIME ft_of_ticks(uint64_t ticks) {
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFu);
    ft.dwHighDateTime = (DWORD)(ticks >> 32);
    return ft;
}

static int32_t set_times(const char *path, int64_t path_len, FILETIME at, FILETIME mt, int32_t nofollow) {
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    HANDLE h = open_meta(w, !nofollow, FILE_WRITE_ATTRIBUTES);
    int32_t rc = h == INVALID_HANDLE_VALUE ? last_win() : 0;
    free(w);
    if (rc != 0) {
        return rc;
    }
    rc = SetFileTime(h, NULL, &at, &mt) ? 0 : last_win();
    CloseHandle(h);
    return rc;
}

int32_t pion_fs_ops_utimes(const char *path, int64_t path_len, double atime_ms, double mtime_ms, int32_t nofollow) {
    FILETIME at, mt;
    if (!ms_to_ft(atime_ms, &at) || !ms_to_ft(mtime_ms, &mt)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    return set_times(path, path_len, at, mt, nofollow);
}

int32_t pion_fs_ops_utimes_ns(const char *path, int64_t path_len, int64_t atime_ns, int64_t mtime_ns, int32_t nofollow) {
    return set_times(path, path_len, ft_of_ticks(filetime_from_unix_ns(atime_ns)),
                     ft_of_ticks(filetime_from_unix_ns(mtime_ns)), nofollow);
}

static int32_t check_reg_h(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO t;
    if (GetFileType(h) != FILE_TYPE_DISK) {
        return PION_FS_OPS_E_NOT_REGULAR;
    }
    if (!get_tag(h, &t)) {
        return last_win();
    }
    if (is_name_surrogate(t.FileAttributes, t.ReparseTag)) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    if ((t.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return PION_FS_OPS_E_IS_DIR;
    }
    return 0;
}

static int32_t set_len(HANDLE h, int64_t n) {
    FILE_END_OF_FILE_INFO eof;
    eof.EndOfFile.QuadPart = n;
    return SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof)) ? 0 : last_win();
}

int32_t pion_fs_ops_truncate(const char *path, int64_t path_len, int64_t size) {
    if (size < 0) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    HANDLE h = CreateFileW(w, GENERIC_WRITE, SH_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    int32_t rc = check_reg_h(h);
    if (rc == 0) {
        rc = set_len(h, size);
    }
    CloseHandle(h);
    return rc;
}

static int32_t kind_of_find(const WIN32_FIND_DATAW *fd) {
    if (is_name_surrogate(fd->dwFileAttributes, fd->dwReserved0)) {
        return PION_FS_OPS_KIND_LINK;
    }
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return PION_FS_OPS_KIND_DIR;
    }
    if (fd->dwFileAttributes & FILE_ATTRIBUTE_DEVICE) {
        return PION_FS_OPS_KIND_OTHER;
    }
    return PION_FS_OPS_KIND_FILE;
}

// Lists the directory named by `w` (pattern `w\*`).
static void *list_dir_w(const wchar_t *w, int sorted, int with_mode, int extended, int64_t *out_len, int32_t *out_status) {
    size_t wl = wcslen(w);
    wchar_t *pat = (wchar_t *)malloc((wl + 3 + (extended ? MAX_PATH : 0)) * sizeof(wchar_t));
    if (pat == NULL) {
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    memcpy(pat, w, wl * sizeof(wchar_t));
    size_t at = wl;
    if (at > 0 && pat[at - 1] != L'\\' && pat[at - 1] != L'/') {
        pat[at++] = L'\\';
    }
    pat[at++] = L'*';
    pat[at] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(pat);
        if (extended && e == ERROR_FILE_NOT_FOUND) {
            dir_list_t empty = {0};
            return dir_list_finish(&empty, sorted, out_len, out_status);
        }
        set32(out_status, e == ERROR_DIRECTORY ? PION_FS_OPS_E_NOT_DIR : map_win(e));
        return NULL;
    }
    dir_list_t l = {0};
    int32_t status = 0;
    do {
        const wchar_t *nm = fd.cFileName;
        if (nm[0] == L'.' && (nm[1] == 0 || (nm[1] == L'.' && nm[2] == 0))) {
            continue;
        }
        uint8_t rec[PION_FS_OPS_STAT_EX_SIZE];
        if (extended) {
            wcscpy(pat + at - 1, nm); // cFileName is bounded by MAX_PATH
            HANDLE child = open_meta(pat, 0, FILE_READ_ATTRIBUTES);
            if (child == INVALID_HANDLE_VALUE) {
                DWORD e = GetLastError();
                if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
                    continue;
                }
                status = map_win(e);
                break;
            }
            status = stat_h(child, rec, 1);
            CloseHandle(child);
            if (status != 0) {
                break;
            }
        }
        int64_t nl = 0;
        char *u = narrow(nm, (int)wcslen(nm), &nl);
        if (u == NULL) {
            status = PION_FS_OPS_E_NOMEM;
            break;
        }
        int32_t kind = kind_of_find(&fd);
        uint32_t mode = 0;
        if (with_mode) {
            mode = (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0666;
            if (kind == PION_FS_OPS_KIND_DIR) {
                mode |= 0111;
            }
        }
        int ok = dir_list_push(&l, u, (size_t)nl, kind, mode, extended ? rec : NULL);
        free(u);
        if (!ok) {
            status = PION_FS_OPS_E_NOMEM;
            break;
        }
    } while (FindNextFileW(f, &fd));
    if (status == 0 && GetLastError() != ERROR_NO_MORE_FILES) {
        status = last_win();
    }
    FindClose(f);
    free(pat);
    if (status != 0) {
        dir_list_free(&l);
        set32(out_status, status);
        return NULL;
    }
    return dir_list_finish(&l, sorted, out_len, out_status);
}

static void *read_dir_impl(const char *path, int64_t path_len, int32_t sorted, int64_t *out_len, int32_t *out_status, int extended) {
    set64(out_len, 0);
    WPATH(w, path, path_len);
    if (w == NULL) {
        set32(out_status, w_st);
        return NULL;
    }
    HANDLE held = INVALID_HANDLE_VALUE;
    if (extended) {
        held = CreateFileW(w, FILE_READ_ATTRIBUTES, SH_RW, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (held == INVALID_HANDLE_VALUE) {
            set32(out_status, last_win());
            free(w);
            return NULL;
        }
    }
    void *r = list_dir_w(w, sorted, 0, extended, out_len, out_status);
    if (extended) {
        CloseHandle(held);
    }
    free(w);
    return r;
}

static int32_t mkdir_one_w(const wchar_t *w, int exist_ok) {
    if (CreateDirectoryW(w, NULL)) {
        return 0;
    }
    DWORD e = GetLastError();
    if (e == ERROR_ALREADY_EXISTS && exist_ok) {
        DWORD a = GetFileAttributesW(w);
        return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : PION_FS_OPS_E_NOT_DIR;
    }
    return map_win(e);
}

int32_t pion_fs_ops_mkdir(const char *path, int64_t path_len, int32_t mode, int32_t flags) {
    if (mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    int32_t rc = 0;
    if ((flags & 1) == 0) {
        rc = mkdir_one_w(w, 0);
    } else {
        size_t n = wcslen(w);
        size_t start = root_units(w, n);
        start = start == 0 ? 1 : start;
        for (size_t i = start; i <= n && rc == 0; i++) {
            if (i == n || w[i] == L'\\' || w[i] == L'/') {
                if (w[i - 1] == L'\\' || w[i - 1] == L'/') {
                    continue;
                }
                wchar_t saved = w[i];
                w[i] = 0;
                rc = mkdir_one_w(w, 1);
                w[i] = saved;
            }
        }
    }
    free(w);
    return rc;
}

static int32_t remove_tree_w(const wchar_t *w, int depth) {
    if (depth > 256) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : map_win(e);
    }
    if ((a & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (a & FILE_ATTRIBUTE_READONLY) {
            (void)SetFileAttributesW(w, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
        }
        return DeleteFileW(w) ? 0 : last_win();
    }
    if ((a & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        size_t wl = wcslen(w);
        wchar_t *pat = (wchar_t *)malloc((wl + 3) * sizeof(wchar_t));
        if (pat == NULL) {
            return PION_FS_OPS_E_NOMEM;
        }
        memcpy(pat, w, wl * sizeof(wchar_t));
        pat[wl] = L'\\';
        pat[wl + 1] = L'*';
        pat[wl + 2] = 0;
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
        free(pat);
        if (f != INVALID_HANDLE_VALUE) {
            int32_t rc = 0;
            do {
                const wchar_t *nm = fd.cFileName;
                if (nm[0] == L'.' && (nm[1] == 0 || (nm[1] == L'.' && nm[2] == 0))) {
                    continue;
                }
                size_t nl = wcslen(nm);
                wchar_t *child = (wchar_t *)malloc((wl + nl + 2) * sizeof(wchar_t));
                if (child == NULL) {
                    rc = PION_FS_OPS_E_NOMEM;
                    break;
                }
                memcpy(child, w, wl * sizeof(wchar_t));
                child[wl] = L'\\';
                memcpy(child + wl + 1, nm, (nl + 1) * sizeof(wchar_t));
                rc = remove_tree_w(child, depth + 1);
                free(child);
            } while (rc == 0 && FindNextFileW(f, &fd));
            FindClose(f);
            if (rc != 0) {
                return rc;
            }
        }
    }
    // A directory link / junction is removed itself, never what it points at.
    return RemoveDirectoryW(w) ? 0 : last_win();
}

int32_t pion_fs_ops_remove(const char *path, int64_t path_len, int32_t recursive) {
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    int32_t rc;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        rc = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : map_win(e);
    } else if ((a & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (a & FILE_ATTRIBUTE_READONLY) {
            (void)SetFileAttributesW(w, a & ~(DWORD)FILE_ATTRIBUTE_READONLY); // as unlink(2) would
        }
        rc = DeleteFileW(w) ? 0 : last_win();
    } else if (recursive) {
        rc = remove_tree_w(w, 0);
    } else {
        rc = RemoveDirectoryW(w) ? 0 : last_win();
    }
    free(w);
    return rc;
}

static int move_retry(const wchar_t *s, const wchar_t *d, DWORD flags) {
    static const DWORD waits[] = {20, 40, 80, 160};
    for (int i = 0;; i++) {
        if (MoveFileExW(s, d, flags)) {
            return 1;
        }
        DWORD e = GetLastError();
        if (i < 4 && (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION)) {
            Sleep(waits[i]);
            continue;
        }
        return 0;
    }
}

int32_t pion_fs_ops_rename(const char *from, int64_t from_len, const char *to, int64_t to_len, int32_t sync_dir) {
    WPATH(f, from, from_len);
    if (f == NULL) {
        return f_st;
    }
    WPATH(t, to, to_len);
    if (t == NULL) {
        free(f);
        return t_st;
    }
    DWORD flags = MOVEFILE_REPLACE_EXISTING | (sync_dir ? MOVEFILE_WRITE_THROUGH : 0);
    int32_t rc = move_retry(f, t, flags) ? 0 : last_win();
    free(f);
    free(t);
    return rc;
}

// Use a resolved, absolute path: GetVolumePathNameW alone accepts missing paths and can
// return the boot volume for relative paths. Use a GUID root for local drive/mount aliases.
static int32_t volume_root(const char *path, int64_t len, wchar_t *root, DWORD cap) {
    int64_t resolved_len = 0;
    int32_t rc = 0;
    char *resolved = pion_fs_ops_realpath(path, len, &resolved_len, &rc);
    if (resolved == NULL) {
        return rc;
    }
    wchar_t *wide = resolved_len < MAX_PATH ? widen(resolved, resolved_len, &rc) : widen_path(resolved, resolved_len, &rc);
    free(resolved);
    if (wide == NULL) {
        return rc;
    }
    if (!GetVolumePathNameW(wide, root, cap)) {
        rc = last_win();
    }
    free(wide);
    if (rc == 0 && is_device16(root, wcslen(root))) { // the same name a short path gives
        size_t n = wcslen(root);
        if (is_drive16(root + 4, n - 4)) {
            memmove(root, root + 4, (n - 4 + 1) * sizeof(wchar_t));
        } else if (n > 8 && wcsncmp(root + 4, L"UNC\\", 4) == 0) {
            memmove(root + 1, root + 7, (n - 7 + 1) * sizeof(wchar_t));
        }
    }
    if (rc == 0 && GetDriveTypeW(root) != DRIVE_REMOTE) {
        wchar_t guid[50];
        if (!GetVolumeNameForVolumeMountPointW(root, guid, 50)) {
            return last_win();
        }
        wcscpy(root, guid);
    }
    return rc;
}

int32_t pion_fs_ops_same_volume(const char *a, int64_t a_len, const char *b, int64_t b_len) {
    if (!path_ok(a, a_len) || !path_ok(b, b_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    const DWORD cap = 32768;
    wchar_t *roots = (wchar_t *)malloc(2 * cap * sizeof(wchar_t));
    if (roots == NULL) {
        return PION_FS_OPS_E_NOMEM;
    }
    int32_t rc = volume_root(a, a_len, roots, cap);
    if (rc == 0) {
        rc = volume_root(b, b_len, roots + cap, cap);
    }
    if (rc == 0) {
        rc = CompareStringOrdinal(roots, -1, roots + cap, -1, TRUE) == CSTR_EQUAL;
    }
    free(roots);
    return rc;
}

static int64_t file_size_h(HANDLE h) {
    LARGE_INTEGER sz;
    return GetFileSizeEx(h, &sz) ? (int64_t)sz.QuadPart : -1;
}

static int read_at(HANDLE h, uint8_t *buf, size_t want, int64_t off, size_t *got) {
    size_t tot = 0;
    while (tot < want) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t cur = (uint64_t)off + tot;
        ov.Offset = (DWORD)(cur & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(cur >> 32);
        DWORD n = 0;
        DWORD chunk = (want - tot) > 0x7FFFFFFFu ? 0x7FFFFFFFu : (DWORD)(want - tot);
        if (!ReadFile(h, buf + tot, chunk, &n, &ov)) {
            if (GetLastError() == ERROR_HANDLE_EOF) {
                break;
            }
            return 0;
        }
        if (n == 0) {
            break;
        }
        tot += n;
    }
    *got = tot;
    return 1;
}

static int write_at(HANDLE h, const uint8_t *data, size_t len, int64_t off) {
    size_t done = 0;
    while (done < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t cur = (uint64_t)off + done;
        ov.Offset = (DWORD)(cur & 0xFFFFFFFFu);
        ov.OffsetHigh = (DWORD)(cur >> 32);
        DWORD n = 0;
        DWORD chunk = (len - done) > 0x7FFFFFFFu ? 0x7FFFFFFFu : (DWORD)(len - done);
        if (!WriteFile(h, data + done, chunk, &n, &ov)) {
            return 0;
        }
        if (n == 0) {
            SetLastError(ERROR_WRITE_FAULT);
            return 0;
        }
        done += n;
    }
    return 1;
}

static int write_seq(HANDLE h, const uint8_t *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        DWORD n = 0;
        DWORD chunk = (len - done) > 0x7FFFFFFFu ? 0x7FFFFFFFu : (DWORD)(len - done);
        if (!WriteFile(h, data + done, chunk, &n, NULL)) {
            return 0;
        }
        if (n == 0) {
            SetLastError(ERROR_WRITE_FAULT);
            return 0;
        }
        done += n;
    }
    return 1;
}

void *pion_fs_ops_read_file(const char *path, int64_t path_len, int64_t max_bytes, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (max_bytes < 0 || (uint64_t)max_bytes > (uint64_t)SIZE_MAX / 2) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        set32(out_status, w_st);
        return NULL;
    }
    HANDLE h = CreateFileW(w, GENERIC_READ, SH_ALL, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        set32(out_status, last_win());
        return NULL;
    }
    int32_t rc = check_reg_h(h);
    int64_t size = rc == 0 ? file_size_h(h) : 0;
    if (rc == 0 && size < 0) {
        rc = last_win();
    }
    if (rc == 0 && size > max_bytes) {
        rc = PION_FS_OPS_E_TOO_LARGE;
    }
    if (rc != 0) {
        CloseHandle(h);
        set32(out_status, rc);
        return NULL;
    }
    // Read to end of file (a file growing while read is seen whole or refused as TooLarge, never
    // cut at the size it had when opened), the buffer growing up to max_bytes + 1.
    size_t limit = (size_t)max_bytes + 1u;
    size_t cap = (size_t)size + 1u < 64 ? 64 : (size_t)size + 1u;
    if (cap > limit) {
        cap = limit;
    }
    uint8_t *buf = (uint8_t *)malloc(cap + 1);
    if (buf == NULL) {
        CloseHandle(h);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    size_t got = 0;
    for (;;) {
        if (got == cap) {
            if (cap >= limit) {
                rc = PION_FS_OPS_E_TOO_LARGE;
                break;
            }
            size_t ncap = cap > limit / 2 ? limit : cap * 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap + 1);
            if (nb == NULL) {
                rc = PION_FS_OPS_E_NOMEM;
                break;
            }
            buf = nb;
            cap = ncap;
        }
        size_t n = 0;
        if (!read_at(h, buf + got, cap - got, (int64_t)got, &n)) {
            rc = last_win();
            break;
        }
        if (n == 0) {
            break;
        }
        got += n;
        if (got > (size_t)max_bytes) {
            rc = PION_FS_OPS_E_TOO_LARGE;
            break;
        }
    }
    CloseHandle(h);
    if (rc != 0) {
        free(buf);
        set32(out_status, rc);
        return NULL;
    }
    buf[got] = 0;
    set64(out_len, (int64_t)got);
    set32(out_status, 0);
    return buf;
}

// `<dir>\.pion-fs-<tag>.<pid>.<hex16>` as UTF-16.
static wchar_t *sibling_tmp_w(const wchar_t *w, const char *tag) {
    size_t n = wcslen(w);
    size_t cut = n;
    while (cut > 0 && w[cut - 1] != L'\\' && w[cut - 1] != L'/' && w[cut - 1] != L':') {
        cut--;
    }
    char hex[17];
    rand_hex16(hex);
    char name[96];
    snprintf(name, sizeof(name), ".pion-fs-%s.%lu.%s", tag, (unsigned long)GetCurrentProcessId(), hex);
    size_t nl = strlen(name);
    wchar_t *out = (wchar_t *)malloc((cut + nl + 1) * sizeof(wchar_t));
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, w, cut * sizeof(wchar_t));
    for (size_t i = 0; i <= nl; i++) {
        out[cut + i] = (wchar_t)(unsigned char)name[i];
    }
    return out;
}

int32_t pion_fs_ops_write_file_atomic(const char *path, int64_t path_len, const uint8_t *data, int64_t len, int32_t mode,
                                  int32_t sync_dir) {
    if (len < 0 || (len > 0 && data == NULL) || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    wchar_t *tmp = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD attrs = (mode >= 0 && (mode & 0200) == 0) ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
    for (int i = 0; i < 8 && h == INVALID_HANDLE_VALUE; i++) {
        free(tmp);
        tmp = sibling_tmp_w(w, "tmp");
        if (tmp == NULL) {
            free(w);
            return PION_FS_OPS_E_NOMEM;
        }
        h = CreateFileW(tmp, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        int32_t rc = last_win();
        free(tmp);
        free(w);
        return rc;
    }
    int32_t rc = 0;
    if (!write_seq(h, data, (size_t)len) || !FlushFileBuffers(h)) {
        rc = last_win();
    }
    CloseHandle(h);
    if (rc == 0 && attrs == FILE_ATTRIBUTE_READONLY) {
        (void)SetFileAttributesW(tmp, attrs);
    }
    if (rc == 0 && !move_retry(tmp, w, MOVEFILE_REPLACE_EXISTING | (sync_dir ? MOVEFILE_WRITE_THROUGH : 0))) {
        rc = last_win();
    }
    if (rc != 0) {
        (void)SetFileAttributesW(tmp, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileW(tmp);
    }
    free(tmp);
    free(w);
    return rc;
}

int32_t pion_fs_ops_rotate_in_place(const char *path, int64_t path_len, int64_t cap, int64_t keep) {
    if (cap < 0 || keep < 0 || path_len > 65535 - 8) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    // One handle reads the tail and truncates: the file cut is the file copied.
    HANDLE from = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, SH_ALL, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (from == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(w);
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : map_win(e);
    }
    int32_t rc = check_reg_h(from);
    int64_t size = rc == 0 ? file_size_h(from) : 0;
    if (rc == 0 && size < 0) {
        rc = last_win();
    }
    if (rc != 0 || size <= cap) {
        CloseHandle(from);
        free(w);
        return rc;
    }
    size_t wl = wcslen(w);
    // A fresh random temporary, made exclusively without following a reparse point.
    wchar_t *tmp = sibling_tmp_w(w, "rot");
    wchar_t *bak = (wchar_t *)malloc((wl + 3) * sizeof(wchar_t));
    uint8_t *buf = (uint8_t *)malloc(64 * 1024);
    HANDLE to = INVALID_HANDLE_VALUE;
    if (tmp == NULL || bak == NULL || buf == NULL) {
        rc = PION_FS_OPS_E_NOMEM;
        goto done;
    }
    memcpy(bak, w, wl * sizeof(wchar_t));
    memcpy(bak + wl, L".1", 3 * sizeof(wchar_t));
    to = CreateFileW(tmp, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW,
                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (to == INVALID_HANDLE_VALUE) {
        rc = last_win();
        goto done;
    }
    {
        int64_t at = size > keep ? size - keep : 0;
        for (int pass = 0; pass < 2 && rc == 0; pass++) {
            while (at < size) {
                size_t want = (size_t)(size - at) < 64 * 1024 ? (size_t)(size - at) : 64 * 1024;
                size_t got = 0;
                if (!read_at(from, buf, want, at, &got)) {
                    rc = last_win();
                    break;
                }
                if (got == 0) {
                    break;
                }
                if (!write_seq(to, buf, got)) {
                    rc = last_win();
                    break;
                }
                at += (int64_t)got;
            }
            int64_t ns = file_size_h(from);
            if (ns >= 0) {
                size = ns;
            }
        }
    }
    CloseHandle(to);
    to = INVALID_HANDLE_VALUE;
    if (rc == 0 && !move_retry(tmp, bak, MOVEFILE_REPLACE_EXISTING)) {
        rc = last_win();
    }
    if (rc == 0) {
        rc = set_len(from, 0);
    } else {
        (void)DeleteFileW(tmp);
    }
done:
    if (to != INVALID_HANDLE_VALUE) {
        CloseHandle(to);
        (void)DeleteFileW(tmp);
    }
    CloseHandle(from);
    free(tmp);
    free(bak);
    free(buf);
    free(w);
    return rc == 0 ? 1 : rc;
}

int32_t pion_fs_ops_clone_file(const char *from, int64_t from_len, const char *to, int64_t to_len, int32_t excl,
                           int32_t allow_copy_fallback) {
    WPATH(f, from, from_len);
    if (f == NULL) {
        return f_st;
    }
    WPATH(t, to, to_len);
    if (t == NULL) {
        free(f);
        return t_st;
    }
    int32_t rc = 0;
    // FILE_FLAG_BACKUP_SEMANTICS lets a directory source open so check_reg_h reports it as
    // IS_DIR (as on POSIX) instead of CreateFileW failing with ACCESS_DENIED.
    HANDLE src = CreateFileW(f, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                             FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (src == INVALID_HANDLE_VALUE) {
        rc = last_win();
        free(f);
        free(t);
        return rc;
    }
    rc = check_reg_h(src);
    if (rc == 0 && !excl) {
        DWORD a = GetFileAttributesW(t);
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) {
            rc = PION_FS_OPS_E_IS_DIR;
        }
    }
    // Block cloning (ReFS FSCTL_DUPLICATE_EXTENTS_TO_FILE) is not attempted: copy-on-write is
    // reported unsupported unless a byte copy is allowed.
    if (rc == 0 && !allow_copy_fallback) {
        rc = PION_FS_OPS_E_UNSUPPORTED;
    }
    if (rc != 0) {
        CloseHandle(src);
        free(f);
        free(t);
        return rc;
    }
    wchar_t *made = excl ? t : sibling_tmp_w(t, "clone");
    if (made == NULL) {
        CloseHandle(src);
        free(f);
        free(t);
        return PION_FS_OPS_E_NOMEM;
    }
    HANDLE dst = CreateFileW(made, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (dst == INVALID_HANDLE_VALUE) {
        rc = last_win();
    } else {
        uint8_t *buf = (uint8_t *)malloc(256 * 1024);
        if (buf == NULL) {
            rc = PION_FS_OPS_E_NOMEM;
        }
        int64_t at = 0;
        while (rc == 0) {
            size_t got = 0;
            if (!read_at(src, buf, 256 * 1024, at, &got)) {
                rc = last_win();
                break;
            }
            if (got == 0) {
                break;
            }
            if (!write_seq(dst, buf, got)) {
                rc = last_win();
                break;
            }
            at += (int64_t)got;
        }
        free(buf);
        CloseHandle(dst);
        if (rc == 0 && !excl && !move_retry(made, t, MOVEFILE_REPLACE_EXISTING)) {
            rc = last_win();
        }
        if (rc != 0) {
            (void)DeleteFileW(made);
        }
    }
    CloseHandle(src);
    if (made != t) {
        free(made);
    }
    free(f);
    free(t);
    return rc == 0 ? PION_FS_OPS_CLONE_COPY : rc;
}

static int32_t verify_file_win(const wchar_t *path, const BY_HANDLE_FILE_INFORMATION *want) {
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, SH_ALL, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND ? PION_FS_OPS_E_SYMLINK_LOOP : map_win(e);
    }
    BY_HANDLE_FILE_INFORMATION fi;
    int ok = GetFileInformationByHandle(h, &fi);
    DWORD ge = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok) {
        return map_win(ge);
    }
    if ((fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        fi.dwVolumeSerialNumber != want->dwVolumeSerialNumber || fi.nFileIndexHigh != want->nFileIndexHigh ||
        fi.nFileIndexLow != want->nFileIndexLow) {
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    return 0;
}

static int32_t rename_handle_noreplace_win(HANDLE h, const wchar_t *dst_path) {
    size_t dst_len = wcslen(dst_path);
    size_t name_bytes = dst_len * sizeof(wchar_t);
    size_t sz = offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
    FILE_RENAME_INFO *info = (FILE_RENAME_INFO *)calloc(1, sz);
    if (info == NULL) {
        return PION_FS_OPS_E_NOMEM;
    }
    info->ReplaceIfExists = FALSE;
    info->RootDirectory = NULL;
    info->FileNameLength = (DWORD)name_bytes;
    memcpy(info->FileName, dst_path, name_bytes);
    int32_t rc = SetFileInformationByHandle(h, FileRenameInfo, info, (DWORD)sz) ? 0 : last_win();
    free(info);
    return rc;
}

static void delete_handle_win(HANDLE h) {
    FILE_DISPOSITION_INFO disp;
    disp.DeleteFile = TRUE;
    (void)SetFileInformationByHandle(h, FileDispositionInfo, &disp, sizeof(disp));
}

int32_t pion_fs_ops_link_or_copy(const char *from, int64_t from_len, const char *to, int64_t to_len) {
    WPATH(f, from, from_len);
    if (f == NULL) {
        return f_st;
    }
    WPATH(t, to, to_len);
    if (t == NULL) {
        free(f);
        return t_st;
    }
    // Hold `src` without FILE_SHARE_DELETE so `f` cannot be unlinked or swapped while linked/copied.
    HANDLE src = CreateFileW(f, GENERIC_READ, SH_RW, NULL, OPEN_EXISTING,
                             FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (src == INVALID_HANDLE_VALUE) {
        int32_t rc = last_win();
        free(f);
        free(t);
        return rc;
    }
    int32_t rc = check_reg_h(src);
    BY_HANDLE_FILE_INFORMATION src_info;
    if (rc == 0 && !GetFileInformationByHandle(src, &src_info)) {
        rc = last_win();
    }
    if (rc != 0) {
        CloseHandle(src);
        free(f);
        free(t);
        return rc;
    }
    // Fast-path existence check before hard link / streaming copy: proceed ONLY on explicit
    // ERROR_FILE_NOT_FOUND so an unverified staging link is never created when `t` exists.
    if (GetFileAttributesW(t) != INVALID_FILE_ATTRIBUTES) {
        CloseHandle(src);
        free(f);
        free(t);
        return PION_FS_OPS_E_ALREADY_EXISTS;
    } else {
        DWORD pe = GetLastError();
        if (pe != ERROR_FILE_NOT_FOUND) {
            CloseHandle(src);
            free(f);
            free(t);
            return map_win(pe);
        }
    }
    DWORD link_err = 0;
#ifdef PION_FS_OPS_TESTING
    if (t_link_error != 0) {
        link_err = (DWORD)t_link_error;
        t_link_error = 0;
    } else
#endif
    {
        // Stage the hard link under a sibling temporary name, verify it matches `src_info`, then
        // publish atomically without replacing `t`.
        wchar_t *stage = NULL;
        int staged = 0;
        for (int attempt = 0; attempt < 8 && !staged; attempt++) {
            stage = sibling_tmp_w(t, "link");
            if (stage == NULL) {
                CloseHandle(src);
                free(f);
                free(t);
                return PION_FS_OPS_E_NOMEM;
            }
            if (CreateHardLinkW(stage, f, NULL)) {
                staged = 1;
            } else {
                link_err = GetLastError();
                free(stage);
                stage = NULL;
                if (link_err != ERROR_FILE_EXISTS && link_err != ERROR_ALREADY_EXISTS) {
                    break;
                }
            }
        }
        if (staged) {
            int32_t vrc = verify_file_win(stage, &src_info);
            if (vrc != 0) {
                // Ownership unverified: never blindly delete `stage`.
                free(stage);
                CloseHandle(src);
                free(f);
                free(t);
                return vrc;
            }
            // Release `src` (which was held without FILE_SHARE_DELETE during CreateHardLinkW)
            // before renaming `stage`, so NTFS does not reject MoveFileExW with sharing violation.
            CloseHandle(src);
            int32_t prc = move_retry(stage, t, 0) ? 0 : last_win();
            if (prc != 0 && verify_file_win(stage, &src_info) == 0) {
                (void)DeleteFileW(stage);
            }
            free(stage);
            free(f);
            free(t);
            return prc == 0 ? PION_FS_OPS_LINK_HARD : prc;
        }
    }
    if (!link_fallback_win((uint32_t)link_err)) {
        CloseHandle(src);
        free(f);
        free(t);
        return map_win(link_err);
    }
    wchar_t *tc = NULL;
    HANDLE dst = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 8 && dst == INVALID_HANDLE_VALUE; attempt++) {
        tc = sibling_tmp_w(t, "link");
        if (tc == NULL) {
            CloseHandle(src);
            free(f);
            free(t);
            return PION_FS_OPS_E_NOMEM;
        }
        dst = CreateFileW(tc, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (dst == INVALID_HANDLE_VALUE) {
            DWORD ce = GetLastError();
            free(tc);
            tc = NULL;
            if (ce != ERROR_FILE_EXISTS && ce != ERROR_ALREADY_EXISTS) {
                CloseHandle(src);
                free(f);
                free(t);
                return map_win(ce);
            }
        }
    }
    if (dst == INVALID_HANDLE_VALUE) {
        CloseHandle(src);
        free(f);
        free(t);
        return PION_FS_OPS_E_ALREADY_EXISTS;
    }
    BY_HANDLE_FILE_INFORMATION tmp_info;
    int has_tmp_id = 0;
    if (GetFileInformationByHandle(dst, &tmp_info)) {
        has_tmp_id = 1;
    } else {
        rc = last_win();
    }
    uint8_t *buf = rc == 0 ? (uint8_t *)malloc(256 * 1024) : NULL;
    if (rc == 0 && buf == NULL) {
        rc = PION_FS_OPS_E_NOMEM;
    }
    int64_t at = 0;
    while (rc == 0) {
        size_t got = 0;
        if (!read_at(src, buf, 256 * 1024, at, &got)) {
            rc = last_win();
            break;
        }
        if (got == 0) {
            break;
        }
        if (!write_seq(dst, buf, got)) {
            rc = last_win();
            break;
        }
#ifdef PION_FS_OPS_TESTING
        if (t_link_copy_error != 0) {
            DWORD ce = (DWORD)t_link_copy_error;
            t_link_copy_error = 0;
            rc = map_win(ce);
            break;
        }
#endif
        at += (int64_t)got;
    }
    free(buf);
    CloseHandle(src);
#ifdef PION_FS_OPS_TESTING
    if (rc == 0 && t_link_before_publish != NULL) {
        void (*hook)(void) = t_link_before_publish;
        t_link_before_publish = NULL;
        hook();
    }
#endif
    // Keep `dst` open (exclusive share mode 0) across verification, no-replace rename by handle,
    // and disposition-based deletion on error so NTFS can never recycle the file index or delete a
    // replacement file.
    if (rc == 0 && has_tmp_id) {
        rc = verify_file_win(tc, &tmp_info);
        if (rc == 0) {
            rc = rename_handle_noreplace_win(dst, t);
        }
    }
    if (rc != 0) {
        delete_handle_win(dst);
    }
    CloseHandle(dst);
    free(tc);
    free(f);
    free(t);
    return rc == 0 ? PION_FS_OPS_LINK_COPY : rc;
}

// ---- root-confined walks ------------------------------------------------------------------------

typedef struct walk_w {
    HANDLE parents[PION_FS_OPS_MAX_DEPTH + 1];
    int count;
    wchar_t *full; // root\seg\...\leaf
    wchar_t *leaf; // points into `full`
} walk_w_t;

static void walk_w_free(walk_w_t *w) {
    for (int i = w->count - 1; i >= 0; i--) {
        CloseHandle(w->parents[i]);
    }
    w->count = 0;
    free(w->full);
    w->full = NULL;
}

// A directory opened no-follow and held without FILE_SHARE_DELETE (it cannot be renamed or
// removed while held).
static HANDLE open_dir_held(const wchar_t *w, int32_t *st) {
    HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, SH_RW, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *st = last_win();
        return h;
    }
    FILE_ATTRIBUTE_TAG_INFO t;
    if (!get_tag(h, &t)) {
        *st = last_win();
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if ((t.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        *st = PION_FS_OPS_E_SYMLINK_LOOP;
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if ((t.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        *st = PION_FS_OPS_E_NOT_DIR;
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static int32_t walk_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int flags, walk_w_t *w) {
    int64_t offs[PION_FS_OPS_MAX_DEPTH];
    int64_t lens[PION_FS_OPS_MAX_DEPTH];
    memset(w, 0, sizeof(*w));
    if (!path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int n = split_rel(rel, rel_len, offs, lens, (flags & WALK_DIR) != 0);
    if (n < 0) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int32_t st = 0;
    wchar_t *wr = widen_root(root, root_len, &st);
    if (wr == NULL) {
        return st;
    }
    size_t rl = wcslen(wr);
    // root + one separator + widened rel (UTF-16 units never exceed UTF-8 bytes).
    wchar_t *full = (wchar_t *)malloc((rl + (size_t)rel_len + 2) * sizeof(wchar_t));
    if (full == NULL) {
        free(wr);
        return PION_FS_OPS_E_NOMEM;
    }
    memcpy(full, wr, rl * sizeof(wchar_t));
    size_t at = rl;
    full[at] = 0;
    free(wr);
    w->full = full;
    HANDLE h = open_dir_held(full, &st);
    if (h == INVALID_HANDLE_VALUE) {
        walk_w_free(w);
        return st;
    }
    w->parents[w->count++] = h;
    for (int i = 0; i < n; i++) {
        int32_t cs = 0;
        wchar_t *seg = widen(rel + offs[i], lens[i], &cs);
        if (seg == NULL) {
            walk_w_free(w);
            return cs;
        }
        size_t sl = wcslen(seg);
        if (full[at - 1] != L'\\') { // the root of a volume ends with one
            full[at++] = L'\\';
        }
        memcpy(full + at, seg, (sl + 1) * sizeof(wchar_t));
        free(seg);
        if (i + 1 == n) {
            w->leaf = full + at;
            at += sl;
            return 0;
        }
        at += sl;
        if ((flags & WALK_MK) != 0) {
            (void)CreateDirectoryW(full, NULL);
        }
        h = open_dir_held(full, &st);
        if (h == INVALID_HANDLE_VALUE) {
            walk_w_free(w);
            return st;
        }
        w->parents[w->count++] = h;
    }
    walk_w_free(w);
    return PION_FS_OPS_E_INVALID_INPUT;
}

// Opens the walked leaf without following a reparse point; refuses one that is.
static HANDLE open_leaf(walk_w_t *w, DWORD access, DWORD share, DWORD disp, DWORD extra, int32_t *st) {
    // BACKUP_SEMANTICS opens a directory too, so check_reg_h reports IsDirectory / SymlinkLoop
    // rather than the access-denied a directory open would otherwise fail with.
    HANDLE h = CreateFileW(w->full, access, share, NULL, disp,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS | extra, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        *st = last_win();
        return h;
    }
    int32_t rc = check_reg_h(h);
    if (rc != 0) {
        CloseHandle(h);
        *st = rc;
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

void *pion_fs_ops_read_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t offset,
                         int64_t max_bytes, int32_t flags, int64_t *out_len, int64_t *out_size, int32_t *out_status) {
    (void)flags; // Windows has no owner-only mode bits to refuse on.
    set64(out_len, 0);
    set64(out_size, 0);
    if (offset < 0 || max_bytes < 0) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    HANDLE h = open_leaf(&w, GENERIC_READ, SH_ALL, OPEN_EXISTING, 0, &rc);
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        set32(out_status, rc);
        return NULL;
    }
    int64_t size = file_size_h(h);
    if (size < 0 || offset > size) {
        rc = size < 0 ? last_win() : PION_FS_OPS_E_INVALID_INPUT;
        CloseHandle(h);
        set32(out_status, rc);
        return NULL;
    }
    set64(out_size, size);
    int64_t want = size - offset < max_bytes ? size - offset : max_bytes;
    uint8_t *buf = (uint8_t *)malloc((size_t)want + 1);
    size_t got = 0;
    if (buf == NULL) {
        rc = PION_FS_OPS_E_NOMEM;
    } else if (!read_at(h, buf, (size_t)want, offset, &got)) {
        rc = last_win();
    }
    CloseHandle(h);
    if (rc != 0) {
        free(buf);
        set32(out_status, rc);
        return NULL;
    }
    buf[got] = 0;
    set64(out_len, (int64_t)got);
    set32(out_status, 0);
    return buf;
}

int32_t pion_fs_ops_write_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, const uint8_t *data,
                            int64_t len, int64_t offset, int32_t mode, int32_t truncate_end) {
    if (len < 0 || offset < 0 || (len > 0 && data == NULL) || offset > INT64_MAX - len || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int create = offset == 0; // as POSIX: never leave an empty file for a write past its end
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, create ? WALK_MK : 0, &w);
    if (rc != 0) {
        return rc == PION_FS_OPS_E_NOT_FOUND && !create ? PION_FS_OPS_E_INVALID_INPUT : rc;
    }
    HANDLE h = open_leaf(&w, GENERIC_WRITE, SH_ALL, create ? OPEN_ALWAYS : OPEN_EXISTING, 0, &rc);
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc == PION_FS_OPS_E_NOT_FOUND && !create ? PION_FS_OPS_E_INVALID_INPUT : rc;
    }
    int64_t size = file_size_h(h);
    if (size < 0) {
        rc = last_win();
    } else if (offset > size) {
        rc = PION_FS_OPS_E_INVALID_INPUT;
    } else if (!write_at(h, data, (size_t)len, offset)) {
        rc = last_win();
    } else if (truncate_end) {
        rc = set_len(h, offset + len);
    }
    CloseHandle(h);
    return rc;
}

int32_t pion_fs_ops_create_excl_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode) {
    if (mode > 07777) { // validated as on POSIX; Windows has no mode bits to set
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = open_leaf(&w, GENERIC_WRITE, SH_ALL, CREATE_NEW, 0, &rc);
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc;
    }
    CloseHandle(h);
    return 0;
}

int32_t pion_fs_ops_write_at_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                               const uint8_t *data, int64_t len, int64_t offset, int32_t sync) {
    if (len < 0 || offset < 0 || (len > 0 && data == NULL) || offset > INT64_MAX - len) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = open_leaf(&w, GENERIC_WRITE, SH_ALL, OPEN_EXISTING, 0, &rc);
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc;
    }
    if (!write_at(h, data, (size_t)len, offset) || (sync && !FlushFileBuffers(h))) {
        rc = last_win();
    }
    CloseHandle(h);
    return rc;
}

static int32_t publish_under(const char *root, int64_t root_len, const char *src, int64_t src_len, const char *dst,
                             int64_t dst_len, int replace, int32_t sync_dir) {
    walk_w_t s, d;
    int32_t rc = walk_under(root, root_len, src, src_len, 0, &s);
    if (rc != 0) {
        return rc;
    }
    rc = walk_under(root, root_len, dst, dst_len, WALK_MK, &d);
    if (rc != 0) {
        walk_w_free(&s);
        return rc;
    }
    HANDLE sh = open_leaf(&s, FILE_READ_ATTRIBUTES, SH_ALL, OPEN_EXISTING, 0, &rc);
    if (sh != INVALID_HANDLE_VALUE) {
        CloseHandle(sh);
        if (replace) {
            HANDLE dh = CreateFileW(d.full, FILE_READ_ATTRIBUTES, SH_ALL, NULL, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
            if (dh != INVALID_HANDLE_VALUE) {
                rc = check_reg_h(dh);
                CloseHandle(dh);
            }
        }
        if (rc == 0 && !move_retry(s.full, d.full,
                                   (replace ? MOVEFILE_REPLACE_EXISTING : 0) | (sync_dir ? MOVEFILE_WRITE_THROUGH : 0))) {
            rc = last_win();
        }
    }
    walk_w_free(&d);
    walk_w_free(&s);
    return rc;
}

int32_t pion_fs_ops_publish_noreplace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                        const char *dst, int64_t dst_len, int32_t sync_dir) {
    return publish_under(root, root_len, src, src_len, dst, dst_len, 0, sync_dir);
}

int32_t pion_fs_ops_publish_dir_noreplace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                               const char *dst, int64_t dst_len) {
    walk_w_t s, d;
    int32_t rc = walk_under(root, root_len, src, src_len, 0, &s);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = open_dir_held(s.full, &rc);
    if (h != INVALID_HANDLE_VALUE) {
        rc = walk_under(root, root_len, dst, dst_len, WALK_MK, &d);
        CloseHandle(h); // MoveFileExW needs delete access to the source leaf.
        if (rc == 0) {
            if (GetFileAttributesW(d.full) != INVALID_FILE_ATTRIBUTES) {
                rc = PION_FS_OPS_E_ALREADY_EXISTS;
            } else if (!MoveFileExW(s.full, d.full, 0)) {
                rc = last_win();
                if (rc == PION_FS_OPS_E_NOT_EMPTY || GetFileAttributesW(d.full) != INVALID_FILE_ATTRIBUTES) {
                    rc = PION_FS_OPS_E_ALREADY_EXISTS;
                }
            }
            walk_w_free(&d);
        }
    }
    walk_w_free(&s);
    return rc;
}

int32_t pion_fs_ops_publish_replace_under(const char *root, int64_t root_len, const char *src, int64_t src_len,
                                      const char *dst, int64_t dst_len, int32_t sync_dir) {
    return publish_under(root, root_len, src, src_len, dst, dst_len, 1, sync_dir);
}

int32_t pion_fs_ops_exchange_under(const char *root, int64_t root_len, const char *a, int64_t a_len, const char *b,
                                   int64_t b_len, int32_t sync_dir) {
    (void)sync_dir;
    walk_w_t x, y;
    int32_t rc = walk_under(root, root_len, a, a_len, 0, &x);
    if (rc != 0) {
        return rc;
    }
    rc = walk_under(root, root_len, b, b_len, 0, &y);
    if (rc != 0) {
        walk_w_free(&x);
        return rc;
    }
    HANDLE h = open_leaf(&x, FILE_READ_ATTRIBUTES, SH_ALL, OPEN_EXISTING, 0, &rc);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        h = open_leaf(&y, FILE_READ_ATTRIBUTES, SH_ALL, OPEN_EXISTING, 0, &rc);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            rc = PION_FS_OPS_E_UNSUPPORTED; // Windows has no exchange of two names
        }
    }
    walk_w_free(&y);
    walk_w_free(&x);
    return rc;
}

int32_t pion_fs_ops_write_atomic_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                   const uint8_t *data, int64_t len, int32_t mode, int32_t sync_dir) {
    if (mode > 07777) { // validated as on POSIX; Windows has no mode bits to set
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    if (len < 0 || (len > 0 && data == NULL)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE dh = CreateFileW(w.full, FILE_READ_ATTRIBUTES, SH_ALL, NULL, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (dh != INVALID_HANDLE_VALUE) {
        rc = check_reg_h(dh);
        CloseHandle(dh);
        if (rc != 0) {
            walk_w_free(&w);
            return rc;
        }
    }
    wchar_t *tmp = sibling_tmp_w(w.full, "atom");
    if (tmp == NULL) {
        walk_w_free(&w);
        return PION_FS_OPS_E_NOMEM;
    }
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        rc = last_win();
    } else {
        if (!write_seq(h, data, (size_t)len) || !FlushFileBuffers(h)) {
            rc = last_win();
        }
        CloseHandle(h);
        if (rc == 0 && !move_retry(tmp, w.full, MOVEFILE_REPLACE_EXISTING | (sync_dir ? MOVEFILE_WRITE_THROUGH : 0))) {
            rc = last_win();
        }
        if (rc != 0) {
            (void)DeleteFileW(tmp);
        }
    }
    free(tmp);
    walk_w_free(&w);
    return rc;
}

int32_t pion_fs_ops_unlink_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len) {
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    DWORD a = GetFileAttributesW(w.full);
    if (a == INVALID_FILE_ATTRIBUTES) {
        rc = last_win();
    } else if ((a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        rc = PION_FS_OPS_E_IS_DIR;
    } else if ((a & FILE_ATTRIBUTE_DIRECTORY) ? !RemoveDirectoryW(w.full) : !DeleteFileW(w.full)) {
        rc = last_win();
    }
    walk_w_free(&w);
    return rc;
}

int32_t pion_fs_ops_rmdir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len) {
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    if (rc != 0) {
        return rc;
    }
    DWORD a = GetFileAttributesW(w.full);
    if (a == INVALID_FILE_ATTRIBUTES) {
        rc = last_win();
    } else if (a & FILE_ATTRIBUTE_REPARSE_POINT) {
        rc = PION_FS_OPS_E_SYMLINK_LOOP;
    } else if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        rc = PION_FS_OPS_E_NOT_DIR;
    } else if (!RemoveDirectoryW(w.full)) {
        rc = last_win();
    }
    walk_w_free(&w);
    return rc;
}

int32_t pion_fs_ops_ensure_dir_mode_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                      int32_t mode) {
    if (mode < 0 || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK | WALK_DIR, &w);
    if (rc != 0) {
        return rc;
    }
    if (!CreateDirectoryW(w.full, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
        rc = last_win();
    } else {
        HANDLE h = open_dir_held(w.full, &rc);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
    walk_w_free(&w);
    return rc;
}

static void *read_dir_under_impl(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t sorted, int64_t *out_len, int32_t *out_status, int extended) {
    set64(out_len, 0);
    if (!path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    int32_t rc = 0;
    if (rel_len == 0 || (rel_len == 1 && rel[0] == '.')) {
        wchar_t *wr = widen_root(root, root_len, &rc);
        if (wr == NULL) {
            set32(out_status, rc);
            return NULL;
        }
        HANDLE h = open_dir_held(wr, &rc);
        void *r = NULL;
        if (h == INVALID_HANDLE_VALUE) {
            set32(out_status, rc);
        } else {
            r = list_dir_w(wr, sorted, 1, extended, out_len, out_status);
            CloseHandle(h);
        }
        free(wr);
        return r;
    }
    walk_w_t w;
    rc = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    HANDLE h = open_dir_held(w.full, &rc);
    void *r = NULL;
    if (h == INVALID_HANDLE_VALUE) {
        set32(out_status, rc);
    } else {
        r = list_dir_w(w.full, sorted, 1, extended, out_len, out_status);
        CloseHandle(h);
    }
    walk_w_free(&w);
    return r;
}

static int32_t stat_under_impl(const char *root, int64_t root_len, const char *rel, int64_t rel_len, uint8_t *out, int extended) {
    if (out == NULL || !path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int32_t rc = 0;
    if (rel_len == 0 || (rel_len == 1 && rel[0] == '.')) {
        wchar_t *wr = widen_root(root, root_len, &rc);
        if (wr == NULL) {
            return rc;
        }
        HANDLE h = open_dir_held(wr, &rc);
        free(wr);
        if (h == INVALID_HANDLE_VALUE) {
            return rc;
        }
        rc = stat_h(h, out, extended);
        CloseHandle(h);
        return rc;
    }
    walk_w_t w;
    rc = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = open_meta(w.full, 0, FILE_READ_ATTRIBUTES);
    if (h == INVALID_HANDLE_VALUE) {
        rc = last_win(); // before walk_w_free: CloseHandle / free may reset GetLastError()
    }
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc;
    }
    uint8_t rec[PION_FS_OPS_STAT_EX_SIZE];
    rc = stat_h(h, rec, extended);
    CloseHandle(h);
    if (rc != 0) {
        return rc;
    }
    int32_t kind;
    memcpy(&kind, rec, 4);
    if (is_sep(rel[rel_len - 1]) && kind != PION_FS_OPS_KIND_DIR) {
        return kind == PION_FS_OPS_KIND_LINK ? PION_FS_OPS_E_SYMLINK_LOOP : PION_FS_OPS_E_NOT_DIR;
    }
    memcpy(out, rec, extended ? PION_FS_OPS_STAT_EX_SIZE : PION_FS_OPS_STAT_SIZE);
    return 0;
}

int32_t pion_fs_ops_sync_dir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t full) {
    (void)full; // FlushFileBuffers goes through the drive's cache already
    if (!path_ok(root, root_len) || !rel_ok(rel, rel_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    memset(&w, 0, sizeof(w));
    int32_t rc = 0;
    if (rel_len == 0 || (rel_len == 1 && rel[0] == '.')) {
        w.full = widen_root(root, root_len, &rc);
    } else {
        rc = walk_under(root, root_len, rel, rel_len, WALK_DIR, &w);
    }
    if (rc != 0) {
        return rc;
    }
    // Held while it is opened again: only a handle that may write can be flushed.
    HANDLE held = open_dir_held(w.full, &rc);
    if (held != INVALID_HANDLE_VALUE) {
        HANDLE h = CreateFileW(w.full, FILE_WRITE_DATA, SH_ALL, NULL, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (h == INVALID_HANDLE_VALUE) {
            rc = last_win();
        } else {
            rc = FlushFileBuffers(h) ? 0 : last_win();
            CloseHandle(h);
        }
        CloseHandle(held);
    }
    walk_w_free(&w);
    return rc;
}

int32_t pion_fs_ops_mkdir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode,
                            int32_t recursive, int32_t sync_dir) {
    (void)sync_dir; // the filesystem's journal has it; no call asks for more
    if (mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_DIR | (recursive ? WALK_MK : 0), &w);
    if (rc != 0) {
        return rc;
    }
    if (!CreateDirectoryW(w.full, NULL)) {
        rc = last_win();
        if (rc == PION_FS_OPS_E_ALREADY_EXISTS && recursive) {
            rc = 0;
            HANDLE h = open_dir_held(w.full, &rc);
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    }
    walk_w_free(&w);
    return rc;
}

int32_t pion_fs_ops_symlink_under(const char *root, int64_t root_len, const char *target, int64_t target_len,
                              const char *rel, int64_t rel_len, int32_t is_dir, int32_t sync_dir) {
    (void)sync_dir;
    if (!path_ok(target, target_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK, &w);
    if (rc != 0) {
        return rc;
    }
    rc = symlink_w(target, target_len, w.full, is_dir);
    walk_w_free(&w);
    return rc;
}

void *pion_fs_ops_readlink_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_len,
                             int32_t *out_status) {
    set64(out_len, 0);
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    HANDLE h = open_meta(w.full, 0, 0);
    rc = h == INVALID_HANDLE_VALUE ? last_win() : 0;
    walk_w_free(&w);
    if (rc != 0) {
        set32(out_status, rc);
        return NULL;
    }
    return read_link_h(h, out_len, out_status);
}

int32_t pion_fs_ops_set_meta_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t mode,
                               int64_t mtime_ns, uint8_t *out) {
    if (out == NULL || mode < -1 || mode > 07777) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = open_meta(w.full, 0, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES);
    rc = h == INVALID_HANDLE_VALUE ? last_win() : check_reg_h(h);
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc;
    }
    int is_dir = rc == PION_FS_OPS_E_IS_DIR;
    FILE_BASIC_INFO basic;
    if (rc != 0 && !is_dir) {
        CloseHandle(h);
        return rc;
    }
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic))) {
        rc = last_win();
        CloseHandle(h);
        return rc;
    }
    DWORD attrs = basic.FileAttributes;
    if (mode >= 0 && !is_dir) { // on a directory the attribute says nothing about writing
        attrs = (mode & 0200) ? (attrs & ~(DWORD)FILE_ATTRIBUTE_READONLY) : (attrs | FILE_ATTRIBUTE_READONLY);
    }
    memset(&basic, 0, sizeof(basic)); // 0 keeps a time
    basic.LastWriteTime.QuadPart = (LONGLONG)filetime_from_unix_ns(mtime_ns);
    basic.FileAttributes = attrs == 0 ? FILE_ATTRIBUTE_NORMAL : attrs;
    uint8_t rec[PION_FS_OPS_STAT_EX_SIZE];
    rc = SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof(basic)) ? stat_h(h, rec, 1) : last_win();
    CloseHandle(h);
    if (rc == 0) {
        uint32_t got_mode;
        int64_t sec;
        int32_t nsec;
        memcpy(&got_mode, rec + 4, 4);
        memcpy(&sec, rec + 48, 8);
        memcpy(&nsec, rec + 72, 4);
        put_i64(out, (int64_t)got_mode);
        put_i64(out + 8, unix_ns_from_timespec(sec, nsec));
    }
    return rc;
}

// ---- handles ---------------------------------------------------------------------------------------

static int64_t finish_open_h(HANDLE h, int32_t kind, int64_t *out_size) {
    int32_t rc = check_reg_h(h);
    if (rc != 0) {
        CloseHandle(h);
        return rc;
    }
    int64_t size = file_size_h(h);
    if (size < 0) {
        rc = last_win();
        CloseHandle(h);
        return rc;
    }
    int64_t id = publish(h, kind, size);
    if (id < 0) {
        CloseHandle(h);
        return id;
    }
    set64(out_size, size);
    return id;
}

int64_t pion_fs_ops_open_ro(const char *path, int64_t path_len, int32_t nofollow, int64_t *out_size) {
    set64(out_size, 0);
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    HANDLE h = CreateFileW(w, GENERIC_READ, SH_ALL, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | (nofollow ? FILE_FLAG_OPEN_REPARSE_POINT : 0), NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    return finish_open_h(h, KIND_RO, out_size);
}

int64_t pion_fs_ops_open_ro_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_size) {
    set64(out_size, 0);
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, 0, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = CreateFileW(w.full, GENERIC_READ, SH_ALL, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        rc = last_win();
    }
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc;
    }
    return finish_open_h(h, KIND_RO, out_size);
}

int64_t pion_fs_ops_create_excl_open_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len,
                                       int32_t mode) {
    if (mode > 07777) { // validated as on POSIX; Windows has no mode bits to set
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    walk_w_t w;
    int32_t rc = walk_under(root, root_len, rel, rel_len, WALK_MK, &w);
    if (rc != 0) {
        return rc;
    }
    HANDLE h = CreateFileW(w.full, GENERIC_READ | GENERIC_WRITE, SH_ALL, NULL, CREATE_NEW,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        rc = last_win();
    }
    walk_w_free(&w);
    if (h == INVALID_HANDLE_VALUE) {
        return rc;
    }
    return finish_open_h(h, KIND_RW, NULL);
}

#define FILE_KINDS ((1 << KIND_RO) | (1 << KIND_RW))

int64_t pion_fs_ops_file_pread(int64_t handle, uint8_t *buf, int64_t len, int64_t offset) {
    if (len < 0 || offset < 0 || (len > 0 && buf == NULL) || offset > INT64_MAX - len) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    size_t got = 0;
    int64_t rc = (len == 0 || read_at(s->fd, buf, (size_t)len, offset, &got)) ? (int64_t)got : (int64_t)last_win();
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_pwrite(int64_t handle, const uint8_t *data, int64_t len, int64_t offset) {
    if (len < 0 || offset < 0 || (len > 0 && data == NULL) || offset > INT64_MAX - len) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    pion_fs_ops_slot_t *s = acquire(handle, 1 << KIND_RW);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int32_t rc = write_at(s->fd, data, (size_t)len, offset) ? 0 : last_win();
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_fsync(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int32_t rc = 0;
    if (s->kind == KIND_RW && !FlushFileBuffers(s->fd)) {
        rc = last_win();
    }
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_full_fsync(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    // (through a read-only handle Windows cannot flush: that is an error, never success)
    int32_t rc = FlushFileBuffers(s->fd) ? 0 : last_win();
    release(s);
    return rc;
}

int64_t pion_fs_ops_file_size(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, FILE_KINDS);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    int64_t sz = file_size_h(s->fd);
    int64_t rc = sz >= 0 ? sz : (int64_t)last_win();
    release(s);
    return rc;
}

int32_t pion_fs_ops_file_close(int64_t handle) {
    HANDLE h = INVALID_HANDLE_VALUE;
    int32_t rc = retire_handle(handle, FILE_KINDS, &h);
    if (rc != 0) {
        return rc;
    }
    return CloseHandle(h) ? 0 : last_win();
}

static int64_t lock_h(HANDLE h, DWORD flags) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    if (!LockFileEx(h, flags | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &ov)) {
        DWORD e = GetLastError();
        CloseHandle(h);
        return (e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING) ? PION_FS_OPS_E_BUSY : map_win(e);
    }
    int64_t id = publish(h, KIND_LOCK, 0);
    if (id < 0) {
        CloseHandle(h);
    }
    return id;
}

int64_t pion_fs_ops_flock_try_exclusive(const char *path, int64_t path_len, int32_t nofollow, int32_t create) {
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    HANDLE h = CreateFileW(w, GENERIC_READ | FILE_APPEND_DATA, SH_ALL, NULL, create ? OPEN_ALWAYS : OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | (nofollow ? FILE_FLAG_OPEN_REPARSE_POINT : 0), NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    if (nofollow) {
        int32_t rc = check_reg_h(h);
        if (rc != 0) {
            CloseHandle(h);
            return rc;
        }
    }
    return lock_h(h, LOCKFILE_EXCLUSIVE_LOCK);
}

int64_t pion_fs_ops_flock_try_shared(const char *path, int64_t path_len) {
    WPATH(w, path, path_len);
    if (w == NULL) {
        return w_st;
    }
    HANDLE h = CreateFileW(w, GENERIC_READ, SH_ALL, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    int32_t rc = check_reg_h(h);
    if (rc != 0) {
        CloseHandle(h);
        return rc;
    }
    return lock_h(h, 0);
}

int32_t pion_fs_ops_flock_unlock(int64_t handle) {
    HANDLE h = INVALID_HANDLE_VALUE;
    int32_t rc = retire_handle(handle, 1 << KIND_LOCK, &h);
    if (rc != 0) {
        return rc;
    }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    (void)UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov);
    return CloseHandle(h) ? 0 : last_win();
}

static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static int64_t g_qpc_freq = 1;

static BOOL CALLBACK pion_fs_ops_qpc_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpc_freq = f.QuadPart > 0 ? (int64_t)f.QuadPart : 1;
    return TRUE;
}

int64_t pion_fs_ops_monotonic_ns(void) {
    InitOnceExecuteOnce(&g_qpc_once, pion_fs_ops_qpc_init, NULL, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t q = (int64_t)now.QuadPart;
    int64_t f = g_qpc_freq;
    // Integer split keeps full precision (a double loses nanoseconds after ~104 days of uptime).
    return (q / f) * 1000000000LL + (q % f) * 1000000000LL / f;
}

int64_t pion_fs_ops_unix_time_ns(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return unix_ns_from_filetime(((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
}

// ---- user directories, environment expansion, writability probe (v0.2.0) ------------------------

// Local copies of the Known Folder IDs (no `uuid` import library).
static const GUID PION_FOLDERID_Profile = {0x5E6C858F, 0x0E22, 0x4760, {0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73}};
static const GUID PION_FOLDERID_RoamingAppData = {0x3EB685DB, 0x65F9, 0x4CF6, {0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D}};
static const GUID PION_FOLDERID_LocalAppData = {0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}};
static const GUID PION_FOLDERID_Downloads = {0x374DE290, 0x123F, 0x4565, {0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B}};

// UTF-16 `w[0..n)` without trailing separators (a drive root keeps its own) as malloc'd UTF-8.
static void *narrow_dir(const wchar_t *w, size_t n, int64_t *out_len, int32_t *st) {
    while (n > 1 && (w[n - 1] == L'\\' || w[n - 1] == L'/') && w[n - 2] != L':') {
        n--;
    }
    if (n == 0 || n > 32767) {
        *st = PION_FS_OPS_E_NOT_FOUND;
        return NULL;
    }
    void *out = narrow(w, (int)n, out_len);
    if (out == NULL) {
        *st = PION_FS_OPS_E_NOMEM;
    }
    return out;
}

static void *known_folder(const GUID *id, int64_t *out_len, int32_t *st) {
    PWSTR p = NULL;
    // KF_FLAG_DONT_VERIFY (0x4000): report the configured path without creating or checking it.
    HRESULT hr = SHGetKnownFolderPath(id, 0x00004000, NULL, &p);
    void *out = NULL;
    if (SUCCEEDED(hr) && p != NULL && p[0] != 0) {
        out = narrow_dir(p, wcslen(p), out_len, st);
    } else {
        *st = PION_FS_OPS_E_NOT_FOUND;
    }
    if (p != NULL) {
        CoTaskMemFree(p);
    }
    return out;
}

// An environment variable as malloc'd UTF-16 (buffer grown until it fits); NULL when unset/empty.
static wchar_t *env_w(const wchar_t *name) {
    DWORD cap = 260;
    for (int i = 0; i < 8; i++) {
        wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            return NULL;
        }
        DWORD n = GetEnvironmentVariableW(name, buf, cap);
        if (n == 0) {
            free(buf);
            return NULL;
        }
        if (n < cap) {
            return buf;
        }
        free(buf);
        cap = n + 1;
    }
    return NULL;
}

void *pion_fs_ops_home_dir(int64_t *out_len, int32_t *out_status) {
    int32_t st = 0;
    set64(out_len, 0);
    void *out = known_folder(&PION_FOLDERID_Profile, out_len, &st);
    if (out == NULL && st != PION_FS_OPS_E_NOMEM) {
        st = PION_FS_OPS_E_NOT_FOUND;
        wchar_t *up = env_w(L"USERPROFILE");
        if (up != NULL) {
            out = narrow_dir(up, wcslen(up), out_len, &st);
            free(up);
        } else {
            wchar_t *drive = env_w(L"HOMEDRIVE");
            wchar_t *path = env_w(L"HOMEPATH");
            if (drive != NULL && path != NULL) {
                size_t dn = wcslen(drive);
                size_t pn = wcslen(path);
                wchar_t *both = (wchar_t *)malloc((dn + pn + 1) * sizeof(wchar_t));
                if (both == NULL) {
                    st = PION_FS_OPS_E_NOMEM;
                } else {
                    memcpy(both, drive, dn * sizeof(wchar_t));
                    memcpy(both + dn, path, (pn + 1) * sizeof(wchar_t));
                    out = narrow_dir(both, dn + pn, out_len, &st);
                    free(both);
                }
            }
            free(drive);
            free(path);
        }
    }
    set32(out_status, out == NULL ? (st < 0 ? st : PION_FS_OPS_E_NOT_FOUND) : 0);
    return out;
}

void *pion_fs_ops_known_dir(int32_t which, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    set32(out_status, 0);
    int32_t st = 0;
    void *out = NULL;
    switch (which) {
    case PION_FS_OPS_DIR_HOME:
        return pion_fs_ops_home_dir(out_len, out_status);
    case PION_FS_OPS_DIR_DATA:
    case PION_FS_OPS_DIR_CONFIG:
        out = known_folder(&PION_FOLDERID_RoamingAppData, out_len, &st);
        break;
    case PION_FS_OPS_DIR_CACHE:
        out = known_folder(&PION_FOLDERID_LocalAppData, out_len, &st);
        break;
    case PION_FS_OPS_DIR_DOWNLOADS:
        out = known_folder(&PION_FOLDERID_Downloads, out_len, &st);
        break;
    case PION_FS_OPS_DIR_TEMP: {
        DWORD cap = MAX_PATH + 1;
        st = PION_FS_OPS_E_NOT_FOUND;
        for (int i = 0; i < 8 && out == NULL; i++) {
            wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
            if (buf == NULL) {
                st = PION_FS_OPS_E_NOMEM;
                break;
            }
            DWORD n = GetTempPathW(cap, buf);
            if (n == 0) {
                st = last_win();
                free(buf);
                break;
            }
            if (n < cap) {
                out = narrow_dir(buf, n, out_len, &st);
                free(buf);
                break;
            }
            free(buf);
            cap = n + 1;
        }
        break;
    }
    default:
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    set32(out_status, out == NULL ? (st < 0 ? st : PION_FS_OPS_E_NOT_FOUND) : 0);
    return out;
}

// ExpandEnvironmentStringsW into a buffer grown to the size it reports (the environment can
// change between calls, so it is retried until the expansion fits; never truncated).
void *pion_fs_ops_expand_env(const char *s, int64_t len, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    if (!rel_ok(s, len)) {
        set32(out_status, PION_FS_OPS_E_INVALID_INPUT);
        return NULL;
    }
    if (len == 0) {
        void *e = dup_bytes("", 0, out_len);
        set32(out_status, e == NULL ? PION_FS_OPS_E_NOMEM : 0);
        return e;
    }
    int32_t st = PION_FS_OPS_E_INVALID_INPUT;
    wchar_t *w = widen(s, len, &st);
    if (w == NULL) {
        set32(out_status, st);
        return NULL;
    }
    DWORD cap = (DWORD)wcslen(w) + 64u;
    void *out = NULL;
    st = PION_FS_OPS_E_OS_BASE - 1;
    for (int i = 0; i < 16; i++) {
        wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (buf == NULL) {
            st = PION_FS_OPS_E_NOMEM;
            break;
        }
        DWORD n = ExpandEnvironmentStringsW(w, buf, cap);
        if (n == 0) {
            st = last_win();
            free(buf);
            break;
        }
        if (n <= cap) { // n counts the terminating NUL
            out = narrow(buf, (int)(n - 1u), out_len);
            st = out == NULL ? PION_FS_OPS_E_NOMEM : 0;
            free(buf);
            break;
        }
        free(buf);
        if (n > (1u << 24)) {
            st = PION_FS_OPS_E_TOO_LARGE;
            break;
        }
        cap = n;
    }
    free(w);
    set32(out_status, out == NULL ? st : 0);
    return out;
}

int32_t pion_fs_ops_probe_writable(const char *dir, int64_t dir_len) {
    if (!path_ok(dir, dir_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    int32_t rc = PION_FS_OPS_E_ALREADY_EXISTS;
    for (int attempt = 0; attempt < 8; attempt++) {
        char name[32];
        char hex[17];
        rand_hex16(hex);
        snprintf(name, sizeof(name), ".pion-probe-%s", hex);
        // The directory is held (no FILE_SHARE_DELETE, reparse points refused) while the probe
        // exists; FILE_FLAG_DELETE_ON_CLOSE removes the probe when its only handle closes, even
        // if the process dies first.
        walk_w_t w;
        int32_t st = walk_under(dir, dir_len, name, (int64_t)strlen(name), 0, &w);
        if (st != 0) {
            return st;
        }
        HANDLE h = CreateFileW(w.full, GENERIC_WRITE | DELETE, 0, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE |
                                   FILE_FLAG_OPEN_REPARSE_POINT,
                               NULL);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            walk_w_free(&w);
            if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS) {
                continue;
            }
            return map_win(e);
        }
        rc = CloseHandle(h) ? 0 : last_win();
        walk_w_free(&w);
        break;
    }
    return rc;
}

static void os_message(int32_t os, char *buf, size_t cap);

#endif // _WIN32

int32_t pion_fs_ops_stat(const char *path, int64_t path_len, int32_t follow, uint8_t *out) {
    return stat_impl(path, path_len, follow, out, 0);
}

int32_t pion_fs_ops_stat_ex(const char *path, int64_t path_len, int32_t follow, uint8_t *out) {
    return stat_impl(path, path_len, follow, out, 1);
}

int32_t pion_fs_ops_stat_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, uint8_t *out) {
    return stat_under_impl(root, root_len, rel, rel_len, out, 0);
}

int32_t pion_fs_ops_stat_ex_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, uint8_t *out) {
    return stat_under_impl(root, root_len, rel, rel_len, out, 1);
}

void *pion_fs_ops_read_dir(const char *path, int64_t path_len, int32_t sorted, int64_t *out_len, int32_t *out_status) {
    return read_dir_impl(path, path_len, sorted, out_len, out_status, 0);
}

void *pion_fs_ops_read_dir_stat(const char *path, int64_t path_len, int32_t sorted, int64_t *out_len, int32_t *out_status) {
    return read_dir_impl(path, path_len, sorted, out_len, out_status, 1);
}

void *pion_fs_ops_read_dir_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int64_t *out_len, int32_t *out_status) {
    return read_dir_under_impl(root, root_len, rel, rel_len, 1, out_len, out_status, 0);
}

void *pion_fs_ops_read_dir_stat_under(const char *root, int64_t root_len, const char *rel, int64_t rel_len, int32_t sorted, int64_t *out_len, int32_t *out_status) {
    return read_dir_under_impl(root, root_len, rel, rel_len, sorted, out_len, out_status, 1);
}


// ---------------------------------------------------------------------------------------------
// Recursive root-confined filesystem watcher (FsWatch)
// ---------------------------------------------------------------------------------------------

#if PION_FS_OPS_HAS_WATCH
#define PION_FS_OPS_WATCH_MAX_EVENTS 16384u

typedef struct watch_ev_rec {
    int32_t kind;
    size_t path_off;
    int32_t path_len;
} watch_ev_rec_t;

typedef struct watch_buf {
    watch_ev_rec_t *items;
    size_t count;
    size_t cap;
    char *arena;
    size_t arena_len;
    size_t arena_cap;
    int overflow;
} watch_buf_t;

static void watch_buf_free(watch_buf_t *b) {
    free(b->items);
    free(b->arena);
    memset(b, 0, sizeof(*b));
}

static int watch_buf_push(watch_buf_t *b, int32_t kind, const char *rel, size_t rel_len) {
    if (b->count >= PION_FS_OPS_WATCH_MAX_EVENTS) {
        b->overflow = 1;
        return 1;
    }
    if (rel_len > (size_t)(INT32_MAX - 16) || b->arena_len > SIZE_MAX - rel_len - 1u) {
        b->overflow = 1;
        return 1;
    }
    if (b->count == b->cap) {
        size_t cap = b->cap == 0 ? 32u : b->cap * 2u;
        if (cap > PION_FS_OPS_WATCH_MAX_EVENTS) {
            cap = PION_FS_OPS_WATCH_MAX_EVENTS;
        }
        watch_ev_rec_t *n = (watch_ev_rec_t *)realloc(b->items, cap * sizeof(*n));
        if (n == NULL) {
            b->overflow = 1;
            return 0;
        }
        b->items = n;
        b->cap = cap;
    }
    if (b->arena_len + rel_len > b->arena_cap) {
        size_t cap = b->arena_cap == 0 ? 1024u : b->arena_cap;
        while (cap < b->arena_len + rel_len) {
            if (cap > SIZE_MAX / 2u) {
                b->overflow = 1;
                return 0;
            }
            cap *= 2u;
        }
        char *n = (char *)realloc(b->arena, cap);
        if (n == NULL) {
            b->overflow = 1;
            return 0;
        }
        b->arena = n;
        b->arena_cap = cap;
    }
    if (rel_len > 0) {
        memcpy(b->arena + b->arena_len, rel, rel_len);
    }
    b->items[b->count].kind = kind;
    b->items[b->count].path_off = b->arena_len;
    b->items[b->count].path_len = (int32_t)rel_len;
    b->arena_len += rel_len;
    b->count++;
    return 1;
}

static void *watch_buf_finish(watch_buf_t *b, int overflow, const uint8_t *token, size_t token_len,
                              int64_t *out_len, int32_t *out_status) {
    int ov = overflow || b->overflow;
    if (ov) {
        int has_ov = 0;
        for (size_t i = 0; i < b->count; i++) {
            if (b->items[i].kind == PION_FS_OPS_WATCH_OVERFLOW) {
                has_ov = 1;
                break;
            }
        }
        if (!has_ov && b->count < PION_FS_OPS_WATCH_MAX_EVENTS) {
            (void)watch_buf_push(b, PION_FS_OPS_WATCH_OVERFLOW, "", 0);
        }
    }
    if (token_len > (size_t)UINT32_MAX || b->count > (size_t)UINT32_MAX) {
        watch_buf_free(b);
        set64(out_len, 0);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    size_t total = PION_FS_OPS_WATCH_FRAME_HEADER + token_len;
    for (size_t i = 0; i < b->count; i++) {
        size_t rec = 8u + (size_t)b->items[i].path_len + 1u;
        if (total > SIZE_MAX - rec) {
            watch_buf_free(b);
            set64(out_len, 0);
            set32(out_status, PION_FS_OPS_E_NOMEM);
            return NULL;
        }
        total += rec;
    }
    uint8_t *out = (uint8_t *)malloc(total);
    if (out == NULL) {
        watch_buf_free(b);
        set64(out_len, 0);
        set32(out_status, PION_FS_OPS_E_NOMEM);
        return NULL;
    }
    uint32_t flags = (ov ? PION_FS_OPS_WATCH_FLAG_OVERFLOW : 0u) |
                     (token != NULL ? PION_FS_OPS_WATCH_FLAG_TOKEN : 0u);
    put_u32(out + 0, flags);
    put_u32(out + 4, (uint32_t)token_len);
    put_u32(out + 8, (uint32_t)b->count);
    size_t at = PION_FS_OPS_WATCH_FRAME_HEADER;
    if (token != NULL && token_len > 0) {
        memcpy(out + at, token, token_len);
        at += token_len;
    }
    for (size_t i = 0; i < b->count; i++) {
        watch_ev_rec_t *e = &b->items[i];
        put_i32(out + at, e->kind);
        put_i32(out + at + 4, e->path_len);
        at += 8u;
        if (e->path_len > 0) {
            memcpy(out + at, b->arena + e->path_off, (size_t)e->path_len);
            at += (size_t)e->path_len;
        }
        out[at++] = 0;
    }
    watch_buf_free(b);
    set64(out_len, (int64_t)at);
    set32(out_status, 0);
    return out;
}
#endif // PION_FS_OPS_HAS_WATCH

#if PION_FS_OPS_HAS_WATCH && !defined(_WIN32)
static int watch_make_pipe(int fds[2]) {
    if (pipe(fds) != 0) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(fds[i], F_GETFL, 0);
        int fdfl = fcntl(fds[i], F_GETFD, 0);
        if (fl < 0 || fdfl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) != 0 ||
            fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC) != 0) {
            close(fds[0]);
            close(fds[1]);
            fds[0] = -1;
            fds[1] = -1;
            return -1;
        }
    }
    return 0;
}

static void watch_pipe_signal(int wfd) {
    if (wfd < 0) {
        return;
    }
    uint8_t byte = 1;
    ssize_t r;
    do {
        r = write(wfd, &byte, 1);
    } while (r < 0 && errno == EINTR);
}

static void watch_pipe_drain(int rfd) {
    if (rfd < 0) {
        return;
    }
    uint8_t drain[64];
    for (;;) {
        ssize_t r = read(rfd, drain, sizeof(drain));
        if (r > 0) {
            continue;
        }
        if (r < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

// Monotonic / relative timed condvar wait (immune to wall-clock jumps).
#if defined(__linux__)
static void watch_cond_init(pion_fs_ops_cond_t *c) {
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        (void)pthread_cond_init(c, &attr);
        (void)pthread_condattr_destroy(&attr);
    } else {
        (void)pthread_cond_init(c, NULL);
    }
}

static void watch_cond_timedwait_ns(pion_fs_ops_cond_t *c, pion_fs_ops_lock_t *l, int64_t rem_ns) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t slice = rem_ns > 1000000000LL ? 1000000000LL : rem_ns;
    if (slice < 1000LL) {
        slice = 1000LL;
    }
    ts.tv_sec += (time_t)(slice / 1000000000LL);
    ts.tv_nsec += (long)(slice % 1000000000LL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(c, l, &ts);
}
#elif defined(__APPLE__) && TARGET_OS_OSX
static void watch_cond_timedwait_ns(pion_fs_ops_cond_t *c, pion_fs_ops_lock_t *l, int64_t rem_ns) {
    int64_t slice = rem_ns > 1000000000LL ? 1000000000LL : rem_ns;
    if (slice < 1000LL) {
        slice = 1000LL;
    }
    struct timespec rel;
    rel.tv_sec = (time_t)(slice / 1000000000LL);
    rel.tv_nsec = (long)(slice % 1000000000LL);
    (void)pthread_cond_timedwait_relative_np(c, l, &rel);
}
#endif
#endif

#if PION_FS_OPS_HAS_WATCH && defined(__linux__)
// ---- Linux / Android inotify backend --------------------------------------------------------

#define WATCH_INOTIFY_MASK                                                                                             \
    (IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE | IN_ATTRIB | IN_DELETE_SELF |               \
     IN_DONT_FOLLOW | IN_EXCL_UNLINK)

typedef struct wd_slot {
    int wd;
    uint8_t state; // 0 = empty, 1 = occupied, 2 = tombstone
    char *rel;
    size_t rel_len;
} wd_slot_t;

typedef struct wd_map {
    wd_slot_t *slots;
    size_t cap;
    size_t count;
    size_t used; // occupied + tombstones
} wd_map_t;

static uint32_t wd_hash(int wd) {
    uint32_t x = (uint32_t)wd;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static void wd_map_free(wd_map_t *m) {
    if (m->slots != NULL) {
        for (size_t i = 0; i < m->cap; i++) {
            if (m->slots[i].state == 1) {
                free(m->slots[i].rel);
            }
        }
        free(m->slots);
    }
    memset(m, 0, sizeof(*m));
}

static int wd_map_rehash(wd_map_t *m, size_t new_cap) {
    wd_slot_t *ns = (wd_slot_t *)calloc(new_cap, sizeof(*ns));
    if (ns == NULL) {
        return 0;
    }
    size_t mask = new_cap - 1u;
    size_t cnt = 0;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].state == 1) {
            size_t idx = (size_t)wd_hash(m->slots[i].wd) & mask;
            while (ns[idx].state == 1) {
                idx = (idx + 1u) & mask;
            }
            ns[idx] = m->slots[i];
            cnt++;
        }
    }
    free(m->slots);
    m->slots = ns;
    m->cap = new_cap;
    m->count = cnt;
    m->used = cnt;
    return 1;
}

static const wd_slot_t *wd_map_find(const wd_map_t *m, int wd) {
    if (m->cap == 0) {
        return NULL;
    }
    size_t mask = m->cap - 1u;
    size_t idx = (size_t)wd_hash(wd) & mask;
    for (;;) {
        if (m->slots[idx].state == 0) {
            return NULL;
        }
        if (m->slots[idx].state == 1 && m->slots[idx].wd == wd) {
            return &m->slots[idx];
        }
        idx = (idx + 1u) & mask;
    }
}

static int wd_map_put(wd_map_t *m, int wd, const char *rel, size_t rel_len) {
    if (m->cap == 0 || (m->used + 1u) * 10u >= m->cap * 7u) {
        size_t ncap = m->cap == 0 ? 64u : (m->count * 2u < m->cap ? m->cap : m->cap * 2u);
        if (!wd_map_rehash(m, ncap)) {
            return 0;
        }
    }
    char *copy = (char *)malloc(rel_len + 1u);
    if (copy == NULL) {
        return 0;
    }
    if (rel_len > 0) {
        memcpy(copy, rel, rel_len);
    }
    copy[rel_len] = 0;

    size_t mask = m->cap - 1u;
    size_t idx = (size_t)wd_hash(wd) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        if (m->slots[idx].state == 0) {
            size_t dst = first_tomb != SIZE_MAX ? first_tomb : idx;
            if (m->slots[dst].state == 0) {
                m->used++;
            }
            m->slots[dst].wd = wd;
            m->slots[dst].state = 1;
            m->slots[dst].rel = copy;
            m->slots[dst].rel_len = rel_len;
            m->count++;
            return 1;
        }
        if (m->slots[idx].state == 1 && m->slots[idx].wd == wd) {
            free(m->slots[idx].rel);
            m->slots[idx].rel = copy;
            m->slots[idx].rel_len = rel_len;
            return 1;
        }
        if (m->slots[idx].state == 2 && first_tomb == SIZE_MAX) {
            first_tomb = idx;
        }
        idx = (idx + 1u) & mask;
    }
}

static void wd_map_del(wd_map_t *m, int wd) {
    if (m->cap == 0) {
        return;
    }
    size_t mask = m->cap - 1u;
    size_t idx = (size_t)wd_hash(wd) & mask;
    for (;;) {
        if (m->slots[idx].state == 0) {
            return;
        }
        if (m->slots[idx].state == 1 && m->slots[idx].wd == wd) {
            free(m->slots[idx].rel);
            m->slots[idx].rel = NULL;
            m->slots[idx].rel_len = 0;
            m->slots[idx].state = 2;
            m->count--;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

typedef struct pion_fs_watch {
    pion_fs_ops_lock_t state_lock; // guards closed, woken, poll_busy, wake_pipe, pending_overflow, pending_rescan
    pion_fs_ops_cond_t poll_cond;  // signalled when poll_busy clears or closed is set
    int ifd;
    int root_fd;
    int wake_pipe[2];
    char *root_path;
    size_t root_len;
    wd_map_t map;
    int pending_overflow;
    int pending_rescan;
#ifdef PION_FS_OPS_TESTING
    int pending_drop_subwatches;
#endif
    int poll_busy;
    int woken;
    int closed;
} pion_fs_watch_t;

static int open_dir_rel_nofollow(int root_fd, const char *rel, size_t rel_len) {
    if (rel_len == 0) {
        return fcntl(root_fd, F_DUPFD_CLOEXEC, 0);
    }
    int cur = fcntl(root_fd, F_DUPFD_CLOEXEC, 0);
    if (cur < 0) {
        return -1;
    }
    size_t i = 0;
    while (i < rel_len) {
        size_t s = i;
        while (i < rel_len && rel[i] != '/') {
            i++;
        }
        size_t l = i - s;
        if (l == 0 || l > 255u) {
            close(cur);
            return -1;
        }
        char comp[256];
        memcpy(comp, rel + s, l);
        comp[l] = 0;
        int next = retry_openat(cur, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
        close(cur);
        if (next < 0) {
            return -1;
        }
        cur = next;
        if (i < rel_len) {
            i++;
        }
    }
    return cur;
}

static void watch_linux_mark_overflow(pion_fs_watch_t *w) {
    pion_fs_ops_lock(&w->state_lock);
    w->pending_overflow = 1;
    pion_fs_ops_unlock(&w->state_lock);
}

static int32_t watch_linux_add_dir(pion_fs_watch_t *w, int dfd, const char *rel, size_t rel_len, int depth,
                                   int emit_children, watch_buf_t *out_buf) {
    size_t full_len = rel_len == 0 ? w->root_len : (w->root_len + 1u + rel_len);
    char small[512];
    char *full = full_len < sizeof(small) ? small : (char *)malloc(full_len + 1u);
    if (full == NULL) {
        watch_linux_mark_overflow(w);
        return depth == 0 ? PION_FS_OPS_E_NOMEM : 0;
    }
    memcpy(full, w->root_path, w->root_len);
    if (rel_len > 0) {
        full[w->root_len] = '/';
        memcpy(full + w->root_len + 1u, rel, rel_len);
    }
    full[full_len] = 0;

    int wd = inotify_add_watch(w->ifd, full, WATCH_INOTIFY_MASK);
    int add_err = errno;
    if (full != small) {
        free(full);
    }
    if (wd < 0) {
        if (depth == 0) {
            return map_errno(add_err);
        }
        if (add_err == ENOSPC || add_err == EMFILE || add_err == ENOMEM) {
            watch_linux_mark_overflow(w);
        }
        return 0;
    }
    if (!wd_map_put(&w->map, wd, rel, rel_len)) {
        watch_linux_mark_overflow(w);
        return depth == 0 ? PION_FS_OPS_E_NOMEM : 0;
    }
    if (depth >= PION_FS_OPS_MAX_DEPTH) {
        watch_linux_mark_overflow(w);
        return 0;
    }

    int dup_fd = fcntl(dfd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        if (errno == EMFILE || errno == ENFILE) {
            watch_linux_mark_overflow(w);
        }
        return 0;
    }
    DIR *d = fdopendir(dup_fd);
    if (d == NULL) {
        int e = errno;
        close(dup_fd);
        if (e == ENOMEM || e == EMFILE) {
            watch_linux_mark_overflow(w);
        }
        return 0;
    }
    rewinddir(d);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *nm = ent->d_name;
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) {
            continue;
        }
        size_t nlen = strlen(nm);
        size_t clen = rel_len == 0 ? nlen : (rel_len + 1u + nlen);
        char csmall[512];
        char *crel = clen < sizeof(csmall) ? csmall : (char *)malloc(clen + 1u);
        if (crel == NULL) {
            watch_linux_mark_overflow(w);
            break;
        }
        if (rel_len == 0) {
            memcpy(crel, nm, nlen);
        } else {
            memcpy(crel, rel, rel_len);
            crel[rel_len] = '/';
            memcpy(crel + rel_len + 1u, nm, nlen);
        }
        crel[clen] = 0;

        int try_dir = 1;
#ifdef DT_UNKNOWN
        if (ent->d_type != DT_UNKNOWN && ent->d_type != DT_DIR) {
            try_dir = 0;
        }
#endif
        int cfd = try_dir ? retry_openat(dfd, nm, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0) : -1;
        if (cfd >= 0) {
            if (emit_children && out_buf != NULL) {
                (void)watch_buf_push(out_buf, PION_FS_OPS_WATCH_CREATED, crel, clen);
            }
            (void)watch_linux_add_dir(w, cfd, crel, clen, depth + 1, emit_children, out_buf);
            close(cfd);
        } else if (emit_children && out_buf != NULL) {
            struct stat st;
            if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                (void)watch_buf_push(out_buf, PION_FS_OPS_WATCH_CREATED, crel, clen);
            }
        }
        if (crel != csmall) {
            free(crel);
        }
    }
    closedir(d);
    return 0;
}

static void watch_destroy_platform(pion_fs_watch_t *w) {
    if (w->ifd >= 0) {
        close(w->ifd);
    }
    if (w->root_fd >= 0) {
        close(w->root_fd);
    }
    if (w->wake_pipe[0] >= 0) {
        close(w->wake_pipe[0]);
    }
    if (w->wake_pipe[1] >= 0) {
        close(w->wake_pipe[1]);
    }
    wd_map_free(&w->map);
    free(w->root_path);
    pthread_cond_destroy(&w->poll_cond);
    pthread_mutex_destroy(&w->state_lock);
    free(w);
}

static int64_t watch_open_platform(const char *root, int64_t root_len,
                                   const uint8_t *since_token, int64_t since_token_len) {
    (void)since_token;
    int32_t st = 0;
    int rfd = open_root(root, root_len, &st);
    if (rfd < 0) {
        return st;
    }
    int64_t n = root_len;
    while (n > 1 && root[n - 1] == '/') {
        n--;
    }
    pion_fs_watch_t *w = (pion_fs_watch_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        close(rfd);
        return PION_FS_OPS_E_NOMEM;
    }
    pthread_mutex_init(&w->state_lock, NULL);
    watch_cond_init(&w->poll_cond);
    w->ifd = -1;
    w->root_fd = rfd;
    w->wake_pipe[0] = -1;
    w->wake_pipe[1] = -1;
    w->root_path = (char *)malloc((size_t)n + 1u);
    if (w->root_path == NULL) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_NOMEM;
    }
    memcpy(w->root_path, root, (size_t)n);
    w->root_path[n] = 0;
    w->root_len = (size_t)n;

    if (watch_make_pipe(w->wake_pipe) != 0) {
        int e = errno;
        watch_destroy_platform(w);
        return map_errno(e);
    }
    w->ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (w->ifd < 0) {
        int e = errno;
        watch_destroy_platform(w);
        return map_errno(e);
    }
    if (since_token_len > 0) {
        // inotify has no persistent journal across restarts: ask caller to rescan.
        w->pending_overflow = 1;
    }
    int32_t rc = watch_linux_add_dir(w, w->root_fd, "", 0, 0, 0, NULL);
    if (rc != 0) {
        watch_destroy_platform(w);
        return rc;
    }
    int64_t h = publish_watch(w);
    if (h < 0) {
        watch_destroy_platform(w);
        return h;
    }
    return h;
}

static void watch_signal_wake(pion_fs_watch_t *w, int is_close) {
    pion_fs_ops_lock(&w->state_lock);
    if (is_close) {
        w->closed = 1;
        pion_fs_ops_cond_broadcast(&w->poll_cond);
    } else {
        w->woken = 1;
    }
    watch_pipe_signal(w->wake_pipe[1]);
    pion_fs_ops_unlock(&w->state_lock);
}

static int watch_linux_poll_enter(pion_fs_watch_t *w, int32_t timeout_ms, int64_t deadline_ns) {
    pion_fs_ops_lock(&w->state_lock);
    while (w->poll_busy && !w->closed) {
        if (timeout_ms == 0) {
            pion_fs_ops_unlock(&w->state_lock);
            return 0;
        }
        if (timeout_ms > 0) {
            int64_t rem_ns = deadline_ns - pion_fs_ops_monotonic_ns();
            if (rem_ns <= 0) {
                pion_fs_ops_unlock(&w->state_lock);
                return 0;
            }
            watch_cond_timedwait_ns(&w->poll_cond, &w->state_lock, rem_ns);
        } else {
            pion_fs_ops_cond_wait(&w->poll_cond, &w->state_lock);
        }
    }
    if (w->closed) {
        pion_fs_ops_unlock(&w->state_lock);
        return -1;
    }
    w->poll_busy = 1;
    pion_fs_ops_unlock(&w->state_lock);
    return 1;
}

static void watch_linux_poll_leave(pion_fs_watch_t *w) {
    pion_fs_ops_lock(&w->state_lock);
    w->poll_busy = 0;
    pion_fs_ops_cond_broadcast(&w->poll_cond);
    pion_fs_ops_unlock(&w->state_lock);
}

static void watch_linux_drain_inotify(pion_fs_watch_t *w, watch_buf_t *out, int *out_overflow, int *out_rescan) {
    union {
        struct inotify_event ev;
        char raw[16384];
    } buf;
    for (;;) {
        ssize_t n = read(w->ifd, buf.raw, sizeof(buf.raw));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break; // EAGAIN / EWOULDBLOCK
        }
        if (n == 0) {
            break;
        }
        size_t off = 0;
        while (off + sizeof(struct inotify_event) <= (size_t)n) {
            struct inotify_event ev;
            memcpy(&ev, buf.raw + off, sizeof(ev));
            size_t step = sizeof(struct inotify_event) + (size_t)ev.len;
            if (off + step > (size_t)n) {
                break;
            }
            const char *name = ev.len > 0 ? (buf.raw + off + sizeof(struct inotify_event)) : "";
            size_t name_len = 0;
            if (ev.len > 0) {
                const void *z = memchr(name, 0, ev.len);
                name_len = z != NULL ? (size_t)((const char *)z - name) : (size_t)ev.len;
            }
            off += step;

            if ((ev.mask & IN_Q_OVERFLOW) != 0) {
                *out_overflow = 1;
                *out_rescan = 1;
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_OVERFLOW, "", 0);
                continue;
            }
            if ((ev.mask & IN_IGNORED) != 0) {
                wd_map_del(&w->map, ev.wd);
                continue;
            }
            const wd_slot_t *slot = wd_map_find(&w->map, ev.wd);
            if (slot == NULL) {
                continue;
            }
            // Copy rel_path because watch_linux_add_dir may rehash w->map.
            size_t rlen = slot->rel_len + (name_len > 0 ? (slot->rel_len > 0 ? 1u + name_len : name_len) : 0u);
            char rsmall[512];
            char *rpath = rlen < sizeof(rsmall) ? rsmall : (char *)malloc(rlen + 1u);
            if (rpath == NULL) {
                *out_overflow = 1;
                continue;
            }
            if (slot->rel_len > 0) {
                memcpy(rpath, slot->rel, slot->rel_len);
                if (name_len > 0) {
                    rpath[slot->rel_len] = '/';
                    memcpy(rpath + slot->rel_len + 1u, name, name_len);
                }
            } else if (name_len > 0) {
                memcpy(rpath, name, name_len);
            }
            rpath[rlen] = 0;

            if ((ev.mask & IN_DELETE_SELF) != 0) {
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_REMOVED, rpath, rlen);
                if (rlen == 0) {
                    *out_overflow = 1;
                }
            }
            if ((ev.mask & IN_CREATE) != 0) {
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_CREATED, rpath, rlen);
            }
            if ((ev.mask & IN_CLOSE_WRITE) != 0) {
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_MODIFIED, rpath, rlen);
            }
            if ((ev.mask & (IN_MOVED_FROM | IN_MOVED_TO)) != 0) {
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_RENAMED, rpath, rlen);
            }
            if ((ev.mask & IN_DELETE) != 0) {
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_REMOVED, rpath, rlen);
            }
            if ((ev.mask & IN_ATTRIB) != 0) {
                (void)watch_buf_push(out, PION_FS_OPS_WATCH_METADATA, rpath, rlen);
            }

            if ((ev.mask & IN_ISDIR) != 0 && (ev.mask & (IN_CREATE | IN_MOVED_TO)) != 0 && rlen > 0) {
                int sub_fd = open_dir_rel_nofollow(w->root_fd, rpath, rlen);
                if (sub_fd >= 0) {
                    (void)watch_linux_add_dir(w, sub_fd, rpath, rlen, 1, 1, out);
                    close(sub_fd);
                }
            }
            if (rpath != rsmall) {
                free(rpath);
            }
        }
        if (out->count >= PION_FS_OPS_WATCH_MAX_EVENTS) {
            break;
        }
    }
}

static void *watch_poll_platform(pion_fs_watch_t *w, int32_t timeout_ms, int64_t *out_len, int32_t *out_status) {
    int64_t deadline_ns = timeout_ms > 0 ? pion_fs_ops_monotonic_ns() + (int64_t)timeout_ms * 1000000LL : 0;
    int entered = watch_linux_poll_enter(w, timeout_ms, deadline_ns);
    if (entered < 0) {
        set64(out_len, 0);
        set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
        return NULL;
    }
    watch_buf_t out;
    memset(&out, 0, sizeof(out));
    if (entered == 0) {
        return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
    }

    int overflow = 0;
    for (;;) {
        pion_fs_ops_lock(&w->state_lock);
        int closed = w->closed;
        int woken = w->woken;
        int rescan = w->pending_rescan;
        int pend_ov = w->pending_overflow;
#ifdef PION_FS_OPS_TESTING
        int drop_sub = w->pending_drop_subwatches;
        w->pending_drop_subwatches = 0;
#endif
        w->pending_rescan = 0;
        w->pending_overflow = 0;
        if (woken) {
            w->woken = 0;
            watch_pipe_drain(w->wake_pipe[0]);
        }
        pion_fs_ops_unlock(&w->state_lock);

        if (closed) {
            watch_linux_poll_leave(w);
            watch_buf_free(&out);
            set64(out_len, 0);
            set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
            return NULL;
        }

        if (pend_ov) {
            overflow = 1;
        }
        watch_linux_drain_inotify(w, &out, &overflow, &rescan);
        if (rescan) {
#ifdef PION_FS_OPS_TESTING
            if (drop_sub && w->map.slots != NULL) {
                for (size_t i = 0; i < w->map.cap; i++) {
                    if (w->map.slots[i].state == 1 && w->map.slots[i].rel_len > 0) {
                        (void)inotify_rm_watch(w->ifd, w->map.slots[i].wd);
                        free(w->map.slots[i].rel);
                        w->map.slots[i].rel = NULL;
                        w->map.slots[i].rel_len = 0;
                        w->map.slots[i].state = 2;
                        w->map.count--;
                    }
                }
            }
#endif
            // Re-walk the root tree so subdirectories created during an IN_Q_OVERFLOW gap
            // regain active inotify watches.
            (void)watch_linux_add_dir(w, w->root_fd, "", 0, 0, 0, NULL);
        }
        pion_fs_ops_lock(&w->state_lock);
        if (w->pending_overflow) {
            overflow = 1;
            w->pending_overflow = 0;
        }
        pion_fs_ops_unlock(&w->state_lock);
        if (out.count > 0 || out.overflow || overflow || woken) {
            watch_linux_poll_leave(w);
            return watch_buf_finish(&out, overflow, NULL, 0, out_len, out_status);
        }

        int wait_ms = -1;
        if (timeout_ms == 0) {
            watch_linux_poll_leave(w);
            return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
        } else if (timeout_ms > 0) {
            int64_t rem_ns = deadline_ns - pion_fs_ops_monotonic_ns();
            if (rem_ns <= 0) {
                watch_linux_poll_leave(w);
                return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
            }
            int64_t ms = (rem_ns + 999999LL) / 1000000LL;
            wait_ms = ms > INT32_MAX ? INT32_MAX : (int)ms;
        }

        struct pollfd pfds[2];
        pfds[0].fd = w->ifd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = w->wake_pipe[0];
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;

        int pr = poll(pfds, 2, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            int e = errno;
            watch_linux_poll_leave(w);
            watch_buf_free(&out);
            set64(out_len, 0);
            set32(out_status, map_errno(e));
            return NULL;
        }
        if (pr == 0) {
            watch_linux_poll_leave(w);
            return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
        }
    }
}

#elif PION_FS_OPS_HAS_WATCH && defined(__APPLE__)
// ---- macOS FSEvents backend -----------------------------------------------------------------

#define WATCH_MACOS_TOKEN_LEN 28u

static void watch_noop_cb(void *ctx) { (void)ctx; }

typedef struct pion_fs_watch {
    pion_fs_ops_lock_t state_lock; // guards closed, woken, poll_busy, pending, pending_overflow, last_event_id, wake_pipe
    pion_fs_ops_cond_t poll_cond;  // signalled when poll_busy clears or closed is set
    int wake_pipe[2];
    FSEventStreamRef stream;
    dispatch_queue_t queue;
    char *real_root;
    size_t real_root_len;
    uint8_t vol_uuid[16];
    uint64_t last_event_id;
    watch_buf_t pending;
    int pending_overflow;
    int poll_busy;
    int woken;
    int closed;
} pion_fs_watch_t;

static void watch_put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
    }
}

static uint64_t watch_get_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (i * 8);
    }
    return v;
}

static void watch_encode_macos_token(const uint8_t vol_uuid[16], uint64_t event_id, uint8_t out[WATCH_MACOS_TOKEN_LEN]) {
    out[0] = 'F';
    out[1] = 'S';
    out[2] = 'W';
    out[3] = '1';
    memcpy(out + 4, vol_uuid, 16);
    watch_put_u64_le(out + 20, event_id);
}

static void watch_fsevents_cb(ConstFSEventStreamRef streamRef, void *clientCallBackInfo, size_t numEvents,
                              void *eventPaths, const FSEventStreamEventFlags eventFlags[],
                              const FSEventStreamEventId eventIds[]) {
    (void)streamRef;
    pion_fs_watch_t *w = (pion_fs_watch_t *)clientCallBackInfo;
    char **paths = (char **)eventPaths;

    pion_fs_ops_lock(&w->state_lock);
    if (w->closed) {
        pion_fs_ops_unlock(&w->state_lock);
        return;
    }
    int any = 0;
    for (size_t i = 0; i < numEvents; i++) {
        FSEventStreamEventFlags f = eventFlags[i];
        FSEventStreamEventId eid = eventIds[i];
        if (eid != kFSEventStreamEventIdSinceNow && (uint64_t)eid > w->last_event_id) {
            w->last_event_id = (uint64_t)eid;
        }
        if ((f & kFSEventStreamEventFlagHistoryDone) != 0) {
            continue;
        }
        if ((f & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                  kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped |
                  kFSEventStreamEventFlagRootChanged | kFSEventStreamEventFlagMount |
                  kFSEventStreamEventFlagUnmount)) != 0) {
            w->pending_overflow = 1;
            any = 1;
        }
        const char *p = paths[i];
        if (p == NULL) {
            continue;
        }
        const char *rel = NULL;
        if (w->real_root_len == 1 && w->real_root[0] == '/') {
            if (p[0] != '/') {
                continue;
            }
            rel = p + 1;
        } else {
            if (strncmp(p, w->real_root, w->real_root_len) != 0) {
                continue;
            }
            char next = p[w->real_root_len];
            if (next != '\0' && next != '/') {
                continue;
            }
            rel = p + w->real_root_len + (next == '/' ? 1 : 0);
        }
        size_t rel_len = strlen(rel);
        while (rel_len > 0 && rel[rel_len - 1] == '/') {
            rel_len--;
        }

        int emitted = 0;
        if ((f & kFSEventStreamEventFlagItemRenamed) != 0) {
            if (!watch_buf_push(&w->pending, PION_FS_OPS_WATCH_RENAMED, rel, rel_len)) {
                w->pending_overflow = 1;
            }
            emitted = 1;
        }
        if ((f & kFSEventStreamEventFlagItemCreated) != 0) {
            if (!watch_buf_push(&w->pending, PION_FS_OPS_WATCH_CREATED, rel, rel_len)) {
                w->pending_overflow = 1;
            }
            emitted = 1;
        }
        if ((f & kFSEventStreamEventFlagItemModified) != 0) {
            if (!watch_buf_push(&w->pending, PION_FS_OPS_WATCH_MODIFIED, rel, rel_len)) {
                w->pending_overflow = 1;
            }
            emitted = 1;
        }
        if ((f & kFSEventStreamEventFlagItemRemoved) != 0) {
            if (!watch_buf_push(&w->pending, PION_FS_OPS_WATCH_REMOVED, rel, rel_len)) {
                w->pending_overflow = 1;
            }
            emitted = 1;
        }
        if (!emitted && (f & (kFSEventStreamEventFlagItemInodeMetaMod | kFSEventStreamEventFlagItemChangeOwner |
                              kFSEventStreamEventFlagItemXattrMod | kFSEventStreamEventFlagItemFinderInfoMod)) != 0) {
            if (!watch_buf_push(&w->pending, PION_FS_OPS_WATCH_METADATA, rel, rel_len)) {
                w->pending_overflow = 1;
            }
            emitted = 1;
        }
        if (emitted || w->pending.overflow) {
            any = 1;
        }
    }
    if (any) {
        watch_pipe_signal(w->wake_pipe[1]);
    }
    pion_fs_ops_unlock(&w->state_lock);
}

static void watch_destroy_platform(pion_fs_watch_t *w) {
    if (w->stream != NULL) {
        FSEventStreamStop(w->stream);
        FSEventStreamInvalidate(w->stream);
        FSEventStreamRelease(w->stream);
        w->stream = NULL;
    }
    if (w->queue != NULL) {
        dispatch_sync_f(w->queue, NULL, watch_noop_cb);
        dispatch_release(w->queue);
        w->queue = NULL;
    }
    if (w->wake_pipe[0] >= 0) {
        close(w->wake_pipe[0]);
    }
    if (w->wake_pipe[1] >= 0) {
        close(w->wake_pipe[1]);
    }
    watch_buf_free(&w->pending);
    free(w->real_root);
    pthread_cond_destroy(&w->poll_cond);
    pthread_mutex_destroy(&w->state_lock);
    free(w);
}

static int64_t watch_open_platform(const char *root, int64_t root_len,
                                   const uint8_t *since_token, int64_t since_token_len) {
    int32_t st = 0;
    int dfd = open_root(root, root_len, &st);
    if (dfd < 0) {
        return st;
    }
    char real_buf[MAXPATHLEN];
    if (fcntl(dfd, F_GETPATH, real_buf) != 0) {
        int e = errno;
        close(dfd);
        return map_errno(e);
    }
    size_t rlen = strlen(real_buf);
    while (rlen > 1 && real_buf[rlen - 1] == '/') {
        rlen--;
    }
    real_buf[rlen] = 0;

    uint8_t vol_uuid[16];
    memset(vol_uuid, 0, sizeof(vol_uuid));
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    struct {
        uint32_t len;
        uint8_t uuid[16];
    } vbuf;
    memset(&vbuf, 0, sizeof(vbuf));
    if (fgetattrlist(dfd, &al, &vbuf, sizeof(vbuf), 0) == 0 && vbuf.len >= sizeof(vbuf)) {
        memcpy(vol_uuid, vbuf.uuid, 16);
    } else {
        struct stat fst;
        if (fstat(dfd, &fst) == 0) {
            uint64_t dev = (uint64_t)fst.st_dev;
            memcpy(vol_uuid, &dev, sizeof(dev));
        }
    }
    close(dfd);

    pion_fs_watch_t *w = (pion_fs_watch_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        return PION_FS_OPS_E_NOMEM;
    }
    pthread_mutex_init(&w->state_lock, NULL);
    pthread_cond_init(&w->poll_cond, NULL);
    w->wake_pipe[0] = -1;
    w->wake_pipe[1] = -1;
    memcpy(w->vol_uuid, vol_uuid, 16);
    w->real_root = (char *)malloc(rlen + 1u);
    if (w->real_root == NULL) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_NOMEM;
    }
    memcpy(w->real_root, real_buf, rlen + 1u);
    w->real_root_len = rlen;

    if (watch_make_pipe(w->wake_pipe) != 0) {
        int e = errno;
        watch_destroy_platform(w);
        return map_errno(e);
    }

    FSEventStreamEventId cur_id = FSEventsGetCurrentEventId();
    FSEventStreamEventId since_id = kFSEventStreamEventIdSinceNow;
    w->last_event_id = (uint64_t)cur_id;
    if (since_token != NULL && since_token_len > 0) {
        if ((size_t)since_token_len == WATCH_MACOS_TOKEN_LEN &&
            memcmp(since_token, "FSW1", 4) == 0 &&
            memcmp(since_token + 4, vol_uuid, 16) == 0) {
            uint64_t decoded_id = watch_get_u64_le(since_token + 20);
            if (decoded_id <= (uint64_t)cur_id) {
                since_id = (FSEventStreamEventId)decoded_id;
                w->last_event_id = decoded_id;
            } else {
                w->pending_overflow = 1;
            }
        } else {
            w->pending_overflow = 1;
        }
    }

    CFStringRef cf_path = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8 *)w->real_root,
                                                  (CFIndex)w->real_root_len, kCFStringEncodingUTF8, false);
    if (cf_path == NULL) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    const void *arr[1] = { cf_path };
    CFArrayRef cf_paths = CFArrayCreate(kCFAllocatorDefault, arr, 1, &kCFTypeArrayCallBacks);
    CFRelease(cf_path);
    if (cf_paths == NULL) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_NOMEM;
    }

    w->queue = dispatch_queue_create("pion.fs_ops.watch", DISPATCH_QUEUE_SERIAL);
    if (w->queue == NULL) {
        CFRelease(cf_paths);
        watch_destroy_platform(w);
        return PION_FS_OPS_E_NOMEM;
    }

    FSEventStreamContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.info = w;
    FSEventStreamCreateFlags flags =
        kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot;
    w->stream = FSEventStreamCreate(kCFAllocatorDefault, watch_fsevents_cb, &ctx, cf_paths, since_id, 0.01, flags);
    CFRelease(cf_paths);
    if (w->stream == NULL) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_OS_BASE - 5;
    }
    FSEventStreamSetDispatchQueue(w->stream, w->queue);
    if (!FSEventStreamStart(w->stream)) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_OS_BASE - 5;
    }

    int64_t h = publish_watch(w);
    if (h < 0) {
        watch_destroy_platform(w);
        return h;
    }
    return h;
}

static void watch_signal_wake(pion_fs_watch_t *w, int is_close) {
    pion_fs_ops_lock(&w->state_lock);
    if (is_close) {
        w->closed = 1;
        pion_fs_ops_cond_broadcast(&w->poll_cond);
    } else {
        w->woken = 1;
    }
    watch_pipe_signal(w->wake_pipe[1]);
    pion_fs_ops_unlock(&w->state_lock);
}

static int watch_macos_poll_enter(pion_fs_watch_t *w, int32_t timeout_ms, int64_t deadline_ns) {
    pion_fs_ops_lock(&w->state_lock);
    while (w->poll_busy && !w->closed) {
        if (timeout_ms == 0) {
            pion_fs_ops_unlock(&w->state_lock);
            return 0;
        }
        if (timeout_ms > 0) {
            int64_t rem_ns = deadline_ns - pion_fs_ops_monotonic_ns();
            if (rem_ns <= 0) {
                pion_fs_ops_unlock(&w->state_lock);
                return 0;
            }
            watch_cond_timedwait_ns(&w->poll_cond, &w->state_lock, rem_ns);
        } else {
            pion_fs_ops_cond_wait(&w->poll_cond, &w->state_lock);
        }
    }
    if (w->closed) {
        pion_fs_ops_unlock(&w->state_lock);
        return -1;
    }
    w->poll_busy = 1;
    pion_fs_ops_unlock(&w->state_lock);
    return 1;
}

static void watch_macos_poll_leave(pion_fs_watch_t *w) {
    pion_fs_ops_lock(&w->state_lock);
    w->poll_busy = 0;
    pion_fs_ops_cond_broadcast(&w->poll_cond);
    pion_fs_ops_unlock(&w->state_lock);
}

static void *watch_poll_platform(pion_fs_watch_t *w, int32_t timeout_ms, int64_t *out_len, int32_t *out_status) {
    int64_t deadline_ns = timeout_ms > 0 ? pion_fs_ops_monotonic_ns() + (int64_t)timeout_ms * 1000000LL : 0;
    int entered = watch_macos_poll_enter(w, timeout_ms, deadline_ns);
    if (entered < 0) {
        set64(out_len, 0);
        set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
        return NULL;
    }
    if (entered == 0) {
        // Another poll() holds ownership: return an empty batch without advancing next_token.
        watch_buf_t empty;
        memset(&empty, 0, sizeof(empty));
        return watch_buf_finish(&empty, 0, NULL, 0, out_len, out_status);
    }

    for (;;) {
        pion_fs_ops_lock(&w->state_lock);
        int closed = w->closed;
        int woken = w->woken;
        int has_work = w->pending.count > 0 || w->pending.overflow || w->pending_overflow || woken;
        if (closed) {
            w->poll_busy = 0;
            pion_fs_ops_cond_broadcast(&w->poll_cond);
            pion_fs_ops_unlock(&w->state_lock);
            set64(out_len, 0);
            set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
            return NULL;
        }
        if (has_work) {
            watch_buf_t out = w->pending;
            memset(&w->pending, 0, sizeof(w->pending));
            int ov = w->pending_overflow;
            w->pending_overflow = 0;
            w->woken = 0;
            watch_pipe_drain(w->wake_pipe[0]);
            uint8_t tok[WATCH_MACOS_TOKEN_LEN];
            watch_encode_macos_token(w->vol_uuid, w->last_event_id, tok);
            w->poll_busy = 0;
            pion_fs_ops_cond_broadcast(&w->poll_cond);
            pion_fs_ops_unlock(&w->state_lock);
            return watch_buf_finish(&out, ov, tok, WATCH_MACOS_TOKEN_LEN, out_len, out_status);
        }

        int wait_ms = -1;
        int timed_out = 0;
        if (timeout_ms == 0) {
            timed_out = 1;
        } else if (timeout_ms > 0) {
            int64_t rem_ns = deadline_ns - pion_fs_ops_monotonic_ns();
            if (rem_ns <= 0) {
                timed_out = 1;
            } else {
                int64_t ms = (rem_ns + 999999LL) / 1000000LL;
                wait_ms = ms > INT32_MAX ? INT32_MAX : (int)ms;
            }
        }
        if (timed_out) {
            // Queue is verified empty under state_lock, so last_event_id cannot skip any pending event.
            uint8_t tok[WATCH_MACOS_TOKEN_LEN];
            watch_encode_macos_token(w->vol_uuid, w->last_event_id, tok);
            w->poll_busy = 0;
            pion_fs_ops_cond_broadcast(&w->poll_cond);
            pion_fs_ops_unlock(&w->state_lock);
            watch_buf_t empty;
            memset(&empty, 0, sizeof(empty));
            return watch_buf_finish(&empty, 0, tok, WATCH_MACOS_TOKEN_LEN, out_len, out_status);
        }
        pion_fs_ops_unlock(&w->state_lock);

        struct pollfd pfd;
        pfd.fd = w->wake_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            int e = errno;
            watch_macos_poll_leave(w);
            set64(out_len, 0);
            set32(out_status, map_errno(e));
            return NULL;
        }
        // On pr == 0 (timeout) or pr > 0, loop back to re-check pending/overflow/closed under state_lock.
    }
}

#elif PION_FS_OPS_HAS_WATCH && defined(_WIN32)
// ---- Windows ReadDirectoryChangesW backend --------------------------------------------------

#define WATCH_WIN_BUF_CAP 65536u
#define WATCH_WIN_FILTER                                                                                               \
    (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE |                            \
     FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES)

typedef struct pion_fs_watch {
    pion_fs_ops_lock_t state_lock; // guards closed, woken, poll_busy, wake_event, pending_overflow
    pion_fs_ops_cond_t poll_cond;  // signalled when poll_busy clears or closed is set
    HANDLE dir_h;
    HANDLE io_event;
    HANDLE wake_event;
    OVERLAPPED ov;
    uint8_t *buf;
    DWORD buf_cap;
    int io_pending;
    int pending_overflow;
    int poll_busy;
    int woken;
    int closed;
} pion_fs_watch_t;

static int32_t watch_win_arm(pion_fs_watch_t *w, int *out_overflow) {
    memset(&w->ov, 0, sizeof(w->ov));
    w->ov.hEvent = w->io_event;
    ResetEvent(w->io_event);
    BOOL ok = ReadDirectoryChangesW(w->dir_h, w->buf, w->buf_cap, TRUE, WATCH_WIN_FILTER, NULL, &w->ov, NULL);
    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            if (err == ERROR_NOTIFY_ENUM_DIR) {
                *out_overflow = 1;
                return 0;
            }
            return map_win(err);
        }
    }
    w->io_pending = 1;
    return 0;
}

static void watch_destroy_platform(pion_fs_watch_t *w) {
    if (w->dir_h != INVALID_HANDLE_VALUE) {
        if (w->io_pending) {
            (void)CancelIoEx(w->dir_h, &w->ov);
            DWORD dummy = 0;
            (void)GetOverlappedResult(w->dir_h, &w->ov, &dummy, TRUE);
            w->io_pending = 0;
        }
        CloseHandle(w->dir_h);
    }
    if (w->io_event != NULL) {
        CloseHandle(w->io_event);
    }
    if (w->wake_event != NULL) {
        CloseHandle(w->wake_event);
    }
    free(w->buf);
    free(w);
}

static int64_t watch_open_platform(const char *root, int64_t root_len,
                                   const uint8_t *since_token, int64_t since_token_len) {
    (void)since_token;
    int32_t st = 0;
    wchar_t *wr = widen_root(root, root_len, &st);
    if (wr == NULL) {
        return st;
    }
    HANDLE dh = CreateFileW(wr, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, SH_ALL, NULL, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OVERLAPPED, NULL);
    free(wr);
    if (dh == INVALID_HANDLE_VALUE) {
        return last_win();
    }
    FILE_ATTRIBUTE_TAG_INFO tag;
    if (!get_tag(dh, &tag)) {
        int32_t err = last_win();
        CloseHandle(dh);
        return err;
    }
    if ((tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(dh);
        return PION_FS_OPS_E_SYMLINK_LOOP;
    }
    if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        CloseHandle(dh);
        return PION_FS_OPS_E_NOT_DIR;
    }

    pion_fs_watch_t *w = (pion_fs_watch_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        CloseHandle(dh);
        return PION_FS_OPS_E_NOMEM;
    }
    InitializeSRWLock(&w->state_lock);
    InitializeConditionVariable(&w->poll_cond);
    w->dir_h = dh;
    w->buf_cap = WATCH_WIN_BUF_CAP;
    w->buf = (uint8_t *)malloc(w->buf_cap);
    w->io_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    w->wake_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (w->buf == NULL || w->io_event == NULL || w->wake_event == NULL) {
        watch_destroy_platform(w);
        return PION_FS_OPS_E_NOMEM;
    }
    if (since_token_len > 0) {
        w->pending_overflow = 1;
    }
    int ov = 0;
    int32_t rc = watch_win_arm(w, &ov);
    if (rc != 0) {
        watch_destroy_platform(w);
        return rc;
    }
    if (ov) {
        w->pending_overflow = 1;
    }
    int64_t h = publish_watch(w);
    if (h < 0) {
        watch_destroy_platform(w);
        return h;
    }
    return h;
}

static void watch_signal_wake(pion_fs_watch_t *w, int is_close) {
    pion_fs_ops_lock(&w->state_lock);
    if (is_close) {
        w->closed = 1;
        pion_fs_ops_cond_broadcast(&w->poll_cond);
    } else {
        w->woken = 1;
    }
    SetEvent(w->wake_event);
    pion_fs_ops_unlock(&w->state_lock);
    if (is_close) {
        // Cancel all pending I/O on dir_h without reading w->ov outside poll ownership.
        (void)CancelIoEx(w->dir_h, NULL);
    }
}

static int watch_win_poll_enter(pion_fs_watch_t *w, int32_t timeout_ms, int64_t deadline_ns) {
    pion_fs_ops_lock(&w->state_lock);
    while (w->poll_busy && !w->closed) {
        if (timeout_ms == 0) {
            pion_fs_ops_unlock(&w->state_lock);
            return 0;
        }
        if (timeout_ms > 0) {
            int64_t rem_ns = deadline_ns - pion_fs_ops_monotonic_ns();
            if (rem_ns <= 0) {
                pion_fs_ops_unlock(&w->state_lock);
                return 0;
            }
            int64_t ms = (rem_ns + 999999LL) / 1000000LL;
            DWORD dms = ms > 0x7FFFFFFFLL ? 0x7FFFFFFFu : (DWORD)ms;
            SleepConditionVariableSRW(&w->poll_cond, &w->state_lock, dms, 0);
        } else {
            pion_fs_ops_cond_wait(&w->poll_cond, &w->state_lock);
        }
    }
    if (w->closed) {
        pion_fs_ops_unlock(&w->state_lock);
        return -1;
    }
    w->poll_busy = 1;
    pion_fs_ops_unlock(&w->state_lock);
    return 1;
}

static void watch_win_poll_leave(pion_fs_watch_t *w) {
    pion_fs_ops_lock(&w->state_lock);
    w->poll_busy = 0;
    pion_fs_ops_cond_broadcast(&w->poll_cond);
    pion_fs_ops_unlock(&w->state_lock);
}

static void *watch_poll_platform(pion_fs_watch_t *w, int32_t timeout_ms, int64_t *out_len, int32_t *out_status) {
    int64_t deadline_ns = timeout_ms > 0 ? pion_fs_ops_monotonic_ns() + (int64_t)timeout_ms * 1000000LL : 0;
    int entered = watch_win_poll_enter(w, timeout_ms, deadline_ns);
    if (entered < 0) {
        set64(out_len, 0);
        set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
        return NULL;
    }
    watch_buf_t out;
    memset(&out, 0, sizeof(out));
    if (entered == 0) {
        return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
    }
    int overflow = 0;

    pion_fs_ops_lock(&w->state_lock);
    int closed = w->closed;
    int woken = w->woken;
    int pend_ov = w->pending_overflow;
    w->pending_overflow = 0;
    if (woken) {
        w->woken = 0;
        ResetEvent(w->wake_event);
    }
    pion_fs_ops_unlock(&w->state_lock);

    if (closed) {
        watch_win_poll_leave(w);
        set64(out_len, 0);
        set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
        return NULL;
    }
    if (pend_ov) {
        overflow = 1;
    }
    if (overflow || woken) {
        watch_win_poll_leave(w);
        return watch_buf_finish(&out, overflow, NULL, 0, out_len, out_status);
    }
    if (!w->io_pending) {
        int32_t rc = watch_win_arm(w, &overflow);
        if (rc != 0) {
            watch_win_poll_leave(w);
            set64(out_len, 0);
            set32(out_status, rc);
            return NULL;
        }
        if (overflow) {
            watch_win_poll_leave(w);
            return watch_buf_finish(&out, 1, NULL, 0, out_len, out_status);
        }
    }

    DWORD wait_ms = INFINITE;
    if (timeout_ms == 0) {
        wait_ms = 0;
    } else if (timeout_ms > 0) {
        int64_t rem_ns = deadline_ns - pion_fs_ops_monotonic_ns();
        if (rem_ns <= 0) {
            wait_ms = 0;
        } else {
            int64_t ms = (rem_ns + 999999LL) / 1000000LL;
            wait_ms = ms > 0x7FFFFFFFLL ? 0x7FFFFFFFu : (DWORD)ms;
        }
    }

    HANDLE handles[2] = { w->io_event, w->wake_event };
    DWORD wr = WaitForMultipleObjects(2, handles, FALSE, wait_ms);
    if (wr == WAIT_TIMEOUT) {
        watch_win_poll_leave(w);
        return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
    }
    if (wr == WAIT_OBJECT_0 + 1) {
        pion_fs_ops_lock(&w->state_lock);
        closed = w->closed;
        w->woken = 0;
        ResetEvent(w->wake_event);
        pion_fs_ops_unlock(&w->state_lock);
        watch_win_poll_leave(w);
        if (closed) {
            set64(out_len, 0);
            set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
            return NULL;
        }
        return watch_buf_finish(&out, 0, NULL, 0, out_len, out_status);
    }
    if (wr != WAIT_OBJECT_0) {
        int32_t err = last_win();
        watch_win_poll_leave(w);
        set64(out_len, 0);
        set32(out_status, err);
        return NULL;
    }

    DWORD bytes = 0;
    BOOL ok = GetOverlappedResult(w->dir_h, &w->ov, &bytes, FALSE);
    DWORD err = ok ? 0 : GetLastError();
    w->io_pending = 0;
    ResetEvent(w->io_event);
    if (!ok) {
        if (err == ERROR_OPERATION_ABORTED) {
            pion_fs_ops_lock(&w->state_lock);
            closed = w->closed;
            pion_fs_ops_unlock(&w->state_lock);
            watch_win_poll_leave(w);
            set64(out_len, 0);
            set32(out_status, closed ? PION_FS_OPS_E_BAD_HANDLE : map_win(err));
            return NULL;
        }
        if (err == ERROR_NOTIFY_ENUM_DIR) {
            overflow = 1;
        } else {
            watch_win_poll_leave(w);
            set64(out_len, 0);
            set32(out_status, map_win(err));
            return NULL;
        }
    } else if (bytes == 0) {
        overflow = 1;
    } else {
        DWORD off = 0;
        while (off + 12u <= bytes) {
            DWORD next_off = 0, action = 0, name_bytes = 0;
            memcpy(&next_off, w->buf + off + 0, 4);
            memcpy(&action, w->buf + off + 4, 4);
            memcpy(&name_bytes, w->buf + off + 8, 4);
            if ((name_bytes & 1u) != 0 || name_bytes > bytes - off - 12u) {
                break;
            }
            int wlen = (int)(name_bytes / 2u);
            wchar_t wsmall[260];
            wchar_t *wname = wlen < 260 ? wsmall : (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
            if (wname != NULL) {
                if (name_bytes > 0) {
                    memcpy(wname, w->buf + off + 12u, name_bytes);
                }
                int64_t ulen = 0;
                char *utf8 = narrow(wname, wlen, &ulen);
                if (wname != wsmall) {
                    free(wname);
                }
                if (utf8 != NULL) {
                    for (int64_t j = 0; j < ulen; j++) {
                        if (utf8[j] == '\\') {
                            utf8[j] = '/';
                        }
                    }
                    int32_t kind = PION_FS_OPS_WATCH_MODIFIED;
                    if (action == FILE_ACTION_ADDED) {
                        kind = PION_FS_OPS_WATCH_CREATED;
                    } else if (action == FILE_ACTION_REMOVED) {
                        kind = PION_FS_OPS_WATCH_REMOVED;
                    } else if (action == FILE_ACTION_RENAMED_OLD_NAME || action == FILE_ACTION_RENAMED_NEW_NAME) {
                        kind = PION_FS_OPS_WATCH_RENAMED;
                    }
                    (void)watch_buf_push(&out, kind, utf8, (size_t)ulen);
                    free(utf8);
                } else {
                    overflow = 1;
                }
            } else {
                overflow = 1;
            }
            if (next_off == 0 || next_off > bytes - off) {
                break;
            }
            off += next_off;
        }
    }

    pion_fs_ops_lock(&w->state_lock);
    closed = w->closed;
    pion_fs_ops_unlock(&w->state_lock);
    if (!closed) {
        int re_ov = 0;
        int32_t rc = watch_win_arm(w, &re_ov);
        if (rc != 0 || re_ov) {
            pion_fs_ops_lock(&w->state_lock);
            w->pending_overflow = 1;
            pion_fs_ops_unlock(&w->state_lock);
        }
    }
    watch_win_poll_leave(w);
    return watch_buf_finish(&out, overflow, NULL, 0, out_len, out_status);
}

#else
// ---- Fallback (iOS / other POSIX without inotify or FSEvents) -------------------------------
// Opening says PION_FS_OPS_E_UNSUPPORTED, so no handle of this kind ever exists here.

typedef struct pion_fs_watch {
    int dummy;
} pion_fs_watch_t;

static void watch_destroy_platform(pion_fs_watch_t *w) { free(w); }

static int64_t watch_open_platform(const char *root, int64_t root_len,
                                   const uint8_t *since_token, int64_t since_token_len) {
    (void)root;
    (void)root_len;
    (void)since_token;
    (void)since_token_len;
    return PION_FS_OPS_E_UNSUPPORTED;
}

static void watch_signal_wake(pion_fs_watch_t *w, int is_close) {
    (void)w;
    (void)is_close;
}

static void *watch_poll_platform(pion_fs_watch_t *w, int32_t timeout_ms, int64_t *out_len, int32_t *out_status) {
    (void)w;
    (void)timeout_ms;
    set64(out_len, 0);
    set32(out_status, PION_FS_OPS_E_UNSUPPORTED);
    return NULL;
}

#endif

int64_t pion_fs_ops_watch_open(const char *root, int64_t root_len,
                               const uint8_t *since_token, int64_t since_token_len) {
    if (!path_ok(root, root_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    if (since_token_len < 0 || (since_token_len > 0 && since_token == NULL)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
    return watch_open_platform(root, root_len, since_token, since_token_len);
}

void *pion_fs_ops_watch_poll(int64_t handle, int32_t timeout_ms, int64_t *out_len, int32_t *out_status) {
    set64(out_len, 0);
    pion_fs_ops_slot_t *s = acquire(handle, 1 << KIND_WATCH);
    if (s == NULL) {
        set32(out_status, PION_FS_OPS_E_BAD_HANDLE);
        return NULL;
    }
    pion_fs_watch_t *w = (pion_fs_watch_t *)s->watch;
    void *res = watch_poll_platform(w, timeout_ms, out_len, out_status);
    release(s);
    return res;
}

int32_t pion_fs_ops_watch_wake(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, 1 << KIND_WATCH);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    pion_fs_watch_t *w = (pion_fs_watch_t *)s->watch;
    watch_signal_wake(w, 0);
    release(s);
    return 0;
}

int32_t pion_fs_ops_watch_close(int64_t handle) {
    uint32_t idx = 0;
    uint64_t gen = 0;
    if (!decode_handle(handle, &idx, &gen)) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
    pion_fs_ops_slot_t *s = &g_slots[idx];
    pion_fs_ops_lock(&g_table_lock);
    uint64_t st = a_load64(&s->state);
    for (;;) {
        if (!s->in_use || (st >> PION_FS_OPS_ST_GEN_SHIFT) != gen) {
            // Already closed (idempotent) or unissued generation.
            pion_fs_ops_unlock(&g_table_lock);
            return 0;
        }
        if (s->kind != KIND_WATCH) {
            pion_fs_ops_unlock(&g_table_lock);
            return PION_FS_OPS_E_BAD_HANDLE;
        }
        if ((st & PION_FS_OPS_ST_CLOSING) != 0) {
            // Another thread is closing this handle: wait until teardown completes.
            while (s->in_use && (a_load64(&s->state) >> PION_FS_OPS_ST_GEN_SHIFT) == gen) {
                pion_fs_ops_cond_wait(&g_table_cond, &g_table_lock);
            }
            pion_fs_ops_unlock(&g_table_lock);
            return 0;
        }
        if (a_cas64(&s->state, &st, st | PION_FS_OPS_ST_CLOSING)) {
            break;
        }
    }
    pion_fs_watch_t *w = (pion_fs_watch_t *)s->watch;
    pion_fs_ops_unlock(&g_table_lock);

    // Signal outside g_table_lock so we never nest w->state_lock inside g_table_lock.
    watch_signal_wake(w, 1);

    pion_fs_ops_lock(&g_table_lock);
    while ((a_load64(&s->state) & PION_FS_OPS_ST_INFLIGHT) != 0) {
        pion_fs_ops_cond_wait(&g_table_cond, &g_table_lock);
    }
    s->watch = NULL;
    s->in_use = 0;
    if (gen >= PION_FS_OPS_MAX_GEN) {
        s->retired = 1;
    } else if (idx < g_free_hint) {
        g_free_hint = idx;
    }
    pion_fs_ops_cond_broadcast(&g_table_cond);
    pion_fs_ops_unlock(&g_table_lock);

    watch_destroy_platform(w);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
static void os_message(int32_t os, char *buf, size_t cap) {
    char sys[200];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)os, 0, sys,
                             (DWORD)sizeof(sys), NULL);
    while (n > 0 && (sys[n - 1] == '\n' || sys[n - 1] == '\r' || sys[n - 1] == ' ' || sys[n - 1] == '.')) {
        n--;
    }
    sys[n] = 0;
    snprintf(buf, cap, "%s (os error %ld)", n > 0 ? sys : "unknown error", (long)os);
}
#else
static const char *strerror_gnu(char *r, char *buf) { return r != NULL ? r : buf; }
static const char *strerror_xsi(int r, char *buf) { return (r == 0 && buf[0] != '\0') ? buf : "unknown error"; }
static void os_message(int32_t os, char *buf, size_t cap) {
    char sys[200];
    sys[0] = 0;
    // Thread-safe strerror_r: _Generic picks the GNU (char *) or XSI (int) variant.
    const char *text = _Generic(strerror_r(os, sys, sizeof(sys)), char *: strerror_gnu, int: strerror_xsi)(
        strerror_r(os, sys, sizeof(sys)), sys);
    snprintf(buf, cap, "%s (os error %d)", text, (int)os);
}
#endif

void *pion_fs_ops_strerror(int32_t code, int64_t *out_len) {
    char tmp[256];
    const char *msg = NULL;
    switch (code) {
    case 0:
        msg = "ok";
        break;
    case PION_FS_OPS_E_BUSY:
        msg = "file or lock is in use elsewhere";
        break;
    case PION_FS_OPS_E_NOT_FOUND:
        msg = "no such file or directory";
        break;
    case PION_FS_OPS_E_PERMISSION:
        msg = "permission denied";
        break;
    case PION_FS_OPS_E_IS_DIR:
        msg = "is a directory";
        break;
    case PION_FS_OPS_E_SYMLINK_LOOP:
        msg = "symbolic link refused (no-follow) or too many levels of links";
        break;
    case PION_FS_OPS_E_INVALID_INPUT:
        msg = "invalid argument";
        break;
    case PION_FS_OPS_E_ALREADY_EXISTS:
        msg = "file already exists";
        break;
    case PION_FS_OPS_E_UNSUPPORTED:
        msg = "operation not supported on this platform or filesystem";
        break;
    case PION_FS_OPS_E_BAD_HANDLE:
        msg = "invalid or closed file handle";
        break;
    case PION_FS_OPS_E_NOMEM:
        msg = "out of memory";
        break;
    case PION_FS_OPS_E_TABLE_FULL:
        msg = "file handle table is full";
        break;
    case PION_FS_OPS_E_NOT_REGULAR:
        msg = "not a regular file";
        break;
    case PION_FS_OPS_E_NOT_EMPTY:
        msg = "directory not empty";
        break;
    case PION_FS_OPS_E_TOO_LARGE:
        msg = "file is larger than the read limit";
        break;
    case PION_FS_OPS_E_NOT_DIR:
        msg = "not a directory";
        break;
    default:
        if (code <= PION_FS_OPS_E_OS_BASE) {
            os_message(PION_FS_OPS_E_OS_BASE - code, tmp, sizeof(tmp));
        } else {
            snprintf(tmp, sizeof(tmp), "unknown status %d", (int)code);
        }
        msg = tmp;
    }
    size_t len = strlen(msg);
    return dup_bytes(msg, len, out_len);
}

int32_t pion_fs_ops_is_cross_device_status(int32_t status) {
    if (status > PION_FS_OPS_E_OS_BASE) {
        return 0;
    }
    int64_t code = (int64_t)PION_FS_OPS_E_OS_BASE - (int64_t)status;
#if defined(_WIN32)
    return (code >= 0 && code <= (int64_t)UINT32_MAX) ? is_cross_device_win((uint32_t)code) : 0;
#else
    return code == (int64_t)EXDEV ? 1 : 0;
#endif
}

void pion_fs_ops_free(void *ptr) { free(ptr); }

#ifdef PION_FS_OPS_TESTING
int64_t pion_fs_ops_test_blocks_512(int64_t bytes) { return blocks_512(bytes); }
int64_t pion_fs_ops_test_bulk_records(void) { return t_bulk_records; }
int64_t pion_fs_ops_test_unix_ns_from_timespec(int64_t sec, int64_t nsec) { return unix_ns_from_timespec(sec, nsec); }
int64_t pion_fs_ops_test_unix_ns_from_filetime(uint64_t ticks) { return unix_ns_from_filetime(ticks); }
uint64_t pion_fs_ops_test_filetime_from_unix_ns(int64_t ns) { return filetime_from_unix_ns(ns); }
int32_t pion_fs_ops_test_status_of_win(uint32_t code) { return status_of_win(code); }
int32_t pion_fs_ops_test_is_cross_device_win(uint32_t code) { return is_cross_device_win(code); }
int32_t pion_fs_ops_test_link_fallback_win(uint32_t code) { return link_fallback_win(code); }
size_t pion_fs_ops_test_verbatim_path(const uint16_t *p, size_t n, uint16_t *out) { return verbatim_path(p, n, out); }
size_t pion_fs_ops_test_root_units(const uint16_t *p, size_t n) { return root_units(p, n); }
size_t pion_fs_ops_test_trimmed_units(const uint16_t *p, size_t n) { return trimmed_units(p, n); }
int64_t pion_fs_ops_test_dir_syncs(void) { return t_dir_syncs; }
int64_t pion_fs_ops_test_full_syncs(void) { return t_full_syncs; }
void pion_fs_ops_test_fail_next_sync(int32_t dir_error, int32_t full_error) {
    t_dir_sync_error = dir_error;
    t_full_sync_error = full_error;
}

void pion_fs_ops_test_fail_next_exchange(int32_t error) { t_exchange_error = error; }
void pion_fs_ops_test_fail_next_link(int32_t error) { t_link_error = error; }
void pion_fs_ops_test_set_link_before_publish(void (*hook)(void)) { t_link_before_publish = hook; }
void pion_fs_ops_test_set_link_after_commit(void (*hook)(void)) { t_link_after_commit = hook; }
void pion_fs_ops_test_link_faults(int32_t force_fallback_publish, int32_t copy_error, int32_t force_stage,
                                  int32_t tmp_fstat_error) {
    t_link_force_fallback_publish = force_fallback_publish;
    t_link_copy_error = copy_error;
    t_link_force_stage = force_stage;
    t_link_tmp_fstat_error = tmp_fstat_error;
}
int32_t pion_fs_ops_test_watch_inject_overflow(int64_t handle) {
    pion_fs_ops_slot_t *s = acquire(handle, 1 << KIND_WATCH);
    if (s == NULL) {
        return PION_FS_OPS_E_BAD_HANDLE;
    }
#if PION_FS_OPS_HAS_WATCH
    pion_fs_watch_t *w = (pion_fs_watch_t *)s->watch;
    pion_fs_ops_lock(&w->state_lock);
    w->pending_overflow = 1;
#if defined(__linux__)
    w->pending_rescan = 1;
    w->pending_drop_subwatches = 1;
    watch_pipe_signal(w->wake_pipe[1]);
#elif defined(__APPLE__) && TARGET_OS_OSX
    watch_pipe_signal(w->wake_pipe[1]);
#elif defined(_WIN32)
    SetEvent(w->wake_event);
#endif
    pion_fs_ops_unlock(&w->state_lock);
#endif
    release(s);
    return 0;
}
#endif

int32_t pion_fs_ops_swap_paths(const char *a, int64_t a_len, const char *b, int64_t b_len) {
    if (!path_ok(a, a_len) || !path_ok(b, b_len)) {
        return PION_FS_OPS_E_INVALID_INPUT;
    }
#if defined(__APPLE__) && TARGET_OS_OSX
    if (renamex_np(a, b, RENAME_SWAP) == 0) {
        return 0;
    }
    int e = errno;
    return e == ENOTSUP || e == EOPNOTSUPP || e == ENOSYS ? PION_FS_OPS_E_UNSUPPORTED : map_errno(e);
#elif defined(__linux__) && defined(SYS_renameat2)
    if (syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2 /* RENAME_EXCHANGE */) == 0) {
        return 0;
    }
    // Linux also uses EINVAL for an exchange between a directory and its descendant.
    int e = errno;
    return e == EINVAL || e == ENOSYS || e == EOPNOTSUPP ? PION_FS_OPS_E_UNSUPPORTED : map_errno(e);
#else
    return PION_FS_OPS_E_UNSUPPORTED;
#endif
}
