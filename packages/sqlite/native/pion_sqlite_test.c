// Standalone C11 unit & concurrency test for `pion_sqlite.c` against real system libsqlite3.
// Verifies 47-bit generation-checked handle tables, forged handle rejection, flag validation,
// NUL & multi-statement rejection, sqlite3_data_count guards, double-close/finalize,
// statement-after-db-close cascade cleanup, and same-handle concurrent race safety (ASan/UBSan/TSan).

#include "pion_sqlite.h"

#include <pthread.h>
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

    printf("pion_sqlite_test: ALL PASSED\n");
    return 0;
}
