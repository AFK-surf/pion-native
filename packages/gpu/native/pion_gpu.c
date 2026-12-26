/* Portable core of the GPU bridge: the generation-checked handle table, per-device locking,
 * in-flight draining, descriptor parsing and every argument check, in front of one backend
 * (`pion_gpu_backend.h`). See `pion_gpu.h` for the contract.
 *
 * Locking: `g_table_lock` guards the slot table (generations, kinds, owners, pins, closing
 * flags) and is never taken while a device lock is held. A call validates and pins (`inflight`)
 * every handle it uses in one `g_table_lock` hold, releases it, then runs the backend under the
 * device's own lock, then unpins. Destroying an object sets `closing` under `g_table_lock`,
 * waits on `g_cond` until its pins drain, frees the slot (generation bump: every copy of the
 * handle is dead from then on; a slot whose generation reaches 2^47 - 1 is retired, never
 * reused), and frees the backend object under the device lock, outside `g_table_lock`.
 * Closing a device does the same for the device itself, then for every object it owns.
 *
 * Pipeline jobs (`pion_gpu_pipeline_job_*`) are the one exception to draining: a job lives in its
 * own generation-checked table (also under `g_table_lock`) and a running one is never waited for.
 * Dropping it, or closing its device, kills the handle and marks it cancelled; the thread inside
 * `pion_gpu_pipeline_job_run` then owns it and frees it as its last step. A compiled one is freed
 * by `drop` itself, except where that takes the device thread: there it keeps its slot, so that it
 * counts as a live job, until that thread has freed its pipelines, a few in each call. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "pion_gpu_backend.h"
#include "pion_gpu_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
typedef SRWLOCK pg_mutex;
typedef CONDITION_VARIABLE pg_cond;
#define PG_MUTEX_INITIALIZER SRWLOCK_INIT
#define PG_COND_INITIALIZER CONDITION_VARIABLE_INIT
static void pg_mutex_init(pg_mutex *m) { InitializeSRWLock(m); }
static void pg_mutex_destroy(pg_mutex *m) { (void)m; }
static void pg_lock(pg_mutex *m) { AcquireSRWLockExclusive(m); }
static void pg_unlock(pg_mutex *m) { ReleaseSRWLockExclusive(m); }
static void pg_wait(pg_cond *c, pg_mutex *m) { SleepConditionVariableSRW(c, m, INFINITE, 0); }
static void pg_broadcast(pg_cond *c) { WakeAllConditionVariable(c); }
#else
#include <pthread.h>
typedef pthread_mutex_t pg_mutex;
typedef pthread_cond_t pg_cond;
#define PG_MUTEX_INITIALIZER PTHREAD_MUTEX_INITIALIZER
#define PG_COND_INITIALIZER PTHREAD_COND_INITIALIZER
static void pg_mutex_init(pg_mutex *m) { pthread_mutex_init(m, NULL); }
static void pg_mutex_destroy(pg_mutex *m) { pthread_mutex_destroy(m); }
static void pg_lock(pg_mutex *m) { pthread_mutex_lock(m); }
static void pg_unlock(pg_mutex *m) { pthread_mutex_unlock(m); }
static void pg_wait(pg_cond *c, pg_mutex *m) { pthread_cond_wait(c, m); }
static void pg_broadcast(pg_cond *c) { pthread_cond_broadcast(c); }
#endif

#define GEN_MAX ((1ULL << 47) - 1)

enum { K_FREE = 0, K_DEVICE, K_BUFFER, K_TEXTURE, K_SAMPLER, K_RT, K_PIPELINE };

typedef struct pg_device {
  pg_mutex lock;
  void *bk;
  pgb_caps caps;
  int adopted;
  int dropped_jobs; /* in `g_jobs`, for the device thread to free; g_table_lock */
} pg_device;

typedef struct pg_buffer {
  void *bk;
  int usage;
  int64_t size;
  unsigned char *shadow; /* index buffers: CPU copy, for range checks */
  uint32_t max_index;    /* largest index in the whole buffer */
} pg_buffer;

struct pg_rt;

typedef struct pg_texture {
  void *bk;
  int w, h, fmt;
  int levels;       /* mip levels (1: not mipmapped) */
  struct pg_rt *rt; /* non-NULL: a render target's color or depth texture, owned by it */
} pg_texture;

typedef struct pg_sampler {
  void *bk;
  int mag, min, compare;
} pg_sampler;

typedef struct pg_rt {
  void *bk;
  int w, h, has_depth, samples;
  int fmt;          /* the color format, or the depth format of a depth-only target */
  int color_fmt, depth_fmt; /* PION_GPU_FMT_NONE when absent */
  pg_texture color; /* bk NULL: no color (depth-only target) */
  pg_texture depth; /* bk NULL: no sampleable depth (none, or a multisampled depth the device
                       cannot resolve) */
  int color_sampleable; /* 1 when `color` can be exposed by `pion_gpu_rt_texture` */
  int wrapped;          /* 1 for `pion_gpu_rt_wrap`: internal MSAA/depth must clear every pass */
  int64_t view;     /* the handle `pion_gpu_rt_texture` gave out (0: none); g_table_lock */
  int64_t dview;    /* the handle `pion_gpu_rt_depth_texture` gave out (0: none); g_table_lock */
} pg_rt;

typedef struct pg_pipeline {
  void *bk;
  int color_format, has_depth, sample_count;
  int n_streams;
  int stream_stride[PION_GPU_MAX_VERTEX_BUFFERS];
  int stream_step[PION_GPU_MAX_VERTEX_BUFFERS];
  int stream_used[PION_GPU_MAX_VERTEX_BUFFERS]; /* the stream feeds at least one attribute */
  int n_ub;
  int ub_slot[PION_GPU_MAX_BINDING_SLOT + 1];
  int64_t ub_min[PION_GPU_MAX_BINDING_SLOT + 1];
  int n_tb;
  int tb_tex[PION_GPU_MAX_TEXTURE_BINDINGS];
  int tb_samp[PION_GPU_MAX_TEXTURE_BINDINGS];
} pg_pipeline;

typedef struct pg_slot {
  uint64_t gen; /* generation of the live object, or of the last one (0: never used) */
  uint32_t inflight;
  uint32_t dev_slot; /* owning device (resources) */
  uint64_t dev_gen;
  void *obj;
  unsigned char kind;
  unsigned char closing;
} pg_slot;

static pg_mutex g_table_lock = PG_MUTEX_INITIALIZER;
static pg_cond g_cond = PG_COND_INITIALIZER;
static pg_slot g_slots[PION_GPU_MAX_SLOTS];
static uint32_t g_free[PION_GPU_MAX_SLOTS];
static uint32_t g_nfree;
static uint32_t g_used; /* slots [0, g_used) have been handed out at least once */

/* Pipeline jobs. `state` goes NEW -> RUNNING -> DONE; everything here is guarded by
 * `g_table_lock`, except what the batch points to, which belongs to the running thread alone while
 * RUNNING. The table owns a job until its slot is freed: then whoever freed it does, or, when it
 * is RUNNING, the running thread (`cancelled` tells it so). */
enum { JOB_NEW = 0, JOB_RUNNING, JOB_DONE };

typedef struct pg_batch {
  int n, parsed;
  pgb_pipeline_desc *pds;
  pg_pipeline **ps;
  void **bks;
  int64_t *ub;
} pg_batch;

typedef struct pg_job {
  pg_batch b;
  void *bk; /* the backend's job context */
  uint32_t dev_slot;
  uint64_t dev_gen;
  int state, cancelled;
  int rc, bad; /* DONE: the batch's status and failing index */
  char *msg;   /* DONE: its message, prefixed; with good pipelines a note, or NULL */
  int freed;   /* dropped: how many of its pipelines the device thread has freed */
  struct pg_job *next;
} pg_job;

typedef struct pg_job_slot {
  uint64_t gen;
  pg_job *job;
} pg_job_slot;

/* A job handle's slot index starts past every object's, so neither is ever taken for the other. */
#define JOB_INDEX_BASE ((uint32_t)PION_GPU_MAX_SLOTS)
#if PION_GPU_MAX_SLOTS + PION_GPU_MAX_PIPELINE_JOBS > 0x10000
#error "object and job indices must fit a handle's 16 bits"
#endif
static pg_job_slot g_jobs[PION_GPU_MAX_PIPELINE_JOBS];

/* ------------------------------------------------------------------------------------------ */
/* Helpers                                                                                      */
/* ------------------------------------------------------------------------------------------ */

char *pgb_strdup(const char *s) {
  size_t n = strlen(s);
  char *p = (char *)malloc(n + 1);
  if (p) {
    memcpy(p, s, n + 1);
  }
  return p;
}

void pgb_set_err(char **err, const char *msg) {
  if (err && !*err && msg) {
    *err = pgb_strdup(msg);
  }
}

void pion_gpu_free(void *p) { free(p); }

const char *pion_gpu_backend_name(void) { return pgb_backend_name(); }

static int fail(char **err, int status, const char *msg) {
  pgb_set_err(err, msg);
  return status;
}

static int texel_bytes(int fmt) {
  switch (fmt) {
    case PION_GPU_FMT_RGBA8_UNORM:
    case PION_GPU_FMT_RGBA8_UNORM_SRGB:
    case PION_GPU_FMT_RG16_FLOAT:
      return 4;
    case PION_GPU_FMT_RGBA16_FLOAT:
      return 8;
    case PION_GPU_FMT_RGBA32_FLOAT:
      return 16;
    default:
      return 0; /* depth formats and unknown values are not color formats */
  }
}

/* Color formats a render target / pipeline can draw into (RGBA32F is sample-only). */
static int is_target_fmt(int fmt) {
  return texel_bytes(fmt) != 0 && fmt != PION_GPU_FMT_RGBA32_FLOAT;
}

static int is_host_target_fmt(int fmt) {
  return is_target_fmt(fmt) || fmt == PION_GPU_FMT_BGRA8_UNORM;
}

static int is_host_tex_fmt(int fmt) {
  return texel_bytes(fmt) != 0 || fmt == PION_GPU_FMT_BGRA8_UNORM;
}

static int is_float_fmt(int fmt) {
  return fmt == PION_GPU_FMT_RG16_FLOAT || fmt == PION_GPU_FMT_RGBA16_FLOAT;
}

static int is_depth_fmt(int fmt) {
  return fmt == PION_GPU_FMT_DEPTH24_STENCIL8 || fmt == PION_GPU_FMT_DEPTH32_FLOAT;
}

static int mip_levels(int w, int h) {
  int m = w > h ? w : h, n = 1;
  while (m > 1) {
    m >>= 1;
    n++;
  }
  return n;
}

/* ------------------------------------------------------------------------------------------ */
/* Slot table (all with g_table_lock held)                                                      */
/* ------------------------------------------------------------------------------------------ */

static int64_t make_handle(uint32_t idx) { return (int64_t)((g_slots[idx].gen << 16) | idx); }

/* The live slot `h` names, if it is of `kind`, not closing, and (resources) owned by the
 * device slot `dev_idx`; -1 otherwise. */
static int64_t lookup_locked(int64_t h, int kind, int64_t dev_idx) {
  if (h <= 0) {
    return -1;
  }
  uint64_t u = (uint64_t)h;
  uint32_t idx = (uint32_t)(u & 0xFFFFu);
  uint64_t gen = u >> 16;
  if (idx >= PION_GPU_MAX_SLOTS || gen == 0 || gen > GEN_MAX) {
    return -1;
  }
  pg_slot *s = &g_slots[idx];
  if (s->kind != kind || s->gen != gen || s->closing) {
    return -1;
  }
  if (kind != K_DEVICE) {
    if (dev_idx < 0 || s->dev_slot != (uint32_t)dev_idx || s->dev_gen != g_slots[dev_idx].gen) {
      return -1;
    }
  }
  return idx;
}

/* The slot `h` names while that object lives (closing or not); -1 otherwise. */
static int64_t slot_of_locked(int64_t h, int kind) {
  if (h <= 0) {
    return -1;
  }
  uint64_t u = (uint64_t)h;
  uint32_t idx = (uint32_t)(u & 0xFFFFu);
  uint64_t gen = u >> 16;
  if (idx >= PION_GPU_MAX_SLOTS || g_slots[idx].kind != kind || g_slots[idx].gen != gen) {
    return -1;
  }
  return idx;
}

static int64_t alloc_slot_locked(int kind, void *obj, uint32_t dev_idx) {
  uint32_t idx;
  if (g_nfree > 0) {
    idx = g_free[--g_nfree];
  } else if (g_used < PION_GPU_MAX_SLOTS) {
    idx = g_used++;
  } else {
    return -1;
  }
  pg_slot *s = &g_slots[idx];
  s->gen += 1; /* free slots always have gen < GEN_MAX */
  s->kind = (unsigned char)kind;
  s->closing = 0;
  s->inflight = 0;
  s->obj = obj;
  if (kind == K_DEVICE) {
    s->dev_slot = idx;
    s->dev_gen = s->gen;
  } else {
    s->dev_slot = dev_idx;
    s->dev_gen = g_slots[dev_idx].gen;
  }
  return make_handle(idx);
}

static void free_slot_locked(uint32_t idx) {
  pg_slot *s = &g_slots[idx];
  s->kind = K_FREE;
  s->closing = 0;
  s->inflight = 0;
  s->obj = NULL;
  if (s->gen < GEN_MAX) {
    g_free[g_nfree++] = idx;
  } /* else retired: the slot is never handed out again */
}

static void unpin_locked(uint32_t idx) {
  pg_slot *s = &g_slots[idx];
  s->inflight -= 1;
  if (s->inflight == 0 && s->closing) {
    pg_broadcast(&g_cond);
  }
}

static void unpin(uint32_t idx) {
  pg_lock(&g_table_lock);
  unpin_locked(idx);
  pg_unlock(&g_table_lock);
}

static void drain_locked(uint32_t idx) {
  while (g_slots[idx].inflight > 0) {
    pg_wait(&g_cond, &g_table_lock);
  }
}

/* Pins the device `dev` (validated): its slot index, or -1. */
static int64_t pin_device(int64_t dev) {
  pg_lock(&g_table_lock);
  int64_t idx = lookup_locked(dev, K_DEVICE, -1);
  if (idx >= 0) {
    g_slots[idx].inflight += 1;
  }
  pg_unlock(&g_table_lock);
  return idx;
}

/* Pins the device and one of its objects in one hold. */
static int pin_pair(int64_t dev, int64_t h, int kind, uint32_t *di, uint32_t *oi) {
  pg_lock(&g_table_lock);
  int64_t d = lookup_locked(dev, K_DEVICE, -1);
  int64_t o = d >= 0 ? lookup_locked(h, kind, d) : -1;
  if (o < 0) {
    pg_unlock(&g_table_lock);
    return PION_GPU_E_INVALID_HANDLE;
  }
  g_slots[d].inflight += 1;
  g_slots[o].inflight += 1;
  *di = (uint32_t)d;
  *oi = (uint32_t)o;
  pg_unlock(&g_table_lock);
  return PION_GPU_OK;
}

static void unpin_pair(uint32_t di, uint32_t oi) {
  pg_lock(&g_table_lock);
  unpin_locked(oi);
  unpin_locked(di);
  pg_unlock(&g_table_lock);
}

static pg_device *device_obj(uint32_t di) { return (pg_device *)g_slots[di].obj; }

/* Registers a new object of the pinned device `di`. */
static int64_t register_obj(uint32_t di, int kind, void *obj) {
  pg_lock(&g_table_lock);
  int64_t h = alloc_slot_locked(kind, obj, di);
  pg_unlock(&g_table_lock);
  return h;
}

/* Runs with the device lock held and the backend entered. */
static int dev_enter_mode(pg_device *d, int batch_ok) {
  pg_lock(&d->lock);
  int rc = !batch_ok && pgb_in_batch(d->bk) ? PION_GPU_E_UNSUPPORTED : pgb_enter(d->bk);
  if (rc != PION_GPU_OK) {
    pg_unlock(&d->lock);
  }
  return rc;
}

/* Opt in only for calls that can leave driver errors for the end of a batch. */
static int dev_enter(pg_device *d) { return dev_enter_mode(d, 0); }
static int dev_enter_submit(pg_device *d) { return dev_enter_mode(d, 1); }

/* Leaves the backend and unlocks the device; a status when the backend could not restore the
 * thread's previous bindings (the call's own result wins when it already failed). */
static int dev_leave(pg_device *d) {
  int rc = pgb_leave(d->bk);
  pg_unlock(&d->lock);
  return rc;
}

static int leave_with(pg_device *d, int rc) {
  int lrc = dev_leave(d);
  return rc != PION_GPU_OK ? rc : lrc;
}

/* ------------------------------------------------------------------------------------------ */
/* Object teardown (outside g_table_lock)                                                       */
/* ------------------------------------------------------------------------------------------ */

static void free_obj(pg_device *d, int kind, void *obj) {
  switch (kind) {
    case K_BUFFER: {
      pg_buffer *b = (pg_buffer *)obj;
      pgb_buffer_free(d->bk, b->bk);
      free(b->shadow);
      free(b);
      break;
    }
    case K_TEXTURE: {
      pg_texture *t = (pg_texture *)obj;
      if (!t->rt) {
        pgb_texture_free(d->bk, t->bk);
        free(t);
      }
      break;
    }
    case K_SAMPLER: {
      pg_sampler *s = (pg_sampler *)obj;
      pgb_sampler_free(d->bk, s->bk);
      free(s);
      break;
    }
    case K_RT: {
      pg_rt *r = (pg_rt *)obj;
      pgb_rt_free(d->bk, r->bk);
      free(r);
      break;
    }
    case K_PIPELINE: {
      pg_pipeline *p = (pg_pipeline *)obj;
      pgb_pipeline_free(d->bk, p->bk);
      free(p);
      break;
    }
    default:
      break;
  }
}

/* Frees an object the caller created but could not register (device lock not held). Teardown
 * cannot fail: a host binding that could not be restored afterwards is reported by the next
 * call on that thread, so its status is dropped here on purpose. */
static void discard_obj(pg_device *d, int kind, void *obj) {
  pg_lock(&d->lock);
  int entered = pgb_enter(d->bk) == PION_GPU_OK;
  free_obj(d, kind, obj);
  if (entered) {
    (void)pgb_leave(d->bk);
  }
  pg_unlock(&d->lock);
}

/* Drops a render target's texture handle `*viewp` (destroying the target): frees its slot after
 * draining it, or waits for a concurrent `pion_gpu_texture_destroy` of it to finish. */
static void drop_view_locked(int64_t *viewp) {
  int64_t v = slot_of_locked(*viewp, K_TEXTURE);
  if (v >= 0 && !g_slots[v].closing) {
    g_slots[v].closing = 1;
    drain_locked((uint32_t)v);
    free_slot_locked((uint32_t)v);
  } else {
    while (v >= 0 && *viewp != 0 && slot_of_locked(*viewp, K_TEXTURE) == v) {
      pg_wait(&g_cond, &g_table_lock);
    }
  }
  *viewp = 0;
}

static void destroy_obj(int64_t dev, int64_t h, int kind) {
  pg_lock(&g_table_lock);
  int64_t d = lookup_locked(dev, K_DEVICE, -1);
  int64_t o = d >= 0 ? lookup_locked(h, kind, d) : -1;
  if (o < 0) {
    pg_unlock(&g_table_lock);
    return; /* closed, stale, foreign or already being destroyed: nothing to do */
  }
  pg_slot *s = &g_slots[o];
  void *obj = s->obj;
  uint32_t di = (uint32_t)d;
  pg_device *dv = device_obj(di);
  g_slots[di].inflight += 1;
  if (dv->adopted) {
    /* Verify the backend context can be entered before retiring the handle so a wrong-context
     * destroy leaves the object live and retryable without leaking backend resources. Never hold
     * `g_table_lock` and `dv->lock` together. */
    pg_unlock(&g_table_lock);
    int entered = dev_enter_submit(dv);
    if (entered == PION_GPU_OK) {
      entered = dev_leave(dv);
    }
    if (entered != PION_GPU_OK) {
      unpin(di);
      return;
    }
    pg_lock(&g_table_lock);
    d = lookup_locked(dev, K_DEVICE, -1);
    o = d >= 0 ? lookup_locked(h, kind, d) : -1;
    if (o < 0) {
      unpin_locked(di);
      pg_unlock(&g_table_lock);
      return;
    }
    s = &g_slots[o];
    obj = s->obj;
  }
  if (kind == K_TEXTURE && ((pg_texture *)obj)->rt) {
    /* A render target's texture handle: drop the handle only. The render target cannot be
     * freed meanwhile: its destroy waits for this slot to be freed (below), and we pin the
     * device. */
    s->closing = 1;
    pg_rt *r = ((pg_texture *)obj)->rt;
    drain_locked((uint32_t)o);
    if (r->view == h) {
      r->view = 0;
    }
    if (r->dview == h) {
      r->dview = 0;
    }
    free_slot_locked((uint32_t)o);
    pg_broadcast(&g_cond);
    unpin_locked(di);
    pg_unlock(&g_table_lock);
    return;
  }
  s->closing = 1;
  if (kind == K_RT) {
    pg_rt *r = (pg_rt *)obj;
    drop_view_locked(&r->view);
    drop_view_locked(&r->dview);
  }
  drain_locked((uint32_t)o);
  free_slot_locked((uint32_t)o);
  pg_unlock(&g_table_lock);
  discard_obj(dv, kind, obj);
  unpin(di);
}

static pg_job *take_device_jobs_locked(uint32_t di, uint64_t dgen);
static void free_jobs(pg_device *d, pg_job *list);

/* ------------------------------------------------------------------------------------------ */
/* Device                                                                                       */
/* ------------------------------------------------------------------------------------------ */

int64_t pion_gpu_device_new(char **err) {
  pg_device *d = (pg_device *)calloc(1, sizeof *d);
  if (!d) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  int rc = pgb_device_new(&d->bk, &d->caps, err);
  if (rc != PION_GPU_OK) {
    free(d);
    return rc;
  }
  if (d->caps.max_texture_dim <= 0 || d->caps.max_texture_dim > PION_GPU_MAX_TEXTURE_DIM) {
    d->caps.max_texture_dim = PION_GPU_MAX_TEXTURE_DIM;
  }
  pg_mutex_init(&d->lock);
  pg_lock(&g_table_lock);
  int64_t h = alloc_slot_locked(K_DEVICE, d, 0);
  pg_unlock(&g_table_lock);
  if (h < 0) {
    pgb_device_free(d->bk);
    pg_mutex_destroy(&d->lock);
    free(d);
    return fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
  return h;
}

/* Objects freed per device-lock hold by `pion_gpu_device_close` (on the stack). */
#define PG_CLOSE_BATCH 64

typedef struct pg_dead {
  int kind;
  void *obj;
} pg_dead;

void pion_gpu_device_close(int64_t dev) {
  pg_lock(&g_table_lock);
  int64_t d = lookup_locked(dev, K_DEVICE, -1);
  if (d < 0) {
    pg_unlock(&g_table_lock);
    return;
  }
  g_slots[d].closing = 1;
  drain_locked((uint32_t)d);
  pg_device *dv = device_obj((uint32_t)d);
  const uint64_t dgen = g_slots[d].gen;
  pg_job *jobs = take_device_jobs_locked((uint32_t)d, dgen);
  pg_unlock(&g_table_lock);
  /* No call holds the device any more and none can pin it (it is closing), so none can reach
   * its objects either. Free them in fixed-size batches, no heap allocation: each batch is taken
   * off the table under `g_table_lock`, then freed under the device lock outside it. Render
   * targets go last (their color textures may be referenced by texture slots). A freed slot is
   * never handed to this device again, so each pass resumes its scan where the last batch
   * stopped. */
  for (int pass = 0; pass < 2; pass++) {
    uint32_t i = 0;
    for (;;) {
      pg_dead batch[PG_CLOSE_BATCH];
      uint32_t k = 0;
      pg_lock(&g_table_lock);
      for (; i < g_used && k < PG_CLOSE_BATCH; i++) {
        pg_slot *s = &g_slots[i];
        if (s->kind == K_FREE || s->kind == K_DEVICE || s->dev_slot != (uint32_t)d ||
            s->dev_gen != dgen || (pass == 0) == (s->kind == K_RT)) {
          continue;
        }
        batch[k].kind = s->kind;
        batch[k].obj = s->obj;
        k++;
        free_slot_locked(i);
      }
      pg_unlock(&g_table_lock);
      if (k == 0) {
        break;
      }
      pg_lock(&dv->lock);
      int entered = pgb_enter(dv->bk) == PION_GPU_OK;
      for (uint32_t j = 0; j < k; j++) {
        free_obj(dv, batch[j].kind, batch[j].obj);
      }
      if (entered) {
        (void)pgb_leave(dv->bk); /* teardown: see discard_obj */
      }
      pg_unlock(&dv->lock);
    }
  }
  free_jobs(dv, jobs);
  pg_lock(&g_table_lock);
  free_slot_locked((uint32_t)d);
  pg_unlock(&g_table_lock);
  pgb_device_free(dv->bk);
  pg_mutex_destroy(&dv->lock);
  free(dv);
}

/* ------------------------------------------------------------------------------------------ */
/* Buffers                                                                                      */
/* ------------------------------------------------------------------------------------------ */

static int index_size(int usage) {
  return usage == PION_GPU_BUF_INDEX16 ? 2 : usage == PION_GPU_BUF_INDEX32 ? 4 : 0;
}

static uint32_t read_index(const unsigned char *p, int isz, int64_t i) {
  if (isz == 2) {
    return (uint32_t)p[i * 2] | ((uint32_t)p[i * 2 + 1] << 8);
  }
  return (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) | ((uint32_t)p[i * 4 + 2] << 16) |
         ((uint32_t)p[i * 4 + 3] << 24);
}

static uint32_t max_index_of(const unsigned char *p, int isz, int64_t first, int64_t count) {
  uint32_t m = 0;
  for (int64_t i = first; i < first + count; i++) {
    uint32_t v = read_index(p, isz, i);
    if (v > m) {
      m = v;
    }
  }
  return m;
}

int64_t pion_gpu_buffer_new(int64_t dev, int usage, const void *data, int64_t len, char **err) {
  if (usage < PION_GPU_BUF_VERTEX || usage > PION_GPU_BUF_UNIFORM) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "unknown buffer usage");
  }
  if (len <= 0 || len > PION_GPU_MAX_BUFFER_BYTES || !data) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "buffer size must be 1..256 MiB with data");
  }
  int isz = index_size(usage);
  if (isz && len % isz != 0) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "index buffer size is not a multiple of the index size");
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  pg_buffer *b = (pg_buffer *)calloc(1, sizeof *b);
  int64_t rc = PION_GPU_E_OUT_OF_MEMORY;
  if (!b) {
    goto out;
  }
  b->usage = usage;
  b->size = len;
  if (isz) {
    b->shadow = (unsigned char *)malloc((size_t)len);
    if (!b->shadow) {
      free(b);
      goto out;
    }
    memcpy(b->shadow, data, (size_t)len);
    b->max_index = max_index_of(b->shadow, isz, 0, len / isz);
  }
  rc = dev_enter(d);
  if (rc != PION_GPU_OK) {
    free(b->shadow);
    free(b);
    goto out;
  }
  rc = pgb_buffer_new(d->bk, usage, data, (size_t)len, &b->bk);
  rc = leave_with(d, (int)rc);
  if (rc != PION_GPU_OK) {
    if (rc == PION_GPU_E_UNSUPPORTED) {
      pgb_set_err(err, "buffer usage or size is not supported by this backend");
    }
    if (b->bk) {
      discard_obj(d, K_BUFFER, b);
    } else {
      free(b->shadow);
      free(b);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_BUFFER, b);
  if (rc < 0) {
    discard_obj(d, K_BUFFER, b);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  unpin((uint32_t)di);
  return rc;
}

int pion_gpu_buffer_update(int64_t dev, int64_t buf, int64_t offset, const void *data, int64_t len,
                           char **err) {
  uint32_t di, bi;
  if (pin_pair(dev, buf, K_BUFFER, &di, &bi) != PION_GPU_OK) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj(di);
  pg_buffer *b = (pg_buffer *)g_slots[bi].obj; /* pinned: stays valid */
  int rc = PION_GPU_OK;
  int isz = index_size(b->usage);
  /* Only a confirmed upload may change the shadow used for draw bounds.
   * Refuse even empty index writes in a batch. Outside, empty writes still
   * need no current context. Decide and write under the same device lock. */
  pg_lock(&d->lock);
  if (isz && pgb_in_batch(d->bk)) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "update index buffers outside a GLES3 batch");
  } else if (offset < 0 || len < 0 || offset > b->size || len > b->size - offset || (len > 0 && !data)) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "update range is outside the buffer");
  } else if (isz && (offset % isz != 0 || len % isz != 0)) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "index buffer update is not index-aligned");
  } else if (len > 0) {
    rc = pgb_enter(d->bk);
    if (rc == PION_GPU_OK) {
      rc = pgb_buffer_write(d->bk, b->bk, (size_t)offset, data, (size_t)len);
      if (rc == PION_GPU_OK && isz) {
        memcpy(b->shadow + offset, data, (size_t)len);
        b->max_index = max_index_of(b->shadow, isz, 0, b->size / isz);
      }
      rc = leave_with(d, rc);
      goto out;
    }
  }
  pg_unlock(&d->lock);
out:
  unpin_pair(di, bi);
  return rc;
}

void pion_gpu_buffer_destroy(int64_t dev, int64_t buf) { destroy_obj(dev, buf, K_BUFFER); }

/* ------------------------------------------------------------------------------------------ */
/* Textures and samplers                                                                        */
/* ------------------------------------------------------------------------------------------ */

int64_t pion_gpu_texture_new(int64_t dev, int w, int h, int fmt, int mipmaps, const void *data,
                             int64_t len, char **err) {
  int bpp = texel_bytes(fmt);
  if (bpp == 0) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "texture format must be a color format");
  }
  if (w <= 0 || h <= 0 || w > PION_GPU_MAX_TEXTURE_DIM || h > PION_GPU_MAX_TEXTURE_DIM) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "texture size must be 1..16384");
  }
  if (fmt == PION_GPU_FMT_RGBA32_FLOAT && mipmaps) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "Rgba32Float textures cannot be mipmapped");
  }
  int64_t need = (int64_t)w * h * bpp;
  if (len != 0 && (len != need || !data)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "texture data must be empty or exactly w * h * texel bytes");
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int64_t rc;
  if (w > d->caps.max_texture_dim || h > d->caps.max_texture_dim) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "texture size exceeds the device limit");
    goto out;
  }
  pg_texture *t = (pg_texture *)calloc(1, sizeof *t);
  if (!t) {
    rc = PION_GPU_E_OUT_OF_MEMORY;
    goto out;
  }
  t->w = w;
  t->h = h;
  t->fmt = fmt;
  t->levels = mipmaps ? mip_levels(w, h) : 1;
  rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_texture_new(d->bk, w, h, fmt, mipmaps != 0, len ? data : NULL, &t->bk, err);
    rc = leave_with(d, (int)rc);
  }
  if (rc != PION_GPU_OK) {
    if (t->bk) {
      discard_obj(d, K_TEXTURE, t);
    } else {
      free(t);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_TEXTURE, t);
  if (rc < 0) {
    discard_obj(d, K_TEXTURE, t);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  unpin((uint32_t)di);
  return rc;
}

void pion_gpu_texture_destroy(int64_t dev, int64_t tex) { destroy_obj(dev, tex, K_TEXTURE); }

int pion_gpu_texture_generate_mipmaps(int64_t dev, int64_t tex, char **err) {
  uint32_t di, ti;
  if (pin_pair(dev, tex, K_TEXTURE, &di, &ti) != PION_GPU_OK) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj(di);
  pg_texture *t = (pg_texture *)g_slots[ti].obj; /* pinned (a render target's: the target too) */
  int rc;
  if (d->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "generate_mipmaps is not supported on adopted devices");
  } else if (is_depth_fmt(t->fmt)) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "depth textures have no mipmaps");
  } else if (t->levels <= 1) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "texture has no mip levels (create it with mipmaps)");
  } else if (is_float_fmt(t->fmt) && !d->caps.float_targets) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "float mipmap generation is not supported by this device");
  } else {
    rc = dev_enter(d);
    if (rc == PION_GPU_OK) {
      rc = pgb_texture_generate_mipmaps(d->bk, t->bk, err);
      rc = leave_with(d, rc);
    }
  }
  unpin_pair(di, ti);
  return rc;
}

int64_t pion_gpu_sampler_new(int64_t dev, int wrap_s, int wrap_t, int mag, int min, int compare,
                             char **err) {
  if (wrap_s < 0 || wrap_s > PION_GPU_ADDR_MIRROR || wrap_t < 0 || wrap_t > PION_GPU_ADDR_MIRROR) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "unknown address mode");
  }
  if (mag < 0 || mag > PION_GPU_FILTER_LINEAR) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "mag_filter must be Nearest or Linear");
  }
  if (min < 0 || min > PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "unknown min_filter");
  }
  if (compare < PION_GPU_CMP_NONE || compare > PION_GPU_CMP_ALWAYS) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "unknown compare function");
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int64_t rc;
  pg_sampler *s = (pg_sampler *)calloc(1, sizeof *s);
  if (!s) {
    rc = PION_GPU_E_OUT_OF_MEMORY;
    goto out;
  }
  s->mag = mag;
  s->min = min;
  s->compare = compare;
  pgb_sampler_desc sd = {wrap_s, wrap_t, mag, min, compare};
  rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_sampler_new(d->bk, &sd, &s->bk);
    rc = leave_with(d, (int)rc);
  }
  if (rc != PION_GPU_OK) {
    if (s->bk) {
      discard_obj(d, K_SAMPLER, s);
    } else {
      free(s);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_SAMPLER, s);
  if (rc < 0) {
    discard_obj(d, K_SAMPLER, s);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  unpin((uint32_t)di);
  return rc;
}

void pion_gpu_sampler_destroy(int64_t dev, int64_t samp) { destroy_obj(dev, samp, K_SAMPLER); }

/* ------------------------------------------------------------------------------------------ */
/* Render targets                                                                               */
/* ------------------------------------------------------------------------------------------ */

int64_t pion_gpu_rt_new_ex(int64_t dev, int w, int h, int color_fmt, int depth_fmt, int samples,
                           int mipmaps, char **err) {
  if (color_fmt != PION_GPU_FMT_NONE && !is_target_fmt(color_fmt)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                "render target color format must be Rgba8Unorm, Rgba8UnormSrgb, Rg16Float or Rgba16Float");
  }
  if (depth_fmt != PION_GPU_FMT_NONE && !is_depth_fmt(depth_fmt)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "render target depth format must be a depth format");
  }
  if (color_fmt == PION_GPU_FMT_NONE && depth_fmt == PION_GPU_FMT_NONE) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "render target needs a color or a depth format");
  }
  if (w <= 0 || h <= 0 || w > PION_GPU_MAX_TEXTURE_DIM || h > PION_GPU_MAX_TEXTURE_DIM) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "render target size must be 1..16384");
  }
  if (samples != 1 && samples != 4) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "sample_count must be 1 or 4");
  }
  if (mipmaps != 0 && mipmaps != 1) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "mipmaps must be 0 or 1");
  }
  if (color_fmt == PION_GPU_FMT_NONE && (samples != 1 || mipmaps)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "a depth-only render target takes 1 sample and no mipmaps");
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int64_t rc;
  if (w > d->caps.max_texture_dim || h > d->caps.max_texture_dim) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "render target size exceeds the device limit");
    goto out;
  }
  if (is_float_fmt(color_fmt) && (!d->caps.float_targets || (samples > 1 && !d->caps.float_msaa))) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "float render targets are not supported by this device");
    goto out;
  }
  pg_rt *r = (pg_rt *)calloc(1, sizeof *r);
  if (!r) {
    rc = PION_GPU_E_OUT_OF_MEMORY;
    goto out;
  }
  r->w = w;
  r->h = h;
  r->color_fmt = color_fmt;
  r->depth_fmt = depth_fmt;
  r->fmt = color_fmt != PION_GPU_FMT_NONE ? color_fmt : depth_fmt;
  r->has_depth = depth_fmt != PION_GPU_FMT_NONE;
  r->samples = samples;
  r->color.w = r->depth.w = w;
  r->color.h = r->depth.h = h;
  r->color.fmt = color_fmt;
  r->color.levels = mipmaps ? mip_levels(w, h) : 1;
  r->depth.fmt = depth_fmt;
  r->depth.levels = 1;
  r->color.rt = r->depth.rt = r;
  r->color_sampleable = color_fmt != PION_GPU_FMT_NONE ? 1 : 0;
  rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_rt_new(d->bk, w, h, color_fmt, depth_fmt, samples, mipmaps, &r->bk, &r->color.bk,
                    &r->depth.bk, err);
    rc = leave_with(d, (int)rc);
  }
  if (rc != PION_GPU_OK) {
    if (r->bk) {
      discard_obj(d, K_RT, r);
    } else {
      free(r);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_RT, r);
  if (rc < 0) {
    discard_obj(d, K_RT, r);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  unpin((uint32_t)di);
  return rc;
}

int64_t pion_gpu_rt_new(int64_t dev, int w, int h, int color_fmt, int has_depth, int samples,
                        char **err) {
  if (color_fmt == PION_GPU_FMT_NONE) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "render target color format must be a color format");
  }
  return pion_gpu_rt_new_ex(dev, w, h, color_fmt,
                            has_depth ? PION_GPU_FMT_DEPTH24_STENCIL8 : PION_GPU_FMT_NONE, samples, 0,
                            err);
}

/* The handle of one of a render target's own textures (`depth`: its depth texture), allocated
 * on first use and given out again while it lives. */
static int64_t rt_view(int64_t dev, int64_t rt, int depth, char **err) {
  pg_lock(&g_table_lock);
  int64_t h;
  for (;;) {
    int64_t d = lookup_locked(dev, K_DEVICE, -1);
    int64_t o = d >= 0 ? lookup_locked(rt, K_RT, d) : -1;
    if (o < 0) {
      pg_unlock(&g_table_lock);
      return PION_GPU_E_INVALID_HANDLE;
    }
    pg_rt *r = (pg_rt *)g_slots[o].obj;
    pg_texture *t = depth ? &r->depth : &r->color;
    int64_t *viewp = depth ? &r->dview : &r->view;
    if (!t->bk || (!depth && !r->color_sampleable)) {
      pg_unlock(&g_table_lock);
      return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                  depth ? "render target has no sampleable depth (no depth buffer, or multisampled depth "
                          "this device cannot resolve)"
                        : r->color_fmt == PION_GPU_FMT_NONE
                              ? "a depth-only render target has no color texture"
                              : "wrapped host render target texture does not allow shader read");
    }
    h = *viewp;
    if (h != 0 && lookup_locked(h, K_TEXTURE, d) >= 0) {
      break; /* the live handle: give it out again */
    }
    int64_t v = h != 0 ? slot_of_locked(h, K_TEXTURE) : -1;
    if (v >= 0 && g_slots[v].closing) {
      /* A `pion_gpu_texture_destroy` of the old handle is draining it; it clears `*viewp` and
       * frees the slot before broadcasting. Replacing `*viewp` now would lose track of that
       * retirement (the render target's destroy only waits for the handle it records), so wait
       * for it, then look everything up again: the render target may be gone by then. */
      pg_wait(&g_cond, &g_table_lock);
      continue;
    }
    h = alloc_slot_locked(K_TEXTURE, t, (uint32_t)d);
    *viewp = h > 0 ? h : 0;
    break;
  }
  pg_unlock(&g_table_lock);
  if (h < 0) {
    return fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
  return h;
}

int64_t pion_gpu_rt_texture(int64_t dev, int64_t rt, char **err) { return rt_view(dev, rt, 0, err); }

int64_t pion_gpu_rt_depth_texture(int64_t dev, int64_t rt, char **err) {
  return rt_view(dev, rt, 1, err);
}

int pion_gpu_rt_size(int64_t dev, int64_t rt, int64_t *out) {
  pg_lock(&g_table_lock);
  int64_t d = lookup_locked(dev, K_DEVICE, -1);
  int64_t o = d >= 0 ? lookup_locked(rt, K_RT, d) : -1;
  if (o >= 0 && out) {
    pg_rt *r = (pg_rt *)g_slots[o].obj;
    out[0] = r->w;
    out[1] = r->h;
  }
  pg_unlock(&g_table_lock);
  return o >= 0 ? PION_GPU_OK : PION_GPU_E_INVALID_HANDLE;
}

void pion_gpu_rt_destroy(int64_t dev, int64_t rt) { destroy_obj(dev, rt, K_RT); }

/* ------------------------------------------------------------------------------------------ */
/* Descriptor reader                                                                            */
/* ------------------------------------------------------------------------------------------ */

typedef struct rd {
  const unsigned char *p;
  int64_t len, pos;
  int bad;
} rd;

static int32_t rd_i32(rd *r) {
  if (r->bad || r->len - r->pos < 4) {
    r->bad = 1;
    return 0;
  }
  const unsigned char *q = r->p + r->pos;
  r->pos += 4;
  return (int32_t)((uint32_t)q[0] | ((uint32_t)q[1] << 8) | ((uint32_t)q[2] << 16) |
                   ((uint32_t)q[3] << 24));
}

static int64_t rd_i64(rd *r) {
  uint32_t lo = (uint32_t)rd_i32(r);
  uint32_t hi = (uint32_t)rd_i32(r);
  return (int64_t)(((uint64_t)hi << 32) | lo);
}

static float rd_f32(rd *r) {
  uint32_t u = (uint32_t)rd_i32(r);
  float f;
  memcpy(&f, &u, sizeof f);
  return f;
}

/* A length-prefixed string copied with a NUL (no embedded NUL); NULL on error. */
static char *rd_str(rd *r, int64_t max) {
  int32_t n = rd_i32(r);
  if (r->bad || n < 0 || n > max || r->len - r->pos < n) {
    r->bad = 1;
    return NULL;
  }
  if (memchr(r->p + r->pos, 0, (size_t)n)) {
    r->bad = 1;
    return NULL;
  }
  char *s = (char *)malloc((size_t)n + 1);
  if (!s) {
    r->bad = 2;
    return NULL;
  }
  memcpy(s, r->p + r->pos, (size_t)n);
  s[n] = 0;
  r->pos += n;
  return s;
}

static int is_ident(const char *s) {
  if (!s || !s[0] || strlen(s) > 255) {
    return 0;
  }
  for (const char *c = s; *c; c++) {
    int ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '_' ||
             (c != s && *c >= '0' && *c <= '9') || (c != s && (*c == '.' || *c == '[' || *c == ']'));
    if (!ok) {
      return 0;
    }
  }
  return 1;
}

static int in_range(int v, int lo, int hi) { return v >= lo && v <= hi; }

static int vf_bytes(int f) {
  switch (f) {
    case PION_GPU_VF_FLOAT32:
    case PION_GPU_VF_UINT32:
      return 4;
    case PION_GPU_VF_FLOAT32X2:
      return 8;
    case PION_GPU_VF_FLOAT32X3:
      return 12;
    case PION_GPU_VF_FLOAT32X4:
      return 16;
    default:
      return 0;
  }
}

static void free_pipeline_desc(pgb_pipeline_desc *pd) {
  free((void *)pd->glsl_vertex);
  free((void *)pd->glsl_fragment);
  free((void *)pd->msl_source);
  free((void *)pd->msl_vertex_entry);
  free((void *)pd->msl_fragment_entry);
  free((void *)pd->hlsl_source);
  free((void *)pd->hlsl_vertex_entry);
  free((void *)pd->hlsl_fragment_entry);
  for (int i = 0; i < pd->n_uniform_blocks; i++) {
    free((void *)pd->uniform_blocks[i].name);
  }
  for (int i = 0; i < pd->n_texture_bindings; i++) {
    free((void *)pd->texture_bindings[i].name);
  }
}

/* Parses and validates a serialized PipelineDesc. */
static int parse_pipeline(const void *data, int64_t len, pgb_pipeline_desc *pd, char **err) {
  memset(pd, 0, sizeof *pd);
  rd r = {(const unsigned char *)data, len, 0, 0};
  const int64_t src_max = 16LL << 20;
  pd->glsl_vertex = rd_str(&r, src_max);
  pd->glsl_fragment = rd_str(&r, src_max);
  pd->msl_source = rd_str(&r, src_max);
  pd->msl_vertex_entry = rd_str(&r, 255);
  pd->msl_fragment_entry = rd_str(&r, 255);
  int nub = rd_i32(&r);
  if (r.bad || !in_range(nub, 0, PION_GPU_MAX_BINDING_SLOT + 1)) {
    goto bad;
  }
  for (int i = 0; i < nub; i++) {
    pgb_name_slot *u = &pd->uniform_blocks[i];
    u->slot = rd_i32(&r);
    u->name = rd_str(&r, 255);
    pd->n_uniform_blocks = i + 1;
    if (r.bad || !in_range(u->slot, 0, PION_GPU_MAX_BINDING_SLOT) || !is_ident(u->name)) {
      goto bad;
    }
    for (int j = 0; j < i; j++) {
      if (pd->uniform_blocks[j].slot == u->slot || !strcmp(pd->uniform_blocks[j].name, u->name)) {
        goto bad;
      }
    }
  }
  int ntb = rd_i32(&r);
  if (r.bad || !in_range(ntb, 0, PION_GPU_MAX_TEXTURE_BINDINGS)) {
    goto bad;
  }
  for (int i = 0; i < ntb; i++) {
    pgb_name_slot *t = &pd->texture_bindings[i];
    t->slot = rd_i32(&r);
    t->slot2 = rd_i32(&r);
    t->name = rd_str(&r, 255);
    pd->n_texture_bindings = i + 1;
    if (r.bad || !in_range(t->slot, 0, PION_GPU_MAX_BINDING_SLOT) ||
        !in_range(t->slot2, 0, PION_GPU_MAX_BINDING_SLOT) || !is_ident(t->name)) {
      goto bad;
    }
    for (int j = 0; j < i; j++) {
      if (!strcmp(pd->texture_bindings[j].name, t->name) ||
          (pd->texture_bindings[j].slot == t->slot && pd->texture_bindings[j].slot2 == t->slot2)) {
        goto bad;
      }
    }
  }
  pd->stride = rd_i32(&r);
  int na = rd_i32(&r);
  if (r.bad || !in_range(na, 0, PION_GPU_MAX_ATTRS)) {
    goto bad;
  }
  for (int i = 0; i < na; i++) {
    pgb_attr *a = &pd->attrs[i];
    a->location = rd_i32(&r);
    a->format = rd_i32(&r);
    a->offset = rd_i32(&r);
    pd->n_attrs = i + 1;
    if (r.bad) {
      goto bad;
    }
    if (!in_range(a->location, 0, PION_GPU_MAX_ATTRS - 1) || vf_bytes(a->format) == 0) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "vertex attribute location or format out of range");
    }
    for (int j = 0; j < i; j++) {
      if (pd->attrs[j].location == a->location) {
        return fail(err, PION_GPU_E_INVALID_ARGUMENT, "duplicate vertex attribute location");
      }
    }
  }
  pd->color_format = rd_i32(&r);
  pd->has_depth = rd_i32(&r);
  pd->sample_count = rd_i32(&r);
  pd->topology = rd_i32(&r);
  pd->cull_mode = rd_i32(&r);
  pd->front_face = rd_i32(&r);
  pd->depth_test = rd_i32(&r);
  pd->depth_write = rd_i32(&r);
  pd->depth_compare = rd_i32(&r);
  pd->blend_enabled = rd_i32(&r);
  pd->src_rgb = rd_i32(&r);
  pd->dst_rgb = rd_i32(&r);
  pd->op_rgb = rd_i32(&r);
  pd->src_alpha = rd_i32(&r);
  pd->dst_alpha = rd_i32(&r);
  pd->op_alpha = rd_i32(&r);
  /* v0.2 extension (optional, so v0.1 descriptors still parse): polygon offset, then the
   * vertex buffer streams (stride, step mode) and each attribute's stream. Without it there is
   * one per-vertex stream of `stride` holding every attribute. */
  pd->n_streams = 1;
  pd->stream_stride[0] = pd->stride;
  pd->stream_step[0] = PION_GPU_STEP_VERTEX;
  if (!r.bad && r.pos < r.len) {
    pd->polygon_offset = rd_i32(&r);
    pd->offset_factor = rd_f32(&r);
    pd->offset_units = rd_f32(&r);
    int ns = rd_i32(&r);
    if (r.bad || !in_range(ns, 1, PION_GPU_MAX_VERTEX_BUFFERS)) {
      goto bad;
    }
    pd->n_streams = ns;
    for (int i = 0; i < ns; i++) {
      pd->stream_stride[i] = rd_i32(&r);
      pd->stream_step[i] = rd_i32(&r);
    }
    for (int i = 0; i < pd->n_attrs; i++) {
      pd->attrs[i].slot = rd_i32(&r);
    }
    if (r.bad) {
      goto bad;
    }
    if (pd->stream_stride[0] != pd->stride) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "stream 0 stride differs from the vertex layout stride");
    }
    /* v0.4 extension (optional, after v0.2): HLSL source and entry points for Direct3D 11. */
    if (!r.bad && r.pos < r.len) {
      pd->hlsl_source = rd_str(&r, src_max);
      pd->hlsl_vertex_entry = rd_str(&r, 255);
      pd->hlsl_fragment_entry = rd_str(&r, 255);
    }
  }
  if (r.bad || r.pos != r.len) {
    goto bad;
  }
  for (int s = 0; s < pd->n_streams; s++) {
    if (!in_range(pd->stream_step[s], PION_GPU_STEP_VERTEX, PION_GPU_STEP_INSTANCE)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "unknown vertex step mode");
    }
  }
  for (int i = 0; i < pd->n_attrs; i++) {
    pgb_attr *a = &pd->attrs[i];
    if (!in_range(a->slot, 0, pd->n_streams - 1)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "vertex attribute stream out of range");
    }
    int st = pd->stream_stride[a->slot];
    if (!in_range(st, 4, PION_GPU_MAX_STRIDE) || st % 4 != 0) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "vertex stride must be a multiple of 4 in 4..2048");
    }
    if (a->offset < 0 || a->offset % 4 != 0 || a->offset > st - vf_bytes(a->format)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "vertex attribute out of range of the stride");
    }
  }
  pd->depth_only = is_depth_fmt(pd->color_format);
  if (!is_host_target_fmt(pd->color_format) && !pd->depth_only) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "pipeline color format must be a color format");
  }
  if (pd->depth_only && (pd->has_depth != 1 || pd->sample_count != 1)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                "a depth-only pipeline (depth color_format) needs has_depth and 1 sample");
  }
  if (!in_range(pd->polygon_offset, 0, 1) || !isfinite(pd->offset_factor) ||
      !isfinite(pd->offset_units)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "polygon offset must be finite");
  }
  if (!in_range(pd->has_depth, 0, 1) || (pd->sample_count != 1 && pd->sample_count != 4) ||
      !in_range(pd->topology, 0, 2) || !in_range(pd->cull_mode, 0, 2) ||
      !in_range(pd->front_face, 0, 1) || !in_range(pd->depth_test, 0, 1) ||
      !in_range(pd->depth_write, 0, 1) || !in_range(pd->depth_compare, 0, 8) ||
      !in_range(pd->blend_enabled, 0, 1) || !in_range(pd->src_rgb, 0, 9) ||
      !in_range(pd->dst_rgb, 0, 9) || !in_range(pd->src_alpha, 0, 9) ||
      !in_range(pd->dst_alpha, 0, 9) || !in_range(pd->op_rgb, 0, 4) || !in_range(pd->op_alpha, 0, 4)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "pipeline state value out of range");
  }
  if (pd->depth_test && pd->depth_compare == PION_GPU_CMP_NONE) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "depth test needs a compare function");
  }
  if (!pd->has_depth) {
    pd->depth_test = 0;
    pd->depth_write = 0;
    pd->polygon_offset = 0;
  }
  if (!pd->polygon_offset) {
    pd->offset_factor = 0.0f;
    pd->offset_units = 0.0f;
  }
  return PION_GPU_OK;
bad:
  if (r.bad == 2) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed pipeline descriptor");
}

/* Checks a parsed pipeline against the device and copies what the core keeps of it into `p`. */
static int pipeline_meta(const pg_device *d, const pgb_pipeline_desc *pd, pg_pipeline *p, char **err) {
  if (is_float_fmt(pd->color_format) &&
      (!d->caps.float_targets || (pd->sample_count > 1 && !d->caps.float_msaa))) {
    return fail(err, PION_GPU_E_UNSUPPORTED, "float render targets are not supported by this device");
  }
  if (pd->color_format == PION_GPU_FMT_BGRA8_UNORM && !d->caps.bgra8_targets) {
    return fail(err, PION_GPU_E_UNSUPPORTED, "Bgra8Unorm pipelines are not supported by this device");
  }
  p->color_format = pd->color_format;
  p->has_depth = pd->has_depth;
  p->sample_count = pd->sample_count;
  p->n_streams = pd->n_streams;
  for (int i = 0; i < pd->n_streams; i++) {
    p->stream_stride[i] = pd->stream_stride[i];
    p->stream_step[i] = pd->stream_step[i];
  }
  for (int i = 0; i < pd->n_attrs; i++) {
    p->stream_used[pd->attrs[i].slot] = 1;
  }
  p->n_ub = pd->n_uniform_blocks;
  for (int i = 0; i < pd->n_uniform_blocks; i++) {
    p->ub_slot[i] = pd->uniform_blocks[i].slot;
  }
  p->n_tb = pd->n_texture_bindings;
  for (int i = 0; i < pd->n_texture_bindings; i++) {
    p->tb_tex[i] = pd->texture_bindings[i].slot;
    p->tb_samp[i] = pd->texture_bindings[i].slot2;
  }
  return PION_GPU_OK;
}

int64_t pion_gpu_pipeline_new(int64_t dev, const void *desc, int64_t len, char **err) {
  if (!desc || len <= 0 || len > PION_GPU_MAX_DESC_BYTES) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed pipeline descriptor");
  }
  pgb_pipeline_desc pd;
  int64_t rc = parse_pipeline(desc, len, &pd, err);
  if (rc != PION_GPU_OK) {
    free_pipeline_desc(&pd);
    return rc;
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    free_pipeline_desc(&pd);
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  pg_pipeline *p = (pg_pipeline *)calloc(1, sizeof *p);
  if (!p) {
    rc = PION_GPU_E_OUT_OF_MEMORY;
    goto out;
  }
  rc = pipeline_meta(d, &pd, p, err);
  if (rc != PION_GPU_OK) {
    free(p);
    goto out;
  }
  rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_pipeline_new(d->bk, &pd, &p->bk, p->ub_min, err);
    rc = leave_with(d, (int)rc);
  }
  if (rc != PION_GPU_OK) {
    if (p->bk) {
      discard_obj(d, K_PIPELINE, p);
    } else {
      free(p);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_PIPELINE, p);
  if (rc < 0) {
    discard_obj(d, K_PIPELINE, p);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  free_pipeline_desc(&pd);
  unpin((uint32_t)di);
  return rc;
}

/* Prefixes the message in `*err` (or, without one, the status) with `pipeline <index>: `. */
static void prefix_err(char **err, int index, int status) {
  if (!err) {
    return;
  }
  char head[48];
  snprintf(head, sizeof head, "pipeline %d: ", index);
  const char *body = *err ? *err : status == PION_GPU_E_OUT_OF_MEMORY ? "out of memory" : "failed";
  size_t hn = strlen(head), bn = strlen(body);
  char *m = (char *)malloc(hn + bn + 1);
  if (!m) {
    return; /* keep the unprefixed message */
  }
  memcpy(m, head, hn);
  memcpy(m + hn, body, bn + 1);
  free(*err);
  *err = m;
}

static uint32_t rd_u32_at(const unsigned char *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Frees a batch's core objects and the backend pipelines they hold (device lock not held). */
static void discard_batch(pg_device *d, pg_pipeline **ps, int n) {
  int any_bk = 0;
  for (int i = 0; i < n; i++) {
    any_bk |= ps[i] && ps[i]->bk;
  }
  if (any_bk) {
    pg_lock(&d->lock);
    int entered = pgb_enter(d->bk) == PION_GPU_OK;
    for (int i = 0; i < n; i++) {
      if (ps[i] && ps[i]->bk) {
        pgb_pipeline_free(d->bk, ps[i]->bk);
        ps[i]->bk = NULL;
      }
    }
    if (entered) {
      (void)pgb_leave(d->bk); /* teardown: see discard_obj */
    }
    pg_unlock(&d->lock);
  }
  for (int i = 0; i < n; i++) {
    free(ps[i]);
    ps[i] = NULL;
  }
}

#define PG_UB_SLOTS ((size_t)PION_GPU_MAX_BINDING_SLOT + 1)

/* The pipeline count a batch begins with, or a status. */
static int batch_count(const void *descs, int64_t len, char **err) {
  if (!descs || len < 4 || len > PION_GPU_MAX_BATCH_BYTES) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed pipeline batch");
  }
  uint32_t count = rd_u32_at((const unsigned char *)descs);
  if (count > PION_GPU_MAX_BATCH_PIPELINES) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "too many pipelines in one batch (at most 256)");
  }
  return (int)count;
}

/* Finds the `count` descriptors behind it (offsets only, so a malformed frame never parses any). */
static int batch_frame(const unsigned char *bytes, int64_t len, int count, int64_t *off,
                       int64_t *dlen, char **err) {
  int64_t pos = 4;
  for (int i = 0; i < count; i++) {
    if (len - pos < 4) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed pipeline batch");
    }
    int64_t n = (int64_t)rd_u32_at(bytes + pos);
    pos += 4;
    if (n <= 0 || n > PION_GPU_MAX_DESC_BYTES || len - pos < n) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed pipeline batch");
    }
    off[i] = pos;
    dlen[i] = n;
    pos += n;
  }
  if (pos != len) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed pipeline batch");
  }
  return PION_GPU_OK;
}

/* Allocates `b` for `n` pipelines and parses every descriptor (outside every lock). `b` is
 * released with `batch_free` whatever this returns. */
static int batch_parse(pg_batch *b, const unsigned char *bytes, const int64_t *off,
                       const int64_t *dlen, int n, int *bad, char **err) {
  b->n = n;
  b->pds = (pgb_pipeline_desc *)calloc((size_t)n, sizeof *b->pds);
  b->ps = (pg_pipeline **)calloc((size_t)n, sizeof *b->ps);
  b->bks = (void **)calloc((size_t)n, sizeof *b->bks);
  b->ub = (int64_t *)calloc((size_t)n * PG_UB_SLOTS, sizeof *b->ub);
  if (!b->pds || !b->ps || !b->bks || !b->ub) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  while (b->parsed < n) {
    int i = b->parsed++; /* counted first: its partial strings are freed with the rest */
    int rc = parse_pipeline(bytes + off[i], dlen[i], &b->pds[i], err);
    if (rc != PION_GPU_OK) {
      *bad = i;
      return rc;
    }
  }
  return PION_GPU_OK;
}

/* Checks every descriptor against the pinned device `d` and makes the core objects. */
static int batch_meta(const pg_device *d, pg_batch *b, int *bad, char **err) {
  for (int i = 0; i < b->n; i++) {
    b->ps[i] = (pg_pipeline *)calloc(1, sizeof **b->ps);
    if (!b->ps[i]) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    int rc = pipeline_meta(d, &b->pds[i], b->ps[i], err);
    if (rc != PION_GPU_OK) {
      *bad = i;
      return rc;
    }
  }
  return PION_GPU_OK;
}

/* Hands the backend's pipelines and uniform sizes over to the core objects. */
static void batch_take_backend(pg_batch *b) {
  for (int i = 0; i < b->n; i++) {
    b->ps[i]->bk = b->bks[i];
    b->bks[i] = NULL;
    memcpy(b->ps[i]->ub_min, b->ub + (size_t)i * PG_UB_SLOTS, sizeof b->ps[i]->ub_min);
  }
}

/* Publishes all or nothing: one g_table_lock hold, after checking there is room for every slot
 * (a free slot always has a generation below the maximum, so none of these can fail). */
static int batch_publish(pg_batch *b, uint32_t di, int64_t *out, char **err) {
  pg_lock(&g_table_lock);
  if ((int64_t)g_nfree + (PION_GPU_MAX_SLOTS - (int64_t)g_used) < b->n) {
    pg_unlock(&g_table_lock);
    return fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
  for (int i = 0; i < b->n; i++) {
    out[i] = alloc_slot_locked(K_PIPELINE, b->ps[i], di);
  }
  pg_unlock(&g_table_lock);
  for (int i = 0; i < b->n; i++) {
    b->ps[i] = NULL; /* owned by the table now */
  }
  return b->n;
}

static void batch_free_descs(pg_batch *b) {
  for (int i = 0; i < b->parsed; i++) {
    free_pipeline_desc(&b->pds[i]);
  }
  b->parsed = 0;
  free(b->pds);
  b->pds = NULL;
}

/* Frees what is left of a batch; its backend pipelines are gone or handed over already. */
static void batch_free(pg_batch *b) {
  batch_free_descs(b);
  for (int i = 0; b->ps && i < b->n; i++) {
    free(b->ps[i]);
  }
  free(b->ps);
  free(b->bks);
  free(b->ub);
  memset(b, 0, sizeof *b);
}

/* Reports a batch failure: `bad` is the failing index, or -1. */
static int batch_fail(int rc, int bad, int32_t *failed_index, char **err) {
  if (bad >= 0) {
    prefix_err(err, bad, rc);
    if (failed_index) {
      *failed_index = bad;
    }
  }
  return rc;
}

int pion_gpu_pipelines_new(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                           int32_t *failed_index, char **err) {
  if (failed_index) {
    *failed_index = -1;
  }
  int n = batch_count(descs, len, err);
  if (n < 0) {
    return n;
  }
  if (n > 0 && (!out || cap < (int64_t)n)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "pipeline batch output too small");
  }
  int64_t off[PION_GPU_MAX_BATCH_PIPELINES], dlen[PION_GPU_MAX_BATCH_PIPELINES];
  int rc = batch_frame((const unsigned char *)descs, len, n, off, dlen, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  if (n == 0) {
    /* Still a device call: a closed or foreign device is refused like any other. */
    int64_t di = pin_device(dev);
    if (di < 0) {
      return PION_GPU_E_INVALID_HANDLE;
    }
    unpin((uint32_t)di);
    return 0;
  }
  pg_batch b;
  memset(&b, 0, sizeof b);
  int bad = -1;
  /* Every descriptor parses before the device is touched. */
  rc = batch_parse(&b, (const unsigned char *)descs, off, dlen, n, &bad, err);
  if (rc != PION_GPU_OK) {
    batch_free(&b);
    return batch_fail(rc, bad, failed_index, err);
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    batch_free(&b);
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  rc = batch_meta(d, &b, &bad, err);
  if (rc == PION_GPU_OK) {
    rc = dev_enter(d);
    if (rc == PION_GPU_OK) {
      int bfail = -1;
      rc = pgb_pipelines_new(d->bk, b.pds, n, b.bks, b.ub, &bfail, err);
      if (rc == PION_GPU_OK) {
        batch_take_backend(&b);
      } else {
        bad = bfail >= 0 && bfail < n ? bfail : -1;
      }
      rc = leave_with(d, rc);
    }
  }
  if (rc == PION_GPU_OK) {
    rc = batch_publish(&b, (uint32_t)di, out, err);
  }
  if (rc < 0) {
    discard_batch(d, b.ps, n);
    batch_fail(rc, bad, failed_index, err);
  }
  batch_free(&b);
  unpin((uint32_t)di);
  return rc;
}

int pion_gpu_pipelines_begin(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                             int32_t *failed_index, char **err) {
  return pion_gpu_pipelines_new(dev, descs, len, out, cap, failed_index, err);
}

int pion_gpu_pipeline_status(int64_t dev, int64_t pipe, char **err) {
  (void)err;
  uint32_t di = 0, pi = 0;
  int rc = pin_pair(dev, pipe, K_PIPELINE, &di, &pi);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  unpin_pair(di, pi);
  return 1;
}

int pion_gpu_device_idle(int64_t dev, char **err) {
  (void)err;
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  unpin((uint32_t)di);
  return 1;
}

/* ------------------------------------------------------------------------------------------ */
/* Pipeline jobs                                                                                */
/* ------------------------------------------------------------------------------------------ */

#ifdef PION_GPU_TESTING
#include <stdatomic.h>
static void (*_Atomic g_test_compile_hook)(int phase);
void pion_gpu_test_set_compile_hook(void (*hook)(int phase)) {
  atomic_store(&g_test_compile_hook, hook);
}
void pgb_test_compile_point(int phase) {
  void (*hook)(int phase) = atomic_load(&g_test_compile_hook);
  if (hook) {
    hook(phase);
  }
}
/* Live job contexts: compiled or not, dropped or not, until the last thread let go of them. */
static _Atomic int g_test_live_jobs;
int pion_gpu_test_live_jobs(void) { return atomic_load(&g_test_live_jobs); }
static void count_job(int by) { (void)atomic_fetch_add(&g_test_live_jobs, by); }
#else
static void count_job(int by) { (void)by; }
#endif

/* The job `h` names while its handle lives; NULL otherwise. */
static pg_job *lookup_job_locked(int64_t h) {
  if (h <= 0) {
    return NULL;
  }
  uint32_t idx = (uint32_t)((uint64_t)h & 0xFFFFu);
  uint64_t gen = (uint64_t)h >> 16;
  if (idx < JOB_INDEX_BASE || idx >= JOB_INDEX_BASE + PION_GPU_MAX_PIPELINE_JOBS) {
    return NULL;
  }
  const pg_job_slot *s = &g_jobs[idx - JOB_INDEX_BASE];
  return s->gen == gen && s->job && !s->job->cancelled ? s->job : NULL;
}

/* Registers `j`: its handle, or -1 when every slot is taken (dropped jobs keep theirs until they
 * are freed). A slot whose generation reached the
 * maximum is never handed out again. */
static int64_t alloc_job_locked(pg_job *j) {
  for (uint32_t i = 0; i < PION_GPU_MAX_PIPELINE_JOBS; i++) {
    pg_job_slot *s = &g_jobs[i];
    if (!s->job && s->gen < GEN_MAX) {
      s->gen += 1;
      s->job = j;
      return (int64_t)((s->gen << 16) | (JOB_INDEX_BASE + i));
    }
  }
  return -1;
}

/* Takes a job off the table (its handle is dead) and marks it cancelled. Returns 1 when the caller owns the job now, 0
 * when a thread is running it (that thread frees it). */
static int take_job_locked(pg_job_slot *s) {
  pg_job *j = s->job;
  s->job = NULL;
  j->cancelled = 1;
  return j->state != JOB_RUNNING;
}

static pg_job_slot *job_slot(int64_t h) {
  return &g_jobs[((uint64_t)h & 0xFFFFu) - JOB_INDEX_BASE];
}

/* Frees a job that holds no compiled pipeline any more. */
static void free_job(pg_job *j) {
#ifdef PION_GPU_TESTING
  for (int i = 0; j->b.bks && i < j->b.n; i++) {
    if (j->b.bks[i]) {
      fprintf(stderr, "a pipeline job ends without freeing what it compiled\n");
      abort();
    }
  }
#endif
  batch_free(&j->b);
  if (j->bk) {
    pgb_job_close(j->bk);
    count_job(-1);
  }
  free(j->msg);
  free(j);
}

/* Closing device `di`: takes every job of it nobody is running, dropped ones too. */
static pg_job *take_device_jobs_locked(uint32_t di, uint64_t dgen) {
  pg_job *list = NULL;
  device_obj(di)->dropped_jobs = 0;
  for (uint32_t i = 0; i < PION_GPU_MAX_PIPELINE_JOBS; i++) {
    pg_job *j = g_jobs[i].job;
    if (j && j->dev_slot == di && j->dev_gen == dgen && take_job_locked(&g_jobs[i])) {
      j->next = list;
      list = j;
    }
  }
  return list;
}

/* Frees what jobs compiled, on the device thread (device lock not held). */
static void free_compiled(pg_device *d, void **bks, int n) {
  pg_lock(&d->lock);
  int entered = pgb_enter(d->bk) == PION_GPU_OK;
  for (int i = 0; i < n; i++) {
    if (bks[i]) {
      pgb_pipeline_free(d->bk, bks[i]);
      bks[i] = NULL;
    }
  }
  if (entered) {
    (void)pgb_leave(d->bk); /* teardown: see discard_obj */
  }
  pg_unlock(&d->lock);
}

/* Frees jobs with all they compiled, on the device thread. */
static void free_jobs(pg_device *d, pg_job *list) {
  while (list) {
    pg_job *j = list;
    list = j->next;
    free_compiled(d, j->b.bks, j->b.n);
    free_job(j);
  }
}

/* Frees the next few pipelines of dropped jobs of the pinned device `di`, and the jobs that have none
 * left: a few, because this runs inside a frame, whatever was dropped before it. The caller has
 * checked that this thread can enter the device. */
#define REAP_PIPELINES 8
static void reap_dropped(uint32_t di) {
  pg_device *d = device_obj(di);
  void *bks[REAP_PIPELINES];
  int n = 0;
  pg_job *list = NULL;
  pg_lock(&g_table_lock);
  for (uint32_t i = 0; i < PION_GPU_MAX_PIPELINE_JOBS && d->dropped_jobs && n < REAP_PIPELINES; i++) {
    pg_job *j = g_jobs[i].job;
    if (!j || !j->cancelled || j->dev_slot != di) {
      continue;
    }
    for (; j->freed < j->b.n && n < REAP_PIPELINES; j->freed++) {
      bks[n++] = j->b.bks[j->freed];
      j->b.bks[j->freed] = NULL;
    }
    if (j->freed == j->b.n) {
      (void)take_job_locked(&g_jobs[i]);
      d->dropped_jobs -= 1;
      j->next = list;
      list = j;
    }
  }
  pg_unlock(&g_table_lock);
  if (n > 0) {
    free_compiled(d, bks, n);
  }
  while (list) {
    pg_job *j = list;
    list = j->next;
    free_job(j);
  }
}

/* Whether this thread can enter the device (a GLES host context is current). */
static int check_enter(pg_device *d) {
  int rc = dev_enter(d);
  return rc == PION_GPU_OK ? dev_leave(d) : rc;
}

int64_t pion_gpu_pipeline_job_new(int64_t dev, const void *descs, int64_t len, char **err) {
  int n = batch_count(descs, len, err);
  if (n < 0) {
    return n;
  }
  int64_t off[PION_GPU_MAX_BATCH_PIPELINES], dlen[PION_GPU_MAX_BATCH_PIPELINES];
  int64_t rc = batch_frame((const unsigned char *)descs, len, n, off, dlen, err);
  if (rc != PION_GPU_OK) {
    return rc;
  }
  if (n == 0) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "a pipeline job needs at least one pipeline");
  }
  pg_job *j = (pg_job *)calloc(1, sizeof *j);
  if (!j) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  int bad = -1;
  rc = batch_parse(&j->b, (const unsigned char *)descs, off, dlen, n, &bad, err);
  if (rc != PION_GPU_OK) {
    free_job(j);
    return batch_fail((int)rc, bad, NULL, err);
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    free_job(j);
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  if (!d->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "pipeline jobs need an adopted device");
  } else {
    rc = batch_meta(d, &j->b, &bad, err);
  }
  if (rc == PION_GPU_OK) {
    rc = pgb_job_open(d->bk, &j->bk, err);
    if (rc == PION_GPU_OK) {
      count_job(1);
    }
  }
  if (rc == PION_GPU_OK) {
    pg_lock(&g_table_lock);
    j->dev_slot = (uint32_t)di;
    j->dev_gen = g_slots[di].gen;
    rc = alloc_job_locked(j);
    pg_unlock(&g_table_lock);
    if (rc < 0) {
      rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live pipeline jobs");
    }
  }
  if (rc < 0) {
    free_job(j);
    batch_fail((int)rc, bad, NULL, err);
  }
  unpin((uint32_t)di);
  return rc;
}

static int job_cancelled(void *ctx) {
  pg_lock(&g_table_lock);
  int c = ((const pg_job *)ctx)->cancelled;
  pg_unlock(&g_table_lock);
  return c;
}

int pion_gpu_pipeline_job_run(int64_t job) {
  pg_lock(&g_table_lock);
  pg_job *j = lookup_job_locked(job);
  if (!j || j->state != JOB_NEW) {
    int refused = j ? PION_GPU_E_INVALID_ARGUMENT : PION_GPU_E_INVALID_HANDLE;
    pg_unlock(&g_table_lock);
    return refused;
  }
  j->state = JOB_RUNNING;
  pg_unlock(&g_table_lock);
  /* No lock and no pin from here on: the batch is this thread's alone, and the device may be used,
   * or closed, by its own thread meanwhile. */
  pg_batch *b = &j->b;
  int bad = -1;
  char *msg = NULL;
  int rc = pgb_job_compile(j->bk, b->pds, b->n, b->bks, b->ub, job_cancelled, j, &bad, &msg);
  batch_free_descs(b);
  if (rc != PION_GPU_OK && bad >= 0 && bad < b->n) {
    prefix_err(&msg, bad, rc);
  } else {
    bad = -1;
  }
  pg_lock(&g_table_lock);
  if (!j->cancelled) {
    j->rc = rc;
    j->bad = bad;
    j->msg = msg;
    j->state = JOB_DONE; /* the table's again: not to be touched past the unlock */
    pg_unlock(&g_table_lock);
    return rc;
  }
  pg_unlock(&g_table_lock);
  if (rc == PION_GPU_OK) {
    pgb_job_discard(j->bk, b->bks, b->n);
  }
  free(msg);
  free_job(j);
  return PION_GPU_E_INVALID_HANDLE;
}

int pion_gpu_pipeline_job_finish(int64_t dev, int64_t job, int64_t *out, int64_t cap,
                                 int32_t *failed_index, char **err) {
  if (failed_index) {
    *failed_index = -1;
  }
  pg_lock(&g_table_lock);
  int64_t di = lookup_locked(dev, K_DEVICE, -1);
  pg_job *j = di >= 0 ? lookup_job_locked(job) : NULL;
  if (!j || j->dev_slot != (uint32_t)di || j->dev_gen != g_slots[di].gen) {
    pg_unlock(&g_table_lock);
    return PION_GPU_E_INVALID_HANDLE;
  }
  if (j->state != JOB_DONE) {
    pg_unlock(&g_table_lock);
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "the pipeline job has not finished running");
  }
  if (j->rc == PION_GPU_OK && (!out || cap < (int64_t)j->b.n)) {
    pg_unlock(&g_table_lock);
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "pipeline batch output too small");
  }
  g_slots[di].inflight += 1;
  pg_unlock(&g_table_lock);
  pg_device *d = device_obj((uint32_t)di);
  /* On the wrong thread nothing happens, so the caller can try again (as `destroy_obj`). */
  int rc = check_enter(d);
  if (rc == PION_GPU_OK) {
    /* The handle dies here, once: a second finish or a drop on another thread finds nothing. */
    pg_lock(&g_table_lock);
    j = lookup_job_locked(job);
    if (j) {
      (void)take_job_locked(job_slot(job)); /* DONE never runs again, so it is ours */
    }
    pg_unlock(&g_table_lock);
    rc = j ? PION_GPU_OK : PION_GPU_E_INVALID_HANDLE;
  }
  if (rc != PION_GPU_OK) {
    unpin((uint32_t)di);
    return rc;
  }
  reap_dropped((uint32_t)di);
  pg_batch *b = &j->b;
  int n = j->rc == PION_GPU_OK ? b->n : 0; /* 0: a failed job, whose pipelines are gone */
  void *bks[PION_GPU_MAX_BATCH_PIPELINES];
  if (n > 0) {
    batch_take_backend(b);
  }
  for (int i = 0; i < n; i++) {
    bks[i] = b->ps[i]->bk;
  }
  rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = leave_with(d, pgb_job_adopt(d->bk, bks, n, err));
  }
  if (rc == PION_GPU_OK && n > 0) {
    rc = batch_publish(b, (uint32_t)di, out, err);
  }
  if (rc < 0) {
    discard_batch(d, b->ps, n);
  } else {
    if (n == 0) {
      rc = j->rc;
      if (failed_index) {
        *failed_index = j->bad;
      }
    }
    if (err && !*err) {
      *err = j->msg; /* why it failed; beside good pipelines a note, or NULL */
      j->msg = NULL;
    }
  }
  free_job(j);
  unpin((uint32_t)di);
  return rc;
}

void pion_gpu_pipeline_job_drop(int64_t job) {
  pg_lock(&g_table_lock);
  pg_job *j = lookup_job_locked(job);
  const int compiled = j && j->state == JOB_DONE && j->rc == PION_GPU_OK;
  if (compiled && pgb_free_needs_device_thread) {
    /* Its next passes, finishes or the close free them; the job keeps its slot until then. */
    j->cancelled = 1;
    device_obj(j->dev_slot)->dropped_jobs += 1;
    pg_unlock(&g_table_lock);
    return;
  }
  if (!j || !take_job_locked(job_slot(job))) {
    pg_unlock(&g_table_lock);
    return; /* finished, dropped or its device closed already, or a thread is running it */
  }
  pg_unlock(&g_table_lock);
  if (compiled) {
    pgb_job_discard(j->bk, j->b.bks, j->b.n);
  }
  free_job(j);
}

void pion_gpu_pipeline_destroy(int64_t dev, int64_t pipe) { destroy_obj(dev, pipe, K_PIPELINE); }

/* ------------------------------------------------------------------------------------------ */
/* Render pass                                                                                  */
/* ------------------------------------------------------------------------------------------ */

typedef struct raw_draw {
  int64_t pipe, ib;
  int n_vb; /* vertex buffer streams (1 without the v0.2 extension) */
  int64_t vb[PION_GPU_MAX_VERTEX_BUFFERS];
  int index_u32, count, first;
  int instances;
  int n_u;
  int u_slot[PION_GPU_MAX_BINDING_SLOT + 1];
  int64_t u_buf[PION_GPU_MAX_BINDING_SLOT + 1];
  int n_t;
  int t_slot[PION_GPU_MAX_TEXTURE_BINDINGS], s_slot[PION_GPU_MAX_TEXTURE_BINDINGS];
  int64_t t_tex[PION_GPU_MAX_TEXTURE_BINDINGS], t_samp[PION_GPU_MAX_TEXTURE_BINDINGS];
  int has_sc, sx, sy, sw, sh;
} raw_draw;

typedef struct pass_state {
  pgb_pass pass;
  int n;
  raw_draw *raw;
  pgb_draw *draws;
  uint32_t *pins;
  int64_t npins;
} pass_state;

static int parse_pass(const void *data, int64_t len, pass_state *ps, char **err) {
  rd r = {(const unsigned char *)data, len, 0, 0};
  pgb_pass *p = &ps->pass;
  p->has_clear_color = rd_i32(&r);
  for (int i = 0; i < 4; i++) {
    p->clear_color[i] = rd_f32(&r);
  }
  p->has_clear_depth = rd_i32(&r);
  p->clear_depth = rd_f32(&r);
  p->vx = rd_i32(&r);
  p->vy = rd_i32(&r);
  p->vw = rd_i32(&r);
  p->vh = rd_i32(&r);
  int n = rd_i32(&r);
  if (r.bad || !in_range(p->has_clear_color, 0, 1) || !in_range(p->has_clear_depth, 0, 1) ||
      !in_range(n, 0, PION_GPU_MAX_DRAWS)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed render pass descriptor");
  }
  for (int i = 0; i < 4; i++) {
    if (!isfinite(p->clear_color[i])) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "clear color must be finite");
    }
  }
  if (!isfinite(p->clear_depth) || p->clear_depth < 0.0f || p->clear_depth > 1.0f) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "clear depth must be in 0..1");
  }
  /* Every draw record is at least 52 bytes: refuse counts the input cannot hold before
   * allocating for them. */
  if ((int64_t)n * 52 > len - r.pos) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed render pass descriptor");
  }
  ps->n = n;
  if (n == 0) {
    return r.pos == r.len ? PION_GPU_OK
                          : fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed render pass descriptor");
  }
  ps->raw = (raw_draw *)calloc((size_t)n, sizeof *ps->raw);
  ps->draws = (pgb_draw *)calloc((size_t)n, sizeof *ps->draws);
  if (!ps->raw || !ps->draws) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  for (int i = 0; i < n; i++) {
    raw_draw *d = &ps->raw[i];
    d->pipe = rd_i64(&r);
    d->vb[0] = rd_i64(&r);
    d->n_vb = 1;
    d->instances = 1;
    d->ib = rd_i64(&r);
    d->index_u32 = rd_i32(&r);
    d->count = rd_i32(&r);
    d->first = rd_i32(&r);
    d->n_u = rd_i32(&r);
    if (r.bad || !in_range(d->n_u, 0, PION_GPU_MAX_BINDING_SLOT + 1)) {
      goto bad;
    }
    for (int k = 0; k < d->n_u; k++) {
      d->u_slot[k] = rd_i32(&r);
      d->u_buf[k] = rd_i64(&r);
    }
    d->n_t = rd_i32(&r);
    if (r.bad || !in_range(d->n_t, 0, PION_GPU_MAX_TEXTURE_BINDINGS)) {
      goto bad;
    }
    for (int k = 0; k < d->n_t; k++) {
      d->t_slot[k] = rd_i32(&r);
      d->s_slot[k] = rd_i32(&r);
      d->t_tex[k] = rd_i64(&r);
      d->t_samp[k] = rd_i64(&r);
    }
    d->has_sc = rd_i32(&r);
    d->sx = rd_i32(&r);
    d->sy = rd_i32(&r);
    d->sw = rd_i32(&r);
    d->sh = rd_i32(&r);
    if (r.bad || !in_range(d->index_u32, 0, 1) || !in_range(d->has_sc, 0, 1)) {
      goto bad;
    }
  }
  /* v0.2 extension (optional): per draw, the instance count and the vertex buffer streams (the
   * first one is the draw's `vertex_buffer`, then the others' handles). */
  if (r.pos < r.len) {
    for (int i = 0; i < n; i++) {
      raw_draw *d = &ps->raw[i];
      d->instances = rd_i32(&r);
      d->n_vb = rd_i32(&r);
      if (r.bad || !in_range(d->n_vb, 1, PION_GPU_MAX_VERTEX_BUFFERS)) {
        goto bad;
      }
      for (int k = 1; k < d->n_vb; k++) {
        d->vb[k] = rd_i64(&r);
      }
    }
  }
  if (r.bad || r.pos != r.len) {
    goto bad;
  }
  int64_t npins = 0;
  for (int i = 0; i < n; i++) {
    const raw_draw *d = &ps->raw[i];
    npins += 1 + d->n_vb + (d->ib != 0) + d->n_u + 2 * d->n_t;
  }
  /* + the device and the target */
  ps->pins = (uint32_t *)malloc((size_t)(npins + 2) * sizeof *ps->pins);
  if (!ps->pins) {
    return PION_GPU_E_OUT_OF_MEMORY;
  }
  return PION_GPU_OK;
bad:
  return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed render pass descriptor");
}

static void unpin_all_locked(pass_state *ps) {
  for (int64_t i = 0; i < ps->npins; i++) {
    unpin_locked(ps->pins[i]);
  }
  ps->npins = 0;
}

/* Pins one object for the pass; its object pointer, or NULL. */
static void *pin_obj_locked(pass_state *ps, int64_t h, int kind, int64_t di) {
  int64_t idx = lookup_locked(h, kind, di);
  if (idx < 0) {
    return NULL;
  }
  g_slots[idx].inflight += 1;
  ps->pins[ps->npins++] = (uint32_t)idx;
  return g_slots[idx].obj;
}

/* Checks one draw against the target and resolves it to backend objects (device lock held:
 * index buffer shadows are stable). */
typedef struct draw_objs {
  pg_pipeline *pipe;
  pg_buffer *vb[PION_GPU_MAX_VERTEX_BUFFERS], *ib;
  pg_buffer *ub[PION_GPU_MAX_BINDING_SLOT + 1];
  pg_texture *tex[PION_GPU_MAX_TEXTURE_BINDINGS];
  pg_sampler *samp[PION_GPU_MAX_TEXTURE_BINDINGS];
} draw_objs;

static int check_draw(const pg_rt *rt, const raw_draw *raw, const draw_objs *o, pgb_draw *out,
                      char **err) {
  pg_pipeline *pp = o->pipe;
  pg_buffer *ib = o->ib;
  pg_buffer *const *ubs = o->ub;
  pg_texture *const *texs = o->tex;
  pg_sampler *const *samps = o->samp;
  if (pp->color_format != rt->fmt || pp->has_depth != rt->has_depth ||
      pp->sample_count != rt->samples) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                "pipeline color format, depth or sample count does not match the target");
  }
  if (raw->n_vb != pp->n_streams) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                "the draw's vertex buffers do not match the pipeline's vertex streams");
  }
  for (int k = 0; k < raw->n_vb; k++) {
    if (o->vb[k]->usage != PION_GPU_BUF_VERTEX) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "vertex_buffer is not a Vertex buffer");
    }
  }
  if (raw->count < 0 || raw->first < 0) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "draw count and first must be >= 0");
  }
  if (raw->instances < 0 || raw->instances > PION_GPU_MAX_INSTANCES) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "instance_count must be in 0..16777216");
  }
  /* Vertices every per-vertex stream holds; every per-instance stream must hold all instances. */
  int64_t nverts = INT64_MAX;
  for (int k = 0; k < pp->n_streams; k++) {
    if (!pp->stream_used[k]) {
      continue;
    }
    int64_t held = o->vb[k]->size / pp->stream_stride[k];
    if (pp->stream_step[k] == PION_GPU_STEP_VERTEX) {
      nverts = held < nverts ? held : nverts;
    } else if ((int64_t)raw->instances > held) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "instance range is outside an instance buffer");
    }
  }
  if (ib) {
    int isz = index_size(ib->usage);
    if (isz == 0 || (isz == 4) != (raw->index_u32 != 0)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "index_buffer usage does not match index_is_u32");
    }
    int64_t nidx = ib->size / isz;
    if ((int64_t)raw->first + raw->count > nidx) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "index range is outside the index buffer");
    }
    if (raw->count > 0 && (int64_t)ib->max_index >= nverts &&
        (int64_t)max_index_of(ib->shadow, isz, raw->first, raw->count) >= nverts) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "an index points past the vertex buffer");
    }
  } else if ((int64_t)raw->first + raw->count > nverts) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "vertex range is outside the vertex buffer");
  }
  memset(out, 0, sizeof *out);
  out->pipeline = pp->bk;
  out->n_vertex_buffers = raw->n_vb;
  for (int k = 0; k < raw->n_vb; k++) {
    out->vertex_buffers[k] = o->vb[k]->bk;
  }
  out->instance_count = raw->instances;
  out->index_buffer = ib ? ib->bk : NULL;
  out->index_is_u32 = raw->index_u32;
  out->count = raw->count;
  out->first = raw->first;
  for (int k = 0; k < raw->n_u; k++) {
    if (!in_range(raw->u_slot[k], 0, PION_GPU_MAX_BINDING_SLOT)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "uniform slot out of range");
    }
    if (ubs[k]->usage != PION_GPU_BUF_UNIFORM) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "uniform binding is not a Uniform buffer");
    }
    for (int j = 0; j < k; j++) {
      if (raw->u_slot[j] == raw->u_slot[k]) {
        return fail(err, PION_GPU_E_INVALID_ARGUMENT, "duplicate uniform slot");
      }
    }
    out->uniform_slot[k] = raw->u_slot[k];
    out->uniform_buffer[k] = ubs[k]->bk;
  }
  out->n_uniforms = raw->n_u;
  for (int i = 0; i < pp->n_ub; i++) {
    int found = -1;
    for (int k = 0; k < raw->n_u; k++) {
      if (raw->u_slot[k] == pp->ub_slot[i]) {
        found = k;
      }
    }
    if (found < 0) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "a uniform slot of the pipeline is not bound");
    }
    if (ubs[found]->size < pp->ub_min[pp->ub_slot[i]]) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "uniform buffer is smaller than the shader's block");
    }
  }
  for (int k = 0; k < raw->n_t; k++) {
    if (!in_range(raw->t_slot[k], 0, PION_GPU_MAX_BINDING_SLOT) ||
        !in_range(raw->s_slot[k], 0, PION_GPU_MAX_BINDING_SLOT)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "texture or sampler slot out of range");
    }
    for (int j = 0; j < k; j++) {
      if (raw->t_slot[j] == raw->t_slot[k]) {
        return fail(err, PION_GPU_E_INVALID_ARGUMENT, "duplicate texture slot");
      }
      if (raw->s_slot[j] == raw->s_slot[k] && samps[j] != samps[k]) {
        return fail(err, PION_GPU_E_INVALID_ARGUMENT, "one sampler slot bound to two samplers");
      }
    }
    if (texs[k] == &rt->color || texs[k] == &rt->depth) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "the render target's own texture is bound");
    }
    if ((rt->color.bk && pgb_textures_alias(texs[k]->bk, rt->color.bk)) ||
        (rt->depth.bk && pgb_textures_alias(texs[k]->bk, rt->depth.bk))) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                  "sampled texture shares backing storage with the render target");
    }
    out->textures[k].tex_slot = raw->t_slot[k];
    out->textures[k].samp_slot = raw->s_slot[k];
    out->textures[k].texture = texs[k]->bk;
    out->textures[k].sampler = samps[k]->bk;
  }
  out->n_textures = raw->n_t;
  /* Backends pair textures and samplers the way the pipeline declares them (GLES3 binds unit i to
   * the pipeline's (tex_slot, samp_slot) pair i; Metal binds every slot and the shader pairs
   * them), not by draw row: format rules are checked on those pairs. */
  for (int i = 0; i < pp->n_tb; i++) {
    int ft = -1, fs = -1;
    for (int k = 0; k < raw->n_t; k++) {
      if (raw->t_slot[k] == pp->tb_tex[i]) {
        ft = k;
      }
      if (raw->s_slot[k] == pp->tb_samp[i]) {
        fs = k;
      }
    }
    if (ft < 0 || fs < 0) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "a texture binding of the pipeline is not bound");
    }
    const pg_texture *tx = texs[ft];
    const pg_sampler *sm = samps[fs];
    /* Single-level textures sample level 0 under NearestMipmapNearest, which stays unfiltered. */
    int nearest = sm->mag == PION_GPU_FILTER_NEAREST &&
                  (sm->min == PION_GPU_FILTER_NEAREST || sm->min == PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST);
    if (sm->compare != PION_GPU_CMP_NONE && !is_depth_fmt(tx->fmt)) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "a compare sampler can only sample a depth texture");
    }
    if (tx->fmt == PION_GPU_FMT_RGBA32_FLOAT && !nearest) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "an Rgba32Float texture needs Nearest filters");
    }
    if (sm->compare == PION_GPU_CMP_NONE && is_depth_fmt(tx->fmt) && !nearest) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                  "a depth texture sampled without compare needs Nearest filters");
    }
  }
  if (raw->has_sc) {
    if (raw->sw < 0 || raw->sh < 0) {
      return fail(err, PION_GPU_E_INVALID_ARGUMENT, "scissor width and height must be >= 0");
    }
    int64_t x0 = raw->sx < 0 ? 0 : raw->sx, y0 = raw->sy < 0 ? 0 : raw->sy;
    int64_t x1 = (int64_t)raw->sx + raw->sw, y1 = (int64_t)raw->sy + raw->sh;
    if (x1 > rt->w) {
      x1 = rt->w;
    }
    if (y1 > rt->h) {
      y1 = rt->h;
    }
    out->has_scissor = 1;
    out->sx = (int)x0;
    out->sy = (int)y0;
    out->sw = x1 > x0 ? (int)(x1 - x0) : 0;
    out->sh = y1 > y0 ? (int)(y1 - y0) : 0;
  }
  return PION_GPU_OK;
}

static int render_pass_common(int64_t dev, int64_t rt, const void *pass, int64_t len, int is_host,
                              void *host_cmd, char **err) {
  if (!pass || len <= 0 || len > PION_GPU_MAX_DESC_BYTES) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "malformed render pass descriptor");
  }
  pass_state ps;
  memset(&ps, 0, sizeof ps);
  draw_objs *objs = NULL;
  int rc = parse_pass(pass, len, &ps, err);
  if (rc != PION_GPU_OK) {
    goto done;
  }
  if (!ps.pins) {
    ps.pins = (uint32_t *)malloc(2 * sizeof *ps.pins);
    if (!ps.pins) {
      rc = PION_GPU_E_OUT_OF_MEMORY;
      goto done;
    }
  }
  /* Object pointers per draw, filled under the table lock. */
  if (ps.n) {
    objs = (draw_objs *)calloc((size_t)ps.n, sizeof *objs);
    if (!objs) {
      rc = PION_GPU_E_OUT_OF_MEMORY;
      goto done;
    }
  }
  uint32_t di = 0;
  pg_rt *target = NULL;
  pg_lock(&g_table_lock);
  int64_t d = lookup_locked(dev, K_DEVICE, -1);
  if (d < 0) {
    pg_unlock(&g_table_lock);
    rc = PION_GPU_E_INVALID_HANDLE;
    goto done;
  }
  di = (uint32_t)d;
  g_slots[di].inflight += 1;
  ps.pins[ps.npins++] = di;
  target = (pg_rt *)pin_obj_locked(&ps, rt, K_RT, d);
  int ok = target != NULL;
  for (int i = 0; ok && i < ps.n; i++) {
    raw_draw *r = &ps.raw[i];
    draw_objs *o = &objs[i];
    o->pipe = (pg_pipeline *)pin_obj_locked(&ps, r->pipe, K_PIPELINE, d);
    ok = o->pipe != NULL;
    for (int k = 0; ok && k < r->n_vb; k++) {
      o->vb[k] = (pg_buffer *)pin_obj_locked(&ps, r->vb[k], K_BUFFER, d);
      ok = o->vb[k] != NULL;
    }
    o->ib = ok && r->ib ? (pg_buffer *)pin_obj_locked(&ps, r->ib, K_BUFFER, d) : NULL;
    ok = ok && (o->ib || !r->ib);
    for (int k = 0; ok && k < r->n_u; k++) {
      o->ub[k] = (pg_buffer *)pin_obj_locked(&ps, r->u_buf[k], K_BUFFER, d);
      ok = o->ub[k] != NULL;
    }
    for (int k = 0; ok && k < r->n_t; k++) {
      o->tex[k] = (pg_texture *)pin_obj_locked(&ps, r->t_tex[k], K_TEXTURE, d);
      o->samp[k] = (pg_sampler *)pin_obj_locked(&ps, r->t_samp[k], K_SAMPLER, d);
      ok = o->tex[k] && o->samp[k];
    }
  }
  if (!ok) {
    unpin_all_locked(&ps);
    pg_unlock(&g_table_lock);
    rc = PION_GPU_E_INVALID_HANDLE;
    goto done;
  }
  pg_device *dv = device_obj(di);
  int dropped = dv->dropped_jobs > 0;
  pg_unlock(&g_table_lock);
  if (dropped && check_enter(dv) == PION_GPU_OK) {
    reap_dropped(di);
  }

  pgb_pass *p = &ps.pass;
  if (!is_host && dv->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "adopted devices must use pion_gpu_render_pass_host");
  } else if (is_host && !dv->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "pion_gpu_render_pass_host requires an adopted device");
  } else if (target->wrapped && target->samples > 1 && !p->has_clear_color) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT,
              "a multisampled wrapped render target requires clear_color on every pass");
  } else if (target->wrapped && target->has_depth && !p->has_clear_depth) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT,
              "a wrapped render target with depth requires clear_depth on every pass");
  } else if (p->vw <= 0 || p->vh <= 0 || p->vx < 0 || p->vy < 0 || p->vw > target->w - p->vx ||
             p->vh > target->h - p->vy) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "viewport must be non-empty and inside the target");
  } else {
    rc = dev_enter_submit(dv);
    if (rc == PION_GPU_OK) {
      for (int i = 0; rc == PION_GPU_OK && i < ps.n; i++) {
        rc = check_draw(target, &ps.raw[i], &objs[i], &ps.draws[i], err);
      }
      if (rc == PION_GPU_OK) {
        rc = is_host ? pgb_render_pass_host(dv->bk, target->bk, p, ps.draws, ps.n, host_cmd, err)
                     : pgb_render_pass(dv->bk, target->bk, p, ps.draws, ps.n, err);
      }
      rc = leave_with(dv, rc);
    }
  }
  pg_lock(&g_table_lock);
  unpin_all_locked(&ps);
  pg_unlock(&g_table_lock);
done:
  free(objs);
  free(ps.raw);
  free(ps.draws);
  free(ps.pins);
  return rc;
}

int pion_gpu_render_pass(int64_t dev, int64_t rt, const void *pass, int64_t len, char **err) {
  return render_pass_common(dev, rt, pass, len, 0, NULL, err);
}

/* Reads a render target's color into `out` (`bpp` bytes per pixel) (`pgb_read_rgba8` / `pgb_read_rgba16f`). */
static int read_color(int64_t dev, int64_t rt, void *out, int64_t cap, int bpp, char **err) {
  uint32_t di, ri;
  if (pin_pair(dev, rt, K_RT, &di, &ri) != PION_GPU_OK) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj(di);
  pg_rt *r = (pg_rt *)g_slots[ri].obj;
  int rc;
  if (d->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "readback is not supported on adopted devices");
  } else if (bpp == 4 && r->color_fmt != PION_GPU_FMT_RGBA8_UNORM &&
             r->color_fmt != PION_GPU_FMT_RGBA8_UNORM_SRGB) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "read_rgba8 needs an Rgba8Unorm or Rgba8UnormSrgb target");
  } else if (bpp == 8 && r->color_fmt != PION_GPU_FMT_RGBA16_FLOAT) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "read_rgba16f needs an Rgba16Float target");
  } else if (!out || cap < (int64_t)r->w * r->h * bpp) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT,
              bpp == 4 ? "output buffer is smaller than w * h * 4" : "output buffer is smaller than w * h * 8");
  } else {
    rc = dev_enter(d);
    if (rc == PION_GPU_OK) {
      rc = bpp == 4 ? pgb_read_rgba8(d->bk, r->bk, r->w, r->h, (unsigned char *)out, err)
                    : pgb_read_rgba16f(d->bk, r->bk, r->w, r->h, (unsigned char *)out, err);
      rc = leave_with(d, rc);
    }
  }
  unpin_pair(di, ri);
  return rc;
}

int pion_gpu_read_rgba8(int64_t dev, int64_t rt, void *out, int64_t cap, char **err) {
  return read_color(dev, rt, out, cap, 4, err);
}

int pion_gpu_read_rgba16f(int64_t dev, int64_t rt, void *out, int64_t cap, char **err) {
  return read_color(dev, rt, out, cap, 8, err);
}

/* ------------------------------------------------------------------------------------------ */
/* Host device adoption (`pion_gpu_host.h`)                                                    */
/* ------------------------------------------------------------------------------------------ */

static int check_struct_in(const void *p, uint32_t size, uint32_t v1_size, uint32_t known_size,
                           const char *what, char **err) {
  if (!p || size < v1_size || size > PION_GPU_HOST_MAX_STRUCT_SIZE) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, what);
  }
  if (size > known_size) {
    const unsigned char *tail = (const unsigned char *)p + known_size;
    for (uint32_t i = 0; i < size - known_size; i++) {
      if (tail[i] != 0) {
        return fail(err, PION_GPU_E_UNSUPPORTED,
                    "descriptor contains non-zero trailing fields unknown to this version");
      }
    }
  }
  return PION_GPU_OK;
}

int64_t pion_gpu_device_adopt(const pion_gpu_host_device *host, char **err) {
  int src = check_struct_in(host, host ? host->struct_size : 0, PION_GPU_HOST_DEVICE_V1_SIZE,
                            (uint32_t)sizeof *host, "invalid pion_gpu_host_device descriptor", err);
  if (src != PION_GPU_OK) {
    return src;
  }
  if (host->backend != PION_GPU_HOST_METAL && host->backend != PION_GPU_HOST_D3D11 &&
      host->backend != PION_GPU_HOST_GLES3) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "unknown host backend");
  }
  if (host->backend != PION_GPU_HOST_GLES3 && !host->device) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "host device pointer is NULL");
  }
  if (host->backend == PION_GPU_HOST_METAL && host->context != NULL) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "Metal host device context must be NULL");
  }
  if (host->backend == PION_GPU_HOST_D3D11 && host->context == NULL) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "D3D11 host device context must be non-NULL");
  }
  if (host->backend == PION_GPU_HOST_GLES3 && host->context == NULL) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "GLES3 host device context must be non-NULL");
  }
  pg_device *d = (pg_device *)calloc(1, sizeof *d);
  if (!d) {
    return fail(err, PION_GPU_E_OUT_OF_MEMORY, "out of memory");
  }
  int rc = pgb_device_adopt((int)host->backend, host->device, host->context, &d->bk, &d->caps, err);
  if (rc != PION_GPU_OK) {
    if (rc == PION_GPU_E_OUT_OF_MEMORY) {
      pgb_set_err(err, "out of memory");
    }
    free(d);
    return rc;
  }
  if (d->caps.max_texture_dim <= 0 || d->caps.max_texture_dim > PION_GPU_MAX_TEXTURE_DIM) {
    d->caps.max_texture_dim = PION_GPU_MAX_TEXTURE_DIM;
  }
  d->adopted = 1;
  pg_mutex_init(&d->lock);
  pg_lock(&g_table_lock);
  int64_t h = alloc_slot_locked(K_DEVICE, d, 0);
  pg_unlock(&g_table_lock);
  if (h < 0) {
    pgb_device_free(d->bk);
    pg_mutex_destroy(&d->lock);
    free(d);
    return fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
  return h;
}

int pion_gpu_device_caps(int64_t dev, pion_gpu_host_caps *out, char **err) {
  if (!out || out->struct_size < PION_GPU_HOST_CAPS_V1_SIZE ||
      out->struct_size > PION_GPU_HOST_MAX_STRUCT_SIZE) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "invalid pion_gpu_host_caps descriptor");
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  out->max_texture_dim = d->caps.max_texture_dim;
  out->msaa_4x = d->caps.msaa_4x;
  out->float_targets = d->caps.float_targets;
  out->float_msaa = d->caps.float_msaa;
  out->depth_resolve_4x = d->caps.depth_resolve_4x;
  out->bgra8_targets = d->caps.bgra8_targets;
  if (out->struct_size > (uint32_t)sizeof *out) {
    memset((unsigned char *)out + sizeof *out, 0, out->struct_size - (uint32_t)sizeof *out);
  }
  unpin((uint32_t)di);
  return PION_GPU_OK;
}

static int check_host_tex(const pion_gpu_host_texture *tex, int for_rt, char **err) {
  int src = check_struct_in(tex, tex ? tex->struct_size : 0, PION_GPU_HOST_TEXTURE_V1_SIZE,
                            (uint32_t)sizeof *tex, "invalid pion_gpu_host_texture descriptor", err);
  if (src != PION_GPU_OK) {
    return src;
  }
  if (!tex->texture) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "invalid pion_gpu_host_texture descriptor");
  }
  if (for_rt ? !is_host_target_fmt(tex->fmt) : !is_host_tex_fmt(tex->fmt)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT,
                for_rt ? "host render target format must be a renderable color format"
                       : "host texture format must be a color format");
  }
  if (tex->w <= 0 || tex->h <= 0 || tex->w > PION_GPU_MAX_TEXTURE_DIM ||
      tex->h > PION_GPU_MAX_TEXTURE_DIM) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "host texture size must be 1..16384");
  }
  int max_lv = mip_levels(tex->w, tex->h);
  if (tex->levels < 1 || tex->levels > max_lv) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "host texture mip level count out of range");
  }
  if (tex->fmt == PION_GPU_FMT_RGBA32_FLOAT && tex->levels != 1) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "Rgba32Float textures cannot be mipmapped");
  }
  return PION_GPU_OK;
}

int64_t pion_gpu_texture_wrap(int64_t dev, const pion_gpu_host_texture *tex, char **err) {
  int vrc = check_host_tex(tex, 0, err);
  if (vrc != PION_GPU_OK) {
    return vrc;
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int64_t rc;
  if (!d->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "pion_gpu_texture_wrap requires an adopted device");
    goto out;
  }
  if (tex->w > d->caps.max_texture_dim || tex->h > d->caps.max_texture_dim) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "host texture size exceeds the device limit");
    goto out;
  }
  pg_texture *t = (pg_texture *)calloc(1, sizeof *t);
  if (!t) {
    rc = PION_GPU_E_OUT_OF_MEMORY;
    goto out;
  }
  t->w = tex->w;
  t->h = tex->h;
  t->fmt = tex->fmt;
  t->levels = tex->levels;
  rc = dev_enter_submit(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_texture_wrap(d->bk, tex->texture, tex->w, tex->h, tex->fmt, tex->levels, &t->bk, err);
    rc = leave_with(d, (int)rc);
  }
  if (rc != PION_GPU_OK) {
    if (t->bk) {
      discard_obj(d, K_TEXTURE, t);
    } else {
      free(t);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_TEXTURE, t);
  if (rc < 0) {
    discard_obj(d, K_TEXTURE, t);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  unpin((uint32_t)di);
  return rc;
}

int64_t pion_gpu_rt_wrap(int64_t dev, const pion_gpu_host_texture *color, int depth_fmt, int samples,
                         char **err) {
  int vrc = check_host_tex(color, 1, err);
  if (vrc != PION_GPU_OK) {
    return vrc;
  }
  if (depth_fmt != PION_GPU_FMT_NONE && !is_depth_fmt(depth_fmt)) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "render target depth format must be a depth format");
  }
  if (samples != 1 && samples != 4) {
    return fail(err, PION_GPU_E_INVALID_ARGUMENT, "sample_count must be 1 or 4");
  }
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int64_t rc;
  if (!d->adopted) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "pion_gpu_rt_wrap requires an adopted device");
    goto out;
  }
  if (color->w > d->caps.max_texture_dim || color->h > d->caps.max_texture_dim) {
    rc = fail(err, PION_GPU_E_INVALID_ARGUMENT, "host render target size exceeds the device limit");
    goto out;
  }
  if (is_float_fmt(color->fmt) && (!d->caps.float_targets || (samples > 1 && !d->caps.float_msaa))) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "float render targets are not supported by this device");
    goto out;
  }
  if (color->fmt == PION_GPU_FMT_BGRA8_UNORM && !d->caps.bgra8_targets) {
    rc = fail(err, PION_GPU_E_UNSUPPORTED, "Bgra8Unorm targets are not supported by this device");
    goto out;
  }
  pg_rt *r = (pg_rt *)calloc(1, sizeof *r);
  if (!r) {
    rc = PION_GPU_E_OUT_OF_MEMORY;
    goto out;
  }
  r->w = color->w;
  r->h = color->h;
  r->color_fmt = color->fmt;
  r->depth_fmt = depth_fmt;
  r->fmt = color->fmt;
  r->has_depth = depth_fmt != PION_GPU_FMT_NONE;
  r->samples = samples;
  r->color.w = r->depth.w = color->w;
  r->color.h = r->depth.h = color->h;
  r->color.fmt = color->fmt;
  r->color.levels = color->levels;
  r->depth.fmt = depth_fmt;
  r->depth.levels = 1;
  r->color.rt = r->depth.rt = r;
  r->wrapped = 1;
  rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_rt_wrap(d->bk, color->texture, color->w, color->h, color->fmt, color->levels, depth_fmt,
                     samples, &r->bk, &r->color.bk, &r->depth.bk, &r->color_sampleable, err);
    rc = leave_with(d, (int)rc);
  }
  if (rc != PION_GPU_OK) {
    if (r->bk) {
      discard_obj(d, K_RT, r);
    } else {
      free(r);
    }
    goto out;
  }
  rc = register_obj((uint32_t)di, K_RT, r);
  if (rc < 0) {
    discard_obj(d, K_RT, r);
    rc = fail(err, PION_GPU_E_OUT_OF_MEMORY, "too many live GPU objects");
  }
out:
  unpin((uint32_t)di);
  return rc;
}

int pion_gpu_render_pass_host(int64_t dev, int64_t rt, const void *pass, int64_t len, void *host_cmd,
                              char **err) {
  return render_pass_common(dev, rt, pass, len, 1, host_cmd, err);
}

static int gles3_batch(int64_t dev, int begin, char **err) {
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int rc = d->adopted ? dev_enter_submit(d) : PION_GPU_E_UNSUPPORTED;
  if (rc == PION_GPU_OK) {
    rc = leave_with(d, pgb_gles3_batch(d->bk, begin, err));
    if (rc == PION_GPU_OK && !begin) {
      /* Checking ownership of dropped programs needs GL queries. check_enter
       * defers that work during the batch, so collect one bounded group here. */
      reap_dropped((uint32_t)di);
    }
  }
  unpin((uint32_t)di);
  return rc;
}

int pion_gpu_gles3_batch_begin(int64_t dev, char **err) { return gles3_batch(dev, 1, err); }
int pion_gpu_gles3_batch_end(int64_t dev, char **err) { return gles3_batch(dev, 0, err); }

static const pion_gpu_host_api g_host_api_v1 = {
    (uint32_t)sizeof(pion_gpu_host_api),
    PION_GPU_HOST_API_VERSION,
    pion_gpu_backend_name,
    pion_gpu_free,
    pion_gpu_device_adopt,
    pion_gpu_device_caps,
    pion_gpu_device_close,
    pion_gpu_buffer_new,
    pion_gpu_buffer_update,
    pion_gpu_buffer_destroy,
    pion_gpu_texture_new,
    pion_gpu_texture_wrap,
    pion_gpu_texture_destroy,
    pion_gpu_sampler_new,
    pion_gpu_sampler_destroy,
    pion_gpu_rt_new_ex,
    pion_gpu_rt_wrap,
    pion_gpu_rt_texture,
    pion_gpu_rt_depth_texture,
    pion_gpu_rt_size,
    pion_gpu_rt_destroy,
    pion_gpu_pipeline_new,
    pion_gpu_pipelines_new,
    pion_gpu_pipeline_destroy,
    pion_gpu_render_pass_host,
    pion_gpu_pipeline_job_new,
    pion_gpu_pipeline_job_run,
    pion_gpu_pipeline_job_finish,
    pion_gpu_pipeline_job_drop,
    pion_gpu_gles3_batch_begin,
    pion_gpu_gles3_batch_end,
};

const pion_gpu_host_api *pion_gpu_host_api_v1(void) { return &g_host_api_v1; }

#if defined(PION_GPU_TESTING) && defined(_WIN32)
int pgb_test_d3d11_bound_objects(void *dev);
int pgb_test_d3d11_bind_stale(void *dev, void *buf);
int pgb_test_d3d11_adapter_info(void *dev, char *buf, size_t cap);
int pgb_test_d3d11_last_init_clear(void *dev);

int pion_gpu_test_d3d11_bound_objects(int64_t dev) {
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_test_d3d11_bound_objects(d->bk);
    int lrc = pgb_leave(d->bk);
    pg_unlock(&d->lock);
    if (lrc != PION_GPU_OK) {
      rc = lrc;
    }
  }
  unpin((uint32_t)di);
  return rc;
}

int pion_gpu_test_d3d11_bind_stale(int64_t dev, int64_t buf) {
  uint32_t di, bi;
  if (pin_pair(dev, buf, K_BUFFER, &di, &bi) != PION_GPU_OK) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj(di);
  pg_buffer *b = (pg_buffer *)g_slots[bi].obj;
  int rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_test_d3d11_bind_stale(d->bk, b->bk);
    rc = leave_with(d, rc);
  }
  unpin_pair(di, bi);
  return rc;
}

int pion_gpu_test_d3d11_adapter_info(int64_t dev, char *buf, size_t cap) {
  int64_t di = pin_device(dev);
  if (di < 0) {
    return PION_GPU_E_INVALID_HANDLE;
  }
  pg_device *d = device_obj((uint32_t)di);
  int rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_test_d3d11_adapter_info(d->bk, buf, cap);
    rc = leave_with(d, rc);
  }
  unpin((uint32_t)di);
  return rc;
}

int pion_gpu_test_d3d11_last_init_clear(int64_t dev) {
  int64_t di = pin_device(dev);
  if (di < 0) {
    return -1;
  }
  pg_device *d = device_obj((uint32_t)di);
  int rc = dev_enter(d);
  if (rc == PION_GPU_OK) {
    rc = pgb_test_d3d11_last_init_clear(d->bk);
    rc = leave_with(d, rc);
  }
  unpin((uint32_t)di);
  return rc;
}
#endif
