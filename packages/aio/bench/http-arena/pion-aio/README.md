# pion-aio

HTTP/1.1 on [aio](https://github.com/AFK-surf/pion-native/tree/main/packages/aio), the IO library of
[Pion](https://github.com/AFK-surf/pion), with its `Fibers` implementation.

## Serving model

One listener. Each connection is a task with a stack of its own and reads like blocking code; while it waits, the other
tasks of its thread run. `cores=0` gives as many threads as the container has CPUs, each with an io_uring of its own. A new
connection goes to the thread that has begun the fewest. While it waits it may be given to another thread, when that one
has less to do.

## HTTP

- Heads and chunk sizes: the [`http1`](https://github.com/AFK-surf/pion-packages/tree/main/packages/http1) package. It
  refuses what RFC 9112 calls malformed or ambiguous (no `Host`, two lengths, a bare line feed).
- Written here: query, body, answer, keep-alive, pipelining. A request that is not whole yet is parsed again once more
  of it came. A request may have 64 KiB in all.
- The buffers of a connection are reused for its next request. Nothing else is kept from one request to the next.

| Endpoint | Answer |
|---|---|
| `GET`, `POST` `/baseline11?a=&b=` | the sum of `a`, `b` and the number in the body |
| `GET /delay/{ms}` | `ms`, after `io.sleep(ms)` |

## Server settings

- `tasks=32768` allows one task per connection, up from the default of 1024. The library allows up to 1,048,574.
- `cores=0` uses all available CPUs. The pinned `aio` 0.13.0 defaults to one. On Linux, 0.14.0 uses all of them by default.
- No idle timeout.

The pinned `aio` 0.13.0 needs io_uring. If Docker blocks it, the server reports `system error 1` at startup.
To test newer versions, [`compare.sh`](../README.md#after-a-change-to-aio) builds each copy in Docker and runs it on the host.
Since 0.13.1, `Fibers` can also use epoll when io_uring is unavailable.

With the pinned version, a task uses two mappings on Linux before 6.13. A limit of 65,530 mappings (`vm.max_map_count`) leaves room for
about 32,000 connections.
