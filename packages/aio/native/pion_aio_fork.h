/* What a `fork` leaves to the child. A part of `pion_aio.c`, behind all others, since it names the locks of all of them. Not on
 * Windows, which has no `fork`.
 *
 * The child has one thread, the one that forked, and the memory as it was at that moment. And of all tasks it has one, whoever forked: a
 * task goes on without the others of its thread, as if each of them had a thread of its own (`held_forked`), and when it is over the
 * child ends. None of the others is there. So nobody waits for them: a group from before has none left, whoever waits for the end of
 * one hears that it is over, and an Io has no thread yet and counts nobody (`io_here`, `groups_forked`).
 *
 * What it finds in the table is there, too, although macOS copies the memory piece by piece while other threads go on (`unpin`), and so
 * is what lies in a channel, which nobody changes there until that is over (`g_copier`).
 *
 * A lock that another thread had just then stays locked there for good, and what it guards may be half done. So whoever forks first
 * takes every lock that threads share, in the order of `g_shared`, and lets go of them behind it, in both processes: it is the same
 * thread there, and macOS allows it to nobody else. What others have noted under these locks is then taken out in the child:
 * threads that rest (`hands_forked`), who waits (`waits_forked`), and what they sleep in (`rings_forked`, `beds_forked`). A ring that another thread
 * just opens or closes, or has in hand, is in none of that, so all that are open stand in a list of their own (`open_rings_forked`).
 *
 * `g_shared` is the only place where these locks stand, and where their order does: one that is taken while somebody has another
 * comes behind that. A new one has to go in there. One that does not ends the tests where it is first taken (`lock_known`), and so does
 * whoever takes two of them the other way round (`lock_in_order`).
 *
 * The lock of one thing is not among them, and whoever has it just then is not there in the child to let go of it. That of an Io is a new
 * one there. No list has all channels, so one from before is put right by the first call that comes to it in the child (`chan_here`):
 * nobody waits there, and what lay in it stays, unless another thread was just changing it. What was open before the child can close: of
 * a socket that ends its own share and nothing else, whoever is at it in the parent (`give_back`), while a file that another thread was at
 * just then, one of a pool too, stays open in the child.
 *
 * A ring in which somebody waits (an epoll set, a kqueue) stays with the parent, who alone hears of what ends in it. The child gives
 * back what it has of all of them at once, in here, before anybody can use it: it would write to where the parent prepares its next
 * operation, and take what the parent waits for. So a batch from before gives an error there. */
#define KINDS (sizeof g_shared / sizeof *g_shared)
static const struct { mu *first; size_t n, step; } g_shared[] = {
#ifdef __linux__
    {g_setup_locks, SHARED, sizeof *g_setup_locks},
#endif
#if defined(FIBERS) || defined(__linux__)
    {&g_watch_lock, 1, sizeof(mu)},
#endif
#ifdef FIBERS
#ifdef __linux__
    {&g_open_lock, 1, sizeof(mu)},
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
static void fork_before(void) {
  for (size_t k = 0; k < KINDS; k++)
    for (size_t i = 0; i < g_shared[k].n; i++) {
      FORK_AT(shared_at(k, i));
      mu_lock(shared_at(k, i));
    }
#if defined(FIBERS) && defined(__APPLE__)
  atomic_store(&g_copier, (uintptr_t)pthread_self());
#endif
}
static void fork_after(void) {
#if defined(FIBERS) && defined(__APPLE__)
  atomic_store(&g_copier, 0);
#endif
  for (size_t k = KINDS; k-- > 0;)
    for (size_t i = g_shared[k].n; i-- > 0;) mu_unlock(shared_at(k, i));
  FORKED();
}
/* What stays as it was of an Io in the child: how it was opened, what its batches have, and what a fake one is to do. */
static void io_keeps(io_t *io, const io_t *was) {
  io->no_ring = was->no_ring;
  io->strict = was->strict;
  io->max_threads = was->max_threads;
  io->cores = was->cores;
  io->hired = was->hired;
  io->placed = was->placed;
  io->nparked = was->nparked;
  io->fakes = was->fakes;
  io->order = was->order;
  io->order_len = was->order_len;
  io->submitted = was->submitted;
}
/* All else that its lock guards, and the lock itself, another thread may have been in the middle of. So it is as in a new one, which has no threads yet and counts nobody. Once for each, whoever comes to
 * it first. */
static void io_here(io_t *io) {
  if (io->child == g_child) return;
  const io_t was = *io;
  memset((char *)io + offsetof(io_t, lock), 0, sizeof *io - offsetof(io_t, lock));
  io_keeps(io, &was);
  io->child = g_child;
  mu_init(&io->lock);
  cv_init(&io->cond);
  cv_init(&io->work);
  cv_init(&io->minder);
  int32_t more = was.cores > 1 ? was.cores - 1 : 0;
  atomic_store(&io->nidle, more);
  for (int32_t i = 0; i < more; i++) atomic_store(&io->hired[i], NULL);
}
static void group_here(group *g) {
  io_t *io = g->io;
  io_here(io);
  *g = (group){.io = io, .owner = g->owner, .below = g->below, .outer = g->outer, .canceled = g->canceled};
  if ((g->next = io->groups)) g->next->prev = g;
  io->groups = g;
}
/* Those that whoever forked had open have no task any more, and the one that it belongs to has no other. */
static void groups_forked(void) {
  task *t = t_task;
  group *in = t ? t->in : t_holds;
#ifdef FIBERS
  if (!in && t_helm.held) in = t_helm.held->leaves;
#endif
  if (in) {
    group_here(in);
    in->live = in->io->active = 1;
    atomic_store(&in->local, 1);
  }
  if (t) {
    in->tasks = t;
    in->io->live = 1;
    t->next = t->prev = NULL;
    t->waits = NULL;
#ifdef FIBERS
    t->inner = NULL; /* nobody waits there any more, and nobody needs to be told */
#endif
  }
  for (group *g = t_group; g; g = g->below)
    if (g != in) group_here(g);
}
/* `PLAIN`: on macOS it may lie on a tray by now, and that is all that a sanitizer has against it. */
static PLAIN void task_left(task *t) { wake_left(atomic_exchange(&t->wake_fd, -1)); }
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
      line_forked(s);
      s->asked = 0; /* a task that is not here had the turn to ask for all (`turn_wait`) */
    }
    if (over) continue;
    if (kind == K_IO) io_here(s->p);
    if (kind == K_TASK) {
      task_left(s->p);
      if (s->p != t_task) atomic_fetch_or(&s->state, CLOSING); /* so whoever wants to wait for its end hears that it is over */
    }
    if (kind == K_BATCH) {
      batch *b = s->p;
      io_here(b->io);
      b->prev = NULL;
      if ((b->next = b->io->batches)) b->next->prev = b;
      b->io->batches = b;
      batch_left(b);
    }
  }
}
static void fork_child(void) {
  things_forked();
  prints_forked();
#ifdef FIBERS
  chans_forked();
  rings_forked();
  held_forked();
  g_watched = NULL;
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
#ifdef __linux__
  open_rings_forked();
#endif
  groups_forked();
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
static _Thread_local struct { int32_t place; const char *name; } t_has[3 * SHARED + KINDS];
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
    case 8: first = (char *)&g_open_lock; break;
#endif
#endif
#ifdef __linux__
    case 9: first = (char *)g_setup_locks; n = SHARED; step = sizeof *g_setup_locks; break;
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
/* In the child, in front of `fork_child`: as if another thread had just been in the middle of all that it shares with the one that forked, which is that Io (-1: the one whose group it has open), its batches,
 * and what else hangs at the task. */
void pion_aio_test_worn(int64_t h);
void pion_aio_test_worn(int64_t h) {
  io_t *io = h < 0 ? t_group->io : slot_at(h)->p;
  const io_t was = *io;
  (void)(pthread_mutex_trylock)(&io->lock); /* another thread may have it */
  memset((char *)io + offsetof(io_t, cond), 0xA5, sizeof *io - offsetof(io_t, cond));
  io_keeps(io, &was);
  for (int32_t i = 1; i < was.cores; i++) memset(&io->hired[i - 1], 0xA5, sizeof *io->hired);
  for (batch *b = was.batches, *next; b; b = next) {
    next = b->next;
    memset(&b->next, 0xA5, sizeof b->next);
    memset(&b->prev, 0xA5, sizeof b->prev);
  }
  if (!t_task) return;
#ifdef FIBERS
  if (t_task->fib) (void)(pthread_mutex_trylock)(&atomic_load(&t_task->fib->on)->mu); /* once for the child and the child of that */
  memset(&t_task->inner, 0xA5, sizeof t_task->inner);
#endif
  memset(&t_task->next, 0xA5, sizeof t_task->next);
  memset(&t_task->prev, 0xA5, sizeof t_task->prev);
  memset(&t_task->waits, 0xA5, sizeof t_task->waits);
}
/* What stands in the table for this one, or, once another thread has closed it: what stood there. NULL: whether one has. */
int32_t pion_aio_test_slot(int64_t h, void *is, size_t room, int32_t back);
int32_t pion_aio_test_slot(int64_t h, void *is, size_t room, int32_t back) {
  slot *s = slot_at(h);
  const int32_t over = is_closing(s);
  if (!is) return over;
  if (room < sizeof *s || (back && !over)) abort();
  if (back) memcpy((void *)s, is, sizeof *s);
  else memcpy(is, (void *)s, sizeof *s);
  return over;
}
/* Where that Io is not as this new one; 0: it is, -1: it still knows a thread. */
int32_t pion_aio_test_unlike(int64_t h, int64_t fresh);
int32_t pion_aio_test_unlike(int64_t h, int64_t fresh) {
  io_t is, as;
  memcpy(&is, slot_at(h)->p, sizeof is);
  memcpy(&as, slot_at(fresh)->p, sizeof as);
  for (int32_t i = 1; i < is.cores; i++) if (atomic_load(&is.hired[i - 1])) return -1;
  is.hired = as.hired;
  is.child = as.child;
  for (size_t at = offsetof(io_t, cond); at < sizeof is; at++) if (((char *)&is)[at] != ((char *)&as)[at]) return (int32_t)at;
  return 0;
}
/* So many batches it has; -1: one of them does not lead back to that in front of it. */
int32_t pion_aio_test_batches(int64_t h);
int32_t pion_aio_test_batches(int64_t h) {
  const io_t *io = slot_at(h)->p;
  int32_t n = 0;
  for (const batch *b = io->batches, *before = NULL; b; before = b, b = b->next, n++) if (b->prev != before || b->io != io) return -1;
  return n;
}
#endif
