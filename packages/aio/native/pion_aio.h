/* Bridge of the Pion package `aio`: one IO interface over io_uring, epoll or kqueue with a thread pool, IOCP,
 * threads, a single thread, and a scripted fake. Buffers cross as (pointer, length) pairs;
 * handles are generation-checked, so a stale or invented one is refused, never followed. */
#ifndef PION_AIO_H
#define PION_AIO_H
#include <stdint.h>

/* Results: >= 0 is success, -4095..-1 is -errno, and these: */
#define PION_AIO_E_CANCELED (-5001)
#define PION_AIO_E_TIMED_OUT (-5002)
#define PION_AIO_E_CLOSED (-5003)
#define PION_AIO_E_NO_CONCURRENCY (-5004)
#define PION_AIO_E_STUCK (-5005)
#define PION_AIO_E_STALE (-5006)
#define PION_AIO_E_FULL (-5007)
#define PION_AIO_E_INVALID (-5008)
#define PION_AIO_E_UNSUPPORTED (-5009) /* nothing here works on this system */

enum { PION_AIO_AUTO, PION_AIO_URING, PION_AIO_EPOLL, PION_AIO_THREADS, PION_AIO_SINGLE, PION_AIO_FAKE, PION_AIO_IOCP,
       PION_AIO_KQUEUE, PION_AIO_FIBERS };
enum {
  PION_AIO_ACCEPT = 1, PION_AIO_CONNECT, PION_AIO_RECV, PION_AIO_SEND,
  PION_AIO_READ, PION_AIO_WRITE, PION_AIO_SYNC, PION_AIO_TIMER, PION_AIO_RECV_ALL
};

enum {
  PION_AIO_DELETE_FILE = 1, PION_AIO_DELETE_DIR, PION_AIO_RENAME, PION_AIO_MAKE_DIR, PION_AIO_MAKE_DIRS, PION_AIO_STAT, PION_AIO_LIST
};

/* One completion, as `pion_aio_batch_wait` writes it. `made` is the new connection of accept / connect, `obj` the object
 * of `target` for `pion_aio_give`, or 0. */
typedef struct {
  int32_t kind, res;
  int64_t target, made, buf, op, tag, at, obj;
} pion_aio_done;

int64_t pion_aio_open(int32_t backend, int32_t tasks, int32_t cores);
int32_t pion_aio_why_not(int32_t backend, void *out, int32_t cap); /* how long the reason is; 0: it can be opened */
int32_t pion_aio_backend(int64_t io);
int32_t pion_aio_reason(int64_t io, void *out, int32_t cap);
int32_t pion_aio_shutdown(int64_t io);

/* Anything but 0: there is no such group, and what follows is for the one around it. So then nothing is started, canceled or left. */
int32_t pion_aio_group_enter(int64_t io);
void pion_aio_group_exit(void);
int32_t pion_aio_group_cancel(int64_t io);
/* `run(closure)`, where `cell` holds the closure, on another thread when others have to go on on this one. */
void pion_aio_blocking(void *run, const void *cell);
/* One more task in the innermost group of this thread. It keeps its own reference to the borrowed closure through
 * `run(closure)` and `pion_aio_task_end`. Its handle, or an error: then nothing ran and no reference was kept.
 * `waits`: the caller does nothing before it waits for the task. `place`: NULL, or two places, kept by the closure.
 * The first one gets the `Future` (see `future`), and in the second one the closure leaves another, which that one then holds. */
int64_t pion_aio_task_start(int64_t io, void *run, void *closure, void *place, int32_t waits);
/* As above, without a Future. Returns 0 or an error. */
int32_t pion_aio_start(int64_t io, void *run, void *closure);
/* 1: the task that calls stays at its thread, until it called with -1 as often. */
void pion_aio_stay(int32_t more);
void pion_aio_task_begin(int64_t task);
void pion_aio_task_end(void);
void pion_aio_task_wait(int64_t task); /* until it is over */
void pion_aio_task_cancel(int64_t task);
int32_t pion_aio_check(int64_t io);
/* `io.put` and `io.take`. 0: the value is in the channel, or in `out`; negative: an error. Else nothing was done, and the
 * channel's own call may wait for so many ms until the next look. INT64_MAX: not at all, it is closed or a cancel came. */
int64_t pion_aio_chan_send(int64_t io, void *ch, int64_t v);
int64_t pion_aio_chan_recv(int64_t io, void *ch, int64_t *out);
int32_t pion_aio_sleep(int64_t io, int64_t ms);

/* `share`: others may listen on the same port as well, if they say so too, and the system gives each client to one of them. Linux alone does that. */
int64_t pion_aio_listen(int64_t io, const void *host, int32_t host_len, int32_t port, int32_t share);
int32_t pion_aio_port(int64_t io, int64_t listener);
int64_t pion_aio_accept(int64_t io, int64_t listener, int64_t timeout_ms);
int64_t pion_aio_connect(int64_t io, const void *host, int32_t host_len, int32_t port, int64_t timeout_ms);
int32_t pion_aio_recv(int64_t io, int64_t conn, void *into, int32_t len, int64_t timeout_ms);
int32_t pion_aio_send(int64_t io, int64_t conn, const void *data, int32_t len, int64_t timeout_ms);
int32_t pion_aio_try_send(int64_t io, int64_t conn, const void *data, int32_t len);
/* `write`: 0 no, 1 yes, 3 and nothing of what is there stays. */
int64_t pion_aio_open_file(int64_t io, const void *path, int32_t path_len, int32_t direct, int32_t write);
int64_t pion_aio_size(int64_t io, int64_t file);
int32_t pion_aio_read_at(int64_t io, int64_t file, int64_t at, void *into, int32_t len);
int32_t pion_aio_write_at(int64_t io, int64_t file, int64_t at, const void *data, int32_t len);
int32_t pion_aio_sync(int64_t io, int64_t file);
/* `out` of STAT: kind (0 file, 1 directory, 2 link, 3 other), size, and in nanoseconds since 1970 when it was modified, changed
 * and accessed, inode, links; 7 numbers of 8 bytes. `b` is the new name of RENAME. */
int32_t pion_aio_path(int64_t io, int32_t op, const void *a, int32_t a_len, const void *b, int32_t b_len, int32_t follow, void *out);
int32_t pion_aio_stat(int64_t io, int64_t file, void *out);
/* For each name the kind, its length in 4 bytes and the name. `out` gets the length of all or an error. */
void *pion_aio_list_dir(int64_t io, const void *path, int32_t len, void *out);
void pion_aio_free(void *p);
/* What every task of the program waits for, as text; its length goes to `len`. See `pion_aio_tasks.h`. */
void *pion_aio_tasks(void *len);
/* From now on each of these signals writes that to stderr. */
int32_t pion_aio_print_tasks_on(int32_t signal);
/* An address is 4 numbers of 8 bytes, see `pion_aio_udp.h`. */
int32_t pion_aio_lookup(int64_t io, const void *host, int32_t host_len, int32_t port, int32_t names, void *out, int32_t max);
int32_t pion_aio_addr_text(const void *addr, void *out, int32_t cap);
int32_t pion_aio_addr(int64_t io, int64_t handle, int32_t peer, void *out);
int32_t pion_aio_shutdown_send(int64_t io, int64_t conn);
int64_t pion_aio_udp_open(int64_t io, const void *host, int32_t host_len, int32_t port);
int32_t pion_aio_send_to(int64_t io, int64_t socket, const void *data, int32_t len, const void *to, int64_t timeout_ms);
int32_t pion_aio_receive_from(int64_t io, int64_t socket, void *into, int32_t len, void *out, int64_t timeout_ms);
void pion_aio_close(int64_t io, int64_t handle);
void pion_aio_close_file(int64_t io, int64_t file);
/* Writes Pion's object for a new handle to `out`, a free place of an `Array[Option[..]]`; it closes the handle when the last
 * reference to it goes. Once for each handle. `give`: the same for an object that came with a completion. */
void pion_aio_own(int64_t handle, void *out);
void pion_aio_give(int64_t obj, void *out);

int64_t pion_aio_batch_open(int64_t io, int32_t ops, int32_t buf_size);
int64_t pion_aio_batch_buf(int64_t batch);
void pion_aio_batch_free(int64_t batch, int64_t buf);
int32_t pion_aio_batch_copy_in(int64_t batch, int64_t buf, int32_t to, const void *data, int32_t len);
int32_t pion_aio_batch_copy_out(int64_t batch, int64_t buf, int32_t from, void *into, int32_t len);
/* RECV_ALL: a standing receive. It takes no buffer; every piece of data is a completion of kind RECV_ALL with a buffer of
 * its own, and the operation ends with one of kind RECV that has none: 0, the peer has finished, or an error.
 * `len` -1: up to the end of the buffer. `at` is the file position, or the milliseconds of a timer. */
int64_t pion_aio_batch_submit(int64_t batch, int32_t kind, int64_t target, int64_t buf, int32_t from, int32_t len,
                              int64_t at, int64_t tag);
/* Right after a submit: the batch takes the object of the target out of `place` (as in `pion_aio_own`), so that it stays open
 * until the event was handed out, though the program lets go of it. */
void pion_aio_batch_keep(int64_t batch, int64_t op, void *place);
int64_t pion_aio_batch_connect(int64_t batch, const void *host, int32_t host_len, int32_t port, int64_t tag);
void pion_aio_batch_cancel(int64_t batch, int64_t op);
int32_t pion_aio_batch_wait(int64_t batch, void *done, int32_t max, int64_t timeout_ms);
void pion_aio_batch_waker(int64_t batch);
int32_t pion_aio_batch_wake(int64_t batch);
void pion_aio_batch_close(int64_t batch);

int64_t pion_aio_fake_open(const void *order, int32_t count, int32_t tasks);
int64_t pion_aio_fake_conn(int64_t io, int32_t send_limit);
int32_t pion_aio_fake_try_send_limit(int64_t io, int64_t conn, int32_t limit);
/* kind 0: data, 1: fails with `err`, 2: hangs */
int32_t pion_aio_fake_feed(int64_t io, int64_t conn, int32_t kind, const void *data, int32_t len, int32_t err);
int64_t pion_aio_fake_listener(int64_t io);
int32_t pion_aio_fake_client(int64_t io, int64_t listener, int64_t conn, int32_t err);
int64_t pion_aio_fake_file(int64_t io, const void *data, int32_t len, int64_t bad_at);
/* What was sent on a connection, or what a file holds; also after it was closed. */
int32_t pion_aio_fake_content(int64_t io, int64_t handle, void *out, int32_t cap);
int32_t pion_aio_is_open(int64_t handle);

#ifdef PION_AIO_TESTING
#include "pion_aio_test_hooks.h"
#endif
#endif
