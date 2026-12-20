# `sqlite` — safe SQLite 3 binding for Pion

A safe, cross-platform binding over the system SQLite library (`libsqlite3` on Linux / macOS /
iOS; SQLite >= 3.37.0), or over the vendored SQLite 3.55.0 amalgamation on Android and Windows (see
[Bundled SQLite (Android and Windows)](#bundled-sqlite-android-and-windows)). Every native handle
goes through generation-checked slot
tables and a per-connection lock (see the repository `AGENTS.md`), so a `Db` / `Stmt` shared
across threads can never reach freed memory.

## Reuse and maintenance (v0.5.0)

- `memory_used()` and `memory_highwater(reset=true)` read SQLite's process allocator counters.
  They can be zero when memory tracking is disabled. `db_memory_used()` and
  `db_memory_highwater(reset=true)` read an atomic sum and peak of the latest cache, schema and
  statement samples across open bridge connections, including bundled builds. Samples refresh
  on open, every 64 executions (each completed run counts once), and on `db.release_memory()`.
  Closing removes the sample. These estimates may double-count shared caches. Reset returns
  the previous peak and starts tracking from current use.
- `let out = ColumnBuffer::new(capacity=256)` gives `stmt.column_text_into(0, out)` and
  `stmt.column_blob_into(1, out)` reusable storage. The returned byte view lasts until reuse.
  NULL and empty values yield empty views. Use `column_type` to distinguish them. The bridge
  copies without allocating a temporary C buffer. The wrapper grows storage and retries once
  when needed. Keep exclusive access to the cursor across the read.
- `let cache = StmtCache::new(db, max_entries=64)` limits a single-owner cache to at least
  one entry. Use `cache.query_all_binary(sql, params)`, `cache.execute(sql, params)` or
  `cache.with_stmt(sql, f)`. A callback may borrow other idle statements. Never retain or
  finalize its statement. Conflicting borrows and clearing while borrowed return SQLITE_BUSY.
  Errors discard the statement without retry. `stats()` counts hits, misses and evictions
  (capacity and error discards), plus the current length. `clear()` and `invalidate_all()`
  finalize entries. Call `cache.close()` before closing the database.
- `let policy = WalCheckpointer::new(min_commits=64L, min_interval_ms=1000L)` takes sole
  ownership of one connection's commit drain. `policy.maybe_checkpoint(db)` returns
  `Ok(None)` until both thresholds hold. It uses PASSIVE, retains pending work on partial
  progress and leaves SQLite's own autocheckpoint setting unchanged. Use
  `policy.force_checkpoint(db, CKPT_TRUNCATE)` to bypass throttling.
- Call `db.enable_incremental_vacuum()` before creating tables. For an existing database
  in NONE mode, schedule an explicit `VACUUM` if the helper reports it is required.
  `db.incremental_vacuum(256)` drains the pragma, accepting only positive page counts.


v0.3.0 keeps the whole v0.2.0 API (and its speed, measured below) and adds:

| Area | API | What it does natively |
| --- | --- | --- |
| Online backup | `Db::backup_to(dst, src_name, dst_name, pages_per_step, sleep_ms, deadline_ms, give_way)`, `Db::backup_to_report`, `Db::backup_to_path`, `BackupProgress` (`pagecount`, `remaining`, `steps`, `busy_steps`, `stopped`, `done`), `BackupStop` | `sqlite3_backup_init` / `step` / `finish` in one FFI call: a consistent snapshot of a live database, including a WAL database with un-checkpointed frames while other connections write (their uncommitted transactions are not copied). Steps that find a lock are retried after `sleep_ms`. It stops before any step on `Db::interrupt` or `Db::close` of either connection, on `deadline_ms`, or with `give_way` while `Db::set_yield(true)` is raised on either connection. A stopped backup leaves the destination as it was. |
| Deadlock freedom | — | Both connections are pinned together, then their locks (bridge `conn_lock` and SQLite's own connection mutex) are taken in one global order. Backups in opposite directions from different threads, running beside writers, `interrupt` and `close`, can never deadlock. Backing a connection up into itself is `SQLITE_MISUSE`. |
| Android | `[link.android]` | Compiles the vendored public-domain SQLite 3.55.0 amalgamation into the package (the NDK has no public `libsqlite3`). |

`backup_to` returns `Ok` only for a complete copy. When it stops early it returns `Err` with
`SQLITE_INTERRUPT`, or `SQLITE_BUSY` / `SQLITE_LOCKED` if the deadline ran out while it waited for
a lock; the message names the reason. `backup_to_report` returns the same outcome without an
`Err`, with the reason in `stopped`. While a backup runs, other calls on either handle wait for it.
`pages_per_step` only bounds how soon a stop takes effect: < 0 copies everything in one step.

```pion
// Snapshot a live database to a file, giving up after 2 s.
match db.backup_to_path("/data/backup.db", deadline_ms=2000L) {
  Ok(p) => io_println(world, "copied " + p.pagecount.to_string() + " pages")
  Err(e) => io_eprintln(world, "backup failed: " + e.message)
}
// Load a file database into an in-memory connection.
match sqlite::Db::open_in_memory() {
  Ok(mem) => {
    let _ = file_db.backup_to(mem, pages_per_step=256)
  }
  Err(_) => ()
}
```

## Bundled SQLite (Android and Windows)

`[link.android]` (`android_arm64`, `android_x64`) and `[link.windows]` (since v0.5.1) compile
`native/vendor/sqlite3.c` (via `native/pion_sqlite_amalgamation.c`) together with the bridge, with
`-DPION_SQLITE_BUNDLED -DSQLITE_THREADSAFE=1 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0
-DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_JSON1 -DSQLITE_TEMP_STORE=3`
(Android also adds `-DHAVE_USLEEP=1` and `libs = ["m"]`; Windows omits `-DHAVE_USLEEP=1` and needs
no `winsqlite3` import library). Temporary tables stay in memory because apps may have no writable
`/tmp`, and bundling avoids missing MinGW `sqlite3.h` headers and older Windows `winsqlite3.dll`
(< 3.37, lacking `RETURNING` and `sqlite3_changes64`). On both Android and Windows, a host binary
that already links its own SQLite can pass `-DPION_SQLITE_EXTERNAL` to keep
`pion_sqlite_amalgamation.c` empty so only one SQLite copy exists in the process. Linux, macOS and
iOS keep linking the system `libsqlite3`, and `scripts/c-suite.sh` stays on the system library
(plus `sqlite link-modes` for embedded/external/conflict checks).

- Source: `sqlite-amalgamation-3550000.zip`, unmodified, SHA3-256 as published
  (`d1ae05ff…b824214`); SHA-256 `sqlite3.c` `d16663a4…1df5a`, `sqlite3.h` `40f64c42…5ed6`. SQLite
  is public domain; see [`THIRD_PARTY_NOTICES.md`](../../THIRD_PARTY_NOTICES.md).
- Bundled mode outside Android: compile `native/vendor/sqlite3.c` too and define
  `PION_SQLITE_BUNDLED`.

What was checked (Linux x86_64 host, NDK r27c):

| Check | Result |
| --- | --- |
| `pionc build --target android_arm64` / `android_x64` / `--release --target android_arm64` of `e2e/threads` | links; `NEEDED` only `libm`, `libdl`, `libc`; SQLite 3.55.0 is inside |
| `zig cc -target {aarch64,x86_64}-linux-android` (NDK sysroot) and NDK clang, `pion_sqlite.c` with `-std=c11 -O2 -Wall -Wextra -Werror` | no warnings |
| `zig cc -target aarch64-linux-android` and NDK clang, `vendor/sqlite3.c` with `-O2` | compiles |
| The whole C suite (`pion_sqlite_test.c`) as a **static Android x86_64 (bionic) binary** with the bundled SQLite, run on the Linux kernel | `ALL PASSED (SQLite 3.55.0)` |
| The same suite on Linux with `-DPION_SQLITE_BUNDLED`: `-O2`, ASan+UBSan, TSan (SQLite itself instrumented) | all pass |

v0.2.0 added (all still present):

| Area | API | What it does natively |
| --- | --- | --- |
| One-call statements | `Stmt::query_all_binary[_into]`, `Stmt::execute`, allocation-free `Stmt::query_all_binary_status` / `execute_status` (+ `QueryBuffer::rows` / `error`), `Params`, `QueryBuffer` | reset → bind every parameter → run every row → reset, in **one** FFI call and one lock hold. Rows come back as one positional binary frame written straight into a reusable buffer. |
| Zero-copy rows | `BinaryRows` (`rows`, `cols`, `cell`, `int64`, `double`, `string`, `bytes`, `cursor`, `for_each`, `copy_to`, `to_bytes`, `from_bytes`), `CellView` | Reads the frame in place; `Text` / `Blob` cells are `BytesView`s into it. |
| Commit counter | `Db::drain_commits` | `sqlite3_commit_hook` installed at `open` atomically counts real commits (rollbacks and reads never count); no callback into Pion. |
| Page cache counters | `Db::cache_status` (`CacheStatus::delta`), `Db::db_status` | `SQLITE_DBSTATUS_CACHE_MISS` / `_WRITE` (dirty pages written) / `_HIT` / `_USED` in one call, with optional reset. |
| Statement counters | `Stmt::status`, or `status=true` on a query (`QueryBuffer::info`) | `VM_STEP`, `FULLSCAN_STEP`, `SORT`, `AUTOINDEX`, `RUN`, `REPREPARE`, `FILTER_HIT/MISS` packed in one call (missing on an older SQLite: `-1`). |
| Budgets | `Budget` (`steps`, `timeout_ms`, `new(max_steps, deadline_ns, give_way, every)`), `budget=` on a query, `Db::budget_arm` / `budget_disarm`, `Db::set_yield` | A C progress handler checks the budget every `every` VM steps (default 1000; a negative `every` is `SQLITE_MISUSE`) with no Pion callback; over budget the statement fails with `SQLITE_INTERRUPT` and the reason (`Preempted::Steps` / `Deadline` / `Yield`) and steps are reported. |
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
truncated. Parameter frames use the same cells after a `u32` count and hold for that call only:
text and blob parameters are bound without a copy (`SQLITE_STATIC`), and every frame parameter is
dropped before any later `step`, `bind_*` or parameterless run could read it (bind with `bind_*`
to keep values across calls).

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
    // One native call per lookup; `query_all_binary_status` also skips the `Result`.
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

- `backup_to` holds both connections for the whole copy. `interrupt`, `set_yield` and `close` on
  either connection reach it before its next step; `close` waits for it to stop.
  `packages/sqlite/e2e/threads` runs 20 rounds of opposite-direction backups beside a writer and an
  interrupter that finally closes both connections. The C suite does the same under TSan and
  ASan+UBSan.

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
   frame format. Pion `query_all_binary_status` (one call per lookup, no allocation) and Pion v0.1-style
   `bind_int64` + `step` + `column_*`; Rust `stmt.query([id])` + `get_ref` per cell.
2. **Batch write** — 10,000 rows in 100 `BEGIN … COMMIT` transactions with a commit hook counting
   (100 commits on both sides). Pion `execute_status(params)`; Rust `stmt.execute(params![…])`.
3. **Bulk read** — all 10,000 rows × 5 columns into one frame, median of 30 runs. Pion
   `query_all_binary_into` and Pion `step` + `column_*`; Rust `query_map` + the same encoding.
4. **Budget overhead** — workload 1 with a 1,000,000-step budget armed for every lookup (progress
   handler every 1000 steps). Rust arms the same kind of gate (atomics read by a
   `progress_handler` closure).
5. **Online backup** (v0.3.0) — the table above plus a 30,000-row, 12 MB `big` table (3,480
   pages) backed up into a fresh `:memory:` connection, median of 15, 100 pages per step and all
   in one step. Pion `backup_to`; Rust `rusqlite::backup::Backup` (`run_to_completion(100, 0, None)`
   / `step(-1)`). stdout: the copy's page count, rows and the SHA-256 of its rows.

Speed ratio = rusqlite median / Pion median (> 1: Pion faster).

### Results (2026-12-14)

`pionc` `7a16438725ff` (`--release`), `rusqlite` 0.37.0 (`cargo --release`, LTO), 11 alternating
rounds, fresh database file per run. `FULLMUTEX` is the serialized threading mode this bridge
always opens connections with (rusqlite's default is `NO_MUTEX`); the second ratio column compares
like with like.

**macOS ARM64** — Apple M5 Pro, macOS 27.2.1, system `libsqlite3` (`/usr/lib/libsqlite3.dylib`), rustc 1.98.1:

| Workload | Implementation | Median | Min | vs rusqlite default (NO_MUTEX) | vs rusqlite FULLMUTEX |
|---|---|---:|---:|---:|---:|
| Point lookup x50,000 (prepared, by primary key) | pion query_all_binary | 90.97 ms | 86.88 ms | 0.95x | 0.98x |
| Point lookup x50,000 (prepared, by primary key) | pion step+column_* | 112.25 ms | 107.75 ms | 0.77x | 0.80x |
| Point lookup x50,000 (prepared, by primary key) | rust rusqlite | 86.54 ms | 82.99 ms | — | — |
| Point lookup x50,000 (prepared, by primary key) | rust rusqlite FULLMUTEX | 89.41 ms | 86.41 ms | — | — |
| Batch write 10,000 rows in 100 txns (commit hook on) | pion execute(Params) | 5.42 ms | 5.33 ms | 0.96x | 1.02x |
| Batch write 10,000 rows in 100 txns (commit hook on) | rust rusqlite | 5.18 ms | 5.14 ms | — | — |
| Batch write 10,000 rows in 100 txns (commit hook on) | rust rusqlite FULLMUTEX | 5.54 ms | 5.43 ms | — | — |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | pion query_all_binary | 1.11 ms | 1.05 ms | 1.01x | 1.41x |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | pion step+column_* | 4.60 ms | 4.46 ms | 0.24x | 0.34x |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | rust rusqlite | 1.12 ms | 1.10 ms | — | — |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | rust rusqlite FULLMUTEX | 1.57 ms | 1.41 ms | — | — |
| Point lookup x50,000 under a budget (progress handler every 1000) | pion query_all_binary+budget | 91.67 ms | 90.05 ms | 0.96x | — |
| Point lookup x50,000 under a budget (progress handler every 1000) | rust rusqlite+progress_handler | 87.67 ms | 85.90 ms | — | — |

Budget overhead on 50,000 point lookups (budget median / plain median - 1): pion +0.8%, rust +1.3%

**Linux x86_64** — dedicated VM, Intel Xeon @ 2.20 GHz (12 vCPU), kernel 6.6, GCC 13.3, Ubuntu
24.04 `libsqlite3` 3.45.1, rustc 1.100.1:

| Workload | Implementation | Median | Min | vs rusqlite default (NO_MUTEX) | vs rusqlite FULLMUTEX |
|---|---|---:|---:|---:|---:|
| Point lookup x50,000 (prepared, by primary key) | pion query_all_binary | 132.51 ms | 128.08 ms | 0.92x | 1.00x |
| Point lookup x50,000 (prepared, by primary key) | pion step+column_* | 209.62 ms | 204.49 ms | 0.58x | 0.63x |
| Point lookup x50,000 (prepared, by primary key) | rust rusqlite | 121.73 ms | 119.44 ms | — | — |
| Point lookup x50,000 (prepared, by primary key) | rust rusqlite FULLMUTEX | 132.37 ms | 129.73 ms | — | — |
| Batch write 10,000 rows in 100 txns (commit hook on) | pion execute(Params) | 12.43 ms | 12.21 ms | 0.85x | 0.91x |
| Batch write 10,000 rows in 100 txns (commit hook on) | rust rusqlite | 10.58 ms | 10.46 ms | — | — |
| Batch write 10,000 rows in 100 txns (commit hook on) | rust rusqlite FULLMUTEX | 11.31 ms | 11.20 ms | — | — |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | pion query_all_binary | 3.31 ms | 3.30 ms | 1.09x | 1.48x |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | pion step+column_* | 15.95 ms | 15.87 ms | 0.23x | 0.31x |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | rust rusqlite | 3.59 ms | 3.58 ms | — | — |
| Bulk read 10,000 rows x 5 cols into a binary frame (median of 30) | rust rusqlite FULLMUTEX | 4.91 ms | 4.89 ms | — | — |
| Point lookup x50,000 under a budget (progress handler every 1000) | pion query_all_binary+budget | 132.00 ms | 129.03 ms | 0.93x | — |
| Point lookup x50,000 under a budget (progress handler every 1000) | rust rusqlite+progress_handler | 122.71 ms | 116.41 ms | — | — |

Budget overhead on 50,000 point lookups (budget median / plain median - 1): pion -0.4%, rust +0.8%

**v0.3.0 online backup, Linux x86_64** (same kind of VM: Intel Xeon @ 2.20 GHz, 12 vCPU, kernel
6.6, `libsqlite3` 3.45.1; `pionc` `7a16438725ff` `--release`, rusqlite 0.37.0 with the `backup`
feature, rustc 1.100.0, 11 alternating rounds):

| Workload | Implementation | Median | Min | vs rusqlite default (NO_MUTEX) | vs rusqlite FULLMUTEX |
|---|---|---:|---:|---:|---:|
| Online backup of a 13 MB database into :memory:, 100 pages per step (median of 15) | pion backup_to | 12.24 ms | 11.90 ms | 1.00x | 0.99x |
| Online backup of a 13 MB database into :memory:, 100 pages per step (median of 15) | rust rusqlite Backup | 12.21 ms | 11.63 ms | — | — |
| Online backup of a 13 MB database into :memory:, 100 pages per step (median of 15) | rust rusqlite Backup FULLMUTEX | 12.16 ms | 11.90 ms | — | — |
| Online backup of a 13 MB database into :memory:, all pages in one step (median of 15) | pion backup_to | 12.12 ms | 11.72 ms | 0.99x | 0.99x |
| Online backup of a 13 MB database into :memory:, all pages in one step (median of 15) | rust rusqlite Backup | 11.93 ms | 11.46 ms | — | — |
| Online backup of a 13 MB database into :memory:, all pages in one step (median of 15) | rust rusqlite Backup FULLMUTEX | 11.99 ms | 11.77 ms | — | — |

Backup is page copying inside SQLite, so both sides run at the same speed (0.99–1.00x). The
bridge's pins, two ordered locks and per-step checks cost nothing measurable.

v0.3.0 against v0.2.0 on the same VM: both Pion benchmark binaries, alternating, 11 rounds,
byte-identical stdout:

| Workload | v0.2.0 median | v0.3.0 median | v0.3.0 / v0.2.0 |
|---|---:|---:|---:|
| Point lookup x50,000, query_all_binary | 133.92 ms | 133.12 ms | 0.994 |
| Point lookup x50,000, step+column_* | 208.55 ms | 212.69 ms | 1.020 |
| Point lookup x50,000 under a budget | 132.98 ms | 133.49 ms | 1.004 |
| Batch write 10,000 rows in 100 txns | 12.38 ms | 12.56 ms | 1.015 |
| Bulk read, query_all_binary (median of 30) | 3.33 ms | 3.30 ms | 0.991 |
| Bulk read, step+column_* (median of 30) | 15.88 ms | 15.83 ms | 0.997 |

Every ratio is within 2% (half faster, half slower), inside run-to-run spread. The v0.2.0 code
paths are unchanged: the only addition on them is one atomic add in `interrupt`. The v0.3.0
head-to-head run also reproduced the v0.2.0 rows above within 2%.

Where the time goes (Linux, in-memory, `valgrind --tool=callgrind` and C microbenchmarks against
raw `sqlite3_*` loops): the serialized (`FULLMUTEX`) SQLite mutex costs ~110–140 ns per point
lookup and ~70 ns per insert over `NO_MUTEX`, and the bridge's handle pin + `conn_lock` ~60–100 ns;
the `step` + `column_*` rows pay both on every value call, which is what one-call
`query_all_binary` / `execute` remove. Bulk reads win because `query_all_binary` reads each cell
with one `sqlite3_column_value` and encodes it in C.

Byte-identical stdout per workload (SHA-256 of every row frame):

- Point lookup x50,000 (prepared, by primary key): `point lookups=50000 bytes=3948620 sha256=820c05c4e4630fbe2c49f5e5d130d25d172302bffd167ad4cb5daabe26c18711`
- Batch write 10,000 rows in 100 txns (commit hook on): `write rows=10000 txns=100 commits=100 sha256=9a87ae511effe6049645a7647dc95c8e1fbc8204fb16da06eb7f9fcd637aeaf8`
- Bulk read 10,000 rows x 5 cols into a binary frame (median of 30): `bulk rows=10000 cols=5 bytes=699733 sha256=44869b080ac23cd9af594e0033df38cb3735350cc9f0bf2a78042fc4760a7873`
- Point lookup x50,000 under a budget (progress handler every 1000): `point lookups=50000 bytes=3948620 sha256=820c05c4e4630fbe2c49f5e5d130d25d172302bffd167ad4cb5daabe26c18711`
- Online backup (both modes): `backup pages=3480 rows=10000 big=30000/12000000 sha256=44869b080ac23cd9af594e0033df38cb3735350cc9f0bf2a78042fc4760a7873`


## Verification

```sh
pionc fmt --check . && pionc check --json . && pionc test --json .
cc -std=c11 -O2 -Wall -Wextra -Werror packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/t && /tmp/t
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/a && /tmp/a
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/ts && /tmp/ts
pionc run packages/sqlite/e2e/threads
```

Bundled mode (what Android compiles), on any host:

```sh
F="-DPION_SQLITE_BUNDLED -DSQLITE_THREADSAFE=1 -DSQLITE_DQS=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_TEMP_STORE=3 -DHAVE_USLEEP=1"
cc -O2 -w $F -c packages/sqlite/native/vendor/sqlite3.c -o /tmp/s3.o
cc -std=c11 -O2 -Wall -Wextra -Werror $F packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c /tmp/s3.o -lpthread -lm -o /tmp/b && /tmp/b
```

The C bridge also compiles and passes its suite against the SQLite 3.37.0 amalgamation headers
and library (the minimum supported version).
