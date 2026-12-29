/* What a `fork` leaves to the child. A part of `pion_aio.c`, behind all others, since it names the locks of all of them. Not on
 * Windows, which has no `fork`.
 *
 * The child has one thread, the one that forked, and the memory as it was at that moment. A lock that another thread had just then
 * stays locked there for good, and what it guards may be half done. So whoever forks first takes every lock that threads share, in
 * the order of `g_shared`, and lets go of them behind it, in both processes: it is the same thread there, and macOS allows it to
 * nobody else. What other threads have noted under these locks is then taken out in the child, where they are not: threads that
 * rest (`hands_forked`), tasks that wait (`waits_forked`), and what those sleep in (`rings_forked`, `beds_forked`).
 *
 * `g_shared` is the only place where these locks stand, and where their order does: one that is taken while somebody has another
 * comes behind that. A new one has to go in there. One that does not ends the tests where it is first taken (`lock_known`), and so does
 * whoever takes two of them the other way round (`lock_in_order`).
 *
 * The lock of one thing (an Io, a `Channel`, a batch, a thread with tasks) is not among them. Whoever has it just then is not there
 * in the child to let go of it, so the child can count only on what it opens itself. What was open before it can close: of a socket
 * that ends its own share and nothing else, whoever is at it in the parent (`give_back`), while a file that another thread was at
 * just then, one of a pool too, stays open in the child.
 *
 * A ring in which somebody waits (an epoll set, a kqueue) stays with the parent, who alone hears of what ends in it. The child gives
 * back what it has of all of them at once, in here, before anybody can use it: it would write to where the parent prepares its next
 * operation, and take what the parent waits for. So a group that was open before goes on there only until a task has to wait, which
 * ends the child with a message (`wait_failed`), and a batch gives an error. */
#define KINDS (sizeof g_shared / sizeof *g_shared)
static const struct { mu *first; size_t n, step; } g_shared[] = {
#ifdef FIBERS
    {&g_watch_lock, 1, sizeof(mu)},
#ifdef __linux__
    {&g_area_lock, 1, sizeof(mu)},
#endif
    {&g_hands_mu, 1, sizeof(mu)},
#endif
    {&g_table_lock, 1, sizeof(mu)},
    {g_lines, SHARED, sizeof *g_lines},
#ifdef FIBERS
    {&g_shards[0].mu, SHARED, sizeof *g_shards},
#ifdef __APPLE__
    {&g_beds_lock, 1, sizeof(mu)},
#endif
#endif
};
static mu *shared_at(size_t kind, size_t i) { return (mu *)(void *)((char *)g_shared[kind].first + i * g_shared[kind].step); }

#ifdef PION_AIO_TESTING
static void *_Atomic g_fork_at;  /* the lock that a thread is about to take because it forks */
static _Atomic int32_t g_forked; /* so many times that was over */
#define FORK_AT(m) atomic_store(&g_fork_at, m)
#define FORKED() atomic_fetch_add(&g_forked, 1)
#else
#define FORK_AT(m) ((void)0)
#define FORKED() ((void)0)
#endif
#ifdef FIBERS
/* `posted` of the thread as it begins to fork. The others go on meanwhile, and the system copies what is open before it copies the memory: a file that a task is given in between is not open in the
 * child. macOS copies the memory one region after the other, too, so what the child has of a list may lead back into itself. And whoever has woken a task for the pool takes the lock of the `Io`
 * next, of which nobody lets go in the child, and that task wants it as it ends. But what was posted before is whole, and stays: the others only put more in front of it. It is read with all
 * locks taken: only its thread takes from it, but while that one is held up another may take over its tasks, under `g_watch_lock` (`helm_takes`). */
static fiber *g_posted;
#endif
static void fork_before(void) {
  for (size_t k = 0; k < KINDS; k++)
    for (size_t i = 0; i < g_shared[k].n; i++) {
      FORK_AT(shared_at(k, i));
      mu_lock(shared_at(k, i));
    }
#ifdef FIBERS
  if (t_sched) g_posted = atomic_load(&t_sched->posted);
#endif
}
static void fork_after(void) {
  for (size_t k = KINDS; k-- > 0;)
    for (size_t i = g_shared[k].n; i-- > 0;) mu_unlock(shared_at(k, i));
  FORKED();
}
/* What is open keeps nothing that the parent waits with. On macOS a kqueue does not come along at all, and its number goes to what
 * the child opens next, which must not be closed with the thing that had it. What another thread was just closing is closed here:
 * nobody else would. */
static void things_forked(void) {
  g_child++;
  for (int32_t i = SWEEP_FROM; i < g_used; i++) {
    slot *s = slot_at(i);
    int32_t kind = atomic_load(&s->kind);
    int over = (atomic_load(&s->state) & CLOSING) != 0;
    if (is_thing(kind) && s->fd >= 0) {
      wake_left(atomic_exchange(&s->bell, -1));
      if (over) { fd_close(s); continue; }
      if (kind == K_FILE) continue;
      share(s);
      s->asked = 0; /* a task that is not here had the turn to ask for all (`turn_wait`) */
    }
    if (over) continue;
    if (kind == K_TASK) wake_left(atomic_exchange(&((task *)s->p)->wake_fd, -1));
    if (kind == K_BATCH) batch_left(s->p);
  }
}
static void fork_child(void) {
  things_forked();
  prints_forked();
#ifdef FIBERS
  rings_forked();
  if ((g_watched = t_sched)) {
    t_sched->next = NULL;
    atomic_store(&t_sched->posting, 0); /* whoever was about to wake it is not here */
    atomic_store(&t_sched->posted, g_posted);
    if (!t_sched->seats) sched_posted(t_sched, NULL); /* nor is who told it of these, and the bell is gone; with `seats` each switch looks */
    UNASK(t_sched, 0); /* nor does it count here that its turns take long, since no look asks (`may_ask`) */
#ifdef HELD
    t_sched->by = NULL; /* nobody looks here, and nobody could go on with these */
    t_sched->wants = 0;
#endif
  }
#ifdef HELD
  t_helm.alone = 1;
#endif
  g_watching = 0; /* nobody looks once a second there */
  HAS_AN_IO(0);
  watch_call_begin();
  hands_forked();
  own_forked();
  waits_forked();
#ifdef __APPLE__
  beds_forked();
#endif
#endif
  fork_after();
}
static int g_hears_forks;
static void forks_begin(void) { g_hears_forks = !pthread_atfork(fork_before, fork_after, fork_child); }
static int hear_forks(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, forks_begin);
  return g_hears_forks;
}

#ifdef PION_AIO_TESTING
/* Whether `m` lies where the program keeps what is there from its beginning to its end. */
#ifdef __APPLE__
#include <mach-o/getsect.h>
extern const struct mach_header_64 _mh_execute_header;
static int is_static(const void *m) {
  unsigned long size = 0;
  const uint8_t *from = getsegmentdata(&_mh_execute_header, "__DATA", &size);
  return (uintptr_t)m - (uintptr_t)from < size;
}
#else
extern char etext, end; /* see end(3) */
static int is_static(const void *m) { return (uintptr_t)m - (uintptr_t)&etext < (uintptr_t)&end - (uintptr_t)&etext; }
#endif
/* Its place in `g_shared`, from 1 on; 0: it is not in there. */
static int32_t place_of(const void *m) {
  int32_t before = 1;
  for (size_t k = 0; k < KINDS; before += (int32_t)g_shared[k++].n) {
    size_t at = (uintptr_t)m - (uintptr_t)g_shared[k].first;
    if (at < g_shared[k].n * g_shared[k].step && at % g_shared[k].step == 0) return before + (int32_t)(at / g_shared[k].step);
  }
  return 0;
}
static void lock_known(const void *m, const char *name) {
  if (!is_static(m) || place_of(m)) return;
  fprintf(stderr, "aio: `%s` is a lock that threads share, and a `fork` does not know of it: it belongs into `g_shared` in pion_aio_fork.h\n", name);
  abort();
}
/* What this thread has of `g_shared`, the last one at the end. Whoever wants one that stands in front of that goes the other way than
 * a `fork`, and each of the two can wait for the other for ever. */
static _Thread_local struct { int32_t place; const char *name; } t_has[2 * SHARED + KINDS];
static _Thread_local int32_t t_nhas;
static AWAY void lock_in_order(const void *m, const char *name) {
  int32_t place = place_of(m), n = t_nhas;
  lock_known(m, name);
  if (!place) return;
  if (n == (int32_t)(sizeof t_has / sizeof *t_has)) abort(); /* more came into `g_shared`: make room for all of them */
  if (n && t_has[n - 1].place >= place) {
    fprintf(stderr, "aio: `%s` is taken by a thread that has `%s`, and a `fork` takes them the other way round: see `g_shared` in pion_aio_fork.h\n", name, t_has[n - 1].name);
    abort();
  }
  t_has[n].place = place;
  t_has[n].name = name;
  t_nhas = n + 1;
}
static AWAY void lock_left(const void *m) {
  int32_t place = place_of(m), i = t_nhas;
  while (i && t_has[i - 1].place != place) i--;
  if (!i) return;
  for (; i < t_nhas; i++) t_has[i - 1] = t_has[i];
  t_nhas--;
}
static void lock_none(void) {
  if (!t_nhas) return;
  fprintf(stderr, "aio: something is said by a thread that has `%s`, and whoever writes to stderr just then may wait for that one\n", t_has[t_nhas - 1].name);
  abort();
}
void pion_aio_test_lock_unlisted(void), pion_aio_test_lock_backwards(void), pion_aio_test_lock_says(void);
void pion_aio_test_lock_unlisted(void) {
  static mu forgotten = MU_INIT;
  mu_lock(&forgotten);
  mu_unlock(&forgotten);
}
void pion_aio_test_lock_backwards(void) {
  mu_lock(&g_lines[0]);
  mu_lock(&g_table_lock);
}
void pion_aio_test_lock_says(void) {
  mu_lock(&g_table_lock);
  say("aio: a line\n");
}
/* Another thread has a lock while this program forks: it takes all of a kind, says so, and lets go once whoever forks wants the
 * first of them, or has forked without. 0: there are none of that kind here; with `has` NULL that is all it tells. The kinds stand
 * here once more, so that one that is missing above is seen; the last one is of no use to a `fork`, since the child takes a bed of
 * its own.
 *
 * It comes back once that is over: a thread that ends has locks of AddressSanitizer, and up to GCC 14 nobody lets go of these in
 * the child. Nor does it sleep in `usleep`, behind which ThreadSanitizer of GCC 11 wants a lock that whoever forks has. */
int32_t pion_aio_test_hold(int32_t kind, _Atomic int32_t *has);
int32_t pion_aio_test_hold(int32_t kind, _Atomic int32_t *has) {
  char *first = NULL;
  size_t n = 1, step = 0;
  switch (kind) {
    case 0: first = (char *)&g_table_lock; break;
    case 1: first = (char *)g_lines; n = SHARED; step = sizeof *g_lines; break;
#ifdef FIBERS
    case 2: first = (char *)&g_hands_mu; break;
    case 3: first = (char *)&g_shards[0].mu; n = SHARED; step = sizeof *g_shards; break;
#ifdef __APPLE__
    case 4: first = (char *)&g_beds_lock; break;
    case 7: /* somebody is about to wake whoever sleeps in that one */
      mu_lock(&g_beds_lock);
      first = (char *)&g_beds->mu;
      mu_unlock(&g_beds_lock);
      break;
#endif
    case 5: first = (char *)&g_watch_lock; break;
#ifdef __linux__
    case 6: first = (char *)&g_area_lock; break;
#endif
#endif
    default: break;
  }
  if (!first || !has) return first != NULL;
  int32_t before = atomic_load(&g_forked);
  atomic_store(&g_fork_at, NULL);
  for (size_t i = 0; i < n; i++) mu_lock((mu *)(void *)(first + i * step));
  atomic_store(has, 1);
  while (atomic_load(&g_fork_at) != (void *)first && atomic_load(&g_forked) == before) poll(NULL, 0, 1);
  for (size_t i = n; i-- > 0;) mu_unlock((mu *)(void *)(first + i * step));
  while (atomic_load(&g_forked) == before) poll(NULL, 0, 1);
  return 1;
}
#endif
