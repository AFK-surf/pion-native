#ifndef PION_NATIVE_TCP_H
#define PION_NATIVE_TCP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Cross-platform C11 bridge for non-blocking TCP client streams (Linux/Android, macOS/iOS, BSD,
// Windows): cancellable background dials (RFC 8305 staggered attempts) and name lookups, and a
// poller with a cross-thread wake.
//
// Symbols are `pion_tcpio_*`: the Pion runtime itself owns `pion_tcp_*` (`pion_tcp_read`,
// `pion_tcp_close`, ...), and the compiler refuses to bind that prefix.
//
// Handles encode a 16-bit slot number and a 47-bit monotonic generation (never a raw fd/SOCKET or
// pointer) and are checked for their kind: a dial handle is never a stream handle, and the numbers of
// pollers are never those of streams, dials or lookups. Every operation
// validates the handle and bumps the slot's in-flight count with one compare-and-swap on a packed
// `generation | closing | inflight` word; a close marks the slot closing, waits until every
// in-flight operation has drained, and only then closes the descriptor. Slots retire instead of
// wrapping their generation.
//
// Dials and lookups run on detached C threads, at most PION_TCP_MAX_THREADS at a time. A thread
// shares one reference-counted job with the handle that started it and never touches a slot or a
// host-language value, so closing the handle never waits for the thread.
//
// Addresses cross the boundary as scalars: `family` (4 or 6), `ip_hi`/`ip_lo` (the 16 address
// bytes as two big-endian 64-bit halves; IPv4 is `ip_hi = 0`, `ip_lo = a<<24|b<<16|c<<8|d`).

// Negative status codes. OS errors are `PION_TCP_E_OS_BASE - errno` (Windows: WSA error code).
#define PION_TCP_E_WOULD_BLOCK    (-1)
#define PION_TCP_E_BAD_HANDLE     (-2)
#define PION_TCP_E_INVALID_INPUT  (-3)
#define PION_TCP_E_NOMEM          (-4)
#define PION_TCP_E_TABLE_FULL     (-5)
#define PION_TCP_E_TOO_MANY       (-6)  // PION_TCP_MAX_THREADS dials and lookups run already
#define PION_TCP_E_NAME_NOT_FOUND (-7)
#define PION_TCP_E_RESOLVE_FAILED (-8)  // the resolver failed otherwise, perhaps for a time only
#define PION_TCP_E_TIMED_OUT      (-9)  // the dial's or lookup's own time limit
#define PION_TCP_E_OS_BASE        (-1000)

#define PION_TCP_MAX_THREADS 32
// Addresses kept of one name; a dial tries them all, a lookup returns them all.
#define PION_TCP_MAX_ADDRS   64
#define PION_TCP_MAX_HOST    253
#define PION_TCP_STAGGER_MS  250

// Address record (32 bytes):
//   0 i32 family  4 i32 port  8 i64 ip_hi  16 i64 ip_lo  24 u32 scope_id  28 u32 0
#define PION_TCP_ADDR_SIZE 32

// ---- Streams ----

// Read at least one byte into `buf + off`, or write from it, without blocking. Returns the bytes
// moved (a read: 0 at the end of the stream), or a negative status. `0 < len`, `0 <= off` and
// `off + len <= buf_len`, else PION_TCP_E_INVALID_INPUT. A write never raises SIGPIPE.
int64_t pion_tcpio_read(int64_t stream, uint8_t *buf, int64_t buf_len, int64_t off, int64_t len);
int64_t pion_tcpio_write(int64_t stream, const uint8_t *buf, int64_t buf_len, int64_t off, int64_t len);
// Writes both ends (local, then peer) as two PION_TCP_ADDR_SIZE records, as they were when the
// connection was made: they stay readable after it broke.
int32_t pion_tcpio_addrs(int64_t stream, uint8_t *out);
// 1 when no interface of this machine has the stream's local address any more (the network changed:
// the connection can carry nothing more, though the OS may not report it for minutes), else 0, or
// a negative status when that cannot be told.
int32_t pion_tcpio_local_addr_gone(int64_t stream);
// Closes a stream. Calls in progress on other threads finish first, and pollers report it as closed.
// PION_TCP_E_BAD_HANDLE when it is already closed.
int32_t pion_tcpio_close(int64_t stream);

// ---- Dials and lookups ----

// Starts connecting to `host:port` in the background and returns a handle or a negative status.
// `host` is a name or an address literal of 1..PION_TCP_MAX_HOST visible ASCII bytes, `port` is
// 1..65535 and `timeout_ms` > 0 limits the whole dial, resolver included. The addresses are tried
// in the resolver's order with the families interleaved, each PION_TCP_STAGGER_MS after the last,
// or at once when an attempt failed; the first to connect wins and the others are closed.
// `waker` is 0 or a poller handle: that poller gets a WAKE event once the result is there.
int64_t pion_tcpio_dial(const uint8_t *host, int64_t host_len, int32_t port, int32_t timeout_ms, int64_t waker);
// Starts looking up the IPv4 and IPv6 addresses of `host`; arguments as above.
int64_t pion_tcpio_lookup(const uint8_t *host, int64_t host_len, int32_t timeout_ms, int64_t waker);
// Takes the result of a dial: a stream handle once, PION_TCP_E_WOULD_BLOCK while it runs, or why it
// failed, which is final and never PION_TCP_E_WOULD_BLOCK. A result that came before the limit can be
// taken at any time; one that comes later is dropped. PION_TCP_E_TIMED_OUT comes as soon as the limit has passed, even while the system resolver
// still blocks the thread (the wake then comes only when the resolver returns, or not at all, so a
// caller that waits should limit its wait too). PION_TCP_E_INVALID_INPUT once the stream was taken.
int64_t pion_tcpio_dial_take(int64_t dial);
// Writes the addresses found to `out` (room for PION_TCP_MAX_ADDRS records) and returns their number
// (> 0), or a status as above. Can be repeated.
int32_t pion_tcpio_lookup_take(int64_t lookup, uint8_t *out);
// Cancels a dial or lookup that still runs, drops a stream not taken yet, and frees the handle. Never
// waits for the thread. PION_TCP_E_BAD_HANDLE when it is already closed.
int32_t pion_tcpio_dial_close(int64_t dial);
int32_t pion_tcpio_lookup_close(int64_t lookup);

// ---- Pollers ----

// Pollers wait on up to PION_TCP_POLLER_MAX_STREAMS streams and a cross-thread wake at once, with
// no periodic wakeup. Handles are generation-checked like stream handles, from a table of
// PION_TCP_MAX_POLLERS. Every call may run on any thread, but only one thread may wait at a time.
#define PION_TCP_EVENT_READ         1
#define PION_TCP_EVENT_WRITE        2
#define PION_TCP_EVENT_CLOSED       4
#define PION_TCP_EVENT_WAKE         8
#define PION_TCP_MAX_POLLERS        256
#define PION_TCP_POLLER_MAX_STREAMS 64

typedef struct pion_tcpio_event {
    int32_t token;  // the token given to `pion_tcpio_poller_add`; -1 for PION_TCP_EVENT_WAKE
    int32_t events; // PION_TCP_EVENT_* bits
} pion_tcpio_event_t;

// Returns a handle (> 0) or a negative status (PION_TCP_E_TABLE_FULL past PION_TCP_MAX_POLLERS).
int64_t pion_tcpio_poller_open(void);
// Registers `stream` with `token` (>= 0) for `events` (READ | WRITE bits; 0 only reports CLOSED).
// PION_TCP_E_BAD_HANDLE for a closed poller or stream, PION_TCP_E_INVALID_INPUT when `stream` is
// already registered here, PION_TCP_E_TABLE_FULL past PION_TCP_POLLER_MAX_STREAMS.
int32_t pion_tcpio_poller_add(int64_t poller, int64_t stream, int32_t token, int32_t events);
// Replaces the events of a registered stream (PION_TCP_E_INVALID_INPUT when it is not registered).
// A closed stream stays registered until a wait reports PION_TCP_EVENT_CLOSED or it is removed.
// On any error of add, modify or remove the registration is as before, and the call can be retried
// (PION_TCP_E_WOULD_BLOCK: Windows kept refusing the wake signal for lack of buffers).
int32_t pion_tcpio_poller_modify(int64_t poller, int64_t stream, int32_t events);
// Unregisters `stream`; 0 as well when it was not registered (or a CLOSED event unregistered it).
int32_t pion_tcpio_poller_remove(int64_t poller, int64_t stream);
// Waits until an event or `timeout_ms` (-1: no limit) and returns the number of events written
// (0 on timeout) or a negative status: PION_TCP_E_BAD_HANDLE once the poller is closed,
// PION_TCP_E_INVALID_INPUT while another thread waits on it. Readiness is level-triggered, and a
// broken connection or one the peer ended is ready for whatever was asked. A closed stream is
// reported once as CLOSED and unregistered; wakes since the last WAKE event are merged into one.
// Events that do not fit in `max_events` are kept and come first in the next call;
// PION_TCP_POLLER_MAX_STREAMS + 1 always fits everything. Should the OS keep refusing to wake a
// wait that a close or a wake must end, the poller stops blocking: the wait still reports that event,
// and from then on a wait with nothing due returns the OS error at once. Close such a poller.
int32_t pion_tcpio_poller_wait(int64_t poller, pion_tcpio_event_t *out_events, int32_t max_events, int32_t timeout_ms);
// `pion_tcpio_poller_wait` with its limit in microseconds (-1: none), never early. Linux and Android keep it by `ppoll`,
// Apple's systems by a timer in a kqueue, which is in time for a program in the background too; Windows rounds it up to
// whole milliseconds.
int32_t pion_tcpio_poller_wait_us(int64_t poller, pion_tcpio_event_t *out_events, int32_t max_events, int64_t timeout_us);
// Makes the current or the next `pion_tcpio_poller_wait` return a WAKE event. Never waits for the
// waiting thread: a wake channel that is full counts as woken.
int32_t pion_tcpio_poller_wake(int64_t poller);
// Closes the poller (its streams stay open); a wait in progress returns PION_TCP_E_BAD_HANDLE.
// PION_TCP_E_BAD_HANDLE when it is already closed.
int32_t pion_tcpio_poller_close(int64_t poller);

// Safe C-level foreign poller interop (matches `pion_udp_foreign_ops_t` / `pion_udp_wake_ops_t`).
const void *pion_tcpio_foreign_ops(void);
int64_t pion_tcpio_dial_ext(
    const uint8_t *host,
    int64_t host_len,
    int32_t port,
    int32_t timeout_ms,
    const void *wake_ops,
    int64_t wake_arg);

// Monotonic clock in nanoseconds, or a negative status when the system cannot tell it.
int64_t pion_tcpio_monotonic_ns(void);

// Human-readable message for a status code (malloc'd, free with pion_tcpio_free).
void *pion_tcpio_strerror(int32_t code, int64_t *out_len);
void pion_tcpio_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif // PION_NATIVE_TCP_H
