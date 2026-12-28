/* The threads of an `Io` that do what lies in its pool: who of them is called for it, and who looks on for a while before it sleeps. A part of
 * `pion_aio_test.c`, included once. */
enum { CALLED, LOOKED, LOOKING, THREADS, IDLE, LATE_BY };
int64_t pion_aio_test_pool(int64_t io, int32_t what);
void pion_aio_test_pool_clock(int64_t ns), pion_aio_test_pool_lost(void);
#ifdef FIBERS
enum { SEES_CORES = 1 };
void pion_aio_test_pool_look(int64_t ns), pion_aio_test_beside(int32_t cores);
#else
enum { SEES_CORES = 0 }; /* and nobody looks on */
#define pion_aio_test_beside(cores) ((void)(cores))
#endif
/* So many receives are over, each with the last word of the other end, and all threads but so many have nothing to do any more. */
static void are_over(int64_t io, int64_t b, int n, int but) {
  while (n-- > 0) {
    pion_aio_done d = one(b);
    IS(d.res, 0);
    pion_aio_batch_free(b, d.buf);
  }
  UNTIL(pion_aio_test_pool(io, IDLE) == pion_aio_test_pool(io, THREADS) - but);
}

/* Three of them sleep when something comes for each. Whoever brings that calls one, which is then on its way for all of it, and so has to call the
 * others, before it begins with its own: here none is through before the one behind it is. */
static void test_pool_passed_on(void) {
  enum { N = 3 };
  int raw[N], good = 0;
  pion_aio_test_beside(1); /* so none looks on */
  int64_t io = io_open(N), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, N, 16), c[N];
  for (int i = 0; i < N; i++) c[i] = pair(io, l, &raw[i]);
  for (int round = 0; !good; round++) {
    int64_t called = pion_aio_test_pool(io, CALLED);
    for (int i = 0; i < N; i++) sub(b, PION_AIO_RECV, c[i], i);
    called = pion_aio_test_pool(io, CALLED) - called;
    for (int i = N; i-- > 0;) {
      CHECK(put(raw[i], "x", 1) == 1);
      pion_aio_done d = one(b);
      IS(d.tag, i);
      pion_aio_batch_free(b, d.buf);
    }
    IS(pion_aio_test_pool(io, THREADS), N);
    are_over(io, b, 0, 0);
    good = round && called == 1;
    SAY_WHY(round && round % 1000 == 0, "whoever brought it called %d of %d\n", (int)called, N);
  }
  pion_aio_batch_close(b);
  for (int i = 0; i < N; i++) hang_up(raw[i]);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_beside(0);
}

/* Brings something that is over at once, since it comes behind the last word of the other end, and does so at this time. So many were called by then. */
static int64_t called_for(int64_t io, int64_t b, int64_t c, int64_t at) {
  int64_t called = pion_aio_test_pool(io, CALLED);
  pion_aio_test_pool_clock(at);
  sub(b, PION_AIO_RECV, c, 0);
  return pion_aio_test_pool(io, CALLED) - called;
}
/* The one that is called does not come. Once it is late, whoever brings something calls another one, and that has all of it done. */
static void test_pool_calls_another(void) {
  enum { N = 8, T = 1000000 };
  int raw[N];
  pion_aio_test_beside(1); /* so none looks on */
  int64_t io = io_open(N), l = pion_aio_listen(io, "127.0.0.1", 9, 0), b = pion_aio_batch_open(io, N, 16), c[N];
  int64_t late = pion_aio_test_pool(io, LATE_BY), called;
  for (int i = 0; i < N; i++) sub(b, PION_AIO_RECV, c[i] = pair(io, l, &raw[i]), 0);
  UNTIL(pion_aio_test_pool(io, THREADS) == N && !pion_aio_test_pool(io, IDLE));
  for (int i = 1; i < N; i++) hang_up(raw[i]);
  are_over(io, b, N - 1, 1);
  UNTIL(!pion_aio_test_pool(io, LOOKING));

  pion_aio_test_beside(4);
  pion_aio_test_pool_lost();
  IS(called_for(io, b, c[1], T), 1);
  IS(called_for(io, b, c[2], T), 0); /* from now on it is waited for */
  /* The one that still is at something is through with that, and takes what lies there. It does not call anybody, and as long as it does so nobody is late. */
  pion_aio_test_pool_clock(T + late);
  called = pion_aio_test_pool(io, CALLED);
  hang_up(raw[0]);
  are_over(io, b, 3, 0);
  IS(pion_aio_test_pool(io, CALLED), called);
  IS(called_for(io, b, c[1], T + late), 0);
  IS(called_for(io, b, c[2], T + late), 0);
  /* Now nobody takes anything any more. But with one core another one would have to wait for that as well. */
  IS(called_for(io, b, c[3], T + 2 * late - 1), 0);
  pion_aio_test_beside(1);
  IS(called_for(io, b, c[4], T + 2 * late - !SEES_CORES), 0);
  pion_aio_test_beside(4);
  pion_aio_test_pool_lost();
  IS(called_for(io, b, c[5], T + 2 * late), 1);
  /* That one is not late either before it was waited for that long. */
  IS(called_for(io, b, c[6], T + 3 * late), 0);
  CHECK(called_for(io, b, c[7], T + 4 * late) > 0);
  are_over(io, b, N - 1, 0);
  IS(pion_aio_test_pool(io, THREADS), N);
  pion_aio_batch_close(b);
  IS(pion_aio_shutdown(io), 0);
  pion_aio_test_pool_clock(0);
  pion_aio_test_beside(0);
}

#ifdef FIBERS
typedef struct { int64_t io, l, b, c; } looked_at;
static looked_at looked_at_with(int cores) {
  int raw;
  pion_aio_test_beside(cores);
  looked_at a = {.io = io_open(2)};
  a.l = pion_aio_listen(a.io, "127.0.0.1", 9, 0);
  a.b = pion_aio_batch_open(a.io, 2, 16);
  a.c = pair(a.io, a.l, &raw);
  hang_up(raw);
  return a;
}
/* Something to do that is over at once: what comes behind that last word. */
static void does(const looked_at *a) {
  sub(a->b, PION_AIO_RECV, a->c, 0);
  are_over(a->io, a->b, 1, 0);
}
/* Whoever has nothing left to do looks on for the next thing before it sleeps, and then nobody is called for that. */
static void test_pool_looks_on(void) {
  /* Not with one core, since whoever brings something needs that one. */
  looked_at a = looked_at_with(1);
  int64_t looked = pion_aio_test_pool(a.io, LOOKED), called;
  for (int i = 0; i < 3; i++) does(&a);
  UNTIL(!pion_aio_test_pool(a.io, LOOKING));
  IS(pion_aio_test_pool(a.io, LOOKED), looked);
  pion_aio_batch_close(a.b);
  IS(pion_aio_shutdown(a.io), 0);

  /* Who did so in vain lets twice as many pass before the next, up to 64. */
  a = looked_at_with(4);
  pion_aio_test_pool_look(1);
  int nth = 1, next = 1;
  for (; nth <= 150; nth++) {
    does(&a);
    UNTIL(!pion_aio_test_pool(a.io, LOOKING));
    looked += nth == next;
    IS(pion_aio_test_pool(a.io, LOOKED), looked);
    if (nth == next) next += next < 64 ? next : 64;
  }
  /* The one for whom something came goes on with it each time, without a call or another thread. */
  pion_aio_test_pool_look(INT64_MAX / 2);
  for (; nth <= next + 10; nth++) {
    called = pion_aio_test_pool(a.io, CALLED);
    does(&a);
    IS(pion_aio_test_pool(a.io, LOOKING), nth >= next);
    IS(pion_aio_test_pool(a.io, CALLED) - called, nth <= next);
  }
  IS(pion_aio_test_pool(a.io, THREADS), 1);
  /* And of two only one does so. Each has something to do before that, which is over only once both began. */
  int raw[2];
  for (int i = 0; i < 2; i++) sub(a.b, PION_AIO_RECV, pair(a.io, a.l, &raw[i]), 0);
  UNTIL(!pion_aio_test_pool(a.io, IDLE));
  IS(pion_aio_test_pool(a.io, THREADS), 2);
  for (int i = 0; i < 2; i++) hang_up(raw[i]);
  are_over(a.io, a.b, 2, 0);
  IS(pion_aio_test_pool(a.io, LOOKING), 1);
  pion_aio_test_pool_look(1);
  does(&a);
  UNTIL(!pion_aio_test_pool(a.io, LOOKING));
  pion_aio_test_pool_look(0);
  pion_aio_batch_close(a.b);
  IS(pion_aio_shutdown(a.io), 0);
  pion_aio_test_beside(0);
}
#endif
static void test_pool(void) {
  RUN(test_pool_passed_on());
  RUN(test_pool_calls_another());
#ifdef FIBERS
  RUN(test_pool_looks_on());
#endif
}
