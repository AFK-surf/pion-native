# Seep filesystem host

`seep_fs_host` keeps one directory tree in step with a Seep group. It does all the storage work
of a `seep::SeepEngine` and turns changes on disk into deltas. It owns no engine, socket or
thread. `seep_node` runs any number of hosts, one for each group.

## Use

```pion
let host = seep_fs_host::Host::open(root, index_path, actor_id, seep_fs_host::Options::default(), now_ms, workers=Some(workers))?
// Start the engine of the group with this store.
let store = host.restore()?
```

The owner of the engine then does four things:

- It gives each effect to `handle`. `false` means that the effect is not for the host.
- It calls `tick` with the Unix time in milliseconds, and again at once while that returns `true`.
- It steps the engine with the events from `take_events`, in their order.
- It calls `caught_up` once the state of a peer was merged completely.

With `seep_node` these are the four functions of a `GroupHost`:

```pion
node.add_hosted_group(config, store, seep_node::GroupHost::{
  handle: fn(effect) { host.handle(effect) },
  tick: fn() { host.tick(fs_ops::unix_time_ms()) },
  take_events: fn() { host.take_events() },
  caught_up: fn() { host.caught_up() },
})?
```

Reading, hashing, copying and flushing happen on the threads of `Workers`, which several hosts
can share. The index has to lie outside the tree. Use one host for each tree, and close it before you
open it again.

**An application has to pass `workers`.** `Host::open` takes `workers=None` by default, and then `tick`
reads, hashes, copies and flushes files itself, on the thread that calls it. A large file or a slow disk
then holds up the event loop, and with `seep_node` also the connections of every other group. Start the
threads in a scope that outlives the hosts:

```pion
let workers = seep_fs_host::Workers::new()
workers.start(s, 2) // `s` is the `Scope`.
// Give `workers=Some(workers)` to each `Host::open`. At the end call `workers.close()`, then close the hosts.
```

A device that may read the group but not write to it needs `Direction::ReceiveOnly`, since its
peers refuse its deltas.

## What it guarantees

- **A crash loses nothing.** A delta and the rows it changes are committed in one SQLite
  transaction (WAL, `synchronous=FULL`). New content is written to a stage, checked, flushed and
  only then moved into place. Before a batch of moves starts, each one is written down.
- **Nothing is overwritten unseen.** A file that changed since the last scan is scanned first.
  What a peer replaces or deletes goes to `.seep-trash/`, for 30 days by default.
- **A replaced file is never missing.** The new version and the old one trade places in one step, so
  that whoever opens the path gets one of them. Where the filesystem cannot do that (Windows, some
  network and FUSE filesystems), the old version is moved away first, as for a deletion.
- **An empty disk is not a deletion.** The folder has a marker file, `.seep-folder`. While it is
  missing, nothing is read, written or announced (`accept_root` makes a new one). A scan that finds
  too many deletions waits for `confirm_deletes` or `restore_deletes`.
- **One path cannot stop the others.** A locked file, a name this system cannot store or a full disk
  becomes an entry in `issues`, which is tried again later and less often each time. A file here that
  cannot be read while its content is needed for another is asked for again, 6 times within about a
  minute, before its chunks are downloaded. It stays where it is.
- **Damaged bytes are never served.** Every chunk is hashed against the hash the engine expects
  before it goes out, and against the manifest before it is used.
- **A restored backup of the index is safe.** Local changes get no sequence number before
  `caught_up`, unless `wait_for_peer` is off.
- **Links stay inside.** No path is followed through a symbolic link, and a link that leads out of
  the folder is reported and not made.

## What it costs

A scan reads directories, and it hashes only files whose size, times or inode changed. A change
that the watcher reports reads one directory. Without a watcher full scans find the changes
(`unwatched_rescan_ms`). Up to 1024 files share one transaction and one delta.

A new version of a file, or a new file, takes the chunks it can from the version before, from any
other file of the folder and from the trash, and downloads the rest. For that the index knows where
each chunk of a file of several chunks lies, which takes about 21 bytes for each of them. Only the
first 8 bytes of a hash are looked up there, and what is found is hashed in full before it is used.

An interrupted download goes on where it ended. What was written and flushed before a restart is not
read again: the finished file is checked once, before it is moved into place. If a part of it turns
out to be damaged, only that part is fetched again.

Manifests are stored and read in pages, so a file of 100 GiB needs little memory. The engine gets
at most 256 downloads at a time.

## Limits

- Files, directories and symbolic links are synchronized, with modification times and, depending on
  `Permissions`, their mode. Owners, extended attributes and special files are not.
- Two names that differ only in case, or that Windows cannot store, are kept apart or reported as
  `seep_fs` says.
- An index of another version of the schema is refused and left as it is. Remove it to start anew. The
  folder is then compared with its peers, and equal files are not downloaded again.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.2.14 | Pinned `seep` 0.6.2 and `pion-packages` at `27f21134` | Requires `seep` >= 0.6.3 and aligns `pion-packages` pins to `ef3dbee3` | Update dependencies together. |
| 0.2.13 | Pinned `seep` 0.5.8 | Requires `seep` >= 0.6.0 and aligns `pion-packages` pins to `88a03c4f` | Update dependencies together. |
| 0.2.13 | The host retained out-of-order chunks to try to verify a completed stage without reading it back. | The host verifies completed multi-chunk stages from disk without retaining out-of-order chunks for verification. | Nothing. |
| 0.2.12 | Multi-chunk downloads waited for a second disk job and read the stage back if chunks arrived slightly out of order. | The write job flushes its own batch, and a bounded reordering window lets the host verify and publish stages without reading them back. | Nothing. |
| 0.2.12 | A new download flushed intermediate chunks separately and read the whole file back. | Workers share a barrier for partial writes, verified stages can publish directly, and remote moves can reuse existing files across projection batches. Recovery recognizes timestamps rounded down to Windows FILETIME precision. | Nothing. |
| 0.2.11 | Pinned `seep` 0.5.4 and the previous `pion-packages` revision | Requires `seep` >= 0.5.5 and aligns `pion-packages` pins to `fb7a8d73` | Update dependencies together |
| 0.2.10 | The file host used `dstate_sync` 0.3 and the previous `seep_fs` pin | The file host requires `dstate_sync` 0.4.0 and `seep_fs` 0.1.1 | Update the dependencies together |
