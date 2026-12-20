// Cross-platform C11 FFI bridge to system `sqlite3_*` symbols.
// Uses 47-bit generation-validated private handle tables, per-connection serialization
// (`conn_lock`), inflight reference tracking + condition variable drain on `finalize`/`close`,
// intrusive per-connection statement lists (zero heap alloc on close), and OOM-safe copies.

#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_sqlite.h"

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Bundled mode (default on Android and Windows via -DPION_SQLITE_BUNDLED; opt-in elsewhere)
// compiles against the vendored public-domain amalgamation header (`vendor/sqlite3.h`) instead of
// the system one. The amalgamation itself is compiled by `pion_sqlite_amalgamation.c`, which is
// empty under `-DPION_SQLITE_EXTERNAL` (the host process provides the `sqlite3_*` symbols).
#if defined(PION_SQLITE_BUNDLED) || defined(__ANDROID__)
#define PION_SQLITE_USE_VENDOR 1
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#if defined(PION_SQLITE_USE_VENDOR)
#include "vendor/sqlite3.h"
#elif defined(__has_include)
#if __has_include(<winsqlite/winsqlite3.h>)
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif
#else
#include <winsqlite/winsqlite3.h>
#endif
typedef SRWLOCK pion_sqlite_lock_t;
typedef CONDITION_VARIABLE pion_sqlite_cond_t;
#define PION_SQLITE_LOCK_INIT SRWLOCK_INIT
#define PION_SQLITE_COND_INIT CONDITION_VARIABLE_INIT
static int pion_sqlite_lock_init(pion_sqlite_lock_t *l) {
    InitializeSRWLock(l);
    return 1;
}
static void pion_sqlite_lock(pion_sqlite_lock_t *l) { AcquireSRWLockExclusive(l); }
static void pion_sqlite_unlock(pion_sqlite_lock_t *l) { ReleaseSRWLockExclusive(l); }
static void pion_sqlite_cond_wait(pion_sqlite_cond_t *c, pion_sqlite_lock_t *l) {
    SleepConditionVariableSRW(c, l, INFINITE, 0);
}
static void pion_sqlite_cond_broadcast(pion_sqlite_cond_t *c) {
    WakeAllConditionVariable(c);
}
#else
#include <pthread.h>
#include <time.h>
#if defined(PION_SQLITE_USE_VENDOR)
#include "vendor/sqlite3.h"
#else
#include <sqlite3.h>
#endif
typedef pthread_mutex_t pion_sqlite_lock_t;
typedef pthread_cond_t pion_sqlite_cond_t;
#define PION_SQLITE_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define PION_SQLITE_COND_INIT PTHREAD_COND_INITIALIZER
static int pion_sqlite_lock_init(pion_sqlite_lock_t *l) {
    return pthread_mutex_init(l, NULL) == 0;
}
static void pion_sqlite_lock(pion_sqlite_lock_t *l) { pthread_mutex_lock(l); }
static void pion_sqlite_unlock(pion_sqlite_lock_t *l) { pthread_mutex_unlock(l); }
static void pion_sqlite_cond_wait(pion_sqlite_cond_t *c, pion_sqlite_lock_t *l) {
    pthread_cond_wait(c, l);
}
static void pion_sqlite_cond_broadcast(pion_sqlite_cond_t *c) {
    pthread_cond_broadcast(c);
}
#endif

#if defined(_WIN32)
static uint64_t a_load64(volatile uint64_t *p) {
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}
static void a_store64(volatile uint64_t *p, uint64_t v) {
    InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static uint64_t a_xchg64(volatile uint64_t *p, uint64_t v) {
    return (uint64_t)InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}
static void a_add64(volatile uint64_t *p, uint64_t v) {
    InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)v);
}
static int32_t a_load32(volatile int32_t *p) {
    return (int32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
}
static uint32_t a_load32u(volatile uint32_t *p) {
    return (uint32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
}
static uint32_t a_add32u(volatile uint32_t *p, uint32_t v) {
    return (uint32_t)InterlockedExchangeAdd((volatile LONG *)p, (LONG)v) + v;
}
static uint32_t a_sub32u(volatile uint32_t *p, uint32_t v) {
    return (uint32_t)InterlockedExchangeAdd((volatile LONG *)p, -(LONG)v) - v;
}
static void a_store32(volatile int32_t *p, int32_t v) {
    InterlockedExchange((volatile LONG *)p, (LONG)v);
}
#else
static uint64_t a_load64(volatile uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static void a_store64(volatile uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static uint64_t a_xchg64(volatile uint64_t *p, uint64_t v) {
    return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL);
}
static void a_add64(volatile uint64_t *p, uint64_t v) { __atomic_fetch_add(p, v, __ATOMIC_RELAXED); }
static int32_t a_load32(volatile int32_t *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static uint32_t a_load32u(volatile uint32_t *p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); }
static uint32_t a_add32u(volatile uint32_t *p, uint32_t v) {
    return __atomic_add_fetch(p, v, __ATOMIC_SEQ_CST);
}
static uint32_t a_sub32u(volatile uint32_t *p, uint32_t v) {
    return __atomic_sub_fetch(p, v, __ATOMIC_SEQ_CST);
}
static void a_store32(volatile int32_t *p, int32_t v) { __atomic_store_n(p, v, __ATOMIC_SEQ_CST); }
#endif

#if !defined(SQLITE_VERSION_NUMBER) || SQLITE_VERSION_NUMBER < 3037000
#error "pion_sqlite requires SQLite >= 3.37.0 for 64-bit changes APIs"
#endif

#define PION_SQLITE_MAX_DBS   512u
#define PION_SQLITE_MAX_STMTS 8192u
#define PION_SQLITE_MAX_GEN   (((uint64_t)1u << 47) - 1u)
#define PION_SQLITE_NONE      UINT64_MAX
#define PION_SQLITE_DEFAULT_EVERY 1000

// `closing` states: 1 = draining in-flight operations (`interrupt` may still pin the handle to
// cut a long statement short), 2 = tearing down (nothing may pin it any more).
#define PION_SQLITE_CLOSING_DRAIN 1u
#define PION_SQLITE_CLOSING_TEARDOWN 2u

// Budget gate read by the connection's progress handler (installed on the first budget, never
// re-entering Pion). Fields are word-sized atomics: `yield_flag` is written by other threads; the
// rest are written under `conn_lock` and read by the handler on the thread running the statement.
typedef struct pion_sqlite_gate {
    volatile int32_t armed;
    volatile int32_t give_way;
    volatile int32_t yield_flag;
    volatile int32_t by;
    volatile uint64_t max_steps;   // PION_SQLITE_NONE: unlimited
    volatile uint64_t deadline_ns; // PION_SQLITE_NONE: none (monotonic clock)
    volatile uint64_t looks;
    int32_t every; // progress handler period installed on the connection (0: none yet)
} pion_sqlite_gate_t;

typedef struct pion_sqlite_db_slot {
    sqlite3 *ptr;
    uint64_t gen;
    int32_t busy_timeout_ms;
    volatile uint32_t inflight; // atomic: decremented lock-free by release_stmt
    volatile int32_t closing;   // atomic: read lock-free by release_stmt
    uint8_t retired;
    uint8_t lock_inited;
    uint32_t stmt_head; // 1-based stmt slot index (0 = empty)
    pion_sqlite_lock_t conn_lock;
    volatile uint64_t commits; // real commits seen by the commit hook since last drained
    volatile uint32_t interrupts; // atomic: bumped by every `interrupt` (seen by `backup`)
    uint64_t sampled_bytes; // exclusive during open/close, otherwise under conn_lock
    uint32_t executions;
    pion_sqlite_gate_t gate;
} pion_sqlite_db_slot_t;

typedef struct pion_sqlite_stmt_slot {
    sqlite3_stmt *ptr;
    uint64_t gen;
    uint32_t db_slot;
    uint64_t db_gen;
    volatile uint32_t inflight; // atomic: decremented lock-free by release_stmt
    volatile int32_t closing;   // atomic: read lock-free by release_stmt
    uint8_t retired;
    uint8_t stepped;  // `step` ran since the last reset (read/written under conn_lock)
    uint8_t borrowed; // SQLITE_STATIC bindings into a caller buffer of a finished call remain
                      // (cleared lazily before anything could read them; under conn_lock)
    uint32_t prev_in_db; // 1-based stmt slot index (0 = none)
    uint32_t next_in_db; // 1-based stmt slot index (0 = none)
} pion_sqlite_stmt_slot_t;

static pion_sqlite_lock_t g_table_lock = PION_SQLITE_LOCK_INIT;
static pion_sqlite_cond_t g_table_cond = PION_SQLITE_COND_INIT;
static pion_sqlite_db_slot_t g_dbs[PION_SQLITE_MAX_DBS];
static pion_sqlite_stmt_slot_t g_stmts[PION_SQLITE_MAX_STMTS];

static int64_t encode_handle(uint32_t slot, uint64_t gen) {
    return (int64_t)((gen << 16) | (uint64_t)(slot + 1u));
}

static int decode_handle(int64_t h, uint32_t max_slots, uint32_t *out_slot, uint64_t *out_gen) {
    if (h <= 0) {
        return 0;
    }
    uint64_t u = (uint64_t)h;
    uint32_t raw_slot = (uint32_t)(u & 0xFFFFu);
    uint64_t gen = u >> 16;
    if (raw_slot == 0 || raw_slot > max_slots || gen == 0 || gen > PION_SQLITE_MAX_GEN) {
        return 0;
    }
    *out_slot = raw_slot - 1u;
    *out_gen = gen;
    return 1;
}

// Caller must hold g_table_lock.
static void stmt_list_insert_locked(uint32_t db_slot, uint32_t stmt_slot) {
    uint32_t old_head = g_dbs[db_slot].stmt_head;
    g_stmts[stmt_slot].prev_in_db = 0;
    g_stmts[stmt_slot].next_in_db = old_head;
    if (old_head != 0) {
        g_stmts[old_head - 1u].prev_in_db = stmt_slot + 1u;
    }
    g_dbs[db_slot].stmt_head = stmt_slot + 1u;
}

// Caller must hold g_table_lock.
static void stmt_list_remove_locked(uint32_t db_slot, uint32_t stmt_slot) {
    uint32_t prev = g_stmts[stmt_slot].prev_in_db;
    uint32_t next = g_stmts[stmt_slot].next_in_db;
    if (prev != 0) {
        g_stmts[prev - 1u].next_in_db = next;
    } else if (g_dbs[db_slot].stmt_head == stmt_slot + 1u) {
        g_dbs[db_slot].stmt_head = next;
    }
    if (next != 0) {
        g_stmts[next - 1u].prev_in_db = prev;
    }
    g_stmts[stmt_slot].prev_in_db = 0;
    g_stmts[stmt_slot].next_in_db = 0;
}

// Wakes `close` / `finalize` waiters. Releases decrement `inflight` without `g_table_lock`
// (sequentially consistent atomics); a waiter stores `closing` and then re-reads `inflight`
// under the lock, so either the releaser sees `closing` and broadcasts (taking the lock, i.e.
// after the waiter is parked in cond_wait) or the waiter sees the decrement and never parks.
static void wake_waiters(void) {
    pion_sqlite_lock(&g_table_lock);
    pion_sqlite_cond_broadcast(&g_table_cond);
    pion_sqlite_unlock(&g_table_lock);
}

// Caller holds g_table_lock. Whether any statement of the connection is still pinned.
static int stmt_children_busy_locked(uint32_t db_slot) {
    uint32_t cur = g_dbs[db_slot].stmt_head;
    while (cur != 0) {
        if (a_load32u(&g_stmts[cur - 1u].inflight) > 0) {
            return 1;
        }
        cur = g_stmts[cur - 1u].next_in_db;
    }
    return 0;
}

// Strict lock order: g_table_lock (release) -> conn_lock.
static sqlite3 *acquire_db(
    int64_t db_h,
    uint32_t *out_slot,
    uint64_t *out_gen,
    int32_t *out_busy_ms) {
    uint32_t slot = 0;
    uint64_t gen = 0;
    if (!decode_handle(db_h, PION_SQLITE_MAX_DBS, &slot, &gen)) {
        return NULL;
    }
    sqlite3 *db = NULL;
    pion_sqlite_lock(&g_table_lock);
    if (g_dbs[slot].ptr != NULL &&
        g_dbs[slot].gen == gen &&
        !a_load32(&g_dbs[slot].closing)) {
        db = g_dbs[slot].ptr;
        a_add32u(&g_dbs[slot].inflight, 1u);
        if (out_busy_ms != NULL) {
            *out_busy_ms = g_dbs[slot].busy_timeout_ms;
        }
    }
    pion_sqlite_unlock(&g_table_lock);
    if (db == NULL) {
        return NULL;
    }
    pion_sqlite_lock(&g_dbs[slot].conn_lock);
    if (out_slot != NULL) {
        *out_slot = slot;
    }
    if (out_gen != NULL) {
        *out_gen = gen;
    }
    return db;
}

static volatile uint64_t pion_sqlite_sample_total;
static volatile uint64_t pion_sqlite_sample_peak;

static int pion_sqlite_peak_cas(uint64_t expected, uint64_t next) {
#if defined(_WIN32)
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&pion_sqlite_sample_peak,
                                                  (LONG64)next, (LONG64)expected) == expected;
#else
    return __atomic_compare_exchange_n(&pion_sqlite_sample_peak, &expected, next, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#endif
}

int64_t pion_sqlite_memory_used(void) { return sqlite3_memory_used(); }
int64_t pion_sqlite_memory_highwater(int32_t reset) { return sqlite3_memory_highwater(reset != 0); }
int64_t pion_sqlite_db_memory_used(void) { return (int64_t)a_load64(&pion_sqlite_sample_total); }

int64_t pion_sqlite_db_memory_highwater(int32_t reset) {
    for (;;) {
        uint64_t peak = a_load64(&pion_sqlite_sample_peak);
        uint64_t total = a_load64(&pion_sqlite_sample_total);
        if (!reset || pion_sqlite_peak_cas(peak, total)) {
            return (int64_t)(peak > total ? peak : total);
        }
    }
}

static void pion_sqlite_publish_memory(pion_sqlite_db_slot_t *slot, uint64_t bytes) {
    uint64_t delta = bytes - slot->sampled_bytes; // unsigned subtraction also handles decreases
    slot->sampled_bytes = bytes;
    slot->executions = 0;
    if (!delta) return;
#if defined(_WIN32)
    uint64_t total = (uint64_t)InterlockedExchangeAdd64(
        (volatile LONG64 *)&pion_sqlite_sample_total, (LONG64)delta) + delta;
#else
    uint64_t total = __atomic_add_fetch(&pion_sqlite_sample_total, delta, __ATOMIC_ACQ_REL);
#endif
    for (;;) {
        uint64_t peak = a_load64(&pion_sqlite_sample_peak);
        if (peak >= total || pion_sqlite_peak_cas(peak, total)) return;
    }
}

static uint64_t pion_sqlite_measure_memory(sqlite3 *db) {
    static const int ops[] = {SQLITE_DBSTATUS_CACHE_USED, SQLITE_DBSTATUS_SCHEMA_USED,
                              SQLITE_DBSTATUS_STMT_USED};
    uint64_t bytes = 0;
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        int cur = 0, hi = 0;
        if (sqlite3_db_status(db, ops[i], &cur, &hi, 0) == SQLITE_OK && cur > 0)
            bytes += (uint64_t)cur;
    }
    return bytes;
}

static void pion_sqlite_sample_memory(pion_sqlite_db_slot_t *slot) {
    pion_sqlite_publish_memory(slot, pion_sqlite_measure_memory(slot->ptr));
}

static void pion_sqlite_count_execution(uint32_t slot) {
    if (++g_dbs[slot].executions == 64) pion_sqlite_sample_memory(&g_dbs[slot]);
}

static void release_db(uint32_t slot) {
    pion_sqlite_unlock(&g_dbs[slot].conn_lock);
    if (a_sub32u(&g_dbs[slot].inflight, 1u) == 0 && a_load32(&g_dbs[slot].closing)) {
        wake_waiters();
    }
}

static sqlite3_stmt *acquire_stmt(
    int64_t stmt_h,
    uint32_t *out_stmt_slot,
    uint32_t *out_db_slot,
    sqlite3 **out_db) {
    uint32_t sslot = 0;
    uint64_t sgen = 0;
    if (!decode_handle(stmt_h, PION_SQLITE_MAX_STMTS, &sslot, &sgen)) {
        return NULL;
    }
    sqlite3_stmt *stmt = NULL;
    sqlite3 *db = NULL;
    uint32_t dslot = 0;
    pion_sqlite_lock(&g_table_lock);
    if (g_stmts[sslot].ptr != NULL &&
        g_stmts[sslot].gen == sgen &&
        !a_load32(&g_stmts[sslot].closing)) {
        dslot = g_stmts[sslot].db_slot;
        uint64_t dgen = g_stmts[sslot].db_gen;
        if (dslot < PION_SQLITE_MAX_DBS &&
            g_dbs[dslot].ptr != NULL &&
            g_dbs[dslot].gen == dgen &&
            !a_load32(&g_dbs[dslot].closing)) {
            stmt = g_stmts[sslot].ptr;
            db = g_dbs[dslot].ptr;
            // Only the statement is pinned: `close` marks every child statement closing and
            // waits for their pins too (see stmt_children_busy_locked).
            a_add32u(&g_stmts[sslot].inflight, 1u);
        }
    }
    pion_sqlite_unlock(&g_table_lock);
    if (stmt == NULL) {
        return NULL;
    }
    pion_sqlite_lock(&g_dbs[dslot].conn_lock);
    *out_stmt_slot = sslot;
    *out_db_slot = dslot;
    if (out_db != NULL) {
        *out_db = db;
    }
    return stmt;
}

static void release_stmt(uint32_t sslot, uint32_t dslot) {
    pion_sqlite_unlock(&g_dbs[dslot].conn_lock);
    (void)dslot;
    // After this decrement `close` / `finalize` may free the statement and connection: only
    // static slot memory is touched from here on.
    if (a_sub32u(&g_stmts[sslot].inflight, 1u) == 0 && a_load32(&g_stmts[sslot].closing)) {
        wake_waiters();
    }
}

static void *copy_bytes(const void *src, int n, int64_t *out_len, int32_t *out_oom) {
    if (out_oom != NULL) {
        *out_oom = 0;
    }
    if (n <= 0 || src == NULL) {
        if (out_len != NULL) {
            *out_len = 0;
        }
        return NULL;
    }
    void *out = malloc((size_t)n);
    if (out == NULL) {
        if (out_len != NULL) {
            *out_len = 0;
        }
        if (out_oom != NULL) {
            *out_oom = 1;
        }
        return NULL;
    }
    memcpy(out, src, (size_t)n);
    if (out_len != NULL) {
        *out_len = (int64_t)n;
    }
    return out;
}

static void *copy_cstr(const char *s, int64_t *out_len, int32_t *out_oom) {
    if (s == NULL) {
        return copy_bytes(NULL, 0, out_len, out_oom);
    }
    size_t len = strlen(s);
    if (len > (size_t)INT_MAX) {
        len = (size_t)INT_MAX;
    }
    return copy_bytes(s, (int)len, out_len, out_oom);
}

static int validate_open_flags(int32_t flags) {
    const int32_t allowed =
        SQLITE_OPEN_READONLY |
        SQLITE_OPEN_READWRITE |
        SQLITE_OPEN_CREATE |
        SQLITE_OPEN_URI |
        SQLITE_OPEN_MEMORY |
        SQLITE_OPEN_FULLMUTEX |
        SQLITE_OPEN_SHAREDCACHE |
        SQLITE_OPEN_PRIVATECACHE;
    if ((flags & ~allowed) != 0) {
        return 0;
    }
    int ro = (flags & SQLITE_OPEN_READONLY) != 0;
    int rw = (flags & SQLITE_OPEN_READWRITE) != 0;
    int cr = (flags & SQLITE_OPEN_CREATE) != 0;
    if (ro == rw) {
        return 0; // Must specify exactly one of READONLY or READWRITE.
    }
    if (cr && !rw) {
        return 0; // CREATE requires READWRITE.
    }
    if ((flags & SQLITE_OPEN_SHAREDCACHE) != 0 &&
        (flags & SQLITE_OPEN_PRIVATECACHE) != 0) {
        return 0;
    }
    return 1;
}

// Commit hook: one relaxed atomic increment, never calls back into Pion, never vetoes a commit.
static int commit_counter(void *arg) {
    a_add64((volatile uint64_t *)arg, 1u);
    return 0;
}

int64_t pion_sqlite_open(const char *path, int32_t flags, int32_t busy_timeout_ms) {
    if (path == NULL || !validate_open_flags(flags)) {
        return -(int64_t)SQLITE_MISUSE;
    }
#if defined(PION_SQLITE_EXTERNAL)
    // External link mode: the host process provides `sqlite3_*`. Refuse a library older than
    // the bridge needs or one built without mutexes (FULLMUTEX would silently do nothing).
    if (sqlite3_libversion_number() < 3037000 || sqlite3_threadsafe() == 0) {
        return -(int64_t)SQLITE_MISUSE;
    }
#endif
    int effective_flags = (int)(flags | SQLITE_OPEN_FULLMUTEX);
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(path, &db, effective_flags, NULL);
    if (rc != SQLITE_OK) {
        if (db != NULL) {
            sqlite3_close_v2(db);
        }
        return -(int64_t)rc;
    }
    if (busy_timeout_ms > 0) {
        sqlite3_busy_timeout(db, (int)busy_timeout_ms);
    }

    // db_status may acquire shared-cache mutexes. Take the initial sample before
    // entering the table lock while this connection is still private.
    uint64_t initial_bytes = pion_sqlite_measure_memory(db);
    int64_t handle = -(int64_t)SQLITE_NOMEM;
    pion_sqlite_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_SQLITE_MAX_DBS; i++) {
        if (g_dbs[i].ptr == NULL &&
            !a_load32(&g_dbs[i].closing) &&
            !g_dbs[i].retired &&
            a_load32u(&g_dbs[i].inflight) == 0) {
            if (!g_dbs[i].lock_inited) {
                if (!pion_sqlite_lock_init(&g_dbs[i].conn_lock)) {
                    handle = -(int64_t)SQLITE_NOMEM;
                    break;
                }
                g_dbs[i].lock_inited = 1;
            }
            g_dbs[i].gen += 1u;
            g_dbs[i].ptr = db;
            g_dbs[i].busy_timeout_ms = busy_timeout_ms > 0 ? busy_timeout_ms : 0;
            g_dbs[i].stmt_head = 0;
            a_store64(&g_dbs[i].commits, 0);
            a_store32(&g_dbs[i].gate.armed, 0);
            a_store32(&g_dbs[i].gate.give_way, 0);
            a_store32(&g_dbs[i].gate.yield_flag, 0);
            a_store32(&g_dbs[i].gate.by, 0);
            a_store64(&g_dbs[i].gate.max_steps, PION_SQLITE_NONE);
            a_store64(&g_dbs[i].gate.deadline_ns, PION_SQLITE_NONE);
            a_store64(&g_dbs[i].gate.looks, 0);
            g_dbs[i].gate.every = 0;
            // The connection is not reachable through any handle yet: install the commit hook
            // before publishing it so no commit goes uncounted.
            sqlite3_commit_hook(db, commit_counter, (void *)&g_dbs[i].commits);
            pion_sqlite_publish_memory(&g_dbs[i], initial_bytes);
            handle = encode_handle(i, g_dbs[i].gen);
            break;
        }
    }
    pion_sqlite_unlock(&g_table_lock);

    if (handle <= 0) {
        sqlite3_close_v2(db);
    }
    return handle;
}

int32_t pion_sqlite_close(int64_t db_h) {
    uint32_t slot = 0;
    uint64_t gen = 0;
    if (!decode_handle(db_h, PION_SQLITE_MAX_DBS, &slot, &gen)) {
        return SQLITE_MISUSE;
    }

    pion_sqlite_lock(&g_table_lock);
    if (g_dbs[slot].ptr == NULL ||
        g_dbs[slot].gen != gen ||
        a_load32(&g_dbs[slot].closing)) {
        pion_sqlite_unlock(&g_table_lock);
        return SQLITE_MISUSE;
    }
    a_store32(&g_dbs[slot].closing, (int32_t)(PION_SQLITE_CLOSING_DRAIN));

    // Mark all child statements closing so no new statement ops can enter.
    uint32_t cur = g_dbs[slot].stmt_head;
    while (cur != 0) {
        uint32_t idx = cur - 1u;
        a_store32(&g_stmts[idx].closing, (int32_t)(1));
        cur = g_stmts[idx].next_in_db;
    }

    // Drain every in-flight DB op, statement op, and concurrent finalize().
    while (a_load32u(&g_dbs[slot].inflight) > 0 || stmt_children_busy_locked(slot)) {
        pion_sqlite_cond_wait(&g_table_cond, &g_table_lock);
    }
    // From here on `interrupt` can no longer pin the connection (see pin_db).
    a_store32(&g_dbs[slot].closing, (int32_t)(PION_SQLITE_CLOSING_TEARDOWN));

    // Exclusively finalize all remaining child statements with zero heap allocation.
    while (g_dbs[slot].stmt_head != 0) {
        uint32_t sidx = g_dbs[slot].stmt_head - 1u;
        stmt_list_remove_locked(slot, sidx);
        sqlite3_stmt *sptr = g_stmts[sidx].ptr;
        g_stmts[sidx].ptr = NULL;
        a_store32(&g_stmts[sidx].closing, (int32_t)(0));
        g_stmts[sidx].db_slot = 0;
        g_stmts[sidx].db_gen = 0;
        if (g_stmts[sidx].gen >= PION_SQLITE_MAX_GEN) {
            g_stmts[sidx].retired = 1;
        }
        pion_sqlite_unlock(&g_table_lock);
        if (sptr != NULL) {
            sqlite3_finalize(sptr);
        }
        pion_sqlite_lock(&g_table_lock);
    }

    sqlite3 *db_ptr = g_dbs[slot].ptr;
    pion_sqlite_unlock(&g_table_lock);

    // Detach the hooks pointing into this slot before the connection goes (a zombie kept alive
    // by sqlite3_close_v2 must never call into a reused slot).
    sqlite3_progress_handler(db_ptr, 0, NULL, NULL);
    sqlite3_commit_hook(db_ptr, NULL, NULL);
    int rc = sqlite3_close_v2(db_ptr);

    pion_sqlite_lock(&g_table_lock);
    pion_sqlite_publish_memory(&g_dbs[slot], 0);
    g_dbs[slot].ptr = NULL;
    a_store32(&g_dbs[slot].closing, (int32_t)(0));
    g_dbs[slot].busy_timeout_ms = 0;
    g_dbs[slot].stmt_head = 0;
    if (g_dbs[slot].gen >= PION_SQLITE_MAX_GEN) {
        g_dbs[slot].retired = 1;
    }
    pion_sqlite_unlock(&g_table_lock);

    return (int32_t)rc;
}

int32_t pion_sqlite_busy_timeout(int64_t db_h, int32_t ms) {
    uint32_t slot = 0;
    uint64_t gen = 0;
    sqlite3 *db = acquire_db(db_h, &slot, &gen, NULL);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    int32_t clamped = ms > 0 ? ms : 0;
    int rc = sqlite3_busy_timeout(db, (int)clamped);
    pion_sqlite_unlock(&g_dbs[slot].conn_lock);
    pion_sqlite_lock(&g_table_lock);
    if (rc == SQLITE_OK && g_dbs[slot].ptr == db && g_dbs[slot].gen == gen) {
        g_dbs[slot].busy_timeout_ms = clamped;
    }
    a_sub32u(&g_dbs[slot].inflight, 1u);
    if (a_load32u(&g_dbs[slot].inflight) == 0 && a_load32(&g_dbs[slot].closing)) {
        pion_sqlite_cond_broadcast(&g_table_cond);
    }
    pion_sqlite_unlock(&g_table_lock);
    return (int32_t)rc;
}

void *pion_sqlite_errmsg(int64_t db_h, int64_t *out_len) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return copy_cstr("invalid or closed db handle", out_len, NULL);
    }
    void *res = copy_cstr(sqlite3_errmsg(db), out_len, NULL);
    release_db(slot);
    return res;
}

void *pion_sqlite_stmt_errmsg(int64_t stmt_h, int64_t *out_len) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, &db);
    if (stmt == NULL || db == NULL) {
        if (stmt != NULL) {
            release_stmt(sslot, dslot);
        }
        return copy_cstr("invalid or closed statement handle", out_len, NULL);
    }
    void *res = copy_cstr(sqlite3_errmsg(db), out_len, NULL);
    release_stmt(sslot, dslot);
    return res;
}

void *pion_sqlite_errstr(int32_t rc, int64_t *out_len) {
    return copy_cstr(sqlite3_errstr((int)rc), out_len, NULL);
}

int32_t pion_sqlite_extended_errcode(int64_t db_h, int32_t *out_rc) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return SQLITE_MISUSE;
    }
    int code = sqlite3_extended_errcode(db);
    release_db(slot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return (int32_t)code;
}

int32_t pion_sqlite_db_release_memory(int64_t db_h) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) return SQLITE_MISUSE;
    int rc = sqlite3_db_release_memory(db);
    pion_sqlite_sample_memory(&g_dbs[slot]);
    release_db(slot);
    return (int32_t)rc;
}

int32_t pion_sqlite_exec(int64_t db_h, const char *sql) {
    if (sql == NULL) {
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    pion_sqlite_count_execution(slot);
    release_db(slot);
    return (int32_t)rc;
}

int64_t pion_sqlite_changes64(int64_t db_h, int32_t *out_rc) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int64_t n = (int64_t)sqlite3_changes64(db);
    release_db(slot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return n;
}

int64_t pion_sqlite_total_changes64(int64_t db_h, int32_t *out_rc) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int64_t n = (int64_t)sqlite3_total_changes64(db);
    release_db(slot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return n;
}

int64_t pion_sqlite_last_insert_rowid(int64_t db_h, int32_t *out_rc) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int64_t id = (int64_t)sqlite3_last_insert_rowid(db);
    release_db(slot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return id;
}

int32_t pion_sqlite_autocommit(int64_t db_h, int32_t *out_rc) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int v = sqlite3_get_autocommit(db);
    release_db(slot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return (int32_t)v;
}

int32_t pion_sqlite_wal_checkpoint(
    int64_t db_h,
    int32_t mode,
    int32_t *out_log,
    int32_t *out_ckpt) {
    if (mode < 0 || mode > 3) {
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    int log_frames = -1;
    int ckpt_frames = -1;
    int rc = sqlite3_wal_checkpoint_v2(db, "main", (int)mode, &log_frames, &ckpt_frames);
    release_db(slot);
    if (out_log != NULL) {
        *out_log = (int32_t)log_frames;
    }
    if (out_ckpt != NULL) {
        *out_ckpt = (int32_t)ckpt_frames;
    }
    return (int32_t)rc;
}

// Caller must hold conn_lock.
static int query_busy_timeout_ms_locked(sqlite3 *db, int fallback_ms) {
    sqlite3_stmt *stmt = NULL;
    int val = fallback_ms;
    if (sqlite3_prepare_v2(db, "PRAGMA busy_timeout", -1, &stmt, NULL) == SQLITE_OK &&
        stmt != NULL) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            val = (int)sqlite3_column_int64(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }
    return val;
}

int32_t pion_sqlite_wal_checkpoint_hard(
    int64_t db_h,
    int32_t mode,
    int32_t temp_busy_ms,
    int32_t *out_log,
    int32_t *out_ckpt) {
    if (mode < 0 || mode > 3) {
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    int32_t open_busy = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, &open_busy);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    int prev_busy = query_busy_timeout_ms_locked(db, (int)open_busy);
    sqlite3_busy_timeout(db, (int)(temp_busy_ms > 0 ? temp_busy_ms : 1000));
    int log_frames = -1;
    int ckpt_frames = -1;
    int rc = sqlite3_wal_checkpoint_v2(db, "main", (int)mode, &log_frames, &ckpt_frames);
    sqlite3_busy_timeout(db, prev_busy);
    release_db(slot);
    if (out_log != NULL) {
        *out_log = (int32_t)log_frames;
    }
    if (out_ckpt != NULL) {
        *out_ckpt = (int32_t)ckpt_frames;
    }
    return (int32_t)rc;
}

static int sql_is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static int sql_is_ident_start(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int sql_is_ident_cont(unsigned char c) {
    return sql_is_ident_start(c) || (c >= '0' && c <= '9') || c == '$';
}

static int sql_kw_eq(const char *s, size_t n, const char *kw) {
    size_t i = 0;
    while (kw[i] != '\0') {
        if (i >= n) {
            return 0;
        }
        unsigned char c = (unsigned char)s[i];
        if (c >= 'a' && c <= 'z') {
            c = (unsigned char)(c - ('a' - 'A'));
        }
        if (c != (unsigned char)kw[i]) {
            return 0;
        }
        i++;
    }
    return i == n;
}

static size_t sql_skip_ws_and_comments(const char *sql, size_t len, size_t i) {
    while (i < len) {
        if (sql_is_space((unsigned char)sql[i])) {
            i++;
        } else if (i + 2u < len &&
                   (unsigned char)sql[i] == 0xEFu &&
                   (unsigned char)sql[i + 1u] == 0xBBu &&
                   (unsigned char)sql[i + 2u] == 0xBFu) {
            i += 3u;
        } else if (i + 1u < len && sql[i] == '-' && sql[i + 1u] == '-') {
            i += 2u;
            while (i < len && sql[i] != '\n') {
                i++;
            }
        } else if (i + 1u < len && sql[i] == '/' && sql[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < len && !(sql[i] == '*' && sql[i + 1u] == '/')) {
                i++;
            }
            if (i + 1u < len) {
                i += 2u;
            } else {
                i = len;
            }
        } else {
            break;
        }
    }
    return i;
}

static int sql_has_statement_token(const char *sql, size_t len) {
    size_t i = 0;
    while (i < len) {
        i = sql_skip_ws_and_comments(sql, len, i);
        if (i < len && sql[i] == ';') {
            i++;
            continue;
        }
        break;
    }
    return i < len;
}

typedef enum {
    SQL_ST_START = 0,
    SQL_ST_NORMAL,
    SQL_ST_EXPLAIN,
    SQL_ST_EXPLAIN_QUERY,
    SQL_ST_CREATE,
    SQL_ST_TRIGGER,
    SQL_ST_SEMI,
    SQL_ST_END
} sql_scan_state_t;

static int sql_is_dollar_ident(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') ||
           c == '_' || c == ':' || c >= 0x80u;
}

// Allocation-free O(N) lexical scanner aligned with SQLite's `src/complete.c` state machine
// plus SQLite `$param(...)` token skipping. Run BEFORE `sqlite3_prepare_v2` so multi-statement
// inputs (e.g. "PRAGMA foreign_keys = ON; SELECT 1") are rejected with zero prepare-time side
// effects while accepting all valid single statements (EXPLAIN [QUERY PLAN] CREATE TRIGGER,
// columns named `end`, CASE...END inside triggers, and Tcl-style `$label(a;b)` parameters).
static int has_multiple_statements(const char *sql, size_t len) {
    size_t i = 0;
    sql_scan_state_t state = SQL_ST_START;

    while (i < len) {
        i = sql_skip_ws_and_comments(sql, len, i);
        if (i >= len) {
            break;
        }
        unsigned char c = (unsigned char)sql[i];
        if (c == ';') {
            i++;
            if (state == SQL_ST_START) {
                state = SQL_ST_START;
            } else if (state == SQL_ST_TRIGGER || state == SQL_ST_SEMI) {
                state = SQL_ST_SEMI;
            } else {
                return sql_has_statement_token(sql + i, len - i) ? 1 : 0;
            }
        } else if (c == '\'' || c == '"' || c == '`') {
            unsigned char q = c;
            i++;
            while (i < len) {
                if ((unsigned char)sql[i] == q) {
                    i++;
                    if (i < len && (unsigned char)sql[i] == q) {
                        i++;
                        continue;
                    }
                    break;
                }
                i++;
            }
            if (state == SQL_ST_TRIGGER || state == SQL_ST_SEMI || state == SQL_ST_END) {
                state = SQL_ST_TRIGGER;
            } else {
                state = SQL_ST_NORMAL;
            }
        } else if (c == '[') {
            i++;
            while (i < len && sql[i] != ']') {
                i++;
            }
            if (i < len) {
                i++;
            }
            if (state == SQL_ST_TRIGGER || state == SQL_ST_SEMI || state == SQL_ST_END) {
                state = SQL_ST_TRIGGER;
            } else {
                state = SQL_ST_NORMAL;
            }
        } else if (c == '$' || c == ':' || c == '@' || c == '#') {
            // SQLite named parameter `$name`, `:name`, `@name`, `#name` (incl. `label(a;b)`).
            i++;
            while (i < len && sql_is_dollar_ident((unsigned char)sql[i])) {
                i++;
            }
            if (i < len && sql[i] == '(') {
                i++;
                while (i < len && sql[i] != ')') {
                    i++;
                }
                if (i < len) {
                    i++;
                }
            }
            if (state == SQL_ST_TRIGGER || state == SQL_ST_SEMI || state == SQL_ST_END) {
                state = SQL_ST_TRIGGER;
            } else {
                state = SQL_ST_NORMAL;
            }
        } else if (sql_is_ident_start(c)) {
            size_t start = i;
            i++;
            while (i < len && sql_is_ident_cont((unsigned char)sql[i])) {
                i++;
            }
            size_t klen = i - start;
            const char *kw = sql + start;
            switch (state) {
                case SQL_ST_START:
                    if (sql_kw_eq(kw, klen, "EXPLAIN")) {
                        state = SQL_ST_EXPLAIN;
                    } else if (sql_kw_eq(kw, klen, "CREATE")) {
                        state = SQL_ST_CREATE;
                    } else {
                        state = SQL_ST_NORMAL;
                    }
                    break;
                case SQL_ST_EXPLAIN:
                    if (sql_kw_eq(kw, klen, "QUERY")) {
                        state = SQL_ST_EXPLAIN_QUERY;
                    } else if (sql_kw_eq(kw, klen, "CREATE")) {
                        state = SQL_ST_CREATE;
                    } else {
                        state = SQL_ST_NORMAL;
                    }
                    break;
                case SQL_ST_EXPLAIN_QUERY:
                    if (sql_kw_eq(kw, klen, "PLAN")) {
                        state = SQL_ST_START;
                    } else {
                        state = SQL_ST_NORMAL;
                    }
                    break;
                case SQL_ST_CREATE:
                    if (sql_kw_eq(kw, klen, "TEMP") || sql_kw_eq(kw, klen, "TEMPORARY")) {
                        state = SQL_ST_CREATE;
                    } else if (sql_kw_eq(kw, klen, "TRIGGER")) {
                        state = SQL_ST_TRIGGER;
                    } else {
                        state = SQL_ST_NORMAL;
                    }
                    break;
                case SQL_ST_SEMI:
                    if (sql_kw_eq(kw, klen, "END")) {
                        state = SQL_ST_END;
                    } else {
                        state = SQL_ST_TRIGGER;
                    }
                    break;
                case SQL_ST_END:
                    state = SQL_ST_TRIGGER;
                    break;
                case SQL_ST_TRIGGER:
                case SQL_ST_NORMAL:
                    break;
            }
        } else {
            i++;
            if (state == SQL_ST_TRIGGER || state == SQL_ST_SEMI || state == SQL_ST_END) {
                state = SQL_ST_TRIGGER;
            } else {
                state = SQL_ST_NORMAL;
            }
        }
    }
    return 0;
}

int64_t pion_sqlite_prepare(int64_t db_h, const char *sql, int32_t sql_len, int32_t *out_rc) {
    if (sql == NULL || sql_len <= 0 || memchr(sql, 0, (size_t)sql_len) != NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    if (has_multiple_statements(sql, (size_t)sql_len)) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    uint32_t db_slot = 0;
    uint64_t db_gen = 0;
    sqlite3 *db = acquire_db(db_h, &db_slot, &db_gen, NULL);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }

    sqlite3_stmt *stmt = NULL;
    const char *tail = NULL;
    int rc = sqlite3_prepare_v2(db, sql, (int)sql_len, &stmt, &tail);
    if (rc != SQLITE_OK || stmt == NULL) {
        if (stmt != NULL) {
            sqlite3_finalize(stmt);
        }
        release_db(db_slot);
        if (out_rc != NULL) {
            *out_rc = (int32_t)(rc != SQLITE_OK ? rc : SQLITE_MISUSE);
        }
        return 0;
    }

    // Defense-in-depth tail check (lexical only — never invokes a second sqlite3_prepare_v2).
    const char *end = sql + sql_len;
    if (tail != NULL && tail < end && sql_has_statement_token(tail, (size_t)(end - tail))) {
        sqlite3_finalize(stmt);
        release_db(db_slot);
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }

    // Release conn_lock BEFORE acquiring g_table_lock (strict lock order).
    // db.inflight remains >= 1 so `close()` cannot destroy `db` yet.
    pion_sqlite_unlock(&g_dbs[db_slot].conn_lock);

    int64_t handle = 0;
    int db_closing = 0;
    pion_sqlite_lock(&g_table_lock);
    if (g_dbs[db_slot].ptr != db ||
        g_dbs[db_slot].gen != db_gen ||
        a_load32(&g_dbs[db_slot].closing)) {
        db_closing = 1;
    } else {
        for (uint32_t i = 0; i < PION_SQLITE_MAX_STMTS; i++) {
            if (g_stmts[i].ptr == NULL &&
                !a_load32(&g_stmts[i].closing) &&
                !g_stmts[i].retired &&
                a_load32u(&g_stmts[i].inflight) == 0) {
                g_stmts[i].gen += 1u;
                g_stmts[i].ptr = stmt;
                g_stmts[i].db_slot = db_slot;
                g_stmts[i].db_gen = db_gen;
                g_stmts[i].stepped = 0;
                g_stmts[i].borrowed = 0;
                stmt_list_insert_locked(db_slot, i);
                handle = encode_handle(i, g_stmts[i].gen);
                break;
            }
        }
    }
    if (handle > 0) {
        a_sub32u(&g_dbs[db_slot].inflight, 1u);
        if (a_load32u(&g_dbs[db_slot].inflight) == 0 && a_load32(&g_dbs[db_slot].closing)) {
            pion_sqlite_cond_broadcast(&g_table_cond);
        }
        pion_sqlite_unlock(&g_table_lock);
        if (out_rc != NULL) {
            *out_rc = SQLITE_OK;
        }
        return handle;
    }
    pion_sqlite_unlock(&g_table_lock);

    // Failed to register (db closing or table full): finalize stmt under conn_lock, then release_db.
    pion_sqlite_lock(&g_dbs[db_slot].conn_lock);
    sqlite3_finalize(stmt);
    release_db(db_slot);
    if (out_rc != NULL) {
        *out_rc = db_closing ? SQLITE_MISUSE : SQLITE_NOMEM;
    }
    return 0;
}

// Caller holds conn_lock. Drops bindings that point into a buffer of an earlier
// query_all_binary / execute call before the statement could read or keep them.
static void drop_borrowed_locked(uint32_t sslot, sqlite3_stmt *stmt) {
    if (g_stmts[sslot].borrowed) {
        sqlite3_clear_bindings(stmt);
        g_stmts[sslot].borrowed = 0;
    }
}

int32_t pion_sqlite_finalize(int64_t stmt_h) {
    uint32_t sslot = 0;
    uint64_t sgen = 0;
    if (!decode_handle(stmt_h, PION_SQLITE_MAX_STMTS, &sslot, &sgen)) {
        return SQLITE_MISUSE;
    }

    pion_sqlite_lock(&g_table_lock);
    if (g_stmts[sslot].ptr == NULL ||
        g_stmts[sslot].gen != sgen ||
        a_load32(&g_stmts[sslot].closing)) {
        pion_sqlite_unlock(&g_table_lock);
        return SQLITE_MISUSE;
    }
    uint32_t dslot = g_stmts[sslot].db_slot;
    uint64_t dgen = g_stmts[sslot].db_gen;
    if (dslot >= PION_SQLITE_MAX_DBS ||
        g_dbs[dslot].ptr == NULL ||
        g_dbs[dslot].gen != dgen ||
        a_load32(&g_dbs[dslot].closing)) {
        pion_sqlite_unlock(&g_table_lock);
        return SQLITE_MISUSE;
    }

    a_store32(&g_stmts[sslot].closing, (int32_t)(1));
    a_add32u(&g_dbs[dslot].inflight, 1u);
    while (a_load32u(&g_stmts[sslot].inflight) > 0) {
        pion_sqlite_cond_wait(&g_table_cond, &g_table_lock);
    }
    sqlite3_stmt *stmt_ptr = g_stmts[sslot].ptr;
    pion_sqlite_unlock(&g_table_lock);

    pion_sqlite_lock(&g_dbs[dslot].conn_lock);
    int rc = sqlite3_finalize(stmt_ptr);
    pion_sqlite_unlock(&g_dbs[dslot].conn_lock);

    pion_sqlite_lock(&g_table_lock);
    stmt_list_remove_locked(dslot, sslot);
    g_stmts[sslot].ptr = NULL;
    a_store32(&g_stmts[sslot].closing, (int32_t)(0));
    g_stmts[sslot].db_slot = 0;
    g_stmts[sslot].db_gen = 0;
    if (g_stmts[sslot].gen >= PION_SQLITE_MAX_GEN) {
        g_stmts[sslot].retired = 1;
    }
    a_sub32u(&g_dbs[dslot].inflight, 1u);
    if (a_load32u(&g_dbs[dslot].inflight) == 0 && a_load32(&g_dbs[dslot].closing)) {
        pion_sqlite_cond_broadcast(&g_table_cond);
    }
    pion_sqlite_unlock(&g_table_lock);

    return (int32_t)rc;
}

int32_t pion_sqlite_reset(int64_t stmt_h) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_reset(stmt);
    g_stmts[sslot].stepped = 0;
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_clear_bindings(int64_t stmt_h) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_clear_bindings(stmt);
    g_stmts[sslot].borrowed = 0;
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_step(int64_t stmt_h) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    drop_borrowed_locked(sslot, stmt);
    int rc = sqlite3_step(stmt);
    g_stmts[sslot].stepped = 1;
    if (rc != SQLITE_ROW) pion_sqlite_count_execution(dslot);
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_stmt_readonly(int64_t stmt_h, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int ro = sqlite3_stmt_readonly(stmt);
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return (int32_t)ro;
}

int32_t pion_sqlite_bind_parameter_count(int64_t stmt_h, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int n = sqlite3_bind_parameter_count(stmt);
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return (int32_t)n;
}

int32_t pion_sqlite_bind_null(int64_t stmt_h, int32_t index) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    drop_borrowed_locked(sslot, stmt);
    int rc = sqlite3_bind_null(stmt, (int)index);
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_bind_int64(int64_t stmt_h, int32_t index, int64_t value) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    drop_borrowed_locked(sslot, stmt);
    int rc = sqlite3_bind_int64(stmt, (int)index, (sqlite3_int64)value);
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_bind_double(int64_t stmt_h, int32_t index, double value) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    drop_borrowed_locked(sslot, stmt);
    int rc = sqlite3_bind_double(stmt, (int)index, value);
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_bind_text(int64_t stmt_h, int32_t index, const uint8_t *data, int32_t len) {
    if (len < 0 || (data == NULL && len > 0)) {
        return SQLITE_MISUSE;
    }
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    drop_borrowed_locked(sslot, stmt);
    const char *p = (data != NULL) ? (const char *)data : "";
    int rc = sqlite3_bind_text(stmt, (int)index, p, (int)len, SQLITE_TRANSIENT);
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_bind_blob(int64_t stmt_h, int32_t index, const uint8_t *data, int32_t len) {
    if (len < 0 || (data == NULL && len > 0)) {
        return SQLITE_MISUSE;
    }
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    drop_borrowed_locked(sslot, stmt);
    const void *p = (data != NULL) ? (const void *)data : (const void *)"";
    int rc = sqlite3_bind_blob(stmt, (int)index, p, (int)len, SQLITE_TRANSIENT);
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_column_count(int64_t stmt_h, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int n = sqlite3_column_count(stmt);
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return (int32_t)n;
}

void *pion_sqlite_column_name(int64_t stmt_h, int32_t index, int64_t *out_len, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, &db);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return copy_bytes(NULL, 0, out_len, NULL);
    }
    int n = sqlite3_column_count(stmt);
    if (index < 0 || index >= n) {
        release_stmt(sslot, dslot);
        if (out_rc != NULL) {
            *out_rc = SQLITE_RANGE;
        }
        return copy_bytes(NULL, 0, out_len, NULL);
    }
    const char *name = sqlite3_column_name(stmt, (int)index);
    int32_t rc = SQLITE_OK;
    void *res = NULL;
    if (name == NULL && db != NULL && sqlite3_errcode(db) == SQLITE_NOMEM) {
        rc = SQLITE_NOMEM;
        if (out_len != NULL) {
            *out_len = 0;
        }
    } else {
        int32_t oom = 0;
        res = copy_cstr(name, out_len, &oom);
        if (oom) {
            rc = SQLITE_NOMEM;
        }
    }
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = rc;
    }
    return res;
}

// Guard column value reads with sqlite3_data_count(stmt) inside conn_lock.
static int validate_row_col_locked(sqlite3_stmt *stmt, int32_t index) {
    int dc = sqlite3_data_count(stmt);
    if (dc <= 0) {
        return SQLITE_MISUSE;
    }
    if (index < 0 || index >= dc) {
        return SQLITE_RANGE;
    }
    return SQLITE_OK;
}

int32_t pion_sqlite_column_type(int64_t stmt_h, int32_t index, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return SQLITE_NULL;
    }
    int vrc = validate_row_col_locked(stmt, index);
    if (vrc != SQLITE_OK) {
        release_stmt(sslot, dslot);
        if (out_rc != NULL) {
            *out_rc = (int32_t)vrc;
        }
        return SQLITE_NULL;
    }
    int ty = sqlite3_column_type(stmt, (int)index);
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return (int32_t)ty;
}

int64_t pion_sqlite_column_int64(int64_t stmt_h, int32_t index, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    int vrc = validate_row_col_locked(stmt, index);
    if (vrc != SQLITE_OK) {
        release_stmt(sslot, dslot);
        if (out_rc != NULL) {
            *out_rc = (int32_t)vrc;
        }
        return 0;
    }
    int64_t v = (int64_t)sqlite3_column_int64(stmt, (int)index);
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return v;
}

double pion_sqlite_column_double(int64_t stmt_h, int32_t index, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0.0;
    }
    int vrc = validate_row_col_locked(stmt, index);
    if (vrc != SQLITE_OK) {
        release_stmt(sslot, dslot);
        if (out_rc != NULL) {
            *out_rc = (int32_t)vrc;
        }
        return 0.0;
    }
    double v = sqlite3_column_double(stmt, (int)index);
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return v;
}

int32_t pion_sqlite_column_bytes_into(int64_t stmt_h, int32_t index, int32_t is_blob,
                                      uint8_t *dst, int32_t cap, int32_t *out_len) {
    if (!out_len) return SQLITE_MISUSE;
    *out_len = 0;
    if (cap < 0 || (!dst && cap) || (is_blob != 0 && is_blob != 1)) return SQLITE_MISUSE;
    uint32_t sslot = 0, dslot = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, &db);
    if (!stmt) return SQLITE_MISUSE;
    int rc = validate_row_col_locked(stmt, index);
    if (rc == SQLITE_OK && sqlite3_column_type(stmt, index) != SQLITE_NULL) {
        const void *p = is_blob ? sqlite3_column_blob(stmt, index) : sqlite3_column_text(stmt, index);
        if (p) {
            int n = sqlite3_column_bytes(stmt, index);
            *out_len = n;
            if (n > 0 && n <= cap) memcpy(dst, p, (size_t)n);
        } else if (sqlite3_errcode(db) == SQLITE_NOMEM) {
            rc = SQLITE_NOMEM;
        }
    }
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

void *pion_sqlite_column_text(int64_t stmt_h, int32_t index, int64_t *out_len, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, &db);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return copy_bytes(NULL, 0, out_len, NULL);
    }
    int vrc = validate_row_col_locked(stmt, index);
    if (vrc != SQLITE_OK) {
        release_stmt(sslot, dslot);
        if (out_rc != NULL) {
            *out_rc = (int32_t)vrc;
        }
        return copy_bytes(NULL, 0, out_len, NULL);
    }
    const unsigned char *p = sqlite3_column_text(stmt, (int)index);
    int32_t rc = SQLITE_OK;
    void *res = NULL;
    if (p == NULL) {
        if (db != NULL && sqlite3_errcode(db) == SQLITE_NOMEM) {
            rc = SQLITE_NOMEM;
        }
        if (out_len != NULL) {
            *out_len = 0;
        }
    } else {
        int n = sqlite3_column_bytes(stmt, (int)index);
        int32_t oom = 0;
        res = copy_bytes(p, n, out_len, &oom);
        if (oom) {
            rc = SQLITE_NOMEM;
        }
    }
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = rc;
    }
    return res;
}

void *pion_sqlite_column_blob(int64_t stmt_h, int32_t index, int64_t *out_len, int32_t *out_rc) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, &db);
    if (stmt == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return copy_bytes(NULL, 0, out_len, NULL);
    }
    int vrc = validate_row_col_locked(stmt, index);
    if (vrc != SQLITE_OK) {
        release_stmt(sslot, dslot);
        if (out_rc != NULL) {
            *out_rc = (int32_t)vrc;
        }
        return copy_bytes(NULL, 0, out_len, NULL);
    }
    const void *p = sqlite3_column_blob(stmt, (int)index);
    int32_t rc = SQLITE_OK;
    void *res = NULL;
    if (p == NULL) {
        if (db != NULL && sqlite3_errcode(db) == SQLITE_NOMEM) {
            rc = SQLITE_NOMEM;
        }
        if (out_len != NULL) {
            *out_len = 0;
        }
    } else {
        int n = sqlite3_column_bytes(stmt, (int)index);
        int32_t oom = 0;
        res = copy_bytes(p, n, out_len, &oom);
        if (oom) {
            rc = SQLITE_NOMEM;
        }
    }
    release_stmt(sslot, dslot);
    if (out_rc != NULL) {
        *out_rc = rc;
    }
    return res;
}

void pion_sqlite_free(void *ptr) {
    free(ptr);
}

// ---------------------------------------------------------------------------------------------
// v0.2.0: observation, budgets, interrupt, exec_all, and the one-call binary row protocol
// ---------------------------------------------------------------------------------------------

#if defined(_WIN32)
static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static int64_t g_qpc_freq = 1;

static BOOL CALLBACK pion_sqlite_qpc_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    LARGE_INTEGER f;
    if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
        g_qpc_freq = (int64_t)f.QuadPart;
    }
    return TRUE;
}
#endif

int64_t pion_sqlite_monotonic_ns(void) {
#if defined(_WIN32)
    InitOnceExecuteOnce(&g_qpc_once, pion_sqlite_qpc_init, NULL, NULL);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    int64_t q = (int64_t)now.QuadPart;
    int64_t f = g_qpc_freq;
    // Integer split keeps full precision (a double loses ns after ~104 days of uptime).
    return (q / f) * 1000000000LL + (q % f) * 1000000000LL / f;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

int32_t pion_sqlite_libversion_number(void) {
    return (int32_t)sqlite3_libversion_number();
}

void *pion_sqlite_libversion(int64_t *out_len) {
    return copy_cstr(sqlite3_libversion(), out_len, NULL);
}

void *pion_sqlite_db_filename(int64_t db_h, const char *schema, int32_t schema_len, int64_t *out_len,
                              int32_t *out_rc) {
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (out_rc != NULL) {
        *out_rc = SQLITE_MISUSE;
    }
    if (schema == NULL || schema_len < 0 || schema[schema_len] != 0 ||
        memchr(schema, 0, (size_t)schema_len) != NULL) {
        return NULL;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return NULL;
    }
    // The returned name is owned by the connection and valid only while the schema stays
    // attached: copied under `conn_lock`. NULL (no such schema) and "" (`:memory:`, a temporary
    // or anonymous database) both mean "no file".
    const char *name = sqlite3_db_filename(db, schema);
    int32_t oom = 0;
    void *res = NULL;
    if (name != NULL && name[0] != 0) {
        res = copy_cstr(name, out_len, &oom);
    }
    release_db(slot);
    if (out_rc != NULL) {
        *out_rc = oom ? SQLITE_NOMEM : SQLITE_OK;
    }
    return res;
}

// Pins a connection without taking `conn_lock` (so it works while another thread runs a long
// statement under it). Allowed while `close` is still draining, refused once it tears down;
// `close` waits for the pin to be released before `sqlite3_close_v2`.
static sqlite3 *pin_db(int64_t db_h, uint32_t *out_slot) {
    uint32_t slot = 0;
    uint64_t gen = 0;
    if (!decode_handle(db_h, PION_SQLITE_MAX_DBS, &slot, &gen)) {
        return NULL;
    }
    sqlite3 *db = NULL;
    pion_sqlite_lock(&g_table_lock);
    if (g_dbs[slot].ptr != NULL &&
        g_dbs[slot].gen == gen &&
        a_load32(&g_dbs[slot].closing) != PION_SQLITE_CLOSING_TEARDOWN) {
        db = g_dbs[slot].ptr;
        a_add32u(&g_dbs[slot].inflight, 1u);
    }
    pion_sqlite_unlock(&g_table_lock);
    *out_slot = slot;
    return db;
}

static void unpin_db(uint32_t slot) {
    if (a_sub32u(&g_dbs[slot].inflight, 1u) == 0 && a_load32(&g_dbs[slot].closing)) {
        wake_waiters();
    }
}

int32_t pion_sqlite_interrupt(int64_t db_h) {
    uint32_t slot = 0;
    sqlite3 *db = pin_db(db_h, &slot);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    a_add32u(&g_dbs[slot].interrupts, 1u); // cuts a running `backup` short at its next step
    sqlite3_interrupt(db); // documented thread-safe; `db` stays open while pinned
    unpin_db(slot);
    return SQLITE_OK;
}

int32_t pion_sqlite_set_yield(int64_t db_h, int32_t waiting) {
    uint32_t slot = 0;
    sqlite3 *db = pin_db(db_h, &slot);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    a_store32(&g_dbs[slot].gate.yield_flag, waiting > 0 ? 1 : 0);
    unpin_db(slot);
    return SQLITE_OK;
}

int64_t pion_sqlite_drain_commits(int64_t db_h, int32_t *out_rc) {
    uint32_t slot = 0;
    sqlite3 *db = pin_db(db_h, &slot);
    if (db == NULL) {
        if (out_rc != NULL) {
            *out_rc = SQLITE_MISUSE;
        }
        return 0;
    }
    uint64_t n = a_xchg64(&g_dbs[slot].commits, 0);
    unpin_db(slot);
    if (out_rc != NULL) {
        *out_rc = SQLITE_OK;
    }
    return n > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)n;
}

// --- Budget gate (progress handler) ---

static int gate_look(void *arg) {
    pion_sqlite_gate_t *g = (pion_sqlite_gate_t *)arg;
    if (!a_load32(&g->armed)) {
        return 0;
    }
    uint64_t looks = a_load64(&g->looks) + 1u;
    a_store64(&g->looks, looks);
    uint64_t every = (uint64_t)(g->every > 0 ? g->every : PION_SQLITE_DEFAULT_EVERY);
    uint64_t seen = looks > UINT64_MAX / every ? UINT64_MAX : looks * every;
    uint64_t max_steps = a_load64(&g->max_steps);
    uint64_t deadline = a_load64(&g->deadline_ns);
    int32_t by = PION_SQLITE_BUDGET_NONE;
    if (max_steps != PION_SQLITE_NONE && seen > max_steps) {
        by = PION_SQLITE_BUDGET_STEPS;
    } else if (deadline != PION_SQLITE_NONE &&
               (uint64_t)pion_sqlite_monotonic_ns() >= deadline) {
        by = PION_SQLITE_BUDGET_DEADLINE;
    } else if (a_load32(&g->give_way) && a_load32(&g->yield_flag)) {
        by = PION_SQLITE_BUDGET_YIELD;
    } else {
        return 0;
    }
    a_store32(&g->by, by);
    return 1;
}

// Caller holds conn_lock. Installs (or re-installs with a new period) the progress handler.
static void gate_install_locked(sqlite3 *db, pion_sqlite_gate_t *g, int32_t every) {
    if (every <= 0) {
        every = g->every > 0 ? g->every : PION_SQLITE_DEFAULT_EVERY;
    }
    if (g->every != every) {
        g->every = every;
        sqlite3_progress_handler(db, (int)every, gate_look, (void *)g);
    }
}

// Caller holds conn_lock.
static void gate_arm_locked(pion_sqlite_gate_t *g, int64_t max_steps, int64_t deadline_ns,
                            int32_t give_way) {
    a_store64(&g->max_steps, max_steps < 0 ? PION_SQLITE_NONE : (uint64_t)max_steps);
    a_store64(&g->deadline_ns, deadline_ns < 0 ? PION_SQLITE_NONE : (uint64_t)deadline_ns);
    a_store32(&g->give_way, give_way ? 1 : 0);
    a_store64(&g->looks, 0);
    a_store32(&g->by, PION_SQLITE_BUDGET_NONE);
    a_store32(&g->armed, 1);
}

static uint64_t gate_steps(const pion_sqlite_gate_t *g) {
    uint64_t every = (uint64_t)(g->every > 0 ? g->every : PION_SQLITE_DEFAULT_EVERY);
    uint64_t looks = a_load64((volatile uint64_t *)&g->looks);
    return looks > UINT64_MAX / every ? UINT64_MAX : looks * every;
}

int32_t pion_sqlite_budget_arm(int64_t db_h, int32_t every, int64_t max_steps,
                               int64_t deadline_ns, int32_t give_way) {
    if (every < 0) {
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    pion_sqlite_gate_t *g = &g_dbs[slot].gate;
    gate_install_locked(db, g, every);
    gate_arm_locked(g, max_steps, deadline_ns, give_way);
    release_db(slot);
    return SQLITE_OK;
}

int32_t pion_sqlite_budget_disarm(int64_t db_h, int64_t *out_steps) {
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return -SQLITE_MISUSE;
    }
    pion_sqlite_gate_t *g = &g_dbs[slot].gate;
    int32_t by = a_load32(&g->by);
    uint64_t steps = gate_steps(g);
    a_store32(&g->armed, 0);
    a_store32(&g->by, PION_SQLITE_BUDGET_NONE); // told once
    a_store64(&g->looks, 0);
    release_db(slot);
    if (out_steps != NULL) {
        *out_steps = steps > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)steps;
    }
    return by;
}

// --- Status counters ---

static int64_t db_status_one(sqlite3 *db, int op, int reset, int64_t *out_hi) {
    int cur = 0, hi = 0;
    if (sqlite3_db_status(db, op, &cur, &hi, reset) != SQLITE_OK) {
        if (out_hi != NULL) {
            *out_hi = -1;
        }
        return -1;
    }
    if (out_hi != NULL) {
        *out_hi = (int64_t)hi;
    }
    return (int64_t)cur;
}

int32_t pion_sqlite_db_status(int64_t db_h, int32_t op, int32_t reset, int64_t *out2) {
    if (out2 == NULL || op < 0) {
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    int cur = 0, hi = 0;
    int rc = sqlite3_db_status(db, (int)op, &cur, &hi, reset ? 1 : 0);
    release_db(slot);
    out2[0] = (int64_t)cur;
    out2[1] = (int64_t)hi;
    return (int32_t)rc;
}

// out4: cache misses, cache writes (dirty pages written), cache hits, cache bytes used.
// A counter the linked SQLite does not know reads -1.
int32_t pion_sqlite_db_cache_status(int64_t db_h, int32_t reset, int64_t *out4) {
    if (out4 == NULL) {
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        return SQLITE_MISUSE;
    }
    int r = reset ? 1 : 0;
#ifdef SQLITE_DBSTATUS_CACHE_MISS
    out4[0] = db_status_one(db, SQLITE_DBSTATUS_CACHE_MISS, r, NULL);
#else
    out4[0] = -1;
#endif
#ifdef SQLITE_DBSTATUS_CACHE_WRITE
    out4[1] = db_status_one(db, SQLITE_DBSTATUS_CACHE_WRITE, r, NULL);
#else
    out4[1] = -1;
#endif
#ifdef SQLITE_DBSTATUS_CACHE_HIT
    out4[2] = db_status_one(db, SQLITE_DBSTATUS_CACHE_HIT, r, NULL);
#else
    out4[2] = -1;
#endif
#ifdef SQLITE_DBSTATUS_CACHE_USED
    out4[3] = db_status_one(db, SQLITE_DBSTATUS_CACHE_USED, 0, NULL);
#else
    out4[3] = -1;
#endif
    release_db(slot);
    return SQLITE_OK;
}

// Caller holds conn_lock. out8: vm steps, fullscan steps, sorts, autoindexes, runs, reprepares,
// bloom-filter hits, bloom-filter misses (-1 when unknown to the linked SQLite).
static void stmt_status_locked(sqlite3_stmt *stmt, int reset, int64_t *out8) {
    out8[0] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, reset);
    out8[1] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, reset);
    out8[2] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, reset);
    out8[3] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_AUTOINDEX, reset);
#ifdef SQLITE_STMTSTATUS_RUN
    out8[4] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_RUN, reset);
#else
    out8[4] = -1;
#endif
#ifdef SQLITE_STMTSTATUS_REPREPARE
    out8[5] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_REPREPARE, reset);
#else
    out8[5] = -1;
#endif
#ifdef SQLITE_STMTSTATUS_FILTER_HIT
    out8[6] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FILTER_HIT, reset);
#else
    out8[6] = -1;
#endif
#ifdef SQLITE_STMTSTATUS_FILTER_MISS
    out8[7] = (int64_t)sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FILTER_MISS, reset);
#else
    out8[7] = -1;
#endif
}

int32_t pion_sqlite_stmt_status(int64_t stmt_h, int32_t reset, int64_t *out8) {
    if (out8 == NULL) {
        return SQLITE_MISUSE;
    }
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    stmt_status_locked(stmt, reset ? 1 : 0, out8);
    release_stmt(sslot, dslot);
    return SQLITE_OK;
}

// --- exec_all ---

int32_t pion_sqlite_exec_all(int64_t db_h, const char *sql, int32_t sql_len, int32_t *out_ext,
                             void **out_msg, int64_t *out_msg_len) {
    if (out_ext != NULL) {
        *out_ext = SQLITE_OK;
    }
    if (out_msg != NULL) {
        *out_msg = NULL;
    }
    if (out_msg_len != NULL) {
        *out_msg_len = 0;
    }
    if (sql == NULL || sql_len < 0 || memchr(sql, 0, (size_t)sql_len) != NULL ||
        sql[sql_len] != '\0') {
        if (out_ext != NULL) {
            *out_ext = SQLITE_MISUSE;
        }
        return SQLITE_MISUSE;
    }
    uint32_t slot = 0;
    sqlite3 *db = acquire_db(db_h, &slot, NULL, NULL);
    if (db == NULL) {
        if (out_ext != NULL) {
            *out_ext = SQLITE_MISUSE;
        }
        return SQLITE_MISUSE;
    }
    char *errmsg = NULL;
    // sqlite3_exec steps every statement until it stops returning SQLITE_ROW, so multi-row
    // pragmas such as `PRAGMA incremental_vacuum(N)` run to completion.
    int rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
    int ext = rc;
    if (rc != SQLITE_OK) {
        int e = sqlite3_extended_errcode(db);
        if (e != SQLITE_OK && (e & 0xFF) == (rc & 0xFF)) {
            ext = e;
        }
    }
    void *msg = NULL;
    int32_t oom = 0;
    if (errmsg != NULL) {
        msg = copy_cstr(errmsg, out_msg_len, &oom);
        sqlite3_free(errmsg);
    }
    pion_sqlite_count_execution(slot);
    release_db(slot);
    if (out_ext != NULL) {
        *out_ext = (int32_t)ext;
    }
    if (out_msg != NULL) {
        *out_msg = msg;
    } else {
        free(msg);
    }
    return (int32_t)rc;
}

// --- Binary row frames ---

// Frames are one Pion `Bytes`: never larger than INT32_MAX - 16 bytes.
#define PION_SQLITE_FRAME_MAX ((int64_t)INT32_MAX - 16)

typedef struct pion_sqlite_frame {
    uint8_t *data;
    int64_t len;
    int64_t cap;
    uint8_t *heap; // non-NULL once the frame outgrew the caller's buffer
    int64_t limit;
} pion_sqlite_frame_t;

// Grows the frame for `n` more bytes: SQLITE_TOOBIG past the limit, SQLITE_NOMEM on OOM.
static int frame_grow(pion_sqlite_frame_t *f, int64_t n) {
    if (n > f->limit || f->len > f->limit - n) {
        return SQLITE_TOOBIG;
    }
    int64_t need = f->len + n;
    int64_t ncap = f->cap > 0 ? f->cap : 256;
    if (ncap > f->limit) {
        ncap = f->limit; // `cap` never exceeds `limit`: the fast path relies on it
    }
    while (ncap < need) {
        ncap = ncap > f->limit / 2 ? f->limit : ncap * 2;
    }
    uint8_t *nb = NULL;
    if (f->heap != NULL) {
        nb = (uint8_t *)realloc(f->heap, (size_t)ncap);
    } else {
        nb = (uint8_t *)malloc((size_t)ncap);
        if (nb != NULL && f->len > 0) {
            memcpy(nb, f->data, (size_t)f->len);
        }
    }
    if (nb == NULL) {
        return SQLITE_NOMEM;
    }
    f->heap = nb;
    f->data = nb;
    f->cap = ncap;
    return SQLITE_OK;
}

// Ensures room for `n` more bytes. `cap` never exceeds `limit`, so the fast path is one compare.
static inline int frame_reserve(pion_sqlite_frame_t *f, int64_t n) {
    if (n <= f->cap - f->len) {
        return SQLITE_OK;
    }
    return frame_grow(f, n);
}

// Little-endian field access: a plain (unaligned-safe) memcpy on little-endian hosts, which
// compilers lower to one load or store; byte-wise elsewhere.
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define PION_SQLITE_LE 0
#else
#define PION_SQLITE_LE 1
#endif

static inline void put_u32(uint8_t *p, uint32_t v) {
#if PION_SQLITE_LE
    memcpy(p, &v, 4);
#else
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
#endif
}

static inline void put_u64(uint8_t *p, uint64_t v) {
#if PION_SQLITE_LE
    memcpy(p, &v, 8);
#else
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
#endif
}

static inline uint32_t get_u32(const uint8_t *p) {
#if PION_SQLITE_LE
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
#else
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
#endif
}

static inline uint64_t get_u64(const uint8_t *p) {
#if PION_SQLITE_LE
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
#else
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
#endif
}

static int is_cont(uint8_t b) { return (b & 0xC0u) == 0x80u; }

// Length of the next UTF-8 unit at p[0..n): >0 for a valid scalar, <0 for an invalid sequence
// of -len bytes to replace with one U+FFFD (the maximal valid prefix, as `from_utf8_lossy`).
static int utf8_step(const uint8_t *p, size_t n) {
    uint8_t b = p[0];
    if (b < 0x80u) {
        return 1;
    }
    if (b >= 0xC2u && b <= 0xDFu) {
        return (n >= 2 && is_cont(p[1])) ? 2 : -1;
    }
    if (b >= 0xE0u && b <= 0xEFu) {
        if (n < 2) {
            return -1;
        }
        uint8_t c = p[1];
        int ok = (b == 0xE0u) ? (c >= 0xA0u && c <= 0xBFu)
                 : (b == 0xEDu) ? (c >= 0x80u && c <= 0x9Fu)
                                : is_cont(c);
        if (!ok) {
            return -1;
        }
        return (n >= 3 && is_cont(p[2])) ? 3 : -2;
    }
    if (b >= 0xF0u && b <= 0xF4u) {
        if (n < 2) {
            return -1;
        }
        uint8_t c = p[1];
        int ok = (b == 0xF0u) ? (c >= 0x90u && c <= 0xBFu)
                 : (b == 0xF4u) ? (c >= 0x80u && c <= 0x8Fu)
                                : is_cont(c);
        if (!ok) {
            return -1;
        }
        if (n < 3 || !is_cont(p[2])) {
            return -2;
        }
        return (n >= 4 && is_cont(p[3])) ? 4 : -3;
    }
    return -1;
}

// Byte length of `p[0..n)` once invalid sequences become U+FFFD; *valid says whether none did.
static size_t utf8_lossy_len(const uint8_t *p, size_t n, int *valid) {
    size_t i = 0, out = 0;
    *valid = 1;
    while (i < n) {
        if (p[i] < 0x80u) {
            i++;
            out++;
            continue;
        }
        int k = utf8_step(p + i, n - i);
        if (k > 0) {
            i += (size_t)k;
            out += (size_t)k;
        } else {
            i += (size_t)(-k);
            out += 3u;
            *valid = 0;
        }
    }
    return out;
}

static void utf8_lossy_copy(uint8_t *dst, const uint8_t *p, size_t n) {
    size_t i = 0;
    while (i < n) {
        int k = utf8_step(p + i, n - i);
        if (k > 0) {
            memcpy(dst, p + i, (size_t)k);
            dst += k;
            i += (size_t)k;
        } else {
            dst[0] = 0xEFu;
            dst[1] = 0xBFu;
            dst[2] = 0xBDu;
            dst += 3;
            i += (size_t)(-k);
        }
    }
}

// Caller holds conn_lock; the statement is on a row. One `sqlite3_column_value` per cell (one
// SQLite mutex round trip), then `sqlite3_value_*` reads, which take no mutex. The value is
// "unprotected" in SQLite's terms; that is safe here because every access to this connection
// goes through the bridge and is serialized by conn_lock.
static int frame_cell(pion_sqlite_frame_t *f, sqlite3 *db, sqlite3_stmt *stmt, int col) {
    sqlite3_value *v = sqlite3_column_value(stmt, col);
    int ty = sqlite3_value_type(v);
    int rc;
    switch (ty) {
        case SQLITE_INTEGER: {
            if ((rc = frame_reserve(f, 9)) != SQLITE_OK) {
                return rc;
            }
            f->data[f->len] = PION_SQLITE_CELL_INT64;
            put_u64(f->data + f->len + 1, (uint64_t)sqlite3_value_int64(v));
            f->len += 9;
            return SQLITE_OK;
        }
        case SQLITE_FLOAT: {
            double d = sqlite3_value_double(v);
            uint64_t bits = 0;
            memcpy(&bits, &d, sizeof bits);
            if ((bits & 0x7FF0000000000000ull) == 0x7FF0000000000000ull) {
                break; // NaN / +-Inf: Null
            }
            if ((rc = frame_reserve(f, 9)) != SQLITE_OK) {
                return rc;
            }
            f->data[f->len] = PION_SQLITE_CELL_FLOAT64;
            put_u64(f->data + f->len + 1, bits);
            f->len += 9;
            return SQLITE_OK;
        }
        case SQLITE_TEXT: {
            const uint8_t *p = sqlite3_value_text(v);
            int n = sqlite3_value_bytes(v);
            if (p == NULL && (n > 0 || sqlite3_errcode(db) == SQLITE_NOMEM)) {
                return SQLITE_NOMEM;
            }
            size_t sn = (p != NULL && n > 0) ? (size_t)n : 0u;
            int valid = 1;
            size_t out = sn > 0 ? utf8_lossy_len(p, sn, &valid) : 0u;
            if ((int64_t)out > PION_SQLITE_FRAME_MAX) {
                return SQLITE_TOOBIG;
            }
            if ((rc = frame_reserve(f, 5 + (int64_t)out)) != SQLITE_OK) {
                return rc;
            }
            uint8_t *dst = f->data + f->len;
            dst[0] = PION_SQLITE_CELL_TEXT;
            put_u32(dst + 1, (uint32_t)out);
            if (valid) {
                if (sn > 0) {
                    memcpy(dst + 5, p, sn);
                }
            } else {
                utf8_lossy_copy(dst + 5, p, sn);
            }
            f->len += 5 + (int64_t)out;
            return SQLITE_OK;
        }
        case SQLITE_BLOB: {
            const void *p = sqlite3_value_blob(v);
            int n = sqlite3_value_bytes(v);
            if (p == NULL && n > 0) {
                return SQLITE_NOMEM;
            }
            int64_t bn = (p != NULL && n > 0) ? (int64_t)n : 0;
            if ((rc = frame_reserve(f, 5 + bn)) != SQLITE_OK) {
                return rc;
            }
            uint8_t *dst = f->data + f->len;
            dst[0] = PION_SQLITE_CELL_BLOB;
            put_u32(dst + 1, (uint32_t)bn);
            if (bn > 0) {
                memcpy(dst + 5, p, (size_t)bn);
            }
            f->len += 5 + bn;
            return SQLITE_OK;
        }
        default:
            break;
    }
    if ((rc = frame_reserve(f, 1)) != SQLITE_OK) {
        return rc;
    }
    f->data[f->len++] = PION_SQLITE_CELL_NULL;
    return SQLITE_OK;
}

// Caller holds conn_lock. Binds a parameter frame (u32 count, then cells) to ?1..?count with
// SQLITE_STATIC (`borrowed` makes the caller drop them before anything could read them later).
static int bind_params_locked(sqlite3_stmt *stmt, const uint8_t *p, int64_t n, int *borrowed) {
    if (p == NULL || n < 4) {
        return SQLITE_MISUSE;
    }
    uint32_t count = get_u32(p);
    int nvars = sqlite3_bind_parameter_count(stmt);
    if ((int64_t)count > (int64_t)nvars) {
        return SQLITE_RANGE;
    }
    if ((int)count < nvars) {
        sqlite3_clear_bindings(stmt); // parameters past `count` are NULL, not stale
    }
    *borrowed = 0;
    int64_t off = 4;
    for (uint32_t i = 0; i < count; i++) {
        if (off >= n) {
            return SQLITE_MISUSE;
        }
        uint8_t tag = p[off++];
        int idx = (int)i + 1;
        int rc;
        switch (tag) {
            case PION_SQLITE_CELL_NULL:
                rc = sqlite3_bind_null(stmt, idx);
                break;
            case PION_SQLITE_CELL_INT64:
            case PION_SQLITE_CELL_FLOAT64: {
                if (n - off < 8) {
                    return SQLITE_MISUSE;
                }
                uint64_t bits = get_u64(p + off);
                off += 8;
                if (tag == PION_SQLITE_CELL_INT64) {
                    rc = sqlite3_bind_int64(stmt, idx, (sqlite3_int64)bits);
                } else {
                    double d = 0.0;
                    memcpy(&d, &bits, sizeof d);
                    rc = sqlite3_bind_double(stmt, idx, d);
                }
                break;
            }
            case PION_SQLITE_CELL_TEXT:
            case PION_SQLITE_CELL_BLOB: {
                if (n - off < 4) {
                    return SQLITE_MISUSE;
                }
                uint32_t len = get_u32(p + off);
                off += 4;
                if (len > (uint32_t)INT32_MAX || (int64_t)len > n - off) {
                    return SQLITE_MISUSE;
                }
                const void *data = (const void *)(p + off);
                off += (int64_t)len;
                *borrowed = 1;
                if (tag == PION_SQLITE_CELL_TEXT) {
                    rc = sqlite3_bind_text(stmt, idx, len > 0 ? (const char *)data : "",
                                           (int)len, SQLITE_STATIC);
                } else {
                    rc = sqlite3_bind_blob(stmt, idx, len > 0 ? data : (const void *)"",
                                           (int)len, SQLITE_STATIC);
                }
                break;
            }
            default:
                return SQLITE_MISUSE;
        }
        if (rc != SQLITE_OK) {
            return rc;
        }
    }
    return off == n ? SQLITE_OK : SQLITE_MISUSE;
}

// Shared engine of `query_all_binary` and `execute`: reset, bind, (arm), run every row,
// (disarm), read the statement's counters, reset. One handle pin and one `conn_lock` hold.
static int32_t run_stmt(int64_t stmt_h, const uint8_t *params, int32_t params_len,
                        pion_sqlite_frame_t *frame, int32_t flags, int64_t budget_steps,
                        int64_t budget_deadline_ns, int32_t budget_every, int64_t *info) {
    for (int i = 0; i < PION_SQLITE_INFO_LEN; i++) {
        info[i] = 0;
    }
    if (budget_every < 0) {
        return SQLITE_MISUSE;
    }
    uint32_t sslot = 0, dslot = 0;
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, &db);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    pion_sqlite_gate_t *g = &g_dbs[dslot].gate;
    int use_budget = (flags & PION_SQLITE_RUN_BUDGET) != 0;
    if (use_budget && a_load32(&g->armed)) {
        release_stmt(sslot, dslot);
        return SQLITE_MISUSE; // a connection budget is armed already
    }
    if (g_stmts[sslot].stepped) {
        sqlite3_reset(stmt); // `step` left it on a row or halted: it cannot be bound yet
        g_stmts[sslot].stepped = 0;
    }
    int bound = 0;
    int rc = SQLITE_OK;
    if (params_len >= 0) {
        rc = bind_params_locked(stmt, params, (int64_t)params_len, &bound);
    } else {
        drop_borrowed_locked(sslot, stmt);
    }
    int armed_here = 0;
    if (rc == SQLITE_OK && use_budget) {
        armed_here = 1;
        gate_install_locked(db, g, budget_every);
        gate_arm_locked(g, budget_steps, budget_deadline_ns,
                        (flags & PION_SQLITE_RUN_GIVE_WAY) != 0);
    }
    int ncols = 0;
    uint64_t rows = 0;
    int stepped_err = 0;
    if (rc == SQLITE_OK && frame != NULL) {
        ncols = sqlite3_column_count(stmt);
        rc = frame_reserve(frame, 9);
        if (rc == SQLITE_OK) {
            frame->data[0] = 0;
            put_u32(frame->data + 1, 0);
            put_u32(frame->data + 5, (uint32_t)ncols);
            frame->len = 9;
        }
    }
    while (rc == SQLITE_OK) {
        int src = sqlite3_step(stmt);
        if (src == SQLITE_DONE) {
            break;
        }
        if (src != SQLITE_ROW) {
            rc = src;
            stepped_err = 1;
            break;
        }
        rows++;
        if (frame == NULL) {
            continue;
        }
        if (rows > UINT32_MAX) {
            rc = SQLITE_TOOBIG;
            break;
        }
        for (int c = 0; c < ncols && rc == SQLITE_OK; c++) {
            rc = frame_cell(frame, db, stmt, c);
        }
    }
    if (armed_here) {
        info[PION_SQLITE_INFO_BUDGET_BY] = a_load32(&g->by);
        uint64_t s = gate_steps(g);
        info[PION_SQLITE_INFO_BUDGET_STEPS] = s > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)s;
        a_store32(&g->armed, 0);
        a_store32(&g->by, PION_SQLITE_BUDGET_NONE); // told in `info` only
        a_store64(&g->looks, 0);
    }
    if (rc == SQLITE_OK && frame != NULL) {
        put_u32(frame->data + 1, (uint32_t)rows);
    }
    info[PION_SQLITE_INFO_ROWS] = (int64_t)rows;
    if (frame == NULL) {
        info[PION_SQLITE_INFO_CHANGES] = (int64_t)sqlite3_changes64(db);
    }
    if ((flags & PION_SQLITE_RUN_STATUS) != 0) {
        int64_t st[8];
        stmt_status_locked(stmt, (flags & PION_SQLITE_RUN_RESET_STATUS) != 0, st);
        for (int i = 0; i < 4; i++) {
            info[PION_SQLITE_INFO_VM_STEPS + i] = st[i];
        }
    }
    if (rc != SQLITE_OK) {
        int e = stepped_err ? sqlite3_extended_errcode(db) : rc;
        info[PION_SQLITE_INFO_EXT] = (e != SQLITE_OK && (e & 0xFF) == (rc & 0xFF)) ? e : rc;
        // 1: the bridge refused (bind frame / TOOBIG / NOMEM); the connection's errmsg is stale.
        info[PION_SQLITE_INFO_OWN_ERROR] = stepped_err ? 0 : 1;
    }
    sqlite3_reset(stmt); // release locks; ready for the next run
    if (params_len >= 0 && rc != SQLITE_OK) {
        sqlite3_clear_bindings(stmt); // a failed call leaves no partial bindings behind
        g_stmts[sslot].borrowed = 0;
    } else if (params_len >= 0) {
        // Parameters given by a frame hold for that call only: they are dropped (lazily, so
        // the hot path pays nothing) before the next step / bind_* / parameterless run could
        // see them; text and blob ones point into the caller's buffer (SQLITE_STATIC).
        g_stmts[sslot].borrowed = 1;
    }
    pion_sqlite_count_execution(dslot);
    release_stmt(sslot, dslot);
    if (frame != NULL) {
        info[PION_SQLITE_INFO_LEN_BYTES] = frame->len;
    }
    return (int32_t)rc;
}

int32_t pion_sqlite_query_all_binary(int64_t stmt_h, const uint8_t *params, int32_t params_len,
                                     uint8_t *buf, int64_t cap, int64_t max_bytes, int32_t flags,
                                     int64_t budget_steps, int64_t budget_deadline_ns,
                                     int32_t budget_every, int64_t *info, void **out_heap) {
    if (info == NULL || out_heap == NULL || cap < 0 || (buf == NULL && cap > 0)) {
        return SQLITE_MISUSE;
    }
    *out_heap = NULL;
    pion_sqlite_frame_t f;
    f.data = buf;
    f.len = 0;
    f.cap = cap;
    f.heap = NULL;
    f.limit = (max_bytes > 0 && max_bytes < PION_SQLITE_FRAME_MAX) ? max_bytes
                                                                   : PION_SQLITE_FRAME_MAX;
    if (f.cap > f.limit) {
        f.cap = f.limit; // the caller's buffer beyond the limit is never written
    }
    int32_t rc = run_stmt(stmt_h, params, params_len, &f, flags, budget_steps,
                          budget_deadline_ns, budget_every, info);
    if (rc != SQLITE_OK) {
        free(f.heap);
        info[PION_SQLITE_INFO_LEN_BYTES] = 0;
        return rc;
    }
    *out_heap = f.heap; // NULL when the frame fit in `buf`
    return rc;
}

int32_t pion_sqlite_execute(int64_t stmt_h, const uint8_t *params, int32_t params_len,
                            int32_t flags, int64_t budget_steps, int64_t budget_deadline_ns,
                            int32_t budget_every, int64_t *info) {
    if (info == NULL) {
        return SQLITE_MISUSE;
    }
    return run_stmt(stmt_h, params, params_len, NULL, flags, budget_steps, budget_deadline_ns,
                    budget_every, info);
}

int64_t pion_sqlite_execute_changes(int64_t stmt_h, const uint8_t *params, int32_t params_len) {
    int64_t info[PION_SQLITE_INFO_LEN];
    int32_t rc = run_stmt(stmt_h, params, params_len, NULL, 0, -1, -1, 0, info);
    if (rc != SQLITE_OK) {
        int64_t ext = info[PION_SQLITE_INFO_EXT] != 0 ? info[PION_SQLITE_INFO_EXT] : rc;
        if (info[PION_SQLITE_INFO_OWN_ERROR]) {
            ext |= PION_SQLITE_OWN_ERROR_BIT; // refused by the bridge: SQLite's errmsg is stale
        }
        return -ext;
    }
    return info[PION_SQLITE_INFO_CHANGES];
}

// --- Online backup (v0.3.0) ---

#define PION_SQLITE_BACKUP_SLICE_MS 25

static void backup_sleep_ms(int32_t ms) {
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        // interrupted by a signal: sleep for the remainder
    }
#endif
}

// Caller holds g_table_lock. Whether the db slot is open under `gen` and not closing.
static int db_live_locked(uint32_t slot, uint64_t gen) {
    return g_dbs[slot].ptr != NULL && g_dbs[slot].gen == gen && !a_load32(&g_dbs[slot].closing);
}

static int32_t backup_stop_reason(uint32_t s, uint32_t d, uint32_t s_int, uint32_t d_int,
                                  int64_t deadline_ns, int32_t give_way) {
    if (a_load32(&g_dbs[s].closing) || a_load32(&g_dbs[d].closing)) {
        return PION_SQLITE_BACKUP_BY_CLOSING;
    }
    if (a_load32u(&g_dbs[s].interrupts) != s_int || a_load32u(&g_dbs[d].interrupts) != d_int) {
        return PION_SQLITE_BACKUP_BY_INTERRUPT;
    }
    if (deadline_ns >= 0 && pion_sqlite_monotonic_ns() >= deadline_ns) {
        return PION_SQLITE_BUDGET_DEADLINE;
    }
    if (give_way &&
        (a_load32(&g_dbs[s].gate.yield_flag) || a_load32(&g_dbs[d].gate.yield_flag))) {
        return PION_SQLITE_BUDGET_YIELD;
    }
    return PION_SQLITE_BUDGET_NONE;
}

int32_t pion_sqlite_backup(int64_t src_h, const char *src_name, int64_t dst_h,
                           const char *dst_name, int32_t pages_per_step, int32_t sleep_ms,
                           int64_t deadline_ns, int32_t give_way, int64_t *info) {
    if (info != NULL) {
        info[PION_SQLITE_BACKUP_INFO_REMAINING] = -1;
        info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] = -1;
        info[PION_SQLITE_BACKUP_INFO_BY] = PION_SQLITE_BUDGET_NONE;
        info[PION_SQLITE_BACKUP_INFO_STEPS] = 0;
        info[PION_SQLITE_BACKUP_INFO_BUSY] = 0;
    }
    if (src_name == NULL || dst_name == NULL || src_name[0] == '\0' || dst_name[0] == '\0' ||
        pages_per_step == 0 || sleep_ms < 0 || sleep_ms > PION_SQLITE_BACKUP_MAX_SLEEP_MS) {
        return SQLITE_MISUSE;
    }
    uint32_t s = 0, d = 0;
    uint64_t sgen = 0, dgen = 0;
    if (!decode_handle(src_h, PION_SQLITE_MAX_DBS, &s, &sgen) ||
        !decode_handle(dst_h, PION_SQLITE_MAX_DBS, &d, &dgen) || s == d) {
        return SQLITE_MISUSE; // forged handle, or a connection backed up into itself
    }

    // Pin both connections under g_table_lock (never held together with a conn_lock), so
    // neither can be torn down until we unpin; `close` meanwhile waits and we see `closing`.
    sqlite3 *src = NULL;
    sqlite3 *dst = NULL;
    pion_sqlite_lock(&g_table_lock);
    if (db_live_locked(s, sgen) && db_live_locked(d, dgen)) {
        src = g_dbs[s].ptr;
        dst = g_dbs[d].ptr;
        a_add32u(&g_dbs[s].inflight, 1u);
        a_add32u(&g_dbs[d].inflight, 1u);
    }
    pion_sqlite_unlock(&g_table_lock);
    if (src == NULL) {
        return SQLITE_MISUSE;
    }

    // Both connection locks, always in ascending slot order: backup(a -> b) racing
    // backup(b -> a) can never deadlock. Both stay held until the backup object is finished
    // (SQLite requires the destination to be unused meanwhile; the source lock keeps every
    // other user of the two handles out of SQLite's own per-connection mutexes).
    uint32_t lo = s < d ? s : d;
    uint32_t hi = s < d ? d : s;
    pion_sqlite_lock(&g_dbs[lo].conn_lock);
    pion_sqlite_lock(&g_dbs[hi].conn_lock);
    // SQLite's own (recursive) connection mutexes, in the same order: the backup functions enter
    // the source's and then the destination's, which would invert between opposite-direction
    // backups. Holding both first makes those re-entries, so the order stays ascending by slot.
    sqlite3_mutex *m_lo = sqlite3_db_mutex(g_dbs[lo].ptr);
    sqlite3_mutex *m_hi = sqlite3_db_mutex(g_dbs[hi].ptr);
    sqlite3_mutex_enter(m_lo);
    sqlite3_mutex_enter(m_hi);
    uint32_t s_int = a_load32u(&g_dbs[s].interrupts);
    uint32_t d_int = a_load32u(&g_dbs[d].interrupts);

    int32_t rc = SQLITE_OK;
    int32_t by = PION_SQLITE_BUDGET_NONE;
    int64_t steps = 0;
    int64_t busy = 0;
    int64_t remaining = -1;
    int64_t pagecount = -1;
    sqlite3_backup *bk = sqlite3_backup_init(dst, dst_name, src, src_name);
    if (bk == NULL) {
        rc = (int32_t)sqlite3_extended_errcode(dst); // the error is left on the destination
        if (rc == SQLITE_OK) {
            rc = SQLITE_ERROR;
        }
    } else {
        int n = pages_per_step < 0 ? -1 : (int)pages_per_step;
        int last = SQLITE_OK;
        for (;;) {
            by = backup_stop_reason(s, d, s_int, d_int, deadline_ns, give_way);
            if (by != PION_SQLITE_BUDGET_NONE) {
                // A deadline that ran out while the source stayed locked reports that lock.
                rc = (by == PION_SQLITE_BUDGET_DEADLINE &&
                      (last == SQLITE_BUSY || last == SQLITE_LOCKED))
                         ? (int32_t)last
                         : SQLITE_INTERRUPT;
                break;
            }
            last = sqlite3_backup_step(bk, n);
            steps++;
            if (last == SQLITE_DONE) {
                break;
            }
            if (last == SQLITE_BUSY || last == SQLITE_LOCKED) {
                busy++;
                // Back off in slices of at most PION_SQLITE_BACKUP_SLICE_MS, never past the
                // deadline, re-checking every stop condition between slices so `close` /
                // `interrupt` / a yield are seen within one slice of a long `sleep_ms`.
                int32_t left = sleep_ms;
                while (left > 0 &&
                       backup_stop_reason(s, d, s_int, d_int, deadline_ns, give_way) ==
                           PION_SQLITE_BUDGET_NONE) {
                    int32_t slice = left < PION_SQLITE_BACKUP_SLICE_MS ? left
                                                                       : PION_SQLITE_BACKUP_SLICE_MS;
                    if (deadline_ns >= 0) {
                        int64_t rem_ns = deadline_ns - pion_sqlite_monotonic_ns();
                        if (rem_ns < (int64_t)slice * 1000000LL) {
                            slice = (int32_t)((rem_ns + 999999LL) / 1000000LL);
                        }
                    }
                    if (slice <= 0) {
                        break;
                    }
                    backup_sleep_ms(slice);
                    left -= slice;
                }
                continue;
            }
            if (last != SQLITE_OK) {
                break; // a hard error: sqlite3_backup_finish reports it
            }
        }
        remaining = (int64_t)sqlite3_backup_remaining(bk);
        pagecount = (int64_t)sqlite3_backup_pagecount(bk);
        int frc = sqlite3_backup_finish(bk); // rolls the destination back unless done
        if (by == PION_SQLITE_BUDGET_NONE) {
            rc = (int32_t)frc;
        }
    }

    sqlite3_mutex_leave(m_hi);
    sqlite3_mutex_leave(m_lo);
    pion_sqlite_unlock(&g_dbs[hi].conn_lock);
    pion_sqlite_unlock(&g_dbs[lo].conn_lock);
    unpin_db(s);
    unpin_db(d);
    if (info != NULL) {
        info[PION_SQLITE_BACKUP_INFO_REMAINING] = remaining;
        info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] = pagecount;
        info[PION_SQLITE_BACKUP_INFO_BY] = by;
        info[PION_SQLITE_BACKUP_INFO_STEPS] = steps;
        info[PION_SQLITE_BACKUP_INFO_BUSY] = busy;
    }
    return rc;
}
