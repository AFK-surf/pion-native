// What `pion_aio.c` uses of Pion's runtime, as little of it as these programs need: nothing is counted and nothing freed.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
void pion_enter_mt(void) {}
void pion_rc_freeze(void *p) { (void)p; }
void pion_rc_inc(void *p) { (void)p; }
void pion_rc_dec(void *p) { (void)p; }
void pion_rc_inc_mask(void *p, uint64_t m) { (void)p, (void)m; }
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *));
void *pion_alloc(uint32_t size, uint16_t tag, void (*drop)(void *)) { (void)tag, (void)drop; return calloc(1, size); }
void *pion_alloc_uninit(uint32_t size, uint16_t tag, void (*drop)(void *));
void *pion_alloc_uninit(uint32_t size, uint16_t tag, void (*drop)(void *)) { return pion_alloc(size, tag, drop); }
void pion_arr_push_owned(void *a, int64_t v) { (void)a, (void)v; }
void *pion_arr_push_flat_grow(void *a) { return a; }
void pion_panic(const char *what, const char *file, int32_t line);
void pion_panic(const char *what, const char *file, int32_t line) { fprintf(stderr, "%s %s:%d\n", what, file, line), abort(); }
// With a number of its own a task may go on at another thread.
static uint64_t g_tids = 1;
_Thread_local uint64_t t_tid;
uint64_t pion_rc_new_tid(void) { return __atomic_fetch_add(&g_tids, 1, __ATOMIC_RELAXED); }
void pion_rc_set_tid(uint64_t tid) { t_tid = tid; }
uint64_t pion_cur_tid(void) { return 2; } // 1 would say that the program has one thread
// `Fibers` runs only where these are there. `e2e/docs` looks for each `__real_` one (`FLAGS` in `pion_aio_waits.h`).
int32_t pion_mutex_try_lock(void *m, int64_t *v) {
  if (pthread_mutex_trylock(m)) return 0;
  if (v) *v = 0;
  return 1;
}
int64_t __real_pion_mutex_lock(void *m) { return pthread_mutex_lock(m); }
void __real_pion_mutex_unlock(void *m) { pthread_mutex_unlock(m); }
void __real_pion_mutex_set(void *m, int64_t v) { (void)m, (void)v; }
void __real_pion_mutex_set_and_unlock(void *m, int64_t v) { (void)v, pthread_mutex_unlock(m); }
void __real_pion_scope_spawn(void *s, void (*f)(void *), void *v) { (void)s, (void)f, (void)v; }
void __real_pion_scope_end(void *s) { (void)s; }
uint64_t __real_pion_tl_get(uint32_t *id, uint64_t (*init)(void), int32_t object) { (void)id, (void)object; return init(); }
void *__real_pion_chan_new(int64_t most, int32_t objects) { (void)most, (void)objects; return NULL; }
