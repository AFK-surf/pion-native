/* A task that has a group of another `Io` open (`sched.outer`). A part of `pion_aio_fiber_test.h`.
 *
 * It has a thread of its own, or keeps one to itself, and whenever it waits there the tasks of that group go on. It is none of them, so whoever looks through these for one that was
 * canceled does not come by it. What it waits for ends all the same, and says so once. And what is its own, as its `#thread_local` values are, stays that there. */
enum { FOR_TIME, FOR_A_CLIENT, FOR_BYTES, FOR_ROOM, FOR_A_PACKET, FOR_VALUE, FOR_PLACE, FOR_A_BATCH, FOR_ALL };
/* Who ends that: a task of that group, which with one core is its own thread in the middle of the wait; another thread, a moment later or when it is just about to wait; the same while it asks the
 * system for what it waits for, and hears there of what others told it (never with io_uring or epoll); and the end of its own `Io`, for one, too, that was told of a cancel before (AFTER_ONE): that one
 * has no other to come. LEFT_IT: another thread again, once it has left the group. */
enum { BY_A_TASK, BY_A_THREAD, JUST_BEFORE, AS_IT_ASKS, BY_ITS_END, AFTER_ONE, LEFT_IT };
enum { FAR_OFF = 3600000 }; /* one that is only seen once the time is over is told that it was canceled, too */
static struct { int64_t io; int what, how; fjob one, more; pthread_t t; _Atomic int over; } g_abroad;
/* Whether that can be, in what it waits for. With `Threads` its thread sleeps in `wait` of a batch by itself, and none of the group goes on; on Windows another one does so for it. */
static int can_end_so(int32_t mode, int what, int how) {
  const int channel = what == FOR_VALUE || what == FOR_PLACE;
#ifdef _WIN32
  const int elsewhere = what == FOR_A_BATCH;
#else
  const int elsewhere = what == FOR_A_BATCH && mode == PION_AIO_THREADS;
#endif
  switch (how) {
    case BY_A_TASK: return !(what == FOR_A_BATCH && mode == PION_AIO_THREADS);
    case JUST_BEFORE: return !elsewhere && what != FOR_TIME; /* there BY_A_TASK is just before */
#ifdef __linux__
    case AS_IT_ASKS: return 0;
#else
    case AS_IT_ASKS: return !elsewhere && what != FOR_TIME && !channel;
#endif
    default: (void)channel; return 1;
  }
}
static void is_there_too(fjob *j) {
  if (g_abroad.how == BY_A_TASK) {
    if (g_abroad.what != FOR_TIME) IS(pion_aio_sleep(j->io, 1), 0); /* who receives or sends may let the others go first, and only then wait */
    pion_aio_task_cancel(g_abroad.one.id);
  }
  while (!g_abroad.over) IS(pion_aio_sleep(j->io, 1), 0);
  j->got = (int64_t)OWN_OF(0, own_plain);
}
static int ends_its_io(void) { return g_abroad.how == BY_ITS_END || g_abroad.how == AFTER_ONE; }
static void *ends_it_abroad(void *p) {
  nap(3);
  if (ends_its_io()) IS(pion_aio_shutdown(g_abroad.one.io), 0);
  else pion_aio_task_cancel(g_abroad.one.id);
  return p;
}
#ifndef __linux__
static void ends_it_now(void) { cancels_then(g_cancel_at); }
#endif
static int64_t waits_abroad(const fjob *j) {
  int64_t v = 7;
  char c = 0;
  from_t who;
  pion_aio_done d;
  if (g_abroad.how == AFTER_ONE) {
    pion_aio_task_cancel(j->id);
    IS(pion_aio_sleep(j->io, FAR_OFF), PION_AIO_E_CANCELED);
  }
  if (g_abroad.how == BY_A_THREAD || g_abroad.how >= BY_ITS_END) CHECK(!pthread_create(&g_abroad.t, NULL, ends_it_abroad, NULL));
  if (g_abroad.how == JUST_BEFORE || g_abroad.how == AS_IT_ASKS) {
    g_cancel_at = g_abroad.how == AS_IT_ASKS ? -1 : g_abroad.what == FOR_VALUE || g_abroad.what == FOR_PLACE ? 5 : 12;
    atomic_store(&g_to_cancel, j->id);
#ifndef __linux__
    if (g_abroad.how == AS_IT_ASKS) pion_aio_test_on_full(ends_it_now);
#endif
  }
  switch (g_abroad.what) {
    case FOR_TIME: return pion_aio_sleep(j->io, FAR_OFF);
    case FOR_A_CLIENT: return pion_aio_accept(j->io, j->a, FAR_OFF);
    case FOR_BYTES: return pion_aio_recv(j->io, j->a, &c, 1, FAR_OFF);
    case FOR_ROOM: return pion_aio_send(j->io, j->a, &c, 1, FAR_OFF);
    case FOR_A_PACKET: return pion_aio_receive_from(j->io, j->a, &c, 1, &who, FAR_OFF);
    case FOR_A_BATCH: return pion_aio_batch_wait(j->a, &d, 1, FAR_OFF);
    default: return soft(j->io, j->in, g_abroad.what == FOR_PLACE, &v);
  }
}
/* It found some after all, so there was nothing to wait for, and that round says nothing. */
static int had_room(const fjob *j) { return g_abroad.what == FOR_ROOM && !j->got; }
static void is_abroad(fjob *j) {
  const uint64_t own = OWN_OF(0, own_plain);
  const int shares = pion_aio_backend(j->io) == PION_AIO_FIBERS, batch = g_abroad.what == FOR_A_BATCH;
  seen s = {.io = g_abroad.io};
  while (!j->id) nap(1); /* on a thread of its own it may be faster than whoever starts it */
  if (shares) {
    pion_aio_stay(1);
    pion_aio_test_takes(2);
    UNTIL(pion_aio_test_alone());
    pion_aio_test_takes(1);
  }
  if (batch) {
    CHECK((j->a = pion_aio_batch_open(j->io, 1, 1)) > 0);
    CHECK(pion_aio_batch_submit(j->a, PION_AIO_TIMER, 0, 0, 0, 0, 2 * FAR_OFF, 1) > 0);
  }
  IS(pion_aio_group_enter(g_abroad.io), 0);
  go_outside(sees_own, &s);
  CHECK(s.v[0] == own && OWN_OF(0, own_plain) == own);
  fgo(&g_abroad.more);
  if (g_abroad.how != LEFT_IT) {
    j->got = waits_abroad(j);
    int32_t again = pion_aio_sleep(j->io, 1);
    CHECK(had_room(j) || (ends_its_io() ? again < 0 : !again));
  }
  CHECK(OWN_OF(0, own_plain) == own);
  g_abroad.over = 1;
  pion_aio_group_exit();
  if (g_abroad.how == LEFT_IT) j->got = waits_abroad(j);
  CHECK(OWN_OF(0, own_plain) == own && g_abroad.more.got && g_abroad.more.got != (int64_t)own);
  if (batch) pion_aio_batch_close(j->a);
  if (shares) pion_aio_stay(-1);
  else values_go(); /* as at the end of its thread */
}
/* Until there is no room, and none comes: what the other end took this one may hear late, on Linux by 40 ms and on a Mac by 100. So that is asked, but on Windows, which does not tell what still waits
 * here: there it is 60 ms without any (by the clock, since a nap may take 16 there). */
static void fills_the_way(int64_t c, int raw) {
  static const char some[1 << 14];
  const int fd = pion_aio_test_fd(c), few = sizeof some;
  int went = 0;
  CHECK(!setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const void *)&few, sizeof few));
  no_wait(fd);
#ifdef _WIN32
  const int64_t quiet = 60000;
  (void)raw, (void)went;
#else
  const int64_t quiet = 0;
#endif
  int64_t last = now_us();
  for (int none = 0; none < 5 || now_us() - last < quiet; none++, nap(1)) {
    for (int n; (n = put(fd, some, sizeof some)) > 0; none = 0, last = now_us()) went += n;
#ifndef _WIN32
    int there;
    CHECK(!ioctl(raw, FIONREAD, &there));
    if (there + unconfirmed(fd) != went) none = 0;
#endif
  }
}
static int64_t held_open(int32_t cores);
/* `mode`: of its own `Io`. AUTO: it shares its thread as a rule, and keeps it to itself here. */
static void test_abroad(int64_t io, int32_t mode, int what) {
  pion_aio_test_gap(cancels_then);
  for (int how = BY_A_TASK, spoiled = 0; how <= LEFT_IT; how++) {
    if (!can_end_so(mode, what, how)) continue;
    int64_t out = mode == PION_AIO_AUTO ? held_open(1) : (pion_aio_open)(mode, 10, 1), at[4];
    int64_t l = pion_aio_listen(out, "127.0.0.1", 9, 0);
    int raw = -1;
    fjob *one = &g_abroad.one;
    CHECK(out > 0 && l > 0);
    g_abroad.io = io;
    g_abroad.what = what;
    g_abroad.how = how;
    g_abroad.over = 0;
    g_abroad.more = (fjob){.f = is_there_too, .io = io};
    *one = (fjob){.f = is_abroad, .io = out, .a = l, .in = CHAN(1)};
    if (what == FOR_BYTES || what == FOR_ROOM) one->a = pair_with(out, l, &raw, what == FOR_ROOM ? 4096 : 0);
    if (what == FOR_ROOM) fills_the_way(one->a, raw);
    if (what == FOR_A_PACKET) CHECK((one->a = udp_at(out, "127.0.0.1", at)) > 0);
    if (what == FOR_PLACE) IS(__wrap_pion_chan_send(one->in, 1), 1);
    IS(pion_aio_group_enter(out), 0);
    fgo(one);
    pion_aio_group_exit();
    if (how == BY_A_THREAD || how >= BY_ITS_END) CHECK(!pthread_join(g_abroad.t, NULL));
    if (had_room(one)) {
      SAY_WHY(++spoiled == 50, "there was room each time\n");
      how--;
    } else if (how == AFTER_ONE) IS(one->got, PION_AIO_E_CLOSED);
    else if (how != BY_ITS_END || one->got != PION_AIO_E_CLOSED) IS(one->got, PION_AIO_E_CANCELED); /* one that did not wait yet may see first that the `Io` is over */
    if (!ends_its_io()) IS(pion_aio_shutdown(out), 0);
    if (raw >= 0) hang_up(raw);
    pion_rc_dec(one->in);
  }
  pion_aio_test_gap(NULL);
}
/* A thread for each task is the same with each `Io` that gives them one, but for a batch. */
static void test_abroad_all(int64_t io) {
#ifdef _WIN32
  for (int what = FOR_TIME; what < FOR_ALL; what++) RUN(test_abroad(io, PION_AIO_IOCP, what));
#else
  for (int what = FOR_TIME; what < FOR_ALL; what++) RUN(test_abroad(io, PION_AIO_THREADS, what));
#ifdef __APPLE__
  RUN(test_abroad(io, PION_AIO_KQUEUE, FOR_A_BATCH));
#else
  RUN(test_abroad(io, PION_AIO_EPOLL, FOR_A_BATCH));
  if (!g_ringless) RUN(test_abroad(io, PION_AIO_URING, FOR_A_BATCH));
#endif
#endif
}
