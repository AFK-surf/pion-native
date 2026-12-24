# Seep over native QUIC

`Transport` owns the UDP socket and an iroh endpoint on a single event loop. Each
QUIC connection carries one bidirectional Seep stream. The stream carries the
engine's TLS bytes verbatim, including the mutually authenticated Seep 3.1
handshake. The QUIC endpoint identity and the Seep device fingerprint are
separate. Pairing supplies both to the host.

1. Create a `seep::SeepEngine` and an `iroh_endpoint::EndpointConfig`. Pass the
   engine, config, a CSPRNG-backed `quic::EntropySource`, a UDP bind address, and
   the current monotonic microsecond timestamp to `Transport::bind`. Bind a
   wildcard address to receive on changing interfaces.
2. Give pairing the local `addr()`. On the dialing side, pass the paired
   endpoint address and Seep device fingerprint to `connect`. `remember`
   updates a paired endpoint's candidates. `peer_addrs` returns the current
   direct candidates, including paths observed after authentication.
3. Call nonblocking `poll(now_us)` from the host event loop. Perform the
   returned persistence and chunk effects and feed their results back through
   `submit`. Poll also reclaims QUIC sessions that fail to authenticate within
   10 seconds or spend 2 seconds closing. Call `close(now_us)` to release
   sockets and the network monitor.

Set `discovery=true` to advertise and discover endpoints over IPv4 mDNS.
Port mapping is opt-in with `mapping=true`. The adapter performs the UDP
exchanges. For UPnP HTTP, drain `poll_mapping_request`, send the raw request to
its stated destination, and pass the raw response to `mapping_response`. The
adapter ignores a response from an earlier network generation.

Configure an iroh home relay and STUN servers on `EndpointConfig` for wide-area
use. The host opens and verifies the relay WebSocket connection and calls
`attach_relay` with the negotiated version and relay URL. It moves complete
binary messages with `relay_receive` and `relay_send`, then calls
`detach_relay` on disconnection. The adapter handles relay authentication and
QUIC datagram framing. Connection setup and reconnection of the WebSocket
belong to the host. mDNS TXT records cannot change the trusted relay selection.

`upload` and `download` are aggregate QUIC stream bytes per second. Zero is
unlimited. Initial Seep handshake bytes, historical-roster control-only
streams, and QUIC transport traffic bypass the buckets. In a data stream,
encrypted application records share one ordered queue. Very low rates can
still run into Seep's own idle deadline. Receive credit is returned only for
bytes passed to the engine, in pieces no larger than 64 KiB.
