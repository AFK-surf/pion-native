/* The `#thread_local` values of tasks. A part of `pion_aio.c`, behind `pion_aio_waits.h`.
 *
 * A task has its own, as if it were a thread, on however many cores: each is made when the task asks for it first, and is let go
 * of when the task is over, behind its closure. What a group's own thread has, in front of the group, in its body and behind it,
 * is that thread's and stays with the runtime: `owns` is NULL there.
 *
 * What a task leaves to another thread (`io.blocking`) sees the same values, and makes those that are missing for the task: so
 * whatever that takes holds nobody up either. A task with a `tid` of its own lends that, too, and what is counted stays its own. One
 * that counts as its thread, as with one core, cannot. So what it has is frozen before, and what is made over there behind it.
 * Nobody but a group's own thread gets at what the runtime keeps for it: so that one is asked for each, once in a call. */
uint64_t __wrap_pion_tl_get(uint32_t *of, uint64_t (*init)(void), int32_t obj);
static inline __attribute__((always_inline)) struct own *own_first(owns *o, const uint32_t *of) {
  return &o->at[(uint32_t)(uintptr_t)of * 0x9E3779B1u >> 16 & o->mask];
}
static struct own *own_place(owns *o, const uint32_t *of) { /* its place, or the empty one where it belongs */
  struct own *p = own_first(o, of);
  while (p->of && ((uintptr_t)p->of | 1) != ((uintptr_t)of | 1)) p = p == &o->at[o->mask] ? o->at : p + 1;
  return p;
}
static uint64_t *own_kept(owns *o) { return (uint64_t *)(void *)&o->at[o->mask + 1]; }
static void own_grow(owns **all) {
  owns *had = *all;
  uint32_t n = had->mask ? 2 * (had->mask + 1) : 8;
  owns *o = calloc(1, sizeof *o + n * sizeof *o->at + n / 2 * sizeof(uint64_t));
  if (!o) say_last("aio: out of memory\n");
  o->mask = n - 1;
  o->n = had->n;
  o->nkept = had->nkept;
  o->nshared = had->nshared;
  for (uint32_t i = 0; i <= had->mask; i++)
    if (had->at[i].of) *own_place(o, had->at[i].of) = had->at[i];
  if (had == &g_owns_none) { *all = o; return; }
  memcpy(own_kept(o), own_kept(had), (size_t)had->nkept * sizeof(uint64_t));
  *all = o;
  free(had);
}
/* What the runtime says of a value that needs itself, and of one that is asked for when those of its thread are going. */
static uint32_t g_again;
static uint64_t again(void) { return __real_pion_tl_get(&g_again, again, 0); }
/* One of a group's own thread. */
typedef struct {
  uint32_t *of;
  uint64_t (*init)(void), v;
  int32_t obj;
} wanted;
static void own_tell(void *v) { /* there */
  wanted *w = v;
  w->v = __wrap_pion_tl_get(w->of, w->init, w->obj);
  if (w->obj) pion_rc_freeze((void *)(uintptr_t)w->v);
}
static __attribute__((noinline)) uint64_t own_make(owns **all, uint32_t *of, uint64_t (*init)(void), int32_t obj) {
  if (*all == &g_owns_gone) return again();
  const struct own *had = own_place(*all, of);
  if (had->of == of) return had->v;
  if (had->of) return again();
  aside *a = t_aside && t_aside->values == all ? t_aside : NULL; /* this is another thread than the task's */
  if (2 * (uint32_t)(*all)->n >= (*all)->mask) own_grow(all); /* no more than half of the places are taken */
  own_place(*all, of)->of = (const uint32_t *)((uintptr_t)of | 1);
  (*all)->n++;
  if (a && a->by && all == &a->told) {
    wanted w = {.of = of, .init = init, .obj = obj};
    aside_ask(a, own_tell, &w);
    *own_place(*all, of) = (struct own){of, w.v}; /* the other one keeps it */
    return w.v;
  }
  uint64_t v = init(); /* it may make others, or wait, and the task be at another thread behind that */
  *own_place(*all, of) = (struct own){of, v};
  if (obj) {
    if (a && !a->as) { pion_rc_freeze((void *)(uintptr_t)v); (*all)->nshared++; }
    own_kept(*all)[(*all)->nkept++] = v;
  }
  return v;
}
uint64_t __wrap_pion_tl_get(uint32_t *of, uint64_t (*init)(void), int32_t obj) {
  fiber *f = runs_now();
  owns **all = f && f->owns ? &f->owns : t_aside ? t_aside->values : NULL;
  if (!all) return __real_pion_tl_get(of, init, obj);
  const struct own *o = own_first(*all, of);
  return __builtin_expect(o->of == of, 1) ? o->v : own_make(all, of, init, obj);
}
static void own_drop(fiber *f) {
  owns *o = f->owns;
  f->owns = &g_owns_gone;
  for (int32_t i = 0; i < o->nkept; i++) pion_rc_dec((void *)(uintptr_t)own_kept(o)[i]);
  free(o);
  f->owns = &g_owns_none;
}

/* ---- What another thread does for a task ---- */
typedef struct { void (*run)(void *); void *closure; } outside;
static int32_t run_outside(void *v) {
  const outside *o = v;
  o->run(o->closure);
  return 0;
}
static int fiber_outside(void (*run)(void *), void *closure) { /* 0: no thread is to be had */
  fiber *me = t_sched->cur;
  aside a = {.f = run_outside, .with = &(outside){run, closure}, .as = me->as, .told = &g_owns_none};
  a.values = me->owns ? &me->owns : &a.told;
  if (!a.as) {
    pion_enter_mt();
    pion_rc_freeze(closure); /* the counts of what it holds are now for all threads */
    for (owns *o = *a.values; o->nshared < o->nkept; o->nshared++) pion_rc_freeze((void *)(uintptr_t)own_kept(o)[o->nshared]);
  }
  int none = aside_wait(&a, 1);
  if (a.told != &g_owns_none) free(a.told);
  return !none;
}
#ifndef _WIN32
/* In the child of a `fork` nobody is there who could be asked: what was told so far stays, and what is missing is made right here. Nor does anybody
 * wait for the end of that function, see `hand_main`. */
static void own_forked(void) {
  if (!t_aside) return;
  if (t_aside->values == &t_aside->told) t_aside->by = NULL;
  t_aside->who = NULL;
}
#endif
