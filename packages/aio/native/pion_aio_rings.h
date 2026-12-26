/* The rings that threads keep for their next group or batch, and what a `fork` leaves of them. A part of `pion_aio_fiber.h`.
 *
 * A ring of io_uring that was closed the kernel frees a while later, and with thousands of them in a second it gets behind:
 * some 200 KB each, or more, which are no process's. One thread that opened a group after the other took all memory of a
 * machine within seconds. So a thread keeps the ring of a group or a batch that is over, with the descriptor that wakes it
 * and the wait for that in it, and takes it again.
 *
 * Only the thread that made a ring can use it, but any can close it. One that is kept is in the list of its thread, and
 * `g_watch_lock` is held by whoever takes it out there, and until it is closed: so nobody closes one that is in use, and who
 * finds none knows that all of them are gone. It goes
 * - to its thread again, for the next group or batch, or as that ends (`keeper_end`),
 * - when nobody took it between two looks of `stall_watch`, which come once a second (`rings_look`),
 * - with the last `Io` (`rings_back`),
 * - when the system has no descriptor or no memory left for something else (`rings_give_way`),
 * - in the child after a `fork`, which can use none and would only keep them from being freed (`rings_forked`).
 *
 * With `RINGS_KEPT` of them in the whole program the next one is closed at once, but not more than `RINGS_CLOSED` in a
 * second: with a group after the other on each of a thousand threads the kernel would be behind again. What is beyond that
 * too is kept in spite of it until `stall_watch` comes, which closes no more than that in a second either: never more than
 * were open at one time. The small ones with which each new `Io` tries whether io_uring works count as well (`ring_to_try`). */
static int watch_begin(void);
static void watch_call_begin(void);
static void rings_forked(void);

/* The child has one thread, and nobody who looks once a second. It must inherit a whole list of
 * stack areas too. Only here are both locks held, the one for the areas last. */
static void fork_before(void) {
  pthread_mutex_lock(&g_watch_lock);
#ifdef __linux__
  pthread_mutex_lock(&g_area_lock);
#endif
}
static void fork_after(void) {
#ifdef __linux__
  pthread_mutex_unlock(&g_area_lock);
#endif
  pthread_mutex_unlock(&g_watch_lock);
}
static void fork_child(void) {
  rings_forked();
  if ((g_watched = t_sched)) t_sched->next = NULL;
  g_watching = 0;
  watch_call_begin();
  fork_after();
}
static int g_hears_forks;
static void forks_begin(void) { g_hears_forks = !pthread_atfork(fork_before, fork_after, fork_child); }
static void hear_forks(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, forks_begin);
}

#ifdef __APPLE__ /* a kqueue goes at once, so nobody keeps one */
static void rings_forked(void) {}
static void rings_look(void) {}
static int rings_left(void) { return 0; }
static int32_t ring_begin(sched *s, int no_ring) {
  (void)no_ring;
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
typedef struct kept {
  struct kept *next;
  ring r;
  int wake_fd;
  int32_t armed; /* it waits for `wake_fd` already */
  int32_t seen;  /* by which look first; 0: by none */
} kept;
typedef struct keeper { /* of one thread */
  struct keeper *next, **at;
  kept *all;
} keeper;
static _Thread_local keeper *t_keeper;
static struct {
  keeper *all;
  int32_t n, looks, closed[2]; /* closed: at once, since `since`; [1]: for who had no descriptor or no memory */
  int64_t since;
} g_kept; /* `g_watch_lock` */

/* From here on to the next note with `g_watch_lock`. */
static kept *kept_take(kept **at) {
  kept *x = *at;
  *at = x->next;
  g_kept.n--;
  return x;
}
static void kept_close(kept **at) {
  kept *x = kept_take(at);
  ring_close(&x->r);
  close(x->wake_fd);
  free(x);
}
static void keeper_in(keeper *k) {
  if ((k->next = g_kept.all)) k->next->at = &k->next;
  k->at = &g_kept.all;
  g_kept.all = k;
}
static int may_close(int room) {
  int64_t now = now_ns();
  if (now - g_kept.since >= 1000000000) { g_kept.since = now; g_kept.closed[0] = g_kept.closed[1] = 0; }
  if (g_kept.closed[room] >= RINGS_CLOSED) return 0;
  g_kept.closed[room]++;
  return 1;
}
static int rings_left(void) { return g_kept.n; }
/* Closes so many at most of those that lay there already when somebody looked last. 1: there are more. */
static int rings_close(int32_t most) {
  for (keeper *k = g_kept.all; k; k = k->next)
    for (kept **at = &k->all; *at;) {
      if (!(*at)->seen) (*at)->seen = g_kept.looks;
      if ((*at)->seen == g_kept.looks) at = &(*at)->next;
      else if (!most--) return 1;
      else kept_close(at);
    }
  return 0;
}
static void rings_unused(int32_t most) {
  enum { SOME = 32 }; /* then others have the lock, to go on */
  g_kept.looks++;
  for (; most > 0 && rings_close(most < SOME ? most : SOME); most -= SOME) {
    pthread_mutex_unlock(&g_watch_lock);
    sched_yield();
    pthread_mutex_lock(&g_watch_lock);
  }
}
static void rings_look(void) { rings_unused(RINGS_CLOSED); }
static void rings_forked(void) {
  for (keeper *k = g_kept.all, *next; k; k = next) {
    next = k->next;
    while (k->all) kept_close(&k->all);
    if (k != t_keeper) free(k);
  }
  g_kept.all = NULL;
  if (t_keeper) keeper_in(t_keeper);
  g_forks++;
  /* An epoll set is one and the same in both: what the child is told of its parent never hears. Those of all threads go, unless
   * the parent was such a child itself. */
  for (sched *s = g_watched; s; s = s->next) if (RINGLESS(s) && s->set.fd >= 0) { close(s->set.fd); s->set.fd = -1; }
}
/* Without it. Whether one more may be opened that is closed at once: that counts too. */
static int ring_to_try(void) {
  pthread_mutex_lock(&g_watch_lock);
  int yes = may_close(0);
  pthread_mutex_unlock(&g_watch_lock);
  return yes;
}
static void rings_back(int room) {
  pthread_mutex_lock(&g_watch_lock);
  for (keeper *k = g_kept.all; k; k = k->next)
    while (k->all && may_close(room)) kept_close(&k->all);
  pthread_mutex_unlock(&g_watch_lock);
}
/* A descriptor is there again at once, the memory a moment later. Once more is always worth it: another thread may just have
 * closed those that were kept, for something of its own. */
static int rings_give_way(int err) {
  if (err != EMFILE && err != ENFILE && err != ENOMEM) return 0;
  rings_back(1);
  return 1;
}
static void keeper_end(void *v) {
  keeper *k = v;
  t_keeper = NULL; /* what still runs on this thread may begin another one, and then this is called again */
  pthread_mutex_lock(&g_watch_lock);
  while (k->all) kept_close(&k->all);
  if ((*k->at = k->next)) k->next->at = k->at;
  pthread_mutex_unlock(&g_watch_lock);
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

/* One for this use with room for so many, or NULL: the caller opens one then. */
static kept *ring_take(int use, unsigned entries, unsigned completions) {
  keeper *k = keeper_mine();
  kept *x = NULL;
  if (!k) return NULL;
  pthread_mutex_lock(&g_watch_lock);
  for (kept **at = &k->all; *at && !x;) {
    if ((*at)->r.use == use && (*at)->r.sq_size >= entries && (*at)->r.cq_mask + 1 >= completions) x = kept_take(at);
    else at = &(*at)->next;
  }
  pthread_mutex_unlock(&g_watch_lock);
  return x;
}
/* Nothing is under way in it but the wait for `wake_fd`. What was not told to the kernel yet, or not looked at, are cancels of
 * what is over: they go first when the ring is used again, and find nothing. */
static void ring_keep(ring *r, int wake_fd, int32_t armed) {
  kept *x = t_keeper && !r->broken ? malloc(sizeof *x) : NULL;
  if (x) {
    *x = (kept){.r = *r, .wake_fd = wake_fd, .armed = armed};
    pthread_mutex_lock(&g_watch_lock);
    int stays = r->born == g_forks && watch_begin() && (g_kept.n < RINGS_KEPT || !may_close(0));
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

/* What a thread with tasks of its own waits in. An epoll set, if there is no ring, is not kept: the kernel frees it at once. */
static int32_t ring_begin(sched *s, int no_ring) {
  kept *x = no_ring ? NULL : ring_take(OF_TASKS, ROOM(256), ROOM(8192));
  if (x) {
    s->r = x->r;
    s->wake_fd = x->wake_fd;
    s->armed = x->armed;
    free(x);
    return 0;
  }
  hear_forks();
  s->r.fd = s->set.fd = -1;
  if ((s->wake_fd = wake_new()) < 0) return s->wake_fd;
  int32_t e = no_ring ? epoll_open(s) : ring_open(&s->r, ROOM(256), ROOM(8192), OF_TASKS);
  if (e < 0) close(s->wake_fd);
  return e;
}
static void ring_end(sched *s) {
  if (!RINGLESS(s)) { ring_keep(&s->r, s->wake_fd, s->armed); return; }
  epoll_close(&s->set);
  close(s->wake_fd);
}

#ifdef PION_AIO_TESTING
int32_t pion_aio_test_rings_kept(void), pion_aio_test_rings_unused(int32_t most), pion_aio_test_give_way(int32_t err),
    pion_aio_test_watching(void), pion_aio_test_area_try(void);
int32_t pion_aio_test_area_try(void) {
  int e = pthread_mutex_trylock(&g_area_lock);
  if (!e) pthread_mutex_unlock(&g_area_lock);
  return e;
}
int32_t pion_aio_test_rings_kept(void) {
  pthread_mutex_lock(&g_watch_lock);
  int32_t n = g_kept.n;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
/* As `stall_watch` does it, but closes only so many: how many it closed. */
int32_t pion_aio_test_rings_unused(int32_t most) {
  pthread_mutex_lock(&g_watch_lock);
  int32_t n = g_kept.n;
  rings_unused(most);
  n -= g_kept.n;
  pthread_mutex_unlock(&g_watch_lock);
  return n;
}
int32_t pion_aio_test_give_way(int32_t err) { return rings_give_way(err); }
int32_t pion_aio_test_watching(void) { /* whether there is a `stall_watch` right now */
  pthread_mutex_lock(&g_watch_lock);
  int32_t is = g_watching;
  pthread_mutex_unlock(&g_watch_lock);
  return is;
}
/* All of them, and a new second begins: as many may be closed at once in it as ever. */
void pion_aio_test_rings_back(void) {
  pthread_mutex_lock(&g_watch_lock);
  for (keeper *k = g_kept.all; k; k = k->next)
    while (k->all) kept_close(&k->all);
  g_kept.since = now_ns();
  g_kept.closed[0] = g_kept.closed[1] = 0;
  pthread_mutex_unlock(&g_watch_lock);
}
#endif
#endif
