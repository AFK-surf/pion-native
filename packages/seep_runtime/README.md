# seep_runtime

Native runtime and HTTP transport for Seep.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.4.10 | A peer close on pinned TLS could leave a pooled HTTP connection eligible for reuse | Pinned TLS handles `PeerClosed`; pooled `HttpHop` connections are checked for liveness and expire after the idle TTL | Use the same API |
