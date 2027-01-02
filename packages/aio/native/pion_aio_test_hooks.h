/* What the library has for its tests alone. Part of `pion_aio.h`. */
/* 1: io_uring_setup is refused; 2: the first real operation on the ring is; 3: the ring of buffers of a standing
 * receive is (before Linux 5.19); 4: such a receive is (before 6.0); 5: nothing is, but a batch works as on a kernel
 * that reads far ahead (before 6.14), and lends nothing (before 6.12); 6: the kernel lacks an operation; 7: nothing is, but this thread is
 * late when it looks for the answer to the first one; 8: as 5, but it lends; 9: as 8, by turns, each time that the kernel is asked;
 * 10: a standing receive that may not wait and finds nothing names a buffer that stays in the ring (Linux 6.12.0 to 6.12.80, 6.13 to 6.17); 11: a cancel ends
 * nothing if it is for a request of the same name as the last one of that batch which a thread of the kernel did, and of tasks only every
 * other one does (before 5.17); 12: every other cancel of an accept, a connect, a receive or a send of a batch ends nothing (before 5.17); 13: the `fdinfo` of a
 * ring lists nobody who waits in it (before 6.1.7). */
void pion_aio_test_refuse_uring(int32_t stage);
#ifdef __linux__
int32_t pion_aio_test_can_take(void); /* whether Auto's io_uring probe currently reports PollList/DEFER_TASKRUN support */
#endif
/* Whether the end of a listener wakes nobody who waits there, as in gVisor. The library has to find out anew; how often it asked since the
 * last call of this is told. */
int32_t pion_aio_test_deaf(int32_t yes);
/* The next completion of an operation of a batch says `res`, whatever the kernel said. */
void pion_aio_test_uring_answer(int32_t res);
/* `wait` finds the ring failed, once: the kernel itself is fine again at once. */
void pion_aio_test_lose_ring(void);
/* Or it has no memory for the next answer to an operation, or (`of_none`) to something else, as to a cancel. It loses that, and only its count tells. */
void pion_aio_test_lose_answer(int32_t of_none);
/* Or it has none for what it is told: so many calls that hand something over to the ring of a batch get `error`, and it takes nothing; -1: all of them, until
 * this is called again. With `of_tasks` it is those for the ring of a thread with tasks. Returns how many did since it was called before. */
int32_t pion_aio_test_ring_short(int32_t of_tasks, int32_t error, int32_t calls);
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
