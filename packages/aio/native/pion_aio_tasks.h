/* What every task of the program waits for, and where: the text of `io.tasks()`. A part of `pion_aio.c`, behind everything in which
 * a task may wait. `pion_aio_symbols.h` has the names.
 *
 * It is there for a program that hangs, so it counts on nothing that such a program may still have: the thread that prints takes
 * no lock of the program, asks `malloc` for nothing and waits for no task. The signal only writes to a non-blocking pipe.
 * So all that it looks at may change meanwhile, or be gone:
 *
 * - What may be gone (a task, its stack, what a thread keeps) it never reads itself. The system copies it, which answers with an
 *   error where there is no memory (`peek`). Whatever is taken apart here is that copy, within its bounds.
 * - Whether a copy shows one moment is told by the thread at which that task waits. That one says to whom it goes (`cur`) and counts its
 *   `switches` before it leaves a task, and writes down which task it runs (`t_task`, where `runs` says) once it is at the next one,
 *   as it would without all this. So when it was at another one at both ends of the copy, and has not counted further, all that wait
 *   there lay still meanwhile (`look_judge`). In which order the pieces are copied is what counts there (`look_add`).
 *   `pion_aio_tasks_model.py` goes through every one that may come of it: whoever changes that, or a switch, goes there first.
 * - One that never lies still for long enough counts as one that runs. What cannot be told is left out, or said to be unknown. */
/* As in `rings_give_way`, but never wait even for the lock of the kept rings. A thread that prints on a signal
 * already has everything it needs, including these mappings and descriptors. */
#if defined(__linux__) && defined(FIBERS)
static int room_retry(int err) {
  if (err != EMFILE && err != ENFILE && err != ENOMEM) return 0;
  if (!pthread_mutex_trylock(&g_watch_lock)) {
    rings_return(1);
    pthread_mutex_unlock(&g_watch_lock);
  }
  OWN_ERRNO = err;
  return 1;
}
#else
#define room_retry(err) 0
#endif
#include "pion_aio_symbols.h"

/* ---- When the program is stopped ---- */
/* `tools/aio_tasks.py` has to find the tasks even in a core of a program that never asked for a list.
 * Keep just these addresses and offsets in such a program. A section has a name even after `strip`.
 * Change the number in both places if how to read them changes. */
#ifdef FIBERS
#if defined(__APPLE__)
__attribute__((used, section("__DATA,__aio_tasks")))
#elif defined(_WIN32)
__attribute__((used, section(".aiotask")))
#else
#if defined(__has_attribute)
#if __has_attribute(retain)
__attribute__((retain))
#endif
#endif
__attribute__((used, section(".aiotask")))
#endif
static struct {
  char name[8];
  const void *slots, *used, *watched;
  uint32_t fields[36];
} g_task_layout = {
  {'A', 'i', 'o', 'L', 'i', 's', 't', '3'}, g_slots, &g_used, &g_watched,
  { CHUNK, SLOTS, SLOT_BITS, GEN_AT, CLOSING, K_TASK, PION_AIO_FIBERS,
    sizeof(slot), offsetof(slot, state), offsetof(slot, kind), offsetof(slot, p),
    offsetof(task, self), offsetof(task, over), offsetof(task, io), offsetof(task, fib), offsetof(io_t, mode),
    offsetof(fiber, at.sp), offsetof(fiber, at.bp), offsetof(fiber, on), offsetof(fiber, of),
    offsetof(fiber, run), offsetof(fiber, closure), offsetof(fiber, stack),
    offsetof(sched, cur), offsetof(sched, asleep), offsetof(sched, first), offsetof(sched, next), offsetof(sched, seats),
    offsetof(seat, hired), offsetof(sched, runs),
    offsetof(fiber, as), offsetof(fiber, nth), offsetof(sched, number), NUMBERS,
    offsetof(fiber, t), offsetof(sched, idler) }
};
#endif

/* ---- Copies ---- */
#ifdef _WIN32
typedef struct { void *iov_base; size_t iov_len; } slice;
typedef struct { int none; } tube;
static int32_t tube_open(tube *t) { t->none = 0; return 0; }
static void tube_close(tube *t) { (void)t; }
#else
typedef struct iovec slice;
typedef struct { int out, in; } tube; /* a pipe */
static void tube_close(tube *t) {
  close(t->out);
  close(t->in);
}
static int tube_ends(int p[2]) {
#ifdef __linux__
  if (pipe2(p, O_CLOEXEC | O_NONBLOCK)) return -1;
#else
  if (pipe(p)) return -1;
#endif
  for (int i = 0; i < 2; i++) {
#ifndef __linux__
    if (fcntl(p[i], F_SETFD, FD_CLOEXEC) < 0 || fcntl(p[i], F_SETFL, O_NONBLOCK) < 0) goto failed;
#endif
    if (p[i] <= STDERR_FILENO) { /* Even when stderr was closed, printing must not write into one of these. */
      int fd = fcntl(p[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      if (fd < 0) goto failed;
      close(p[i]);
      p[i] = fd;
    }
  }
  return 0;
failed: {
    int e = OWN_ERRNO;
    close(p[0]);
    close(p[1]);
    OWN_ERRNO = e;
    return -1;
  }
}
static int32_t tube_open(tube *t) {
  int p[2];
  if (tube_ends(p) && !(room_retry(errno) && !tube_ends(p))) return -errno;
  *t = (tube){p[0], p[1]};
  return 0;
}
#if defined(__APPLE__) && (defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__))
/* The sanitizers follow the pointers given to writev. The kernel alone should do that: some of the
 * memory may be gone. Ask Mach directly in these builds. */
static ssize_t tube_copy(const tube *t, const slice *v, int n, char *to) {
  (void)t;
  ssize_t had = 0;
  for (int i = 0; i < n; i++) {
    vm_size_t got = 0;
    if (vm_read_overwrite(mach_task_self(), (vm_address_t)v[i].iov_base, v[i].iov_len, (vm_address_t)(to + had), &got) != KERN_SUCCESS)
      return had ? had : -1;
    had += (ssize_t)got;
    if (got < v[i].iov_len) break;
  }
  return had;
}
#else
static ssize_t tube_fill(const tube *t, const slice *v, int n) {
#ifdef __linux__
  return syscall(SYS_writev, t->in, v, n); /* the kernel alone should follow the pointers */
#else
  return writev(t->in, v, n);
#endif
}
/* So many bytes of them as the system could copy at once; -1: not even the first. */
static ssize_t tube_copy(const tube *t, const slice *v, int n, char *to) {
  ssize_t k, had = 0;
  while ((k = tube_fill(t, v, n)) < 0 && errno == EINTR) {}
  if (k < 0) { /* macOS leaves in there what came before the one that is gone */
    char rest[512];
    ssize_t r;
    do r = read(t->out, rest, sizeof rest); while (r > 0 || (r < 0 && errno == EINTR));
    return -1;
  }
  while (had < k) {
    ssize_t r = read(t->out, to + had, (size_t)(k - had));
    if (r > 0) had += r;
    else if (!r || errno != EINTR) return -1;
  }
  return k;
}
#endif
#endif
#ifdef PION_AIO_TESTING
/* A test wants to know in front of which piece a copy is, or it goes on for so many bytes and then asks again. */
static void (*_Atomic g_on_piece)(const void *, size_t);
static _Atomic int32_t g_piece;
void pion_aio_test_on_piece(void (*f)(const void *, size_t), int32_t bytes) { atomic_store(&g_piece, bytes); atomic_store(&g_on_piece, f); }
static int piece_by_piece(slice *one) {
  void (*f)(const void *, size_t) = atomic_load(&g_on_piece);
  size_t most = (size_t)atomic_load(&g_piece);
  if (!f) return 0;
  if (most && one->iov_len > most) one->iov_len = most;
  hooked(1);
  f(one->iov_base, one->iov_len);
  hooked(-1);
  return 1;
}
#else
#define piece_by_piece(one) ((void)(one), 0)
#endif
#define PIECES 1000                  /* no system takes more than 1024 at once */
#define COPY_MOST ((size_t)64 << 10) /* and a pipe has room for no more than that */
/* Copies all of them in this order, one behind the other. Where something is not there, there are zeros instead, and `lost` says so. It
 * uses up `v`. */
static void peek(const tube *t, slice *v, int n, char *to, uint8_t *lost) {
  memset(lost, 0, (size_t)n);
#ifdef _WIN32
  (void)t;
  for (int i = 0; i < n; to += v[i++].iov_len) {
    slice part = v[i];
    size_t done = 0;
    while (!lost[i] && done < v[i].iov_len) {
      SIZE_T k = 0;
      (void)piece_by_piece(&part);
      lost[i] = !ReadProcessMemory(GetCurrentProcess(), part.iov_base, to + done, part.iov_len, &k);
      done += part.iov_len;
      part = (slice){(void *)((uintptr_t)v[i].iov_base + done), v[i].iov_len - done};
    }
    if (lost[i]) memset(to, 0, v[i].iov_len);
  }
#else
  for (int most = n; n;) {
    slice one = *v;
    int now = most < n ? most : n, alone = piece_by_piece(&one);
    if (alone) now = 1;
    ssize_t k = tube_copy(t, alone ? &one : v, now, to);
    if (!k && v->iov_len) k = -1; /* no progress */
    if (k < 0 && now > 1) { most = now / 2; continue; } /* one of them: which? */
    if (k < 0) {
      *lost = 1;
      k = (ssize_t)v->iov_len;
      memset(to, 0, (size_t)k);
      most = n;
    }
    to += k;
    for (; n && (size_t)k >= v->iov_len; n--, v++, lost++) k -= (ssize_t)v->iov_len;
    if (k) {
      v->iov_base = (void *)((uintptr_t)v->iov_base + (size_t)k);
      v->iov_len -= (size_t)k;
    }
  }
#endif
}
static int peek_one(const tube *t, const void *from, size_t n, void *to) { /* 0: it is not there */
  uint8_t lost;
  slice v = {(void *)(uintptr_t)from, n};
  peek(t, &v, 1, to, &lost);
  return !lost;
}

/* ---- What is known ---- */
#define NOWHERE UINT32_MAX /* a place whose address is unknown, also on systems without fibers */
#define DEEP 40        /* so many functions of a place are kept, */
#define SPOTS 8192    /* that many lists of places with the same low bits of their hash, */
#define SPOTS_TOLD 100 /* and so many are told */
#define THREADS_MOST 1024
#define TEXT_MOST ((size_t)2 << 20)
_Static_assert((PIECES / 2) * sizeof(task) <= COPY_MOST, "`tasks_sort` asks for so many at once");
/* `IS_LOST`: it waits, but it cannot be told where; `IS_HELD`: nor by whom, since its thread stands in the middle of a switch. The last
 * two are what threads do outside of any task. */
enum { IS_RUNNING, IS_WAITING, IS_LOST, IS_HELD, IS_UNBEGUN, OUT_RUNNING, OUT_WAITING, SPOT_KINDS };
/* Where some of them are. Addresses count from `program.text` on. */
typedef struct {
  uint32_t n;   /* so many */
  uint32_t hash;
  int32_t next; /* one more than its number, or 0 */
  uint8_t kind, deep;
  uint8_t cut;  /* there is more behind the last one */
  uint32_t what; /* the function in which it waits: one of this package or, if it is called by another one, of C. IS_RUNNING, IS_LOST and IS_UNBEGUN
                  * without a place: with which one the task begins. NOWHERE: not known */
  uint32_t at[DEEP]; /* where each function around that goes on, from the innermost */
} spot;
typedef struct {
  fiber *f;
  task *t;       /* NULL: what a thread does outside of any */
  sched *on;     /* its thread, when it was looked at last. NULL: it was not yet */
  task **runs;   /* where that one keeps which task it runs. NULL: not known yet */
  uintptr_t from, top; /* from here on its stack is to be copied; its end, 0: not known */
  uint64_t hash; /* of what was there the last time, 0: that does not count */
  int64_t id;    /* its handle, generation too: both `t` and `f` can already belong to the next task */
  int64_t seen;  /* the `switches` of its thread then */
  int32_t looks;
  uint8_t held;  /* so often in a row that thread stood in the same switch */
  uint8_t done;
} entry;
#define SET_ASIDE 2  /* `done`: for now */
#define LOOKS_MOST 8 /* whoever cannot be told by then has gone on each time */
#define PAUSES 8     /* 255 ms in all */
#define PAUSES_TASK 5 /* 31 ms: the others on its thread wait meanwhile */
/* What is known of a return address. That takes some microseconds to work out, and a thousand tasks have the same few. */
#define BACKS 8192
typedef struct {
  uint32_t at;    /* 0: nothing is here */
  uint32_t by;    /* not 0: this only says whether a call of that one leads there, and `has` is 1 or 0 */
  uint32_t start; /* of the function around it, 0: not known */
  uint32_t calls; /* what the call in front of it calls, or one of `NO_CALL` and `BY_POINTER` */
  uint32_t what;  /* what a task waits in that stopped there: this function or what it calls. NOWHERE: not known */
  int32_t has;    /* so much the function has on the stack there, and above that lies where it returns to itself */
  uint8_t pion;   /* it is one of Pion's, and told */
  uint8_t own;    /* and one of this package */
  uint8_t sure;   /* `has` is what the way from its beginning says */
  uint8_t tried;  /* of so many calls it was asked whether they lead there (`back_find`) */
} back;
#ifdef FIBERS
#include "pion_aio_code.h"
#define STACK_MOST ((size_t)16 << 10)
#define HEAD (offsetof(fiber, stack) + sizeof(stack *))
typedef struct { int64_t switches, enters; } counts;
typedef struct { uintptr_t asleep; task **runs; } state;
_Static_assert(offsetof(sched, enters) == offsetof(sched, switches) + offsetof(counts, enters), "as they lie in a `sched`");
_Static_assert(offsetof(sched, runs) == offsetof(sched, asleep) + offsetof(state, runs), "as they lie in a `sched`");
/* The pieces of a look, in this order. Behind the stack come the four of `rear`. While its thread is not known there is only the head. */
enum { P_COUNTS, P_STATE, P_CUR, P_RUNS, P_HEAD, P_STACK };
typedef struct { counts n; state is; fiber *cur; task *runs; } front;
typedef struct { uint32_t nth, beside; fiber *cur; task *runs; counts n; } rear; /* `beside`: what lies there in a fiber */
_Static_assert(offsetof(rear, cur) <= HEAD - offsetof(fiber, nth), "all of that lies in a fiber");
#define STACK_PIECES (STACK_MOST / 4096 + 1) /* of a stack whose end is not known: there it breaks off at a page */
#define LOOKS (PIECES / (P_STACK + 5))
/* arm64 may show what another thread wrote in another order. So there it counts only if two copies, one after the other, are alike. In
 * between all other threads halt for a moment, where the system can do that: what they wrote until then is there for the second one. */
#ifdef __aarch64__
#define TWICE 1
#else
#define TWICE 0
#endif
typedef struct { int32_t who, piece, nstack; uint32_t at, size; } look;
#define WORDS 64
#endif
typedef struct {
  const program *g;
  tube tube;
#ifndef _WIN32
  tube bell;           /* what `print_tasks` waits for */
#endif
  int32_t nspots, nbacks, nknown, pauses;
  uint32_t n[SPOT_KINDS];
  uint32_t threads;    /* tasks that are a thread each */
  int32_t nlooks, npieces;
  size_t used;         /* of `bytes` */
  size_t size;         /* of all of this */
  uint32_t root;       /* where the closure of a task returns to */
  int32_t index[SPOTS]; /* by `hash`, 0: free, else one more than its number */
  int32_t order[SPOTS_TOLD];
  spot *spots; /* beyond `all`: room for a place for every task, and for each thread */
  back backs[BACKS];
  slice pieces[PIECES];
  uint8_t lost[PIECES];
#ifdef FIBERS
  look looks[LOOKS];
  struct { const sched *s; task **runs; } words[WORDS]; /* `entry.runs` of the threads seen last. Only a guess: each copy says what is so */
#if READS_CODE
  ways ways;
#endif
#endif
  _Alignas(16) char bytes[COPY_MOST];
  char text[TEXT_MOST + 1];
  entry all[];
} listing;

/* A slot stays even when its task is gone. A task is published before its first step, and its slot marked closed
 * before another task can have either its record or its stack. */
static int still_there(const entry *w) {
  if (!w->id) return 1;
  uint64_t is = atomic_load_explicit(&slot_at(w->id)->state, memory_order_acquire);
  return !(is & CLOSING) && (is >> GEN_AT) == ((uint64_t)w->id >> SLOT_BITS);
}

#ifdef FIBERS
/* The number of this place. */
static int32_t spot_add(listing *l, const spot *is) {
  size_t deep = is->deep * sizeof is->at[0];
  uint32_t h = (2166136261u ^ is->kind) * 16777619u;
  h = (h ^ is->what) * 16777619u;
  for (int i = 0; i < is->deep; i++) h = (h ^ is->at[i]) * 16777619u;
  h ^= h >> 15;
  int32_t *head = &l->index[h % SPOTS];
  for (int32_t i = *head; i; i = l->spots[i - 1].next) {
    const spot *a = &l->spots[i - 1];
    if (a->hash == h && a->kind == is->kind && a->what == is->what && a->deep == is->deep && a->cut == is->cut && !memcmp(a->at, is->at, deep)) return i - 1;
  }
  spot *to = &l->spots[l->nspots];
  memcpy(to, is, offsetof(spot, at) + deep);
  to->n = 0;
  to->hash = h;
  to->next = *head;
  *head = ++l->nspots;
  return l->nspots - 1;
}
static void spot_count(listing *l, int32_t k, int kind) {
  l->n[kind]++;
  l->spots[k].n++;
}

/* ---- Places ---- */
/* What Pion calls a package or a closure. All else that has a name is C, or what C calls. */
static int is_pion(const char *raw) {
  span p = name_plain(raw);
  return eat(&p, "pion_pkg_") || eat(&p, "pion_clo_");
}
#if READS_CODE
/* Without a name a function of Pion is known by how it begins on Linux: push %rbp; mov %rsp, %rbp. 0: that is none. */
static uint32_t start_of(const program *g, uint32_t at) {
#ifndef _WIN32
  for (uint32_t i = 5; i < 1 << 16 && i < at; i++)
    if (!memcmp((const char *)g->text + at - i, "\x55\x48\x89\xe5", 4)) return at - i;
#endif
  (void)g, (void)at;
  return 0;
}
static void back_has(listing *l, back *b) {
  const program *g = l->g;
  ways *w = &l->ways;
  int named = b->start != 0;
  w->code = (const uint8_t *)g->text;
  w->size = (uint32_t)(g->end - g->text);
  ways_new(w);
  b->has = named ? NOT_KNOWN : way_go(w, ON_TO, b->at, 0, 0, 0);
  if (!named && b->has == NOT_KNOWN && (b->start = start_of(g, b->at))) {
    b->pion = 1;
    ways_new(w);
  }
  if (b->start && b->has == NOT_KNOWN) {
    int32_t next = named ? keys_find(g->starts, g->n, b->start) + 1 : g->n;
    b->has = way_go(w, ON_FROM, b->start, b->at, b->start, next < g->n ? (uint32_t)(g->starts[next] >> 32) : w->size);
    b->sure = named && b->has != NOT_KNOWN && !(b->has & OR_8_MORE);
  }
  if (named && b->has == NOT_KNOWN) b->has = way_go(w, ON_TO, b->at, 0, 0, 0);
  if (b->has == NOT_KNOWN && w->by_table != NOT_KNOWN && b->at < w->size && w->size - b->at >= INSN_MOST) { /* in Pion each piece of a function has as much there, */
    insn i = insn_at(w->code + b->at);
    int32_t more;
    insn_does(&i, &more);
    if (more >= -(1 << 28) && more <= (1 << 28)) b->has = w->by_table + (i.op == 0x81 || i.op == 0x83 ? -more : 0); /* and what the call was given on the stack goes right behind it */
  }
  if (b->has < 0) b->has = NOT_KNOWN;
}
#endif
/* Where that lies, or, with `at` 0, where it would. */
static back *back_at(listing *l, uint32_t at, uint32_t by) {
  uint32_t i = (at ^ at >> 12 ^ by * 2654435769u >> 12) % BACKS;
  while (l->backs[i].at && (l->backs[i].at != at || l->backs[i].by != by)) i = (i + 1) % BACKS;
  return &l->backs[i];
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_news;
int32_t pion_aio_test_news(void) { return atomic_exchange(&g_news, 0); } /* so many were worked out since the last call */
#define one_more_new() ((void)atomic_fetch_add(&g_news, 1))
#else
#define one_more_new() ((void)0)
#endif
/* One more. All of the others may be gone behind that. */
static back *back_new(listing *l, uint32_t at, uint32_t by) {
  one_more_new();
  if (l->nbacks == BACKS / 2) {
    memset(l->backs, 0, sizeof l->backs);
    l->nbacks = 0;
  }
  l->nbacks++;
  back *b = back_at(l, at, by);
  b->at = at;
  b->by = by;
  return b;
}
/* `at`: from `text` on. */
static const back *back_of(listing *l, uint32_t at) {
  const program *g = l->g;
  back *b = back_at(l, at, 0);
  if (b->at) return b;
  uintptr_t start = 0;
  const char *name = function_at(g, g->text + at - 1, &start); /* a call that never returns may be the last thing in there */
  b = back_new(l, at, 0);
  b->calls = call_before(g, at);
  b->pion = !name || is_pion(name);
  b->what = NOWHERE;
  if (name) {
    span p = name_plain(name), pkg;
    if (find((span){name, strlen(name)}, ".cold") == strlen(name)) b->start = (uint32_t)(start - g->text); /* else a piece of another one */
    b->own = b->start && eat(&p, "pion_") && eat_package(&p, &pkg) && pkg.n == 3 && !memcmp(pkg.s, "aio", 3);
    if (b->own) b->what = b->start;
    else if (b->calls < BY_POINTER) b->what = goes_to(g, &l->tube, b->calls);
  }
#if READS_CODE
#ifndef _WIN32
  if (!name) b->pion = 0; /* unless it begins as one of Pion does. Elsewhere nobody can tell, and all are told */
#endif
  back_has(l, b);
#endif
  return b;
}

typedef struct {
  const char *copy;
  uintptr_t from, top; /* so much was copied, */
  int all;             /* and that is up to the end of the stack */
} window;
static uintptr_t word_at(const window *k, uintptr_t at) { /* 0: that was not copied */
  uintptr_t v;
  if (at < k->from || at >= k->top || k->top - at < sizeof v) return 0;
  memcpy(&v, k->copy + (at - k->from), sizeof v);
  return v;
}
/* Where one stopped. `ip`: 0 if its thread sleeps there. Then `sp` is where the address lies to which the function that sleeps returns, and
 * nobody knows %rbp. */
typedef struct { uintptr_t sp, bp, ip; } stop;
#if READS_CODE
#define BUT_8(has) ((has) & ~OR_8_MORE)
/* Whether what the code says of `b` is so. Where it was not gone through from the beginning on, the one who called it has to show it: a
 * call of `to` leads there, with as much on the stack. Where a pointer leads nobody can tell. */
static int is_proven(listing *l, const back *b, uint32_t to) {
  ways *w = &l->ways;
  if (to == NO_CALL || !to) return 0;
  if (b->sure || to == BY_POINTER || to == b->start) return 1;
  const back *known = back_at(l, b->at, to);
  if (known->at) return known->has;
  ways_new(w);
  w->wants = b->has;
  int32_t has = way_go(w, ON_FROM, to, b->start ? b->start : b->at, 0, w->size);
  int is = has != NOT_KNOWN ? BUT_8(has) == (b->start ? 0 : BUT_8(b->has)) : w->by_pointer || (!b->start && w->by_table == b->has);
  back_new(l, b->at, to)->has = is;
  return is;
}
/* Of a function without a name whose end cannot be found either: up from `slot` to the first call that leads to `b`, with as much on the
 * stack as lies in between. That is the one it returns to. */
static int back_find(listing *l, back *b, const window *k, uintptr_t slot) {
  ways *w = &l->ways;
  back *kept = back_at(l, b->at, 0);
  if (b->start || !kept->at) return 0;
  for (uintptr_t at = slot; at < k->top && k->top - at >= 8 && kept->tried < 32; at += 8) {
    uint32_t v = code_at(l->g, word_at(k, at)), to = v ? call_before(l->g, v) : NO_CALL;
    if (to >= BY_POINTER) continue;
    kept->tried++;
    ways_new(w);
    int32_t has = way_go(w, ON_FROM, to, b->at, 0, w->size);
    if (has < 0 || (at != slot + (uint32_t)BUT_8(has) && !(has & OR_8_MORE && at == slot + (uint32_t)BUT_8(has) + 8))) continue;
    b->has = kept->has = has;
    back_new(l, b->at, to)->has = 1;
    return 1;
  }
  return 0;
}
/* Up from there, from one return address to the next, to where a task began, or to where somebody called this program. */
static int spot_walk(listing *l, const window *k, const stop *by, int task, spot *is) {
  uintptr_t slot = by->sp;
  uint32_t at = code_at(l->g, by->ip);
  back b = {0};
  is->deep = 0;
  is->cut = 1;
  if (by->ip && !at) return 0;
  if (at) b = *back_of(l, at);
  b.sure = 1; /* that is where the switch goes on, and nobody was called there */
  while (b.has != NOT_KNOWN || back_find(l, &b, k, slot)) {
    if (slot >= k->top || k->top - slot < (uint32_t)BUT_8(b.has) + (uintptr_t)8) break;
    slot += (uint32_t)BUT_8(b.has);
    at = code_at(l->g, word_at(k, slot));
    if (b.has & OR_8_MORE && at != l->root && !(at && is_proven(l, &b, back_of(l, at)->calls))) {
      if (k->top - slot < 16) break;
      at = code_at(l->g, word_at(k, slot += 8));
    }
    if (!at || at == l->root) { is->cut = at ? 0 : task || slot >= k->top; break; }
    back up = *back_of(l, at);
    if (!is_proven(l, &b, up.calls)) break;
    if (up.pion) {
      if (is->deep == DEEP) break;
      is->at[is->deep++] = at;
    }
    slot += 8;
    b = up;
  }
  return is->deep > 0;
}
#else
/* Every function has a frame, that of C too, and the register leads from one to the next. */
static int spot_walk(listing *l, const window *k, const stop *by, int task, spot *is) {
  uintptr_t bp = by->bp;
  is->deep = 0;
  is->cut = 1;
  while (bp % 8 == 0 && bp >= k->from) {
    if (bp > k->top || k->top - bp < 16) { is->cut = !k->all; break; }
    uintptr_t v = word_at(k, bp + 8), up = word_at(k, bp);
#ifdef __aarch64__
    v &= ((uintptr_t)1 << 48) - 1; /* without what signs it */
#endif
    uint32_t at = code_at(l->g, v);
    if (at && at == l->root) { is->cut = 0; break; }
    if (at && back_of(l, at)->pion) {
      if (is->deep == DEEP) break;
      is->at[is->deep++] = at;
    }
    if (up <= bp) { is->cut = task || up; break; }
    bp = up;
  }
  return is->deep > 0;
}
#endif
/* What it waits in is said best by a function of this package. Else by what it called, which is C. */
static void spot_what(listing *l, spot *is) {
  const back *b = back_of(l, is->at[0]);
  is->what = b->what;
  if (b->own) memmove(is->at, is->at + 1, --is->deep * sizeof is->at[0]);
}
/* The number of the place; -1: nothing is to be found there. */
static int32_t spot_find(listing *l, const window *k, const stop *by, const entry *w, int kind) {
  spot is = {.kind = (uint8_t)kind};
  if (!spot_walk(l, k, by, w->t != NULL, &is)) return -1;
  spot_what(l, &is);
  return spot_add(l, &is);
}

/* ---- Looks ---- */
static void piece_add(listing *l, const void *from, size_t n) {
  l->pieces[l->npieces++] = (slice){(void *)(uintptr_t)from, n};
  l->used += n;
}
/* So much of a stack is copied. One whose end is not known (`top` 0) goes page by page, and what is there ends at the first that
 * is not. */
static size_t stack_size(uintptr_t from, uintptr_t top) { return top && top - from < STACK_MOST ? top - from : STACK_MOST; }
static size_t pages_upto(uintptr_t from, size_t size, int32_t n) {
  size_t all = n ? (size_t)n * 4096 - from % 4096 : 0;
  return all < size ? all : size;
}
static int32_t stack_add(listing *l, uintptr_t from, uintptr_t top, size_t size) {
  int32_t n = top ? 1 : STACK_PIECES;
  if (top) piece_add(l, (void *)from, size);
  for (int32_t i = 0; !top && i < n; i++) piece_add(l, (void *)(from + pages_upto(from, size, i)), pages_upto(from, size, i + 1) - pages_upto(from, size, i));
  return n;
}
static window stack_got(const char *copy, const uint8_t *lost, uintptr_t from, uintptr_t top, size_t size) {
  int32_t n = 0;
  if (top) return (window){copy, from, *lost ? from : from + size, from + size == top};
  while (n < (int32_t)STACK_PIECES && !lost[n]) n++;
  return (window){copy, from, from + pages_upto(from, size, n), n < (int32_t)STACK_PIECES};
}

/* Work out an address as a number. The object may already be gone, even where this puts it within reach of `peek`. */
#define FIELD_OF(base, type, field) ((void *)((uintptr_t)(base) + offsetof(type, field)))
/* The closure with which the task began. 0: not known, or it is over by now. */
static uint32_t closure_of(listing *l, const entry *w) {
  void *closure, *code;
  struct { void *code; task *of; } got;
  uint8_t lost[2];
  if (!w->t || !peek_one(&l->tube, FIELD_OF(w->f, fiber, closure), sizeof closure, &closure)) return 0;
  slice v[] = {{closure, sizeof code}, {FIELD_OF(w->f, fiber, of), sizeof(task *)}};
  peek(&l->tube, v, 2, (char *)&got, lost); /* in this order: while that is still its task, it has not let go of the closure */
  code = got.code;
  return lost[0] || lost[1] || got.of != w->t ? 0 : code_at(l->g, (uintptr_t)code);
}
/* All that can be said of this one is how it began. 0. */
static int entry_end(listing *l, entry *w, int kind) {
  uint32_t with = closure_of(l, w);
  spot is = {.kind = (uint8_t)kind, .what = with ? with : NOWHERE};
  w->done = 1;
  if ((w->t || kind == OUT_RUNNING) && still_there(w)) spot_count(l, spot_add(l, &is), kind);
  return 0;
}
#define WORD_OF(s) ((uintptr_t)(s) / 64 % WORDS)
static task **runs_of(const listing *l, const sched *s) { return l->words[WORD_OF(s)].s == s ? l->words[WORD_OF(s)].runs : NULL; }
static void runs_are(listing *l, const sched *s, task **runs) {
  l->words[WORD_OF(s)].s = s;
  l->words[WORD_OF(s)].runs = runs;
}
static int look_add(listing *l, int32_t who) { /* 0: this time there is no more room */
  const entry *w = &l->all[who];
  const sched *s = w->on;
  size_t size = s && w->from ? stack_size(w->from, w->top) : 0;
  if (l->nlooks == LOOKS || l->npieces + P_STACK + (int32_t)STACK_PIECES + 4 > PIECES || l->used + sizeof(front) + HEAD + size + sizeof(rear) > COPY_MOST) return 0;
  look *k = &l->looks[l->nlooks++];
  *k = (look){.who = who, .piece = l->npieces, .at = (uint32_t)l->used, .size = (uint32_t)size};
  if (!s) { /* that says at which thread it is, and nothing else can be asked before */
    piece_add(l, w->f, HEAD);
    return 1;
  }
  piece_add(l, FIELD_OF(s, sched, switches), sizeof(counts));
  piece_add(l, FIELD_OF(s, sched, asleep), sizeof(state));
  piece_add(l, FIELD_OF(s, sched, cur), sizeof(fiber *));
  piece_add(l, w->runs, w->runs ? sizeof(task *) : 0);
  piece_add(l, w->f, HEAD);
  if (size) k->nstack = stack_add(l, w->from, w->top, size);
  piece_add(l, FIELD_OF(w->f, fiber, nth), offsetof(rear, cur));
  piece_add(l, FIELD_OF(s, sched, cur), sizeof(fiber *));
  piece_add(l, w->runs, w->runs ? sizeof(task *) : 0);
  piece_add(l, FIELD_OF(s, sched, switches), sizeof(counts));
  return 1;
}
static uint64_t stack_hash(const window *k, const stop *by) {
  uint64_t h = ((k->from ^ by->bp) * UINT64_C(0x9E3779B97F4A7C15) ^ by->ip) * UINT64_C(0x9E3779B97F4A7C15);
  for (uintptr_t at = k->from; k->top - at >= 8; at += 8) h = ((h ^ word_at(k, at)) * UINT64_C(0x9E3779B97F4A7C15)) ^ h >> 29;
  return h | 1;
}
static int look_again(entry *w, uintptr_t from, const fiber *f) {
  w->from = from;
  w->top = (uintptr_t)f->stack; /* its end. NULL: a thread's own */
  w->hash = 0;
  return 1;
}
/* The thread goes to another one, and has come there: until then it was not written down where this one stopped. What a thread does outside of
 * tasks has none, and nor has the idler; but only from a task one goes there. */
static int is_away(const entry *w, const fiber *cur, const task *runs, const fiber *f) {
  return cur != w->f && (runs != f->t || (!w->t && cur == FIELD_OF(w->on, sched, idler)));
}
/* 1: it has to be looked at again. */
static int look_judge(listing *l, const look *k) {
  entry *w = &l->all[k->who];
  const uint8_t *lost = l->lost + k->piece, *behind = lost + P_STACK + k->nstack;
  const char *at = l->bytes + k->at;
  sched *s = w->on;
  front now = {{0, 0}, {0, NULL}, NULL, NULL};
  rear after;
  fiber f;
  if (s) {
    size_t n = w->runs ? sizeof now : offsetof(front, runs);
    memcpy(&now, at, n);
    at += n;
  }
  memcpy(&f, at, HEAD);
  at += HEAD;
  w->done = 1;
  if (lost[s ? P_HEAD : 0] || (w->t && f.of != w->t) || !still_there(w)) return 0; /* it is over */
  if (w->t && (f.run || !f.stack)) return entry_end(l, w, IS_UNBEGUN);
  w->done = 0;
  if (++w->looks > LOOKS_MOST) return entry_end(l, w, w->t ? IS_RUNNING : OUT_WAITING);
  sched *on = atomic_load_explicit(&f.on, memory_order_relaxed);
  if (!s || on != s || lost[P_COUNTS] || lost[P_STATE] || lost[P_CUR]) {
    if (!w->t) { w->done = 1; return 0; } /* the thread has left */
    w->on = on;
    w->runs = runs_of(l, on);
    return look_again(w, (uintptr_t)f.at.sp, &f);
  }
  if (now.is.runs != w->runs || lost[P_RUNS]) {
    runs_are(l, s, w->runs = now.is.runs);
    return look_again(w, (uintptr_t)f.at.sp, &f);
  }
  int same = w->seen == now.n.switches;
  w->seen = now.n.switches;
  int sleeps = now.cur == w->f;
  if (!sleeps && f.as && f.nth == NUMBERS) return entry_end(l, w, w->t ? IS_RUNNING : OUT_RUNNING);
  if (!sleeps && !is_away(w, now.cur, now.runs, &f)) {
    w->hash = 0;
    if (!same) w->held = 0;
    if (++w->held < 3) return 1;
    w->done = SET_ASIDE;
    return 0;
  }
  w->held = 0;
  stop by = {(uintptr_t)f.at.sp, (uintptr_t)f.at.bp, (uintptr_t)f.at.ip};
  if (sleeps) {
    if (!now.is.asleep) return same ? entry_end(l, w, w->t ? IS_RUNNING : OUT_RUNNING) : 1;
    by = (stop){now.is.asleep, now.is.asleep, 0};
  }
  if (!k->size || by.sp < w->from || by.sp - w->from >= k->size || w->from > UINTPTR_MAX - k->size) return look_again(w, by.sp, &f);
  window is = stack_got(at, lost + P_STACK, w->from, w->top, k->size);
  if (by.sp >= is.top) return look_again(w, by.sp, &f);
  is.copy += by.sp - is.from;
  is.from = by.sp;
  memcpy(&after, at + k->size, sizeof after);
  /* With several cores it may have been elsewhere meanwhile. Then it has the number of another thread, until it goes on at this one. */
  uint32_t is_at = (uint32_t)(now.n.enters >> NUMBER_AT);
  int stayed = sleeps ? after.n.enters == now.n.enters
                      : after.n.enters >> NUMBER_AT == is_at && (!f.as || (is_at && f.nth % NUMBERS == is_at && after.nth == f.nth));
  int away = !behind[1] && !behind[2] && is_away(w, after.cur, after.runs, &f);
  int quiet = !behind[0] && !behind[3] && after.n.switches == now.n.switches && stayed && (sleeps || away);
  if (!quiet) { /* it goes on, and what was copied is of no single moment */
    w->hash = 0;
    return 1;
  }
  /* A second copy on arm64, also within a single turn. Never accept a copy across a switch, even twice. */
  if (TWICE) {
    uint64_t h = stack_hash(&is, &by);
    if (w->hash != h) { w->hash = h; return 1; }
  }
  int kind = w->t ? IS_WAITING : OUT_WAITING;
  int32_t i = spot_find(l, &is, &by, w, kind);
  if (i == -1) return entry_end(l, w, w->t ? IS_LOST : OUT_WAITING);
  w->done = 1;
  spot_count(l, i, kind);
  return 0;
}
/* A few at a time, and what has to be looked at again comes at once: so little time passes between two looks. */
static void looks(listing *l) {
  int32_t who[LOOKS], n = 0, next = 0, aside = 0;
  for (int pause = 0;;) {
    for (; n < (int32_t)LOOKS && next < l->nknown; next++)
      if (!l->all[next].done) who[n++] = next;
    if (!n) { /* the system has held up a thread in the middle of a switch: it gets some time */
      for (int32_t i = 0; aside && i < l->nknown; i++) {
        entry *w = &l->all[i];
        if (w->done != SET_ASIDE) continue;
        if (pause >= l->pauses) entry_end(l, w, IS_HELD);
        else *w = (entry){.f = w->f, .t = w->t, .on = w->on, .runs = w->runs, .id = w->id};
      }
      if (!aside || pause >= l->pauses) return;
      pause_us(1000 << pause++);
      next = aside = 0;
      continue;
    }
    int32_t m = 0, kept = 0;
    l->nlooks = l->npieces = 0;
    l->used = 0;
    while (m < n && look_add(l, who[m])) m++;
    if (TWICE && HALTS) all_halt();
    peek(&l->tube, l->pieces, l->npieces, l->bytes, l->lost);
    for (int32_t i = 0; i < m; i++) {
      int32_t is = who[i];
      if (look_judge(l, &l->looks[i])) who[kept++] = is;
      else aside |= l->all[is].done == SET_ASIDE;
    }
    memmove(who + kept, who + m, (size_t)(n - m) * sizeof *who);
    n -= m - kept;
  }
}

/* What each thread that has tasks does outside of them, but for those that were hired for tasks, and `but`. */
static void threads_find(listing *l, const sched *but) {
  int32_t had = l->nknown;
  for (int go = 0; go < 3; go++) {
    sched *s;
    l->nknown = had;
    if (!peek_one(&l->tube, &g_watched, sizeof s, &s)) return;
    for (int n = 0; s && n < THREADS_MOST; n++) {
      struct { sched *next, *on; seat *seats; task **runs; } got;
      uint8_t lost[4];
      int32_t hired = 0;
      slice v[] = {{FIELD_OF(s, sched, next), sizeof got.next}, {FIELD_OF(s, sched, first.on), sizeof got.on},
                   {FIELD_OF(s, sched, seats), sizeof got.seats}, {FIELD_OF(s, sched, runs), sizeof got.runs}};
      peek(&l->tube, v, 4, (char *)&got, lost);
      if (lost[0] || lost[1] || lost[2] || lost[3] || got.on != s) break; /* it has just left */
      runs_are(l, s, got.runs);
      if (got.seats && !peek_one(&l->tube, FIELD_OF(got.seats, seat, hired), sizeof hired, &hired)) hired = 1;
      if (!hired && s != but) l->all[l->nknown++] = (entry){.f = FIELD_OF(s, sched, first), .on = s, .runs = got.runs};
      s = got.next;
    }
    if (!s) return;
  }
}
/* Whoever asks. It runs, but where is known: up from `frame`, see `GOES_UP_FROM`. */
static void asker_tell(listing *l, fiber *f, uintptr_t frame) {
  entry w = {.f = f, .t = f->of};
  uintptr_t top = (uintptr_t)f->stack;
  if (!w.t) return;
  size_t size = stack_size(frame, top);
  l->npieces = 0;
  l->used = 0;
  stack_add(l, frame, top, size);
  peek(&l->tube, l->pieces, l->npieces, l->bytes, l->lost);
  window is = stack_got(l->bytes, l->lost, frame, top, size);
  int32_t i = spot_find(l, &is, &(stop){frame, frame, 0}, &w, IS_RUNNING);
  if (i == -1) entry_end(l, &w, IS_RUNNING);
  else spot_count(l, i, IS_RUNNING);
}
#endif

/* ---- The tasks ---- */
/* Those that are there, up to `most`, and how many there would be. A thread that makes or gives back a task
 * holds the lock of the table, or owns that slot. Let the system copy what such threads may be changing here too. */
static int32_t tasks_find(const tube *t, entry *to, int32_t most) {
  int32_t n = 0, used;
  if (!peek_one(t, &g_used, sizeof used, &used) || used <= 0 || used > SLOTS) return 0;
  for (int32_t from = 0; from < used; from += CHUNK) {
    const slot *s = atomic_load_explicit(&g_slots[from / CHUNK], memory_order_acquire);
    for (int32_t i = 0; s && i < CHUNK && from + i < used; i++) {
      uint64_t is = atomic_load_explicit(&s[i].state, memory_order_acquire);
      if (!(is >> GEN_AT) || is & CLOSING || atomic_load_explicit(&s[i].kind, memory_order_relaxed) != K_TASK) continue;
      if (n < most) to[n] = (entry){.id = (int64_t)(is >> GEN_AT << SLOT_BITS) | (from + i)};
      n++;
    }
  }
  return n;
}
/* Whether one that has no fiber is on a thread of its own: one of `Fibers` has none any more a moment before it says that it is over. */
static int has_thread(listing *l, const entry *w, const io_t *io) {
#ifdef FIBERS
  struct { int32_t mode, over; int64_t self; } got;
  uint8_t lost[3];
  slice v[] = {{FIELD_OF(io, io_t, mode), sizeof got.mode}, {FIELD_OF(w->t, task, over), sizeof got.over},
               {FIELD_OF(w->t, task, self), sizeof got.self}};
  peek(&l->tube, v, 3, (char *)&got, lost); /* in this order: an `Io` is there for as long as its tasks */
  return !lost[0] && !lost[1] && !lost[2] && got.mode != PION_AIO_FIBERS && !got.over && got.self == w->id;
#else
  (void)l, (void)w, (void)io;
  return 1;
#endif
}
/* What runs each of them: a fiber, or a thread of its own. */
#undef FIELD_OF
#define TOLD_FROM offsetof(task, io) /* all that is asked of a task lies from here to its `fib` */
#define TOLD_SIZE (offsetof(task, fib) + sizeof(fiber *) - TOLD_FROM)
static void tasks_sort(listing *l, int32_t n, const fiber *but) {
  (void)but;
  for (int32_t from = 0, m; from < n; from += m) {
    m = n - from < PIECES / 2 ? n - from : PIECES / 2;
    for (int32_t i = 0; i < m; i++) l->pieces[i] = (slice){&slot_at(l->all[from + i].id)->p, sizeof(void *)};
    peek(&l->tube, l->pieces, m, l->bytes, l->lost);
    for (int32_t i = 0; i < m; i++) {
      entry *w = &l->all[from + i];
      memcpy(&w->t, l->bytes + (size_t)i * sizeof(void *), sizeof w->t);
      l->pieces[i] = (slice){(void *)((uintptr_t)w->t + TOLD_FROM), TOLD_SIZE};
    }
    peek(&l->tube, l->pieces, m, l->bytes, l->lost);
    for (int32_t i = 0; i < m; i++) {
      const char *at = l->bytes + (size_t)i * TOLD_SIZE;
      int64_t self;
      int32_t over;
      io_t *io;
      fiber *fib;
      memcpy(&io, at + (offsetof(task, io) - TOLD_FROM), sizeof io);
      memcpy(&self, at + (offsetof(task, self) - TOLD_FROM), sizeof self);
      memcpy(&over, at + (offsetof(task, over) - TOLD_FROM), sizeof over);
      memcpy(&fib, at + (offsetof(task, fib) - TOLD_FROM), sizeof fib);
      if (l->lost[i] || over || self != l->all[from + i].id) continue;
      if (!fib) l->threads += (uint32_t)(has_thread(l, &l->all[from + i], io) && still_there(&l->all[from + i]));
#ifdef FIBERS
      else if (fib != but) l->all[l->nknown++] = (entry){.f = fib, .t = l->all[from + i].t, .id = self};
#endif
    }
  }
}

/* ---- The text ---- */
static void put_address(text *t, const program *g, uint32_t at) {
  t->bare = 1;
  put(t, "0x");
  put_number(t, g->text + at - g->bias, 16, 0);
}
/* What the program's author calls the functions of C in which a task waits: this library's, and those of Pion's runtime. */
static void put_what(text *t, const program *g, uint32_t at) {
  static const struct { char c[20], pion[24]; } names[] = {
    {"chan_recv", "Channel::recv"}, {"chan_recv_timeout", "Channel::recv_timeout"}, {"chan_send", "Channel::send"},
    {"chan_try_send", "Channel::try_send"}, {"chan_try_drain", "Channel::try_drain"},
    {"mutex_lock", "Mutex::lock"}, {"scope_end", "scope"}, {"aio_task_wait", "aio::Io::wait"}, {"aio_group_exit", "aio::Io::group"},
    {"aio_chan_recv", "aio::Io::take"}, {"aio_chan_send", "aio::Io::put"}, {"aio_batch_wait", "aio::Batch::wait"},
  };
  uintptr_t start;
  const char *raw = function_at(g, g->text + at, &start);
  if (!raw) { put_address(t, g, at); return; }
  span p = name_plain(raw);
  if (find(p, "pion_pkg_") == 0 || find(p, "pion_clo_") == 0) { put_name(t, g, raw, 0); return; }
  eat(&p, "__wrap_");
  p.n = find(p, ".");
  span q = p;
  if (!eat(&q, "pion_")) { put_part(t, p); return; }
  for (size_t i = 0; i < sizeof names / sizeof *names; i++)
    if (q.n == strlen(names[i].c) && !memcmp(q.s, names[i].c, q.n)) { put(t, names[i].pion); return; }
  if (eat(&q, "aio_")) put(t, "aio::Io::");
  put_part(t, q);
}
static void put_where(text *t, const program *g, uint32_t at) { /* one of the functions around */
  uintptr_t start;
  const char *raw = function_at(g, g->text + at - 1, &start);
  if (!raw) { put_address(t, g, at); return; }
  put_name(t, g, raw, 0);
  put(t, " +0x");
  put_number(t, g->text + at - start, 16, 0);
}
#ifdef __APPLE__
#define UNNAMED ", as after `strip`. `atos -o` finds it in a copy that has them."
#elif defined(_MSC_VER)
#define UNNAMED ": `lld-link` leaves names out, unless it is told `-DEBUG:SYMTAB`."
#elif defined(_WIN32) /* `addr2line` finds nothing there without what is written down for debuggers */
#define UNNAMED ", as after `strip`. `info symbol` in gdb finds it in a copy that has them."
#else
#define UNNAMED ", as after `strip`. `addr2line -f -e` finds it in a copy that has them."
#endif
/* However long a generated name, leave room for the other places and the count at the end. */
#define NAME_MOST 448
_Static_assert((DEEP + 1) * (NAME_MOST + 32) * SPOTS_TOLD + 16384 < TEXT_MOST, "room for all the lines");
static void put_function(text *t, const program *g, uint32_t at, int what) {
  char *start = t->at;
  text line = {start, start + NAME_MOST, 0};
  if (what) put_what(&line, g, at);
  else put_where(&line, g, at);
  t->at = line.at;
  t->bare |= line.bare;
  if (line.at == line.end) {
    t->at -= 3;
    while (t->at > start && ((uint8_t)*t->at & 0xc0) == 0x80) t->at--;
    put(t, "...");
  }
}
#define LINE_ON "\n       "
static void put_spot(text *t, const program *g, const spot *p) {
  static const char *const says[SPOT_KINDS] = {"running", "", "waiting, it cannot be told where", "waiting, but the system holds up its thread, so it cannot be told where", "not begun",
                                          "outside of any task: running", "outside of any task: "};
  put_number(t, p->n, 10, 5);
  put(t, "  ");
  put(t, says[p->kind]);
  if (!p->deep && p->kind != IS_WAITING && p->kind != OUT_WAITING) {
    if (p->what != NOWHERE) {
      put(t, p->kind == IS_UNBEGUN ? ": " : ", began in ");
      put_function(t, g, p->what, 1);
    }
    put(t, "\n");
    return;
  }
  if (p->kind == IS_RUNNING || p->kind == OUT_RUNNING) put(t, LINE_ON);
  int i = 0;
  if (p->what != NOWHERE) put_function(t, g, p->what, 1);
  else if (p->deep) put_function(t, g, p->at[i++], 0);
  else put(t, "waiting");
  for (; i < p->deep; i++) { put(t, LINE_ON); put_function(t, g, p->at[i], 0); }
  if (p->cut) put(t, LINE_ON "...");
  put(t, "\n");
}
static int kind_rank(int kind) { return kind == IS_RUNNING ? 0 : kind <= IS_HELD ? 1 : 2; }
/* Whether `a` is told in front of `b`. */
static int goes_first(const listing *l, int32_t a, int32_t b) {
  const spot *p = &l->spots[a], *q = &l->spots[b];
  int x = kind_rank(p->kind), y = kind_rank(q->kind);
  return x != y ? x < y : p->n != q->n ? p->n > q->n : a < b;
}
/* The places of these kinds, but no more than SPOTS_TOLD: of the rest only how many there are, and how many are there. */
static int32_t put_places(text *t, listing *l, int first, int last, int32_t limit) {
  uint32_t more = 0;
  int32_t told = 0, places = 0;
  for (int32_t i = 0; i < l->nspots; i++) {
    const spot *p = &l->spots[i];
    int32_t at = told;
    if (!p->n || p->kind < first || p->kind > last) continue;
    places++;
    more += p->n;
    while (at && goes_first(l, i, l->order[at - 1])) at--;
    if (at == limit) continue;
    memmove(&l->order[at + 1], &l->order[at], (size_t)((told < limit ? told : limit - 1) - at) * sizeof l->order[0]);
    l->order[at] = i;
    told += told < limit;
  }
  for (int32_t i = 0; i < told; i++) {
    const spot *p = &l->spots[l->order[i]];
    more -= p->n;
    put(t, "\n");
    put_spot(t, l->g, p);
  }
  if (!more) return told;
  put(t, "\n");
  put_number(t, more, 10, 5);
  put(t, first == OUT_RUNNING ? "  outside of any task: at " : "  at ");
  put_number(t, (uint64_t)(places - told), 10, 0);
  put(t, places - told == 1 ? " more place, which is left out here\n" : " more places, which are left out here\n");
  return told;
}
static void put_all(text *t, listing *l) {
  uint32_t waits = l->n[IS_WAITING] + l->n[IS_LOST] + l->n[IS_HELD];
  put_number(t, waits, 10, 0);
  put(t, waits == 1 ? " task waits, " : " tasks wait, ");
  put_number(t, l->n[IS_RUNNING], 10, 0);
  put(t, l->n[IS_RUNNING] == 1 ? " runs" : " run");
  if (l->n[IS_UNBEGUN]) {
    put(t, ", ");
    put_number(t, l->n[IS_UNBEGUN], 10, 0);
    put(t, l->n[IS_UNBEGUN] == 1 ? " has not begun" : " have not begun");
  }
  put(t, "\n");
  if (l->threads) {
    put(t, "\n");
    put_number(t, l->threads, 10, 5);
    put(t, l->threads == 1 ? "  a thread of its own: a debugger shows where it is\n" : "  a thread each: a debugger shows where they are\n");
  }
  int32_t told = put_places(t, l, IS_RUNNING, IS_UNBEGUN, SPOTS_TOLD);
  put_places(t, l, OUT_RUNNING, OUT_WAITING, SPOTS_TOLD - told);
  if (t->bare) put(t, "\nAn address stands for a function that has no name in this program" UNNAMED "\n");
}

/* ---- Entry points ---- */
static listing *listing_new(int32_t most) {
  const program *g = program_get();
  size_t n = sizeof(listing) + (size_t)most * sizeof(entry) + ((size_t)most + 1) * sizeof(spot); /* also the caller */
  listing *l = g ? room_new(n) : NULL;
  if (!l) return NULL;
  l->g = g;
  l->spots = (spot *)(void *)(l->all + most);
  l->size = n;
  l->pauses = PAUSES;
#ifdef FIBERS
  l->root = behind_pointer(g, (uintptr_t)fiber_once);
#endif
  return l;
}
/* The text goes into `l->text`; its length. */
static size_t listing_make(listing *l, int32_t most, uintptr_t frame) {
  text t = {l->text, l->text + TEXT_MOST, 0};
  int32_t n = tasks_find(&l->tube, l->all, most);
  if (n > most) n = most;
#ifdef FIBERS
  sched *s = frame ? t_sched : NULL;
  fiber *me = s ? s->cur : NULL;
#ifdef HELD
  if (frame && !s) me = t_helm.held;
#endif
  tasks_sort(l, n, me);
  if (me) asker_tell(l, me, frame);
  threads_find(l, s && s->cur == &s->first ? s : NULL);
  looks(l);
#else
  (void)frame;
  tasks_sort(l, n, NULL);
#endif
  put_all(&t, l);
  return (size_t)(t.at - l->text);
}
/* All tasks of the program. What comes back is for `pion_aio_free`; `len`: so long is it. NULL: there is no memory. */
__attribute__((noinline)) void *pion_aio_tasks(void *len) {
#ifdef FIBERS
  uintptr_t frame = GOES_UP_FROM();
  CALL(NO_WAIT);
#else
  uintptr_t frame = 0;
#endif
  tube pipe;
  int32_t e = tube_open(&pipe), n = 0;
  int32_t most = e ? 0 : tasks_find(&pipe, NULL, 0) + 64; /* a few may begin meanwhile */
  listing *l = e ? NULL : listing_new(most + THREADS_MOST);
  char *to = NULL;
  if (l) {
    l->tube = pipe;
#ifdef FIBERS
    if (t_sched) l->pauses = PAUSES_TASK;
#endif
    size_t k = listing_make(l, most, frame);
    if ((to = malloc(k + 1))) {
      memcpy(to, l->text, k);
      to[k] = 0;
      n = (int32_t)k;
    }
    room_gone(l, l->size);
  } else if ((to = malloc(128))) {
    snprintf(to, 128, "aio: the tasks cannot be listed: %.90s\n", strerror(e ? -e : ENOMEM));
    n = (int32_t)strlen(to);
  }
  if (!e) tube_close(&pipe);
  memcpy(len, &n, sizeof n);
  return to;
}

/* ---- When a signal comes ----
 * A thread of its own writes the text: so it comes too while one task holds up all others. What that thread needs is there from the
 * beginning on, since a program that hangs may have no memory, no descriptor and no thread left. The signal only rings a bell: it may
 * come in the middle of anything. */
#ifdef _WIN32
int32_t pion_aio_print_tasks_on(int32_t sig) {
  (void)sig;
  return UNSUPPORTED;
}
#else
static listing *g_printer;          /* with `g_table_lock`: what that thread works with. NULL: there is none */
static _Atomic int32_t g_bell = -1; /* the end at which it is rung for */
static void bell_ring(int sig) {
  int had = OWN_ERRNO, bell = atomic_load(&g_bell);
  (void)sig;
  if (bell >= 0) while (write(bell, "", 1) < 0 && OWN_ERRNO == EINTR) {} /* it is full: then that thread comes anyway */
  OWN_ERRNO = had;
}
#ifdef PION_AIO_TESTING
static _Atomic int32_t g_prints_to = 2;
#define PRINTS_TO atomic_load(&g_prints_to)
#else
#define PRINTS_TO 2
#endif
/* Not through `stderr`, whose lock somebody may have who hangs. */
static void print_text(const char *from, size_t n) {
  int to = PRINTS_TO;
#ifdef __APPLE__ /* as in `say`; on Linux a SIGPIPE is for the thread that wrote, which takes none */
  int never = fcntl(to, F_GETNOSIGPIPE);
  if (never < 0 || fcntl(to, F_SETNOSIGPIPE, 1) < 0) return;
#endif
  while (n) {
    ssize_t k = write(to, from, n);
    if (!k) break;
    if (k > 0) { from += k; n -= (size_t)k; }
    else if (errno == EAGAIN ? poll(&(struct pollfd){.fd = to, .events = POLLOUT}, 1, 1000) < 1 : errno != EINTR) break;
  }
#ifdef __APPLE__
  if (!never) fcntl(to, F_SETNOSIGPIPE, 0);
#endif
}
/* As it was, but for what is known of the code, which stays the same. */
static void listing_reset(listing *l) {
  l->nknown = 0;
  l->threads = 0;
  memset(l->n, 0, sizeof l->n);
  for (int32_t i = 0; i < l->nspots; i++) l->index[l->spots[i].hash % SPOTS] = 0;
  l->nspots = 0;
}
static void *print_tasks(void *with) {
  listing *l = with;
  char rings[4096]; /* all that came meanwhile get one answer */
  for (;;) {
    ssize_t n = read(l->bell.out, rings, sizeof rings);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break; /* somebody has closed it */
    size_t k = listing_make(l, SLOTS, 0);
    l->text[k] = '\n';
    print_text(l->text, k + 1);
    listing_reset(l);
  }
  atomic_store(&g_bell, -1);
  return NULL;
}
static void printer_gone(listing *l) {
  tube_close(&l->bell);
  tube_close(&l->tube);
  room_gone(l, l->size);
}
/* 0, or an error: then there is none. */
static int32_t printer_begin(void) {
  mu_lock(&g_table_lock);
  int is = g_printer != NULL;
  mu_unlock(&g_table_lock);
  if (is) return 0;
  listing *l = listing_new(SLOTS + THREADS_MOST);
  if (!l) return -ENOMEM;
  /* Keep both pipes together with the thread that will read them: a fork either gets both or neither. */
  mu_lock(&g_table_lock);
  is = g_printer != NULL; /* somebody else was quicker */
  int32_t e = 0;
  if (!is && !(e = tube_open(&l->tube))) {
    if (!(e = tube_open(&l->bell))) {
      if (fcntl(l->bell.out, F_SETFL, 0) < 0) e = -errno; /* that thread waits there */
      else e = -thread_begin(print_tasks, l, 128 << 10);
      if (!e) {
        g_printer = l;
        atomic_store(&g_bell, l->bell.in);
      } else tube_close(&l->bell);
    }
    if (e) tube_close(&l->tube);
  }
  mu_unlock(&g_table_lock);
  if (is || e) room_gone(l, l->size);
  return e;
}
/* In the child of a `fork` that thread is not there, and the bell would be the parent's. So the signal does nothing until somebody asks
 * for it there too. */
static void prints_forked(void) {
  listing *l = g_printer;
  g_printer = NULL;
  atomic_store(&g_bell, -1);
  if (l) printer_gone(l);
}
/* 0: nobody could do anything with it. A program never gets the first two, and the others say that something is wrong in it: they
 * would only come again. */
static int is_for_that(int sig) {
  switch (sig) {
    case SIGKILL: case SIGSTOP:
    case SIGSEGV: case SIGBUS: case SIGFPE: case SIGILL: case SIGTRAP: case SIGABRT: case SIGSYS: return 0;
    default: return 1;
  }
}
/* Whether somebody else handles that signal. macOS says SA_SIGINFO where nobody does, and both kinds of handler lie in the same place. */
static int is_theirs(const struct sigaction *a) {
  return a->sa_handler != SIG_DFL && a->sa_handler != bell_ring;
}
int32_t pion_aio_print_tasks_on(int32_t sig) {
  struct sigaction had, ours = {.sa_handler = bell_ring, .sa_flags = SA_RESTART | SA_ONSTACK};
  sigfillset(&ours.sa_mask);
  if (sig <= 0 || !is_for_that(sig) || sigaction(sig, NULL, &had)) return INVALID;
  if (is_theirs(&had)) return -EBUSY;
  if (!hear_forks()) return -ENOMEM;
  int32_t e = printer_begin();
  if (e) return e;
  if (sigaction(sig, &ours, &had)) return INVALID;
  if (!is_theirs(&had)) return 0;
  sigaction(sig, &had, NULL); /* it came in between */
  return -EBUSY;
}
#endif

#ifdef PION_AIO_TESTING
#ifdef __linux__
int32_t pion_aio_test_library(const void *at) { return elf_library((uintptr_t)at); }
/* With a different main program this same file would be the library. 1: names, 0: none, -1: try again. */
int32_t pion_aio_test_symbols(int fd, ssize_t (*reader)(int, void *, size_t, off_t)) {
  program g = {0};
  t_elf_pread = reader;
  if (fd < 0) elf_read(&g, 0);
  else elf_load(&g, fd, 1);
  t_elf_pread = NULL;
  if (!g.names) return g.untold ? -1 : 0;
  room_gone(g.starts, g.table_size);
  room_gone((void *)(uintptr_t)g.names, g.file_size);
  return 1;
}
#endif
/* A name made of continuation bytes must not take a byte off the preceding line. */
int32_t pion_aio_test_places(void) {
  char raw[NAME_MOST + 1], out[NAME_MOST + 1];
  memset(raw, 0x80, NAME_MOST);
  raw[NAME_MOST] = 0;
  uint64_t at = 0;
  program g = {.names = raw, .starts = &at, .n = 1, .end = 16};
  text t = {out + 1, out + sizeof out, 0};
  out[0] = ' ';
  put_function(&t, &g, 4, 1);
  if (t.at != out + 4 || memcmp(out, " ...", 4)) return 1;
#ifdef FIBERS
  /* BLR x1 (TLS), BLR x9 (the task), B (fiber_done), BLR x0 in the next function. */
  uint32_t code[] = {0xd63f0020, 0xd63f0120, 0x14000000, 0xd63f0000};
  g = (program){.text = (uintptr_t)code};
  if (last_blr(&g, 0, sizeof code) != 8 || last_blr(&g, 4, sizeof code) != 8) return 2;
  code[2] = 0xd65f03c0; /* ret */
  if (last_blr(&g, 0, sizeof code) != 8) return 3;
  at = UINT64_C(4) << 32;
  g.starts = &at;
  g.n = 1;
  if (last_blr(&g, 0, sizeof code) != 4) return 4;
#endif
  return 0;
}
/* What a function is called in the text, up to `room` bytes: so many. */
int32_t pion_aio_test_name(const char *raw, char *to, int32_t room) {
  const program *g = program_get();
  text t = {to, to + room, 0};
  if (!g) return -1;
  put_name(&t, g, raw, 0);
  return (int32_t)(t.at - to);
}
/* So much has a function on the stack at `at` that begins at `start`, both from `code` on. 0 for `start`: that is not known. -1: it cannot be
 * told. -2: nobody reads code here. */
int32_t pion_aio_test_code(const void *code, int32_t size, int32_t start, int32_t at) {
#if defined(FIBERS) && READS_CODE
  program g = {.text = (uintptr_t)code, .end = (uintptr_t)code + (uint32_t)size};
  back b = {.at = (uint32_t)at, .start = (uint32_t)start};
  listing *l = room_new(sizeof *l);
  if (!l) return -2;
  l->g = &g;
  back_has(l, &b);
  room_gone(l, sizeof *l);
  return b.has == NOT_KNOWN ? -1 : b.has;
#else
  (void)code, (void)size, (void)start, (void)at;
  return -2;
#endif
}
/* As many as are kept, half of which would like to lie at one place, and the others at another: each is found again. With one more only that one is
 * there. 0, or what was wrong. */
int32_t pion_aio_test_backs(void) {
#ifdef FIBERS
  listing *l = room_new(sizeof *l);
  int32_t wrong = 0;
  if (!l) return -1;
  for (int32_t i = 0; i < BACKS / 2; i++) back_new(l, (uint32_t)(i / 2 + 1) * 4097, i & 1)->has = i;
  for (int32_t i = 0; i < BACKS / 2; i++) {
    const back *b = back_at(l, (uint32_t)(i / 2 + 1) * 4097, i & 1);
    if (!b->at || b->has != i) wrong |= 1;
  }
  back_new(l, 1, 0);
  if (!back_at(l, 1, 0)->at) wrong |= 2;
  if (back_at(l, 4097, 0)->at || back_at(l, 4097, 1)->at) wrong |= 4;
  room_gone(l, sizeof *l);
  return wrong;
#else
  return 0;
#endif
}
#ifndef _WIN32
int32_t pion_aio_test_bell(int32_t fd) { return atomic_exchange(&g_bell, fd); }
int32_t pion_aio_test_prints_to(int32_t fd) { return atomic_exchange(&g_prints_to, fd); }
/* Takes away the thread that prints, and what it has. The signal is the test's own affair. */
void pion_aio_test_printer_end(void) {
  mu_lock(&g_table_lock);
  listing *l = g_printer;
  g_printer = NULL;
  mu_unlock(&g_table_lock);
  if (!l) return;
  close(l->bell.in);
  l->bell.in = -1;
  while (atomic_load(&g_bell) >= 0) usleep(100);
  printer_gone(l);
}
#endif
#endif
