# Working on `AFK-surf/pion-native` (for agents)

`AFK-surf/pion-native` hosts official cross-platform native/FFI runtime bridge packages for Pion (e.g. `packages/sqlite`). Read this before modifying any package or C shim.

## 1. Safety & API Invariants (Non-Negotiable)

- **Never expose raw pointers or forgeable handles**: all native resource wrapper structs (such as `Db`, `Stmt`) MUST keep their internal handle fields `priv` (`priv handle : Int64`). External callers must never be able to construct or read raw handle integers.
- **Generation-checked handle tables**: every C bridge (`native/pion_<pkg>.c`) MUST translate integer handles through lock-protected, generation-checked slot tables. Double-close, use-after-close, double-finalize, and child-handle use after parent close MUST safely return `Err` without UAF, memory leaks, or crashes.
- **Zero business-domain naming**: symbol prefixes must be generic `pion_<pkg>_*` (never application-specific prefixes).
- **Cross-platform C11**: C shims must compile cleanly under `-std=c11 -O2 -Wall -Wextra -Werror` on Linux/macOS/iOS (POSIX `pthread_mutex_t`) and Windows (`SRWLOCK`), with zero non-portable extensions and explicit `[link.<target>]` tables in `pion.toml`.
- **Preserve Pion RC liveness across FFI**: whenever passing `.as_cstr()` or `bytes_data_ptr(b)` into an `extern "C"` call, retain the owning Pion value until after the call returns (e.g. `let _ = b.length()`).
- **Matched allocators**: free `ptr_alloc(...)` buffers with `ptr_free(...)` and C `malloc(...)` buffers returned across FFI with the package's `pion_<pkg>_free(...)`.

## 2. Repository Structure

```text
pion.toml                        # Root [workspace] manifest
README.md                        # Overview, platform link requirements, usage
AGENTS.md / CLAUDE.md            # Agent engineering rules
index/<name>.toml                # Git-index registry entry (SPEC.md §6)
packages/<name>/                 # Native bridge package
  pion.toml                      # [package] + [link.<target>] tables
  native/pion_<name>.{h,c}       # Cross-platform C11 FFI bridge
  native/pion_<name>_test.c      # Standalone C11 unit + sanitizer test
  src/<name>.pion                # Safe Pion wrapper API
  <name>_test.pion               # Full Pion integration & safety test suite
.github/workflows/ci.yml         # Ubuntu + macOS CI (<= 60s target, 3m hard cap)
```

## 3. Verification & CI Policy

- Every CI job enforces `timeout-minutes: 3`, records `JOB_START_EPOCH`, warms caches on `push: branches: [main]`, and emits a `::warning` if duration exceeds 60s. Never split jobs or add matrix shards to duck timeouts.
- Zero worktree pollution: never commit binaries, temporary `.db`/`.db-wal`/`.db-shm` files, or build artifacts. `git status --porcelain --ignored` must be clean after tests.
- Before pushing or opening a PR, run:
  ```sh
  pionc fmt --check .
  pionc check --json .
  pionc test --json .
  cc -std=c11 -O2 -Wall -Wextra -Werror packages/sqlite/native/pion_sqlite.c packages/sqlite/native/pion_sqlite_test.c -lsqlite3 -lpthread -o /tmp/pion_sqlite_test && /tmp/pion_sqlite_test
  ```
