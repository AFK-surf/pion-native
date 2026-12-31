/* Who leads next when several tasks send on one connection, and where that one goes on: `call_next` in `pion_aio_send.h`. A
 * part of `pion_aio_fiber_test.h`, behind `pion_aio_woken_test.h`, and as there each of these is red without the line that it
 * is for.
 *
 * In line are a thread, which has more to send than there is room for; `FIRST`, which leads once that one is through; two
 * whose parts go out in the same call as its own, so it tells them; `NEXT`, whom it calls to lead; and two behind that one. The
 * second of those that are told is at the thread of `NEXT`, all others elsewhere. */
enum { L_THREAD, L_FIRST, L_TOLD = 3, L_NEXT, L_BEHIND = 2 };
enum { MOVES, HAS_LIMIT, HAS_LOCK, HAS_GROUP, STAYS, L_BOUND }; /* what keeps `NEXT` at its thread */
enum { ENDS, COMPUTES_ON, TRIES_ON };                           /* what `FIRST` does once its part went */
typedef struct {
  a_line w;
  chan *to, *back;
  int next, bound, then;
  int quick, idle;                    /* what is known of `FIRST`; it goes on only when all other threads have nothing to do */
  chan *begins;                       /* and only once the one that waits there has begun */
  int64_t came, called;               /* the counts before anybody was in line */
  _Atomic int waits, calls, ready, begun, over;
  _Atomic int64_t before[WHO], after[WHO]; /* the thread of each as it came into line, and behind that */
  _Atomic int64_t from, pulled, then_pulled;
} led;
static led *g_led;
int32_t pion_aio_test_is_soon(int64_t beat, int64_t stopped, uint32_t rested);
static int64_t led_bytes(const led *x, int from, int to) {
  int64_t n = 0;
  for (int i = from; i < to; i++) n += x->w.s[i].len;
  return n;
}
/* `FIRST` is about to hand over what they have: the system takes all in front of `NEXT`. */
static int64_t led_gap(int32_t at, int64_t n) {
  led *x = g_led;
  if (at != 1 || atomic_fetch_add(&x->calls, 1)) return n;
  with_room(at, n);
  UNTIL(x->ready && (!x->idle || HERE(IDLE) == g_cores - 1));
  if (x->begins) { IS(__wrap_pion_chan_send(x->begins, 1), 1); UNTIL(x->begun); }
  if (g_cores > 1) pion_aio_test_quick(x->quick);
  x->pulled = pion_aio_test_pulled();
  x->from = now_us();
  return led_bytes(x, L_FIRST, x->next);
}
static void led_first(sends *s) {
  led *x = g_led;
  s->got = s_send(s, 0, s->len, -1);
  UNTIL(x->then != COMPUTES_ON || x->over);
  while (x->then == TRIES_ON && s_send(s, 1, 50, 0) == PION_AIO_E_TIMED_OUT) {} /* so long somebody else is at it */
}
static void led_sends(sends *s) {
  led *x = g_led;
  atomic_fetch_add(&x->waits, 1);
  UNTIL(s_count(S_CAME) > x->came); /* `FIRST` is in front of it */
  x->before[s->who] = this_thread();
  s->got = s_send(s, 0, s->len, x->bound == HAS_LIMIT ? 100000 : -1);
  x->after[s->who] = this_thread();
  if (s->who == x->next) x->then_pulled = pion_aio_test_pulled();
}
static void led_here(sends *s) { /* it is where it was called to */
  led *x = g_led;
  lock own = {.mu = PTHREAD_MUTEX_INITIALIZER};
  int64_t v;
  is_called(x->to, x->back);
  atomic_fetch_add(&x->waits, 1);
  IS(__wrap_pion_chan_recv(x->to, &v), 1);
  if (x->bound == HAS_LOCK) __wrap_pion_mutex_lock(&own);
  if (x->bound == HAS_GROUP) IS(pion_aio_group_enter(s->io), 0);
  if (x->bound == STAYS) pion_aio_stay(1);
  led_sends(s);
  if (x->bound == HAS_LOCK) __wrap_pion_mutex_unlock(&own);
  if (x->bound == HAS_GROUP) pion_aio_group_exit();
  if (x->bound == STAYS) pion_aio_stay(-1);
}
static led *led_new(int64_t io, int64_t l, int next, int behind) {
  led *x = g_led = calloc(1, sizeof *x);
  s_line(&x->w, io, l, FIBER, next + behind);
  x->w.s[L_THREAD].kind = PLAIN;
  x->w.s[L_FIRST].f = led_first;
  x->w.s[next].f = led_here;
  x->next = next;
  x->quick = 1;
  x->to = CHAN(1);
  x->back = CHAN(1);
  x->came = s_count(S_CAME);
  x->called = s_count(S_CALLED);
  g_empties = &x->w.o;
  pion_aio_test_send_gap(led_gap);
  s_go(&x->w.s[L_THREAD]);
  UNTIL(x->w.o.bytes);
  IS(pion_aio_group_enter(io), 0);
  return x;
}
static void led_over(led *x) { /* all that they had came, in the order in which they were in line */
  other_side *o = &x->w.o;
  x->ready = x->over = 1;
  o->reads = EVER;
  for (int i = 0; i < x->w.n; i++) s_wait(&x->w.s[i]);
  pion_aio_group_exit();
  pion_aio_test_send_gap(NULL);
  s_end(x->w.io, x->w.c, o);
  CHECK(!o->broken && !o->half && o->n >= x->w.n);
  for (int i = 0; i < x->w.n; i++) { IS(x->w.s[i].got, 0); IS(o->order[i], i); }
  pion_rc_dec(x->to);
  pion_rc_dec(x->back);
  free(x);
}
/* All are in line, and this thread changed tasks once since `NEXT` stopped, to come back to this one. */
static led *led_line(int64_t io, int64_t l, int bound) {
  for (;;) {
    led *x = led_new(io, l, L_NEXT, L_BEHIND);
    x->bound = bound;
    x->w.s[L_TOLD].f = led_here;
    for (int i = L_FIRST; i < x->w.n; i++) {
      int64_t came = s_count(S_CAME);
      s_go(&x->w.s[i]);
      if (i != L_TOLD && i != L_NEXT) { /* it begins elsewhere, since this one gives way to nobody */
        UNTIL(s_count(S_CAME) > came);
        continue;
      }
      CHECK(comes_here(x->to, x->back, &x->waits));
      pion_aio_test_quick(1);
      IS(__wrap_pion_chan_send(x->to, 1), 1);
      while (s_count(S_CAME) == came) gives_way(x->back);
    }
    if (x->before[L_TOLD] == this_thread() && x->before[L_NEXT] == this_thread()) return x;
    led_over(x); /* the system held this thread up, and another one took it meanwhile */
  }
}

/* The thread of `NEXT` computes until all that they send has come: so none of it may need that thread. `FIRST` is over by
 * then; or it computes on, too, and a third thread has to take `NEXT`: it is called where `FIRST` is known for that, and else
 * it looks. Or `FIRST` tries to send again and again without a wait, and then `NEXT` must have its turn in between. */
static void led_comes(led *x) {
  int64_t all = led_bytes(x, 0, x->w.n), from = now_us();
  while (x->w.o.bytes < all && now_us() - from < 5000000) {}
  if (getenv("SHOW")) fprintf(stderr, "led: then %d, quick %d: %lld us until it had come\n", x->then, x->quick, (long long)(now_us() - x->from));
  CHECK(x->w.o.bytes >= all);
}
static void test_led_away(int64_t io, int64_t l, int then, int quick) {
  meet(&(fjob){.io = io});
  for (int round = 0; round < TIMES(5, 2); round++) {
    led *x = led_line(io, l, MOVES);
    x->then = then;
    x->quick = quick;
    if (!quick) pion_aio_test_doze(100000000000); /* nobody looks */
    x->ready = 1;
    x->w.o.reads = EVER;
    led_comes(x);
    if (!quick) pion_aio_test_doze(0);
    led_over(x);
  }
}
/* The same, but that thread has nothing to do for a moment before one begins to compute there: how often it changed tasks until
 * then tells nothing of that one. */
static void led_begins(fjob *j) {
  int64_t v;
  is_called(j->in, j->out);
  pion_aio_stay(1);
  j->a = this_thread();
  atomic_fetch_add(&g_led->waits, 1);
  IS(__wrap_pion_chan_recv(j->in, &v), 1);
  g_led->begun = 1;
  if (g_led->begins) led_comes(g_led); /* else it is at another thread, and `FIRST` may have to go on there */
  pion_aio_stay(-1);
  IS(__wrap_pion_chan_send(j->out, 1), 1);
}
static int led_rested(int64_t io, int64_t l) { /* 0: another thread took that one before, so this tells nothing */
  led *x = led_line(io, l, MOVES);
  fjob j = {.f = led_begins, .io = io, .in = CHAN(1), .out = CHAN(1)};
  int64_t v;
  fgo(&j);
  int here = comes_here(j.in, j.out, &x->waits) && j.a == this_thread();
  if (here) { x->begins = j.in; x->idle = 1; }
  else IS(__wrap_pion_chan_send(j.in, 1), 1);
  x->ready = 1;
  x->w.o.reads = EVER;
  IS(__wrap_pion_chan_recv(j.out, &v), 1);
  led_over(x);
  pion_rc_dec(j.in);
  pion_rc_dec(j.out);
  return here;
}
static void test_led_rested(int64_t io, int64_t l) {
  meet(&(fjob){.io = io});
  for (int round = 0; round < TIMES(5, 2);) round += led_rested(io, l);
}
/* One that has to stay waits until its thread comes to it, and so do those behind it. It goes on there, and nothing is lost. */
static void test_led_bound(int64_t io, int64_t l) {
  meet(&(fjob){.io = io});
  for (int bound = MOVES + 1; bound < L_BOUND; bound++) {
    led *x = led_line(io, l, bound);
    x->ready = 1;
    x->w.o.reads = EVER;
    UNTIL(s_count(S_CALLED) >= x->called + 2 && x->w.o.bytes >= led_bytes(x, 0, L_NEXT));
    computes_for(300);
    IS(x->w.o.bytes, led_bytes(x, 0, L_NEXT));
    TILL(x->w.s[L_NEXT].over);
    IS(x->after[L_NEXT], x->before[L_NEXT]);
    led_over(x);
  }
}
/* It is not taken along where its own thread comes to it soon: that one goes round here, from one task to another. Both of them
 * stay: `FIRST` holds its thread up until it goes round, and would wait for ever for one that this very thread had taken. */
static void led_turns(fjob *j) {
  is_called(j->in, j->out);
  pion_aio_stay(1);
  j->a = this_thread();
  atomic_fetch_add(&g_led->waits, 1);
  while (!g_led->over) { gives_way(j->in); g_led->ready = 1; }
  pion_aio_stay(-1);
}
static int led_soon(int64_t io, int64_t l) { /* 0: another thread took that one before, so this tells nothing */
  led *x = led_line(io, l, MOVES);
  fjob j = {.f = led_turns, .io = io, .in = CHAN(1), .out = CHAN(1)};
  fgo(&j);
  int here = comes_here(j.in, j.out, &x->waits) && j.a == this_thread();
  if (here) {
    x->w.o.reads = EVER;
    while (!x->w.s[L_NEXT].over) gives_way(j.in);
    IS(x->then_pulled, x->pulled);
  }
  led_over(x);
  pion_rc_dec(j.in);
  pion_rc_dec(j.out);
  return here;
}
static void test_led_soon(int64_t io, int64_t l) {
  meet(&(fjob){.io = io});
  for (int round = 0; round < TIMES(5, 2);) round += led_soon(io, l);
}
/* The same in numbers. What is read of its last rest may be newer than the count, which is told by its lower half alone. */
static void test_led_counts(void) {
  IS(pion_aio_test_is_soon(10, 8, 8), 1);
  IS(pion_aio_test_is_soon(10, 9, 5), 0);
  IS(pion_aio_test_is_soon(10, 5, 9), 0);
  IS(pion_aio_test_is_soon(10, 5, 12), 0);
  IS(pion_aio_test_is_soon(((int64_t)1 << 32) + 1, 5, UINT32_MAX), 1);
  IS(pion_aio_test_is_soon(((int64_t)1 << 32) + 10, ((int64_t)1 << 32) + 8, 8), 1);
}
/* `FIRST` is the test itself here, and `NEXT` the only one behind it. That one has a thread with nothing else to do (`apart`), and
 * goes on there, though `FIRST` is quick. Or it is at this thread, which computes on, and then another one has to take it. */
static void *led_reads(void *p) {
  led *x = p;
  UNTIL(s_count(S_CAME) >= x->came + 2);
  x->w.o.reads = EVER;
  return NULL;
}
static int led_by_this(int64_t io, int64_t l, int apart, int quick) { /* 0: another thread took it before, so this tells nothing */
  pthread_t t;
  led *x = led_new(io, l, L_FIRST + 1, 0);
  sends *me = &x->w.s[L_FIRST], *next = &x->w.s[L_FIRST + 1];
  int32_t len = me->len;
  x->then = COMPUTES_ON;
  x->quick = quick;
  x->idle = apart;
  x->ready = 1;
  CHECK(!pthread_create(&t, NULL, led_reads, x));
  if (apart) next->f = led_sends;
  s_go(next);
  if (!apart) {
    CHECK(comes_here(x->to, x->back, &x->waits));
    pion_aio_test_quick(1);
    IS(__wrap_pion_chan_send(x->to, 1), 1);
  }
  UNTIL(x->waits);
  me->got = s_send(me, 0, len, -1);
  me->over = 1;
  int tells = apart || x->before[next->who] == this_thread();
  if (!apart) led_comes(x);
  TILL(next->over);
  if (apart) { IS(x->after[next->who], x->before[next->who]); IS(x->then_pulled, x->pulled); }
  CHECK(!pthread_join(t, NULL));
  led_over(x);
  return tells;
}
static void test_led_by_this(int64_t io, int64_t l, int apart, int quick) {
  meet(&(fjob){.io = io});
  for (int round = 0; round < TIMES(5, 2);) round += led_by_this(io, l, apart, quick);
}
static void test_led_of_two(int64_t io) {
  int64_t l = s_listen(io);
  CHECK(l > 0);
  RUN(test_led_away(io, l, TRIES_ON, 1)); /* nobody else can take it */
  pion_aio_close(io, l);
}
static void test_led(int64_t io) {
  int64_t l = s_listen(io);
  CHECK(l > 0);
  for (int quick = 0; quick < 2; quick++) {
    RUN(test_led_away(io, l, ENDS, quick));
    if (g_cores > 2) RUN(test_led_away(io, l, COMPUTES_ON, quick));
    RUN(test_led_by_this(io, l, 0, quick));
  }
  RUN(test_led_by_this(io, l, 1, 1));
  RUN(test_led_rested(io, l));
  RUN(test_led_bound(io, l));
  RUN(test_led_soon(io, l));
  RUN(test_led_counts());
  pion_aio_close(io, l);
}
/* A thread calls one to lead that goes on already, since it was canceled. What that thread left for it may not reach its next
 * wait, here on a `Channel`, before its own thread has looked: it would have itself behind it, a list without an end. */
static int64_t led_late(int32_t at, int64_t n) {
  led *x = g_led;
  if (at != 2) return n;
  x->w.o.reads = EVER; /* so the one in front is through */
  UNTIL(s_count(S_CALLED) > x->called);
  return n;
}
static void led_again(sends *s) {
  int64_t v;
  s->got = s_send(s, 0, s->len, -1);
  pion_aio_test_gap(between);
  IS(__wrap_pion_chan_recv(g_between.c, &v), 1);
  IS(v, 7);
}
static void test_led_again(int64_t io) {
  int64_t l = s_listen(io);
  led *x = led_new(io, l, L_FIRST, 0);
  sends *s = &x->w.s[L_FIRST];
  s->f = led_again;
  g_between.c = CHAN(1);
  g_between.sends = 0;
  s_go(s);
  TILL(s_count(S_CAME) > x->came);
  pion_aio_test_send_gap(led_late);
  pion_aio_task_cancel(s->id);
  s_wait(s);
  IS(s->got, PION_AIO_E_CANCELED);
  pion_rc_dec(g_between.c);
  x->w.n = 1; /* nothing of the other one came */
  led_over(x);
  pion_aio_close(io, l);
}
/* With one core each thread keeps its tasks. So `NEXT` waits while its thread computes, and those behind it, which are at this
 * one, do too. */
static void *led_guest(void *p) {
  led *x = p;
  int64_t io = x->w.io;
  IS(pion_aio_group_enter(io), 0);
  s_go(&x->w.s[L_NEXT]);
  TILL(s_count(S_CAME) >= x->came + L_NEXT);
  x->ready = 1;
  UNTIL(x->over);
  pion_aio_group_exit();
  return NULL;
}
static void test_led_guests(int64_t io) {
  int64_t l = s_listen(io);
  pthread_t t;
  led *x = led_new(io, l, L_NEXT, L_BEHIND);
  x->w.s[L_NEXT].f = led_sends;
  for (int i = L_FIRST; i < x->w.n; i++) {
    int64_t came = s_count(S_CAME);
    if (i == L_NEXT) CHECK(!pthread_create(&t, NULL, led_guest, x));
    else s_go(&x->w.s[i]);
    TILL(s_count(S_CAME) > came);
  }
  x->w.o.reads = EVER;
  TILL(s_count(S_CALLED) >= x->called + 2 && x->w.o.bytes >= led_bytes(x, 0, L_NEXT));
  IS(pion_aio_sleep(io, 1), 0);
  IS(x->w.o.bytes, led_bytes(x, 0, L_NEXT));
  x->over = 1;
  CHECK(!pthread_join(t, NULL));
  IS(x->after[L_NEXT], x->before[L_NEXT]);
  led_over(x);
  pion_aio_close(io, l);
}
