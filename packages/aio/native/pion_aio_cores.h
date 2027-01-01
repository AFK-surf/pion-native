/* More than one core for the tasks of `pion_aio_fiber.h`. A part of `pion_aio.c`, behind it.
 *
 * Each thread that runs tasks of an Io has a `seat` there: whoever has a group open in it (a guest), and the threads the Io
 * hires, at most one less than it may use cores. A task may run on a hired thread or on the guest that waits for it in the
 * end (`group.root`): nobody else's thread would stay for it. Once it has begun it moves only as
 * `pion_aio_move.h` says. Until then it lies at the seat where it was started (`fresh`), and there are two ways from there:
 *
 * - When its turn comes, that thread gives it to another one that has less to do, by the number of tasks that have begun
 *   (`seat_for`), and with it a share of those that lie behind it (`fresh_share`). So clients spread, however little each of
 *   them does at first. But not while the tasks here are over without ever waiting: such a one costs less than telling another
 *   thread of it.
 * - A thread with nothing to do takes one from a seat that is not getting on with its own (`seat_look`): there somebody
 *   computes, or that thread does not get its turn. It goes to the one with the least to do of all idle ones (another one
 *   may compute as well, and there it would stay), and not at once if that has more than the one it comes from: a
 *   connection stays where it begins, long after that one goes on again.
 *
 * A thread that could be hired and is not there yet counts as one that sleeps (`io.nidle`): it is begun when all that are there
 * have something to do, and only then. So the number of threads follows from how much there was to do at once, whoever brought
 * it: tasks that were started, that were woken, or that wait in line at a thread with too many of them (`even_in`).
 *
 * Of the idle threads one looks (`watched`), for all of them, and the others sleep. So while something lies there that an
 * idle thread may run, a task that has not begun (`nfresh`) or one that was woken (`laid`), one has to look. Each place that
 * has to do with that says first what it did and then looks at the rest: who starts a task (`fresh_add`) or lays a woken one
 * there (`woken_lay`), who becomes idle (`sched_idle`), who stops looking, for whatever reason (both ends of that in
 * `sched_idle` and `sched_busy`), and the guest whose leaving lets the other one take what was woken (`seat_leave`): they
 * call another one if anything is left. What another thread keeps in its hand shows nowhere. So a guest that may not run what
 * was woken looks on only while no hired thread sleeps, else it hands the watch on (`watch_pass`).
 *
 * To put a thread to sleep and to call it again takes 10 us and more, and that is as long as a small task lasts. So where those
 * that idle threads took of late lasted about that long (`BRIEF` to `LASTS_MOST`), whoever is awake stays awake for that time:
 * who took one, for the next one, and who was called for one and came too late (`lingers`); and who waits for what others took from it
 * (`look_on`). With nothing there that is a bet, and who lost one lets twice as many pass before the next (`bets`), so a thread
 * that is called now and then pays next to nothing for it. On Apple's systems nobody stays awake (`AWAKE_NS`).
 *
 * Who is through with one that it took, while the one that looks is still on its way, looks itself. Who has run out of its own
 * does not: with all threads busy that happens all the time, and what it took then somebody was called for in vain. And a thread
 * does not bring along all that lies here at once: not while another one is at something and will come for it, if it has nothing
 * else to do, and where tasks wait not before those that have begun had their turn (`fresh_begin`).
 *
 * Nobody is told of anything with the Io's lock held (`to_tell`): to wake a thread takes some us, and whoever needs the lock
 * meanwhile would go to sleep for it, and have to be woken as well.
 *
 * Locks: the Io's, then a seat's `mu`, which is a leaf. */
#ifndef _WIN32
#include <sched.h>
#define memalign_free(p) free(p)
#endif

#define WOKEN 256 /* what finds no room there waits behind the others of its thread */
#define APART 128 /* bytes, or two threads get in each other's way */
typedef struct { uint32_t place, nth; } place_at; /* in the line of its thread (`sched.place`); and it was the `nth` that was laid into a ring there */
struct seat {
  seat *next;   /* of the Io, under its lock */
  seat *beside; /* of the thread, whose business that is */
  io_t *io;
  sched *on;
  int32_t groups, hired; /* how many a guest has open; 0: it is a guest's, 2: and it was `stall_watch` that hired its thread */
  _Atomic int32_t idle;  /* 1: it sleeps, or is about to; 2: and it is the one that looks (`watched`) */
  pthread_t thread;
  pthread_cond_t begun;
  int32_t failed;
#ifdef PION_AIO_TESTING
  int32_t by_watch; /* `stall_watch` hired it, whatever `hired` says */
#endif
  int32_t gone; /* whoever had the tasks last is through with all of it, under the Io's lock */
  pthread_mutex_t mu;
  fiber *fresh, *fresh_last;
  _Atomic int32_t nfresh;
  _Atomic int32_t away; /* of the tasks that wait to begin at other seats, those for which this one waits in the end */
  _Atomic uint32_t moves; /* one for each that was put here or that this thread took from here */
  _Atomic int32_t taken; /* so many that lay here others took, and they are not over; but none that was `sent` here */
  _Atomic int32_t vain; /* so often it looked and there was nothing, since it last took something that was woken; its thread's own */
  int32_t due;  /* its thread has to call another one of this Io, see `seat_due` */
  int32_t ntook; /* so many it took from others, up to `COLD`; its thread's own, as is `took_at` */
  int64_t took_at; /* then it began with the last of those, see `took_over`; -1: and has begun others since, that were `sent` here */
  int32_t pass, idled; /* as `t_pass` and `t_vain`, see `lingers` */
  _Atomic int32_t called; /* somebody made it the one that looks, for a task that had not begun, and it has not looked since */
  _Atomic int32_t checking; /* tasks at this seat that called pion_aio_check and have not waited since; only its thread writes it */
  int32_t lay;  /* so many tasks lay in the Io when it looked last and took none; its thread's own, too */
  uint32_t seen; /* from here on: of whoever looks */
  int32_t slow;
  int64_t seen_at, moved_at;
  fiber *kept; /* see `soon_note` */
  int64_t kept_beat;
  /* What was woken here and would have to wait, for whoever comes first. Who took long the last time lies in a ring of its own, the
   * second one, since the others may go in front of it (`woken_next`). Only this thread puts one in, at `tail`; it and all others
   * take them out, at `head`. */
  _Alignas(APART) _Atomic uint32_t head[2];
  _Alignas(APART) _Atomic uint32_t tail[2];
  _Atomic(fiber *) woken[2][WOKEN];
  place_at stood[2][WOKEN]; /* for each of these; its thread's own */
};
#define LOOK INT64_C(50000) /* ns between two looks */
#define STAYS_FOR 3 /* so many looks for nothing before who took something that was woken stops looking for more */
#define PACE_CALLS 4 /* so many calls of a `Channel` later the running task still goes on: see `pace_on` */
#define LOOK_ANYWAY 5000000 /* a backstop: nobody sleeps longer than that while anything lies there, whoever looks */
#define STUCK_FOR 5000000 /* so long nothing went on there: then also a thread that has more to do than that one takes a task */
#define BRIEF 5000 /* a thread that gets on faster than that with each of its tasks needs no help */
#define COLD 2 /* so many that a thread takes from others tell nothing yet: their stacks are still to be made */
#define LASTS_MOST 20000 /* where what is taken lasts longer, a thread that sleeps in between loses little by it */
#define SHARE 32 /* so many at most go along with one that is given away (`fresh_share`); and in a whole Io so many new ones are few (`are_many`) */
#ifndef LIES_FOR
#define LIES_FOR INT64_C(2000) /* ns */
#endif
#ifndef AWAKE_NS
#ifdef __APPLE__
#define AWAKE_NS INT64_C(0) /* nobody does: two tasks that answer each other took 10 to 17% longer with it, and small ones 3 to 12% more processor time */
#else
#define AWAKE_NS INT64_C(10000) /* and where it does not, so long one stays awake: for the next one (`lingers`), and for what others took from it (`look_on`) */
#endif
#endif

#ifdef __APPLE__
static int32_t usable_cores(void) { /* no limit but the machine's */
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n < 1 ? 1 : n > 1024 ? 1024 : (int32_t)n;
}
#elif defined(_WIN32)
/* More than 64 processors come in groups. A program is told of those in one of them (`mine` of `all`). It has no others, but from
 * Windows 11 and Server 2022 on it has `every` one there is, unless it was given a limit. */
static int32_t cores_of(uint64_t mine, uint64_t all, int spans, int32_t every) {
  int32_t n = mine && (mine != all || !spans) ? __builtin_popcountll(mine) : every;
  return n < 1 ? 1 : n > 1024 ? 1024 : n;
}
static int32_t usable_cores(void) {
  DWORD_PTR mine = 0, all = 0;
  if (!GetProcessAffinityMask(GetCurrentProcess(), &mine, &all)) mine = 0;
  int spans = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessDefaultCpuSetMasks") != NULL; /* came with that */
  return cores_of(mine, all, spans, (int32_t)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_cores_of(uint64_t mine, uint64_t all, int32_t spans, int32_t every); /* `every` 0: as it is here */
int32_t pion_aio_test_cores_of(uint64_t mine, uint64_t all, int32_t spans, int32_t every) { return every ? cores_of(mine, all, spans, every) : usable_cores(); }
#endif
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
static _Atomic int32_t g_given, g_gives, g_share; /* tasks that went to another thread when their turn came, or along with one of these; so often that was done; and so many went along at most */
int32_t pion_aio_test_given(void), pion_aio_test_sends(void), pion_aio_test_share(void);
int32_t pion_aio_test_given(void) { return atomic_load(&g_given); }
int32_t pion_aio_test_sends(void) { return atomic_load(&g_gives); }
int32_t pion_aio_test_share(void) { return atomic_exchange(&g_share, 0); }
static _Atomic int32_t g_called; /* how often one that was started had a thread called for it */
int32_t pion_aio_test_called(void);
int32_t pion_aio_test_called(void) { return atomic_load(&g_called); }
#endif
/* What idle threads take from others keeps them busy for so many ns, as a rule; 0: they took nothing yet. */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_lasts, g_awake, g_lies; /* as if it were so, whatever is measured; and instead of `AWAKE_NS` and `LIES_FOR` */
void pion_aio_test_lasts(int64_t ns), pion_aio_test_awake(int64_t ns), pion_aio_test_lies(int64_t ns);
void pion_aio_test_lasts(int64_t ns) { atomic_store(&g_lasts, ns); }
void pion_aio_test_awake(int64_t ns) { atomic_store(&g_awake, ns); }
void pion_aio_test_lies(int64_t ns) { atomic_store(&g_lies, ns); }
AS_WIDE(AWAKE_NS, g_awake);
AS_WIDE(LIES_FOR, g_lies);
#define AWAKE() (atomic_load(&g_awake) ? atomic_load(&g_awake) : AWAKE_NS)
#define LIES() (atomic_load(&g_lies) ? atomic_load(&g_lies) : LIES_FOR)
#define LASTS(io) (atomic_load(&g_lasts) ? atomic_load(&g_lasts) : atomic_load_explicit(&(io)->lasts, memory_order_relaxed))
#else
#define AWAKE() AWAKE_NS
#define LIES() LIES_FOR
#define LASTS(io) atomic_load_explicit(&(io)->lasts, memory_order_relaxed)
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
  lock_soon(&v->mu);
  int yes = *fresh_for(v, by, &before) != NULL;
  pthread_mutex_unlock(&v->mu);
  return yes;
}
static void taken_over(fiber *f) {
  atomic_fetch_sub_explicit(&f->from->taken, 1, memory_order_relaxed);
  f->from = NULL;
}
static fiber *fresh_take(seat *v, const seat *by) {
  fiber *before;
  lock_soon(&v->mu);
  fiber **at = fresh_for(v, by, &before), *f = *at;
#ifdef PION_AIO_TESTING
  if (by == v && at != &v->fresh) { fprintf(stderr, "aio: at a guest lies a task that it may not run\n"); abort(); }
#endif
  if (f) {
    seat *root = f->of->in->root;
    *at = f->next;
    if (v->fresh_last == f) v->fresh_last = before;
    if (root != v) atomic_fetch_sub(&root->away, 1);
    atomic_fetch_sub(&v->nfresh, 1);
    atomic_fetch_sub(&v->io->nfresh, 1);
#ifdef PION_AIO_TESTING
    if (f->sent && atomic_load(&f->on) != v->on) { fprintf(stderr, "aio: one that was sent along still belongs to the thread that it came from\n"); abort(); }
    if (f->lone) atomic_fetch_sub(&v->io->hands, 1);
#endif
    if (by == v) atomic_fetch_add_explicit(&v->moves, 1, memory_order_relaxed);
    else if (f->sent) { /* not `taken`: that thread never had it, and none of its tasks waits for it more than for any other */
      atomic_fetch_sub_explicit(&v->on->busy, 1, memory_order_relaxed);
      f->sent = 0;
    } else {
      f->from = v;
      atomic_fetch_add_explicit(&v->taken, 1, memory_order_relaxed);
    }
  }
  pthread_mutex_unlock(&v->mu);
  return f;
}
/* It is going to run there. That thread has a group or is hired, so it is there until the task is over. */
static void seat_give(const seat *to, fiber *f) {
  f->brought = 0;
  atomic_store(&f->on, to->on); /* before the task looks whether it was canceled, see `fiber_tell` */
  if (!f->sent) atomic_fetch_add_explicit(&to->on->busy, 1, memory_order_relaxed);
  f->sent = 0;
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
#ifdef HELD
static void helm_begin(int strict), helm_over(void);
static int helm_park(void);
#endif
static void *hired_main(void *p) {
#ifdef HELD
  HELM_HERE();
#endif
  seat *v = p;
  io_t *io = v->io;
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_post_gap)) pause_us(atomic_load(&g_post_gap)); /* it comes late */
  gap(29);
#ifdef _WIN32
  if (v->by_watch && GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_TIME_CRITICAL) say_last("aio: who is hired by `stall_watch`, which waits for it, does not go first\n");
#endif
#endif
  int32_t e = sched_enter(io->no_ring, 1);
  mu_lock(&io->lock);
#ifndef _WIN32
  /* Each blocks what the first one does, and that one what the thread of the program did that hired it. But `stall_watch` blocks all signals: so where
   * that hired the first one, it is what the last guest did as it came. */
  const seat *first = atomic_load(&io->hired[0]);
  const sigset_t *blocks = first ? &first->on->signals : v->hired == 2 ? &io->signals : NULL;
  if (blocks) pthread_sigmask(SIG_SETMASK, blocks, NULL);
  if (!e) pthread_sigmask(SIG_SETMASK, NULL, &t_sched->signals);
#endif
  if (e) v->failed = 1;
  else {
    int32_t n = atomic_load(&io->nhired);
    v->on = t_sched;
    v->on->seats = v;
    atomic_store(&v->on->seated, io->self);
    v->next = io->seats; /* now, not by who hired it: it may sleep before that one goes on, and has to be found then */
    io->seats = v;
    atomic_store(&io->hired[n], v);
    atomic_store(&io->nhired, n + 1);
    atomic_fetch_sub(&io->nidle, 1); /* from here on it sleeps only when it says so */
  }
  pthread_cond_signal(&v->begun);
  mu_unlock(&io->lock);
  if (e) return NULL;
#ifdef _WIN32
  if (v->hired == 2) runs_first(GetCurrentThread(), 0);
#endif
  gap(30);
#ifdef HELD
  helm_begin(io->strict);
#endif
  watch_anew();
#ifdef HELD
  if (helm_park()) helm_over(); /* until `seats_dismiss`; or its tasks are at another thread, and that one does this */
#else
  fiber_park(v->on);
  sched_exit();
#endif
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
  memalign_free(v);
}
/* With the Io's lock, which it gives up while the new thread begins (`hiring`). One more, or NULL: there are enough, one is
 * on its way, or the system has none. `again`: somebody else was refused meanwhile, so the caller has to call once more. `watch`: that is `stall_watch`. */
static seat *seat_hire_by(io_t *io, int *again, int watch) {
  int32_t n = atomic_load(&io->nhired);
  *again = 0;
  if (n >= atomic_load(&io->cores) - 1 || atomic_load(&io->closing)) return NULL;
  if (io->hiring) { io->hiring = 2; return NULL; }
  seat *v = seat_new(io);
  if (!v) return NULL;
  io->hiring = 1;
  v->hired = watch ? 2 : 1;
  const pthread_attr_t *how = NULL;
#ifdef _WIN32
  const pthread_attr_t first = {.first = 1};
  if (watch) how = &first; /* until it is there nobody looks who is held up, see `runs_first` */
#endif
#ifdef PION_AIO_TESTING
  v->by_watch = t_watches;
  int32_t left = atomic_load(&g_threads_left);
  if (left > 0) atomic_store(&g_threads_left, left - 1);
  int e = left ? pthread_create(&v->thread, how, hired_main, v) : EAGAIN;
#else
  int e = pthread_create(&v->thread, how, hired_main, v);
#endif
  while (!e && !v->on && !v->failed) pthread_cond_wait(&v->begun, &io->lock);
  *again = io->hiring == 2;
  io->hiring = 0;
  cv_all(&io->cond); /* `seats_dismiss` */
  if (!e && !v->failed) return v;
  if (!e) pthread_join(v->thread, NULL);
  seat_free(v);
  if (n || !io->strict) { /* not again and again */
    atomic_fetch_sub(&io->nidle, atomic_load(&io->cores) - 1 - n);
    atomic_store(&io->cores, n + 1);
  }
  return NULL;
}
static seat *seat_hire(io_t *io, int *again) { return seat_hire_by(io, again, 0); }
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
#ifdef HELD
    mu_lock(&io->lock);
    while (!v->gone) cv_wait(&io->cond, &io->lock); /* that may be another thread than `v->thread` */
    mu_unlock(&io->lock);
#endif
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
    crews_over(t_sched); /* from here on they are not this thread's alone, */
    t_sched->nfar = t_sched->fewer = 0; /* and what it counted while they were is over */
    t_sched->seats = v;
    atomic_store(&t_sched->seated, io->self);
    v->next = io->seats;
    io->seats = v;
    atomic_fetch_add(&io->guests, 1);
#ifndef _WIN32
    if (!atomic_load(&io->nhired)) pthread_sigmask(SIG_SETMASK, NULL, &io->signals);
#endif
  }
  if (!v->hired) v->groups++;
  g->at = v;
  g->root = g->owner ? g->owner->in->root : NULL;
  if (!g->root) g->root = v; /* and in the child of a `fork` whoever forked is in a group without one */
}
/* 1: `seat_call` is due, without the lock. The guest that is left may take what was woken from here on (`takes_woken`). */
static AWAY int seat_leave(group *g) { /* behind the group's wait */
  seat *v = g->at, **at;
  io_t *io = g->io;
  if (v->hired || --v->groups) return 0;
#ifdef PION_AIO_TESTING
  if (atomic_load(&v->away)) atomic_fetch_add(&g_missed, 1); /* it would have looked for them for ever */
#endif
  for (at = &io->seats; *at != v; at = &(*at)->next) {}
  *at = v->next;
  for (at = &t_sched->seats; *at != v; at = &(*at)->beside) {}
  *at = v->beside;
  atomic_store(&t_sched->seated, t_sched->seats ? t_sched->seats->io->self : 0);
  seat_free(v);
  HANDS(io, 1);
  if (atomic_fetch_sub(&io->guests, 1) == 2 && atomic_load(&io->laid)) return 1;
  HANDS(io, -1);
  return 0;
}

/* ---- What was woken ----
 * A task that can go on is either at a thread that comes to it at once, or where all others get at it. So one that a task of
 * this thread woke, and that may go on at another one, lies at one of two places. In the hand of this thread (`soon`) it goes
 * on next, and two that only talk to each other need no locked instruction for that. From the ring of the seat (`woken`)
 * whoever has nothing to do takes half. It goes into the ring
 *
 * - at once, if the task that woke it goes on for long after that, by what it showed so far, or is steady (`pace_of`), if turns take
 *   long at this thread (`are_slow`), see `soon_over`, if it took long itself the last time (`is_long`), or if it has time (`calm`);
 * - when that one wakes one more, or uses a `Channel` again and does not have to wait: so it goes on (`soon_on`);
 * - when so many went before all others (`IN_A_ROW`) that these have their turn, or while turns take long (`sched_next`).
 *
 * What is left is a task that is quick as a rule, and this time goes on for long without any such call. Then whoever looks
 * takes the woken one out of the hand after `QUICK_NS` (`soon_left`), and when nobody looks `stall_watch` sees to that, within
 * two times `HELD_MOST`: it calls whoever sleeps, or hires one more (`seat_kept`). Longer than that it lies nowhere while another
 * thread has nothing to do, or could be hired. */
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_taken; /* tasks that a thread with nothing to do took from another one's ring */
static _Atomic int64_t g_unstuck;  /* and so many from its hand, since what woke them did not stop */
int64_t pion_aio_test_unstuck(void);
int64_t pion_aio_test_unstuck(void) { return atomic_load(&g_unstuck); }
int64_t pion_aio_test_taken(void);
int64_t pion_aio_test_taken(void) { return atomic_load(&g_taken); }
static _Atomic int64_t g_woken_looks; /* so many times somebody looked for what was woken */
int64_t pion_aio_test_woken_looks(void);
int64_t pion_aio_test_woken_looks(void) { return atomic_load(&g_woken_looks); }
static _Atomic int64_t g_doze; /* so long the one that looks sleeps until its next look, instead of `LOOK` */
AS_WIDE(LOOK, g_doze);
#define DOZE() (atomic_load(&g_doze) ? atomic_load(&g_doze) : LOOK)
static _Atomic int32_t g_rob; /* whoever has nothing to do looks all the time, and takes what others have in their hands at once */
#define ROB() atomic_load_explicit(&g_rob, memory_order_relaxed)
void pion_aio_test_rob(int32_t yes);
void pion_aio_test_rob(int32_t yes) { atomic_store(&g_rob, yes); }
static _Atomic int64_t g_guest_looks; /* so many times a guest that may not take what was woken went on looking */
int64_t pion_aio_test_guest_looks(void);
int64_t pion_aio_test_guest_looks(void) { return atomic_load(&g_guest_looks); }
static _Thread_local int32_t t_inside; /* this thread is in a channel, or has the lock of a shard or of a line */
static AWAY void inside(int32_t n) { t_inside += n; } /* what locks may stand behind a wait: `pion_aio_move.h` */
#define INSIDE(n) inside(n)
static AWAY void not_inside(void) {
  if (!t_inside) return;
  fprintf(stderr, "aio: another thread of an Io is called with a lock that it may need\n");
  abort();
}
#else
#define DOZE() LOOK
#define ROB() 0
#define INSIDE(n) ((void)0)
#define not_inside() ((void)0)
#endif
static int woken_room(const seat *v, int k) { /* at this thread's own */
  return atomic_load_explicit(&v->tail[k], memory_order_relaxed) - atomic_load_explicit(&v->head[k], memory_order_acquire) < WOKEN;
}
static seat *seat_in(const sched *s, const io_t *io) {
  seat *v = s->seats;
  while (v && v->io != io) v = v->beside;
  return v;
}
static int woken_put(seat *v, fiber *f) { /* its thread does. 0: there is no room */
  sched *s = v->on;
  const int k = f->is_long != 0;
  uint32_t t = atomic_load_explicit(&v->tail[k], memory_order_relaxed);
  if (!woken_room(v, k)) return 0;
  v->stood[k][t % WOKEN] = (place_at){s->place + (uint32_t)s->nready, s->laid++};
  atomic_store_explicit(&v->woken[k][t % WOKEN], f, memory_order_relaxed);
  atomic_store(&v->tail[k], t + 1); /* then look who sleeps; they do it the other way round */
  if (!atomic_load(&v->io->laid)) atomic_store(&v->io->laid, 1);
  return 1;
}
/* Who stood at `place` in the line went to another thread (`by` -1), or somebody came in behind that one (1): so whatever lies in a ring here and comes behind
 * that is one place closer or further. */
static void woken_shift(const sched *s, uint32_t place, int32_t by) {
  for (seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < 2; k++)
      for (uint32_t h = atomic_load_explicit(&v->head[k], memory_order_relaxed), t = atomic_load_explicit(&v->tail[k], memory_order_relaxed); h != t; h++) {
        place_at *at = &v->stood[k][h % WOKEN];
        if ((int32_t)(at->place - place) > 0) at->place += (uint32_t)by;
      }
}
/* Those in front of the line go on before all that lies in a ring here, so this has its place behind them: also behind one that is there only since others left the line
 * (`line_leave`), and, if the first one `goes` on in any case, behind that one (`ready_await`). Without that it was one place late for each of these from then on, and whoever gave its turn went
 * on behind all of them, not behind the first (`line_begins`). */
static void woken_behind(const sched *s, int goes) {
  uint32_t place = s->place;
  for (const fiber *f = s->ready; f && (f->led || goes); f = f->next, goes = 0) place++;
  for (seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < 2; k++)
      for (uint32_t h = atomic_load_explicit(&v->head[k], memory_order_relaxed), t = atomic_load_explicit(&v->tail[k], memory_order_relaxed); h != t; h++) {
        place_at *at = &v->stood[k][h % WOKEN];
        if ((int32_t)(at->place - place) >= 0) break; /* nor is any that was laid there later */
        at->place = place;
      }
}
static int32_t woken_half(seat *v, fiber **out) { /* another one does, first of those that take long: they gain most by a thread of their own */
  for (int k = 1; k >= 0;) {
    uint32_t h = atomic_load(&v->head[k]), n = atomic_load(&v->tail[k]) - h;
    n -= n / 2;
    if (n > WOKEN / 2) continue; /* these two do not belong together */
    for (uint32_t i = 0; i < n; i++) out[i] = atomic_load_explicit(&v->woken[k][(h + i) % WOKEN], memory_order_relaxed);
    if (n) gap(21);
    if (!n) k--;
    else if (atomic_compare_exchange_strong(&v->head[k], &h, h + n)) return (int32_t)n;
  }
  return 0;
}
static int32_t woken_here(const sched *s) {
  uint32_t n = 0;
  for (const seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < 2; k++)
      n += atomic_load_explicit(&v->tail[k], memory_order_relaxed) - atomic_load_explicit(&v->head[k], memory_order_relaxed);
  return (int32_t)n;
}
/* So many there are, with those that could still be hired: as many as `nidle` can count. */
static int32_t threads_of(const io_t *io) {
  return atomic_load_explicit(&io->cores, memory_order_relaxed) - 1 + atomic_load_explicit(&io->guests, memory_order_relaxed);
}
static int woken_any(const seat *v) { return atomic_load(&v->tail[0]) != atomic_load(&v->head[0]) || atomic_load(&v->tail[1]) != atomic_load(&v->head[1]); }
/* All that lies in a ring belongs to one guest or another, so a guest takes some only while it is the only one. */
static int takes_woken(const seat *w) { return w->hired || atomic_load(&w->io->guests) == 1; }
/* With the Io's lock: whether something lies in the ring of another seat that `w` may run. */
static int woken_sees(const seat *w) {
  if (!atomic_load(&w->io->laid) || !takes_woken(w)) return 0;
  for (const seat *v = w->io->seats; v; v = v->next)
    if (v != w && woken_any(v)) return 1;
  return 0;
}
/* The one thread of `Auto` with one core has nobody to share with. */
static int is_alone(const sched *s) {
  const io_t *io = s->seats->io;
  return io->strict && !s->seats->beside && atomic_load_explicit(&io->cores, memory_order_relaxed) == 2 && !MOVE_ALL();
}
/* A task of this thread's that can go on, for whoever comes first. What comes back is for `seats_told`. `now`: the running task
 * goes on for long, so the one that looks is not to sleep until its next look (`dozes`). */
static __attribute__((noinline)) io_t *woken_lay(sched *s, fiber *f, int now) {
  seat *v = seat_in(s, f->of->io);
  io_t *io = v->io;
  HANDS(io, 1);
  if (!woken_put(v, f)) fiber_ready(f);
  else if (atomic_load(&io->nidle) && (!atomic_load(&io->watched) || (now && atomic_load(&io->dozes)))) return io;
  HANDS(io, -1);
  return NULL;
}
/* `turns` of a thread took so many ns. It is slow from half of `QUICK_NS` for each, but quick again only below an eighth:
 * where they take just about as long as the limit it would else be the one and the other by turns, and each time it is quick
 * two that had a thread each come together, to part again right after. */
static int are_slow(int were, int64_t turns, int64_t took) { return took >= turns * (were ? QUICK_NS / 8 : QUICK_NS / 2); }
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_slow(int32_t were, int64_t turns, int64_t took); /* `took`: in 1/1000 of `QUICK_NS` for each */
int32_t pion_aio_test_slow(int32_t were, int64_t turns, int64_t took) { return are_slow(were, turns, took * QUICK_NS / 1000 * turns); }
#endif
/* More tasks of this Io have not begun than its threads come to soon. Few go one by one, and wait for nobody who has begun: there is little to gain, and with 24 that
 * stand in line for one lock all wait longer for it. What is sent along to a thread that computes others take from there, so one had 3 of them and another one 9, and
 * the turn at a lock goes round the threads; and where one thread has them all, whoever begins last begins later. */
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_few = SHARE;
AS_WIDE(SHARE, g_few);
void pion_aio_test_few(int32_t n); /* as if so many were few; -1: as it is by itself */
void pion_aio_test_few(int32_t n) { atomic_store(&g_few, n < 0 ? SHARE : n); }
#define FEW atomic_load_explicit(&g_few, memory_order_relaxed)
#else
#define FEW SHARE
#endif
static int are_many(const io_t *io) { return atomic_load_explicit(&io->nfresh, memory_order_relaxed) > FEW; }
/* So many turns are over: what one takes here, for `is_slow`. To read the clock at each would cost more than what this decides
 * about. The time that nobody ran is not counted.
 *
 * One that takes `LONG_TURN` each time somebody wakes it has every other turn for as long as nobody knows that, and a hundred that stand in line wait for 30 to 60 ms (`fewer`). Nobody sees such a turn begin in
 * front, and what `soon_seen` tells comes in the middle of one, or its looks are used up before the next one. But where one of eight turns is like that they took long all together. So then the next ones that go in
 * front are measured, as many as may go there in a row, and whenever that is: in the next 64 turns it may be nobody. And the thread is `slow`, however much `QUICK_NS` is, or the next one would go on out of its hand,
 * where nobody looks. */
static void turns_over(sched *s, int64_t now) {
  int64_t turns = s->switches - s->turns_at, took = s->turns_from ? now - s->turns_from - s->slept : 0;
  if (turns <= 0) return;
  const int long_ones = took >= 8 * LONG_TURN;
  s->slow = s->seats->beside || long_ones || are_slow(s->slow, turns, took);
  if (long_ones) s->doubts = IN_A_ROW;
  row_look(s);
  s->old_first = s->starts || long_ones || took <= 0 || !are_many(s->seats->io) ? 0 : ROUND / 2 * turns / took;
  s->starts = 0;
  SHARE_AT(s, s->switches + (turns < 32 ? 2 * turns : 64)); /* soon, at first */
  s->turns_at = s->switches;
  s->turns_from = now;
  s->slept = 0;
}
/* The running task looked on since then, instead of a stop: that is none of its own time, but a turn is over. */
static void looked_on(int64_t from) {
  sched *s = t_sched;
  if (!s || !s->seats) return;
  int64_t now = turns_now();
  s->slept += now - by_turns(from);
  same_turn(s);
  if (s->switches >= SHARED_AT(s)) turns_over(s, now);
}
/* The running task goes on behind one more call. */
static void pace_on(sched *s) {
  if (s->calls < PACE_CALLS - 1) s->calls++;
  else pace_of(s);
}
/* The running task woke `f` (NULL: a thread), with several cores: see `pace_of`. */
#define WHICH(f) ((uint32_t)((uintptr_t)(f) >> 4)) /* no two of them lie closer to each other than that */
static void pace_from(sched *s, const fiber *f) {
  sched_talks(s);
  if (s->slow) s->woke_last = WHICH(f);
  if (s->cur->due > 0) s->cur->due--;
  else if (!s->since) { s->since = turns_now(); s->calls = 0; }
  else pace_on(s);
}
/* The turn of the running task, by a number that no other one has at any thread. What comes behind a wait without a switch (`same_turn`) is one by itself, and each of the two counts one on. */
static uint64_t this_turn(const sched *s) { return (uint64_t)s->number << 32 | (uint32_t)((uint32_t)s->switches + s->again); }
/* The running task wakes `f`, which waits at another thread: whether it counts that turns take long here. Then `f` had better have a thread for itself, so it is left at its own one, and that one is called for it, which
 * takes a call of the system. Once in a turn is enough for each thread: for all that are woken there behind that the pace of the running task counts alone. Else one that wakes others all the time and never waits had
 * to make such a call for each of them, since what turns take is measured only once some are over (`turns_over`), and it is still in the same one.
 *
 * Whoever was woken here last is left there each time: of two that only talk to each other one wakes the other again in the same turn where the answer is there already, and both would be at one thread then, to part
 * with the next wake. So is everybody with seats in several Ios, since nothing may lie in a hand there (`soon_none`). */
static int is_slow(const sched *s, const fiber *f) {
  if (!s->slow || !f || s->seats->beside) return s->slow;
  const sched *on = atomic_load_explicit(&f->on, memory_order_relaxed);
  return WHICH(f) == s->woke_last || atomic_load_explicit(&on->told_in, memory_order_relaxed) != this_turn(s);
}
/* Whether `f` comes along then, though its own thread may have nothing to do. */
static int comes_along(const sched *s, const fiber *f) { return (s->cur->pace == QUICK_ONE || s->cur->pace == STEADY_ONE) && !is_slow(s, f); }
/* One more thread could be hired, and all that are there have something to do. */
static int all_busy(const io_t *io) {
  int32_t more = atomic_load_explicit(&io->cores, memory_order_relaxed) - 1 - atomic_load_explicit(&io->nhired, memory_order_relaxed);
  return more > 0 && atomic_load_explicit(&io->nidle, memory_order_relaxed) <= more;
}
static io_t *soon_put(sched *s, fiber *f) {
  if (MOVE_ALL()) return woken_lay(s, f, 0);
  fiber *had = soon_take(s);
  atomic_store_explicit(&s->soon, f, memory_order_release);
  return had ? woken_lay(s, had, 0) : NULL;
}
/* The running task, whose pace that is, woke `f`, which had better not wait in the hand. Where somebody looks for such ones, but sleeps until its next look, one that goes on for long calls it each time. A steady one does
 * that once in a turn: that thread comes, takes half of what lies here, and looks on by itself then. Each call takes longer than what such a task does in between. */
static io_t *woken_ring(sched *s, fiber *f, int pace, int calm) {
  const uint32_t turn = (uint32_t)this_turn(s);
  io_t *call = woken_lay(s, f, !calm && (pace != STEADY_ONE || s->called_in != turn));
  if (call && pace == STEADY_ONE) s->called_in = turn;
  return call;
}
/* The running task woke `f`, which is this thread's by now. The same comes back. One that did not show yet how long it goes on
 * counts as quick here: if it is not, whom it woke is taken out of the hand soon enough (`soon_left`). But not while nobody
 * sleeps who could do that and a thread could be hired: that takes until `stall_watch` sees it (`seat_kept`), and the ring hires
 * one at once. In `fiber_fetch` it does not either, since there it would take one along that may have a thread for itself. */
static __attribute__((noinline)) io_t *soon_over(sched *s, fiber *f, int calm) {
  const int pace = s->cur->pace, lay = calm || f->is_long || s->slow || pace > QUICK_ONE || (pace == UNKNOWN && all_busy(f->of->io));
  pace_from(s, f);
  return lay ? woken_ring(s, f, pace, calm) : soon_put(s, f);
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
  if (s->since) pace_on(s);
  fiber *f = soon_take(s);
  if (f) seats_told(woken_lay(s, f, 0));
}
/* This thread is about to have a seat in one more Io. From then on nothing lies in its hand: who looks there for one Io could not
 * tell whose it is (`soon_note`), nor run what is another one's. */
static void soon_none(sched *s, const io_t *io) {
  if (!s->seats || seat_in(s, io)) return;
  s->slow = 1; /* and stays so, see `turns_over` */
  fiber *f = soon_take(s);
  if (f) seats_told(woken_lay(s, f, 0));
}
static inline __attribute__((always_inline)) void went_on(const int tasks) {
  sched *s = MINE(tasks);
  if (s && __builtin_expect(soon_of(s) || s->since, 0)) soon_on(s);
}
/* Of those that lie in a ring here, whoever was laid there first; with `rings` 1 of those that were quick the last time. No `v`: there
 * is none. */
typedef struct { seat *v; int k; uint32_t at; } lies;
#define STOOD(x) (&(x).v->stood[(x).k][(x).at % WOKEN])
static lies woken_first(const sched *s, int rings) {
  lies x = {NULL, 0, 0};
  for (seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < rings; k++) {
      lies y = {v, k, atomic_load_explicit(&v->head[k], memory_order_acquire)};
      if (y.at != atomic_load_explicit(&v->tail[k], memory_order_relaxed) && (!x.v || (int32_t)(STOOD(y)->nth - STOOD(x)->nth) < 0)) x = y;
    }
  return x;
}
#ifdef PION_AIO_TESTING
/* The first one in line goes on. Whatever lies in a ring here has its place behind that one, or would be late from now on. */
static void line_goes(const sched *s) {
  for (const seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < 2; k++) {
      const uint32_t h = atomic_load(&v->head[k]);
      if (h == atomic_load(&v->tail[k]) || (int32_t)(v->stood[k][h % WOKEN].place - s->place) > 0) continue;
      fprintf(stderr, "aio: one that was woken has its place before the one in line that goes on now\n");
      abort();
    }
}
#endif
/* It leaves the ring, unless others took some just now. */
static fiber *woken_out(lies x) {
  fiber *f = atomic_load_explicit(&x.v->woken[x.k][x.at % WOKEN], memory_order_relaxed);
  gap(20);
  return atomic_compare_exchange_strong(&x.v->head[x.k], &x.at, x.at + 1) ? f : NULL;
}
/* It leaves the ring only here, in the very switch that has it go on, or in `line_begins`: until then all others get at it. Whoever was
 * laid there first is next once its place in the line has come. One that was quick the last time may go before that, and is `led`: in
 * `front` of the line, or, if it `may`, of one that took long and whose place has come. */
static fiber *woken_next(sched *s, int front, int may) {
  for (;;) {
    lies first = woken_first(s, 2), quick = first.k ? woken_first(s, 1) : first;
    if (!first.v) return NULL;
    int due = (int32_t)(s->place - STOOD(first)->place) >= 0, goes = quick.v && (front || (due && may));
    if (!due && !goes) return NULL;
    fiber *f = woken_out(goes ? quick : first);
    if (!f) continue;
    f->led = goes && (first.k || !due);
    if (f->is_long) turn_begins(s); /* or it would give way for ever, though it is quick by now */
    else if (f->led && s->doubts) { s->doubts--; turn_doubted(s); } /* or go in front for ever, though it is not */
    return f;
  }
}
/* The running task gives its turn while nobody stands in line. It would have its place behind all that lie in a ring then. But so whoever
 * gave work to many went on only after all of these, and each of them lay in the ring until its very turn: a thread with nothing to do
 * found one there nearly each time that it looked, and took it for the few hundred ns that it had to do (`fan_out` of `bench/zio` took 7
 * to 20 % longer on four cores). So it has its place before all of them, and the first of them stands in line before it. With one out of a
 * ring in front each other time it goes on after three of them at most, and each time the first one had its turn, so none waits for ever.
 *
 * Nobody else gets at that first one for as long as the turn before its own takes. So all this is only while turns are very short: not on
 * a thread that is `slow`, nor where one of the last turns took long, nor for one that did the last time. And while one lies in the hand
 * nobody is taken out, since that one goes on first, and nobody knows for how long: the running task only has its place before the rings. */
static void line_begins(sched *s) {
  if (s->ready || s->slow || ARE_LONG(s) || s->fewer >= IN_A_ROW) return;
  for (lies x; (x = woken_first(s, 2)).v && !x.k;) {
    if (soon_of(s)) { s->place--; return; }
    fiber *f = woken_out(x);
    if (!f) continue;
    fiber_ready(f);
    s->place -= 2; /* of this one, and of the running task */
    s->odd = 1;    /* now it is the next one's turn, and then this one's */
    return;
  }
}
/* Who goes on now, but for one in the hand, see `fiber_next`: that one comes here only when so many went before the others, or while
 * turns take long. What comes back lay in a ring until now and goes on at once; NULL: whoever is `ready` does, if anybody is.
 *
 * Whoever lies in a ring has a place in the line all the same, behind all who stood there then. Some go in front of it, those that
 * were quick the last time. While turns are short that is each other time. While they take long it is as on a thread without `seats`,
 * so many for each turn of the line (`nled`), and nobody while the line has something due (`owes`). In front of one that took long
 * it is so many as well, whatever the turns take: else two that only talk to each other would have one turn for each of its. Where all
 * who can go on would wait too long for that (`fewer`) nobody goes in front, but for one behind each turn of the line that took long
 * (`turn_ends`). Nor does anybody as long as one that did is `ready`. */
static fiber *sched_next(sched *s, const int are_long) {
  fiber *f = soon_take(s);
  if (f) {
    if (can_go(s)) seats_told(woken_lay(s, f, 0));
    else fiber_ready(f);
  }
  fresh_begin(s);
  if (are_long) line_first(s);
  if (s->ready && s->ready->led) return NULL;
  int may = s->nled < IN_A_ROW && !(are_long && s->owes);
  f = woken_next(s, are_long ? may : s->fewer < IN_A_ROW && s->ready && !(s->odd = !s->odd), may);
  if (f) s->nled = f->led ? s->nled + 1 : s->fewer; /* else that was a turn of the line, as in `ready_take` */
#ifdef PION_AIO_TESTING
  if (!f && !s->ready && woken_here(s)) { fprintf(stderr, "aio: one that was woken waits for its place though nobody stands in line\n"); abort(); }
#endif
  return f;
}
/* A task that another thread woke, and that thread here had something to do by then. */
static void posted_lay(sched *s, fiber *f) {
  atomic_store_explicit(&f->loose, 0, memory_order_relaxed);
  f->in_ring = 0;
  seats_told(woken_lay(s, f, 1));
}
/* From here on whoever wakes a task of this thread may leave it here, or no longer: see `fiber_fetch`, which asks for that and
 * leaves it there in one go, with `mu`. */
static void sched_rests(sched *s, int yes) {
  if (yes) { atomic_store_explicit(&s->rests, 1, memory_order_release); return; }
  rest_over(s);
  if (!s->talks) atomic_store(&s->rests, 0);
  else {
    lock_soon(&s->mu);
    atomic_store(&s->rests, 0);
    pthread_mutex_unlock(&s->mu);
    if (atomic_load(&s->posted)) sched_posted(s, NULL); /* what came last */
  }
  watch_anew();
}

/* ---- Where a task begins ---- */
/* With the Io's lock: whether something lies there that `w` may run. At its own seat it may be put by a thread without tasks. */
static int seat_sees(const seat *w) {
  if (woken_sees(w)) return 1;
  if (!w->hired) return atomic_load(&w->away) > 0;
  for (const seat *v = w->io->seats; v; v = v->next)
    if (atomic_load(&v->nfresh)) return 1;
  return 0;
}
/* That one is on a list, so it is there while the caller has the Io's lock, and until it was told (`fiber_told`). To wake a
 * thread takes the system some us, and with the lock held whoever is through with a task meanwhile, and needs it for that, went to
 * sleep and had to be woken as well: longer than many a task takes. So that comes behind the lock. */
static sched *to_tell(seat *v) {
  if (atomic_load(&v->io->nfresh)) atomic_store_explicit(&v->called, 1, memory_order_relaxed); /* and not for one that was woken, see `may_linger` */
  atomic_fetch_add(&v->on->posting, 1);
  return v->on;
}
/* With the Io's lock: whether something that was woken lies there. A thread that is not there yet may run each. */
static int woken_lies(const io_t *io) {
  for (const seat *v = io->seats; v && atomic_load(&io->laid); v = v->next)
    if (woken_any(v)) return 1;
  return 0;
}
/* With the Io's lock: of those that sleep and may run what lies there the one with the least to do, since a task that has not begun
 * is given to that one (`seat_for`, `seat_look`). While the one that was hired last was called whatever it had, it mostly came in vain and
 * the right one had to be woken as well: a server that starts a task for each request, which then waits for 1 ms, took a tenth more
 * processor time. A woken one belongs to whoever comes for it, so there the first one does. */
static seat *seat_asleep(const io_t *io) {
  const int fresh = atomic_load(&io->nfresh) != 0;
  int32_t least = 0;
  seat *best = NULL;
  for (seat *v = io->seats; v; v = v->next) {
    if (atomic_load(&v->idle) != 1) continue;
    int32_t busy = atomic_load_explicit(&v->on->busy, memory_order_relaxed);
    if ((best && busy >= least) || !seat_sees(v)) continue;
    best = v;
    least = busy;
    if (!fresh || busy <= 0) break;
  }
  return best;
}
/* Makes an idle thread that may run what lies there the one that looks, unless there is one, or hires another one, which
 * looks by itself. Only one that was found is said to look: whoever starts a task meanwhile believes it. */
static inline __attribute__((always_inline)) void seat_call_by(io_t *io, const int watch) { /* `watch`: see `seat_hire_by` */
  sched *told = NULL;
  not_inside();
  mu_lock(&io->lock);
  if (atomic_load(&io->watched) && atomic_exchange(&io->dozes, 0))
    for (seat *v = io->seats; v && !told; v = v->next)
      if (atomic_load(&v->idle) == 2) told = to_tell(v);
  for (int again = !told; again && (atomic_load(&io->nfresh) || atomic_load(&io->laid)) && !atomic_load(&io->watched);) {
    int32_t sleeps = 1;
    /* First of all the one where a thread without tasks puts what it starts: that one goes on with all of it, any other takes a single one. */
    seat *v = atomic_load(&io->nfresh) ? atomic_load(&io->hired[0]) : NULL;
    if (!v || !atomic_load(&v->nfresh) || atomic_load(&v->idle) != 1) v = seat_asleep(io);
    again = 0;
    if (!v) {
      if (atomic_load(&io->nfresh) || woken_lies(io)) seat_hire_by(io, &again, watch);
      continue;
    }
    atomic_store(&io->watched, 1); /* first: it may stop at once */
    if (atomic_compare_exchange_strong(&v->idle, &sleeps, 2)) told = to_tell(v);
    else {
      atomic_store(&io->watched, 0);
      again = 1; /* it has something to do again: whoever started or woke a task meanwhile left it to that one */
    }
  }
  mu_unlock(&io->lock);
  if (told) fiber_told(told);
}
static void seat_call(io_t *io) { seat_call_by(io, 0); }
/* By `stall_watch`, without its lock: a thread of that Io keeps in its hand what another one could do. Whoever sleeps was told to
 * look there. If none of them may take it one more is hired: the others may all have been busy since it was put there, or one
 * that slept then came to something else. */
static void seat_kept(int64_t of) {
  slot *s = pin(of, K_IO);
  if (!s) return; /* it is over */
  io_t *io = s->p;
  int again = 0;
  HANDS(io, 1);
  mu_lock(&io->lock);
  const seat *v = io->seats;
  while (v && !(atomic_load(&v->idle) && takes_woken(v))) v = v->next;
  if (!v) seat_hire_by(io, &again, 1);
  mu_unlock(&io->lock);
#ifdef _WIN32
  if (again) seat_call_by(io, 1); /* it waits for that one as well */
#else
  if (again) seat_call(io); /* it hires none that could be the first one */
#endif
  HANDS(io, -1);
  unpin(s);
}
/* Where a thread that has no part in the tasks of this Io starts them: at the first one that it hired. That one is hired here if
 * there is none yet: 0, or why there is none. */
static int32_t group_home(group *g) {
  io_t *io = g->io;
  int32_t e = 0;
  int again = 0;
  HANDS(io, 1);
  mu_lock(&io->lock);
  while (!e && !atomic_load(&io->nhired)) {
    if (atomic_load(&io->closing)) e = CLOSED;
    else if (io->hiring) cv_wait(&io->cond, &io->lock);
    else if (!seat_hire(io, &again)) e = -EAGAIN;
  }
  if (!e) {
    g->at = g->root = atomic_load(&io->hired[0]);
    g->apart = 1;
  }
  mu_unlock(&io->lock);
  if (again) seat_call(io); /* who was refused meanwhile relies on this thread, which may be refused its own task */
  HANDS(io, -1);
  return e;
}
/* A call of the system to tell another thread of something: that is no part of what the running task does by itself. */
static void told_since(int64_t from) {
  sched *s = t_sched;
  int64_t took = turns_now() - by_turns(from);
  s->slept += took;
  if (s->since) s->since += took;
}
static void seats_told(io_t *io) {
  if (!io) return;
  int64_t from = now_ns();
  seat_call(io);
  told_since(from);
  HANDS(io, -1); /* `woken_lay` */
}
/* The same, but later (`seats_due`): whoever has the lock of a `Channel` calls nobody of an Io. */
static void seat_due(sched *s, const io_t *io) {
  seat *v = seat_in(s, io);
  if (v->due) HANDS(v->io, -1); /* once is enough */
  v->due = 1;
}
static void seats_due(sched *s) {
  for (seat *v = s->seats; v; v = v->beside) {
    if (!v->due) continue;
    v->due = 0;
    seats_told(v->io);
  }
}
/* How many lie there now. `waits`: this thread does nothing before it waits for `f`, so it is there for it sooner than one
 * that is woken. */
static int32_t fresh_add(seat *v, fiber *f, int waits) {
  io_t *io = v->io;
  int own = v->on == t_sched; /* else the thread of that seat may have to be told, too, and does not get on by this */
  f->next = NULL;
#ifdef PION_AIO_TESTING
  f->lone = waits; /* it is this thread that sees to it, when it takes it */
#endif
  HANDS(io, 1);
  lock_soon(&v->mu);
  if (v->fresh) v->fresh_last->next = f;
  else v->fresh = f;
  v->fresh_last = f;
  if (f->of->in->root != v) atomic_fetch_add(&f->of->in->root->away, 1);
  int32_t n = atomic_fetch_add(&v->nfresh, 1) + 1;
  if (own) {
    atomic_fetch_add_explicit(&v->moves, 1, memory_order_relaxed);
    v->on->starts++;
  }
  atomic_fetch_add(&io->nfresh, 1); /* then look who sleeps; they do it the other way round */
  pthread_mutex_unlock(&v->mu);
  if (waits) return 0;
  if (!atomic_load(&io->watched) && atomic_load(&io->nidle)) {
#ifdef PION_AIO_TESTING
    atomic_fetch_add(&g_called, 1);
#endif
    seat_call(io);
  }
  HANDS(io, -1);
  return n;
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_get_on; /* as if each thread got on with its own. 1: nobody takes a task that has not begun, or is given one; 2: only by `seat_look`'s rule for that */
void pion_aio_test_get_on(int32_t yes);
void pion_aio_test_get_on(int32_t yes) { atomic_store(&g_get_on, yes); }
#endif
/* The one with the least to do, where that makes a difference: not for the only one here beside whoever started it, who may
 * well wait for it. Of those that have as little it is the one that was called for it, since that one comes in any case. */
static seat *seat_for(seat *v, const fiber *f) {
  if (f->sent) return v; /* or it might never begin */
#ifdef PION_AIO_TESTING
  if (atomic_load(&g_get_on) == 1) return v;
#endif
  io_t *io = v->io;
  int32_t least = atomic_load_explicit(&v->on->busy, memory_order_relaxed);
  if (least < 2 || atomic_load_explicit(&io->brief, memory_order_relaxed)) return v;
  int32_t n = atomic_load(&io->nhired);
  seat *best = v;
  for (int32_t i = -1; i < n; i++) {
    seat *x = i < 0 ? f->of->in->root : atomic_load(&io->hired[i]);
    int32_t busy = x == v ? least : atomic_load_explicit(&x->on->busy, memory_order_relaxed);
    if (busy < least || (busy == least && best != v && atomic_load_explicit(&x->idle, memory_order_relaxed) == 2)) { least = busy; best = x; }
  }
  if (least > 0 && n < atomic_load(&io->cores) - 1) {
    HANDS(io, 1); /* who was refused meanwhile relies on this thread */
    mu_lock(&io->lock);
    int again;
    seat *x = seat_hire(io, &again);
    mu_unlock(&io->lock);
    if (again) seat_call(io);
    HANDS(io, -1);
    if (x) best = x;
  }
  return best;
}
/* Of the threads of this Io another one is at something, and comes for more when it is through. One that sleeps, or was called
 * and is on its way, may well take longer than all that lies here. */
static int others_up(const seat *v) {
  const io_t *io = v->io;
  return atomic_load_explicit(&io->nidle, memory_order_relaxed) < threads_of(io) - 1;
}
/* No count for the whole Io beside it: each task that checks once and then waits would write that twice, and with several cores all of them the same
 * place: two tasks that send each other a number and check once for each took a third longer. */
static void seat_checks(seat *v, int32_t n) {
  atomic_store_explicit(&v->checking, atomic_load_explicit(&v->checking, memory_order_relaxed) + n, memory_order_relaxed);
}
static void fiber_uncheck(sched *s, fiber *me) {
  /* v != NULL: CHECKED is set only with seat_in != NULL, cleared before park/over/held, CHECK_TURN stays local (roams==0). */
  seat *v = seat_in(s, me->of->io);
  me->checked &= (uint8_t)~(CHECKED | CHECK_TURN);
  if (v) seat_checks(v, -1);
}
/* One that is `checked` stops, or its task is over; `s` is NULL if it goes on without the others of its thread. It comes back, so that no caller has to keep it. */
static AWAY sched *checked_off(sched *s, fiber *me) {
  if (me->checked & CHECKED) fiber_uncheck(s, me);
#ifdef HELD
  if (me->checked & (TIMED | LASTED)) turn_judged(me);
#endif
  return s;
}
/* `to` is about to get one of those that lie here, and to tell it takes some us. Where thousands lay at one seat its thread did
 * nothing but that, for one after the other, and whoever it had told was through before its turn came again. So as many more go
 * along as are the part of one thread. It has the least to do, and from here on they count as what it has to do (`busy`), or it
 * would be given the next ones as well. They lie at its seat until their turn comes there, and whoever has nothing to do still gets
 * at them. Not to a guest: it may not run each of them. */
static void fresh_share(seat *v, seat *to) {
  if (!to->hired || !are_many(v->io)) return;
  int32_t n = atomic_load_explicit(&v->nfresh, memory_order_relaxed) / threads_of(v->io), k = 0, away = 0;
  if (n > SHARE) n = SHARE;
  if (!n) return;
  lock_soon(&v->mu);
  fiber *first = v->fresh, *last = NULL;
  for (fiber *f = first; f && k < n && !f->sent; f = f->next, k++) {
    seat *root = f->of->in->root;
    if (root == v) away++;
    else if (root == to) atomic_fetch_sub(&to->away, 1);
    f->sent = 1;
    atomic_store(&f->on, to->on); /* not only when it begins there: a cancel from this thread would take it for one of its own, see `fiber_tell` */
    last = f;
  }
  if (k) {
    v->fresh = last->next;
    last->next = NULL;
    if (away) atomic_fetch_add(&v->away, away);
  }
  pthread_mutex_unlock(&v->mu);
  if (!k) return;
  atomic_fetch_add_explicit(&to->on->busy, k, memory_order_relaxed);
  lock_soon(&to->mu);
  if (to->fresh) to->fresh_last->next = first;
  else to->fresh = first;
  to->fresh_last = last;
  atomic_fetch_add(&to->nfresh, k);
  pthread_mutex_unlock(&to->mu);
  atomic_fetch_sub(&v->nfresh, k); /* only now: whoever looks for one finds them at one of the two seats */
  atomic_fetch_add_explicit(&v->moves, k, memory_order_relaxed);
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_given, k);
  for (int32_t most = atomic_load(&g_share); k > most && !atomic_compare_exchange_weak(&g_share, &most, k);) {}
#endif
}
/* Of the tasks that lie here, the next one: 1, it can go on; 0, there is none for this thread. One that has hardly anything else to
 * do, as where `io.all` waits for its tasks, leaves the next ones to whoever comes for them. With more to do than that it takes
 * them along, one with each switch: what it left there would lie for long, and each that another thread takes costs a wake.
 *
 * But like that whoever can go on again stands behind hundreds of new ones, and each of these needs a stack of its own for as
 * long as it waits. So where tasks wait at most a third of those that can go on here are new ones, and one that waits for a stack
 * counts as such a one. A half would be no bound: as many begin then as are over. It goes by one with each switch all the same
 *
 * - where few have not begun in the whole Io (`are_many`), or turns take long (`long_ones`): the last one of 100 that compute for 0.1 ms with a lock had that after
 *   0.28 s and not 0.21, to save a few stacks;
 * - where all that lie here would not have begun after half a `ROUND`;
 * - while tasks that run here start others: these would start ever more than begin, and now each new one makes their own turns
 *   fewer;
 * - where tasks are over without waiting (`brief`): these have the same stack, one after the other, and each one that was left
 *   there cost a wake, so a server got 4% fewer answers. */
static int fresh_begin(sched *s) {
  for (seat *v = s->seats; v; v = v->beside)
    for (int64_t lie; (lie = atomic_load_explicit(&v->nfresh, memory_order_relaxed));) {
      if (s->nnew && s->nready <= 2 && LASTS(v->io) >= BRIEF && others_up(v)) break;
      if (3 * s->nnew > can_go(s) && 3 * lie <= s->old_first && !atomic_load_explicit(&v->io->brief, memory_order_relaxed)) break;
      fiber *f = fresh_take(v, v);
      if (!f) break;
      if (f->sent && v->took_at) v->took_at = -1;
      seat *to = seat_for(v, f);
      if (to != v) fresh_share(v, to);
      seat_give(to, f);
      if (to == v) {
        f->brought = 1;
        s->nnew++;
        return 1;
      }
#ifdef PION_AIO_TESTING
      atomic_fetch_add(&g_given, 1);
      atomic_fetch_add(&g_gives, 1);
#endif
    }
  return 0;
}
static int fresh_here(const sched *s) {
  for (const seat *v = s->seats; v; v = v->beside)
    if (atomic_load_explicit(&v->nfresh, memory_order_relaxed)) return 1;
  return 0;
}
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_got_on[2]; /* so many times somebody looked and left a thread that gets on what lies there: a single one, or several */
int64_t pion_aio_test_got_on(int32_t several);
int64_t pion_aio_test_got_on(int32_t several) { return atomic_load(&g_got_on[several]); }
static _Atomic int32_t g_looks_in_time;
void pion_aio_test_looks_in_time(int32_t yes); /* as if the machine never kept a thread that looks from its turn: its last look was `LOOK` ago at most */
void pion_aio_test_looks_in_time(int32_t yes) { atomic_store(&g_looks_in_time, yes); }
static _Atomic int64_t g_seat_looks; /* so many times somebody looked at all */
int64_t pion_aio_test_seat_looks(void);
int64_t pion_aio_test_seat_looks(void) { return atomic_load(&g_seat_looks); }
#endif
/* What this thread took from another one is over, or waits. A quarter of the mean is what this one took: so it tells soon when
 * others are started than before, but one that is over at once among long ones changes little. The first of each thread would:
 * with an empty task it takes 20 us, where the third takes 1. And one that lasted for long, or lost its processor, would hide
 * the next thirty small ones: beyond `LASTS_MOST` it makes no difference by how much. Whoever was sent more meanwhile is through
 * with all of these only now, which tells nothing about one: ten that are over at once would pass for one that lasts. */
static void took_over(seat *w) {
  int64_t from = w->took_at, took = now_ns() - from, lasts = atomic_load_explicit(&w->io->lasts, memory_order_relaxed);
  w->took_at = 0;
  if (from < 0) return;
  if (took > 2 * LASTS_MOST) took = 2 * LASTS_MOST;
  if (w->ntook < COLD) w->ntook++;
  else atomic_store_explicit(&w->io->lasts, lasts ? lasts + (took - lasts) / 4 : took, memory_order_relaxed);
}
/* Takes one from whoever does not get on, for the idle thread with the least to do. 1: that is this one. A thread that starts
 * many gets on with that, whatever is to become of them. So where those that were taken last had each more to do than it costs
 * to take one, more are taken all the same, but not a single one: that thread comes to it before another one would be through
 * with it, and has to be woken then. Those that are over sooner are left to it: with each taken the moment it lies there, that
 * thread would never come to do any itself, and all of it took up to three times as long.
 * But one that sleeps gets on with nothing, however quick it was until just now. A thread without tasks puts what it starts at the
 * seat of such a one (`group_home`), and calls nobody while somebody looks. So that one may be given what lies at its own seat, too:
 * else it slept on, with the least to do, and whoever had more to do took one each `STUCK_FOR`. */
static int seat_look(seat *w, int single) {
  io_t *io = w->io;
  fiber *f = NULL;
  seat *to = NULL;
  mu_lock(&io->lock);
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_seat_looks, 1);
  if (atomic_load(&g_get_on) == 1) { w->lay = atomic_load(&io->nfresh); mu_unlock(&io->lock); return 0; }
#endif
  int32_t lay = 0; /* what it saw, not what lies there at the end: whatever came meanwhile is still to be looked at */
  int64_t now = now_ns();
  for (seat *v = io->seats; v && !f; v = v->next) {
    int32_t lie = atomic_load(&v->nfresh);
    lay += lie;
    if (v == w || !lie) continue;
    int64_t since = now - v->seen_at;
#ifdef PION_AIO_TESTING
    if (atomic_load(&g_looks_in_time) && since > LOOK) since = LOOK;
#endif
    uint32_t moves = atomic_load_explicit(&v->moves, memory_order_relaxed);
    if (since >= LOOK) {
      v->slow = (int64_t)(moves - v->seen) <= since / BRIEF;
      if (moves != v->seen) v->moved_at = now;
      v->seen = moves;
      v->seen_at = now;
    }
#ifdef PION_AIO_TESTING
    if (atomic_load(&g_get_on)) v->slow = 0;
#endif
    if (!v->slow && !atomic_load(&v->idle) && !atomic_load_explicit(&v->checking, memory_order_relaxed) && (lie < 2 - single || LASTS(io) < BRIEF)) {
#ifdef PION_AIO_TESTING
      atomic_fetch_add(&g_got_on[lie > 1], 1);
#endif
      continue;
    }
    int32_t least = 0;
    to = NULL;
    for (seat *x = io->seats; x; x = x->next) {
      if (!atomic_load(&x->idle) || !lies_for(v, x)) continue;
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
  if (f) atomic_store(&f->on, to->on); /* with the lock, as whoever cancels it has that (`fiber_tell`); the rest behind it, see `to_tell` */
  w->lay = f ? 0 : lay;
  mu_unlock(&io->lock);
  if (!f) return 0;
  seat_give(to, f);
  if (to != w) return 0;
  w->took_at = now;
  return 1;
}
/* `f` lay in the hand of that thread just now. 1: it is the caller's, who has the Io's lock, so that thread is there. */
static int soon_rob(sched *from, fiber *f) {
  if (!HALTS) return atomic_compare_exchange_strong(&from->soon, &(fiber *){f}, NULL);
  lock_soon(&from->mu);
  int mine = 0;
  if (!atomic_load(&from->robbed)) { /* else that thread did not see yet that somebody has it, from another Io of its */
    atomic_store(&from->robbed, f);
    mine = all_halt() && atomic_load(&from->soon) == f;
    if (!mine) atomic_store(&from->robbed, NULL);
  }
  pthread_mutex_unlock(&from->mu);
  return mine;
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_hand(int32_t taken) {
  static sched *there;
  static fiber f;
  if (taken) {
    int sees = atomic_load(&there->robbed) == &f;
    atomic_store(&there->soon, NULL);
    return sees;
  }
  if (!(there = calloc(1, sizeof *there))) return -1;
  pthread_mutex_init(&there->mu, NULL);
  atomic_store(&there->soon, &f);
  int got = soon_rob(there, &f);
  got += 2 * (atomic_load(&there->robbed) != NULL);
  pthread_mutex_destroy(&there->mu);
  free(there);
  return got;
}
#endif
/* What a thread has in its hand lies there for too long once the task that woke it goes on for longer than a quick one does.
 * Two that only talk to each other stop long before that. So whoever looks writes down what the others have there, and
 * `QUICK_NS` later it takes one that is still there. Both with the Io's lock, but not in between. */
static int soon_note(const seat *w) { /* 0: nobody has anything */
  int any = 0;
  for (seat *v = w->io->seats; v; v = v->next) {
    const sched *s = v->on;
    v->kept_beat = SWITCHES(s);
    v->kept = v == w || atomic_load(&s->robbed) ? NULL : atomic_load(&s->soon);
    any |= v->kept != NULL;
  }
  return any;
}
static fiber *soon_left(const seat *w) {
  for (const seat *v = w->io->seats; v; v = v->next) {
    sched *s = v->on;
    fiber *f = v->kept;
    if (f && v != w && soon_of(s) == f && (ROB() || SWITCHES(s) == v->kept_beat) && soon_rob(s, f)) return f;
  }
  return NULL;
}
/* With the Io's lock: half of what lies in the ring of one of the others. Only who looks (`watched`) and may take it puts
 * `laid` down: it sees to all that is left when it stops. */
static int32_t rings_half(const seat *w, fiber **got) {
  io_t *io = w->io;
  int32_t n = 0;
  if (!atomic_load(&io->laid) || !takes_woken(w)) return 0;
  atomic_store(&io->laid, 0); /* first: whoever puts one in looks at it afterwards */
  for (seat *v = io->seats; v && !n; v = v->next)
    if (v != w) n = woken_half(v, got);
  for (const seat *v = io->seats; v; v = v->next)
    if (woken_any(v)) { atomic_store(&io->laid, 1); break; }
  return n;
}
/* Takes what was woken at one of the others. 1: something can go on here now. */
static int woken_look(seat *w) {
  io_t *io = w->io;
  sched *me = w->on;
  fiber *got[WOKEN / 2];
  if (!takes_woken(w)) return 0;
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_woken_looks, 1);
#endif
  mu_lock(&io->lock);
  int32_t n = rings_half(w, got);
  if (!n && soon_note(w)) {
    int over = 0;
    mu_unlock(&io->lock);
    for (int64_t end = now_ns() + (ROB() ? 0 : QUICK_NS); !(over = now_ns() >= end) && !atomic_load(&io->laid) && !atomic_load(&me->posted);) relax();
    mu_lock(&io->lock);
    n = rings_half(w, got);
    if (!n && over && takes_woken(w) && (got[0] = soon_left(w))) {
      n = 1;
#ifdef PION_AIO_TESTING
      atomic_fetch_add(&g_unstuck, 1);
#endif
    }
  }
  if (n) {
    sched *from = atomic_load(&got[0]->on);
    POST_GAP();
    lock_soon(&from->mu);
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
 * looks from here on, for both, whether anything is known to lie there or not: only who may take it sees what lies in a hand.
 * That one is to be told, or NULL. */
static sched *watch_pass(seat *v) {
  for (seat *x = v->io->seats; x; x = x->next) {
    int32_t sleeps = 1;
    if (!x->hired || !atomic_compare_exchange_strong(&x->idle, &sleeps, 2)) continue;
    atomic_store(&v->idle, 1);
    return to_tell(x);
  }
  return NULL;
}
static int stays_on(const seat *v) { /* while somebody runs, or there is nobody who could have something */
  const io_t *io = v->io;
  return takes_woken(v) && (atomic_load_explicit(&v->vain, memory_order_relaxed) < STAYS_FOR || ROB()) && atomic_load(&io->nidle) < threads_of(io);
}
static int looks_for_woken(const seat *v) { return stays_on(v) || (atomic_load(&v->io->laid) && takes_woken(v)); }
static int side_by_side(void);
#ifdef PION_AIO_TESTING
static _Atomic int64_t g_lingered, g_bets; /* so many times one that stayed awake took the next one, and so many times nothing lay there */
int64_t pion_aio_test_lingered(void), pion_aio_test_bets(void);
int64_t pion_aio_test_lingered(void) { return atomic_load(&g_lingered); }
int64_t pion_aio_test_bets(void) { return atomic_load(&g_bets); }
#endif
/* Who took a task that did not last long, or was called for one and came too late, stays awake for as long as it takes to be put to
 * sleep and called again. Either something lies there still (1), which its thread is likely to come to. Or that is a bet that the next
 * ones are started soon (2), as they are by one that does nothing else: lost, it lets pass twice as many times before the next.
 *
 * Who is called for a task that others woke makes no such bet. How long new ones last may be from long ago then, and where tasks only
 * send each other something none are started any more. But such a bet is hardly ever lost, since soon the next one is woken, which that
 * thread took from the one where it would have gone on: with one sender and 1000 receivers all took 15% longer, for good, in each
 * fourth run, whenever their first turns had taken 5 to 20 us. */
static int bets(seat *v) {
  if (v->pass) { v->pass--; return 0; }
#ifdef PION_AIO_TESTING
  atomic_fetch_add(&g_bets, 1);
#endif
  return 1;
}
static int may_linger(seat *v) {
  int64_t lasts = LASTS(v->io);
  if (!AWAKE() || lasts < BRIEF || lasts > LASTS_MOST || !takes_woken(v) || !side_by_side()) return 0;
  return atomic_load(&v->io->nfresh) ? 1 : 2 * bets(v);
}
static int lingers(sched *s, seat *v, int bet) { /* 1: it has one */
  io_t *io = v->io;
  int64_t now = now_ns(), since = now, end = now + AWAKE();
  int32_t n = 0;
  do {
    for (int i = 0; i < 32 && (n = atomic_load_explicit(&io->nfresh, memory_order_relaxed)) <= v->lay; i++) {
      if (n < v->lay) { v->lay = n; since = now; }
      relax();
    }
    now = now_ns();
    if (!n && !bet) {
      if (!bets(v)) return 0;
      bet = 1;
      end = now + AWAKE();
    }
    int more = n > v->lay; /* what it left there once is its thread's, unless that has something else to do for so long */
    if (more || (n && now - since > LIES())) {
      since = now; /* the next look comes only after as long again, since each takes the Io's lock */
      if (seat_look(v, !more)) {
#ifdef PION_AIO_TESTING
        atomic_fetch_add(&g_lingered, 1);
#endif
        if (bet) v->idled = 0;
        return 1;
      }
    }
    if (atomic_load(&s->posted) || atomic_load(&s->told) || atomic_load(&io->laid)) return 0;
  } while (now < end || (n && since < end && now - since <= LIES())); /* not for what came later: where there is always something it would never end */
  if (bet) v->pass = v->idled = v->idled ? v->idled < 1024 ? v->idled * 2 : v->idled : 1;
  return 0;
}
/* Nothing can go on: once, until something came or it is time to look again. A thread may have seats of several Ios, and be
 * the one that looks in each: none of them may wait for another. Who took something that was woken stays at it for a while,
 * since more of it is likely to come, and whoever puts it there then need not call anybody. */
static void sched_idle(sched *s) {
  int64_t wait = FOREVER;
  s->turn_at = 0; /* what passes from here on is no part of the next turn */
  if (atomic_load(&s->find) && atomic_exchange(&s->find, 0))
    for (seat *v = s->seats; v; v = v->beside) atomic_store_explicit(&v->vain, 0, memory_order_relaxed);
  for (seat *v = s->seats; v; v = v->beside) {
    int32_t was = 0, none = 0;
    io_t *io = v->io;
    int took = v->took_at != 0, stays = took;
    if (took) took_over(v);
    if (atomic_load_explicit(&v->called, memory_order_relaxed)) {
      atomic_store_explicit(&v->called, 0, memory_order_relaxed);
      stays = 1;
    }
    if (stays) stays = may_linger(v);
    if (atomic_compare_exchange_strong(&v->idle, &was, 1)) atomic_fetch_add(&io->nidle, 1);
    if (was != 2) {
      if (!stays && !looks_for_woken(v) && !atomic_load(&io->nfresh)) continue;
      mu_lock(&io->lock);
#ifdef PION_AIO_TESTING
      if (was && !atomic_load(&io->watched) && seat_sees(v) && !atomic_load(&io->hands)) atomic_fetch_add(&g_missed, 1);
#endif
      int mine = (stays || looks_for_woken(v) || seat_sees(v)) && atomic_compare_exchange_strong(&io->watched, &none, 1);
      if (mine) atomic_store(&v->idle, 2);
      mu_unlock(&io->lock);
      if (!mine) { /* the one that looks may still be on its way, and this one is here, and came to help */
        if (took && LASTS(io) >= BRIEF && atomic_load(&io->nfresh) && seat_look(v, 0)) return;
        continue;
      }
    }
    POST_GAP(); /* it looks late */
    if (woken_look(v)) { atomic_store_explicit(&v->vain, 0, memory_order_relaxed); return; }
    if (seat_look(v, 0)) return;
    if (stays && lingers(s, v, stays == 2)) return;
    POST_GAP(); /* and is late to say that it stops */
    mu_lock(&io->lock);
    int more = seat_sees(v);
    sched *passed = (more || atomic_load(&io->laid)) && !takes_woken(v) ? watch_pass(v) : NULL;
#ifdef PION_AIO_TESTING
    if (more && !passed && !takes_woken(v)) atomic_fetch_add(&g_guest_looks, 1);
#endif
    if (passed) more = 0;
    else if (more) {
      int again; /* who is refused one meanwhile sees that somebody looks */
      if (!takes_woken(v) && woken_lies(io)) seat_hire(io, &again); /* which gets the watch with the next look */
    } else if (stays_on(v)) {
      more = 1;
      atomic_store_explicit(&v->vain, atomic_load_explicit(&v->vain, memory_order_relaxed) + 1, memory_order_relaxed);
    }
    HANDS(io, 1);
    if (!more && !passed) {
      atomic_store(&v->idle, 1);
      atomic_store(&io->watched, 0);
    }
    mu_unlock(&io->lock);
    if (passed) fiber_told(passed);
    if (more) wait = LOOK;
    else if (!passed && (atomic_load(&io->nfresh) || atomic_load(&io->laid))) seat_call(io); /* who added that may have seen that somebody looks */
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
  if (fresh_here(s)) wait = 0; /* put there by a thread without tasks since this one looked */
  sched_ask(s, !looks || !wait ? wait : ROB() ? 0 : DOZE());
  for (seat *v = s->seats; v && looks; v = v->beside)
    if (atomic_load(&v->idle) == 2) atomic_store(&v->io->dozes, 0);
}
/* It has something to do again. */
static void sched_busy(sched *s) {
  for (seat *v = s->seats; v; v = v->beside) {
    int32_t was = atomic_exchange(&v->idle, 0);
    if (was) atomic_fetch_sub(&v->io->nidle, 1);
    if (was != 2) continue;
    atomic_store_explicit(&v->called, 0, memory_order_relaxed); /* and came in time */
    HANDS(v->io, 1);
    atomic_store(&v->io->watched, 0);
    if (atomic_load(&v->io->nfresh) || atomic_load(&v->io->laid)) seat_call(v->io); /* somebody else goes on with that */
    HANDS(v->io, -1);
    if (v->took_at) v->took_at = now_ns(); /* only now it begins with it */
  }
}
#ifdef PION_AIO_TESTING
/* Of the Io in which this thread took its last seat (`what` + 16: of the one before): how many threads have nothing to do,
 * whether one looks, whether that one sleeps until its next look, (8) how many looked in vain so often that they do not any
 * more, (12) how many of those with nothing to do sleep by now, and (10) how many tasks lie there that have not begun; and of
 * this thread: what lies in the hand and in the ring, what is known of the running task's pace, whether turns take long here,
 * whether its tasks talk to each other, (9) whether one that would begin here lacks a stack, and (11) how many tasks of its own
 * others took and still have. (13) How long tasks of that Io last, as measured, in ns. (14) How many it had hired before this one.
 * (15) How much of its time (of 1024) this one used when it told that last (`lap`), or -1. */
int32_t pion_aio_test_here(int32_t what);
int32_t pion_aio_test_checking(void); /* tasks of this Io that called pion_aio_check and have not waited since */
int32_t pion_aio_test_checking(void) {
  CALL(WAITS);
  const sched *s = t_sched;
  if (!s || !s->seats) return -1;
  io_t *io = s->seats->io;
  int32_t sum = 0;
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next) sum += atomic_load(&v->checking);
  mu_unlock(&io->lock);
  return sum;
}
int32_t pion_aio_test_here(int32_t what) {
  CALL(WAITS);
  const sched *s = t_sched;
  io_t *io = (what < 16 ? s->seats : s->seats->beside)->io;
  int32_t n = 0;
  switch (what & 15) {
  case 0: return atomic_load(&io->nidle) - (atomic_load(&io->cores) - 1 - atomic_load(&io->nhired));
  case 1: return atomic_load(&io->watched);
  case 2: return atomic_load(&io->dozes);
  case 3: return soon_of(s) != NULL;
  case 4: return woken_here(s);
  case 5: return s->cur->pace;
  case 6: return s->slow;
  case 7: return s->talks;
  case 9: return s->starved != NULL;
  case 10: return atomic_load(&io->nfresh);
  case 11: return atomic_load(&s->seats->taken);
  case 13: return (int32_t)atomic_load(&io->lasts);
  case 14: while (atomic_load(&io->hired[n]) != (what < 16 ? s->seats : s->seats->beside)) n++; return n;
  case 15: return atomic_load(&s->lap.told) ? atomic_load(&s->lap.used) : -1;
  default:
    mu_lock(&io->lock);
    for (const seat *v = io->seats; v; v = v->next)
      n += atomic_load(&v->idle) && ((what & 15) == 12 ? atomic_load_explicit(&v->on->asleep, memory_order_relaxed) : atomic_load_explicit(&v->vain, memory_order_relaxed) >= STAYS_FOR);
    mu_unlock(&io->lock);
    return n;
  }
}
/* What is still counted for the tasks of this Io: at the threads it hired, as tasks they have, and for those that wait for some elsewhere. With no task left, 0. */
int32_t pion_aio_test_still_counted(void);
int32_t pion_aio_test_still_counted(void) {
  CALL(WAITS);
  io_t *io = t_sched->seats->io;
  int32_t n = 0;
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next) n += (v->hired ? abs(atomic_load(&v->on->busy)) : 0) + abs(atomic_load(&v->away)) + abs(atomic_load(&v->nfresh));
  mu_unlock(&io->lock);
  return n;
}
/* How often this thread got on with what lies at its seat: for each that it started, began or gave to another one. */
int32_t pion_aio_test_moves(void);
int32_t pion_aio_test_moves(void) {
  CALL(NO_WAIT);
  return (int32_t)atomic_load(&t_sched->seats->moves);
}
/* So many lie at this thread's seat and have not begun. */
int32_t pion_aio_test_lie(void);
int32_t pion_aio_test_lie(void) {
  CALL(NO_WAIT);
  return atomic_load(&t_sched->seats->nfresh);
}
/* Whether it was `stall_watch` that hired this thread. */
int32_t pion_aio_test_by_watch(void);
int32_t pion_aio_test_by_watch(void) {
  CALL(NO_WAIT);
  return t_sched->seats->by_watch;
}
/* For who has no tasks: whether all that run some of this Io sleep by now, and nobody looks. */
int32_t pion_aio_test_all_asleep(int64_t h);
int32_t pion_aio_test_all_asleep(int64_t h) {
  io_t *io = slot_at(h)->p;
  int32_t yes = 1;
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next) yes &= atomic_load(&v->idle) == 1 && atomic_load_explicit(&v->on->asleep, memory_order_relaxed);
  mu_unlock(&io->lock);
  return yes;
}
/* Turns are short here from now on (2: they take long), and the running task showed by now that it is quick, or (0) that it goes on for long, or (3) that it is steady; below 0
 * that stays as it is. On a machine where all takes long it might never come to that by itself. */
void pion_aio_test_quick(int32_t yes);
void pion_aio_test_quick(int32_t yes) {
  CALL(WAITS);
  sched *s = t_sched;
  s->slow = yes == 2;
  if (yes < 0) return;
  s->since = 0;
  s->cur->pace = yes == 3 ? STEADY_ONE : yes ? QUICK_ONE : LONG_ONE;
  s->cur->due = s->cur->step = yes ? PACE_MOST : 0;
}
/* It was just measured that turns are short here: so the thread does not look again before 64 more are over, see `turns_over`. */
void pion_aio_test_measured(void);
void pion_aio_test_measured(void) {
  CALL(WAITS);
  sched *s = t_sched;
  s->slow = 0;
  s->slept = 0;
  s->turns_at = s->switches;
  s->turns_from = turns_now();
  SHARE_AT(s, s->switches + 64);
}
/* A task wakes somebody, goes on behind `calls` more calls with `each` between one and the next, and then for `last` until it stops, in 1/1000 of `QUICK_NS`. 1: that is
 * quick, 2: steady, 3: it goes on for long. The clock goes on besides, so it may seem to take longer than that, but never shorter. */
int32_t pion_aio_test_pace(int32_t calls, int64_t each, int64_t last);
int32_t pion_aio_test_pace(int32_t calls, int64_t each, int64_t last) {
  model m = model_new(1);
  io_t io = {0};
  static seat at;
  memset(&at, 0, sizeof at);
  at.io = &io;
  at.on = m.s;
  m.s->seats = &at;
  pace_from(m.s, m.f);
  for (int32_t i = 0; i < calls && m.s->since; i++) {
    m.s->since -= each * QUICK_NS / 1000;
    if (i % 2) pace_from(m.s, m.f); /* it wakes one more */
    else soon_on(m.s);
  }
  if (m.s->since) {
    m.s->since -= last * QUICK_NS / 1000;
    pace_of(m.s);
  }
  const int32_t pace = m.s->cur->pace;
  model_over(m);
  return pace;
}
/* One task in line and two pairs that wake each other, one pair at each seat. In how many turns does the one in line
 * go on? There is always one in each ring again when the next turn of the rings comes. */
int32_t pion_aio_test_two_rings(void);
int32_t pion_aio_test_two_rings(void) {
  model m = model_new(5);
  io_t io[2] = {0};
  static seat at[2]; /* on the stack GCC 11 does not align it for AddressSanitizer */
  memset(at, 0, sizeof at);
  m.s->seats = at;
  at[0].beside = &at[1];
  fiber_ready(&m.f[4]);
  for (int i = 0; i < 2; i++) {
    at[i].io = &io[i];
    at[i].on = m.s;
    if (!woken_put(&at[i], &m.f[2 * i])) abort();
  }
  m.s->odd = 1; /* the rings go first */
  int32_t turn;
  for (turn = 1; turn <= 10; turn++) {
    fiber *f = sched_next(m.s, 0);
    if (!f) f = ready_take(m.s, 1);
    if (f == &m.f[4]) break;
    int i = (int)(f - m.f);
    if (!woken_put(&at[i / 2], &m.f[i ^ 1])) abort();
  }
  model_over(m);
  return turn;
}
/* One in line, and 40 that lie in the ring again behind each turn of theirs, where they took long if `slow`. So many of these go on between the tenth turn of the one in
 * line and its next one since their place has come, and `front` of them before that. */
int32_t pion_aio_test_ring_rows(int32_t are_long, int32_t slow, int32_t fewer, int32_t *front);
int32_t pion_aio_test_ring_rows(int32_t are_long, int32_t slow, int32_t fewer, int32_t *front) {
  model m = model_new(41);
  io_t io = {0};
  static seat at;
  memset(&at, 0, sizeof at);
  at.io = &io;
  at.on = m.s;
  m.s->seats = &at;
  m.s->fewer = m.s->nled = fewer;
  for (int i = 0; i < 40; i++) {
    m.f[i].is_long = slow != 0;
    if (!woken_put(&at, &m.f[i])) abort();
  }
  fiber_ready(&m.f[40]);
  int32_t between = 0;
  for (int32_t row = 0; row < 11;) {
    fiber *f = sched_next(m.s, are_long);
    if (!f) f = ready_take(m.s, 1);
    if (f == &m.f[40]) {
      if (++row <= 10) between = *front = 0;
      fiber_ready(f);
    } else {
      if (f->led) ++*front;
      else between++;
      f->is_long = slow != 0;
      if (!woken_put(&at, f)) abort();
    }
  }
  model_over(m);
  return between;
}
/* One that takes long each time and two that wake each other, all through the ring. So many turns these two have for each of its. */
int32_t pion_aio_test_gives_way(int32_t are_long, int32_t fewer);
int32_t pion_aio_test_gives_way(int32_t are_long, int32_t fewer) {
  model m = model_new(3);
  io_t io = {0};
  static seat at;
  memset(&at, 0, sizeof at);
  at.io = &io;
  at.on = m.s;
  m.s->seats = &at;
  m.s->fewer = m.s->nled = fewer;
  int32_t between = 0;
  for (int32_t i = 0, had = 0; had < 11;) { /* 2: the one that takes long */
    if (i == 2) m.f[2].is_long = 1;
    if (!woken_put(&at, &m.f[i == 2 ? 2 : i ^ 1]) || (!had && !i && !woken_put(&at, &m.f[2]))) abort();
    fiber *f = sched_next(m.s, are_long);
    if (!f) abort();
    i = (int32_t)(f - m.f);
    if (i < 2) between++;
    else if (++had < 11) between = 0;
  }
  model_over(m);
  return between;
}
static fiber *line_leave(sched *s, int32_t n);
/* All that lies in a ring has its place behind those in front of the line and none beyond the end of the line, and whoever was laid there later has none before anybody else there. */
static int places_right(const sched *s) {
  uint32_t first;
  line_unled(s, &first);
  for (const seat *v = s->seats; v; v = v->beside)
    for (int k = 0; k < 2; k++) {
      uint32_t least = first;
      for (uint32_t h = atomic_load(&v->head[k]), t = atomic_load(&v->tail[k]); h != t; h++) {
        const uint32_t place = v->stood[k][h % WOKEN].place;
        if ((int32_t)(place - least) < 0 || (int32_t)(s->place + (uint32_t)s->nready - place) < 0) return 0;
        least = place;
      }
    }
  return 1;
}
/* `steps` at random of a thread with a line and with seats in two Ios. Tasks come into the line or in front of it, into the hand or
 * into a ring, some because others wait for them (`fiber_soon`), and some took long the last time. Others go to another thread, out of
 * the line or out of a ring, or the running task gives its turn. In between somebody has a turn, and that has to be whoever is due by
 * when each of them came: 0, or the line of what was wrong. */
int32_t pion_aio_test_ring_places(uint64_t seed, int32_t steps);
int32_t pion_aio_test_ring_places(uint64_t seed, int32_t steps) {
  enum { ALL = 1000, GONE = 0, HAND, LINE, FRONT, RING }; /* more than a ring has room for */
  typedef struct { int32_t in, slow; int64_t came; } place_of;
  model m = model_new(ALL);
  sched *s = m.s;
  fiber *f = m.f;
  place_of *at = calloc(ALL, sizeof *at);
  io_t io[2] = {0};
  static seat v[2];
  group g = {.root = &v[0]};
  task t[2] = {{.io = &io[0], .in = &g}, {.io = &io[1], .in = &g}};
  int64_t came = 0;
  int32_t bad = 0, are_long = 0, busy = 8, often = 0, gives = 0, begun[2] = {0};
  if (!at) abort();
  memset(v, 0, sizeof v);
  s->seats = v;
  v[0].beside = &v[1];
  s->lap.io = &io[0];
  s->lap.to = &v[0];
  for (int k = 0; k < 2; k++) { v[k].io = &io[k]; v[k].on = s; }
  for (int32_t i = 0; i < ALL; i++) { f[i].of = &t[i & 1]; f[i].as = 1; f[i].roams = i % 3 != 0; }
  const uint32_t from = (uint32_t)(-steps / 64); /* all that is counted goes past the last number soon, and is 0 again */
  s->place = s->laid = from;
  for (int k = 0; k < 4; k++) { atomic_store(&v[k / 2].head[k & 1], from); atomic_store(&v[k / 2].tail[k & 1], from); }
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto out; } } while (0)
#define NEXT(k) ((int32_t)(((seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407)) >> 33) % (uint64_t)(k)))
  for (int32_t step = 0; step < steps; step++) {
    HOLDS(places_right(s));
    int32_t what = NEXT(16), i = NEXT(ALL), how = NEXT(9);
    if (NEXT(500) == 0) { busy = 2 + NEXT(12); often = NEXT(4) == 0; }
    if (NEXT(40) == 0) are_long = NEXT(2);
    if (NEXT(20) == 0) s->fewer = (int32_t[]){0, 0, 20, IN_A_ROW - 1, IN_A_ROW}[NEXT(5)];
    if (NEXT(10) == 0) s->owes = NEXT(3) == 0;
    if (NEXT(20) == 0) s->slow = NEXT(3) == 0;
    if (NEXT(20) == 0) s->doubts = NEXT(4);
    if (often && NEXT(50) == 0) gives = 1; /* nobody comes until nobody stands in line, then some into the rings or the hand, and the running task gives its turn */
    if (gives && !s->ready && NEXT(4) != 0) { what = busy; how = 4 + how % 4; }
    else if (gives) what = s->ready ? -1 : -2;
    if (what >= busy) { /* one more can go on */
      for (int32_t k = 0; at[i].in != GONE && k < ALL; k++) i = i + 1 < ALL ? i + 1 : 0;
      if (at[i].in != GONE) continue;
      at[i] = (place_of){.in = HAND, .slow = NEXT(3) == 0, .came = came += 2};
      f[i].is_long = (int8_t)at[i].slow;
      f[i].awaited = how == 8;
      if (how == 8) {
        int front = !s->ready || s->nled < IN_A_ROW || !(s->cur->led || s->ready->led); /* behind this very turn, if that is one of the line's and nobody goes there yet */
        fiber_soon(s, &f[i]);
        HOLDS((s->ready == &f[i]) == front);
      } else if (how == 0) fiber_first(s, &f[i]);
      else if (how < 3) fiber_ready(&f[i]);
      else if (how < 5 && !soon_of(s)) { atomic_store(&s->soon, &f[i]); continue; }
      else seats_told(woken_lay(s, &f[i], 0));
      at[i].in = !f[i].queued ? RING : f[i].led ? FRONT : LINE;
      continue;
    }
    if (what == 0 && NEXT(4) == 0) { /* another thread takes half of a ring, of those that take long if there are any */
      fiber *half[WOKEN];
      int32_t n = woken_half(&v[i & 1], half), slow = n && at[half[0] - f].slow;
      while (n-- > 0) { HOLDS(at[half[n] - f].in == RING && !at[half[n] - f].slow == !slow); at[half[n] - f].in = GONE; }
      for (int32_t k = i & 1; k < ALL; k += 2) HOLDS(slow || at[k].in != RING || !at[k].slow);
      continue;
    }
    if (what == 1 && NEXT(4) == 0) { /* some of the line go to another thread */
      for (fiber *x = line_leave(s, 1 + NEXT(5)); x; x = x->next) { HOLDS(at[x - f].in == LINE || at[x - f].in == FRONT); at[x - f].in = GONE; }
      continue;
    }
    if (what == -2 || (what == 2 && NEXT(4) == 0)) { /* with nobody in line all in the rings come behind the running task, but for the first one if nobody lies in the hand */
      gives = 0;
      for (int32_t k = 0; at[i].in != GONE && k < ALL; k++) i = i + 1 < ALL ? i + 1 : 0;
      if (at[i].in != GONE) continue;
      place_of *first = NULL;
      for (int32_t k = 0; k < ALL; k++) if (at[k].in == RING && (!first || at[k].came < first->came)) first = &at[k];
      if (s->ready || s->slow || are_long || s->fewer >= IN_A_ROW || (first && first->slow)) first = NULL;
      const fiber *had = s->ready, *held = soon_of(s);
      UNASK(s, are_long ? LONG_TURNS : 0);
      line_begins(s);
      HOLDS(s->ready == (first && !held ? &f[first - at] : had) && soon_of(s) == held && (!first || held || s->odd));
      at[i] = (place_of){.in = LINE, .came = first ? first->came + (held ? -1 : 1) : (came += 2)};
      f[i].is_long = f[i].awaited = 0;
      if (first) begun[held != NULL]++;
      if (first && !held) first->in = LINE;
      fiber_ready(&f[i]);
      continue;
    }
    if (how == 0 && s->ready && !soon_of(s)) { /* the first one in line has it at once, as behind a sleep */
      ready_await(s);
      fiber *x = ready_take(s, 1);
      at[x - f].in = GONE;
      s->cur->led = x->led;
      continue;
    }
    /* Somebody has a turn. */
    int32_t nled = s->nled, odd = s->odd, doubts = s->doubts, known = NEXT(3) == 0; /* the turn before was measured, and so when this one begins */
    int64_t owes = s->owes;
    UNASK(s, 0);
    SWITCHED(s);
    if (known) { s->turn_at = s->switches + 1; s->turn_from = 1; }
    const fiber *called = s->ready && s->ready->led && s->ready->awaited && !(are_long && owes) ? s->ready : NULL;
    fiber *held = soon_of(s), *x = sched_next(s, are_long);
    HOLDS(!called || s->ready == called); /* others wait for that one and nothing is owed: so it goes on now, also if it took long before it began to wait */
    if (held) { at[held - f].in = held->queued ? LINE : RING; at[held - f].came = came += 2; }
    int32_t before = 0;
    for (const fiber *y = s->ready; y; y = y->next) {
      HOLDS(!y->awaited || before < 2); /* one of the line at most comes before whoever others wait for */
      before += !y->led;
      if (at[y - f].in == FRONT && !y->led) { at[y - f].in = LINE; at[y - f].came = came += 2; } /* who had a place in front may stand at the end by now */
    }
    int64_t line = INT64_MAX;
    const fiber *first = NULL, *quick = NULL; /* of those in the rings */
    for (int32_t k = 0; k < ALL; k++) {
      if (at[k].in == LINE && at[k].came < line) line = at[k].came;
      if (at[k].in == RING && (!first || at[k].came < at[first - f].came)) first = &f[k];
      if (at[k].in == RING && !at[k].slow && (!quick || at[k].came < at[quick - f].came)) quick = &f[k];
    }
    int may = nled < IN_A_ROW && !(are_long && owes), front = are_long ? may : s->fewer < IN_A_ROW && s->ready && odd;
    int due = first && at[first - f].came < line, goes = quick && (front || (due && may));
    HOLDS(x == (s->ready && s->ready->led ? NULL : goes ? quick : due ? first : NULL));
    if (x) {
      HOLDS(x->led == (goes && (x != first || !due)) && s->nled == (x->led ? nled + 1 : s->fewer));
      int doubted = x->led && !x->is_long && doubts, measured = x->is_long || doubted;
      HOLDS(x->is_long == at[x - f].slow && s->doubts == doubts - doubted);
      HOLDS((s->turn_at == s->switches + 1) == (known || measured) && UNASKED(s) == (x->is_long ? LONG_TURNS + TURN - 1 : doubted ? TURN - 1 : 0)); /* only one that took long makes this a thread with long turns */
      if (measured) HOLDS(known ? s->turn_from == 1 && s->owes == owes : s->turn_from == turns_now() && !s->owes && s->due == s->ncalled);
    } else if (s->ready) {
      x = ready_take(s, 1);
      HOLDS(at[x - f].in == FRONT || at[x - f].came == line);
    } else HOLDS(!first);
    if (x) { at[x - f].in = GONE; s->cur->led = x->led; }
  }
  if (getenv("SHOW")) fprintf(stderr, "places: %d turns were given with nobody in line, %d more with one in the hand\n", begun[0], begun[1]);
  HOLDS(s->place < from && s->laid < from);
  for (int k = 0; k < 4; k++) HOLDS(atomic_load(&v[k / 2].head[k & 1]) < from);
out:
#undef NEXT
#undef HOLDS
  free(at);
  model_over(m);
  return bad;
}
/* One that has not begun stands in line from now on, and the next turn here is the line's: so it comes before whoever is woken from now on. */
void pion_aio_test_ready_next(void);
void pion_aio_test_ready_next(void) {
  CALL(WAITS);
  fresh_begin(t_sched);
  t_sched->odd = 0;
}
/* From here on the one that looks sleeps for so long until its next look (0: as usual). Whoever has nothing to do looks now. */
void pion_aio_test_doze(int64_t ns);
void pion_aio_test_doze(int64_t ns) {
  CALL(WAITS);
  io_t *io = t_sched->seats->io;
  atomic_store(&g_doze, ns);
  mu_lock(&io->lock);
  for (const seat *v = io->seats; v; v = v->next)
    if (atomic_load(&v->idle)) { atomic_store(&v->on->find, 1); sched_poke(v->on); }
  mu_unlock(&io->lock);
}
#ifdef __linux__
/* With seats on io_uring, `takes_at_once` holds and `ring_ask` places `f->turn <= before` before `f->turn > before` within each
 * drained batch of at most `TURN` CQEs, keeping timers, `ring_ops`, and 32-bit head/tail wraparound intact. Returns 0, or the
 * line that failed. */
int32_t pion_aio_test_cores_ring_ask(void);
int32_t pion_aio_test_cores_ring_ask(void) {
  enum { N = 2 * TURN + 2 };
  struct io_uring_cqe events[128];
  int32_t bad = 0;
  for (int kind = 0; kind < 3; kind++) {
    seat at;
    memset(&at, 0, sizeof at);
    model m = model_new(N);
    sched *s = m.s;
    at.on = s;
    s->seats = &at;
    s->armed = 1;
    s->switches = 160;
    s->asked = 95;
    unsigned head = ~0u - 2, tail = head, shown = 0;
    ring *r = &s->r;
    r->fd = 0;
    r->cq_head = &head;
    r->cq_tail = &tail;
    r->cq_mask = 127;
    r->cqes = events;
    r->shown = &shown;
    r->few = 1;
    int count = kind == 0 ? 4 : kind == 1 ? TURN + 1 : N;
    const unsigned start = head;
    for (int i = 0; i < count; i++) {
      fiber *f = &m.f[i];
      f->in_ring = 1;
      f->turn = kind == 0 ? (i & 1 ? 96 - i : 96 + i) : (i == count - 1 ? 95 : 96 + i);
      timer_on(s, f, INT64_C(1000100000) + i);
      s->ring_ops++;
      events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = i + 1};
    }
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto done; } } while (0)
    HOLDS(takes_at_once(s, m.f) == 1);
    HOLDS(ring_waited(r, 0, (unsigned)count, 95) == (unsigned)(kind == 0 ? 2 : 1));
    int batches = 0;
    while (ring_ready(r)) {
      unsigned old = head;
      ring_ask(s, 0);
      unsigned took = head - old;
      unsigned want = kind == 0 ? 4u : (batches == 0 || (kind == 2 && batches == 1)) ? (unsigned)TURN : (unsigned)(count - batches * TURN);
      HOLDS(took == want && took <= (unsigned)TURN);
      HOLDS((int)(tail - head) == s->ring_ops && s->nready == (int)(head - start));
      batches++;
    }
    HOLDS(batches == (kind == 0 ? 1 : kind == 1 ? 2 : 3));
    HOLDS(s->ring_ops == 0 && !s->timers && s->enters == 0);
    static const int expect[4] = {1, 3, 0, 2};
    int seen = 0, oldest_pos = -1;
    for (fiber *f = s->ready; f; f = f->next) {
      int id = (int)(f - m.f);
      HOLDS(seen < count && id >= 0 && id < count && f->in_ring == 0 && f->queued && f->res == id + 1 && !f->lim.until);
      if (kind == 0) HOLDS(id == expect[seen]);
      if (id == count - 1) oldest_pos = seen;
      seen++;
    }
    HOLDS(seen == count);
    if (kind > 0) HOLDS(oldest_pos == count - 1);
#undef HOLDS
  done:
    model_over(m);
    if (bad) return bad;
  }
  /* Multi-round `r->few = 1` case: hot fibers turn for two full batches advancing `s->asked`, then a long-waiting quiet fiber
   * (`turn = 10 <= before`) arrives behind 20 fresh hot completions in round 3 and is promoted to the head of that batch. */
  {
    enum { M = 3 * TURN + 1 };
    seat at;
    memset(&at, 0, sizeof at);
    model m = model_new(M);
    sched *s = m.s;
    at.on = s;
    s->seats = &at;
    s->armed = 1;
    s->asked = 95;
    unsigned head = ~0u - 5, tail = head, shown = 0;
    ring *r = &s->r;
    r->fd = 0;
    r->cq_head = &head;
    r->cq_tail = &tail;
    r->cq_mask = 127;
    r->cqes = events;
    r->shown = &shown;
    r->few = 1;
    fiber *quiet = &m.f[M - 1];
    quiet->in_ring = 1;
    quiet->turn = 10;
    timer_on(s, quiet, INT64_C(1000100999));
    s->ring_ops++;
#define HOLDS(what) do { if (!(what)) { bad = __LINE__; goto done2; } } while (0)
    for (int rnd = 0; rnd < 2; rnd++) {
      s->switches = 160 + rnd * 60;
      for (int i = 0; i < TURN; i++) {
        int id = rnd * TURN + i;
        fiber *f = &m.f[id];
        f->in_ring = 1;
        f->turn = (rnd == 0 ? 120 : 161) + i;
        timer_on(s, f, INT64_C(1000100000) + id);
        s->ring_ops++;
        events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = id + 1};
      }
      ring_ask(s, 0);
      HOLDS(s->nready == (rnd + 1) * TURN && s->ring_ops == 1);
    }
    s->switches = 280;
    for (int i = 0; i < 20; i++) {
      int id = 2 * TURN + i;
      fiber *f = &m.f[id];
      f->in_ring = 1;
      f->turn = 240 + i;
      timer_on(s, f, INT64_C(1000100000) + id);
      s->ring_ops++;
      events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = id + 1};
    }
    events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)quiet, .res = M};
    for (int i = 20; i < TURN - 1; i++) {
      int id = 2 * TURN + i;
      fiber *f = &m.f[id];
      f->in_ring = 1;
      f->turn = 240 + i;
      timer_on(s, f, INT64_C(1000100000) + id);
      s->ring_ops++;
      events[tail++ & 127] = (struct io_uring_cqe){.user_data = (uintptr_t)f, .res = id + 1};
    }
    HOLDS(ring_waited(r, 0, (unsigned)TURN, 220) == 1);
    ring_ask(s, 0);
    HOLDS(s->ring_ops == 0 && !s->timers && s->enters == 0 && s->nready == 3 * TURN);
    int idx = 0;
    for (fiber *f = s->ready; f; f = f->next, idx++) {
      int id = (int)(f - m.f);
      HOLDS(f->in_ring == 0 && f->queued && f->res == id + 1 && !f->lim.until);
      if (idx == 2 * TURN) HOLDS(f == quiet);
      else if (idx > 2 * TURN) HOLDS(id == 2 * TURN + (idx - 2 * TURN - 1));
    }
    HOLDS(idx == 3 * TURN);
#undef HOLDS
  done2:
    model_over(m);
  }
  return bad;
}
#endif
#endif
