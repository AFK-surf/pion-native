# `sqlite` — safe SQLite 3 binding for Pion

A safe, cross-platform binding over the system SQLite library (`libsqlite3` on Linux / macOS /
iOS, `winsqlite3` on Windows; SQLite >= 3.37.0). Every native handle goes through
generation-checked slot tables and a per-connection lock (see the repository `AGENTS.md`), so a
`Db` / `Stmt` shared across threads can never reach freed memory.

v0.2.0 keeps the whole v0.1.0 API and adds:

| Area | API | What it does natively |
| --- | --- | --- |
| One-call statements | `Stmt::query_all_binary[_into]`, `Stmt::execute`, `Params`, `QueryBuffer` | reset → bind every parameter → run every row → reset, in **one** FFI call and one lock hold. Rows come back as one positional binary frame written straight into a reusable buffer. |
| Zero-copy rows | `BinaryRows` (`rows`, `cols`, `cell`, `int64`, `double`, `string`, `bytes`, `cursor`, `for_each`, `from_bytes`), `CellView` | Reads the frame in place; `Text` / `Blob` cells are `BytesView`s into it. |
| Commit counter | `Db::drain_commits` | `sqlite3_commit_hook` installed at `open` atomically counts real commits (rollbacks and reads never count); no callback into Pion. |
| Page cache counters | `Db::cache_status` (`CacheStatus::delta`), `Db::db_status` | `SQLITE_DBSTATUS_CACHE_MISS` / `_WRITE` (dirty pages written) / `_HIT` / `_USED` in one call, with optional reset. |
| Statement counters | `Stmt::status`, or `status=true` on a query (`QueryBuffer::info`) | `VM_STEP`, `FULLSCAN_STEP`, `SORT`, `AUTOINDEX`, `RUN`, `REPREPARE`, `FILTER_HIT/MISS` packed in one call (missing on an older SQLite: `-1`). |
| Budgets | `Budget` (`steps`, `timeout_ms`, `new(max_steps, deadline_ns, give_way, every)`), `budget=` on a query, `Db::budget_arm` / `budget_disarm`, `Db::set_yield` | A C progress handler checks the budget every `every` VM steps (default 1000) with no Pion callback; over budget the statement fails with `SQLITE_INTERRUPT` and the reason (`Preempted::Steps` / `Deadline` / `Yield`) and steps are reported. |
| Cancellation | `Db::interrupt`, `is_interrupted` | `sqlite3_interrupt` from any thread without waiting for the connection lock, safe against a concurrent `close`. |
| Batch SQL | `Db::exec_all`, `pragma_int` / `pragma_text` / `pragma_set` | Runs every statement to completion (multi-row pragmas such as `PRAGMA incremental_vacuum(N)` drain fully) and returns the extended code with SQLite's own message. |
| Misc | `sqlite_libversion`, `sqlite_libversion_number`, `monotonic_ns`, `Stmt::step_status` / `reset_status` / `bind_int64_status` | Allocation-free raw-status hot paths. |

## Binary row frame

Little-endian, one `Bytes` (at most `FRAME_MAX_BYTES` = `INT32_MAX - 16`):

```text
u8 version = 0 | u32 rows | u32 cols | rows * cols cells in row order
cell: 0 Null | 1 Int64 (8 B) | 2 Float64 (8 B; NaN / ±Inf encode as Null)
      | 3 Text (u32 len + UTF-8; invalid sequences become U+FFFD) | 4 Blob (u32 len + bytes)
```

A frame that would exceed `max_bytes` (or the cap) fails with `SQLITE_TOOBIG`; it is never
truncated. Parameter frames use the same cells after a `u32` count and are bound with
`SQLITE_STATIC` for that call only (cleared before it returns).

## Example

```pion
import "sqlite"

fn lookup(db : sqlite::Db) -> Result[Unit, sqlite::SqliteError] {
  let st = match db.prepare("SELECT name, score FROM users WHERE id = ?") {
    Ok(s) => s
    Err(e) => return Err(e)
  }
  let params = sqlite::Params::new()
  let out = sqlite::QueryBuffer::new()
  for id in 1..<1000 {
    // One native call per lookup; no allocation once `out` has grown.
    match st.query_all_binary_into(out, params=params.clear().push_int(id), budget=sqlite::Budget::steps(100000L)) {
      Ok(rows) => {
        if rows.rows() == 1 {
          let _ = rows.string(0, 0)
          let _ = rows.double(0, 1)
        }
      }
      Err(e) => {
        if sqlite::is_interrupted(e) {
          // out.info().preempted tells why
        }
        return Err(e)
      }
    }
  }
  st.finalize()
}
```

## Concurrency notes

- `interrupt`, `set_yield` and `drain_commits` pin the handle without the connection lock; while
  `close` drains a running statement an `interrupt` still reaches it, and once `close` tears the
  connection down they return `SQLITE_MISUSE`. `packages/sqlite/e2e/threads` (`pionc run`) races
  them against `close` and runs concurrent lookups on one shared connection.
- A budget given to one call (`budget=`) is refused (`SQLITE_MISUSE`) while a connection budget is
  armed with `budget_arm`. An interrupted write is rolled back by SQLite — inside an explicit
  transaction, the whole transaction.
- `Db`, `Stmt` and `Budget` are `Send`; `Params`, `QueryBuffer` and `BinaryRows` hold `Bytes` and
  stay on the thread that made them.

## Benchmark vs Rust `rusqlite`

See [`bench/`](bench): `PIONC=… sh packages/sqlite/bench/run_bench.sh [rounds]` builds the Pion
benchmark with `pionc build --release` and the Rust twin against `rusqlite = "=0.37.0"` **without**
`bundled` (both link the same system `libsqlite3`) with `cargo build --release` (LTO,
`codegen-units = 1`), then runs every workload in alternating rounds on a fresh database file per
run (`journal_mode=WAL`, `synchronous=NORMAL`, `secure_delete=OFF`). Each run prints only
work-derived stdout (row counts, commits and the SHA-256 of every row frame), which must be
byte-identical across implementations, modes and rounds; timings come from stderr.

Workloads (10,000-row table `t(id INTEGER PRIMARY KEY, name TEXT, score REAL, data BLOB, n INTEGER)`):

1. **Point lookup × 50,000** — prepared `SELECT … WHERE id = ?` reused, each row encoded into the
   frame format. Pion `query_all_binary_into` (one call per lookup) and Pion v0.1-style
   `bind_int64` + `step` + `column_*`; Rust `stmt.query([id])` + `get_ref` per cell.
2. **Batch write** — 10,000 rows in 100 `BEGIN … COMMIT` transactions with a commit hook counting
   (100 commits on both sides). Pion `execute(params=…)`; Rust `stmt.execute(params![…])`.
3. **Bulk read** — all 10,000 rows × 5 columns into one frame, median of 30 runs. Pion
   `query_all_binary_into` and Pion `step` + `column_*`; Rust `query_map` + the same encoding.
4. **Budget overhead** — workload 1 with a 1,000,000-step budget armed for every lookup (progress
   handler every 1000 steps). Rust arms the same kind of gate (atomics read by a
   `progress_handler` closure).

Speed ratio = rusqlite median / Pion median (> 1: Pion faster).

<!-- BENCH-RESULTS -->

## Verification

```sh
pionc fmt --check . && pionc check --json . && pionc test --json .
cc -std=c11 -O2 -Wall -Wextra -Werror packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/t && /tmp/t
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/a && /tmp/a
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/ts && /tmp/ts
pionc run packages/sqlite/e2e/threads
```

The C bridge also compiles and passes its suite against the SQLite 3.37.0 amalgamation headers
and library (the minimum supported version).
