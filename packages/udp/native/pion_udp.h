#ifndef PION_NATIVE_UDP_H
#define PION_NATIVE_UDP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge for QUIC-grade non-blocking UDP sockets (Linux/Android, macOS/iOS,
// FreeBSD/OpenBSD/NetBSD, Windows): ECN, DSCP, destination address / interface reporting, source
// address selection, disabled IP fragmentation, Linux GSO/GRO + `recvmmsg`/`sendmmsg`, Apple
// `sendmsg_x`/`recvmsg_x`, and Windows `WSASendMsg`/`WSARecvMsg` with USO/URO.
//
// Handles encode a 16-bit slot index and a 47-bit monotonic generation (never a raw fd/SOCKET).
// Every operation validates the handle and bumps the slot's in-flight count with one
// compare-and-swap on a packed `generation | closing | inflight` word; `close` marks the slot
// closing, wakes pollers, waits on the table condition variable until every in-flight operation
// has drained, and only then closes the descriptor, so a racing operation never touches a
// reused descriptor. Slots retire instead of wrapping their generation.
//
// Addresses cross the boundary as scalars: `family` (4 or 6), `ip_hi`/`ip_lo` (the 16 address
// bytes as two big-endian 64-bit halves; IPv4 is `ip_hi = 0`, `ip_lo = a<<24|b<<16|c<<8|d`),
// `port`, and for IPv6 `flowinfo`/`scope_id`.

// Negative status codes. OS errors are `PION_UDP_E_OS_BASE - errno` (Windows: WSA error code).
#define PION_UDP_E_WOULD_BLOCK    (-1)
#define PION_UDP_E_BAD_HANDLE     (-2)
#define PION_UDP_E_INVALID_INPUT  (-3)
#define PION_UDP_E_NOMEM          (-4)
#define PION_UDP_E_TABLE_FULL     (-5)
#define PION_UDP_E_UNSUPPORTED    (-6)
#define PION_UDP_E_BAD_ADDRESS    (-7)
#define PION_UDP_E_OS_BASE        (-1000)

// Upper bound on datagrams per `recv` / `send_batch` call (`BATCH_SIZE`).
#define PION_UDP_BATCH_MAX 32

// `pion_udp_recv` writes one PION_UDP_META_SIZE-byte record per datagram:
//   0  i32 len         4  i32 stride      8  i32 addr_family   12 i32 addr_port
//   16 i64 addr_hi     24 i64 addr_lo     32 u32 flowinfo      36 u32 scope_id
//   40 i32 ecn (0..3)  44 i32 tclass (-1 when absent)
//   48 i32 dst_family (0 when absent)    52 i32 has_interface_index
//   56 i64 dst_hi      64 i64 dst_lo      72 u32 interface_index
//   76 i32 flags (bit 0: datagram truncated by the kernel)
#define PION_UDP_META_SIZE 80

// `pion_udp_send_batch` reads one PION_UDP_TX_DESC_SIZE-byte descriptor per datagram:
//   0  i32 family      4  i32 port        8  i64 ip_hi         16 i64 ip_lo
//   24 u32 scope_id    28 i32 ecn (-1 none, else 0..3)
//   32 i32 src_family (0 none)           36 i32 reserved (0)
//   40 i64 src_hi      48 i64 src_lo      56 i64 offset        64 i64 len
#define PION_UDP_TX_DESC_SIZE 72

// Address record written by `pion_udp_local_addr` (32 bytes):
//   0 i32 family  4 i32 port  8 i64 ip_hi  16 i64 ip_lo  24 u32 scope_id  28 u32 flowinfo
#define PION_UDP_ADDR_SIZE 32

// `v6only`: -1 keeps the OS default, 0 enables dual-stack, 1 restricts an IPv6 socket to IPv6.
int64_t pion_udp_bind(
    int32_t family,
    int64_t ip_hi,
    int64_t ip_lo,
    int32_t port,
    uint32_t scope_id,
    int32_t v6only);
// Binds a shared-port multicast UDP socket on `0.0.0.0:port` (`family == 4`) or `[::]:port`
// (`family == 6`, forcing `IPV6_V6ONLY = 1`). Sets `SO_REUSEADDR = 1`, and `SO_REUSEPORT = 1` on
// POSIX systems that define it (never on Windows). Unicast `pion_udp_bind` stays exclusive.
int64_t pion_udp_bind_multicast(int32_t family, int32_t port);
int32_t pion_udp_close(int64_t sock);

// Multicast membership and transmission options. Every call validates arguments before pinning
// the socket, enforces the bound socket family (`AF_INET` for `*_v4`, `AF_INET6` for `*_v6`),
// executes without holding the handle table lock, and leaves socket state untouched on error.
// IPv4 addresses require `0 <= lo <= 0xffffffff` and `group_lo` in `224.0.0.0/4`; `iface_lo == 0`
// selects `INADDR_ANY`. IPv6 groups require `ff00::/8` (`(group_hi >> 56) == 0xff`); `if_index`
// is in host byte order (0 selects the system default interface on platforms that accept it;
// Darwin/XNU rejects `if_index == 0` in `IPV6_MULTICAST_IF` with `EINVAL`). `ttl`/`hops` are in
// `0..=255`; `enable` is `0` or `1`.
int32_t pion_udp_join_multicast_v4(int64_t sock, int64_t group_lo, int64_t iface_lo);
int32_t pion_udp_leave_multicast_v4(int64_t sock, int64_t group_lo, int64_t iface_lo);
int32_t pion_udp_join_multicast_v6(int64_t sock, int64_t group_hi, int64_t group_lo, uint32_t if_index);
int32_t pion_udp_leave_multicast_v6(int64_t sock, int64_t group_hi, int64_t group_lo, uint32_t if_index);
int32_t pion_udp_set_multicast_if_v4(int64_t sock, int64_t iface_lo);
int32_t pion_udp_set_multicast_ttl_v4(int64_t sock, int32_t ttl);
int32_t pion_udp_set_multicast_loop_v4(int64_t sock, int32_t enable);
int32_t pion_udp_set_multicast_if_v6(int64_t sock, uint32_t if_index);
int32_t pion_udp_set_multicast_hops_v6(int64_t sock, int32_t hops);
int32_t pion_udp_set_multicast_loop_v6(int64_t sock, int32_t enable);

// Writes the bound address as a PION_UDP_ADDR_SIZE record.
int32_t pion_udp_local_addr(int64_t sock, uint8_t *out);
int32_t pion_udp_connect(int64_t sock, int32_t family, int64_t ip_hi, int64_t ip_lo, int32_t port, uint32_t scope_id);
// how: 0 = read, 1 = write, 2 = both.
int32_t pion_udp_shutdown(int64_t sock, int32_t how);

int32_t pion_udp_max_gso_segments(int64_t sock);
int32_t pion_udp_gro_segments(int64_t sock);
int32_t pion_udp_may_fragment(int64_t sock);
int32_t pion_udp_batch_size(int64_t sock);
int32_t pion_udp_sendmsg_einval(int64_t sock);
int32_t pion_udp_only_v6(int64_t sock);
int64_t pion_udp_send_buffer_size(int64_t sock);
int64_t pion_udp_recv_buffer_size(int64_t sock);
int32_t pion_udp_set_send_buffer_size(int64_t sock, int64_t bytes);
int32_t pion_udp_set_recv_buffer_size(int64_t sock, int64_t bytes);
// Windows receive segment coalescing (URO); PION_UDP_E_UNSUPPORTED elsewhere.
int32_t pion_udp_set_gro(int64_t sock, int32_t enable);

// Apple `sendmsg_x` / `recvmsg_x` fast datapath (off by default). Enabling resolves both symbols
// through `dlsym` and returns PION_UDP_E_UNSUPPORTED (leaving the slow path on) when either is
// missing or the platform is not Apple; enabling raises `max_gso_segments` to the batch size.
int32_t pion_udp_set_apple_fast_path(int64_t sock, int32_t enable);
int32_t pion_udp_apple_fast_path(int64_t sock);

// Process-wide DSCP (six low bits taken) for every datagram sent from now on; 0 marks none.
void pion_udp_set_dscp(int32_t dscp);
int32_t pion_udp_dscp(void);
// Strict form of `pion_udp_set_dscp`: 0 once `1 <= dscp <= 63` marks every datagram, else
// PION_UDP_E_INVALID_INPUT (any other value, checked first on every platform) or
// PION_UDP_E_UNSUPPORTED (Windows, iOS, NetBSD), leaving the current DSCP unchanged.
int32_t pion_udp_try_set_dscp(int32_t dscp);
// Stops marking datagrams (DSCP 0) on every platform; the ECN bits are unaffected.
void pion_udp_clear_dscp(void);

// Sends one transmit (`0 < segment_size <= 65535` asks for segmentation offload; on the Apple fast
// path at most PION_UDP_BATCH_MAX segments, else PION_UDP_E_INVALID_INPUT). On the Apple fast path
// a single non-blocking `sendmsg_x` call is made (only `EINTR` is retried); a partial send returns
// 0 so callers never treat it as `WouldBlock` and duplicate segments. Use `pion_udp_send_segments`
// when you need the exact sent segment count to resume sending the tail. `ecn` is -1 for none
// or the two ECN bits; `src_family` 0 means no explicit source; `dscp` is -1 for the process
// DSCP or 0..63 to override it for this call. Returns 0 or a negative status.
int32_t pion_udp_send(
    int64_t sock,
    int32_t family,
    int64_t ip_hi,
    int64_t ip_lo,
    int32_t port,
    uint32_t scope_id,
    int32_t ecn,
    int32_t src_family,
    int64_t src_hi,
    int64_t src_lo,
    int32_t segment_size,
    int32_t dscp,
    const uint8_t *data,
    int64_t len);

// Sends one transmit without blocking and reports the number of segments handed to the kernel
// (> 0) or a negative status. Multi-segment transmits (`0 < segment_size < len`) require
// `max_gso_segments > 1`, otherwise PION_UDP_E_INVALID_INPUT is returned. On the Apple fast path
// a single non-blocking `sendmsg_x` call is made (only `EINTR` is retried); if the return value is
// less than the segment count, advance `offset` by `sent * segment_size` and retry the remainder.
int32_t pion_udp_send_segments(
    int64_t sock,
    int32_t family,
    int64_t ip_hi,
    int64_t ip_lo,
    int32_t port,
    uint32_t scope_id,
    int32_t ecn,
    int32_t src_family,
    int64_t src_hi,
    int64_t src_lo,
    int32_t segment_size,
    int32_t dscp,
    const uint8_t *data,
    int64_t len);

// Sends `count` (<= PION_UDP_BATCH_MAX) datagrams described by `descs`, each payload at
// `data + offset`. Uses `sendmmsg` on Linux and `sendmsg_x` on Apple when the fast path is on.
// Returns the number of datagrams handed to the kernel (> 0) or a negative status when none was.
int32_t pion_udp_send_batch(
    int64_t sock,
    const uint8_t *descs,
    int32_t count,
    const uint8_t *data,
    int64_t data_len,
    int32_t dscp);

// Receives up to `max_msgs` datagrams; datagram i lands at `buf + i * slot_size` and its
// metadata at `meta + i * PION_UDP_META_SIZE`. Returns the count or a negative status.
int32_t pion_udp_recv(
    int64_t sock,
    uint8_t *buf,
    int64_t buf_len,
    int64_t slot_size,
    int32_t max_msgs,
    uint8_t *meta);

// Waits until readable (events bit 0) and/or writable (bit 1) or `timeout_ms` elapses
// (-1 waits until ready or the socket is closed). Any other event bit is PION_UDP_E_INVALID_INPUT.
// Returns the ready mask (a pending error / hang-up counts as ready), 0 on timeout, or a negative
// status (PION_UDP_E_BAD_HANDLE once a concurrent close starts, even if data also arrived).
int32_t pion_udp_poll(int64_t sock, int32_t events, int32_t timeout_ms);

// Pollers wait on up to PION_UDP_POLLER_MAX_SOCKETS sockets and a cross-thread wake at once, with
// no periodic wakeup. Handles are generation-checked like socket handles, from a table of
// PION_UDP_MAX_POLLERS. Every call may run on any thread, but only one thread may wait at a time.
#define PION_UDP_EVENT_READ         1
#define PION_UDP_EVENT_WRITE        2
#define PION_UDP_EVENT_CLOSED       4
#define PION_UDP_EVENT_WAKE         8
#define PION_UDP_MAX_POLLERS        256
#define PION_UDP_POLLER_MAX_SOCKETS 64

typedef struct pion_udp_event {
    int32_t token;  // the token given to `pion_udp_poller_add`; -1 for PION_UDP_EVENT_WAKE
    int32_t events; // PION_UDP_EVENT_* bits
} pion_udp_event_t;

// Returns a handle (> 0) or a negative status (PION_UDP_E_TABLE_FULL past PION_UDP_MAX_POLLERS).
int64_t pion_udp_poller_open(void);
// Registers `sock` with `token` (>= 0) for `events` (READ | WRITE bits; 0 only reports CLOSED).
// PION_UDP_E_BAD_HANDLE for a closed poller or socket, PION_UDP_E_INVALID_INPUT when `sock` is
// already registered here, PION_UDP_E_TABLE_FULL past PION_UDP_POLLER_MAX_SOCKETS.
int32_t pion_udp_poller_add(int64_t poller, int64_t sock, int32_t token, int32_t events);
// Replaces the events of a registered socket (PION_UDP_E_INVALID_INPUT when it is not registered).
// A closed socket stays registered until a wait reports PION_UDP_EVENT_CLOSED or it is removed.
// On any error of add, modify or remove the registration is as before, and the call can be retried
// (PION_UDP_E_WOULD_BLOCK: Windows kept refusing the wake signal for lack of buffers).
int32_t pion_udp_poller_modify(int64_t poller, int64_t sock, int32_t events);
// Unregisters `sock`; 0 as well when it was not registered (or a CLOSED event unregistered it).
int32_t pion_udp_poller_remove(int64_t poller, int64_t sock);
// Waits until an event or `timeout_ms` (-1: no limit) and returns the number of events written
// (0 on timeout) or a negative status: PION_UDP_E_BAD_HANDLE once the poller is closed,
// PION_UDP_E_INVALID_INPUT while another thread waits on it. Readiness is level-triggered; a
// closed socket is reported once as CLOSED and unregistered; wakes since the last WAKE event
// are merged into one. Events that do not fit in `max_events` are kept and come first in the next
// call; PION_UDP_POLLER_MAX_SOCKETS + 1 always fits everything. Should the OS keep refusing to wake a
// wait that a close or a wake must end, the poller stops blocking: the wait still reports that event,
// and from then on a wait with nothing due returns the OS error at once. Close such a poller.
int32_t pion_udp_poller_wait(int64_t poller, pion_udp_event_t *out_events, int32_t max_events, int32_t timeout_ms);
// `pion_udp_poller_wait` with its limit in microseconds (-1: none), never early. Linux and Android keep it by `ppoll`,
// Apple's systems by a timer in a kqueue, which is in time for a program in the background too; Windows rounds it up to
// whole milliseconds.
int32_t pion_udp_poller_wait_us(int64_t poller, pion_udp_event_t *out_events, int32_t max_events, int64_t timeout_us);
// Makes the current or the next `pion_udp_poller_wait` return a WAKE event.
int32_t pion_udp_poller_wake(int64_t poller);
// Closes the poller (its sockets stay open); a wait in progress returns PION_UDP_E_BAD_HANDLE.
// PION_UDP_E_BAD_HANDLE when it is already closed.
int32_t pion_udp_poller_close(int64_t poller);

// Safe C-level foreign socket interop (e.g. for `packages/tcp` streams on a `UdpPoller`).
// Foreign handles are pinned around the OS poll without exposing raw descriptors to callers.
// Locking contract:
//   - `pin` and `is_gone` are called under the poller lock (`p->lock`) and MUST be lock-free and
//     non-blocking (never acquiring a table lock or blocking mutex).
//   - `watch_close`, `unwatch_close`, and `unpin` are always called with NO poller lock held.
//   - Any closeable foreign object whose `close()` waits for `inflight` pins to drain MUST provide
//     `watch_close` and `unwatch_close` so `close()` wakes any waiting poller without deadlocking.
typedef void (*pion_udp_wake_fn_t)(int64_t arg);

typedef struct pion_udp_wake_ops {
    pion_udp_wake_fn_t wake;
} pion_udp_wake_ops_t;

typedef struct pion_udp_foreign_ops {
    size_t struct_size; // MUST equal `sizeof(pion_udp_foreign_ops_t)`
    // Atomically pins `handle`. On success writes the OS socket descriptor (`int` on POSIX,
    // `SOCKET` on Windows) to `*out_fd` and `*out_closing` (1 if closing), returning a non-NULL
    // opaque pin. On failure returns NULL and sets `*out_overloaded = 1` when saturated.
    void *(*pin)(int64_t handle, uintptr_t *out_fd, int *out_closing, int *out_overloaded);
    void (*unpin)(void *pin);
    int (*is_gone)(int64_t handle);
    // Optional: register/unregister a close-wake callback so closing `handle` wakes the poller.
    // `watch_close` returns 0 on success or if already registered, PION_UDP_E_BAD_HANDLE (-2) if
    // `handle` is invalid or closing, or PION_UDP_E_TABLE_FULL (-5) if no watcher slot is free.
    int32_t (*watch_close)(int64_t handle, pion_udp_wake_fn_t wake, int64_t arg);
    void (*unwatch_close)(int64_t handle, pion_udp_wake_fn_t wake, int64_t arg);
} pion_udp_foreign_ops_t;

int32_t pion_udp_poller_add_foreign(
    int64_t poller,
    int64_t handle,
    const void *ops,
    int32_t token,
    int32_t events);
int32_t pion_udp_poller_modify_foreign(
    int64_t poller,
    int64_t handle,
    const void *ops,
    int32_t events);
int32_t pion_udp_poller_remove_foreign(
    int64_t poller,
    int64_t handle,
    const void *ops);
// Returns a static read-only `pion_udp_wake_ops_t*` whose `wake(poller)` posts `EVENT_WAKE`.
const void *pion_udp_poller_wake_ops(void);

// Monotonic clock in nanoseconds (timers and benchmarks).
int64_t pion_udp_monotonic_ns(void);

// Human-readable message for a status code (malloc'd, free with pion_udp_free).
void *pion_udp_strerror(int32_t code, int64_t *out_len);
void pion_udp_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_UDP_H
