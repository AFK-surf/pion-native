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
