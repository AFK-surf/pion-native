/* What a socket itself tells the port of a thread: `ProcessSocketNotifications`, from Windows 11 and Server 2022 on. A part of
 * `pion_aio_fiber_afd.h`, whose questions stay for all else.
 *
 * What tasks wait for goes along when their thread asks its port the next time (`wants`), once for all who wait for the same
 * socket, and is over by being told: so no wait takes a call of its own. The system keeps one such note for each socket, at the
 * port that asked first, and refuses it to any other until it was dropped there and the packet that says so was taken there. That
 * port's thread is the socket's `home`, and it alone tells the system of this socket. A task that waits at another thread asks
 * AFD. When that happens `AWAY_FOR` times in a row, the home is asked to let go of the socket, and who waits next is its next
 * one. What the home of a socket left behind, whose thread is over, the next one takes over by itself.
 *
 * And right behind that packet the system may refuse the socket all the same, even at the port that had it: when something comes
 * just as the note is dropped, it says that this is gone before it is through with it. That took 0.2 ms at most (Server 2025). So a
 * refusal holds for one wait, which asks AFD, and at the `AWAY_FOR`th behind it the socket has a home again. The call that tells of
 * the socket is the one that waits, too, and says that it was refused only when it comes back. So where that may be, since the socket
 * had a home before or was refused, it does not wait (`anew`), or the task would sleep until something else came for its thread, though
 * its data are there.
 *
 * Whoever waits keeps the socket open, and `wants` names none for which nobody does: another thread may be closing it, or have
 * the next one of that number by now. A packet has the handle for its key, so one that comes late counts for nothing. The
 * system does not tell when this side closes the socket or sends no more: `asks_end` puts a packet there.
 *
 * Before you change who tells the system of what, or when, change `pion_aio_notes_model.py` the same way and run it. */
enum { NOTE_IN = 1, NOTE_OUT = 2, NOTE_HANGUP = 4, NOTE_ERR = 0x40, NOTE_GONE = 0x80, NOTE_LEAVE = 1 << 30 /* our own */ };
enum { NOTE_ASK = 1, NOTE_DROP = 4 };
#define NOTE_ONCE (1 | 4) /* only once, and at once what is so already */
#define DROPPED (-1)      /* `armed` when the note was dropped: nobody asks for anything until the packet that says so came */
#define AWAY_FOR 3
#ifdef PION_AIO_TESTING
enum { NOTE_WAITS, NOTE_ELSEWHERE, NOTE_HOMES, NOTE_REFUSED, NOTE_LEAVES, HOMES_LEFT, NOTE_LATE, NOTE_COUNTS };
static _Atomic int32_t g_no_notes, g_spoil;
static _Atomic int64_t g_noted[NOTE_COUNTS];
void pion_aio_test_no_notes(int32_t yes) { atomic_store(&g_no_notes, yes); }
void pion_aio_test_spoil_note(void) { atomic_store(&g_spoil, 1); }
int64_t pion_aio_test_noted(int32_t what) { return atomic_load(&g_noted[what]); }
#define NOTED(what, n) ((void)atomic_fetch_add(&g_noted[what], n))
#define NO_NOTES() atomic_load(&g_no_notes)
#else
#define NOTED(what, n) ((void)0)
#define NO_NOTES() 0
#endif
typedef struct home {
  HANDLE port;
  _Atomic int32_t uses; /* its thread, and each socket whose home it is. The last one closes the port */
  _Atomic int32_t over; /* its thread is */
  mu mu;                /* then of whoever takes packets there */
} home;
static home g_nowhere; /* of a socket that the system refused a moment ago */
static void home_drop(home *h) {
  if (!h || h == &g_nowhere || atomic_fetch_sub(&h->uses, 1) != 1) return;
  CloseHandle(h->port);
  free(h);
  NOTED(HOMES_LEFT, -1);
}
static int64_t key_of(slot *s) { return handle_of(s, atomic_load(&s->state)); }
/* Nobody waits for it any more. But its home may just be about to drop its note, so that hears of it first. */
static void socket_end(slot *s) {
  home *left = NULL;
  gap(26);
  if (atomic_load(&s->home)) {
    mu_lock(&s->mu);
    left = atomic_exchange(&s->home, NULL);
    s->armed = 0;
    atomic_store(&s->elsewhere, 0);
    mu_unlock(&s->mu);
  }
  closesocket(sock_of(s->fd));
  gap(27);
  home_drop(left);
}
/* Whether the system has this it says itself: that nothing came. */
static void notes_begin(ring *r) {
  OVERLAPPED_ENTRY got;
  UINT32 n;
  if (!g_win.notify || !g_net.at_once || g_win.notify(r->port, 0, NULL, 0, 1, &got, &n) != WAIT_TIMEOUT || !(r->home = calloc(1, sizeof *r->home))) return;
  r->home->port = r->port;
  atomic_store(&r->home->uses, 1);
  mu_init(&r->home->mu);
  NOTED(HOMES_LEFT, 1);
}
/* 0: a packet with NOTE_GONE comes to that port. */
static DWORD note_drop(const home *h, slot *s) {
  note x = {.socket = sock_of(s->fd), .key = key_of(s), .op = NOTE_DROP};
  DWORD e = g_win.notify(h->port, 1, &x, 0, 0, NULL, NULL);
#ifdef PION_AIO_TESTING
  if (e == WSAENOTSOCK || x.result == WSAENOTSOCK) { fprintf(stderr, "aio: the note of a socket was dropped behind its close\n"); abort(); }
#endif
  return e && e != WAIT_TIMEOUT ? e : x.result;
}
/* The thread of `h` is over: what lies at its port nobody else takes. */
static void home_empty(home *h, slot *s) {
  OVERLAPPED_ENTRY got[TURN];
  int64_t key = key_of(s);
  mu_lock(&h->mu);
  int looks = note_drop(h, s) ? 0 : 5; /* should the packet take a moment. With 0 there is none, or it lies there */
  for (ULONG n = 0;; n = 0) {
    if (GetQueuedCompletionStatusEx(h->port, got, TURN, &n, looks > 0, FALSE)) {
      for (ULONG i = 0; i < n; i++)
        if (got[i].lpCompletionKey == (ULONG_PTR)key && got[i].dwNumberOfBytesTransferred & NOTE_GONE) { looks = 0; s->let_go = key; }
    } else if (looks-- <= 0) break;
  }
  mu_unlock(&h->mu);
}
/* Whether this thread is the home of `s` from now on, which it was not. 2: and `s` had another home before, or was refused. */
static int home_here(ring *r, slot *s) {
  if (NO_NOTES()) return 0;
  mu_lock(&s->mu);
  home *h = atomic_load(&s->home), *left = NULL;
  int here = !h;
  if (h && atomic_load(&h->over)) {
    home_empty(h, s);
    left = h;
    here = 2;
  } else if (h && atomic_fetch_add(&s->elsewhere, 1) + 1 == AWAY_FOR) {
    if (h == &g_nowhere) here = 2;
    else {
      if (!PostQueuedCompletionStatus(h->port, NOTE_LEAVE, (ULONG_PTR)key_of(s), NULL)) atomic_store(&s->elsewhere, 0);
      NOTED(NOTE_LEAVES, 1);
    }
  }
  if (here) {
    atomic_fetch_add(&r->home->uses, 1);
    atomic_store(&s->home, r->home);
    s->armed = 0;
    atomic_store(&s->elsewhere, 0);
    NOTED(NOTE_HOMES, 1);
  }
  mu_unlock(&s->mu);
  home_drop(left);
  return here;
}

/* ---- Who waits ---- */
static void notes_pass(ring *r);
_Static_assert(WANTS <= INT16_MAX, "`slot.wanted` holds each place in `wants`");
/* Whoever waits for `s` here has asked for something that the system does not look for yet. */
static void note_want(ring *r, slot *s) {
  int32_t events = (s->waits[0] ? NOTE_IN | NOTE_HANGUP : 0) | (s->waits[1] ? NOTE_OUT : 0);
  if (!s->wanted) {
    if (!(events & ~s->armed)) return;
    if (r->nwants == WANTS) notes_pass(r);
    r->wants[r->nwants] = (note){.socket = sock_of(s->fd), .key = key_of(s), .op = NOTE_ASK, .trigger = NOTE_ONCE};
    r->anew |= s->let_go == r->wants[r->nwants].key;
    s->wanted = ++r->nwants;
  }
  r->wants[s->wanted - 1].events = (UINT16)events;
}
static void note_unwanted(ring *r, slot *s) {
  int32_t at = s->wanted - 1;
  s->wanted = 0;
  if (at == --r->nwants) return;
  r->wants[at] = r->wants[r->nwants];
  slot_at(r->wants[at].key)->wanted = at + 1;
}
/* Nobody waits for it here any more: those who wait elsewhere may ask anew. */
static void note_rests(slot *s) {
  if (atomic_load_explicit(&s->elsewhere, memory_order_relaxed) < 0) atomic_store(&s->elsewhere, 0);
}
static void note_left(ring *r, on_fd *x) {
  slot *s = x->of;
  if (!fd_part(&s->waits[x->side], x) || s->waits[!x->side]) return;
  if (s->wanted) note_unwanted(r, s);
  note_rests(s);
}
static void fiber_got(fiber *f, int32_t res);
static void notes_wake(on_fd *last, int32_t res) {
  on_fd *x = last ? last->next : NULL, *next;
  for (int more = x != NULL; more; x = next) {
    next = x->next;
    more = x != last;
    x->next = NULL; /* it is off the list */
    fiber_got(x->f, res);
  }
}
/* Those whom this concerns go on, if there are any. The socket may be gone with the last one, so nothing of it is touched behind that. */
static int notes_told(ring *r, slot *s, int32_t events, int32_t res) {
  on_fd *in = events & (NOTE_IN | NOTE_HANGUP | NOTE_ERR) ? s->waits[0] : NULL, *out = events & (NOTE_OUT | NOTE_ERR) ? s->waits[1] : NULL;
  if (in) s->waits[0] = NULL;
  if (out) s->waits[1] = NULL;
  if (s->waits[0] || s->waits[1]) note_want(r, s);
  else {
    if (s->wanted) note_unwanted(r, s);
    note_rests(s);
  }
  notes_wake(in, res);
  notes_wake(out, res);
  return in || out;
}
/* A packet with a handle for its key. Whether somebody goes on for it. */
static int note_came(ring *r, int64_t key, int32_t events) {
  slot *s = slot_at(key);
  int here = 0, goes = 0;
  mu_lock(&s->mu);
  if (atomic_load(&s->home) == r->home && key_of(s) == key) { /* so it is open: `socket_end` */
    here = s->waits[0] || s->waits[1];
    if (events == NOTE_LEAVE) {
      if (!here && s->armed != DROPPED) {
        s->armed = note_drop(r->home, s) ? 0 : DROPPED;
        goes = !s->armed; /* the system has not heard of it yet */
      }
    } else if (s->armed != DROPPED || events & NOTE_GONE) {
      goes = s->armed == DROPPED && !here;
      s->armed = 0;
      if (events & NOTE_GONE) s->let_go = key;
    }
    if (events & (NOTE_GONE | NOTE_LEAVE)) atomic_store(&s->elsewhere, INT32_MIN); /* nobody asks again before whoever waits here is through (`note_rests`), or it has another home */
    if (goes) atomic_store(&s->home, NULL);
  }
  mu_unlock(&s->mu);
  if (goes) home_drop(r->home);
  return here && notes_told(r, s, events, 0);
}

#ifdef PION_AIO_TESTING
void pion_aio_test_note(int64_t key, int32_t events) { note_came(&t_sched->r, key, events); }
#endif

/* ---- Telling the system ---- */
/* It was asked for all of `wants`. `e`: and refused them all, since there was one that it does not take. */
static void notes_passed(ring *r, DWORD e) {
  int32_t n = r->nwants;
  for (int32_t i = 0; i < n; i++) slot_at(r->wants[i].key)->wanted = 0;
  for (int32_t i = 0; i < n; i++) {
    note *x = &r->wants[i];
    slot *s = slot_at(x->key);
    if (e) {
      x->result = 0;
      DWORD one = g_win.notify(r->port, 1, x, 0, 0, NULL, NULL);
      if (one && one != WAIT_TIMEOUT) x->result = one;
    }
    if (!x->result) { s->armed = x->events; s->let_go = 0; continue; }
    NOTED(x->result == WSAEINVAL && s->let_go == x->key ? NOTE_LATE : NOTE_REFUSED, 1);
    on_fd *in = s->waits[0], *out = s->waits[1];
    s->waits[0] = s->waits[1] = NULL; /* before another thread may be the next home, whose own tasks stand there then */
    mu_lock(&s->mu);
    home *left = atomic_exchange(&s->home, &g_nowhere);
    atomic_store(&s->elsewhere, 0); /* others may have waited meanwhile: with `AWAY_FOR` of them it would never have a home again */
    mu_unlock(&s->mu);
    gap(52);
    home_drop(left);
    notes_wake(in, -EAGAIN); /* they ask AFD, so nothing comes to `wants` meanwhile. With the last of them the socket may be gone */
    notes_wake(out, -EAGAIN);
  }
  r->nwants = 0;
}
/* What is new goes along, and `got` has what came. `room` 0: nothing is taken. */
static DWORD port_ask(ring *r, OVERLAPPED_ENTRY *got, ULONG room, ULONG *n, DWORD ms) {
  *n = 0;
  if (!r->home) return GetQueuedCompletionStatusEx(r->port, got, room, n, ms, FALSE) ? 0 : GetLastError();
  UINT32 came = 0, new = (UINT32)r->nwants;
#ifdef PION_AIO_TESTING
  if (new && atomic_exchange(&g_spoil, 0)) r->wants[0].socket = INVALID_SOCKET;
#endif
  if (new && r->anew) ms = 0;
  r->anew = 0;
  DWORD e = g_win.notify(r->port, new, new ? r->wants : NULL, ms, room, got, room ? &came : NULL);
  if (!e) *n = came;
  if (!new) return e;
  notes_passed(r, e == WAIT_TIMEOUT ? 0 : e);
  return e ? WAIT_TIMEOUT : 0;
}
static void notes_pass(ring *r) {
  ULONG n;
  port_ask(r, NULL, 0, &n, 0);
}
/* The running task waits for `of`, whose home is here. 0: it is elsewhere, and somebody else has to be asked. */
static int note_wait(sched *s, slot *of, int side) {
  ring *r = &s->r;
  int here = 1;
  if (atomic_load(&of->home) == r->home) {
    if (atomic_load_explicit(&of->elsewhere, memory_order_relaxed)) atomic_store(&of->elsewhere, 0);
  } else if (!(here = home_here(r, of))) { NOTED(NOTE_ELSEWHERE, 1); return 0; }
  on_fd *x = &s->cur->w.at;
  *x = (on_fd){.f = s->cur, .of = of, .side = side};
  fd_join(&of->waits[side], x);
  note_want(r, of);
  r->anew |= here == 2; /* else `let_go` says it */
  NOTED(NOTE_WAITS, 1);
  return 1;
}
