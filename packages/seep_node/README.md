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
- Generic file-independent SQLite schema (`versions`, `ctx`, `blobs`, `stages`)
  with host-managed blob reference counts driving explicit `WantBlob` / `ForgetBlob` and `DurableAck`.
- Configurable desktop and mobile keep-alive and reconnect-backoff profiles.

## Storage

`add_group` keeps the content of a group in the SQLite store of the node. `add_hosted_group` gives
it to a `GroupHost` instead, such as a folder of `seep_fs_host`. The node then hands the host every
storage effect of the engine and feeds the host's events back.

Each change of such a group is one row of `versions`. After 64 rows, or twice as many as the last
snapshot has if that is more, the node replaces them by a snapshot of the state in one transaction, so
neither the file nor the time of a restart grows with the number of changes made. `compact_group` does
the same at any time. A row that cannot be replayed makes `add_group` fail instead of being skipped.

New stores use schema version 2 and omit the redundant manifest pages table. `NodeStore::open`
also accepts version 1 and preserves its version and existing tables. It refuses other versions,
including a non-empty store with no version, before changing the database.

Every chunk is hashed before it is sent. If it does not match, the node drops it, tells the engine
that it is missing and fetches it again from another peer. A peer never gets the damaged bytes.

The node tells the engine how many bytes of a stream have left (`BytesWritten`), so an engine
never queues more than its window for a slow peer.

## Peers on the LAN

With `NodeConfig::enable_lan` the node takes what the LAN beacon says about its own peers: an address
found for a peer of `add_peer` is dialed at once, and one that is lost is forgotten. A peer is known by
its endpoint ID or by the fingerprint given to `add_peer`, and only announcements of the mode
`GroupPeer` count. `take_lan_events` gives the application everything the beacon found and lost since
the last call, in order and at most the last 256 events.

The beacon reports a device once for as long as it stays, so a peer that is added after its device was
found gets no address from that. Take the address from `take_lan_events` and give it to `add_peer`.

Call `node.set_lan_roles(world, roles, now_us)` to replace the beacon roles and schedule discovery.
With LAN disabled, the call succeeds without making a change.

## Reconnecting

A peer that is gone is dialed again after a backoff that doubles with every failure. Two calls cut it
short: `add_peer` with a new address for a known peer resets the backoff and takes the place of a dial of
the old one, and `dial_peer` dials the address it has at once. The same address again, or none, changes
neither the backoff nor a dial. `dial_peer` returns `false` for a peer that is unknown, connected or
being dialed.

Call `node.is_peer_synchronized(group_id, peer_id)` after polling to check whether that peer's
current group stream has caught up to the state that the peer advertised. It returns false for
unknown groups or peers, after a disconnect, or while the stream is still catching up.

## Limits of speed

```pion
node.set_rate_limits(PathClass::Wan, RateLimits::{ upload: 500000L, download: 0L })?
```

Limits are bytes per second, and 0 means none. `PathClass::Lan` holds for direct connections to
private, link-local and loopback addresses, `PathClass::Wan` for all others and for relays. Each
class has its own token bucket for each direction, which all groups and peers share. Limits may
change at any time, and a connection that moves to another path goes by the limits of that one.

- Only the content of files waits. Changes, manifests and requests are counted, but go first, and end
  a chunk that is under way ahead of its time. What goes over the limit for that is made up for
  afterwards, up to 8 seconds' worth. Below 128 KiB/s that may not cover a large chunk (they have at
  most 1 MiB), and a change then waits for its end. On the way in it waits 5 seconds at most, since the
  peer would take the silence for a dead stream: the rest of that chunk, which is here already, goes
  to the engine at once.
- A stream that has to wait still moves 1 KiB every 2 seconds, so that no peer takes it for dead. A
  limit below 512 B/s is therefore not kept.
- A limit for downloads holds back what the engine gets, which then asks for less. What it asked for
  already, at most 16 MiB, arrives as fast as the peer sends it, and waits in memory.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.1.15 | Pinned `seep` 0.6.2, `quic` 0.3.37, `seep_p2p` 0.2.12, `seep_runtime` 0.4.13, and `pion-packages` at `27f21134` | Requires `seep` >= 0.6.3, `quic` >= 0.3.38, `seep_p2p` >= 0.2.13, `seep_runtime` >= 0.4.15, and aligns `pion-packages` pins to `ef3dbee3` (including `crypto` 0.8.13) | Update dependencies together. |
| 0.1.14 | Pinned `seep` 0.5.8 and `seep_p2p` 0.2.11 | Requires `seep` >= 0.6.0 and `seep_p2p` >= 0.2.12 and aligns `pion-packages` pins to `88a03c4f` | Update dependencies together. |
| 0.1.14 | The node wrote duplicate manifest pages to SQLite. | The node writes the manifest only to the blob row. | New databases use schema version 2 and require a version 2 reader. Version 1 databases open without migration. |
| 0.1.13 | Where both sides had opened a stream for the same group, as after a peer had come back, `next_timeout_us` went on naming a time that had passed for as long as the connection lasted. A loop that waits until that time never slept and kept one core busy. | It names the time of the next thing that is due. | Nothing. |
| 0.1.13 | Hosted groups depended on their caller to poll for worker completions. | Hosted groups can bind their workers to the node poller and provide a fallback deadline. | Supply the optional waker and polling callbacks when attaching a group. |
| 0.1.12 | Pinned `seep_p2p` 0.2.9, `seep_runtime` 0.4.10, `udp` 0.1.12, `seep` 0.5.4, `quic` 0.3.34, and `tls13` 0.6.13 | Requires `seep_p2p` >= 0.2.10, `seep_runtime` >= 0.4.11, `udp` >= 0.1.13, `seep` >= 0.5.5, `quic` >= 0.3.35, `tls13` >= 0.6.14, and aligns `pion-packages` pins to `fb7a8d73` | Update dependencies together |
| 0.1.11 | The loopback throughput test accepted 800 KB/s | The socket budget test requires 4,000 KB/s to catch loopback throughput regressions | No application changes |
| 0.1.8 | The app could not tell when a newer session took over a packet relay connection. | `take_replaced_relays` drains the most recent 64 replaced relay URLs. | Read the queue after polling if the app needs to tell the user. |
| 0.1.7 | Outbound data could wait for the next poll. Compaction rebuilt a second in-memory store. | Polls send pending writes before returning, and compaction verifies and writes one snapshot batch at a time. | Event loops can watch the transport with `register_poller` and use `next_timeout_us` for scheduled deadlines. |
