/* Several tasks send on one connection. A part of `pion_aio.c`, in front of its direct calls, and the same on every system.
 *
 * One at a time is at it (`slot.line`), and while nobody else comes that costs two steps on one word. Whoever comes meanwhile
 * waits in a line, each on a stack of its own (`sending`). The first of them leads once the one before is through: it hands
 * what all of them have to the system in one call and tells those whose part went. When its own did, it goes, and the next
 * one leads. So nobody works for the others for longer than for itself, and each is woken once.
 *
 * All behind the one that leads next wait until that one goes on. With several cores somebody may compute at its thread by
 * then, for as long as it likes. So it goes on there only if that thread has nothing to do or comes to it soon, and else at
 * another one (`call_next`). One that cannot move waits for its thread all the same, and so do those behind it: one with a
 * limit or a group of its own, one that `stays`, one that is called by somebody who may not run it (`may_run`), a thread
 * without tasks for example, and all where tasks never move (one core, an older runtime). And one that leads and waits until
 * the peer has made room, since its thread alone is told of that.
 *
 * Whoever waits until the peer has made room has its own part with the system and no other. Those of others go there only in
 * a call that does not wait (`send_now`). So one that is in the line can leave it at once, for a cancel or a limit, and none
 * leaves while the system still reads what belongs to it.
 *
 * A part that has begun goes out whole, or the peer would find half of one in front of all that comes behind. What is left of
 * it when its task leaves is copied (`rest_of`) and stands in front of the line: it goes out first when the next one leads.
 * Where that would be too much, nothing goes out on this connection any more. */
#define SEND_MOST 64           /* parts in one call, */
#define SEND_BYTES (256 << 10) /* and together so much; a larger one goes alone */
#define REST_MOST (1 << 20)    /* to keep more for a peer that does not read would let a few of those use up the memory */
/* `slot.line`: nobody is at it; one is, and nobody came meanwhile; one is, and has to look who waits; nobody, but something is
 * left. The first two change without the lock, so with nobody else around it is never taken. */
enum { IN_LINE, WITH_SYSTEM, LEADS, TOLD };
typedef struct sending {
  struct sending *next, *before; /* a ring: the first one's `before` is the last. NULL: it is in no line */
  const uint8_t *p;
  int32_t len, done, res;
  _Atomic int32_t at;            /* with LEADS or TOLD its task goes on, and with TOLD its stack is gone: so that is written last */
  int32_t goes;                  /* why it wants to leave: the system had its part just then, so it is told when that is over */
  int32_t left;                  /* it is what is left of one that has gone, with the bytes behind it */
  int fd;                        /* what wakes one that is a thread */
#ifdef FIBERS
  fiber *f;                      /* NULL: a thread */
  int32_t posted;                /* another thread woke it */
  _Atomic int64_t beat;          /* its thread had changed tasks so often when it stopped */
#endif
} sending;
#ifdef _WIN32
typedef WSABUF part;
typedef ULONG part_len;
#define PART_LEN len
#define PART(at, n) ((part){(part_len)(n), (CHAR *)(uintptr_t)(at)})
#define END_SENDING(fd) shutdown(sock_of(fd), SD_SEND)
#else
typedef struct iovec part;
typedef size_t part_len;
#define PART_LEN iov_len
#define PART(at, n) ((part){(void *)(uintptr_t)(at), (part_len)(n)})
#define END_SENDING(fd) shutdown(fd, SHUT_WR)
#endif

#ifdef PION_AIO_TESTING
/* 1: what is left of a part is forgotten. 2: whoever goes when it was about to lead tells nobody. The tests have to see both. */
static _Atomic int32_t g_send_breaks;
void pion_aio_test_send_breaks(int32_t what);
void pion_aio_test_send_breaks(int32_t what) { atomic_store(&g_send_breaks, what); }
#define SEND_BREAKS(what) (atomic_load(&g_send_breaks) == (what))
/* 0: this one is about to lead, for at most `n` ms (-1: without a limit). 1: the system is about to get the parts of several, `n`
 * bytes together; it takes as many as `f` says, or fails with that. 2: this one wants to leave, and is about to look whether it
 * leads. 3: those that were told may be gone. */
typedef int64_t send_gap_f(int32_t at, int64_t n);
static send_gap_f *_Atomic g_send_gap;
void pion_aio_test_send_gap(send_gap_f *f);
void pion_aio_test_send_gap(send_gap_f *f) { atomic_store(&g_send_gap, f); }
static int64_t send_gap(int32_t at, int64_t n) {
  send_gap_f *f = atomic_load(&g_send_gap);
  if (!f) return n;
#ifdef FIBERS
  hooked(1);
#endif
  n = f(at, n);
#ifdef FIBERS
  hooked(-1);
#endif
  return n;
}
static int64_t ms_left(int64_t deadline) { return deadline == FOREVER ? -1 : deadline > now_ns() ? (deadline - now_ns()) / 1000000 + 1 : 0; }
/* How often the lock of a line was taken, a call had the parts of several, how many those were, one came into a line, was called
 * to lead, and wanted to leave while the system had its part. */
enum { LOCKS, TOGETHER, PARTS, CAME, CALLED, STAYED, COUNTS };
static _Atomic int64_t g_send_counts[COUNTS];
void pion_aio_test_send_counts(int64_t *out);
void pion_aio_test_send_counts(int64_t *out) { for (int i = 0; i < COUNTS; i++) out[i] = atomic_load(&g_send_counts[i]); }
#define SEND_COUNT(what, n) ((void)atomic_fetch_add(&g_send_counts[what], n))
int32_t pion_aio_test_send_line(int64_t h);
/* `slot.line`; -1: that slot does not lie on one line of the cache, which nothing but the time it takes would show. */
int32_t pion_aio_test_send_line(int64_t h) { return (uintptr_t)slot_at(h) % SLOT_SIZE ? -1 : atomic_load(&slot_at(h)->line); }
#else
#define SEND_BREAKS(what) 0
#define send_gap(at, n) ((void)0)
#define SEND_COUNT(what, n) ((void)0)
#endif

/* ---- The line ---- */
static mu g_lines[SHARED] = {[0 ... SHARED - 1] = MU_INIT}; /* under one only the `mu` of a thread is locked, and no call there waits */
static mu *line_lock(const slot *s) {
  mu *l = &g_lines[share_of(s)];
  SEND_COUNT(LOCKS, 1);
  mu_lock(l);
  INSIDE(1);
  return l;
}
static void line_unlock(mu *l) {
  INSIDE(-1);
  mu_unlock(l);
}
static void line_in(slot *s, sending *x, int front) {
  sending *f = s->first;
  if (f) {
    x->next = f;
    x->before = f->before;
    f->before = f->before->next = x;
  } else x->next = x->before = x;
  if (!f || front) s->first = x;
}
static void line_out(slot *s, sending *x) {
  if (x->next == x) s->first = NULL;
  else {
    x->before->next = x->next;
    x->next->before = x->before;
    if (s->first == x) s->first = x->next;
  }
  x->next = NULL;
}
#ifndef _WIN32
/* In the child of a `fork` nobody is at it, or in line. How far the one that was came only the parent knows. */
static void line_forked(slot *s) {
  if (atomic_load(&s->line) == LINE_LEFT) return;
  s->first = NULL;
  atomic_store(&s->line, LINE_FREE);
}
#endif
/* The first one that waits: what is left of one that has gone does not. */
static sending *line_next(const slot *s) {
  sending *x = s->first;
  return !x || !x->left ? x : x->next == x ? NULL : x->next;
}

/* ---- What others hear of it ----
 * All that is told in one hold of the lock comes at once: a thread whose tasks are among them gets them as one list and with
 * one signal, and that comes once the lock is free. */
#define NEWS_FOR 8
typedef struct {
  sending *told, **end; /* out of the line, by `next` */
  sending *leads;
#ifdef FIBERS
  sched *left_at;       /* the one that leads next goes on at this thread, which has to hear of it, */
  int32_t due;          /* or lies where others may take it, and one of those has to: see `seats_due` */
  int32_t n;
  struct { sched *s; fiber *first, *last; } to[NEWS_FOR];
#endif
} news;
static void news_none(news *w) {
  w->told = w->leads = NULL;
  w->end = &w->told;
#ifdef FIBERS
  w->left_at = NULL;
  w->n = w->due = 0;
#endif
}
#ifdef FIBERS
/* As `fiber_post`, but the signal comes later: to those that are still in `to` behind this. */
static void news_post(news *w) {
  int32_t quiet = 0;
  for (int32_t i = 0; i < w->n; i++) {
    sched *s = w->to[i].s;
    atomic_fetch_add(&s->posting, 1);
    fiber *had = atomic_load(&s->posted);
    do w->to[i].last->posted = had; while (!atomic_compare_exchange_weak(&s->posted, &had, w->to[i].first));
    if (had) {
      atomic_fetch_sub(&s->posting, 1);
      quiet++;
    } else w->to[i - quiet].s = s;
  }
  w->n -= quiet;
}
static void news_signal(news *w) {
  if (!w->n && !w->left_at) return;
  int64_t from = t_sched ? now_ns() : 0;
  POST_GAP();
  for (int32_t i = 0; i < w->n; i++) {
    sched_poke(w->to[i].s);
    atomic_fetch_sub(&w->to[i].s->posting, 1);
  }
  w->n = 0;
  if (w->left_at) fiber_told(w->left_at);
  if (from) told_since(from);
}
static void call_fiber(news *w, sending *x) {
  fiber *f = x->f;
  sched *s = atomic_load(&f->on);
  int32_t i = 0;
  if (s == t_sched) { fiber_resume(f); return; }
  x->posted = 1;
  while (i < w->n && w->to[i].s != s) i++;
  if (i == NEWS_FOR) {
    news_post(w);
    news_signal(w);
    i = 0;
  }
  if (i < w->n) w->to[i].last->posted = f;
  else {
    w->to[i].s = s;
    w->to[i].first = f;
    w->n++;
  }
  w->to[i].last = f;
}
#else
#define news_post(w) ((void)0)
#define news_signal(w) ((void)0)
#endif
static void call_up(news *w, sending *x) {
#ifdef FIBERS
  if (x->f) { call_fiber(w, x); return; }
#endif
  (void)w;
  poke(x->fd); /* before `at`, as all of this: behind that its descriptor may be another one */
}
#ifdef FIBERS
/* Whether that thread comes soon to this one of its own, which waits there: it has changed tasks since this one stopped, and since
 * it had nothing to do last, so they do not stay for long. Of the first one behind either nothing is known. Should one begin to
 * stay just then, this one waits for it. */
static int is_soon(int64_t beat, int64_t stopped, uint32_t rested) {
  uint32_t turns = (uint32_t)beat - rested;
  return beat - stopped > 1 && turns > 1 && turns < 0xf0000000; /* above that `rested` is the newer one: it has just begun again */
}
static int comes_soon(const sched *home, const sending *x) {
  int64_t beat = __atomic_load_n(&home->switches, __ATOMIC_SEQ_CST); /* first, so that `rested` is no older */
  return is_soon(beat, atomic_load_explicit(&x->beat, memory_order_relaxed), atomic_load_explicit(&home->rested, memory_order_relaxed));
}
#ifdef PION_AIO_TESTING
int32_t pion_aio_test_is_soon(int64_t beat, int64_t stopped, uint32_t rested);
int32_t pion_aio_test_is_soon(int64_t beat, int64_t stopped, uint32_t rested) { return is_soon(beat, stopped, rested); }
#endif
/* The one that leads next. It goes on at its own thread if that has nothing to do or comes to it soon. Else somebody may compute
 * there, and it goes on at this one, or where there is time, as if it had waited for a `Channel` (`fiber_along`). To take it along
 * each time would do as well, but took a key-value server 0.8% of its answers. One that is left at a thread that `rests` has
 * nothing to take back behind its wait (`posted`): that thread takes all that came before a task goes on there (`sched_rests`). */
static void call_next(news *w, sending *x) {
  fiber *f = x->f;
  io_t *call = NULL;
  sched *home = f ? atomic_load(&f->on) : NULL;
  int how = !f || home == t_sched ? NOT_ALONG : fiber_leave(f);
  if (how == NOT_ALONG && f && (home == t_sched || !comes_soon(home, x))) how = fiber_along(f, &call, 0);
  if (call) { seat_due(t_sched, call); w->due = 1; }
  if (how == NOT_ALONG) call_up(w, x);
  if (how == TO_TELL) w->left_at = home;
}
#else
#define call_next call_up
#endif
static void told(slot *s, sending *x, int32_t res, news *w) {
  line_out(s, x);
  x->res = res;
  *w->end = x;
  w->end = &x->next;
}
/* Lets go of the lock. The one that leads next comes behind those of the same thread that were told: they may be back with more
 * by then, which it takes along. (`news_post` puts them in front of it.) */
static void tell(mu *l, news *w) {
  *w->end = NULL;
  for (sending *x = w->told; x; x = x->next) call_up(w, x);
  if (w->leads) call_next(w, w->leads);
  news_post(w);
  for (sending *x = w->told, *next; x; x = next) {
    next = x->next;
    atomic_store_explicit(&x->at, TOLD, memory_order_release);
  }
  if (w->leads) {
    SEND_COUNT(CALLED, 1);
    atomic_store_explicit(&w->leads->at, LEADS, memory_order_release);
  }
  line_unlock(l);
  if (w->told) send_gap(3, 0);
  news_signal(w);
#ifdef FIBERS
  if (w->due) seats_due(t_sched);
#endif
}

/* ---- With the lead ---- */
/* Why one of which the system has nothing goes now, or 0. A cancel is told once, so only one that does go takes it (`now`). */
static AWAY int32_t why_go(slot *s, task *t, int64_t deadline, int now) {
  if (now ? take_cancel(t) : t && atomic_load(&t->cancel) == 1) return CANCELED;
  if (is_closing(s) || (t && atomic_load(&t->io->closing))) return CLOSED;
  return deadline != FOREVER && now_ns() >= deadline ? TIMED_OUT : 0;
}
/* The one that led is out of the line. */
static void pass_on(slot *s, news *w) {
  sending *x;
  while ((x = line_next(s)) && is_closing(s)) told(s, x, CLOSED, w); /* else each of them would lead only to find that out */
  if (x) w->leads = x;
  else atomic_store_explicit(&s->line, s->first ? LINE_LEFT : LINE_FREE, memory_order_release);
}
/* A copy of what is left of a part that has begun. NULL: nothing goes out here any more, so nothing comes behind half of one. But a
 * `close` in the child of a `fork` ends only what the child has of the connection. */
static sending *rest_of(slot *s, const sending *me, int32_t why) {
  int32_t n = me->len - me->done;
  sending *k = NULL;
  if (SEND_BREAKS(1)) return NULL;
  if ((why == CANCELED || why == TIMED_OUT) && n <= REST_MOST) k = malloc(sizeof *k + (size_t)n);
  if (!k && !(s->shared && why == CLOSED)) END_SENDING(s->fd);
  if (!k) return NULL;
  *k = (sending){.p = (const uint8_t *)(k + 1), .len = n, .left = 1, .fd = -1};
  memcpy(k + 1, me->p + me->done, (size_t)n);
  return k;
}
/* Whoever is at it goes, with `r`. */
static AWAY void lead_on(slot *s, sending *me, int32_t r) {
  news w;
  sending *k = r && me->done ? rest_of(s, me, r) : NULL;
  news_none(&w);
  mu *l = line_lock(s);
  if (me->next) line_out(s, me);
  if (k) line_in(s, k, 1);
  if (!r || !SEND_BREAKS(2)) pass_on(s, &w);
  tell(l, &w);
}

/* All of these, as far as the peer has room for them: how much went, or -errno, -EAGAIN when there is none. With `Fibers` too that
 * is a call of its own: in the ring they would be with the system until this thread asks it the next time, and a task that computes
 * here would hold up the limits of others elsewhere. */
static AWAY int32_t send_now(slot *s, part *v, int32_t n) {
  SEND_COUNT(TOGETHER, 1);
  SEND_COUNT(PARTS, n);
#ifdef PION_AIO_TESTING
  int64_t has = 0;
  for (int32_t i = 0; i < n; i++) has += (int64_t)v[i].PART_LEN;
  if ((has = send_gap(1, has)) <= 0) return has ? (int32_t)has : -EAGAIN;
  for (int32_t i = 0; i < n; has -= (int64_t)v[i++].PART_LEN) if (has <= (int64_t)v[i].PART_LEN) { v[i].PART_LEN = (part_len)has; n = i + 1; }
#endif
#ifdef _WIN32
  DWORD went;
  return WSASend(sock_of(s->fd), v, (DWORD)n, &went, 0, NULL, NULL) ? last_error() : (int32_t)went;
#else
  int32_t all = 0;
  for (int32_t i = 0; i < n; i++) all += (int32_t)v[i].iov_len;
  all = send_some(s, v, n, all);
  return all == NO_MEMORY ? -EAGAIN : all; /* `do_send` waits for either */
#endif
}
static AWAY int32_t send_alone(slot *s, task *t, sending *x, int64_t deadline) {
  int32_t done, r = do_send(s, t, x->p + x->done, x->len - x->done, deadline, &done);
  x->done += done;
  return r;
}
/* What goes along in the next call. With the lock. */
static int32_t gather(sending *first, const sending *me, part *v) {
  sending *x = first;
  int32_t n = 0, all = 0, most = SEND_BYTES;
#ifndef _WIN32
  if (in_chains()) most = CHAIN;
#endif
  do {
    int32_t has = x->len - x->done;
    if (n && has > most - all) break;
    v[n++] = PART(x->p + x->done, has);
    all += has;
    if (x != me && !x->left) atomic_store_explicit(&x->at, WITH_SYSTEM, memory_order_relaxed);
  } while ((x = x->next) != first && n < SEND_MOST);
  return n;
}
/* What that call did for the first `n`: so much went, or it failed, for all of them. NULL: this one is through, as `res` says, and
 * the next one leads. Else the part that has to wait until the peer has made room: what is left of one that has gone, or its own. */
static AWAY sending *share_out(slot *s, sending *me, int32_t n, int32_t went) {
  news w;
  sending *over = NULL;
  int32_t failed = went >= 0 || went == -EAGAIN ? 0 : is_closing(s) ? CLOSED : went;
  if (went < 0) went = 0;
  news_none(&w);
  mu *l = line_lock(s);
  for (sending *x = s->first, *next; n > 0; n--, x = next) {
    int32_t has = x->len - x->done, some = went < has ? went : has;
    int through = some == has || (failed && !x->left && !x->done); /* one that has begun finds out by itself, and what then: `rest_of` */
    next = x->next;
    x->done += some;
    went -= some;
    if (x == me || x->left) {
      if (!through) continue;
      line_out(s, x);
      if (x == me) x->res = failed;
      else over = x;
    } else if (through) told(s, x, failed, &w);
    else if (x->goes && !x->done) told(s, x, x->goes, &w);
    else atomic_store_explicit(&x->at, IN_LINE, memory_order_relaxed);
  }
  sending *first = me->next ? s->first : NULL;
  if (!first) pass_on(s, &w);
  tell(l, &w);
  free(over);
  return first;
}
/* This one is at it, and in the line, behind nobody but what may be left of one that has gone. */
static AWAY int32_t lead(slot *s, task *t, sending *me, int64_t deadline) {
  part v[SEND_MOST];
  int32_t r;
  while (!(r = why_go(s, t, deadline ? deadline : FOREVER, 1))) { /* 0: it tries, and `do_send` says when it would have to wait */
    mu *l = line_lock(s);
    sending *x = s->first;
    int32_t n = gather(x, me, v);
    line_unlock(l);
    if (n > 1) {
      x = share_out(s, me, n, send_now(s, v, n));
      if (!x) return me->res;
    }
    if ((r = send_alone(s, t, x, deadline)) || x == me) break;
    l = line_lock(s);
    line_out(s, x);
    line_unlock(l);
    free(x);
  }
  lead_on(s, me, r);
  return r;
}

/* ---- In the line ---- */
/* Until it is woken, was canceled or its time is over: whether its descriptor told of something. A task may be at another thread
 * behind that. */
static AWAY int line_sleep(sending *me, int64_t deadline) {
#ifdef FIBERS
  if (me->f) {
    atomic_store_explicit(&me->beat, SWITCHES(t_sched), memory_order_relaxed);
    if (me->goes || deadline == FOREVER) fiber_wait(me->f, !me->goes);
    else fiber_sleep(deadline);
    return 0;
  }
#endif
  if (me->goes) deadline = FOREVER;
#ifdef _WIN32
  int heard = WaitForSingleObject(file_of(me->fd), ms_until(deadline)) == WAIT_OBJECT_0;
#else
  int heard = poll_until(&(struct pollfd){.fd = me->fd, .events = POLLIN}, 1, deadline) > 0;
#endif
  if (heard) drain(me->fd);
  return heard;
}
#ifdef FIBERS
/* Something else may have ended the wait at the same moment: nothing of this one may reach the next. */
static AWAY void line_left(const sending *me) {
  sched *s = atomic_load(&me->f->on); /* this thread, whichever it is by now */
  if (atomic_load(&s->posted)) sched_posted(s, me->f);
}
#endif
/* LEADS, or TOLD: it is out of the line, and `res` is what its call answers. */
static AWAY int32_t line_wait(slot *s, task *t, sending *me, int64_t deadline) {
  int32_t at;
  int slept = 0, heard = 0;
  while ((at = atomic_load_explicit(&me->at, memory_order_acquire)) < LEADS) {
    int32_t e = me->goes ? 0 : why_go(s, t, deadline, 0);
    if (e) send_gap(2, ms_left(deadline));
    if (e || slept) { /* whoever wakes it does that first, and writes `at` behind it with the lock */
      mu *l = line_lock(s);
      at = atomic_load_explicit(&me->at, memory_order_relaxed);
      if (at == WITH_SYSTEM && e) {
        me->goes = e;
        SEND_COUNT(STAYED, 1);
      }
      if (at == IN_LINE && e) {
        line_out(s, me);
        me->res = e;
        at = TOLD;
      }
      line_unlock(l);
      if (at >= LEADS) break;
    }
    heard = line_sleep(me, deadline);
    slept = 1;
  }
#ifdef FIBERS
  if (me->posted) line_left(me);
  if (me->f) heard = 1;
#endif
  if (!heard) drain(me->fd);
  if (me->res == CANCELED) why_go(s, t, FOREVER, 1);
  return at;
}
static AWAY int32_t send_behind(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline) {
  sending me = {.p = p, .len = len, .fd = -1};
  int thread = 1;
#ifdef FIBERS
  if (deadline ? waits_among() : t_sched != NULL) {
    me.f = t_sched->cur;
    if (!deadline) fiber_turn_amid(); /* it may go round without waiting */
    thread = 0;
  }
#endif
  if (thread && deadline && (me.fd = t ? wake_fd_of(t) : wake_new()) < 0) return me.fd;
  mu *l = line_lock(s);
  int32_t was = atomic_exchange_explicit(&s->line, LINE_SOME, memory_order_acquire), r;
  int32_t at = was == LINE_FREE || was == LINE_LEFT ? LEADS : IN_LINE;
  if (at == LEADS || deadline) line_in(s, &me, 0);
  if (at == IN_LINE && deadline) SEND_COUNT(CAME, 1);
  line_unlock(l);
  if (at == IN_LINE && !deadline) {
    if (!(r = why_go(s, t, FOREVER, 1))) r = TIMED_OUT;
  } else {
    if (at == IN_LINE) at = line_wait(s, t, &me, deadline);
    r = me.res;
    if (at == LEADS) {
      send_gap(0, ms_left(deadline));
      r = lead(s, t, &me, deadline);
    }
  }
  if (thread && !t) wake_free(me.fd);
  return r;
}
/* Not in `send_part`, since what it takes on the stack is one more line of the cache for each of a thousand tasks. */
static AWAY int32_t send_over(slot *s, const uint8_t *p, int32_t len, int32_t done, int32_t r) {
  lead_on(s, &(sending){.p = p, .len = len, .done = done}, r);
  return r;
}
static int32_t send_part(slot *s, task *t, const uint8_t *p, int32_t len, int64_t deadline) {
  int32_t was = LINE_FREE, done;
  if (!atomic_compare_exchange_strong_explicit(&s->line, &was, LINE_ONE, memory_order_acquire, memory_order_relaxed))
    return send_behind(s, t, p, len, deadline);
  int32_t r = do_send(s, t, p, len, deadline, &done);
  was = LINE_ONE;
  if ((r && done) || !atomic_compare_exchange_strong_explicit(&s->line, &was, LINE_FREE, memory_order_release, memory_order_relaxed))
    return send_over(s, p, len, done, r);
  return r;
}

/* ---- Non-blocking send ----
 * Sends what fits right now without waiting or taking a cancel, and never leaves a remainder of its own in `LINE_LEFT`.
 * While nobody sends and a canceled or timed-out `send` left bytes in `LINE_LEFT`, those go first and only this call's
 * own bytes are counted in the result. */
static AWAY int32_t try_send_over(slot *s, int32_t r) {
  sending me = {.fd = -1};
  lead_on(s, &me, 0); /* 0: never calls `rest_of`, never leaves `LINE_LEFT`, always hands the lead on */
  return r;
}
/* As much of that as goes now, or why nothing does. In chains one call takes no more than what goes whole, and Windows takes all
 * that it is given while there is any room: so there it goes in pieces, for as long as each of them went. */
#ifdef _WIN32
#define in_pieces() 0
#else
#define in_pieces() in_chains()
#endif
static AWAY int32_t send_fits(slot *s, const uint8_t *p, int32_t len) {
  int32_t done = 0, has, r;
  do {
    has = len - done;
#ifdef _WIN32
    if (has > SEND_PIECE) has = SEND_PIECE;
#endif
    part v = PART(p + done, has);
    if ((r = send_now(s, &v, 1)) > 0) done += r;
  } while (r > 0 && done < len && (r == has || in_pieces()));
  return done ? done : r;
}
static AWAY int32_t try_send_behind(slot *s, const uint8_t *p, int32_t len, int32_t was) {
  if (was != LINE_LEFT) return is_closing(s) ? CLOSED : 0;
  mu *l = line_lock(s);
  int32_t now = atomic_load_explicit(&s->line, memory_order_relaxed);
  if ((now != LINE_FREE && now != LINE_LEFT) ||
      !atomic_compare_exchange_strong_explicit(&s->line, &now, LINE_SOME, memory_order_acquire, memory_order_relaxed)) {
    line_unlock(l);
    return is_closing(s) ? CLOSED : 0;
  }
  sending *left = s->first;
  int32_t left_rem = left ? left->len - left->done : 0;
  line_unlock(l);
  /* `s->line` is LINE_SOME and nobody else touches `left` until `pass_on`; waiters append behind it and sleep. */
  int32_t went = 0, own = 0;
  sending *over = NULL;
  if (is_closing(s)) went = -EAGAIN;
  else if (left && !in_pieces() && len <= SEND_BYTES - left_rem) {
    part v[2] = {PART(left->p + left->done, left_rem), PART(p, len)};
    went = send_now(s, v, 2);
  } else {
    if (left) went = send_fits(s, left->p + left->done, left_rem);
    if (went == left_rem) own = is_closing(s) ? -EAGAIN : send_fits(s, p, len);
  }
  int32_t failed = went < 0 ? went : own < 0 ? own : 0;
  if (failed) failed = is_closing(s) ? CLOSED : failed == -EAGAIN ? 0 : failed;
  if (went < 0) went = 0;
  if (own > 0) went += own;
  int32_t left_done = went < left_rem ? went : left_rem;
  int32_t me_done = went - left_done;
  if (!failed && !me_done && is_closing(s)) failed = CLOSED;
  news w;
  news_none(&w);
  l = line_lock(s);
  if (left) {
    left->done += left_done;
    if (left->done == left->len) {
      line_out(s, left);
      over = left;
    }
  }
  pass_on(s, &w);
  tell(l, &w);
  free(over);
  return failed ? failed : me_done;
}
static int32_t try_send_part(slot *s, const uint8_t *p, int32_t len) {
  if (is_closing(s)) return CLOSED;
  int32_t was = LINE_FREE;
  if (!atomic_compare_exchange_strong_explicit(&s->line, &was, LINE_ONE, memory_order_acquire, memory_order_relaxed))
    return try_send_behind(s, p, len, was);
  int32_t went = send_fits(s, p, len);
  int32_t r = went > 0 ? went : is_closing(s) ? CLOSED : went == -EAGAIN ? 0 : went;
  was = LINE_ONE;
  if (!atomic_compare_exchange_strong_explicit(&s->line, &was, LINE_FREE, memory_order_release, memory_order_relaxed))
    return try_send_over(s, r);
  return r;
}
