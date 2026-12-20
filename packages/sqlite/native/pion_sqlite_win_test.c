// Standalone C11 smoke test for `packages/sqlite` bundled amalgamation builds (especially Windows).
// Has no POSIX dependencies so it compiles and runs natively under MinGW / UCRT64 gcc.
// Verifies SQLite >= 3.37 (3.55.0 bundled), `SELECT sqlite_version()`, `INSERT/UPDATE ... RETURNING`,
// `sqlite3_changes64` / `sqlite3_total_changes64`, FTS5, JSON1, binary row frames, online backup,
// and handle lifecycle guards.

#include "pion_sqlite.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(cond)                                                            \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "pion_sqlite_win_test FAIL at %s:%d: %s\n",          \
                    __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                             \
        }                                                                        \
    } while (0)

static uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void check_version(int64_t db) {
    int32_t vnum = pion_sqlite_libversion_number();
    REQUIRE(vnum >= 3037000);
    REQUIRE(vnum == 3055000);

    int64_t vlen = 0;
    char *vstr = (char *)pion_sqlite_libversion(&vlen);
    REQUIRE(vstr != NULL && vlen > 0);
    REQUIRE(strncmp(vstr, "3.55.", 5) == 0);
    pion_sqlite_free(vstr);

    int32_t rc = 0;
    const char *q = "SELECT sqlite_version()";
    int64_t st = pion_sqlite_prepare(db, q, (int32_t)strlen(q), &rc);
    REQUIRE(st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 100);
    int64_t len = 0;
    char *sql_ver = (char *)pion_sqlite_column_text(st, 0, &len, &rc);
    REQUIRE(sql_ver != NULL && rc == 0 && len >= 5);
    REQUIRE(strncmp(sql_ver, "3.55.", 5) == 0);
    pion_sqlite_free(sql_ver);
    REQUIRE(pion_sqlite_step(st) == 101);
    REQUIRE(pion_sqlite_finalize(st) == 0);
}

static void check_returning_and_changes64(int64_t db) {
    REQUIRE(pion_sqlite_exec(
                db,
                "CREATE TABLE items (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, qty INTEGER NOT NULL)") ==
            0);

    // INSERT ... RETURNING (requires SQLite >= 3.35)
    int32_t rc = 0;
    const char *ins = "INSERT INTO items (name, qty) VALUES (?, ?), (?, ?) RETURNING id, name, qty";
    int64_t st = pion_sqlite_prepare(db, ins, (int32_t)strlen(ins), &rc);
    REQUIRE(st > 0 && rc == 0);
    REQUIRE(pion_sqlite_bind_text(st, 1, (const uint8_t *)"alpha", 5) == 0);
    REQUIRE(pion_sqlite_bind_int64(st, 2, 10) == 0);
    REQUIRE(pion_sqlite_bind_text(st, 3, (const uint8_t *)"beta", 4) == 0);
    REQUIRE(pion_sqlite_bind_int64(st, 4, 20) == 0);

    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 1 && rc == 0);
    REQUIRE(pion_sqlite_column_int64(st, 2, &rc) == 10 && rc == 0);

    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 2 && rc == 0);
    REQUIRE(pion_sqlite_column_int64(st, 2, &rc) == 20 && rc == 0);

    REQUIRE(pion_sqlite_step(st) == 101);
    REQUIRE(pion_sqlite_finalize(st) == 0);

    // sqlite3_changes64 / sqlite3_total_changes64 (requires SQLite >= 3.37)
    int64_t ch = pion_sqlite_changes64(db, &rc);
    REQUIRE(rc == 0 && ch == 2);
    int64_t tch = pion_sqlite_total_changes64(db, &rc);
    REQUIRE(rc == 0 && tch == 2);

    // UPDATE ... RETURNING
    const char *upd = "UPDATE items SET qty = qty + 5 WHERE id = 2 RETURNING id, qty";
    st = pion_sqlite_prepare(db, upd, (int32_t)strlen(upd), &rc);
    REQUIRE(st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 2 && rc == 0);
    REQUIRE(pion_sqlite_column_int64(st, 1, &rc) == 25 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 101);
    REQUIRE(pion_sqlite_finalize(st) == 0);

    ch = pion_sqlite_changes64(db, &rc);
    REQUIRE(rc == 0 && ch == 1);
    tch = pion_sqlite_total_changes64(db, &rc);
    REQUIRE(rc == 0 && tch == 3);
}

static void check_fts5_and_json1(int64_t db) {
    REQUIRE(pion_sqlite_exec(db, "CREATE VIRTUAL TABLE docs USING fts5(title, body)") == 0);
    REQUIRE(pion_sqlite_exec(
                db,
                "INSERT INTO docs (title, body) VALUES ('pion', 'native sqlite amalgamation on windows')") ==
            0);

    int32_t rc = 0;
    const char *q = "SELECT count(*) FROM docs WHERE docs MATCH 'amalgamation'";
    int64_t st = pion_sqlite_prepare(db, q, (int32_t)strlen(q), &rc);
    REQUIRE(st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 1 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 101);
    REQUIRE(pion_sqlite_finalize(st) == 0);

    const char *jq = "SELECT json_extract('{\"ver\":355,\"ok\":true}', '$.ver')";
    st = pion_sqlite_prepare(db, jq, (int32_t)strlen(jq), &rc);
    REQUIRE(st > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 100);
    REQUIRE(pion_sqlite_column_int64(st, 0, &rc) == 355 && rc == 0);
    REQUIRE(pion_sqlite_step(st) == 101);
    REQUIRE(pion_sqlite_finalize(st) == 0);
}

static void check_binary_frame_and_backup(int64_t db) {
    int32_t rc = 0;
    const char *q = "SELECT id, name, qty FROM items ORDER BY id";
    int64_t st = pion_sqlite_prepare(db, q, (int32_t)strlen(q), &rc);
    REQUIRE(st > 0 && rc == 0);

    uint8_t out_buf[1024];
    int64_t info[PION_SQLITE_INFO_LEN];
    void *out_heap = NULL;
    memset(info, 0, sizeof(info));
    rc = pion_sqlite_query_all_binary(
        st, NULL, -1, out_buf, (int64_t)sizeof(out_buf), (int64_t)sizeof(out_buf),
        0, -1, -1, 0, info, &out_heap);
    REQUIRE(rc == 0);
    REQUIRE(out_heap == NULL);
    REQUIRE(info[PION_SQLITE_INFO_ROWS] == 2);
    REQUIRE(info[PION_SQLITE_INFO_LEN_BYTES] >= 9);
    REQUIRE(out_buf[0] == 0); // frame version 0
    REQUIRE(read_u32_le(out_buf + 1) == 2); // rows
    REQUIRE(read_u32_le(out_buf + 5) == 3); // cols
    REQUIRE(pion_sqlite_finalize(st) == 0);

    // Online backup into a second in-memory database.
    int64_t dst = pion_sqlite_open(":memory:", 2 | 4 | 0x10000, 0);
    REQUIRE(dst > 0);
    int64_t progress[PION_SQLITE_BACKUP_INFO_LEN];
    memset(progress, 0, sizeof(progress));
    rc = pion_sqlite_backup(db, "main", dst, "main", -1, 0, -1, 0, progress);
    REQUIRE(rc == 0);
    REQUIRE(progress[PION_SQLITE_BACKUP_INFO_REMAINING] == 0);
    REQUIRE(progress[PION_SQLITE_BACKUP_INFO_BY] == PION_SQLITE_BUDGET_NONE);

    const char *cq = "SELECT sum(qty) FROM items";
    int64_t cst = pion_sqlite_prepare(dst, cq, (int32_t)strlen(cq), &rc);
    REQUIRE(cst > 0 && rc == 0);
    REQUIRE(pion_sqlite_step(cst) == 100);
    REQUIRE(pion_sqlite_column_int64(cst, 0, &rc) == 35 && rc == 0);
    REQUIRE(pion_sqlite_finalize(cst) == 0);
    REQUIRE(pion_sqlite_close(dst) == 0);
}

int main(void) {
    // SQLITE_OPEN_READWRITE (2) | SQLITE_OPEN_CREATE (4) | SQLITE_OPEN_FULLMUTEX (0x10000)
    int64_t db = pion_sqlite_open(":memory:", 2 | 4 | 0x10000, 1000);
    REQUIRE(db > 0);

    check_version(db);
    check_returning_and_changes64(db);
    check_fts5_and_json1(db);
    check_binary_frame_and_backup(db);

    REQUIRE(pion_sqlite_close(db) == 0);
    // Closed handle must be rejected with SQLITE_MISUSE (21).
    REQUIRE(pion_sqlite_exec(db, "SELECT 1") == 21);

    printf("ALL PASSED (Windows bundled SQLite %d)\n", pion_sqlite_libversion_number());
    return 0;
}
