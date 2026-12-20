#ifndef PION_NATIVE_SQLITE_H
#define PION_NATIVE_SQLITE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge over system `sqlite3_*` (libsqlite3 on Linux/macOS/iOS), or over the
// vendored amalgamation (`vendor/sqlite3.c`) on Android, Windows, and wherever
// `PION_SQLITE_BUNDLED` is defined (supports `-DPION_SQLITE_EXTERNAL` for host-provided SQLite).
//
// Concurrency & lifetime safety:
// - Handles encode a 16-bit slot index and a 47-bit monotonic generation (never raw pointers).
// - Every operation acquires the table lock to validate the handle and bump inflight counts,
//   then acquires the per-connection lock (`conn_lock`) before calling SQLite or copying any
//   borrowed SQLite buffers (`column_text`, `column_blob`, `column_name`, `errmsg`).
// - `finalize` and `close` mark handles closing and wait on the condition variable until all
//   in-flight operations complete before calling `sqlite3_finalize` / `sqlite3_close_v2`,
//   preventing concurrent UAF and data races even when handles are shared across threads.
// - Connections are always opened with `SQLITE_OPEN_FULLMUTEX`; `SQLITE_OPEN_NOMUTEX` is rejected.

int64_t pion_sqlite_open(const char *path, int32_t flags, int32_t busy_timeout_ms);
int32_t pion_sqlite_close(int64_t db);
int32_t pion_sqlite_db_release_memory(int64_t db);
int64_t pion_sqlite_memory_used(void);
int64_t pion_sqlite_memory_highwater(int32_t reset);
// Sum of sampled cache, schema and statement bytes across open bridge connections.
int64_t pion_sqlite_db_memory_used(void);
int64_t pion_sqlite_db_memory_highwater(int32_t reset);
int32_t pion_sqlite_busy_timeout(int64_t db, int32_t ms);
void *pion_sqlite_errmsg(int64_t db, int64_t *out_len);
void *pion_sqlite_stmt_errmsg(int64_t stmt, int64_t *out_len);
void *pion_sqlite_errstr(int32_t rc, int64_t *out_len);
int32_t pion_sqlite_extended_errcode(int64_t db, int32_t *out_rc);
int32_t pion_sqlite_exec(int64_t db, const char *sql);
int64_t pion_sqlite_changes64(int64_t db, int32_t *out_rc);
int64_t pion_sqlite_total_changes64(int64_t db, int32_t *out_rc);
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
// SQLITE_OK with *out_len > cap means retry with a larger buffer. No partial writes.
int32_t pion_sqlite_column_bytes_into(int64_t stmt, int32_t index, int32_t is_blob,
                                      uint8_t *dst, int32_t cap, int32_t *out_len);
void *pion_sqlite_column_blob(int64_t stmt, int32_t index, int64_t *out_len, int32_t *out_rc);

void pion_sqlite_free(void *ptr);

// --- v0.2.0 -------------------------------------------------------------------------------

// Binary cell tags (row frames and parameter frames, little-endian):
//   0 Null | 1 Int64 (8 B) | 2 Float64 (8 B; NaN/Inf encode as Null) | 3 Text (u32 len + UTF-8)
//   | 4 Blob (u32 len + bytes).
// Row frame: u8 version = 0, u32 rows, u32 cols, then rows * cols cells in row order.
// Parameter frame: u32 count, then `count` cells bound to ?1..?count.
#define PION_SQLITE_CELL_NULL 0
#define PION_SQLITE_CELL_INT64 1
#define PION_SQLITE_CELL_FLOAT64 2
#define PION_SQLITE_CELL_TEXT 3
#define PION_SQLITE_CELL_BLOB 4

// Budget preemption reasons.
#define PION_SQLITE_BUDGET_NONE 0
#define PION_SQLITE_BUDGET_STEPS 1
#define PION_SQLITE_BUDGET_DEADLINE 2
#define PION_SQLITE_BUDGET_YIELD 3

// `flags` of query_all_binary / execute.
#define PION_SQLITE_RUN_STATUS 1       // fill INFO_VM_STEPS..INFO_AUTOINDEX
#define PION_SQLITE_RUN_RESET_STATUS 2 // ...and reset the statement's counters
#define PION_SQLITE_RUN_BUDGET 4       // arm a budget for this call alone
#define PION_SQLITE_RUN_GIVE_WAY 8     // ...that also yields while `set_yield` is raised

// `info` slots (int64) written by query_all_binary / execute.
#define PION_SQLITE_INFO_LEN_BYTES 0
#define PION_SQLITE_INFO_ROWS 1
#define PION_SQLITE_INFO_CHANGES 2
#define PION_SQLITE_INFO_VM_STEPS 3
#define PION_SQLITE_INFO_FULLSCAN 4
#define PION_SQLITE_INFO_SORTS 5
#define PION_SQLITE_INFO_AUTOINDEX 6
#define PION_SQLITE_INFO_BUDGET_BY 7
#define PION_SQLITE_INFO_BUDGET_STEPS 8
#define PION_SQLITE_INFO_EXT 9
#define PION_SQLITE_INFO_OWN_ERROR 10
#define PION_SQLITE_INFO_LEN 12

int64_t pion_sqlite_monotonic_ns(void);
int32_t pion_sqlite_libversion_number(void);
void *pion_sqlite_libversion(int64_t *out_len);
// v0.4.0: the file name of database `schema` ("main", "temp" or an ATTACH name; `schema_len`
// bytes, NUL-terminated there, no NUL before), copied under `conn_lock` (malloc'd, free with
// `pion_sqlite_free`). Returns NULL with `*out_rc = SQLITE_OK` when it has no file (`:memory:`, a
// temporary or anonymous database, no such schema), NULL with SQLITE_MISUSE for an invalid or
// closed handle or a bad schema argument, NULL with SQLITE_NOMEM when the copy fails.
void *pion_sqlite_db_filename(int64_t db, const char *schema, int32_t schema_len, int64_t *out_len, int32_t *out_rc);

// Thread-safe without `conn_lock`: pins the handle only, so it reaches a statement running on
// another thread (also while `close` waits for that statement to drain).
int32_t pion_sqlite_interrupt(int64_t db);
int32_t pion_sqlite_set_yield(int64_t db, int32_t waiting);
int64_t pion_sqlite_drain_commits(int64_t db, int32_t *out_rc);

// Budget gate on the connection's progress handler (checked every `every` VM steps, 0 = 1000);
// max_steps / deadline_ns < 0 mean none. disarm returns the preemption reason (or -MISUSE).
int32_t pion_sqlite_budget_arm(
    int64_t db,
    int32_t every,
    int64_t max_steps,
    int64_t deadline_ns,
    int32_t give_way);
int32_t pion_sqlite_budget_disarm(int64_t db, int64_t *out_steps);

int32_t pion_sqlite_db_status(int64_t db, int32_t op, int32_t reset, int64_t *out2);
int32_t pion_sqlite_db_cache_status(int64_t db, int32_t reset, int64_t *out4);
int32_t pion_sqlite_stmt_status(int64_t stmt, int32_t reset, int64_t *out8);

int32_t pion_sqlite_exec_all(
    int64_t db,
    const char *sql,
    int32_t sql_len,
    int32_t *out_ext,
    void **out_msg,
    int64_t *out_msg_len);

// One call: reset, bind `params` (params_len < 0 keeps the current bindings; parameters given
// by a frame hold for that call only: text and blob ones are bound without a copy, and all are
// dropped before any later step / bind_* / parameterless run could read them), run every row
// into a row frame (into `buf` while it fits, then into a malloc'd buffer returned in *out_heap
// to free with pion_sqlite_free), reset. Errors: SQLITE_TOOBIG past `max_bytes` (<= 0: the
// INT32_MAX - 16 cap), SQLITE_MISUSE for a malformed parameter frame or `budget_every` < 0
// (0: the connection's current progress-handler period, initially 1000).
int32_t pion_sqlite_query_all_binary(
    int64_t stmt,
    const uint8_t *params,
    int32_t params_len,
    uint8_t *buf,
    int64_t cap,
    int64_t max_bytes,
    int32_t flags,
    int64_t budget_steps,
    int64_t budget_deadline_ns,
    int32_t budget_every,
    int64_t *info,
    void **out_heap);
int32_t pion_sqlite_execute(
    int64_t stmt,
    const uint8_t *params,
    int32_t params_len,
    int32_t flags,
    int64_t budget_steps,
    int64_t budget_deadline_ns,
    int32_t budget_every,
    int64_t *info);
// `execute` without counters or budget: sqlite3_changes64 (>= 0) or -(extended error code),
// with PION_SQLITE_OWN_ERROR_BIT set when the bridge itself refused (SQLite's errmsg is stale).
#define PION_SQLITE_OWN_ERROR_BIT 0x40000000
int64_t pion_sqlite_execute_changes(int64_t stmt, const uint8_t *params, int32_t params_len);

// --- v0.3.0 -------------------------------------------------------------------------------

// Stop reasons of `backup` beyond the budget ones (PION_SQLITE_BUDGET_DEADLINE / _YIELD).
#define PION_SQLITE_BACKUP_BY_INTERRUPT 4 // `interrupt` on the source or destination
#define PION_SQLITE_BACKUP_BY_CLOSING 5   // `close` began on the source or destination

// `info` slots (int64) written by backup.
#define PION_SQLITE_BACKUP_INFO_REMAINING 0 // pages left (0 when done; -1 before init)
#define PION_SQLITE_BACKUP_INFO_PAGECOUNT 1 // source pages at the last step (-1 before init)
#define PION_SQLITE_BACKUP_INFO_BY 2        // stop reason (PION_SQLITE_BUDGET_NONE when not stopped)
#define PION_SQLITE_BACKUP_INFO_STEPS 3     // sqlite3_backup_step calls
#define PION_SQLITE_BACKUP_INFO_BUSY 4      // steps that returned SQLITE_BUSY / SQLITE_LOCKED
#define PION_SQLITE_BACKUP_INFO_LEN 5
#define PION_SQLITE_BACKUP_MAX_SLEEP_MS 10000

// Online backup (`sqlite3_backup_init` / `step` / `finish`) of database `src_name` of `src` into
// `dst_name` of `dst` (two different open connections; the same one is SQLITE_MISUSE). Both
// handles are pinned and both connection locks are taken in ascending slot order and held until
// the backup object is finished, so concurrent backups in opposite directions never deadlock
// and neither handle can be freed underneath. Copies `pages_per_step` pages per step (< 0: all
// in one step; 0: SQLITE_MISUSE); a step that finds a lock (SQLITE_BUSY / SQLITE_LOCKED) is
// retried after `sleep_ms` (0..=10000; slept in slices of at most 25 ms that stop early at the
// deadline or when any stop condition below appears). Before every step it stops (finishing the backup, which
// leaves the destination as it was) when `close` begins on either handle or `interrupt` was
// called on either since the backup started (SQLITE_INTERRUPT), when the monotonic
// `deadline_ns` (< 0: none) has passed (SQLITE_INTERRUPT, or the BUSY / LOCKED of the last step
// when it was still waiting for a lock), or, with `give_way`, while either handle's yield flag
// (`set_yield`) is raised (SQLITE_INTERRUPT). Returns SQLITE_OK when the copy is complete, or
// the error; SQLite errors are also left on `dst` (errmsg).
int32_t pion_sqlite_backup(
    int64_t src,
    const char *src_name,
    int64_t dst,
    const char *dst_name,
    int32_t pages_per_step,
    int32_t sleep_ms,
    int64_t deadline_ns,
    int32_t give_way,
    int64_t *info);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_SQLITE_H
