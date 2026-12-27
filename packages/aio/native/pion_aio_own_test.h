/* What a task has as if it were a thread, on however many cores: its `#thread_local` values, also in what `io.blocking` runs for it
 * (`pion_aio_own.h`). A part of `pion_aio_fiber_test.h`. */
static __attribute__((noinline)) uint64_t this_tid(void) { ASKED_ANEW; return t_tid; }
static _Atomic int64_t g_own_made, g_own_gone;
static void own_gone(void *p) { (void)p; atomic_fetch_add(&g_own_gone, 1); }
static uint64_t own_plain(void) { return (uint64_t)atomic_fetch_add(&g_own_made, 1) + 1000; }
static uint64_t own_counted(void) { return (uint64_t)(uintptr_t)pion_alloc(8, 4, own_gone); }
enum { OWN = 40 };
static uint32_t g_own_of[OWN];
#define OWN_OF(k, make) __wrap_pion_tl_get(&g_own_of[k], make, (k) % 3 == 2)
static _Thread_local int32_t t_own_here; /* so many were made at this thread, of those that say so */
static uint64_t own_here(void) { t_own_here++; return own_plain(); }
/* So many of them, each third one counted. The first one makes all others while it is made itself. */
static int32_t own_all(int32_t n, uint64_t *v) {
  int32_t made = 0;
  for (int k = 1; k < n; k++) {
    uint64_t now = OWN_OF(k, k % 3 == 2 ? own_counted : own_plain);
    if (v[k] != now) made++;
    v[k] = now;
  }
  return made;
}
static _Thread_local int32_t t_own_n; /* as many as `own_first_one` makes; it does not wait */
static __attribute__((noinline)) void own_so_many(int32_t n) { ASKED_ANEW; t_own_n = n; }
static uint64_t own_first_one(void) { uint64_t v[OWN] = {0}; IS(own_all(t_own_n, v), t_own_n - 1); return own_plain(); }
static void has_own(fjob *j) {
  uint64_t v[OWN] = {0};
  if (!j->nth) return;
  own_so_many(j->nth);
  j->got = (int64_t)OWN_OF(0, own_first_one);
  own_all(j->nth, v);
  for (int i = 0; i < 3; i++) { /* nobody else's, and the same ones behind a wait */
    IS(pion_aio_sleep(j->io, i), 0);
    CHECK((int64_t)OWN_OF(0, own_first_one) == j->got);
    IS(own_all(j->nth, v), 0);
  }
}
static void test_own(int64_t io) {
  static const int32_t many[] = {0, 1, 2, 4, 5, 6, 8, 9, 17, OWN}; /* on both sides of where the table grows */
  fjob j[30];
  uint64_t mine = OWN_OF(0, own_plain);
  int64_t made = atomic_load(&g_own_made), gone = atomic_load(&g_own_gone), plain = 0, counted = 0;
  IS(pion_aio_group_enter(io), 0);
  for (int round = 0; round < 3; round++) { /* later ones get what those before have left */
    for (int i = 0; i < 30; i++) {
      j[i] = (fjob){.f = has_own, .io = io, .nth = many[i % 10]};
      plain += j[i].nth - j[i].nth / 3;
      counted += j[i].nth / 3;
      fgo(&j[i]);
      if (i == 10) IS(pion_aio_sleep(io, 1), 0);
      CHECK(OWN_OF(0, own_plain) == mine);
    }
    for (int i = 0; i < 30; i++) {
      pion_aio_task_wait(j[i].id);
      for (int k = 0; k <= i; k++) CHECK(!j[i].got || j[i].got != (k < i ? j[k].got : (int64_t)mine));
    }
  }
  pion_aio_group_exit();
  IS(atomic_load(&g_own_made) - made, plain);
  IS(atomic_load(&g_own_gone) - gone, counted); /* none is there any more once the group is back */
  CHECK(OWN_OF(0, own_plain) == mine);
  values_go();
}

/* ---- `io.blocking` ---- */
typedef struct { int64_t io, at; uint64_t v[4], tid; int32_t again, here; } seen;
static void sees_own(void *p) {
  seen *s = p;
  s->at = this_thread();
  s->tid = this_tid();
  s->here = -t_own_here;
  for (int i = 0; i <= s->again; i++) {
    s->v[0] = OWN_OF(0, own_plain);
    s->v[1] = OWN_OF(1, own_here);
    s->v[2] = OWN_OF(2, own_counted);
  }
  s->here += t_own_here;
}
static int same_own(const seen *s) { return OWN_OF(0, own_plain) == s->v[0] && OWN_OF(1, own_plain) == s->v[1] && OWN_OF(2, own_counted) == s->v[2]; }
static void go_outside(void (*f)(void *), seen *s) { void *cell = s; pion_aio_blocking((void *)(uintptr_t)f, &cell); }
/* A group over there: its tasks have their own, and its body has those of the task that it runs for. */
static void groups_there(void *p) {
  seen *s = p;
  uint64_t tid = this_tid();
  fjob k[4];
  sees_own(s);
  IS(pion_aio_group_enter(s->io), 0);
  for (int i = 0; i < 4; i++) { k[i] = (fjob){.f = has_own, .io = s->io, .nth = 6}; fgo(&k[i]); }
  for (int i = 0; i < 3; i++) {
    CHECK(same_own(s) && this_tid() == tid);
    IS(pion_aio_sleep(s->io, i), 0);
  }
  s->v[3] = OWN_OF(3, own_plain); /* made there while others have their turn, too */
  seen deeper = {.again = 1};
  go_outside(sees_own, &deeper);
  for (int i = 0; i < 3; i++) CHECK(deeper.v[i] == s->v[i]);
  pion_aio_group_exit();
  CHECK(same_own(s) && OWN_OF(3, own_plain) == s->v[3] && this_tid() == tid);
  for (int i = 0; i < 4; i++) CHECK(k[i].got && (uint64_t)k[i].got != s->v[0]);
}
/* What it makes for a task waits for another one of the same thread. */
static uint64_t own_meets(void) {
  atomic_store(&g_met, 1);
  for (int i = 0; i < 20000 && atomic_load(&g_met) < 2; i++) nap(1);
  IS(atomic_load(&g_met), 2);
  return own_plain();
}
static void own_met_there(void *p) { ((seen *)p)->v[0] = OWN_OF(4, own_meets); }
static void meets_it(fjob *j) {
  while (!atomic_load(&g_met)) IS(pion_aio_sleep(j->io, 1), 0);
  atomic_store(&g_met, 2);
}
static void leaves_own(fjob *j) {
  uint64_t had = OWN_OF(0, own_plain), counted = OWN_OF(2, own_counted), tid = this_tid();
  unsigned freezes = t_freezes;
  for (int i = 0; i < 3; i++) {
    seen s = {.io = j->io, .again = i};
    go_outside(i == 2 ? groups_there : sees_own, &s);
    CHECK(s.v[0] == had && s.v[2] == counted && s.at != this_thread() && s.tid == tid && this_tid() == tid);
    IS(s.here, !i); /* what was missing is made there, and holds up nobody here */
    CHECK(same_own(&s));
    if (j->nth && i < 2) IS(t_freezes - freezes, g_cores > 1 ? 0u : 2u + (unsigned)i); /* what it runs each time, and what is counted once */
    if (i == 2) CHECK(OWN_OF(3, own_plain) == s.v[3]);
    IS(pion_aio_sleep(j->io, 0), 0);
  }
  j->got = (int64_t)had;
}
static void meets_outside(fjob *j) {
  seen s = {.io = j->io};
  go_outside(own_met_there, &s);
  CHECK(OWN_OF(4, own_plain) == s.v[0]);
}
/* With no thread left it runs right here. */
static void stays_inside(fjob *j) {
  uint64_t tid = this_tid();
  seen s = {.io = j->io};
  do { /* some other thread may have begun just then, and this one not be the one that fails */
    no_hands();
    pion_aio_test_no_thread();
    go_outside(sees_own, &s);
    CHECK(s.tid == tid && this_tid() == tid && same_own(&s));
  } while (s.at != this_thread());
}
static void test_own_outside(int64_t io) {
  fjob j[8];
  for (int n = 1; n <= 8; n += 7) {
    int64_t gone = atomic_load(&g_own_gone);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < n; i++) { j[i] = (fjob){.f = leaves_own, .io = io, .nth = n == 1}; fgo(&j[i]); }
    pion_aio_group_exit();
    for (int i = 0; i < n; i++) for (int k = 0; k < i; k++) CHECK(j[i].got != j[k].got);
    IS(atomic_load(&g_own_gone) - gone, n * (1 + 4 * 2)); /* the one of each, and two of each task of its group */
  }
  atomic_store(&g_met, 0);
  IS(pion_aio_group_enter(io), 0);
  j[0] = (fjob){.f = meets_outside, .io = io};
  j[1] = (fjob){.f = meets_it, .io = io};
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  j[0].f = stays_inside;
  IS(pion_aio_group_enter(io), 0);
  fgo(&j[0]);
  pion_aio_group_exit();
}
/* What runs for the body of a group sees the values of that one's thread, who is asked for each once in a call. */
static void test_own_body(int64_t io) {
  uint64_t had = OWN_OF(0, own_plain);
  int64_t gone = atomic_load(&g_own_gone);
  IS(pion_aio_group_enter(io), 0);
  fjob j = {.f = meets_it, .io = io};
  atomic_store(&g_met, 0);
  fgo(&j);
  for (int i = 0; i < 3; i++) {
    seen s = {.io = io, .again = i};
    int32_t asked = t_values.asked, here = t_own_here;
    go_outside(i == 2 ? groups_there : sees_own, &s);
    IS(t_values.asked - asked, i == 2 ? 4 : 3);
    CHECK(s.v[0] == had && s.at != this_thread() && !s.tid && !this_tid() && same_own(&s));
    IS(s.here, 0);
    IS(t_own_here - here, !i);
  }
  atomic_store(&g_met, 1);
  pion_aio_group_exit();
  IS(atomic_load(&g_own_gone) - gone, 4 * 2);
  values_go();
  IS(atomic_load(&g_own_gone) - gone, 4 * 2 + 1);
}

/* ---- What ends the program, as with threads ---- */
#if !defined(__SANITIZE_THREAD__) && !defined(_WIN32)
static uint64_t own_itself(void) { return OWN_OF(6, own_itself) + 1; }
static void needs_itself(fjob *j) { (void)j; own_itself(); }
static void asks_as_it_goes(void *p) { (void)p; OWN_OF(0, own_plain); }
static uint64_t own_late(void) { return (uint64_t)(uintptr_t)pion_alloc(8, 4, asks_as_it_goes); }
static void goes_late(fjob *j) { (void)j; OWN_OF(0, own_plain); OWN_OF(8, own_late); }
static void there_too(void *p) { (void)p; own_itself(); }
static void needs_itself_there(fjob *j) { seen s = {.io = j->io}; go_outside(there_too, &s); }
static void (*g_own_ends)(fjob *j);
static void ends_in_a_task(void) {
  fjob j = {.f = g_own_ends, .io = pion_aio_open(PION_AIO_FIBERS, 100)};
  if (pion_aio_group_enter(j.io)) return;
  fgo(&j);
  pion_aio_group_exit();
}
static void test_own_ends(void) {
  void (*const how[])(fjob *) = {needs_itself, goes_late, needs_itself_there};
  for (int i = 0; i < 3; i++) { g_own_ends = how[i]; ends_with(ends_in_a_task, "#thread_local reentry"); }
}
#else
static void test_own_ends(void) {}
#endif
