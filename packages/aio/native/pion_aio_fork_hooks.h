/* What the tests ask about a `fork`. Part of `pion_aio_fork.h`, for the tests alone. */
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
