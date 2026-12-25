# Seep Node

`SeepNode` is the sole owner of per-group `seep::SeepEngine` instances over a
single shared `seep_p2p::NetDriver` and a generic SQLite store (`WAL +
synchronous=FULL`).

## Architecture

- One QUIC connection per peer, multiplexed across multiple sync groups with
  one bidirectional QUIC stream per group (prefixed by the 32-byte `group_id`).
- Sync streams use outer `seep_quic` mutual Ed25519 RPK + `X25519MLKEM768`
  (`seep/5` ALPN) and RFC 5705/8446 exporter keying material via
  `SeepEvent::OpenStream`, with no inner TLS layer.
- Generic file-independent SQLite schema (`versions`, `ctx`, `blobs`,
  `manifest_pages`, `stages`) with host-managed blob reference counts driving
  explicit `WantBlob` / `ForgetBlob` and `DurableAck`.
- Configurable desktop and mobile keep-alive and reconnect-backoff profiles.

## Storage

`add_group` keeps the content of a group in the SQLite store of the node. `add_hosted_group` gives
it to a `GroupHost` instead, such as a folder of `seep_fs_host`. The node then hands the host every
storage effect of the engine and feeds the host's events back.

Every chunk is hashed before it is sent. If it does not match, the node drops it, tells the engine
that it is missing and fetches it again from another peer. A peer never gets the damaged bytes.

The node tells the engine how many bytes of a stream have left (`BytesWritten`), so an engine
never queues more than its window for a slow peer.
