# seep_blind_host

Native passive-storage host for [Seep](https://github.com/AFK-surf/pion-packages/tree/main/packages/seep).

## Overview

`seep_blind_host` bridges `seep::BlindReplica` and `seep::BlindCollector` to real passive-storage backends and durable local SQLite state:

- **Storage adapters (`seep::BlindStore`)**:
  - `S3BlindStore`: AWS SigV4 over `seep_runtime::HttpHop`, `HEAD` existence checks, `Range` reads, clock-skew recovery, and streaming `put_stream` / `get_stream`.
  - `WebDavBlindStore`: `PROPFIND Depth: 0` existence checks, atomic `PUT temp` + `MOVE` (`Overwrite: F`), recursive listing, `Range` reads, and streaming `put_stream` / `get_stream`. With several writers, atomic publishing depends on a server whose `MOVE` with `Overwrite: F` is itself atomic, such as `rclone` or Go `x/net/webdav`; a light single-writer server such as `dufs` 0.49.0 honors `Overwrite: F` only for requests that come one after another.
  - `MailboxBlindStore`: Relay `/v1/mailbox/` adapter over `seep_mailbox::MailboxStore` (`can_delete() == false`, automatically disabling client-side garbage collection).
  - `seep::SeepError` cannot say why a server refused, so every adapter keeps it: `last_error()` gives the `BlindHostError` of the last operation and `last_http_status()` the status it failed with. Both are `None` after an operation that succeeded. Threads that share a store share them too.
- **Durable SQLite row persistence (`BlindStateDb`)**:
  - Persists `BlindReplica::take_changes()` and `BlindCollector::take_changes()` atomically in a single transaction before executing network effects.
  - Isolates rows by `epoch_id` (`PRIMARY KEY (epoch_id, row_key)`) and atomically clears previous-epoch rows during `BlindHost::rotate` so cold `BlindHost::restore` never mixes MAC rows across epochs.
  - Maintains a monotonic elapsed clock across restarts.
- **Host driver (`BlindHost`)**:
  - Bounded request concurrency (`BlindHostConfig::max_concurrent_requests`, default 4, range `1..=16`) plus `execute_bounded_http_gets`.
  - Incremental `DeltaBatch` publishing (`publish_batch`) with `needs_epoch()` write-blocking guard and `BeginBlobFrom` incremental pack reuse.
  - Automatic `BlindEvent::Recheck` scheduling on cold `BlindHost::restore`.
  - Two-step garbage collection (`collect`) with automatic skip for non-deletable backends.
  - Retired `g/` layout cleanup (`clean_retired_layout`) that leaves `v4/`, `o/`, and unrelated objects untouched.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.2.15 | Pinned `seep` 0.6.2, `seep_runtime` 0.4.14, and `pion-packages` at `27f21134` | Requires `seep` >= 0.6.3, `seep_runtime` >= 0.4.15, and aligns `pion-packages` pins to `ef3dbee3` (including `crypto` 0.8.13) | Update dependencies together. |
| 0.2.14 | S3 reads treated any 404 as an absent object, and the host did not expose its write cursor. | `S3BlindStore::get`, `get_range`, and `get_stream` use the same S3 response parser. A 404 `NoSuchBucket` surfaces as `BlindHostError::S3`, and streaming reads also return structured S3 errors such as `QuotaExceeded` for 507 while preserving the HTTP status. `BlindHost::generation` and `BlindHost::sequence` report the write cursor. | Handle missing buckets as configuration failures. |
| 0.2.13 | `S3BlindStore` kept every unfinished `list` cursor in memory without a limit and passed unknown `s3c:` cursors to S3 | `S3BlindStore` keeps at most 64 `list` cursors in FIFO order, clears them on `close`, consumes each cursor once, and fails locally on expired, reused, or prefix-mismatched `s3c:` cursors without leaving valid cursors damaged | Restart listing from `None` if an old `S3BlindStore` cursor has expired |
| 0.2.13 | Pinned `seep` 0.5.8 and `seep_s3` 0.3.2 | Requires `seep` >= 0.6.0, `seep_s3` >= 0.3.3 and `seep_mailbox` >= 0.2.2 and aligns `pion-packages` pins to `88a03c4f` | Update dependencies together. |
| 0.2.12 | `BlindHost` drove passive-storage requests serially (`peak_concurrency = 1`), persisted one SQLite transaction per step, uploaded each small blob into its own `v4/p/*` pack, and `WebDavBlindStore` defaulted `prefer_precheck` to `true` | `BlindHost` adds bounded concurrent execution (`ConcurrentBlindStore` / `*_concurrent` with per-worker Keep-Alive `HttpHop`, default `max_concurrent_requests = 8`), coalesces SQLite transactions per network wave, adds optional small-blob shared `v4/p/*` pack batching via `BeginBlobBatch` (default `batch_small_blobs = false` on existing sync `drive`/`publish_batch`/`catch_up`/`recheck` for zero-breakage compatibility with `job.digest()` callbacks; default `true` on `*_concurrent`), adds `pull_blobs` / `pull_blobs_concurrent` with session-scoped 16 MiB LRU `v4/p/*` cache and single-flight deduplication, defaults `WebDavBlindStore` `prefer_precheck` to `false` (flipping `true` on 412 and resetting `false` on 404/Created), and pins `pion-packages` to `3369b8c5` (`seep` >= 0.5.8, `seep_s3` >= 0.3.2) | Existing sync `BlindHost` callers need no changes; opt into `*_concurrent` / `pull_blobs_concurrent` (or pass `batch_small_blobs = true`) with `seal_pack_job` / `BlindPackJob::chunk_digest(pos)` |
| 0.2.11 | Pinned `seep_runtime` 0.4.10, `seep` 0.5.4, and the previous `pion-packages` revision | Requires `seep_runtime` >= 0.4.11, `seep` >= 0.5.5, and aligns `pion-packages` pins to `fb7a8d73` | Update dependencies together |
| 0.2.10 | Each WebDAV page rescanned the tree | `WebDavBlindStore` reuses a bounded snapshot for a matching continuation cursor; listings above 65,536 keys still page normally and are rescanned | Use the same API |
