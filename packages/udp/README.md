# `udp` — QUIC-grade UDP sockets for Pion

Non-blocking IPv4 / IPv6 / dual-stack UDP sockets with everything a QUIC datapath needs from the
kernel, behind a safe Pion API. The native layer (`native/pion_udp.{h,c}`, C11) follows the
`quinn-udp` / `noq-udp` datapath design and its upstream edge-case fixes:

| Capability | Linux / Android | macOS / iOS | FreeBSD / OpenBSD / NetBSD | Windows |
| --- | --- | --- | --- | --- |
| ECN send / receive | `IP_TOS` / `IPV6_TCLASS` cmsg, `IP_RECVTOS` / `IPV6_RECVTCLASS` | same (1-byte `IPV6_TCLASS` ABI quirk handled) | same (`IP_TOS` as `u8` on FreeBSD; NetBSD sends none) | `IP_ECN` / `IPV6_ECN` |
| DSCP (process-wide or per send) | DSCP << 2 \| ECN in the same cmsg; `EINVAL` latch for kernels rejecting `IP_TOS` (committed only after the retry succeeds) | same | same | — (no effect) |
| Strict DSCP (`try_set_dscp`) | yes | macOS yes; iOS `Unsupported` | yes; NetBSD `Unsupported` | `Unsupported` |
| Waiting on many sockets (`UdpPoller`) + cross-thread wake (`UdpWaker`) | `ppoll` + pipe | `kqueue` + pipe | `poll(2)` + pipe | `WSAPoll` + loopback TCP connection |
| Destination address / interface (`dst_ip`, `interface_index`) | `IP_PKTINFO`, `IPV6_PKTINFO` | `IP_RECVDSTADDR`, `IPV6_PKTINFO` | `IP_RECVDSTADDR`, `IPV6_PKTINFO` | `IP_PKTINFO`, `IPV6_PKTINFO` |
| Explicit source address (`src_ip`) | `IP_PKTINFO` / `IPV6_PKTINFO` | `IP_PKTINFO` (`sendmsg`), `IP_RECVDSTADDR` (`sendmsg_x`) / `IPV6_PKTINFO` | `IP_SENDSRCADDR` (FreeBSD: only when bound to `0.0.0.0`) | `IP_PKTINFO` / `IPV6_PKTINFO` |
| No IP fragmentation (`may_fragment`) | `IP_PMTUDISC_PROBE`, `IPV6_PMTUDISC_PROBE`, `IPV6_DONTFRAG` | `IP_DONTFRAG`, `IPV6_DONTFRAG` | `IP_DONTFRAG` (FreeBSD), `IPV6_DONTFRAG` | `IP_DONTFRAGMENT`, `IPV6_DONTFRAG` |
| Send segmentation (`segment_size`, `max_gso_segments`) | `UDP_SEGMENT` (kernel ≥ 4.18, 64 segments; drops to 1 on `EIO`/`EINVAL`); **never on Android** | `sendmsg_x` user-space segmentation (32) when the fast path is on | — | `UDP_SEND_MSG_SIZE` (512; drops to 1 on `WSAEINVAL`) |
| Receive coalescing (`gro_segments`, `stride`) | `UDP_GRO` (64) | — | — | URO via `set_gro` (64) |
| Batched receive (`batch_size`) | `recvmmsg` (32) | `recvmsg_x` (32) when the fast path is on, else `recvmsg` | `recvmsg` | `WSARecvMsg` |
| Batched send (`send_batch`) | `sendmmsg` | `sendmsg_x` when the fast path is on | loop of `sendmsg` | loop of `WSASendMsg` |

Upstream fixes carried over: `recvmsg` resets the header every attempt and checks errors before
`MSG_TRUNC`, so a truncated datagram followed by `EAGAIN` cannot spin; zero-byte nameless reads
after `shutdown(SHUT_RD)` (and `recvmsg_x` returning 0) map to `WouldBlock`; `recvmsg_x` control
buffers are zeroed and a zeroed `cmsghdr` ends the chain (macOS < 14); Windows disables
`SIO_UDP_CONNRESET` / `SIO_UDP_NETRESET` so an ICMP error from an earlier send never fails the
next receive; Linux GSO is probed once with `UDP_SEGMENT` and switched back off so it is only used
per datagram. Additions over upstream: sends use `MSG_NOSIGNAL` / `SO_NOSIGPIPE` (no `SIGPIPE`
after `shutdown`), `RecvMeta` exposes the full traffic-class byte and the truncation flag
(`recvmmsg` reports truncated datagrams instead of dropping them; xnu's `recvmsg_x` clips silently),
`recvmmsg` also maps the post-shutdown zero-byte read to `WouldBlock`, every control message is
checked against both its own length and the returned control buffer (`MSG_CTRUNC`-safe) and every
received address against the returned name length before it is decoded. GSO is only disabled by a
*segmented* send's `EIO` / `EINVAL` (after the `IP_TOS` retry), so a plain datagram's `EINVAL`
(port 0, route mismatch) never turns it off, and IPv6 destinations skip the pointless `IP_TOS`
retry. On the Apple fast path a transmit needing more than 32 segments is rejected
(`InvalidInput`) instead of silently losing its tail, `sendmsg_x` makes a single non-blocking call
(retrying only `EINTR`), returning 0 maps to `WouldBlock`, `send`/`try_send` return `Ok` on a
partial send so callers never treat it as `WouldBlock` and duplicate segments, and
`try_send_segments`/`send_segments_status`/`send_batch` return the exact count handed to the kernel
so callers can advance `offset` and resume the tail without blocking or losing progress.

## Safety model

`poll_readable` / `poll_writable` / `poll_status` validate the event mask, honour bounded
timeouts across 50 ms slices (and `EINTR`), report a pending error / hang-up as ready (the next
operation returns it) instead of spinning, and return `BadHandle` as soon as a concurrent `close`
starts — even when `poll(2)` itself woke up with data.

`UdpSocket` holds a `priv` 64-bit handle (16-bit slot + 47-bit generation), never a descriptor.
Each slot packs `generation | closing | inflight` into one atomic word: every operation validates
and pins the handle with a single compare-and-swap, so `send`, `recv` and `poll` run concurrently
on one socket from many threads. `close` marks the slot closing, wakes blocked pollers, waits until
in-flight operations drain, and only then closes the descriptor — a racing operation can never
touch a reused fd. Closed, stale (slot reused) and forged handles return `UdpError::BadHandle`;
slots retire instead of wrapping their generation.

`UdpPoller` and `UdpWaker` (0.1.4) hold the same kind of handle into a table of 256 pollers. A
poller wait has no 50 ms slices: it sleeps in one system call until a socket is ready, its
timeout ends, or its wake channel is signalled by `wake`, by a registration change, by the close of
a registered socket, or by its own close. A socket stays pinned only while a wait is using it, so
`UdpSocket::close` never waits for more than that wakeup. If the OS keeps refusing the wake signal,
a close or `wake` closes the channel instead, which ends the wait just as well; the poller then no
longer blocks and returns `OsError` once nothing is due. `UdpPoller` is not `Send`: its thread
adds, modifies, removes, waits and closes. `UdpWaker` and `UdpSocket` are `Send`.

## Usage

```pion
import "udp"

fn echo_once() -> Result[Int, udp::UdpError] {
  let a = udp::UdpSocket::bind(udp::SocketAddr::new(udp::IpAddr::localhost_v4(), 0))?
  let b = udp::UdpSocket::bind(udp::SocketAddr::new(udp::IpAddr::localhost_v4(), 0))?
  let msg = "hello".to_bytes()
  let t = udp::Transmit::{
    ..udp::Transmit::new(b.local_addr()?, msg),
    ecn: Some(udp::EcnCodepoint::Ect0),
  }
  a.try_send(t)?
  // Reuse receive buffers: slots × (MTU × gro_segments()) bytes, allocated once.
  let bufs = udp::RecvBuffers::new(udp::BATCH_SIZE, 1500 * b.gro_segments()?)
  let _ = b.poll_readable(1000)?
  let n = b.recv(bufs)?
  let meta = bufs.meta(0) // addr, len, stride, ecn, dst_ip, interface_index, tclass, truncated
  let _ = a.close()
  let _ = b.close()
  Ok(n + meta.len)
}
```

One thread can wait on many sockets, and other threads can interrupt it (0.1.4):

```pion
fn serve(a : udp::UdpSocket, b : udp::UdpSocket) -> Result[Unit, udp::UdpError] {
  let poller = udp::UdpPoller::new()?
  poller.add(a, 0, udp::EVENT_READ)?
  poller.add(b, 1, udp::EVENT_READ | udp::EVENT_WRITE)?
  let waker = poller.waker() // Send: hand it to other threads, which call `waker.wake()`
  let _ = waker
  let events : Array[udp::UdpEvent] = []
  let mut open = 2
  while open > 0 {
    let n = poller.wait_into(events, -1)?
    for i in 0..<n {
      let e = events[i]
      if e.events == udp::EVENT_WAKE {
        // Another thread has work for this one (token -1).
      } else if e.events == udp::EVENT_CLOSED {
        open = open - 1 // socket `e.token` was closed and is no longer registered
      } else {
        // Drain socket `e.token`, or lower its interest with `modify`.
      }
    }
  }
  poller.close()
  Ok(())
}
```

- `UdpSocket::bind(addr, v6only?)` — `v6only=false` with `IpAddr::unspecified_v6()` gives a
  dual-stack socket; IPv4 peers are then addressed as `ip.to_ipv6_mapped()`. On Apple platforms,
  dual-stack `[::]:0` reserves its ephemeral port with a temporary IPv4 socket held open across
  the bind to avoid colliding with bound IPv4 UDP ports, falling back to a direct bind if
  reservation fails or retries are exhausted.
- `try_send` reports every error; `send` returns only `WouldBlock` / `BadHandle` / argument
  errors and swallows the rest (UDP is unreliable anyway), as upstream does.
- `Transmit` borrows `contents[offset, offset + length)` — no payload copy;
  `segment_size` requests GSO (respect `max_gso_segments()`).
- `send_batch(TxBatch, data)` sends up to 32 datagrams in one syscall where available.
- `set_apple_fast_path(true)` opts into `sendmsg_x` / `recvmsg_x` (off by default, like upstream;
  `Unsupported` off Apple or when the OS lacks the calls).
- `set_dscp(d)` marks every datagram of the process; `try_send_with_dscp` overrides per call.
- `try_set_dscp(d)` (0.1.4) is the strict form: `InvalidInput` outside `1..=63` on every platform,
  then `Unsupported` where the mark cannot be sent (Windows, iOS, NetBSD); an error changes nothing.
  `clear_dscp()` stops marking. `set_dscp` keeps its behaviour. `Ok` means the mark is requested for
  every datagram whose send does not name its own (`try_send_with_dscp`); networks may still rewrite
  it, and a kernel that rejects `IP_TOS` drops it.
- `UdpPoller` (0.1.4) watches up to `POLLER_MAX_SOCKETS` (64) sockets. Readiness is level-triggered,
  so drain the socket or lower its interest with `modify`; interest 0 reports only the close.
  Closing a registered socket gives one `EVENT_CLOSED` and unregisters it. Wakes sent before a wait
  are kept and merged into one `EVENT_WAKE`; edits and closes never appear as `EVENT_WAKE`. One wait
  runs at a time per poller. `add` returns `BadHandle` for a closed socket, `InvalidInput` for one
  already registered, `TableFull` when full; `remove` succeeds even if not registered. After
  `close`, the poller and its wakers return `BadHandle`.
- `wait_us(timeout_us)` / `wait_into_us(events, timeout_us)` (0.1.6) are `wait` / `wait_into` with the
  limit in microseconds (`-1`: none, `0`: does not wait), never early. Linux and Android keep it with
  `ppoll`; Apple's systems with a timer in a `kqueue`, which is in time for a program in the
  background too (0.1.10); Windows rounds it up to whole milliseconds, so there a wait takes at
  least about 1 ms. How late a
  wait ends is up to the system: some virtual machines end every wait below 1 ms after about 1 ms.
- Shared-port multicast (0.1.7): `UdpSocket::bind_multicast_v4(port)` and
  `UdpSocket::bind_multicast_v6(port)` bind `0.0.0.0:port` or `[::]:port` (forcing
  `IPV6_V6ONLY = 1`) with `SO_REUSEADDR = 1` and, on POSIX systems defining it, `SO_REUSEPORT = 1`
  (never on Windows). Unicast `UdpSocket::bind` stays exclusive and never sets either option.
  Membership and send options (`join_multicast_v4`, `leave_multicast_v4`, `join_multicast_v6`,
  `leave_multicast_v6`, `set_multicast_if_v4`, `set_multicast_ttl_v4`, `set_multicast_loop_v4`,
  `set_multicast_if_v6`, `set_multicast_hops_v6`, `set_multicast_loop_v6`) validate address
  ranges (`224.0.0.0/4`, `ff00::/8`), numeric bounds (`0..=255` for TTL/hops, `if_index >= 0`), and
  the bound socket family (`AF_INET` vs `AF_INET6`) under the handle pin without touching socket
  state on error. Cross-platform `setsockopt` widths follow OS contracts: `IP_MULTICAST_TTL` and
  `IP_MULTICAST_LOOP` pass `unsigned char` on POSIX and `DWORD` on Windows; `IP_MULTICAST_IF`
  passes `struct in_addr` (network byte order); `IPV6_MULTICAST_IF` passes `unsigned int` on POSIX
  and `DWORD` on Windows, both in host byte order (note: Darwin/XNU rejects `if_index == 0` with
  `EINVAL`, so callers targeting Apple platforms should pass an explicit interface index or omit
  the call to keep the default route); `IPV6_MULTICAST_HOPS` and `IPV6_MULTICAST_LOOP` pass `int`
  on POSIX and `DWORD` on Windows.
- Allocation-free hot-path variants return raw status codes instead of `Result`:
  `recv_status`, `send_to_status`, `send_segments_status`, `poll_status` (`STATUS_WOULD_BLOCK`,
  `UdpError::from_status`).
- `try_send_segments` / `try_send_segments_with_dscp` / `send_segments_status` (0.1.2) send a
  `Transmit` without blocking and return the exact number of segments handed to the kernel (`> 0`).
  On the Apple fast path, if `sendmsg_x` returns fewer segments than requested, advance `offset` by
  `sent * segment_size` and retry the remainder; multi-segment transmits require
  `max_gso_segments() > 1` (otherwise `InvalidInput`). `send_batch` likewise returns the exact
  datagram count sent.
- `RecvBuffers::meta(i)` (0.1.1) does not allocate for a datagram whose metadata record is
  byte-identical to the one it decoded last (same peer, length, ECN, destination, interface and
  flags): it returns that same immutable `RecvMeta`. Otherwise it allocates the `RecvMeta`, and
  the `SocketAddr` / destination `IpAddr` only when their bytes changed. 0.1.0 built 4 heap
  objects per call. `len(i)` / `stride(i)` / `payload(i)` never allocate.

## Platform linking

| Target | `pion.toml` | Requirement |
| --- | --- | --- |
| Linux | `[link.linux]` `libs = ["pthread"]` | glibc or musl |
| Android | `[link.android]` | Android NDK (API ≥ 21) |
| macOS / iOS | `[link.macos]` / `[link.ios]` | system SDK (`sendmsg_x` / `recvmsg_x` resolved with `dlsym` at run time) |
| Windows | `[link.windows]` `libs = ["ws2_32"]` | Windows 10+ (`WSARecvMsg` via `SIO_GET_EXTENSION_FUNCTION_POINTER`) |

## Verification

- `native/pion_udp_test.c`: C11 port of the upstream suite (`basic`, `basic_src_ip`, `ecn_v6`,
  `ecn_v4`, `ecn_v6_dualstack`, `ecn_v4_mapped_v6`, `gso`, `socket_buffers`,
  `recv_survives_icmp_unreachable_from_prior_send`, the three `recv_single` truncation / shutdown
  tests, `apple_fast_datapath`, `apple_fast_recv_after_shutdown_rd_returns_would_block`,
  `effective_segment_size`) plus handle safety, invalid input, DSCP, `dst_ip`, `send_batch`,
  `may_fragment`, no-`SIGPIPE`, EINVAL-keeps-GSO, zero-length datagrams (also over `sendmsg_x`,
  plus the 32-segment limit), bounded poll deadlines and event validation, a 3-sender /
  3-receiver / 2-closer race and close-wakes-infinite-poll (exactly `BadHandle`), strict DSCP, and the poller: masks and interest 0,
  invalid input, table limits, wake before an unlimited wait, one OS poll for a 200 ms idle wait,
  fair turns with room for one event, wake signals that are refused once, for good or lost,
  socket and poller closes ending an unlimited wait, edits during a wait, one socket in several
  pollers, a wait / wake / modify / close stress, and shared-port multicast (bind validation,
  IPv4/IPv6 dual bind with unicast exclusivity intact, `IPV6_V6ONLY = 1`, cross-family and range
  rejection, loopback delivery where available, and concurrent close race). 51 tests on macOS, 44 on
  Linux (seven are Apple-only). Windows CI runs 19 tests (17 poller, one of them for Windows alone, + 2 multicast).
  Green under `-O2 -Wall -Wextra -Werror`, ASan + UBSan and TSan on macOS arm64 and Linux x86_64;
  compiles warning-free for iOS, Android (NDK r27), FreeBSD, NetBSD, OpenBSD and Windows (MinGW).
- `udp_test.pion` (36 tests): the same suite through the Pion API plus address parsing /
  formatting, the allocation-free `*_status` API, compile-time `UdpSocket: Send` and `UdpWaker: Send` checks
  (`pionc test` type-checks a `scope` / `spawn` helper) and the `meta` memo: every field of the
  record changed one at a time against a fresh decode (length, stride, source family / address /
  port / flow label / scope, ECN, traffic class, destination family / high and low 64 bits,
  interface flag and index, truncation; a changed record never returns the memoized value, and
  returning to an older record decodes it again), and real batches (empty, partial, two peers
  alternating over 4 rounds, a 65,507-byte datagram followed by a 5-byte one from the same peer;
  9,000 bytes on Darwin, which caps a datagram at `net.inet.udp.maxdgram`, 9,216 B by default),
  plus strict DSCP and the single-threaded `UdpPoller` / `UdpWaker` contract.
- `e2e/threads` (`pionc run packages/udp/e2e/threads`; tests have no `World`): 4 threads share one
  sending socket while a fifth receives 8,000 datagrams intact, then 3 threads blocked in an
  infinite poll all wake with `BadHandle` when a fourth closes the socket. Then 200 rounds in which
  a `UdpPoller` waits without a timeout and edits its registrations while 3 threads wake it and
  another sends to one of its sockets and closes the other; a lost event fails the round after 30 s.
- The upstream `KernelVersion` parser unit tests have no public surface here; the parser accepts
  `major.minor[.patch][-suffix]` and GSO is gated on `>= 4.18` the same way.

## Benchmark vs Rust `noq-udp`

See [`bench/`](bench): `PIONC=… sh packages/udp/bench/run_bench.sh` builds the Pion benchmark with
`pionc build --release` and the Rust twin against `noq-udp = "=1.3.0"` with `cargo build --release`
(LTO, `codegen-units = 1`), then runs each workload in alternating rounds. Both print only
work-derived stdout (datagram/byte counts and the SHA-256 of every received payload byte, in
order), which must be byte-identical across implementations and rounds; timings come from stderr.

### Results (2026-12-14)

Workloads, all on loopback in one thread, identical in both implementations:

- **Ping-pong RTT**: 10,000 round trips of a 64 B and of a 1200 B datagram (`send` → `recv` →
  echo `send` → `recv`, waiting with `poll(2)` only on `WouldBlock`); per-RTT median / p95, and
  µs/op = total wall time / 10,000.
- **Burst throughput**: 50,000 × 1200 B datagrams in bursts of 32, each burst drained by batched
  `recv` (32 slots of MTU × `gro_segments`) before the next. `single` = one `send` per datagram;
  `gso` = one 32-segment transmit (Linux `UDP_SEGMENT` + `UDP_GRO`; Apple `sendmsg_x` /
  `recvmsg_x`). `batch` = Pion-only `send_batch` (`sendmmsg`; `sendmsg_x` on Apple only with the
  fast path, so the macOS row is a `sendmsg` loop) — upstream has no batched-send API to compare.
- Every received payload byte is copied into one buffer and hashed (SHA-256) after the timed
  section; the stdout SHA-256 column is identical for both implementations in every round.
  Speed ratio = Rust time / Pion time (> 1.000x: Pion faster), on the median across rounds and on
  the best round. Rust's receive buffers are pre-faulted like Pion's eagerly zeroed `Bytes`, so
  neither side pays first-touch page faults inside the timed loop.

**Linux x86_64** — dedicated VM, Intel Xeon @ 2.20 GHz (12 vCPU), kernel 6.6.159, GCC 13.3,
`pionc` `7a16438725ff` (`--release`), rustc 1.100.1, `noq-udp` 1.3.0, 11 alternating rounds:

| family | workload | impl | median RTT / total | best round | p95 RTT | µs/op or packets/s | MB/s | speed vs rust (median / best round) | stdout SHA-256 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| v4 | pingpong 64B x10000 | pion | 5.10 µs | 5.07 µs | 5.27 µs | 5.30 µs/op | — | 0.967x / 0.960x | `ad43d269da9c292f` |
| v4 | pingpong 64B x10000 | rust | 4.93 µs | 4.86 µs | 5.07 µs | 5.10 µs/op | — | 1.000x / 1.000x | `ad43d269da9c292f` |
| v4 | pingpong 1200B x10000 | pion | 5.32 µs | 5.21 µs | 5.62 µs | 5.53 µs/op | — | 0.981x / 0.986x | `f843c7de0b1b12e4` |
| v4 | pingpong 1200B x10000 | rust | 5.21 µs | 5.14 µs | 5.55 µs | 5.43 µs/op | — | 1.000x / 1.000x | `f843c7de0b1b12e4` |
| v4 | burst 1200B x50000 single | pion | 131.5 ms | 129.7 ms | — | 380,152 pkt/s | 456.2 | 0.967x / 0.970x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 single | rust | 127.2 ms | 125.9 ms | — | 393,089 pkt/s | 471.7 | 1.000x / 1.000x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 gso | pion | 21.4 ms | 21.0 ms | — | 2,340,262 pkt/s | 2808.3 | 0.992x / 1.003x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 gso | rust | 21.2 ms | 21.0 ms | — | 2,359,215 pkt/s | 2831.1 | 1.000x / 1.000x | `9efd456bf9951e38` |
| v6 | pingpong 64B x10000 | pion | 5.02 µs | 4.96 µs | 5.12 µs | 5.16 µs/op | — | 0.954x / 0.961x | `953f7d9725eadba1` |
| v6 | pingpong 64B x10000 | rust | 4.79 µs | 4.77 µs | 4.89 µs | 4.91 µs/op | — | 1.000x / 1.000x | `953f7d9725eadba1` |
| v6 | pingpong 1200B x10000 | pion | 5.22 µs | 5.16 µs | 5.51 µs | 5.41 µs/op | — | 0.968x / 0.970x | `5417aa5c5f4a5804` |
| v6 | pingpong 1200B x10000 | rust | 5.06 µs | 5.01 µs | 5.38 µs | 5.26 µs/op | — | 1.000x / 1.000x | `5417aa5c5f4a5804` |
| v6 | burst 1200B x50000 single | pion | 131.1 ms | 128.5 ms | — | 381,272 pkt/s | 457.5 | 0.948x / 0.958x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 single | rust | 124.3 ms | 123.1 ms | — | 402,114 pkt/s | 482.5 | 1.000x / 1.000x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 gso | pion | 21.4 ms | 20.9 ms | — | 2,339,046 pkt/s | 2806.9 | 0.995x / 0.997x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 gso | rust | 21.3 ms | 20.8 ms | — | 2,349,967 pkt/s | 2820.0 | 1.000x / 1.000x | `aebe2479276fb4cc` |
| v4 | burst 1200B x50000 batch | pion | 119.0 ms | 117.9 ms | — | 420,335 pkt/s | 504.4 | — | `9efd456bf9951e38` |
| v6 | burst 1200B x50000 batch | pion | 116.5 ms | 115.1 ms | — | 429,211 pkt/s | 515.1 | — | `aebe2479276fb4cc` |

**macOS arm64** — Apple M5 Max, macOS 27.0.1, Apple clang, same toolchain revisions, 15
alternating rounds on a *shared* build host (measured on the first revision of this package; the
review fixes since then touch only validation and the poll / Apple partial-send slow paths) (load average 3.6 → 9 during the run): loopback RTTs
there are bimodal (≈13 µs vs ≈25 µs runs) with the scheduler, so read the best-round column;
re-run on an idle Mac for publication-grade numbers:

| family | workload | impl | median RTT / total | best round | p95 RTT | µs/op or packets/s | MB/s | speed vs rust (median / best round) | stdout SHA-256 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| v4 | pingpong 64B x10000 | pion | 13.21 µs | 12.92 µs | 23.17 µs | 14.58 µs/op | — | 0.984x / 0.997x | `ad43d269da9c292f` |
| v4 | pingpong 64B x10000 | rust | 13.00 µs | 12.88 µs | 22.92 µs | 14.40 µs/op | — | 1.000x / 1.000x | `ad43d269da9c292f` |
| v4 | pingpong 1200B x10000 | pion | 13.38 µs | 13.25 µs | 24.25 µs | 14.75 µs/op | — | 0.988x / 0.991x | `f843c7de0b1b12e4` |
| v4 | pingpong 1200B x10000 | rust | 13.21 µs | 13.12 µs | 23.58 µs | 14.65 µs/op | — | 1.000x / 1.000x | `f843c7de0b1b12e4` |
| v4 | burst 1200B x50000 single | pion | 281.2 ms | 192.1 ms | — | 177,781 pkt/s | 213.3 | 0.822x / 0.936x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 single | rust | 231.1 ms | 179.9 ms | — | 216,311 pkt/s | 259.6 | 1.000x / 1.000x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 gso | pion | 180.3 ms | 163.4 ms | — | 277,302 pkt/s | 332.8 | 1.013x / 1.002x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 gso | rust | 182.6 ms | 163.7 ms | — | 273,838 pkt/s | 328.6 | 1.000x / 1.000x | `9efd456bf9951e38` |
| v6 | pingpong 64B x10000 | pion | 15.29 µs | 13.96 µs | 26.25 µs | 17.68 µs/op | — | 0.965x / 0.997x | `953f7d9725eadba1` |
| v6 | pingpong 64B x10000 | rust | 14.75 µs | 13.92 µs | 25.08 µs | 16.68 µs/op | — | 1.000x / 1.000x | `953f7d9725eadba1` |
| v6 | pingpong 1200B x10000 | pion | 14.62 µs | 13.96 µs | 26.38 µs | 17.74 µs/op | — | 0.971x / 0.997x | `5417aa5c5f4a5804` |
| v6 | pingpong 1200B x10000 | rust | 14.21 µs | 13.92 µs | 24.88 µs | 16.21 µs/op | — | 1.000x / 1.000x | `5417aa5c5f4a5804` |
| v6 | burst 1200B x50000 single | pion | 209.0 ms | 189.0 ms | — | 239,226 pkt/s | 287.1 | 1.037x / 0.990x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 single | rust | 216.8 ms | 187.0 ms | — | 230,585 pkt/s | 276.7 | 1.000x / 1.000x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 gso | pion | 172.9 ms | 160.6 ms | — | 289,219 pkt/s | 347.1 | 1.040x / 1.002x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 gso | rust | 179.7 ms | 160.9 ms | — | 278,180 pkt/s | 333.8 | 1.000x / 1.000x | `aebe2479276fb4cc` |
| v4 | burst 1200B x50000 batch | pion | 188.7 ms | 175.2 ms | — | 264,914 pkt/s | 317.9 | — | `9efd456bf9951e38` |
| v6 | burst 1200B x50000 batch | pion | 355.5 ms | 297.1 ms | — | 140,639 pkt/s | 168.8 | — | `aebe2479276fb4cc` |

Reading: on the quiet Linux host Pion is at 0.948x–0.995x of Rust on the median (0.958x–1.003x
best round; run-to-run spread between fresh VMs is about ±1 %). The remaining 3–5 % on
single-datagram paths (≈40–60 ns per call) is the price of the
handle table: every call validates and pins the generation-checked handle with one
compare-and-swap and releases it with one atomic decrement, which `noq-udp` (borrowing a raw fd)
does not pay. Segmentation-offload bursts are at parity, and `send_batch` (`sendmmsg`) moves
1200 B datagrams 7 % faster than upstream's one-`sendmsg`-per-datagram path.

## Changed behaviour

| Version | Before | Now | What to change |
| --- | --- | --- | --- |
| 0.1.13 | On Windows `UdpPoller::new` failed now and then with `Os(10048)`, when the machine had given out some 16,000 TCP ports within two minutes | It opens its two sockets once more, which get other ports | Nothing |
| 0.1.12 | `UdpPoller` could only watch `UdpSocket` handles | `UdpPoller` supports C-level foreign socket attachment (`pion_udp_foreign_ops_t`) and `UdpWaker` wake callbacks via `pub unsafe fn` interop | Nothing for existing callers; native socket packages such as `tcp` can attach streams to a shared `UdpPoller` |
