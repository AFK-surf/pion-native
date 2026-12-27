# Pure Native Network Driver for Seep

`NetDriver` is a pure network driver over `seep_quic`, `seep_lan`, `udp`, and
`netwatch`. It owns no `SeepEngine` and has zero third-party P2P stack
dependencies.

## Responsibilities

- Non-blocking UDP socket I/O and local address tracking via `netwatch`.
- `seep_quic::Endpoint` lifecycle (direct multipath QUIC, NAT holepunching,
  UDP public address probes, and TLS exporter key material).
- Non-blocking `/v1/pkt` WebSocket relay dialing with verified TLS 1.3
  (`RelayTrustMode`), `seep_quic::RelayClient` challenge authentication, and
  jittered exponential reconnect backoff.
- Optional LAN discovery via `seep_lan::LanBeacon` UDP multicast/broadcast.
- Finite-time stream closure reporting (`NetEvent::StreamClosed`) on peer
  disconnect, reset, or connection timeout.

## Interface

Drive the network layer via `poll(w, now_us) -> Array[NetEvent]` and
`apply(w, now_us, cmd) -> Result[Unit, NetError]`.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.2.8 | A slow or unread packet relay could grow the client outbound write buffer without bound. | Datagram forwarding backpressures at a 256 KiB outbound high-water mark, total outbound relay bytes are hard-capped at 1 MiB (closing and backing off when exceeded), and outer TLS traffic keys and entropy are wiped on close. | Nothing; brief congestion backpressures datagrams while stalled or malicious relays disconnect cleanly and retry with backoff. |
| 0.2.6 | A replaced packet relay connection reconnected automatically. | Close 4009 emits `RelayDisconnected` for a ready relay, then `RelayReplaced`, and stops retrying that URL. | Handle `RelayReplaced` if the app needs to tell the user. Call `SetRelays` with the URL to re-enable it. |
| 0.2.5 | QUIC datagrams were sent one at a time. | The driver batches datagrams, forwards ECN and enables the fast UDP path on Apple platforms. | An event loop can use `register_poller` and `unregister_poller` to watch the transport socket. Call `flush_tx` after writes to send without a receive poll. |
