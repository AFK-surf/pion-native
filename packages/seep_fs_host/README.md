# Seep filesystem host

`Host::open` takes a working tree, a SQLite path in a private directory outside the
tree, and the Seep domain, identity, roster and epoch keys. Use one host per tree.
Pass Unix milliseconds to the host methods and keep time nondecreasing. The
initial scan and each subsequent call return Seep transport effects.

The host negotiates only the `seep/3.1` ALPN, which acknowledges complete chunks.
Feed connection events to `Host::step` and stream data to `Host::receive`. Keep
each input buffer at or below `seep::max_frame_bytes`. Ready buffers can share
one call so completed chunks can share a file flush. Handle the returned writes,
closes and fallback dials in the transport. Drive `Timer` using
`Host::next_deadline_ms`. Call `Host::poll` to process filesystem changes and
`Host::scan` to request a full reconciliation. Close the host before reopening it.

The host synchronizes regular files. It reads source chunks directly from the
working tree and verifies each chunk. Downloads are assembled in
`.seep-tmp/` and renamed into place without replacing an untracked file.
An update to a root-level file can use a CoW clone when the old and new versions
have equal lengths and share a block. Other updates use positional writes into
a new stage. The host archives remote replacements and deletions in
`.seep-trash/` with 30-day retention. Conflict filenames and ignore rules are
provided by `seep_fs`. Deleting a conflict copy retires its version throughout
the share. Editing a copy makes it an ordinary file and retires the original
conflict version in the same update.

SQLite records completed chunks after the stage is flushed. Startup rechecks
those chunks before advertising availability and resumes the watcher journal on
platforms that supply a cursor. On journal overflow the host rescans the tree.
