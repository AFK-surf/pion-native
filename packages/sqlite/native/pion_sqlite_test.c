// Standalone C11 unit & concurrency test for `pion_sqlite.c` against real system libsqlite3.
// Verifies 47-bit generation-checked handle tables, forged handle rejection, flag validation,
// NUL & multi-statement rejection, sqlite3_data_count guards, double-close/finalize,
// statement-after-db-close cascade cleanup, and same-handle concurrent race safety (ASan/UBSan/TSan).

#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_sqlite.h"

#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(cond)                                                           \
    do {                                                                        \
        if (!(cond)) {                                                          \
            fprintf(stderr, "pion_sqlite_test FAIL at %s:%d: %s\n", __FILE__,   \
                    __LINE__, #cond);                                           \
            exit(1);                                                            \
        }                                                                       \
    } while (0)

// --- Concurrent same-handle race harness (regression for borrowed-buffer UAF) ---

static int64_t g_race_db = 0;
static int64_t g_race_stmt = 0;
static atomic_int g_race_go;

static void *race_reader(void *arg) {
    int mode = *(int *)arg;
    while (!atomic_load(&g_race_go)) {
    }
    for (;;) {
        int64_t len = 0;
        int32_t rc = 0;
        if (mode == 0) {
            uint8_t buf[32];
            int32_t n;
            rc = pion_sqlite_column_bytes_into(g_race_stmt, 0, 0, buf, sizeof buf, &n);
            if (rc != 0) break;
            void *p = pion_sqlite_column_text(g_race_stmt, 0, &len, &rc);
            pion_sqlite_free(p);
            if (rc != 0) {
                break;
            }
        } else if (mode == 1) {
            int32_t src = pion_sqlite_step(g_race_stmt);
            if (src != 100 && src != 101) {
                break;
            }
            if (src == 101) {
                if (pion_sqlite_reset(g_race_stmt) != 0) {
                    break;
                }
            }
        } else {
            void *e = pion_sqlite_errmsg(g_race_db, &len);
            pion_sqlite_free(e);
            int32_t prc = 0;
            const char *q = "SELECT 1";
            int64_t s = pion_sqlite_prepare(g_race_db, q, (int32_t)strlen(q), &prc);
            if (s <= 0) {
                break;
            }
            (void)pion_sqlite_finalize(s);
        }
    }
    return NULL;
}

static void run_same_handle_race_tests(void) {
    // 1. column_text racing finalize() / close() (exact race.c scenario, 2000 rounds)
    for (int it = 0; it < 2000; it++) {
        g_race_db = pion_sqlite_open(":memory:", 2 | 4 | 0x10000, 0);
        REQUIRE(g_race_db > 0);
        int32_t rc = 0;
        const char *q = "SELECT printf('%.*c', 4000, 'x')";
        g_race_stmt = pion_sqlite_prepare(g_race_db, q, (int32_t)strlen(q), &rc);
        REQUIRE(g_race_stmt > 0 && rc == 0);
        REQUIRE(pion_sqlite_step(g_race_stmt) == 100);

        atomic_store(&g_race_go, 0);
        int mode = 0;
        pthread_t t;
        REQUIRE(pthread_create(&t, NULL, race_reader, &mode) == 0);
        atomic_store(&g_race_go, 1);
        for (volatile int k = 0; k < (it % 100) * 5; k++) {
        }
        if (it & 1) {
            REQUIRE(pion_sqlite_finalize(g_race_stmt) == 0);
        } else {
            REQUIRE(pion_sqlite_close(g_race_db) == 0);
        }
        REQUIRE(pthread_join(t, NULL) == 0);
        if (it & 1) {
            REQUIRE(pion_sqlite_close(g_race_db) == 0);
        }
    }

    // 2. step/reset and prepare/errmsg racing close() (300 rounds)
    for (int it = 0; it < 300; it++) {
        g_race_db = pion_sqlite_open(":memory:", 2 | 4 | 0x10000, 0);
        REQUIRE(g_race_db > 0);
        int32_t rc = 0;
        const char *q = "SELECT 1";
        g_race_stmt = pion_sqlite_prepare(g_race_db, q, (int32_t)strlen(q), &rc);
        REQUIRE(g_race_stmt > 0 && rc == 0);

        atomic_store(&g_race_go, 0);
        int m1 = 1;
        int m2 = 2;
        pthread_t t1, t2;
        REQUIRE(pthread_create(&t1, NULL, race_reader, &m1) == 0);
        REQUIRE(pthread_create(&t2, NULL, race_reader, &m2) == 0);
        atomic_store(&g_race_go, 1);
        for (volatile int k = 0; k < (it % 50) * 10; k++) {
        }
        REQUIRE(pion_sqlite_close(g_race_db) == 0);
        REQUIRE(pthread_join(t1, NULL) == 0);
        REQUIRE(pthread_join(t2, NULL) == 0);
    }
}

static void *worker_thread(void *arg) {
    int id = *(int *)arg;
    for (int iter = 0; iter < 50; iter++) {
        int64_t db = pion_sqlite_open(":memory:", 2 | 4 | 65536, 1000);
        REQUIRE(db > 0);
        REQUIRE(pion_sqlite_exec(db, "CREATE TABLE t (k INTEGER, v TEXT)") == 0);
        int32_t rc = 0;
        const char *ins_sql = "INSERT INTO t VALUES (?, ?)";
        int64_t ins = pion_sqlite_prepare(db, ins_sql, (int32_t)strlen(ins_sql), &rc);
        REQUIRE(ins > 0 && rc == 0);
        REQUIRE(pion_sqlite_bind_int64(ins, 1, (int64_t)(id * 1000 + iter)) == 0);
        const char *val = "worker";
        REQUIRE(pion_sqlite_bind_text(ins, 2, (const uint8_t *)val, (int32_t)strlen(val)) == 0);
        REQUIRE(pion_sqlite_step(ins) == 101);
        REQUIRE(pion_sqlite_db_release_memory(db) == 0);
        REQUIRE(pion_sqlite_db_memory_used() > 0);
        REQUIRE(pion_sqlite_db_memory_highwater(iter % 2) > 0);
        if (iter % 2 == 0) {
            REQUIRE(pion_sqlite_finalize(ins) == 0);
            REQUIRE(pion_sqlite_finalize(ins) == 21);
        }
        REQUIRE(pion_sqlite_close(db) == 0);
        REQUIRE(pion_sqlite_step(ins) == 21);
        REQUIRE(pion_sqlite_close(db) == 21);
    }
    return NULL;
}

// ===================================================================================
// v0.2.0 suite: commit hook, page cache / statement counters, budget gate, interrupt,
// exec_all, query_all_binary / execute (one native call per statement).
// ===================================================================================

#define RW_CREATE (2 | 4)
#define ENDLESS "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r) SELECT max(x) FROM r"

static char g_tmp_dir[256];

static void tmp_dir_make(void) {
    const char *base = getenv("TMPDIR");
    if (base == NULL || base[0] == '\0' || strlen(base) > 180) {
        base = "/tmp";
    }
    snprintf(g_tmp_dir, sizeof g_tmp_dir, "%s/pion_sqlite_v020_XXXXXX", base);
    REQUIRE(mkdtemp(g_tmp_dir) != NULL);
}

static void tmp_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", g_tmp_dir, name);
}

static void tmp_remove_db(const char *name) {
    char p[320];
    const char *suffix[] = {"", "-wal", "-shm", "-journal"};
    for (int i = 0; i < 4; i++) {
        char q[340];
        tmp_path(p, sizeof p, name);
        snprintf(q, sizeof q, "%s%s", p, suffix[i]);
        (void)unlink(q);
    }
}

static int64_t prep(int64_t db, const char *sql) {
    int32_t rc = 0;
    int64_t st = pion_sqlite_prepare(db, sql, (int32_t)strlen(sql), &rc);
    if (st <= 0) {
        int64_t n = 0;
        void *m = pion_sqlite_errmsg(db, &n);
        fprintf(stderr, "prepare failed (%d): %s: %.*s\n", rc, sql, (int)n, (const char *)m);
        pion_sqlite_free(m);
    }
    REQUIRE(st > 0 && rc == 0);
    return st;
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int64_t rd_i64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return (int64_t)v;
}

// Runs `sql` through query_all_binary and returns the first cell as an integer.
static int64_t q_i64(int64_t db, const char *sql) {
    int64_t st = prep(db, sql);
    uint8_t buf[64];
    int64_t info[PION_SQLITE_INFO_LEN];
    void *heap = NULL;
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
    REQUIRE(heap == NULL);
    REQUIRE(rd_u32(buf + 1) >= 1 && rd_u32(buf + 5) >= 1 && buf[9] == PION_SQLITE_CELL_INT64);
    int64_t v = rd_i64(buf + 10);
    REQUIRE(pion_sqlite_finalize(st) == 0);
    return v;
}

static int64_t commits(int64_t db) {
    int32_t rc = -1;
    int64_t n = pion_sqlite_drain_commits(db, &rc);
    REQUIRE(rc == 0);
    return n;
}

static void test_commit_hook_and_cache_status(void) {
    tmp_remove_db("meter.db");
    char path[320];
    tmp_path(path, sizeof path, "meter.db");
    int64_t db = pion_sqlite_open(path, RW_CREATE, 1000);
    REQUIRE(db > 0);
    const char *setup = "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL; PRAGMA secure_delete=OFF; "
                        "CREATE TABLE t (k INTEGER PRIMARY KEY, v TEXT)";
    REQUIRE(pion_sqlite_exec_all(db, setup, (int32_t)strlen(setup), NULL, NULL, NULL) == 0);
    REQUIRE(commits(db) >= 1); // CREATE TABLE (and the WAL switch)
    int64_t c4[4];
    REQUIRE(pion_sqlite_db_cache_status(db, 1, c4) == 0); // reset
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4) == 0);
    REQUIRE(c4[0] == 0 && c4[1] == 0 && c4[2] == 0 && c4[3] > 0);

    // Read-only statements: no commit, no dirty page written.
    REQUIRE(q_i64(db, "SELECT count(*) FROM t") == 0);
    REQUIRE(commits(db) == 0);
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4) == 0 && c4[1] == 0);

    // 3 autocommit inserts: 3 commits, dirty pages written.
    for (int i = 0; i < 3; i++) {
        REQUIRE(pion_sqlite_exec(db, "INSERT INTO t (v) VALUES ('auto')") == 0);
    }
    REQUIRE(commits(db) == 3);
    REQUIRE(commits(db) == 0); // drained
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4) == 0);
    int64_t auto_dirty = c4[1];
    REQUIRE(auto_dirty > 0);

    // One explicit transaction of 200 rows: +1 commit, more dirty pages.
    REQUIRE(pion_sqlite_exec(db, "BEGIN") == 0);
    for (int i = 0; i < 200; i++) {
        REQUIRE(pion_sqlite_exec(db, "INSERT INTO t (v) VALUES (printf('%.*c', 300, 'x'))") == 0);
    }
    REQUIRE(commits(db) == 0);
    REQUIRE(pion_sqlite_exec(db, "COMMIT") == 0);
    REQUIRE(commits(db) == 1);
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4) == 0 && c4[1] > auto_dirty);

    // Rollback never counts; savepoint outside BEGIN commits once on RELEASE.
    REQUIRE(pion_sqlite_exec(db, "BEGIN; INSERT INTO t (v) VALUES ('rb'); ROLLBACK") == 0);
    REQUIRE(commits(db) == 0);
    REQUIRE(pion_sqlite_exec(db, "SAVEPOINT a; INSERT INTO t (v) VALUES ('sp'); SAVEPOINT b; "
                                 "INSERT INTO t (v) VALUES ('sp2'); ROLLBACK TO b; RELEASE b; RELEASE a") == 0);
    REQUIRE(commits(db) == 1);
    REQUIRE(q_i64(db, "SELECT count(*) FROM t") == 204);

    // reset zeroes the counters; generic db_status agrees with the packed read.
    int64_t two[2];
    REQUIRE(pion_sqlite_db_cache_status(db, 1, c4) == 0);
    REQUIRE(pion_sqlite_db_status(db, 9 /* CACHE_WRITE */, 0, two) == 0 && two[0] == 0);
    REQUIRE(pion_sqlite_db_status(db, -1, 0, two) == 21);
    REQUIRE(pion_sqlite_db_status(db, 9999, 0, two) != 0);
    REQUIRE(pion_sqlite_close(db) == 0);

    // A fresh connection reading the table misses the page cache.
    db = pion_sqlite_open(path, RW_CREATE, 1000);
    REQUIRE(db > 0);
    REQUIRE(q_i64(db, "SELECT sum(length(v)) FROM t") > 0);
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4) == 0 && c4[0] > 0);
    REQUIRE(q_i64(db, "SELECT sum(length(v)) FROM t") > 0);
    int64_t c4b[4];
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4b) == 0 && c4b[2] > c4[2]); // hits grow
    REQUIRE(pion_sqlite_close(db) == 0);
    REQUIRE(pion_sqlite_drain_commits(db, NULL) == 0);
    REQUIRE(pion_sqlite_db_cache_status(db, 0, c4) == 21);
    tmp_remove_db("meter.db");
}

static void test_stmt_status(void) {
    int64_t db = pion_sqlite_open(":memory:", RW_CREATE, 0);
    REQUIRE(db > 0);
    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE s (id INTEGER PRIMARY KEY, a INTEGER, b TEXT); "
                                 "CREATE TABLE u (x INTEGER); "
                                 "INSERT INTO s (a, b) WITH RECURSIVE r(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM r WHERE i < 500) "
                                 "SELECT i % 37, 'v' || i FROM r; "
                                 "INSERT INTO u SELECT a FROM s LIMIT 300") == 0);
    int64_t out[8];
    int64_t scan = prep(db, "SELECT count(*) FROM s WHERE a = 5");
    REQUIRE(pion_sqlite_step(scan) == 100);
    REQUIRE(pion_sqlite_stmt_status(scan, 0, out) == 0);
    REQUIRE(out[0] > 500 && out[1] >= 499 && out[2] == 0);
    REQUIRE(out[4] == -1 || out[4] == 0 || out[4] == 1); // RUN counts finished runs (version dependent)
    REQUIRE(pion_sqlite_stmt_status(scan, 1, out) == 0);  // read + reset
    REQUIRE(pion_sqlite_stmt_status(scan, 0, out) == 0 && out[0] == 0 && out[1] == 0);
    REQUIRE(pion_sqlite_finalize(scan) == 0);

    int64_t seek = prep(db, "SELECT b FROM s WHERE id = 250");
    REQUIRE(pion_sqlite_step(seek) == 100);
    REQUIRE(pion_sqlite_stmt_status(seek, 0, out) == 0);
    REQUIRE(out[0] > 0 && out[0] < 50 && out[1] == 0 && out[2] == 0);
    REQUIRE(pion_sqlite_finalize(seek) == 0);

    int64_t sorted = prep(db, "SELECT b FROM s ORDER BY a DESC, b");
    REQUIRE(pion_sqlite_step(sorted) == 100);
    REQUIRE(pion_sqlite_stmt_status(sorted, 0, out) == 0 && out[2] >= 1 && out[1] >= 499);
    REQUIRE(pion_sqlite_finalize(sorted) == 0);

    // Automatic index: SQLite plans one for the unindexed join when EXPLAIN QUERY PLAN says so.
    const char *join = "SELECT count(*) FROM s, u WHERE s.a = u.x";
    char eqp_sql[200];
    snprintf(eqp_sql, sizeof eqp_sql, "EXPLAIN QUERY PLAN %s", join);
    int64_t eqp = prep(db, eqp_sql);
    int automatic = 0;
    while (pion_sqlite_step(eqp) == 100) {
        int64_t n = 0;
        int32_t rc = 0;
        void *d = pion_sqlite_column_text(eqp, 3, &n, &rc);
        if (d != NULL && n >= 9) {
            for (int64_t i = 0; i + 9 <= n; i++) {
                if (memcmp((char *)d + i, "AUTOMATIC", 9) == 0) {
                    automatic = 1;
                }
            }
        }
        pion_sqlite_free(d);
    }
    REQUIRE(pion_sqlite_finalize(eqp) == 0);
    int64_t j = prep(db, join);
    uint8_t buf[64];
    int64_t info[PION_SQLITE_INFO_LEN];
    void *heap = NULL;
    REQUIRE(pion_sqlite_query_all_binary(j, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_STATUS, -1, -1, 0, info, &heap) == 0);
    REQUIRE(info[PION_SQLITE_INFO_ROWS] == 1);
    REQUIRE((info[PION_SQLITE_INFO_AUTOINDEX] > 0) == automatic);
    REQUIRE(info[PION_SQLITE_INFO_VM_STEPS] > 0);
    // RUN_STATUS without RESET leaves the counters; a second run accumulates.
    int64_t first = info[PION_SQLITE_INFO_VM_STEPS];
    REQUIRE(pion_sqlite_query_all_binary(j, NULL, -1, buf, sizeof buf, 0,
                                         PION_SQLITE_RUN_STATUS | PION_SQLITE_RUN_RESET_STATUS, -1, -1, 0, info, &heap) == 0);
    REQUIRE(info[PION_SQLITE_INFO_VM_STEPS] == 2 * first);
    REQUIRE(pion_sqlite_stmt_status(j, 0, out) == 0 && out[0] == 0);
    REQUIRE(pion_sqlite_finalize(j) == 0);
    REQUIRE(pion_sqlite_stmt_status(j, 0, out) == 21);
    REQUIRE(pion_sqlite_close(db) == 0);
}

static void test_budget_gate(void) {
    int64_t db = pion_sqlite_open(":memory:", RW_CREATE, 0);
    REQUIRE(db > 0);
    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE t (k TEXT)") == 0);
    int64_t endless = prep(db, ENDLESS);
    uint8_t buf[64];
    int64_t info[PION_SQLITE_INFO_LEN];
    void *heap = NULL;
    int64_t steps = 0;

    // Steps: preempted within one look of the limit.
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         50000, -1, 0, info, &heap) == 9);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == PION_SQLITE_BUDGET_STEPS);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_STEPS] >= 50000 && info[PION_SQLITE_INFO_BUDGET_STEPS] <= 51000);
    REQUIRE(info[PION_SQLITE_INFO_EXT] == 9 && info[PION_SQLITE_INFO_OWN_ERROR] == 0);
    // An inline budget's outcome is told in `info` only, never by a later disarm.
    REQUIRE(pion_sqlite_budget_disarm(db, &steps) == 0 && steps == 0);
    // A refused parameter frame never reports a stale budget outcome.
    uint8_t badp[5] = {0, 0, 0, 0, 9}; // trailing byte after zero params
    REQUIRE(pion_sqlite_query_all_binary(endless, badp, 5, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         1, -1, 0, info, &heap) == 21);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == 0);

    // Deadline already passed: preempted at the first look.
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         -1, pion_sqlite_monotonic_ns(), 0, info, &heap) == 9);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == PION_SQLITE_BUDGET_DEADLINE);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_STEPS] <= 1000);

    // Yield: runs on while nobody waits (bounded by its steps), gives way at once when raised.
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0,
                                         PION_SQLITE_RUN_BUDGET | PION_SQLITE_RUN_GIVE_WAY, 20000, -1, 0, info, &heap) == 9);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == PION_SQLITE_BUDGET_STEPS);
    REQUIRE(pion_sqlite_set_yield(db, 1) == 0);
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0,
                                         PION_SQLITE_RUN_BUDGET | PION_SQLITE_RUN_GIVE_WAY, -1, -1, 0, info, &heap) == 9);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == PION_SQLITE_BUDGET_YIELD);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_STEPS] <= 1000);
    REQUIRE(pion_sqlite_set_yield(db, 0) == 0);

    // Within budget: completes normally, nothing preempted.
    int64_t ok = prep(db, "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 1000) SELECT max(x) FROM r");
    REQUIRE(pion_sqlite_query_all_binary(ok, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         1000000, pion_sqlite_monotonic_ns() + 60000000000LL, 0, info, &heap) == 0);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == 0 && rd_i64(buf + 10) == 1000);

    // A call's own `every` wins over the connection's period; negative is refused.
    REQUIRE(pion_sqlite_budget_arm(db, 50000, -1, -1, 0) == 0);
    REQUIRE(pion_sqlite_budget_disarm(db, &steps) == 0);
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         1000, -1, 100, info, &heap) == 9);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_STEPS] > 1000 && info[PION_SQLITE_INFO_BUDGET_STEPS] <= 1100);
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         1000, -1, -1, info, &heap) == 21);
    REQUIRE(pion_sqlite_execute(endless, NULL, -1, PION_SQLITE_RUN_BUDGET, 1000, -1, -5, info) == 21);
    // Explicit arm spans statements; an inline budget is refused while it is armed.
    REQUIRE(pion_sqlite_budget_arm(db, 500, 3000, -1, 0) == 0);
    REQUIRE(pion_sqlite_query_all_binary(ok, NULL, -1, buf, sizeof buf, 0, PION_SQLITE_RUN_BUDGET,
                                         -1, -1, 0, info, &heap) == 21);
    REQUIRE(pion_sqlite_query_all_binary(endless, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 9);
    REQUIRE(pion_sqlite_budget_disarm(db, &steps) == PION_SQLITE_BUDGET_STEPS);
    REQUIRE(steps >= 3000 && steps <= 3500);
    REQUIRE(pion_sqlite_budget_arm(db, -1, 1, -1, 0) == 21);
    // Disarmed: a 1,000,000-step query runs to the end again.
    int64_t big = prep(db, "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 100000) SELECT max(x) FROM r");
    REQUIRE(pion_sqlite_query_all_binary(big, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
    REQUIRE(rd_i64(buf + 10) == 100000);
    REQUIRE(pion_sqlite_budget_disarm(db, &steps) == 0);

    // exec_all under an armed budget is preempted too.
    REQUIRE(pion_sqlite_budget_arm(db, 0, 5000, -1, 0) == 0);
    int32_t ext = 0;
    REQUIRE(pion_sqlite_exec_all(db, ENDLESS, (int32_t)strlen(ENDLESS), &ext, NULL, NULL) == 9 && ext == 9);
    REQUIRE(pion_sqlite_budget_disarm(db, &steps) == PION_SQLITE_BUDGET_STEPS);

    // An interrupted autocommit write rolls back alone.
    REQUIRE(pion_sqlite_exec(db, "INSERT INTO t VALUES ('a')") == 0);
    int64_t w = prep(db, "INSERT INTO t WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r) SELECT x FROM r");
    REQUIRE(pion_sqlite_execute(w, NULL, -1, PION_SQLITE_RUN_BUDGET, 30000, -1, 0, info) == 9);
    REQUIRE(info[PION_SQLITE_INFO_BUDGET_BY] == PION_SQLITE_BUDGET_STEPS);
    REQUIRE(q_i64(db, "SELECT count(*) FROM t") == 1);
    int32_t rc = 0;
    REQUIRE(pion_sqlite_autocommit(db, &rc) == 1);

    // ...and inside an explicit transaction SQLite rolls the whole transaction back.
    REQUIRE(pion_sqlite_exec(db, "BEGIN; INSERT INTO t VALUES ('in-tx')") == 0);
    REQUIRE(pion_sqlite_execute(w, NULL, -1, PION_SQLITE_RUN_BUDGET, 30000, -1, 0, info) == 9);
    REQUIRE(pion_sqlite_autocommit(db, &rc) == 1);
    REQUIRE(q_i64(db, "SELECT count(*) FROM t") == 1);

    REQUIRE(pion_sqlite_close(db) == 0);
    REQUIRE(pion_sqlite_budget_arm(db, 0, 1, -1, 0) == 21);
    REQUIRE(pion_sqlite_budget_disarm(db, &steps) == -21);
    REQUIRE(pion_sqlite_set_yield(db, 1) == 21);
    REQUIRE(pion_sqlite_interrupt(db) == 21);
}

typedef struct {
    int64_t db;
    int64_t stmt;
    int32_t rc;
    atomic_int started;
    atomic_int stop;
    atomic_int interrupts;
} interrupt_ctx_t;

static void *run_endless(void *arg) {
    interrupt_ctx_t *c = (interrupt_ctx_t *)arg;
    uint8_t buf[64];
    int64_t info[PION_SQLITE_INFO_LEN];
    void *heap = NULL;
    atomic_store(&c->started, 1);
    c->rc = pion_sqlite_query_all_binary(c->stmt, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap);
    atomic_store(&c->stop, 1);
    return NULL;
}

static void *interrupter(void *arg) {
    interrupt_ctx_t *c = (interrupt_ctx_t *)arg;
    for (;;) {
        if (pion_sqlite_interrupt(c->db) != 0) {
            break; // torn down
        }
        atomic_fetch_add(&c->interrupts, 1);
    }
    return NULL;
}

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void test_cross_thread_interrupt(void) {
    // 1. A long recursive CTE on one thread is cut short by interrupt() from another while the
    //    runner holds the connection lock.
    interrupt_ctx_t c;
    memset(&c, 0, sizeof c);
    c.db = pion_sqlite_open(":memory:", RW_CREATE, 0);
    REQUIRE(c.db > 0);
    c.stmt = prep(c.db, ENDLESS);
    pthread_t t;
    REQUIRE(pthread_create(&t, NULL, run_endless, &c) == 0);
    while (!atomic_load(&c.started)) {
    }
    int64_t t0 = pion_sqlite_monotonic_ns();
    while (!atomic_load(&c.stop)) {
        sleep_ms(2);
        REQUIRE(pion_sqlite_interrupt(c.db) == 0); // never waits for the runner's conn_lock
        REQUIRE(pion_sqlite_monotonic_ns() - t0 < 10000000000LL);
    }
    REQUIRE(pthread_join(t, NULL) == 0);
    REQUIRE(c.rc == 9);
    REQUIRE(pion_sqlite_close(c.db) == 0);

    // 2. close() racing a running statement and a stream of interrupts: close drains the
    //    statement (cut short by the interrupts) and the interrupter only ever sees an open
    //    connection or MISUSE (no use-after-free under ASan/TSan).
    for (int round = 0; round < 60; round++) {
        memset(&c, 0, sizeof c);
        c.db = pion_sqlite_open(":memory:", RW_CREATE, 0);
        REQUIRE(c.db > 0);
        c.stmt = prep(c.db, ENDLESS);
        pthread_t runner, intr;
        REQUIRE(pthread_create(&runner, NULL, run_endless, &c) == 0);
        while (!atomic_load(&c.started)) {
        }
        REQUIRE(pthread_create(&intr, NULL, interrupter, &c) == 0);
        if (round % 3 == 0) {
            sleep_ms(1);
        }
        REQUIRE(pion_sqlite_close(c.db) == 0);
        REQUIRE(pthread_join(runner, NULL) == 0);
        REQUIRE(pthread_join(intr, NULL) == 0); // it stops once close tore the handle down
        REQUIRE(c.rc == 9 || c.rc == 21);
        REQUIRE(pion_sqlite_interrupt(c.db) == 21);
    }
}

static int frame_equals_stepwise(int64_t db, const char *sql, const uint8_t *frame, int64_t len) {
    // Re-encodes the rows with step()+column_*() and compares byte for byte.
    int64_t st = prep(db, sql);
    int32_t rc = 0;
    int cols = pion_sqlite_column_count(st, &rc);
    int64_t off = 9;
    uint32_t rows = 0;
    int same = frame[0] == 0 && (int)rd_u32(frame + 5) == cols;
    while (same && pion_sqlite_step(st) == 100) {
        rows++;
        for (int c = 0; c < cols && same; c++) {
            int ty = pion_sqlite_column_type(st, c, &rc);
            if (off >= len) {
                same = 0;
                break;
            }
            uint8_t tag = frame[off];
            if (ty == 1) {
                same = tag == 1 && rd_i64(frame + off + 1) == pion_sqlite_column_int64(st, c, &rc);
                off += 9;
            } else if (ty == 2) {
                double d = pion_sqlite_column_double(st, c, &rc);
                uint64_t bits;
                memcpy(&bits, &d, 8);
                if ((bits & 0x7FF0000000000000ull) == 0x7FF0000000000000ull) {
                    same = tag == 0;
                    off += 1;
                } else {
                    same = tag == 2 && (uint64_t)rd_i64(frame + off + 1) == bits;
                    off += 9;
                }
            } else if (ty == 3 || ty == 4) {
                int64_t n = 0;
                void *p = ty == 3 ? pion_sqlite_column_text(st, c, &n, &rc) : pion_sqlite_column_blob(st, c, &n, &rc);
                uint32_t fl = rd_u32(frame + off + 1);
                // (text with invalid UTF-8 differs by design: compare only valid-text cells)
                same = tag == ty && (fl == (uint32_t)n) && (n == 0 || memcmp(frame + off + 5, p, (size_t)n) == 0);
                off += 5 + fl;
                pion_sqlite_free(p);
            } else {
                same = tag == 0;
                off += 1;
            }
        }
    }
    same = same && rows == rd_u32(frame + 1) && off == len;
    REQUIRE(pion_sqlite_finalize(st) == 0);
    return same;
}

static void test_query_all_binary(void) {
    int64_t db = pion_sqlite_open(":memory:", RW_CREATE, 0);
    REQUIRE(db > 0);
    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE t (k TEXT, n INTEGER)") == 0);

    // Every type, Int64 extremes, -0.0, embedded NUL text, invalid UTF-8 text, empty blob, Inf.
    const char text[] = "\xe5\xbc\x95\xe5\x8f\xb7\"\\\n\xe4\xb8\xad\xe6\x96\x87\0";
    const int text_len = (int)sizeof(text) - 1; // keep the embedded NUL, drop the terminator
    const char *sql =
        "SELECT NULL, 0, -1, 9007199254740993, -9223372036854775808, 9223372036854775807, 1.5, -0.0, ?, "
        "X'00FF', CAST(X'FF' AS TEXT), 1e999";
    int64_t st = prep(db, sql);
    uint8_t params[64];
    params[0] = 1;
    params[1] = params[2] = params[3] = 0;
    params[4] = PION_SQLITE_CELL_TEXT;
    params[5] = (uint8_t)text_len;
    params[6] = params[7] = params[8] = 0;
    memcpy(params + 9, text, (size_t)text_len);
    int32_t plen = 9 + text_len;

    uint8_t want[256];
    int w = 0;
    want[w++] = 0;
    want[w++] = 1; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    want[w++] = 12; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    want[w++] = 0;
    int64_t ints[5] = {0, -1, 9007199254740993LL, INT64_MIN, INT64_MAX};
    for (int i = 0; i < 5; i++) {
        want[w++] = 1;
        for (int b = 0; b < 8; b++) {
            want[w++] = (uint8_t)((uint64_t)ints[i] >> (8 * b));
        }
    }
    double dbl[2] = {1.5, -0.0};
    for (int i = 0; i < 2; i++) {
        uint64_t bits;
        memcpy(&bits, &dbl[i], 8);
        want[w++] = 2;
        for (int b = 0; b < 8; b++) {
            want[w++] = (uint8_t)(bits >> (8 * b));
        }
    }
    want[w++] = 3;
    want[w++] = (uint8_t)text_len; want[w++] = 0; want[w++] = 0; want[w++] = 0;
    memcpy(want + w, text, (size_t)text_len);
    w += text_len;
    const uint8_t tail[] = {4, 2, 0, 0, 0, 0, 255, 3, 3, 0, 0, 0, 0xef, 0xbf, 0xbd, 0};
    memcpy(want + w, tail, sizeof tail);
    w += (int)sizeof tail;

    uint8_t buf[256];
    int64_t info[PION_SQLITE_INFO_LEN];
    void *heap = NULL;
    REQUIRE(pion_sqlite_query_all_binary(st, params, plen, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
    REQUIRE(heap == NULL && info[PION_SQLITE_INFO_LEN_BYTES] == w && memcmp(buf, want, (size_t)w) == 0);
    // Parameters were bound for that call alone (SQLITE_STATIC, cleared afterwards).
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
    REQUIRE(buf[9 + 1 + 5 * 9 + 2 * 9] == 0);
    // Borrowed (SQLITE_STATIC) text never outlives its buffer: free it, then use step() and
    // bind_*() — ASan would flag any read of the freed parameter.
    {
        int64_t two = prep(db, "SELECT ?, ?");
        uint8_t *heapp = (uint8_t *)malloc(32);
        REQUIRE(heapp != NULL);
        const uint8_t fr[] = {2, 0, 0, 0, 3, 3, 0, 0, 0, 'a', 'b', 'c', 1, 7, 0, 0, 0, 0, 0, 0, 0};
        memcpy(heapp, fr, sizeof fr);
        REQUIRE(pion_sqlite_query_all_binary(two, heapp, (int32_t)sizeof fr, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
        REQUIRE(buf[9] == 3 && memcmp(buf + 14, "abc", 3) == 0);
        memset(heapp, 0xEE, 32);
        free(heapp);
        REQUIRE(pion_sqlite_bind_int64(two, 2, 9) == 0);
        REQUIRE(pion_sqlite_step(two) == 100);
        int32_t crc = 0;
        REQUIRE(pion_sqlite_column_type(two, 0, &crc) == 5 && crc == 0); // dropped, not dangling
        REQUIRE(pion_sqlite_column_int64(two, 1, &crc) == 9 && crc == 0);
        REQUIRE(pion_sqlite_finalize(two) == 0);
    }
    // No buffer and a limit below the first heap block: still SQLITE_TOOBIG, never past it.
    REQUIRE(pion_sqlite_query_all_binary(st, params, plen, NULL, 0, 20, 0, -1, -1, 0, info, &heap) == 18);
    REQUIRE(heap == NULL);
    {
        int64_t one = prep(db, "SELECT 1");
        REQUIRE(pion_sqlite_query_all_binary(one, NULL, -1, NULL, 0, 18, 0, -1, -1, 0, info, &heap) == 0);
        REQUIRE(heap != NULL && info[PION_SQLITE_INFO_LEN_BYTES] == 18);
        pion_sqlite_free(heap);
        heap = NULL;
        REQUIRE(pion_sqlite_query_all_binary(one, NULL, -1, NULL, 0, 17, 0, -1, -1, 0, info, &heap) == 18);
        REQUIRE(heap == NULL);
        // Numbers from a parameter frame also hold for that call only.
        int64_t num = prep(db, "SELECT ?");
        uint8_t p7[13] = {1, 0, 0, 0, 1, 7, 0, 0, 0, 0, 0, 0, 0};
        REQUIRE(pion_sqlite_query_all_binary(num, p7, 13, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
        REQUIRE(buf[9] == 1 && rd_i64(buf + 10) == 7);
        REQUIRE(pion_sqlite_step(num) == 100);
        int32_t nrc = 0;
        REQUIRE(pion_sqlite_column_type(num, 0, &nrc) == 5);
        REQUIRE(pion_sqlite_query_all_binary(num, p7, 13, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
        REQUIRE(pion_sqlite_query_all_binary(num, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
        REQUIRE(buf[9] == 0); // dropped for a parameterless run too
        // Bridge refusals carry the own-error bit on the plain execute path.
        uint8_t badf[5] = {0, 0, 0, 0, 9};
        int64_t r = pion_sqlite_execute_changes(num, badf, 5);
        REQUIRE(r < 0 && ((-r) & PION_SQLITE_OWN_ERROR_BIT) != 0 && ((-r) & 0xFF) == 21);
        REQUIRE(pion_sqlite_finalize(num) == 0);
        REQUIRE(pion_sqlite_finalize(one) == 0);
    }
    // A buffer too small for the frame: a malloc'd frame with identical bytes.
    REQUIRE(pion_sqlite_query_all_binary(st, params, plen, buf, 16, 0, 0, -1, -1, 0, info, &heap) == 0);
    REQUIRE(heap != NULL && info[PION_SQLITE_INFO_LEN_BYTES] == w && memcmp(heap, want, (size_t)w) == 0);
    pion_sqlite_free(heap);
    heap = NULL;
    // max_bytes: one byte short is SQLITE_TOOBIG (never a truncated frame), exact fits.
    REQUIRE(pion_sqlite_query_all_binary(st, params, plen, buf, sizeof buf, w - 1, 0, -1, -1, 0, info, &heap) == 18);
    REQUIRE(heap == NULL && info[PION_SQLITE_INFO_LEN_BYTES] == 0 && info[PION_SQLITE_INFO_OWN_ERROR] == 1);
    REQUIRE(pion_sqlite_query_all_binary(st, params, plen, buf, 8, w - 1, 0, -1, -1, 0, info, &heap) == 18);
    REQUIRE(heap == NULL);
    REQUIRE(pion_sqlite_query_all_binary(st, params, plen, buf, sizeof buf, w, 0, -1, -1, 0, info, &heap) == 0);
    // Malformed parameter frames are refused before anything runs.
    uint8_t bad[16] = {1, 0, 0, 0, 9};
    REQUIRE(pion_sqlite_query_all_binary(st, bad, 5, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 21);
    uint8_t trunc[8] = {1, 0, 0, 0, 1, 0, 0, 0};
    REQUIRE(pion_sqlite_query_all_binary(st, trunc, 8, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 21);
    uint8_t longtext[12] = {1, 0, 0, 0, 3, 200, 0, 0, 0, 'a', 'b', 'c'};
    REQUIRE(pion_sqlite_query_all_binary(st, longtext, 12, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 21);
    uint8_t two[11] = {2, 0, 0, 0, 0, 0};
    REQUIRE(pion_sqlite_query_all_binary(st, two, 6, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 25);
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, 4, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 21);
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, NULL, 16, 0, 0, -1, -1, 0, info, &heap) == 21);
    REQUIRE(pion_sqlite_finalize(st) == 0);
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 21);

    // Zero rows keep the column count; NULL then empty blob.
    st = prep(db, "SELECT k, n FROM t");
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
    const uint8_t empty[] = {0, 0, 0, 0, 0, 2, 0, 0, 0};
    REQUIRE(info[PION_SQLITE_INFO_LEN_BYTES] == 9 && memcmp(buf, empty, 9) == 0);
    REQUIRE(pion_sqlite_finalize(st) == 0);
    st = prep(db, "SELECT NULL UNION ALL SELECT X''");
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, NULL, 0, 0, 0, -1, -1, 0, info, &heap) == 0);
    const uint8_t nb[] = {0, 2, 0, 0, 0, 1, 0, 0, 0, 0, 4, 0, 0, 0, 0};
    REQUIRE(heap != NULL && info[PION_SQLITE_INFO_LEN_BYTES] == 15 && memcmp(heap, nb, 15) == 0);
    pion_sqlite_free(heap);
    heap = NULL;
    REQUIRE(pion_sqlite_finalize(st) == 0);

    // Many rows of every type (incl. a 1 MiB blob) through a growing heap frame, cell for cell
    // equal to step()+column_*().
    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE big (id INTEGER PRIMARY KEY, s TEXT, r REAL, b BLOB, n INTEGER); "
                                 "INSERT INTO big (s, r, b, n) WITH RECURSIVE q(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM q WHERE i < 3000) "
                                 "SELECT CASE WHEN i % 7 = 0 THEN NULL ELSE 'row-' || i || '-\xe4\xb8\xad' END, i * 0.25, "
                                 "CASE WHEN i % 5 = 0 THEN X'' ELSE randomblob(i % 61) END, CASE WHEN i % 11 = 0 THEN NULL ELSE i * 1000003 END FROM q; "
                                 "INSERT INTO big (s, r, b, n) VALUES ('', -1e308, zeroblob(1048576), -9223372036854775808)") == 0);
    const char *all = "SELECT id, s, r, b, n FROM big ORDER BY id";
    st = prep(db, all);
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, buf, 64, 0, PION_SQLITE_RUN_STATUS, -1, -1, 0, info, &heap) == 0);
    REQUIRE(heap != NULL && info[PION_SQLITE_INFO_ROWS] == 3001 && rd_u32((uint8_t *)heap + 1) == 3001);
    REQUIRE(info[PION_SQLITE_INFO_LEN_BYTES] > 1048576);
    REQUIRE(frame_equals_stepwise(db, all, (const uint8_t *)heap, info[PION_SQLITE_INFO_LEN_BYTES]));
    pion_sqlite_free(heap);
    heap = NULL;
    // max_bytes smaller than the 1 MiB blob row: TOOBIG, nothing leaked (ASan).
    REQUIRE(pion_sqlite_query_all_binary(st, NULL, -1, buf, 64, 1 << 20, 0, -1, -1, 0, info, &heap) == 18 && heap == NULL);
    REQUIRE(pion_sqlite_finalize(st) == 0);

    // execute: bound parameters, changes, statement left reset (read locks released).
    int64_t ins = prep(db, "INSERT INTO t (k, n) VALUES (?, ?)");
    uint8_t p2[32] = {2, 0, 0, 0, 3, 2, 0, 0, 0, 'h', 'i', 1, 42, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(pion_sqlite_execute(ins, p2, 20, PION_SQLITE_RUN_STATUS, -1, -1, 0, info) == 0);
    REQUIRE(info[PION_SQLITE_INFO_CHANGES] == 1 && info[PION_SQLITE_INFO_VM_STEPS] > 0);
    REQUIRE(pion_sqlite_execute(ins, p2, 20, 0, -1, -1, 0, info) == 0);
    REQUIRE(q_i64(db, "SELECT sum(n) FROM t WHERE k = 'hi'") == 84);
    REQUIRE(pion_sqlite_execute(ins, p2, 19, 0, -1, -1, 0, info) == 21);
    // A statement `step` left halted (or on a row) is reset before binding.
    REQUIRE(pion_sqlite_bind_int64(ins, 2, 7) == 0);
    REQUIRE(pion_sqlite_step(ins) == 101);
    REQUIRE(pion_sqlite_execute(ins, p2, 20, 0, -1, -1, 0, info) == 0 && info[PION_SQLITE_INFO_CHANGES] == 1);
    int64_t sel = prep(db, "SELECT n FROM t WHERE n = ?");
    uint8_t p42[13] = {1, 0, 0, 0, 1, 42, 0, 0, 0, 0, 0, 0, 0};
    REQUIRE(pion_sqlite_bind_int64(sel, 1, 42) == 0);
    REQUIRE(pion_sqlite_step(sel) == 100);
    REQUIRE(pion_sqlite_query_all_binary(sel, p42, 13, buf, sizeof buf, 0, 0, -1, -1, 0, info, &heap) == 0);
    REQUIRE(info[PION_SQLITE_INFO_ROWS] == 3);
    REQUIRE(pion_sqlite_finalize(sel) == 0);
    REQUIRE(pion_sqlite_execute(ins, NULL, -1, 0, -1, -1, 0, NULL) == 21);
    REQUIRE(pion_sqlite_finalize(ins) == 0);
    REQUIRE(pion_sqlite_close(db) == 0);
}

static int contains(const void *hay, int64_t n, const char *needle) {
    size_t k = strlen(needle);
    for (int64_t i = 0; i + (int64_t)k <= n; i++) {
        if (memcmp((const char *)hay + i, needle, k) == 0) {
            return 1;
        }
    }
    return 0;
}

static void test_exec_all(void) {
    tmp_remove_db("vac.db");
    char path[320];
    tmp_path(path, sizeof path, "vac.db");
    int64_t db = pion_sqlite_open(path, RW_CREATE, 1000);
    REQUIRE(db > 0);
    const char *setup = "PRAGMA auto_vacuum = INCREMENTAL; VACUUM; PRAGMA journal_mode = WAL; "
                        "CREATE TABLE bloat (id INTEGER PRIMARY KEY, pad BLOB); "
                        "INSERT INTO bloat (pad) WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 504) "
                        "SELECT zeroblob(3500) FROM r; DELETE FROM bloat;";
    int32_t ext = -1;
    REQUIRE(pion_sqlite_exec_all(db, setup, (int32_t)strlen(setup), &ext, NULL, NULL) == 0 && ext == 0);
    REQUIRE(q_i64(db, "PRAGMA auto_vacuum") == 2);
    int64_t before = q_i64(db, "PRAGMA freelist_count");
    REQUIRE(before >= 500 && before <= 512);
    const char *vac = "PRAGMA incremental_vacuum(256)";
    REQUIRE(pion_sqlite_exec_all(db, vac, (int32_t)strlen(vac), &ext, NULL, NULL) == 0);
    REQUIRE(q_i64(db, "PRAGMA freelist_count") == before - 256);
    // A prepared single step stops after the first page: exec_all is what drains it.
    int64_t once = prep(db, vac);
    REQUIRE(pion_sqlite_step(once) == 100);
    REQUIRE(pion_sqlite_finalize(once) == 0);
    REQUIRE(q_i64(db, "PRAGMA freelist_count") == before - 257);
    REQUIRE(pion_sqlite_exec_all(db, vac, (int32_t)strlen(vac), &ext, NULL, NULL) == 0);
    REQUIRE(q_i64(db, "PRAGMA freelist_count") == 0);

    // Errors: extended code and SQLite's own message, captured under the same lock.
    const char *ddl = "CREATE TABLE u (k TEXT UNIQUE); INSERT INTO u VALUES ('a'); INSERT INTO u VALUES ('a')";
    void *msg = NULL;
    int64_t mlen = 0;
    REQUIRE(pion_sqlite_exec_all(db, ddl, (int32_t)strlen(ddl), &ext, &msg, &mlen) == 19);
    REQUIRE(ext == 2067 && msg != NULL && mlen > 0);
    REQUIRE(contains(msg, mlen, "UNIQUE"));
    pion_sqlite_free(msg);
    REQUIRE(pion_sqlite_exec_all(db, "SELEC 1", 7, &ext, &msg, &mlen) == 1 && ext == 1 && msg != NULL);
    pion_sqlite_free(msg);
    // No-ops, embedded NUL and a length that does not match the C string.
    const char *noops[] = {"", "   \n\t  ", "-- noop", "/* block */ -- noop\n"};
    for (int i = 0; i < 4; i++) {
        REQUIRE(pion_sqlite_exec_all(db, noops[i], (int32_t)strlen(noops[i]), &ext, NULL, NULL) == 0);
    }
    const char nul[] = "SELECT 1\0; SELECT 2";
    REQUIRE(pion_sqlite_exec_all(db, nul, (int32_t)sizeof(nul) - 1, &ext, NULL, NULL) == 21 && ext == 21);
    REQUIRE(pion_sqlite_exec_all(db, "SELECT 1", 3, &ext, NULL, NULL) == 21);
    REQUIRE(pion_sqlite_exec_all(db, NULL, 0, &ext, NULL, NULL) == 21);
    REQUIRE(pion_sqlite_close(db) == 0);
    REQUIRE(pion_sqlite_exec_all(db, "SELECT 1", 8, &ext, NULL, NULL) == 21);
    tmp_remove_db("vac.db");
}


// ===================================================================================
// v0.3.0: online backup
// ===================================================================================

static int64_t bk(int64_t src, int64_t dst, int32_t pages, int32_t sleep, int64_t deadline,
                  int32_t give_way, int64_t *info) {
    return pion_sqlite_backup(src, "main", dst, "main", pages, sleep, deadline, give_way, info);
}

static void exec_ok(int64_t db, const char *sql) {
    int32_t ext = 0;
    void *msg = NULL;
    int64_t n = 0;
    int32_t rc = pion_sqlite_exec_all(db, sql, (int32_t)strlen(sql), &ext, &msg, &n);
    if (rc != 0) {
        fprintf(stderr, "exec_all failed (%d/%d): %s: %.*s\n", rc, ext, sql, (int)n, (const char *)msg);
    }
    pion_sqlite_free(msg);
    REQUIRE(rc == 0);
}

// Text of the first cell of `sql` (caller frees).
static char *q_text(int64_t db, const char *sql) {
    int64_t st = prep(db, sql);
    REQUIRE(pion_sqlite_step(st) == 100);
    int64_t n = 0;
    int32_t rc = 0;
    void *p = pion_sqlite_column_text(st, 0, &n, &rc);
    REQUIRE(rc == 0);
    char *out = (char *)malloc((size_t)n + 1u);
    REQUIRE(out != NULL);
    if (n > 0) {
        memcpy(out, p, (size_t)n);
    }
    out[n] = '\0';
    pion_sqlite_free(p);
    REQUIRE(pion_sqlite_finalize(st) == 0);
    return out;
}

static void require_integrity_ok(int64_t db) {
    char *ok = q_text(db, "PRAGMA integrity_check");
    REQUIRE(strcmp(ok, "ok") == 0);
    free(ok);
}

// Every row of `sql` read from both connections is identical (ints and texts, same order).
static void require_same_rows(int64_t a, int64_t b, const char *sql, int64_t expect_rows) {
    int64_t sa = prep(a, sql);
    int64_t sb = prep(b, sql);
    int32_t rc = 0;
    int32_t cols = pion_sqlite_column_count(sa, &rc);
    REQUIRE(rc == 0 && cols == pion_sqlite_column_count(sb, &rc));
    int64_t rows = 0;
    for (;;) {
        int32_t ra = pion_sqlite_step(sa);
        int32_t rb = pion_sqlite_step(sb);
        REQUIRE(ra == rb);
        if (ra == 101) {
            break;
        }
        REQUIRE(ra == 100);
        for (int32_t c = 0; c < cols; c++) {
            int64_t na = 0, nb = 0;
            void *pa = pion_sqlite_column_blob(sa, c, &na, &rc);
            REQUIRE(rc == 0);
            void *pb = pion_sqlite_column_blob(sb, c, &nb, &rc);
            REQUIRE(rc == 0);
            REQUIRE(na == nb && (na == 0 || memcmp(pa, pb, (size_t)na) == 0));
            pion_sqlite_free(pa);
            pion_sqlite_free(pb);
        }
        rows++;
    }
    REQUIRE(rows == expect_rows);
    REQUIRE(pion_sqlite_finalize(sa) == 0);
    REQUIRE(pion_sqlite_finalize(sb) == 0);
}

static void test_backup_validation(void) {
    int64_t info[PION_SQLITE_BACKUP_INFO_LEN];
    int64_t a = pion_sqlite_open(":memory:", RW_CREATE, 0);
    int64_t b = pion_sqlite_open(":memory:", RW_CREATE, 0);
    REQUIRE(a > 0 && b > 0);
    exec_ok(a, "CREATE TABLE t (x); INSERT INTO t VALUES (1)");

    // Self-backup is refused up front (never deadlocks on its own conn_lock).
    REQUIRE(bk(a, a, 100, 0, -1, 0, info) == 21);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_STEPS] == 0 && info[PION_SQLITE_BACKUP_INFO_REMAINING] == -1);
    // Forged, zero and stale handles; bad arguments.
    REQUIRE(bk(0, b, 100, 0, -1, 0, info) == 21);
    REQUIRE(bk(a, -7, 100, 0, -1, 0, info) == 21);
    REQUIRE(bk(a, 0x7FFFFFFF0001LL, 100, 0, -1, 0, info) == 21);
    REQUIRE(bk(a, b, 0, 0, -1, 0, info) == 21);
    REQUIRE(bk(a, b, 100, -1, -1, 0, info) == 21);
    REQUIRE(bk(a, b, 100, PION_SQLITE_BACKUP_MAX_SLEEP_MS + 1, -1, 0, info) == 21);
    REQUIRE(pion_sqlite_backup(a, NULL, b, "main", 100, 0, -1, 0, info) == 21);
    REQUIRE(pion_sqlite_backup(a, "main", b, "", 100, 0, -1, 0, info) == 21);
    REQUIRE(pion_sqlite_backup(a, "main", b, "main", 100, 0, -1, 0, NULL) == 0); // info optional
    // An unknown schema name is SQLite's error, left on the destination.
    REQUIRE(pion_sqlite_backup(a, "nosuch", b, "main", 100, 0, -1, 0, info) == 1);
    int64_t n = 0;
    void *m = pion_sqlite_errmsg(b, &n);
    REQUIRE(contains(m, n, "nosuch"));
    pion_sqlite_free(m);

    // A destination with an open read transaction cannot be overwritten (sqlite3_backup_init).
    exec_ok(b, "CREATE TABLE r (y); INSERT INTO r VALUES (1), (2)");
    int64_t open_read = prep(b, "SELECT y FROM r");
    REQUIRE(pion_sqlite_step(open_read) == 100);
    REQUIRE(bk(a, b, 100, 0, -1, 0, info) == 1);
    REQUIRE(pion_sqlite_finalize(open_read) == 0);

    // All in one step (-1) and page by page give the same copy; the source stays usable.
    REQUIRE(bk(a, b, -1, 0, -1, 0, info) == 0);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_REMAINING] == 0 && info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] >= 2);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_STEPS] == 1 && info[PION_SQLITE_BACKUP_INFO_BY] == 0);
    REQUIRE(q_i64(b, "SELECT count(*) FROM t") == 1);
    REQUIRE(q_i64(b, "SELECT count(*) FROM sqlite_schema WHERE name = 'r'") == 0); // replaced
    exec_ok(a, "INSERT INTO t VALUES (2)");
    REQUIRE(bk(a, b, 1, 0, -1, 0, info) == 0);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_STEPS] == info[PION_SQLITE_BACKUP_INFO_PAGECOUNT]);
    REQUIRE(q_i64(b, "SELECT sum(x) FROM t") == 3);
    // Restore direction (b -> a) through the same entry point.
    exec_ok(b, "INSERT INTO t VALUES (10)");
    REQUIRE(bk(b, a, 100, 0, -1, 0, info) == 0);
    REQUIRE(q_i64(a, "SELECT sum(x) FROM t") == 13);

    // Closed handles.
    REQUIRE(pion_sqlite_close(b) == 0);
    REQUIRE(bk(a, b, 100, 0, -1, 0, info) == 21);
    REQUIRE(bk(b, a, 100, 0, -1, 0, info) == 21);
    REQUIRE(pion_sqlite_close(a) == 0);
}

// A live WAL database with committed frames never checkpointed and another connection's open
// write transaction is copied consistently (committed rows only) while it stays in use.
static void test_backup_hot_wal(void) {
    tmp_remove_db("hot.db");
    tmp_remove_db("hot_copy.db");
    char path[320], copy[320];
    tmp_path(path, sizeof path, "hot.db");
    tmp_path(copy, sizeof copy, "hot_copy.db");
    int64_t src = pion_sqlite_open(path, RW_CREATE, 1000);
    REQUIRE(src > 0);
    exec_ok(src, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; "
                 "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, b BLOB); CREATE INDEX t_v ON t(v)");
    exec_ok(src, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3000) "
                 "INSERT INTO t (v, b) SELECT printf('row-%05d', i), randomblob(200) FROM n");
    char wal[340];
    snprintf(wal, sizeof wal, "%s-wal", path);
    FILE *wf = fopen(wal, "rb");
    REQUIRE(wf != NULL);
    REQUIRE(fseek(wf, 0, SEEK_END) == 0 && ftell(wf) > 100000); // the rows live in the WAL only
    fclose(wf);

    // Another connection holds an uncommitted write transaction on the same file.
    int64_t writer = pion_sqlite_open(path, RW_CREATE, 1000);
    REQUIRE(writer > 0);
    exec_ok(writer, "BEGIN IMMEDIATE; INSERT INTO t (v) VALUES ('uncommitted'); "
                    "DELETE FROM t WHERE id <= 100");

    int64_t dst = pion_sqlite_open(copy, RW_CREATE, 1000);
    REQUIRE(dst > 0);
    int64_t info[PION_SQLITE_BACKUP_INFO_LEN];
    REQUIRE(bk(src, dst, 16, 1, -1, 0, info) == 0);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_REMAINING] == 0);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] > 100);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_STEPS] >= info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] / 16);
    require_integrity_ok(dst);
    REQUIRE(q_i64(dst, "SELECT count(*) FROM t") == 3000);
    REQUIRE(q_i64(dst, "SELECT count(*) FROM t WHERE v = 'uncommitted'") == 0);
    require_same_rows(src, dst, "SELECT id, v, b FROM t ORDER BY id", 3000);

    // The source keeps working; the writer commits; a second backup sees it.
    exec_ok(writer, "COMMIT");
    REQUIRE(q_i64(src, "SELECT count(*) FROM t") == 2901);
    REQUIRE(bk(src, dst, -1, 0, -1, 0, info) == 0);
    require_integrity_ok(dst);
    require_same_rows(src, dst, "SELECT id, v, b FROM t ORDER BY id", 2901);
    REQUIRE(pion_sqlite_close(dst) == 0);

    // The copy reopens as a standalone database.
    dst = pion_sqlite_open(copy, 1, 0);
    REQUIRE(dst > 0);
    require_integrity_ok(dst);
    REQUIRE(q_i64(dst, "SELECT count(*) FROM t WHERE v = 'uncommitted'") == 1);
    REQUIRE(pion_sqlite_close(dst) == 0);
    REQUIRE(pion_sqlite_close(writer) == 0);
    REQUIRE(pion_sqlite_close(src) == 0);
    tmp_remove_db("hot.db");
    tmp_remove_db("hot_copy.db");
}

typedef struct backup_ctx {
    int64_t src;
    int64_t dst;
    int64_t deadline_ns;
    int32_t give_way;
    int32_t rc;
    int64_t info[PION_SQLITE_BACKUP_INFO_LEN];
    atomic_int started;
    atomic_int done;
} backup_ctx_t;

static void *run_backup(void *arg) {
    backup_ctx_t *c = (backup_ctx_t *)arg;
    atomic_store(&c->started, 1);
    c->rc = (int32_t)bk(c->src, c->dst, 4, 1, c->deadline_ns, c->give_way, c->info);
    atomic_store(&c->done, 1);
    return NULL;
}

static void *run_backup_long_sleep(void *arg) {
    backup_ctx_t *c = (backup_ctx_t *)arg;
    atomic_store(&c->started, 1);
    c->rc = (int32_t)bk(c->src, c->dst, 4, PION_SQLITE_BACKUP_MAX_SLEEP_MS, -1, 0, c->info);
    atomic_store(&c->done, 1);
    return NULL;
}

// Starts a backup into a destination file another connection holds exclusively, so every step
// is SQLITE_BUSY until something stops it.
static void start_blocked_backup(backup_ctx_t *c, pthread_t *t, int64_t src, int64_t dst,
                                 int64_t deadline_ns, int32_t give_way) {
    memset(c, 0, sizeof *c);
    c->src = src;
    c->dst = dst;
    c->deadline_ns = deadline_ns;
    c->give_way = give_way;
    REQUIRE(pthread_create(t, NULL, run_backup, c) == 0);
    while (!atomic_load(&c->started)) {
    }
}

static void test_backup_stops(void) {
    tmp_remove_db("big.db");
    tmp_remove_db("locked.db");
    char big[320], locked[320];
    tmp_path(big, sizeof big, "big.db");
    tmp_path(locked, sizeof locked, "locked.db");
    int64_t src = pion_sqlite_open(big, RW_CREATE, 0);
    REQUIRE(src > 0);
    exec_ok(src, "CREATE TABLE t (id INTEGER PRIMARY KEY, b BLOB); "
                 "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1200) "
                 "INSERT INTO t (b) SELECT randomblob(1000) FROM n");
    int64_t dst = pion_sqlite_open(locked, RW_CREATE, 0); // no busy handler: steps report BUSY
    REQUIRE(dst > 0);
    exec_ok(dst, "CREATE TABLE keep (k); INSERT INTO keep VALUES (42)");
    int64_t holder = pion_sqlite_open(locked, RW_CREATE, 0);
    REQUIRE(holder > 0);
    int64_t info[PION_SQLITE_BACKUP_INFO_LEN];

    // 1. A deadline already due stops before the first step.
    REQUIRE(bk(src, dst, 4, 0, 0, 0, info) == 9);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BUDGET_DEADLINE);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_STEPS] == 0);
    // 2. A raised yield flag (on either side) stops a give_way backup; without give_way it runs.
    REQUIRE(pion_sqlite_set_yield(dst, 1) == 0);
    REQUIRE(bk(src, dst, 4, 0, -1, 1, info) == 9);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BUDGET_YIELD);
    REQUIRE(pion_sqlite_set_yield(dst, 0) == 0);
    REQUIRE(q_i64(dst, "SELECT k FROM keep") == 42); // untouched

    exec_ok(holder, "BEGIN EXCLUSIVE; INSERT INTO keep VALUES (1)");
    // 3. Deadline while the destination stays locked: SQLITE_BUSY, stopped by the deadline. The
    // verdict rests on the result and on step accounting, never on how many steps a loaded host
    // fits into the window: every step was a busy one, at least one ran, the call returned no
    // earlier than the deadline and well before a generous bound.
    int64_t t0 = pion_sqlite_monotonic_ns();
    REQUIRE(bk(src, dst, 4, 1, t0 + 60000000LL, 0, info) == 5);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BUDGET_DEADLINE);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_BUSY] >= 1);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_BUSY] == info[PION_SQLITE_BACKUP_INFO_STEPS]);
    REQUIRE(pion_sqlite_monotonic_ns() - t0 >= 60000000LL);
    REQUIRE(pion_sqlite_monotonic_ns() - t0 < 10000000000LL);
    // 3a. Busy steps are retried, not fatal: once the holder lets go, a backup that has no
    // deadline completes. Whatever the interleaving, its final step is not a busy one.
    {
        char other[320];
        tmp_remove_db("locked2.db");
        tmp_path(other, sizeof other, "locked2.db");
        int64_t dst2 = pion_sqlite_open(other, RW_CREATE, 0);
        int64_t holder2 = pion_sqlite_open(other, RW_CREATE, 0);
        REQUIRE(dst2 > 0 && holder2 > 0);
        exec_ok(holder2, "BEGIN EXCLUSIVE; CREATE TABLE x (v)");
        backup_ctx_t c;
        pthread_t t;
        start_blocked_backup(&c, &t, src, dst2, -1, 0);
        exec_ok(holder2, "ROLLBACK");
        REQUIRE(pthread_join(t, NULL) == 0);
        REQUIRE(c.rc == 0);
        REQUIRE(c.info[PION_SQLITE_BACKUP_INFO_REMAINING] == 0);
        REQUIRE(c.info[PION_SQLITE_BACKUP_INFO_BUSY] < c.info[PION_SQLITE_BACKUP_INFO_STEPS]);
        REQUIRE(q_i64(dst2, "SELECT count(*) FROM t") == 1200);
        REQUIRE(pion_sqlite_close(holder2) == 0);
        REQUIRE(pion_sqlite_close(dst2) == 0);
        tmp_remove_db("locked2.db");
    }

    // 3b. A long sleep_ms never outlives the deadline (slept in slices capped at the deadline).
    // The bound only has to tell "the deadline" from "the 5 s sleep".
    t0 = pion_sqlite_monotonic_ns();
    REQUIRE(bk(src, dst, 4, 5000, t0 + 50000000LL, 0, info) == 5);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BUDGET_DEADLINE);
    REQUIRE(pion_sqlite_monotonic_ns() - t0 < 2500000000LL);
    // 3c. ...nor delays a close / interrupt by more than a slice.
    {
        backup_ctx_t c;
        memset(&c, 0, sizeof c);
        c.src = src;
        c.dst = dst;
        c.deadline_ns = -1;
        pthread_t t;
        REQUIRE(pthread_create(&t, NULL, run_backup_long_sleep, &c) == 0);
        while (!atomic_load(&c.started)) {
        }
        sleep_ms(10);
        int64_t i0 = pion_sqlite_monotonic_ns();
        REQUIRE(pion_sqlite_interrupt(dst) == 0);
        REQUIRE(pthread_join(t, NULL) == 0);
        REQUIRE(pion_sqlite_monotonic_ns() - i0 < 1000000000LL); // not the 10 s sleep_ms
        REQUIRE(c.rc == 9 && c.info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BACKUP_BY_INTERRUPT);
    }

    // 4. interrupt() on the source, then on the destination, from another thread.
    for (int side = 0; side < 2; side++) {
        backup_ctx_t c;
        pthread_t t;
        start_blocked_backup(&c, &t, src, dst, -1, 0);
        int64_t w0 = pion_sqlite_monotonic_ns();
        while (!atomic_load(&c.done)) {
            sleep_ms(2);
            REQUIRE(pion_sqlite_interrupt(side == 0 ? src : dst) == 0);
            REQUIRE(pion_sqlite_monotonic_ns() - w0 < 10000000000LL);
        }
        REQUIRE(pthread_join(t, NULL) == 0);
        REQUIRE(c.rc == 9 && c.info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BACKUP_BY_INTERRUPT);
    }
    // 5. set_yield from another thread stops a give_way backup that is waiting on the lock.
    {
        backup_ctx_t c;
        pthread_t t;
        start_blocked_backup(&c, &t, src, dst, -1, 1);
        sleep_ms(5);
        REQUIRE(pion_sqlite_set_yield(src, 1) == 0);
        REQUIRE(pthread_join(t, NULL) == 0);
        REQUIRE(c.rc == 9 && c.info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BUDGET_YIELD);
        REQUIRE(pion_sqlite_set_yield(src, 0) == 0);
    }
    exec_ok(holder, "ROLLBACK");
    // Both connections are still usable and the destination is as it was.
    REQUIRE(q_i64(dst, "SELECT k FROM keep") == 42);
    REQUIRE(q_i64(src, "SELECT count(*) FROM t") == 1200);
    require_integrity_ok(dst);

    // 6. close() of the source while a backup is blocked: close waits for it, the backup stops
    //    with SQLITE_INTERRUPT (closing), and the handle is gone afterwards.
    exec_ok(holder, "BEGIN EXCLUSIVE; INSERT INTO keep VALUES (1)");
    {
        backup_ctx_t c;
        pthread_t t;
        start_blocked_backup(&c, &t, src, dst, -1, 0);
        sleep_ms(3);
        REQUIRE(pion_sqlite_close(src) == 0);
        REQUIRE(pthread_join(t, NULL) == 0);
        REQUIRE(c.rc == 9 && c.info[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BACKUP_BY_CLOSING);
        REQUIRE(bk(src, dst, 4, 0, -1, 0, info) == 21);
    }
    exec_ok(holder, "ROLLBACK");
    // 7. Once the lock is gone the same backup completes, a large one page group at a time.
    src = pion_sqlite_open(big, RW_CREATE, 0);
    REQUIRE(src > 0);
    REQUIRE(bk(src, dst, 4, 0, -1, 0, info) == 0);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] > 250);
    REQUIRE(info[PION_SQLITE_BACKUP_INFO_STEPS] == (info[PION_SQLITE_BACKUP_INFO_PAGECOUNT] + 3) / 4);
    require_integrity_ok(dst);
    require_same_rows(src, dst, "SELECT id, b FROM t ORDER BY id", 1200);
    REQUIRE(pion_sqlite_close(holder) == 0);
    REQUIRE(pion_sqlite_close(dst) == 0);
    REQUIRE(pion_sqlite_close(src) == 0);
    tmp_remove_db("big.db");
    tmp_remove_db("locked.db");
}

// Opposite-direction backups (a -> b, b -> a), a writer on a, and an interrupter that finally
// closes both, all at once: no deadlock (a lock-order inversion would hang or trip TSan), no
// use-after-free, and only the documented codes.
typedef struct abba_ctx {
    int64_t a;
    int64_t b;
    atomic_int go;
    atomic_int backups_ok;
    atomic_int writes_ok;
} abba_ctx_t;

static void *abba_backup(void *arg, int forward) {
    abba_ctx_t *c = (abba_ctx_t *)arg;
    while (!atomic_load(&c->go)) {
    }
    for (;;) {
        int64_t info[PION_SQLITE_BACKUP_INFO_LEN];
        int32_t rc = (int32_t)(forward ? bk(c->a, c->b, 2, 0, -1, 0, info)
                                       : bk(c->b, c->a, 2, 0, -1, 0, info));
        if (rc == 21) {
            break; // one side closed
        }
        REQUIRE(rc == 0 || rc == 9);
        if (rc == 0) {
            atomic_fetch_add(&c->backups_ok, 1);
        }
    }
    return NULL;
}

static void *abba_forward(void *arg) { return abba_backup(arg, 1); }
static void *abba_backward(void *arg) { return abba_backup(arg, 0); }

static void *abba_writer(void *arg) {
    abba_ctx_t *c = (abba_ctx_t *)arg;
    while (!atomic_load(&c->go)) {
    }
    for (int i = 0;; i++) {
        int32_t rc = pion_sqlite_exec(c->a, "INSERT INTO t (v) VALUES (randomblob(300))");
        if (rc == 21) {
            break;
        }
        REQUIRE(rc == 0 || rc == 9 || rc == 1); // 1: the table vanished under a b -> a restore
        if (rc == 1) {
            (void)pion_sqlite_exec(c->a, "CREATE TABLE IF NOT EXISTS t (v)");
        }
        if (rc == 0) {
            atomic_fetch_add(&c->writes_ok, 1);
        }
        (void)i;
    }
    return NULL;
}

static void test_backup_abba(void) {
    int64_t t0 = pion_sqlite_monotonic_ns();
    int rounds = 12;
    for (int round = 0; round < rounds; round++) {
        abba_ctx_t c;
        memset(&c, 0, sizeof c);
        c.a = pion_sqlite_open(":memory:", RW_CREATE, 0);
        c.b = pion_sqlite_open(":memory:", RW_CREATE, 0);
        REQUIRE(c.a > 0 && c.b > 0);
        // Alternate which connection gets the lower slot.
        if (round & 1) {
            int64_t tmp = c.a;
            c.a = c.b;
            c.b = tmp;
        }
        exec_ok(c.a, "CREATE TABLE t (v); INSERT INTO t VALUES (1)");
        exec_ok(c.b, "CREATE TABLE t (v); INSERT INTO t VALUES (2)");
        pthread_t f, bw, w;
        REQUIRE(pthread_create(&f, NULL, abba_forward, &c) == 0);
        REQUIRE(pthread_create(&bw, NULL, abba_backward, &c) == 0);
        REQUIRE(pthread_create(&w, NULL, abba_writer, &c) == 0);
        atomic_store(&c.go, 1);
        // The interrupter: a burst of interrupts on both handles, then close both.
        for (int k = 0; k < 40 + round * 5; k++) {
            REQUIRE(pion_sqlite_interrupt(k & 1 ? c.a : c.b) == 0);
            if (k % 8 == 0) {
                sleep_ms(1);
            }
        }
        while (atomic_load(&c.backups_ok) < 4) {
            sleep_ms(1);
            REQUIRE(pion_sqlite_monotonic_ns() - t0 < 60000000000LL);
        }
        if (round & 2) {
            REQUIRE(pion_sqlite_close(c.a) == 0);
            REQUIRE(pion_sqlite_close(c.b) == 0);
        } else {
            REQUIRE(pion_sqlite_close(c.b) == 0);
            REQUIRE(pion_sqlite_close(c.a) == 0);
        }
        REQUIRE(pthread_join(f, NULL) == 0);
        REQUIRE(pthread_join(bw, NULL) == 0);
        REQUIRE(pthread_join(w, NULL) == 0);
        REQUIRE(pion_sqlite_interrupt(c.a) == 21 && pion_sqlite_interrupt(c.b) == 21);
    }
    // Every slot was released: the table can still be filled to its limit and emptied again.
    int64_t hs[512];
    int opened = 0;
    for (; opened < 512; opened++) {
        hs[opened] = pion_sqlite_open(":memory:", RW_CREATE, 0);
        if (hs[opened] <= 0) {
            break;
        }
    }
    REQUIRE(opened == 512);
    for (int i = 0; i < opened; i++) {
        REQUIRE(pion_sqlite_close(hs[i]) == 0);
    }
}

static void test_db_filename(void);

static void run_v030_tests(void) {
    test_backup_validation();
    test_backup_hot_wal();
    test_backup_stops();
    test_db_filename();
    test_backup_abba();
}

static void run_v020_tests(void) {
    tmp_dir_make();
    char ver_ok = pion_sqlite_libversion_number() >= 3037000;
    REQUIRE(ver_ok);
    int64_t vlen = 0;
    void *ver = pion_sqlite_libversion(&vlen);
    REQUIRE(ver != NULL && vlen >= 5 && ((char *)ver)[0] == '3');
    pion_sqlite_free(ver);
    int64_t a = pion_sqlite_monotonic_ns();
    int64_t b = pion_sqlite_monotonic_ns();
    REQUIRE(a > 0 && b >= a);
    REQUIRE(pion_sqlite_interrupt(0) == 21 && pion_sqlite_interrupt(-5) == 21);
    REQUIRE(pion_sqlite_drain_commits(0x7FFFFFFF0001LL, NULL) == 0);

    test_commit_hook_and_cache_status();
    test_stmt_status();
    test_budget_gate();
    test_query_all_binary();
    test_exec_all();
    test_cross_thread_interrupt();
    run_v030_tests();
    REQUIRE(rmdir(g_tmp_dir) == 0);
}

// v0.4.0: sqlite3_db_filename for file, attached, in-memory, temporary and closed databases.
static int fname_is(int64_t db, const char *schema, const char *want_suffix, int32_t want_rc) {
    int64_t n = -1;
    int32_t rc = -1;
    char *p = (char *)pion_sqlite_db_filename(db, schema, (int32_t)strlen(schema), &n, &rc);
    int ok;
    if (want_suffix == NULL) {
        ok = p == NULL && n == 0 && rc == want_rc;
    } else {
        size_t sl = strlen(want_suffix);
        ok = p != NULL && rc == 0 && n > 0 && p[0] == '/' && (size_t)n >= sl &&
             memcmp(p + n - (int64_t)sl, want_suffix, sl) == 0 && memchr(p, 0, (size_t)n) == NULL;
    }
    if (!ok) {
        fprintf(stderr, "db_filename(%s): got %.*s rc=%d\n", schema, p ? (int)n : 4, p ? p : "NULL", (int)rc);
    }
    pion_sqlite_free(p);
    return ok;
}

typedef struct fname_race {
    int64_t db;
    atomic_int stop;
    atomic_int bad;
} fname_race_t;

static void *fname_reader(void *arg) {
    fname_race_t *r = (fname_race_t *)arg;
    while (!atomic_load(&r->stop)) {
        int64_t n = 0;
        int32_t rc = -1;
        char *p = (char *)pion_sqlite_db_filename(r->db, "main", 4, &n, &rc);
        // Either the name (connection open) or MISUSE (closed under us); never anything else.
        if (!((p != NULL && rc == 0 && n > 0) || (p == NULL && rc == 21))) {
            atomic_fetch_add(&r->bad, 1);
        }
        pion_sqlite_free(p);
        if (rc == 21) {
            break;
        }
    }
    return NULL;
}

static void test_db_filename(void) {
    tmp_remove_db("fname.db");
    tmp_remove_db("fname_aux.db");
    char path[320], aux[320], sql[400];
    tmp_path(path, sizeof path, "fname.db");
    tmp_path(aux, sizeof aux, "fname_aux.db");
    int64_t db = pion_sqlite_open(path, RW_CREATE, 0);
    REQUIRE(db > 0);
    REQUIRE(fname_is(db, "main", "/fname.db", 0));
    REQUIRE(fname_is(db, "temp", NULL, 0));       // temp schema: no file
    REQUIRE(fname_is(db, "nope", NULL, 0));       // no such schema
    REQUIRE(fname_is(db, "", NULL, 0));
    snprintf(sql, sizeof sql, "ATTACH '%s' AS aux", aux);
    exec_ok(db, sql);
    exec_ok(db, "ATTACH ':memory:' AS mem");
    REQUIRE(fname_is(db, "aux", "/fname_aux.db", 0));
    REQUIRE(fname_is(db, "AUX", "/fname_aux.db", 0)); // schema names are case-insensitive
    REQUIRE(fname_is(db, "mem", NULL, 0));
    // Bad schema arguments.
    int64_t n = 7;
    int32_t rc = 0;
    REQUIRE(pion_sqlite_db_filename(db, NULL, 0, &n, &rc) == NULL && rc == 21 && n == 0);
    REQUIRE(pion_sqlite_db_filename(db, "ma\0in", 5, &n, &rc) == NULL && rc == 21);
    REQUIRE(pion_sqlite_db_filename(db, "main", -1, &n, &rc) == NULL && rc == 21);
    exec_ok(db, "DETACH aux");
    REQUIRE(fname_is(db, "aux", NULL, 0));

    // In-memory and anonymous temporary databases have no file.
    int64_t mem = pion_sqlite_open(":memory:", RW_CREATE, 0);
    int64_t anon = pion_sqlite_open("", RW_CREATE, 0);
    REQUIRE(mem > 0 && anon > 0);
    REQUIRE(fname_is(mem, "main", NULL, 0));
    REQUIRE(fname_is(anon, "main", NULL, 0));
    REQUIRE(pion_sqlite_close(mem) == 0);
    REQUIRE(pion_sqlite_close(anon) == 0);
    // Closed, forged and zero handles: MISUSE, never a stale name.
    REQUIRE(fname_is(mem, "main", NULL, 21));
    REQUIRE(fname_is(0, "main", NULL, 21));
    REQUIRE(fname_is(0x7FFFFFFF0001LL, "main", NULL, 21));

    // Readers racing close see the name or MISUSE, nothing else (TSan / ASan cover the copy).
    fname_race_t r;
    memset(&r, 0, sizeof r);
    r.db = db;
    pthread_t th[3];
    for (int i = 0; i < 3; i++) {
        REQUIRE(pthread_create(&th[i], NULL, fname_reader, &r) == 0);
    }
    sleep_ms(5);
    REQUIRE(pion_sqlite_close(db) == 0);
    atomic_store(&r.stop, 1);
    for (int i = 0; i < 3; i++) {
        REQUIRE(pthread_join(th[i], NULL) == 0);
    }
    REQUIRE(atomic_load(&r.bad) == 0);
    REQUIRE(fname_is(db, "main", NULL, 21));
    tmp_remove_db("fname.db");
    tmp_remove_db("fname_aux.db");
}

static void pion_sqlite_test_samples_and_columns(void) {
    int64_t start_mem = pion_sqlite_db_memory_used();
    int64_t db = pion_sqlite_open(":memory:", RW_CREATE, 0);
    int64_t baseline = pion_sqlite_db_memory_used();
    REQUIRE(db > 0 && baseline > start_mem);
    int64_t other = pion_sqlite_open(":memory:", RW_CREATE, 0);
    REQUIRE(other > 0 && pion_sqlite_db_memory_used() > baseline);
    REQUIRE(pion_sqlite_close(other) == 0 && pion_sqlite_db_memory_used() == baseline);
    REQUIRE(pion_sqlite_db_memory_highwater(1) > baseline);
    REQUIRE(pion_sqlite_db_memory_highwater(0) == baseline);
    exec_ok(db, "CREATE TABLE t(v); INSERT INTO t VALUES(zeroblob(65536))");
    // The setup counts once. Leave the sample one completed run away from refresh.
    for (int i = 0; i < 62; i++) REQUIRE(pion_sqlite_exec(db, "SELECT 1") == 0);
    int64_t scan = prep(db, "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL "
                            "SELECT x+1 FROM r WHERE x<128) SELECT x FROM r");
    for (int i = 0; i < 128; i++) {
        REQUIRE(pion_sqlite_step(scan) == 100);
        REQUIRE(pion_sqlite_db_memory_used() == baseline);
    }
    REQUIRE(pion_sqlite_step(scan) == 101);
    REQUIRE(pion_sqlite_db_memory_used() > baseline);
    REQUIRE(pion_sqlite_finalize(scan) == 0);
    baseline = pion_sqlite_db_memory_used();
    exec_ok(db, "INSERT INTO t VALUES(zeroblob(65536))");
    for (int i = 0; i < 63; i++) REQUIRE(pion_sqlite_exec(db, "SELECT 1") == 0);
    REQUIRE(pion_sqlite_db_memory_used() > baseline);
    REQUIRE(pion_sqlite_db_release_memory(db) == 0);
    int64_t sum = 0, pair[2];
    for (int op = 1; op <= 3; op++) {
        REQUIRE(pion_sqlite_db_status(db, op, 0, pair) == 0);
        sum += pair[0];
    }
    REQUIRE(pion_sqlite_db_memory_used() - start_mem == sum);
    REQUIRE(pion_sqlite_memory_highwater(1) >= pion_sqlite_memory_used());
    int64_t st = prep(db, "SELECT 'abc', x'00ff', NULL, x'', ''");
    uint8_t b[4] = {9, 9, 9, 9};
    int32_t n;
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, b, 4, &n) == 21);
    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, NULL, 0, &n) == 0 && n == 3);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, b, 2, &n) == 0 && n == 3 && b[0] == 9);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, b, 3, &n) == 0 && n == 3);
    REQUIRE(!memcmp(b, "abc", 3) && b[3] == 9);
    REQUIRE(pion_sqlite_column_bytes_into(st, 1, 1, b, 4, &n) == 0 && n == 2);
    REQUIRE(b[0] == 0 && b[1] == 255 && b[2] == 'c');
    for (int i = 2; i < 5; i++)
        REQUIRE(pion_sqlite_column_bytes_into(st, i, i == 3, NULL, 0, &n) == 0 && n == 0);
    REQUIRE(pion_sqlite_column_bytes_into(st, 5, 0, b, 4, &n) == 25);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, NULL, 1, &n) == 21);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, b, -1, &n) == 21);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 2, b, 4, &n) == 21);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, b, 4, NULL) == 21);
    REQUIRE(pion_sqlite_close(db) == 0);
    REQUIRE(pion_sqlite_db_release_memory(db) == 21);
    REQUIRE(pion_sqlite_column_bytes_into(st, 0, 0, b, 4, &n) == 21);
    REQUIRE(pion_sqlite_db_memory_used() == start_mem);
}

int main(void) {
    int32_t rc = 0;

    // 1. Forged / zero / negative / out-of-range handles are rejected safely.
    REQUIRE(pion_sqlite_close(0) == 21);
    REQUIRE(pion_sqlite_close(-1) == 21);
    REQUIRE(pion_sqlite_close(0x00010000LL) == 21);
    REQUIRE(pion_sqlite_close(0x7FFFFFFF0001LL) == 21);
    REQUIRE(pion_sqlite_exec(0x00010001LL, "SELECT 1") == 21);
    REQUIRE(pion_sqlite_step(0) == 21);
    REQUIRE(pion_sqlite_step(-42) == 21);
    REQUIRE(pion_sqlite_changes64(0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_total_changes64(0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_last_insert_rowid(0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_autocommit(0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_extended_errcode(0, &rc) == 21 && rc == 21);

    // 2. open() parameter & flag validation (OPEN_NO_MUTEX, invalid combos, NULL path).
    REQUIRE(pion_sqlite_open(NULL, 2 | 4, 0) == -21);
    REQUIRE(pion_sqlite_open(":memory:", 2 | 4 | 0x8000, 0) == -21); // SQLITE_OPEN_NOMUTEX rejected
    REQUIRE(pion_sqlite_open(":memory:", 1 | 2, 0) == -21);          // READONLY | READWRITE
    REQUIRE(pion_sqlite_open(":memory:", 1 | 4, 0) == -21);          // READONLY | CREATE
    REQUIRE(pion_sqlite_open(":memory:", 4, 0) == -21);              // CREATE without READWRITE
    REQUIRE(pion_sqlite_open(":memory:", 0, 0) == -21);              // neither RO nor RW
    REQUIRE(pion_sqlite_open(":memory:", 2 | 4 | 0x20000 | 0x40000, 0) == -21); // SHARED|PRIVATE
    REQUIRE(pion_sqlite_open(":memory:", 2 | 4 | 0x40000000, 0) == -21); // unknown bit

    // 3. prepare() NUL rejection, multi-statement rejection, trailing comment acceptance,
    //    bind NULL+len>0 rejection, and sqlite3_data_count column guards.
    int64_t db = pion_sqlite_open(":memory:", 2 | 4, 1000);
    REQUIRE(db > 0);
    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE t (x INTEGER)") == 0);
    REQUIRE(pion_sqlite_exec(db, "INSERT INTO t VALUES (10), (20)") == 0);
    REQUIRE(pion_sqlite_changes64(db, &rc) == 2 && rc == 0);
    REQUIRE(pion_sqlite_total_changes64(db, &rc) == 2 && rc == 0);

    // Embedded NUL in prepare()
    const char nul_sql[] = {'S', 'E', 'L', 'E', 'C', 'T', ' ', '1', '\0', '2'};
    REQUIRE(pion_sqlite_prepare(db, nul_sql, (int32_t)sizeof(nul_sql), &rc) == 0 && rc == 21);

    // Multi-statement prepare() rejected BEFORE sqlite3_prepare_v2 (no PRAGMA side effects!)
    const char *multi_sql = "SELECT 1; SELECT 2";
    REQUIRE(pion_sqlite_prepare(db, multi_sql, (int32_t)strlen(multi_sql), &rc) == 0 && rc == 21);

    const char *pragma_multi = "PRAGMA foreign_keys = ON; SELECT 1";
    REQUIRE(pion_sqlite_prepare(db, pragma_multi, (int32_t)strlen(pragma_multi), &rc) == 0 && rc == 21);
    const char *fk_check = "PRAGMA foreign_keys";
    int64_t fk_st = pion_sqlite_prepare(db, fk_check, (int32_t)strlen(fk_check), &rc);
    REQUIRE(fk_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(fk_st) == 100);
    REQUIRE(pion_sqlite_column_int64(fk_st, 0, &rc) == 0 && rc == 0); // Still 0!
    REQUIRE(pion_sqlite_finalize(fk_st) == 0);

    // Transaction BEGIN followed by another statement is also rejected
    const char *begin_multi = "BEGIN; SELECT 1";
    REQUIRE(pion_sqlite_prepare(db, begin_multi, (int32_t)strlen(begin_multi), &rc) == 0 && rc == 21);

    // Valid CREATE TRIGGER with internal semicolons and CASE...END passes, while trailing statement fails
    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE trig_log (v INTEGER)") == 0);
    const char *valid_trig =
        "CREATE TRIGGER tr_t AFTER INSERT ON t BEGIN "
        "INSERT INTO trig_log VALUES (CASE WHEN NEW.x > 0 THEN 1 ELSE 0 END); "
        "INSERT INTO trig_log VALUES (NEW.x); "
        "END; -- trailing comment";
    int64_t tr_st = pion_sqlite_prepare(db, valid_trig, (int32_t)strlen(valid_trig), &rc);
    REQUIRE(tr_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(tr_st) == 101);
    REQUIRE(pion_sqlite_finalize(tr_st) == 0);

    const char *bad_trig =
        "CREATE TRIGGER tr_t2 AFTER INSERT ON t BEGIN INSERT INTO trig_log VALUES (1); END; SELECT 1";
    REQUIRE(pion_sqlite_prepare(db, bad_trig, (int32_t)strlen(bad_trig), &rc) == 0 && rc == 21);

    // Valid EXPLAIN CREATE TRIGGER, column named `end` in trigger, and `$label(a;b)` parameter
    const char *explain_trig =
        "EXPLAIN CREATE TRIGGER example_ex AFTER INSERT ON t BEGIN SELECT 1; END;";
    int64_t ex_st = pion_sqlite_prepare(db, explain_trig, (int32_t)strlen(explain_trig), &rc);
    REQUIRE(ex_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_finalize(ex_st) == 0);

    const char *explain_trig_multi =
        "EXPLAIN CREATE TRIGGER example_ex AFTER INSERT ON t BEGIN SELECT 1; END; SELECT 2";
    REQUIRE(pion_sqlite_prepare(db, explain_trig_multi, (int32_t)strlen(explain_trig_multi), &rc) == 0 && rc == 21);

    REQUIRE(pion_sqlite_exec(db, "CREATE TABLE t_end (\"end\" INTEGER)") == 0);
    const char *end_col_trig =
        "CREATE TRIGGER example_end AFTER INSERT ON t_end BEGIN SELECT NEW.end; END;";
    int64_t ec_st = pion_sqlite_prepare(db, end_col_trig, (int32_t)strlen(end_col_trig), &rc);
    REQUIRE(ec_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(ec_st) == 101);
    REQUIRE(pion_sqlite_finalize(ec_st) == 0);

    const char *end_col_trig_multi =
        "CREATE TRIGGER example_end2 AFTER INSERT ON t_end BEGIN SELECT NEW.end; END; SELECT 2";
    REQUIRE(pion_sqlite_prepare(db, end_col_trig_multi, (int32_t)strlen(end_col_trig_multi), &rc) == 0 && rc == 21);

    const char *dollar_param = "SELECT $label(a;b)";
    int64_t dp_st = pion_sqlite_prepare(db, dollar_param, (int32_t)strlen(dollar_param), &rc);
    REQUIRE(dp_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_bind_int64(dp_st, 1, 99) == 0);
    REQUIRE(pion_sqlite_step(dp_st) == 100);
    REQUIRE(pion_sqlite_column_int64(dp_st, 0, &rc) == 99 && rc == 0);
    REQUIRE(pion_sqlite_finalize(dp_st) == 0);

    const char *dollar_param_multi = "SELECT $label(a;b); SELECT 2";
    REQUIRE(pion_sqlite_prepare(db, dollar_param_multi, (int32_t)strlen(dollar_param_multi), &rc) == 0 && rc == 21);

    // Other SQLite named parameter prefixes (:label(a;b), @label(a;b), #label(a;b))
    const char *named_params[] = {
        "SELECT :label(a;b)",
        "SELECT @label(a;b)",
        "SELECT #label(a;b)"
    };
    for (size_t i = 0; i < 3; i++) {
        int64_t np_st = pion_sqlite_prepare(db, named_params[i], (int32_t)strlen(named_params[i]), &rc);
        REQUIRE(np_st > 0 && rc == 0);
        REQUIRE(pion_sqlite_bind_int64(np_st, 1, (int64_t)(10 + i)) == 0);
        REQUIRE(pion_sqlite_step(np_st) == 100);
        REQUIRE(pion_sqlite_column_int64(np_st, 0, &rc) == (int64_t)(10 + i) && rc == 0);
        REQUIRE(pion_sqlite_finalize(np_st) == 0);
    }
    const char *colon_param_multi = "SELECT :label(a;b); SELECT 2";
    REQUIRE(pion_sqlite_prepare(db, colon_param_multi, (int32_t)strlen(colon_param_multi), &rc) == 0 && rc == 21);

    // Leading/trailing empty semicolons and UTF-8 BOM
    const char *lead_semi = "; SELECT 1";
    int64_t ls_st = pion_sqlite_prepare(db, lead_semi, (int32_t)strlen(lead_semi), &rc);
    REQUIRE(ls_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(ls_st) == 100);
    REQUIRE(pion_sqlite_column_int64(ls_st, 0, &rc) == 1 && rc == 0);
    REQUIRE(pion_sqlite_finalize(ls_st) == 0);

    const char *trail_semi = "SELECT 1; ;";
    int64_t ts_st = pion_sqlite_prepare(db, trail_semi, (int32_t)strlen(trail_semi), &rc);
    REQUIRE(ts_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_finalize(ts_st) == 0);

    const char *lead_semi_multi = "; SELECT 1; SELECT 2";
    REQUIRE(pion_sqlite_prepare(db, lead_semi_multi, (int32_t)strlen(lead_semi_multi), &rc) == 0 && rc == 21);

    const char *only_semis = ";;;";
    REQUIRE(pion_sqlite_prepare(db, only_semis, (int32_t)strlen(only_semis), &rc) == 0 && rc == 21);

    const char *bom_trig =
        "\xEF\xBB\xBF" "CREATE TRIGGER example_bom AFTER INSERT ON t BEGIN SELECT 1; END; \xEF\xBB\xBF";
    int64_t bt_st = pion_sqlite_prepare(db, bom_trig, (int32_t)strlen(bom_trig), &rc);
    REQUIRE(bt_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(bt_st) == 101);
    REQUIRE(pion_sqlite_finalize(bt_st) == 0);

    // Semicolons inside single quotes, double-quoted/bracket/backtick aliases, and comments are allowed
    const char *quoted_sql = "SELECT 'a;b' AS \"c;d\", 1 AS [e;f], 2 AS `g;h` /* ; */ -- ;\n;";
    int64_t q_st = pion_sqlite_prepare(db, quoted_sql, (int32_t)strlen(quoted_sql), &rc);
    REQUIRE(q_st > 0 && rc == 0);
    REQUIRE(pion_sqlite_finalize(q_st) == 0);

    // Trailing whitespace and SQL comment allowed
    const char *comment_sql = "SELECT x FROM t WHERE x = ?; -- trailing comment\n  ";
    int64_t st = pion_sqlite_prepare(db, comment_sql, (int32_t)strlen(comment_sql), &rc);
    REQUIRE(st > 0 && rc == 0);

    // bind_text / bind_blob reject NULL with len > 0, allow NULL with len == 0
    REQUIRE(pion_sqlite_bind_text(st, 1, NULL, 5) == 21);
    REQUIRE(pion_sqlite_bind_blob(st, 1, NULL, 5) == 21);
    REQUIRE(pion_sqlite_bind_text(st, 1, NULL, 0) == 0);
    REQUIRE(pion_sqlite_bind_blob(st, 1, NULL, 0) == 0);
    REQUIRE(pion_sqlite_bind_int64(st, 1, 10) == 0);

    // Before first step: column_count and column_name succeed, column value reads return SQLITE_MISUSE
    REQUIRE(pion_sqlite_column_count(st, &rc) == 1 && rc == 0);
    int64_t nlen = 0;
    void *cname = pion_sqlite_column_name(st, 0, &nlen, &rc);
    REQUIRE(rc == 0 && cname != NULL && nlen == 1 && memcmp(cname, "x", 1) == 0);
    pion_sqlite_free(cname);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_column_type(st, 0, &rc) == 5 && rc == 21);

    // After step -> Row: column value reads succeed, out-of-range returns SQLITE_RANGE (25)
    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 10 && rc == 0);
    REQUIRE(pion_sqlite_column_int64(st, 1, &rc) == 0 && rc == 25);

    // After step -> Done: column value reads return SQLITE_MISUSE again
    REQUIRE(pion_sqlite_step(st) == 101);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 0 && rc == 21);

    // Statement-after-db-close cascade cleanup
    REQUIRE(pion_sqlite_close(db) == 0);
    REQUIRE(pion_sqlite_step(st) == 21);
    REQUIRE(pion_sqlite_finalize(st) == 21);
    int64_t err_len = 0;
    void *err = pion_sqlite_stmt_errmsg(st, &err_len);
    REQUIRE(err != NULL && err_len > 0);
    pion_sqlite_free(err);

    // 4. Multi-threaded independent DB stress
    pthread_t threads[4];
    int ids[4] = {0, 1, 2, 3};
    for (int i = 0; i < 4; i++) {
        REQUIRE(pthread_create(&threads[i], NULL, worker_thread, &ids[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        REQUIRE(pthread_join(threads[i], NULL) == 0);
    }

    // 5. Same-handle concurrent UAF / data-race regression suite
    run_same_handle_race_tests();

    // 6. v0.2.0: observation, budgets, interrupt, exec_all, binary frames
    run_v020_tests();
    pion_sqlite_test_samples_and_columns();

    int64_t vlen = 0;
    void *ver = pion_sqlite_libversion(&vlen);
    printf("pion_sqlite_test: ALL PASSED (SQLite %.*s)\n", (int)vlen, (const char *)ver);
    pion_sqlite_free(ver);
    return 0;
}
