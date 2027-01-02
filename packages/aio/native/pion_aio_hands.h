/* Threads for what sleeps in its own way (`fiber_aside`), kept for the next such call. A part of `pion_aio_fiber.h`.
 *
 * Every call has a thread to itself, since one may wait for another: none is ever queued behind them, however many there
 * are. Only how many stay when their call is over is bounded, `HANDS_KEPT`, and for how long, `HANDS_REST`. One that does
 * not stay is joined by the task that it worked for; `shutdown` ends and joins all that rest. */
#define HANDS_KEPT 16
#define HANDS_REST INT64_C(10000000000) /* ns */
typedef struct hand hand;
typedef void (*aside_ask_fn)(void *);
typedef struct aside { /* one call. Its task waits, and has this on its stack */
  int32_t (*f)(void *);
  void *with;
  fiber *who;
  int err;
  int32_t r;
  uint64_t fp; /* the controls of the task waiting for this call */
  hand *by;    /* the thread that does it; in the end NULL, unless that one is about to end */
  _Atomic(aside_ask_fn) asks; /* what the task has to do meanwhile, see `aside_ask` */
  void *about;
  /* Where a program's own function runs, see `pion_aio_own.h`. */
  uint32_t as;    /* the `tid` that the task lends, or 0 */
  owns **values;  /* the task's, or `told` */
  owns *told;     /* what the task said of its thread's */
} aside;
struct hand {
  hand *next, *before; /* among those that rest: the last one to begin that goes first, so that the others may leave */
  aside *a;            /* what it has to do, itself guarded by nothing: the task waits for it */
  const sched *whose;  /* and for `g_relief` whose tasks it was called for, */
  int64_t call;        /* which call number, */
  int needs_ring;      /* and whether the relief thread needs an epoll set to switch a held io_uring thread over */
  int over;
  pthread_t th;
  cv cond;
};
static mu g_hands_mu = MU_INIT; /* a leaf: nothing below here and nobody is waited for with it */
static hand *g_hands, *g_hands_left; /* those that rest; those that left by themselves and are not joined yet */
static int32_t g_hands_rest, g_hands_ios; /* so many rest; Ios that are not shut down */
#ifdef HELD
/* For one that is to go on with the tasks of a thread that is held up (`helm_takes`): no task waits for it. */
static aside g_relief;
static int32_t g_hands_away; /* so many are at that, or were called for it (`hands_call`) */
static pthread_cond_t g_hands_back = PTHREAD_COND_INITIALIZER; /* none is */
static int helm_takes(const sched *whose, int64_t call, int needs_ring);
#define IS_RELIEF(a) ((a) == &g_relief)
#else
#define IS_RELIEF(a) 0
#endif
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_hands_ns = HANDS_REST;
AS_WIDE(HANDS_REST, g_hands_ns);
static _Atomic int32_t g_hands_made;
#define HANDS_NS() atomic_load(&g_hands_ns)
/* How many rest, and how many there ever were. `ms`: from now on they rest that long, below 0 as they do. With 0 none does, not even until it has
 * looked at the clock: else that one is called where the system is to be asked for one. */
int32_t pion_aio_test_hands(int32_t ms, int32_t *made);
int32_t pion_aio_test_hands(int32_t ms, int32_t *made) {
  atomic_store(&g_hands_ns, ms < 0 ? HANDS_REST : (int64_t)ms * 1000000);
  *made = atomic_load(&g_hands_made);
  mu_lock(&g_hands_mu);
  int32_t n = g_hands_rest;
  mu_unlock(&g_hands_mu);
  return n;
}
#else
#define HANDS_NS() HANDS_REST
#endif
static void aside_do(aside *a) {
  a->r = a->f(a->with);
  a->err = OWN_ERRNO;
}
static void hand_off(hand *h) { /* with the lock: it rests no longer */
  if (h->before) h->before->next = h->next;
  else g_hands = h->next;
  if (h->next) h->next->before = h->before;
  g_hands_rest--;
}
static void hands_join(hand *h) {
  for (hand *next; h; h = next) {
    next = h->next;
    pthread_join(h->th, NULL);
    cv_destroy(&h->cond);
    free(h);
  }
}
#ifndef _WIN32
/* None of them is there in the child of a `fork`. With the lock, as all that `fork_child` calls. */
static void hands_forked(void) {
  g_hands = g_hands_left = NULL;
  g_hands_rest = 0;
#ifdef HELD
  g_hands_away = 0;
  pthread_cond_init(&g_hands_back, NULL);
#endif
}
#endif
/* Until there is something to do again: 0, it has to leave. */
static int hand_rest(hand *h) {
  int64_t until = now_ns() + HANDS_NS();
  mu_lock(&g_hands_mu);
  while (!h->a && !h->over) {
    int64_t left = until - now_ns();
    if (left <= 0) {
      hand_off(h);
      h->next = g_hands_left;
      g_hands_left = h;
      h->over = 1;
      break;
    }
    cv_wait_ns(&h->cond, &g_hands_mu, left);
  }
  int over = h->over;
  mu_unlock(&g_hands_mu);
  return !over;
}
static void *hand_main(void *v) {
#ifdef HELD
  HELM_HERE();
#endif
  hand *h = v;
  h->th = pthread_self(); /* not by who began it: another Io's end may join it before `pthread_create` is back there */
  do {
    aside *a = h->a;
    int relief = IS_RELIEF(a), vain = 0;
#ifdef HELD
    if (relief) vain = !helm_takes(h->whose, h->call, h->needs_ring); /* it may block all signals, as who began it does: so it does not stay */
    else
#endif
    {
      a->by = h;
      if (fp_now() != a->fp) fp_set(a->fp);
      t_aside = a;
      if (a->as) pion_rc_set_tid(a->as);
      aside_do(a);
#ifndef _WIN32
      if (!a->who) say_last("aio: in the child of a `fork` a function came back that a task gave to `io.blocking`, and that task is in the parent alone. "
                            "End the child in that function, or `fork` outside of `io.blocking`.\n");
#endif
      if (a->as) pion_rc_set_tid(0);
      t_aside = NULL;
    }
    mu_lock(&g_hands_mu);
    int stays = !vain && g_hands_ios > 0 && g_hands_rest < HANDS_KEPT && HANDS_NS() > 0;
    h->a = NULL;
    if (stays) { /* before the task goes on: whatever shuts the Io down after that finds it here */
      h->before = NULL;
      if ((h->next = g_hands)) h->next->before = h;
      g_hands = h;
      g_hands_rest++;
    } else {
      h->next = relief ? g_hands_left : NULL; /* joined alone: it may have rested among others before */
      if (relief) g_hands_left = h;
    }
#ifdef HELD
    if (relief && !--g_hands_away) cv_all(&g_hands_back);
#endif
    mu_unlock(&g_hands_mu);
    if (!relief) {
      if (stays) a->by = NULL;
      fiber_wake(a->who); /* and nothing of `a` from here on: who waits goes on */
    }
    if (!stays) return NULL;
  } while (hand_rest(h));
  return NULL;
}
static int hand_new(aside *a, const sched *whose, int64_t call, int needs_ring);
/* Of the thread that does `a`: something that only the task's own can do, which that one does while it waits. */
static void aside_ask(aside *a, void (*f)(void *), void *v) {
  a->about = v;
  atomic_store_explicit(&a->asks, f, memory_order_release);
  fiber_wake(a->who);
  mu_lock(&g_hands_mu);
  while (atomic_load_explicit(&a->asks, memory_order_acquire)) cv_wait(&a->by->cond, &g_hands_mu);
  mu_unlock(&g_hands_mu);
}
/* Of the task, once it was woken: 0, the call is over. Else it has to wait again, and for nothing else before that. */
static int aside_asked(aside *a) {
  aside_ask_fn f = atomic_load_explicit(&a->asks, memory_order_acquire);
  if (!f) return 0;
  f(a->about);
  mu_lock(&g_hands_mu);
  atomic_store_explicit(&a->asks, NULL, memory_order_release);
  cv_one(&a->by->cond);
  mu_unlock(&g_hands_mu);
  return 1;
}
#ifdef HELD
/* One is about to be called for `g_relief`. With `g_watch_lock`, by which the caller knows that there are still such tasks: later their Io might be
 * shut down already, and nobody would wait for that thread. */
static void hands_call(void) {
  mu_lock(&g_hands_mu);
  g_hands_away++;
  mu_unlock(&g_hands_mu);
}
#endif
/* Somebody does `a` and wakes its task then: 0, or nobody does. */
static int hand_take_ex(aside *a, const sched *whose, int64_t call, int needs_ring) {
  mu_lock(&g_hands_mu);
  hand *h = g_hands, *left = g_hands_left;
  g_hands_left = NULL;
  if (h) {
    hand_off(h);
    h->a = a;
    h->whose = whose;
    h->call = call;
    h->needs_ring = needs_ring;
#ifdef _WIN32
    if (IS_RELIEF(a)) runs_first(h->th->h, 1); /* until it has them (`helm_takes`) */
#endif
    cv_one(&h->cond);
  }
  mu_unlock(&g_hands_mu);
  hands_join(left); /* they do nothing any more */
  if (h) return 0;
  int bad = hand_new(a, whose, call, needs_ring);
#ifdef HELD
  if (bad && IS_RELIEF(a)) {
    mu_lock(&g_hands_mu);
    if (!--g_hands_away) cv_all(&g_hands_back);
    mu_unlock(&g_hands_mu);
  }
#endif
  return bad;
}
static int hand_take(aside *a, const sched *whose) { return hand_take_ex(a, whose, 0, 0); }
static int hand_new(aside *a, const sched *whose, int64_t call, int needs_ring) {
  hand *h = calloc(1, sizeof *h);
  if (!h) return -ENOMEM;
  h->a = a;
  h->whose = whose;
  h->call = call;
  h->needs_ring = needs_ring;
  cv_init(&h->cond);
  pthread_attr_t how;
  pthread_t th;
  int bad = pthread_attr_init(&how);
  if (!bad) {
#ifdef _WIN32
    how.first = IS_RELIEF(a);
#endif
    bad = pthread_attr_setstacksize(&how, WORKER_STACK);
#ifdef PION_AIO_TESTING
    if (!bad && atomic_exchange(&g_no_thread, 0)) bad = EAGAIN;
#endif
    if (!bad) bad = pthread_create(&th, &how, hand_main, h);
    pthread_attr_destroy(&how);
  }
  if (bad) {
    cv_destroy(&h->cond);
    free(h);
  }
#ifdef PION_AIO_TESTING
  else atomic_fetch_add(&g_hands_made, 1);
#endif
  return bad;
}
static void hands_open(void) {
  mu_lock(&g_hands_mu);
  g_hands_ios++;
  mu_unlock(&g_hands_mu);
}
/* An Io is shut down: nobody rests from here on. Others may have to begin anew for the Ios that are left. */
static void hands_close(void) {
  mu_lock(&g_hands_mu);
  g_hands_ios--;
#ifdef HELD
  while (!g_hands_ios && g_hands_away) cv_wait(&g_hands_back, &g_hands_mu); /* they are on their way: no task is left anywhere */
#endif
  hand *left = g_hands_left, *all = g_hands;
  g_hands_left = g_hands = NULL;
  g_hands_rest = 0;
  for (hand *h = all; h; h = h->next) {
    h->over = 1;
    cv_one(&h->cond);
  }
  mu_unlock(&g_hands_mu);
  hands_join(left);
  hands_join(all);
}
