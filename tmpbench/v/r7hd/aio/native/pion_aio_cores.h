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

#define WOKEN 256 /* what finds no room there waits behind the others of its thread */
#define APART 128 /* bytes, or two threads get in each other's way */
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
  int32_t vain; /* so often it looked and there was nothing, since it last took something that was woken */
  int32_t turn;
  uint32_t seen; /* these three are of whoever looks */
  int32_t slow;
  int64_t seen_at, moved_at;
  /* What was woken here and would have to wait, for whoever comes first. Only this thread puts one in, at `tail`; it and all
   * others take them out, at `head`. */
  _Alignas(APART) _Atomic uint32_t head;
  _Alignas(APART) _Atomic uint32_t tail;
  _Atomic(fiber *) woken[WOKEN];
};
#define LOOK 50000 /* ns between two looks */
#ifndef ST_STAY
#define ST_STAY 3
#endif
#ifndef ST_STEP
#define ST_STEP(v) LOOK
#endif
#ifndef ST_CALLS
#define ST_CALLS 4
#endif
#ifndef ST_LAY
#define ST_LAY 0
#endif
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
    atomic_store(&v->on->seated, 1);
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
  void *at;
  if (posix_memalign(&at, APART, sizeof(seat))) return NULL;
  seat *v = memset(at, 0, sizeof *v);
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
    mu_lock(&io->lock); /* first: the others may still look what that thread has in its hand */
    seat **at = &io->seats;
    while (*at != v) at = &(*at)->next;
    *at = v->next;
    mu_unlock(&io->lock);
    fiber_post(v->on, &v->on->first);
    pthread_join(v->thread, NULL);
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
    atomic_store(&t_sched->seated, 1);
    v->next = io->seats;
    io->seats = v;
    atomic_fetch_add(&io->guests, 1);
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
  atomic_store(&t_sched->seated, t_sched->seats != NULL);
  atomic_fetch_sub(&g->io->guests, 1);
  seat_free(v);
}

/* ---- What was woken ----
 * Whoever wakes a task that may move takes it along (`fiber_along`), and there it goes on next: it is the `hand` of its thread.
 * Nobody else gets at that one, so two that only talk to each other need no locked instruction. It goes from there into the
 * ring of the seat, from which whoever has nothing to do takes half:
 *
 * - when the running task wakes one more: the one before it goes there;
 * - when the running task uses a `Channel` again and does not have to wait: so it goes on, and may do so for long (`soon_on`);
 * - at once, if turns take long at this thread (`brief`) and another one has nothing to do.
 *
 * So one that was woken waits at most until the running task waits, gives up its turn or uses a `Channel`. With one core it is
 * the same, and more is not promised: to take it out of the hand another thread would need a locked instruction from this
 * one at each wake, and that costs two such tasks a fifth of all they do. */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_taken; /* tasks that a thread with nothing to do took from another one's ring */
static _Atomic int64_t g_unstuck;  /* and so many from its hand, since what woke them did not stop */
int64_t pion_aio_test_unstuck(void);
int64_t pion_aio_test_unstuck(void) { return atomic_load(&g_unstuck); }
int64_t pion_aio_test_taken(void);
int64_t pion_aio_test_taken(void) { return atomic_load(&g_taken); }
int32_t pion_aio_test_idle(int32_t *pace);
int32_t pion_aio_test_idle(int32_t *pace) {
  *pace = t_sched->slow ? LONG_ONE : t_sched->cur->pace;
  return atomic_load(&t_sched->seats->io->nidle);
}
#endif
static int woken_room(const seat *v) { /* at this thread's own */
  return atomic_load_explicit(&v->tail, memory_order_relaxed) - atomic_load_explicit(&v->head, memory_order_acquire) < WOKEN;
}
static seat *seat_in(const sched *s, const io_t *io) {
  seat *v = s->seats;
  while (v && v->io != io) v = v->beside;
  return v;
}
static int woken_put(seat *v, fiber *f) { /* its thread does. 0: there is no room */
  uint32_t t = atomic_load_explicit(&v->tail, memory_order_relaxed);
  if (!woken_room(v)) return 0;
  atomic_store_explicit(&v->woken[t % WOKEN], f, memory_order_relaxed);
  atomic_store(&v->tail, t + 1); /* then look who sleeps; they do it the other way round */
  if (!atomic_load(&v->io->laid)) atomic_store(&v->io->laid, 1);
  return 1;
}
static fiber *woken_get(seat *v) { /* its thread does, too */
  uint32_t t = atomic_load_explicit(&v->tail, memory_order_relaxed), h = atomic_load_explicit(&v->head, memory_order_acquire);
  while (h != t) {
    fiber *f = atomic_load_explicit(&v->woken[h % WOKEN], memory_order_relaxed);
    if (atomic_compare_exchange_weak(&v->head, &h, h + 1)) return f;
  }
  return NULL;
}
static int32_t woken_half(seat *v, fiber **out) { /* another one does */
  for (;;) {
    uint32_t h = atomic_load(&v->head), n = atomic_load(&v->tail) - h;
    n -= n / 2;
    if (n > WOKEN / 2) continue; /* these two do not belong together */
    for (uint32_t i = 0; i < n; i++) out[i] = atomic_load_explicit(&v->woken[(h + i) % WOKEN], memory_order_relaxed);
    if (!n || atomic_compare_exchange_strong(&v->head, &h, h + n)) return (int32_t)n;
  }
}
static int32_t woken_here(const sched *s) {
  uint32_t n = 0;
  for (const seat *v = s->seats; v; v = v->beside)
    n += atomic_load_explicit(&v->tail, memory_order_relaxed) - atomic_load_explicit(&v->head, memory_order_relaxed);
  return (int32_t)n;
}
/* All that lies in a ring belongs to one guest or another, so a guest takes some only while it is the only one. */
static int takes_woken(const seat *w) { return w->hired || atomic_load(&w->io->guests) == 1; }
/* With the Io's lock: whether something lies in the ring of another seat that `w` may run. */
static int woken_sees(const seat *w) {
  if (!atomic_load(&w->io->laid) || !takes_woken(w)) return 0;
  for (const seat *v = w->io->seats; v; v = v->next)
    if (v != w && atomic_load(&v->tail) != atomic_load(&v->head)) return 1;
  return 0;
}
/* A task of this thread's that can go on, for whoever comes first. What comes back is for `seats_told`. `now`: the running task
 * goes on for long, so the one that looks is not to sleep until its next look (`dozes`). */
static __attribute__((noinline)) io_t *woken_lay(sched *s, fiber *f, int now) {
  seat *v = seat_in(s, f->of->io);
  io_t *io = v->io;
  ZZ(2, 1);
  HANDS(io, 1);
  if (!woken_put(v, f)) fiber_ready(f);
  else if (atomic_load(&io->nidle) && (!atomic_load(&io->watched) || (now && atomic_load(&io->dozes)))) return io;
  HANDS(io, -1);
  return NULL;
}
/* So many turns are over: what one takes here, for `is_quick`. To read the clock at each would cost more than what this decides
 * about. The time that nobody ran is not counted. */
static void turns_over(sched *s, int64_t now) {
  int64_t turns = s->switches - s->turns_at, took = s->turns_from ? now - s->turns_from - s->slept : 0;
  if (turns <= 0) return;
  int zz_was = s->slow;
  s->slow = took >= turns * (s->slow ? QUICK_NS / 8 : QUICK_NS / 2); /* who works on each value takes one and puts one */
  if (zz_was != s->slow) ZZ(s->slow ? 7 : 8, 1);
  atomic_store_explicit(&s->turn, (int32_t)(took / turns < 1000000 ? took / turns : 1000000), memory_order_relaxed);
  s->share_at = s->switches + (turns < 32 ? 2 * turns : 64); /* soon, at first */
  s->turns_at = s->switches;
  s->turns_from = now;
  s->slept = 0;
  ZZ(12, turns);
}
/* The running task looked on since then, instead of a stop: that is none of its own time, but a turn is over. */
static void looked_on(int64_t from) {
  sched *s = t_sched;
  if (!s || !s->seats) return;
  int64_t now = now_ns();
  s->slept += now - from;
  same_turn(s);
  if (s->switches >= s->share_at) turns_over(s, now);
}
/* The running task woke somebody, with several cores: see `pace_of`. */
static void pace_from(sched *s) {
  if (s->cur->due > 0) s->cur->due--;
  else if (!s->since) { s->since = now_ns(); s->calls = 0; }
  else if (++s->calls >= ST_CALLS) pace_of(s);
}
static int is_quick(const sched *s) { return s->cur->pace == QUICK_ONE && !s->slow; }
static io_t *soon_put(sched *s, fiber *f) {
  if (MOVE_ALL() || s->seats->beside) return woken_lay(s, f, 0); /* with several Ios nobody else could tell whose it is */
  fiber *had = soon_take(s);
  atomic_store_explicit(&s->soon, f, memory_order_release);
  return had ? woken_lay(s, had, 0) : NULL;
}
/* The running task woke `f`, which is this thread's by now. The same comes back. */
static __attribute__((noinline)) io_t *soon_over(sched *s, fiber *f) {
  int32_t pace = s->slow ? LONG_ONE : s->cur->pace;
  pace_from(s);
  return pace == LONG_ONE ? woken_lay(s, f, 1) : soon_put(s, f);
}
/* The most frequent case. */
static inline __attribute__((always_inline)) int soon_quick(const sched *s) { return s->cur->due > 0 && !s->slow && !soon_of(s) && !MOVE_ALL(); }
static inline __attribute__((always_inline)) void soon_quickly(sched *s, fiber *f) { /* it is this thread's, and `loose` */
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  f->in_ring = 0;
  s->cur->due--;
  atomic_store_explicit(&s->soon, f, memory_order_release);
}
static void seats_told(io_t *io);
/* The running task goes on after a call that did not wait and woke nobody. */
static __attribute__((noinline)) void soon_on(sched *s) {
  if (s->since && ++s->calls >= ST_CALLS) pace_of(s);
  fiber *f = soon_take(s);
  if (f) seats_told(woken_lay(s, f, 0));
}
static inline __attribute__((always_inline)) void went_on(void) {
  sched *s = t_sched;
  if (s && __builtin_expect(soon_of(s) || s->since, 0)) soon_on(s);
}
/* What goes on next, but for one in the hand, see `fiber_next`: that one comes here only when so many went before the others.
 * What lies in the ring stays there, for everybody, until its turn has come: that is each other time, or when there is nothing
 * else. 0: there is nothing. */
static int sched_next(sched *s) {
  fiber *f = soon_take(s);
  if (f) {
    if (s->ready || woken_here(s)) seats_told(woken_lay(s, f, 0));
    else fiber_ready(f);
  }
  fresh_begin(s);
  if (s->ready && (s->odd = !s->odd)) return 1;
  for (seat *v = s->seats; v; v = v->beside)
    if ((f = woken_get(v))) fiber_front(s, f);
  return s->ready != NULL;
}
/* A task that another thread woke, and that thread here had something to do by then. */
static void posted_lay(sched *s, fiber *f) {
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  f->in_ring = 0;
  seats_told(woken_lay(s, f, 1));
}
/* From here on whoever wakes a task of this thread may leave it here, or no longer: see `fiber_fetch`. */
static void sched_rests(sched *s, int yes) {
  pthread_mutex_lock(&s->mu);
  atomic_store(&s->rests, yes);
  pthread_mutex_unlock(&s->mu);
  if (yes) return;
  if (atomic_load(&s->posted)) sched_posted(s, NULL); /* what came last */
  if (!atomic_load(&g_brisk)) watch_briskly();
}

/* ---- Where a task begins ---- */
/* With the Io's lock: whether something lies at another seat that `w` may run. */
static int seat_sees(const seat *w) {
  if (woken_sees(w)) return 1;
  if (!w->hired) return atomic_load(&w->away) > 0;
  for (const seat *v = w->io->seats; v; v = v->next)
    if (v != w && atomic_load(&v->nfresh)) return 1;
  return 0;
}
/* Makes an idle thread that may run what lies there the one that looks, unless there is one. `hire`: or a new one, which
 * looks by itself. Only one that was found is said to look: whoever starts a task meanwhile believes it. */
static void seat_call(io_t *io, int hire) {
  mu_lock(&io->lock);
  if (atomic_load(&io->watched) && atomic_exchange(&io->dozes, 0))
    for (seat *v = io->seats; v; v = v->next)
      if (atomic_load(&v->idle) == 2) { ZZ(15, 1); poke(v->on->wake_fd); }
  for (int again = 1; again && (atomic_load(&io->nfresh) || atomic_load(&io->laid)) && !atomic_load(&io->watched);) {
    int32_t sleeps = 1;
    seat *v = io->seats;
    while (v && (atomic_load(&v->idle) != 1 || !seat_sees(v))) v = v->next;
    again = 0;
    if (!v) {
      if (hire && atomic_load(&io->nfresh)) seat_hire(io, &again);
      continue;
    }
    atomic_store(&io->watched, 1); /* first: it may stop at once */
    if (atomic_compare_exchange_strong(&v->idle, &sleeps, 2)) { ZZ(6, 1); poke(v->on->wake_fd); }
    else {
      atomic_store(&io->watched, 0);
      again = 1;
    }
  }
  mu_unlock(&io->lock);
}
/* A call of the system to tell another thread of something: that is no part of what the running task does by itself. */
static void told_since(int64_t from) {
  sched *s = t_sched;
  int64_t took = now_ns() - from;
  s->slept += took;
  if (s->since) s->since += took;
}
static void seats_told(io_t *io) {
  if (!io) return;
  int64_t from = now_ns();
  seat_call(io, 0);
  told_since(from);
  HANDS(io, -1); /* `woken_lay` */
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
/* `f` lay in the hand of that thread just now. 1: it is the caller's, who has the Io's lock, so that thread is there. */
static int soon_rob(sched *from, fiber *f) {
  if (!HALTS) return atomic_compare_exchange_strong(&from->soon, &(fiber *){f}, NULL);
  pthread_mutex_lock(&from->mu);
  atomic_store(&from->robbed, f);
  int mine = all_halt() && atomic_load(&from->soon) == f;
  if (!mine) atomic_store(&from->robbed, NULL);
  pthread_mutex_unlock(&from->mu);
  if (mine) ZZ(5, 1);
  return mine;
}
/* With the Io's lock: what a thread has in its hand, while the task that woke it goes on for longer than a quick one does. Who
 * only talks to another one stops long before that, and then nobody waits here. A thread that has several Ios keeps nothing
 * there (`soon_put`), but may just have begun with that. */
static fiber *soon_look(const seat *w) {
  for (const seat *v = w->io->seats; v; v = v->next) {
    sched *s = v->on;
    int64_t beat = atomic_load_explicit(&s->beat, memory_order_relaxed);
    fiber *f = v == w || atomic_load(&s->robbed) ? NULL : atomic_load(&s->soon);
    for (int64_t end = f ? now_ns() + QUICK_NS : 0; f && now_ns() < end; relax())
      if (soon_of(s) != f || atomic_load_explicit(&s->beat, memory_order_relaxed) != beat) f = NULL;
    if (!f || !soon_rob(s, f)) continue;
    if (f->of->io == w->io) return f;
    fiber_post(s, f);
  }
  return NULL;
}
/* Takes half of what lies at one of the others. 1: something can go on here now. Only who looks (`watched`) and may take it
 * puts `laid` down: it sees to all that is left when it stops. */
static int woken_look(seat *w) {
  ZZ(14, 1);
  io_t *io = w->io;
  sched *me = w->on, *from = NULL;
  fiber *got[WOKEN / 2];
  int32_t n = 0;
  if (!takes_woken(w)) return 0;
  mu_lock(&io->lock);
  if (takes_woken(w) && atomic_load(&io->laid)) {
    atomic_store(&io->laid, 0); /* first: whoever puts one in looks at it afterwards */
    for (seat *v = io->seats; v && !n; v = v->next)
      if (v != w && (n = woken_half(v, got))) from = v->on;
    for (const seat *v = io->seats; v; v = v->next)
      if (atomic_load(&v->tail) != atomic_load(&v->head)) { atomic_store(&io->laid, 1); break; }
  }
  if (!n && takes_woken(w) && (got[0] = soon_look(w))) {
    from = atomic_load(&got[0]->on);
    n = 1;
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_unstuck, 1);
#endif
  }
  if (n) {
    ZZ(3, 1); ZZ(4, n);
    w->turn = atomic_load_explicit(&from->turn, memory_order_relaxed);
    POST_GAP();
    pthread_mutex_lock(&from->mu);
    for (int32_t i = 0; i < n; i++) {
      here_left(from, got[i]);
      atomic_store(&got[i]->on, me); /* before the task looks whether it was canceled, see `fiber_tell` */
    }
    pthread_mutex_unlock(&from->mu);
    atomic_fetch_sub_explicit(&from->busy, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&me->busy, n, memory_order_relaxed);
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_taken, n);
#endif
  }
  mu_unlock(&io->lock);
  for (int32_t i = 0; i < n; i++) {
    got[i]->nth = 0;
    here_add(me, got[i]);
    if (!i || !woken_put(w, got[i])) fiber_ready(got[i]);
  }
  return n > 0;
}
/* With the Io's lock: a guest looks, for tasks of its own, and may not take what was woken. A hired thread with nothing to do
 * looks from here on, for both. */
static int watch_pass(seat *v) {
  for (seat *x = v->io->seats; x; x = x->next) {
    int32_t sleeps = 1;
    if (!x->hired || !woken_sees(x) || !atomic_compare_exchange_strong(&x->idle, &sleeps, 2)) continue;
    atomic_store(&v->idle, 1);
    poke(x->on->wake_fd);
    return 1;
  }
  return 0;
}
/* Nothing can go on: once, until something came or it is time to look again. A thread may have seats of several Ios, and be
 * the one that looks in each: none of them may wait for another. Who took something that was woken stays at it for a while,
 * since more of it is likely to come, and whoever puts it there then need not call anybody. */
static void sched_idle(sched *s) {
  int64_t wait = FOREVER;
  if (atomic_load(&s->find) && atomic_exchange(&s->find, 0))
    for (seat *v = s->seats; v; v = v->beside) v->vain = 0;
  for (seat *v = s->seats; v; v = v->beside) {
    int32_t was = 0, none = 0;
    io_t *io = v->io;
    if (atomic_compare_exchange_strong(&v->idle, &was, 1)) atomic_fetch_add(&io->nidle, 1);
    if (was != 2) {
      int woken = atomic_load(&io->laid) && takes_woken(v);
      if (!woken && !atomic_load(&io->nfresh) && v->vain >= ST_STAY) continue;
      mu_lock(&io->lock);
#ifdef PION_AIO_TESTING
      if (was && !atomic_load(&io->watched) && seat_sees(v) && !atomic_load(&io->hands)) atomic_fetch_add(&g_missed, 1);
#endif
      int mine = (woken || seat_sees(v) || v->vain < ST_STAY) && atomic_compare_exchange_strong(&io->watched, &none, 1);
      if (mine) atomic_store(&v->idle, 2);
      mu_unlock(&io->lock);
      if (!mine) continue;
    }
    POST_GAP(); /* it looks late */
    if (woken_look(v)) { v->vain = 0; return; }
    if (seat_look(v)) return;
    POST_GAP(); /* and is late to say that it stops */
    mu_lock(&io->lock);
    int more = seat_sees(v), passed = atomic_load(&io->laid) && !takes_woken(v) && watch_pass(v);
    int64_t next = LOOK;
    if (passed) more = 0;
    else if (!more && v->vain < ST_STAY && atomic_load(&io->nidle) < atomic_load(&io->nhired) + atomic_load(&io->guests)) {
      more = 1;
      next = ST_STEP(v);
      if (next > LOOK) next = LOOK;
      v->vain++;
    }
    HANDS(io, 1);
    if (!more && !passed) {
      atomic_store(&v->idle, 1);
      atomic_store(&io->watched, 0);
    }
    mu_unlock(&io->lock);
    if (more) wait = next < wait ? next : wait;
    else if (!passed && (atomic_load(&io->nfresh) || atomic_load(&io->laid))) seat_call(io, 1); /* who added that may have seen that somebody looks */
    HANDS(io, -1);
  }
  for (seat *v = s->seats; v && wait == FOREVER; v = v->beside)
    if (atomic_load(&v->io->nfresh) || (atomic_load(&v->io->laid) && takes_woken(v))) wait = LOOK_ANYWAY;
  int looks = wait == LOOK;
  for (seat *v = s->seats; v && looks; v = v->beside)
    if (atomic_load(&v->idle) == 2) {
      atomic_store(&v->io->dozes, 1); /* then look; whoever puts one there does it the other way round */
      if (atomic_load(&v->io->laid) && takes_woken(v)) wait = 0;
    }
  sched_ask(s, wait);
  for (seat *v = s->seats; v && looks; v = v->beside)
    if (atomic_load(&v->idle) == 2) atomic_store(&v->io->dozes, 0);
}
/* It has something to do again. */
static void sched_busy(sched *s) {
  for (seat *v = s->seats; v; v = v->beside) {
    int32_t was = atomic_exchange(&v->idle, 0);
    if (was) atomic_fetch_sub(&v->io->nidle, 1);
    if (was != 2) continue;
    HANDS(v->io, 1);
    atomic_store(&v->io->watched, 0);
    if (atomic_load(&v->io->nfresh) || atomic_load(&v->io->laid)) seat_call(v->io, 1); /* somebody else goes on with that */
    HANDS(v->io, -1);
  }
}
