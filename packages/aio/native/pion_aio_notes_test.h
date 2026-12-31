/* Windows: who tells a thread of its sockets, these themselves (`pion_aio_fiber_notes.h`) or AFD. A part of
 * `pion_aio_fiber_test.h`. */
enum { NOTES_TOLD, NOTES_ASKED, NOTES_HOMES, NOTES_REFUSED, NOTES_LEAVE, HOMES_THERE, NOTES_LATE }; /* `pion_aio_test_noted` */
static int64_t noted(int32_t what) { return pion_aio_test_noted(what); }
static int32_t g_by_afd;
/* As on a Windows before 11 and Server 2022. */
#define BY_AFD(what) do { pion_aio_test_no_notes(g_by_afd = 1); what; pion_aio_test_no_notes(g_by_afd = 0); } while (0)
static int has_notes(void) {
  return !g_by_afd && GetProcAddress(GetModuleHandleW(L"ws2_32.dll"), "ProcessSocketNotifications") != NULL;
}
static int32_t g_refused; /* so many the tests have seen to themselves */

/* `limit` bytes, one after the other. A task waits for each, also when it is there already. */
static void hears_some(fjob *j) {
  char x;
  for (int i = 0; i < j->limit; i++) {
    IS(put(j->nth, "x", 1), 1);
    IS(pion_aio_recv(j->io, j->a, &x, 1, 60000), 1);
  }
  j->got = 1;
}
/* The task that this thread just began waits at a home, and the thread has asked its port since. */
static void waits_noted(int64_t io) {
  int64_t told = noted(NOTES_TOLD);
  while (noted(NOTES_TOLD) == told) IS(pion_aio_sleep(io, 1), 0);
}
/* By a task of this thread, whose group is open. */
static void hear(int64_t io, int64_t c, int raw, int n) {
  fjob j = {.f = hears_some, .io = io, .a = c, .nth = raw, .limit = n};
  fgo(&j);
  while (!j.got) IS(pion_aio_sleep(io, 1), 0);
}

/* Its cancel ends the wait before its thread asks for anything, so the system has not heard of it. */
static void waits_long(fjob *j) {
  char x;
  IS(pion_aio_recv(j->io, j->a, &x, 1, 60000), PION_AIO_E_CANCELED);
  j->got = 1;
}
static void ends_that(fjob *j) {
  pion_aio_task_cancel(j[-1].id);
  j->got = 1;
}
/* A socket tells the thread that waited for it first, also when that wait was over before the system `heard` of it. Another one asks
 * AFD in the beginning. When it waits there again and again it becomes the home, though the first one sleeps, and at once when that
 * has no tasks any more. */
typedef struct { int64_t io, c; int raw, quiet, told; fjob *there; } moving;
static void *becomes_home(void *p) {
  const moving *m = p;
  IS(pion_aio_group_enter(m->io), 0);
  int64_t asked = noted(NOTES_ASKED), homes = noted(NOTES_HOMES), leave = noted(NOTES_LEAVE), late = noted(NOTES_LATE);
  hear(m->io, m->c, m->raw, 2);
  IS(noted(NOTES_ASKED) - asked, 2);
  IS(noted(NOTES_LEAVE), leave);
  for (int i = 0; noted(NOTES_HOMES) == homes; i++) { /* until the other thread has heard of it */
    SAY_WHY(i == 20000, "%lld times a thread was to let go of a socket\n", (long long)(noted(NOTES_LEAVE) - leave));
    hear(m->io, m->c, m->raw, 1);
  }
  IS(noted(NOTES_LEAVE) - leave, 1);
  late = noted(NOTES_LATE) - late; /* did a byte come just as the other thread let go of it, the system may have refused it now: that one asked AFD, and so does the next */
  asked = noted(NOTES_ASKED);
  int64_t told = noted(NOTES_TOLD);
  hear(m->io, m->c, m->raw, 10);
  IS(noted(NOTES_ASKED) - asked, late);
  IS(noted(NOTES_TOLD) - told, 10 - late);
  IS(put(m->quiet, "x", 1), 1);
  pion_aio_group_exit();
  return p;
}
static void *hears_twice(void *p) {
  const moving *m = p;
  IS(pion_aio_group_enter(m->io), 0);
  hear(m->io, m->c, m->raw, 2);
  pion_aio_group_exit();
  return p;
}
static void test_notes_home(int64_t io, int heard) {
  moving m = {.io = io};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &m.quiet);
  m.c = pair(io, l, &m.raw);
  fjob sleeps = {.f = hears_one, .io = io, .a = quiet};
  pthread_t t;
  int64_t homes = noted(NOTES_HOMES), leave = noted(NOTES_LEAVE);
  IS(pion_aio_group_enter(io), 0);
  if (heard) {
    hear(io, m.c, m.raw, 1);
    for (int i = 0; i < 2; i++) { /* two waits there count for nothing once one came here again */
      CHECK(!pthread_create(&t, NULL, hears_twice, &m) && !pthread_join(t, NULL));
      hear(io, m.c, m.raw, 1);
    }
    IS(noted(NOTES_LEAVE), leave);
  } else {
    fjob j[2] = {{.f = waits_long, .io = io, .a = m.c}, {.f = ends_that, .io = io}};
    for (int i = 0; i < 2; i++) fgo(&j[i]);
    while (!j[0].got) IS(pion_aio_sleep(io, 1), 0);
  }
  IS(noted(NOTES_HOMES) - homes, 1);
  fgo(&sleeps);
  waits_noted(io);
  CHECK(!pthread_create(&t, NULL, becomes_home, &m));
  pion_aio_group_exit();
  IS(sleeps.got, 1);
  CHECK(!pthread_join(t, NULL));
  int64_t asked = noted(NOTES_ASKED);
  homes = noted(NOTES_HOMES);
  IS(pion_aio_group_enter(io), 0);
  hear(io, m.c, m.raw, 5);
  pion_aio_group_exit();
  IS(noted(NOTES_ASKED), asked);
  IS(noted(NOTES_HOMES) - homes, 1);
  pion_aio_close(io, m.c);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
  hang_up(m.raw);
  hang_up(m.quiet);
}
/* Windows gives out what lies at a port only while fewer threads run there than it was made for, and whoever asked it last counts as one
 * for as long as it computes. Here that does the thread whose sockets these were, which is through with its tasks, and then the one that
 * takes the first of them over, too, since another task of it goes on before it asks its own port. Notes tell all of them all the same.
 * The third one stays there: with the last of them the port is closed, and what lies there goes with it, so nothing would be seen. */
static struct { int64_t io, c[3]; int raw[3]; _Atomic int step; } g_over;
static void turns_until(int step) { while (atomic_load(&g_over.step) < step) {} } /* one that sleeps does not count, so it turns, for once */
static void goes_on_behind(fjob *j) {
  IS(put(j->nth, "x", 1), 1);
  atomic_store(&g_over.step, 2);
  turns_until(3);
  j->got = 1;
}
static void *takes_first(void *p) {
  UNTIL(atomic_load(&g_over.step) == 1);
  fjob j[2] = {{.f = hears_one, .io = g_over.io, .a = g_over.c[0]}, {.f = goes_on_behind, .io = g_over.io, .nth = g_over.raw[0]}};
  IS(pion_aio_group_enter(g_over.io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  for (int i = 0; i < 2; i++) IS(j[i].got, 1);
  return p;
}
static void *takes_second(void *p) {
  UNTIL(atomic_load(&g_over.step) == 2);
  IS(pion_aio_group_enter(g_over.io), 0);
  hear(g_over.io, g_over.c[1], g_over.raw[1], 3);
  pion_aio_group_exit();
  atomic_store(&g_over.step, 3);
  return p;
}
static void test_notes_computes(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  g_over.io = io;
  atomic_store(&g_over.step, 0);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 3; i++) {
    g_over.c[i] = pair(io, l, &g_over.raw[i]);
    hear(io, g_over.c[i], g_over.raw[i], 1);
  }
  pion_aio_group_exit();
  int64_t asked = noted(NOTES_ASKED), homes = noted(NOTES_HOMES);
  pthread_t t[2];
  CHECK(!pthread_create(&t[0], NULL, takes_first, NULL) && !pthread_create(&t[1], NULL, takes_second, NULL));
  atomic_store(&g_over.step, 1); /* to begin a thread may take a wait, and none is to come any more */
  turns_until(3);
  for (int i = 0; i < 2; i++) CHECK(!pthread_join(t[i], NULL));
  IS(noted(NOTES_ASKED), asked);
  IS(noted(NOTES_HOMES) - homes, 2);
  for (int i = 0; i < 3; i++) { pion_aio_close(io, g_over.c[i]); hang_up(g_over.raw[i]); }
  pion_aio_close(io, l);
}
/* Somebody waits at the home when it is asked to let go of the socket, so that stays. But once that one is through, or was canceled
 * (`told`), and nobody waits there any more the other thread gets it after all, though the home goes on with others. */
static void *gets_it_late(void *p) {
  const moving *m = p;
  char x;
  int64_t homes = noted(NOTES_HOMES), leave = noted(NOTES_LEAVE);
  IS(pion_aio_group_enter(m->io), 0);
  for (int i = 0; i < 3; i++) IS(pion_aio_recv(m->io, m->c, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  IS(noted(NOTES_LEAVE) - leave, 1);
  if (m->told) pion_aio_task_cancel(m->there->id);
  else IS(put(m->raw, "x", 1), 1);
  while (!m->there->got) IS(pion_aio_sleep(m->io, 1), 0);
  IS(noted(NOTES_HOMES), homes);
  for (int i = 0; noted(NOTES_HOMES) == homes; i++) {
    SAY_WHY(i == 5000, "%lld times a thread was to let go of a socket\n", (long long)(noted(NOTES_LEAVE) - leave));
    hear(m->io, m->c, m->raw, 1);
  }
  IS(put(m->quiet, "x", 1), 1);
  pion_aio_group_exit();
  return p;
}
static void test_notes_through(int64_t io, int canceled) {
  moving m = {.io = io, .told = canceled};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &m.quiet);
  m.c = pair(io, l, &m.raw);
  fjob j[2] = {{.f = hears_one, .io = io, .a = m.c}, {.f = hears_one, .io = io, .a = quiet}};
  m.there = &j[0];
  pthread_t t;
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) { fgo(&j[i]); waits_noted(io); }
  CHECK(!pthread_create(&t, NULL, gets_it_late, &m));
  pion_aio_group_exit();
  IS(j[0].got, canceled ? PION_AIO_E_CANCELED : 1);
  IS(j[1].got, 1);
  CHECK(!pthread_join(t, NULL));
  pion_aio_close(io, m.c);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
  hang_up(m.raw);
  hang_up(m.quiet);
}
/* What the system still was to tell a thread of a socket counts for nothing at the next one, once that thread is over. */
static void *gives_up(void *p) {
  const moving *m = p;
  char x;
  IS(pion_aio_group_enter(m->io), 0);
  IS(pion_aio_recv(m->io, m->c, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  pion_aio_group_exit();
  return p;
}
static void test_notes_left_there(int64_t io) {
  moving m = {.io = io};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), asked = noted(NOTES_ASKED), homes = noted(NOTES_HOMES);
  m.c = pair(io, l, &m.raw);
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, gives_up, &m) && !pthread_join(t, NULL));
  IS(pion_aio_group_enter(io), 0);
  hear(io, m.c, m.raw, 2);
  pion_aio_group_exit();
  IS(noted(NOTES_ASKED), asked);
  IS(noted(NOTES_HOMES) - homes, 2);
  pion_aio_close(io, m.c);
  pion_aio_close(io, l);
  hang_up(m.raw);
}
/* Of those who wait some leave before the system has heard of any, and it hears of the others all the same: of who reads, where another
 * one waited for room, and of the second of three sockets, where first the first one goes, whose place the third one takes, and then that. */
static void leaves_writer(fjob *j) {
  pion_aio_task_cancel(j[-2].id);
  j->got = 1;
}
static void leaves_both(fjob *j) {
  pion_aio_task_cancel(j[-3].id);
  pion_aio_task_cancel(j[-1].id);
  j->got = 1;
}
static void test_notes_some_leave(int64_t io) {
  int raw[3];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[3];
  for (int i = 0; i < 3; i++) c[i] = pair(io, l, &raw[i]);
  fjob a[3] = {{.f = waits_room, .io = io, .a = c[0]}, {.f = hears_one, .io = io, .a = c[0]}, {.f = leaves_writer, .io = io}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&a[0]);
  waits_noted(io);
  pion_aio_test_note(c[0], 2 /* NOTE_OUT */); /* as if there was room again: it tries, and waits anew */
  fgo(&a[1]);
  fgo(&a[2]);
  while (!a[2].got) IS(pion_aio_sleep(io, 1), 0);
  IS(put(raw[0], "x", 1), 1);
  pion_aio_group_exit();
  IS(a[0].got, PION_AIO_E_CANCELED);
  IS(a[1].got, 1);
  pion_aio_close(io, c[0]);
  hang_up(raw[0]);
  c[0] = pair(io, l, &raw[0]);
  fjob b[4] = {{.f = waits_long, .io = io, .a = c[0]}, {.f = hears_one, .io = io, .a = c[1]}, {.f = waits_long, .io = io, .a = c[2]}, {.f = leaves_both, .io = io}};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 4; i++) fgo(&b[i]);
  while (!b[3].got) IS(pion_aio_sleep(io, 1), 0);
  IS(put(raw[1], "x", 1), 1);
  pion_aio_group_exit();
  for (int i = 0; i < 3; i++) { IS(b[i].got, 1); pion_aio_close(io, c[i]); hang_up(raw[i]); }
  pion_aio_close(io, l);
}
/* One waits for room at the socket's home, and meanwhile another thread hears a hundred bytes. The first still hears of its room,
 * and is asked only once to let go of the socket. */
static void *hears_meanwhile(void *p) {
  const moving *m = p;
  static char some[1 << 16];
  IS(pion_aio_group_enter(m->io), 0);
  int64_t asked = noted(NOTES_ASKED), homes = noted(NOTES_HOMES), leave = noted(NOTES_LEAVE);
  hear(m->io, m->c, m->raw, 100);
  IS(noted(NOTES_ASKED) - asked, 100);
  IS(noted(NOTES_HOMES), homes);
  IS(noted(NOTES_LEAVE) - leave, 1);
  while (m->there->got == 99) if (get(m->raw, some, sizeof some) < 0) IS(pion_aio_sleep(m->io, 1), 0);
  pion_aio_group_exit();
  return p;
}
static void test_notes_both(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), told = noted(NOTES_TOLD);
  moving m = {.io = io};
  m.c = pair(io, l, &m.raw);
  fjob room = {.f = waits_room, .io = io, .a = m.c, .got = 99};
  m.there = &room;
  pthread_t t;
  no_wait(m.raw);
  IS(pion_aio_group_enter(io), 0);
  fgo(&room);
  while (noted(NOTES_TOLD) == told) IS(pion_aio_sleep(io, 1), 0);
  CHECK(!pthread_create(&t, NULL, hears_meanwhile, &m));
  pion_aio_group_exit();
  IS(room.got, 0);
  CHECK(!pthread_join(t, NULL));
  pion_aio_close(io, m.c);
  pion_aio_close(io, l);
  hang_up(m.raw);
}
/* Nobody waits at the home as it is asked to let go of a socket, but one of its tasks does right behind that, before the packet came
 * that says so. That one hears of its byte, and the home stays. So its thread asks for nothing from before the other one waits until
 * it finds two packets there: to let go, and for a task that goes on with the socket. With `told` a third one lies in between, since
 * the system still was to tell of this socket. */
typedef struct { fjob j; int64_t quiet; int told; } back;
static void comes_back(fjob *j) {
  const back *b = (back *)(void *)j;
  fjob first = {.io = j->io, .a = b->quiet};
  hears_one(&first);
  IS(first.got, 1);
  if (b->told) hears_one(j); /* its byte lies there */
  else hears_some(j);
}
static void *wants_it(void *p) {
  const moving *m = p;
  int64_t leave = noted(NOTES_LEAVE);
  char x;
  IS(pion_aio_group_enter(m->io), 0);
  if (m->told) for (int i = 0; i < 3; i++) IS(pion_aio_recv(m->io, m->c, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  else hear(m->io, m->c, m->raw, 3);
  pion_aio_group_exit();
  IS(noted(NOTES_LEAVE) - leave, 1);
  if (m->told) { IS(put(m->raw, "x", 1), 1); is_through(m->raw); }
  IS(put(m->quiet, "x", 1), 1);
  is_through(m->quiet);
  return p;
}
static void test_notes_back(int64_t io, int told) {
  moving m = {.io = io, .told = told};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &m.quiet);
  m.c = pair(io, l, &m.raw);
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0, stayed = 0; stayed < 2; i++) {
    SAY_WHY(i == 2000, "nobody came back in time\n");
    hear(io, m.c, m.raw, 1);
    if (told) {
      fjob k = {.f = waits_long, .io = io, .a = m.c};
      fgo(&k);
      waits_noted(io); /* and the system heard of it */
      pion_aio_task_cancel(k.id);
      while (!k.got) IS(pion_aio_sleep(io, 1), 0);
    }
    int64_t homes = noted(NOTES_HOMES);
    back j = {.quiet = quiet, .told = told, .j = {.f = comes_back, .io = io, .a = m.c, .nth = m.raw, .limit = 1}};
    fgo(&j.j);
    waits_noted(io);
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, wants_it, &m) && !pthread_join(t, NULL)); /* meanwhile this one does nothing else */
    while (!j.j.got) IS(pion_aio_sleep(io, 1), 0);
    stayed += noted(NOTES_HOMES) == homes;
  }
  int64_t asked = noted(NOTES_ASKED);
  hear(io, m.c, m.raw, 2);
  IS(noted(NOTES_ASKED), asked);
  pion_aio_group_exit();
  pion_aio_close(io, m.c);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
  hang_up(m.raw);
  hang_up(m.quiet);
}
/* The system refuses all that it is told of at once for the sake of one. The others are told of all the same, and that one asks AFD, as
 * does the next wait there. The third has a home. */
static void test_notes_refused(int64_t io) {
  enum { N = 3 };
  int raw[N];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c[N], refused = noted(NOTES_REFUSED);
  fjob j[N];
  for (int i = 0; i < N; i++) c[i] = pair(io, l, &raw[i]);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_spoil_note();
  for (int i = 0; i < N; i++) { j[i] = (fjob){.f = hears_some, .io = io, .a = c[i], .nth = raw[i], .limit = 1}; fgo(&j[i]); }
  for (int i = 0; i < N; i++) while (!j[i].got) IS(pion_aio_sleep(io, 1), 0);
  IS(noted(NOTES_REFUSED) - refused, 1);
  g_refused++;
  int64_t asked = noted(NOTES_ASKED), told = noted(NOTES_TOLD);
  for (int i = 0; i < N; i++) hear(io, c[i], raw[i], 5);
  IS(noted(NOTES_ASKED) - asked, 1);
  IS(noted(NOTES_TOLD) - told, 5 * N - 1);
  pion_aio_group_exit();
  for (int i = 0; i < N; i++) { pion_aio_close(io, c[i]); hang_up(raw[i]); }
  pion_aio_close(io, l);
}
/* The system itself refuses a socket that another port has, here one of this test's own, with the error that it also gives right behind the
 * packet that says that a note is gone. Each time that holds for this wait and the next one, however often others waited there before the
 * first time: a thread had just been asked to let go of the socket. Once the test's port has let go of it, its own thread tells of it again. */
static DWORD at_own_port(HANDLE port, int64_t c, UINT8 op) {
  struct { SOCKET socket; void *key; UINT16 events; UINT8 op, trigger; DWORD result; } x = {(SOCKET)pion_aio_test_fd(c), NULL, op == 1, op, op == 1 ? 5 : 0, 0};
  DWORD(WINAPI *notify)(HANDLE, UINT32, void *, UINT32, ULONG, OVERLAPPED_ENTRY *, UINT32 *);
  FARPROC f = GetProcAddress(GetModuleHandleW(L"ws2_32.dll"), "ProcessSocketNotifications");
  memcpy(&notify, &f, sizeof f);
  DWORD e = notify(port, 1, &x, 0, 0, NULL, NULL);
  return e && e != WAIT_TIMEOUT ? e : x.result;
}
static void own_port_ends(HANDLE port, int64_t c) {
  OVERLAPPED_ENTRY got = {0};
  IS(at_own_port(port, c, 4), 0);
  for (ULONG n; !(got.dwNumberOfBytesTransferred & 0x80 /* NOTE_GONE */);) CHECK(GetQueuedCompletionStatusEx(port, &got, 1, &n, 60000, FALSE));
  CloseHandle(port);
}
/* The call that tells the system of a socket is the one that waits, too, and says only as it comes back that the socket was refused. So where that
 * may be it does not wait, though its thread has nothing else to do: else the byte would lie there until the thread looks up, after 5 s in the
 * library and never here. How often the thread asked its port meanwhile. */
typedef struct { int raw; int64_t waits; } byte_later;
static int64_t all_waits(void) { return noted(NOTES_TOLD) + noted(NOTES_ASKED); }
static void *a_byte_comes(void *p) {
  const byte_later *l = p;
  UNTIL(all_waits() > l->waits);
  usleep(20000); /* it sleeps by now, as a rule */
  IS(put(l->raw, "x", 1), 1);
  return p;
}
static int32_t hears_at_once(int64_t io, int64_t c, int raw) {
  byte_later l = {raw, all_waits()};
  int32_t shown, asks = pion_aio_test_asks(&shown);
  pthread_t t;
  char x;
  pion_aio_test_look_up(INT32_MAX);
  CHECK(!pthread_create(&t, NULL, a_byte_comes, &l));
  IS(pion_aio_recv(io, c, &x, 1, -1), 1);
  pion_aio_test_look_up(0);
  asks = pion_aio_test_asks(&shown) - asks;
  CHECK(asks < 10); /* and it slept meanwhile */
  CHECK(!pthread_join(t, NULL));
  return asks;
}
typedef struct { fjob j; moving m; } asker;
static void *waits_thrice(void *p) {
  const moving *m = p;
  char x;
  int64_t leave = noted(NOTES_LEAVE);
  IS(pion_aio_group_enter(m->io), 0);
  for (int i = 0; i < 3; i++) IS(pion_aio_recv(m->io, m->c, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  pion_aio_group_exit();
  IS(noted(NOTES_LEAVE) - leave, 1);
  return p;
}
static void has_it_asked(fjob *j) { /* its thread does nothing else meanwhile, so the system has not heard yet that somebody waits there */
  pthread_t t;
  CHECK(!pthread_create(&t, NULL, waits_thrice, &((asker *)(void *)j)->m) && !pthread_join(t, NULL));
}
static void test_notes_taken(int64_t io) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw), refused = noted(NOTES_REFUSED);
  HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
  IS(at_own_port(port, c, 1), 0);
  fjob first = {.f = hears_one, .io = io, .a = c};
  asker next = {.j = {.f = has_it_asked, .io = io}, .m = {.io = io, .c = c}};
  IS(pion_aio_group_enter(io), 0);
  fgo(&first);
  fgo(&next.j);
  while (noted(NOTES_REFUSED) == refused) IS(pion_aio_sleep(io, 1), 0);
  IS(put(raw, "x", 1), 1);
  while (!first.got) IS(pion_aio_sleep(io, 1), 0);
  IS(first.got, 1);
  for (int i = 0; i < 5; i++) hears_at_once(io, c, raw);
  IS(noted(NOTES_REFUSED) - refused, 3);
  g_refused += 3;
  own_port_ends(port, c);
  int64_t asked = noted(NOTES_ASKED);
  hear(io, c, raw, 3);
  IS(noted(NOTES_ASKED), asked);
  pion_aio_group_exit();
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
}
/* As soon as a refused socket has no home another thread may be the next one, before the first has told its own tasks that waited there. It
 * tells those alone, and whoever waits at the new home goes on waiting. */
static struct { int64_t io, c; HANDLE port; pthread_t t; _Atomic int step; } g_next;
static void *next_home(void *p) {
  char x;
  IS(pion_aio_group_enter(g_next.io), 0);
  for (int i = 0; i < 2; i++) IS(pion_aio_recv(g_next.io, g_next.c, &x, 1, 1), PION_AIO_E_TIMED_OUT);
  own_port_ends(g_next.port, g_next.c);
  int64_t told = noted(NOTES_TOLD);
  fjob j = {.f = hears_one, .io = g_next.io, .a = g_next.c};
  fgo(&j);
  waits_noted(g_next.io);
  atomic_store(&g_next.step, 2);
  pion_aio_group_exit();
  IS(j.got, 1);
  IS(noted(NOTES_TOLD) - told, 1);
  return p;
}
static void comes_next(int32_t at) {
  int none = 0;
  if (at != 52 || !atomic_compare_exchange_strong(&g_next.step, &none, 1)) return;
  CHECK(!pthread_create(&g_next.t, NULL, next_home, NULL));
  UNTIL(atomic_load(&g_next.step) == 2);
}
static void test_notes_next(int64_t io) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw);
  g_next.io = io;
  g_next.c = c;
  g_next.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
  atomic_store(&g_next.step, 0);
  IS(at_own_port(g_next.port, c, 1), 0);
  fjob j = {.f = hears_one, .io = io, .a = c};
  pion_aio_test_gap(comes_next);
  IS(pion_aio_group_enter(io), 0);
  fgo(&j);
  while (atomic_load(&g_next.step) < 2) IS(pion_aio_sleep(io, 1), 0);
  pion_aio_test_gap(NULL);
  g_refused++;
  IS(put(raw, "xy", 2), 2); /* a byte for each */
  pion_aio_group_exit();
  IS(j.got, 1);
  CHECK(!pthread_join(g_next.t, NULL));
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
}
/* A socket has another home, and right behind the packet that says that its last note is gone the system refuses it: here a port of this test's own
 * takes it just then. That is noticed at once, whether the first home let go of it (`alive`) or its thread is over. Once the system took the socket
 * the call that tells of it waits again. */
static struct { int64_t c, homes; HANDLE port; } g_other;
static void takes_it(int32_t at) {
  int64_t c = g_other.c;
  if (at != 12 || !c || noted(NOTES_HOMES) == g_other.homes) return;
  g_other.c = 0;
  UNTIL(!at_own_port(g_other.port, c, 1)); /* for a moment the system may refuse it to this port as well */
}
static void *next_is_refused(void *p) {
  const moving *m = p;
  int64_t late = noted(NOTES_LATE);
  IS(pion_aio_group_enter(m->io), 0);
  g_other.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
  g_other.homes = noted(NOTES_HOMES);
  g_other.c = m->c;
  pion_aio_test_gap(takes_it);
  while (g_other.c) hears_at_once(m->io, m->c, m->raw);
  pion_aio_test_gap(NULL);
  CHECK(noted(NOTES_LATE) > late);
  own_port_ends(g_other.port, m->c);
  int32_t asks = 99;
  for (int i = 0; i < 6; i++) { /* the first one asks AFD, the second one has a home again, and from then on the system is known to take it */
    int32_t n = hears_at_once(m->io, m->c, m->raw);
    if (i > 1 && n < asks) asks = n;
  }
  IS(asks, 1);
  IS(put(m->quiet, "x", 1), 1);
  pion_aio_group_exit();
  return p;
}
static void test_notes_at_once(int64_t io, int alive) {
  moving m = {.io = io};
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), quiet = pair(io, l, &m.quiet);
  m.c = pair(io, l, &m.raw);
  fjob sleeps = {.f = hears_one, .io = io, .a = quiet};
  pthread_t t;
  IS(pion_aio_group_enter(io), 0);
  hear(io, m.c, m.raw, 1);
  if (alive) { fgo(&sleeps); waits_noted(io); }
  else pion_aio_group_exit();
  CHECK(!pthread_create(&t, NULL, next_is_refused, &m));
  if (alive) pion_aio_group_exit();
  CHECK(!pthread_join(t, NULL));
  IS(sleeps.got, alive);
  pion_aio_close(io, m.c);
  pion_aio_close(io, quiet);
  pion_aio_close(io, l);
  hang_up(m.raw);
  hang_up(m.quiet);
}
/* Whoever waits for room where the socket is refused goes on, too, and asks AFD. */
static void test_notes_refused_both(int64_t io) {
  static char some[1 << 16];
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &raw), refused = noted(NOTES_REFUSED);
  fjob j[2] = {{.f = waits_room, .io = io, .a = c, .got = 99}, {.f = hears_one, .io = io, .a = c}};
  no_wait(raw);
  IS(pion_aio_group_enter(io), 0);
  pion_aio_test_spoil_note();
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  while (noted(NOTES_REFUSED) == refused) IS(pion_aio_sleep(io, 1), 0);
  g_refused++;
  while (j[0].got == 99) if (get(raw, some, sizeof some) < 0) IS(pion_aio_sleep(io, 1), 0);
  IS(put(raw, "x", 1), 1);
  pion_aio_group_exit();
  IS(j[0].got, 0);
  IS(j[1].got, 1);
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
}
/* A wait is over before the system has heard of it, and its socket closed: it must not hear of that one any more. */
static void closes_that(fjob *j) {
  ends_that(j);
  pion_aio_close(j->io, j[-1].a);
  hears_some(j);
}
static void test_notes_unasked(int64_t io) {
  int gone, raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), c = pair(io, l, &gone), d = pair(io, l, &raw);
  fjob j[2] = {{.f = waits_long, .io = io, .a = c}, {.f = closes_that, .io = io, .a = d, .nth = raw, .limit = 1}};
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < 2; i++) fgo(&j[i]);
  pion_aio_group_exit();
  IS(j[0].got, 1);
  IS(j[1].got, 1);
  IS(noted(NOTES_REFUSED), g_refused);
  pion_aio_close(io, d);
  pion_aio_close(io, l);
  hang_up(raw);
  hang_up(gone);
}
/* The home is asked to let go of a socket just as that is closed: right before (26) it still drops the note, but right behind it (27)
 * none, since that number may be another one's by then. And what comes for that one later counts for nothing for the next in its slot. */
static _Atomic int64_t g_goes;
static _Atomic int32_t g_goes_at;
static void asked_late(int32_t at) {
  if (at != g_goes_at || !g_goes) return;
  pion_aio_test_note(g_goes, 1 << 30 /* NOTE_LEAVE */);
  g_goes = 0;
}
static void test_notes_late(int64_t io, int32_t at) {
  int raw;
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), gone = pair(io, l, &raw);
  IS(pion_aio_group_enter(io), 0);
  hear(io, gone, raw, 1);
  g_goes = gone;
  g_goes_at = at;
  pion_aio_test_gap(asked_late);
  pion_aio_close(io, gone);
  pion_aio_test_gap(NULL);
  IS(g_goes, 0);
  hang_up(raw);
  int64_t c = pair(io, l, &raw);
  IS(c & 0xfffff, gone & 0xfffff);
  hear(io, c, raw, 1);
  int64_t homes = noted(NOTES_HOMES);
  pion_aio_test_note(gone, 1 << 30);
  IS(pion_aio_sleep(io, 1), 0); /* did it drop anything, it hears of that now */
  hear(io, c, raw, 1);
  IS(noted(NOTES_HOMES), homes);
  pion_aio_group_exit();
  pion_aio_close(io, c);
  pion_aio_close(io, l);
  hang_up(raw);
}
/* A close, or that this side sends no more, comes just as the first wait there begins: too late to be told of it, for the task is on
 * no list yet. So it looks once it is there. */
static struct { int64_t io, c; int how; } g_end_then;
static void ends_just_then(int32_t at) {
  if (at != 25 || !g_end_then.c) return;
  int64_t c = g_end_then.c;
  g_end_then.c = 0;
  if (g_end_then.how) IS(pion_aio_shutdown_send(g_end_then.io, c), 0);
  else pion_aio_close(g_end_then.io, c);
}
static void test_fiber_ends_there(int64_t io) {
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  for (int how = 0; how < 2; how++) {
    int raw;
    int64_t c = pair(io, l, &raw);
    fjob j = {.f = how ? waits_room : hears_one, .io = io, .a = c, .got = 99};
    g_end_then.io = io;
    g_end_then.c = c;
    g_end_then.how = how;
    pion_aio_test_gap(ends_just_then);
    IS(pion_aio_group_enter(io), 0);
    fgo(&j);
    pion_aio_group_exit();
    pion_aio_test_gap(NULL);
    IS(g_end_then.c, 0);
    CHECK(j.got < 0 && j.got != PION_AIO_E_TIMED_OUT);
    pion_aio_close(io, c);
    hang_up(raw);
  }
  pion_aio_close(io, l);
}
/* More sockets than the system is told of in one go. */
static void test_notes_many(int64_t io) {
  enum { N = 200 };
  static fjob j[N];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0), told = noted(NOTES_TOLD);
  for (int i = 0; i < N; i++) {
    j[i] = (fjob){.f = hears_some, .io = io, .limit = 2};
    j[i].a = pair(io, l, &j[i].nth);
  }
  IS(pion_aio_group_enter(io), 0);
  for (int i = 0; i < N; i++) fgo(&j[i]);
  pion_aio_group_exit();
  if (has_notes()) IS(noted(NOTES_TOLD) - told, 2 * N);
  for (int i = 0; i < N; i++) { IS(j[i].got, 1); pion_aio_close(io, j[i].a); hang_up(j[i].nth); }
  pion_aio_close(io, l);
}
/* Tasks of four threads wait at the same three sockets as it comes, for a byte or for room, with a limit or without, and now and then
 * one closes a socket, behind which the next of the row counts. Whoever takes a byte has sent one, so none may wait for ever. */
enum { IN_ROW = 40, SO_OFTEN = TIMES(60, 15) };
static struct { int64_t io, c[IN_ROW]; int raw[IN_ROW], tasks; _Atomic int first; } g_sockets;
static void waits_as_it_comes(fjob *j) {
  static char much[1 << 16], some[1 << 16];
  unsigned x = (unsigned)j->a;
  char b;
  for (int i = 0; i < SO_OFTEN; i++) {
    int first = atomic_load(&g_sockets.first), at = first + (int)s_any(&x, 3);
    int64_t c = g_sockets.c[at], n;
    switch (s_any(&x, 8)) {
      case 0: /* now and then somebody reads what lies there, or there would never be room again */
        for (int k = 0; k < 40 && get(g_sockets.raw[at], some, sizeof some) > 0; k++) {}
        n = pion_aio_send(j->io, c, much, sizeof much, (int64_t)s_any(&x, 2));
        CHECK(!n || n == PION_AIO_E_TIMED_OUT || n == PION_AIO_E_CLOSED);
        break;
      case 1:
        if (first < IN_ROW - 3 && !s_any(&x, 10) && atomic_compare_exchange_strong(&g_sockets.first, &first, first + 1)) pion_aio_close(j->io, g_sockets.c[first]);
        break;
      default:
        if (put(g_sockets.raw[at], "x", 1) != 1) { /* somebody closed it just now, and the system ends such a connection for this side too as soon as a byte is there that nobody reads any more */
          CHECK(atomic_load(&g_sockets.first) > at);
          break;
        }
        n = pion_aio_recv(j->io, c, &b, 1, s_any(&x, 3) ? -1 : 1);
        CHECK(n == 1 || n == PION_AIO_E_TIMED_OUT || n == PION_AIO_E_CLOSED);
    }
  }
}
static void *many_wait(void *p) {
  fjob j[5];
  IS(pion_aio_group_enter(g_sockets.io), 0);
  for (int i = 0; i < g_sockets.tasks; i++) { j[i] = (fjob){.f = waits_as_it_comes, .io = g_sockets.io, .a = (int64_t)((unsigned)(uintptr_t)p * 77 + (unsigned)i * 2 + 1)}; fgo(&j[i]); }
  pion_aio_group_exit();
  return NULL;
}
static void test_notes_by_chance(int64_t io, int tasks) { /* so many in each thread: with one, often nobody waits at the home */
  unsigned x = by_chance();
  pthread_t t[3];
  int64_t l = pion_aio_listen(io, "127.0.0.1", 9, 0);
  g_sockets.io = io;
  g_sockets.tasks = tasks;
  atomic_store(&g_sockets.first, 0);
  for (int i = 0; i < IN_ROW; i++) { g_sockets.c[i] = pair(io, l, &g_sockets.raw[i]); no_wait(g_sockets.raw[i]); }
  for (int i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, many_wait, (void *)(uintptr_t)(x + (unsigned)i)));
  many_wait((void *)(uintptr_t)(x + 3));
  for (int i = 0; i < 3; i++) CHECK(!pthread_join(t[i], NULL));
  if (getenv("SHOW")) fprintf(stderr, "%d closed; so far %lld told, %lld asked, %lld homes, %lld times to leave, %lld refused right behind that\n", atomic_load(&g_sockets.first), (long long)noted(NOTES_TOLD), (long long)noted(NOTES_ASKED), (long long)noted(NOTES_HOMES), (long long)noted(NOTES_LEAVE), (long long)noted(NOTES_LATE));
  for (int i = 0; i < IN_ROW; i++) { pion_aio_close(io, g_sockets.c[i]); hang_up(g_sockets.raw[i]); }
  pion_aio_close(io, l);
  IS(noted(NOTES_REFUSED), g_refused);
}
/* The system has refused nothing but what a test saw to, or right behind a note that was gone (`NOTES_LATE`). And whichever thread is over,
 * its port was closed with the last socket that had it for its home. */
static void test_notes_over(void) {
  IS(noted(NOTES_REFUSED), g_refused);
  UNTIL(!noted(HOMES_THERE));
}
static void test_notes(int64_t io) {
  RUN(test_notes_unasked(io));
  RUN(test_notes_many(io));
  RUN(test_fiber_ends_there(io));
  if (!has_notes()) return;
  RUN(test_notes_late(io, 26));
  RUN(test_notes_late(io, 27));
  RUN(test_notes_home(io, 1));
  RUN(test_notes_home(io, 0));
  RUN(test_notes_computes(io));
  RUN(test_notes_through(io, 0));
  RUN(test_notes_through(io, 1));
  RUN(test_notes_left_there(io));
  RUN(test_notes_some_leave(io));
  RUN(test_notes_both(io));
  RUN(test_notes_back(io, 0));
  RUN(test_notes_back(io, 1));
  RUN(test_notes_refused(io));
  RUN(test_notes_taken(io));
  RUN(test_notes_next(io));
  RUN(test_notes_at_once(io, 0));
  RUN(test_notes_at_once(io, 1));
  RUN(test_notes_refused_both(io));
  RUN(test_notes_by_chance(io, 1));
  RUN(test_notes_by_chance(io, 5));
}
