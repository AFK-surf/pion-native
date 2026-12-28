# `tcp` — non-blocking TCP client streams for Pion

Dials, name lookups and streams that never block the calling thread, and a poller that waits on many
streams and a cross-thread wake at once. No `World` is needed, so a library can use it on its own
thread. Its C bridge is self-contained and its poller works like the one of [`udp`](../udp); the
Pion package depends on [`udp`](../udp) to provide optional `UdpPoller` and `UdpWaker` attachment.

| | Linux / Android | macOS / iOS | Windows |
| --- | --- | --- | --- |
| Waiting (`TcpPoller`) | `ppoll` + pipe | `kqueue` + pipe | `WSAPoll` (whole ms) + loopback TCP connection |
| No `SIGPIPE` | `MSG_NOSIGNAL` | `SO_NOSIGPIPE` | — |
| Resolver | `getaddrinfo` on a background thread | same | same |

## Usage

```pion
import "tcp"

fn is_running(r : Result[tcp::TcpStream, tcp::TcpError]) -> Bool {
  match r {
    Err(e) => e.is_would_block()
    Ok(_) => false
  }
}

fn fetch_line(host : String, port : Int) -> Result[Int, tcp::TcpError] {
  let poller = tcp::TcpPoller::new()?
  let events : Array[tcp::TcpEvent] = []
  // Resolves and connects in the background, and wakes `poller` when done.
  let dial = tcp::TcpDial::start(host, port, 10000, waker=poller.waker())?
  let mut taken = dial.try_take()
  while is_running(taken) {
    let _ = poller.wait_into(events, 1000)?
    taken = dial.try_take()
  }
  dial.close()
  let stream = taken?
  poller.add(stream, 1, tcp::EVENT_READ)?
  let hello = "PING\r\n".to_bytes()
  let _ = stream.try_write(hello, 0, hello.length())? // may write less, or Err(WouldBlock)
  let buf = Bytes::new(4096)
  let _ = poller.wait_into(events, 10000)?
  let n = stream.try_read_into(buf, 0, buf.length())? // 0 at the end of the stream
  stream.close()?
  poller.close()
  Ok(n)
}
```

## Dials and lookups

- `TcpDial` looks the name up and tries every address, IPv4 and IPv6 in turn, starting with the family
  the resolver puts first. An attempt starts 250 ms after the last one, or at once when one failed. The
  first to connect wins and the others are closed (RFC 8305). `TCP_NODELAY` is always set.
- `DnsLookup` gives the IPv4 and IPv6 addresses of a name.
- `close` cancels either at once, even while the system resolver hangs. Nothing can interrupt the
  resolver, so its thread stays until it returns, then frees what it held. At most `MAX_DIALS` (32) such
  threads exist; past that, `start` returns `Err(TooManyDials)`.
- A result that came before the limit can be taken at any time; one that comes later is dropped, and its
  connection closed. `try_take` returns `Err(TimedOut)` as soon as the limit has passed. If the resolver still hangs at that
  moment, no wake comes, so limit the wait as well.

## Streams

- `try_read_into` and `try_write` move what they can and return `Err(WouldBlock)` when that is nothing.
  `read_status` and `write_status` do the same without allocating a `Result`.
- After a network change, `is_local_addr_gone` tells whether the stream's own address still belongs to
  this machine. If it does not, the connection carries nothing more, though the system may take minutes
  to say so.

## Safety model

`TcpStream`, `TcpDial`, `DnsLookup`, `TcpPoller` and `TcpWaker` hold a `priv` 64-bit handle (kind-checked
16-bit slot number + 47-bit generation), never a descriptor. Pollers and the others have separate numbers. Each call pins its handle with one compare-and-swap;
`close` refuses new calls, waits for those in progress and only then closes the descriptor. Closed, stale
and forged handles return `Err(BadHandle)`. All but `TcpPoller` are `Send`.

A thread that waits on a `TcpPoller` and one that waits on a `UdpPoller` can wake each other. `wake` never
waits for the thread it wakes, and closing a poller waits only for calls inside that same poller, which the
close ends. So the two cannot hold each other up, not even while one of them closes. Windows can refuse the
wake signal for lack of buffers; `wake` then tries again at most 100 times, a millisecond or a timer tick
apart, and after that ends the wait by closing the channel.

A silent stream costs nothing: a wait on it is a single system call until something happens.

## Changed behaviour

What a program written for an older version may notice, and what to do about it.

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.1.6 | On Windows a `TcpDial` and `TcpPoller::new` failed now and then with `Os(10048)`, when the machine had given out some 16,000 TCP ports within two minutes | They try once more with a new socket, which gets another port | Nothing |
| 0.1.5 | `TcpStream` and `TcpDial` could only integrate with `TcpPoller` / `TcpWaker` | Added `TcpStream::{register,modify,unregister}_udp_poller` and `TcpDial::start_with_udp_waker`, backed by a dependency on `udp` | Nothing for existing callers; event loops that already own a `udp::UdpPoller` can watch TCP streams on it directly |
| 0.1.4 | When the system held its thread up, a dial began to connect to the next address although the first had answered, and of two answers at once it took the later one | The attempts under way are asked before another one begins, the 250 ms count from when the last one began, and of several answers the one of the first address tried wins | No changes needed |

## Tests

```sh
sh scripts/c-suite.sh tcp                 # C11 suite: -O2 -Werror, ASan+UBSan, TSan
pionc test --json packages/tcp
pionc run packages/tcp/e2e/threads        # threads, and tcp <-> udp cross wakes
```
