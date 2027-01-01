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
/* 1: io_uring_setup is refused; 2: the first real operation on the ring is; 3: the ring of buffers of a standing
 * receive is (before Linux 5.19); 4: such a receive is (before 6.0); 5: nothing is, but a batch works as on a kernel
 * that reads far ahead (before 6.14), and lends nothing (before 6.12); 6: the kernel lacks an operation; 7: nothing is, but this thread is
 * late when it looks for the answer to the first one; 8: as 5, but it lends; 9: as 8, by turns, each time that the kernel is asked;
 * 10: a standing receive that may not wait and finds nothing names a buffer that stays in the ring (Linux 6.12.0 to 6.12.80, 6.13 to 6.17); 11: a cancel ends
 * nothing if it is for a request of the same name as the last one of that batch which a thread of the kernel did, and of tasks only every
 * other one does (before 5.17); 12: every other cancel of an accept, a connect, a receive or a send of a batch ends nothing (before 5.17). */
void pion_aio_test_refuse_uring(int32_t stage);
/* Whether the end of a listener wakes nobody who waits there, as in gVisor. The library has to find out anew; how often it asked since the
 * last call of this is told. */
int32_t pion_aio_test_deaf(int32_t yes);
/* The next completion of an operation of a batch says `res`, whatever the kernel said. */
void pion_aio_test_uring_answer(int32_t res);
/* `wait` finds the ring failed, once: the kernel itself is fine again at once. */
void pion_aio_test_lose_ring(void);
void pion_aio_test_old_ring(int32_t old); /* rings are opened as Linux 5.15 has them */
void pion_aio_test_rings_back(void); /* closes the rings that threads keep for their next group or batch */
/* `Fibers` without io_uring: so often an epoll set told of something for `h` that no task waited for there, since this was asked
 * for another one the last time; and there is no `epoll_pwait2` (before Linux 5.11). */
int64_t pion_aio_test_in_vain(int64_t h);
void pion_aio_test_no_pwait2(int32_t yes);
/* And the kernel has no room in a set for the descriptor that comes behind so many others, -1: it has, -2: for none. Returns what it was; and what the kernel says then, if not
 * -ENOSPC. */
int32_t pion_aio_test_set_full(int32_t behind);
void pion_aio_test_set_says(int32_t e);
/* `f` runs once, when the next client has come and before the library looks whether the listener is still open. Unless
 * it gives 0, Windows is taken to answer that when it is told which listener the client came from. */
void pion_aio_test_on_client(int32_t (*f)(void));
/* io_uring: `f` runs once, when the ring says that a socket which an operation waited for can be used, and before the
 * library looks at either. */
void pion_aio_test_on_ready(void (*f)(void));
/* Runs `f` once, when `shutdown` has found a handle and is about to close it. */
void pion_aio_test_on_sweep(void (*f)(void));
/* Steps that must not grow with how many there are: past others that wait, over places in the table, or in vain. */
int64_t pion_aio_test_passed(void);
/* Windows: the next end of an operation of a batch says that it was aborted, however much it moved. */
void pion_aio_test_abort_next(void);
/* Windows: so many connects failed only for the port that it had chosen. */
int32_t pion_aio_test_ports_refused(void);
/* Windows: looking at the completion port fails from now on, or no longer. */
void pion_aio_test_lose_port(int32_t lost);
/* What has to hold for a batch between two calls: 0, or the line of the check that failed. `idle`: also what holds once
 * `wait` found nothing: no standing receive is parked that has a reason to go on. */
int32_t pion_aio_test_batch(int64_t b, int32_t idle);
const void *pion_aio_test_bufs(int64_t b); /* where its buffers lie */
void pion_aio_test_copies_large(int32_t yes); /* Linux copies a large page as a whole, as before 5.8 */
void pion_aio_test_refuse_apart(int32_t code, int32_t times); /* so many times the kernel refuses with this error to keep pages from the child of a `fork` */
void pion_aio_test_no_fibers(int32_t yes); /* this program can have no `Fibers`, "a test has it so" */
void pion_aio_test_takes(int32_t yes);    /* 0: nobody takes over what another thread had; -1: nor could anybody, "a test has it so"; 2: whoever is
                                           * outside is taken over from at once, and looked for every 0.1 ms */
int32_t pion_aio_test_alone(void);        /* whether this task goes on without the others of its thread, which are at another one */
int64_t pion_aio_test_took(int32_t what); /* so often somebody did; (1) one that was held went back; (2) one gave the others away; (3) nobody was
                                           * called, since not all waited that the ring was handed; (4) somebody was called */
int32_t pion_aio_test_lates(void);        /* so often this thread asked what became of its tasks, */
int32_t pion_aio_test_calls(void);        /* and so often it came to its gate at all */
int32_t pion_aio_test_halts(void);        /* whether the system can stop the other threads for a moment, and the library counts on that (`all_halt`) */
/* What the library does with a thread that it has stopped, by itself and with one that there is not. Its gate says 0: outside, 1: inside, 2: about to
 * wait for the lock, and 8 more where it is shut. It has so many words, 0: one with locked instructions, and nobody is stopped. */
void pion_aio_test_gate_set(int32_t is);
int32_t pion_aio_test_gate_is(void), pion_aio_test_gate_words(void);
int32_t pion_aio_test_gate_shut(void);      /* whether another one may have its tasks */
int32_t pion_aio_test_hand(int32_t taken);  /* 1: another one got what it had in its hand, and 2 more: it is still to see that. Or it takes that itself, and 1: it sees that somebody wants it */
int32_t pion_aio_test_lock_waits(int32_t to); /* 0: nobody has stood in line for a `Mutex` yet, 1: others are being told, 2: it is known. What it was; -1: only that */
int32_t pion_aio_test_inside(void *chan, int32_t yes); /* the thread that has this `Channel` for itself is at it, or not (0). What comes back: whether one still has it, and with -1 that is all */
int32_t pion_aio_test_its_from(int32_t n); /* one core of `Auto` has a `Channel` for itself once its tasks took so many values out of it. Returns what it was */
int32_t pion_aio_test_owner_left(void *chan); /* that thread is gone, and its `sched` waits for the next one that opens a group */
#ifdef _WIN32
int32_t pion_aio_test_helm(void);         /* whether this thread has a `helm`, and may lose its tasks */
void pion_aio_test_watch_timer(void);     /* opens the timer of the thread that watches the others, which stays then */
#endif
#if (defined(__linux__) || defined(_WIN32)) && defined(__x86_64__)
int32_t pion_aio_test_translator(const char *hypervisor, const char *cpu); /* whether these are the names of an emulator. Not with ThreadSanitizer */
#endif
#ifdef __linux__
void pion_aio_test_refuse_names(int32_t code); /* `openat2` answers this error, or with a minus `statx`, as the rules of a container do; 0: no longer.
                                                * And this thread forgets how many names it looked at in vain, and how long that took */
void pion_aio_test_rests(int32_t times); /* So many times as long as it took to open a file that lies elsewhere none is opened at once: 100, or 0 for a test that counts them */
#endif
void pion_aio_test_unmet_unsaid(void); /* what a process says once of `PION_AIO_TASKS`, it says again */
void pion_aio_test_say(const char *line); /* as the library says something itself */
int32_t pion_aio_test_stalls(void); /* so often was said that a task holds up its thread */
int32_t pion_aio_test_open_handles(void);
int32_t pion_aio_test_fd(int64_t h); /* the descriptor behind a handle that is open */
int32_t pion_aio_test_batch_fd(int64_t b); /* and the one that tells a task among others of its batch */
void pion_aio_test_no_thread(void);
/* The next allocation of the library behind so many others finds no memory, -1: none of them, -2: each. Gives what was left: -1 once that came, and then where. */
int32_t pion_aio_test_no_room(int32_t behind);
const char *pion_aio_test_no_room_at(void);
/* Not on Windows, and not where the kernel sends (io_uring). The next so many calls that send find no memory in the system, or
 * with -1 all of them. Or the next one that has more than so many bytes to send, but these go first. Each gives what was left. */
int32_t pion_aio_test_no_memory(int32_t times);
int32_t pion_aio_test_no_memory_behind(int32_t bytes);
/* The process sends in chains for so many bytes more, instead of for so many as it gives. */
int64_t pion_aio_test_chains(int64_t bytes);
void pion_aio_test_threads_left(int32_t n);
void pion_aio_test_post_gap(int32_t us); /* so long after a wake of `Fibers` is on the list comes its signal */
void pion_aio_test_pause(int64_t us); /* Windows: waits that long */
void pion_aio_test_late(int64_t ns); /* how late whoever slept has to be to go on in any case with `Fibers`; 0 is as without a test */
void pion_aio_test_full(int32_t full);
void pion_aio_test_skip_slots(int32_t to); /* no new handle gets a slot below `to` */
void pion_aio_test_used_up(int32_t at, int32_t yes); /* nobody has the slot `at`: its next handle is the last one there, or (0) it was retired since and is as before */
int32_t pion_aio_test_parked(int64_t io);
void pion_aio_test_on_full(void (*f)(void));
int32_t pion_aio_test_asked(int32_t lost); /* Windows: so many questions of this thread's tasks the system still has, or (1) so many got lost for good */
void pion_aio_test_no_notes(int32_t yes); /* Windows: sockets get no `home`, as before Windows 11 and Server 2022 */
/* Windows: so many waits that a port was told of (0), or that asked AFD though there are notes (1); so many sockets that got a
 * `home` (2), were refused (3) or are to leave theirs (4); so many homes there are (5); so many refusals that do not count
 * among those of (3), since the system had only just said that the last note of the socket is gone (6). */
int64_t pion_aio_test_noted(int32_t what);
void pion_aio_test_note(int64_t handle, int32_t events); /* Windows: this thread finds a packet that says this of a socket, now */
void pion_aio_test_spoil_note(void); /* Windows: a thread names a socket next that there is not, to be told of it */
void pion_aio_test_look_up(int32_t ms); /* Windows: a thread that nobody wakes looks up after so long, 0: as in the library */
const char *pion_aio_test_why(void);
void pion_aio_test_on_room(void (*f)(void *, int64_t)); /* called with the pages that a direct call has taken for what it reads or writes */
int64_t pion_aio_test_pool_ops(void); /* how many operations batches gave to threads */
#endif
#endif
