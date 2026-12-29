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
| 0.2.13 | Pinned `quic` 0.3.37 and `pion-packages` at `27f21134` | Requires `quic` >= 0.3.38 and aligns `pion-packages` pins to `ef3dbee3` (including `crypto` 0.8.13) | Update dependencies together. |
| 0.2.12 | Pinned `quic` 0.3.35 and `seep_quic` 0.1.7 | Requires `quic` >= 0.3.37 and `seep_quic` >= 0.1.9 and aligns `pion-packages` pins to `88a03c4f` | Update dependencies together. |
| 0.2.12 | The packet relay client accepted a 101 status without checking the WebSocket response headers. | The client verifies the upgrade headers and the response to its WebSocket key. | Use a relay that returns a valid WebSocket handshake. |
| 0.2.11 | Each stream fragment produced a separate receive event. | Adjacent data on one stream can arrive in a single event of up to 256 KiB, with byte order and stream closure preserved. | Nothing. |
| 0.2.10 | Pinned `udp` 0.1.12, `tcp` 0.1.5, `quic` 0.3.34, `tls13` 0.6.13, and `crypto` 0.8.10 | Requires `udp` >= 0.1.13, `tcp` >= 0.1.6, `quic` >= 0.3.35, `tls13` >= 0.6.14, and aligns `pion-packages` pins to `fb7a8d73` (including `crypto` 0.8.11) | Update dependencies together |
| 0.2.9 | `NetDriver::register_poller` watched only the UDP socket and polled relay TCP on 5 ms / 50 ms timers | Relay TCP streams and dials attach to the host `UdpPoller` using the same token; idle relay connections avoid 200 Hz timer polling | Event loops sharing `UdpPoller` may now receive `udp::EVENT_WRITE` on the transport token and `udp::EVENT_WAKE` (`token = -1`) from relay dials, and should call `poll` whenever `wait` returns |
| 0.2.9 | LAN probes used the default multicast route and shared the listener port for replies | `NetDriver` sends probes on joined IPv4 interfaces and sends unicast replies from the same exclusive ephemeral port, so same-host instances sharing UDP 41777 each receive their own replies and confirmations | Use the same API |
| 0.2.8 | A slow or unread packet relay could grow the client outbound write buffer without bound. | Datagram forwarding backpressures at a 256 KiB outbound high-water mark, total outbound relay bytes are hard-capped at 1 MiB (closing and backing off when exceeded), and outer TLS traffic keys and entropy are wiped on close. | Nothing; brief congestion backpressures datagrams while stalled or malicious relays disconnect cleanly and retry with backoff. |
| 0.2.6 | A replaced packet relay connection reconnected automatically. | Close 4009 emits `RelayDisconnected` for a ready relay, then `RelayReplaced`, and stops retrying that URL. | Handle `RelayReplaced` if the app needs to tell the user. Call `SetRelays` with the URL to re-enable it. |
| 0.2.5 | QUIC datagrams were sent one at a time. | The driver batches datagrams, forwards ECN and enables the fast UDP path on Apple platforms. | An event loop can use `register_poller` and `unregister_poller` to watch the transport socket. Call `flush_tx` after writes to send without a receive poll. |
