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
      if (kind == K_LISTENER) s->asked = 0; /* a task that is not here had the turn to ask for all (`turn_wait`) */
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
#include "pion_aio_fork_hooks.h"
#endif
