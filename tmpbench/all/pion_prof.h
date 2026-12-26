#ifndef PION_PROF_H
#define PION_PROF_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Profile mode bitmask (shared with compiler/CLI/Wasm32) */
#define PION_PROF_NONE  0u
#define PION_PROF_CPU   1u
#define PION_PROF_ALLOC 2u
#define PION_PROF_RC    4u
#define PION_PROF_ALL   7u

/* Compiled capability bitmask (weakly defined in pion_prof.c as PION_PROF_ALL;
 * binaries compiled with inline RC may override to PION_PROF_CPU | PION_PROF_ALLOC). */
extern uint32_t pion_prof_build_modes;

/* Modes this run records: g_modes from pion_prof_init until pion_prof_flush
 * (and again after pion_prof_reset), 0 otherwise; kept across pause / resume.
 * The runtime hooks read it with __atomic_load_n (relaxed) and skip the
 * alloc / RC hooks of a mode that is off (plain uint32_t: C++-safe header). */
extern uint32_t pion_prof_active_modes;

/* Public profiler lifecycle & bench window API */
void pion_prof_anchor(void);
void pion_prof_init(void);
void pion_prof_flush(void);
/* Write a live report without ending the window. NULL or "" rotates
 * <PION_PROF_OUT>.snap to .snap.prev. Returns 0 on success, -1 on failure. */
int pion_prof_snapshot(const char *path);
void pion_prof_pause(void);
void pion_prof_resume(void);
void pion_prof_reset(void);
void pion_prof_thread_init(void);

/* Internal runtime hooks (invoked from pion_rt.c only under #ifdef PION_PROF) */
void pion_prof_on_alloc(void *obj, uint32_t payload_size, size_t alloc_bytes,
                        uint16_t type_tag, void *drop_fn, int is_large);
/* is_large: 0 slab / medium, 1 large block whose reserved bytes leave here,
 * 2 large-VM block (reserved bytes leave when the runtime unmaps it). */
void pion_prof_on_retire(void *obj, size_t alloc_bytes, uint16_t type_tag,
                         void *drop_fn, int is_large);
void pion_prof_on_backing_alloc(void *ptr, size_t bytes);
void pion_prof_on_backing_free(void *ptr, size_t bytes);
void pion_prof_on_backing_realloc(int had_old, size_t old_bytes,
                                  void *new_ptr, size_t new_bytes);
void pion_prof_on_reserved_add(size_t bytes);
void pion_prof_on_reserved_sub(size_t bytes);
void pion_prof_on_rc_inc(uint16_t type_tag, int is_atomic, int is_immortal);
void pion_prof_on_rc_dec(uint16_t type_tag, int is_atomic, int is_immortal);
void pion_prof_on_rc_destroy(uint16_t type_tag);
void pion_prof_on_rc_freeze(uint16_t type_tag, int is_immortal);

/* Profile-only site-attributed RC / allocation wrappers (linked only into libpionrt_prof.a) */
void *pion_prof_alloc_site(uint32_t payload_size, uint16_t type_tag,
                           void (*drop_fn)(void *), uint64_t site_id);
void *pion_prof_alloc_uninit_site(uint32_t payload_size, uint16_t type_tag,
                                  void (*drop_fn)(void *), uint64_t site_id);
void pion_prof_rc_inc_site(void *obj, uint64_t site_id);
void pion_prof_rc_dec_site(void *obj, uint64_t site_id);

/* Lock-free, allocation-free snapshot of cumulative allocation and RC counters.
 * Writes up to 8 slots: [0]=heap_allocs, [1]=heap_alloc_bytes,
 * [2]=backing_allocs, [3]=backing_alloc_bytes, [4]=rc_inc (incl. atomic),
 * [5]=rc_dec (incl. atomic), [6]=rc_destroy, [7]=active_modes.
 * Returns 1 when alloc or rc profiling is active, else 0. */
int32_t pion_rt_budget_counters(int64_t *out, int32_t count);

/* Test-only: hooks pion_rt.c called on this thread, counted on entry before any
 * early return: [0] pion_prof_on_alloc and [1] pion_prof_on_retire of slab /
 * medium blocks, [2] pion_prof_on_backing_alloc|free, [3] pion_prof_on_rc_*.
 * A mode that is off leaves its counters unchanged (0 on Windows). */
void pion_prof_hook_entries(uint64_t out[4]);

/* Test-only: pion_prof_flush that calls after_ctrl_unlock (if not NULL) on its
 * own thread once it has paused and released its control lock, before it opens
 * the report (the retained table stays locked in retained mode). No-op on Windows. */
void pion_prof_flush_for_test(void (*after_ctrl_unlock)(void));

#ifdef __cplusplus
}
#endif

#endif /* PION_PROF_H */
