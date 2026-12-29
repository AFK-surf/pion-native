# seep_runtime

Native runtime and HTTP transport for Seep.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.4.16 | `HttpHopPolicy::strict_public()` rejected HTTPS hostnames when a local TUN proxy resolver returned homogeneous Fake-IP addresses (`198.18.0.0/15` or `fc00::/18`). | `HttpHop` permits homogeneous Fake-IP resolution for TLS-verified HTTPS hostnames under `strict_public()` while keeping literal URL blocking, mixed-address rejection, and `is_private_or_special_host` unchanged. | Nothing. |
| 0.4.15 | Pinned `seep` 0.6.2, `quic` 0.3.37, and `pion-packages` at `27f21134` | Requires `seep` >= 0.6.3, `quic` >= 0.3.38, and aligns `pion-packages` pins to `ef3dbee3` (including `crypto` 0.8.13) | Update dependencies together. |
| 0.4.14 | Streaming HTTP exposed only non-success status and headers. | `HttpHop::send_stream_with_error_body` also returns up to 16 KiB of the error body. | Opt in when the status alone is insufficient. |
| 0.4.13 | Pinned `seep` 0.5.8 and `seep_quic` 0.1.7 | Requires `seep` >= 0.6.0 and `seep_quic` >= 0.1.9 and aligns `pion-packages` pins to `88a03c4f` | Update dependencies together. |
| 0.4.13 | An idle share receive reused its polling timeout for reading the rest of the packet and writing the reply. | Once application bytes arrive during an idle receive, the connection deadline extends to at least 5 seconds for the packet and its reply. | Nothing. |
| 0.4.13 | `HttpHop` could reject some DNS names as special IP addresses and applied different HTTP/1.1 response header limits. | `HttpHop` uses `netaddr` to classify IP literals and applies one 64 KiB response header limit to buffered and streamed responses. | Use the same API. |
| 0.4.12 | Pinned `seep` 0.5.5 and `pion-packages` at `b6469c20` | Requires `seep` >= 0.5.8 and aligns `pion-packages` pins to `3369b8c5` | Update dependencies together |
| 0.4.11 | Pinned `udp` 0.1.12, `seep` 0.5.4, `quic` 0.3.34, and `tls13` 0.6.13 | Requires `udp` >= 0.1.13, `seep` >= 0.5.5, `quic` >= 0.3.35, `tls13` >= 0.6.14, and aligns `pion-packages` pins to `fb7a8d73` | Update dependencies together |
| 0.4.10 | A peer close on pinned TLS could leave a pooled HTTP connection eligible for reuse | Pinned TLS handles `PeerClosed`; pooled `HttpHop` connections are checked for liveness and expire after the idle TTL | Use the same API |
