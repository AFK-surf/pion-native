#ifndef PION_RT_H
#define PION_RT_H

#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
#include <atomic>
typedef std::atomic<uint32_t> pion_atomic_u32;
#else
#include <stdatomic.h>
typedef _Atomic uint32_t pion_atomic_u32;
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*PionDropFn)(void *payload);

typedef struct PionTypeOps {
    PionDropFn drop;
    PionDropFn freeze;
} PionTypeOps;

typedef enum PionTag {
    PION_TAG_STRING  = 1,
    PION_TAG_BYTES   = 2,
    PION_TAG_ARRAY   = 3,
    PION_TAG_STRUCT  = 4,
    PION_TAG_ENUM    = 5,
    PION_TAG_CLOSURE = 6,
    PION_TAG_MAP     = 7,
    PION_TAG_CHANNEL = 8,
    PION_TAG_MUTEX   = 9,
    PION_TAG_ATOMIC  = 10,
    PION_TAG_STRBUF  = 11,
    PION_TAG_SCOPE   = 12,
    PION_TAG_WORLD   = 13
} PionTag;

#define PION_FLAG_FROZEN      ((uint16_t)1u)
#define PION_FLAG_IMMORTAL    ((uint16_t)2u)
#define PION_FLAG_SLAB        ((uint16_t)4u)
#define PION_FLAG_DEEP_FROZEN ((uint16_t)8u)
#define PION_FLAG_DEFERRED_IMM ((uint16_t)8u) /* while owner_tid != 0: ST immortal root deferred until pion_enter_mt() */
#define PION_FLAG_SLAB_CLS_SHIFT 4u
#define PION_FLAG_SLAB_CLS_MASK  ((uint16_t)0x1Fu)
#define PION_FLAG_DROP_MASK   ((uint16_t)0x1000u) /* hdr->drop_fn is a 64-bit RC slot bitmask */
#define PION_FLAG_DROP_OPS    ((uint16_t)0x2000u) /* hdr->drop_fn is const PionTypeOps * */
#define PION_FLAG_CLO_FREEZE  ((uint16_t)0x4000u) /* legacy compat: slot 1 holds freeze fn */
#define PION_FLAG_NAMED_FN    ((uint16_t)0x8000u)

typedef struct PionHeader {
    uint32_t owner_tid;         /* Thread ID of creator; 0 = FROZEN/SHARED (atomic mode) */
    uint32_t local_rc;          /* Non-atomic RC used while owner_tid == current_tid */
    pion_atomic_u32 shared_rc;  /* Atomic RC used once owner_tid == 0 (frozen) */
    uint16_t type_tag;          /* PionTag */
    uint16_t flags;             /* bit 0: FROZEN, bit 1: IMMORTAL, bit 2: SLAB, bit 3: DEEP_FROZEN (owner_tid==0) / DEFERRED_IMM (owner_tid!=0), bits 4..8: slab cls or bits 4..6: medium cls, bit 9: MED_CACHE, bit 12: DROP_MASK, bit 13: DROP_OPS, bit 14: CLO_FREEZE, bit 15: NAMED_FN */
    PionDropFn drop_fn;         /* Nullable destructor for releasing child pointers */
} PionHeader;                   /* Total: 24 bytes (clean 8-byte alignment on arm64/x64) */

#ifdef __cplusplus
static_assert(sizeof(PionHeader) == 24, "PionHeader must be exactly 24 bytes");
#else
_Static_assert(sizeof(PionHeader) == 24, "PionHeader must be exactly 24 bytes");
#endif

typedef struct PionString {
    int64_t len;
    char data[];
} PionString;

typedef struct PionBytes {
    int64_t len;
    int64_t cap;
    uint8_t *data;
} PionBytes;

typedef struct PionStrBuf {
    int64_t len;
    int64_t cap;
    char *data;
} PionStrBuf;

#ifdef __cplusplus
static_assert(sizeof(PionStrBuf) == sizeof(PionBytes) &&
              offsetof(PionStrBuf, len) == offsetof(PionBytes, len) &&
              offsetof(PionStrBuf, data) == offsetof(PionBytes, data),
              "PionStrBuf and PionBytes layouts must match");
#else
_Static_assert(sizeof(PionStrBuf) == sizeof(PionBytes) &&
               offsetof(PionStrBuf, len) == offsetof(PionBytes, len) &&
               offsetof(PionStrBuf, data) == offsetof(PionBytes, data),
               "PionStrBuf and PionBytes layouts must match");
#endif

typedef struct PionArray {
    int64_t len;
    int64_t cap;
    int32_t elem_is_obj;
    int32_t elem_stride; /* 0/8 = 8B slots; 1 = 1B Bool/Byte/Int8; 4 = 4B Int/UInt/Char/Float; 16/24/32+ = flat POD struct */
    int64_t *data;
} PionArray;

typedef struct PionMapEntry {
    PionString *key;
    uint64_t hash;
    int64_t val;
    uint8_t state; /* 0 = empty, 1 = occupied */
} PionMapEntry;

typedef struct PionMap {
    int64_t len;
    int64_t cap;
    int32_t val_is_obj;
    int32_t key_is_int;
    PionMapEntry *entries;
} PionMap;

/* Helper macro for defining static immortal string literals in C tests */
#define PION_STATIC_STRING_DEF(sym, str_lit)                                     \
    static const struct {                                                      \
        PionHeader hdr;                                                          \
        int64_t len;                                                           \
        char data[sizeof(str_lit)];                                            \
    } sym##_storage = {                                                        \
        { 0, 0, 1, PION_TAG_STRING, (PION_FLAG_FROZEN | PION_FLAG_IMMORTAL),   \
          NULL },                                                              \
        (int64_t)(sizeof(str_lit) - 1),                                        \
        str_lit                                                                \
    };                                                                         \
    static void *const sym = (void *)&sym##_storage.len

/* Memory & Biased RC */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#define PION_HIDDEN __attribute__((visibility("hidden")))
#else
#define PION_HIDDEN
#endif
extern PION_HIDDEN pion_atomic_u32 pion_mt_flag;
extern PION_HIDDEN pion_atomic_u32 pion_rc_key;
void     pion_enter_mt(void);
void     pion_once_call(uint32_t *guard, void (*init_fn)(void));
uint64_t pion_tl_get(uint32_t *id_cell, uint64_t (*init_fn)(void), int32_t is_obj);
uint64_t pion_cur_tid(void);
uint64_t pion_rc_new_tid(void);
void     pion_rc_set_tid(uint64_t tid);
void*    pion_alloc(uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn);
/* Release fully free native slab pages visible to this thread and trim its
 * medium-block cache, advancing the cross-thread trim epoch so other live
 * threads lazily flush their TLS caches on slow paths or pion_rt_trim_thread().
 * Call at a quiescent point outside drop callbacks. */
void     pion_rt_trim(void);
/* Flush the calling thread: its free slab slots go back on their
 * (thread-owned) pages so the next trim can unmap pages it emptied, and its
 * medium cache is emptied. Call where a thread goes idle after a burst of
 * allocation. */
void     pion_rt_trim_thread(void);
#ifdef __linux__
/* Opt this process into transparent huge pages for slab pages (SPEC.md §4).
 * Call before the first slab allocation; only `pionc` calls it. */
void     pion_rt_enable_thp(void);
#endif
/* Snapshot allocator diagnostics into out[0..count-1] (zero-initialized;
 * slots 7..9: slab advised bytes, live bytes, live objects; 13: threads with
 * a trim flush pending; SPEC.md §4). */
void     pion_rt_allocator_stats(int64_t *out, int32_t count);
/* Per slab size class, ascending, 5 slots each: class bytes, mapped pages,
 * advised bytes, live objects, live bytes. Writes at most max_classes classes
 * and returns how many; max_classes == 0 returns the class count (16) and
 * writes nothing. 0 on Wasm32 and runtimes without the slab allocator. */
int32_t  pion_rt_allocator_slab_classes(int64_t *out, int32_t max_classes);
/* Sample up to max_slots raw 32-byte slot prefixes (24 B PionHeader + first
 * 8 B payload word) from slab size class cls_idx, carrying step stride (>= 1)
 * across the head-inserted page list and skipping individual slots that touch
 * advised granules (without faulting them back in). Reads are diagnostic
 * non-atomic memcpy copies. On native runtimes, always writes out[0] = anchor
 * address (&pion_rt_allocator_slab_sample) and out[1] = g_next_tid (loaded
 * after unlocking) when out != NULL, then 4 int64_t per sampled slot starting
 * at out[2], returning the number of slots written (0 on invalid arguments,
 * Wasm32, or non-slab runtimes; Wasm32 JS stubs simply return 0). */
int32_t  pion_rt_allocator_slab_sample(int32_t cls_idx, int32_t stride, int32_t max_slots, int64_t *out);
void*    pion_alloc_uninit(uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn);
void     pion_rc_inc(void *obj);
void     pion_rc_dec(void *obj);
void     pion_rc_inc_mask(void *base, uint64_t mask);
void     pion_rc_dec_mask(void *base, uint64_t mask);
/* Compact native constructors (SPEC.md §4.2): allocate a 1..5-slot object,
 * store v0.. into its 8-byte slots and retain the slots the caller borrowed.
 * meta = tag (bits 0..3) | drop slot mask << 4 (5 bits) | RC-inc slot mask << 9 (5 bits);
 * pion_box<n> reads only the mask bits of its slots 0..n-1. */
void*    pion_box1(uint32_t meta, uint64_t v0);
void*    pion_box2(uint32_t meta, uint64_t v0, uint64_t v1);
void*    pion_box3(uint32_t meta, uint64_t v0, uint64_t v1, uint64_t v2);
void*    pion_box4(uint32_t meta, uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3);
void*    pion_box5(uint32_t meta, uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4);
/* The same with meta last (runtime-internal, what the compiler calls for
 * n = 2..5 slots without a constant-meta entry; pion_box<n> forwards here). */
PION_HIDDEN void* pion_box2_r(uint64_t v0, uint64_t v1, uint32_t meta);
PION_HIDDEN void* pion_box3_r(uint64_t v0, uint64_t v1, uint64_t v2, uint32_t meta);
PION_HIDDEN void* pion_box4_r(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint32_t meta);
PION_HIDDEN void* pion_box5_r(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4, uint32_t meta);
/* Constant-meta entries (SPEC.md §4.2): pion_box<n>_m<hex>(v0, ...) is
 * pion_box<n>(0x<hex>, v0, ...) for the 16 (n, meta) pairs the compiler
 * calls them for (qbe_box_spec_sym in compiler/src/core/qbe_p2.pion). */
PION_HIDDEN void* pion_box2_m0004(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box2_m0005(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box2_m0006(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box2_m0014(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box2_m0025(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box2_m0034(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box2_m0426(uint64_t v0, uint64_t v1);
PION_HIDDEN void* pion_box3_m0045(uint64_t v0, uint64_t v1, uint64_t v2);
PION_HIDDEN void* pion_box3_m0065(uint64_t v0, uint64_t v1, uint64_t v2);
PION_HIDDEN void* pion_box3_m0074(uint64_t v0, uint64_t v1, uint64_t v2);
PION_HIDDEN void* pion_box3_m0c66(uint64_t v0, uint64_t v1, uint64_t v2);
PION_HIDDEN void* pion_box4_m0004(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3);
PION_HIDDEN void* pion_box4_m00e5(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3);
PION_HIDDEN void* pion_box4_m1ce6(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3);
PION_HIDDEN void* pion_box5_m01e5(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4);
PION_HIDDEN void* pion_box5_m3de6(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4);
void     pion_destroy_obj(void *obj);
void     pion_rc_freeze(void *obj);
void     pion_rc_immortalize(void *obj);
uint64_t pion_rc_mg_load(const uint64_t *slot);
void     pion_rc_param_owner(void *obj);
void     pion_rc_slot_set(void *container, int64_t off, uint64_t val);
void     pion_panic(const char *msg, const char *file, int32_t line) __attribute__((noreturn));
void     pion_panic_oob(int64_t idx, int64_t len) __attribute__((noreturn));
/* Called once on the first panic, after the stderr line and before abort();
 * NULL clears. The first panic takes it: later panics, nested ones included, skip it. */
typedef void (*PionPanicHook)(const char *msg, const char *file, int32_t line);
void     pion_set_panic_hook(PionPanicHook hook);
void     pion_debug_assert(int32_t cond, void *msg_str, const char *file, int32_t line);

/* Math */
double   pion_math_sqrt(double x);
double   pion_math_abs(double x);
double   pion_math_floor(double x);
double   pion_math_ceil(double x);
double   pion_math_sin(double x);
double   pion_math_cos(double x);
double   pion_math_pow(double x, double y);

/* String */
void*    pion_str_from_cstr(const char *s, int64_t len);
int64_t  pion_str_len(void *s);
int32_t  pion_str_byte_at(void *s, int64_t idx);
void*    pion_str_concat(void *a, void *b);
void*    pion_str_concat_n(int64_t n, void **parts);
int32_t  pion_str_eq(void *a, void *b);
int32_t  pion_str_cmp(void *a, void *b);
void*    pion_str_slice(void *s, int64_t start, int64_t end);
void*    pion_int_to_str(int64_t v);
void*    pion_double_to_str(double v);
int64_t  pion_str_to_int(void *s, int32_t *ok_out);
double   pion_str_to_double(void *s, int32_t *ok_out);
double   pion_str_slice_to_double(void *s, int64_t start, int64_t end, int32_t *ok_out);
int32_t  pion_str_starts_with(void *s, void *prefix);
int32_t  pion_str_ends_with(void *s, void *suffix);
int32_t  pion_str_contains(void *s, void *needle);
int64_t  pion_str_index_of(void *s, void *needle);
void*    pion_str_trim(void *s);
void*    pion_str_split(void *s, void *sep);
void*    pion_str_replace(void *s, void *from, void *to);
void*    pion_str_to_bytes(void *s);
void*    pion_bytes_to_str(void *b);

/* Bytes */
void*    pion_bytes_new(int64_t len);
int64_t  pion_bytes_len(void *b);
int32_t  pion_bytes_get(void *b, int64_t idx);
void     pion_bytes_set(void *b, int64_t idx, int32_t val);
void*    pion_bytes_slice(void *b, int64_t start, int64_t end);
void*    pion_bytes_concat(void *a, void *b);
void*    pion_bytes_from_ptr(void *p, int64_t len);
void*    pion_bytes_to_imm(void *b);
void*    pion_bytes_take_imm(void *b);
void     pion_bytes_copy_to_ptr(void *b_ptr, int64_t src_off, void *dst, int64_t len);
void     pion_bytes_blit(const uint8_t *src_data, int64_t src_len, int64_t src_off, void *dst_ptr, int64_t dst_off, int64_t len);

/* StringBuilder */
void*    pion_strbuf_new(int64_t cap);
void     pion_strbuf_push_str(void *sb, void *s);
void     pion_strbuf_push_slice(void *sb, void *s, int64_t start, int64_t end);
void     pion_strbuf_push_byte(void *sb, int32_t b);
void     pion_strbuf_push_char(void *sb, int32_t cp);
void     pion_strbuf_push_int(void *sb, int64_t v);
void     pion_strbuf_push_double(void *sb, double v);
void     pion_strbuf_reset(void *sb);
void*    pion_strbuf_to_str(void *sb);
void*    pion_strbuf_to_bytes(void *sb);
void*    pion_strbuf_take_bytes(void *sb);
void     pion_strbuf_push_buf(void *sb, void *other);

/* Array (flags: 0 = 8B scalar, 1 = 8B RC obj, 2 = 1B compact Bool/Byte, >2 = flat stride) */
void*    pion_arr_new(int64_t cap, int32_t elem_flags);
int64_t  pion_arr_len(void *a);
void     pion_arr_push(void *a, int64_t val);
void     pion_arr_push_owned(void *a, int64_t val);
void*    pion_arr_push_flat_grow(void *a);
int64_t  pion_arr_get(void *a, int64_t idx);
void     pion_arr_set(void *a, int64_t idx, int64_t val);
int64_t  pion_arr_pop(void *a);
void*    pion_arr_copy(void *a);
void*    pion_arr_take_imm(void *a);
void     pion_arr_extend(void *dst, void *src);
void     pion_arr_clear(void *a);
void     pion_arr_truncate(void *a, int64_t new_len);
void     pion_arr_reverse(void *a);
void*    pion_arr_join(void *a, void *sep);
void     pion_arr_sort_int(void *a);
void     pion_arr_sort_str(void *a);

/* Hash Map (String or Int/Int64 keys) */
void*    pion_map_new(int32_t val_is_obj);
void*    pion_map_new_int(int32_t val_is_obj);
int64_t  pion_map_len(void *m);
/* Keep one copy of shared fast-path primitives in size-optimized builds.
 * Speed builds retain the optimizer's original inlining policy. */
#if defined(__OPTIMIZE_SIZE__)
#define PION_SIZE_SHARED PION_NOINLINE
#define PION_SIZE_EQ PION_NOINLINE
#else
#define PION_SIZE_SHARED inline
#define PION_SIZE_EQ inline __attribute__((always_inline))
#endif

typedef struct PionStrSpan { const char *data; int64_t len; } PionStrSpan;
const char *pion_str_slice_data(const PionString *s, int64_t lo, int64_t hi);
void *pion_str_concat_spans(int64_t count, const PionStrSpan *parts);
void *pion_str_concat_mix(int64_t n, const int64_t *parts, uint64_t ints);
int64_t *pion_map_scalar_entry(PionMap *m, const char *data, int64_t len, PionString *whole);
void     pion_map_set(void *m, void *key_str, int64_t val);
int32_t  pion_map_has(void *m, void *key_str);
int64_t  pion_map_get(void *m, void *key_str);
int32_t  pion_map_try_get(void *m_ptr, void *key_str, int64_t *out_val);
void     pion_map_remove(void *m, void *key_str);
void     pion_map_clear(void *m);
void*    pion_map_copy(void *m);
void*    pion_map_keys(void *m);

/* Concurrency */
void*    pion_scope_begin(void);
void     pion_scope_spawn(void *scope, void (*fn)(void *env), void *env);
void     pion_scope_end(void *scope);
void*    pion_chan_new(int64_t cap, int32_t elem_is_obj);
int32_t  pion_chan_send(void *ch, int64_t val);
int32_t  pion_chan_try_send(void *ch, int64_t val);
int32_t  pion_chan_recv(void *ch, int64_t *out_val);
int32_t  pion_chan_recv_timeout(void *ch, int64_t timeout_ms, int64_t *out_val);
int32_t  pion_chan_try_drain(void *ch, void *dst_arr, int64_t max_n);
void     pion_chan_close(void *ch);
void*    pion_mutex_new(int64_t init_val, int32_t val_is_obj);
int64_t  pion_mutex_lock(void *m);
void     pion_mutex_set(void *m, int64_t new_val);
void     pion_mutex_set_and_unlock(void *m, int64_t new_val);
void     pion_mutex_unlock(void *m);
void*    pion_atomic_new(int64_t init_val);
int64_t  pion_atomic_load(void *a);
void     pion_atomic_store(void *a, int64_t val);
int64_t  pion_atomic_fetch_add(void *a, int64_t delta);

/* World Capabilities */
void*    pion_world_init(int argc, char **argv);
int64_t  pion_world_argc(void *w);
void*    pion_world_argv(void *w, int64_t idx);
void*    pion_world_args(void *w);
void     pion_world_print(void *w, void *s);
void     pion_world_println(void *w, void *s);
void     pion_world_eprintln(void *w, void *s);
void*    pion_world_read_line(void *w, int32_t *ok_out);
int64_t  pion_world_stdin_read(void *buf, int64_t max, int32_t sticky); /* 0 < max <= INT_MAX, not checked */
void*    pion_world_fs_read(void *w, void *path_str, int32_t *ok_out);
void*    pion_world_fs_read_strict(void *w, void *path_str, int32_t as_bytes, int32_t *status_out);
int32_t  pion_world_fs_write(void *w, void *path_str, void *content_str);
void*    pion_world_fs_read_bytes(void *w, void *path_str, int32_t *ok_out);
int32_t  pion_world_fs_write_bytes(void *w, void *path_str, void *bytes_obj);
int32_t  pion_world_fs_append(void *w, void *path_str, void *content_str);
int64_t  pion_world_fs_mtime_ms(void *w, void *path_str);
int32_t  pion_world_fs_exists(void *w, void *path_str);
int32_t  pion_world_fs_is_dir(void *w, void *path_str);
int32_t  pion_world_fs_mkdir_p(void *w, void *path_str);
/* `data` if its first `len` bytes are non-empty and NUL-free, else NULL. Only
 * those bytes are checked: the caller guarantees `data[len]` is a readable
 * terminating NUL (as in a Pion String) and keeps the owner alive until the
 * `const char *` consumer it feeds returns. In libpionrt.a (it backs every
 * runtime file API's path gate); its `const char *` consumers are pionc's
 * libpionrt_cli.a helpers below (pion_fs_mkdir_excl / pion_fs_rmdir /
 * pion_fs_trylock / pion_fs_lock / pion_fs_canon_path). */
const char* pion_fs_cpath(const char *data, int64_t len);
/* CLI-only host helpers: defined in runtime/pion_cli.c and archived only into
 * libpionrt_cli.a (pionc + test_rt), never into libpionrt.a. */
int32_t  pion_fs_mkdir_excl(const char *path);
int32_t  pion_fs_mkdir_excl_status(const char *path);
int32_t  pion_fs_rmdir(const char *path);
int64_t  pion_fs_trylock(const char *path);
int64_t  pion_fs_lock(const char *path);
void     pion_fs_unlock(int64_t handle);
char*    pion_fs_canon_path(const char *path);
int64_t  pion_cli_getpid(void);
int64_t  pion_cli_getppid(void);
int64_t  pion_cli_next_seq(void);
int32_t  pion_cli_is_windows(void);
char    *pion_cli_uname_sm(void);
int32_t  pion_cli_linux_host_arch(void);
int32_t  pion_cli_cpu_count(void);
int32_t  pion_cli_pid_alive(int64_t pid);
void     pion_cli_unwatch_parent(void);
int32_t  pion_cli_watch_parent(int64_t expected_ppid);
char*    pion_cli_self_exe_path(void);
char*    pion_cli_self_image_id(void);
int64_t  pion_cli_spawn_ws_worker(const char *exe, const char *spec_path,
                                  const char *res_path, const char *expected_fp,
                                  const char *parent_pid_str);
int64_t  pion_cli_spawn_cstub_runner(const char *exe, const char *spec_path,
                                     const char *res_path, const char *parent_pid_str);
int32_t  pion_cli_wait_cstub_runner(int64_t pid, int32_t terminate);
int32_t  pion_cli_watch_parent_pgroup(int64_t parent_fd);
int64_t  pion_cli_wait_any_ws_worker(void);
int32_t  pion_cli_last_ws_worker_rc(void);
int32_t  pion_cli_can_reap_children(void);
int64_t  pion_cli_fork_worker(void);
void     pion_cli_exit_worker(int32_t code);
int32_t  pion_cli_wait_worker(int64_t pid);
int64_t  pion_cli_pipe(int32_t nonblock_write);
int32_t  pion_cli_pipe_put(int64_t fd, int32_t v);
int32_t  pion_cli_pipe_get(int64_t fd);
void     pion_cli_fd_close(int64_t fd);
int32_t  pion_fs_lstat_kind(const char *path);
char    *pion_cli_sha256_file(const char *path);
char    *pion_cli_sha256_bytes(const void *data, int64_t len);
char    *pion_cli_sha256_framed_files(const void *spec, int64_t spec_len);
char    *pion_cli_sha256_framed_files_with_fp(const void *spec, int64_t spec_len, int64_t racy_ms);
void    *pion_cli_embed_read(const char *path, const char *root, int64_t cap);
void    *pion_cli_embed_read_with_fp(const char *path, const char *root, int64_t cap, int64_t racy_ms);
int64_t  pion_cli_path_change_ms(const char *path);
int64_t  pion_cli_lpath_change_ms(const char *path);
char    *pion_cli_lpath_identity(const char *path);
int32_t  pion_cli_lpath_is_coarse(const char *path);
char    *pion_cli_stat_fp(const char *path, int64_t racy_ms);
int32_t  pion_cli_is_native_exe(const char *path);
int32_t  pion_cli_is_exec_file(const char *path);
int32_t  pion_cli_publish_file_excl(const char *src_tmp, const char *dst);
int32_t  pion_cli_setenv(const char *name, const char *val);
int32_t  pion_cli_unsetenv(const char *name);
char    *pion_cli_cas_list_bucket_nofollow(const char *cache_dir, const char *bucket);
char    *pion_cli_cas_list_bucket_sizes_nofollow(const char *cache_dir, const char *bucket);
char    *pion_cli_list_dir_exact(const char *path);
char    *pion_cli_list_dir_stat(const char *dir, int64_t racy_ms);
int32_t  pion_cli_mem_contains(const void *p, int64_t n, const char *needle);
int32_t  pion_cli_mem_has_nul_sym(const void *p, int64_t n, const char *sym);
int32_t  pion_cli_cas_unlink_in_bucket_nofollow(const char *cache_dir, const char *bucket, const char *name);
int64_t  pion_cli_cas_unlink_regular_if_old(const char *cache_dir, const char *bucket, const char *name, int64_t now_ms, int64_t grace_ms);
char    *pion_cli_cas_bucket_sizes_nofollow(const char *cache_dir, const char *bucket, const char *names_nl);
int64_t  pion_cli_cas_file_size_nofollow(const char *cache_dir, const char *bucket, const char *name);
char    *pion_cli_cas_dir_stats_nofollow(const char *root_dir, const char *subdir);
char    *pion_fs_readlink(const char *path);
void*    pion_world_fs_list_dir(void *w, void *path_str);
int32_t  pion_world_fs_remove(void *w, void *path_str);
void*    pion_world_fs_remove_strict(void *w, void *path_str, int32_t *status_out);
int32_t  pion_world_fs_rename(void *w, void *old_path, void *new_path);
int64_t  pion_world_fs_size(void *w, void *path_str);
void*    pion_world_fs_lstat(void *w, void *path_str, int32_t *ok_out);
void*    pion_world_fs_readlink(void *w, void *path_str, int32_t *ok_out);
int32_t  pion_world_fs_symlink(void *w, void *target_str, void *linkpath_str);
int32_t  pion_world_fs_chmod(void *w, void *path_str, int32_t mode);
void*    pion_world_fs_read_range_nofollow(void *w, void *path_str, int64_t offset, int64_t length, int64_t expected_size, int32_t *ok_out);
void*    pion_world_env_get(void *w, void *name_str, int32_t *ok_out);
int64_t  pion_world_clock_ms(void *w);
int32_t  pion_world_exec(void *w, void *argv_arr);
void*    pion_world_exec_capture(void *w, void *argv_arr, int32_t *exit_code_out);
void*    pion_world_exec_capture_bytes(void *w, void *argv_arr, int32_t *exit_code_out);
void*    pion_sha256_hex(void *s);

/* Library-Mode Fine-Grained OS Primitives (No World Required) */
void*    pion_fs_mmap_ro(void *path_str, int32_t *ok_out);
int64_t  pion_clock_monotonic_us(void);
int32_t  pion_fs_write_atomic_bytes(void *path_str, void *bytes_obj);

/* FFI Raw Pointers & CStr */
void*    pion_ptr_alloc(int64_t bytes);
void     pion_ptr_free(void *p);
void*    pion_ptr_offset(void *p, int64_t byte_off);
void*    pion_ptr_read_ptr(void *p, int64_t byte_off);
void     pion_ptr_write_ptr(void *p, int64_t byte_off, void *v);
int32_t  pion_ptr_read_u8(void *p, int64_t byte_off);
void     pion_ptr_write_u8(void *p, int64_t byte_off, int32_t v);
int32_t  pion_ptr_read_i32(void *p, int64_t byte_off);
void     pion_ptr_write_i32(void *p, int64_t byte_off, int32_t v);
int64_t  pion_ptr_read_i64(void *p, int64_t byte_off);
void     pion_ptr_write_i64(void *p, int64_t byte_off, int64_t v);
void*    pion_cstr_to_str(void *cstr);

/* POSIX TCP Socket & Time */
int32_t  pion_tcp_listen(void *w_ptr, void *host_str, int32_t port);
int32_t  pion_tcp_listen_reuse(void *w_ptr, void *host_str, int32_t port);
int32_t  pion_tcp_local_port(void *w_ptr, int32_t fd);
int32_t  pion_tcp_accept(void *w_ptr, int32_t listen_fd);
int32_t  pion_tcp_connect(void *w_ptr, void *host_str, int32_t port);
void*    pion_tcp_read(void *w_ptr, int32_t fd, int32_t max_bytes);
int32_t  pion_tcp_write(void *w_ptr, int32_t fd, void *data_str);
int32_t  pion_tcp_shutdown_write(void *w_ptr, int32_t fd);
void     pion_tcp_close(void *w_ptr, int32_t fd);
void     pion_sleep_ms(void *w_ptr, int32_t ms);

/* Non-blocking sockets & readiness polling (kqueue on macOS, epoll on Linux).
 * IO returns >= 0 bytes/fd, -2 (would block) or -1 (error); poll masks are
 * 1 READ | 2 WRITE | 4 ERR/HUP/EOF; poll_ctl op is 1 ADD, 2 MOD, 3 DEL. */
int32_t  pion_tcp_set_nonblock(void *w_ptr, int32_t fd, int32_t enable);
int32_t  pion_tcp_accept_nb(void *w_ptr, int32_t listen_fd);
int32_t  pion_tcp_read_nb(void *w_ptr, int32_t fd, void *sb_ptr, int32_t max_bytes);
int32_t  pion_tcp_write_nb(void *w_ptr, int32_t fd, void *data_str, int32_t offset);
int32_t  pion_tcp_write_buf_nb(void *w_ptr, int32_t fd, void *buf_ptr, int32_t offset);
int32_t  pion_poll_create(void *w_ptr);
int32_t  pion_poll_ctl(void *w_ptr, int32_t pfd, int32_t op, int32_t fd, int32_t events);
int32_t  pion_poll_wait(void *w_ptr, int32_t pfd, void *out_fds, void *out_events,
                        int32_t max_events, int32_t timeout_ms);
void     pion_poll_close(void *w_ptr, int32_t pfd);
int64_t  pion_poll_wakeup_open(void *w_ptr);
int32_t  pion_poll_wakeup_signal(void *w_ptr, int32_t write_fd);
int32_t  pion_poll_wakeup_drain(void *w_ptr, int32_t read_fd);
void     pion_poll_wakeup_close(void *w_ptr, int32_t read_fd, int32_t write_fd);
int32_t  pion_net_last_errno(void *w_ptr);

/* Portable SIMD Vector & Quantized INT8 Matvec Primitives (P75-B, 3-entrypoint ABI).
 * Provided by the optional libpionrt_simd.a archive (not libpionrt.a); when
 * libpionrt_simd.a is not linked, pionc emits file-local scalar QBE SSA fallbacks. */
int32_t  pion_simd_i8_dot(void *a, int32_t a_is_bytes, int32_t a_off, void *b, int32_t b_off, int32_t len);
void     pion_simd_i8_mv(void *out, int32_t out_off, void *w, int32_t w_is_bytes, int32_t w_off,
                         void *x, int32_t x_off, void *sc, int32_t s_off,
                         float x_scale, int32_t rows, int32_t cols);
float    pion_simd_f32(int32_t op, void *dst, int32_t d_off, void *a, int32_t a_off,
                       void *b, int32_t b_off, float alpha, int32_t len);
int32_t  pion_simd_strip_line4(void *loc, void *acc, void *lines, int32_t line_off,
                               float tile_left_x, float tile_top_y);
void     pion_simd_strip_flush16(void *loc, void *out, int32_t out_off, void *acc,
                                 int32_t even_odd, int32_t aliasing, int32_t reset_loc);
void     pion_simd_lerp_f32(void *dst, void *a, void *b, void *w, int32_t n);
void     pion_simd_add_scaled_sum_f32(void *dst, void *base, void *l, void *r, float k, int32_t n);
void     pion_simd_floor_sum_update_f32(void *dst, void *base, void *l, void *r, float bias, float k,
                                        int32_t subtract, int32_t n);
uint32_t pion_simd_crc32_ieee_bytes(uint32_t crc, void *b, int32_t start, int32_t end);
uint32_t pion_simd_crc32c_bytes(uint32_t crc, void *b, int32_t start, int32_t end);
int32_t  pion_simd_find_byte_bytes(void *b, int32_t start, int32_t end, int32_t byte);
int32_t  pion_simd_find_byte_str(void *s, int32_t start, int32_t end, int32_t byte);
int32_t  pion_simd_find_any2_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1);
int32_t  pion_simd_find_any2_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1);
int32_t  pion_simd_find_any3_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2);
int32_t  pion_simd_find_any3_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2);
int32_t  pion_simd_find_any4_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2, int32_t b3);
int32_t  pion_simd_find_any4_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1, int32_t b2, int32_t b3);
int32_t  pion_simd_find_ascii_special2_bytes(void *b, int32_t start, int32_t end, int32_t b0, int32_t b1);
int32_t  pion_simd_find_ascii_special2_str(void *s, int32_t start, int32_t end, int32_t b0, int32_t b1);
int32_t  pion_simd_find_bytes(void *hay, int32_t start, int32_t end, void *needle);
int32_t  pion_simd_find_str(void *hay, int32_t start, int32_t end, void *needle);
int32_t  pion_simd_mismatch_bytes(void *a, int32_t a_start, int32_t a_end, void *b, int32_t b_start, int32_t b_end);
int32_t  pion_simd_cmp_bytes(void *a, int32_t a_start, int32_t a_end, void *b, int32_t b_start, int32_t b_end);
int32_t  pion_simd_count_chars_bytes(void *b, int32_t start, int32_t end);
int64_t  pion_simd_count_ones_u64(void *words, int32_t start, int32_t end);
int32_t  pion_simd_find_range_bytes(void *hay, int32_t start, int32_t end, void *needle, int32_t needle_start, int32_t needle_end);

int32_t  pion_rt_budget_counters(int64_t *out, int32_t count);

#ifdef PION_PROF
#include "pion_prof.h"
#define PION_PROF_PANIC_FLUSH() pion_prof_flush()
#else
#define PION_PROF_PANIC_FLUSH() ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* PION_RT_H */
