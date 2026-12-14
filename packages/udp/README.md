# `udp` — QUIC-grade UDP sockets for Pion

Non-blocking IPv4 / IPv6 / dual-stack UDP sockets with everything a QUIC datapath needs from the
kernel, behind a safe Pion API. The native layer (`native/pion_udp.{h,c}`, C11) follows the
`quinn-udp` / `noq-udp` datapath design and its upstream edge-case fixes:

| Capability | Linux / Android | macOS / iOS | FreeBSD / OpenBSD / NetBSD | Windows |
| --- | --- | --- | --- | --- |
| ECN send / receive | `IP_TOS` / `IPV6_TCLASS` cmsg, `IP_RECVTOS` / `IPV6_RECVTCLASS` | same (1-byte `IPV6_TCLASS` ABI quirk handled) | same (`IP_TOS` as `u8` on FreeBSD; NetBSD sends none) | `IP_ECN` / `IPV6_ECN` |
| DSCP (process-wide or per send) | DSCP << 2 \| ECN in the same cmsg; `EINVAL` latch for kernels rejecting `IP_TOS` (committed only after the retry succeeds) | same | same | — (no effect) |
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
`recvmmsg` also maps the post-shutdown zero-byte read to `WouldBlock`, and every control message is
length-checked before it is decoded.

## Safety model

`UdpSocket` holds a `priv` 64-bit handle (16-bit slot + 47-bit generation), never a descriptor.
Each slot packs `generation | closing | inflight` into one atomic word: every operation validates
and pins the handle with a single compare-and-swap, so `send`, `recv` and `poll` run concurrently
on one socket from many threads. `close` marks the slot closing, wakes blocked pollers, waits until
in-flight operations drain, and only then closes the descriptor — a racing operation can never
touch a reused fd. Closed, stale (slot reused) and forged handles return `UdpError::BadHandle`;
slots retire instead of wrapping their generation.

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

- `UdpSocket::bind(addr, v6only?)` — `v6only=false` with `IpAddr::unspecified_v6()` gives a
  dual-stack socket; IPv4 peers are then addressed as `ip.to_ipv6_mapped()`.
- `try_send` reports every error; `send` returns only `WouldBlock` / `BadHandle` / argument
  errors and swallows the rest (UDP is unreliable anyway), as upstream does.
- `Transmit` borrows `contents[offset, offset + length)` — no payload copy;
  `segment_size` requests GSO (respect `max_gso_segments()`).
- `send_batch(TxBatch, data)` sends up to 32 datagrams in one syscall where available.
- `set_apple_fast_path(true)` opts into `sendmsg_x` / `recvmsg_x` (off by default, like upstream;
  `Unsupported` off Apple or when the OS lacks the calls).
- `set_dscp(d)` marks every datagram of the process; `try_send_with_dscp` overrides per call.
- Allocation-free hot-path variants return raw status codes instead of `Result`:
  `recv_status`, `send_to_status`, `poll_status` (`STATUS_WOULD_BLOCK`, `UdpError::from_status`).

## Platform linking

| Target | `pion.toml` | Requirement |
| --- | --- | --- |
| Linux / Android | `[link.linux]` `libs = ["pthread"]` | glibc or musl; Android NDK (API ≥ 21) |
| macOS / iOS | `[link.macos]` / `[link.ios]` | system SDK (`sendmsg_x` / `recvmsg_x` resolved with `dlsym` at run time) |
| Windows | `[link.windows]` `libs = ["ws2_32"]` | Windows 10+ (`WSARecvMsg` via `SIO_GET_EXTENSION_FUNCTION_POINTER`) |

## Verification

- `native/pion_udp_test.c`: C11 port of the upstream suite (`basic`, `basic_src_ip`, `ecn_v6`,
  `ecn_v4`, `ecn_v6_dualstack`, `ecn_v4_mapped_v6`, `gso`, `socket_buffers`,
  `recv_survives_icmp_unreachable_from_prior_send`, the three `recv_single` truncation / shutdown
  tests, `apple_fast_datapath`, `apple_fast_recv_after_shutdown_rd_returns_would_block`,
  `effective_segment_size`) plus handle safety, invalid input, DSCP, `dst_ip`, `send_batch`,
  `may_fragment`, no-`SIGPIPE`, a 6-thread send/recv/close race and close-wakes-infinite-poll.
  Green under `-O2 -Wall -Wextra -Werror`, ASan + UBSan and TSan on macOS arm64 and Linux x86_64;
  compiles warning-free for iOS, Android (NDK r27), FreeBSD, NetBSD, OpenBSD and Windows (MinGW).
- `udp_test.pion`: the same suite through the Pion API plus address parsing / formatting.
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
| v4 | pingpong 64B x10000 | pion | 5.09 µs | 5.02 µs | 5.21 µs | 5.25 µs/op | — | 0.966x / 0.972x | `ad43d269da9c292f` |
| v4 | pingpong 64B x10000 | rust | 4.92 µs | 4.88 µs | 5.08 µs | 5.10 µs/op | — | 1.000x / 1.000x | `ad43d269da9c292f` |
| v4 | pingpong 1200B x10000 | pion | 5.29 µs | 5.25 µs | 5.60 µs | 5.53 µs/op | — | 0.981x / 0.975x | `f843c7de0b1b12e4` |
| v4 | pingpong 1200B x10000 | rust | 5.19 µs | 5.12 µs | 5.51 µs | 5.40 µs/op | — | 1.000x / 1.000x | `f843c7de0b1b12e4` |
| v4 | burst 1200B x50000 single | pion | 131.6 ms | 129.6 ms | — | 380,036 pkt/s | 456.0 | 0.973x / 0.969x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 single | rust | 128.0 ms | 125.6 ms | — | 390,652 pkt/s | 468.8 | 1.000x / 1.000x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 gso | pion | 21.7 ms | 21.1 ms | — | 2,303,604 pkt/s | 2764.3 | 0.990x / 1.001x | `9efd456bf9951e38` |
| v4 | burst 1200B x50000 gso | rust | 21.5 ms | 21.2 ms | — | 2,326,928 pkt/s | 2792.3 | 1.000x / 1.000x | `9efd456bf9951e38` |
| v6 | pingpong 64B x10000 | pion | 5.03 µs | 4.96 µs | 5.12 µs | 5.17 µs/op | — | 0.961x / 0.969x | `953f7d9725eadba1` |
| v6 | pingpong 64B x10000 | rust | 4.84 µs | 4.81 µs | 5.00 µs | 5.03 µs/op | — | 1.000x / 1.000x | `953f7d9725eadba1` |
| v6 | pingpong 1200B x10000 | pion | 5.24 µs | 5.15 µs | 5.53 µs | 5.43 µs/op | — | 0.960x / 0.968x | `5417aa5c5f4a5804` |
| v6 | pingpong 1200B x10000 | rust | 5.03 µs | 4.99 µs | 5.36 µs | 5.25 µs/op | — | 1.000x / 1.000x | `5417aa5c5f4a5804` |
| v6 | burst 1200B x50000 single | pion | 129.9 ms | 127.8 ms | — | 385,053 pkt/s | 462.1 | 0.964x / 0.970x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 single | rust | 125.2 ms | 124.0 ms | — | 399,464 pkt/s | 479.4 | 1.000x / 1.000x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 gso | pion | 21.3 ms | 20.8 ms | — | 2,347,170 pkt/s | 2816.6 | 0.993x / 1.004x | `aebe2479276fb4cc` |
| v6 | burst 1200B x50000 gso | rust | 21.2 ms | 20.9 ms | — | 2,363,097 pkt/s | 2835.7 | 1.000x / 1.000x | `aebe2479276fb4cc` |
| v4 | burst 1200B x50000 batch | pion | 119.4 ms | 117.4 ms | — | 418,653 pkt/s | 502.4 | — | `9efd456bf9951e38` |
| v6 | burst 1200B x50000 batch | pion | 116.4 ms | 115.0 ms | — | 429,424 pkt/s | 515.3 | — | `aebe2479276fb4cc` |

**macOS arm64** — Apple M5 Max, macOS 27.0.1, Apple clang, same toolchain revisions, 15
alternating rounds on a *shared* build host (load average 3.6 → 9 during the run): loopback RTTs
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

Reading: on the quiet Linux host Pion is at 0.960x–0.993x of Rust on the median (0.968x–1.004x
best round). The remaining ~3 % on single-datagram paths (≈40–50 ns per call) is the price of the
handle table: every call validates and pins the generation-checked handle with one
compare-and-swap and releases it with one atomic decrement, which `noq-udp` (borrowing a raw fd)
does not pay. Segmentation-offload bursts are at parity, and `send_batch` (`sendmmsg`) moves
1200 B datagrams 7 % faster than upstream's one-`sendmsg`-per-datagram path.
