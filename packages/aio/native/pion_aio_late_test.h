/* How long a task waits that could go on, while others compute. README promises 0.3 s at most, as long as one turn of each takes no more than 0.15 s together. Each program here is a few tasks that some
 * version of the rules for who goes on next got wrong. `how_late` runs one of them and tells the longest such wait.
 *
 * A program is a list of its tasks, with how many there are of each in front. What a task does is said by letters. It does that again and again, or only what is behind a `|`:
 *   c500    computes for 500 us
 *   s500    the same in the last 60 of 600 turns, else for 1 us
 *   .       lets others go first
 *   L1 U1   takes lock 1, and lets go of it
 *   q1 a1   asks, and waits for the answer
 *   h1 r1   waits for the question, and answers
 *   n1 g1   tells, and waits until it is told
 *   p1      tells as well, but by `io.put`: so it lets others go first once it sees that its turn lasts
 *   +500    starts a task that computes for 500 us and is over
 *   z       sleeps until nobody else at its thread can go on, and somebody outside wakes it
 *   t       waits for an hour at most, so that its thread has a time to look at
 *   (c1.)9  does what is in there 9 times
 * Without a number it is 0. */
#define LATE_PROMISED INT64_C(300000000) /* ns: so says the README */
enum { LATE_TASKS = 302, LATE_THINGS = 12, LATE_CHANS = 3 };
static struct {
  const char *does[LATE_TASKS];
  int64_t most[LATE_TASKS];  /* ns that this one could go on and did not, */
  int64_t could[LATE_TASKS]; /* and since when it could have the lock that it waits for, or -1 */
  int turns[LATE_TASKS], n;
  _Atomic int64_t end;
  lock m[LATE_THINGS];
  struct late_line { int has, n, who[LATE_TASKS]; } line[LATE_THINGS]; /* whether somebody has that lock, and who waits for it, in the order in which they came */
  pthread_mutex_t mu; /* for these and for `most` */
  chan *c[LATE_CHANS][3], *none;
  _Atomic int lies[LATE_CHANS][3], over; /* so much lies in there, or is on its way to somebody */
} g_letters;
static void got_on(int nth, int64_t since) { /* and could since then */
  const int64_t late = late_now() - since;
  pthread_mutex_lock(&g_letters.mu);
  if (late > g_letters.most[nth]) g_letters.most[nth] = late;
  pthread_mutex_unlock(&g_letters.mu);
}
typedef struct { fjob j; int64_t since; int us; } started;
static void was_started(fjob *j) { /* what it waited for counts for whoever started it */
  got_on(j->nth, ((started *)j)->since);
  has_it_for(((started *)j)->us);
  free(j);
}
static void starts_one(const fjob *by, int us) {
  started *one = malloc(sizeof *one);
  *one = (started){.j = {.f = was_started, .io = by->io, .nth = by->nth}, .since = late_now(), .us = us};
  IS(pion_aio_task_start(by->io, (void *)(uintptr_t)fjob_run, one, NULL, 0) > 0, 1); /* and it may be gone by now, so no `fgo` */
}
/* What becomes of a lock. Whose turn it is could have it once all who came before had it, whoever takes it from then on. 1: somebody has it or waits for it. */
enum { IS_WANTED, WANTS_IT, HAS_IT, LEAVES_IT };
static int late_lock(int m, int what, int nth) {
  struct late_line *l = &g_letters.line[m];
  pthread_mutex_lock(&g_letters.mu);
  if (what == WANTS_IT) { l->who[l->n++] = nth; g_letters.could[nth] = -1; }
  if (what == HAS_IT) {
    int k = 0;
    while (l->who[k] != nth) k++;
    for (l->n--; k < l->n; k++) l->who[k] = l->who[k + 1];
  }
  if (what > WANTS_IT) l->has = what == HAS_IT;
  if (!l->has && l->n && g_letters.could[l->who[0]] < 0) g_letters.could[l->who[0]] = late_now();
  const int is = l->has || l->n;
  pthread_mutex_unlock(&g_letters.mu);
  return is;
}
static void does_by_letters(fjob *j) {
  const char *at = strchr(g_letters.does[j->nth], ' ') + 1, *const again = strchr(at, '|') ? strchr(at, '|') + 1 : at, *from = at;
  int has[LATE_THINGS] = {0}, computed = 0, times = 0;
  const int starts = strchr(at, '+') != NULL;
  int64_t end = 0, began = late_now();
  if (atomic_compare_exchange_strong(&g_letters.end, &end, began + LATE_FOR)) end = began + LATE_FOR;
  got_on(j->nth, end - LATE_FOR);
  if (starts) IS(pion_aio_group_enter(j->io), 0); /* it can start others in a group of its own alone */
  while (late_now() < end) {
    const char what = *at++;
    const int k = strchr("qh", what) ? 0 : strchr("ar", what) ? 1 : 2, hears = strchr("hag", what) != NULL;
    int n = 0;
    while (*at >= '0' && *at <= '9') n = 10 * n + *at++ - '0'; /* `strtol` takes the plus of `z+500` along */
    if (!*at) at = again;
    if (computed && ((what == 'L' && !late_lock(n, IS_WANTED, j->nth)) || (hears && g_letters.lies[n][k] > 0))) { /* it would go on at once, and compute again in the same turn */
      const int64_t asked = late_now();
      IS(pion_aio_check(j->io), 0);
      got_on(j->nth, asked);
      g_letters.turns[j->nth]++;
    }
    int64_t asked = late_now(), since = asked;
    switch (what) {
    case '|': continue;
    case '(': from = at; continue;
    case ')': times = (times + 1) % n; if (times) at = from; continue;
    case 's': case 'c': has_it_for(what == 'c' || g_letters.turns[j->nth] % 600 >= 540 ? n : 1); computed = 1; continue;
    case '.': IS(pion_aio_check(j->io), 0); break;
    case 'z': late_sleep(j->io); since = late_now(); break;
    case 'L':
      late_lock(n, WANTS_IT, j->nth);
      __wrap_pion_mutex_lock(&g_letters.m[n]);
      since = g_letters.could[j->nth] < 0 ? late_now() : g_letters.could[j->nth]; /* it may have it before its turn */
      late_lock(n, HAS_IT, j->nth);
      has[n] = 1;
      break;
    case 'U': has[n] = 0; late_lock(n, LEAVES_IT, j->nth); __wrap_pion_mutex_unlock(&g_letters.m[n]); continue;
    case 't': __wrap_pion_chan_recv_timeout(g_letters.none, 3600000, &since); continue;
    case '+': starts_one(j, n); continue;
    case 'p': g_letters.lies[n][k]++; if (pion_aio_chan_send(j->io, g_letters.c[n][k], asked)) IS(g_letters.over > 0, 1); break; /* closed */
    default:
      if (!hears) { g_letters.lies[n][k]++; __wrap_pion_chan_send(g_letters.c[n][k], asked); continue; }
      if (!__wrap_pion_chan_recv(g_letters.c[n][k], &since)) continue;
      g_letters.lies[n][k]--;
    }
    got_on(j->nth, since > asked ? since : asked);
    g_letters.turns[j->nth]++;
    computed = 0;
  }
  if (!g_letters.over++) /* whoever waits for something need not do so any longer */
    for (int i = 0; i <= 3 * LATE_CHANS; i++) __wrap_pion_chan_close(i < 3 * LATE_CHANS ? g_letters.c[i / 3][i % 3] : g_letters.none);
  for (int i = 0; i < LATE_THINGS; i++) if (has[i]) { late_lock(i, LEAVES_IT, j->nth); __wrap_pion_mutex_unlock(&g_letters.m[i]); }
  if (starts) pion_aio_group_exit();
}
/* In ns. `timer`: with one more that waits for an hour at most, so that their thread has a time to look at. */
static int64_t how_late(int64_t io, const char *const *of, int timer) {
  static fjob j[LATE_TASKS];
  int64_t most = 0;
  memset(&g_letters, 0, sizeof g_letters);
  pthread_mutex_init(&g_letters.mu, NULL);
  for (; *of; of++) for (int n = atoi(*of); n > 0; n--) g_letters.does[g_letters.n++] = *of;
  if (timer) g_letters.does[g_letters.n++] = "1 t";
  IS(g_letters.n <= LATE_TASKS, 1);
  for (int i = 0; i < LATE_THINGS; i++) g_letters.m[i] = (lock){.mu = PTHREAD_MUTEX_INITIALIZER};
  for (int i = 0; i < 3 * LATE_CHANS; i++) g_letters.c[i / 3][i % 3] = CHAN(0);
  g_letters.none = CHAN(0);
  for (int i = 0; i < g_letters.n; i++) j[i] = (fjob){.f = does_by_letters, .io = io, .nth = i};
  by_that_clock(io, j, g_letters.n);
  for (int i = 0; i < 3 * LATE_CHANS; i++) pion_rc_dec(g_letters.c[i / 3][i % 3]);
  pion_rc_dec(g_letters.none);
  for (int i = 0; i < g_letters.n; i++) if (g_letters.most[i] > most) most = g_letters.most[i];
  return most;
}
/* In ms, how long it is since 31 December 2026: with `Fibers` by name on one core, without and with a timer, and the same with `Auto` on one core. There is no number for `Auto` where somebody stops
 * while it has a lock: such a one gives its thread away, and the clock of this test is that thread's. */
static const struct { int most[2][2]; const char *of[12]; } g_programs[] = {
  /* Two locks, each handed on between two tasks. All four go in front of the line, where nobody stands. When whoever was called last went first each time (`line_called`), one of them never had its turn (1.5 s). */
  {{{15, 15}}, {"1 Lc5U", "1 L1c5000U1", "1 L.|c5UL", "1 L1.|c5U1L1"}},
  /* Two locks as well. Then whoever wants both of them never had its turn (1.4 s). */
  {{{21, 22}}, {"1 Lc20000Un", "2 L1c500U1", "1 LL1.c500UU1", "1 gc500"}},
  /* One lock that is handed on, and a `Channel` where several wait for a question. Whoever is called for the lock lets the line go first while something is owed. But in the very turn that paid the last of it one
   * of the `Channel` was called, went in front and computed for long, and so on until the end (1.5 s). */
  {{{40, 40}}, {"1 L.|c5UL", "1 c5qa", "1 hc10000r", "1 c5qa", "1 hc10000r", "1 hc20000r", "1 Lc5U."}},
  /* So it was where two ask and answer each other and nobody else waits there, */
  {{{21, 21}}, {"1 qac310.", "1 hc10000r", "1 L.c200U.", "1 Lc310U"}},
  /* and here once a turn from the line said nothing about how long somebody takes (`turn_ends`). Before that it was as long as now. */
  {{{6, 6}}, {"1 qac5000.", "1 hc5000Lc500Ur.", "2 L.c310U."}},
  /* Four locks that are handed on, beside one that computes for long. When the line had its time behind each of those that were called the last of them waited for 0.56 s. */
  {{{142, 142}}, {"2 L.|c310UL", "2 L1.|c310U1L1", "2 L2.|c310U2L2", "2 L3.|c310U3L3", "1 c140000."}},
  /* One of those that hand on a lock took long before it began to wait for it. When that counted while it was called (`line_first`), it never had its turn either (1.06 s). */
  {{{2, 2}}, {"1 L.c500U", "1 Lc500U.", "1 c2000."}},
  /* Eight that wait for one `Channel`, beside turns that take long, and 300 whose own are short. When the next one was only called once the one before it had its turn (`is_long_way`), the last one waited for 0.6 and 1.1 s. */
  {{{100, 100}, {100, 100}}, {"2 c50000.", "8 c1n.", "8 gc1"}},
  {{{97, 97}, {104, 104}}, {"300 g1c290", "1 (n1)300."}},
  /* A lock that is handed on, with somebody in line. */
  {{{2, 2}}, {"1 L.c500U", "1 Lc500U", "1 c2000."}},
  {{{17, 17}}, {"2 L.|c500UL", "1 L.|c500nUL", "1 gc500", "4 c500."}},
  /* One that was quick so far computes for long with such a lock, and has two of these turns before anybody in line has one. If the next one went first only once, as was tried, it would have three (447 ms). */
  {{{299, 299}}, {"1 L|s149000UL", "1 L.|c10UL", "3 c1."}},
  /* One was quick so far, and now computes for 45 ms with a lock. Two wait for that one, and have it for 20 ms each. Somebody else was called for another lock before all that, and so goes in front of the line.
   * But who had been called by then was noted only when somebody looked, and while turns are short nobody does: so that one went behind the first of the two, who was called last (65 ms; `owes_none`). */
  {{{45, 45}}, {"1 L.(c1UL)9n2|c1UL", "1 L.|c1UL", "1 L1g2p1p1p1c45000U1p1|g1", "2 L1|c20000U1L1", "1 c1."}},
  /* The same, when 40,000 were called for that other lock before. With 16 bits for their number each of the two passed for one who had been called before the debt then, too, whenever that was. So they went in front
   * by turns, and somebody in line waited for 0.36 s. */
  {{{45, 45}}, {"1 L.(c1UL)20000n2|c1UL", "1 L.|c1UL", "1 L1g2p1p1p1c45000U1p1|g1", "2 L1|c20000U1L1", "1 c1."}},
  /* A lock that is handed on, beside one that has short turns and then a few long ones. What was owed to the line was kept while nobody looked, and each time that somebody did it was more. So once turns took long
   * whoever was next for the lock stood in line until all of that was paid (0.43 s, and 12 s where turns had been short for 12 s before). */
  {{{43, 43}}, {"2 L.|c21353UL", "1 s7123."}},
  /* A lock that is handed on, beside many that are quick. Somebody looked for 32 turns and no longer, however many stood in line, and behind that the two with the lock went in front again (200 ms, and 600 beside 95). */
  {{{100, 100}}, {"2 L.|c50000UL", "22 c10."}},
  /* Somebody waits for a `Channel` beside two that hand on a lock. That nothing is owed any more as soon as all in line had a turn was tried: here nobody stands there, so these two went first 32 times, and whoever the
   * `Channel` woke waited in front (595 ms). */
  {{{35, 35}}, {"1 hc1r", "2 L1.|c17503U1L1", "1 qac3901."}},
  /* Two that talk to each other go in front of the line, but not for ever, and not once one of them takes long. */
  {{{22, 27}, {28, 28}}, {"4 c5000.", "1 c200qa", "1 hc200r"}},
  {{{170, 185}, {170, 185}}, {"1 c85000qa", "1 hc1r", "1 c15000."}},
  {{{297, 297}, {297, 297}}, {"1 c70.", "1 c1000.", "1 c148000q1a1", "1 h1c1r1", "1 c200qa", "1 hrc200"}},
  /* Their thread sleeps in between, and somebody outside wakes the first one. That one wakes another, or starts one, and then one of which all know that it takes long. */
  {{{41, 41}, {40, 40}}, {"1 zn1c40000n2gc40000", "1 g2c1000n", "1 g1c1"}},
  {{{125, 125}, {5, 5}}, {"1 zc5000n2zc5000n2zc5000n2zc5000n2|z+500c5000n2", "1 g2c120000"}},
  /* One of two that talk to each other starts others all the time. */
  {{{17, 17}, {39, 36}}, {"1 +100c200qa", "1 hc200r", "2 c5000."}},
};
enum { PROGRAMS = (int)(sizeof g_programs / sizeof *g_programs) };
