# `netwatch` — network interfaces, default route and change monitoring for Pion

A port of the Rust [`netwatch`](https://crates.io/crates/netwatch) crate (`interfaces` +
`netmon`, v0.19.3) behind a safe Pion API. The native layer (`native/pion_netwatch.{h,c}`, C11)
talks to the kernel directly, with no framework or WMI dependency:

| Capability | Linux / Android | macOS / iOS / FreeBSD / OpenBSD / NetBSD | Windows |
| --- | --- | --- | --- |
| Interfaces (name, index, flags, MAC) | `NETLINK_ROUTE` `RTM_GETLINK` dump | `getifaddrs` (`AF_LINK` entries) | `GetAdaptersAddresses` |
| Addresses + prefix + IPv6 scope id | `RTM_GETADDR` dump (`IFA_LOCAL` / `IFA_ADDRESS`) | `getifaddrs` | `IP_ADAPTER_UNICAST_ADDRESS` |
| IPv6 address flags | `IFA_FLAGS` (`IFA_F_DEPRECATED` / `TEMPORARY` / `TENTATIVE` / `DADFAILED` / `PERMANENT`) | `SIOCGIFAFLAG_IN6` (`IN6_IFF_*`) | `NL_DAD_STATE`, `NL_SUFFIX_ORIGIN` |
| Default route (interface, index, gateway) | `RTM_GETROUTE` dumps + `RTM_GETLINK` | `sysctl(CTL_NET, PF_ROUTE, …, NET_RT_DUMP[2])` | `GetIpForwardTable2` |
| Change monitor | `NETLINK_ROUTE` multicast groups (link, IPv4/IPv6 address, route, rule) + `eventfd` | `PF_ROUTE` socket + self-pipe | `NotifyRouteChange2` + `NotifyUnicastIpAddressChange` + events |

`[link.windows]` links `iphlpapi` and `ws2_32`; no other platform needs a library or framework.

## API

```pion
import "netwatch"

fn show() -> Result[Unit, netwatch::NetwatchError] {
  let st = match netwatch::snapshot() {
    Ok(s) => s
    Err(e) => return Err(e)
  }
  for i in 0..<st.interfaces.length() {
    let f = st.interfaces[i]
    // f.name, f.index, f.flags (IFF_*), f.mac, f.addrs: Array[IpNet]
    //   IpNet { addr, prefix_len, scope_id, flags: Ipv6AddrFlags { deprecated, temporary, ... } }
    let _ = f
  }
  // st.have_v4, st.have_v6, st.local_addresses, st.default_route (interface, index, gateway)
  let mon = match netwatch::Monitor::open() {
    Ok(m) => m
    Err(e) => return Err(e)
  }
  let mut m = mon
  match m.next_change(5000) {        // debounced; Some(new state) only on a real change
    Ok(Some(changed)) => { let _ = changed.is_major_change(st) }
    Ok(None) => ()                   // timeout
    Err(e) => return Err(e)
  }
  m.close()
}
```

- Values: `IpAddr` (classification: `is_loopback`, `is_link_local`, `is_unicast_link_local`,
  `is_private`, `is_unique_local`, `is_shared` (CGNAT), `is_global`, `is_multicast`),
  `IpNet`, `Ipv6AddrFlags`, `Interface`, `LocalAddresses`, `DefaultRoute`, `HomeRouter`,
  `NetworkState`, `StateDiff`, `NetwatchError`.
- `snapshot()` / `default_route()` / `default_route_interface()`.
- `NetworkState::equals` (upstream `State: PartialEq`), `is_major_change`, `diff`, `home_router`.
- `NetMonitor::{open, poll_change, poll_status, wake, close}`: the raw change subscription.
  `NetMonitor` is `Send` (a `priv` handle): share copies across threads; `close` immediately wakes
  every blocked `poll_change` with `Err(BadHandle)`.
- `Monitor::{open, state, next_change, network_change, close}`: upstream `netmon::Monitor` and its
  actor — initial snapshot, 250 ms debounce of notification bursts, fresh snapshot, and a result
  only when the state differs.

## Safety model

`NetMonitor` holds a `priv` 64-bit handle (16-bit slot + 47-bit generation), never a descriptor.
Each slot packs `generation | closing | inflight` into one atomic word; every operation validates
and pins the handle with one compare-and-swap. `close` sets `closing`, signals the monitor's wake
descriptor (an `eventfd`, a self-pipe or a manual-reset Win32 event that stays signalled, so every
blocked poller wakes — a poller that consumed the signal re-arms it), waits until in-flight
operations drain, and only then closes the sockets / cancels the notifications
(`CancelMibChangeNotify2` waits for running callbacks before the events are freed). Draining and
the classifier state (the Linux address cache) are serialized by a per-monitor lock that is never
held while taking the table lock. Closed, stale and forged handles return `BadHandle`; slots retire
instead of wrapping their generation. Kernel messages are parsed only within their own and the
buffer's lengths (`MSG_TRUNC` checked on netlink dumps; malformed routing messages are rejected).

## Behaviour notes vs upstream

Kept 1:1: interface and address ordering (by index; IPv4 then IPv6, each by address), `have_v4` /
`have_v6`, `LocalAddresses` fallbacks, `State` equality, `is_major_change` /
`prefixes_major_equal`, the Linux filter (NEWADDR address cache, DELADDR, link-local / multicast
routes in tables 254/255 ignored, rules count, links do not), the BSD filter (`RTM_MISS` and
link-local destinations ignored, multicast address messages count, interface info does not,
version-mismatched messages skipped), the BSD routing-table parser (`parse_addrs`, kernel-form
fillers, KAME embedded scope ids) and the Darwin `RTF_IFSCOPE` default-route rule. The benchmark
below checks the full observed state against the Rust crate byte for byte.

Deliberate differences:

- `is_interesting_interface` trims trailing unit digits (`awdl0` → `awdl`); upstream calls
  `trim_end_matches("0123456789")`, which only strips that literal string, so its filter never
  matched. The BSD `RTM_NEWADDR` filter reads `RTAX_IFP` by position; upstream indexes the
  compacted address list, so it never found the interface either. Both now hide AWDL / `llw` /
  IPsec churn on Darwin/BSD as intended.
- Linux reads the default route from netlink only (main-table IPv4 default first — what
  `/proc/net/route` lists — then the first IPv4/IPv6 default with a gateway), which also works where
  `/proc` is restricted (Android), and additionally reports the index and gateway.
- The Linux address cache is bounded (256 entries; on overflow it restarts empty), and a netlink
  overrun (`ENOBUFS`) reports a change instead of silently reconnecting.
- `Monitor` does not poll the wall clock for suspend detection (`last_unsuspend`); callers that
  care can call `network_change()` on resume.
- Windows picks the lowest-metric default route from `GetIpForwardTable2`; interface names are the
  adapter GUID names (`AdapterName`). The Windows path is compile- and link-checked with MinGW
  (x86_64 and aarch64) but not yet run in CI.

## Tests

- `native/pion_netwatch_test.c` — snapshot / default route decoding, the upstream parser tests
  (`parse_addrs` vectors, `parse_android_ip_route`, version-mismatched routing messages), the
  netlink filter and its cache, the Darwin route-message filter, forged / stale / closed handles,
  wakeups, 60 rounds of concurrent close racing 4 blocked pollers (with and without a concurrent
  waker), parallel snapshots. Plain, ASan+UBSan and TSan on Linux x86_64 and macOS ARM64.
- `netwatch_test.pion` — 22 tests: the upstream `State` / prefix / usability / local-address
  tests, IP classification, snapshot and default-route consistency, parsers, monitor handles,
  `NetMonitor: Send`.
- `e2e/threads` (`pionc run packages/netwatch/e2e/threads`) — parallel snapshots from 4 threads, a
  cross-thread wake, and 50 rounds of a closer racing 4 pollers blocked forever.

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror packages/netwatch/native/pion_netwatch.c packages/netwatch/native/pion_netwatch_test.c -lpthread -o /tmp/pion_netwatch_test && /tmp/pion_netwatch_test
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined packages/netwatch/native/pion_netwatch.c packages/netwatch/native/pion_netwatch_test.c -lpthread -o /tmp/pion_netwatch_asan && /tmp/pion_netwatch_asan
cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread packages/netwatch/native/pion_netwatch.c packages/netwatch/native/pion_netwatch_test.c -lpthread -o /tmp/pion_netwatch_tsan && /tmp/pion_netwatch_tsan
pionc test --json packages/netwatch
pionc run packages/netwatch/e2e/threads
```

## Benchmark vs Rust `netwatch`

`bench/run_bench.sh` builds `bench/pion` (`pionc build --release`) and `bench/rust` (Rust
`netwatch = "=0.19.3"`, `cargo build --release`, fat LTO, one tokio current-thread runtime) and
runs `bench/bench_compare.py`: 5 alternating rounds per workload, every run's stdout (interface
and address counts, default route interface, SHA-256 of a canonical dump of every interface's
up bit, addresses, prefixes, scope ids and IPv6 flags, plus `have_v4` / `have_v6`) must be
byte-identical across implementations. `monitor_open_poll_close` is the same work on both sides:
upstream `Monitor::new()` (initial `State` + route monitor) + read the state + drop, vs
`Monitor::open()` (initial snapshot + `NetMonitor`) + a 0 ms poll + close. The `NetMonitor only`
row is the bare change subscription without the snapshot.

**Linux x86_64** (AMD Ryzen 7 PRO 8845HS, Debian kernel 6.12, glibc 2.41; 3 interfaces, 4 addresses):

| Workload | Pion median µs/op | Pion p95 µs/op | Rust median µs/op | Rust p95 µs/op | Pion vs Rust |
| --- | ---: | ---: | ---: | ---: | ---: |
| snapshot x2000 | 47.9 | 77.1 | 1409.3 | 4336.6 | **29.41x** |
| default_route x5000 | 26.3 | 36.4 | 53.8 | 108.5 | **2.05x** |
| monitor_open_poll_close x500 | 75.1 | 157.5 | 1362.1 | 2530.1 | **18.13x** |
| NetMonitor only x500 (Pion) | 9.8 | 15.5 | — | — | — |

stdout (both): `interfaces=3 addrs=4 default=lan0 sha256=d8eeda7d3e17e3050ca8b0adb9d2fc4a1b813a81c792cb4c06ab03e9104025a7`, `default_route=lan0`, `monitor_cycles=500`.

**macOS ARM64** (Apple M5 Max, macOS 27.0.1, shared host under load ~20; 29 interfaces, 19 addresses):

| Workload | Pion median µs/op | Pion p95 µs/op | Rust median µs/op | Rust p95 µs/op | Pion vs Rust |
| --- | ---: | ---: | ---: | ---: | ---: |
| snapshot x2000 | 64.0 | 70.3 | 3609.9 | 3970.8 | **56.37x** |
| default_route x5000 | 49.0 | 55.2 | 1818.8 | 2363.0 | **37.15x** |
| monitor_open_poll_close x500 | 77.8 | 89.6 | 3559.8 | 3785.5 | **45.79x** |
| NetMonitor only x500 (Pion) | 5.4 | 16.0 | — | — | — |

stdout (both): `interfaces=29 addrs=19 default=en0 sha256=d58debad13c56a802870fe0c6ce637c38576ebf3981a0ce636b11c7250b46524`, `default_route=en0`, `monitor_cycles=500`.

Where the time goes: upstream builds each snapshot through `netdev` (on Linux also `/sys` reads per
interface; on Darwin a System Configuration lookup per interface) and, for the default route,
re-enumerates every interface just to map an index to a name (Darwin); this port issues the
minimum syscalls (three netlink dumps on Linux; one `getifaddrs` + one `SIOCGIFAFLAG_IN6` per IPv6
address + one routing-table `sysctl` on Darwin) and resolves the default route name from the
snapshot it already has. Linux `default_route` is the closest race: upstream reads
`/proc/net/route` (open + read + parse), this port does one netlink route dump plus one
`RTM_GETLINK`.
