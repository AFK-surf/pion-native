# seep_runtime

Native runtime and HTTP transport for Seep.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.4.12 | Pinned `seep` 0.5.5 and `pion-packages` at `b6469c20` | Requires `seep` >= 0.5.8 and aligns `pion-packages` pins to `3369b8c5` | Update dependencies together |
| 0.4.11 | Pinned `udp` 0.1.12, `seep` 0.5.4, `quic` 0.3.34, and `tls13` 0.6.13 | Requires `udp` >= 0.1.13, `seep` >= 0.5.5, `quic` >= 0.3.35, `tls13` >= 0.6.14, and aligns `pion-packages` pins to `fb7a8d73` | Update dependencies together |
| 0.4.10 | A peer close on pinned TLS could leave a pooled HTTP connection eligible for reuse | Pinned TLS handles `PeerClosed`; pooled `HttpHop` connections are checked for liveness and expire after the idle TTL | Use the same API |
