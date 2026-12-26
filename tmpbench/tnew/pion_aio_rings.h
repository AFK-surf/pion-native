/* The rings that threads keep for their next group or batch, and what a `fork` leaves of them. A part of `pion_aio_fiber.h`.
 *
 * A ring of io_uring that was closed the kernel frees a while later, and with thousands of them in a second it gets behind:
 * some 200 KB each, or more, which are no process's. One thread that opened a group after the other took all memory of a
 * machine within seconds. So a thread keeps the ring of a group or a batch that is over, with the descriptor that wakes it
 * and the wait for that in it, and takes it again.
 *
 * Only the thread that made a ring can use it, but any can close it. One that is kept is in the list of its thread, and
 * whoever wants it, to use it or to close it, first takes it out there, under `g_watch_lock`: so nobody closes one that is
 * in use. It is taken out by
 * - its thread, for the next group or batch, or as the thread ends (`keeper_end`),
 * - `stall_watch`, once a second, if it lay there already when that looked last (`rings_unused`),
 * - whoever closes the last `Io` (`rings_back`),
 * - the child after a `fork`, which can use none and would only keep them from being freed (`rings_forked`).
 *
 * With `RINGS_KEPT` of them in the whole program the next one is closed at once, but not more than `RINGS_CLOSED` in a
 * second: with a group after the other on each of a thousand threads the kernel would be behind again. What is beyond that
 * too is kept in spite of it until `stall_watch` comes: never more than were open at one time. */
typedef struct kept kept;
static int watch_begin(void);
static kept *rings_forked(void);
static void kept_close(kept *x);

/* The child has one thread, and nobody who looks once a second. */
static void fork_before(void) { pthread_mutex_lock(&g_watch_lock); }
static void fork_parent(void) { pthread_mutex_unlock(&g_watch_lock); }
static void fork_child(void) {
  kept *all = rings_forked();
  if ((g_watched = t_sched)) t_sched->next = NULL;
  g_watching = 0;
  pthread_mutex_unlock(&g_watch_lock);
  kept_close(all);
}
static int g_hears_forks;
static void forks_begin(void) { g_hears_forks = !pthread_atfork(fork_before, fork_parent, fork_child); }
static void hear_forks(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, forks_begin);
}

#ifdef __APPLE__ /* a kqueue goes at once, so nobody keeps one */
static kept *rings_forked(void) { return NULL; }
static kept *rings_unused(void) { return NULL; }
static int rings_left(void) { return 0; }
static void kept_close(kept *x) { (void)x; }
static int32_t ring_begin(sched *s) {
  hear_forks();
  s->r.fd = s->wake_fd = wake_new();
  return s->wake_fd < 0 ? s->wake_fd : 0;
}
static void ring_end(sched *s) {
  free(s->r.fds);
  close(s->wake_fd);
}
#else
#ifndef RINGS_KEPT
#define RINGS_KEPT 64
#endif
#ifndef RINGS_CLOSED
#define RINGS_CLOSED 256
#endif
enum { RING_THREAD, RING_BATCH, RING_WATCHED }; /* what waited in it; the last: a batch, whose thread waited for the ring in its own */
struct kept {
  kept *next;
  ring r;
  int wake_fd;
  int32_t of, armed, seen; /* armed: it waits for `wake_fd` already */
};
typedef struct keeper { /* of one thread */
  struct keeper *next, **at;
  kept *all;
} keeper;
static _Thread_local keeper *t_keeper;
static struct {
  keeper *all;
  int32_t n, closed; /* closed: at once, since `since` */
  int64_t since;
} g_kept; /* `g_watch_lock` */

static void kept_close(kept *x) {
  for (kept *next; x; x = next) {
    next = x->next;
    ring_close(&x->r);
    close(x->wake_fd);
    free(x);
  }
}
/* From here on to the next note with `g_watch_lock`. */
static kept *kept_take(kept **at) {
  kept *x = *at;
  *at = x->next;
  g_kept.n--;
  return x;
}
static void kept_move(kept **at, kept **to) {
  kept *x = kept_take(at);
  x->next = *to;
  *to = x;
}
static void keeper_in(keeper *k) {
  if ((k->next = g_kept.all)) k->next->at = &k->next;
  k->at = &g_kept.all;
  g_kept.all = k;
}
static int may_close(void) {
  int64_t now = now_ns();
  if (now - g_kept.since >= 1000000000) { g_kept.since = now; g_kept.closed = 0; }
  if (g_kept.closed >= RINGS_CLOSED) return 0;
  g_kept.closed++;
  return 1;
}
static int rings_left(void) { return g_kept.n; }
static kept *rings_unused(void) {
  kept *old = NULL;
  for (keeper *k = g_kept.all; k; k = k->next)
    for (kept **at = &k->all; *at;) {
      if ((*at)->seen) kept_move(at, &old);
      else { (*at)->seen = 1; at = &(*at)->next; }
    }
  return old;
}
static kept *rings_forked(void) {
  kept *all = NULL;
  for (keeper *k = g_kept.all, *next; k; k = next) {
    next = k->next;
    while (k->all) kept_move(&k->all, &all);
    if (k != t_keeper) free(k);
  }
  g_kept.all = NULL;
  if (t_keeper) keeper_in(t_keeper);
  g_forks++;
  return all;
}
/* Without it. */
static void rings_back(void) {
  kept *all = NULL;
  pthread_mutex_lock(&g_watch_lock);
  for (keeper *k = g_kept.all; k; k = k->next)
    while (k->all && may_close()) kept_move(&k->all, &all);
  pthread_mutex_unlock(&g_watch_lock);
  kept_close(all);
}
static void keeper_end(void *v) {
  keeper *k = v;
  kept *all = NULL;
  t_keeper = NULL; /* what still runs on this thread may begin another one, and then this is called again */
  pthread_mutex_lock(&g_watch_lock);
  while (k->all) kept_move(&k->all, &all);
  if ((*k->at = k->next)) k->next->at = k->at;
  pthread_mutex_unlock(&g_watch_lock);
  kept_close(all);
  free(k);
}
static pthread_key_t g_keeper; /* only so that `keeper_end` is called */
static int g_keeps;
static void keeps_begin(void) {
  hear_forks();
  g_keeps = g_hears_forks && !pthread_key_create(&g_keeper, keeper_end);
}
/* Before a thread opens a ring, so that a `fork` is heard of while that one is open. */
static keeper *keeper_mine(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  if (t_keeper) return t_keeper;
  pthread_once(&once, keeps_begin);
  keeper *k = g_keeps ? calloc(1, sizeof *k) : NULL;
  if (!k || pthread_setspecific(g_keeper, k)) { free(k); return NULL; }
  pthread_mutex_lock(&g_watch_lock);
  keeper_in(k);
  pthread_mutex_unlock(&g_watch_lock);
  return t_keeper = k;
}

/* One with room for so many, or NULL: the caller opens one then. */
static kept *ring_take(int32_t of, unsigned entries, unsigned completions) {
  keeper *k = keeper_mine();
  kept *x = NULL;
  if (!k) return NULL;
  pthread_mutex_lock(&g_watch_lock);
  for (kept **at = &k->all; *at && !x;) {
    if ((*at)->of == of && (*at)->r.sq_size >= entries && (*at)->r.cq_mask + 1 >= completions) x = kept_take(at);
    else at = &(*at)->next;
  }
  pthread_mutex_unlock(&g_watch_lock);
  return x;
}
/* Nothing is under way in it but the wait for `wake_fd`. What was not told to the kernel yet, or not looked at, are cancels of
 * what is over: they go first when the ring is used again, and find nothing. */
static void ring_keep(int32_t of, ring *r, int wake_fd, int32_t armed) {
  kept *x = t_keeper && !r->broken ? malloc(sizeof *x) : NULL;
  if (x) {
    *x = (kept){.r = *r, .wake_fd = wake_fd, .of = of, .armed = armed};
    pthread_mutex_lock(&g_watch_lock);
    int stays = r->born == g_forks && watch_begin() && (g_kept.n < RINGS_KEPT || !may_close());
    if (stays) {
      x->next = t_keeper->all;
      t_keeper->all = x;
      g_kept.n++;
    }
    pthread_mutex_unlock(&g_watch_lock);
    if (stays) return;
    free(x);
  }
  ring_close(r);
  close(wake_fd);
}

/* What a thread with tasks of its own waits in. */
static int32_t ring_begin(sched *s) {
  kept *x = ring_take(RING_THREAD, 256, 8192);
  if (x) {
    s->r = x->r;
    s->wake_fd = x->wake_fd;
    s->armed = x->armed;
    free(x);
    return 0;
  }
  if ((s->wake_fd = wake_new()) < 0) return s->wake_fd;
  int32_t e = ring_open(&s->r, 256, 8192, 0);
  if (e < 0) close(s->wake_fd);
  return e;
}
static void ring_end(sched *s) { ring_keep(RING_THREAD, &s->r, s->wake_fd, s->armed); }

#ifdef PION_AIO_TESTING
int32_t pion_aio_test_rings_kept(void), pion_aio_test_rings_unused(void);
int32_t pion_aio_test_rings_kept(void) {
  pthread_mutex_lock(&g_watch_lock);
  int32_t n = g_kept.n;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
/* As `stall_watch` does it: how many it closed. */
int32_t pion_aio_test_rings_unused(void) {
  pthread_mutex_lock(&g_watch_lock);
  int32_t n = g_kept.n;
  kept *old = rings_unused();
  n -= g_kept.n;
  pthread_mutex_unlock(&g_watch_lock);
  kept_close(old);
  return n;
}
/* All of them, and from now on as many may be closed at once as ever. */
void pion_aio_test_rings_back(void) {
  kept *all = NULL;
  pthread_mutex_lock(&g_watch_lock);
  for (keeper *k = g_kept.all; k; k = k->next)
    while (k->all) kept_move(&k->all, &all);
  g_kept.closed = 0;
  pthread_mutex_unlock(&g_watch_lock);
  kept_close(all);
}
#endif
#endif
