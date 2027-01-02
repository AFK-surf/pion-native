/* Tasks that are no threads: a stack of their own each, on the thread that opened the group or on one of those that the Io
 * has for its other cores (`seat`). A part of `pion_aio.c`, included once. Linux and macOS on x86-64 and arm64,
 * Windows on x86-64 where MinGW's linker or a like one made the program.
 *
 * With one core a task never leaves its thread. So the thread's own state (Pion's owner of a count, `#thread_local`, what C
 * libraries keep there) is the right one by itself. With more it may go on elsewhere after a wait for its socket, and has the
 * first two for itself (`pion_aio_move.h`). A scheduler is its thread's, and needs no lock. What waits hands an entry
 * to the thread's ring and goes on with another task; the ring is asked when none can go on. The ring is io_uring
 * (`pion_aio_fiber_uring.h`), or what `pion_aio_fiber_kqueue.h` makes of a kqueue on macOS and `pion_aio_fiber_afd.h` of a
 * completion port on Windows. A thread that Linux gives none has an epoll set in its place (`pion_aio_fiber_epoll.h`).
 * `pion_aio_waits.h` does the same for what Pion itself waits with. C code that sleeps holds up the whole thread, and
 * `stall_watch` says so. */
#ifndef _WIN32
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#endif
#include "pion_aio_sanitize.h"
#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#ifdef __linux__
#include <sanitizer/lsan_interface.h>
#endif
#include <sanitizer/common_interface_defs.h>
#elif defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif

/* Until when a task waits: see `timer_meld`. */
typedef struct {
  int64_t until;                /* 0: it is not among the thread's `timers` */
  fiber *child, *beside, *over;
} limit;
#include "pion_aio_fiber_fds.h"
#ifdef __APPLE__
/* What a task waits for in a kqueue: a descriptor, a second one that says that it is over. */
typedef struct {
  on_fd fds[2];
} waits_for;
typedef struct {
  int fd; /* the kqueue, which is also what wakes the thread */
  int32_t broken, nchanges, nfds;
  int32_t waits;  /* so many wait for a descriptor */
  int64_t asked;  /* the last time, see `ask_rests` */
  event changes[256];
  on_fd *(*fds)[2]; /* by descriptor, who waits to read and to write, the last one */
} ring;
#elif defined(_WIN32)
/* What a task waits for at a socket: the thread's port tells it of itself (`pion_aio_fiber_notes.h`), or answers a question. */
typedef struct {
  on_fd at;
  asked *q; /* the system has it */
} waits_for;
#ifdef PION_AIO_TESTING
#define WANTS 8 /* so the tests often have more */
#else
#define WANTS 64
#endif
typedef struct {
  HANDLE port;
  struct home *home;          /* it, for the sockets that tell it of themselves. NULL: this system has none that do */
  int32_t nwants, anew;       /* anew: one of them had a home before, or was refused, so the system may refuse it */
  _Atomic int32_t rung;       /* a packet that wakes the thread is on its way */
  int32_t flying;             /* so many questions the system still has, also those that nobody waits for any more */
  asked *spare;
  struct asked_block *blocks; /* all there are */
  HANDLE timer, packet;       /* what ends a short sleep, see `fine_set`; made with the first one */
  int32_t fed;                /* a question was answered at once, which no packet tells: see `crews_fed` */
  int64_t goes_at;            /* when it does, 0: it is not set */
  int32_t coarse;             /* it was tried: with no `timer` there is none here */
  note wants[WANTS];          /* what the system is told with the next question */
} ring;
#else
/* See `pion_aio_fiber_epoll.h`. */
typedef struct in_set {
  uint64_t of; /* the handle whose descriptor is in the set, times `IN_VAIN`, and how many events in a row found nobody; 0: none is */
  on_fd *last; /* who waits for it here, the last one; NULL: nobody */
} in_set;
typedef struct {
  int fd;
  int32_t waits;          /* so many wait for a descriptor */
  int32_t tried;          /* since it was asked last a task was about to receive or send */
  int64_t asked;          /* when; 0: the next look asks in any case */
  in_set *places[CHUNKS]; /* by the slot of the handle, as `watch_of` of a batch */
} epoll_set;
#endif
/* What a task runs on. It gets one when it begins and leaves it when it is over, so tasks that wait to begin need none, and
 * those that never wait have one after the other the same. This lies at its upper end. */
typedef struct stack {
  place at;       /* while nobody has it: in `fiber_main` */
  struct stack *next;
  char *low;      /* what keeps it apart from the one below (`FIBER_GUARD`), and above that `FIBER_ROOM` */
  void *shadow;   /* of ThreadSanitizer; of AddressSanitizer while nobody has the stack, see `stack_leaves` */
#if defined(__SANITIZE_ADDRESS__)
  int32_t had;    /* so many tasks have had that, one after the other */
#endif
  uint32_t tid;   /* in Pion's runtime, of the tasks that have it, one after the other; 0: none of them needed one */
#ifdef __linux__
  struct area *area; /* that its place goes back to; NULL: to the system */
#endif
} stack;
/* `fiber.asked`: what came over a socket for the next turn of a task: something new of a client (`QUESTION`, and also when it has let
 * the others go first), or what this side asked for (`ANSWER`). 0: anything else. Another task woke it, or something that it has begun
 * itself is done: sent, a file, a sleep. */
enum { QUESTION = 1, ANSWER };
/* `fiber.checked`. CHECKED: it counts at its seat (`seat.checking`), and CHECK_TURN in its place, that others have their turn within `pion_aio_check`, behind which
 * it still counts. TIMED: `tried` holds; LASTED: this turn takes nothing off its `gives` (see `keeps_turn`). Whatever is above CHECK_TURN ends as the task stops. */
enum { CHECK_TURN = 1, CHECKED = 2, TIMED = 4, LASTED = 8 };
struct fiber {
  place at;
  _Atomic(sched *) on; /* where it runs; until it begins others may take it */
  task *t, *of;   /* `t_task` and `t_group` while others run; `of`: the task it runs */
  group *g, *leaves; /* `leaves`: once its task is over, the group that waits until the closure is gone too */
  void (*run)(void *);
  void *closure;
#ifdef PION_AIO_TESTING
  int lone;
#endif
  union {
    fiber *next;  /* ready ones or idle ones */
    struct on_fd *wait; /* while `in_ring` is IN_SET: on its stack */
  };
  /* Up to `own` lies what is written for each task that is started, so that as little as possible has to come from the core of
   * the thread that started it. */
  int8_t asked;   /* what its next turn is for: 0, `QUESTION` or `ANSWER` */
  int8_t early;   /* it came back soon after its last turn, so it goes on with the crew */
  int16_t queued; /* it stands in a line, see `pion_aio_fiber_turns.h` */
  int16_t led;    /* its turn did not come from a line, or it has begun a new count: see `ready_take` and `crew_first` */
  int8_t door;    /* it takes a client, or waits for one */
  int8_t waited;  /* the task has given up its turn once */
  int8_t firm;    /* what it waits for runs to its end, also when the task is canceled */
  int8_t pace, due, step; /* what it does once it has woken somebody, see `pace_of`; so many wakes until that is measured again, and how many the last time */
  uint32_t seen;  /* the number of its last turn from the long line, by the thread's `gone`; 0: it had none here */
  int64_t turn;   /* its last one, by the thread's `switches`; with crews 0: long ago */
  /* These only with crews. */
  int64_t able;   /* it can go on since then */
  int64_t over_at; /* 0, or its time was over then: `able` since, however late the thread saw it */
  int64_t until;  /* so long it is hot, by `sched.share` */
  int32_t more;   /* so many times it may wait for something else and need not stand in the long line again */
  /* `pion_aio_move.h` */
  uint32_t lap;   /* the last round of its thread's for which it counts, see `lap_turn` */
  uint32_t as;    /* whose its counts are: the `tid` of its stack, 0: the thread's */
  uint32_t nth;   /* the last round of its thread's in which it ran, and by the number in there which thread that was, see `NUMBERS` */
#ifdef HELD
  int32_t inside; /* a lock has to be counted from inside, since it has a group open that this thread is only a guest of, see `helm_seen` */
  uint32_t stuck; /* the lower half of `switches` when it had to wait among the others though it `stays`, see `is_bound` */
  union {
    struct {
      int32_t stays;   /* so many reasons not to move */
      int32_t counted; /* so many of them its thread knows of (`nstays`): that is brought up to date when the task stops */
    };
    int64_t bound;     /* any of the two */
  };
  int64_t tried;  /* when its stretch began, see `keeps_turn` */
#else
  int32_t stays;
#endif
  stack *stack;   /* NULL: it has not begun, or it is a thread's own */
  uint64_t fp;    /* the floating-point controls of whoever started it, on whichever thread it runs */
  void *shadow;   /* of the sanitizers */
  struct owns *owns; /* `pion_aio_own.h` */
  fiber *posted;  /* woken by another thread */
  fiber *before, *behind; /* `here`: those that run a task on this thread, once `waited` */
  int32_t res;
  int8_t in_ring;  /* 1 the kernel tells when it goes on, ONLY_TIME it waits for `lim` alone, IN_SET it is in the list of an `in_set` */
  int8_t awaited;  /* it waits for a `Mutex`, and once it is called all others who want that wait for it: so it goes in front as if it were quick */
  int8_t sent;     /* it lies where it is to begin, and counts there, see `fresh_share`; 0 once it does begin */
  int8_t took;     /* the task has received once, see `takes_first` */
  int8_t owes;     /* it has received something, and sent nothing since: see `is_answer` */
#if defined(HELD) && defined(__linux__)
  slot *ring_slot; /* socket slot while `in_ring == 1` in io_uring, so `ring_drain_taken` can mark it */
#endif
  limit lim;
  int8_t roams, moves; /* what it waits for lets it move: 1, only the kernel ends the wait, 2, only another task; it is on its way to another thread */
  int8_t brought; /* it counts in `nnew` */
  int8_t ahead;   /* it counts in `nahead` */
  uint8_t checked; /* CHECKED and so on */
  int8_t is_long;  /* the last of its turns that was measured took long, see `turn_ends` */
  uint16_t gives;  /* in so many of its next turns it gives the others away as soon as it asks the system for something, see `keeps_turn` */
  _Atomic int32_t loose; /* with 2: its stack is at rest, so whoever wakes it may take it along, see `fiber_along` */
  uint32_t called; /* its number among those that were called for a `Mutex` at its thread, see `line_called` */
  uint32_t owes_at; /* with `owes`: the lower half of `this_turn` when something came for it */
  int8_t late;      /* waited past `LATE_ACK` in a crew: drop delayed ACK on Linux on its next read */
  seat *from;     /* another thread took it from there, and it counts in `taken` */
  /* `bare_at` of `pion_aio_chan.h`, for one that waits at a thread without a bit. Not on its stack, which in the child of a
   * `fork` may be another thread's by then. */
  uint64_t key;   /* its thread, and what it waits for */
  struct waiter *rest; /* those with the same key that wait behind it, a ring */
  fiber *below[2];
#ifndef __linux__
  waits_for w;
#endif
};
#define AHEAD 64             /* whoever started so many that have not begun lets them go first: ten thousand that are over soon
                              * then need the memory of these, and that lies in the cache */
/* A task of `Fibers` and what runs it are one piece, which its slot keeps when they are over: the next one has both with one look. */
typedef struct {
  task t; /* `slot.p` */
  fiber f;
} record;
static record *record_of(fiber *f) { return (record *)(void *)((char *)f - offsetof(record, f)); }
/* Such slots, closed and without pins. A thread lays what is left of a task here, and takes it from here for the next one that it starts. But who starts tasks need not
 * run them: with `Auto` it runs none, and got each one's part back through the lock of `malloc` and that of the table, for which all the others wait then, too. So a full tray goes
 * to the Io, in the hold of its lock in which a task is over anyway (`tray_lay`), and who has nothing left takes one from there in the hold in which it starts one
 * (`tray_fetch`). When the table is full it takes back what lies on any tray (`slots_find`): whoever gets a slot in the exchange has it. */
#define ON_TRAY 64
#define TRAYS 16 /* so many lie at an Io, with something or without. What ends beyond that goes back to the table, and its memory with it */
struct tray {
  tray *next, **link; /* all there are: `g_trays` */
  tray *below;        /* of those that lie at an Io */
  int32_t n;          /* its thread's own, or under the lock of the Io where it lies */
  slot *_Atomic slots[ON_TRAY];
};

typedef struct { fiber *first, *last; int32_t n; } line;
#define BESIDE 8
#define MARKS 16
#ifdef __linux__
typedef struct {
  aio_context_t ctx;
  int fd;            /* eventfd for IOCB_FLAG_RESFD; -1 if not open */
  int32_t armed;     /* 1 if POLL_ADD (ring) or EPOLL_CTL_ADD (set) is installed on `fd` */
  int32_t inflight;  /* in-flight `io_submit` operations on `ctx` */
  int32_t room;      /* max concurrent operations on `ctx` */
  int64_t failed_at; /* when `aio_open` last failed, to back off retries */
} direct_aio;
#endif
struct sched {
  ring r;
  int wake_fd, armed;
  int32_t groups;
  int32_t unasked;              /* so many turns since the kernel was asked last, or from `LONG_TURNS` on */
  int64_t asked;                /* the `switches` when the ring was asked last */
  int32_t round;                /* after the next look so many turns are left until all who could go on then have had one */
  int32_t batches; /* so many of its tasks wait for one: see `ring_ask` */
  int32_t nahead;               /* started here, only for here, and not begun */
  int32_t nready, owed;         /* so many can go on; so many do before the ring has to be asked again */
  int32_t crewed;               /* there are crews, see `pion_aio_fiber_turns.h` */
  int32_t nled;                 /* so many went in front since one had its turn from the queue */
  uint32_t ncalled;             /* so many were called here for a `Mutex`, see `line_called` */
  uint64_t fp;                  /* the controls that the current task must put back */
  int64_t write_rest, write_watch; /* no write is done at once before the first, see `file_at_once` */
  int32_t far;                  /* the kernel tells of more at once than a turn has room for, or there is no ring: a task without `takes_at_once` does itself what it waited for */
  _Atomic uint32_t rested;      /* the lower half of `switches` when it last had nothing to do */
  _Atomic(fiber *) posted;
  _Atomic int32_t posting;      /* threads that still use this one's `wake_fd` for that */
  _Atomic int32_t told;         /* another thread canceled something here */
  _Atomic int32_t busy;         /* tasks that have begun here, or are about to, and are not over */
  _Atomic int32_t rests;        /* it has nothing to do, and takes what it is given at once, see `sched_rests` */
  _Atomic int32_t find;         /* `stall_watch`: somebody keeps what another thread could do */
  _Atomic int32_t paused;       /* it had nothing to do for a while since `soon_seen` looked at it last */
  sched *next;                  /* all of them, for `stall_watch`, which owns the rest of this line and the next */
  int64_t seen;
  int32_t still, keeps;         /* `keeps`: at two looks it had the same in its hand, see `keepers_call` */
  int64_t held_at;              /* the `switches` when it was seen with something in its hand (`soon_seen`), else -1 */
  int64_t held_beat;            /* the `switches` when it was looked at last, else -1 */
  void *alt;                    /* the stack for `out_of_stack` */
#ifdef HELD
  /* `pion_aio_held.h`. The first two under `g_watch_lock`, */
  helm *by;                     /* the thread that has it, if another one may take it from there */
  int64_t wants;                /* another thread has to go on here, since that one is held up, or gave it away (then `by` is NULL):
                                 * NOT_CALLED, or the number of the call for one, which comes for this scheduler alone; 0: none has to */
  /* and these are its thread's */
  int32_t strict;               /* no task waits among the others here while it is bound to this thread, see `is_bound` */
  uint32_t spun_at;             /* the lower half of `switches` when the running one, which is bound, kept its turn for the first time, */
  int64_t spun_since;           /* and when that was, see `keeps_turn`; */
  int64_t spun_asked;           /* the last look by the clock since then, see `fiber_turn_tries` */
  _Atomic int32_t gives_first;  /* as `fiber.gives`, but in the next turns of whoever is bound here: one that goes on without the others writes it, too */
  int32_t nstays;               /* so many reasons its tasks have to stay here, all together, but for what the running one has or gave up since it began to run */
  int32_t tied;                 /* so many groups are open here whose tasks have nothing for themselves: these never leave */
#endif
  fiber first, *cur;            /* first: what the thread did before, on its own stack */
  fiber none;                   /* `cur` between two tasks */
  fiber idler;                  /* where the thread waits when a task is over and none can go on: nobody else gets a stack that is slept on */
  _Atomic(fiber *) soon;        /* what the running task woke last. It goes on next, unless that one does not stop, see `soon_over` */
  _Atomic(fiber *) robbed;      /* that one, once another thread has it. Written with `mu`, see `soon_take` */
  fiber *ready, *ready_last;    /* with crews nobody is here but who goes on next */
  fiber *here;
  fiber *starved, *starved_last; /* they would begin, but the system has no memory for a stack */
  stack *idle, *idle_last;
  int32_t nidle, unused;        /* so many of them nobody needed since `tidied` */
  int64_t tidied;
  char *room;                   /* and `nroom` places for more */
  int32_t nroom, nmade;
  /* `pion_aio_fiber_turns.h` */
  int64_t gone;                 /* so many turns were given from the long line, see `fiber_votes` */
  int32_t nfar;                 /* so much says that those who had them are far apart, up to `CREW` */
  int32_t fewer, quick;         /* without crews so many fewer than `IN_A_ROW` go in front; turns were short: both by `row_look` */
  int32_t crowd;                /* with `seats`: so many could go on */
  int64_t row_at, row_from;     /* the `switches` and the time then; 0: the thread has slept since */
  int64_t crowd_at;             /* and when it saw that */
  int64_t turn_at, turn_from;   /* while turns take long: the last one that was seen to begin, by `switches`, and when */
  int64_t owes;                 /* and so long one took that stood in front of the line: until that had as much time nobody goes there */
  int32_t stood;                /* so many stood there then, less the turns since (`line_stands`, `sched_turn`) */
  /* All of this is empty while there are no crews. */
  line news, crew, back, doors; /* the long line; those of the crew; the short line; those that take clients */
  int32_t backs, beside;        /* so many turns the short line still has in a row; so many the crew had since */
  int32_t outside;              /* so many everybody had since the last one of `doors` */
  int64_t now;                  /* when the clock was read last */
  int64_t share, shared;        /* how much each crew had for itself until then, and when that was worked out: `crews_clock` */
  int64_t until;                /* by `share`: so long is the time of those who joined the crew last */
  int64_t began, fed;           /* since when there are crews; when the kernel told of something last */
  int32_t unfed;                /* and it has told of nothing for long */
  int32_t mark;                 /* the newest of these: with so many before it, the last one in the long line stood there since then */
  struct { int64_t at, able; } marks[MARKS];
  int64_t ends[BESIDE];         /* by `share`: when the time of the last crews is over */
  uint32_t nends;
  struct {
    int8_t step, pays, on, tries, warm;
    uint32_t lap;
    int32_t n, seen, lap_n, n0;
    int64_t at, line, until, hold, began;
#ifdef PION_AIO_TESTING
    int64_t fake_ns;
#endif
  } worth;
  fiber *timers;                /* whose time is over first */
  seat *seats;                  /* one for each Io with more cores that has a group here */
  _Atomic int64_t seated;       /* and for `stall_watch` the handle of the first one's, 0: it has none */
  int32_t nnew;                 /* so many of `ready` lay there and have not begun, see `fresh_begin` */
  int32_t starts;               /* so many did tasks that run here start since the last look, see `turns_over` */
  int64_t old_first;            /* and so many turns fit into half a `ROUND`; 0 where they started some or take long, or few are new: `fresh_begin` */
  int32_t odd;                  /* see `sched_next` */
  uint32_t place;               /* that of `ready` in the line; whoever stands behind it has the next one, and what lies in a ring has one there too, see `woken_put` */
  uint32_t laid;                /* so many were laid into a ring here */
  int16_t lock_pass, lock_vain; /* how many waits to let pass before looking on; how many next time */
  int32_t talks;                /* one of its tasks waited for another one, or woke one: see `sched_talks` */
  int64_t switches, enters;     /* others read the first, see `SWITCHES`; and from `NUMBER_AT` on in `enters`: its number */
  int64_t since;                /* while that is measured: when the running task woke somebody, see `pace_of` */
  int32_t calls;                /* so many calls it went on behind since then */
  int32_t slow;                 /* turns took long here of late, on average, see `are_slow` */
  int32_t doubts;               /* so many of the next ones that go in front are measured, see `turns_over` */
  uint32_t again;               /* so many times a task went on behind a wait without a switch, see `this_turn` */
  int64_t looked_at;            /* when one of its tasks read the clock last, see `soft_from` */
  int64_t turns_at, turns_from, slept; /* where those are counted from, when that was, and how long since then no task ran */
  int64_t share_at;             /* `sched_share` is due once so many `switches` are over, or sooner where `soon_seen` says so */
  int64_t door;                 /* `let_in` clients were taken since this one of the `switches` */
  int32_t let_in;
  uint32_t as, base;            /* whose counts are this thread's now, see `fiber.as`; what 0 stands for there: 0, its own, or the `tid` lent to it (`aside.as`), or that of a task which goes on here without its others */
  uint32_t woke_last;           /* which task was woken here last while turns take long, see `is_slow` */
  uint32_t called_in;           /* the turn here in which a steady task had somebody called last, see `woken_ring` */
  uint32_t due;                 /* the `ncalled` when the line was owed nothing last (`owes`), see `line_called` */
  fiber *left;                  /* the one that stopped last, until the next one is on its own stack */
  pthread_mutex_t mu;           /* of `here`, `rests` and `robbed`: others may take a task from here (`fiber_fetch`, `soon_rob`) or leave one. A leaf */
  struct {
    int64_t since, busy;        /* when it began to measure, its own time then */
    int64_t at, ran;            /* its last look, and so many turns since, see `lap_turn` */
    int64_t took[2], turns[2];  /* the time from look to look and the turns in it: 1 where somebody waited for one, 0 where nobody did, see `lap_look` */
    int64_t until;
    int32_t tasks, idle;        /* of so many tasks; so often it slept, since there was nothing to do */
    uint32_t nth;               /* so many rounds, times `NUMBERS`, and its number */
    int32_t give, hired;        /* so many are still to go to `to`, before `until` */
    int32_t uneven;             /* by the last measure it should have given some away */
    int32_t more;               /* a turn ended though its task had something else to do: behind a call that never waits, see `fiber_turn_spin` */
    int32_t apart;              /* turns take long here, so the only one that can go on is given away, too */
    int32_t waits;              /* since its last look somebody waited while another one had a turn */
    const seat *to;
    const io_t *io;
    _Atomic int64_t ns, told, given; /* a round, 0: it has time left; when that was measured; when somebody gave it tasks */
    _Atomic int32_t used;       /* of its time, in 1/1024 */
  } lap;
  tray *tray;                   /* of tasks that were over here, or NULL */
  uint64_t party;               /* the bit of its tasks in a `Channel`, once one of them waited: see `party_new` */
  uint64_t bare;                /* or its number among those that had to do without, and then do so to the end */
#ifdef __linux__
  epoll_set set;                /* RINGLESS */
  direct_aio aio;               /* O_DIRECT files via `io_submit` (not tied to any thread) */
  int32_t ring_ops;             /* fibers waiting in `s->r` (`in_ring == 1`) */
  int32_t bell_missed, aio_missed; /* deferred from `ring_drain_overflow` inside `fiber_sqe` */
#endif
  /* Behind all that a switch touches. */
  _Atomic uintptr_t asleep;     /* it waits for the kernel, and from here on up its stack lies still. 0: it does not, see `falls_asleep` */
  task **runs;                  /* where the thread keeps which task it runs (`t_task`), for `pion_aio_tasks.h` */
  task *outer;                  /* what `first` belongs to, if anything: a task of another `Io`, or one that goes on without its others. Its cancel ends what `first` waits for */
  uint32_t number;              /* see `number_new` */
  int32_t owns;                 /* a `Channel` is its own outside of its calls, too: see `sched_free` */
  /* Of its tasks that wait for a `Mutex`, see "Who gets it next" in `pion_aio_waits.h`. */
  _Atomic int32_t called;       /* so many were called and are not there yet */
  struct { _Atomic uintptr_t of; int32_t n, shut; } wave; /* and so many of them for this lock. `shut`: the first of these is there. With the lock of that one's shard */
  _Atomic int64_t let_go_in;    /* the `switches` when one of its tasks last let go of a lock for which somebody waits, else -1 */
  _Atomic int64_t called_at;    /* since when there is one of `called`, or when the last one of them came */
  _Atomic int64_t late_at;      /* the `switches` when somebody saw that one that was called does not come, else -1 */
  _Atomic uint64_t told_in;     /* the turn at another thread (`this_turn`) in which a task called this one last, for one that waits here: see `is_slow` */
#ifdef PION_AIO_TESTING
  int64_t asks_told;            /* so many of `enters` because `soon_seen` said so (`sched_turn`) */
  int32_t looks_told;           /* so many looks at which it did, see `pion_aio_test_long` */
  int32_t doubted;              /* and so many turns of `doubts` were measured */
#endif
#ifndef _WIN32
  sigset_t signals;             /* what its thread blocked as it began, and so does whoever goes on with it, or is hired later for the same Io */
#endif
};
/* Only the thread itself counts there, so that is no locked instruction. Others look whether it gets on. */
#define SWITCHES(s) __atomic_load_n(&(s)->switches, __ATOMIC_RELAXED)
#ifdef __SANITIZE_THREAD__
#define SWITCHED(s) __atomic_store_n(&(s)->switches, (s)->switches + 1, __ATOMIC_RELAXED)
#else
#define SWITCHED(s) ((void)(s)->switches++)
#endif
/* `soon_seen` writes these two, too. When both do just then, one of them counts, and there is another look. */
#define SHARED_AT(s) __atomic_load_n(&(s)->share_at, __ATOMIC_RELAXED)
#define SHARE_AT(s, n) __atomic_store_n(&(s)->share_at, (n), __ATOMIC_RELAXED)
#define UNASKED(s) __atomic_load_n(&(s)->unasked, __ATOMIC_RELAXED)
#define UNASK(s, n) __atomic_store_n(&(s)->unasked, (n), __ATOMIC_RELAXED)
#define LONG_TURNS (1 << 30) /* there: turns take long, see `sched_turn` */
#define ARE_LONG(s) (UNASKED(s) >= LONG_TURNS)
#define JUST_ASKED(s) (UNASKED(s) <= 1 || UNASKED(s) > LONG_TURNS)
#define PARTIES ((UINT64_C(1) << 62) - 2)
static _Atomic uint64_t g_parties = PARTIES; /* the bits that no thread has */
#ifdef __linux__
#define RINGLESS(s) ((s)->r.fd < 0) /* it has an epoll set */
#define RING_TIED(s) (!RINGLESS(s)) /* io_uring belongs to the thread that made it */
#define RING_CAN_TAKE(s) (RINGLESS(s) || (s)->r.shown != NULL)
#else
#define RINGLESS(s) 0
#define RING_TIED(s) 0 /* kqueue can be polled by any thread */
#define RING_CAN_TAKE(s) 1
#endif
static tray *g_trays; /* under the table's lock */
#if defined(__SANITIZE_ADDRESS__) /* what lies there is nobody's: it is not freed, so nothing else would show who still looks at it */
#define LIES_THERE(s) __asan_poison_memory_region((s)->p, sizeof(record))
#define IS_TAKEN(s) __asan_unpoison_memory_region((s)->p, sizeof(record))
#else
#define LIES_THERE(s) ((void)0)
#define IS_TAKEN(s) ((void)0)
#endif
static void slots_back(tray *a) {
  for (int i = 0; i < ON_TRAY; i++) {
    slot *s = atomic_exchange(&a->slots[i], NULL);
    if (!s) continue;
    IS_TAKEN(s);
    free(s->p);
    s->p = NULL;
    atomic_store(&s->owner, 0);
    s->next_free = g_free;
    g_free = s->at;
    FREED(1);
  }
}
static int slots_find(void) {
  for (tray *a = g_trays; a && g_free < 0; a = a->next) slots_back(a);
  return g_free >= 0;
}

/* That of this thread, whose innermost group `g` is. */
static tray **tray_of(group *g) { return t_sched ? &t_sched->tray : &g->tray; }
static slot *tray_take(tray *a) {
  while (a && a->n) {
    slot *s = atomic_exchange_explicit(&a->slots[--a->n], NULL, memory_order_acquire);
    if (!s) continue;
    IS_TAKEN(s);
    return s;
  }
  return NULL;
}
static tray *tray_new(void) {
  tray *a = calloc(1, sizeof *a);
  if (!a) return NULL;
  mu_lock(&g_table_lock);
  a->link = &g_trays;
  if ((a->next = g_trays)) a->next->link = &a->next;
  g_trays = a;
  mu_unlock(&g_table_lock);
  return a;
}
/* From here on it may be another's at any moment, and what it keeps, too. */
static void tray_put(tray *a, slot *s) {
  LIES_THERE(s);
  atomic_store_explicit(&a->slots[a->n++], s, memory_order_release);
}
/* This one, and those below it. */
static void trays_free(tray *a) {
  for (tray *next; a; a = next) {
    next = a->below;
    mu_lock(&g_table_lock);
    slots_back(a);
    *a->link = a->next;
    if (a->next) a->next->link = a->link;
    mu_unlock(&g_table_lock);
    free(a);
  }
}
/* The next three with the Io's lock. Whoever starts tasks and has nothing left: */
static void tray_fetch(io_t *io, tray **mine) {
  tray *own = *mine, *got;
  if ((own && own->n) || !(got = io->full)) return;
  io->full = got->below;
  got->below = NULL;
  if (own) {
    own->below = io->bare;
    io->bare = own;
  } else io->ntrays--;
  *mine = got;
}
/* Whoever ran one, and has no room left: */
static void tray_lay(io_t *io, tray **mine) {
  tray *own = *mine, *bare = io->bare;
  if (!own || own->n < ON_TRAY || (!bare && io->ntrays == TRAYS)) return;
  if (bare) {
    io->bare = bare->below;
    bare->below = NULL;
  } else io->ntrays++;
  own->below = io->full;
  io->full = own;
  *mine = bare;
}
/* And a group that ends, for what its thread does not keep: the next one that opens finds it there. What there is no room for comes on top of `over`, to be freed without
 * the lock, and all of it once the Io is told to end, since `shutdown` gives back what lies there only once. */
static tray *tray_leave(io_t *io, tray *own, tray *over) {
  if (!own) return over;
  tray **to = atomic_load(&io->closing) || io->ntrays == TRAYS ? &over : own->n ? &io->full : &io->bare;
  if (to != &over) io->ntrays++;
  own->below = *to;
  *to = own;
  return over;
}

/* Of Pion's runtime. One that does not have them yet gets these, and then no task moves. */
extern uint64_t pion_rc_new_tid(void);
extern void pion_rc_set_tid(uint64_t tid);
#ifndef PION_AIO_TESTING
__attribute__((weak)) uint64_t pion_rc_new_tid(void) { return 0; }
__attribute__((weak)) void pion_rc_set_tid(uint64_t tid) { (void)tid; }
#endif
/* 1: this thread is in the middle of a release. A count went to 0, and the runtime calls what the object has for that (`drop_fn`). Until that is through nothing may be
 * made here, no other task may go on at this thread, and its own at no other one: the runtime keeps at the thread how far it is, and may already have given the object's
 * place away. But a function in C may wait there with its thread. So whatever stands in place of one of the runtime's own calls (`pion.toml`) waits as that one does in
 * there: with the whole thread, outside (`waits_whole`), and another one goes on with the others once that lasts. The library's own calls (`io.sleep`, `io.take`) do not
 * ask: a function that only holds up its thread has no use for them, and two tasks that talk to each other paid 3 % for it. For whoever is inside, or has no tasks. */
extern int32_t pion_rc_in_drop(void); /* the runtime's too; for one that does not say see `over_here` */
static inline int in_release(void) { return __builtin_expect(pion_rc_in_drop() != 0, 0); }
/* The `#thread_local` values of a task, see `pion_aio_own.h`. */
struct own { const uint32_t *of; uint64_t v; }; /* `of`: the program's name for it, one more while it is being made; NULL: a free place */
typedef struct owns {
  uint32_t mask;          /* so many places there are, less one */
  int32_t n;              /* so many are taken */
  int32_t nkept, nshared; /* so many values are counted, and let go of in the end; so many of these are frozen */
  struct own at[];        /* and behind the last one those that are counted, in the order in which they were made */
} owns;
static owns g_owns_none = {.at = {{NULL, 0}}}, g_owns_gone = {.at = {{NULL, 0}}}; /* a task has none yet; its own are going */
#ifdef PION_AIO_SLOW
#define QUICK_NS 200000 /* everything takes longer there */
#else
#define QUICK_NS 5000 /* about what it takes to have another thread go on with something */
#endif
#ifndef FIBER_ROOM
#ifdef __linux__
#define FIBER_ROOM ((size_t)9 << 20) /* a thread's 8 MiB and one more (`area_mark`): only what was used takes memory */
#else
#define FIBER_ROOM ((size_t)8 << 20) /* as a thread's: only what was used takes memory */
#endif
#endif
#ifdef _WIN32
#define FIBER_GUARD ((size_t)64 << 10) /* below it: compilers touch each page of a big frame there, so none steps over it */
#else
#define FIBER_GUARD ((size_t)1 << 20) /* below it, and wide, since a big frame may step over a narrow one; `area_mark` closes its ends alone */
#endif
#define FIBER_STACK (FIBER_GUARD + FIBER_ROOM)
#define FIBER_WARM 64  /* so many idle stacks are kept for good */
#define STACKS_AT_ONCE 64 /* at most, of which the system is asked for the room */
#define TIDY_AFTER 100000000 /* ns: a stack that nobody needed for so long goes back to the system, */
#define TIDY_NEXT 10000000   /* some every so often, */
#define TIDY_MOST 128        /* since each takes a microsecond or more */
#define STARVED 10000000     /* ns until a task tries again to get a stack */
#define ONLY_TIME 2
#define FIRST 2
#define IN_SET 3
#define IN_AIO 4
#define UD_BELL 1 /* 0: nobody asks; 1..UD_LAST: internal; else the fiber */
#define UD_AIO 2
#define UD_CANCEL 3
#define UD_LAST 3
#define IS_FIBER_UD(u) ((u) > UD_LAST)

#ifdef __aarch64__
#ifdef __APPLE__
#define X18 /* the system's own: no code there uses it */
#else
#define X18 "x18",
#endif
static JUMP void fiber_jump(place *from, place *to) {
  register place *a __asm__("x0") = from;
  register place *b __asm__("x1") = to;
  __asm__ volatile(
      "adr x17, 1f\n\tmov x16, sp\n\tstp x16, x29, [x0]\n\tstr x17, [x0, #16]\n\t"
      "ldp x16, x29, [x1]\n\tldr x17, [x1, #16]\n\tmov sp, x16\n\tbr x17\n"
      "1:\thint #36\n" /* `bti j` */
      : "+r"(a), "+r"(b)
      :
      : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", X18 "x19", "x20",
        "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8",
        "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25",
        "v26", "v27", "v28", "v29", "v30", "v31", "cc", "memory");
}
#elif defined(_WIN32)
/* The system asks the thread's own block where its stack is: to make more of it there when it is used further down, to tell
 * who needs more than there is, and for exceptions. So that goes along, and the limit is written down before, since the
 * system has moved it. */
static JUMP void fiber_jump(place *from, place *to) {
  __asm__ volatile(
      "leaq 1f(%%rip), %%rax\n\t"
      "movq %%rsp, 0(%%rcx)\n\tmovq %%rbp, 8(%%rcx)\n\tmovq %%rax, 16(%%rcx)\n\t"
      "movq %%gs:0x10, %%rax\n\tmovq %%rax, 32(%%rcx)\n\t"
      "movq 24(%%rdx), %%rax\n\tmovq %%rax, %%gs:0x08\n\t"
      "movq 32(%%rdx), %%rax\n\tmovq %%rax, %%gs:0x10\n\t"
      "movq 40(%%rdx), %%rax\n\tmovq %%rax, %%gs:0x1478\n\t"
      "movq 0(%%rdx), %%rsp\n\tmovq 8(%%rdx), %%rbp\n\tjmpq *16(%%rdx)\n"
      "1:\tendbr64\n"
      : "+c"(from), "+d"(to)
      :
      : "rax", "rbx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3",
        "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
}
_Static_assert(offsetof(place, high) == 24 && offsetof(place, limit) == 32 && offsetof(place, low) == 40, "`fiber_jump`");
#else
static JUMP void fiber_jump(place *from, place *to) {
  __asm__ volatile(
      "leaq 1f(%%rip), %%rax\n\t"
      "movq %%rsp, 0(%%rdi)\n\tmovq %%rbp, 8(%%rdi)\n\tmovq %%rax, 16(%%rdi)\n\t"
      "movq 0(%%rsi), %%rsp\n\tmovq 8(%%rsi), %%rbp\n\tjmpq *16(%%rsi)\n"
      "1:\tendbr64\n"
      : "+D"(from), "+S"(to)
      :
      : "rax", "rbx", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3",
        "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
}
#endif
/* C code must put the controls back before calling aio, waiting or returning. Reading them at every switch costs up to
 * 7 ns on an EPYC. Check when the thread asks its ring and when it leaves. */
static uint64_t fp_now(void) {
#ifdef __aarch64__
  uint64_t v;
  __asm__ volatile("mrs %0, fpcr" : "=r"(v));
  return v;
#else
  uint32_t sse;
  uint16_t x87;
  __asm__ volatile("stmxcsr %0\n\tfnstcw %1" : "=m"(sse), "=m"(x87));
  return (uint64_t)x87 << 32 | (sse & ~0x3fu); /* without what has happened, which a call may change */
#endif
}
/* Always inline, as `fp_of` is: else GCC makes calls of them, and each switch pays for that, also where nothing has to be set. */
static inline __attribute__((always_inline)) void fp_set(uint64_t v) {
#ifdef __aarch64__
  __asm__ volatile("msr fpcr, %0" : : "r"(v));
#else
  uint32_t sse;
  __asm__ volatile("stmxcsr %0" : "=m"(sse));
  sse = ((uint32_t)v & ~0x3fu) | (sse & 0x3fu); /* keep the exception flags */
  uint16_t x87 = (uint16_t)(v >> 32), had;
  __asm__ volatile("fnstsw %0" : "=m"(had));
  /* The x87 traps for a flag that is already there, too, at the next instruction once the controls ask for it: whoever goes on
   * here would die of what another one did. Not `fnclex`, which would also drop a trap that is still due to that one. */
  if (had & ~x87 & 0x3f) __asm__ volatile("fclex");
  __asm__ volatile("ldmxcsr %0\n\tfldcw %1" : : "m"(sse), "m"(x87));
#endif
}
static atomic_flag g_fp_said = ATOMIC_FLAG_INIT;
#ifdef PION_AIO_TESTING
void pion_aio_test_fp_unsaid(void) { atomic_flag_clear(&g_fp_said); }
#endif
static void fp_check(const sched *s) {
  if (fp_now() == s->fp) return;
  fp_set(s->fp);
  if (!atomic_flag_test_and_set(&g_fp_said))
    say("aio: a task changed the floating-point controls of its thread. Restore them before calling aio, waiting or returning.\n");
}
#ifdef _WIN32
#define busy_time() thread_ns()
#else
static int64_t busy_time(void) {
  struct timespec t;
  return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) ? 0 : (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
#endif
#define TURNS 256 /* as many as a ring has places for (`ring_begin`), see `turns_of` */
#include "pion_aio_fiber_turns.h"
static void fiber_ready(fiber *f) {
  sched *s = f->on;
  if (f->queued) return;
#ifdef PION_AIO_TESTING
  if (s->crewed && s->ready) { fprintf(stderr, "aio: one comes into line while the next one of a crew is chosen already\n"); abort(); }
#endif
  s->nready++;
  if (s->ready) s->ready_last->next = f;
  else if (s->crewed) { crew_ready(s, f); return; }
  else s->ready = f;
  s->ready_last = f;
  f->next = NULL;
  f->queued = 1;
  f->led = 0;
}
/* `pionc run --profile` finds out who called whom only on a stack that it was told of, right before the jump and right behind it.
 * Its runtime alone has these, and `pionc` sets PION_PROF for C that will run with it. */
#if defined(PION_PROF) || defined(PION_AIO_TESTING)
#define PROFILED
void pion_prof_stack_switch(const void *low, const void *high, const void **was_low, const void **was_high);
void pion_prof_stack_switched(void);
#endif
/* A stack that was idle may come back on another thread. These are no part of whoever calls them: the compiler would keep
 * where a thread's own things are, from before. */
static JUMP void fiber_landed(void) {
#ifdef PROFILED
  pion_prof_stack_switched(); /* first, while nobody else can have the stack that was left */
#endif
  sched *s = t_sched;
  fiber *me = s->cur, *left = s->left;
  if (left) {
    s->left = NULL;
    atomic_store_explicit(&left->loose, 1, memory_order_release);
  }
#if defined(__SANITIZE_ADDRESS__)
  __sanitizer_finish_switch_fiber(me->shadow, NULL, NULL);
#endif
  t_task = me->t;
  t_group = me->g;
}
#if defined(__SANITIZE_ADDRESS__)
/* These run on while what the sanitizer has for this stack goes, so they must have nothing there. */
#define PLAIN __attribute__((noinline, no_sanitize_address))
#define PLAINLY static inline __attribute__((always_inline, no_sanitize_address))
#ifndef _WIN32 /* there each has the bounds of its stack itself (`place`) */
static __attribute__((noinline)) void own_stack(void **low, size_t *n) {
#ifdef __APPLE__
  *n = pthread_get_stacksize_np(pthread_self());
  *low = (char *)pthread_get_stackaddr_np(pthread_self()) - *n;
#else
  static _Thread_local void *at;
  static _Thread_local size_t room;
  if (!room) { /* glibc reads all of `/proc/self/maps` for the first thread: with 600 stacks that took 1.5 ms for each switch */
    pthread_attr_t a;
    pthread_getattr_np(pthread_self(), &a);
    pthread_attr_getstack(&a, &at, &room);
    pthread_attr_destroy(&a);
  }
  *low = at;
  *n = room;
#endif
}
#endif
#else
#define PLAIN
#define PLAINLY static inline __attribute__((always_inline))
#endif
static _Atomic int32_t g_starved; /* tasks that would begin, but have no stack, see `sched.starved` */
static stack *stack_get(sched *s);
static void stack_put(sched *s, stack *k);
static uint32_t tid_new(void);
#ifdef HELD
/* The running task `stays` at a `strict` thread: the others leave that before it waits (`helm_give`). Not where they could not just now. */
static inline __attribute__((always_inline)) int is_bound(const sched *s) {
  return __builtin_expect(s->cur->stays, 0) && s->strict && s->cur->stuck != (uint32_t)s->switches;
}
/* The others could: none of them has to stay here itself, nor has the running one opened a group that does. */
static int may_part(const sched *s) {
  const fiber *f = s->cur;
  return f->as && !s->tied && s->nstays == f->counted && !f->inside && RING_CAN_TAKE(s);
}
#endif
/* From here on Pion counts for this one. */
static void counts_of(sched *s, const fiber *to) {
  if (to->as == s->as) return;
  s->as = to->as;
  pion_rc_set_tid(to->as ? to->as : s->base);
}
/* The idler has no controls of its own. Usually comparing the two saved words is enough. */
static inline __attribute__((always_inline)) void fp_of(sched *s, const fiber *to) { if (to->fp != s->fp && to != &s->idler) fp_set(s->fp = to->fp); }
static void stack_lend(fiber *f, stack *k) {
  f->stack = k;
#ifdef _WIN32 /* it may take over from the one before without a switch */
  f->at.high = k->at.high;
  f->at.low = k->at.low;
#endif
  if (!f->of->in->at) return; /* it never leaves this thread */
  if (!k->tid) k->tid = tid_new();
  f->as = k->tid;
}
/* From here on tasks may be left at this thread (`fiber_fetch`), and it matters how long turns take (`turns_over`). One whose
 * tasks only wait for the kernel does without either: that took a tenth of a small `send`. */
static inline __attribute__((always_inline)) void sched_talks(sched *s) {
  if (__builtin_expect(s->talks, 1)) return;
  s->talks = 1;
  s->turns_from = 0; /* so far it was not written down when nobody ran */
}
/* Once it waits, whoever wakes it may take it along, so its thread does not sleep on its stack. Not once its task is over:
 * what it lets go of then belongs to this thread (`in_release`), and nothing tells any more where else it might go on. */
static inline __attribute__((always_inline)) int would_loose(const fiber *f) { return f->roams == 2 && f->as && f->of && !f->g; }
static int may_loose(const fiber *f) { return would_loose(f) && !f->stays; }
/* The same as it begins to wait: whether it goes on at this thread, whoever wakes it. `stays`: this wait lets it go nowhere anyway (`roams`). */
static int stays_here(int stays) {
  const fiber *f = t_sched->cur;
  return stays || !f->as || t_group || f->stays;
}
#ifdef HELD
static __attribute__((noinline)) int still_stays(sched *s, fiber *f) {
  s->nstays += f->stays - f->counted;
  f->counted = f->stays;
  return f->stays != 0;
}
#define STILL_STAYS(s, f) (__builtin_expect((f)->bound != 0, 0) && still_stays(s, f))
#else
#define STILL_STAYS(s, f) (f)->stays
#endif
/* With several cores, just before `to` goes on in place of `me`. */
static inline __attribute__((always_inline)) void fiber_leaves(sched *s, fiber *me, fiber *to, int over) {
  atomic_signal_fence(memory_order_seq_cst); /* `cur` and `switches` come before `nth`: see `look_judge` */
  if (to->nth != s->lap.nth && to != &s->idler) to->nth = s->lap.nth;
  counts_of(s, to);
  fp_of(s, to);
  if (!over && !STILL_STAYS(s, me) && would_loose(me)) { s->left = me; sched_talks(s); }
}
/* How long a task goes on once it has woken somebody, until it uses a `Channel` again or stops. Where it goes on behind such calls a few of them are taken together (`pace_on`), for one that wakes two right after each
 * other and then computes for 1 ms is not quick.
 *
 * - All of that took less than QUICK_NS: it is quick. Whom it wakes may well wait for that, and comes along (`fiber_along`), into the hand of this thread.
 * - Only the mean from one call to the next did: it is steady, as one that computes for 2 us and wakes one, over and over. To have another thread go on with something takes longer than what it does itself in between, so
 *   whom it wakes comes along, too. But it lies in the ring at once (`woken_ring`): in the hand it had to wait for as long as this one computes, and so had whom that one wakes, and so on.
 * - Else it goes on for long, and both are better off with a thread for each.
 *
 * Reading the clock costs a fifth of all that two do who only talk to each other: so once a task is known to be quick that is measured after 1, 2, 4 wakes, and then after each 64th. */
enum { UNKNOWN, QUICK_ONE, STEADY_ONE, LONG_ONE };
#define PACE_MOST 64
static __attribute__((noinline)) void pace_of(sched *s) {
  fiber *me = s->cur;
  const int64_t took = turns_now() - s->since;
  const int quick = took < QUICK_NS;
  s->since = 0;
  me->step = !quick ? 0 : me->pace != QUICK_ONE ? 1 : me->step < PACE_MOST ? 2 * me->step : PACE_MOST;
  me->due = me->step;
  me->pace = quick ? QUICK_ONE : took < (int64_t)QUICK_NS * (s->calls + 1) ? STEADY_ONE : LONG_ONE;
}
/* The running task waited and goes on, with no switch in between: for what turns take (`turns_over`) that is one too. And `soft_turn` saw it begin before that
 * wait, which is none of the task's own time. */
static void same_turn(sched *s) {
  s->turns_at--;
  s->again++;
  SHARE_AT(s, SHARED_AT(s) - 1);
  if (t_task) t_task->turn = (uint32_t)s->switches - 1;
}
#ifdef PION_AIO_TESTING
static void (*_Atomic g_on_switch)(void);
void pion_aio_test_on_switch(void (*f)(void)) { atomic_store(&g_on_switch, f); }
static void in_switch(void) {
  void (*f)(void) = atomic_load(&g_on_switch);
  if (f) f();
}
#else
#define in_switch() ((void)0)
#endif
#if defined(__SANITIZE_ADDRESS__)
/* With `detect_stack_use_after_return` AddressSanitizer has the local variables of a stack in memory of its own. To get that and to give it back takes some
 * 160 µs, and all else about a short task 2, so those that have a stack one after the other have that memory, too. But each call takes a new place in there
 * until it has been everywhere, which is up to 11 MiB for a stack that nobody may have: so after some tasks it goes. */
#define SHADOW_TASKS 16
PLAINLY void **stack_leaves(stack *k) { /* where it stays behind the end of a task; NULL: it goes */
#ifdef PION_AIO_TESTING
  if (k->shadow) say_last("aio: a task had a stack without what AddressSanitizer keeps for that\n");
#endif
  k->had = (k->had + 1) % SHADOW_TASKS;
  return k->had ? &k->shadow : NULL;
}
/* Nobody is on that stack. Only a thread that has such memory can give it back, so this one has it for a moment. */
static PLAIN void shadow_drop(void *its) {
  void *mine;
  const void *low;
  size_t n;
  __sanitizer_start_switch_fiber(&mine, NULL, 0);
  __sanitizer_finish_switch_fiber(its, &low, &n);
  __sanitizer_start_switch_fiber(NULL, low, n);
  __sanitizer_finish_switch_fiber(mine, NULL, NULL);
}
#endif
/* `f` begins on its stack `k`, where the one before left that. */
static inline __attribute__((always_inline)) void stack_enter(fiber *f, stack *k) {
  f->at = k->at;
#if defined(__SANITIZE_ADDRESS__)
  f->shadow = k->shadow;
  k->shadow = NULL;
#endif
}
/* `over`: the task is, and its stack is free for another one that begins. */
PLAINLY void fiber_stops(sched *s, fiber *me, fiber *to, int over, const int cores) { /* all but the jump */
  me->t = t_task;
  me->g = t_group;
  s->cur = to;
  SWITCHED(s);
  in_switch();
#if defined(__SANITIZE_ADDRESS__)
  void **kept = over ? stack_leaves(me->stack) : &me->shadow; /* NULL: what the sanitizer has for this stack goes */
  if (over) me->shadow = NULL;
  void *low = to->stack ? to->stack->low + FIBER_GUARD : NULL;
  size_t n = FIBER_ROOM;
#ifdef _WIN32
  if (!to->stack) low = to->at.low, n = (size_t)((char *)to->at.high - (char *)low);
#else
  if (!to->stack) own_stack(&low, &n);
#endif
  __sanitizer_start_switch_fiber(kept, low, n);
#elif defined(__SANITIZE_THREAD__)
  __tsan_switch_to_fiber(to->stack ? to->stack->shadow : to->shadow, 0);
#endif
  if (cores) fiber_leaves(s, me, to, over); /* else no task here ever leaves this thread, and all have its counts */
#ifdef PROFILED
  const char *room = to->stack ? to->stack->low + FIBER_GUARD : NULL; /* the thread's own it knows */
  pion_prof_stack_switch(room, room ? room + FIBER_ROOM : NULL, NULL, NULL);
#endif
}
PLAINLY void fiber_go(sched *s, fiber *to, int over, const int cores) {
  fiber *me = s->cur;
  if (to == me) { same_turn(s); return; }
  fiber_stops(s, me, to, over, cores);
  fiber_jump(over ? &me->stack->at : &me->at, &to->at);
  fiber_landed();
}
/* From where the functions around this one are found: where the address lies to which it returns, or, where each has a frame, this one's.
 * See `pion_aio_tasks.h`. */
#ifdef _MSC_VER
void *_AddressOfReturnAddress(void); /* clang has it built in there, and makes nonsense of the one below on Windows */
#define GOES_UP_FROM() ((uintptr_t)_AddressOfReturnAddress())
#elif defined(__x86_64__) && !defined(__APPLE__)
#define GOES_UP_FROM() ((uintptr_t)__builtin_dwarf_cfa() - 8)
#else
#define GOES_UP_FROM() ((uintptr_t)__builtin_frame_address(0))
#endif
/* Around the call in which a thread waits. It counts `enters` right behind that, and only then goes on. */
#define falls_asleep(s) ((s)->lap.idle++, worth_slept(s), atomic_store_explicit(&(s)->asleep, GOES_UP_FROM(), memory_order_relaxed))
#define wakes_up(s) (atomic_store_explicit(&(s)->asleep, 0, memory_order_relaxed), atomic_signal_fence(memory_order_seq_cst))
static void ring_ask(sched *s, int64_t wait);
static void stacks_tidy(sched *s);
static void stacks_lack(void), stacks_share(sched *s);
static int starved_next(sched *s) { /* it tries again */
  fiber *f = s->starved;
  if (!f) return 0;
  s->starved = f->next;
  atomic_fetch_sub(&g_starved, 1);
  fiber_ready(f);
  return 1;
}
/* `wait`: so long until something came, at most, in ns; 0 not at all. */
static void sched_ask(sched *s, int64_t wait) {
  if (s->nidle > FIBER_WARM) {
    stacks_tidy(s);
    if (s->nidle > FIBER_WARM && (wait == FOREVER || wait > TIDY_AFTER)) wait = TIDY_AFTER;
  }
  if (s->starved) {
    if (wait == FOREVER || wait > STARVED) wait = s->idle ? 0 : STARVED;
  } else if (s->nidle && atomic_load(&g_starved)) stacks_share(s);
  if (wait) s->row_from = 0;
  fp_check(s);
  ring_ask(s, wait);
  starved_next(s);
  s->round = (s->nready < TURNS ? s->nready + 1 : TURNS) - TURN; /* 1: once they all had one, nobody can go on, and it may wait there */
}
#ifndef __linux__
static unsigned ring_ready(const ring *r);
#endif
static int fresh_begin(sched *s);
static void taken_over(fiber *f);
static int32_t woken_here(const sched *s);
static fiber *sched_next(sched *s, int are_long);
static void line_begins(sched *s);
static void woken_behind(const sched *s, int goes);
static void sched_idle(sched *s);
static void sched_busy(sched *s);
/* As with a batch: the ring is asked each turn, but not while a turn's worth can go on already. What it tells of is read
 * by the kernel then and there, and read long before its answer it costs a packet more. Yet once twice as many went on as
 * it told of last, it is asked: whoever answers fast would else go round and round. What it told of and did not fit in a
 * turn is taken as soon as there is room, or a few that never stop would keep it out for as long. */
static fiber *soon_of(const sched *s) { return atomic_load_explicit(&s->soon, memory_order_relaxed); }
/* Another thread may have it by now (`soon_rob`). That one writes `robbed`, has the system stop all others for a moment
 * (`membarrier`), and only then looks whether it still lies here. So whoever goes on behind that has either taken it before, or
 * sees `robbed`: a plain write and a look do. A locked instruction for each wake made two that only talk to each other a
 * tenth slower. */
static __attribute__((noinline)) fiber *soon_ask(sched *s, fiber *f) {
  lock_soon(&s->mu); /* by then the other one knows whether it has it */
  if (atomic_load_explicit(&s->robbed, memory_order_relaxed) == f) f = NULL;
  atomic_store_explicit(&s->robbed, NULL, memory_order_relaxed);
  pthread_mutex_unlock(&s->mu);
  return f;
}
static inline __attribute__((always_inline)) fiber *soon_take(sched *s) {
  fiber *f = soon_of(s);
  if (!f) return NULL;
  if (__builtin_expect(!HALTS, 0)) return atomic_exchange(&s->soon, NULL);
  atomic_store_explicit(&s->soon, NULL, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst); /* the other half is `membarrier` */
  return __builtin_expect(atomic_load_explicit(&s->robbed, memory_order_relaxed) != NULL, 0) ? soon_ask(s, f) : f;
}
static int32_t can_go(const sched *s) { return s->nready + (s->seats ? (soon_of(s) != NULL) + woken_here(s) : 0); }
/* A thread that has its tasks for itself gives all who stand in line a turn before the ring is asked again, as long as they hand
 * something in: with io_uring that is mostly done at once, and costs the less for each the more there are. But `TURNS` at most, since
 * the ring has room for no more. */
static int32_t turns_of(const sched *s) {
#ifdef __linux__
  if (!s->crewed && !s->seats && !RINGLESS(s)) return TURNS;
#endif
  (void)s;
  return TURN;
}
/* Not all of them had one yet, and at least every other turn handed something in: else there is nothing to wait for. */
static int round_goes_on(const sched *s) {
#ifdef __linux__
  if (s->round > 0 && turns_of(s) == TURNS) return 2 * (int64_t)(s->r.tail - s->r.sent) >= s->switches - s->asked;
#endif
  (void)s;
  return 0;
}
static int has_enough(sched *s) { return can_go(s) + (int32_t)ring_ready(&s->r) >= turns_of(s) && s->owed > 0; }
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_move_all;
#define MOVE_ALL() atomic_load_explicit(&g_move_all, memory_order_relaxed)
#else
#define MOVE_ALL() 0
#endif
#ifndef _WIN32
/* Whether a look at an epoll set or a kqueue can be left out (`sched_turn`). A ring shows whether the kernel has something to
 * tell (`ring_quiet`), these do not. So while others can go on they are asked only if somebody waits for a descriptor, and then
 * once in `REST`, or two tasks that talk to each other would pay for a system call each 32 switches. What comes for a
 * descriptor may be seen that much later, but what another thread tells this one is not (`sched_heard`). `now`: the clock, if it
 * was read. */
#define REST 10000 /* ns */
static int ask_rests(sched *s, int64_t wait, int32_t waits, int64_t asked, int64_t *now) {
  int32_t others = can_go(s); /* wherever they lie: with several cores the next one is in the thread's hand */
  return !wait && others && (!waits || (others >= TURN && s->owed > 0) || ((uint64_t)((*now = turns_now()) - asked) < REST && !MOVE_ALL()));
}
#endif
static void sched_posted(sched *s, const fiber *but);
static void sched_heard(sched *s);
/* The kernel is asked after `TURN` turns, which is soon enough while they are short. Where they take long, whoever waits for a time or for a client would
 * wait for that many of them, as long as others compute. `soon_seen` sees that, and then it is asked at each of the next `TURN`, whatever else there is to do, and
 * each of these is measured (`turn_ends`). What comes back: this one was, see `sched_next`.
 * It goes on with that as long as something is owed to the line and somebody there had no turn since (`stood`). When it stopped after `TURN` in any case, the line had no more turns than these before whoever was called for a
 * `Mutex` went in front again: beside two that hand one on and compute for 20 ms with it, 900 that compute for 1 us waited for more than a second (`test_how_late`, `test_held_how_late`). Each turn counts for that, also one
 * in front that was short: else two that only wake each other would have the kernel asked behind each of their turns for ever, once one of these had taken long. */
static __attribute__((noinline)) int sched_turn(sched *s) {
  int32_t n = UNASKED(s);
  if (n <= LONG_TURNS && turn_lasts(s)) n = LONG_TURNS + TURN; /* nobody knew that (`turn_doubted`): this look alone, as behind `turn_begins` */
  if (n > LONG_TURNS) {
    turn_ends(s);
    s->owed = 0;
#ifdef PION_AIO_TESTING
    s->asks_told -= s->enters;
#endif
    sched_ask(s, 0);
#ifdef PION_AIO_TESTING
    s->asks_told += s->enters;
    s->looks_told++;
#endif
    if (n >= LONG_TURNS + TURN && s->owes && s->stood) n = LONG_TURNS + TURN - 1; /* the last one of them is yet to come */
    if (n < LONG_TURNS + TURN) UNASK(s, n);
    if (!s->seats) line_looked(s, n >= LONG_TURNS + TURN); /* else see `sched_next` */
  } else if (round_goes_on(s)) {
    UNASK(s, s->round < TURN ? TURN - s->round : 0);
    s->round -= TURN;
  } else if (can_go(s) < turns_of(s) || s->owed <= 0 || MOVE_ALL()) sched_ask(s, 0);
  return n > LONG_TURNS;
}
static inline __attribute__((always_inline)) int sched_look(sched *s, const int cores) {
  if (cores && atomic_load_explicit(&s->posted, memory_order_relaxed)) sched_posted(s, NULL);
  int32_t n = UNASKED(s) + 1;
  UNASK(s, n);
  return (__builtin_expect(n >= TURN, 0) || MOVE_ALL()) && sched_turn(s);
}
static void is_brief(io_t *io, int32_t yes) {
  if (atomic_load_explicit(&io->brief, memory_order_relaxed) != yes) atomic_store_explicit(&io->brief, yes, memory_order_relaxed);
}
static void sched_share(sched *s);
enum { NOT_ALONG, ALONG, TO_TELL, IS_TOLD }; /* it stays at its thread, which is on that thread's list, and has to be told, or is */
static int fiber_along(fiber *f, io_t **call, int calm);
static void sched_rests(sched *s, int yes);
static void fiber_arrived(sched *s, fiber *f);
/* Every so often, and while it gives some away each time that the ring was asked: only then are there many to choose from. */
#define SHARES(s) ((s)->switches >= SHARED_AT(s) || ((s)->lap.give > 0 && JUST_ASKED(s)) || MOVE_ALL())
/* What follows is the thread's own as long as it has no `seats`: no other one gives it a task or takes one from it. */
static void busy_add(sched *s, int32_t n) {
  if (s->seats) atomic_fetch_add_explicit(&s->busy, n, memory_order_relaxed);
  else atomic_store_explicit(&s->busy, atomic_load_explicit(&s->busy, memory_order_relaxed) + n, memory_order_relaxed);
}
/* The running task is over, and so it is none of those that a round is for (`lap_turn`). Where the others of a held one are is another
 * thread's, and so are its `seats` and its `lap`. */
static void busy_less(const fiber *f) {
  sched *s = t_sched;
  if (!s) { atomic_fetch_sub_explicit(&atomic_load(&f->on)->busy, 1, memory_order_relaxed); return; }
  if (s->seats && f->lap == s->lap.nth) s->lap.tasks--;
  busy_add(s, -1);
}
static void watch_anew(void);
static void here_add(sched *s, fiber *f) {
  if (s->seats) lock_soon(&s->mu);
  f->before = NULL;
  if ((f->behind = s->here)) s->here->before = f;
  s->here = f;
  if (s->seats) pthread_mutex_unlock(&s->mu);
}
static void here_left(sched *s, fiber *f) { /* with its lock */
  if (f->before) f->before->behind = f->behind;
  else s->here = f->behind;
  if (f->behind) f->behind->before = f->before;
}
static void here_drop(sched *s, fiber *f) {
  if (s->seats) lock_soon(&s->mu);
  here_left(s, f);
  if (s->seats) pthread_mutex_unlock(&s->mu);
}
/* It goes on at this thread from now on: what it has counted so far are turns of another one. */
static void moves_in(sched *s, fiber *f) {
  f->nth = 0;
  f->seen = 0;
  f->able = 0;
  f->late = 0;
  here_add(s, f);
}
/* The task gives up its turn for the first time, and from here on a cancel has to find it. One that never does is not on
 * that list: to go there and leave again took a tenth of all that such a task costs. */
static __attribute__((noinline)) void fiber_waits(sched *s, fiber *f) {
  f->waited = 1;
  here_add(s, f);
  is_brief(f->of->io, 0);
}
/* A thread without `seats` calls `stall_watch` where its tasks begin to go on: with the first one that it gets, and behind each sleep. */
static void tasks_go_on(sched *s) {
  atomic_store(&s->asleep, 0); /* it is by now, but only so `soon_seen` sees that, and the tasks, or this thread that nobody looks */
  watch_anew();
}
/* It has something to do again. */
static void rest_over(sched *s) {
  atomic_store_explicit(&s->rested, (uint32_t)s->switches, memory_order_relaxed);
  atomic_store_explicit(&s->paused, 1, memory_order_relaxed);
}
/* Until somebody stands in line. The first one there goes on at once, though some may have come into a ring before it: others get at these meanwhile, and at nobody in line. */
static __attribute__((noinline)) void ready_await(sched *s) {
  for (; !s->ready; crew_take(s))
    if (!s->nready) sched_ask(s, FOREVER);
  if (s->seats) { woken_behind(s, 1); return; }
  rest_over(s);
  if (atomic_load_explicit(&s->busy, memory_order_relaxed)) tasks_go_on(s);
}
/* The same for one that the running task wakes, but it goes on as soon as that one stops, in front of all others: what it is
 * told of is still at hand, and a task that has begun gets done before the next one begins, which would only take its place in
 * the same queue and a stack for it. Those that wake each other would keep all others out like that, so at most so many go in
 * front for each turn that somebody has from the queue: of `n` that can go on each has its own within `n * (IN_A_ROW + 1)`
 * switches. They are fewer where that would take long (`row_look`). With `seats` most of them lie in a ring, and `sched_next` says
 * which go in front. */
#ifndef IN_A_ROW
#define IN_A_ROW TURN
#endif
/* `f` goes on next, and for `sched_share` that is one more turn if it stood in the queue. Whoever goes in front of that has none: two
 * that only talk to each other do so thousands of times while everybody else waits for one, and a thread that has them would
 * seem to be through with all its tasks at once. Nor has one that goes in front out of the ring of a seat (`woken_next`). */
static inline __attribute__((always_inline)) void lap_turn(sched *s, fiber *f) {
  if (f->led && !s->crewed) return;
  s->lap.ran++;
  if (!s->lap.waits && can_go(s)) s->lap.waits = 1;
  if (f->lap != s->lap.nth) { f->lap = s->lap.nth; s->lap.tasks++; }
}
PLAINLY void fiber_some(sched *s, int over, const int cores) { /* `cores`: the thread has `seats` */
  if (cores && s->since) pace_of(s);
  if (!s->cur->waited && s->cur->of && !over) fiber_waits(s, s->cur); /* before the ring is asked: it may tell of a cancel */
  const int are_long = sched_look(s, cores);
  fiber *f = NULL;
  if (cores) {
    if (SHARES(s)) sched_share(s);
    f = s->nled < IN_A_ROW && !are_long ? soon_take(s) : NULL; /* while turns take long `sched_next` looks at each */
    if (f) {
      s->nled++;
      if (s->owed > 0) s->owed--;
      if (over) stack_put(s, s->cur->stack);
      fiber_go(s, f, over, 1);
      return;
    }
    f = sched_next(s, are_long);
  }
  if (!f && !s->ready) {
    if (!cores) crew_take(s);
    if (!s->nready && (over || (cores && may_loose(s->cur)))) {
      if (cores) sched_rests(s, 1); /* first: from there on whoever wakes the one that stops here may leave it to this thread */
      if (over) stack_put(s, s->cur->stack);
      stack_enter(&s->idler, s->idler.stack);
      fiber_go(s, &s->idler, over, cores);
      return;
    }
    if (cores) {
      if (!s->nready) {
        int64_t from = s->talks ? now_ns() : 0;
        if (!atomic_load_explicit(&s->rests, memory_order_relaxed)) sched_rests(s, 1);
        do sched_idle(s); while (!s->nready && !(f = sched_next(s, ARE_LONG(s))) && !s->nready); /* what has not begun it puts into the line */
        sched_busy(s);
        if (from) s->slept += turns_now() - by_turns(from);
      }
      if (atomic_load_explicit(&s->rests, memory_order_relaxed)) sched_rests(s, 0); /* before one of a crew is `ready`: from there on nobody may come into line */
    }
    if (!f && (cores || !s->ready)) ready_await(s);
  }
  if (cores && atomic_load_explicit(&s->rests, memory_order_relaxed)) sched_rests(s, 0);
  for (;;) {
    if (!f) f = ready_take(s, cores);
    if (s->owed > 0) s->owed--;
    if (!f->run) break;
    if (f->ahead) s->nahead--;
    else if (cores) s->nnew -= f->brought;
    if (over) { /* nothing of this stack is needed any more, so there is nothing to switch */
      fiber *me = s->cur;
      stack_lend(f, me->stack);
      s->cur = f;
      if (cores) { lap_turn(s, f); counts_of(s, f); fp_of(s, f); f->nth = s->lap.nth; }
      SWITCHED(s);
      t_task = f->t;
      t_group = f->g;
      return;
    }
    stack *k = stack_get(s);
    if (k) {
      stack_lend(f, k);
      stack_enter(f, k);
      break;
    }
    f->next = NULL; /* it waits for another one to end */
    if (s->starved) s->starved_last->next = f;
    else s->starved = f;
    s->starved_last = f;
    if (!atomic_fetch_add(&g_starved, 1)) stacks_lack();
    if (f->ahead) s->nahead++;
    else if (cores) s->nnew += f->brought;
    /* A woken task already has a stack. If we wait only for the ready queue, we can keep
     * retrying the new tasks forever without running the one that could give a stack back.
     * There is none in the hand: `sched_next` took it out before this loop, and no task has run since. */
    f = cores && woken_here(s) ? sched_next(s, ARE_LONG(s)) : NULL;
    if (!f) ready_await(s);
  }
  if (over) stack_put(s, s->cur->stack); /* still in use, but nobody takes it before `fiber_go` is through */
  if (cores) lap_turn(s, f);
  fiber_go(s, f, over | (s->cur == &s->idler), cores); /* that one keeps nothing either */
}
/* The thread without `seats` has a way of its own, or it would pay for all that only several cores need. */
static __attribute__((noinline)) PLAIN void fiber_other(sched *s, int over) { fiber_some(s, over, 1); }
static __attribute__((noinline)) PLAIN void fiber_alone(sched *s) { fiber_some(s, 0, 0); }
static __attribute__((noinline)) PLAIN void fiber_ends(sched *s) { fiber_some(s, 1, 0); }
/* The running one stops here until somebody calls `fiber_ready` for it. Whom it woke last goes on, if nothing else is due: that is
 * the way of two who only talk to each other. */
static PLAIN void fiber_next(sched *s, int over) {
  fiber *f;
  if (!s->seats) {
    if (over) fiber_ends(s);
    else fiber_alone(s);
    return;
  }
  if (!soon_of(s) || over || s->since || !s->cur->waited || s->nled >= IN_A_ROW || UNASKED(s) + 1 >= TURN || s->switches >= SHARED_AT(s) || s->lap.give > 0 || MOVE_ALL() ||
      !(f = soon_take(s))) {
    fiber_other(s, over);
    return;
  }
  s->nled++;
  UNASK(s, UNASKED(s) + 1);
  if (s->owed > 0) s->owed--;
  fiber_go(s, f, 0, 1);
}
static AWAY sched *checked_off(sched *s, fiber *me);
static inline __attribute__((always_inline)) void fiber_park(sched *s) {
  if (__builtin_expect(s->cur->checked > CHECK_TURN, 0)) s = checked_off(s, s->cur);
  if (s->seats) fiber_next(s, 0);
  else fiber_alone(s);
}
#ifdef HELD
/* The others wait for whatever a bound task computes, sleeps or does in a library of its own behind a call that asks the system first (TRIES), the last place where it
 * could have let them go: until its next such call, or until its turn is over. Such a stretch is as long as it likes, and one that makes a single call in each turn
 * learns of it only behind that. So each is timed, also one behind which nobody waited since they had left before: what the task does is the same. But not what it really
 * waits, for the system or for another one, without them.
 *
 * For each KEPT_FOR of a long one so many of its next turns give the others away at such a call, whether they can go on just now or not: at most `TURN`, so that takes no
 * more than a quarter of what it spares them. Each turn without a long one takes one off, but for those in which it has really waited: these tell nothing. By a count, not by
 * the last stretch alone, or one that takes a long one and a short one by turns would be wrong each time.
 *
 * One of which nobody knew, since its task had no such turns left, counts for the whole thread as well (`gives_first`): all that have just begun may do the
 * same, or all may begin with it at once, and whoever sleeps here would wait for one stretch of each. There whoever has a short turn takes one off. One that was known tells the
 * thread nothing, or a single task with long ones would have all others give their thread away for good. */
#define KEPT_FOR 200000 /* ns, four times what it takes to give them away for the shortest one that counts */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_stretch_at; /* the clock for these stands there; 0: it goes */
static int64_t stretch_now(void) { int64_t at = atomic_load(&g_stretch_at); return at ? at : now_ns(); }
#else
#define stretch_now now_ns
#endif
static void stretch_ends(fiber *me, int64_t now) { /* with TIMED */
  int64_t n = (now - me->tried) / KEPT_FOR;
  if (n <= 0) return;
  if (n > TURN) n = TURN;
  sched *s = atomic_load_explicit(&me->on, memory_order_relaxed); /* where the others are, also if it goes on without them */
  if (!me->gives && atomic_load_explicit(&s->gives_first, memory_order_relaxed) < n) atomic_store_explicit(&s->gives_first, (int32_t)n, memory_order_relaxed);
  if (me->gives < n) me->gives = (uint16_t)n;
  me->checked |= LASTED;
}
static void stretch_begins(fiber *me, int64_t now) {
  if (me->checked & TIMED) stretch_ends(me, now);
  me->checked |= TIMED;
  me->tried = now;
}
/* A turn is over in which it was TIMED or LASTED. */
static AWAY void turn_judged(fiber *me) {
  if (me->checked & TIMED) stretch_ends(me, stretch_now());
  if (!(me->checked & LASTED)) {
    sched *s = atomic_load_explicit(&me->on, memory_order_relaxed);
    const int32_t n = atomic_load_explicit(&s->gives_first, memory_order_relaxed);
    if (n > 0) atomic_store_explicit(&s->gives_first, n - 1, memory_order_relaxed);
    if (me->gives) me->gives--;
  }
  me->checked &= (uint8_t)~(TIMED | LASTED);
}
/* It gives the others away, and goes on. 1: they have to stay. That is none of its own time: whoever is called for them mostly has the processor first. */
static AWAY int gives_on(fiber *me, int64_t now) {
  if (me->checked & TIMED) stretch_ends(me, now);
  const int stay = helm_give();
  gap(35);
  if (me->checked & TIMED) me->tried = stretch_now();
  return stay;
}
/* The same before it really waits, or it is about to do that without them. */
static AWAY int gives_to_wait(void) {
  fiber *me = t_sched ? t_sched->cur : t_helm.held;
  if (me->checked & TIMED) stretch_ends(me, stretch_now());
  me->checked = (uint8_t)((me->checked & ~TIMED) | LASTED);
  return t_sched && helm_give();
}
/* The running task is bound to this thread, and others want to go first. With it among them nobody could take them over from the next one that
 * holds up this thread. So it keeps its turn (1): soon it waits, and gives them away before that, or it is held up itself. But where it `spins` it
 * may wait for one of them. So they get another thread from here once that lasts as long as it takes to hand them over, and this one has none
 * any more. 0: they cannot leave, or the system has no thread for them. Then they do go first. `now`: when this call began, or 0. */
#define SPINS_FOR 50000 /* ns */
static int spins_on(sched *s, int64_t now) { /* 0: that is its first such call in this turn */
  if (s->spun_at == (uint32_t)s->switches) return 1;
  s->spun_at = (uint32_t)s->switches;
  s->spun_since = s->spun_asked = now;
  return 0;
}
static AWAY int keeps_turn(sched *s, int spins, int64_t now) {
  if (!may_part(s)) return 0;
  if (!spins) return 1;
  if (!now) now = stretch_now();
  if (!spins_on(s, now) || now - s->spun_since < SPINS_FOR) return 1;
  return !gives_on(s->cur, now);
}
#endif
/* Whether another one can go on here. Which one is asked once this one stops: what lies in the ring stays there until then, but for one in `line_begins`. */
static inline __attribute__((always_inline)) int others_can(sched *s) {
  sched_look(s, s->seats != NULL);
  return can_go(s) || (s->seats && fresh_begin(s));
}
static inline __attribute__((always_inline)) void others_first(sched *s, int asked, int more) { /* `more`: it goes on with something else behind that, see `lap.more` */
  if (s->seats) { s->lap.more |= more; line_begins(s); }
  s->cur->asked = asked;
  fiber_ready(s->cur);
  fiber_park(s);
}
static void turn_for(int asked, int spins) {
  sched *s = t_sched;
  if (!others_can(s)) return;
#ifdef HELD
  if (is_bound(s) && keeps_turn(s, spins, 0)) return;
#else
  (void)spins;
#endif
  others_first(s, asked, spins);
}
/* Lets the others go first. Whatever may go round without waiting calls it. */
static void fiber_turn(void) { turn_for(1, 0); }
/* The same at the end of a call that never waits, so a program may go round with it alone (`io.check`, `sleep(0)`, `try_recv`): behind this the thread
 * may have no tasks any more, see `keeps_turn`. And only here it is known that the task goes on with something else. In front of a call that may wait it
 * may have nothing left to do, as a server without a ring, which lets the others go first before each receive. */
static void fiber_turn_spin(void) { turn_for(1, 1); }
/* The same where one of the runtime's own calls does not wait and found nothing: not in the middle of a release (`in_release`). */
static void fiber_turn_vain(void) { if (!in_release()) fiber_turn_spin(); }
#ifdef HELD
/* The same as a call begins that asks the system first (TRIES), for one that is bound: it may have a lock for long, and compute for as long as it likes
 * before each such call. No turn is over meanwhile, so whoever waits for the kernel or a time would be heard of only once in `TURN` calls. So this
 * looks for them by the clock. But where it is known to compute for long it does not even begin with that (`fiber.gives`), whether they can go on or not. */
static AWAY void fiber_turn_tries(void) {
  sched *s = t_sched;
  fiber *me = s->cur;
  const int64_t now = stretch_now();
  stretch_begins(me, now);
  if ((me->gives || atomic_load_explicit(&s->gives_first, memory_order_relaxed)) && may_part(s) && !gives_on(me, now)) return;
  if (spins_on(s, now) && now - s->spun_asked >= SPINS_FOR) {
    s->spun_asked = now;
    if (UNASKED(s) < TURN) UNASK(s, TURN);
  }
  gap(34);
  if (!others_can(s) || (is_bound(s) && keeps_turn(s, 1, now))) return; /* by one look at the clock: the first call keeps its turn, however long the system holds it up in here */
  others_first(s, 1, 0);
  stretch_begins(me, stretch_now());
}
#endif
/* The same with something left to do that it has begun: the rest of an answer, or what came of a file. */
static void fiber_turn_amid(void) { turn_for(0, 0); }
/* An answer goes at once. The others went first for the question that it belongs to (`fiber_recv`), and go first again before the next one. When they did
 * before the answer too, each request took two turns, and where thousands stand in line all that the second one needs came from memory once more: with 5000
 * connections a server answered a fifth less on one processor and an eighth less on two.
 *
 * But where several tasks work for one connection, whoever lets the others go first before it sends gets more out with each call. They stand in line behind
 * it with what they have by then, and all of that goes together (`pion_aio_send.h`). Or they leave it for the one that sends for all of them, and that one
 * finds the more there the next time. When each message went at once instead, half to a tenth as much got done. So an answer is only the first thing that a
 * task sends in the very turn in which something came for it, and only where it has the connection to itself. Who waited for another task meanwhile is in a
 * later turn: that one may not be the last that has something to send. And once a second task has received or sent on a connection nothing goes at once there
 * any more, for as long as it is open. So whatever a program does, that is one call more at most for each receive that brought something.
 *
 * `slot.user`: 0, or the one task that has used the connection so far, by where its record lies, or SEVERAL. The next task gets the record of one that is
 * over, so those that come one after the other count as one. If two come at the same moment one of them may be overlooked, until the next time. What a batch
 * does there, or a receive that does not wait, is not seen. */
enum { SEVERAL = 2 };
static int has_to_itself(slot *s, const fiber *me) { /* `me` has received something there, or is about to send: whether nobody else ever did */
  const uint32_t was = atomic_load_explicit(&s->user, memory_order_relaxed), is = (uint32_t)((uintptr_t)me >> 3) | 1;
  if (was != is && was != SEVERAL) atomic_store_explicit(&s->user, was ? SEVERAL : is, memory_order_relaxed);
  return !was || was == is;
}
static uint64_t this_turn(const sched *s);
static uint32_t turn_at(const fiber *me) { return (uint32_t)this_turn(atomic_load_explicit(&me->on, memory_order_relaxed)); }
static void is_asked(slot *s, fiber *me) { /* it has received something there */
  has_to_itself(s, me);
  me->owes = 1;
  me->owes_at = turn_at(me);
}
static int is_answer(slot *s, fiber *me) { /* what it is about to send there */
  const int alone = has_to_itself(s, me), owes = me->owes && me->owes_at == turn_at(me);
  me->owes = 0;
  return alone && owes;
}
static void fiber_turn_send(slot *s) { /* before a send that does not wait for the kernel in here */
  if (!is_answer(s, t_sched->cur)) fiber_turn_amid();
}
/* And a new task does not let the others go first for what it receives first: it stood in line behind them to begin. */
static int takes_first(fiber *me) {
  const int first = !me->waited && !me->took;
  me->took = 1;
  return first;
}
/* Around each client that a task takes. With many it would never wait, but if it let the others go first before each one, with
 * a crowd every client would wait for a turn of all that are in already. So as many may come in one turn as may be started in
 * one, and with crews `DOOR`, since the next turn of the `doors` is never far. */
static fiber *door_open(void) {
  sched *s = t_sched;
  fiber *me = s->cur;
  me->door = 1;
  if (s->door == s->switches && s->let_in >= (s->crewed ? DOOR : AHEAD)) fiber_turn();
  return me;
}
static AWAY void door_shut(fiber *me) { /* behind the wait for a client */
  sched *s = t_sched;
  me->door = 0; /* wherever it is now: with it left, it would stand at the door once it comes back to the others */
  if (!s) return; /* it was bound, and gave the others away for that */
  if (s->door != s->switches) { s->door = s->switches; s->let_in = 0; }
  s->let_in++;
}
/* It waits for what comes to `s`. That is something new to do, unless this side asked for it, or it is what a task waits for
 * first: whoever came to it has waited at the door already. */
static void fiber_asked(fiber *me, const slot *s) { me->asked = !s || !me->waited ? 0 : s->ours ? ANSWER : QUESTION; }
static void op_cancel(fiber *f);
/* With the thread's `mu` where the task may be taken along (`fiber_along`): one of the two has it. From here on it stays, since
 * whoever woke it as well may be about to tell this thread. */
static void fiber_cancel(fiber *f) {
  if (!f->in_ring || f->firm) return;
  f->roams = 0;
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  op_cancel(f);
}
static void fiber_resume(fiber *f) {
  if (f->in_ring) op_cancel(f); /* it only waits for the time there */
  else fiber_ready(f);
}
static inline __attribute__((always_inline)) void fiber_first(sched *s, fiber *f) {
  fiber *last = s->ready ? s->ready_last : NULL;
  if (f->queued) return;
  if (!last && s->crewed) { crew_first(s, f); return; }
  fiber_resume(f);
  if (!last || s->nled >= IN_A_ROW) return;
  s->nled++;
  f->led = 1;
  last->next = NULL;
  s->ready_last = last;
  f->next = s->ready;
  s->ready = f;
  s->place--;
}
/* The same for one that others wait for, too. Where nobody goes in front any more (`fewer`) it still does behind each turn of the line, so here it
 * goes behind the next one there if that turn is to come yet. */
static void fiber_soon(sched *s, fiber *f) {
  if (f->queued) return;
  f->called = s->ncalled++;
  uint32_t place;
  fiber *next = s->ready ? line_unled(s, &place) : NULL, *last = s->ready_last;
  if (s->crewed || !next || s->nled < IN_A_ROW) { fiber_first(s, f); return; }
  if (!s->cur->led && s->ready == next) { s->nled = IN_A_ROW - 1; fiber_first(s, f); return; }
  fiber_resume(f); /* to the end, and from there */
  last->next = NULL;
  s->ready_last = last;
  line_behind(s, next, place, f);
}
#ifdef _WIN32
static void sched_poke(sched *s);
#else
#define sched_poke(s) poke((s)->wake_fd)
#endif
static int fiber_list(sched *s, fiber *f) { /* 1: the caller has to tell that thread, and then takes back `posting` */
  atomic_fetch_add(&s->posting, 1); /* once it is on the list that thread may go on, and be over, before it was woken */
  fiber *had = atomic_load(&s->posted);
  do f->posted = had; while (!atomic_compare_exchange_weak(&s->posted, &had, f));
  if (had) atomic_fetch_sub(&s->posting, 1); /* whoever came first does it, and the thread takes them all */
  return !had;
}
static void fiber_told(sched *s) {
#ifdef PION_AIO_TESTING
  has_none(); /* or whoever needs that lock meanwhile sleeps and is woken too */
  if (atomic_load(&g_post_gap)) pause_us(atomic_load(&g_post_gap));
#endif
  sched_poke(s);
  atomic_fetch_sub(&s->posting, 1);
}
static void fiber_post(sched *s, fiber *f) {
  if (fiber_list(s, f)) fiber_told(s);
}
/* Whoever wakes one this way does it once for each time that one stops, see `parked`. What comes back is for `seats_told`,
 * once no lock is held; never for one that waits with `fiber_park` or `fiber_sleep`, since that one stays. */
static io_t *fiber_wake(fiber *f) {
  sched *s = f->on;
  io_t *call = NULL;
  switch (fiber_along(f, &call, 0)) {
  case NOT_ALONG:
    if (s == t_sched) fiber_resume(f);
    else fiber_post(s, f);
    break;
  case TO_TELL: fiber_told(s);
  }
  return call;
}
/* The same with the Io's lock held, for one that waits with `fiber_park`: that thread is to be told once the lock is free, see
 * `to_tell`. */
static sched *fiber_waited(fiber *f) {
  sched *s = f->on;
  if (s != t_sched) return fiber_list(s, f) ? s : NULL;
  fiber_resume(f);
  return NULL;
}
static void posted_lay(sched *s, fiber *f);
static void sched_posted(sched *s, const fiber *but) {
  for (fiber *f = atomic_exchange(&s->posted, NULL), *next; f; f = next) {
    next = f->posted;
    if (f->moves) fiber_arrived(s, f);
    if (f == but) continue;
    if (s->seats && atomic_load_explicit(&f->loose, memory_order_relaxed) && (next || can_go(s) || !atomic_load_explicit(&s->rests, memory_order_relaxed)))
      posted_lay(s, f);
    else if (f->awaited) fiber_soon(s, f);
    else fiber_resume(f); /* with nothing else to do its thread comes to it at once */
  }
}
static void sched_tell(sched *s) {
  atomic_store(&s->told, 1);
  sched_poke(s);
}
/* Whether what `f` waits for is to end since its task was canceled. */
static int is_told(const sched *s, const fiber *f) {
  task *t = f == &s->first ? s->outer : f->of;
  return t && (atomic_load(&t->cancel) == 1 || atomic_load(&t->io->closing));
}
/* Called by whoever cancels, with the Io's lock held. */
static void fiber_tell(task *t) {
  if (t->inner) sched_tell(t->inner);
  if (!t->fib) return;
  sched *s = t->fib->on;
  if (s == t_sched) {
    POST_GAP();
    lock_soon(&s->mu);
    if (atomic_load(&t->fib->on) == s) fiber_cancel(t->fib); /* else somebody woke it and took it along */
    pthread_mutex_unlock(&s->mu);
  } else sched_tell(s);
}
/* A signal came for this thread's ring. */
static void sched_heard(sched *s) {
  sched_posted(s, NULL);
  gap(24);
  if (!atomic_exchange(&s->told, 0)) return;
  if (is_told(s, &s->first)) fiber_cancel(&s->first);
  lock_soon(&s->mu);
  for (fiber *f = s->here; f; f = f->behind)
    if (f->in_ring && is_told(s, f)) fiber_cancel(f);
  pthread_mutex_unlock(&s->mu);
}
#if defined(PION_AIO_TESTING) && !defined(__linux__)
static void (*_Atomic g_on_full)(void); /* as if the ring had no room left right now */
void pion_aio_test_on_full(void (*f)(void)) { atomic_store(&g_on_full, f); }
#endif
/* What a file does at once, see `file_at_once`. */
#define WRITE_LONG 1000000 /* ns */
#define WRITE_SMALL (64 << 10)
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_at_once, g_slow_write, g_waited; /* so many went without the ring; how long one takes, in ms */
#define AT_ONCE() atomic_fetch_add(&g_at_once, 1)
static _Atomic int32_t g_waits_first;
#define WAITS_FIRST() atomic_fetch_add(&g_waits_first, 1)
int32_t pion_aio_test_waits_first(void); /* so many receives since the last call waited before anybody looked whether something was there */
int32_t pion_aio_test_waits_first(void) { return atomic_exchange(&g_waits_first, 0); }
#define SLOW_WRITE(kind) ((kind) == PION_AIO_WRITE ? atomic_load(&g_slow_write) : 0) /* a read is done as ever */
#define WAITED(is) (atomic_load(&g_waited) ? atomic_load(&g_waited) > 0 : (is))
int32_t pion_aio_test_switches(void);
int32_t pion_aio_test_switches(void) {
  CALL(WAITS);
  return (int32_t)t_sched->switches;
}
int32_t pion_aio_test_ready(void); /* and how many can go on */
int32_t pion_aio_test_ready(void) {
  CALL(WAITS);
  return t_sched->nready;
}
int32_t pion_aio_test_posted(void); /* and whether others woke one that it has not seen yet */
int32_t pion_aio_test_posted(void) { return atomic_load(&t_sched->posted) != NULL; }
/* As if the current task came from a guest with these controls. The idler must leave them alone. */
int32_t pion_aio_test_guest_fp(void);
int32_t pion_aio_test_guest_fp(void) {
  CALL(WAITS);
  sched *s = t_sched;
  uint64_t before = fp_now();
  s->fp = s->cur->fp = before;
  fp_of(s, &s->idler);
  return s->fp == before && fp_now() == before;
}
/* How often the kernel was asked, and whether it shows when that is worth it. Without the times that `stall_watch` told the thread to: it does where the system
 * let no thread run for a while, and so only the machine would be counted. */
int32_t pion_aio_test_asks(int32_t *shown);
int32_t pion_aio_test_asks(int32_t *shown) {
  CALL(WAITS);
#ifdef __linux__
  *shown = t_sched->r.shown != NULL;
#else
  *shown = 0;
#endif
  return (int32_t)(t_sched->enters - t_sched->asks_told); /* without its number */
}
/* How often this thread looked because it was told that its turns take long, since this was called last. With `now` it is told so, as by `soon_seen`. */
int32_t pion_aio_test_long(int32_t now);
int32_t pion_aio_test_long(int32_t now) {
  CALL(WAITS);
  int32_t n = t_sched->looks_told;
  t_sched->looks_told = 0;
  if (now) { SHARE_AT(t_sched, 0); UNASK(t_sched, LONG_TURNS); }
  return n;
}
/* Whether this thread had nothing to do for a while since this was called last, as far as `soon_seen` knows. */
int32_t pion_aio_test_paused(void);
int32_t pion_aio_test_paused(void) {
  CALL(WAITS);
  return atomic_exchange(&t_sched->paused, 0);
}
/* As `soon_seen` looks at it, for a test with a clock of its own: it is told so where it had fewer than 64 turns since `had`. What comes back: as many as it had now. Whoever computes just then may
 * have a lock, and would give its thread away in a call that may wait. */
int32_t pion_aio_test_seen(int32_t had);
int32_t pion_aio_test_seen(int32_t had) {
  CALL_HERE();
  const int32_t now = (int32_t)t_sched->switches;
  if (now - had < 64) { SHARE_AT(t_sched, 0); UNASK(t_sched, LONG_TURNS); }
  return now;
}
/* And how many turns it measured since it had to doubt that they are quick (`doubts`). */
int32_t pion_aio_test_doubted(void);
int32_t pion_aio_test_doubted(void) {
  CALL(WAITS);
  int32_t n = t_sched->doubted;
  t_sched->doubted = 0;
  return n;
}
/* How many since it was asked last. From now on a write sleeps for `slow` ms, or below 0 it is busy for 2, and that is all it
 * does: a real one may wait for the disk besides, however small, while others have theirs written there. Whether it waited is
 * said by `waited`, above 0 that it did and below that it worked; 0 asks the system, which a machine with too much to do blurs. */
int32_t pion_aio_test_at_once(int32_t slow, int32_t waited);
int32_t pion_aio_test_at_once(int32_t slow, int32_t waited) {
  CALL(WAITS);
  atomic_store(&g_slow_write, slow);
  atomic_store(&g_waited, waited);
  t_sched->write_rest = t_sched->write_watch = 0;
  return atomic_exchange(&g_at_once, 0);
}
#else
#define AT_ONCE() ((void)0)
#define WAITS_FIRST() ((void)0)
#define SLOW_WRITE(kind) 0
#define WAITED(is) (is)
#endif
#include "pion_aio_fiber_timers.h"
#ifndef _WIN32
/* The thread can wait for nothing any more, and nobody could be told to go on. */
static _Noreturn void wait_failed(const char *what, int err) {
  char line[200];
  snprintf(line, sizeof line, "aio: %s failed: %s\n", what, strerror(err));
  say_last(line);
}
#endif
/* As `pread`, `pwrite` and `fsync` answer, or -errno: on one of the threads of the `Io`, or right here once the others of this thread are elsewhere. */
static int32_t file_elsewhere(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at);
#ifndef _WIN32
/* Can be read once something came for the batch: its ring, epoll set or kqueue, or with `Threads` what those that work for it ring. */
static int batch_fd(const batch *b) {
#ifdef __linux__
  if (on_ring(b->io)) return b->r.fd;
#endif
  return b->ep >= 0 ? b->ep : b->wake_fd;
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_batch_fd(int64_t h) { return batch_fd(slot_at(h)->p); }
#endif
#endif
/* What each of the three rings has: `ring_ask`, `op_cancel`, `fiber_sleep` until a time, `fiber_poll` until something can be
 * read or written (0 or an error; `fd` is of the handle of `of`, whose close ends it too), `fiber_file`. */
#ifdef __APPLE__
#include "pion_aio_fiber_kqueue.h"
#elif defined(_WIN32)
#include "pion_aio_fiber_afd.h"
#else
#include "pion_aio_fiber_uring.h"
#include "pion_aio_fiber_epoll.h"
#endif

/* Why a wait ended that brought nothing: 0, it has to be tried again. */
static AWAY int32_t fiber_why(int32_t res, slot *s, io_t *io, task *t, int64_t deadline) {
  if (take_cancel(t)) return CANCELED;
  if (s ? is_closing(s) : io && atomic_load(&io->closing)) return CLOSED;
  if (t && atomic_load(&t->io->closing)) return CLOSED;
  if (deadline != FOREVER && now_ns() >= deadline) return TIMED_OUT;
  return res == -ECANCELED || res == -EINTR || res == -EAGAIN || res == -ETIME ? 0 : res;
}
static int32_t fiber_wait_fd(int fd, short events, slot *s, io_t *io, task *t, int64_t deadline) {
  fiber *me = t_sched->cur;
  for (;;) {
    int32_t e = fiber_why(0, s, io, t, FOREVER);
    if (e) return e;
    if (events & POLLIN) fiber_asked(me, s);
    int32_t r = fd < 0 ? fiber_sleep(deadline) : fiber_poll(fd, events, s, deadline);
    if (r >= 0) return s && is_closing(s) ? CLOSED : 0;
    if ((e = fiber_why(r, s, io, t, deadline))) return e;
#ifdef __linux__ /* it may have come meanwhile, and an epoll set does not tell of it again */
    if (fd >= 0 && poll(&(struct pollfd){.fd = fd, .events = events}, 1, 0) > 0) return s && is_closing(s) ? CLOSED : 0;
#endif
  }
}
/* Behind a wait that may come back on another thread. */
static AWAY int32_t recv_away(slot *s, uint8_t *p, int32_t len) { return recv_now(s, p, len); }
/* Without a ring a task tries at once, but the others go first, unless they just did (`at_once`): 0. */
static AWAY int32_t turn_away(int asked, int at_once) {
#ifdef __linux__
  t_sched->set.tried = 1;
#endif
  if (!at_once) turn_for(asked, 0);
  return 0;
}
/* A set tells only of what is new. And in the child of a `fork` nothing may stay with a ring at a socket that the parent has, too:
 * the child's `close` would not end it (`bell_in`). */
static int tries_first(fiber *me, const slot *s) {
  (void)me; /* where nothing has a ring */
  return RINGLESS(atomic_load(&me->on)) || s->shared;
}
static int32_t fiber_recv(slot *s, task *t, uint8_t *p, int32_t len, int64_t deadline) {
  fiber *me = t_sched->cur;
  if (take_cancel(t)) return CANCELED; /* behind a wait `fiber_why` asks for that */
  fiber_asked(me, s);
  for (int32_t n = 0, e, asked = me->asked;; me->asked = (int8_t)asked) {
    me->roams = 1;
#ifdef __linux__
    const sched *on = atomic_load(&me->on);
    if (!s->shared && (!on->far || (takes_at_once(on, me) && !RINGLESS(on))))
      n = fiber_op(IORING_OP_RECV, s->fd, (uint64_t)(uintptr_t)p, (uint32_t)len, 0, 0, s, deadline);
    else
#endif
    { /* the kernel only waits, and it is read when its turn has come */
      WAITS_FIRST();
      n = tries_first(me, s) && n != -EAGAIN ? turn_away(asked, takes_first(me)) : fiber_poll(s->fd, POLLIN, s, deadline);
      if (n >= 0) n = is_closing(s) ? 0 : recv_away(s, p, len);
    }
    me->roams = 0;
#ifdef __linux__
    if (me->late) {
      me->late = 0;
      if (n > 0) setsockopt(s->fd, IPPROTO_TCP, TCP_QUICKACK, &(int){0}, sizeof(int));
    }
#endif
    if (n > 0) {
      if (asked == QUESTION) worth_got();
      is_asked(s, me);
      return n;
    }
    if (n == 0) return is_closing(s) ? CLOSED : 0;
    if ((e = fiber_why(n, s, NULL, t, deadline))) return e;
  }
}
#ifdef __linux__
/* Fast nonblocking send for small frames on an uncontended multi-core io_uring socket
 * (`s->seats != NULL && slot.line == LINE_ONE`). Single-core stays unchanged; contended sockets
 * keep `pion_aio_send.h`'s gather() batching, and busy schedulers keep `io_uring` SQE batching.
 * Checks by clock every SPINS_FOR (50 us) so compute + small-send loops cannot starve neighbors. */
#define FAST_SEND_MAX 1500
static AWAY int fast_send_tries(void) {
  sched *s = t_sched;
  if (!s->seats) return 0;
#ifdef HELD
  const int64_t now = stretch_now();
  if (spins_on(s, now) && now - s->spun_asked >= SPINS_FOR) {
    s->spun_asked = now;
    if (UNASKED(s) < TURN) UNASK(s, TURN);
  }
#endif
  return !others_can(s);
}
static AWAY int32_t send_away(int fd, const uint8_t *p, int32_t len) {
  ssize_t n;
  do n = send(fd, p, (size_t)len, SEND_FLAGS);
  while (n < 0 && errno == EINTR);
  return n < 0 ? -errno : (int32_t)n;
}
static int32_t fiber_send(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline, int32_t *done) {
  fiber *me = t_sched->cur;
  *done = 0;
  if (take_cancel(t)) return CANCELED; /* behind a wait `fiber_why` asks for that */
  for (int32_t n = 0, e; *done < len;) {
    if (!tries_first(me, s) && len - *done <= FAST_SEND_MAX && atomic_load_explicit(&s->line, memory_order_relaxed) == LINE_ONE) {
      const int tries = fast_send_tries();
      if (tries) {
        if (is_closing(s)) return CLOSED;
        n = send_away(s->fd, p + *done, len - *done);
        if (n > 0 && (*done += n) == len) return 0;
        if (n < 0 && n != -EAGAIN) {
          if ((e = fiber_why(n, s, NULL, t, deadline))) return e;
          continue;
        }
      }
      /* It may have asked the ring for that, and then this thread has heard what others told it: a cancel for the wait that begins here would be lost. */
      if (take_cancel(t)) return CANCELED;
      if (is_closing(s)) return CLOSED;
      if (tries && deadline != FOREVER && now_ns() >= deadline) return TIMED_OUT;
    }
    me->roams = 1;
    if (!tries_first(me, s))
      n = fiber_op(IORING_OP_SEND, s->fd, (uint64_t)(uintptr_t)(p + *done), (uint32_t)(len - *done), 0, MSG_NOSIGNAL, s, deadline);
    else {
      n = n == -EAGAIN ? fiber_poll(s->fd, POLLOUT, s, deadline) : turn_away(0, is_answer(s, me));
      if (n >= 0) n = is_closing(s) ? 0 : send_away(s->fd, p + *done, len - *done);
    }
    me->roams = 0;
    if (n > 0 && (*done += n) == len) break;
    if ((e = fiber_why(n < 0 ? n : 0, s, NULL, t, deadline))) return e;
  }
  return 0;
}
#endif
#ifndef _WIN32
/* Until something came for the batch, the time is over or the task was canceled: the caller looks which. With no room for what the task waits with
 * (memory, or a place in the epoll set) it looks each millisecond: the `close` of a batch has to wait for what is under way. Any other error is for the
 * program, since nobody would ever tell of this batch. */
static int32_t fiber_until(batch *b, int64_t deadline) {
  sched *s = t_sched; /* a batch keeps its task at this one */
  s->batches++;
  int32_t r = fiber_poll(batch_fd(b), POLLIN, slot_at(b->self), deadline);
  s->batches--;
  if (r == -ENOMEM || r == -ENOSPC) { fiber_rest(); return 0; }
  return r >= 0 || r == -ECANCELED || r == -EINTR || r == -EAGAIN ? 0 : r;
}
#endif
static AWAY int32_t fiber_nap(io_t *io, task *t, int64_t deadline) {
  fiber *me = t_sched->cur;
  me->roams = 1;
  int32_t r = fiber_wait_fd(-1, 0, NULL, io, t, deadline);
  me->roams = 0;
  return r;
}
static void fiber_rest(void) { fiber_sleep(now_ns() + 1000000); }
#include "pion_aio_hands.h"
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_asides;
int32_t pion_aio_test_asides(void);
int32_t pion_aio_test_asides(void) { return atomic_load(&g_asides); }
#endif
static AWAY void put_errno(int e) { OWN_ERRNO = e; }
/* What sleeps in its own way (the system's resolver, `blocking`) gets a thread, and the task waits for that. With no
 * thread left it runs here, and holds up the others: never what may wait for one of them (`or_else`, the answer then). */
static int32_t aside_wait(aside *a, int32_t or_else) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_asides, 1);
#endif
  sched *s = t_sched;
  a->who = s->cur;
  a->fp = s->fp;
  if (a->as) counts_of(s, &s->none); /* it is nobody's here until that thread is done */
  int none = hand_take(a, NULL);
  if (!none) do fiber_park(s); while (aside_asked(a)); /* a cancel does not end it */
  if (a->as) counts_of(s, s->cur); /* it may go on without a switch */
  if (none) return or_else ? or_else : a->f(a->with);
  if (a->by) hands_join(a->by);
  put_errno(a->err);
  return a->r;
}
static int32_t fiber_aside_or(int32_t (*f)(void *), void *with, int32_t or_else) { return aside_wait(&(aside){.f = f, .with = with}, or_else); }
static int32_t fiber_aside(int32_t (*f)(void *), void *with) { return fiber_aside_or(f, with, 0); }
static int aside_run(aside *a) { /* for the pool. 1: that task's thread slept, and `LOOKS_IN_TURN` asks for that */
  aside_do(a);
  int slept = !IN_TURN() && atomic_load_explicit(&a->who->on->asleep, memory_order_relaxed);
  fiber_wake(a->who); /* and nothing of `a` from here on: who waits goes on */
  return slept;
}
/* The same on one of the few threads that the `Io` has for the files of its batches, for what ends soon. */
static int32_t fiber_pool(int64_t io, int32_t (*f)(void *), void *with) {
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_asides, 1);
#endif
  slot *s = pin(io, K_IO);
  if (!s) return CLOSED;
  aside a = {.f = f, .with = with, .who = t_sched->cur};
  op o = {.aside = &a};
  if (pool_add(s->p, &o)) a.r = f(with);
  else fiber_park(t_sched);
  unpin(s);
  return a.r;
}
#ifdef PION_AIO_TESTING
static int32_t until_asleep(void *s) {
  while (s && !atomic_load(&((sched *)s)->asleep)) pause_us(20);
  return 0;
}
/* A task has a thread of the pool do nothing. `asleep`: that takes until its own thread sleeps. */
int32_t pion_aio_test_in_pool(int64_t io, int32_t asleep);
int32_t pion_aio_test_in_pool(int64_t io, int32_t asleep) {
  CALL(WAITS);
  return fiber_pool(io, until_asleep, asleep ? t_sched : NULL);
}
#endif
typedef struct { int32_t kind, len; slot *s; uint8_t *p; int64_t at; } file_job;
static int32_t file_run(void *v) {
  const file_job *j = v;
  return file_now(j->kind, j->s, j->p, j->len, j->at);
}
static int32_t file_elsewhere(int32_t kind, slot *s, uint8_t *p, int32_t len, int64_t at) {
  if (!waits_among()) return file_now(kind, s, p, len, at);
  return fiber_pool(atomic_load(&s->owner), file_run, &(file_job){.kind = kind, .len = len, .s = s, .p = p, .at = at});
}
typedef struct {
  const char *name, *service;
  const struct addrinfo *hints;
  struct addrinfo **out;
} lookup;
static int32_t look_up(void *v) {
  lookup *l = v;
  return ask_names(l->name, l->service, l->hints, l->out);
}
static int fiber_lookup(const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
  return fiber_aside(look_up, &(lookup){name, service, hints, out});
}

/* ---- What runs here ----
 * The task, or what the thread did before (`first`). NULL: this thread has no tasks. A task that went on here without the others may have
 * opened a group in the meantime, and then is the `first` of that. `s` is `t_sched`, which another thread may take from one that is
 * outside, so only a call that came in asks this, and any other one `running`. */
static inline fiber *runs_here(sched *s) {
#ifdef HELD
  if (!s || (s->cur == &s->first && t_helm.held)) return t_helm.held;
  return s->cur;
#else
  return s ? s->cur : NULL;
#endif
}
static AWAY fiber *runs_inside(void) { return runs_here(t_sched); }
/* A runtime that does not say whether this thread is in the middle of a release (`in_release`) leaves it at what is certain: a task that is over lets go of what it had,
 * and does nothing else any more. */
static int over_here(void) {
  if (t_task) return 0;
  const fiber *f = runs_here(t_sched);
  return f && f->stack;
}
#ifndef PION_AIO_TESTING
__attribute__((weak)) int32_t pion_rc_in_drop(void) { return over_here(); }
#else
int32_t pion_aio_test_over(void);
int32_t pion_aio_test_over(void) { return over_here(); }
#endif
#ifdef HELD
static AWAY fiber *running(void) {
  BRIEF_CALL();
  return runs_here(t_sched);
}
#endif
/* The same as cheap as it can be, for what is asked often. Nothing that `t_sched` leads to may be read from outside where another thread may just
 * take it. But what a task runs on is its own, and stays the same as long as it runs. NULL: no task, or one that is over and lets go of what
 * it had. */
static inline __attribute__((always_inline)) fiber *runs_task(void) {
#ifdef HELD
  const task *t = t_task;
  return t ? t->fib : NULL;
#else
  sched *s = t_sched;
  return s && s->cur != &s->first ? s->cur : NULL;
#endif
}
static inline __attribute__((always_inline)) fiber *runs_now(void) {
#ifdef HELD
  fiber *f = runs_task();
  if (f) return f;
  if (t_helm.may) return running();
#endif
  sched *s = t_sched;
  return s ? s->cur : NULL;
}
/* So many more reasons, or less, why the running one may not go on at another thread. */
static AWAY void stays_add(int32_t n) {
  fiber *f = runs_inside();
  if (f) f->stays += n;
}

/* ---- A task that needs more stack than it has ---- */
#define OUT_OF_STACK "aio: a task needs more stack than the 8 MiB it has (recursion without an end, or C with very large variables?)\n"
#ifdef _WIN32
#define STACK_LEFT (64 << 10) /* what stays to say so. Without it that goes well now and then */
#define HARDLY_ROOM "aio: there was hardly room to say so\n"
/* The program ends then as it would when a thread has no more, but Windows would do it without a word. */
static LONG CALLBACK out_of_stack(EXCEPTION_POINTERS *e) {
  DWORD n;
  const fiber *f = e->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW ? runs_here(TASKS()) : NULL; /* not `running`, which may take a lock */
  if (f && f->stack) WriteFile(GetStdHandle(STD_ERROR_HANDLE), OUT_OF_STACK, sizeof OUT_OF_STACK - 1, &n, NULL);
#ifdef PION_AIO_TESTING
  if (f && f->stack && (char *)__builtin_frame_address(0) - f->stack->low < STACK_LEFT / 2) WriteFile(GetStdHandle(STD_ERROR_HANDLE), HARDLY_ROOM, sizeof HARDLY_ROOM - 1, &n, NULL);
#endif
  return EXCEPTION_CONTINUE_SEARCH;
}
static void watch_stacks(void) { AddVectoredExceptionHandler(0, out_of_stack); }
#else
#ifdef __APPLE__
#define GUARD_HIT SIGBUS
#else
#define GUARD_HIT SIGSEGV
#endif
static struct sigaction g_hit_before;
static void out_of_stack(int sig, siginfo_t *what, void *context) {
  (void)context;
  const fiber *f = runs_here(TASKS()); /* as there */
  uintptr_t at = (uintptr_t)what->si_addr, low = f && f->stack ? (uintptr_t)f->stack->low : 0;
  if (low && at >= low && at < low + FIBER_GUARD) {
    signal(SIGPIPE, SIG_IGN); /* else that would end it where nobody reads this. `say` may not be called here */
    if (write(2, OUT_OF_STACK, sizeof OUT_OF_STACK - 1) < 0) {}
  }
  sigaction(sig, &g_hit_before, NULL); /* it happens again, and ends the program as it always would */
}
static void watch_stacks(void) {
  struct sigaction now;
  /* Both kinds of handler lie in the same place; macOS says SA_SIGINFO where there is none. */
  if (sigaction(GUARD_HIT, NULL, &now) || now.sa_handler != SIG_DFL) return; /* somebody else's */
  g_hit_before = now;
  struct sigaction ours = {.sa_sigaction = out_of_stack, .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigemptyset(&ours.sa_mask);
  sigaction(GUARD_HIT, &ours, NULL);
}
#define ALT_STACK ((size_t)64 << 10)
#endif

/* ---- A task that holds up the others ----
 * It computes for long, or sleeps in something this library knows nothing of. Nothing can be done about it from outside,
 * but nobody should have to guess: one thread for the whole program looks once a second. */
#ifndef FIBER_STALL
#define FIBER_STALL 5
#endif
#ifdef __linux__
static pthread_mutex_t g_open_lock = PTHREAD_MUTEX_INITIALIZER; /* of the thread that makes places for stacks */
static pthread_mutex_t g_area_lock = PTHREAD_MUTEX_INITIALIZER; /* of the list of these places */
#endif
#ifdef _WIN32
/* Keep the table for a debugger with this address, else MinGW's linker drops it when nothing asks for a list. */
__attribute__((section(".aiotask")))
#endif
static sched *g_watched;
static int g_watching; /* there is such a thread: while it has something to look at. `g_watch_lock`, as all of that */
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_stalls;
int32_t pion_aio_test_stalls(void) { return atomic_load(&g_stalls); }
#endif
/* Of nobody: tasks may begin on one thread and end on another, and a thread may need some again. */
static struct {
  stack *all;
  int32_t n, unused; /* so many nobody needed since `stall_watch` looked last */
} g_stacks;
static stack *stacks_unused(void);
static void stacks_free(stack *k);
#ifdef _WIN32 /* a port goes at once, so nobody keeps one */
static void rings_look(void) {}
static int rings_left(void) { return 0; }
#else
#include "pion_aio_rings.h"
#endif
/* Once a second, but every `HELD_MOST` while a thread runs tasks. With several cores what a task woke waits for it, and when that one does not
 * stop, and nobody looks for something to do, nobody but this thread is there to see it. And no thread knows by itself that its turns take long
 * by now (`soon_seen`). */
#define HELD_MOST 20000000 /* ns */
#define A_SECOND INT64_C(1000000000)
static _Atomic int32_t g_brisk;
static pthread_cond_t g_watch_call = PTHREAD_COND_INITIALIZER;
static int64_t g_watch_next; /* the next of these, and never sooner: a thread that waits for the kernel again and again would else call it each time */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_watch_calls;
#endif
static void watch_briskly(void) { /* by a thread that has something to do again. Once in `HELD_MOST`: only `soon_seen` takes it back */
  if (atomic_exchange(&g_brisk, 1)) return;
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_watch_calls, 1);
#endif
  pthread_mutex_lock(&g_watch_lock);
  pthread_cond_signal(&g_watch_call);
  pthread_mutex_unlock(&g_watch_lock);
}
static void watch_anew(void) { if (!atomic_load(&g_brisk)) watch_briskly(); }
#ifdef PION_AIO_TESTING
/* Whoever waits for what that thread does lets it look now. */
static _Atomic int g_look_now;
void pion_aio_test_look(void);
void pion_aio_test_look(void) {
  pthread_mutex_lock(&g_watch_lock);
  atomic_store(&g_look_now, 1);
  pthread_cond_signal(&g_watch_call);
  pthread_mutex_unlock(&g_watch_lock);
}
int32_t pion_aio_test_look_pending(void);
int32_t pion_aio_test_look_pending(void) { return atomic_load(&g_look_now); }
int32_t pion_aio_test_brisk(void);
int32_t pion_aio_test_brisk(void) {
  pthread_mutex_lock(&g_watch_lock); /* `soon_seen` takes it back for as long as it looks */
  if (!g_watching) atomic_store(&g_brisk, 0); /* that thread ended meanwhile, since there was nothing left to look at. So nobody else takes it back */
  int32_t is = atomic_load(&g_brisk);
  pthread_mutex_unlock(&g_watch_lock);
  return is;
}
int64_t pion_aio_test_watch_calls(void);
int64_t pion_aio_test_watch_calls(void) { return atomic_load(&g_watch_calls); }
#define LOOK_NOW() atomic_load(&g_look_now)
#define LOOKS_NOW() atomic_store(&g_look_now, 0)
/* It looks at an `Io`, which may be over before it lets go of it (`seat_kept`). Whoever counts what is open waits for that. */
static _Atomic int g_has_an_io;
#define HAS_AN_IO(is) atomic_store(&g_has_an_io, is)
static _Thread_local int32_t t_watches; /* this thread is that of `stall_watch` */
#define WATCHES() (t_watches = 1)
/* From here on that thread sleeps for so long, instead of a second, while nobody has anything to do. */
static _Atomic int64_t g_second = A_SECOND;
AS_WIDE(A_SECOND, g_second);
#define SECOND() atomic_load(&g_second)
void pion_aio_test_second(int64_t ns);
void pion_aio_test_second(int64_t ns) {
  atomic_store(&g_second, ns);
  pion_aio_test_look();
}
/* What `soon_seen` did since this was cleared last, which happens where `out` is NULL, together with what it knew. `g_watch_lock`. */
static struct {
  int64_t saw;   /* so often it found something in a hand */
  int64_t first; /* at which of these it called whoever sleeps for the first time, 0: never */
  int64_t calls; /* so often it did that */
  int64_t nap;   /* so long it was to its next look at most, in ns */
  int64_t naps;  /* so often it slept until then */
  int64_t late;  /* and so often of these in what may end late */
} g_soon;
void pion_aio_test_soon(int64_t *out);
void pion_aio_test_soon(int64_t *out) {
  pthread_mutex_lock(&g_watch_lock);
  if (out) memcpy(out, &g_soon, sizeof g_soon);
  else {
    memset(&g_soon, 0, sizeof g_soon);
    for (sched *s = g_watched; s; s = s->next) s->held_at = -1;
  }
  pthread_mutex_unlock(&g_watch_lock);
}
static void soon_looked(int called) {
  int any = 0;
  for (sched *s = g_watched; s; s = s->next) any |= s->held_at != -1;
  g_soon.saw += any;
  g_soon.calls += called;
  if (called && !g_soon.first) g_soon.first = g_soon.saw;
}
static void soon_slept(int64_t nap, int32_t late) {
  if (nap > g_soon.nap) g_soon.nap = nap;
  g_soon.naps++;
  g_soon.late += late;
}
/* 0: `soon_seen` has not looked at this thread since its last switch. Else 1, or 2 where it told it that its turns take long. */
int32_t pion_aio_test_look_told(void);
int32_t pion_aio_test_look_told(void) {
  CALL(WAITS);
  const sched *s = t_sched;
  pthread_mutex_lock(&g_watch_lock);
  int32_t is = s->held_beat != s->switches ? 0 : UNASKED(s) < LONG_TURNS ? 1 : 2;
  pthread_mutex_unlock(&g_watch_lock);
  return is;
}
#else
#define LOOK_NOW() 0
#define LOOKS_NOW() ((void)0)
#define HAS_AN_IO(is) ((void)0)
#define WATCHES() ((void)0)
#define SECOND() A_SECOND
#endif
/* With `g_watch_lock`: until then, or until something changed. `soon`: only until its next look, which on macOS and Windows it does not
 * sleep past (`poll_until`, `timer_new`). There nobody can call it meanwhile, and nobody needs to: that it has to look so often is what it would
 * be called for, and a test waits for those 20 ms. When it goes on too early it asks for the time again before it looks. */
#ifdef _WIN32
static HANDLE g_watch_timer; /* of the one thread of `stall_watch`. It stays, for the next one */
#ifdef PION_AIO_TESTING
void pion_aio_test_watch_timer(void) {
  pthread_mutex_lock(&g_watch_lock);
  if (!g_watch_timer) g_watch_timer = timer_new();
  pthread_mutex_unlock(&g_watch_lock);
}
#endif
#endif
static void watch_until(int64_t at, int soon) {
  (void)soon;
#ifdef _WIN32
  int64_t left = at - now_ns();
  if (left <= 0) left = 100; /* It is late. Without any sleep it would have the lock back before anybody who waits for that is awake */
  if (soon && (g_watch_timer || (g_watch_timer = timer_new())) && timer_set(g_watch_timer, left)) {
    pthread_mutex_unlock(&g_watch_lock);
    WaitForSingleObject(g_watch_timer, INFINITE);
    pthread_mutex_lock(&g_watch_lock);
  } else cv_wait_ms(&g_watch_call, &g_watch_lock, (DWORD)(left / 1000000) + 1);
#elif defined(__APPLE__)
  int64_t left = at - now_ns();
  if (soon) {
    pthread_mutex_unlock(&g_watch_lock);
    poll_until(NULL, 0, at);
    pthread_mutex_lock(&g_watch_lock);
  } else if (left > 0) pthread_cond_timedwait_relative_np(&g_watch_call, &g_watch_lock, &(struct timespec){(time_t)(left / 1000000000), (long)(left % 1000000000)});
#else
  pthread_cond_timedwait(&g_watch_call, &g_watch_lock, &(struct timespec){.tv_sec = (time_t)(at / 1000000000), .tv_nsec = (long)(at % 1000000000)});
#endif
}
#ifdef HELD
static int helm_seen(sched *s, int same);
static int64_t held_wait(int held);
static void helms_call(void);
#endif
/* Nothing goes on there. One without `seats` does not say so by itself: it sleeps, or has no tasks. */
static int seems_idle(sched *s) {
  if (atomic_load(&s->seated)) return atomic_load(&s->rests);
  return atomic_load(&s->asleep) || !atomic_load_explicit(&s->busy, memory_order_relaxed);
}
static void seat_kept(int64_t io);
/* With `g_watch_lock`. A thread that sleeps looks what the others keep, when one of them seems to do so. What comes back: so many
 * threads are held up, and others have to go on with their tasks. */
static int soon_seen(void) {
  int kept = 0, runs = 0, held = 0;
#if defined(_WIN32) && defined(PION_AIO_TESTING)
  if (GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_TIME_CRITICAL) say_last("aio: who looks for held threads does not go first\n");
#endif
  atomic_store(&g_brisk, 0); /* first: whoever goes on then looks at it */
  for (sched *s = g_watched; s; s = s->next) {
    s->keeps = 0;
    if (seems_idle(s)) {
      s->held_at = s->held_beat = -1;
      continue;
    }
    int paused = atomic_exchange(&s->paused, 0); /* first: what comes behind that counts at the next look */
    int64_t beat = SWITCHES(s), had = s->held_beat;
    s->held_beat = beat;
    /* Few turns since the last look. So it measures them from the next one on, and looks whom it could give away, not only once 64 are over
     * (`sched_share`). If it had something to do all the time they take long, and it asks the kernel at each of the next ones (`sched_turn`). */
    if (had != -1 && beat - had < 64 && !TICKS()) {
      SHARE_AT(s, 0);
      if (!paused) UNASK(s, LONG_TURNS);
    }
#ifdef HELD
    held += helm_seen(s, beat == had);
#endif
    int has = atomic_load(&s->soon) && !atomic_load(&s->robbed);
    runs = 1;
    s->keeps = has && s->held_at == beat;
    kept |= s->keeps;
#ifdef HELD
    if (s->wants) s->keeps = 0; /* whoever comes for that one goes on with what it has in its hand, too */
#endif
    s->held_at = has ? beat : -1;
  }
  if (runs) atomic_store(&g_brisk, 1);
#ifdef PION_AIO_TESTING
  soon_looked(kept);
#endif
  for (sched *s = g_watched; kept && s; s = s->next)
    if (atomic_load(&s->rests)) { atomic_store(&s->find, 1); sched_poke(s); }
  return held;
}
/* With `g_watch_lock`, but not while it hires: for each of those another thread is needed, and maybe nobody sleeps who could be it. */
static void keepers_call(void) {
  for (sched *s = g_watched; s;) {
    if (!s->keeps) { s = s->next; continue; }
    int64_t io = atomic_load(&s->seated);
    s->keeps = 0;
    pthread_mutex_unlock(&g_watch_lock);
    HAS_AN_IO(1);
    seat_kept(io);
    HAS_AN_IO(0);
    pthread_mutex_lock(&g_watch_lock);
    s = g_watched; /* that one may be gone by now */
  }
}
static void say_stall(int32_t others) {
  char line[240];
  snprintf(line, sizeof line, "aio: for %d s one task has held up its thread, with %d more on it. It sleeps in something that is not of "
           "this library, or computes without `io.check()`. Put that into `io.blocking`.\n", FIBER_STALL, others);
  say(line);
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_stalls, 1);
#endif
}
static void locks_seen(void);
static void *stall_watch(void *v) {
  (void)v;
  WATCHES();
  for (int more = 1; more;) {
    pthread_mutex_lock(&g_watch_lock);
    for (int64_t end = now_ns() + SECOND(), now; !LOOK_NOW() && (now = now_ns()) < end;) {
      if (atomic_load(&g_brisk) && now >= g_watch_next) {
        int held = soon_seen();
#ifdef HELD
        g_watch_next = now + held_wait(held);
        if (held) helms_call();
#else
        g_watch_next = now + HELD_MOST;
        (void)held;
#endif
        keepers_call();
        pthread_mutex_unlock(&g_watch_lock);
        locks_seen();
        pthread_mutex_lock(&g_watch_lock);
        continue; /* somebody may have called meanwhile */
      }
      int soon = atomic_load(&g_brisk);
      int64_t at = soon && g_watch_next < end ? g_watch_next : end;
#ifdef PION_AIO_TESTING
      int32_t late = pion_aio_test_late_sleeps();
#endif
      watch_until(at, soon);
#ifdef PION_AIO_TESTING
      if (soon) soon_slept(at - now, pion_aio_test_late_sleeps() - late);
#endif
    }
    LOOKS_NOW();
    int32_t others[8], stalls = 0; /* what is to be said */
    for (sched *s = g_watched; s; s = s->next) {
      int64_t beat = SWITCHES(s);
      int32_t busy = atomic_load_explicit(&s->busy, memory_order_relaxed);
      s->still = busy && !atomic_load_explicit(&s->asleep, memory_order_relaxed) && beat == s->seen ? s->still + 1 : 0;
      s->seen = beat;
      if (s->still != FIBER_STALL) continue;
      if (stalls < 8) others[stalls++] = busy - 1;
      else s->still--; /* the next time */
    }
    stack *rest = stacks_unused();
    rings_look();
    more = g_watching = g_watched || g_stacks.n || rings_left();
    pthread_mutex_unlock(&g_watch_lock);
    locks_seen(); /* where all tasks wait nobody else does */
    for (int32_t i = 0; i < stalls; i++) say_stall(others[i]);
#ifdef _WIN32
    if (rest) runs_first(GetCurrentThread(), 0); /* they may be many, and that is not urgent */
#endif
    stacks_free(rest);
#ifdef _WIN32
    if (rest) runs_first(GetCurrentThread(), 1);
#endif
  }
  return NULL;
}
/* Once in a process, and anew in the child of a `fork`: nobody waits for it there, though it may say so. */
static void watch_call_begin(void) {
  cv_init(&g_watch_call);
}
/* With `g_watch_lock`, by whoever has something for it to look at. 0: the system has no thread for that. */
static int watch_begin(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  if (g_watching) return 1;
  pthread_once(&once, watch_call_begin);
#ifdef _WIN32
  pthread_t th;
  pthread_attr_t a;
  if (pthread_attr_init(&a)) return 0;
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&a, 128 << 10);
  a.first = 1;
  g_watching = !pthread_create(&th, &a, stall_watch, NULL);
  pthread_attr_destroy(&a);
#else
  g_watching = !thread_begin(stall_watch, NULL, 128 << 10);
#endif
  return g_watching;
}

/* ---- Tasks ---- */
static int32_t fresh_add(seat *v, fiber *f, int waits);
static inline __attribute__((always_inline)) void task_gone(group *g);
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_mapped, g_stacks_left = -1; /* how many there are; how many more the system has, -1: no limit */
int32_t pion_aio_test_stacks(int32_t of_nobody), pion_aio_test_stacks_left(int32_t n);
int32_t pion_aio_test_stacks(int32_t of_nobody) {
  if (!of_nobody) return atomic_load(&g_mapped);
  pthread_mutex_lock(&g_watch_lock);
  int32_t n = g_stacks.n;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
int32_t pion_aio_test_stacks_left(int32_t n) { return atomic_exchange(&g_stacks_left, n); }
#define MAPPED(n) atomic_fetch_add(&g_mapped, n)
#else
#define MAPPED(n) ((void)0)
#endif
#ifndef _WIN32
#ifdef __APPLE__
#define STACK_FLAG 0
#else
#define STACK_FLAG MAP_STACK
#endif
#ifdef __linux__
static _Atomic int g_guards; /* whether the kernel can mark pages (`area_mark`): 0 unknown, -1 no, 1 yes */
#endif
#if defined(PION_AIO_TESTING) && defined(__linux__)
int32_t pion_aio_test_room;
#endif
static char *stack_room(int32_t *n, size_t more) {
  char *m;
  while (
#if defined(PION_AIO_TESTING) && defined(__linux__)
      (pion_aio_test_room && *n > pion_aio_test_room) ||
#endif
      (m = mmap(NULL, (size_t)*n * FIBER_STACK + more, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | STACK_FLAG, -1, 0)) == MAP_FAILED)
    if (!(*n /= 2)) return NULL;
#ifdef __linux__
  /* Else each one could take 2 MiB. Since Linux 6.8 MAP_STACK alone says so, thus to every kernel that marks pages. Without this call
   * there, thousands of tasks begin 1 to 2 % sooner. */
  if (g_guards <= 0) madvise(m, (size_t)*n * FIBER_STACK + more, MADV_NOHUGEPAGE);
#endif
  return m;
}
#endif

#ifdef __linux__
/* Nobody may get at what lies between two stacks, or a task that needs more than it has would write into another one's.
 * `mprotect` closes that with a call for each stack, which holds up all threads that map something, and cuts the mapping into
 * two more pieces, of which a process may have some 65530. Since Linux 6.13 the kernel can mark single pages instead, those of
 * many stacks in one call, and the mapping stays whole. */
#ifndef MADV_GUARD_INSTALL
#define MADV_GUARD_INSTALL 102
#endif
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_process_madvise
#define SYS_process_madvise 440
#endif
/* So much is marked at either end of a guard, or a page where that is more. On arm64 no less than the 64 KiB that GCC counts on
 * there: with fewer variables than that a function may touch none of them on its way down. Elsewhere it touches every 4 KiB. */
#ifdef __aarch64__
#define FIBER_BAND ((size_t)64 << 10)
#else
#define FIBER_BAND ((size_t)32 << 10)
#endif
#define TABLE ((size_t)2 << 20) /* so much one page table is for, with pages of 4 KiB */
#define THIS_THREAD (-10000) /* `PIDFD_SELF_THREAD`, since Linux 6.15: no descriptor to open and to close */
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_this_thread = THIS_THREAD;
_Atomic int32_t pion_aio_test_named; /* so often it was opened all the same */
#undef THIS_THREAD
#define THIS_THREAD pion_aio_test_this_thread
#endif
/* Gives the same advice for many places in one call: so many bytes took it, or -1. Its descriptor is not kept, since in the
 * child of a `fork` it would still mean the parent. */
static ssize_t advise_all(const struct iovec *at, int n, int what) {
  ssize_t now = syscall(SYS_process_madvise, THIS_THREAD, at, (size_t)n, what, 0);
  if (now >= 0 || errno != EBADF) return now; /* else the kernel is older, and takes that for a descriptor */
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&pion_aio_test_named, 1);
#endif
  int self = (int)syscall(SYS_pidfd_open, getpid(), 0);
  if (self < 0) return -1;
  ssize_t done = syscall(SYS_process_madvise, self, at, (size_t)n, what, 0);
  int e = errno;
  close(self);
  errno = e;
  return done;
}
#ifdef PION_AIO_TESTING
/* Only the separate stack test changes these, before it starts any tasks. */
int32_t pion_aio_test_emulate;
const size_t pion_aio_test_span = FIBER_STACK;
int32_t pion_aio_test_guard_error, pion_aio_test_protect_nth;
int32_t pion_aio_test_all_error, pion_aio_test_all_most; /* the call for many places is refused; it does so many and no more */
int32_t pion_aio_test_page; /* so large the pages of the system are said to be */
int32_t pion_aio_test_lock; /* the next page that is to be marked is locked, then this is 0 again */
_Atomic int32_t pion_aio_test_attempts, pion_aio_test_alls;
int32_t pion_aio_test_fail_protect, pion_aio_test_fail_guard, pion_aio_test_fail_unmap;
_Atomic int32_t pion_aio_test_marked; /* places: two for each stack */
static int stack_fail(void) { errno = ENOMEM; return -1; }
static int stack_protect(void *p, size_t n, int prot) {
  if (pion_aio_test_protect_nth && !--pion_aio_test_protect_nth) return stack_fail();
  return pion_aio_test_fail_protect ? stack_fail() : mprotect(p, n, prot);
}
static void stack_lock(void *p) {
  if (pion_aio_test_lock && !syscall(SYS_mlock, p, 1)) pion_aio_test_lock = 0;
}
static int stack_advise(void *p, size_t n, int what) {
  if (what == MADV_POPULATE_READ && pion_aio_test_emulate) return access(p, F_OK); /* EFAULT with mprotect too */
  if (what != MADV_GUARD_INSTALL) return madvise(p, n, what);
  atomic_fetch_add(&pion_aio_test_attempts, 1);
  if (pion_aio_test_guard_error < 0) return 0; /* says yes, and does nothing */
  if (pion_aio_test_guard_error) { errno = pion_aio_test_guard_error; return -1; }
  if (pion_aio_test_fail_guard) return stack_fail();
  if (n >= FIBER_BAND) stack_lock(p);
  int r = pion_aio_test_emulate ? mprotect(p, n, PROT_NONE) : madvise(p, n, what);
  if (!r && n >= FIBER_BAND) atomic_fetch_add(&pion_aio_test_marked, 1);
  return r;
}
static ssize_t stack_advise_all(const struct iovec *at, int n, int what) {
  atomic_fetch_add(&pion_aio_test_alls, 1);
  stack_lock(at->iov_base);
  if (pion_aio_test_all_most) n = pion_aio_test_all_most;
  else if (pion_aio_test_fail_guard) return stack_fail();
  else if ((errno = pion_aio_test_all_error ? pion_aio_test_all_error : pion_aio_test_guard_error)) return -1;
  ssize_t done = 0;
  if (!pion_aio_test_emulate) done = advise_all(at, n, what);
  else for (int i = 0; i < n && !mprotect(at[i].iov_base, at[i].iov_len, PROT_NONE); i++) done += (ssize_t)at[i].iov_len;
  if (done > 0) atomic_fetch_add(&pion_aio_test_marked, (int32_t)((size_t)done / at->iov_len));
  return done;
}
static long stack_conf(int what) { return pion_aio_test_page ? pion_aio_test_page : sysconf(what); }
static int stack_unmap(void *p, size_t n) {
  return pion_aio_test_fail_unmap ? stack_fail() : munmap(p, n);
}
#define mprotect stack_protect
#define madvise stack_advise
#define advise_all stack_advise_all
#define munmap stack_unmap
#define sysconf stack_conf
#endif
_Static_assert(STACKS_AT_ONCE > 0 && STACKS_AT_ONCE <= 64, "one bit per stack");
static int is_refusal(int e) { return e == EPERM || e == EACCES || e == ENOSYS; }
static int g_one_by_one; /* the call for many places is refused, as in many containers. `g_open_lock` */

/* Places for some stacks, which all threads take from and give back to, also after the one that made it has left. Returning
 * every other one with munmap would again cut the mapping into as many pieces, so it goes back as a whole only. */
typedef struct area {
  struct area *next, **link; /* on this list while it has room */
  char *map, *low; /* what the system gave, and in there the first place */
  int32_t n, mapped; /* with a guard, and with room for one */
  uint64_t free;
} area;
static area *g_areas; /* `g_area_lock` */
static area *g_bare;  /* it has got no guard yet. `g_open_lock` */
static void area_add(area *a) {
  if ((a->next = g_areas)) a->next->link = &a->next;
  a->link = &g_areas;
  g_areas = a;
}
static void area_remove(area *a) {
  *a->link = a->next;
  if (a->next) a->next->link = a->link;
}
static uint64_t area_all(area *a) { return UINT64_MAX >> (64 - a->n); }
static void area_back(area *a, char *m) {
  pthread_mutex_lock(&g_area_lock);
  if (!a->free) area_add(a);
  a->free |= UINT64_C(1) << ((size_t)(m - a->low) / FIBER_STACK);
  int gone = a->free == area_all(a);
  if (gone) area_remove(a);
  pthread_mutex_unlock(&g_area_lock);
  if (gone) {
    if (!munmap(a->map, (size_t)a->mapped * FIBER_STACK + TABLE)) {
      free(a);
      return;
    }
    /* Even taking out a whole area can split a mapping at the limit. Keep it usable in that case. */
    pthread_mutex_lock(&g_area_lock);
    area_add(a);
    pthread_mutex_unlock(&g_area_lock);
  }
}
/* Marks both ends of each guard of an area, from the lowest one up, and says of how many. To mark all of a guard would cost
 * more than `mprotect`, since every page of it is an entry in a page table. Both ends, and not one of them twice as wide: code
 * that was not compiled to touch each page on its way down may step over the upper one, but then it is where nobody is, and has
 * the lower one before it.
 *
 * A mark needs its page table at once. That is one more, unless the task below needs the same one for the upper end of its
 * stack. So both lie in the same 2 MiB, for every stack of an area (`area_stack`), and for that these are a multiple of 2 MiB
 * apart.
 *
 * Its list takes 2 KiB. Whoever asks for a stack mostly stands on that of a task, which keeps what was touched there. Clang makes
 * this a part of `stack_map`: then each of these tasks may have a page more (`test_area_depth`). */
static __attribute__((noinline)) int area_mark(const area *a) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE), band = page > FIBER_BAND ? page : FIBER_BAND;
  struct iovec at[2 * STACKS_AT_ONCE];
  int n = 0, done = 0;
  for (char *p = a->low; n < 2 * a->mapped; p += FIBER_STACK) {
    at[n++] = (struct iovec){p, band};
    at[n++] = (struct iovec){p + FIBER_GUARD - band, band};
  }
  if (n >= 16 && !g_one_by_one) { /* for fewer it takes longer than a call for each */
    ssize_t bytes = advise_all(at, n, MADV_GUARD_INSTALL);
    if (bytes > 0) done = (int)((size_t)bytes / band);
    else g_one_by_one = is_refusal(errno);
  }
  while (done < n && !madvise(at[done].iov_base, band, MADV_GUARD_INSTALL)) done++;
  if (!done && is_refusal(errno)) g_guards = -1;
  return done / 2;
}
/* Where the kernel marks no pages, or none of this mapping since it is locked, `mprotect` does it. When either fails part of the
 * way, for want of memory or at the mapping limit, keep as many as were made. */
static void area_guard(area *a) {
  if ((a->n = g_guards > 0 ? area_mark(a) : 0)) return;
  while (a->n < a->mapped && !mprotect(a->low + (size_t)a->n * FIBER_STACK, FIBER_GUARD, PROT_NONE)) a->n++;
}
/* Whether the kernel can mark pages: 1 yes, -1 no, 0 cannot tell now. First without a page, as EINVAL on an actual
 * mapping can just mean it is locked. QEMU runs programs for other processors and says yes to any advice, but does
 * nothing: see that a marked page is out of reach. */
static int guards_known(void) {
  if (madvise(NULL, 0, MADV_GUARD_INSTALL)) return errno == EINVAL || is_refusal(errno) ? -1 : 0;
  char *p = mmap(NULL, 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 0;
  int there = madvise(p, 1, MADV_GUARD_INSTALL) || (madvise(p, 1, MADV_POPULATE_READ) && errno == EFAULT);
  munmap(p, 1);
  return there ? 1 : -1;
}
/* An area with `n` places, or as many as there is room for and a guard, before anybody uses a stack in there. `g_open_lock`. */
static area *area_open(int32_t n) {
  area *a = g_bare;
  g_bare = NULL;
  if (!a) {
    if (!(a = malloc(sizeof *a))) return NULL;
    a->mapped = n;
#if defined(__SANITIZE_ADDRESS__)
    /* When full, only the stacks point to it. LeakSanitizer does not scan those mappings. */
    __lsan_ignore_object(a);
#endif
    if (!(a->map = stack_room(&a->mapped, TABLE))) {
      free(a);
      return NULL;
    }
    a->low = a->map + ((FIBER_GUARD - (uintptr_t)a->map) & (TABLE - 1)); /* see `area_mark` */
  }
  gap(41);
  area_guard(a);
  if (!a->n) { /* at the limit there may be no mapping left to take it out again either: the next one tries with it */
    g_bare = a;
    return NULL;
  }
  a->free = area_all(a);
  return a;
}
/* A place that is free takes no mapping more, whoever opened the area. Where there is none, one is opened with `n` places: always
 * where the kernel marks pages, else only for several threads (`together`). One thread does so for all who find none, and they
 * wait for that, also who would open none itself: room for one stack alone takes three calls. The others take places and give
 * them back meanwhile, since it takes 30 to 60 us. */
static char *area_stack(area **from, int32_t n, int together) {
  pthread_mutex_lock(&g_area_lock);
  if (!g_guards) g_guards = guards_known();
  area *a = g_areas;
  int waits = !a;
  if (waits) {
    int opens = together || g_guards > 0;
    pthread_mutex_unlock(&g_area_lock);
    pthread_mutex_lock(&g_open_lock);
    pthread_mutex_lock(&g_area_lock);
    if (!(a = g_areas) && opens) { /* else another thread did so meanwhile, or gave one back */
      pthread_mutex_unlock(&g_area_lock);
      a = area_open(n);
      pthread_mutex_lock(&g_area_lock);
      if (a) area_add(a); /* this stack is from there also when a place came back meanwhile: an area that nobody uses would stay */
      else a = g_areas; /* the kernel gave none, but a place that came back will do */
    }
  }
  char *m = NULL;
  if (a) {
    m = a->low + (size_t)__builtin_ctzll(a->free) * FIBER_STACK;
    if (!(a->free &= a->free - 1)) area_remove(a);
  }
  pthread_mutex_unlock(&g_area_lock);
  if (waits) pthread_mutex_unlock(&g_open_lock);
  *from = a;
  return m;
}

#endif

static void tid_back(uint32_t tid);
static void own_drop(fiber *f);
#if defined(__SANITIZE_ADDRESS__)
/* What AddressSanitizer notes of a stack goes with it: it ends in the middle, and GCC 11 keeps that for the next `mmap`. That is an
 * eighth of the size of a stack, so to write zeros there takes a page fault for each of 320 pages, and all of these stay. On Linux
 * they go back to the system instead, as the stack itself does, and what comes in their place is all zeros. */
#define MOSTLY_USED ((size_t)64 << 10) /* of a stack, by a task of the tests */
static void stack_unnoted(char *low) {
#ifdef __linux__
  size_t by, at;
  __asan_get_shadow_mapping(&by, &at);
  if (!madvise((void *)(((uintptr_t)low >> by) + at), FIBER_STACK >> by, MADV_DONTNEED)) return; /* no: it begins amid a page there, or is locked */
#endif
  __asan_unpoison_memory_region(low, FIBER_STACK);
}
#endif
static void stack_free(stack *k) {
  char *low = k->low;
  if (k->tid) tid_back(k->tid);
#if defined(__SANITIZE_THREAD__)
  __tsan_destroy_fiber(k->shadow);
#endif
#if defined(__SANITIZE_ADDRESS__)
  if (k->shadow) shadow_drop(k->shadow);
  stack_unnoted(low);
#ifdef PION_AIO_TESTING
  if (__asan_region_is_poisoned((char *)k - MOSTLY_USED, MOSTLY_USED)) say_last("aio: what AddressSanitizer noted of a stack is there for the next one\n");
#endif
#endif
#ifdef _WIN32
  VirtualFree(low, 0, MEM_RELEASE);
#elif defined(__linux__)
  area *a = k->area;
  if (a) {
    madvise(low, FIBER_STACK, MADV_DONTNEED); /* also what lies between the marks, which stay */
    area_back(a, low);
  } else munmap(low, FIBER_STACK);
#else
  munmap(low, FIBER_STACK);
#endif
  MAPPED(-1);
}
static void stacks_free(stack *k) {
#if defined(_WIN32) && defined(PION_AIO_TESTING)
  if (k && GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_NORMAL) say_last("aio: who gives stacks back goes first\n");
#endif
  for (stack *next; k; k = next) { next = k->next; stack_free(k); }
}
static stack *stacks_take(stack **from, int32_t n, stack **last) { /* the first `n`, of at least as many */
  stack *all = *from;
  *last = NULL;
  if (!n) return NULL;
  for (*last = all; --n; *last = (*last)->next) {}
  *from = (*last)->next;
  (*last)->next = NULL;
  return all;
}
static void stacks_leave(stack *all, stack *last, int32_t n) { /* to nobody */
  if (!all) return;
  pthread_mutex_lock(&g_watch_lock);
  watch_begin();
  last->next = g_stacks.all;
  g_stacks.all = all;
  g_stacks.n += n;
  pthread_mutex_unlock(&g_watch_lock);
}
/* Once a second, by `stall_watch`: those that nobody took since the last time. */
static stack *stacks_unused(void) {
  int32_t keep = g_watched ? FIBER_WARM : 0, n = g_stacks.unused < g_stacks.n - keep ? g_stacks.unused : g_stacks.n - keep;
  stack *last, *k = n > 0 ? stacks_take(&g_stacks.all, n, &last) : NULL;
  if (n > 0) g_stacks.n -= n;
  g_stacks.unused = g_stacks.n;
  return k;
}
/* The same for those of a thread that has more to do than that: a few at a time. */
static void stacks_tidy(sched *s) {
  int64_t now = now_ns();
  if (now < s->tidied) return;
  int32_t n = s->unused < s->nidle - FIBER_WARM ? s->unused : s->nidle - FIBER_WARM;
  if (n > TIDY_MOST) n = TIDY_MOST;
  s->tidied = now + (n == TIDY_MOST ? TIDY_NEXT : TIDY_AFTER);
  if (n > 0) {
    stack *last;
    stacks_free(stacks_take(&s->idle, n, &last));
    s->nidle -= n;
  }
  s->unused = s->nidle;
}
/* Another thread may keep idle ones, and sleep: it hears of it, and lets go of them. It is there while it is on that list. */
static void stacks_lack(void) {
  pthread_mutex_lock(&g_watch_lock);
  for (sched *s = g_watched; s; s = s->next) if (s != t_sched) sched_poke(s);
  pthread_mutex_unlock(&g_watch_lock);
}
static void stacks_share(sched *s) {
  stacks_leave(s->idle, s->idle_last, s->nidle);
  s->idle = NULL;
  s->nidle = s->unused = 0;
}
static void stack_put(sched *s, stack *k) {
  if (s->seats && s->nidle >= 2 * FIBER_WARM) { /* for the thread that lacks them */
    stack *last, *all = stacks_take(&s->idle, FIBER_WARM, &last);
    stacks_leave(all, last, FIBER_WARM);
    s->nidle -= FIBER_WARM;
    if (s->unused > s->nidle) s->unused = s->nidle;
  }
  if (s->nidle++ == FIBER_WARM) { s->tidied = now_ns() + TIDY_AFTER; s->unused = 0; }
  if (!(k->next = s->idle)) s->idle_last = k;
  s->idle = k;
}
static void fiber_main(void);
#define STACK_TOP ((sizeof(stack) + 63) & ~(size_t)63)
#ifdef _WIN32
/* A new one. Its room is only reserved. The upper end is there, a page below that tells the system when more is needed, and
 * from then on it makes more as for a thread's own stack (`fiber_jump` says where that is). */
#define STACK_THERE ((size_t)12 << 10)
#define PAGE ((size_t)4 << 10)
static stack *stack_map(sched *s) {
  char *m = VirtualAlloc(NULL, FIBER_STACK, MEM_RESERVE, PAGE_READWRITE), *high = m + FIBER_STACK, *limit = high - STACK_THERE;
  DWORD was;
  (void)s;
  if (!m) return NULL;
  if (!VirtualAlloc(limit - PAGE, PAGE + STACK_THERE, MEM_COMMIT, PAGE_READWRITE) || !VirtualProtect(limit - PAGE, PAGE, PAGE_READWRITE | PAGE_GUARD, &was)) {
    VirtualFree(m, 0, MEM_RELEASE);
    return NULL;
  }
  MAPPED(1);
  stack *k = (stack *)(void *)(high - STACK_TOP);
  k->low = m;
  void **top = (void **)(void *)k - 7; /* where a caller would be, and above it the four places that each function has there */
  *top = NULL;
  k->at = (place){.sp = top, .ip = (void *)(uintptr_t)fiber_main, .high = high, .limit = limit, .low = m};
  return k;
}
#else
static char *protected_stack(sched *s, int32_t n) {
  if (!s->nroom) {
    if (!(s->room = stack_room(&n, 0))) return NULL;
    s->nroom = n;
  }
  char *m = s->room + (size_t)(s->nroom - 1) * FIBER_STACK; /* from above */
  if (mprotect(m, FIBER_GUARD, PROT_NONE)) return NULL;
  s->nroom--;
  return m;
}
/* A new one. The room for several is taken at once, twice as many each time; what lies there costs nothing yet. */
static stack *stack_map(sched *s) {
  int32_t n = s->nmade < 1 ? 1 : s->nmade < STACKS_AT_ONCE ? s->nmade : STACKS_AT_ONCE;
#ifdef __linux__
  area *a = NULL;
  /* An idler and the first few tasks need no batch of 64. */
  int together = s->seats && s->nmade >= 4;
  char *m = area_stack(&a, together ? STACKS_AT_ONCE : n, together);
  if (!m) m = protected_stack(s, n);
#else
  char *m = protected_stack(s, n);
#endif
  if (!m) return NULL;
  s->nmade++;
  MAPPED(1);
  char *high = m + FIBER_STACK;
#ifdef __linux__
  /* Each begins a page lower than the one below it. A processor finds what it knows of a page by the lowest bits of its number,
   * which would else be the same for all: with a few hundred tasks each would push out what another one needs. */
  high -= ((uintptr_t)m / FIBER_STACK % 128) << 12;
#endif
  stack *k = (stack *)(void *)(high - STACK_TOP);
#ifdef __linux__
  k->area = a;
  k->tid = 0;
#if defined(__SANITIZE_ADDRESS__)
  k->shadow = NULL; /* in a place that is locked the system leaves what was there (`stack_free`) */
#endif
#endif
  k->low = m;
  void **top = (void **)(void *)k - 2;
#ifdef __x86_64__
  *--top = NULL; /* where a caller would be */
#endif
  k->at = (place){top, NULL, (void *)(uintptr_t)fiber_main};
#if defined(__SANITIZE_THREAD__)
  /* Each begins with a write. When one is destroyed that never did anything, as an idler can be, ThreadSanitizer follows a
   * pointer that nobody set, and that ends the program now and then: before LLVM 22.1, GCC 15.4 and GCC 16.2 (PR126307). */
  void *here = __tsan_get_current_fiber(), *its = __tsan_create_fiber(0);
  __tsan_switch_to_fiber(its, 0);
  k->shadow = its;
  __tsan_switch_to_fiber(here, 0);
#endif
  return k;
}
#endif
#if defined(PION_AIO_TESTING) && defined(__linux__)
#undef munmap
#undef madvise
#undef advise_all
#undef mprotect
#undef sysconf
static int guards_say(int known) {
  pthread_mutex_lock(&g_area_lock);
  int was = g_guards;
  g_guards = known;
  pthread_mutex_unlock(&g_area_lock);
  return was;
}
/* A stack for a thread with one core that has none yet, or has made many, without mapping all of these. `old`: as with a kernel
 * that marks no pages. */
void *pion_aio_test_map(int many, int old, char **low);
void pion_aio_test_unmap(void *p);
void *pion_aio_test_map(int many, int old, char **low) {
  sched s = {.nmade = many ? STACKS_AT_ONCE : 0};
  int was = old ? guards_say(-1) : 0;
  stack *k = stack_map(&s);
  if (s.nroom) munmap(s.room, (size_t)s.nroom * FIBER_STACK);
  if (old) guards_say(was);
  if (k) *low = k->low;
  return k;
}
void pion_aio_test_unmap(void *p) { stack_free(p); }
void *pion_aio_test_next_stack(char **low);
void pion_aio_test_guard_reset(void);
void *pion_aio_test_next_stack(char **low) {
  stack *k = stack_map(t_sched);
  if (k) *low = k->low;
  return k;
}
void pion_aio_test_guard_reset(void) {
  guards_say(0);
  g_one_by_one = 0;
  atomic_store(&pion_aio_test_attempts, 0);
  atomic_store(&pion_aio_test_alls, 0);
}
#endif
static void room_back(sched *s) {
#ifdef _WIN32
  (void)s; /* each has a room of its own */
#else
  if (s->nroom) munmap(s->room, (size_t)s->nroom * FIBER_STACK);
#endif
}
static stack *stack_try(sched *s) {
#ifdef PION_AIO_TESTING
  int32_t left = atomic_load(&g_stacks_left);
  if (!left) return NULL;
  if (left > 0) atomic_store(&g_stacks_left, left - 1);
#endif
  return stack_map(s);
}
static stack *stack_new(sched *s) {
  stack *k = stack_try(s);
  return !k && rings_give_way(ENOMEM) ? stack_try(s) : k;
}
/* A thread that opens groups all the time takes the one again that it, or another, left, or it would map one for each. */
static struct { stack *all; int32_t n; } g_idlers; /* `g_watch_lock` */
static JUMP PLAIN void idler_once(void) { fiber_next(t_sched, 0); } /* its stack may come back on another thread */
static void idler_main(void) {
  fiber_landed();
  for (;;) idler_once();
}
static int idler_new(sched *s) {
  pthread_mutex_lock(&g_watch_lock);
  stack *k = g_idlers.all;
  if (k) { g_idlers.all = k->next; g_idlers.n--; }
  pthread_mutex_unlock(&g_watch_lock);
  if (!k) {
    if (!(k = stack_map(s)) && !(rings_give_way(ENOMEM) && (k = stack_map(s)))) return 0;
    k->at.ip = (void *)(uintptr_t)idler_main;
    MAPPED(-1); /* it is no task's */
  }
  s->idler.stack = k;
  s->fp = s->first.fp = fp_now();
  atomic_store(&s->idler.on, s);
  return 1;
}
static void idler_leave(sched *s) {
  fp_check(s); /* a short group may never have asked the ring */
  stack *k = s->idler.stack;
  pthread_mutex_lock(&g_watch_lock);
  int keep = g_idlers.n < FIBER_WARM;
  if (keep) { k->next = g_idlers.all; g_idlers.all = k; g_idlers.n++; }
  pthread_mutex_unlock(&g_watch_lock);
  if (keep) return;
  MAPPED(1);
  stack_free(k);
}
static stack *stack_get(sched *s) {
  if (!s->idle) {
    pthread_mutex_lock(&g_watch_lock);
    int32_t n = g_stacks.n < FIBER_WARM ? g_stacks.n : FIBER_WARM;
    s->idle = stacks_take(&g_stacks.all, n, &s->idle_last);
    g_stacks.n -= n;
    if (g_stacks.unused > g_stacks.n) g_stacks.unused = g_stacks.n;
    pthread_mutex_unlock(&g_watch_lock);
    s->nidle = n;
  }
  stack *k = s->idle;
  if (!k) return stack_new(s);
  s->idle = k->next;
  if (--s->nidle < s->unused) s->unused = s->nidle;
  return k;
}
/* A task has let go of its closure, and so of its pin. `mine`: NULL, or where the thread lays what is left. Not what somebody else still looks at, as to wait for it or to cancel
 * it: that may last until behind the end of its group, so then the last one frees it. */
static __attribute__((noinline)) void record_ends(task *t, slot *s, uint64_t is, tray **mine) {
  if (mine && (is & PINS) == 1 && is >> GEN_AT < (uint64_t)MAX_GEN && (*mine || (*mine = tray_new())) && (*mine)->n < ON_TRAY) {
    wake_free(atomic_load(&t->wake_fd));
    atomic_store_explicit(&s->state, is - 1, memory_order_relaxed);
    tray_put(*mine, s);
  } else {
    io_ref(t->io);
    unpin(s);
  }
}
static void record_left(task *t, tray **mine) {
  gap(37);
  slot *s = slot_at(t->self);
  uint64_t is = atomic_load_explicit(&s->state, memory_order_acquire); /* closed, so there are never more pins */
  tray *a = mine ? *mine : NULL;
  if (a && a->n < ON_TRAY && (is & PINS) == 1 && is >> GEN_AT < (uint64_t)MAX_GEN && atomic_load_explicit(&t->wake_fd, memory_order_relaxed) < 0) { /* nearly each, so without a call */
    atomic_store_explicit(&s->state, is - 1, memory_order_relaxed);
    tray_put(a, s);
  } else record_ends(t, s, is, mine);
}
/* What is left to do once a task is over, and the next one. Apart from `fiber_once`: the compiler would use what that one knew
 * of the thread before, and the task may have come back on another. First what is the program's own, which may take
 * long, or wait with the whole thread (`in_release`). So until that is done this thread is outside, and nothing here asks for
 * anything that is the thread's: all that does is `AWAY`. NULL: its others are at another thread. */
static AWAY sched *fiber_over(fiber *me) {
  pion_aio_task_end(); /* as a rule the program told that already */
  pion_rc_dec(me->closure);
  me->closure = NULL;
  if (me->owns != &g_owns_none) own_drop(me);
#ifdef HELD
  if (__builtin_expect(gate_in(), 0) && stays_late() == 3) return NULL;
#endif
  sched *s = t_sched;
#ifdef HELD
  s->nstays -= me->counted; /* nobody takes that back any more */
#endif
  s->since = 0;
  if (me->waited) here_drop(s, me);
  if (me->from) taken_over(me); /* before its group may be over, and with that who has the seat */
  group *g = me->leaves;
  me->leaves = NULL;
  s->none.stack = me->stack;
  turn_remains(s);
  record_left(&record_of(me)->t, &s->tray); /* from here on `me` may be another's */
  task_gone(g); /* and the group be over, on another thread too */
  return s;
}
#ifdef HELD
static JUMP PLAIN void held_over(void);
#ifndef _WIN32
static AWAY _Noreturn void held_last(void);
#endif
#endif
static AWAY PLAIN void fiber_done(fiber *me) {
  sched *s = fiber_over(me);
#ifdef HELD
#ifndef _WIN32
  if (!s && t_helm.alone) held_last();
#endif
  if (!s) { held_over(); return; }
#endif
  fiber_next(s, 1);
}
/* One task. `JUMP`: a part of nobody, since the compiler would keep where the thread's own things are (arm64 has that in a
 * register), and the next task may have this stack on another thread. So nothing in here uses any of them behind `run`.
 * `PLAIN`, as `fiber_done`: nor what the sanitizer had for this stack, which by then belonged to another task. And `over` lies in
 * memory: a compiler would keep it in a register, and GCC 11 took the one by which a profiler knows where a task ends (%rbp). */
static JUMP PLAIN void fiber_once(void) {
  fiber *me = t_sched->cur, *volatile over = me;
  void (*run)(void *) = me->run;
  me->run = NULL; /* it has begun */
  me->waited = me->took = me->owes = 0;
  GATE_OUT();
  run(me->closure);
  fiber_done(over); /* comes back as another task */
}
static void fiber_main(void) {
  fiber_landed();
  for (;;) fiber_once();
}
/* NULL: there is no memory, not for a stack either. A task gets that only when it begins, which it can as soon as another
 * one is over: so its thread needs to be sure of one that is idle now. */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_records; /* so many were made */
#endif
static fiber *fiber_new(sched *s, tray *of, slot **used) { /* `s` NULL: by a thread that has no part in these tasks, so theirs finds a stack for it */
  if (s && !s->idle) {
    stack *k = stack_get(s);
    if (!k) return NULL;
    stack_put(s, k);
  }
  *used = tray_take(of);
  record *r = *used ? (*used)->p : calloc(1, sizeof *r);
  if (!r) return NULL;
  fiber *f = &r->f;
  if (*used) {
    f->stack = NULL;
    f->shadow = NULL;
#ifdef PION_AIO_TESTING /* the last one may have run at another thread, by whose turns and rounds all of this counted: whoever goes by it is lost */
    f->turn = f->able = f->until = INT64_MAX / 2;
    f->seen = f->lap = f->nth = f->called = f->owes_at = UINT32_MAX / 2;
    f->more = INT32_MAX / 2;
    f->took = f->owes = 1;
#endif
  } else {
    f->owns = &g_owns_none;
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_records, 1);
#endif
  }
  atomic_store_explicit(&f->on, s, memory_order_relaxed); /* nobody knows of it yet */
  f->fp = s ? s->fp : fp_now();
  return f;
}
static void fiber_give(fiber *f, task *t) {
  f->of = f->t = t;
  f->g = NULL;
  f->as = f->nth = f->lap = 0;
  f->able = f->until = 0; /* so `turn` and `more` are another task's, see `crew_ready` */
#ifdef HELD
  f->bound = 0;
  f->inside = 0;
  f->stuck = 0;
#else
  f->stays = 0;
#endif
  f->pace = f->due = f->step = 0;
  f->roams = 0; /* and up to `gives`: all of these are one word */
  f->moves = f->brought = f->ahead = 0;
  f->checked = 0;
  f->is_long = 0;
  f->gives = 0;
  f->seen = 0;
  f->late = 0;
  t->fib = f;
}
/* It begins when the caller waits next, or somewhere else before that. Even on this thread, a task of another Io
 * with several cores has counts of its own. */
static int fiber_start(fiber *f, void *run, void *closure, int waits) { /* 1: it let others go first */
  f->run = (void (*)(void *))(uintptr_t)run;
  f->closure = closure;
  group *g = f->of->in;
  if (g->at) {
    if (!g->shared) {
      pion_enter_mt();
      g->shared = 1;
    }
    pion_rc_freeze(closure); /* by now: who takes it from here cannot, while this thread goes on */
    sched *s = t_sched;
    if (s && !g->apart && atomic_load_explicit(&f->on, memory_order_relaxed) == s && g->root == g->at && g->io->strict && atomic_load_explicit(&g->io->cores, memory_order_relaxed) == 2) {
      /* `Auto` with `cores=1`: this hired thread is the only one that runs tasks of this Io, so no other seat can steal from `v->fresh`. */
      f->ahead = 1;
      s->nahead++;
      busy_add(s, 1);
      fiber_ready(f);
      if (waits || s->nahead < AHEAD) return 0;
      fiber_turn_amid();
      return 1;
    }
    if (fresh_add(g->at, f, waits) < AHEAD || !t_sched) return 0;
    fiber_turn_amid();
    return 1;
  }
  sched *s = f->on;
  if (s->as) pion_rc_freeze(closure); /* the caller's own counts, the new task uses the thread's */
  f->ahead = 1;
  s->nahead++;
  busy_add(s, 1);
  if (atomic_load_explicit(&s->busy, memory_order_relaxed) == 1) tasks_go_on(s);
  fiber_ready(f);
  if (s->nahead < AHEAD) return 0;
  fiber_turn_amid();
  return 1;
}
/* A thread that is about to run tasks, on whichever stack it is: where it is once one has no stack left (`out_of_stack`), and on Windows where its own
 * one lies, for `fiber_jump`. */
#ifdef _WIN32
static void stack_begins(sched *s) {
  ULONG left = STACK_LEFT;
  SetThreadStackGuarantee(&left);
  __asm__("movq %%gs:0x08, %0\n\tmovq %%gs:0x1478, %1" : "=r"(s->first.at.high), "=r"(s->first.at.low));
}
static void stack_ends(void *alt) { (void)alt; }
#else
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_alts;
int32_t pion_aio_test_alts(void);
int32_t pion_aio_test_alts(void) { return atomic_load(&g_alts); }
#define ALTS(n) atomic_fetch_add(&g_alts, n)
#else
#define ALTS(n) (void)0
#endif
static void *alt_new(void) {
  void *at = NULL;
#if !defined(__APPLE__) || !defined(__SANITIZE_ADDRESS__) /* that one has its own at each thread, but in the child of a `fork`, where macOS leaves none; and at a thread's end it gives back what lay there last, ours too */
  stack_t had;
  if (!sigaltstack(NULL, &had) && (had.ss_flags & SS_DISABLE) && (at = malloc(ALT_STACK)) &&
      sigaltstack(&(stack_t){.ss_sp = at, .ss_size = ALT_STACK}, NULL)) {
    free(at);
    at = NULL;
  }
#endif
  if (at) ALTS(1);
  return at;
}
static void stack_begins(sched *s) { s->alt = alt_new(); }
/* As long as the system knows of that stack it writes to it for a signal, whoever has the memory by then: so that goes only behind it. What counts is the flag
 * alone, but without a size that would do for a stack macOS says ENOMEM and keeps it. */
static void stack_ends(void *alt) {
  if (!alt || sigaltstack(&(stack_t){.ss_size = ALT_STACK, .ss_flags = SS_DISABLE}, NULL)) return;
  free(alt);
  ALTS(-1);
}
#endif
/* With `g_watch_lock`: a number that no other thread has, nor had until so many others came. 0: all of them have one. By that a copy of what
 * threads and tasks keep is told from one of another thread that came to be at the same place (`look_judge`). */
#define NUMBERS 4096
#define NUMBER_AT 51
static uint32_t number_new(void) {
  static uint32_t last;
  uint64_t had[NUMBERS / 64] = {1};
  for (const sched *s = g_watched; s; s = s->next) had[s->number / 64] |= UINT64_C(1) << s->number % 64;
  for (int n = NUMBERS; n; n--) {
    last = (last + 1) % NUMBERS;
    if (!(had[last / 64] >> last % 64 & 1)) return last;
  }
  return 0;
}
#ifdef PION_AIO_TESTING
/* As many threads as there are numbers for: each gets another one, the next none, and once one has gone its number is there again. 0, or what
 * was wrong. */
int32_t pion_aio_test_numbers(void) {
  sched *all = calloc(NUMBERS, sizeof *all), *was;
  uint8_t had[NUMBERS] = {1};
  int32_t wrong = 0, n = 0;
  if (!all) return -1;
  pthread_mutex_lock(&g_watch_lock);
  was = g_watched;
  for (const sched *s = was; s; s = s->next) n += !had[s->number], had[s->number] = 1;
  for (int32_t i = 0; n < NUMBERS - 1; i++, n++) {
    all[i].number = number_new();
    if (had[all[i].number]) wrong = 1;
    had[all[i].number] = 1;
    all[i].next = g_watched;
    g_watched = &all[i];
  }
  if (number_new()) wrong |= 2;
  uint32_t gone = g_watched->number;
  g_watched->number = 0;
  if (number_new() != gone) wrong |= 4;
  g_watched = was;
  pthread_mutex_unlock(&g_watch_lock);
  free(all);
  return wrong;
}
#endif
/* A channel knows the thread that has it for itself by the address of its `sched`, for good (`own_sort`). One that has it outside of its calls, too, can lose
 * no tasks to another thread, and nobody who can may ever get that address. So it is not freed, but goes to the next one that opens a group. */
static _Atomic(sched *) g_owners; /* written with `g_watch_lock` */
static sched *sched_new(int hired) {
  sched *s = NULL;
  if (HALTS && !hired && atomic_load_explicit(&g_owners, memory_order_relaxed)) {
    pthread_mutex_lock(&g_watch_lock);
    if ((s = atomic_load(&g_owners))) atomic_store(&g_owners, s->next);
    pthread_mutex_unlock(&g_watch_lock);
  }
  if (!s) return calloc(1, sizeof *s);
  memset(s, 0, sizeof *s);
  s->owns = 1;
  return s;
}
static void sched_free(sched *s) {
  if (!HALTS || !s->owns) { free(s); return; }
  pthread_mutex_lock(&g_watch_lock);
  s->next = atomic_load(&g_owners);
  atomic_store(&g_owners, s);
  pthread_mutex_unlock(&g_watch_lock);
}
static _Atomic int32_t g_in_line; /* some thread has had tasks. From then on all who wait for a `Mutex` stand in one line (`thread_gets`) */
#ifdef HELD
/* Whose counts one that is held has. In the child of a `fork` that may be one with those of its thread. */
static uint32_t counts_as(const fiber *f) { return f->as ? f->as : atomic_load(&f->on)->base; }
#endif
/* Whoever cancels a task finds where it waits. With the lock of its Io, as `fiber_tell`. */
static void task_waits_in(task *t, sched *s) {
  mu_lock(&t->io->lock);
  t->inner = s;
  mu_unlock(&t->io->lock);
}
static int32_t sched_enter(int no_ring, int hired) {
  sched *s = t_sched;
  if (!s) {
    if (!(s = sched_new(hired))) return -ENOMEM;
#ifdef __linux__
    s->aio.fd = -1;
    /* A hired thread ends with its `Io`, and its ring goes with it (`keeper_end`): with one `Io` after the other the kernel would get behind. So
     * beyond `RINGS_CLOSED` of them in a second the next ones begin with an epoll set. */
    if (hired && !no_ring && !ring_to_try()) no_ring = 1;
#endif
    int32_t e = ring_begin(s, no_ring);
#ifdef __linux__
    /* The kernel may refuse it although `open` got one: that is a small one for the try, this one wants 256 KB in one piece before Linux 6.10. Or the
     * program has locked itself in since. */
    if (e < 0 && hired && !no_ring) e = ring_begin(s, 1);
#endif
    if (e < 0) { sched_free(s); return e; }
    if (!idler_new(s)) {
      room_back(s);
      ring_end(s);
      sched_free(s);
      return -ENOMEM;
    }
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, watch_stacks);
    stack_begins(s);
#ifdef HELD
    if (t_helm.held) s->first.stack = t_helm.held->stack; /* for the sanitizers: what the thread does is done there */
    s->base = t_helm.held ? counts_as(t_helm.held) : t_aside ? t_aside->as : 0;
    s->gives_first = 1; /* nobody knows yet how long turns take here */
#else
    s->base = t_aside ? t_aside->as : 0;
#endif
    s->cur = &s->first;
    s->held_at = s->held_beat = -1;
    atomic_store_explicit(&s->let_go_in, -1, memory_order_relaxed);
    atomic_store_explicit(&s->late_at, -1, memory_order_relaxed);
    pthread_mutex_init(&s->mu, NULL);
    atomic_store(&s->first.on, s);
    s->runs = &t_task;
#if defined(__SANITIZE_THREAD__)
    s->first.shadow = __tsan_get_current_fiber();
#endif
    pthread_mutex_lock(&g_watch_lock);
    watch_begin(); /* else nobody says who holds up the others */
    s->number = s->lap.nth = number_new();
    s->enters |= (int64_t)s->number << NUMBER_AT;
    s->next = g_watched;
    g_watched = s;
    pthread_mutex_unlock(&g_watch_lock);
    if (!atomic_load(&g_in_line)) atomic_store(&g_in_line, 1);
    t_sched = s;
    if ((s->outer = t_task)) task_waits_in(s->outer, s);
    gate_opens();
  }
  s->groups++;
  return 0;
}
static void sched_exit(void) {
  sched *s = t_sched;
  if (--s->groups) return;
  if (s->outer) task_waits_in(s->outer, NULL);
#ifdef FIBER_STATS
  fprintf(stderr, "aio fibers: %lld switches, %lld enters\n", (long long)s->switches, (long long)(s->enters & ((INT64_C(1) << NUMBER_AT) - 1)));
#endif
  pthread_mutex_lock(&g_watch_lock);
  for (sched **at = &g_watched; *at; at = &(*at)->next)
    if (*at == s) { *at = s->next; break; }
  pthread_mutex_unlock(&g_watch_lock);
  idler_leave(s);
  stacks_leave(s->idle, s->idle_last, s->nidle); /* the next one to open a group may want them; else `stall_watch` gives them back */
  room_back(s);
  while (atomic_load(&s->posting)) sched_yield(); /* `fiber_post` */
  stack_ends(s->alt);
#ifdef __linux__
  aio_close(s);
#endif
  ring_end(s);
  trays_free(s->tray);
  if (s->party) atomic_fetch_or(&g_parties, s->party); /* its tasks are all over, so none waits with it any more */
#ifdef PION_AIO_TESTING
  if (atomic_load(&s->called) || atomic_load(&s->wave.of)) say_last("aio: a thread ends, and seems to have tasks that were called for a lock\n");
#endif
  t_sched = NULL;
  gate_closes(1);
  pthread_mutex_destroy(&s->mu);
  sched_free(s);
}
