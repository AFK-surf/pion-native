#ifndef PION_NATIVE_SQLITE_H
#define PION_NATIVE_SQLITE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge over system `sqlite3_*` (libsqlite3 on Linux/macOS/iOS,
// winsqlite3 on Windows). Handles are generation-checked indices into private C tables
// (never raw pointers) so double-close, use-after-close, double-finalize, and
// statement-after-db-close fail safely with SQLITE_MISUSE without UAF.
//
// Threading contract: the internal handle-table lock protects slot allocation, lookup,
// and release only. Callers must serialize concurrent operations on the same Db/Stmt
// handle unless opened with SQLITE_OPEN_FULLMUTEX.

int64_t pion_sqlite_open(const char *path, int32_t flags, int32_t busy_timeout_ms);
int32_t pion_sqlite_close(int64_t db);
int32_t pion_sqlite_busy_timeout(int64_t db, int32_t ms);
void *pion_sqlite_errmsg(int64_t db, int64_t *out_len);
void *pion_sqlite_stmt_errmsg(int64_t stmt, int64_t *out_len);
void *pion_sqlite_errstr(int32_t rc, int64_t *out_len);
int32_t pion_sqlite_exec(int64_t db, const char *sql);
int32_t pion_sqlite_changes(int64_t db, int32_t *out_rc);
int64_t pion_sqlite_last_insert_rowid(int64_t db, int32_t *out_rc);
int32_t pion_sqlite_autocommit(int64_t db, int32_t *out_rc);
int32_t pion_sqlite_wal_checkpoint(
    int64_t db,
    int32_t mode,
    int32_t *out_log,
    int32_t *out_ckpt);
int32_t pion_sqlite_wal_checkpoint_hard(
    int64_t db,
    int32_t mode,
    int32_t temp_busy_ms,
    int32_t *out_log,
    int32_t *out_ckpt);

int64_t pion_sqlite_prepare(int64_t db, const char *sql, int32_t sql_len, int32_t *out_rc);
int32_t pion_sqlite_finalize(int64_t stmt);
int32_t pion_sqlite_reset(int64_t stmt);
int32_t pion_sqlite_clear_bindings(int64_t stmt);
int32_t pion_sqlite_step(int64_t stmt);
int32_t pion_sqlite_stmt_readonly(int64_t stmt, int32_t *out_rc);
int32_t pion_sqlite_bind_parameter_count(int64_t stmt, int32_t *out_rc);

int32_t pion_sqlite_bind_null(int64_t stmt, int32_t index);
int32_t pion_sqlite_bind_int64(int64_t stmt, int32_t index, int64_t value);
int32_t pion_sqlite_bind_double(int64_t stmt, int32_t index, double value);
int32_t pion_sqlite_bind_text(int64_t stmt, int32_t index, const uint8_t *data, int32_t len);
int32_t pion_sqlite_bind_blob(int64_t stmt, int32_t index, const uint8_t *data, int32_t len);

int32_t pion_sqlite_column_count(int64_t stmt, int32_t *out_rc);
void *pion_sqlite_column_name(int64_t stmt, int32_t index, int64_t *out_len, int32_t *out_rc);
int32_t pion_sqlite_column_type(int64_t stmt, int32_t index, int32_t *out_rc);
int64_t pion_sqlite_column_int64(int64_t stmt, int32_t index, int32_t *out_rc);
double pion_sqlite_column_double(int64_t stmt, int32_t index, int32_t *out_rc);
void *pion_sqlite_column_text(int64_t stmt, int32_t index, int64_t *out_len, int32_t *out_rc);
void *pion_sqlite_column_blob(int64_t stmt, int32_t index, int64_t *out_len, int32_t *out_rc);

void pion_sqlite_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_SQLITE_H
