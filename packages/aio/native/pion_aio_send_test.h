/* Several tasks that send on one connection (`pion_aio_send.h`). A part of `pion_aio_test.c`, for every implementation: each
 * test runs with threads that are tasks, and with tasks of `Fibers` where there are any. */
void pion_aio_test_send_breaks(int32_t what), pion_aio_test_send_gap(int64_t (*f)(int32_t at, int64_t n)), pion_aio_test_send_counts(int64_t *out);
int32_t pion_aio_test_send_line(int64_t h);
enum { S_FREE, S_ONE, S_SOME, S_LEFT };
enum { S_LOCKS, S_TOGETHER, S_PARTS, S_CAME, S_CALLED, S_STAYED, S_COUNTS };
static int64_t s_count(int what) {
  int64_t n[S_COUNTS];
  pion_aio_test_send_counts(n);
  return n[what];
}
/* As `UNTIL`, but tasks may share this thread, so it waits in a way that lets them go on. */
#ifdef _WIN32
#define TILL_SLEEPS 2000 /* us: a tick may take 16 ms */
#else
#define TILL_SLEEPS 200
#endif
#define TILL(what) for (int64_t since = now_us(); !(what);) IS(pion_aio_sleep(io, now_us() - since > TILL_SLEEPS), 0)

/* ---- The other side ----
 * What one sends says whose it is, which one of those, and how long; what follows can be told from that. So whoever reads knows
 * at once when a part is not whole or came between the pieces of another. */
enum { WHO = 40, NTH = 64, HEAD = 8, PART_MOST = 9 << 20, PERIOD = 65521 };
/* Twice as much as a connection holds while nobody reads: 172 KB on Linux, 192 KB on macOS (`s_pair`). */
#ifdef _WIN32
enum { HUGE_PART = 900 << 10 };
#else
enum { HUGE_PART = 400 << 10 };
#endif
static uint8_t g_bytes[2 * PERIOD]; /* anything, twice */
static const uint8_t *s_bytes(int who, int nth, uint32_t i) { return g_bytes + (i + (uint32_t)who * 4099 + (uint32_t)nth * 257) % PERIOD; } /* so many */
static uint8_t *s_part(int who, int nth, int32_t len) {
  uint8_t *p = malloc((size_t)len);
  CHECK(p && len >= HEAD);
  p[0] = (uint8_t)who;
  p[1] = (uint8_t)nth;
  p[2] = 0xA5;
  p[3] = 0x5A;
  for (int i = 0; i < 4; i++) p[4 + i] = (uint8_t)(len >> 8 * i);
  for (int32_t i = HEAD, n; i < len; i += n) memcpy(p + i, s_bytes(who, nth, (uint32_t)i), (size_t)(n = len - i < PERIOD ? len - i : PERIOD));
  return p;
}
#define EVER INT64_MAX
typedef struct {
  int fd, from;            /* `from`: the end that sends to it */
  pthread_t t;
  unsigned moods;          /* 0: it reads what there is. Else in pieces, with pauses */
  _Atomic int64_t reads;   /* so many bytes, and the next ones only when this grows */
  _Atomic int64_t bytes;   /* so many came */
  int broken;              /* what came were not whole parts, or those of one were not in order */
  int half;                /* it ended inside one */
  int last[WHO], n;
  uint8_t came[WHO][NTH], order[WHO * NTH];
} other_side;
static unsigned s_any(unsigned *x, unsigned n) { /* below `n`; `*x` is never 0 */
  *x ^= *x << 13;
  *x ^= *x >> 17;
  *x ^= *x << 5;
  return *x % n;
}
static void *reads_parts(void *p) {
  other_side *o = p;
  enum { ROOM = 1 << 16 };
  uint8_t *x = malloc(ROOM), h[HEAD];
  uint32_t at = 0, len = HEAD;
  for (;;) {
    int64_t most = o->reads - o->bytes, some = o->moods ? 1 + s_any(&o->moods, s_any(&o->moods, 3) ? ROOM - 1 : 40) : ROOM;
    if (most <= 0) { usleep(100); continue; }
    int n = get(o->fd, x, (size_t)(some < most ? some : most));
    if (n <= 0) break;
#ifdef __linux__ /* else what was read may be confirmed 40 ms later, and for so long there is no room again to send into */
    CHECK(!setsockopt(o->fd, IPPROTO_TCP, TCP_QUICKACK, &(int){1}, sizeof(int)));
#endif
    for (int i = 0, k; i < n && !o->broken; i += k) {
      k = n - i < (int)(len - at) ? n - i : (int)(len - at);
      if (at < HEAD) {
        memcpy(h + at, x + i, (size_t)k);
        if ((at += (uint32_t)k) < HEAD) continue;
        len = h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24;
        if (h[0] >= WHO || h[1] >= NTH || h[2] != 0xA5 || h[3] != 0x5A || len < HEAD || len > PART_MOST || h[1] < o->last[h[0]]) { o->broken = 1; break; }
      } else {
        k = k < PERIOD ? k : PERIOD;
        if (memcmp(x + i, s_bytes(h[0], h[1], at), (size_t)k)) o->broken = 1;
        at += (uint32_t)k;
      }
      if (at < len || o->broken) continue;
      o->last[h[0]] = h[1] + 1;
      if (o->n < WHO * NTH) o->order[o->n++] = h[0];
      o->came[h[0]][h[1]]++;
      at = 0;
      len = HEAD;
    }
    o->bytes += n;
    if (o->moods && !s_any(&o->moods, 40)) nap((int)s_any(&o->moods, 3));
  }
  o->half = at > 0;
  free(x);
  return NULL;
}
static int64_t s_pair(int64_t io, int64_t l, other_side *o, unsigned moods) {
  int small = 8 << 10, room = 0;
  int64_t c;
  memset(o, 0, sizeof *o);
  o->moods = moods;
  /* Most of what goes out has to wait. Not so on the other side: with less room there than one packet of loopback has Linux
   * waits 200 ms before it sends the next. But Windows Server 2022 now and then takes all of `HUGE_PART` there though nobody
   * reads, and then nobody has to wait behind it. */
#ifndef __linux__
  room = 64 << 10;
#endif
  c = pair_with(io, l, &o->fd, room);
  o->from = pion_aio_test_fd(c);
  CHECK(!setsockopt(o->from, SOL_SOCKET, SO_SNDBUF, (void *)&small, sizeof small));
  CHECK(!pthread_create(&o->t, NULL, reads_parts, o));
  return c;
}
static void s_end(int64_t io, int64_t c, other_side *o) { /* all that went out is there afterwards */
  pion_aio_close(io, c);
  o->reads = EVER;
  CHECK(!pthread_join(o->t, NULL));
  hang_up(o->fd);
}

/* ---- Those that send ---- */
enum { PLAIN, TASK, FIBER, MIXED };
typedef struct sends {
  void (*f)(struct sends *);
  int64_t io, c, ms;
  int32_t len, got, next; /* `next`: what its next wait says */
  int kind, who;
  _Atomic int n;
  unsigned x;
  pthread_t t;
  own_stack *own; /* set: its thread is this one, on a stack of its own */
  int64_t id;
  _Atomic int over;
  int32_t res[NTH];
} sends;
/* What is left on its stack of the call before is written over at once, as whoever has that stack next does it. */
static __attribute__((noinline)) void s_scribble(int with) {
  volatile char x[6000];
  for (int i = 0; i < (int)sizeof x; i++) x[i] = (char)with;
}
static int32_t s_send(sends *s, int nth, int32_t len, int64_t ms) {
  uint8_t *p = s_part(s->who, nth, len);
  int32_t r = pion_aio_send(s->io, s->c, p, len, ms);
  s_scribble(r);
  memset(p, 0xEE, (size_t)len); /* nobody reads it behind that */
  free(p);
  return r;
}
static void s_once(sends *s) {
  s->got = s_send(s, 0, s->len, s->ms);
  s->next = s->kind == PLAIN ? 0 : pion_aio_check(s->io);
}
static int g_sends_bound; /* 1: each task of `Fibers` has a lock while it sends, 2: every second one */
static void s_run(void *p) {
  sends *s = p;
  int bound = g_sends_bound && s->kind == FIBER && s->who % g_sends_bound == 0;
  if (bound) pion_aio_stay(1);
  s->f(s);
  if (bound) pion_aio_stay(-1);
  s->over = 1;
  if (s->kind != PLAIN) pion_aio_task_end();
}
static void *s_main(void *p) {
  sends *s = p;
  if (s->kind == TASK) pion_aio_task_begin(s->id);
  s_run(s);
  return NULL;
}
static void s_go(sends *s) {
  if (s->kind == FIBER) {
    s->id = pion_aio_task_start(s->io, (void *)(uintptr_t)s_run, s, NULL, 0);
    CHECK(s->id > 0);
    return;
  }
  if (s->kind == TASK) CHECK((s->id = pion_aio_test_task(s->io)) > 0);
  if (s->own) own_stack_starts(s->own, s_main, s);
  else CHECK(!pthread_create(&s->t, NULL, s_main, s));
}
static void s_wait(sends *s) {
  int64_t io = s->io;
  TILL(s->over);
  if (s->kind != FIBER) CHECK(!pthread_join(s->t, NULL));
}
static void s_enter(int64_t io, int kind) { if (kind != PLAIN) IS(pion_aio_group_enter(io), 0); }
static void s_leave(int kind) { if (kind != PLAIN) pion_aio_group_exit(); }

/* A line: the first one has more to send than there is room for, and nobody reads more than its first byte. The others are behind
 * it, one by one. */
typedef struct { other_side o; int64_t io, c; int n; sends s[WHO]; } a_line;
static void s_line(a_line *w, int64_t io, int64_t l, int kind, int behind) {
  w->io = io;
  w->c = s_pair(io, l, &w->o, 0);
  w->o.reads = 1;
  w->n = behind + 1;
  for (int i = 0; i <= behind; i++)
    w->s[i] = (sends){.f = s_once, .io = io, .c = w->c, .ms = -1, .len = i ? 60 + i : HUGE_PART, .kind = kind, .who = i, .got = 1};
}
static int s_line_goes(a_line *w) { /* whether the other side has something of the first one: with a limit that may be over before */
  int64_t io = w->io;
  s_enter(io, w->s[0].kind);
  for (int i = 0; i < w->n; i++) {
    int64_t came = s_count(S_CAME);
    s_go(&w->s[i]);
    if (i) TILL(s_count(S_CAME) > came);
    else TILL(w->s[0].over || w->o.bytes);
  }
  return w->o.bytes > 0;
}
static void s_line_ends(a_line *w) {
  for (int i = 0; i < w->n; i++) s_wait(&w->s[i]);
  s_leave(w->s[0].kind);
}

/* When the first one is through it may have used up all the room: for a call that is to take what it is given, the others wait
 * here until there is some again. That the other side has read everything does not make any: this end has to hear of it first,
 * which takes loopback a moment. */
static other_side *_Atomic g_empties;
static int64_t with_room(int32_t at, int64_t n) {
  other_side *o = atomic_load(&g_empties);
  if (at != 1 || !o) return n;
  while (o->bytes < HUGE_PART) nap(0);
  struct pollfd p = {.fd = o->from, .events = POLLOUT};
#ifdef _WIN32 /* there a call takes whatever it is given as long as there is any room, and nothing if there is none */
  IS(WSAPoll(&p, 1, 5000), 1);
#else
  IS(poll(&p, 1, 5000), 1);
#endif
  return n;
}
/* All that wait go out in one call, in the order in which they came. */
static void test_send_together(int64_t io, int64_t l, int kind) {
  enum { N = 20 };
  a_line *w = calloc(1, sizeof *w);
  uint8_t none[1];
  s_line(w, io, l, kind, N);
  s_line_goes(w);
  int64_t calls = s_count(S_TOGETHER), parts = s_count(S_PARTS), came = s_count(S_CAME);
  /* Others that do not get in line, and disturb nobody. */
  IS(pion_aio_send(io, w->c, none, 0, -1), PION_AIO_E_INVALID);
  IS(pion_aio_send(io, w->c, none, 1, 0), PION_AIO_E_TIMED_OUT);
  IS(s_count(S_CAME), came);
  g_empties = &w->o;
  pion_aio_test_send_gap(with_room);
  w->o.reads = EVER;
  s_line_ends(w);
  pion_aio_test_send_gap(NULL);
  for (int i = 0; i <= N; i++) IS(w->s[i].got, 0);
  IS(s_count(S_TOGETHER) - calls, 1);
  IS(s_count(S_PARTS) - parts, N);
  IS(pion_aio_test_send_line(w->c), S_FREE);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, N + 1);
  for (int i = 0; i <= N; i++) IS(w->o.order[i], i);
  free(w);
}
/* With nobody else around no lock is taken. */
static void s_alone(sends *s) { for (int i = 0; i < NTH; i++) IS(s_send(s, i, 100 + i, i & 1 ? -1 : 5000), 0); }
static void test_send_alone(int64_t io, int64_t l, int kind) {
  other_side *o = malloc(sizeof *o);
  int64_t locks = s_count(S_LOCKS), c = s_pair(io, l, o, 0);
  sends s = {.f = s_alone, .io = io, .c = c, .kind = kind};
  o->reads = EVER;
  s_enter(io, kind);
  s_go(&s);
  s_wait(&s);
  s_leave(kind);
  IS(s_count(S_LOCKS), locks);
  s_end(io, c, o);
  CHECK(!o->broken && !o->half);
  IS(o->n, NTH);
  free(o);
}

/* One that has begun goes out whole, though its task has left: in front of the next one, also when the first of those had to
 * leave too. `canceled`: it left for that, not for its limit. */
static int s_rest(int64_t io, int64_t l, int kind, int canceled, int64_t ms) { /* whether what came were whole parts. -1: it had not begun */
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, 0);
  w->s[0].ms = canceled ? -1 : ms;
  int began = s_line_goes(w);
  if (canceled) pion_aio_task_cancel(w->s[0].id);
  s_line_ends(w);
  IS(w->s[0].got, canceled ? PION_AIO_E_CANCELED : PION_AIO_E_TIMED_OUT);
  if (!began) {
    s_end(io, w->c, &w->o);
    free(w);
    return -1;
  }
  sends s = {.io = io, .c = w->c, .who = 1};
  int waits = 1;
  for (int ms = 0; ms < 3; ms++) waits &= s_send(&s, ms, 100, ms) == PION_AIO_E_TIMED_OUT;
  w->o.reads = EVER;
  s.who = 2;
  IS(s_send(&s, 0, 100, -1), 0);
  IS(pion_aio_test_send_line(w->c), S_FREE);
  s_end(io, w->c, &w->o);
  int whole = !w->o.broken && !w->o.half;
  if (whole) {
    CHECK(waits);
    IS(w->o.n, 2);
    IS(w->o.order[0], 0);
    IS(w->o.order[1], 2);
  }
  free(w);
  return whole;
}
static int s_rest_comes(int64_t io, int64_t l, int kind, int canceled) {
  int whole = -1;
  for (int64_t ms = 10; whole < 0; ms *= 2) whole = s_rest(io, l, kind, canceled, ms);
  return whole;
}
static void test_send_rest(int64_t io, int64_t l, int kind) {
  for (int canceled = 0; canceled <= (kind != PLAIN); canceled++) {
    CHECK(s_rest_comes(io, l, kind, canceled));
    pion_aio_test_send_breaks(1);
    CHECK(!s_rest_comes(io, l, kind, canceled)); /* this test does see it */
    pion_aio_test_send_breaks(0);
  }
  /* Nobody takes it along: it goes with the connection. */
  a_line *w = calloc(1, sizeof *w);
  for (int64_t ms = 5; !w->o.bytes; ms *= 2) {
    s_line(w, io, l, kind, 0);
    w->s[0].ms = ms;
    s_line_goes(w);
    s_line_ends(w);
    s_end(io, w->c, &w->o);
    CHECK(!w->o.broken && w->o.half == (w->o.bytes > 0));
  }
  free(w);
}
/* Too much is left to keep it: nothing goes out any more, neither what waits nor what comes, and the other side sees where it
 * ends. What it sends still comes. */
static void test_send_too_much(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  char p[4];
  for (int64_t ms = 10;; ms *= 2) {
    s_line(w, io, l, kind, kind == PLAIN ? 0 : 3);
    w->s[0].len = 8 << 20;
    if (kind == PLAIN) w->s[0].ms = ms;
    int began = s_line_goes(w);
    if (kind != PLAIN) pion_aio_task_cancel(w->s[0].id);
    s_line_ends(w);
    if (began) break;
    s_end(io, w->c, &w->o);
  }
  IS(w->s[0].got, kind == PLAIN ? PION_AIO_E_TIMED_OUT : PION_AIO_E_CANCELED);
  for (int i = 1; i < w->n; i++) IS(w->s[i].got, -EPIPE);
  IS(pion_aio_send(io, w->c, "a", 1, -1), -EPIPE);
  IS(pion_aio_send(io, w->c, "a", 1, 0), -EPIPE);
  CHECK(put(w->o.fd, "abc", 3) == 3);
  IS(pion_aio_recv(io, w->c, p, 4, -1), 3);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && w->o.half);
  IS(w->o.n, 0);
  free(w);
}

/* So it is when the program itself says that nothing more goes out: the one that is at it does not wait on, nor do the others. */
static void test_send_shut(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, 3);
  s_line_goes(w);
  IS(pion_aio_shutdown_send(io, w->c), 0);
  s_line_ends(w);
  for (int i = 0; i < w->n; i++) IS(w->s[i].got, -EPIPE);
  IS(pion_aio_send(io, w->c, "a", 1, -1), -EPIPE);
  IS(pion_aio_test_send_line(w->c), S_FREE);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && w->o.half);
  IS(w->o.n, 0);
  free(w);
}

#ifdef _WIN32
/* Whoever ends that side waits until the system has let go of whoever sends there (`end_sending`): else Windows gives up the connection now and
 * then, and with it what the peer has not read yet. And nobody else goes in meanwhile, or it might wait for long. What goes out goes one of
 * these three ways. */
int32_t pion_aio_test_send_ends(int64_t h);
static struct { int64_t io, c; _Atomic int sends, shut; int32_t said; } g_shuts;
static void shuts_amid(int32_t at) {
  if (at != 54 || atomic_fetch_add(&g_shuts.sends, 1)) return;
  UNTIL(pion_aio_test_send_ends(g_shuts.c));
  nap(20);
  IS(g_shuts.shut, 0);
}
static void *shuts_side(void *p) {
  UNTIL(g_shuts.sends);
  g_shuts.said = pion_aio_shutdown_send(g_shuts.io, g_shuts.c);
  g_shuts.shut = 1;
  return p;
}
static void s_twice(sends *s) { for (int i = 0; i < 2; i++) s->res[i] = s_send(s, i, s->len, s->ms); }
static void s_tries_twice(sends *s) {
  for (int i = 0; i < 2; i++) {
    uint8_t *p = s_part(s->who, i, s->len);
    int32_t n = pion_aio_try_send(s->io, s->c, p, s->len);
    s->res[i] = n == s->len ? 0 : n;
    free(p);
  }
}
static void s_batches_twice(sends *s) {
  int64_t b = pion_aio_batch_open(s->io, 2, 1024);
  for (int i = 0; i < 2; i++) {
    int64_t h = buf_of(b);
    uint8_t *p = s_part(s->who, i, s->len);
    IS(pion_aio_batch_copy_in(b, h, 0, p, s->len), 0);
    free(p);
    CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, s->c, h, 0, s->len, 0, i) > 0);
    s->res[i] = one(b).res;
  }
  pion_aio_batch_close(b);
}
static void test_send_shut_amid(int64_t io, int64_t l, int kind) {
  static void (*const ways[])(sends *) = {s_twice, s_tries_twice, s_batches_twice};
  for (int way = 0; way < 3; way++) {
    other_side o;
    pthread_t t;
    char p[4];
    int64_t c = s_pair(io, l, &o, 0);
    sends s = {.f = ways[way], .io = io, .c = c, .ms = -1, .len = 100, .kind = kind, .res = {1, 1}};
    memset(&g_shuts, 0, sizeof g_shuts);
    g_shuts.io = io;
    g_shuts.c = c;
    pion_aio_test_gap(shuts_amid);
    CHECK(!pthread_create(&t, NULL, shuts_side, NULL));
    s_enter(io, kind);
    s_go(&s);
    s_wait(&s);
    s_leave(kind);
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_gap(NULL);
    IS(g_shuts.said, 0);
    IS(s.res[0], 0);
    IS(s.res[1], -EPIPE);
    IS(g_shuts.sends, 1); /* the second one did not get as far as the system */
    CHECK(put(o.fd, "abc", 3) == 3);
    IS(pion_aio_recv(io, c, p, 4, -1), 3);
    s_end(io, c, &o);
    CHECK(!o.broken && !o.half);
    IS(o.n, 1);
  }
}
/* The library ends that side by itself where too much is left of a part that has begun (`rest_of`), and waits there as well: here for a batch
 * that is just handing something over. */
static struct { int64_t io, c; _Atomic int holds, over; } g_too_much;
static _Thread_local int t_hands;
static void rests_amid(int32_t at) {
  if (at != 54 || !t_hands || pion_aio_test_send_ends(g_too_much.c) || atomic_exchange(&g_too_much.holds, 1)) return; /* else it came too late */
  UNTIL(pion_aio_test_send_ends(g_too_much.c) || g_too_much.over);
  nap(20);
  IS(g_too_much.over, 0);
}
static void s_too_much(sends *s) { s->got = s_send(s, 0, s->len, s->ms); g_too_much.over = 1; }
static void *hands_over(void *p) {
  int64_t b = pion_aio_batch_open(g_too_much.io, 1, 1024);
  t_hands = 1;
  CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, g_too_much.c, buf_of(b), 0, 100, 0, 0) > 0);
  t_hands = 0;
  one(b);
  pion_aio_batch_close(b);
  return p;
}
static void test_send_rest_amid(int64_t io, int64_t l, int kind) {
  memset(&g_too_much, 0, sizeof g_too_much);
  for (int64_t ms = 50; !g_too_much.holds; ms *= 2) { /* until the batch came before the limit was over */
    other_side o;
    pthread_t t;
    char p[4];
    int64_t c = s_pair(io, l, &o, 0);
    sends s = {.f = s_too_much, .io = io, .c = c, .ms = ms, .len = 8 << 20, .kind = kind, .got = 1};
    g_too_much.io = io;
    g_too_much.c = c;
    g_too_much.over = 0;
    o.reads = 1;
    pion_aio_test_gap(rests_amid);
    s_enter(io, kind);
    s_go(&s);
    TILL(o.bytes);
    CHECK(!pthread_create(&t, NULL, hands_over, NULL));
    s_wait(&s);
    s_leave(kind);
    IS(s.got, PION_AIO_E_TIMED_OUT);
    IS(pion_aio_send(io, c, "a", 1, -1), -EPIPE);
    CHECK(put(o.fd, "abc", 3) == 3);
    IS(pion_aio_recv(io, c, p, 4, -1), 3);
    o.reads = EVER;
    CHECK(!pthread_join(t, NULL));
    pion_aio_test_gap(NULL);
    s_end(io, c, &o);
  }
}
#endif

/* ---- Whoever goes hands the lead on ---- */
enum { CANCELED_THEN = 1, LATE_THEN, CLOSED_THEN };
static struct { _Atomic int what, wants, missed; int at; int64_t io, c, id, called; } g_befalls;
static int64_t befalls(int32_t at, int64_t n) {
  int what;
  if (at != g_befalls.at || !(what = atomic_exchange(&g_befalls.what, 0))) return n;
  if (at == 2) { /* it wants to leave: before it looks, the lead comes to it */
    g_befalls.wants = 1;
    for (int i = 0; i < 50 && s_count(S_CALLED) == g_befalls.called; i++) nap(1); /* not without end: both may share a thread */
    return n;
  }
  if (what == CANCELED_THEN) pion_aio_task_cancel(g_befalls.id);
  if (what == LATE_THEN && n < 0) g_befalls.missed = 1; /* that one had left before, and this is the next */
  for (int64_t late = now_us() + 1000 * n; what == LATE_THEN && n >= 0 && now_us() <= late;) nap(1);
  if (what == CLOSED_THEN) pion_aio_close(g_befalls.io, g_befalls.c);
  return n;
}
/* The second one goes just as it is called to lead (`at` 0), or is called just as it goes (2). Whether the others went on (-1:
 * its time was over too early): where they are not expected to (`red`), it does not take long to say so. */
static int s_passed_on(int64_t io, int64_t l, int kind, int what, int at, int red, int64_t ms) {
  enum { N = 4 };
  static const int32_t says[] = {0, PION_AIO_E_CANCELED, PION_AIO_E_TIMED_OUT, PION_AIO_E_CLOSED};
  a_line *w = calloc(1, sizeof *w);
  int went = 1;
  s_line(w, io, l, kind, N);
  if (what == LATE_THEN) w->s[1].ms = ms;
  s_line_goes(w);
  g_befalls.at = at;
  g_befalls.wants = g_befalls.missed = 0;
  g_befalls.io = io;
  g_befalls.c = w->c;
  g_befalls.id = w->s[1].id;
  g_befalls.called = s_count(S_CALLED);
  g_befalls.what = what;
  pion_aio_test_send_gap(befalls);
  if (at == 2) {
    if (what == CANCELED_THEN) pion_aio_task_cancel(w->s[1].id);
    TILL(g_befalls.wants || w->s[1].over);
    if (!g_befalls.wants) g_befalls.missed = 1; /* it had left before anybody looked */
  }
  w->o.reads = EVER;
  s_wait(&w->s[0]);
  s_wait(&w->s[1]);
  int64_t late = now_us() + (red ? 10000 : 5000000);
  for (int i = 2; i <= N; i++) {
    while (!w->s[i].over && now_us() < late) IS(pion_aio_sleep(io, 1), 0);
    if (w->s[i].over) continue;
    went = 0;
    if (kind != PLAIN) pion_aio_task_cancel(w->s[i].id);
  }
  for (int i = 2; i <= N; i++) s_wait(&w->s[i]);
  s_leave(kind);
  pion_aio_test_send_gap(NULL);
  IS(w->s[0].got, 0);
  IS(w->s[1].got, says[what]);
  if (went) for (int i = 2; i <= N; i++) IS(w->s[i].got, what == CLOSED_THEN ? PION_AIO_E_CLOSED : 0);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.came[1][0], 0);
  if (went) for (int i = 2; i <= N; i++) IS(w->o.came[i][0], what != CLOSED_THEN);
  free(w);
  return g_befalls.missed ? -1 : went;
}
static int s_goes_on(int64_t io, int64_t l, int kind, int what, int at, int red) {
  int went = -1;
  for (int64_t ms = 20; went < 0; ms *= 2) went = s_passed_on(io, l, kind, what, at, red, ms);
  return went;
}
static void test_send_passed_on(int64_t io, int64_t l, int kind) {
  for (int what = kind == PLAIN ? LATE_THEN : CANCELED_THEN; what <= CLOSED_THEN; what++) {
    CHECK(s_goes_on(io, l, kind, what, 0, 0));
    if (what != CLOSED_THEN && (kind != FIBER || g_cores > 1)) CHECK(s_goes_on(io, l, kind, what, 2, 0));
    if (kind == PLAIN) continue; /* nothing would end their sleep */
    pion_aio_test_send_breaks(2);
    CHECK(!s_goes_on(io, l, kind, what, 0, 1)); /* this test does see it */
    pion_aio_test_send_breaks(0);
  }
}
/* The system takes a piece of what the line has, as long as it pleases: up to the middle of one, or to its end. And one of them is
 * canceled just then, when it cannot leave. Whoever's part went whole is told so, and hears of its cancel afterwards; one that
 * had not begun goes at once; one that had goes when it leads, and the rest of it comes in front of the next. */
static struct { int64_t id, takes; int waits; } g_piece;
static int64_t takes_a_piece(int32_t at, int64_t n) {
  int64_t takes = g_piece.takes, stayed = s_count(S_STAYED);
  if (with_room(at, n), at != 1 || takes < 0) return n;
  g_piece.takes = -1;
  CHECK(takes <= n);
  if (g_piece.id) pion_aio_task_cancel(g_piece.id);
  while (g_piece.id && g_piece.waits && s_count(S_STAYED) == stayed) nap(0);
  return takes;
}
static void test_send_pieces(int64_t io, int64_t l, int kind) {
  enum { N = 4, LEN = 100 };
  for (int half = 0; half <= 2 * N; half++) {
    for (int who = 1; who <= (kind == PLAIN ? 1 : TIMES(N, 3)); who++) { /* 1, which leads: nobody. 2 leads next, and 3 does not */
      if (who > 1 && half && half != 2 * N && (half < 2 * who - 2 || half > 2 * who)) continue;
      a_line *w = calloc(1, sizeof *w);
      s_line(w, io, l, kind, N);
      for (int i = 1; i <= N; i++) w->s[i].len = LEN;
      s_line_goes(w);
      g_piece.id = who > 1 ? w->s[who].id : 0;
      g_piece.waits = kind == TASK; /* the first one leads, and others may share a thread with it */
      g_piece.takes = half * LEN / 2;
      g_empties = &w->o;
      pion_aio_test_send_gap(takes_a_piece);
      w->o.reads = EVER;
      s_line_ends(w);
      pion_aio_test_send_gap(NULL);
      IS(g_piece.takes, -1);
      sends last = {.io = io, .c = w->c, .who = N + 1};
      IS(s_send(&last, 0, LEN, -1), 0);
      s_end(io, w->c, &w->o);
      CHECK(!w->o.broken && !w->o.half);
      IS(w->o.came[N + 1][0], 1);
      for (int i = 0; i <= N; i++) {
        int went = !w->s[i].got, began = half == 2 * i - 1;
        if (i != who || who == 1 || half >= 2 * i) CHECK(went);
        else if (began || kind == TASK) CHECK(!went); /* else it may have been late: all is with the next one that leads by then */
        IS(w->s[i].got, went ? 0 : PION_AIO_E_CANCELED);
        if (kind != PLAIN) IS(w->s[i].next, went && i == who && who > 1 ? PION_AIO_E_CANCELED : 0); /* told once */
        IS(w->o.came[i][0], went || began);
      }
      free(w);
    }
  }
}
/* A call for several fails, though the next one would not. The one that leads has begun by then: it goes on alone, or the others
 * would come behind half of it. They are told, and nothing of theirs has gone. */
static _Atomic int g_calls;
static int64_t fails_once(int32_t at, int64_t n) {
  if (with_room(at, n), at != 1) return n;
  int nth = g_calls++;
  return nth ? nth == 1 ? -EIO : n : 150;
}
static void test_send_fails(int64_t io, int64_t l, int kind) {
  enum { N = 4 };
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, N);
  for (int i = 1; i <= N; i++) w->s[i].len = 100;
  s_line_goes(w);
  g_calls = 0;
  g_empties = &w->o;
  pion_aio_test_send_gap(fails_once);
  w->o.reads = EVER;
  s_line_ends(w);
  pion_aio_test_send_gap(NULL);
  IS(g_calls, 2);
  sends last = {.io = io, .c = w->c, .who = N + 1};
  IS(s_send(&last, 0, 100, -1), 0);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  for (int i = 0; i <= N; i++) {
    IS(w->s[i].got, i > 2 ? -EIO : 0);
    IS(w->o.came[i][0], i <= 2);
  }
  free(w);
}
/* The system took nothing, and the one that leads has to wait for room: one that wanted to leave meanwhile does not wait with it. */
static void test_send_leaves_at_once(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, 3);
  w->s[1].len = 120 << 10;
  s_line_goes(w);
  g_piece.id = w->s[2].id;
  g_piece.waits = kind == TASK;
  g_piece.takes = 0;
  g_empties = &w->o;
  pion_aio_test_send_gap(takes_a_piece);
  w->o.reads = HUGE_PART;
  s_wait(&w->s[0]);
  s_wait(&w->s[2]);
  pion_aio_test_send_gap(NULL);
  IS(w->s[2].got, PION_AIO_E_CANCELED);
  w->o.reads = EVER;
  s_wait(&w->s[1]);
  s_wait(&w->s[3]);
  s_leave(kind);
  IS(w->s[1].got, 0);
  IS(w->s[3].got, 0);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 3);
  free(w);
}
/* Those that are in line when the connection closes all hear of it, */
static void test_send_closed(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, 10);
  s_line_goes(w);
  pion_aio_close(io, w->c);
  s_line_ends(w);
  for (int i = 0; i <= 10; i++) IS(w->s[i].got, PION_AIO_E_CLOSED);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken);
  IS(w->o.n, 0);
  free(w);
}

/* and so they do when the whole `Io` ends. */
static void *s_shuts(void *p) { IS(pion_aio_shutdown(*(int64_t *)p), 0); return NULL; }
static void test_send_shutdown(int kind) {
  int64_t io = pion_aio_open(kind == FIBER ? PION_AIO_FIBERS : g_mode, 100), l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  a_line *w = calloc(1, sizeof *w);
  pthread_t t;
  CHECK(io > 0 && l > 0);
  s_line(w, io, l, kind, 6);
  s_line_goes(w);
  CHECK(!pthread_create(&t, NULL, s_shuts, &io));
  for (int i = 0; i < w->n && kind != FIBER; i++) CHECK(!pthread_join(w->s[i].t, NULL));
  s_leave(kind);
  CHECK(!pthread_join(t, NULL));
  for (int i = 0; i < w->n; i++) CHECK(w->s[i].got == PION_AIO_E_CLOSED || w->s[i].got == PION_AIO_E_CANCELED);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken);
  IS(w->o.n, 0);
  free(w);
}

/* What the pool of a batch sends goes the same way, so it is whole too and has its place, beside those of tasks. */
static void test_send_batch(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  int64_t b = pion_aio_batch_open(io, 4, 1024);
  CHECK(b > 0);
  s_line(w, io, l, kind, 2);
  w->n = 2;
  s_line_goes(w);
  for (int i = 3; i < 5; i++) { /* the second one follows the first, and comes only behind it */
    int64_t came = s_count(S_CAME), h = buf_of(b);
    uint8_t *p = s_part(i, 0, 100 + i);
    IS(pion_aio_batch_copy_in(b, h, 0, p, 100 + i), 0);
    free(p);
    CHECK(pion_aio_batch_submit(b, PION_AIO_SEND, w->c, h, 0, 100 + i, 0, i) > 0);
    if (i == 3) TILL(s_count(S_CAME) > came);
  }
  w->n = 3;
  int64_t came = s_count(S_CAME);
  s_go(&w->s[2]);
  TILL(s_count(S_CAME) > came);
  w->o.reads = EVER;
  for (int i = 3; i < 5; i++) {
    pion_aio_done d = one(b);
    IS(d.tag, i);
    IS(d.res, 0);
  }
  s_line_ends(w);
  pion_aio_batch_close(b);
  for (int i = 0; i < 3; i++) IS(w->s[i].got, 0);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  static const uint8_t order[] = {0, 1, 3, 2, 4};
  IS(w->o.n, 5);
  for (int i = 0; i < 5; i++) IS(w->o.order[i], order[i]);
  free(w);
}
/* One that only tries, again and again, keeps nobody of its thread from going on, nor the one that is at it. */
static void s_tries(sends *s) { while ((s->got = s_send(s, 0, s->len, 0)) == PION_AIO_E_TIMED_OUT) s->n++; }
static void test_send_tries(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, 1);
  w->n = 1;
  s_line_goes(w);
  w->s[1].f = s_tries;
  s_go(&w->s[1]);
  TILL(w->s[1].n > 5);
  w->o.reads = EVER;
  w->n = 2;
  s_line_ends(w);
  IS(w->s[0].got, 0);
  IS(w->s[1].got, 0);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 2);
  free(w);
}
#ifndef _WIN32
/* Whoever was told may be gone, and its stack with it. Here it is, for certain. */
static struct { own_stack own[3]; int n; } g_told;
static int64_t lets_them_go(int32_t at, int64_t n) {
  if (at == 3) while (g_told.n) own_stack_goes(&g_told.own[--g_told.n]);
  return with_room(at, n);
}
static void test_send_stack_gone(int64_t io, int64_t l) {
  enum { N = 4 };
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, PLAIN, N);
  for (g_told.n = 0; g_told.n < N - 1; g_told.n++) w->s[2 + g_told.n].own = &g_told.own[g_told.n];
  s_line_goes(w);
  g_empties = &w->o;
  pion_aio_test_send_gap(lets_them_go);
  w->o.reads = EVER;
  s_wait(&w->s[0]);
  s_wait(&w->s[1]);
  pion_aio_test_send_gap(NULL);
  IS(g_told.n, 0);
  for (int i = 0; i <= N; i++) IS(w->s[i].got, 0);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, N + 1);
  free(w);
}

/* ---- No memory ----
 * A Mac on which many peers do not read has none left for what others send, and nothing tells when that is over. */
static int32_t s_tried(void) { return 1000 - pion_aio_test_no_memory(1000); }
static _Atomic int g_none_yet;
static int64_t none_for_all(int32_t at, int64_t n) { /* nor for the first call with the parts of several, and once more after it */
  if (at == 1 && !g_none_yet++) pion_aio_test_no_memory(2);
  return n;
}
static void test_send_no_memory(int64_t io, int64_t l, int kind) {
#ifdef __linux__
  if (kind == FIBER) return; /* no `send` of its own */
#endif
  a_line *w = calloc(1, sizeof *w);
  sends *s = w->s;
  s_line(w, io, l, kind, 3);
  w->o.reads = EVER;
  s_enter(io, kind);
  s->len = 100;
  /* It is tried again after 1, 2, 4, 8 and 16 ms. */
  int64_t at = now_us();
  pion_aio_test_no_memory(5);
  s_go(s);
  s_wait(s);
  CHECK(now_us() - at >= 31000);
  IS(pion_aio_test_no_memory(1000), 0);
  IS(s->got, 0);
  /* Until the limit, a cancel or a close. */
  s->who = 4;
  s->ms = 0;
  s_once(s);
  IS(s->got, PION_AIO_E_TIMED_OUT);
  IS(s_tried(), 1);
  s->ms = 10;
  at = now_us();
  s->over = 0;
  s_go(s);
  s_wait(s);
  CHECK(now_us() - at >= 10000);
  IS(s->got, PION_AIO_E_TIMED_OUT);
  CHECK(s_tried() <= 5);
  if (kind != PLAIN) {
    s->ms = -1;
    s->over = 0;
    s_go(s);
    for (int32_t n = 0; n < 4; n += s_tried()) IS(pion_aio_sleep(io, 1), 0);
    pion_aio_task_cancel(s->id);
    s_wait(s);
    IS(s->got, PION_AIO_E_CANCELED);
    IS(s->next, 0); /* told once */
  }
  /* The others wait behind it, and one of them goes when its own time is over. */
  pion_aio_test_no_memory(-1);
  g_none_yet = 0;
  s->ms = s->got = -1;
  s->over = 0;
  w->s[2].ms = 5;
  for (int i = 0; i < 4; i++) {
    int64_t came = s_count(S_CAME);
    s_go(&s[i]);
    if (i) TILL(s_count(S_CAME) > came);
    else TILL(pion_aio_test_send_line(w->c) == S_ONE);
  }
  s_wait(&s[2]);
  IS(s[2].got, PION_AIO_E_TIMED_OUT);
  pion_aio_test_send_gap(none_for_all);
  pion_aio_test_no_memory(0);
  for (int i = 0; i < 4; i++) if (i != 2) { s_wait(&s[i]); IS(s[i].got, 0); }
  pion_aio_test_send_gap(NULL);
  IS(pion_aio_test_no_memory(-1), 0);
  IS(g_none_yet, 1);
  s->over = 0;
  s_go(s);
  TILL(pion_aio_test_send_line(w->c) == S_ONE);
  pion_aio_close(io, w->c);
  s_wait(s);
  IS(s->got, PION_AIO_E_CLOSED);
  pion_aio_test_no_memory(0);
  s_leave(kind);
  s_end(io, w->c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  static const uint8_t order[] = {0, 4, 1, 3};
  IS(w->o.n, 4);
  for (int i = 0; i < 4; i++) IS(w->o.order[i], order[i]);
  CHECK(pion_aio_test_chains(0) > 0);
  free(w);
}
/* However long there is none, it is tried every 64 ms. */
static void test_send_no_memory_long(int64_t io, int64_t l) {
  other_side o;
  sends s = {.io = io, .c = s_pair(io, l, &o, 0)};
  int64_t at = now_us();
  o.reads = EVER;
  pion_aio_test_no_memory(12);
  IS(s_send(&s, 0, 100, -1), 0);
  at = now_us() - at;
  CHECK(at >= 127000 + 5 * 64000 && at < 4095000);
  s_end(io, s.c, &o);
  IS(o.n, 1);
  pion_aio_test_chains(0);
}
/* When the system has no memory amid something large, a part of that may have gone, and nobody can tell how much. So the call fails,
 * and nothing goes out there any more: what came next would stand behind a half, or be there twice. From then on it is given no more
 * than it takes whole or not at all, until it had memory for all of 512 MB. */
enum { S_ONCE = 64 << 10, S_MUCH = 200 << 10, S_CALM = 512 << 20 };
static void s_halves(int64_t io, int64_t l, other_side *o, sends *s) {
  s->c = s_pair(io, l, o, 0);
  o->reads = EVER;
  s->len = S_MUCH;
  s->over = 0;
  IS(pion_aio_test_no_memory_behind(S_ONCE), 0);
  s_go(s);
  s_wait(s);
  IS(s->got, -ENOBUFS);
  IS(pion_aio_test_no_memory_behind(0), 0);
  IS(pion_aio_send(io, s->c, "x", 1, -1), -EPIPE);
  s_end(io, s->c, o);
  IS(o->bytes, S_ONCE);
  CHECK(o->half && !o->broken);
}
static void test_send_half(int64_t io, int64_t l, int kind) {
#ifdef __linux__
  if (kind == FIBER) return;
#endif
  other_side o;
  sends s = {.f = s_once, .io = io, .ms = -1, .kind = kind};
  s_enter(io, kind);
  s_halves(io, l, &o, &s);
  IS(pion_aio_test_chains(S_CALM), S_CALM);
  s.c = s_pair(io, l, &o, 0);
  o.reads = EVER;
  s.over = 0;
  int64_t at = now_us();
  pion_aio_test_no_memory(3);
  s_go(&s);
  s_wait(&s);
  IS(s.got, 0);
  CHECK(now_us() - at >= 7000);
  IS(pion_aio_test_chains(S_CALM), S_CALM - S_MUCH);
  pion_aio_test_no_memory_behind(S_ONCE); /* nothing larger is given to it */
  s.who = 1;
  s.over = 0;
  s_go(&s);
  s_wait(&s);
  IS(s.got, 0);
  IS(pion_aio_test_no_memory_behind(0), S_ONCE);
  IS(pion_aio_test_chains(S_MUCH), S_CALM - S_MUCH);
  s.who = 2;
  s.over = 0;
  s_go(&s);
  s_wait(&s);
  IS(s.got, 0);
  s_end(io, s.c, &o);
  IS(o.n, 3);
  CHECK(!o.broken && !o.half);
  IS(pion_aio_test_chains(1), 0); /* that was enough */
  pion_aio_test_chains(0);
  s_halves(io, l, &o, &s);
  CHECK(pion_aio_test_chains(0) > 0);
  s_leave(kind);
}
/* The same with the parts of several in one call: all of them hear of it. */
static int64_t none_behind(int32_t at, int64_t n) {
  if (at == 1) pion_aio_test_no_memory_behind(S_ONCE);
  return n;
}
static void test_send_half_together(int64_t io, int64_t l, int kind) {
#ifdef __linux__
  if (kind == FIBER) return;
#endif
  a_line *w = calloc(1, sizeof *w);
  s_line(w, io, l, kind, 4);
  for (int i = 1; i <= 4; i++) w->s[i].len = 30000;
  s_line_goes(w);
  pion_aio_test_send_gap(none_behind);
  w->o.reads = EVER;
  s_line_ends(w);
  pion_aio_test_send_gap(NULL);
  IS(pion_aio_test_no_memory_behind(0), 0);
  CHECK(pion_aio_test_chains(0) > 0);
  for (int i = 0; i <= 4; i++) IS(w->s[i].got, i ? -ENOBUFS : 0);
  s_end(io, w->c, &w->o);
  IS(w->o.bytes, HUGE_PART + S_ONCE);
  IS(w->o.n, 3);
  CHECK(w->o.half && !w->o.broken);
  free(w);
}
#ifdef __APPLE__
/* What the system is told of a connection, and when: it takes all or nothing of up to 64 KB, but only while it had room for all. */
static int32_t s_whole(int64_t c) {
  int32_t n;
  CHECK(!getsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_SNDLOWAT, &n, &(socklen_t){sizeof n}));
  return n;
}
static void test_send_whole(int64_t io, int64_t l) {
  static uint8_t p[S_MUCH];
  int raw;
  int64_t c = pair(io, l, &raw);
  IS(pion_aio_send(io, c, p, 2048, -1), 0);
  IS(pion_aio_send(io, c, p, S_ONCE + 1, 0), 0);
  IS(s_whole(c), 2048);
  pion_aio_test_no_memory(1);
  IS(pion_aio_send(io, c, p, 2049, -1), 0);
  IS(s_whole(c), S_ONCE);
  ssize_t went; /* what all of this rests on: up to so much the system never takes a part */
  while ((went = send(pion_aio_test_fd(c), p, S_ONCE, 0)) == S_ONCE) {}
  CHECK(went < 0 && errno == EAGAIN);
  for (int i = 0; i < 2; i++) { /* the second time it is full from the beginning */
    int32_t r;
    while (!(r = pion_aio_send(io, c, p, S_ONCE, 0))) {}
    IS(r, PION_AIO_E_TIMED_OUT);
    IS(s_whole(c), 2048);
  }
  pion_aio_test_no_memory(1);
  IS(pion_aio_send(io, c, p, 2048, 0), PION_AIO_E_TIMED_OUT); /* nothing went, so it only waits */
  CHECK(pion_aio_test_chains(0) > 0);
  pion_aio_test_no_memory(1);
  IS(pion_aio_send(io, c, p, 2049, -1), -ENOBUFS);
  IS(pion_aio_send(io, c, p, 1, -1), -EPIPE);
  CHECK(pion_aio_test_chains(0) > 0);
  hang_up(raw);
  pion_aio_close(io, c);
}
#endif
#endif

/* ---- Everything at once ---- */
#ifdef _WIN32
enum { S_LARGE = 500000, S_STEP = 500000 }; /* it takes 128 KiB and less whole, or nothing of it; and a tick takes 16 ms */
#else
enum { S_LARGE = 100000, S_STEP = 20000 };
#endif
static void s_many(sends *s) {
  for (int i = 0; i < s->n; i++) {
    unsigned how = s_any(&s->x, 24);
    int32_t len = HEAD + (int32_t)s_any(&s->x, how < 18 ? 600 : how < 22 ? 20000 : S_LARGE);
    static const int64_t limits[] = {-1, -1, -1, 0, 1, 3, 6, 20};
    s->res[i] = s_send(s, i, len, limits[s_any(&s->x, 8)]);
    if (s->res[i] && s->res[i] != PION_AIO_E_TIMED_OUT && s->res[i] != PION_AIO_E_CANCELED) break; /* the connection is over */
  }
}
typedef struct { sends *s; int n; unsigned x; _Atomic int stop; } s_cancels;
static void *s_cancels_any(void *p) {
  s_cancels *k = p;
  for (; !k->stop; nap((int)s_any(&k->x, 3))) {
    sends *s = &k->s[s_any(&k->x, (unsigned)k->n)];
    if (s->kind != PLAIN) pion_aio_task_cancel(s->id);
  }
  return NULL;
}
/* `ends`: 1: the connection is closed meanwhile, 2: the other side breaks it. `slowly`: that one reads so little at a time that
 * nearly always one of them has begun and waits for room. */
static int s_all_at_once(int64_t io, int64_t l, int kind, unsigned seed, int ends, int slowly) {
  enum { N = 10, PARTS = TIMES(20, 10) };
  a_line *w = calloc(1, sizeof *w);
  unsigned x = seed * 2654435761u + 1;
  s_cancels k = {.s = w->s, .n = N, .x = x ^ 0x5bd1e995u};
  pthread_t t;
  int whole;
  w->c = s_pair(io, l, &w->o, x);
  if (!slowly) w->o.reads = EVER;
  s_enter(io, kind);
  for (int i = 0; i < N; i++) {
    w->s[i] = (sends){.f = s_many, .io = io, .c = w->c, .who = i, .n = PARTS, .x = x + (unsigned)i * 7919u, .kind = kind == MIXED ? i % 3 : kind};
    for (int k = 0; k < PARTS; k++) w->s[i].res[k] = 1;
    s_go(&w->s[i]);
  }
  CHECK(!pthread_create(&t, NULL, s_cancels_any, &k));
  if (ends) IS(pion_aio_sleep(io, 1 + x % 20), 0);
  if (ends == 1) pion_aio_close(io, w->c);
  if (ends == 2) shutdown(w->o.fd, 2);
  for (int i = 0; slowly && i < N; w->o.reads += S_STEP) {
    IS(pion_aio_sleep(io, 1), 0);
    while (i < N && w->s[i].over) i++;
  }
  w->o.reads = EVER;
  for (int i = 0; i < N; i++) s_wait(&w->s[i]);
  k.stop = 1;
  CHECK(!pthread_join(t, NULL));
  s_leave(kind);
  if (!ends) { /* what is left of the last ones */
    sends last = {.io = io, .c = w->c, .who = N};
    IS(s_send(&last, 0, 100, -1), 0);
    IS(pion_aio_test_send_line(w->c), S_FREE);
  }
  s_end(io, w->c, &w->o);
  whole = !w->o.broken && (ends || !w->o.half);
  for (int i = 0; i < N && whole; i++) {
    int canceled = 0;
    for (int n = 0; n < PARTS; n++) {
      int32_t r = w->s[i].res[n];
      int came = w->o.came[i][n];
      canceled += r == PION_AIO_E_CANCELED;
      if (ends) CHECK(came <= (r != 1));
      else CHECK(r ? (r == PION_AIO_E_CANCELED || r == PION_AIO_E_TIMED_OUT) && came <= 1 : came == 1);
    }
    CHECK(canceled <= (w->s[i].kind != PLAIN)); /* told once */
  }
  free(w);
  return whole;
}
static void test_send_many(int64_t io, int64_t l, int kind) {
  int red = TIMES(0, 1);
  for (unsigned seed = 1; seed <= TIMES(4, 2); seed++) CHECK(s_all_at_once(io, l, kind, seed, 0, (int)seed % 2));
  for (unsigned seed = 1; seed <= TIMES(4, 2); seed++) CHECK(s_all_at_once(io, l, kind, seed, 1 + (int)seed % 2, 0));
  pion_aio_test_send_breaks(1);
  for (unsigned seed = 1; seed <= 40 && !red; seed++) red = !s_all_at_once(io, l, kind, seed, 0, 1);
  pion_aio_test_send_breaks(0);
  CHECK(red); /* this test does see it */
}

/* ---- Non-blocking send (`pion_aio_try_send`) ---- */
static struct {
  _Atomic int calls, seen_large, ready, go;
  int32_t limit, part_len;
  int64_t io, c, came;
  sends *waiter;
  int spawn_waiter;
} g_ts;
static int64_t ts_gap_fixed(int32_t at, int64_t n) {
  if (at != 1) return n;
  int c = g_ts.calls++;
  if (c == 0) {
    CHECK(g_ts.limit <= n);
    return g_ts.limit;
  }
  return n;
}
static int64_t ts_gap_trim_to_20(int32_t at, int64_t n) {
  if (at != 1) return n;
  int64_t rem = n - g_ts.part_len;
  CHECK(rem >= 20);
  if (rem == 20) { g_ts.ready = 1; return 0; }
  return rem - 20; /* never consumes caller's bytes, never leaves fewer than 20 bytes of LINE_LEFT */
}
static int64_t ts_gap_exact_bytes(int32_t at, int64_t n) {
  if (at != 1) return n;
  int c = g_ts.calls++;
  if (c == 0) {
    IS(n, 20 + g_ts.part_len);
    return g_ts.limit;
  }
  if (c == 1) return g_ts.spawn_waiter; /* reused as second call's cap when >= 0 */
  return n;
}
static int64_t ts_gap_large_left(int32_t at, int64_t n) {
  if (at != 1) return n;
  if (g_ts.calls++ == 0 && n > (256 << 10)) g_ts.seen_large = 1;
  return n;
}
static int64_t ts_gap_waiter(int32_t at, int64_t n) {
  if (at != 1) return n;
  if (g_ts.spawn_waiter) {
    g_ts.spawn_waiter = 0;
    s_go(g_ts.waiter);
    UNTIL(s_count(S_CAME) > g_ts.came); /* it is a thread of its own */
  }
  return g_ts.limit >= 0 ? g_ts.limit : n;
}
static int64_t ts_gap_cancel(int32_t at, int64_t n) {
  if (at != 1) return n;
  if (g_ts.calls++ == 0) pion_aio_task_cancel(g_ts.came);
  return g_ts.limit >= 0 ? g_ts.limit : n;
}
static int64_t ts_gap_zero(int32_t at, int64_t n) { return at == 1 ? 0 : n; }
static void ts_spin_writer(sends *s) {
  uint8_t buf[128] = {0};
  while (!atomic_load(&g_ts.calls)) {
    IS(pion_aio_try_send(s->io, s->c, buf, (int32_t)sizeof buf), 0);
    s->n++;
  }
}
static void ts_sibling_sleeper(sends *s) {
  for (int i = 0; i < 50; i++) {
    IS(pion_aio_sleep(s->io, 0), 0);
    s->n++;
  }
  atomic_store(&g_ts.calls, 1);
}
static void ts_cancel_once(sends *s) {
  UNTIL(atomic_load(&g_ts.go));
  uint8_t *p = s_part(s->who, 0, s->len);
  s->got = pion_aio_try_send(s->io, s->c, p, s->len); /* hook cancels s->id here */
  s->res[0] = pion_aio_try_send(s->io, s->c, p, s->len); /* cancel already pending */
  s->next = pion_aio_check(s->io); /* reports CANCELED once */
  s->res[1] = pion_aio_check(s->io); /* cleared */
  free(p);
}
static void ts_wait_room(int64_t io, other_side *o, int64_t want_bytes) {
  while (o->bytes < want_bytes) IS(pion_aio_sleep(io, 1), 0);
  struct pollfd pf = {.fd = o->from, .events = POLLOUT};
#ifdef _WIN32
  IS(WSAPoll(&pf, 1, 5000), 1);
#else
  IS(poll(&pf, 1, 5000), 1);
#endif
}
static int64_t ts_make_left(a_line *w, int64_t io, int64_t l, int kind, int32_t len) {
  for (int64_t ms = 10;; ms *= 2) {
    s_line(w, io, l, kind, 0);
    w->s[0].len = len;
    w->s[0].ms = kind == PLAIN ? ms : -1;
    int began = s_line_goes(w);
    if (kind != PLAIN) pion_aio_task_cancel(w->s[0].id);
    s_line_ends(w);
    IS(w->s[0].got, kind == PLAIN ? PION_AIO_E_TIMED_OUT : PION_AIO_E_CANCELED);
    if (began && pion_aio_test_send_line(w->c) == S_LEFT) return w->c;
    s_end(io, w->c, &w->o);
  }
}
static void ts_trim_left(int64_t io, int64_t c, other_side *o, const uint8_t *p1, int32_t part_len, int32_t left_len) {
  memset(&g_ts, 0, sizeof g_ts);
  g_ts.part_len = part_len;
  o->reads = EVER;
  pion_aio_test_send_gap(ts_gap_trim_to_20);
  while (!g_ts.ready) {
    IS(pion_aio_try_send(io, c, p1, part_len), 0);
    IS(pion_aio_test_send_line(c), S_LEFT);
    if (!g_ts.ready) IS(pion_aio_sleep(io, 1), 0);
  }
  pion_aio_test_send_gap(NULL);
  ts_wait_room(io, o, left_len - 20);
}
static void ts_full_partial(sends *s) {
  int64_t io = s->io, l = s->ms;
  other_side o;
  int64_t c = s_pair(io, l, &o, 0);
  enum { BUF = 8192 };
  uint8_t *buf = malloc(BUF);
  CHECK(buf != NULL);
  memset(buf, 0x42, BUF);
  int saw_zero = 0, total = 0;
  for (;;) {
    int32_t r = pion_aio_try_send(io, c, buf, BUF);
    CHECK(r >= 0 && r <= BUF);
    IS(pion_aio_test_send_line(c), S_FREE);
    if (r == 0) { saw_zero = 1; break; }
    total += r;
  }
  CHECK(saw_zero && total > 0);
  IS(pion_aio_try_send(io, c, buf, 0), PION_AIO_E_INVALID);
  IS(pion_aio_try_send(io, c, buf, -1), PION_AIO_E_INVALID);
  o.reads = EVER;
  while (o.bytes < total) IS(pion_aio_sleep(io, 1), 0);
  s_end(io, c, &o);

  /* Deterministic partial write and 0-byte EAGAIN never leave LINE_LEFT. */
  c = s_pair(io, l, &o, 0);
  o.reads = EVER;
  uint8_t *p = s_part(0, 0, 100);
  memset(&g_ts, 0, sizeof g_ts);
  g_ts.limit = 0;
  pion_aio_test_send_gap(ts_gap_fixed);
  IS(pion_aio_try_send(io, c, p, 100), 0);
  IS(pion_aio_test_send_line(c), S_FREE);
  g_ts.calls = 0;
  g_ts.limit = 37;
  IS(pion_aio_try_send(io, c, p, 100), 37);
  IS(pion_aio_test_send_line(c), S_FREE);
  pion_aio_test_send_gap(NULL);
  IS(pion_aio_try_send(io, c, p + 37, 63), 63);
  IS(pion_aio_test_send_line(c), S_FREE);
  free(p);
  s_end(io, c, &o);
  CHECK(!o.broken && !o.half);
  IS(o.n, 1);
  IS(o.came[0][0], 1);

  /* shutdown_send and close errors; peer hang_up error. */
  c = s_pair(io, l, &o, 0);
  IS(pion_aio_shutdown_send(io, c), 0);
  IS(pion_aio_try_send(io, c, "a", 1), -EPIPE);
  pion_aio_close(io, c);
  IS(pion_aio_try_send(io, c, "a", 1), PION_AIO_E_CLOSED);
  o.reads = EVER;
  CHECK(!pthread_join(o.t, NULL));
  hang_up(o.fd);

  c = s_pair(io, l, &o, 0);
  shutdown(o.fd, 2); /* before that thread begins to read: on Windows a `recv` that waits already does not come back for this */
  o.reads = EVER;
  CHECK(!pthread_join(o.t, NULL));
  hang_up(o.fd);
  int32_t pe = 0;
  while ((pe = pion_aio_try_send(io, c, buf, BUF)) >= 0) IS(pion_aio_sleep(io, 1), 0);
  CHECK(pe == -EPIPE || pe == -ECONNRESET || pe == -ECONNABORTED);
  pion_aio_close(io, c);
  free(buf);
}
static void test_try_send_full_partial(int64_t io, int64_t l, int kind) {
  sends s = {.f = ts_full_partial, .io = io, .ms = l, .kind = kind};
  s_enter(io, kind);
  s_go(&s);
  s_wait(&s);
  s_leave(kind);
}
/* An 8 MiB try_send to a non-reading peer stops well under half (covers Windows SEND_PIECE = 128 KiB chunking). */
static void test_try_send_large_partial(int64_t io, int64_t l) {
  enum { BIG = 8 << 20 };
  other_side o;
  int64_t c = s_pair(io, l, &o, 0);
#ifndef _WIN32
  int buf_sz = 256 << 10;
  IS(setsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof buf_sz), 0);
  IS(setsockopt(o.fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof buf_sz), 0);
#endif
  uint8_t *big = calloc(1, BIG);
  CHECK(big != NULL);
  int32_t r = pion_aio_try_send(io, c, big, BIG);
  CHECK(r > 0 && r < (BIG / 2));
  IS(pion_aio_test_send_line(c), S_FREE);
  free(big);
  o.reads = EVER;
  while (o.bytes < r) IS(pion_aio_sleep(io, 1), 0);
  s_end(io, c, &o);
}
static void test_try_send_busy(int64_t io, int64_t l, int kind) {
  for (int behind = 0; behind <= 2; behind += 2) {
    a_line *w = calloc(1, sizeof *w);
    s_line(w, io, l, kind, behind);
    s_line_goes(w);
    IS(pion_aio_test_send_line(w->c), behind ? S_SOME : S_ONE);
    int64_t came = s_count(S_CAME), together = s_count(S_TOGETHER);
    IS(pion_aio_try_send(io, w->c, "x", 1), 0);
    IS(s_count(S_CAME), came);
    IS(s_count(S_TOGETHER), together);
    w->o.reads = EVER;
    s_line_ends(w);
    IS(pion_aio_test_send_line(w->c), S_FREE);
    s_end(io, w->c, &w->o);
    CHECK(!w->o.broken && !w->o.half);
    IS(w->o.n, behind + 1);
    free(w);
  }
}
static void test_try_send_left(int64_t io, int64_t l, int kind) {
  /* Partial LINE_LEFT -> exact LINE_LEFT (0 returned, freed) -> partial caller -> rest. */
  a_line *w = calloc(1, sizeof *w);
  int64_t c = ts_make_left(w, io, l, kind, HUGE_PART);
  uint8_t *p1 = s_part(1, 0, 100);
  ts_trim_left(io, c, &w->o, p1, 100, HUGE_PART);
  memset(&g_ts, 0, sizeof g_ts);
  g_ts.part_len = 100;
  g_ts.limit = 20; /* finishes LINE_LEFT exactly, 0 of caller */
  g_ts.spawn_waiter = 40; /* second call: caller alone, partial */
  pion_aio_test_send_gap(ts_gap_exact_bytes);
  IS(pion_aio_try_send(io, c, p1, 100), 0);
  IS(pion_aio_test_send_line(c), S_FREE); /* freed cleanly, never stuck at Ok(0) */
  IS(pion_aio_try_send(io, c, p1, 100), 40);
  IS(pion_aio_test_send_line(c), S_FREE);
  pion_aio_test_send_gap(NULL);
  IS(pion_aio_try_send(io, c, p1 + 40, 60), 60);
  IS(pion_aio_test_send_line(c), S_FREE);
  free(p1);
  s_end(io, c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 2);
  IS(w->o.order[0], 0);
  IS(w->o.order[1], 1);
  free(w);

  /* One call finishes LINE_LEFT AND writes part of caller: return counts only caller's bytes. */
  w = calloc(1, sizeof *w);
  c = ts_make_left(w, io, l, kind, HUGE_PART);
  p1 = s_part(1, 0, 100);
  ts_trim_left(io, c, &w->o, p1, 100, HUGE_PART);
  memset(&g_ts, 0, sizeof g_ts);
  g_ts.part_len = 100;
  g_ts.limit = 20 + 40; /* finishes 20 bytes of LINE_LEFT plus 40 bytes of caller */
  g_ts.spawn_waiter = -1;
  pion_aio_test_send_gap(ts_gap_exact_bytes);
  IS(pion_aio_try_send(io, c, p1, 100), 40);
  IS(pion_aio_test_send_line(c), S_FREE);
  pion_aio_test_send_gap(NULL);
  IS(pion_aio_try_send(io, c, p1 + 40, 60), 60);
  free(p1);
  s_end(io, c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 2);
  IS(w->o.order[0], 0);
  IS(w->o.order[1], 1);
  free(w);

  /* Large LINE_LEFT (> SEND_BYTES, n == 1 path in try_send_behind). */
  w = calloc(1, sizeof *w);
#ifdef _WIN32
  int32_t big = 950 << 10;
#else
  int32_t big = 600 << 10;
#endif
  c = ts_make_left(w, io, l, kind, big);
  p1 = s_part(1, 0, 100);
  memset(&g_ts, 0, sizeof g_ts);
  w->o.reads = EVER;
  pion_aio_test_send_gap(ts_gap_large_left);
  int32_t r = 0, got = 0;
  while (got < 100) {
    r = pion_aio_try_send(io, c, p1 + got, 100 - got);
    CHECK(r >= 0);
    if (r == 0) IS(pion_aio_sleep(io, 1), 0);
    else got += r;
  }
  pion_aio_test_send_gap(NULL);
#ifndef _WIN32
  CHECK(g_ts.seen_large);
#endif
  IS(pion_aio_test_send_line(c), S_FREE);
  free(p1);
  s_end(io, c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 2);
  IS(w->o.order[0], 0);
  IS(w->o.order[1], 1);
  free(w);

  /* The other side is gone while something is left: this call says so, and not for ever that there is no room. */
  w = calloc(1, sizeof *w);
  c = ts_make_left(w, io, l, kind, HUGE_PART);
  shutdown(w->o.fd, 2); /* first, as in `ts_full_partial` */
  w->o.reads = EVER;
  CHECK(!pthread_join(w->o.t, NULL));
  hang_up(w->o.fd);
  TILL((r = pion_aio_try_send(io, c, "a", 1)));
  CHECK(r == -EPIPE || r == -ECONNRESET || r == -ECONNABORTED);
  pion_aio_close(io, c);
  free(w);
}
/* Somebody closes the connection just as this call has its turn: it says that, and not what the system makes of it. */
static void test_try_send_closed_amid(int64_t io, int64_t l, int kind) {
  for (int left = 0; left < 2; left++) {
    a_line *w = calloc(1, sizeof *w);
    int64_t c = left ? ts_make_left(w, io, l, kind, HUGE_PART) : s_pair(io, l, &w->o, 0);
    g_befalls.at = 1;
    g_befalls.io = io;
    g_befalls.c = c;
    g_befalls.what = CLOSED_THEN;
    pion_aio_test_send_gap(befalls);
    int32_t r = pion_aio_try_send(io, c, "a", 1);
    pion_aio_test_send_gap(NULL);
#ifdef _WIN32 /* there a `close` ends the socket only once nobody is at it, so what fits still goes */
    if (r != 1) IS(r, PION_AIO_E_CLOSED);
#else
    IS(r, PION_AIO_E_CLOSED);
#endif
    IS(g_befalls.what, 0);
    s_end(io, c, &w->o);
    free(w);
  }
}
#ifndef _WIN32
/* Once a Mac had no memory for what somebody sends, a connection is given no more than it takes whole, and two parts that are more than
 * that together are not taken at all: so what is left of a canceled `send` goes alone then, and this call's own behind it. Nor does one
 * call end behind the first of such pieces while there is room for more. */
static void test_try_send_in_chains(int64_t io, int64_t l, int kind) {
  a_line *w = calloc(1, sizeof *w);
  int64_t c = ts_make_left(w, io, l, kind, HUGE_PART);
  uint8_t *p = s_part(1, 0, 100);
  pion_aio_test_chains(S_CALM);
  w->o.reads = EVER;
  for (int32_t got = 0; got < 100;) {
    int32_t r = pion_aio_try_send(io, c, p + got, 100 - got);
    CHECK(r >= 0);
    if (!r) IS(pion_aio_sleep(io, 1), 0);
    got += r;
  }
  IS(pion_aio_test_send_line(c), S_FREE);
  free(p);
  s_end(io, c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 2);

  /* Finishing a short LINE_LEFT alone in chains immediately sends the caller's own bytes in the same call. */
  CHECK(pion_aio_test_chains(0) > 0);
  c = ts_make_left(w, io, l, kind, HUGE_PART);
  p = s_part(1, 0, 100);
  ts_trim_left(io, c, &w->o, p, 100, HUGE_PART);
  pion_aio_test_chains(S_CALM);
  IS(pion_aio_try_send(io, c, p, 100), 100);
  IS(pion_aio_test_send_line(c), S_FREE);
  free(p);
  s_end(io, c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 2);

  c = s_pair(io, l, &w->o, 0);
  IS(setsockopt(pion_aio_test_fd(c), SOL_SOCKET, SO_SNDBUF, &(int){1 << 20}, sizeof(int)), 0);
  p = s_part(0, 0, S_MUCH);
  CHECK(pion_aio_try_send(io, c, p, S_MUCH) > S_ONCE);
  CHECK(pion_aio_test_chains(0) > 0);
  free(p);
  s_end(io, c, &w->o);
  free(w);
}
#endif
static void test_try_send_waiter_arrives(int64_t io, int64_t l, int kind) {
  /* Fast path: full (100), EAGAIN (0), and partial (40) hand off to queued waiter without LINE_LEFT. */
  static const int32_t caps[] = {100, 0, 40};
  for (int i = 0; i < 3; i++) {
    other_side o;
    int64_t c = s_pair(io, l, &o, 0);
    o.reads = EVER;
    sends waiter = {.f = s_once, .io = io, .c = c, .ms = -1, .len = 80, .kind = PLAIN, .who = 1, .got = 1};
    uint8_t *p = s_part(0, 0, 100);
    memset(&g_ts, 0, sizeof g_ts);
    g_ts.waiter = &waiter;
    g_ts.spawn_waiter = 1;
    g_ts.came = s_count(S_CAME);
    g_ts.limit = caps[i];
    pion_aio_test_send_gap(ts_gap_waiter);
    IS(pion_aio_try_send(io, c, p, 100), caps[i]);
    pion_aio_test_send_gap(NULL);
    s_wait(&waiter);
    IS(waiter.got, 0);
    IS(pion_aio_test_send_line(c), S_FREE);
    free(p);
    s_end(io, c, &o);
    if (caps[i] != 40) {
      CHECK(!o.broken && !o.half);
      IS(o.n, caps[i] == 100 ? 2 : 1);
      IS(o.order[0], caps[i] == 100 ? 0 : 1);
    }
  }

  /* LINE_LEFT path: waiter arrives during send_now; order is [left(0), me(1), waiter(2)]. */
  a_line *w = calloc(1, sizeof *w);
  int64_t c = ts_make_left(w, io, l, kind, HUGE_PART);
  uint8_t *p1 = s_part(1, 0, 100);
  ts_trim_left(io, c, &w->o, p1, 100, HUGE_PART);
  sends waiter = {.f = s_once, .io = io, .c = c, .ms = -1, .len = 80, .kind = PLAIN, .who = 2, .got = 1};
  memset(&g_ts, 0, sizeof g_ts);
  g_ts.waiter = &waiter;
  g_ts.spawn_waiter = 1;
  g_ts.came = s_count(S_CAME);
  g_ts.limit = -1;
  pion_aio_test_send_gap(ts_gap_waiter);
  IS(pion_aio_try_send(io, c, p1, 100), 100);
  pion_aio_test_send_gap(NULL);
  s_wait(&waiter);
  IS(waiter.got, 0);
  IS(pion_aio_test_send_line(c), S_FREE);
  free(p1);
  s_end(io, c, &w->o);
  CHECK(!w->o.broken && !w->o.half);
  IS(w->o.n, 3);
  IS(w->o.order[0], 0);
  IS(w->o.order[1], 1);
  IS(w->o.order[2], 2);
  free(w);
}
static void test_try_send_keeps_cancel(int64_t io, int64_t l, int kind) {
  static const int32_t caps[] = {-1, 0};
  for (int i = 0; i < 2; i++) {
    other_side o;
    int64_t c = s_pair(io, l, &o, 0);
    o.reads = EVER;
    sends s = {.f = ts_cancel_once, .io = io, .c = c, .len = 64, .kind = kind, .who = 0};
    memset(&g_ts, 0, sizeof g_ts);
    g_ts.limit = caps[i];
    s_enter(io, kind);
    s_go(&s);
    g_ts.came = s.id;
    pion_aio_test_send_gap(ts_gap_cancel);
    atomic_store(&g_ts.go, 1);
    s_wait(&s);
    s_leave(kind);
    pion_aio_test_send_gap(NULL);
    IS(s.got, caps[i] < 0 ? 64 : 0);
    IS(s.res[0], caps[i] < 0 ? 64 : 0);
    IS(s.next, PION_AIO_E_CANCELED);
    IS(s.res[1], 0);
    s_end(io, c, &o);
  }
  /* With preexisting LINE_LEFT too: cancel is not consumed. */
  a_line *w = calloc(1, sizeof *w);
  int64_t c = ts_make_left(w, io, l, kind, HUGE_PART);
  w->o.reads = EVER;
  sends s = {.f = ts_cancel_once, .io = io, .c = c, .len = 64, .kind = kind, .who = 1};
  memset(&g_ts, 0, sizeof g_ts);
  g_ts.limit = 0;
  s_enter(io, kind);
  s_go(&s);
  g_ts.came = s.id;
  pion_aio_test_send_gap(ts_gap_cancel);
  atomic_store(&g_ts.go, 1);
  s_wait(&s);
  s_leave(kind);
  pion_aio_test_send_gap(NULL);
  IS(s.got, 0);
  IS(s.res[0], 0);
  IS(s.next, PION_AIO_E_CANCELED);
  IS(s.res[1], 0);
  s_end(io, c, &w->o);
  free(w);
}
static void test_try_send_fair(int64_t io, int64_t l) {
  other_side o;
  int64_t c = s_pair(io, l, &o, 0);
  memset(&g_ts, 0, sizeof g_ts);
  pion_aio_test_send_gap(ts_gap_zero);
  sends spin = {.f = ts_spin_writer, .io = io, .c = c, .kind = FIBER, .who = 0};
  sends peer = {.f = ts_sibling_sleeper, .io = io, .c = c, .kind = FIBER, .who = 1};
  s_enter(io, FIBER);
  s_go(&spin);
  s_go(&peer);
  s_wait(&peer);
  s_wait(&spin);
  s_leave(FIBER);
  pion_aio_test_send_gap(NULL);
  IS(peer.n, 50);
  s_end(io, c, &o);
}

static int64_t s_listen(int64_t io) { /* and there is something to send */
  unsigned x = 1;
  for (int i = 0; i < PERIOD; i++) g_bytes[i] = g_bytes[i + PERIOD] = (uint8_t)(s_any(&x, 1 << 16) >> 3);
  return pion_aio_listen(io, "127.0.0.1", 9, 0);
}
static void test_sends(int64_t io, int kind) {
  int64_t l = s_listen(io);
  CHECK(l > 0);
  RUN(test_send_alone(io, l, kind));
  RUN(test_send_together(io, l, kind));
  RUN(test_send_rest(io, l, kind));
  RUN(test_send_too_much(io, l, kind));
  RUN(test_send_shut(io, l, kind));
#ifdef _WIN32
  RUN(test_send_shut_amid(io, l, kind));
  if (g_mode != PION_AIO_THREADS || kind == FIBER) RUN(test_send_rest_amid(io, l, kind)); /* there the pool does it, in the same line */
#endif
  RUN(test_send_passed_on(io, l, kind));
  RUN(test_send_pieces(io, l, kind));
  RUN(test_send_fails(io, l, kind));
  if (kind != PLAIN) RUN(test_send_leaves_at_once(io, l, kind));
  RUN(test_send_closed(io, l, kind));
  RUN(test_send_shutdown(kind));
  if (g_mode == PION_AIO_THREADS && kind == TASK) RUN(test_send_batch(io, l, kind));
  RUN(test_send_tries(io, l, kind));
  RUN(test_try_send_full_partial(io, l, kind));
  if (kind != TASK) RUN(test_try_send_large_partial(io, l));
  RUN(test_try_send_busy(io, l, kind));
  RUN(test_try_send_left(io, l, kind));
  RUN(test_try_send_waiter_arrives(io, l, kind));
  RUN(test_try_send_closed_amid(io, l, kind));
  if (kind != PLAIN) RUN(test_try_send_keeps_cancel(io, l, kind));
  if (kind == FIBER && g_cores == 1) RUN(test_try_send_fair(io, l));
#ifndef _WIN32
  if (kind == PLAIN) RUN(test_send_stack_gone(io, l));
  RUN(test_send_no_memory(io, l, kind));
  RUN(test_send_half(io, l, kind));
  RUN(test_send_half_together(io, l, kind));
  RUN(test_try_send_in_chains(io, l, kind));
  if (kind == PLAIN && g_mode == PION_AIO_THREADS) RUN(test_send_no_memory_long(io, l));
#ifdef __APPLE__
  if (kind == PLAIN) RUN(test_send_whole(io, l));
#endif
#endif
  RUN(test_send_many(io, l, kind));
  if (kind == FIBER) RUN(test_send_many(io, l, MIXED));
  pion_aio_close(io, l);
}
