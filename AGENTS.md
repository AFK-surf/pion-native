# Working on `AFK-surf/pion-native` (for agents)

`AFK-surf/pion-native` hosts official cross-platform native/FFI runtime bridge packages for Pion (e.g. `packages/sqlite`). Read this before modifying any package or C shim.

## 1. Safety & API Invariants (Non-Negotiable)

- **Never expose raw pointers or forgeable handles**: all native resource wrapper structs (such as `Db`, `Stmt`) MUST keep their internal handle fields `priv` (`priv handle : Int64`). External callers must never be able to construct or read raw handle integers.
- **47-bit generation-checked tables + per-connection serialization + inflight drain**: every C bridge (`native/pion_<pkg>.c`) MUST translate integer handles through lock-protected, generation-checked slot tables (retiring slots instead of wrapping), serialize per-resource SQLite calls and borrowed-buffer copies under a per-connection lock (`conn_lock`), and drain all in-flight operations via a condition variable before freeing underlying C objects in `finalize`/`close`. Never acquire `g_table_lock` while holding `conn_lock`.
- **SQLite v0.2 additions (`packages/sqlite`)**: `close` has two states — `closing = 1` (draining: `interrupt` may still *pin* the handle, i.e. bump `inflight` under `g_table_lock` without taking `conn_lock`, to cut a long statement short) and `closing = 2` (teardown: nothing may pin it; set while still holding `g_table_lock` right after the drain). `interrupt`, `set_yield` and `drain_commits` use that pin-only path; everything else keeps `acquire_db`/`acquire_stmt`. Handles are still validated and pinned under `g_table_lock`, but `inflight` / `closing` are sequentially consistent atomics so a release decrements without the table lock and takes it only to broadcast when it saw `closing` (waiters store `closing`, then re-read `inflight` under the lock, so no wakeup is lost). The commit hook (installed at `open`, before the handle is published) and the budget gate (installed lazily on the connection's progress handler) only touch per-slot atomics in the static slot table, never call back into Pion, and never take a lock. `query_all_binary` / `execute` run reset → bind (parameter frame, text/blob `SQLITE_STATIC`; frame parameters hold for that call only and are dropped lazily — per-statement `borrowed` flag — before any later `step` / `bind_*` / parameterless run) → step → reset in one `conn_lock` hold; frames are bounded (`SQLITE_TOOBIG` past `max_bytes` / `INT32_MAX - 16`, never truncated; a frame's capacity never exceeds its limit) and cell reads go through one `sqlite3_column_value` per cell. Keep the C bridge compiling against SQLite 3.37.0 headers (guard newer constants with `#ifdef`, reporting `-1`).
- **UDP (`packages/udp`) handle model**: sockets use the same 16-bit slot + 47-bit generation handles, but each slot packs `generation | closing | inflight` into one atomic word so `send`/`recv`/`poll` pin a handle with a single compare-and-swap and run concurrently on one socket (the kernel serializes datagram syscalls; no borrowed buffers cross the boundary, so there is no `conn_lock`). `close` takes `g_table_lock`, sets `closing`, wakes pollers (`shutdown` + 50 ms poll slices; `poll` re-checks `closing` after every wakeup and returns `BAD_HANDLE` first), waits on the condition variable until `inflight` drains, then closes the descriptor. Kernel-filled control messages and addresses are decoded only after checking them against the returned lengths. Multi-threaded behaviour that needs a `World` is exercised by `packages/udp/e2e/threads` (`pionc run`). Hot-path entry points must stay allocation-free on both sides (`*_status` Pion variants return raw status codes).
- **Netwatch (`packages/netwatch`) handle model**: monitors use the UDP packed-state handles; `close` sets `closing`, then signals the monitor's wake descriptor (`eventfd` / self-pipe / manual-reset Win32 event) that stays signalled so every blocked `poll` wakes (a poller that drained it re-checks `closing` and re-arms it), drains `inflight`, and only then closes sockets / calls `CancelMibChangeNotify2`. Draining and the classifier state (Linux address cache) sit under a per-monitor `conn_lock`, never held while taking `g_table_lock`. Netlink / routing-socket parsers must stay pure byte parsers with explicit length checks (exposed as test hooks: `monitor_feed`, `monitor_feed_netlink`, `route_parse_addrs`). Windows must use IP Helper only (never WMI).
- **fs_ops (`packages/fs_ops`) handle model**: open files and held locks share one table of UDP-style packed-state handles; each slot also records its kind (read-only file, read-write file, lock), checked when pinned, so a lock handle is never a file handle and `pwrite` refuses a read-only one. `pread` / `pwrite` / `fsync` pin with one CAS and run concurrently (no `conn_lock`: positional I/O shares no file offset); `close` / `unlock` set `closing` under `g_table_lock`, wait for `inflight` to drain, then close the descriptor. Every `*_under` entry point opens `root` (`O_DIRECTORY | O_NOFOLLOW`) and each directory component of `rel` with `openat(.., O_DIRECTORY | O_NOFOLLOW)`, acting only through the last directory descriptor and the leaf name (Windows: held parent handles without `FILE_SHARE_DELETE`, `FILE_FLAG_OPEN_REPARSE_POINT`, reparse points refused); `root` loses its trailing separators before the no-follow open (`open("link/", O_NOFOLLOW)` would resolve the link), and `rel` rejects absolute paths, empty (`a//b`) / `.` / `..` components and a trailing separator (one is accepted only by the directory operations), treating `\\` as a separator on every platform. Anything that truncates or rewrites a file in place does so through the descriptor it validated (never by reopening the path), and temporaries are random names made `O_CREAT | O_EXCL | O_NOFOLLOW`. Every path crosses the FFI as `(ptr, len)` NUL-terminated at `len` with no earlier NUL; regular-file opens use `O_NONBLOCK` and `fstat`-check `S_ISREG` so a FIFO never blocks. Symbols use the `pion_fs_ops_` prefix: the Pion runtime itself owns `pion_fs_*` (`pion_fs_cpath`, `pion_fs_readlink`, ...). Tests needing a `World` (threads) live in `packages/fs_ops/e2e/threads`.
- **Zero `abort()` on OOM**: bridge helpers must return `SQLITE_NOMEM` on allocation failure and propagate `Err(SQLITE_NOMEM)` to Pion.
- **Strict FFI boundary validation**: reject `OPEN_NO_MUTEX` (always enforce `SQLITE_OPEN_FULLMUTEX`), validate flag combinations, reject embedded NUL bytes in paths/SQL, reject multi-statement `prepare`, reject `data == NULL && len > 0` on `bind_text`/`bind_blob`, and guard `column_*` value reads with `sqlite3_data_count`.
- **Zero business-domain naming**: symbol prefixes must be generic `pion_<pkg>_*` (never application-specific prefixes).
- **Cross-platform C11**: C shims must use standard headers (`<sqlite3.h>` / `<winsqlite/winsqlite3.h>`) and compile cleanly under `-std=c11 -O2 -Wall -Wextra -Werror` on Linux/macOS/iOS (POSIX `pthread_mutex_t`/`pthread_cond_t`) and Windows (`SRWLOCK`/`CONDITION_VARIABLE`).
- **Preserve Pion RC liveness across FFI**: whenever passing `.as_cstr()` or `bytes_data_ptr(b)` into an `extern "C"` call, retain the owning Pion value until after the call returns (e.g. `let _ = b.length()`).
- **Matched allocators**: free `ptr_alloc(...)` buffers with `ptr_free(...)` and C `malloc(...)` buffers returned across FFI with the package's `pion_<pkg>_free(...)`.
- **Honest migration boundary**: v0.1.0 links system `-lsqlite3`/`winsqlite3` and is not a drop-in replacement for host-embedded SQLite binaries (`monoid`) or NDK Android (`Cue/comma_store`); host-provided SQLite mode and Android/Windows CI are v0.2.0 milestones.

## 2. Repository Structure

```text
pion.toml                        # Root [workspace] manifest
README.md                        # Overview, platform link requirements, usage
AGENTS.md / CLAUDE.md            # Agent engineering rules
index/<name>.toml                # Git-index registry entry (SPEC.md §6)
packages/<name>/                 # Native bridge package
  pion.toml                      # [package] + [link.<target>] + [link.test] tables
  native/pion_<name>.{h,c}       # Cross-platform C11 FFI bridge
  native/pion_<name>_test.c      # Standalone C11 unit + concurrent race + sanitizer test
  native/test_tmp.c              # Test-only isolated temp DB helper ([link.test]; sqlite)
  bench/                         # Optional head-to-head benchmark vs the reference implementation
  e2e/threads/                   # Optional multi-threaded `pionc run` check (needs a World)
  src/<name>.pion                # Safe Pion wrapper API
  <name>_test.pion               # Full Pion integration & safety test suite
.github/workflows/ci.yml         # Ubuntu + macOS CI (<= 60s target, 3m hard cap, ASan+UBSan+TSan)
```

## 3. Verification & CI Policy

- Every CI job enforces `timeout-minutes: 3`, records `JOB_START_EPOCH`, warms caches on `push: branches: [main]`, and emits a `::warning` if duration exceeds 60s. Never split jobs or add matrix shards to duck timeouts.
- Only `main` pushes write heavy caches: the Pion CAS uses split `actions/cache/restore` + `actions/cache/save` (`if: github.ref == 'refs/heads/main'`), and `concurrency.cancel-in-progress` never cancels `main`. The `ci-policy` job runs the org gate `AFK-surf/pion` `reusable-ci-policy.yml` (pinned SHA, `max-timeout: 3`, `forbid-pr-cache-save: true`); check locally with `sh <pion>/scripts/check-ci-policy.sh --default-branch main --max-timeout 3 --forbid-pr-cache-save .`.
- Zero worktree pollution: never commit binaries, temporary `.db`/`.db-wal`/`.db-shm` files, or build artifacts. `git status --porcelain --ignored` must be clean after tests.
- Before pushing or opening a PR, run:
  ```sh
  pionc fmt --check .
  pionc check --json .
  pionc test --json .
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/pion_sqlite_test && /tmp/pion_sqlite_test
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/pion_sqlite_asan && /tmp/pion_sqlite_asan
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/pion_sqlite_tsan && /tmp/pion_sqlite_tsan
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/udp/native/pion_udp.c packages/udp/native/pion_udp_test.c -lpthread -o /tmp/pion_udp_test && /tmp/pion_udp_test
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/udp/native/pion_udp.c packages/udp/native/pion_udp_test.c -lpthread -o /tmp/pion_udp_asan && /tmp/pion_udp_asan
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/udp/native/pion_udp.c packages/udp/native/pion_udp_test.c -lpthread -o /tmp/pion_udp_tsan && /tmp/pion_udp_tsan
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/netwatch/native/pion_netwatch.c packages/netwatch/native/pion_netwatch_test.c -lpthread -o /tmp/pion_netwatch_test && /tmp/pion_netwatch_test
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/netwatch/native/pion_netwatch.c packages/netwatch/native/pion_netwatch_test.c -lpthread -o /tmp/pion_netwatch_asan && /tmp/pion_netwatch_asan
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/netwatch/native/pion_netwatch.c packages/netwatch/native/pion_netwatch_test.c -lpthread -o /tmp/pion_netwatch_tsan && /tmp/pion_netwatch_tsan
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/fs_ops/native/pion_fs_ops.c packages/fs_ops/native/pion_fs_ops_test.c -lpthread -o /tmp/pion_fs_ops_test && /tmp/pion_fs_ops_test
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/fs_ops/native/pion_fs_ops.c packages/fs_ops/native/pion_fs_ops_test.c -lpthread -o /tmp/pion_fs_ops_asan && /tmp/pion_fs_ops_asan
  cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/fs_ops/native/pion_fs_ops.c packages/fs_ops/native/pion_fs_ops_test.c -lpthread -o /tmp/pion_fs_ops_tsan && /tmp/pion_fs_ops_tsan
  pionc run packages/netwatch/e2e/threads
  pionc run packages/sqlite/e2e/threads
  pionc run packages/fs_ops/e2e/threads
  ```
- `packages/fs_ops` also cross-compiles its Windows branch with `-Wall -Wextra -Werror` (`zig cc -target x86_64-windows-gnu -std=c11 -O2 -c packages/fs_ops/native/pion_fs_ops.c`, or `x86_64-w64-mingw32-gcc`).
