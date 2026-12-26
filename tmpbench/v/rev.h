/* The review of #389: what its own tests do not go through. Part of the test program, before `main`. */
static int rev_env(const char *name, int otherwise) { const char *s = getenv(name); return s ? atoi(s) : otherwise; }
static int64_t rev_thing(int64_t v) { /* a counted object that knows its value */
  int64_t *o = pion_alloc(32, 4, thing_gone);
  g_things++;
  o[0] = v;
  return (int64_t)(uintptr_t)o;
}
static int64_t rev_open(int64_t v, int objects) {
  if (!objects) return v;
  int64_t in = *(int64_t *)(uintptr_t)v;
  let_go(v);
  return in;
}
/* `Io::take` and `Io::put` of src/aio.pion, line by line. 1: done, 0: closed, below 0: why not */
static int64_t rev_take(int64_t io, chan *c, int64_t *v) {
  int64_t ms = pion_aio_doze(io);
  if (ms > 50) {
    if (__wrap_pion_chan_recv(c, v)) return 1;
    ms = 0;
  }
  for (;;) {
    if (ms < 0) return ms;
    int32_t r = __wrap_pion_chan_recv_timeout(c, ms > 50 ? 0 : ms, v);
    if (r >= 0) return r;
    ms = pion_aio_doze(io);
    if (ms > 50 && __wrap_pion_chan_recv(c, v)) return 1;
  }
}
static int64_t rev_put(int64_t io, chan *c, int64_t v) {
  int64_t ms = pion_aio_doze(io);
  if (ms > 50) {
    if (__wrap_pion_chan_send(c, v)) return 1;
    ms = 0;
  }
  for (;;) {
    if (ms < 0) return ms;
    int32_t r = __wrap_pion_chan_try_send(c, v);
    if (r >= 0) return r;
    if (ms > 0 && ms <= 50) { int32_t e = pion_aio_sleep(io, 1); if (e) return e; }
    ms = pion_aio_doze(io);
    if (ms > 50 && __wrap_pion_chan_send(c, v)) return 1;
  }
}

/* ---- 1. One task that has the channel for itself (or loses it on the way), against a list ---- */
static const int REV_SIZES[] = {1, 2, 3, 15, 16, 17, 31, 32, 33, 64, 0};
enum { REV_NSIZES = 11 };
typedef struct { chan *c; int64_t v; int what, objects; } rev_other;
static void *rev_visits(void *p) { /* another thread, which takes the channel away from its owner */
  rev_other *o = p;
  if (o->what) { IS(__wrap_pion_chan_try_send(o->c, o->v), 1); if (o->objects) let_go(o->v); }
  else o->what = __wrap_pion_chan_recv_timeout(o->c, 0, &o->v);
  return NULL;
}
static void rev_model(fjob *j) {
  unsigned x = (unsigned)j->a * 2654435761u | 1;
  int64_t list[256], next = 1;
  for (int round = 0; round < j->limit; round++) {
    int most = REV_SIZES[any(&x, REV_NSIZES)], objects = any(&x, 3) == 0, head = 0, n = 0, closed = 0, visits = any(&x, 3) == 0;
    int cap = most ? most : 1 + (int)any(&x, 100), up = 1; /* it swings between just full and just empty */
    chan *c = __wrap_pion_chan_new(most, objects);
    parray into = {.stride = 8, .objects = 0};
    for (int step = 0; step < 400; step++) {
      if (n >= cap) up = 0;
      if (!n) up = 1;
      int bring = any(&x, 8) ? up : !up, how = (int)any(&x, 10);
      int64_t v = -1, r;
      if (visits && any(&x, 60) == 0) {
        rev_other o = {.c = c, .objects = objects, .what = bring && !closed && !(most && n == most)};
        pthread_t t;
        if (o.what) { o.v = objects ? rev_thing(next) : next; list[(head + n++) % 256] = next++; }
        int brings = o.what;
        CHECK(!pthread_create(&t, NULL, rev_visits, &o) && !pthread_join(t, NULL));
        if (!brings) {
          IS(o.what, n ? 1 : closed ? 0 : -1);
          if (n) { IS(rev_open(o.v, objects), list[head]); head = (head + 1) % 256; n--; }
        }
        continue;
      }
      if (!closed && any(&x, 900) == 0) { __wrap_pion_chan_close(c); closed = 1; }
      if (bring) {
        int full = most && n == most, want = closed ? 0 : full ? -1 : 1;
        if (n == 255) continue;
        int64_t o = objects ? rev_thing(next) : next;
        if (want < 0 || how < 2) r = __wrap_pion_chan_try_send(c, o);
        else if (how < 6) r = rev_put(j->io, c, o);
        else r = __wrap_pion_chan_send(c, o);
        IS(r, want);
        if (objects) let_go(o);
        if (r > 0) list[(head + n++) % 256] = next;
        next++;
      } else {
        int want = n ? 1 : closed ? 0 : -1;
        if (how == 0) {
          int most_now = 1 + (int)any(&x, 40), all = n < most_now ? n : most_now;
          into.len = 0;
          IS(__wrap_pion_chan_try_drain(c, &into, most_now), n ? all : -closed);
          for (int i = 0; i < all; i++, head = (head + 1) % 256, n--) IS(rev_open(((int64_t *)into.data)[i], objects), list[head]);
          continue;
        }
        if (want < 0 || how < 3) r = __wrap_pion_chan_recv_timeout(c, 0, &v);
        else if (how < 7) r = rev_take(j->io, c, &v);
        else r = __wrap_pion_chan_recv(c, &v);
        IS(r, want);
        if (r > 0) { IS(rev_open(v, objects), list[head]); head = (head + 1) % 256; n--; }
      }
    }
    free(into.data);
    pion_rc_dec(c); /* what is left goes with it */
    IS(g_things, 0);
  }
  j->got = 1;
}
static void test_rev_model(int64_t io) {
  int64_t until = now_us() + rev_env("REV_MS", 1500) * 1000;
  int rounds = 0;
  for (int seed = rev_env("REV_SEED", 1); now_us() < until; seed++, rounds += 40) {
    fjob j = {.f = rev_model, .io = io, .a = seed, .limit = 40};
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    IS(j.got, 1);
  }
  printf("  model: %d channels\n", rounds);
}

/* ---- 2. Everybody at once ---- */
enum { REV_MOST = 24, REV_EACH = 400 };
static struct {
  chan *c;
  int objects, senders, each;
  _Atomic char ok[REV_MOST][REV_EACH], got[REV_MOST][REV_EACH];
  _Atomic int64_t canceled, refused, timed;
  int ends;
} g_mix;
typedef struct { fjob j; int id, sends, task; unsigned x; int64_t last[REV_MOST]; } rev_one;
static void rev_arrived(rev_one *me, int64_t v) {
  v = rev_open(v, g_mix.objects);
  int64_t from = v >> 20, n = v & 0xfffff;
  CHECK(from >= 0 && from < g_mix.senders && n < g_mix.each);
  IS(atomic_fetch_add(&g_mix.got[from][n], 1), 0);          /* never twice */
  CHECK(n + 1 > me->last[from]);                            /* and in their order */
  me->last[from] = n + 1;
}
static void rev_sends(rev_one *me) {
  int64_t io = me->j.io;
  for (int n = 0; n < g_mix.each; n++) {
    int64_t v = (int64_t)me->id << 20 | n, r;
    if (g_mix.objects) v = rev_thing(v);
    unsigned how = any(&me->x, 16);
    if (how < 9 && me->task) r = rev_put(io, g_mix.c, v);
    else if (how < 13) r = __wrap_pion_chan_send(g_mix.c, v);
    else while ((r = __wrap_pion_chan_try_send(g_mix.c, v)) < 0) if (!me->task) sched_yield();
    if (r > 0) atomic_store(&g_mix.ok[me->id][n], 1);
    else if (r == PION_AIO_E_CLOSED) CHECK(g_mix.ends);
    else if (r < 0) { IS(r, PION_AIO_E_CANCELED); g_mix.canceled++; }
    if (g_mix.objects) let_go(v);
    if (r == PION_AIO_E_CLOSED) return;
    if (!r) { g_mix.refused++; return; }
    if (any(&me->x, 64) == 0) { if (me->task) (void)pion_aio_check(io); else sched_yield(); }
  }
}
static void rev_takes(rev_one *me) {
  int64_t io = me->j.io, v, r;
  parray into = {.stride = 8};
  for (;;) {
    unsigned how = any(&me->x, 16);
    if (how < 8 && me->task) r = rev_take(io, g_mix.c, &v);
    else if (how < 11) r = __wrap_pion_chan_recv(g_mix.c, &v);
    else if (how < 14) { r = __wrap_pion_chan_recv_timeout(g_mix.c, any(&me->x, 3), &v); if (r < 0) { g_mix.timed++; continue; } }
    else {
      into.len = 0;
      r = __wrap_pion_chan_try_drain(g_mix.c, &into, 1 + any(&me->x, 20));
      for (int64_t i = 0; i < into.len; i++) rev_arrived(me, ((int64_t *)into.data)[i]);
      if (r < 0) break;
      if (!r && !me->task) sched_yield();
      continue;
    }
    if (r == PION_AIO_E_CLOSED) { CHECK(g_mix.ends); break; }
    if (r < 0) { IS(r, PION_AIO_E_CANCELED); g_mix.canceled++; continue; }
    if (!r) break;
    rev_arrived(me, v);
  }
  free(into.data);
}
static void rev_does(rev_one *me) { if (me->sends) rev_sends(me); else rev_takes(me); }
static void rev_task(fjob *j) { rev_does((rev_one *)j); j->got = 1; }
typedef struct { rev_one *all; int from, to, tasks, wait_us; int64_t io; } rev_place;
static void *rev_thread(void *p) {
  rev_place *a = p;
  for (int64_t end = now_us() + a->wait_us; now_us() < end;) {}
  if (!a->tasks) { rev_does(&a->all[a->from]); return NULL; }
  int in = !pion_aio_group_enter(a->io);
  CHECK(in || g_mix.ends);
  for (int i = a->from; i < a->to; i++) {
    fjob *j = &a->all[i].j;
    if (in) fbegin(j->io, j, fjob_run);
    if (!in || j->id <= 0) { CHECK(g_mix.ends); j->got = 1; }
  }
  if (in) pion_aio_group_exit();
  return NULL;
}
typedef struct { rev_one *all; int n; unsigned x; _Atomic int over; int closes; } rev_wreck;
static void *rev_wrecks(void *p) { /* cancels them one by one at any moment, and may close the channel */
  rev_wreck *w = p;
  for (int i = 0; i < w->n; i++) {
    rev_one *o = &w->all[any(&w->x, (unsigned)w->n)];
    for (int64_t end = now_us() + any(&w->x, 60); now_us() < end;) {}
    if (o->task && o->j.id > 0) pion_aio_task_cancel(o->j.id);
  }
  if (w->closes) __wrap_pion_chan_close(g_mix.c);
  return NULL;
}
static void *rev_shuts(void *p) {
  rev_place *a = p;
  for (int64_t end = now_us() + a->wait_us; now_us() < end;) {}
  IS(pion_aio_shutdown(a->io), 0);
  return NULL;
}
static int64_t rev_mix(int64_t io, unsigned seed) {
  static rev_one all[2 * REV_MOST];
  unsigned x = seed * 2654435761u | 1;
  int most = REV_SIZES[any(&x, REV_NSIZES)], n = 0, places = 0, senders = 0, sum = 0;
  rev_place at[2 * REV_MOST];
  pthread_t t[2 * REV_MOST], w, sh;
  memset((void *)&g_mix, 0, sizeof g_mix);
  if ((g_mix.ends = any(&x, 5) == 0)) CHECK((io = pion_aio_open(PION_AIO_FIBERS, 64)) > 0);
  rev_place shut = {.io = io, .wait_us = (int)any(&x, 900)};
  g_mix.objects = any(&x, 4) == 0;
  g_mix.each = 20 + (int)any(&x, REV_EACH - 20);
  g_mix.c = __wrap_pion_chan_new(most, g_mix.objects);
  int threads = 1 + (int)any(&x, 4);
  for (int i = 0; i < threads; i++) {
    int tasks = i == 0 || any(&x, 3), here = tasks ? 1 + (int)any(&x, 5) : 1;
    at[places] = (rev_place){.all = all, .from = n, .to = n + here, .tasks = tasks, .wait_us = i ? (int)any(&x, 300) : 0, .io = io};
    for (int k = 0; k < here; k++, n++) {
      int sends = n == 0 ? 1 : n == 1 ? 0 : (int)any(&x, 2);
      all[n] = (rev_one){.j = {.f = rev_task, .io = io}, .sends = sends, .task = tasks, .x = any(&x, 1u << 30) | 1};
      if (sends) all[n].id = senders++;
    }
    places++;
  }
  if (n == 1) { /* a taker of its own thread */
    all[1] = (rev_one){.j = {.f = rev_task, .io = io}, .x = 77};
    at[places++] = (rev_place){.all = all, .from = 1, .to = 2, .io = io, .wait_us = (int)any(&x, 300)};
    n = 2;
  }
  g_mix.senders = senders;
  for (int i = 0; i < places; i++) CHECK(!pthread_create(&t[i], NULL, rev_thread, &at[i]));
  rev_wreck wr = {.all = all, .n = n, .x = any(&x, 1u << 30) | 1, .closes = g_mix.ends || any(&x, 3) == 0};
  int wrecks = g_mix.ends || any(&x, 4) > 0;
  if (wrecks) CHECK(!pthread_create(&w, NULL, rev_wrecks, &wr));
  if (g_mix.ends) CHECK(!pthread_create(&sh, NULL, rev_shuts, &shut));
  /* the senders that are threads of their own, and tasks: once nobody sends any more the channel closes */
  for (;;) { /* a place may hold both kinds, so what is acknowledged or refused says when they are through */
    int over = 1;
    for (int i = 0; i < n; i++) if (all[i].sends) {
      int d = 0;
      if (all[i].task) d = atomic_load(&all[i].j.got) != 0;
      else for (int p = 0; p < places; p++) if (!at[p].tasks && at[p].from == i) { pthread_join(t[p], NULL); at[p].from = -1; }
      if (all[i].task && !d) over = 0;
    }
    if (over) break;
    usleep(20);
  }
  __wrap_pion_chan_close(g_mix.c);
  for (int p = 0; p < places; p++) if (at[p].from >= 0) CHECK(!pthread_join(t[p], NULL));
  if (wrecks) CHECK(!pthread_join(w, NULL));
  if (g_mix.ends) CHECK(!pthread_join(sh, NULL));
  int64_t v;
  rev_one rest = {.id = 0};
  if (g_mix.ends) while (__wrap_pion_chan_recv_timeout(g_mix.c, 0, &v) > 0) rev_arrived(&rest, v);
  IS(__wrap_pion_chan_recv_timeout(g_mix.c, 0, &v), 0); /* the takers took all there was */
  for (int s = 0; s < senders; s++) for (int k = 0; k < g_mix.each; k++) {
    if (g_mix.ok[s][k] != g_mix.got[s][k]) fprintf(stderr, "seed %u: value %d of sender %d: acknowledged %d, arrived %d\n", seed, k, s, g_mix.ok[s][k], g_mix.got[s][k]);
    IS(g_mix.got[s][k], g_mix.ok[s][k]);
    sum += g_mix.ok[s][k];
  }
  pion_rc_dec(g_mix.c);
  IS(g_things, 0);
  return sum;
}
static void test_rev_mix(int64_t io) {
  int64_t until = now_us() + rev_env("REV_MS", 1500) * 1000, sum = 0, canceled = 0, refused = 0, timed = 0;
  int rounds = 0;
  for (unsigned seed = (unsigned)rev_env("REV_SEED", 1); now_us() < until; seed++, rounds++) {
    atomic_store(&g_until, now_us() + 20000000);
    sum += rev_mix(io, seed);
    canceled += g_mix.canceled; refused += g_mix.refused; timed += g_mix.timed;
  }
  printf("  mix [%d cores]: %d channels, %lld values, %lld canceled, %lld refused, %lld timed out\n", g_cores, rounds, (long long)sum, (long long)canceled, (long long)refused, (long long)timed);
}

/* ---- 3. One thing at each point of a wait ---- */
enum { REV_CANCEL, REV_CLOSE, REV_VALUE, REV_ALL };
static struct { int point, nth, what, sends; _Atomic int here, hits, done; chan *c; _Atomic int64_t id; int moved, joins; pthread_t t; } g_pt;
static void *rev_acts(void *p) {
  int64_t v = 7;
  if (g_pt.what == REV_CANCEL || g_pt.what == REV_ALL) pion_aio_task_cancel(g_pt.id);
  if (g_pt.what == REV_VALUE || g_pt.what == REV_ALL) g_pt.moved = g_pt.sends ? __wrap_pion_chan_recv_timeout(g_pt.c, 0, &v) : __wrap_pion_chan_try_send(g_pt.c, v);
  if (g_pt.what == REV_CLOSE || g_pt.what == REV_ALL) __wrap_pion_chan_close(g_pt.c);
  return p;
}
static _Thread_local int t_rev_inside;
static void rev_point(int32_t at) {
  if (at == 5) g_parks++;
  if (at != g_pt.point || t_rev_inside || !g_pt.here) return;
  if (atomic_fetch_add(&g_pt.hits, 1) != g_pt.nth) return;
  CHECK(!pthread_create(&g_pt.t, NULL, rev_acts, NULL));
  if (at == 10 && g_pt.what != REV_CANCEL) { /* with the lock: it can only be waited for behind it, and stands at the door */
    g_pt.joins = 1;
    for (int64_t end = now_us() + 60; now_us() < end;) {}
  } else CHECK(!pthread_join(g_pt.t, NULL));
  atomic_store(&g_pt.done, 1);
}
static void rev_at_point(fjob *j) {
  int64_t v = 9, r;
  while (!g_pt.id) IS(pion_aio_check(j->io), 0);
  g_pt.here = 1;
  if (j->a == 0) r = j->limit ? rev_put(j->io, j->in, v) : rev_take(j->io, j->in, &v);
  else if (j->a == 1) r = j->limit ? __wrap_pion_chan_send(j->in, v) : __wrap_pion_chan_recv(j->in, &v);
  else r = j->limit ? __wrap_pion_chan_try_send(j->in, v) : __wrap_pion_chan_recv_timeout(j->in, 2, &v);
  g_pt.here = 0;
  j->nth = (int32_t)r;
  atomic_store(&g_pt.done, 2);
  int64_t from = now_us();
  int32_t e = pion_aio_sleep(j->io, 2); /* nothing of that wait ends the next one */
  if (!e) CHECK(now_us() - from >= 2000);
  j->got = 1;
}
/* `first` ends the wait after a moment, if nothing did before: a value, a cancel or a close. At the point (there may be none
 * for that call) comes `what`. */
static void test_rev_points(int64_t io) {
  static const int points[] = {1, 3, 5, 6, 9, 10};
  int hit = 0, all = 0, by[6][3][6] = {{{0}}}, wants = rev_env("REV_WAY", -1);
  for (int p = 0; p < 6; p++) for (int nth = 0; nth < 3; nth++) for (int what = 0; what <= REV_ALL; what++)
    for (int first = REV_CANCEL; first <= REV_VALUE; first++) for (int way = 0; way < 6; way++) {
      int sends = way & 1, how = way / 2;
      if ((first == REV_CANCEL && how) || (wants >= 0 && way != wants)) continue; /* the ordinary calls are deaf to it */
      atomic_store(&g_until, now_us() + 20000000);
      chan *c = CHAN(1);
      fjob j = {.f = rev_at_point, .io = io, .in = c, .a = how, .limit = sends};
      int64_t v;
      g_pt.point = points[p]; g_pt.nth = nth; g_pt.what = what; g_pt.sends = sends; g_pt.c = c; g_pt.hits = g_pt.done = 0; g_pt.moved = -1; g_pt.joins = g_pt.here = 0; g_pt.id = 0;
      IS(pion_aio_group_enter(io), 0);
      IS(__wrap_pion_chan_send(c, 11), 1); /* full; by the task's own thread where there is one: it stays the owner */
      if (!sends) IS(__wrap_pion_chan_recv(c, &v), 1);
      pion_aio_test_gap(rev_point);
      fgo(&j);
      g_pt.id = j.id;
      int64_t end = now_us() + 400;
      int brought = 0, ended = 0;
      while (!j.got) {
        IS(pion_aio_sleep(io, 0), 0);
        int64_t now = now_us(); /* once: this thread may be stopped between two looks at the clock */
        if (!g_pt.here && !g_pt.done) end = now + 400;
        if (now > end && !ended && atomic_load(&g_pt.done) != 2) {
          ended = 1;
          t_rev_inside = 1;
          if (first == REV_CANCEL) pion_aio_task_cancel(j.id);
          else if (first == REV_CLOSE) __wrap_pion_chan_close(c);
          else brought = (sends ? __wrap_pion_chan_recv_timeout(c, 0, &v) : __wrap_pion_chan_try_send(c, 8)) > 0;
          t_rev_inside = 0;
        }
      }
      pion_aio_group_exit();
      pion_aio_test_gap(NULL);
      if (g_pt.joins) CHECK(!pthread_join(g_pt.t, NULL));
      int acted = g_pt.hits > g_pt.nth, r = j.nth, left = 0;
      hit += acted;
      if (acted) by[p][nth][way]++;
      all++;
      while (__wrap_pion_chan_recv_timeout(c, 0, &v) > 0) left++;
      /* what went in and what came out, and who may answer what */
      int closes = (ended && first == REV_CLOSE) || (acted && (what == REV_CLOSE || what == REV_ALL));
      int cancels = (ended && first == REV_CANCEL) || (acted && (what == REV_CANCEL || what == REV_ALL));
      int in = sends + (sends && r > 0) + (!sends && acted && g_pt.moved > 0) + (!sends && brought);
      int out = (!sends && r > 0) + (sends && acted && g_pt.moved > 0) + (sends && brought) + left;
      int bad = in != out || (r == 0 && !closes) || (r < -1 && !(cancels && !how)) || (r == -1 && how != 2);
      if (bad) fprintf(stderr, "point %d hit %d what %d first %d way %d: answer %d, in %d, out %d, moved %d, brought %d, acted %d\n", points[p], nth + 1, what, first, way, r, in, out, g_pt.moved, brought, acted);
      CHECK(!bad);
      pion_rc_dec(c);
    }
  printf("  points [%d cores]: %d of %d hit\n", g_cores, hit, all);
  if (getenv("REV_TABLE")) for (int p = 0; p < 6; p++) for (int nth = 0; nth < 3; nth++) {
    printf("    point %2d, hit %d:", points[p], nth + 1);
    for (int way = 0; way < 6; way++) printf(" %s %d", (const char *[]){"take", "put", "recv", "send", "recv_timeout", "try_send"}[way], by[p][nth][way]);
    printf("\n");
  }
}

/* ---- 4. How long the others of a thread wait for one that never does ---- */
static struct { _Atomic int64_t calls, most, turns, last; _Atomic int over; } g_long;
static void rev_never_waits(fjob *j) {
  chan *c = CHAN(j->limit);
  int64_t v;
  for (int i = 0; i < 20000; i++) {
    IS(rev_put(j->io, c, i), 1);
    g_long.calls++;
    IS(rev_take(j->io, c, &v), 1);
    g_long.calls++;
    IS(v, i);
  }
  g_long.over++;
  pion_rc_dec(c);
}
static void rev_waits_turn(fjob *j) {
  while (g_long.over < j->limit) {
    int64_t was = g_long.calls;
    IS(pion_aio_check(j->io), 0);
    int64_t now = g_long.calls - was;
    if (now > g_long.most) g_long.most = now;
    g_long.turns++;
  }
}
static void test_rev_turns(int64_t io) {
  for (int many = 1; many <= 4; many *= 2) {
    fjob a[4], b = {.f = rev_waits_turn, .io = io, .limit = many};
    memset((void *)&g_long, 0, sizeof g_long);
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < many; i++) { a[i] = (fjob){.f = rev_never_waits, .io = io, .limit = i & 1 ? 1 : 64}; fgo(&a[i]); }
    fgo(&b);
    pion_aio_group_exit();
    printf("  %d that never wait: %lld turns for the other one, at most %lld calls between two\n", many, (long long)g_long.turns, (long long)g_long.most);
    CHECK(g_long.most <= 128 * many);
  }
}
/* ---- 5. How often one that has just waited for something else goes behind all others once more ---- */
static struct { int64_t steps; int64_t calls, again, waits; chan *c; _Atomic int over; } g_extra;
static void rev_waits_and_puts(fjob *j) {
  for (int i = 0; i < 1280; i++) {
    int64_t was = g_extra.steps;
    IS(pion_aio_sleep(j->io, j->limit), 0); /* a wait that is none for a channel; 0 ms: it lets the others go first */
    if (g_extra.steps != was) g_extra.waits++;
    was = ++g_extra.steps;
    IS(rev_put(j->io, g_extra.c, i), 1);
    g_extra.calls++;
    if (g_extra.steps != was) g_extra.again++; /* others were there in the middle of a call that had room */
  }
  g_extra.over++;
}
static void test_rev_extra(int64_t io) {
  memset((void *)&g_extra, 0, sizeof g_extra);
  g_extra.c = CHAN(0);
  fjob a[50], *all = a;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 50; i++) { all[i] = (fjob){.f = rev_waits_and_puts, .io = io}; fgo(&all[i]); }
  pion_aio_group_exit();
  printf("  50 tasks, a wait before each put: %lld puts, %lld times others had been on in between, %lld puts went behind the others once more\n", (long long)g_extra.calls, (long long)g_extra.waits, (long long)g_extra.again);
  pion_rc_dec(g_extra.c);
}
/* ---- 6. Where the room ends: a task of the owner and another thread at one moment, the channel just full or just empty ---- */
enum { EDGE_PUT, EDGE_TAKE, EDGE_DRAIN, EDGE_CANCEL, EDGE_CLOSE, EDGE_KINDS };
typedef struct { chan *c; int kind, n, wait, plain; unsigned x; int64_t base, io, id; _Atomic int *go; int nput, ngot; int64_t got[80]; } rev_edge;
static void rev_edge_does(rev_edge *e) {
  parray into = {.stride = 8};
  int64_t v;
  for (volatile int i = 0; i < e->wait; i++) {}
  for (int i = 0; i < e->n; i++) {
    int64_t r;
    int soft = !e->plain && any(&e->x, 4);
    if (e->kind == EDGE_PUT) {
      if (soft) r = rev_put(e->io, e->c, e->base + i);
      else if (any(&e->x, 3)) r = __wrap_pion_chan_send(e->c, e->base + i);
      else r = __wrap_pion_chan_try_send(e->c, e->base + i);
      if (r > 0) e->nput |= 1 << i;
    } else if (e->kind == EDGE_TAKE) {
      if (soft) r = rev_take(e->io, e->c, &v);
      else if (any(&e->x, 3)) r = __wrap_pion_chan_recv(e->c, &v);
      else r = __wrap_pion_chan_recv_timeout(e->c, 0, &v);
      if (r > 0) e->got[e->ngot++] = v;
    } else if (e->kind == EDGE_DRAIN) {
      into.len = 0;
      r = __wrap_pion_chan_try_drain(e->c, &into, 1 + any(&e->x, 20));
      for (int64_t k = 0; k < into.len; k++) e->got[e->ngot++] = ((int64_t *)into.data)[k];
      if (e->ngot > 50) break;
    }
  }
  if (e->kind == EDGE_CANCEL) pion_aio_task_cancel(e->id);
  if (e->kind == EDGE_CLOSE) __wrap_pion_chan_close(e->c);
  free(into.data);
}
static void rev_edge_task(fjob *j) {
  rev_edge *e = j->in;
  atomic_store(e->go, 1);
  rev_edge_does(e);
  j->got = 1;
}
static void *rev_edge_thread(void *p) {
  rev_edge *e = p;
  while (!atomic_load(e->go)) {}
  rev_edge_does(e);
  return NULL;
}
static void test_rev_edges(int64_t io) {
  static const int sizes[] = {16, 17, 32, 33, 64, 0}, fills[] = {0, 1, 14, 15, 16, 17, 30, 31, 32, 33, 47, 48, 63, 64};
  int64_t until = now_us() + rev_env("REV_MS", 1500) * 1000, v;
  int rounds = 0, grown = 0, waited = 0;
  unsigned x = (unsigned)rev_env("REV_SEED", 1) * 2654435761u | 1;
  while (now_us() < until) {
    atomic_store(&g_until, now_us() + 20000000);
    int most = sizes[any(&x, 6)], fill = fills[any(&x, 14)], turned = (int)any(&x, 33), n = 0;
    if (most && fill > most) fill = most;
    chan *c = CHAN(most);
    _Atomic int go = 0;
    IS(pion_aio_group_enter(io), 0);
    for (int i = 0; i < turned; i++) { IS(__wrap_pion_chan_send(c, 0), 1); IS(__wrap_pion_chan_recv(c, &v), 1); }
    for (int i = 0; i < fill; i++) IS(__wrap_pion_chan_send(c, 1000 + i), 1);
    rev_edge a = {.c = c, .kind = (int)any(&x, 2), .n = 1 + (int)any(&x, 5), .base = 2000, .io = io, .go = &go, .x = any(&x, 1u << 30) | 1, .wait = (int)any(&x, 200)};
    rev_edge b = {.c = c, .kind = (int)any(&x, EDGE_KINDS), .n = 1 + (int)any(&x, 5), .base = 3000, .io = io, .go = &go, .x = any(&x, 1u << 30) | 1, .wait = (int)any(&x, 400), .plain = 1};
    if (b.kind >= EDGE_CANCEL) b.n = 0;
    fjob j = {.f = rev_edge_task, .io = io, .in = &a};
    fbegin(io, &j, fjob_run);
    b.id = j.id;
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, rev_edge_thread, &b));
    for (int64_t end = now_us() + any(&x, 200); now_us() < end;) IS(pion_aio_sleep(io, 0), 0);
    while (!atomic_load(&go)) IS(pion_aio_sleep(io, 0), 0);
    if (!j.got) waited++;
    __wrap_pion_chan_close(c);
    CHECK(!pthread_join(t, NULL)); /* closed, so nobody waits for anybody */
    pion_aio_group_exit();
    IS(j.got, 1);
    char seen[3][80] = {{0}};
    int64_t last[3][3] = {{-1, -1, -1}, {-1, -1, -1}, {-1, -1, -1}};
#define REV_SEEN(who, w) do { int from = (int)((w) / 1000) - 1, k = (int)((w) % 1000); CHECK(from >= 0 && from < 3 && k < 80); IS(seen[from][k], 0); seen[from][k] = 1; CHECK(k > last[who][from]); last[who][from] = k; n++; } while (0)
    for (int i = 0; i < a.ngot; i++) REV_SEEN(0, a.got[i]);
    for (int i = 0; i < b.ngot; i++) REV_SEEN(1, b.got[i]);
    while (__wrap_pion_chan_recv_timeout(c, 0, &v) > 0) REV_SEEN(2, v);
    for (int i = 0; i < fill; i++) IS(seen[0][i], 1);
    for (int i = 0; i < 5; i++) { IS(seen[1][i], a.nput >> i & 1); IS(seen[2][i], b.nput >> i & 1); }
    grown += fill + __builtin_popcount((unsigned)(a.nput | b.nput)) > 16;
    pion_rc_dec(c);
    rounds++;
  }
  printf("  edges [%d cores]: %d channels, %d of them grown, %d closed under one that was still at it\n", g_cores, rounds, grown, waited);
}
static int rev_main(void) {
  pion_aio_test_skip_slots(65530);
  const char *what = getenv("REV");
  g_mode = PION_AIO_FIBERS;
  g_name = "review";
  for (int cores = 1; cores <= 4; cores *= 2) {
    if (rev_env("REV_CORES", cores) != cores) continue;
    g_cores = cores;
    int64_t io = pion_aio_open(PION_AIO_FIBERS, 1000);
    CHECK(io > 0);
    printf("%d cores\n", cores);
    if (strchr(what, 'm')) RUN(test_rev_model(io));
    if (strchr(what, 'p')) RUN(test_rev_points(io));
    if (strchr(what, 'x')) RUN(test_rev_mix(io));
    if (strchr(what, 't') && cores == 1) RUN(test_rev_turns(io));
    if (strchr(what, 'e') && cores == 1) RUN(test_rev_extra(io));
    if (strchr(what, 'g')) RUN(test_rev_edges(io));
    IS(pion_aio_test_owned(), 0);
    IS(pion_aio_shutdown(io), 0);
  }
  IS(pion_aio_test_missed(), 0);
  g_cores = 1;
  printf("review: all passed\n");
  return 0;
}
