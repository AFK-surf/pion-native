/* More than one core for the tasks of `pion_aio_fiber.h`. A part of `pion_aio.c`, behind it.
 *
 * Each thread that runs tasks of an Io has a `seat` there: whoever has a group open in it (a guest), and the threads the Io
 * hires, at most one less than it may use cores. A task may run on a hired thread or on the guest that waits for it in the
 * end (`group.root`): nobody else's thread would stay for it. Once it has begun it moves only as
 * `pion_aio_move.h` says. Until then it lies at the seat where it was started (`fresh`), and there are two ways from there:
 *
 * - When its turn comes, that thread gives it to another one that has less to do, by the number of tasks that have begun
 *   (`seat_for`). So clients spread, however little each of them does at first. But not while the tasks here are over
 *   without ever waiting: such a one costs less than telling another thread of it.
 * - A thread with nothing to do takes one from a seat that is not getting on with its own (`seat_look`): there somebody
 *   computes, or that thread does not get its turn. It goes to the one with the least to do of all idle ones (another one
 *   may compute as well, and there it would stay), and not at once if that has more than the one it comes from: a
 *   connection stays where it begins, long after that one goes on again.
 *
 * Of the idle threads one looks (`watched`), for all of them, and the others sleep. So while something lies there that an
 * idle thread may run, one has to look. Three places see to that, each says first what it did and then looks at the rest:
 * who starts a task (`fresh_add`), who becomes idle (`sched_idle`), and who stops looking, for whatever reason (both ends
 * of that in `sched_idle` and `sched_busy`): it calls another one if anything is left.
 *
 * Locks: the Io's, then a seat's `mu`, which is a leaf. */
#include <sched.h>

#define MORE_ROOM 256
struct seat {
  seat *next;   /* of the Io, under its lock */
  seat *beside; /* of the thread, whose business that is */
  io_t *io;
  sched *on;
  int32_t groups, hired; /* how many a guest has open */
  _Atomic int32_t idle;  /* 1: it sleeps, or is about to; 2: and it is the one that looks (`watched`) */
  pthread_t thread;
  pthread_cond_t begun;
  int32_t failed;
  pthread_mutex_t mu;
  fiber *fresh, *fresh_last;
  _Atomic int32_t nfresh;
  _Atomic int32_t away; /* of the tasks that wait to begin at other seats, those for which this one waits in the end */
  _Atomic uint32_t moves; /* one for each that was put here or that this thread took from here */
  uint32_t seen; /* these three are of whoever looks */
  int32_t slow;
  int64_t seen_at, moved_at;
  const fiber *look_hand; /* of whoever looks: what it saw there last, and when that was new */
  int64_t look_at, look_beat;
  int32_t vain;
  _Alignas(64) _Atomic(fiber *) hand; /* what its running task woke last */
  _Alignas(64) _Atomic uint32_t head; /* of `more`, as Go has it: the owner puts them in, it and others take them out */
  _Alignas(64) _Atomic uint32_t tail;
  _Atomic(fiber *) more[MORE_ROOM];
};
#define LOOK 50000 /* ns between two looks */
#define LOOK_ANYWAY 5000000 /* a backstop: nobody sleeps longer than that while anything lies there, whoever looks */
#define STUCK_FOR 5000000 /* so long nothing went on there: then also a thread that has more to do than that one takes a task */
#define BRIEF 5000 /* a thread that gets on faster than that with each of its tasks needs no help */

#ifdef __APPLE__
static int32_t usable_cores(void) { /* no limit but the machine's */
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n < 1 ? 1 : n > 1024 ? 1024 : (int32_t)n;
}
#else
/* As many as may run at once: the threads' own limit and that of the containers around, whichever is less. */
static int32_t quota_in(const char *dir) {
  char path[600], text[64];
  long long quota = -1, period = 100000;
  snprintf(path, sizeof path, "%s/cpu.max", dir);
  FILE *f = fopen(path, "re");
  if (f) {
    if (fgets(text, sizeof text, f) && sscanf(text, "%lld %lld", &quota, &period) < 1) quota = -1; /* "max 100000" */
    fclose(f);
  } else { /* as it was before cgroups had one tree */
    snprintf(path, sizeof path, "%s/cpu.cfs_quota_us", dir);
    if (!(f = fopen(path, "re"))) return INT32_MAX;
    if (fscanf(f, "%lld", &quota) != 1) quota = -1;
    fclose(f);
    snprintf(path, sizeof path, "%s/cpu.cfs_period_us", dir);
    if ((f = fopen(path, "re"))) {
      if (fscanf(f, "%lld", &period) != 1) period = 100000;
      fclose(f);
    }
  }
  if (quota <= 0 || period <= 0) return INT32_MAX;
  long long n = (quota - 1) / period + 1;
  return n > INT32_MAX ? INT32_MAX : (int32_t)n;
}
static int32_t cores_under(const char *root, char *path) { /* `path` is cut off step by step */
  int32_t n = INT32_MAX;
  char dir[560];
  for (;;) {
    snprintf(dir, sizeof dir, "%s%s", root, path);
    int32_t q = quota_in(dir);
    if (q < n) n = q;
    char *end = strrchr(path, '/');
    if (!end) return n;
    *end = 0;
  }
}
static int32_t usable_cores(void) {
  int32_t n = 0;
  for (size_t size = CPU_SETSIZE; size <= 1 << 16 && !n; size *= 2) { /* it refuses a set smaller than the kernel's */
    cpu_set_t *set = CPU_ALLOC(size);
    if (!set) break;
    if (!sched_getaffinity(0, CPU_ALLOC_SIZE(size), set)) n = CPU_COUNT_S(CPU_ALLOC_SIZE(size), set);
    CPU_FREE(set);
  }
  if (n < 1) n = 1;
  FILE *f = fopen("/proc/self/cgroup", "re");
  char line[512];
  while (f && fgets(line, sizeof line, f)) { /* 0::/path or 4:cpu,cpuacct:/path */
    char *names = strchr(line, ':'), *path = names ? strchr(++names, ':') : NULL;
    if (!path) continue;
    *path++ = 0;
    path[strcspn(path, "\n")] = 0;
    int32_t q = INT32_MAX;
    if (!*names) q = cores_under("/sys/fs/cgroup", path);
    else {
      char *rest = NULL, *name = strtok_r(names, ",", &rest); /* it may stand anywhere among them */
      while (name && strcmp(name, "cpu")) name = strtok_r(NULL, ",", &rest);
      if (name) q = cores_under("/sys/fs/cgroup/cpu", path);
    }
    if (q < n) n = q;
  }
  if (f) fclose(f);
  return n < 1 ? 1 : n > 1024 ? 1024 : n;
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_cores(const char *root, const char *path);
int32_t pion_aio_test_cores(const char *root, const char *path) {
  char at[100];
  if (!root) return usable_cores();
  snprintf(at, sizeof at, "%s", path);
  return cores_under(root, at);
}
#endif
#endif

#ifdef PION_AIO_TESTING
static _Atomic int32_t g_given; /* tasks that went to another thread when their turn came */
int32_t pion_aio_test_given(void);
int32_t pion_aio_test_given(void) { return atomic_load(&g_given); }
static _Atomic int32_t g_called; /* how often one that was started had a thread called for it */
int32_t pion_aio_test_called(void);
int32_t pion_aio_test_called(void) { return atomic_load(&g_called); }
#endif
static int may_run(const seat *v, const fiber *f) { return v->hired || f->of->in->root == v; }
/* With the seat's `mu`: where the oldest one hangs that `by` may run. What lies at a guest is all for that guest, and a hired
 * thread may run each: so this goes past others only for a guest that has one `away`. */
static fiber **fresh_for(seat *v, const seat *by, fiber **before) {
  fiber **at = &v->fresh;
  for (*before = NULL; *at && !may_run(by, *at); at = &(*at)->next) *before = *at;
  return at;
}
static int lies_for(seat *v, const seat *by) {
  if (!atomic_load(&v->nfresh) || (!by->hired && !atomic_load(&by->away))) return 0;
  fiber *before;
  pthread_mutex_lock(&v->mu);
  int yes = *fresh_for(v, by, &before) != NULL;
  pthread_mutex_unlock(&v->mu);
  return yes;
}
static fiber *fresh_take(seat *v, const seat *by) {
  fiber *before;
  pthread_mutex_lock(&v->mu);
  fiber **at = fresh_for(v, by, &before), *f = *at;
  if (f) {
    seat *root = f->of->in->root;
    *at = f->next;
    if (v->fresh_last == f) v->fresh_last = before;
    if (root != v) atomic_fetch_sub(&root->away, 1);
    atomic_fetch_sub(&v->nfresh, 1);
    atomic_fetch_sub(&v->io->nfresh, 1);
    if (by == v) atomic_fetch_add_explicit(&v->moves, 1, memory_order_relaxed);
#ifdef PION_AIO_TESTING
    if (f->lone) atomic_fetch_sub(&v->io->hands, 1);
#endif
  }
  pthread_mutex_unlock(&v->mu);
  return f;
}
/* It is going to run there. That thread has a group or is hired, so it is there until the task is over. */
static void seat_give(const seat *to, fiber *f) {
  atomic_store(&f->on, to->on); /* before the task looks whether it was canceled, see `fiber_tell` */
  atomic_fetch_add_explicit(&to->on->busy, 1, memory_order_relaxed);
  if (to->on == t_sched) fiber_ready(f);
  else fiber_post(to->on, f);
}

/* ---- What was woken ---- */
static int32_t more_n(const seat *v) { return (int32_t)(atomic_load(&((seat *)(uintptr_t)v)->tail) - atomic_load(&((seat *)(uintptr_t)v)->head)); }
static int32_t more_here(const sched *s) {
  int32_t n = 0;
  for (const seat *v = s->seats; v; v = v->beside)
    n += (atomic_load_explicit(&((seat *)(uintptr_t)v)->hand, memory_order_relaxed) != NULL) +
         (int32_t)(atomic_load_explicit(&((seat *)(uintptr_t)v)->tail, memory_order_relaxed) - atomic_load_explicit(&((seat *)(uintptr_t)v)->head, memory_order_relaxed));
  return n;
}
static int more_put(seat *v, fiber *f) { /* by its thread */
  uint32_t h = atomic_load_explicit(&v->head, memory_order_acquire), t = atomic_load_explicit(&v->tail, memory_order_relaxed);
  if (t - h >= MORE_ROOM) return 0;
  atomic_store_explicit(&v->more[t % MORE_ROOM], f, memory_order_relaxed);
  atomic_store_explicit(&v->tail, t + 1, memory_order_release);
  return 1;
}
static fiber *more_get(seat *v) { /* the same */
  uint32_t h = atomic_load_explicit(&v->head, memory_order_acquire), t = atomic_load_explicit(&v->tail, memory_order_relaxed);
  while (h != t) {
    fiber *f = atomic_load_explicit(&v->more[h % MORE_ROOM], memory_order_relaxed);
    if (atomic_compare_exchange_weak_explicit(&v->head, &h, h + 1, memory_order_acq_rel, memory_order_acquire)) return f;
  }
  return NULL;
}
static int32_t more_grab(seat *v, fiber **out) { /* by another one */
  for (;;) {
    uint32_t h = atomic_load_explicit(&v->head, memory_order_acquire), t = atomic_load_explicit(&v->tail, memory_order_acquire), n = t - h;
    n -= n / 2;
    if (!n) return 0;
    if (n > MORE_ROOM / 2) continue; /* these two do not belong together */
    for (uint32_t i = 0; i < n; i++) out[i] = atomic_load_explicit(&v->more[(h + i) % MORE_ROOM], memory_order_relaxed);
    if (atomic_compare_exchange_strong_explicit(&v->head, &h, h + n, memory_order_acq_rel, memory_order_relaxed)) return (int32_t)n;
  }
}
static fiber *hand_get(seat *v) { return atomic_load_explicit(&v->hand, memory_order_relaxed) ? atomic_exchange_explicit(&v->hand, NULL, memory_order_acq_rel) : NULL; }
static void more_lay(seat *v, fiber *f) {
  if (more_put(v, f)) return;
  f->queued = 0;
  fiber_ready(f);
}
/* `f` was woken by the running task. 1: another one lies in the ring for that. */
static int hand_over(seat *v, fiber *f) {
  sched *s = t_sched;
  if (!s->cur->led) { s->cur->led = 1; s->nled = 0; } /* see `fiber_first` */
  f->led = 0;
  f->queued = 1;
  if (ST_HAND && !(f = atomic_exchange_explicit(&v->hand, f, memory_order_acq_rel))) return 0;
  more_lay(v, f);
  return 1;
}
/* 2: what was in the hand goes on now; 1: something was put behind those that can go on. */
static int more_next(sched *s) {
  int any = 0;
  for (seat *v = s->seats; v; v = v->beside) {
    fiber *f = hand_get(v), *g = NULL;
    if (f) {
      fiber *last = s->ready ? s->ready_last : NULL;
      f->queued = 0;
      if (!last && !more_n(v)) { fiber_ready(f); return 2; }
      if (++s->nled <= IN_A_ROW) {
        fiber_ready(f);
        f->led = 1;
        if (last) {
          last->next = NULL;
          s->ready_last = last;
          f->next = s->ready;
          s->ready = f;
        }
        return 2;
      }
    }
    if ((g = more_get(v))) {
      g->queued = 0;
      fiber_ready(g);
      any = 1;
    }
    if (f) { fiber_ready(f); any = 1; }
  }
  return any;
}
/* The running task wakes one of this very thread, which may go on anywhere. */
static int more_lie(fiber *f, io_t **call) {
  sched *s = t_sched;
  if (!s->seats || f->roams != 2 || !f->as || f->stays || f->g || f->queued || !atomic_load_explicit(&f->loose, memory_order_relaxed)) return 0;
  seat *v = s->seats;
  while (v && v->io != f->of->io) v = v->beside;
  if (!v) return 0;
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  f->in_ring = 0;
  f->since = 0;
  if (hand_over(v, f)) *call = v->io;
  return 1;
}
/* Something was put there, and nobody will look. */
static int more_lacks(io_t *io) {
  atomic_thread_fence(memory_order_seq_cst);
  return !atomic_load_explicit(&io->watched, memory_order_relaxed) && atomic_load_explicit(&io->nidle, memory_order_relaxed) > 0;
}
static inline __attribute__((always_inline)) fiber *hand_now(void) {
  const sched *s = t_sched;
  return ST_KICK && s && s->seats ? atomic_load_explicit(&s->seats->hand, memory_order_relaxed) : NULL;
}
static __attribute__((noinline)) void hand_kick(fiber *had) {
  seat *v = t_sched->seats;
  fiber *f = had;
  if (!atomic_compare_exchange_strong_explicit(&v->hand, &f, NULL, memory_order_acq_rel, memory_order_relaxed)) return;
  more_lay(v, had);
  if (more_lacks(v->io)) seat_call(v->io, 0);
}

/* ---- Hired threads ---- */
#ifdef PION_AIO_TESTING
/* So many are about to see that somebody looks after what lies there. An idle thread that could run something, while nobody
 * looks and nobody is about to, was forgotten: `g_missed`, and only the backstop helps (`sched_idle`). */
static _Atomic int32_t g_missed;
int32_t pion_aio_test_missed(void);
int32_t pion_aio_test_missed(void) { return atomic_load(&g_missed); }
#define HANDS(io, n) atomic_fetch_add(&(io)->hands, n)
#else
#define HANDS(io, n) ((void)0)
#endif
static void *hired_main(void *p) {
  seat *v = p;
  io_t *io = v->io;
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_post_gap)) usleep((useconds_t)atomic_load(&g_post_gap)); /* it comes late */
#endif
  int32_t e = sched_enter();
  mu_lock(&io->lock);
  if (e) v->failed = 1;
  else {
    int32_t n = atomic_load(&io->nhired);
    v->on = t_sched;
    v->on->seats = v;
    v->next = io->seats; /* now, not by who hired it: it may sleep before that one goes on, and has to be found then */
    io->seats = v;
    atomic_store(&io->hired[n], v);
    atomic_store(&io->nhired, n + 1);
  }
  pthread_cond_signal(&v->begun);
  mu_unlock(&io->lock);
  if (e) return NULL;
  fiber_park(v->on); /* until `seats_dismiss` */
  sched_exit();
  return NULL;
}
static seat *seat_new(io_t *io) {
  seat *v = aligned_alloc(64, sizeof *v);
  if (!v) return NULL;
  memset(v, 0, sizeof *v);
  v->io = io;
  pthread_mutex_init(&v->mu, NULL);
  pthread_cond_init(&v->begun, NULL);
  return v;
}
static void seat_free(seat *v) {
  if (!v) return;
  pthread_mutex_destroy(&v->mu);
  pthread_cond_destroy(&v->begun);
  free(v);
}
/* With the Io's lock, which it gives up while the new thread begins (`hiring`). One more, or NULL: there are enough, one is
 * on its way, or the system has none. `again`: somebody else was refused meanwhile, so the caller has to call once more. */
static seat *seat_hire(io_t *io, int *again) {
  int32_t n = atomic_load(&io->nhired);
  *again = 0;
  if (n >= atomic_load(&io->cores) - 1 || atomic_load(&io->closing)) return NULL;
  if (io->hiring) { io->hiring = 2; return NULL; }
  seat *v = seat_new(io);
  if (!v) return NULL;
  io->hiring = 1;
  v->hired = 1;
#ifdef PION_AIO_TESTING
  int32_t left = atomic_load(&g_threads_left);
  if (left > 0) atomic_store(&g_threads_left, left - 1);
  int e = left ? pthread_create(&v->thread, NULL, hired_main, v) : EAGAIN;
#else
  int e = pthread_create(&v->thread, NULL, hired_main, v);
#endif
  while (!e && !v->on && !v->failed) pthread_cond_wait(&v->begun, &io->lock);
  *again = io->hiring == 2;
  io->hiring = 0;
  cv_all(&io->cond); /* `seats_dismiss` */
  if (!e && !v->failed) return v;
  if (!e) pthread_join(v->thread, NULL);
  seat_free(v);
  atomic_store(&io->cores, n + 1); /* not again and again */
  return NULL;
}
/* When the Io is over and no task is left. */
static void seats_dismiss(io_t *io) {
  mu_lock(&io->lock);
  while (io->hiring) cv_wait(&io->cond, &io->lock); /* by a thread that only looks for work; no other comes, it is closing */
  mu_unlock(&io->lock);
  for (int32_t i = 0; i < atomic_load(&io->nhired); i++) {
    seat *v = atomic_load(&io->hired[i]);
    fiber_post(v->on, &v->on->first);
    pthread_join(v->thread, NULL);
    mu_lock(&io->lock);
    seat **at = &io->seats;
    while (*at != v) at = &(*at)->next;
    *at = v->next;
    mu_unlock(&io->lock);
    seat_free(v);
  }
  atomic_store(&io->nhired, 0);
}

/* ---- Guests ---- With the Io's lock. `spare` is used or freed. */
static void seat_take(group *g, seat *spare) {
  io_t *io = g->io;
  seat *v = t_sched->seats;
  while (v && v->io != io) v = v->beside;
  if (v) seat_free(spare);
  else {
    v = spare;
    v->on = t_sched;
    v->beside = t_sched->seats;
    t_sched->seats = v;
    v->next = io->seats;
    io->seats = v;
  }
  if (!v->hired) v->groups++;
  g->at = v;
  g->root = g->owner ? g->owner->in->root : v;
}
static void seat_leave(group *g) {
  seat *v = g->at, **at;
  if (v->hired || --v->groups) return;
#ifdef PION_AIO_TESTING
  if (atomic_load(&v->away)) atomic_fetch_add(&g_missed, 1); /* it would have looked for them for ever */
#endif
  for (at = &g->io->seats; *at != v; at = &(*at)->next) {}
  *at = v->next;
  for (at = &t_sched->seats; *at != v; at = &(*at)->beside) {}
  *at = v->beside;
  seat_free(v);
}

/* ---- Where a task begins ---- */
/* With the Io's lock: whether something lies at another seat that `w` may run. */
static int more_sees(const seat *w) {
  for (const seat *v = w->io->seats; v; v = v->next)
    if (v != w && more_n(v) > 0) return 1;
  return 0;
}
static int hand_sees(const seat *w) {
  for (seat *v = w->io->seats; v; v = v->next)
    if (v != w && atomic_load_explicit(&v->hand, memory_order_relaxed)) return 1;
  return 0;
}
static int seat_sees(const seat *w) {
  if (more_sees(w)) return 1;
  if (!w->hired) return atomic_load(&w->away) > 0;
  for (const seat *v = w->io->seats; v; v = v->next)
    if (v != w && atomic_load(&v->nfresh)) return 1;
  return 0;
}
/* Makes an idle thread that may run what lies there the one that looks, unless there is one. `hire`: or a new one, which
 * looks by itself. Only one that was found is said to look: whoever starts a task meanwhile believes it. */
static void seat_call(io_t *io, int hire) {
  mu_lock(&io->lock);
  for (int again = 1; again && !atomic_load(&io->watched);) {
    int32_t sleeps = 1;
    seat *v = io->seats;
    while (v && (atomic_load(&v->idle) != 1 || !seat_sees(v))) v = v->next;
    again = 0;
    if (!v) {
      if (hire && atomic_load(&io->nfresh)) seat_hire(io, &again);
      continue;
    }
    atomic_store(&io->watched, 1); /* first: it may stop at once */
    if (atomic_compare_exchange_strong(&v->idle, &sleeps, 2)) poke(v->on->wake_fd); /* it is on the list, so it is there */
    else {
      atomic_store(&io->watched, 0);
      again = 1;
    }
  }
  mu_unlock(&io->lock);
}
/* How many lie there now. `waits`: this thread does nothing before it waits for `f`, so it is there for it sooner than one
 * that is woken. */
static int32_t fresh_add(seat *v, fiber *f, int waits) {
  io_t *io = v->io;
  f->next = NULL;
#ifdef PION_AIO_TESTING
  f->lone = waits; /* it is this thread that sees to it, when it takes it */
#endif
  HANDS(io, 1);
  pthread_mutex_lock(&v->mu);
  if (v->fresh) v->fresh_last->next = f;
  else v->fresh = f;
  v->fresh_last = f;
  if (f->of->in->root != v) atomic_fetch_add(&f->of->in->root->away, 1);
  int32_t n = atomic_fetch_add(&v->nfresh, 1) + 1;
  atomic_fetch_add_explicit(&v->moves, 1, memory_order_relaxed);
  atomic_fetch_add(&io->nfresh, 1); /* then look who sleeps; they do it the other way round */
  pthread_mutex_unlock(&v->mu);
  if (waits) return 0;
  if (!atomic_load(&io->watched) && (atomic_load(&io->nhired) < atomic_load(&io->cores) - 1 || atomic_load(&io->nidle))) {
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_called, 1);
#endif
    seat_call(io, 1);
  }
  HANDS(io, -1);
  return n;
}
/* The one with the least to do, where that makes a difference: not for the only one here beside whoever started it, who may
 * well wait for it. */
static seat *seat_for(seat *v, const fiber *f) {
  io_t *io = v->io;
  int32_t least = atomic_load_explicit(&v->on->busy, memory_order_relaxed);
  if (least < 2 || atomic_load_explicit(&io->brief, memory_order_relaxed)) return v;
  int32_t n = atomic_load(&io->nhired);
  seat *best = v;
  for (int32_t i = -1; i < n; i++) {
    seat *x = i < 0 ? f->of->in->root : atomic_load(&io->hired[i]);
    int32_t busy = x == v ? least : atomic_load_explicit(&x->on->busy, memory_order_relaxed);
    if (busy < least) { least = busy; best = x; }
  }
  if (least > 0 && n < atomic_load(&io->cores) - 1) {
    HANDS(io, 1); /* who was refused meanwhile relies on this thread */
    mu_lock(&io->lock);
    int again;
    seat *x = seat_hire(io, &again);
    mu_unlock(&io->lock);
    if (again) seat_call(io, 1);
    HANDS(io, -1);
    if (x) best = x;
  }
  return best;
}
/* Of the tasks that lie here, the next one: 1, it can go on; 0, there is none for this thread. */
static int fresh_begin(sched *s) {
  for (seat *v = s->seats; v; v = v->beside)
    while (atomic_load(&v->nfresh)) {
      fiber *f = fresh_take(v, v);
      if (!f) break;
      const seat *to = seat_for(v, f);
#ifdef PION_AIO_TESTING
      if (to != v) atomic_fetch_add(&g_given, 1);
#endif
      seat_give(to, f);
      if (to == v) return 1;
    }
  return 0;
}
/* Takes one from whoever does not get on, for the idle thread with the least to do. 1: that is this one. */
static int seat_look(seat *w) {
  io_t *io = w->io;
  fiber *f = NULL;
  seat *to = NULL;
  mu_lock(&io->lock);
  int64_t now = now_ns();
  for (seat *v = io->seats; v && !f; v = v->next) {
    if (v == w || !atomic_load(&v->nfresh)) continue;
    int64_t since = now - v->seen_at;
    uint32_t moves = atomic_load_explicit(&v->moves, memory_order_relaxed);
    if (since >= LOOK) {
      v->slow = (int64_t)(moves - v->seen) <= since / BRIEF;
      if (moves != v->seen) v->moved_at = now;
      v->seen = moves;
      v->seen_at = now;
    }
    if (!v->slow) continue;
    int32_t least = 0;
    to = NULL;
    for (seat *x = io->seats; x; x = x->next) {
      if (x == v || !atomic_load(&x->idle) || !lies_for(v, x)) continue;
      int32_t busy = atomic_load_explicit(&x->on->busy, memory_order_relaxed);
      if (!to || busy < least || (busy == least && x == w)) { least = busy; to = x; }
    }
    if (!to) continue;
    if (least > atomic_load_explicit(&v->on->busy, memory_order_relaxed)) {
      if (now - v->moved_at < STUCK_FOR) continue;
      v->moved_at = now; /* the next one waits as long */
    }
    f = fresh_take(v, to);
  }
  if (f) seat_give(to, f);
  mu_unlock(&io->lock);
  return f && to == w;
}
/* Takes half of what lies at another thread. 1: there was something. */
static int more_look(seat *w) {
  io_t *io = w->io;
  sched *me = t_sched;
  fiber *got[MORE_ROOM / 2];
  int32_t n = 0;
  mu_lock(&io->lock);
  seat *v = io->seats;
  for (; v; v = v->next)
    if (v != w && more_n(v) > 0 && (n = more_grab(v, got))) break;
  if (!n && ST_HAND) {
    int64_t now = now_ns();
    for (v = io->seats; v; v = v->next) {
      fiber *f = v == w ? NULL : atomic_load_explicit(&v->hand, memory_order_acquire);
      if (!f) continue;
      int64_t beat = atomic_load_explicit(&v->on->beat, memory_order_relaxed);
      if (f != v->look_hand || beat != v->look_beat || now - v->look_at > 20 * (int64_t)LOOK) {
        v->look_hand = f;
        v->look_beat = beat;
        v->look_at = now;
      } else if (now - v->look_at >= ST_HANDNS && atomic_compare_exchange_strong_explicit(&v->hand, &f, NULL, memory_order_acq_rel, memory_order_relaxed)) {
        got[n++] = f;
        break;
      }
    }
  }
  if (n) {
    sched *from = v->on;
    pthread_mutex_lock(&from->mu);
    for (int32_t i = 0; i < n; i++) {
      if (!may_run(w, got[i])) { fprintf(stderr, "steal: not for this one\n"); abort(); }
      here_left(from, got[i]);
      atomic_store(&got[i]->on, me);
    }
    pthread_mutex_unlock(&from->mu);
    atomic_fetch_sub_explicit(&from->busy, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&me->busy, n, memory_order_relaxed);
  }
  mu_unlock(&io->lock);
  for (int32_t i = 0; i < n; i++) {
    fiber *f = got[i];
    f->nth = 0;
    here_add(me, f);
    if (i && more_put(w, f)) continue;
    f->queued = 0;
    fiber_ready(f);
  }
  return n > 0;
}
/* Nothing can go on: once, until something came or it is time to look again. A thread may have seats of several Ios, and be
 * the one that looks in each: none of them may wait for another. */
static void sched_idle(sched *s) {
  int64_t wait = FOREVER;
  for (seat *v = s->seats; v; v = v->beside) {
    int32_t was = 0, none = 0;
    io_t *io = v->io;
    if (atomic_compare_exchange_strong(&v->idle, &was, 1)) atomic_fetch_add(&io->nidle, 1);
    if (was != 2) {
      mu_lock(&io->lock);
#ifdef PION_AIO_TESTING
      if (was && !atomic_load(&io->watched) && seat_sees(v) && !atomic_load(&io->hands)) atomic_fetch_add(&g_missed, 1);
#endif
      int mine = (seat_sees(v) || hand_sees(v)) && atomic_compare_exchange_strong(&io->watched, &none, 1);
      v->vain = 0;
      if (mine) atomic_store(&v->idle, 2);
      mu_unlock(&io->lock);
      if (!mine) continue;
    }
    POST_GAP(); /* it looks late */
    if (more_look(v)) { io->more_at = 1; return; }
    if (seat_look(v)) return;
    POST_GAP(); /* and is late to say that it stops */
    mu_lock(&io->lock);
    int more = seat_sees(v) || (hand_sees(v) && ++v->vain < 3);
    if (ST_STAY) {
      int64_t now = now_ns();
      if (more || io->more_at == 1) io->more_at = now;
      else more = now - io->more_at < ST_STAY;
    }
    HANDS(io, 1);
    if (!more) {
      atomic_store(&v->idle, 1);
      atomic_store(&io->watched, 0);
    }
    mu_unlock(&io->lock);
    if (more) wait = LOOK;
    else seat_call(io, 1); /* who added that may have seen that somebody looks */
    HANDS(io, -1);
  }
  for (seat *v = s->seats; v && wait == FOREVER; v = v->beside)
  {
    if (atomic_load(&v->io->nfresh)) wait = LOOK_ANYWAY;
    else if (ST_HAND && atomic_load(&v->io->nidle) <= atomic_load(&v->io->nhired)) wait = 100000000; /* somebody runs */
  }
  sched_ask(s, wait);
}
/* It has something to do again. */
static void sched_busy(sched *s) {
  for (seat *v = s->seats; v; v = v->beside) {
    int32_t was = atomic_exchange(&v->idle, 0);
    if (was) atomic_fetch_sub(&v->io->nidle, 1);
    if (was != 2) continue;
    HANDS(v->io, 1);
    atomic_store(&v->io->watched, 0);
    if (atomic_load(&v->io->nfresh) || atomic_load(&v->io->nidle)) seat_call(v->io, 1); /* somebody else goes on with that */
    HANDS(v->io, -1);
  }
}
