// Cross-platform C11 FFI bridge to system `sqlite3_*` symbols.
// Uses 47-bit generation-validated private handle tables, per-connection serialization
// (`conn_lock`), inflight reference tracking + condition variable drain on `finalize`/`close`,
// intrusive per-connection statement lists (zero heap alloc on close), and OOM-safe copies.

#include "pion_sqlite.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#if defined(__has_include)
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
#include <sqlite3.h>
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

#if !defined(SQLITE_VERSION_NUMBER) || SQLITE_VERSION_NUMBER < 3037000
#error "pion_sqlite requires SQLite >= 3.37.0 for 64-bit changes APIs"
#endif

#define PION_SQLITE_MAX_DBS   512u
#define PION_SQLITE_MAX_STMTS 8192u
#define PION_SQLITE_MAX_GEN   (((uint64_t)1u << 47) - 1u)

typedef struct pion_sqlite_db_slot {
    sqlite3 *ptr;
    uint64_t gen;
    int32_t busy_timeout_ms;
    uint32_t inflight;
    uint8_t closing;
    uint8_t retired;
    uint8_t lock_inited;
    uint32_t stmt_head; // 1-based stmt slot index (0 = empty)
    pion_sqlite_lock_t conn_lock;
} pion_sqlite_db_slot_t;

typedef struct pion_sqlite_stmt_slot {
    sqlite3_stmt *ptr;
    uint64_t gen;
    uint32_t db_slot;
    uint64_t db_gen;
    uint32_t inflight;
    uint8_t closing;
    uint8_t retired;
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
        !g_dbs[slot].closing) {
        db = g_dbs[slot].ptr;
        g_dbs[slot].inflight += 1u;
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

static void release_db(uint32_t slot) {
    pion_sqlite_unlock(&g_dbs[slot].conn_lock);
    pion_sqlite_lock(&g_table_lock);
    g_dbs[slot].inflight -= 1u;
    if (g_dbs[slot].inflight == 0 && g_dbs[slot].closing) {
        pion_sqlite_cond_broadcast(&g_table_cond);
    }
    pion_sqlite_unlock(&g_table_lock);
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
        !g_stmts[sslot].closing) {
        dslot = g_stmts[sslot].db_slot;
        uint64_t dgen = g_stmts[sslot].db_gen;
        if (dslot < PION_SQLITE_MAX_DBS &&
            g_dbs[dslot].ptr != NULL &&
            g_dbs[dslot].gen == dgen &&
            !g_dbs[dslot].closing) {
            stmt = g_stmts[sslot].ptr;
            db = g_dbs[dslot].ptr;
            g_stmts[sslot].inflight += 1u;
            g_dbs[dslot].inflight += 1u;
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
    pion_sqlite_lock(&g_table_lock);
    g_stmts[sslot].inflight -= 1u;
    g_dbs[dslot].inflight -= 1u;
    if ((g_stmts[sslot].inflight == 0 && g_stmts[sslot].closing) ||
        (g_dbs[dslot].inflight == 0 && g_dbs[dslot].closing)) {
        pion_sqlite_cond_broadcast(&g_table_cond);
    }
    pion_sqlite_unlock(&g_table_lock);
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

int64_t pion_sqlite_open(const char *path, int32_t flags, int32_t busy_timeout_ms) {
    if (path == NULL || !validate_open_flags(flags)) {
        return -(int64_t)SQLITE_MISUSE;
    }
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

    int64_t handle = -(int64_t)SQLITE_NOMEM;
    pion_sqlite_lock(&g_table_lock);
    for (uint32_t i = 0; i < PION_SQLITE_MAX_DBS; i++) {
        if (g_dbs[i].ptr == NULL &&
            !g_dbs[i].closing &&
            !g_dbs[i].retired &&
            g_dbs[i].inflight == 0) {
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
        g_dbs[slot].closing) {
        pion_sqlite_unlock(&g_table_lock);
        return SQLITE_MISUSE;
    }
    g_dbs[slot].closing = 1;

    // Mark all child statements closing so no new statement ops can enter.
    uint32_t cur = g_dbs[slot].stmt_head;
    while (cur != 0) {
        uint32_t idx = cur - 1u;
        g_stmts[idx].closing = 1;
        cur = g_stmts[idx].next_in_db;
    }

    // Drain every in-flight DB op, statement op, and concurrent finalize().
    while (g_dbs[slot].inflight > 0) {
        pion_sqlite_cond_wait(&g_table_cond, &g_table_lock);
    }

    // Exclusively finalize all remaining child statements with zero heap allocation.
    while (g_dbs[slot].stmt_head != 0) {
        uint32_t sidx = g_dbs[slot].stmt_head - 1u;
        stmt_list_remove_locked(slot, sidx);
        sqlite3_stmt *sptr = g_stmts[sidx].ptr;
        g_stmts[sidx].ptr = NULL;
        g_stmts[sidx].closing = 0;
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

    int rc = sqlite3_close_v2(db_ptr);

    pion_sqlite_lock(&g_table_lock);
    g_dbs[slot].ptr = NULL;
    g_dbs[slot].closing = 0;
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
    g_dbs[slot].inflight -= 1u;
    if (g_dbs[slot].inflight == 0 && g_dbs[slot].closing) {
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
        g_dbs[db_slot].closing) {
        db_closing = 1;
    } else {
        for (uint32_t i = 0; i < PION_SQLITE_MAX_STMTS; i++) {
            if (g_stmts[i].ptr == NULL &&
                !g_stmts[i].closing &&
                !g_stmts[i].retired &&
                g_stmts[i].inflight == 0) {
                g_stmts[i].gen += 1u;
                g_stmts[i].ptr = stmt;
                g_stmts[i].db_slot = db_slot;
                g_stmts[i].db_gen = db_gen;
                stmt_list_insert_locked(db_slot, i);
                handle = encode_handle(i, g_stmts[i].gen);
                break;
            }
        }
    }
    if (handle > 0) {
        g_dbs[db_slot].inflight -= 1u;
        if (g_dbs[db_slot].inflight == 0 && g_dbs[db_slot].closing) {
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

int32_t pion_sqlite_finalize(int64_t stmt_h) {
    uint32_t sslot = 0;
    uint64_t sgen = 0;
    if (!decode_handle(stmt_h, PION_SQLITE_MAX_STMTS, &sslot, &sgen)) {
        return SQLITE_MISUSE;
    }

    pion_sqlite_lock(&g_table_lock);
    if (g_stmts[sslot].ptr == NULL ||
        g_stmts[sslot].gen != sgen ||
        g_stmts[sslot].closing) {
        pion_sqlite_unlock(&g_table_lock);
        return SQLITE_MISUSE;
    }
    uint32_t dslot = g_stmts[sslot].db_slot;
    uint64_t dgen = g_stmts[sslot].db_gen;
    if (dslot >= PION_SQLITE_MAX_DBS ||
        g_dbs[dslot].ptr == NULL ||
        g_dbs[dslot].gen != dgen ||
        g_dbs[dslot].closing) {
        pion_sqlite_unlock(&g_table_lock);
        return SQLITE_MISUSE;
    }

    g_stmts[sslot].closing = 1;
    g_dbs[dslot].inflight += 1u;
    while (g_stmts[sslot].inflight > 0) {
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
    g_stmts[sslot].closing = 0;
    g_stmts[sslot].db_slot = 0;
    g_stmts[sslot].db_gen = 0;
    if (g_stmts[sslot].gen >= PION_SQLITE_MAX_GEN) {
        g_stmts[sslot].retired = 1;
    }
    g_dbs[dslot].inflight -= 1u;
    if (g_dbs[dslot].inflight == 0 && g_dbs[dslot].closing) {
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
    release_stmt(sslot, dslot);
    return (int32_t)rc;
}

int32_t pion_sqlite_step(int64_t stmt_h) {
    uint32_t sslot = 0, dslot = 0;
    sqlite3_stmt *stmt = acquire_stmt(stmt_h, &sslot, &dslot, NULL);
    if (stmt == NULL) {
        return SQLITE_MISUSE;
    }
    int rc = sqlite3_step(stmt);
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
