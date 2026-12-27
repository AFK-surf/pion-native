/* The ring of a thread with tasks of its own on Windows is a completion port. A part of `pion_aio_fiber.h`.
 *
 * As on macOS a task only waits here until its socket can be read or written, and then does that itself when its turn has
 * come: so data stay with the system until somebody wants them, and no buffer is held meanwhile. From Windows 11 and Server
 * 2022 on the socket itself tells the port (`pion_aio_fiber_notes.h`). Before, and for all but one of the threads that wait
 * for the same socket, AFD does, the driver behind Windows' sockets. It answers questions like `poll` through the port
 * (`asked`): the way of libuv, mio and wepoll, on every Windows, though Microsoft has no document for it.
 *
 * To AFD each wait is a question of its own. The system writes into it until its packet came, whatever became of the wait
 * meanwhile. So it is never on the task's stack, and one that was left early is taken back (`CancelIoEx`) and free again
 * only then. The port is also what other threads wake this one with (`sched_poke`), and the times are the thread's own
 * (`timers`). Files go to the threads of the `Io` that do the same for its batches. */
enum { KEY_ASKED, KEY_WAKE, KEY_TIME }; /* anything else is a handle */
#define AFD_POLL 0x00012024 /* IOCTL_AFD_POLL */
enum { AFD_RECEIVE = 1, AFD_SEND = 4, AFD_DISCONNECT = 8, AFD_ABORT = 0x10, AFD_LOCAL_CLOSE = 0x20, AFD_ACCEPT = 0x80, AFD_CONNECT_FAIL = 0x100 };
#define TAKEN_BACK ((NTSTATUS)0xC0000120) /* STATUS_CANCELLED */
#define AT_ONE 64 /* questions through one handle: to take one back the system goes through all that are open there */
struct asked {
  IO_STATUS_BLOCK io;
  struct {
    LARGE_INTEGER until;
    ULONG n, alone;
    struct { HANDLE h; ULONG events; NTSTATUS status; } one;
  } what;
  fiber *f;            /* NULL: nobody waits for it any more */
  asked *next;         /* among those of its socket, or among the spare ones */
  slot *of;
  HANDLE afd;
  int32_t listed;      /* it is among those of its socket, whose lock this needs */
  int32_t flying;      /* the system has it */
};
struct asked_block {
  struct asked_block *next;
  HANDLE afd;
  asked all[AT_ONE];
};
static unsigned ring_ready(const ring *r) { (void)r; return 0; } /* whatever it told of can go on already */
#include "pion_aio_fiber_notes.h"

static int32_t asked_more(ring *r) {
  static WCHAR name[] = L"\\Device\\Afd\\Pion";
  UNICODE_STRING u = {sizeof name - sizeof *name, sizeof name, name};
  OBJECT_ATTRIBUTES a;
  IO_STATUS_BLOCK io;
  struct asked_block *b = calloc(1, sizeof *b);
  if (!b) return -ENOMEM;
  InitializeObjectAttributes(&a, &u, 0, NULL, NULL);
  NTSTATUS e = g_win.open(&b->afd, SYNCHRONIZE, &a, &io, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, 0, NULL, 0);
  if (e) { free(b); return win_error(g_win.error(e)); }
  if (!CreateIoCompletionPort(b->afd, r->port, KEY_ASKED, 0) ||
      !SetFileCompletionNotificationModes(b->afd, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE)) {
    int32_t bad = last_error();
    CloseHandle(b->afd);
    free(b);
    return bad;
  }
  b->next = r->blocks;
  r->blocks = b;
  for (int i = AT_ONE; i--;) {
    b->all[i].afd = b->afd;
    b->all[i].next = r->spare;
    r->spare = &b->all[i];
  }
  return 0;
}
static void asked_spare(ring *r, asked *q) {
  q->next = r->spare;
  r->spare = q;
}
static void take_back(const asked *q) { CancelIoEx(q->afd, (OVERLAPPED *)(void *)(uintptr_t)&q->io); }
/* Of all who asked about one socket AFD tells only the first, and that one also of what another one asked for: it hears of
 * room, though it asked for something to read. Once it was told, or took its question back, the others hear nothing any
 * more, whatever comes. So when one goes on, let all the others try too, each on its own thread, as for a close, and ask
 * anew. Also when it goes on early: its packet may already be on the way. With the socket's lock. Take the whole list off
 * once, so none of the packets wakes a later wait. */
static void ask_again(slot *s, const asked *answered) {
  for (asked *q = s->asks; q; q = q->next) {
    q->listed = 0;
    if (q != answered) take_back(q);
  }
  s->asks = NULL;
}
/* Its task goes on, for whatever reason. */
static void asked_left(ring *r, asked *q) {
  slot *s = q->of;
  mu_lock(&s->mu);
  if (q->listed) ask_again(s, q->flying ? NULL : q);
  mu_unlock(&s->mu);
  q->f = NULL;
  if (!q->flying) asked_spare(r, q); /* else free once its packet came */
}
/* `s` is closed, or sends no more (`mute`), which the system tells nobody who waits until there is room. */
static void asks_end(slot *s, int mute) {
  mu_lock(&s->mu);
  if (mute) atomic_store(&s->mute, 1);
  ask_again(s, NULL);
  for (const home *h; (h = atomic_load(&s->home)) && h->port && !PostQueuedCompletionStatus(h->port, mute ? NOTE_OUT : NOTE_ERR, (ULONG_PTR)key_of(s), NULL);) {
    mu_unlock(&s->mu); /* there is no memory for it: but without a word somebody would wait there for ever */
    Sleep(1);
    mu_lock(&s->mu);
  }
  mu_unlock(&s->mu);
}
static void fiber_got(fiber *f, int32_t res) {
  if (f->w.at.next) note_left(&f->on->r, &f->w.at);
  if (f->w.q) asked_left(&f->on->r, f->w.q);
  f->w.q = NULL;
  timer_off(f->on, f);
  f->res = res;
  f->in_ring = 0;
  fiber_ready(f);
  gap(13);
}
static void op_cancel(fiber *f) { fiber_got(f, -ECANCELED); }
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_asked(int32_t lost) {
  const ring *r = t_sched ? &t_sched->r : NULL;
  if (!r || !lost) return r ? r->flying : 0;
  int32_t n = -r->flying;
  for (const struct asked_block *b = r->blocks; b; b = b->next) n += AT_ONE;
  for (const asked *q = r->spare; q; q = q->next) n--;
  return n;
}
#endif
/* What the packet of a question says. An answer about no socket at all is none. */
static int32_t answer_of(const asked *q) {
  NTSTATUS e = q->io.Status;
  if (e == TAKEN_BACK) return 0; /* `ask_again`: the call itself knows what became of it */
  return e < 0 ? win_error(g_win.error(e)) : q->what.n ? 0 : -EAGAIN;
}

/* ---- Asking the port ----
 * The port's own limit is as coarse as the system's clock tick, up to 15.6 ms. So for what ends sooner than in `FINE` a
 * timer puts a packet there. It stays set when it goes off sooner than needed: that wakes the thread once in vain, and
 * to set it takes three calls. */
#define FINE 1000000000 /* ns */
#define LOOK_UP 5000    /* ms: should a wake have failed for want of memory, the thread sees it then */
static int fine_begin(ring *r) {
  if (!r->timer) {
    if (r->coarse || !g_win.packet || !g_win.bind || !g_win.unbind) return 0;
    r->coarse = 1;
    r->timer = CreateWaitableTimerExW(NULL, NULL, 2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!r->timer) r->timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS); /* before Windows 10 1803 */
    if (!r->timer) return 0;
    if (g_win.packet(&r->packet, MAXIMUM_ALLOWED, NULL)) { CloseHandle(r->timer); r->timer = NULL; return 0; }
  }
  return 1;
}
static int fine_set(ring *r, int64_t wait) { /* 1: a packet comes by then */
  int64_t at = now_ns() + wait;
  if (r->goes_at && r->goes_at <= at) return 1;
  if (!fine_begin(r)) return 0;
  LARGE_INTEGER due = {.QuadPart = -(wait + 99) / 100};
  BOOLEAN gone = 0;
  r->goes_at = 0;
  if (g_win.unbind(r->packet, TRUE) == STATUS_PENDING) return 0; /* it goes off right now */
  if (!SetWaitableTimer(r->timer, &due, 0, NULL, NULL, FALSE) || g_win.bind(r->packet, r->port, r->timer, (void *)KEY_TIME, NULL, 0, 0, &gone)) return 0;
  r->goes_at = at;
  return 1;
}
static void sched_poke(sched *s) {
  if (!atomic_exchange(&s->r.rung, 1) && !PostQueuedCompletionStatus(s->r.port, 0, KEY_WAKE, NULL)) atomic_store(&s->r.rung, 0);
}
/* `wait`: so long until something came, at most, in ns; 0 not at all. */
static void ring_ask(sched *s, int64_t wait) {
  ring *r = &s->r;
  OVERLAPPED_ENTRY got[TURN];
  ULONG n = 0;
  s->unasked = 0;
  if (has_enough(s)) return;
  wait = timer_wait(s, wait);
  int64_t ms = wait >= LOOK_UP * INT64_C(1000000) || (wait && wait <= FINE && fine_set(r, wait)) ? LOOK_UP : (wait + 999999) / 1000000;
  if (wait) falls_asleep(s);
  DWORD e = port_ask(r, got, TURN, &n, (DWORD)ms);
  if (wait) wakes_up(s);
  s->enters++;
  if (e) {
    n = 0; /* it may say anything then */
    if (e != WAIT_TIMEOUT) {
      fprintf(stderr, "aio: a completion port failed: %lu\n", e); /* nobody could be told to go on */
      abort();
    }
    if (atomic_load(&s->posted) || atomic_load(&s->told)) sched_heard(s);
  }
  s->owed = 2 * TURN;
  if (s->crewed || s->timers) s->now = turns_now(); /* nobody else needs it */
  int32_t told = 0, fed = r->fed;
  r->fed = 0;
  while (n > 0) {
    for (ULONG i = 0; i < n; i++) {
      if (got[i].lpCompletionKey == KEY_WAKE) {
        atomic_store(&r->rung, 0); /* before it looks what for: who comes from here on rings again */
        sched_heard(s);
      } else if (got[i].lpCompletionKey == KEY_TIME) r->goes_at = 0;
      else if (got[i].lpCompletionKey != KEY_ASKED) fed |= note_came(r, (int64_t)got[i].lpCompletionKey, (int32_t)got[i].dwNumberOfBytesTransferred);
      else {
        asked *q = (asked *)(void *)got[i].lpOverlapped;
        q->flying = 0;
        r->flying--;
        if (!q->f) { asked_spare(r, q); continue; }
        fiber_got(q->f, answer_of(q));
        fed = 1;
      }
    }
    told += (int32_t)n;
    if (n < TURN || !is_apart(s) || port_ask(r, got, TURN, &n, 0)) n = 0;
  }
  if (!s->seats) crews_fed(s, fed);
  fiber *f;
  for (int left = timer_turn(told); (f = timer_due(s, left)); left--) fiber_got(f, -ECANCELED);
  if (s->crewed) s->owed = 0; /* it is asked each turn */
}
static int32_t ring_begin(sched *s, int no_ring) {
  (void)no_ring;
  s->wake_fd = -1;
  s->r.port = port_new();
  if (!s->r.port) return last_error();
  notes_begin(&s->r);
  return 0;
}
/* No task waits any more, but what the last ones left early may still be under way. */
static void ring_end(sched *s) {
  ring *r = &s->r;
  while (r->flying > 0) {
    OVERLAPPED_ENTRY got[TURN];
    ULONG n = 0;
    if (!GetQueuedCompletionStatusEx(r->port, got, TURN, &n, 1000, FALSE)) {
      n = 0;
      for (const struct asked_block *b = r->blocks; b; b = b->next)
        for (int i = 0; i < AT_ONE; i++) if (b->all[i].flying) take_back(&b->all[i]);
    }
    for (ULONG i = 0; i < n; i++) {
      if (got[i].lpCompletionKey != KEY_ASKED) continue;
      ((asked *)(void *)got[i].lpOverlapped)->flying = 0;
      r->flying--;
    }
  }
#ifdef PION_AIO_TESTING
  for (const struct asked_block *b = r->blocks; b; b = b->next)
    for (int i = 0; i < AT_ONE; i++) if (b->all[i].flying) { fprintf(stderr, "aio: the system still writes into a question whose thread is over\n"); abort(); }
  if (r->nwants) { fprintf(stderr, "aio: a thread is over that was to tell the system of %d more sockets\n", r->nwants); abort(); }
#endif
  for (struct asked_block *b = r->blocks, *next; b; b = next) {
    next = b->next;
    CloseHandle(b->afd);
    free(b);
  }
  if (r->timer) {
    g_win.unbind(r->packet, TRUE);
    CloseHandle(r->packet);
    CloseHandle(r->timer);
  }
  if (!r->home) CloseHandle(r->port);
  else { /* sockets may still have it for theirs */
    atomic_store(&r->home->over, 1);
    home_drop(r->home);
  }
}

/* ---- Waiting ---- */
static int32_t fiber_stop(sched *s, int64_t deadline) {
  fiber *me = s->cur;
  timer_on(s, me, deadline);
  me->in_ring = 1;
  fiber_park(s);
  return me->res;
}
static AWAY int32_t fiber_sleep(int64_t deadline) { return fiber_stop(t_sched, deadline); }
/* What the system itself knows a socket by, when a provider in between gave out another number. */
static HANDLE base_of(int fd) {
  static const DWORD ways[] = {0x48000022 /* SIO_BASE_HANDLE */, 0x4800001D /* SIO_BSP_HANDLE_POLL */};
  SOCKET s = sock_of(fd), base;
  DWORD n;
  if (!g_net.at_once)
    for (int i = 0; i < 2; i++)
      if (!WSAIoctl(s, ways[i], NULL, 0, &base, sizeof base, &n, NULL, NULL)) return (HANDLE)base;
  return (HANDLE)s;
}
static AWAY int32_t fiber_poll(int fd, short events, slot *of, int64_t deadline) {
  sched *s = t_sched;
  ring *r = &s->r;
  fiber *me = s->cur;
#ifdef PION_AIO_TESTING
  void (*full)(void) = deadline == FOREVER ? NULL : atomic_exchange(&g_on_full, NULL);
  if (full) { /* as on the other systems: what it does is heard of before the question is asked */
    full();
    sched_ask(s, 0);
    if (!me->firm && me->of && (atomic_load(&me->of->cancel) == 1 || atomic_load(&me->of->io->closing))) return -ECANCELED;
  }
#endif
  int side = (events & POLLOUT) != 0;
  gap(25);
  if (r->home && note_wait(s, of, side)) {
    if (is_closing(of) || (side && atomic_load(&of->mute))) { /* its packet may have been there before, for nobody */
      note_left(r, &me->w.at);
      return 0;
    }
    gap(12);
    return fiber_stop(s, deadline);
  }
  int32_t bad = r->spare ? 0 : asked_more(r);
  if (bad) return bad;
  asked *q = r->spare;
  r->spare = q->next;
  q->what.until.QuadPart = INT64_MAX;
  q->what.n = 1;
  q->what.alone = 0;
  q->what.one.h = base_of(fd);
  q->what.one.status = 0;
  /* That the peer sends no more is no reason to write, or a task that waits for room would go round and round. */
  q->what.one.events = side ? AFD_SEND | AFD_ABORT | AFD_CONNECT_FAIL | AFD_LOCAL_CLOSE
                            : AFD_RECEIVE | AFD_DISCONNECT | AFD_ABORT | AFD_ACCEPT | AFD_LOCAL_CLOSE;
  q->io.Status = STATUS_PENDING;
  NTSTATUS e = TAKEN_BACK;
  mu_lock(&of->mu);
  if (!side || !atomic_load(&of->mute))
    e = g_win.ask(q->afd, NULL, NULL, q, &q->io, AFD_POLL, &q->what, sizeof q->what, &q->what, sizeof q->what);
  q->flying = e == STATUS_PENDING;
  if (q->flying) { /* a close either finds it there, or was before, and is seen below */
    q->listed = 1;
    q->next = of->asks;
    of->asks = q;
  }
  mu_unlock(&of->mu);
  if (!q->flying) { /* it is so already, or cannot be asked: no packet comes */
    q->io.Status = e;
    int32_t res = answer_of(q);
    asked_spare(r, q);
    if (!e) { /* As if a packet had told of it: so it stands in line while the ring is asked, and counts there. Whoever is always
               * fast would else go round and round in front of the rest, and with a crowd of those no crew would begin. */
      r->fed = 1;
      fiber_ready(me);
      fiber_park(s);
    }
    return res;
  }
  q->f = me;
  q->of = of;
  r->flying++;
  me->w.q = q;
  if (is_closing(of)) take_back(q);
  gap(12);
  return fiber_stop(s, deadline);
}
#include "pion_aio_fiber_files.h"
