/* What the tests see and set of a batch, its ring and its handles. Part of `pion_aio.c`, for the tests alone. */
#if !defined(__linux__) || !defined(FIBERS)
void pion_aio_test_rings_back(void) {} /* nobody keeps one */
#endif
/* What is set below is about the rings that are opened from now on. */
void pion_aio_test_refuse_uring(int32_t stage) {
  pion_aio_test_rings_back();
#ifdef __linux__
  atomic_store(&g_refuse_uring, stage);
  atomic_store(&g_cancels, 0);
#else
  (void)stage;
#endif
}
void pion_aio_test_uring_answer(int32_t res) {
#ifdef __linux__
  atomic_store(&g_uring_answer, res);
#else
  (void)res;
#endif
}
void pion_aio_test_old_ring(int32_t old) {
  pion_aio_test_rings_back();
#ifdef __linux__
  atomic_store(&g_old_ring, old);
#else
  (void)old;
#endif
}
void pion_aio_test_small_ring(int32_t room) { /* of the threads with tasks; 0: as ever */
  pion_aio_test_rings_back();
#ifdef __linux__
  atomic_store(&g_small_ring, room);
#else
  (void)room;
#endif
}
void pion_aio_test_lose_ring(void) {
#ifdef __linux__
  atomic_store(&g_lose_ring, 1);
#endif
}
void pion_aio_test_lose_answer(int32_t of_none) {
#ifdef __linux__
  atomic_store(&g_lose_ring, 2 + of_none);
#else
  (void)of_none;
#endif
}
int32_t pion_aio_test_ring_short(int32_t of_tasks, int32_t error, int32_t calls) {
#ifdef __linux__
  atomic_store(&g_short_tasks, of_tasks);
  atomic_store(&g_short_error, error);
  atomic_store(&g_short_calls, calls);
  return atomic_exchange(&g_short_told, 0);
#else
  (void)of_tasks, (void)error, (void)calls;
  return 0;
#endif
}
void pion_aio_test_on_client(int32_t (*f)(void)) { atomic_store(&g_on_client, f); }
void pion_aio_test_on_ready(void (*f)(void)) { atomic_store(&g_on_ready, f); }
void pion_aio_test_abort_next(void) {
#ifdef _WIN32
  atomic_store(&g_abort_next, 1);
#endif
}
int32_t pion_aio_test_ports_refused(void) {
#ifdef _WIN32
  return atomic_load(&g_ports_refused);
#else
  return 0;
#endif
}
void pion_aio_test_lose_port(int32_t lost) {
#ifdef _WIN32
  atomic_store(&g_lost_port, lost);
#else
  (void)lost;
#endif
}
void pion_aio_test_no_thread(void) { atomic_store(&g_no_thread, 1); }
#ifndef _WIN32
int32_t pion_aio_test_no_memory(int32_t times) { return atomic_exchange(&g_no_memory, times); }
int32_t pion_aio_test_no_memory_behind(int32_t bytes) { return atomic_exchange(&g_no_memory_behind, bytes); }
int64_t pion_aio_test_chains(int64_t bytes) { return atomic_exchange(&g_chains, bytes); }
#endif
void pion_aio_test_threads_left(int32_t n) { atomic_store(&g_threads_left, n); }
void pion_aio_test_full(int32_t full) { atomic_store(&g_full, full); }
void pion_aio_test_skip_slots(int32_t to) {
  int open = pion_aio_test_open_handles(); /* then a `shutdown` still has to look for it there */
  mu_lock(&g_table_lock);
  int32_t keep = -1;
  for (int32_t i = g_free; i >= 0; ) {
    slot *s = slot_at(i);
    int32_t next = s->next_free;
    if (i >= to) { s->next_free = keep; keep = i; }
    else FREED(-1);
    i = next;
  }
  g_free = -1;
  for (; g_used < to; g_used++) if (!has_slot()) abort();
  g_free = keep;
  if (!open) g_sweep_from = to;
  mu_unlock(&g_table_lock);
}
static uint64_t g_not_used_up; /* the state of that slot before */
void pion_aio_test_used_up(int32_t at, int32_t yes) {
  slot *s = slot_at(at);
  mu_lock(&g_table_lock);
  if (yes) {
    g_not_used_up = atomic_load(&s->state);
    atomic_store(&s->state, (uint64_t)(MAX_GEN - 1) << GEN_AT | (g_not_used_up & CLOSING));
  } else {
    atomic_store(&s->state, g_not_used_up);
    s->next_free = g_free;
    g_free = at;
    FREED(1);
  }
  mu_unlock(&g_table_lock);
}
int32_t pion_aio_test_parked(int64_t io) { return atomic_load(&((io_t *)slot_at(io)->p)->nparked); }
int64_t pion_aio_test_pool_ops(void) {
  return atomic_load(&g_pool_ops);
}
/* So long one looks on, and `in_turn` also where two threads only wake each other. That is the time for whoever asks whether the one that comes is
 * late. 0: as ever. And the next one that is called never comes. */
void pion_aio_test_pool_look(int64_t ns, int32_t in_turn), pion_aio_test_pool_clock(int64_t ns), pion_aio_test_pool_lost(void);
void pion_aio_test_pool_look(int64_t ns, int32_t in_turn) { atomic_store(&g_pool_in_turn, in_turn); atomic_store(&g_pool_look, ns); }
void pion_aio_test_pool_clock(int64_t ns) { atomic_store(&g_pool_clock, ns); }
void pion_aio_test_pool_lost(void) { atomic_store(&g_pool_lost, 1); }
/* A thread is held up that long after it began, and so many a pool has at most. 0: as ever. */
void pion_aio_test_pool_held(int64_t ns, int32_t most);
void pion_aio_test_pool_held(int64_t ns, int32_t most) { atomic_store(&g_pool_most, most); atomic_store(&g_pool_held, ns); }
/* So many were called (0), looked on (1) or do so now (2), of all pools. This one has so many threads (3), and so many of them have nothing to do (4).
 * And after so many ns the one that comes is late (5). So many are held up (6), somebody looks for that (7: 2), and did so often (8). So many are there for
 * that, in all pools (9). And whoever asks that looks once (10). So many things lie there (11). And the one that looks is called for something that is
 * taken before it comes (12). `h` may be that of a batch, for when the `Io` is closed. */
int64_t pion_aio_test_pool(int64_t h, int32_t what);
int64_t pion_aio_test_pool(int64_t h, int32_t what) {
  if (what == 5) return POOL_LATE_US * 1000;
  if (what == 9) return atomic_load(&g_pool_minders);
  if (what < 3) return atomic_load(what == 0 ? &g_pool_called : what == 1 ? &g_pool_looked : &g_pool_looking);
  slot *s = pin(h, K_IO);
  io_t *io = s ? s->p : batch_of(h, &s)->io;
  mu_lock(&io->lock);
  if (what == 10) pool_look(io);
  if (what == 12) { io->minds = 2; cv_one(&io->minder); }
  int64_t r = what == 3 ? io->threads : what == 4 ? io->idle + io->looks : what == 6 ? io->held : what == 7 ? io->minds : what == 11 ? io->queued : (int64_t)io->look;
  mu_unlock(&io->lock);
  unpin(s);
  return r;
}
/* 0, or the line of what is not as it should be. */
int32_t pion_aio_test_batch(int64_t h, int32_t idle) {
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return __LINE__;
  int32_t bad = 0, n = 0, nall = 0, in[4] = {0, 0, 0, 0}, nlent = 0;
#define MUST(x) do { if (!bad && !(x)) bad = __LINE__; } while (0)
  uint8_t *where = calloc((size_t)b->nslots, 1);
  MUST(where);
  for (int32_t i = b->parked.first; !bad && i >= 0; i = b->ops[i].start) {
    op *o = &b->ops[i];
    MUST(o->all && o->state == QUEUED && !o->resting && !where[i]++);
    if (idle) MUST(!o->canceled && !is_closing(o->s) && !free_bufs(b));
    n++;
  }
  MUST(n == b->nparked && b->io->nparked >= n);
  for (int32_t i = b->to_start.first; !bad && i >= 0; i = b->ops[i].start) MUST(!where[i]++);
  for (int32_t i = 0; !bad && i < b->nslots; i++) {
    op *o = &b->ops[i];
    if (!o->all || o->state == FREE || o->state == DONE) continue;
    nall++;
    if (o->state == QUEUED && watch_of(b, o->target)->head[0] != i) continue; /* behind a plain one */
    MUST(where[i] + (o->resting != 0) + (o->state == RUN || o->state == POLLING) == 1); /* in one place, so never forgotten */
  }
  for (int32_t i = 0; i < b->nops; i++) in[b->in_use[i]]++;
#ifdef __linux__
  nlent = b->nlent;
#endif
  MUST(nall == b->nall && in[0] == b->nfree_bufs && in[LENT_OUT] == nlent && (nall || !nlent));
  MUST(b->owed >= 0 && b->passed >= 0 && b->npieces >= 0 && b->npieces <= b->ndone);
  for (int32_t i = 0; i < b->timers; i++) MUST(b->ops[b->heap[i]].heap == i && b->ops[b->heap[i]].state == RUN);
#undef MUST
  free(where);
  unpin(s);
  return bad;
}
const void *pion_aio_test_bufs(int64_t h) {
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return NULL;
  const void *p = b->mem;
  unpin(s);
  return p;
}
/* Whether others have told the batch of something that is over, and it has not looked yet. */
int32_t pion_aio_test_unheard(int64_t h);
int32_t pion_aio_test_unheard(int64_t h) {
  slot *s;
  batch *b = batch_of(h, &s);
  if (!b) return -1;
  mu_lock(&b->io->lock);
  int32_t r = b->over != NULL;
  mu_unlock(&b->io->lock);
  unpin(s);
  return r;
}
int32_t pion_aio_test_fd(int64_t h) { return slot_at(h)->fd; }
/* A thread can have closed its last handle and woken the group without having gone back to sleep yet. */
#ifdef FIBERS
static int saved_slots(void) {
  int n = 0;
  for (tray *a = g_trays; a; a = a->next)
    for (int i = 0; i < ON_TRAY; i++) n += atomic_load(&a->slots[i]) != NULL;
  return n;
}
int32_t pion_aio_test_saved(void);
int32_t pion_aio_test_saved(void) {
  mu_lock(&g_table_lock);
  int32_t n = saved_slots();
  mu_unlock(&g_table_lock);
  return n;
}
int32_t pion_aio_test_trays(int64_t *records);
int32_t pion_aio_test_trays(int64_t *records) { /* so many there are; so many times one had to make a record, since none was left */
  int32_t n = 0;
  if (records) *records = atomic_load(&g_records);
  mu_lock(&g_table_lock);
  for (tray *a = g_trays; a; a = a->next) n++;
  mu_unlock(&g_table_lock);
  return n;
}
#endif
int32_t pion_aio_test_open_handles(void) {
#ifdef FIBERS
  while (atomic_load(&g_has_an_io)) pause_us(20);
#endif
  mu_lock(&g_table_lock);
  int32_t n = g_used - 1 - g_nfree;
#ifdef FIBERS
  n -= saved_slots();
#endif
  mu_unlock(&g_table_lock);
  return n;
}
