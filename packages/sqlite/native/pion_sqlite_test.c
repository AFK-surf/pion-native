// Standalone C11 unit & concurrency test for `pion_sqlite.c` against real system libsqlite3.
// Verifies generation-checked handle tables, forged handle rejection, double-close/finalize,
// statement-after-db-close cascade cleanup, and multi-threaded handle-table access.

#include "pion_sqlite.h"

#include <pthread.h>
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

static void *worker_thread(void *arg) {
    int id = *(int *)arg;
    for (int iter = 0; iter < 60; iter++) {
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
        // On odd iterations, leave `ins` unfinalized so `pion_sqlite_close` cascades cleanup.
        REQUIRE(pion_sqlite_close(db) == 0);
        REQUIRE(pion_sqlite_step(ins) == 21);
        REQUIRE(pion_sqlite_close(db) == 21);
    }
    return NULL;
}

int main(void) {
    // 1. Forged / zero / negative / overflow handles are rejected safely.
    int32_t rc = 0;
    REQUIRE(pion_sqlite_close(0) == 21);
    REQUIRE(pion_sqlite_close(-1) == 21);
    REQUIRE(pion_sqlite_close(0x00010000LL) == 21); // slot 0
    REQUIRE(pion_sqlite_close(0x7FFFFFFF0001LL) == 21); // wrong gen
    REQUIRE(pion_sqlite_exec(0x00010001LL, "SELECT 1") == 21);
    REQUIRE(pion_sqlite_step(0) == 21);
    REQUIRE(pion_sqlite_step(-42) == 21);
    REQUIRE(pion_sqlite_changes(0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_last_insert_rowid(0, &rc) == 0 && rc == 21);
    REQUIRE(pion_sqlite_autocommit(0, &rc) == 0 && rc == 21);

    // 2. Statement-after-db-close invalidates child statements and frees them cleanly.
    int64_t db = pion_sqlite_open(":memory:", 2 | 4 | 65536, 1000);
    REQUIRE(db > 0);
    const char *sql = "SELECT 123";
    int64_t st = pion_sqlite_prepare(db, sql, (int32_t)strlen(sql), &rc);
    REQUIRE(st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 123 && rc == 0);
    REQUIRE(pion_sqlite_close(db) == 0);
    REQUIRE(pion_sqlite_step(st) == 21);
    REQUIRE(pion_sqlite_finalize(st) == 21);
    int64_t err_len = 0;
    void *err = pion_sqlite_stmt_errmsg(st, &err_len);
    REQUIRE(err != NULL && err_len > 0);
    pion_sqlite_free(err);

    // 3. Multi-threaded stress test (4 threads x 60 DB lifecycles).
    pthread_t threads[4];
    int ids[4] = {0, 1, 2, 3};
    for (int i = 0; i < 4; i++) {
        REQUIRE(pthread_create(&threads[i], NULL, worker_thread, &ids[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        REQUIRE(pthread_join(threads[i], NULL) == 0);
    }

    printf("pion_sqlite_test: ALL PASSED\n");
    return 0;
}
