#if defined(PION_RT_CORE_ONLY) && defined(PION_RT_IO_ONLY)
#error "PION_RT_CORE_ONLY and PION_RT_IO_ONLY are mutually exclusive"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "pion_rt.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <io.h>
#include <limits.h>
#include <math.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#else
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE /* kqueue's <sys/event.h> and SO_REUSEPORT need the BSD types */
#endif

#include "pion_rt.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || \
    (defined(__ANDROID__) && defined(__ANDROID_API__) && (__ANDROID_API__ < 28))
#define PION_NO_SPAWN 1
#else
#define PION_NO_SPAWN 0
#include <spawn.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#if !defined(__ANDROID__)
#include <sys/random.h>
#endif
/* glibc hides SO_REUSEPORT under _POSIX_C_SOURCE; 15 is the asm-generic value. */
#if !defined(SO_REUSEPORT) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || \
                               defined(__i386__) || defined(__arm__) || defined(__powerpc__))
#define SO_REUSEPORT 15
#endif
#endif

#if !PION_NO_SPAWN
extern char **environ;
#endif
#endif /* _WIN32 */

#if defined(__clang__)
#define PION_MINSIZE __attribute__((minsize))
/* PION_MINSIZE for a function called per element, allocation, message or
 * string. Apple clang moves instruction runs that minsize functions of an
 * arm64 object share into OUTLINED_FUNCTION_n, so running one of them costs an
 * extra call; it leaves functions with an explicit section alone, and this one
 * is the default section. */
#if defined(__APPLE__) && defined(__aarch64__)
#define PION_MINSIZE_WHOLE __attribute__((minsize, section("__TEXT,__text,regular,pure_instructions")))
#else
#define PION_MINSIZE_WHOLE PION_MINSIZE
#endif
#define PION_MINSIZE_OS
#define PION_HOT
/* C never unwinds: drop per-function unwind entries (Darwin arm64 emits 32 B of
 * __compact_unwind per function even with -fno-asynchronous-unwind-tables, ~8 KB
 * here). Backtraces (lldb, ASan/TSan) walk frame pointers, which arm64 always keeps. */
#pragma clang attribute push (__attribute__((nouwtable)), apply_to = hasType(functionType))
#else
/* GCC >= 12 x86_64 matches Clang minsize with optimize("Oz"); arm64 keeps Os. */
#if defined(__GNUC__) && __GNUC__ >= 12 && defined(__x86_64__)
#define PION_MINSIZE __attribute__((optimize("Oz")))
#else
#define PION_MINSIZE __attribute__((optimize("Os")))
#endif
/* Keep hot formatting at -Os (not -Oz on Clang/GCC x64 or -O2 on GCC). */
#define PION_MINSIZE_OS __attribute__((optimize("Os")))
#define PION_MINSIZE_WHOLE PION_MINSIZE
#if defined(__OPTIMIZE_SIZE__)
#define PION_HOT __attribute__((optimize("O2")))
#else
#define PION_HOT
#endif
#endif

#if defined(__clang__)
#define PION_NOINLINE __attribute__((noinline))
#define PION_COLD __attribute__((cold))
#elif defined(__GNUC__)
#define PION_NOINLINE __attribute__((noinline))
#define PION_COLD
#else
#define PION_NOINLINE
#define PION_COLD
#endif

#if defined(__GNUC__) || defined(__clang__)
#define PION_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define PION_ALWAYS_INLINE inline
#endif
/* Cold helpers that Clang folds smaller when inlined into their callers, while
 * GCC produces tighter code with an out-of-line copy. */
#if defined(__clang__)
#define PION_COLD_INLINE_CLANG PION_ALWAYS_INLINE
#else
#define PION_COLD_INLINE_CLANG PION_NOINLINE PION_COLD PION_MINSIZE
#endif

/* PE/COFF pads every section to 16 bytes, so a function with a section of its own
 * (-ffunction-sections) carries 7 bytes of padding on average. Cold functions that are
 * always linked together share one section instead: BASE for those every program
 * links, TRIM for those that pion_slab_arm() brings in. A function that some program
 * can link without the rest of its group must not be in it.
 * GCC only: clang makes each function section a COMDAT and lld drops nothing else, so
 * a section named here would stay in every program with all it refers to. */
#if defined(_WIN32) && !defined(__clang__)
#define PION_SEC_BASE __attribute__((section(".text$pion_base")))
#define PION_SEC_TRIM __attribute__((section(".text$pion_trim")))
#else
#define PION_SEC_BASE
#define PION_SEC_TRIM
#endif

/* Internal helpers shared between core (pion_rt.o) and optional host I/O
 * (pion_io.o) when runtime/pion_rt.c is split across two archive members. */
#if !defined(PION_RT_CORE_ONLY) && !defined(PION_RT_IO_ONLY)
#define PION_RT_SHARED_FN static
#elif defined(_WIN32)
#define PION_RT_SHARED_FN
#else
#define PION_RT_SHARED_FN __attribute__((visibility("hidden")))
#endif

/* Bulk byte copies of unknown length: GCC's optimize("Os") (PION_MINSIZE) lowers
 * memcpy / memset to an inline `rep movsb` / `rep stosb` on x86, far slower than libc's
 * vector copy on many CPUs; Clang's minsize keeps the libc call, so only GCC drops it. */
#if defined(__clang__)
#define PION_MINSIZE_BULK PION_MINSIZE_WHOLE
#else
#define PION_MINSIZE_BULK
#endif

#define PION_MAX_CONTAINER_LEN ((int64_t)0x7FFFFFFF - 16)
#define pion_alloc_raw pion_alloc_uninit

PION_RT_SHARED_FN _Noreturn PION_NOINLINE PION_MINSIZE void pion_oom(void);
PION_RT_SHARED_FN PION_NOINLINE PION_HOT void pion_slab_raw_free(void *ptr, size_t bytes, int is_frozen);
PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE void *pion_slab_raw_realloc(
    void *old_ptr, size_t old_bytes, size_t copy_bytes, size_t new_bytes, int is_frozen);
PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE PionString *pion_str_alloc_checked(int64_t len);
PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE void *pion_empty_str(void);
PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE PionBytes *pion_bytes_alloc_uninit(int64_t len);
PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE_BULK void pion_strbuf_append_raw(PionStrBuf *sb, const char *p, int64_t n);
PION_RT_SHARED_FN PION_NOINLINE PION_COLD PION_MINSIZE void pion_slab_idle(void);

#ifndef PION_RT_IO_ONLY

/* ============================================================================
 * 1. Memory & Biased RC
 * ============================================================================ */

#if defined(__SANITIZE_ADDRESS__) || defined(PION_TEST_NO_SLAB)
#define PION_USE_SLAB 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PION_USE_SLAB 0
#else
#define PION_USE_SLAB 1
#endif
#else
#define PION_USE_SLAB 1
#endif

typedef struct {
    void **q;
    uint32_t depth;
    uint32_t len;
    uint32_t cap;
} PionWorklist;

#if PION_USE_SLAB
typedef struct PionSlabTLS PionSlabTLS;
#endif

typedef struct {
    const void *map;
    const void *key;
    void *entry;
    uint64_t hash;
} PionMapHint;

typedef struct {
    uint32_t tid;
#if PION_USE_SLAB
    PionSlabTLS *slab;
#endif
    PionWorklist drop;
    PionWorklist freeze;
    PionMapHint map_hint;
    struct PionTlSlot *tl; uint32_t tl_cap; struct PionThreadExit *ed; /* #thread_local slots by id - 1; exit hook data */
    struct PionOnceFrame *once; /* the initializers this thread is running, innermost first */
} PionThreadTLS;

typedef struct PionOnceFrame { uint32_t *guard; struct PionOnceFrame *up; } PionOnceFrame;

/* #thread_local slot; st: 0 unset, 1 initializing, 2 scalar, 3 object. */
typedef struct PionTlSlot { uint64_t val; uint64_t st; } PionTlSlot;
/* Lock-free hardware thread-pointer -> PionThreadTLS cache (Android arm64 .so
 * avoids Bionic's global-dynamic tlsdesc_resolver_dynamic on hot paths). */
#ifndef PION_TP_CACHE
#if defined(__ANDROID__) && defined(__aarch64__)
#define PION_TP_CACHE 1
#else
#define PION_TP_CACHE 0
#endif
#endif
/* #thread_local slot ids, the ST owner claim, and the thread-exit hook key
 * (created lazily via pthread_once on POSIX; Windows uses a .CRT$XLB TLS callback). */
static struct {
    _Atomic uint32_t next_id, st_bound;
#if !defined(_WIN32) && !(defined(PION_MODEL_CHECK) && defined(__GENMC__))
    uint32_t key_ok;
    pthread_once_t key_once;
    pthread_key_t key;
#endif
} g_tl = {
    .next_id = 1u,
#if !defined(_WIN32) && !(defined(PION_MODEL_CHECK) && defined(__GENMC__))
    .key_once = PTHREAD_ONCE_INIT,
#endif
};

PION_HIDDEN pion_atomic_u32 pion_mt_flag = 0;
/* An unchecked heap cap uses a sentinel that cannot be an owner tid:
 * UINT32_MAX in ST, UINT32_MAX - 1 in MT. Once the cap is known to be at
 * most 16 GiB (always on 32-bit), the key is 1 in ST and 0 in MT. */
#if SIZE_MAX > UINT32_MAX
PION_HIDDEN pion_atomic_u32 pion_rc_key = UINT32_MAX;
#else
PION_HIDDEN pion_atomic_u32 pion_rc_key = 1u;
#endif
static _Atomic uint32_t g_pion_mt = 0; /* 0 ST, 1 switching (pion_enter_mt), 2 MT; nonzero reads as MT */
static _Atomic uint64_t g_next_tid = 2;
#if defined(PION_MODEL_CHECK) && defined(__GENMC__)
/* GenMC 0.17 can initialize scalar TLS, but not an aggregate TLS block. */
static _Thread_local PionThreadTLS *pion_mc_tls;
static inline PionThreadTLS *pion_mc_tls_state(void) {
    if (!pion_mc_tls) {
        static const PionThreadTLS initial;
        pion_mc_tls = mc_malloc(sizeof(*pion_mc_tls));
        assert(pion_mc_tls);
        *pion_mc_tls = initial;
    }
    return pion_mc_tls;
}
#define tls_state (*pion_mc_tls_state())
#else
static _Thread_local PionThreadTLS tls_state;
#endif

#if !PION_TP_CACHE
static PION_NOINLINE PION_MINSIZE PION_SEC_BASE PionThreadTLS *pion_tls_raw(void) {
    return &tls_state;
}
#else
static PION_NOINLINE PION_HOT PionThreadTLS *pion_tls_raw(void);
#endif
static inline PionHeader *pion_hdr(void *obj) {
    return ((PionHeader *)obj) - 1;
}
#ifdef PION_MODEL_CHECK
#define PION_PANIC_TAIL() abort()
#else
#define PION_PANIC_TAIL() for (;;) __asm__ volatile("nop")
#endif
static void pion_finish_panic(const char *msg, const char *file, int32_t line, int print);
PION_MINSIZE void pion_panic(const char *msg, const char *file, int32_t line) {
    pion_finish_panic(msg ? msg : "", file ? file : "<unknown>", line, 1);
    PION_PANIC_TAIL();
}
/* Panic entry points end in a spin after pion_finish_panic (see there), never in
 * a call: the runtime panic line numbers are fixed for reproducible artifacts. */

/* A fixed name, not __FILE__: the absolute build path would make
 * libpionrt.a's size (and bytes) depend on where the tree is checked out. */
#define PION_RT_FILE "pion_rt.c"
static inline const char *pion_error_message(unsigned offset);
static _Noreturn PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_die(unsigned offset) {
    pion_finish_panic(pion_error_message(offset), PION_RT_FILE, 257, 1); PION_PANIC_TAIL();
}

/* Pass byte offsets on panic edges. A single base relocation in pion_die
 * addresses all messages. Struct member offsets are integer constants. */
#ifdef _WIN32
#define PION_SPAWN_FAILURE "_beginthreadex failed"
#else
#define PION_SPAWN_FAILURE "pthread_create failed"
#endif
#define PION_ERROR_MESSAGES(X) \
    X(oom, "out of memory") \
    X(rc_owner, "rc on non-owning thread") \
    X(length, "container length exceeds maximum") \
    X(str_index, "string index out of bounds") \
    X(slice, "string slice out of bounds") \
    X(bytes_length, "negative bytes length") \
    X(mmap_write, "cannot mutate read-only mmap Bytes") \
    X(bytes_dest, "null dst in bytes_copy_to_ptr") \
    X(arr_get, "array index out of bounds") \
    X(arr_set, "array set index out of bounds") \
    X(arr_pop, "array pop on empty array") \
    X(map_null, "null map or key") \
    X(map_miss, "map key not found") \
    X(spawn, "invalid scope_spawn") \
    X(argv_index, "argv index out of bounds") \
    X(spawn_failed, PION_SPAWN_FAILURE) \
    X(mutex_unlock, "mutex not held") \
    X(tl_bad, "#thread_local reentry") \
    X(mg_owner, "wrong thread for global") \
    X(rc_overflow, "rc overflow") \
    X(tid_exhausted, "tid exhausted") \
    X(mutex_reentrant, "mutex reentry") \
    X(heap_limit, "heap limit exceeded")

struct PionErrors {
#define PION_ERROR_FIELD(key, message) char key[sizeof(message)];
    PION_ERROR_MESSAGES(PION_ERROR_FIELD)
#undef PION_ERROR_FIELD
};

static inline const char *pion_error_message(unsigned offset) {
    static const struct PionErrors messages = {
#define PION_ERROR_TEXT(key, message) .key = message,
        PION_ERROR_MESSAGES(PION_ERROR_TEXT)
#undef PION_ERROR_TEXT
    };
    return (const char *)&messages + offset;
}
#undef PION_ERROR_MESSAGES
#undef PION_SPAWN_FAILURE
#define PION_FAIL(key) pion_die(offsetof(struct PionErrors, key))

PION_RT_SHARED_FN _Noreturn PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_oom(void) {
    PION_FAIL(oom);
}

#ifndef PION_RT_HEAP_MAX_BYTES
#define PION_RT_HEAP_MAX_BYTES ((uint64_t)16ULL << 30)
#endif

#if defined(PION_MODEL_CHECK) || defined(PION_TEST_NO_SLAB) || (SIZE_MAX <= 0xFFFFFFFFu)
#define pion_heap_charge(add)   ((void)(add))
#define pion_heap_uncharge(sub) ((void)(sub))
#else
static _Atomic(uint64_t) g_pion_heap_used;
static _Atomic(uint64_t) g_pion_heap_max;

/* First charge only. Kept out of pion_heap_charge because `end` has its address
 * taken: in an ASan build every call of a function with such a local claims a
 * fake stack frame, which with GCC on Linux ARM64 was 90% of the run time. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE uint64_t pion_heap_max_init(void) {
    uint64_t max = PION_RT_HEAP_MAX_BYTES ? (uint64_t)PION_RT_HEAP_MAX_BYTES : UINT64_MAX;
    const char *env = getenv("PION_HEAP_MAX_MB");
    if (env && (unsigned)(*env - '0') <= 9u) {
        char *end;
        unsigned long long mb = strtoull(env, &end, 10);
        if (!*end) max = (mb && mb <= (UINT64_MAX >> 20)) ? ((uint64_t)mb << 20) : UINT64_MAX;
    }
    atomic_store_explicit(&g_pion_heap_max, max, memory_order_relaxed);
    /* The host threading contract serializes ST allocation with enter_mt.
     * Concurrent first charges in MT all clear the same bits. */
    if (((max - 1u) >> 34) == 0) {
        uint32_t key = atomic_load_explicit(&pion_rc_key, memory_order_relaxed);
        atomic_store_explicit(&pion_rc_key, key & 1u, memory_order_relaxed);
    }
    return max;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void pion_heap_charge(size_t add) {
    uint64_t max = atomic_load_explicit(&g_pion_heap_max, memory_order_relaxed);
    if (__builtin_expect(!max, 0)) max = pion_heap_max_init();
    uint64_t used = atomic_fetch_add_explicit(&g_pion_heap_used, add, memory_order_relaxed);
    uint64_t next = used + add;
    if (__builtin_expect(next < used || next > max, 0)) {
        atomic_fetch_sub_explicit(&g_pion_heap_used, add, memory_order_relaxed);
        PION_FAIL(heap_limit);
    }
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void pion_heap_uncharge(size_t sub) {
    atomic_fetch_sub_explicit(&g_pion_heap_used, sub, memory_order_relaxed);
}
#endif

/* Optional embedder hook (e.g. a Windows GUI process, which has no stderr): called
 * once, after the stderr line and before abort(). Taking it clears it, so a panic
 * inside the hook, or on another thread after the first, skips it.
 * pion_finish_panic is not noreturn and calls abort() through a volatile pointer,
 * and its callers spin after it: a call to a noreturn function compiles to a
 * function's last instruction, so its return address lies past the function's
 * end, where Windows .pdata and .eh_frame lookups find the next function and
 * stack walks stop. The asm after do_abort() keeps that call from becoming a
 * tail jump, which would drop this frame. */
static _Atomic(PionPanicHook) g_pion_panic_hook = NULL;

PION_MINSIZE void pion_set_panic_hook(PionPanicHook hook) {
    atomic_store_explicit(&g_pion_panic_hook, hook, memory_order_release);
}

static PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_finish_panic(const char *msg, const char *file, int32_t line, int print) {
#if defined(PION_MODEL_CHECK) && defined(__GENMC__)
    (void)print;
#else
    if (print) fprintf(stderr, "pion panic at %s:%d: %s\n", file, (int)line, msg);
    fflush(stderr); PION_PROF_PANIC_FLUSH();
#endif
    PionPanicHook hook = atomic_exchange_explicit(&g_pion_panic_hook, NULL, memory_order_acq_rel);
    if (hook) hook(msg, file, line);
#ifdef PION_MODEL_CHECK
#ifdef __GENMC__
    assert(0 && "unexpected pion runtime panic");
#endif
    abort();
#else
    void (*volatile do_abort)(void) = abort;
    do_abort();
    __asm__ volatile("nop");
#endif
}

PION_MINSIZE void pion_panic_oob(int64_t idx, int64_t len) {
    /* One line for stderr and the hook, which gets it without the
     * "pion panic: " prefix (12 bytes) and the newline. At most 81 bytes. */
    char buf[96];
    int n = snprintf(buf, sizeof(buf), "pion panic: index %" PRId64 " out of bounds (len %" PRId64 ")\n", idx, len);
    fwrite(buf, 1, (size_t)n, stderr);
    buf[n - 1] = 0;
    pion_finish_panic(buf + 12, PION_RT_FILE, 353, 0);
    PION_PANIC_TAIL();
}

PION_MINSIZE void pion_debug_assert(int32_t cond, void *msg_str, const char *file, int32_t line) {
    if (__builtin_expect(!cond, 0)) {
        const char *msg = msg_str ? ((PionString *)msg_str)->data : "assertion failed";
        pion_panic(msg, file, line);
    }
}

#endif /* !PION_RT_IO_ONLY */

/* Optional allocator overrides for runtime-owned allocations (slab chunks,
 * large RC objects, container backings, drop queues, scope/channel internals,
 * and internal I/O scratch). FFI raw pointers (`pion_ptr_alloc`/`pion_ptr_free`)
 * intentionally stay on libc so host C pointers are never freed across allocators. All four macros must be defined
 * together; pass `-include <hdr>` or `-DPION_RT_ALLOC_HEADER='"<hdr>"'` for
 * their declarations. */
#ifdef PION_RT_ALLOC_HEADER
#include PION_RT_ALLOC_HEADER
#endif
#if defined(PION_RT_MALLOC) || defined(PION_RT_CALLOC) || defined(PION_RT_REALLOC) || defined(PION_RT_FREE)
#if !defined(PION_RT_MALLOC) || !defined(PION_RT_CALLOC) || !defined(PION_RT_REALLOC) || !defined(PION_RT_FREE)
#error "PION_RT_MALLOC, PION_RT_CALLOC, PION_RT_REALLOC, and PION_RT_FREE must all be defined together"
#endif
#else
#if defined(_WIN32) || defined(MAP_ANONYMOUS)
#define PION_SLAB_VM 1
#endif
#define PION_RT_MALLOC  malloc
#define PION_RT_CALLOC  calloc
#define PION_RT_REALLOC realloc
#define PION_RT_FREE    free
#endif

/* Cold paths free through one local call site: ELF and COFF objects keep a
 * relocation (24 / 10 bytes) per external call site, none for a call to a
 * local function in the same section. Mach-O relocates every call either way
 * (atoms for dead-stripping), so there it stays the direct call. */
#if defined(__APPLE__)
#define pion_rt_free(p) PION_RT_FREE(p)
#else
PION_RT_SHARED_FN PION_NOINLINE PION_COLD PION_MINSIZE void pion_rt_free(void *p);
#endif

#ifndef PION_RT_IO_ONLY

#ifdef __linux__
#if defined(MADV_HUGEPAGE) && defined(PION_SLAB_VM) && PION_USE_SLAB
#include <sys/resource.h>
#define PION_THP 1 /* pion_rt_enable_thp() is defined next to pion_slab_grow() */
#else
void pion_rt_enable_thp(void) {}
#endif
#endif

#if !defined(__APPLE__)
PION_RT_SHARED_FN PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void pion_rt_free(void *p) {
    PION_RT_FREE(p);
}
#endif

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void *pion_heap_alloc(size_t bytes, int zero) {
    pion_heap_charge(bytes);
    void *p = zero ? PION_RT_CALLOC(1, bytes) : PION_RT_MALLOC(bytes);
    if (__builtin_expect(!p, 0)) pion_oom();
    return p;
}

/* What the thread-exit hook needs, on the heap: macOS may free the
 * _Thread_local block before other pthread key destructors run. */
typedef struct PionThreadExit {
    PionTlSlot *tl;
    uint32_t tl_cap, tid;
#if PION_USE_SLAB
    PionSlabTLS *slab;
#endif
#if PION_TP_CACHE
    int32_t tp_slot;
#endif
} PionThreadExit;

#if PION_TP_CACHE

static PION_ALWAYS_INLINE uintptr_t pion_hw_tp(void) {
#ifdef PION_MODEL_CHECK
    return pion_mc_tp_read();
#else
    uintptr_t tp;
#if defined(__aarch64__) && defined(__linux__)
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));
#elif defined(__x86_64__) && defined(__linux__)
    __asm__("mov %%fs:0, %0" : "=r"(tp));
#else
#error "PION_TP_CACHE requires Linux/Android aarch64 or Linux x86_64"
#endif
    return tp;
#endif
}

typedef struct {
    _Atomic uintptr_t tp;   /* 0 = empty, 1 = transitional lock, else live hw TP */
    PionThreadTLS *tls;     /* written only while tp == 1; read only by thread with hw_tp == tp */
} PionTpSlot;
#define PION_TP_SLOTS 64u
#define PION_TP_MASK  (PION_TP_SLOTS - 1u)
static PionTpSlot g_tp_cache[PION_TP_SLOTS];

static PION_COLD PION_MINSIZE int32_t pion_tp_cache_attach(PionThreadTLS *tls) {
    uintptr_t tp = pion_hw_tp();
    if (tp <= 1u) return -1;
    size_t h = ((tp >> 12) ^ (tp >> 6)) & PION_TP_MASK;
    for (size_t p = 0u; p < 4u; p++) {
        size_t idx = (h + p) & PION_TP_MASK;
        uintptr_t exp = 0u;
        if (atomic_compare_exchange_strong_explicit(
                &g_tp_cache[idx].tp, &exp, (uintptr_t)1u,
                memory_order_acq_rel, memory_order_relaxed)) {
            g_tp_cache[idx].tls = tls;
            atomic_store_explicit(&g_tp_cache[idx].tp, tp, memory_order_release);
            return (int32_t)idx;
        }
    }
    return -1;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PionThreadTLS *pion_tls_slow_addr(void) {
    return &tls_state;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PionThreadTLS *pion_tls_raw_slow(uintptr_t tp, size_t h) {
    if (tp > 1u) {
        for (size_t p = 1u; p < 4u; p++) {
            size_t idx = (h + p) & PION_TP_MASK;
            if (atomic_load_explicit(&g_tp_cache[idx].tp, memory_order_acquire) == tp) {
                return g_tp_cache[idx].tls;
            }
        }
    }
    return pion_tls_slow_addr();
}

static PION_NOINLINE PION_HOT PionThreadTLS *pion_tls_raw(void) {
    uintptr_t tp = pion_hw_tp();
    size_t h = ((tp >> 12) ^ (tp >> 6)) & PION_TP_MASK;
    if (__builtin_expect(
            tp > 1u &&
            atomic_load_explicit(&g_tp_cache[h].tp, memory_order_acquire) == tp, 1)) {
        return g_tp_cache[h].tls;
    }
    return pion_tls_raw_slow(tp, h);
}
#endif

static void pion_thread_exit(void *arg);

#if !defined(_WIN32) && !(defined(PION_MODEL_CHECK) && defined(__GENMC__))
static PION_COLD PION_MINSIZE void pion_tl_key_init(void) {
    g_tl.key_ok = pthread_key_create(&g_tl.key, pion_thread_exit) == 0;
}
#endif

/* Gives the thread (owner `tls->tid`, slab `tls->slab`) its exit hook:
 * #thread_local drops, then slab drain. The hook data lives on the heap
 * because macOS may free the _Thread_local block before key destructors run;
 * Windows finds it through `tls_state` in its TLS callback. */
static inline void pion_tls_attach(PionThreadTLS *tls) {
    PionThreadExit *ed = (PionThreadExit *)PION_RT_CALLOC(1, sizeof(PionThreadExit));
    if (!ed) pion_oom();
    ed->tid = tls->tid;
#if PION_USE_SLAB
    ed->slab = tls->slab;
#endif
#if !defined(_WIN32) && !(defined(PION_MODEL_CHECK) && defined(__GENMC__))
    pthread_once(&g_tl.key_once, pion_tl_key_init);
    if (!g_tl.key_ok || pthread_setspecific(g_tl.key, ed) != 0) pion_oom();
#endif
#if PION_TP_CACHE
    ed->tp_slot = ((uintptr_t)tls->tl != 1u) ? pion_tp_cache_attach(tls) : -1;
#endif
    tls->ed = ed;
}

/* A tid nobody has or had: for a thread, or for a task that changes threads. */
PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE uint64_t pion_rc_new_tid(void) {
    /* 64-bit, so it never wraps back to a live tid; a tid stays below 2^31. */
    uint64_t t = atomic_fetch_add_explicit(&g_next_tid, 1u, memory_order_relaxed);
    if (__builtin_expect(t > 0x7FFFFFFFu, 0)) PION_FAIL(tid_exhausted);
    return t;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE PionThreadTLS *pion_tls_mt(void) {
#if PION_TP_CACHE
    PionThreadTLS *tls = pion_tls_slow_addr();
#else
    PionThreadTLS *tls = pion_tls_raw();
#endif
    /* Every thread that runs MT code (or owns #thread_local slots) gets a tid
     * (lazily, foreign threads included) and its exit hook once. */
    if (__builtin_expect(!tls->ed, 0)) {
        if (!tls->tid) tls->tid = (uint32_t)pion_rc_new_tid();
#ifdef PION_PROF
        pion_prof_thread_init(); /* CPU samples of a thread without it have no callers */
#endif
        pion_tls_attach(tls);
    }
    return tls;
}

#if PION_TP_CACHE || (defined(__aarch64__) && defined(__linux__))
#define PION_TLS_HOT() pion_tls_raw()
#else
#define PION_TLS_HOT() (&tls_state)
#endif

#if PION_TP_CACHE
static PION_NOINLINE PION_COLD PION_MINSIZE uint64_t pion_cur_tid_slow(uintptr_t tp, size_t h) {
    if (tp > 1u) {
        for (size_t p = 1u; p < 4u; p++) {
            size_t idx = (h + p) & PION_TP_MASK;
            if (atomic_load_explicit(&g_tp_cache[idx].tp, memory_order_acquire) == tp) {
                PionThreadTLS *tls = g_tp_cache[idx].tls;
                if (tls != NULL && tls->tid != 0u) return (uint64_t)tls->tid;
                break;
            }
        }
    }
    PionThreadTLS *stls = pion_tls_slow_addr();
    if (stls->tid != 0u && (uintptr_t)stls->tl == 1u) {
        return (uint64_t)stls->tid;
    }
    return (uint64_t)pion_tls_mt()->tid;
}
#endif

/* Hot: inline RC prologues call it once per function in MT mode to cache the
 * thread's non-zero tid (lazily assigned here for foreign threads). */
PION_HOT uint64_t pion_cur_tid(void) {
    if (__builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)) {
        return 1u;
    }
#if PION_TP_CACHE
    uintptr_t tp = pion_hw_tp();
    size_t h = ((tp >> 12) ^ (tp >> 6)) & PION_TP_MASK;
    if (__builtin_expect(
            tp > 1u &&
            atomic_load_explicit(&g_tp_cache[h].tp, memory_order_acquire) == tp, 1)) {
        PionThreadTLS *tls = g_tp_cache[h].tls;
        if (__builtin_expect(tls != NULL, 1)) {
            uint32_t t = tls->tid;
            if (__builtin_expect(t != 0u, 1)) return (uint64_t)t;
        }
    }
    return pion_cur_tid_slow(tp, h);
#else
    uint32_t t = PION_TLS_HOT()->tid;
    if (__builtin_expect(t == 0u, 0)) {
        t = pion_tls_mt()->tid;
    }
    return (uint64_t)t;
#endif
}

/* For a library that lets a task go on at another thread (SPEC §4.2): the thread
 * takes the task's own tid while it runs the task, and its own back with 0. It
 * has no #thread_local slots meanwhile, as in its teardown: their objects are
 * its own. The map hint goes too, on both threads: the map it names may be freed
 * at the other one. The slab stays. */
PION_MINSIZE void pion_rc_set_tid(uint64_t tid) {
    if (!atomic_load_explicit(&g_pion_mt, memory_order_relaxed)) return;
    PionThreadTLS *tls = pion_tls_mt();
    PionThreadExit *ed = tls->ed;
    int task = tid != 0u;
    if (!task) tid = ed->tid;
    else if (tid - 2u > 0x7FFFFFFDu) PION_FAIL(rc_owner); /* never tid 1 */
    tls->map_hint.map = NULL;
    tls->tid = (uint32_t)tid;
    tls->tl = task ? (PionTlSlot *)(uintptr_t)1u : ed->tl;
    tls->tl_cap = task ? 0u : ed->tl_cap;
}

#if PION_USE_SLAB

#define PION_SLAB_CLASSES      18u
#define PION_SLAB_MAX_TOTAL    2048u
#define PION_SLAB_MAX_PAYLOAD  (PION_SLAB_MAX_TOTAL - (uint32_t)sizeof(PionHeader))
#ifdef PION_SLAB_VM
#define PION_SLAB_CHUNK_BYTES  65536u
#define PION_SLAB_AUTO_TRIM_MIN 256u
#else
#define PION_SLAB_CHUNK_BYTES  262144u
#endif
#define PION_SLAB_REMOTE_BATCH 32u

/* Per-thread medium cache: 16 blocks per tier at 4K..32K, 4 at 64K..128K, 2 at 256K.
 * SLAB and MED_CACHE are mutually exclusive, so both can use the same class bits. */
#define PION_FLAG_MED_CACHE     ((uint16_t)512u)
#define PION_FLAG_MED_CLS_SHIFT 4u
#define PION_FLAG_MED_CLS_MASK  ((uint16_t)7u)
#define PION_MED_CLASSES        7u
#define PION_MED_BASE_BYTES     4096u
#define PION_MED_MAX_BYTES      262144u
#define PION_MED_MAX_PAYLOAD    (PION_MED_MAX_BYTES - (uint32_t)sizeof(PionHeader))
#if (defined(__APPLE__) || defined(__linux__)) && defined(PION_SLAB_VM)
/* macOS libmalloc Deferred Reclaim retains freed >256 KiB large regions in
 * "Malloc Large (empty)" as dirty pages across repeated allocate/free cycles
 * (even after malloc_zone_pressure_relief); glibc raises its dynamic
 * M_MMAP_THRESHOLD after freeing an mmapped chunk, so later >256 KiB buffers of
 * a long-lived many-thread service land in arenas that never shrink past their
 * top. Map >256 KiB buffers via mmap/munmap
 * with a 64-byte size prefix and a 4-slot <= 16 MiB + 16 KiB (or + the OS page) per slot
 * best-fit (<=1.5x) LRU reuse cache (drained by pion_rt_trim) so steady-state and
 * varying-size churn reuse hot pages while distinct large buffers return pages to the kernel. */
#define PION_LARGE_VM 1
#define PION_LVM_SLOTS     4u
#endif

static PION_SIZE_SHARED uint32_t pion_med_cls_for(size_t total) {
#if defined(__clang__) || defined(__GNUC__)
    if (total <= PION_MED_BASE_BYTES) return 0u;
    return (uint32_t)(52 - __builtin_clzll((unsigned long long)(total - 1u)));
#else
    if (total <= PION_MED_BASE_BYTES) return 0u;
    if (total <= 8192u) return 1u;
    if (total <= 16384u) return 2u;
    if (total <= 32768u) return 3u;
    if (total <= 65536u) return 4u;
    if (total <= 131072u) return 5u;
    return 6u;
#endif
}

typedef struct PionSlabTLS {
    void *local_free[PION_SLAB_CLASSES];
    void *remote_head[PION_SLAB_CLASSES];
    uint32_t remote_count[PION_SLAB_CLASSES];
    void *med_free[PION_MED_CLASSES];
    _Atomic(uint8_t) med_count[PION_MED_CLASSES];
    uint64_t seen_trim_epoch;
    struct PionSlabTLS *tls_next;
    struct PionSlabTLS **tls_pprev;
    _Atomic(uint8_t) trim_pending;
#ifdef PION_SLAB_VM
    struct PionSlabPage *bump[PION_SLAB_CLASSES];
    /* Pages this thread owns with free slots on page->head (under the slab
     * lock; the owner peeks at the head without it), and owned pages with
     * advised granules (lock only). */
    _Atomic(struct PionSlabPage *) reclaim[PION_SLAB_CLASSES];
    struct PionSlabPage *advised[PION_SLAB_CLASSES];
#else
    char *chunk_cur;
    char *chunk_end;
#endif
} PionSlabTLS;
#ifdef PION_SLAB_VM
/* Thread exit clears everything from `bump` to the end: page references only. */
_Static_assert(sizeof(PionSlabTLS) - offsetof(PionSlabTLS, bump) == 3u * PION_SLAB_CLASSES * sizeof(void *),
               "PionSlabTLS: a field that is not a page reference goes before bump");
#endif

typedef PionSlabTLS *(*PionSlabFlushFn)(void);
typedef PionSlabTLS *(*PionSlabTlsOpFn)(PionSlabTLS *);
typedef PionHeader *(*PionSlabRemotePopFn)(PionSlabTLS *, uint32_t);

static const uint16_t pion_slab_sizes[PION_SLAB_CLASSES] = {
    32u, 40u, 48u, 56u, 64u, 80u, 96u, 112u, 128u, 160u, 192u, 256u,
    320u, 384u, 512u, 1024u, 1536u, 2048u
};

/* Maps ((total + 7) >> 3) in [0..32] to slab class [0..11] */
static const uint8_t pion_slab_cls_lut[33] = {
    0, 0, 0, 0, 0,
    1,
    2,
    3,
    4,
    5, 5,
    6, 6,
    7, 7,
    8, 8,
    9, 9, 9, 9,
    10, 10, 10, 10,
    11, 11, 11, 11, 11, 11, 11, 11
};

/* Above 256 B all class boundaries are multiples of 64 B. */
static const uint8_t pion_slab_cls_hi_lut[28] = {
    12, 13, 14, 14,
    15, 15, 15, 15, 15, 15, 15, 15,
    16, 16, 16, 16, 16, 16, 16, 16,
    17, 17, 17, 17, 17, 17, 17, 17
};

static inline PION_HOT uint32_t pion_slab_cls_for(size_t total) {
    if (__builtin_expect(total <= 256u, 1)) {
        return pion_slab_cls_lut[(total + 7u) >> 3];
    }
    return pion_slab_cls_hi_lut[(total - 257u) >> 6];
}

static PionSlabTLS g_main_slab;
static PionThreadTLS g_main_tls;

static inline PionSlabTLS *pion_slab_cur_mt(void) {
    return pion_tls_raw()->slab;
}

static PION_SIZE_SHARED PionSlabTLS *pion_slab_cur(void) {
    if (__builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)) {
        return &g_main_slab;
    }
    return pion_slab_cur_mt();
}
#ifdef PION_SLAB_VM
/* Thread-owned pages: every page belongs to the thread that mapped or
 * adopted it (`owner`), and only that thread hands its slots out. Free slots
 * always go back onto their own page's `head` (remote batches through the
 * g_slab_vm.remote inbox), so short-lived objects of one thread never fill
 * holes in another thread's long-lived pages. A page whose owner exited is an
 * orphan (owner NULL) that the next thread short of a page adopts whole. All
 * fields but `issued` change only under slab_pages_lock(), and are read under
 * it but for one case: a thread reads `issued` and `free_cls` of its own bump
 * pages without it (pion_slab_bump_idle). Such a page cannot be unmapped: a
 * trim unmaps a page whose capacity slots are all free, s->bump[cls] is
 * cleared once capacity slots are issued, and only the owner (here: the
 * reader) lowers the capacity of an owned page. */
typedef struct PionSlabPage {
    struct PionSlabPage *next;
    struct PionSlabPage *partial_next; /* owner->advised[cls] link */
    void *head;
    uint16_t capacity; /* Lowered to issued when a page is retired. */
    _Atomic(uint16_t) issued; /* Owned by bump cursor owner (relaxed store); read by trim. */
    /* Low 11 bits: free_seen (slots on head plus hidden ones). High 5 bits:
     * size class, so adding to free_seen preserves it. Once the page is
     * listed every write is an atomic store under the lock: the owner loads
     * it without the lock while this is its bump page. */
    uint16_t free_cls;
    /* Bit k: granule k (4 KiB, or the OS page when larger) of this retired
     * page was handed back to the kernel by pion_rt_trim(); the free slots
     * touching it stay off head, counted in free_seen, until its owner runs
     * out of other slots (pion_slab_unhide). Never granule 0 (this header),
     * so bit 0 is PION_SLAB_ADVISING: a trim is releasing granules of the
     * page outside the slab lock; it may remain on an advised or orphan list,
     * skipped by refill and adoption, until that trim clears the flag and
     * lists it as needed. */
    uint16_t advised_mask;
    struct PionSlabTLS *owner; /* NULL: orphan; low 3 bits hold PION_SLAB_* flags */
    struct PionSlabPage *own_next; /* owner->reclaim[cls] or g_slab_orphan[cls] link */
} PionSlabPage;
/* Only 64-bit native targets build PION_SLAB_VM; 32-bit layouts are not covered. */
_Static_assert(sizeof(PionSlabPage) == 48, "slab header must stay 48 bytes");
_Static_assert(_Alignof(PionSlabTLS) >= 8, "PionSlabTLS must be 8-byte aligned");
_Static_assert(sizeof(_Atomic(PionSlabPage *)) == sizeof(PionSlabPage *) &&
               _Alignof(_Atomic(PionSlabPage *)) == _Alignof(PionSlabPage *),
               "atomic slab pointer layout mismatch");
_Static_assert(PION_SLAB_CLASSES == 18u && PION_SLAB_REMOTE_BATCH == 32u,
               "slab reclaim batch table must match classes and batch cap");
_Static_assert(PION_SLAB_CLASSES <= 32u, "size class must fit in 5 bits");
_Static_assert((PION_SLAB_CHUNK_BYTES - sizeof(PionSlabPage)) / 32u <= 2047u,
               "capacity must fit in 11 bits");
#define PION_SLAB_ADVISING   1u
/* Stored in page->owner low 3 bits (all owner accesses hold slab_pages_lock()). */
#define PION_SLAB_DIRTY      ((uintptr_t)1u)
#define PION_SLAB_IN_RECLAIM ((uintptr_t)2u)
#define PION_SLAB_IN_LIST    ((uintptr_t)4u)
#define PION_SLAB_OWNER_MASK (~(uintptr_t)7u)
static inline PionSlabTLS *pion_page_owner(const PionSlabPage *p) {
    return (PionSlabTLS *)((uintptr_t)p->owner & PION_SLAB_OWNER_MASK);
}
static inline uintptr_t pion_page_flags(const PionSlabPage *p) {
    return (uintptr_t)p->owner & 7u;
}
static inline void pion_page_set_owner(PionSlabPage *p, PionSlabTLS *o) {
    p->owner = (PionSlabTLS *)((uintptr_t)o | ((uintptr_t)p->owner & 7u));
}
static inline void pion_page_clr_flag(PionSlabPage *p, uintptr_t f) {
    p->owner = (PionSlabTLS *)((uintptr_t)p->owner & ~f);
}
static inline uint32_t pion_page_free(const PionSlabPage *p) { return p->free_cls & 2047u; }
static inline uint32_t pion_page_cls(const PionSlabPage *p) { return p->free_cls >> 11; }
/* Under slab_pages_lock(), so load and store need no read-modify-write. */
static inline void pion_page_add_free(PionSlabPage *p, uint32_t n) {
    __atomic_store_n(&p->free_cls, (uint16_t)(p->free_cls + n), __ATOMIC_RELAXED);
}
/* Offset of a page's first slot: spread over L1 cache sets by class. Class 0
 * starts right after the header; the others keep their 32 B-header offsets,
 * so their slot addresses and capacity match pages without an owner (the
 * hot paths measured faster with that placement). */
static inline uint32_t pion_slab_first(uint32_t cls) {
    return cls ? 32u + cls * 64u : (uint32_t)sizeof(PionSlabPage);
}
_Static_assert(32u + 64u >= sizeof(PionSlabPage), "class 1 must start past the header");
#endif

static struct {
    /* Cache-line aligned so the hot fast paths' globals keep a fixed
     * placement whatever the size of this struct (measured: hot_mt swings
     * by ~3% with it otherwise). VM: inbox of remote batches. */
    _Alignas(64) _Atomic(void *) remote[PION_SLAB_CLASSES];
#ifdef PION_SLAB_VM
    PionSlabPage *pages;
#ifndef _WIN32
    char *map_cur;
    char *map_end;
#endif
#endif
#ifdef _WIN32
    SRWLOCK lock;
#else
    pthread_mutex_t lock;
#endif
    PionSlabTLS *tls_head;
    _Atomic(uint64_t) trim_epoch;
    _Atomic(PionSlabFlushFn) trim_flush_fn;
    _Atomic(PionSlabTlsOpFn) tls_op_fn;
    _Atomic(PionSlabRemotePopFn) remote_pop_fn;
#ifdef PION_SLAB_VM
    size_t mapped_pages;
    size_t auto_trim_at;
    /* Serializes pion_rt_trim() (taken before the slab lock, never by the
     * alloc/free paths; an auto-trim only tries it), so the system calls a
     * trim makes after releasing the slab lock never overlap another trim. */
#ifdef _WIN32
    SRWLOCK trim_lock;
#else
    pthread_mutex_t trim_lock;
#endif
    /* pion_slab_acquire_cold, armed on pion_enter_mt(), the first
     * pion_rt_trim() or a thread exit so tiny ST binaries (hello) dead-strip
     * it with pion_rt_trim(), while all MT apps and any ST app that trims get
     * thread-owned page routing and 2.0x geometric auto-trim. */
    _Atomic(PionSlabRemotePopFn) acquire_fn;
    /* Orphan pages (owner NULL) with free slots on head, advised granules or
     * unissued slots, linked via own_next. Outside pion_rt_trim() a page is
     * listed exactly when it is an orphan with head || advised_mask ||
     * issued < capacity. */
    PionSlabPage *orphan[PION_SLAB_CLASSES];
    uint8_t gran_shift;
#endif
} g_slab_vm = {
#ifdef _WIN32
    .lock = SRWLOCK_INIT,
#ifdef PION_SLAB_VM
    .trim_lock = SRWLOCK_INIT,
#endif
#else
    .lock = PTHREAD_MUTEX_INITIALIZER,
#ifdef PION_SLAB_VM
    .trim_lock = PTHREAD_MUTEX_INITIALIZER,
#endif
#endif
};

#ifdef PION_SLAB_VM
/* Live slots per class (issued minus every free slot staged or hidden) of the
 * surviving pages, counted by the last pion_rt_trim() (under the lock). Apart
 * from g_slab_vm so programs that never trim or read stats do not carry it. */
static size_t g_slab_trim_live[PION_SLAB_CLASSES];
#endif
/* Low 36 bits: 4 KiB units of medium blocks handed out by pion_med_alloc and not
 * yet given back to pion_med_free (a block in a thread's medium cache is not
 * live). High 28 bits: how many medium and larger blocks are live, so counting
 * a medium block takes no second atomic. Neither field can overflow, even with
 * PION_HEAP_MAX_MB=0: 2^36 units are the whole 48-bit address space, and 2^28
 * blocks, each with a written header page, need 1 TiB of resident memory. */
#define PION_LIVE_BIG_ONE ((uint64_t)1 << 36)
static _Atomic(uint64_t) g_med_live;

/* Strict-aliasing-safe intrusive freelist links in free slots (>= 32 B):
 * offset 0 chains slots inside a list; offset sizeof(void*) chains list heads
 * in g_slab_vm.remote so handoff is O(1) without finding tails. */
static inline void *pion_slab_get_next(void *slot) {
    void *next;
    memcpy(&next, slot, sizeof(next));
    return next;
}

static inline void pion_slab_set_next(void *slot, void *next) {
    memcpy(slot, &next, sizeof(next));
}

static inline void *pion_slab_get_list_next(void *head) {
    void *next;
    memcpy(&next, (char *)head + sizeof(void *), sizeof(next));
    return next;
}

static inline void pion_slab_set_list_next(void *head, void *next) {
    memcpy((char *)head + sizeof(void *), &next, sizeof(next));
}

#ifdef PION_TEST_SCOPE_REAP_HOOK
/* slab_pages_lock() calls, and pion_slab_mount() calls. */
extern _Atomic(size_t) pion_test_slab_locks, pion_test_slab_segs;
#define PION_TEST_COUNT(n) ((void)atomic_fetch_add_explicit(&(n), 1u, memory_order_relaxed))
#else
#define PION_TEST_COUNT(n) ((void)0)
#endif
#ifdef _WIN32
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void slab_pages_lock(void) {
    PION_TEST_COUNT(pion_test_slab_locks);
    AcquireSRWLockExclusive(&g_slab_vm.lock);
}
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void slab_pages_unlock(void) { ReleaseSRWLockExclusive(&g_slab_vm.lock); }
#else
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void slab_pages_lock(void) {
    PION_TEST_COUNT(pion_test_slab_locks);
    pthread_mutex_lock(&g_slab_vm.lock);
}
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void slab_pages_unlock(void) { pthread_mutex_unlock(&g_slab_vm.lock); }
#endif
#ifdef PION_SLAB_VM
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void slab_pages_yield(void) {
    slab_pages_unlock();
#ifdef _WIN32
    SwitchToThread();
#else
    sched_yield();
#endif
    slab_pages_lock();
}
#endif

#ifdef PION_SLAB_VM
static int pion_slab_trim_run(PionSlabTLS *s, int wait);
static void pion_slab_list_advised(PionSlabPage *page);
#endif

#ifdef PION_SLAB_VM
#ifndef _WIN32
/* Reserve contiguous pages so a trim can unmap adjacent free pages at once. */
#define PION_SLAB_MAP_BYTES (32u * PION_SLAB_CHUNK_BYTES)
#endif

#ifdef PION_LARGE_VM
static struct { void *p; size_t sz; } g_lvm[PION_LVM_SLOTS];
/* Mapped bytes of live large blocks: + the size prefix of every block handed
 * out, - the same prefix when it is freed (cached or unmapped), so it never
 * drifts. Cached slots are summed from g_lvm by pion_rt_allocator_stats. */
static _Atomic(int64_t) g_lvm_live;
#if defined(__linux__) && !defined(__x86_64__)
static _Atomic(size_t) g_lvm_pg;
#endif

/* A whole cache line before the payload, not 16 bytes: Zen 3 copies out of the
 * page cache or a socket (`rep movsb`) two to three times slower to 16 bytes past
 * a page as to any other. */
#define PION_LVM_PREFIX        64u
#define PION_LVM_OP_ALLOC      ((void *)0)
#define PION_LVM_OP_ALLOC_ZERO ((void *)(uintptr_t)2)

/* Unified large-VM helper:
 *   ptr == PION_LVM_OP_ALLOC      : allocate `bytes` (64-byte size prefix, 4-slot <= 16 MiB + granule best-fit <=1.5x LRU cache)
 *   ptr == PION_LVM_OP_ALLOC_ZERO : same, guaranteed zero-filled (fresh mmap skips memset; cache hit zeroes `bytes`)
 *   otherwise                     : free `ptr` back to LRU cache or munmap */
/* Each call site passes a constant opcode (ALLOC/ALLOC_ZERO vs a live pointer),
 * so Clang drops the unreachable half when inlining it. */
static PION_COLD_INLINE_CLANG void *pion_large_vm_op(void *ptr, size_t bytes) {
    /* Mapping granule: 16 KiB, or the OS page when larger (64 KiB-page Linux
     * kernels) so the size prefix is exactly the bytes mapped. x86-64 pages
     * are always 4 KiB, so only other Linux targets ask the OS. */
    size_t pg = 16384u;
#if defined(__linux__) && !defined(__x86_64__)
    pg = atomic_load_explicit(&g_lvm_pg, memory_order_relaxed);
    if (__builtin_expect(pg == 0, 0)) {
        long os_pg = sysconf(_SC_PAGESIZE);
        pg = (os_pg > 16384 && ((size_t)os_pg & ((size_t)os_pg - 1u)) == 0) ? (size_t)os_pg : 16384u;
        atomic_store_explicit(&g_lvm_pg, pg, memory_order_relaxed);
    }
#endif
    /* 16 MiB payload + object header + size prefix, rounded: exact
     * power-of-two 16 MiB buffers (2048x2048 RGBA8 canvases) stay cacheable. */
    size_t slot_max = ((size_t)16u << 20) + pg;
    if ((uintptr_t)ptr > (uintptr_t)PION_LVM_OP_ALLOC_ZERO) {
        char *base = (char *)ptr - PION_LVM_PREFIX;
        size_t sz = *(size_t *)base;
        void *evict = base;
        size_t esz = sz;
        int cache = sz <= slot_max;
        /* Live -> cached under the lock the stats read both under. */
        if (cache) slab_pages_lock();
        atomic_fetch_sub_explicit(&g_lvm_live, (int64_t)sz, memory_order_relaxed);
        if (cache) {
            evict = g_lvm[PION_LVM_SLOTS - 1u].p;
            esz = g_lvm[PION_LVM_SLOTS - 1u].sz;
            memmove(&g_lvm[1], &g_lvm[0], (PION_LVM_SLOTS - 1u) * sizeof(g_lvm[0]));
            g_lvm[0].p = base;
            g_lvm[0].sz = sz;
            slab_pages_unlock();
        }
        if (evict) {
            if (munmap(evict, esz) == 0) {
                pion_heap_uncharge(esz);
#ifdef PION_PROF
                pion_prof_on_reserved_sub(esz);
#endif
            }
        }
        return NULL;
    }
    if (__builtin_expect(bytes == 0 || bytes > ~(pg - 1u) - PION_LVM_PREFIX, 0)) {
        return NULL;
    }
    size_t need = (bytes + PION_LVM_PREFIX + (pg - 1u)) & ~(pg - 1u);
    char *base = NULL;
    if (need <= slot_max) {
        size_t best_sz = need + (need >> 1) + 1u;
        slab_pages_lock();
        int best = -1;
        for (uint32_t i = 0; i < PION_LVM_SLOTS && g_lvm[i].p; i++) {
            size_t s = g_lvm[i].sz;
            if (s >= need && s < best_sz) {
                best_sz = s;
                best = (int)i;
            }
        }
        if (best >= 0) {
            /* Cached -> live under the lock. */
            atomic_fetch_add_explicit(&g_lvm_live, (int64_t)best_sz, memory_order_relaxed);
            base = (char *)g_lvm[best].p;
            memmove(&g_lvm[best], &g_lvm[best + 1],
                    (PION_LVM_SLOTS - 1u - (uint32_t)best) * sizeof(g_lvm[0]));
            g_lvm[PION_LVM_SLOTS - 1u].p = NULL;
        }
        slab_pages_unlock();
    }
    if (base) {
        if (ptr == PION_LVM_OP_ALLOC_ZERO) {
            memset(base + PION_LVM_PREFIX, 0, bytes);
        }
    } else {
        pion_heap_charge(need);
        void *p = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            pion_heap_uncharge(need);
            return NULL;
        }
        base = (char *)p;
        *(size_t *)base = need;
        atomic_fetch_add_explicit(&g_lvm_live, (int64_t)need, memory_order_relaxed);
#ifdef PION_PROF
        pion_prof_on_reserved_add(need);
#endif
    }
    return base + PION_LVM_PREFIX;
}
#define pion_large_vm_free(p) ((void)pion_large_vm_op((p), 0))
#endif

#ifdef PION_THP
/* Transparent huge pages for slab pages, opt-in per process: only `pionc`
 * calls this, from a constructor in runtime/pion_cli.c, before any slab page
 * exists. A short-lived compiler gains from fewer page faults, while a
 * long-lived service uses MADV_NOHUGEPAGE on default reservations to prevent
 * automatic promotion under transparent_hugepage=always and keep 4 KiB
 * pion_rt_trim() granularity. One slab region of up to 1 GiB
 * of address space (MAP_NORESERVE; halved down to 8 MiB until the kernel
 * accepts it) is mapped on 2 MiB boundaries, advised MADV_HUGEPAGE and handed
 * over under slab_pages_lock(); pion_slab_grow() carves pages from it
 * unchanged and maps its default reservations once it is used up. Nothing is
 * mapped under a finite RLIMIT_AS or unless vm.overcommit_memory reads 0 or 1
 * (mode 2 charges the whole region, again at each fork), and the region is
 * unmapped again when it cannot be trimmed or advised (a kernel without THP)
 * or a reservation is already being carved. */
PION_COLD PION_MINSIZE void pion_rt_enable_thp(void) {
    const size_t huge = (size_t)2u << 20;
    struct rlimit rl;
    if (getrlimit(RLIMIT_AS, &rl) != 0 || rl.rlim_cur != RLIM_INFINITY) return;
    static const char overcommit[] = "/proc/sys/vm/overcommit_memory";
    char oc = 0;
    int fd = open(overcommit, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (read(fd, &oc, 1) != 1) oc = 0;
    (void)close(fd);
    if (oc != '0' && oc != '1') return; /* strict or unknown: never assume room */
    for (size_t n = (size_t)1u << 30; n >= 4u * huge; n >>= 1) {
        char *base = mmap(NULL, n + huge, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (base == MAP_FAILED) continue;
        size_t prefix = (-(uintptr_t)base) & (huge - 1u);
        char *p = base + prefix;
        size_t tail = huge - prefix;
        if (prefix && munmap(base, prefix) != 0) {
            p = base;
            n += huge;
            goto fail_unmap;
        }
        if (munmap(p + n, tail) != 0) {
            n += tail;
            goto fail_unmap;
        }
        if (madvise(p, n, MADV_HUGEPAGE) != 0) goto fail_unmap;
        slab_pages_lock();
        int fresh = g_slab_vm.map_cur == g_slab_vm.map_end;
        if (fresh) {
            g_slab_vm.map_cur = p;
            g_slab_vm.map_end = p + n;
        }
        slab_pages_unlock();
        if (!fresh) goto fail_unmap;
#ifdef PION_PROF
        pion_prof_init(); /* idempotent: the accounting must not depend on constructor order */
        pion_prof_on_reserved_add(n);
#endif
        return;
fail_unmap:
        (void)munmap(p, n);
        return;
    }
}
#endif

/* Under slab_pages_lock(): maps a fresh page of cls owned by `owner`. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE PionSlabPage *pion_slab_map_page(uint32_t cls, PionSlabTLS *owner) {
    PionSlabPage *page;
    pion_heap_charge(PION_SLAB_CHUNK_BYTES);
#ifdef _WIN32
    page = VirtualAlloc(NULL, PION_SLAB_CHUNK_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!page) pion_oom();
#ifdef PION_PROF
    pion_prof_on_reserved_add(PION_SLAB_CHUNK_BYTES);
#endif
#else
    if (g_slab_vm.map_cur == g_slab_vm.map_end) {
        char *base = mmap(NULL, PION_SLAB_MAP_BYTES + PION_SLAB_CHUNK_BYTES,
                          PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) pion_oom();
        size_t prefix = (-(uintptr_t)base) & (PION_SLAB_CHUNK_BYTES - 1u);
        char *aligned = base + prefix;
        char *end = aligned + PION_SLAB_MAP_BYTES;
        if ((prefix && munmap(base, prefix)) ||
            munmap(end, PION_SLAB_CHUNK_BYTES - prefix)) {
            pion_oom();
        }
#ifdef MADV_NOHUGEPAGE
        (void)madvise(aligned, PION_SLAB_MAP_BYTES, MADV_NOHUGEPAGE);
#endif
        g_slab_vm.map_cur = aligned;
        g_slab_vm.map_end = end;
#ifdef PION_PROF
        pion_prof_on_reserved_add(PION_SLAB_MAP_BYTES);
#endif
    }
    page = (void *)g_slab_vm.map_cur;
    g_slab_vm.map_cur += PION_SLAB_CHUNK_BYTES;
#endif
    uint32_t size = pion_slab_sizes[cls];
    uint32_t offset = pion_slab_first(cls);
    page->free_cls = (uint16_t)(cls << 11);
    page->capacity = (PION_SLAB_CHUNK_BYTES - offset) / size;
    page->next = g_slab_vm.pages;
    g_slab_vm.pages = page;
    g_slab_vm.mapped_pages++;
    page->owner = owner;
    return page;
}

/* Bump page of s before the pop hook is armed (single-threaded programs that
 * never trim: no other thread, nothing to reclaim). */
static PION_COLD PION_MINSIZE PionSlabPage *pion_slab_grow(PionSlabTLS *s, uint32_t cls) {
    slab_pages_lock();
    PionSlabPage *page = pion_slab_map_page(cls, s);
    slab_pages_unlock();
    return page;
}

/* Under slab_pages_lock(): marks `page` dirty and lists it where its slots
 * can be handed out: on its owner's reclaim list, or as an orphan. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_list_page(PionSlabPage *page) {
    uintptr_t ow = (uintptr_t)page->owner | PION_SLAB_DIRTY;
    page->owner = (PionSlabTLS *)ow;
    PionSlabTLS *o = (PionSlabTLS *)(ow & PION_SLAB_OWNER_MASK);
    if (o) {
        if (!(ow & PION_SLAB_IN_RECLAIM)) {
            page->owner = (PionSlabTLS *)(ow | PION_SLAB_IN_RECLAIM);
            uint32_t cls = pion_page_cls(page);
            page->own_next = atomic_load_explicit(&o->reclaim[cls], memory_order_relaxed);
            atomic_store_explicit(&o->reclaim[cls], page, memory_order_relaxed);
        }
    } else if (!(page->advised_mask & PION_SLAB_ADVISING)) {
        pion_slab_list_advised(page);
    }
}

/* Under slab_pages_lock(): puts a chain of n free slots of one page, from
 * `first` to the slot at offset `tail`, back on the page's head and lists the
 * page for its owner. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_mount(void *first, uint32_t tail, uint32_t n) {
    PION_TEST_COUNT(pion_test_slab_segs);
    PionSlabPage *page = (void *)((uintptr_t)first & ~(uintptr_t)(PION_SLAB_CHUNK_BYTES - 1u));
    pion_slab_set_next((char *)page + tail, page->head);
    page->head = first;
    pion_page_add_free(page, n);
    pion_slab_list_page(page);
}

/* Free slots of one page, gathered without the lock. Lives in the first of
 * them, whose link it keeps, so gathering allocates nothing; `tail` is the
 * offset of the last slot of the chain in the page. Segments form a radix
 * tree on the page number: the low bits pick a root, each level below uses
 * the next bit. Two pages differ in one of the bits, so a page is at most
 * (address bits - 22) links from its root (26 with 48-bit addresses)
 * whatever the order of the frees. */
typedef struct PionSlabSeg {
    void *next;
    uint32_t tail;
    uint32_t n;
    struct PionSlabSeg *kid[2];
} PionSlabSeg;
_Static_assert(sizeof(PionSlabSeg) <= 32u, "a segment must fit in the smallest slot");
#ifndef PION_SLAB_SEG_ROOTS
#define PION_SLAB_SEG_ROOTS 64u
#endif
/* Only the roots whose bit is set in used are initialized: most calls hold
 * slots of a page or two, and neither clear nor scan the rest. */
typedef struct {
    uint64_t used;
    PionSlabSeg *root[PION_SLAB_SEG_ROOTS];
} PionSlabSegs;
/* Segments put back per slab_pages_lock() hold. */
#define PION_SLAB_SEG_YIELD 128u

/* Cuts the leading run of slots of one page off *list, which is not empty:
 * returns the offset of its last slot in the page, its length in *n. */
static PION_COLD PION_MINSIZE PION_SEC_TRIM uint32_t pion_slab_cut_run(void **list, uint32_t *n) {
    void *slot = *list, *last;
    uintptr_t addr = (uintptr_t)slot;
    *n = 0;
    do {
        last = slot;
        slot = pion_slab_get_next(slot);
        ++*n;
    } while (((uintptr_t)slot ^ addr) < PION_SLAB_CHUNK_BYTES);
    *list = slot;
    return (uint32_t)((uintptr_t)last & (PION_SLAB_CHUNK_BYTES - 1u));
}

/* Gathers a free list the caller exclusively owns into the segments of
 * `segs`, one per page. Needs no lock: it reads and writes only free slots
 * of that list, never a page header (another thread may own the page), and
 * no page of theirs can be unmapped or advised, since they are issued but
 * not counted in free_seen. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_gather(PionSlabSegs *segs, void *slot) {
    while (slot) {
        uintptr_t addr = (uintptr_t)slot;
        void *first = slot;
        uint32_t n, tail = pion_slab_cut_run(&slot, &n);
        uintptr_t bits = addr / PION_SLAB_CHUNK_BYTES;
        PionSlabSeg **link = &segs->root[bits % PION_SLAB_SEG_ROOTS], *seg;
        uint64_t bit = (uint64_t)1u << (bits % PION_SLAB_SEG_ROOTS);
        if (!(segs->used & bit)) *link = NULL;
        segs->used |= bit;
        bits /= PION_SLAB_SEG_ROOTS;
        while ((seg = *link) != NULL && ((uintptr_t)seg ^ addr) >= PION_SLAB_CHUNK_BYTES) {
            link = &seg->kid[bits & 1u];
            bits >>= 1;
        }
        if (seg) {
            /* The run goes in after the segment's own slot. */
            if (seg->tail == ((uintptr_t)seg & (PION_SLAB_CHUNK_BYTES - 1u))) seg->tail = tail;
            pion_slab_set_next((char *)first - (addr & (PION_SLAB_CHUNK_BYTES - 1u)) + tail, seg->next);
            seg->next = first;
            seg->n += n;
        } else {
            seg = first;
            seg->tail = tail;
            seg->n = n;
            seg->kid[0] = seg->kid[1] = NULL;
            *link = seg;
        }
    }
}

/* Whether every issued slot of s's bump page of cls is back on the page. s's
 * own thread asks, with or without slab_pages_lock() (see PionSlabPage). */
static inline int pion_slab_bump_idle(PionSlabTLS *s, uint32_t cls) {
    PionSlabPage *b = s->bump[cls];
#if defined(PION_MODEL_CHECK) && MC_MUTANT == 6
    return b && pion_page_free(b) == atomic_load_explicit(&b->issued, memory_order_relaxed);
#else
    return b && (__atomic_load_n(&b->free_cls, __ATOMIC_RELAXED) & 2047u) ==
                    atomic_load_explicit(&b->issued, memory_order_relaxed);
#endif
}

/* Under slab_pages_lock(), yielding it every PION_SLAB_SEG_YIELD segments:
 * puts the gathered segments back on their pages. A page may change owner
 * until its segment is mounted, so its owner is read only then. Then the
 * bump pages of s (if any) that are all free stop issuing, so a trim can
 * unmap them. */
static PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_splice(PionSlabSegs *segs, PionSlabTLS *s) {
    uint32_t n = 0;
    for (uint64_t used = segs->used; used; used &= used - 1u) {
        PionSlabSeg *seg = segs->root[__builtin_ctzll(used)];
        while (seg) {
            PionSlabSeg *kid = seg->kid[0];
            if (kid) { /* Rotate right: no stack, each link moves once. */
                seg->kid[0] = kid->kid[1];
                kid->kid[1] = seg;
                seg = kid;
                continue;
            }
            kid = seg->kid[1];
            pion_slab_mount(seg, seg->tail, seg->n);
            seg = kid;
            if (++n % PION_SLAB_SEG_YIELD == 0) slab_pages_yield();
        }
    }
    for (uint32_t cls = 0; s && cls < PION_SLAB_CLASSES; ++cls) {
        if (!pion_slab_bump_idle(s, cls)) continue;
        PionSlabPage *b = s->bump[cls];
        b->capacity = (uint16_t)pion_page_free(b); /* == issued */
        b->owner = (PionSlabTLS *)((uintptr_t)b->owner | PION_SLAB_DIRTY);
        s->bump[cls] = NULL;
    }
}

enum { PION_SLAB_FLUSH, PION_SLAB_EXIT, PION_SLAB_TRIM };
/* Puts every free slot s (if any) holds back on its page; s's lists are then
 * empty. Only the thread of s calls it, without the lock: slots are gathered
 * before the lock is taken (a trim also gathers the remote inbox, and a
 * thread exit leaves its bump pages issuing for adoption). Returns with the
 * lock held and the trim epoch plus one as read before any slot went back, or
 * 0 without having taken the lock when a flush has nothing to do. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM uint64_t pion_slab_put_back(PionSlabTLS *s, int why) {
    PionSlabSegs segs;
    segs.used = 0;
    int idle = why == PION_SLAB_FLUSH && !atomic_load_explicit(&s->trim_pending, memory_order_acquire);
    for (uint32_t cls = 0; cls < PION_SLAB_CLASSES; ++cls) {
        if (s) {
            void *loc = s->local_free[cls], *rem = s->remote_head[cls];
            s->local_free[cls] = NULL;
            s->remote_head[cls] = NULL;
            s->remote_count[cls] = 0;
            if (loc || rem || pion_slab_bump_idle(s, cls)) idle = 0;
            pion_slab_gather(&segs, loc);
            pion_slab_gather(&segs, rem);
        }
        if (why == PION_SLAB_TRIM) { /* The remote inbox: batches taken off it are the trim's own. */
            slab_pages_lock();
            void *batch = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed);
            atomic_store_explicit(&g_slab_vm.remote[cls], NULL, memory_order_relaxed);
            slab_pages_unlock();
            while (batch) {
                void *next = pion_slab_get_list_next(batch); /* gathering overwrites it */
                pion_slab_gather(&segs, batch);
                batch = next;
            }
        }
    }
    if (idle) return 0;
    slab_pages_lock();
    uint64_t ep = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed);
    pion_slab_splice(&segs, why == PION_SLAB_EXIT ? NULL : s);
    return ep + 1u;
}

/* Granule reclaim of slab pages (all under slab_pages_lock()). Slots are
 * at most 2 KiB and granules at least 4 KiB, so a slot touches at most two
 * granules: `span` is that bit pair. A slot is hidden while its span meets
 * advised_mask, so nothing ever writes to an advised granule until
 * pion_slab_unhide() hands its slots out again. */
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
#define PION_SLAB_MADV_FREE MADV_FREE_REUSABLE
#elif defined(__APPLE__) || (defined(__ANDROID__) && defined(MADV_FREE))
#define PION_SLAB_MADV_FREE MADV_FREE
#elif !defined(_WIN32)
#define PION_SLAB_MADV_FREE MADV_DONTNEED
#else
#define PION_SLAB_MADV_FREE 0
#endif
/* One call per run of adjacent granules of mask (at most 8 per page, mostly
 * one). Only Apple undoes a release (MADV_FREE_REUSE) before the granule is
 * written again. */
#ifdef PION_TEST_SCOPE_REAP_HOOK
/* Test-only: told of every range a trim hands back (PION_SLAB_MADV_FREE)
 * and how many times pion_slab_advise_page() scanned a page. */
extern void (*pion_test_vm_release_hook)(void *addr, size_t len);
extern size_t pion_test_slab_advise_scans;
#endif
/* madvise / MEM_RESET of one range. */
static PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_vm_release(void *addr, size_t len, int advice) {
#ifdef _WIN32
    (void)advice;
    (void)VirtualAlloc(addr, len, MEM_RESET, PAGE_READWRITE);
#elif defined(__ANDROID__) && defined(MADV_FREE)
    if (madvise(addr, len, advice) != 0) (void)madvise(addr, len, MADV_DONTNEED);
#else
    (void)madvise(addr, len, advice);
#endif
#ifdef PION_TEST_SCOPE_REAP_HOOK
    if (advice == PION_SLAB_MADV_FREE && pion_test_vm_release_hook) pion_test_vm_release_hook(addr, len);
#endif
}

#ifdef __APPLE__
PION_NOINLINE
#endif
static PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_madvise(PionSlabPage *page, uint32_t mask, int advice) {
    uint32_t sh = g_slab_vm.gran_shift;
    while (mask) {
        uint32_t lo = (uint32_t)__builtin_ctz(mask);
        /* mask < 2^16, so next = mask + (1u << lo) is never 0. */
        uint32_t next = mask + (1u << lo);
        uint32_t run = (uint32_t)__builtin_ctz(next) - lo;
        mask &= next;
        pion_vm_release((char *)page + ((size_t)lo << sh), (size_t)run << sh, advice);
    }
}

static PION_COLD_INLINE_CLANG uint32_t pion_slab_first_cold(uint32_t cls) {
    return pion_slab_first(cls);
}

static inline uint32_t pion_slab_span(uint32_t o, uint32_t size) {
    uint32_t sh = g_slab_vm.gran_shift;
    return (1u << (o >> sh)) | (1u << ((o + size - 1u) >> sh));
}

/* Under slab_pages_lock(), by pion_rt_trim(): for a page with newly staged
 * free slots on page->head, hides the free slots of every granule but
 * granule 0 (which holds the header) whose slots are all issued and free
 * (staged or already hidden; an unissued slot, which a bump cursor may write
 * without the lock, keeps its granules) and leaves only the visible free
 * slots on page->head. Returns the granules newly hidden, which the caller
 * releases after the lock, with PION_SLAB_ADVISING set on the page until
 * then (0: nothing new, the flag stays clear). Hidden slots stay counted in
 * free_seen, so the page is unmapped once its last live slot is freed. Every
 * bit of the mask covers at least one slot. */
/* Single caller (pion_slab_trim_run); keep PION_SEC_TRIM on GCC. */
#if defined(__clang__)
static PION_ALWAYS_INLINE uint32_t pion_slab_advise_page(PionSlabPage *page) {
#else
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM uint32_t pion_slab_advise_page(PionSlabPage *page) {
#endif
#ifdef PION_TEST_SCOPE_REAP_HOOK
    pion_test_slab_advise_scans++;
#endif
    static uint64_t bits[PION_SLAB_CHUNK_BYTES / 32u / 64u]; /* under slab_pages_lock() */
    memset(bits, 0, sizeof(bits));
    uint32_t size = pion_slab_sizes[pion_page_cls(page)];
    uint32_t lo = pion_slab_first_cold(pion_page_cls(page));
    uint32_t old = page->advised_mask, busy = 1u, cover = 0;
    /* One bit per 32 B unit: a slot's bit is that of its first unit. */
    for (char *p = page->head; p; p = pion_slab_get_next(p)) {
        uint32_t u = (uint32_t)(p - (char *)page) >> 5;
        bits[u >> 6] |= (uint64_t)1u << (u & 63u);
    }
    for (uint32_t i = 0; i < page->capacity; ++i, lo += size) {
        uint32_t span = pion_slab_span(lo, size);
        cover |= span;
        if (!(span & old) && !((bits[lo >> 11] >> ((lo >> 5) & 63u)) & 1u)) {
            busy |= span;
        }
    }
    /* Hidden slots count as free, so `old` is part of `mask`. */
    uint32_t mask = cover & ~busy;
    if (mask == old) return 0;
    void *keep = NULL;
    for (char *p = page->head, *n; p; p = n) {
        n = pion_slab_get_next(p);
        uint32_t o = (uint32_t)(p - (char *)page);
        if (!(pion_slab_span(o, size) & mask)) {
            pion_slab_set_next(p, keep);
            keep = p;
        }
    }
    page->head = keep;
    page->advised_mask = (uint16_t)(mask | PION_SLAB_ADVISING);
    return mask & ~old;
}

/* Under slab_pages_lock(): the hidden slots of an advised page go back on
 * its head (free_seen already counts them). */
/* Single caller (pion_slab_acquire_cold); GCC folds smaller inline, Clang keeps out of line. */
#if defined(__clang__)
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_unhide(PionSlabPage *page) {
#else
static PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_unhide(PionSlabPage *page) {
#endif
    uint32_t old = page->advised_mask;
    if (!old) return;
    uint32_t cls = pion_page_cls(page), size = pion_slab_sizes[cls];
    page->advised_mask = 0;
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
    pion_slab_madvise(page, old, MADV_FREE_REUSE);
#endif
    uint32_t o = pion_slab_first_cold(cls);
    void *head = page->head;
    for (uint32_t i = page->capacity; i; --i, o += size) {
        if (pion_slab_span(o, size) & old) {
            pion_slab_set_next((char *)page + o, head);
            head = (char *)page + o;
        }
    }
    page->head = head;
}

/* Under slab_pages_lock(): list a page for its owner or for adoption. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_list_advised(PionSlabPage *page) {
    uintptr_t ow = (uintptr_t)page->owner;
    if (ow & PION_SLAB_IN_LIST) return;
    page->owner = (PionSlabTLS *)(ow | PION_SLAB_IN_LIST);
    uint32_t cls = pion_page_cls(page);
    PionSlabTLS *o = (PionSlabTLS *)(ow & PION_SLAB_OWNER_MASK);
    if (o) {
        page->partial_next = o->advised[cls];
        o->advised[cls] = page;
    } else {
        page->own_next = g_slab_vm.orphan[cls];
        g_slab_vm.orphan[cls] = page;
    }
}

/* Page hook (armed by MT, a trim or a thread exit; called by the remote
 * pop hook under slab_pages_lock(), returns with it released): routes the
 * remote inbox of cls back to the pages, then hands out only pages of s: a
 * batch of at most 4 KiB (or PION_SLAB_REMOTE_BATCH slots) from its reclaim
 * list, or NULL with an issuing bump page of s in s->bump[cls] (adopting its
 * advised pages, then an orphan, then a due auto-trim, before mapping a
 * page). Programs that never go MT, trim or exit a thread strip it. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM PionHeader *pion_slab_acquire_cold(PionSlabTLS *s, uint32_t cls) {
    for (;;) {
        /* A remote batch (at most PION_SLAB_REMOTE_BATCH slots) that lies
         * only on pages of s is handed out as it is; any other goes back to
         * its pages. */
        for (void *in; (in = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed));) {
            atomic_store_explicit(&g_slab_vm.remote[cls], pion_slab_get_list_next(in), memory_order_relaxed);
            void *slot = in;
            while (slot) {
                uintptr_t addr = (uintptr_t)slot;
                if (pion_page_owner((PionSlabPage *)(addr & ~(uintptr_t)(PION_SLAB_CHUNK_BYTES - 1u))) != s) break;
                do {
                    slot = pion_slab_get_next(slot);
                } while (((uintptr_t)slot ^ addr) < PION_SLAB_CHUNK_BYTES);
            }
            if (!slot) {
                slab_pages_unlock();
                s->local_free[cls] = pion_slab_get_next(in);
                return (PionHeader *)in;
            }
            while (in) { /* Other threads wait for the lock: one mount per run, not per slot. */
                void *first = in;
                uint32_t n, tail = pion_slab_cut_run(&in, &n);
                pion_slab_mount(first, tail, n);
            }
        }
        PionSlabPage *p;
        while ((p = atomic_load_explicit(&s->reclaim[cls], memory_order_relaxed)) != NULL) {
            void *head = p->head;
            if (head) {
                static const uint8_t lim[PION_SLAB_CLASSES] = {
                    32, 32, 32, 32, 32, 32, 32, 32, 32, 25, 21, 16, 12, 10, 8, 4, 4, 4
                };
                uint32_t limit = lim[cls];
                void *tail = head;
                uint32_t n = 1u;
                for (; n < limit && pion_slab_get_next(tail); ++n) tail = pion_slab_get_next(tail);
                p->head = pion_slab_get_next(tail);
                pion_slab_set_next(tail, NULL);
                pion_page_add_free(p, 0u - n);
            }
            if (!p->head) {
                atomic_store_explicit(&s->reclaim[cls], p->own_next, memory_order_relaxed);
                pion_page_clr_flag(p, PION_SLAB_IN_RECLAIM);
            }
            if (head) {
                slab_pages_unlock();
                s->local_free[cls] = pion_slab_get_next(head);
                return (PionHeader *)head;
            }
        }
        PionSlabPage *b = s->bump[cls];
        if (b && pion_page_owner(b) != s) s->bump[cls] = b = NULL;
        if (b) break;
        p = NULL;
        /* Cheapest refill first: the page with the fewest advised granules
         * (no popcount builtin: it would pull in a software popcount).
         * Dead pages carry PION_SLAB_ADVISING until Phase B scrubs them. */
        PionSlabPage **best = NULL;
        uint32_t best_n = 16u;
        for (PionSlabPage **link = &s->advised[cls]; *link; link = &(*link)->partial_next) {
            PionSlabPage *q = *link;
            if (q->advised_mask & PION_SLAB_ADVISING) continue;
            uint32_t n = 0;
            for (uint32_t m = q->advised_mask; m; m &= m - 1u) ++n;
            if (n < best_n) {
                best_n = n;
                best = link;
            }
        }
        if (best) {
            p = *best;
            *best = p->partial_next;
        } else {
            for (PionSlabPage **link = &g_slab_vm.orphan[cls]; *link; link = &(*link)->own_next) {
                PionSlabPage *q = *link;
                if (q->advised_mask & PION_SLAB_ADVISING) continue;
                *link = q->own_next;
                pion_page_set_owner(q, s);
                if (atomic_load_explicit(&q->issued, memory_order_relaxed) < q->capacity) s->bump[cls] = q;
                p = q;
                break;
            }
        }
        if (p) {
            pion_page_clr_flag(p, PION_SLAB_IN_LIST);
            pion_slab_unhide(p);
            if (p->head) pion_slab_list_page(p);
            continue;
        }
        size_t threshold = g_slab_vm.auto_trim_at ? g_slab_vm.auto_trim_at : PION_SLAB_AUTO_TRIM_MIN;
        /* Only when no trim runs (trim lock before slab lock: try it here). */
        if (__builtin_expect(g_slab_vm.mapped_pages >= threshold, 0)) {
            slab_pages_unlock();
            int ran = pion_slab_trim_run(s, 0);
            slab_pages_lock();
            if (ran) continue;
        }
        s->bump[cls] = pion_slab_map_page(cls, s);
        break;
    }
    slab_pages_unlock();
    return NULL;
}

/* Remote pop hook (armed by MT, a freeze or a trim). Without the page hook
 * (a single-threaded program that froze an object but never trims) every
 * page is the main thread's, so a pending remote batch is handed out whole;
 * anything else goes through the page hook. */
static PION_NOINLINE PION_COLD PION_MINSIZE PionHeader *pion_slab_pop_remote_cold(PionSlabTLS *s, uint32_t cls) {
    if (__builtin_expect(
            atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed) == NULL &&
            atomic_load_explicit(&s->reclaim[cls], memory_order_relaxed) == NULL &&
            s->bump[cls] != NULL, 1)) {
        return NULL;
    }
    slab_pages_lock();
    PionSlabRemotePopFn fn = atomic_load_explicit(&g_slab_vm.acquire_fn, memory_order_acquire);
    if (fn) return fn(s, cls);
    void *in = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed);
    if (in) atomic_store_explicit(&g_slab_vm.remote[cls], pion_slab_get_list_next(in), memory_order_relaxed);
    slab_pages_unlock();
    if (in) s->local_free[cls] = pion_slab_get_next(in);
    return (PionHeader *)in;
}

#else

static PION_NOINLINE PION_COLD PION_MINSIZE PionHeader *pion_slab_pop_remote_cold(PionSlabTLS *s, uint32_t cls) {
    if (__builtin_expect(
            atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed) == NULL, 1)) {
        return NULL;
    }
    slab_pages_lock();
    void *remote = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed);
    if (remote) {
        uint32_t limit = 4096u / pion_slab_sizes[cls];
        if (limit > PION_SLAB_REMOTE_BATCH) limit = PION_SLAB_REMOTE_BATCH;
        if (limit < 4u) limit = 4u;
        void *list_next = pion_slab_get_list_next(remote);
        void *tail = remote;
        for (uint32_t n = 1u; n < limit && tail; ++n) {
            tail = pion_slab_get_next(tail);
        }
        if (tail) {
            void *rest = pion_slab_get_next(tail);
            if (rest) {
                pion_slab_set_next(tail, NULL);
                pion_slab_set_list_next(rest, list_next);
                list_next = rest;
            }
        }
        atomic_store_explicit(&g_slab_vm.remote[cls], list_next, memory_order_relaxed);
    }
    slab_pages_unlock();
    if (remote) {
        s->local_free[cls] = pion_slab_get_next(remote);
    }
    return (PionHeader *)remote;
}

static PION_ALWAYS_INLINE void pion_slab_publish_remote_locked(uint32_t cls, void *head) {
    atomic_store_explicit(&g_slab_vm.remote_pop_fn, pion_slab_pop_remote_cold, memory_order_release);
    atomic_store_explicit(&g_slab_vm.remote[cls], head, memory_order_relaxed);
}
#endif /* PION_SLAB_VM */

#ifdef PION_SLAB_VM
/* Lets allocations reach the slots that lie on pages. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_arm(void) {
    atomic_store_explicit(&g_slab_vm.remote_pop_fn, pion_slab_pop_remote_cold, memory_order_release);
    atomic_store_explicit(&g_slab_vm.acquire_fn, pion_slab_acquire_cold, memory_order_release);
}
#endif

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM void pion_slab_clear_med(PionSlabTLS *s) {
    for (uint32_t mcls = 0; mcls < PION_MED_CLASSES; mcls++) {
        void *mcur = s->med_free[mcls];
        s->med_free[mcls] = NULL;
        atomic_store_explicit(&s->med_count[mcls], 0u, memory_order_relaxed);
        while (mcur) {
            void *mnxt = pion_slab_get_next(mcur);
#ifdef PION_PROF
            pion_prof_on_reserved_sub((size_t)PION_MED_BASE_BYTES << mcls);
#endif
            pion_rt_free(mcur);
            pion_heap_uncharge((size_t)PION_MED_BASE_BYTES << mcls);
            mcur = mnxt;
        }
    }
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM PionSlabTLS *pion_slab_flush_tls_cold(PionSlabTLS *s) {
    pion_slab_clear_med(s);
#ifdef PION_SLAB_VM
    /* Free slots go back to s's own pages; nothing enters a shared pool.
     * Nothing to do, and no lock, when s caches no free slot, no bump page of
     * s can retire and no trim waits for this thread (one lock hold advances
     * trim_epoch and sets trim_pending, so seen_trim_epoch is current). The
     * hooks only let owners reach slots put back on pages: a call that puts
     * none back leaves them to whoever did. */
    uint64_t ep = pion_slab_put_back(s, PION_SLAB_FLUSH);
    if (!ep) return s;
    pion_slab_arm();
    /* A trim that ended before the slots went back is answered; one that
     * ended while the lock was yielded leaves trim_pending for the next
     * flush. */
    if (atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed) == ep - 1u) {
        s->seen_trim_epoch = ep - 1u;
        atomic_store_explicit(&s->trim_pending, 0u, memory_order_relaxed);
    }
#else
    slab_pages_lock();
    for (uint32_t cls = 0; cls < PION_SLAB_CLASSES; ++cls) {
        void *loc = s->local_free[cls];
        void *rem = s->remote_head[cls];
        if (loc || rem) {
            s->local_free[cls] = NULL;
            s->remote_head[cls] = NULL;
            s->remote_count[cls] = 0;
            void *head = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed);
            for (int k = 0; k < 2; k++) {
                void *h = k ? rem : loc;
                if (h) {
                    pion_slab_set_list_next(h, head);
                    head = h;
                }
            }
            pion_slab_publish_remote_locked(cls, head);
        }
    }
#endif
#ifndef PION_SLAB_VM
    s->seen_trim_epoch = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed);
    atomic_store_explicit(&s->trim_pending, 0u, memory_order_relaxed);
#endif
    slab_pages_unlock();
    return s;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM PionSlabTLS *pion_slab_maybe_flush_cold(void) {
    PionSlabTLS *s = pion_slab_cur_mt();
    if (s) {
        uint64_t ep = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_acquire);
        if (__builtin_expect(s->seen_trim_epoch != ep ||
                             atomic_load_explicit(&s->trim_pending, memory_order_acquire) != 0u, 0)) {
            return pion_slab_flush_tls_cold(s);
        }
    }
    return s;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE PionSlabTLS *pion_slab_cur_checked(void) {
    if (__builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)) {
        return &g_main_slab;
    }
    atomic_thread_fence(memory_order_acquire);
    PionSlabFlushFn fn = atomic_load_explicit(&g_slab_vm.trim_flush_fn, memory_order_acquire);
    if (__builtin_expect(fn != NULL, 0)) {
        return fn();
    }
    return pion_slab_cur_mt();
}

/* Unified MT worker TLS lifecycle helper (100% dead-stripped in ST programs):
 *   s == NULL : allocate, initialize, link into g_slab_vm.tls_head, attach TLS
 *   s != NULL : flush/reclaim s on thread exit, unlink and free if not g_main_slab */
static PION_NOINLINE PION_COLD PION_MINSIZE PionSlabTLS *pion_slab_tls_op_cold(PionSlabTLS *s) {
    if (s) {
        pion_slab_clear_med(s);
#ifdef PION_SLAB_VM
        (void)pion_slab_put_back(s, PION_SLAB_EXIT);
        atomic_store_explicit(&g_slab_vm.acquire_fn, pion_slab_acquire_cold, memory_order_release);
        /* Drop every page reference (bump, reclaim, advised); unissued slots
         * stay for adoption. */
        memset((char *)s + offsetof(PionSlabTLS, bump), 0, sizeof(*s) - offsetof(PionSlabTLS, bump));
        /* Orphan every page of s before s is freed, so no page points at a
         * dead thread, and list it for adoption if it has free, hidden or
         * unissued slots (the next trim unmaps it if it is all free, so live
         * counts and mapped pages only move together under trim). */
        for (PionSlabPage *p = g_slab_vm.pages; p; p = p->next) {
            if (pion_page_owner(p) != s) continue;
            p->owner = (PionSlabTLS *)((uintptr_t)p->owner & PION_SLAB_DIRTY);
            /* A page a trim is advising is listed by that trim. */
            if (p->advised_mask & PION_SLAB_ADVISING) continue;
            if (p->head || p->advised_mask ||
                atomic_load_explicit(&p->issued, memory_order_relaxed) < p->capacity) {
                pion_slab_list_advised(p);
            }
        }
#else
        slab_pages_lock();
        for (uint32_t cls = 0; cls < PION_SLAB_CLASSES; ++cls) {
            void *loc = s->local_free[cls];
            void *rem = s->remote_head[cls];
            void *head = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed);
            for (int k = 0; k < 2; k++) {
                void *h = k ? rem : loc;
                if (h) {
                    pion_slab_set_list_next(h, head);
                    head = h;
                }
            }
            if (head) {
                pion_slab_publish_remote_locked(cls, head);
            }
        }
#endif
        if (s != &g_main_slab) {
            PionSlabTLS *next = s->tls_next;
            PionSlabTLS **pprev = s->tls_pprev;
            *pprev = next;
            if (next) next->tls_pprev = pprev;
            slab_pages_unlock();
            pion_rt_free(s);
            return NULL;
        }
#ifndef PION_SLAB_VM
        memset(s, 0, offsetof(PionSlabTLS, med_free));
        s->chunk_cur = NULL;
        s->chunk_end = NULL;
#endif
        s->seen_trim_epoch = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed);
        atomic_store_explicit(&s->trim_pending, 0u, memory_order_relaxed);
        slab_pages_unlock();
        return NULL;
    }
    s = (PionSlabTLS *)PION_RT_CALLOC(1, sizeof(PionSlabTLS));
    if (__builtin_expect(!s, 0)) {
        pion_oom();
    }
    slab_pages_lock();
    PionSlabTLS **headp = &g_slab_vm.tls_head;
    PionSlabTLS *head = *headp;
    s->seen_trim_epoch = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed);
    s->tls_next = head;
    s->tls_pprev = headp;
    *headp = s;
    if (head) head->tls_pprev = &s->tls_next;
    slab_pages_unlock();
    PionThreadTLS *tls = pion_tls_mt();
    tls->slab = s;
    tls->ed->slab = s;
    return s;
}

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE PionHeader *pion_slab_alloc_slow(PionSlabTLS *s, uint32_t cls) {
    if (__builtin_expect(!s, 0)) {
        atomic_thread_fence(memory_order_acquire);
        s = atomic_load_explicit(&g_slab_vm.tls_op_fn, memory_order_relaxed)(NULL);
    } else {
        (void)pion_slab_cur_checked();
    }
#ifndef PION_SLAB_VM
    /* Keep the defensive pop for the non-VM fallback. VM callers arrive
     * with an empty freelist or a newly initialized pool. */
    if (__builtin_expect(s->local_free[cls] != NULL, 0)) {
        void *slot = s->local_free[cls];
        s->local_free[cls] = pion_slab_get_next(slot);
        return (PionHeader *)slot;
    }
#endif
    /* Pop at most PION_SLAB_REMOTE_BATCH slots from g_slab_vm.remote[cls] via
     * lazy hook so single-threaded programs dead-strip the split-pop path. */
    PionSlabRemotePopFn pop_fn = atomic_load_explicit(&g_slab_vm.remote_pop_fn, memory_order_acquire);
    if (__builtin_expect(pop_fn != NULL, 0)) {
        PionHeader *remote = pop_fn(s, cls);
        if (remote) return remote;
    }
#ifdef PION_SLAB_VM
    PionSlabPage *page = s->bump[cls];
    if (!page) {
        page = pion_slab_grow(s, cls);
    }
    uint32_t size = pion_slab_sizes[cls];
    uint16_t issued = atomic_load_explicit(&page->issued, memory_order_relaxed);
    char *slot = (char *)page + pion_slab_first(cls) + issued * size;
    /* Match the OS hardware page size (16 KiB on Apple Silicon, 4 KiB elsewhere).
     * The aligned 64 KiB slab ends on a page boundary, so fitting the current
     * page also bounds batch <= capacity - issued (even on reused partial pages,
     * where issued < capacity and unissued slots remain virgin zero-filled).
     * Issue a straddler alone; the last slot's link is already zero. */
#if defined(__APPLE__) && defined(__aarch64__)
    const uint32_t refill_bytes = 16384u;
#else
    const uint32_t refill_bytes = 4096u;
#endif
    uint32_t batch = (refill_bytes - ((uint32_t)(uintptr_t)slot & (refill_bytes - 1u))) / size;
    if (batch <= 1) {
        batch = 1;
    } else {
        char *cur = slot + size;
        s->local_free[cls] = cur;
        for (uint32_t i = 2; i < batch; ++i, cur += size)
            pion_slab_set_next(cur, cur + size);
    }
    issued = (uint16_t)(issued + batch);
    atomic_store_explicit(&page->issued, issued, memory_order_relaxed);
#if !defined(PION_MODEL_CHECK) || MC_MUTANT != 5
    s->bump[cls] = issued == page->capacity ? NULL : page;
#endif
    return (PionHeader *)slot;
#else
    uint32_t slot_sz = pion_slab_sizes[cls];
    if (__builtin_expect((uintptr_t)s->chunk_end - (uintptr_t)s->chunk_cur < slot_sz, 0)) {
        char *chunk = (char *)pion_heap_alloc(PION_SLAB_CHUNK_BYTES, 0);
#ifdef PION_PROF
        pion_prof_on_reserved_add(PION_SLAB_CHUNK_BYTES);
#endif
        s->chunk_cur = chunk;
        s->chunk_end = chunk + PION_SLAB_CHUNK_BYTES;
    }
    PionHeader *hdr = (PionHeader *)s->chunk_cur;
    s->chunk_cur += slot_sz;
    return hdr;
#endif
}

static PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE PION_SEC_BASE void pion_slab_free_remote(void *ptr, uint32_t cls) {
    PionSlabTLS *s = pion_slab_cur_checked();
    if (__builtin_expect(s != NULL, 1)) {
        pion_slab_set_next(ptr, s->remote_head[cls]);
        s->remote_head[cls] = ptr;
        if (++s->remote_count[cls] < PION_SLAB_REMOTE_BATCH) return;
        s->remote_head[cls] = NULL;
        s->remote_count[cls] = 0;
    } else {
        pion_slab_set_next(ptr, NULL);
    }
    slab_pages_lock();
    pion_slab_set_list_next(ptr, atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed));
    atomic_store_explicit(&g_slab_vm.remote[cls], ptr, memory_order_relaxed);
    slab_pages_unlock();
}

static PION_COLD PION_MINSIZE void *pion_med_alloc(uint32_t mcls) {
    PionSlabTLS *s = pion_slab_cur_checked();
    void *mp;
    if (__builtin_expect(s != NULL && s->med_free[mcls] != NULL, 1)) {
        mp = s->med_free[mcls];
        s->med_free[mcls] = pion_slab_get_next(mp);
        uint8_t cnt = atomic_load_explicit(&s->med_count[mcls], memory_order_relaxed);
        atomic_store_explicit(&s->med_count[mcls], (uint8_t)(cnt - 1u), memory_order_relaxed);
    } else {
        size_t sz = (size_t)PION_MED_BASE_BYTES << mcls;
        mp = pion_heap_alloc(sz, 0);
#ifdef PION_PROF
        pion_prof_on_reserved_add(sz);
#endif
    }
    atomic_fetch_add_explicit(&g_med_live, PION_LIVE_BIG_ONE + ((uint64_t)1 << mcls), memory_order_relaxed);
    return mp;
}

static PION_COLD PION_MINSIZE void pion_med_free(void *ptr, uint32_t mcls, int is_frozen) {
    atomic_fetch_sub_explicit(&g_med_live, PION_LIVE_BIG_ONE + ((uint64_t)1 << mcls), memory_order_relaxed);
    if (__builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed) || !is_frozen, 1)) {
        PionSlabTLS *s = pion_slab_cur_checked();
        /* Reuse the 16-slot tier for 32 KiB (512 KiB, matching 128K/256K): 0 branch cost, +0 B (ST med cap 1856 -> 2240 KiB); pion_rt_trim drains it. */
        uint8_t max_c = (mcls < 4u) ? 16u : ((mcls < 6u) ? 4u : 2u);
        if (__builtin_expect(s != NULL, 1)) {
            uint8_t cnt = atomic_load_explicit(&s->med_count[mcls], memory_order_relaxed);
            if (__builtin_expect(cnt < max_c, 1)) {
                pion_slab_set_next(ptr, s->med_free[mcls]);
                s->med_free[mcls] = ptr;
                atomic_store_explicit(&s->med_count[mcls], (uint8_t)(cnt + 1u), memory_order_relaxed);
                return;
            }
        }
    }
#ifdef PION_PROF
    pion_prof_on_reserved_sub((size_t)PION_MED_BASE_BYTES << mcls);
#endif
    pion_rt_free(ptr);
    pion_heap_uncharge((size_t)PION_MED_BASE_BYTES << mcls);
}

#else /* !PION_USE_SLAB */
static PionThreadTLS g_main_tls;
#endif /* PION_USE_SLAB */

#if PION_USE_SLAB && defined(PION_SLAB_VM)
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM uint32_t pion_slab_scrub_list(
    PionSlabPage **link, uint32_t next_off) {
    uint32_t n = 0;
    for (PionSlabPage *cur; (cur = __atomic_load_n(link, __ATOMIC_RELAXED));) {
        PionSlabPage **nxp = (PionSlabPage **)((char *)cur + next_off);
        n++;
        if (!cur->capacity) __atomic_store_n(link, *nxp, __ATOMIC_RELAXED);
        else link = nxp;
    }
    return n;
}

/* The trim itself (s: the caller's slab or NULL), under g_slab_vm.trim_lock:
 * waits for it when `wait`, else returns 0 at once if another trim runs (an
 * automatic trim; 1 when it trimmed).
 * Walks g_slab_vm.pages in chunks (<=256 pages or <=16 newly advised pages per
 * slab_pages_lock() hold), releasing newly hidden granules outside the lock.
 * Clean pages (without PION_SLAB_DIRTY) skip pion_slab_advise_page(). Dead
 * pages (capacity == 0) are unlinked from g_slab_vm.pages immediately, scrubbed
 * from orphan/reclaim/advised lists in Phase B, and unmapped outside the lock
 * in Phase D along with drained g_lvm[] entries. */
static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_TRIM int pion_slab_trim_run(PionSlabTLS *s, int wait) {
#ifdef _WIN32
    if (!wait) {
        if (!TryAcquireSRWLockExclusive(&g_slab_vm.trim_lock)) return 0;
    } else {
        AcquireSRWLockExclusive(&g_slab_vm.trim_lock);
    }
#else
    if ((wait ? pthread_mutex_lock : pthread_mutex_trylock)(&g_slab_vm.trim_lock)) return 0;
#endif
    atomic_store_explicit(&g_slab_vm.trim_flush_fn, pion_slab_maybe_flush_cold, memory_order_release);
    pion_slab_arm();
    PionSlabPage *unmap_head = NULL;
#if defined(__clang__)
    static size_t live[PION_SLAB_CLASSES]; /* live, adv_batch: under trim_lock, which a nested trim cannot take */
#else
    size_t live[PION_SLAB_CLASSES];
#endif
    memset(live, 0, sizeof(live));
    /* Slice 0: put the caller's own lists and the remote inbox back on their
     * pages without clearing reclaim/advised/orphan lists or
     * g_slab_trim_live. */
    (void)pion_slab_put_back(s, PION_SLAB_TRIM);
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uint32_t os_pg = (uint32_t)si.dwPageSize;
#else
    long os_pg = sysconf(_SC_PAGESIZE);
#endif
    uint32_t sh = (uint32_t)__builtin_ctzl((unsigned long)os_pg | 65536u);
    if (sh < 12u) sh = 12u;
    if (!os_pg || (os_pg & (os_pg - 1))) sh = 16u; /* not a power of two: no granule release */
    g_slab_vm.gran_shift = (uint8_t)sh;
    /* Chunked walk over g_slab_vm.pages. Only trim_run unlinks pages (under
     * trim_lock), and new pages are always prepended at head. */
    PionSlabPage **link = &g_slab_vm.pages, *cur, *first_kept = NULL;
    while ((cur = *link) != NULL) {
        uint32_t scanned = 256u, adv_n = 0;
#if defined(__clang__)
        static PionSlabPage *adv_batch[16];
#else
        PionSlabPage *adv_batch[16];
#endif
        while ((cur = *link) != NULL && scanned-- && adv_n < 16u) {
            uint32_t cls = pion_page_cls(cur);
            uint32_t issued = atomic_load_explicit(&cur->issued, memory_order_relaxed);
            uint32_t nfree = pion_page_free(cur);
            if (!pion_page_owner(cur) && nfree == issued) cur->capacity = (uint16_t)issued;
            if (nfree == cur->capacity) {
                *link = cur->next;
                g_slab_vm.mapped_pages--;
                cur->head = NULL;
                cur->capacity = 0;
                cur->advised_mask = PION_SLAB_ADVISING;
                /* Preserve own_next/partial_next until Phase B scrubs dead
                 * pages; head-insert reverses descending order to ascending. */
                cur->next = unmap_head;
                unmap_head = cur;
                continue;
            }
            if (!first_kept) first_kept = cur;
            if (issued > nfree) live[cls] += issued - nfree;
            if (pion_page_flags(cur) & PION_SLAB_DIRTY) {
                pion_page_clr_flag(cur, PION_SLAB_DIRTY);
                if (cur->head && pion_slab_advise_page(cur)) adv_batch[adv_n++] = cur;
            }
            link = &cur->next;
        }
        if (adv_n) {
            slab_pages_unlock();
            for (uint32_t i = 0; i < adv_n; ++i)
                pion_slab_madvise(adv_batch[i], adv_batch[i]->advised_mask & ~PION_SLAB_ADVISING, PION_SLAB_MADV_FREE);
            slab_pages_lock();
            while (adv_n--) {
                PionSlabPage *p = adv_batch[adv_n];
                p->advised_mask &= (uint16_t)~PION_SLAB_ADVISING;
                pion_slab_list_advised(p);
            }
        } else if (cur) {
            slab_pages_yield();
        }
        if (!cur) break;
        if (link == &g_slab_vm.pages)
            while (*link && *link != cur) link = &(*link)->next;
    }
    /* Phase B: scrub dead-page pointers (capacity == 0) before unmapping.
     * Never hold a PionSlabTLS* across unlock/lock. */
    if (unmap_head) {
        uint32_t visited = 0;
        for (uint32_t cls = 0; cls < PION_SLAB_CLASSES; ++cls) {
            visited += pion_slab_scrub_list(
                &g_slab_vm.orphan[cls], offsetof(PionSlabPage, own_next));
            for (PionSlabTLS *t = g_slab_vm.tls_head;; t = t->tls_next) {
                PionSlabTLS *u = t ? t : &g_main_slab;
                visited += pion_slab_scrub_list(
                    (PionSlabPage **)&u->reclaim[cls], offsetof(PionSlabPage, own_next));
                visited += pion_slab_scrub_list(
                    &u->advised[cls], offsetof(PionSlabPage, partial_next));
                if (!t) break;
            }
            if (visited >= 256u) {
                visited = 0;
                slab_pages_yield();
            }
        }
    }
    /* Phase C: count pages mapped during Phase A, publish live counts, drain
     * cached large blocks, notify threads. */
    for (PionSlabPage *p = g_slab_vm.pages; p != first_kept; p = p->next) {
        uint32_t issued = atomic_load_explicit(&p->issued, memory_order_relaxed);
        uint32_t nfree = pion_page_free(p);
        if (issued > nfree) live[pion_page_cls(p)] += issued - nfree;
    }
    memcpy(g_slab_trim_live, live, sizeof(live));
#ifdef PION_LARGE_VM
    for (uint32_t i = 0; i < PION_LVM_SLOTS && g_lvm[i].p; i++) {
        PionSlabPage *b = g_lvm[i].p;
        b->next = unmap_head;
        b->partial_next = (PionSlabPage *)(uintptr_t)g_lvm[i].sz;
        b->capacity = 1;
        unmap_head = b;
        g_lvm[i].p = NULL;
    }
#endif
    size_t mp = g_slab_vm.mapped_pages;
    size_t next_at = (mp > SIZE_MAX / 2u) ? SIZE_MAX : (mp << 1);
    if (next_at < PION_SLAB_AUTO_TRIM_MIN) next_at = PION_SLAB_AUTO_TRIM_MIN;
    g_slab_vm.auto_trim_at = next_at;
    uint64_t new_ep = atomic_fetch_add_explicit(&g_slab_vm.trim_epoch, 1u, memory_order_acq_rel) + 1u;
    for (PionSlabTLS *t = g_slab_vm.tls_head;; t = t->tls_next) {
        PionSlabTLS *u = t ? t : &g_main_slab;
        atomic_store_explicit(&u->trim_pending, 1u, memory_order_release); /* s: cleared below */
        if (!t) break;
    }
    if (s) {
        s->seen_trim_epoch = new_ep;
        atomic_store_explicit(&s->trim_pending, 0u, memory_order_relaxed);
    }
    slab_pages_unlock();

    /* Phase D: unmap dead pages (coalesced ascending runs) and large blocks. */
    while (unmap_head) {
        PionSlabPage *first = unmap_head, *next = first->next;
#ifdef PION_LARGE_VM
        size_t bytes = first->capacity ? (size_t)(uintptr_t)first->partial_next : PION_SLAB_CHUNK_BYTES;
#else
        size_t bytes = PION_SLAB_CHUNK_BYTES;
#endif
#ifndef _WIN32
        while (!first->capacity && next && !next->capacity &&
               (uintptr_t)first + bytes == (uintptr_t)next) {
            next = next->next;
            bytes += PION_SLAB_CHUNK_BYTES;
        }
#endif
        unmap_head = next;
#ifdef _WIN32
        if (!VirtualFree(first, 0, MEM_RELEASE)) {
#else
        if (munmap(first, bytes) != 0) {
#endif
            pion_vm_release(first, bytes, PION_SLAB_MADV_FREE);
            continue;
        }
        pion_heap_uncharge(bytes);
#ifdef PION_PROF
        pion_prof_on_reserved_sub(bytes);
#endif
    }
#ifdef _WIN32
    ReleaseSRWLockExclusive(&g_slab_vm.trim_lock);
#else
    pthread_mutex_unlock(&g_slab_vm.trim_lock);
#endif
    if (s) pion_slab_clear_med(s);
    return 1;
}
#endif

PION_NOINLINE PION_COLD PION_MINSIZE void pion_rt_trim(void) {
#if PION_USE_SLAB
    PionSlabTLS *s = pion_slab_cur();
#ifdef PION_SLAB_VM
    (void)pion_slab_trim_run(s, 1);
#else
    atomic_store_explicit(&g_slab_vm.trim_flush_fn, pion_slab_maybe_flush_cold, memory_order_release);
    atomic_store_explicit(&g_slab_vm.remote_pop_fn, pion_slab_pop_remote_cold, memory_order_release);
    slab_pages_lock();
    (void)atomic_fetch_add_explicit(&g_slab_vm.trim_epoch, 1u, memory_order_acq_rel);
    for (PionSlabTLS *t = g_slab_vm.tls_head; t; t = t->tls_next) {
        if (t != s) {
            atomic_store_explicit(&t->trim_pending, 1u, memory_order_release);
        }
    }
    if (s != &g_main_slab) {
        atomic_store_explicit(&g_main_slab.trim_pending, 1u, memory_order_release);
    }
    slab_pages_unlock();
    if (s) {
        (void)pion_slab_flush_tls_cold(s);
    }
#endif
#endif
}

PION_NOINLINE PION_COLD PION_MINSIZE void pion_rt_trim_thread(void) {
#if PION_USE_SLAB
    PionSlabTLS *s = pion_slab_cur();
    if (!s) return;
#ifndef PION_SLAB_VM
    uint64_t ep = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_acquire);
    if (__builtin_expect(s->seen_trim_epoch == ep &&
                         atomic_load_explicit(&s->trim_pending, memory_order_acquire) == 0u, 1)) {
        return;
    }
#endif
    /* VM: an idle boundary, flushed every time: this thread's free slots go
     * back to its pages (an all-free bump page stops issuing) so the next
     * trim can unmap the pages it emptied. */
    (void)pion_slab_flush_tls_cold(s);
#endif
}

#if PION_USE_SLAB && defined(PION_SLAB_VM)
/* Under slab_pages_lock(): per size class, 5 slots (the
 * pion_rt_allocator_slab_classes layout) of class bytes, mapped pages, bytes
 * of granules handed back to the kernel, live objects and live bytes, then a
 * 17th row of their totals. Live: as counted by the last pion_rt_trim(), or
 * issued minus hidden slots before the first one. The rows stay valid until
 * the lock is released. */
static int64_t g_slab_scan[(PION_SLAB_CLASSES + 1u) * 5u];
static PION_NOINLINE PION_COLD PION_MINSIZE void pion_slab_class_scan(void) {
    int64_t *acc = g_slab_scan;
    int trimmed = atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed) != 0;
    memset(acc, 0, sizeof(g_slab_scan));
    for (PionSlabPage *p = g_slab_vm.pages; p; p = p->next) {
        int64_t *a = acc + pion_page_cls(p) * 5u;
        uint32_t issued = atomic_load_explicit(&p->issued, memory_order_relaxed);
        a[1]++;
        a[2] += (int64_t)__builtin_popcount(p->advised_mask & ~PION_SLAB_ADVISING) << g_slab_vm.gran_shift;
        a[4] += p->capacity;
        if (!trimmed && issued > pion_page_free(p)) a[3] += issued - pion_page_free(p);
    }
    for (uint32_t cls = 0; cls < PION_SLAB_CLASSES; ++cls) {
        int64_t *a = acc + cls * 5u;
        if (trimmed) {
            int64_t lv = (int64_t)g_slab_trim_live[cls];
            a[3] = lv < a[4] ? lv : a[4];
        }
        a[0] = pion_slab_sizes[cls];
        a[4] = a[3] * a[0];
        for (uint32_t k = 1; k < 5u; ++k) acc[PION_SLAB_CLASSES * 5u + k] += a[k];
    }
}
#endif

PION_NOINLINE PION_COLD PION_MINSIZE int32_t pion_rt_allocator_slab_classes(int64_t *out, int32_t max_classes) {
#if PION_USE_SLAB && defined(PION_SLAB_VM)
    if (max_classes == 0) return PION_SLAB_CLASSES;
    if (!out || max_classes < 0) return 0;
    uint32_t n = (uint32_t)max_classes < PION_SLAB_CLASSES ? (uint32_t)max_classes : PION_SLAB_CLASSES;
    slab_pages_lock();
    pion_slab_class_scan();
    memcpy(out, g_slab_scan, n * 5u * sizeof(int64_t));
    slab_pages_unlock();
    return (int32_t)n;
#else
    (void)out;
    (void)max_classes;
    return 0;
#endif
}

PION_NOINLINE PION_COLD PION_MINSIZE int32_t pion_rt_allocator_slab_sample(
    int32_t cls_idx, int32_t stride, int32_t max_slots, int64_t *out) {
    if (!out) return 0;
    out[0] = (int64_t)(uintptr_t)&pion_rt_allocator_slab_sample;
    int32_t wr = 0;
#if PION_USE_SLAB && defined(PION_SLAB_VM)
    uint32_t cls = (uint32_t)cls_idx;
    if (cls < PION_SLAB_CLASSES && max_slots > 0 && stride > 0) {
        slab_pages_lock();
        uint32_t step_b = pion_slab_sizes[cls];
        uint32_t first = pion_slab_first_cold(cls);
        uint32_t i = 0;
        int64_t *dst = out + 2;
        for (PionSlabPage *p = g_slab_vm.pages; p; p = p->next) {
            if (pion_page_cls(p) != cls) continue;
            uint32_t issued = atomic_load_explicit(&p->issued, memory_order_relaxed);
            uint32_t adv = p->advised_mask & (uint32_t)~PION_SLAB_ADVISING;
            for (; i < issued; i += (uint32_t)stride) {
                uint32_t off = first + i * step_b;
                if (adv && (pion_slab_span(off, step_b) & adv)) continue;
                memcpy(dst, (const char *)p + off, 32);
                dst += 4;
                if (++wr == max_slots) goto done;
            }
            i -= issued;
        }
done:
        slab_pages_unlock();
    }
#else
    (void)cls_idx; (void)stride; (void)max_slots;
#endif
    out[1] = (int64_t)atomic_load_explicit(&g_next_tid, memory_order_relaxed);
    return wr;
}

PION_NOINLINE PION_COLD PION_MINSIZE void pion_rt_allocator_stats(int64_t *out, int32_t count) {
    if (!out || count <= 0) return;
#if PION_USE_SLAB
    static int64_t vals[15]; /* under slab_pages_lock() */
    slab_pages_lock();
    memset(vals, 0, sizeof(vals));
    int main_active = 0;
    int is_main = (pion_slab_cur() == &g_main_slab);
#ifndef PION_SLAB_VM
    if (is_main) main_active = g_main_slab.chunk_cur != NULL;
#endif
#ifdef PION_SLAB_VM
    vals[0] = (int64_t)g_slab_vm.mapped_pages;
    vals[1] = (int64_t)PION_SLAB_CHUNK_BYTES;
#endif
    for (uint32_t cls = 0; cls < PION_SLAB_CLASSES; ++cls) {
        if (is_main) {
            main_active |= ((uintptr_t)g_main_slab.local_free[cls] |
                           (uintptr_t)g_main_slab.remote_head[cls]
#ifdef PION_SLAB_VM
                           | (uintptr_t)g_main_slab.bump[cls]
#endif
                          ) != 0u;
        }
        for (void *h = atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed);
             h; h = pion_slab_get_list_next(h)) {
            vals[3]++;
        }
    }
    /* Every registered thread, then the main slab (counted only when it is in use). */
    for (PionSlabTLS *cur = g_slab_vm.tls_head;; cur = cur->tls_next) {
        PionSlabTLS *u = cur ? cur : &g_main_slab;
        int64_t u_med = 0;
        for (uint32_t m = 0; m < PION_MED_CLASSES; ++m) {
            u_med += (int64_t)atomic_load_explicit(&u->med_count[m], memory_order_relaxed) << m;
        }
        vals[4] += u_med * PION_MED_BASE_BYTES;
        if (cur || main_active || u_med || (vals[5] == 0 && vals[0] > 0)) {
            vals[5]++;
            vals[13] += atomic_load_explicit(&u->trim_pending, memory_order_relaxed) != 0u;
        }
        if (!cur) break;
    }
#ifdef PION_SLAB_VM
    if (count > 7) {
        pion_slab_class_scan();
        const int64_t *sum = g_slab_scan + PION_SLAB_CLASSES * 5u;
        vals[7] = sum[2]; /* advised bytes */
        vals[8] = sum[4]; /* live bytes */
        vals[9] = sum[3]; /* live objects */
    }
#endif
    /* Same critical section as the live counts: trim advances it under the lock. */
    vals[6] = (int64_t)atomic_load_explicit(&g_slab_vm.trim_epoch, memory_order_relaxed);
    uint64_t big = atomic_load_explicit(&g_med_live, memory_order_relaxed);
    vals[10] = (int64_t)(big & (PION_LIVE_BIG_ONE - 1u)) * PION_MED_BASE_BYTES;
    vals[14] = (int64_t)(big / PION_LIVE_BIG_ONE);
#ifdef PION_LARGE_VM
    vals[11] = atomic_load_explicit(&g_lvm_live, memory_order_relaxed);
    int64_t lvm_c = 0;
    for (uint32_t i = 0; i < PION_LVM_SLOTS && g_lvm[i].p; i++) {
        lvm_c += (int64_t)g_lvm[i].sz;
    }
    vals[12] = lvm_c;
#endif
    for (int32_t i = 0; i < count; ++i) {
        out[i] = i < 15 ? vals[i] : 0;
    }
    slab_pages_unlock();
#else
    memset(out, 0, (size_t)count * sizeof(int64_t));
#endif
}

#ifdef PION_TEST_SCOPE_REAP_HOOK
void (*pion_test_vm_release_hook)(void *addr, size_t len);
size_t pion_test_slab_advise_scans;
_Atomic(size_t) pion_test_slab_locks, pion_test_slab_segs;

size_t pion_test_slab_vm_page_count(void) {
#if PION_USE_SLAB && defined(PION_SLAB_VM)
    size_t n = 0;
    slab_pages_lock();
    for (PionSlabPage *p = g_slab_vm.pages; p; p = p->next) n++;
    slab_pages_unlock();
    return n;
#else
    return 0;
#endif
}

/* Granules currently handed back by pion_rt_trim() across all slab pages. */
size_t pion_test_slab_advised_granules(void) {
#if PION_USE_SLAB && defined(PION_SLAB_VM)
    size_t n = 0;
    slab_pages_lock();
    for (PionSlabPage *p = g_slab_vm.pages; p; p = p->next) {
        for (uint32_t m = p->advised_mask & ~PION_SLAB_ADVISING; m; m &= m - 1u) n++;
    }
    slab_pages_unlock();
    return n;
#else
    return 0;
#endif
}

int pion_test_slab_tls_is_null(void) {
#if PION_USE_SLAB
    return pion_slab_cur() == NULL;
#else
    return 1;
#endif
}
#endif

static PION_NOINLINE PION_MINSIZE PION_SEC_BASE void *pion_slab_raw_alloc_slow(size_t bytes, int zero) {
#if PION_USE_SLAB
    if (bytes <= PION_MED_MAX_BYTES) {
        return pion_med_alloc(pion_med_cls_for(bytes));
    }
    atomic_fetch_add_explicit(&g_med_live, PION_LIVE_BIG_ONE, memory_order_relaxed);
#endif
#ifdef PION_LARGE_VM
    void *p = pion_large_vm_op(zero ? PION_LVM_OP_ALLOC_ZERO : PION_LVM_OP_ALLOC, bytes);
    if (__builtin_expect(!p, 0)) {
        pion_oom();
    }
#else
    void *p = pion_heap_alloc(bytes, zero);
#endif
#if defined(PION_PROF) && !defined(PION_LARGE_VM)
    /* Large-VM blocks count as reserved from mmap to munmap (cached included). */
    pion_prof_on_reserved_add(bytes);
#endif
    return p;
}

#ifdef PION_PROF
/* Hooks the run's modes do not record are skipped here, before the call:
 * a CPU-only run (PION_PROF_MODES=1) pays no alloc/RC hook on the hot paths.
 * Large blocks keep their hooks: their reserved bytes are tracked through them. */
#define PION_PROF_ACTIVE(bit) \
    __builtin_expect((__atomic_load_n(&pion_prof_active_modes, __ATOMIC_RELAXED) & (bit)) != 0u, 0)
#endif

static PION_NOINLINE PION_HOT void *pion_slab_raw_alloc(size_t bytes) {
#if PION_USE_SLAB
    if (__builtin_expect(bytes <= PION_SLAB_MAX_TOTAL, 1)) {
        uint32_t cls = pion_slab_cls_for(bytes);
        PionSlabTLS *s = pion_slab_cur();
        void *node = s ? s->local_free[cls] : NULL;
        if (__builtin_expect(node != NULL, 1)) {
            s->local_free[cls] = pion_slab_get_next(node);
        } else {
            node = pion_slab_alloc_slow(s, cls);
        }
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_ALLOC)) pion_prof_on_backing_alloc(node, bytes);
#endif
        return node;
    }
#endif
#ifdef PION_PROF
    void *res = pion_slab_raw_alloc_slow(bytes, 0);
    if (PION_PROF_ACTIVE(PION_PROF_ALLOC)) pion_prof_on_backing_alloc(res, bytes);
    return res;
#else
    return pion_slab_raw_alloc_slow(bytes, 0);
#endif
}

static inline __attribute__((always_inline)) void *pion_slab_raw_alloc_zero(size_t bytes) {
#if PION_USE_SLAB
    if (__builtin_expect(bytes <= PION_MED_MAX_BYTES, 1)) {
        void *p = pion_slab_raw_alloc(bytes);
        memset(p, 0, bytes);
        return p;
    }
#endif
    void *p = pion_slab_raw_alloc_slow(bytes, 1);
#ifdef PION_PROF
    if (PION_PROF_ACTIVE(PION_PROF_ALLOC)) pion_prof_on_backing_alloc(p, bytes);
#endif
    return p;
}

static PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_slab_raw_free_slow(void *ptr, size_t bytes, int is_frozen) {
#if PION_USE_SLAB
    if (bytes <= PION_MED_MAX_BYTES) {
        pion_med_free(ptr, pion_med_cls_for(bytes), is_frozen);
        return;
    }
    atomic_fetch_sub_explicit(&g_med_live, PION_LIVE_BIG_ONE, memory_order_relaxed);
#else
    (void)bytes;
    (void)is_frozen;
#endif
#if defined(PION_PROF) && !defined(PION_LARGE_VM)
    pion_prof_on_reserved_sub(bytes);
#endif
#ifdef PION_LARGE_VM
    pion_large_vm_free(ptr);
#else
    pion_rt_free(ptr);
    pion_heap_uncharge(bytes);
#endif
}

PION_RT_SHARED_FN PION_NOINLINE PION_HOT void pion_slab_raw_free(void *ptr, size_t bytes, int is_frozen) {
    if (!ptr) return;
#ifdef PION_PROF
    if (PION_PROF_ACTIVE(PION_PROF_ALLOC)) pion_prof_on_backing_free(ptr, bytes);
#endif
#if PION_USE_SLAB
    if (__builtin_expect(bytes <= PION_SLAB_MAX_TOTAL, 1)) {
        uint32_t cls = pion_slab_cls_for(bytes);
        int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
        PionSlabTLS *s = mt ? pion_slab_cur_mt() : &g_main_slab;
        if ((!mt || !is_frozen) && s) {
            pion_slab_set_next(ptr, s->local_free[cls]);
            s->local_free[cls] = ptr;
        } else {
            pion_slab_free_remote(ptr, cls);
        }
        return;
    }
#endif
    pion_slab_raw_free_slow(ptr, bytes, is_frozen);
}

/* old_bytes == 0 denotes NULL or inline storage: copy out, never free or
 * realloc an interior pointer. */
PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE void *pion_slab_raw_realloc(
    void *old_ptr, size_t old_bytes, size_t copy_bytes, size_t new_bytes, int is_frozen) {
#if PION_USE_SLAB
#ifndef PION_LARGE_VM
    if (old_bytes > PION_MED_MAX_BYTES && new_bytes > PION_MED_MAX_BYTES) {
#ifdef PION_PROF
        int had_old = (old_ptr != NULL);
#endif
        size_t old_actual = old_ptr ? old_bytes : 0;
        if (new_bytes > old_actual) pion_heap_charge(new_bytes - old_actual);
        void *nd = PION_RT_REALLOC(old_ptr, new_bytes);
        if (!nd) pion_oom();
        if (new_bytes < old_actual) pion_heap_uncharge(old_actual - new_bytes);
#ifdef PION_PROF
        pion_prof_on_backing_realloc(had_old, old_bytes, nd, new_bytes);
#endif
        return nd;
    }
#endif
    void *nd = pion_slab_raw_alloc(new_bytes);
    if (copy_bytes > 0) {
        memcpy(nd, old_ptr, copy_bytes);
    }
    if (old_ptr && old_bytes > 0) {
        pion_slab_raw_free(old_ptr, old_bytes, is_frozen);
    }
    return nd;
#else
    (void)is_frozen;
    if (old_bytes == 0) {
        void *nd = pion_slab_raw_alloc(new_bytes);
        if (copy_bytes > 0) {
            memcpy(nd, old_ptr, copy_bytes);
        }
        return nd;
    }
#ifdef PION_PROF
    int had_old = (old_ptr != NULL);
#endif
    size_t old_actual = old_ptr ? old_bytes : 0;
    if (new_bytes > old_actual) pion_heap_charge(new_bytes - old_actual);
    void *nd = PION_RT_REALLOC(old_ptr, new_bytes);
    if (!nd) pion_oom();
    if (new_bytes < old_actual) pion_heap_uncharge(old_actual - new_bytes);
#ifdef PION_PROF
    pion_prof_on_backing_realloc(had_old, old_bytes, nd, new_bytes);
#endif
    return nd;
#endif
}

#ifdef PION_PROF
static void pion_arr_drop(void *payload);
static void pion_strbuf_drop(void *payload);
/* An Array is allocated without a drop_fn when empty or holding inline scalars
 * and gains pion_arr_drop when it grows a separate buffer: key every Array by
 * pion_arr_drop so its allocation and retirement land in one by_type slot. */
static inline void *pion_prof_drop_key(uint16_t tag, uint16_t flags, PionDropFn drop_fn) {
    if (tag == PION_TAG_ARRAY) return (void *)pion_arr_drop;
    /* Inline StrBuf gains a drop_fn on growth. Keep one by_type slot. */
    if (tag == PION_TAG_STRBUF) return (void *)pion_strbuf_drop;
    if (flags & PION_FLAG_DROP_MASK) {
#if UINTPTR_MAX > 0xffffffffu
        return drop_fn ? (void *)((uintptr_t)drop_fn | ((uintptr_t)1u << 63)) : NULL;
#else
        return NULL;
#endif
    }
    if ((flags & PION_FLAG_DROP_OPS) && drop_fn) {
        return (void *)((const PionTypeOps *)(const void *)drop_fn)->drop;
    }
    return (void *)drop_fn;
}
#endif

static PION_NOINLINE PION_MINSIZE PION_SEC_BASE void *pion_alloc_uninit_slow(
    uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn) {
    PionHeader *hdr;
    uint16_t flags = 0;
#ifdef PION_PROF
    size_t prof_alloc_bytes = 0;
    int prof_is_large = 0;
#endif
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    PionThreadTLS *tls = __builtin_expect(!mt, 1) ? &g_main_tls : pion_tls_mt();
#if PION_USE_SLAB
    if (__builtin_expect(payload_size <= PION_SLAB_MAX_PAYLOAD, 1)) {
        uint32_t cls = pion_slab_cls_for((uint32_t)sizeof(PionHeader) + payload_size);
        PionSlabTLS *s = __builtin_expect(!mt, 1) ? &g_main_slab : tls->slab;
        hdr = pion_slab_alloc_slow(s, cls);
        flags = (uint16_t)(PION_FLAG_SLAB | (cls << PION_FLAG_SLAB_CLS_SHIFT));
#ifdef PION_PROF
        prof_alloc_bytes = (size_t)pion_slab_sizes[cls];
#endif
    } else
#endif
    {
        size_t total = sizeof(PionHeader) + (size_t)payload_size;
        int is_med = 0;
#if PION_USE_SLAB
        is_med = (total <= PION_MED_MAX_BYTES);
        if (is_med) {
            uint32_t mcls = pion_med_cls_for(total);
            flags = (uint16_t)(PION_FLAG_MED_CACHE | (mcls << PION_FLAG_MED_CLS_SHIFT));
#ifdef PION_PROF
            prof_alloc_bytes = (size_t)PION_MED_BASE_BYTES << mcls;
#endif
        }
#endif
#if !(defined(PION_LARGE_VM) || defined(PION_TEST_NO_SLAB) || defined(PION_MODEL_CHECK) || (SIZE_MAX <= 0xFFFFFFFFu))
        if (!is_med) {
            if (__builtin_expect(total > SIZE_MAX - 16u, 0)) pion_oom();
            total += 16u;
        }
#endif
        char *raw = (char *)pion_slab_raw_alloc_slow(total, 0);
        if (!is_med) {
#if !(defined(PION_LARGE_VM) || defined(PION_TEST_NO_SLAB) || defined(PION_MODEL_CHECK) || (SIZE_MAX <= 0xFFFFFFFFu))
            *(size_t *)raw = total;
            raw += 16;
#endif
#ifdef PION_PROF
            prof_alloc_bytes = total;
            prof_is_large = 1;
#endif
        }
        hdr = (PionHeader *)raw;
    }
    uint16_t extra_flags = (uint16_t)(type_tag & (PION_FLAG_DROP_MASK | PION_FLAG_DROP_OPS));
    uint16_t raw_tag = (uint16_t)(type_tag & (uint16_t)~(PION_FLAG_DROP_MASK | PION_FLAG_DROP_OPS));
    hdr->owner_tid = __builtin_expect(!mt, 1) ? 1u : tls->tid;
    hdr->local_rc = 1;
    atomic_init(&hdr->shared_rc, 0);
    hdr->type_tag = raw_tag;
    hdr->flags = (uint16_t)(flags | extra_flags);
    hdr->drop_fn = drop_fn;
#ifdef PION_PROF
    if (prof_is_large || PION_PROF_ACTIVE(PION_PROF_ALLOC)) {
        void *prof_df = pion_prof_drop_key(raw_tag, extra_flags, drop_fn);
        pion_prof_on_alloc((void *)(hdr + 1), payload_size, prof_alloc_bytes,
                           raw_tag, prof_df, prof_is_large);
    }
#endif
    return (void *)(hdr + 1);
}

#if PION_USE_SLAB
static PION_NOINLINE PION_HOT void *pion_alloc_mt_slab(
    uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn) {
    PionThreadTLS *tls = PION_TLS_HOT();
    PionSlabTLS *s = tls->slab;
    if (__builtin_expect(s != NULL, 1)) {
        uint32_t cls = pion_slab_cls_for((uint32_t)sizeof(PionHeader) + payload_size);
        PionHeader *hdr = (PionHeader *)s->local_free[cls];
        if (__builtin_expect(hdr != NULL, 1)) {
            s->local_free[cls] = pion_slab_get_next(hdr);
        } else {
#ifdef PION_SLAB_VM
            return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
#else
            if (__builtin_expect(atomic_load_explicit(&g_slab_vm.remote[cls], memory_order_relaxed) != NULL, 0)) {
                return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
            }
            uint32_t slot_sz = pion_slab_sizes[cls];
            char *cur = s->chunk_cur;
            if (__builtin_expect((uintptr_t)s->chunk_end - (uintptr_t)cur < slot_sz, 0)) {
                return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
            }
            s->chunk_cur = cur + slot_sz;
            hdr = (PionHeader *)cur;
#endif
        }
        uint16_t extra_flags = (uint16_t)(type_tag & (PION_FLAG_DROP_MASK | PION_FLAG_DROP_OPS));
        uint16_t raw_tag = (uint16_t)(type_tag & (uint16_t)~(PION_FLAG_DROP_MASK | PION_FLAG_DROP_OPS));
        hdr->owner_tid = tls->tid;
        hdr->local_rc = 1;
        atomic_init(&hdr->shared_rc, 0);
        hdr->type_tag = raw_tag;
        hdr->flags = (uint16_t)(PION_FLAG_SLAB | (cls << PION_FLAG_SLAB_CLS_SHIFT) | extra_flags);
        hdr->drop_fn = drop_fn;
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_ALLOC)) {
            void *prof_df = pion_prof_drop_key(raw_tag, extra_flags, drop_fn);
            pion_prof_on_alloc((void *)(hdr + 1), payload_size, (size_t)pion_slab_sizes[cls],
                               raw_tag, prof_df, 0);
        }
#endif
        return (void *)(hdr + 1);
    }
    return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
}
#endif

static inline PION_HOT void *pion_alloc_raw_fast(uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn) {
#if PION_USE_SLAB
    if (__builtin_expect(payload_size <= PION_SLAB_MAX_PAYLOAD, 1)) {
        if (__builtin_expect(atomic_load_explicit(&g_pion_mt, memory_order_relaxed) != 0, 0)) {
            return pion_alloc_mt_slab(payload_size, type_tag, drop_fn);
        }
        uint32_t cls = pion_slab_cls_for((uint32_t)sizeof(PionHeader) + payload_size);
        PionHeader *hdr = (PionHeader *)g_main_slab.local_free[cls];
        if (__builtin_expect(hdr != NULL, 1)) {
            g_main_slab.local_free[cls] = pion_slab_get_next(hdr);
        } else {
#ifdef PION_SLAB_VM
            return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
#else
            uint32_t slot_sz = pion_slab_sizes[cls];
            char *cur = g_main_slab.chunk_cur;
            if (__builtin_expect((uintptr_t)g_main_slab.chunk_end - (uintptr_t)cur < slot_sz, 0)) {
                return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
            }
            g_main_slab.chunk_cur = cur + slot_sz;
            hdr = (PionHeader *)cur;
#endif
        }
        uint16_t extra_flags = (uint16_t)(type_tag & (PION_FLAG_DROP_MASK | PION_FLAG_DROP_OPS));
        uint16_t raw_tag = (uint16_t)(type_tag & (uint16_t)~(PION_FLAG_DROP_MASK | PION_FLAG_DROP_OPS));
        hdr->owner_tid = 1u;
        hdr->local_rc = 1;
        atomic_init(&hdr->shared_rc, 0);
        hdr->type_tag = raw_tag;
        hdr->flags = (uint16_t)(PION_FLAG_SLAB | (cls << PION_FLAG_SLAB_CLS_SHIFT) | extra_flags);
        hdr->drop_fn = drop_fn;
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_ALLOC)) {
            void *prof_df = pion_prof_drop_key(raw_tag, extra_flags, drop_fn);
            pion_prof_on_alloc((void *)(hdr + 1), payload_size, (size_t)pion_slab_sizes[cls],
                               raw_tag, prof_df, 0);
        }
#endif
        return (void *)(hdr + 1);
    }
#endif
    return pion_alloc_uninit_slow(payload_size, type_tag, drop_fn);
}

PION_NOINLINE PION_HOT void *pion_alloc_uninit(uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn) {
    return pion_alloc_raw_fast(payload_size, type_tag, drop_fn);
}


PION_HOT void *pion_alloc(uint32_t payload_size, uint16_t type_tag, PionDropFn drop_fn) {
    void *payload = pion_alloc_uninit(payload_size, type_tag, drop_fn);
    if (payload_size > 0) {
        memset(payload, 0, payload_size);
    }
    return payload;
}

static PION_NOINLINE void pion_destroy(PionHeader *hdr, void *obj);

static PION_COLD PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_wl_push(PionWorklist *wl, void *item) {
    if (wl->len == wl->cap) {
        uint32_t ncap = wl->cap ? wl->cap * 2u : 256u;
        void **nq = (void **)PION_RT_REALLOC(wl->q, (size_t)ncap * sizeof(void *));
        if (!nq) pion_oom();
        wl->q = nq;
        wl->cap = ncap;
    }
    wl->q[wl->len++] = item;
}

static PION_COLD PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_drop_worklist_drain(PionWorklist *td) {
    td->depth = 1u;
    while (td->len > 0u) {
        void *x = td->q[--td->len];
        pion_destroy(pion_hdr(x), x);
    }
    td->depth = 0u;
    pion_rt_free(td->q);
    td->q = NULL;
    td->cap = 0u;
}

static PION_NOINLINE PION_MINSIZE_WHOLE PION_SEC_BASE void pion_destroy_free_slow(PionHeader *hdr) {
#if PION_USE_SLAB
    uint16_t flags = hdr->flags;
    if (__builtin_expect((flags & PION_FLAG_SLAB) != 0, 1)) {
        uint32_t cls = (uint32_t)((flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
        PionSlabTLS *s = PION_TLS_HOT()->slab;
        if (__builtin_expect((flags & PION_FLAG_FROZEN) == 0 && s != NULL, 1)) {
            pion_slab_set_next(hdr, s->local_free[cls]);
            s->local_free[cls] = hdr;
            if (__builtin_expect(atomic_load_explicit(&s->trim_pending, memory_order_relaxed) != 0u, 0)) {
                (void)pion_slab_cur_checked();
            }
        } else {
            pion_slab_free_remote(hdr, cls);
        }
        return;
    }
    if (__builtin_expect((flags & PION_FLAG_MED_CACHE) != 0, 0)) {
        uint32_t mcls = (uint32_t)((flags >> PION_FLAG_MED_CLS_SHIFT) & PION_FLAG_MED_CLS_MASK);
        pion_slab_raw_free_slow(hdr, (size_t)PION_MED_BASE_BYTES << mcls, (flags & PION_FLAG_FROZEN) != 0);
        return;
    }
#endif
#if defined(PION_LARGE_VM)
    pion_slab_raw_free_slow(hdr, SIZE_MAX, 0);
#elif defined(PION_TEST_NO_SLAB) || defined(PION_MODEL_CHECK) || (SIZE_MAX <= 0xFFFFFFFFu)
    pion_rt_free(hdr);
#else
    char *raw = (char *)hdr - 16;
    pion_slab_raw_free_slow(raw, *(size_t *)raw, 0);
#endif
}

static inline PionMapHint *pion_map_hint_tls(int mt) {
    return __builtin_expect(!mt, 1) ? &g_main_tls.map_hint : &PION_TLS_HOT()->map_hint;
}

#if defined(__linux__) && defined(__x86_64__) && PION_USE_SLAB && !defined(PION_PROF) && !defined(PION_NO_DESTROY_LEAF)
#define PION_DESTROY_LEAF 1
#endif

#ifdef PION_DESTROY_LEAF
static inline void pion_slab_free_main(PionHeader *hdr, uint16_t flags) {
    uint32_t cls = (uint32_t)((flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
    pion_slab_set_next(hdr, g_main_slab.local_free[cls]);
    g_main_slab.local_free[cls] = hdr;
}

static PION_NOINLINE PION_HOT void pion_destroy_full(PionHeader *hdr, void *obj, int mt) {
    if (__builtin_expect(mt && obj == PION_TLS_HOT()->map_hint.key, 0)) {
        PION_TLS_HOT()->map_hint.map = NULL;
    }
#else
static PION_NOINLINE PION_HOT void pion_destroy(PionHeader *hdr, void *obj) {
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    PionMapHint *mh = pion_map_hint_tls(mt);
    if (__builtin_expect(obj == mh->key, 0)) {
        mh->map = NULL;
    }
#endif
    PionDropFn drop = hdr->drop_fn;
    uint16_t dflags = hdr->flags;
    PionWorklist *td = NULL;
    uint32_t d = 0u;
    if (drop) {
        td = __builtin_expect(!mt, 1) ? &g_main_tls.drop : &PION_TLS_HOT()->drop;
        d = td->depth;
        if (__builtin_expect(d >= 64u, 0)) {
            pion_wl_push(td, obj);
            return;
        }
    }
#if PION_USE_SLAB && !defined(PION_PROF)
    /* Single-threaded slab object: return the slot before dropping its
     * children, so the LIFO freelist hands slots back in tree-construction
     * order (children popped first, parent popped last matching post-order
     * struct allocation) instead of scrambling stride order every generation.
     * The freelist link only overwrites owner_tid/local_rc; flags, drop_fn,
     * and payload stay intact.
     * INVARIANT: runtime and compiler-generated drop functions MUST NOT
     * allocate from the Pion slab or call pion_enter_mt(). If user-defined
     * Drop or FFI finalizers are ever added, disable this early-free path
     * for them. */
    int freed = 0;
    if (__builtin_expect(!mt && (dflags & PION_FLAG_SLAB) != 0, 1)) {
#ifdef PION_DESTROY_LEAF
        pion_slab_free_main(hdr, dflags);
#else
        uint32_t cls = (uint32_t)((dflags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
        pion_slab_set_next(hdr, g_main_slab.local_free[cls]);
        g_main_slab.local_free[cls] = hdr;
#endif
        freed = 1;
    }
#endif
    if (drop) {
        td->depth = d + 1u;
        if (__builtin_expect((dflags & PION_FLAG_DROP_MASK) != 0, 1)) {
            pion_rc_dec_mask(obj, (uint64_t)(uintptr_t)drop);
        } else if (__builtin_expect((dflags & PION_FLAG_DROP_OPS) != 0, 0)) {
            PionDropFn dfn = ((const PionTypeOps *)(const void *)drop)->drop;
            if (dfn) dfn(obj);
        } else {
            drop(obj);
        }
        td->depth = d;
    }
#ifdef PION_PROF
    {
        uint16_t prof_tag = hdr->type_tag;
        size_t prof_bytes = 0;
#ifdef PION_LARGE_VM
        int prof_large = 2; /* reserved bytes leave at munmap, not here */
#else
        int prof_large = 1;
#endif
#if PION_USE_SLAB
        uint16_t prof_flags = dflags;
        if ((prof_flags & PION_FLAG_SLAB) != 0) {
            uint32_t pcls = (uint32_t)((prof_flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
            prof_bytes = (size_t)pion_slab_sizes[pcls];
            prof_large = 0;
        } else if ((prof_flags & PION_FLAG_MED_CACHE) != 0) {
            uint32_t pmcls = (uint32_t)((prof_flags >> PION_FLAG_MED_CLS_SHIFT) & PION_FLAG_MED_CLS_MASK);
            prof_bytes = (size_t)PION_MED_BASE_BYTES << pmcls;
            prof_large = 0;
        }
#endif
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_destroy(prof_tag);
        if (prof_large || PION_PROF_ACTIVE(PION_PROF_ALLOC)) {
            void *prof_df = pion_prof_drop_key(prof_tag, dflags, drop);
            pion_prof_on_retire(obj, prof_bytes, prof_tag, prof_df, prof_large);
        }
    }
#endif
#if PION_USE_SLAB && !defined(PION_PROF)
    if (!freed) {
        pion_destroy_free_slow(hdr);
    }
#else
#if PION_USE_SLAB
    uint16_t flags = hdr->flags;
    if (__builtin_expect(!mt && (flags & PION_FLAG_SLAB) != 0, 1)) {
        uint32_t cls = (uint32_t)((flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
        pion_slab_set_next(hdr, g_main_slab.local_free[cls]);
        g_main_slab.local_free[cls] = hdr;
    } else
#endif
    {
        pion_destroy_free_slow(hdr);
    }
#endif
    if (__builtin_expect(td != NULL && d == 0u && td->len != 0u, 0)) {
        pion_drop_worklist_drain(td);
    }
}

#ifdef PION_DESTROY_LEAF
/* Keep the common slab leaf out of the stack frame used to call drop
 * functions and drain the worklist. */
static PION_NOINLINE PION_HOT void pion_destroy(PionHeader *hdr, void *obj) {
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    if (__builtin_expect(!mt, 1)) {
        if (__builtin_expect(obj == g_main_tls.map_hint.key, 0)) g_main_tls.map_hint.map = NULL;
        uint16_t flags = hdr->flags;
        if (__builtin_expect(!hdr->drop_fn && (flags & PION_FLAG_SLAB), 1)) {
            pion_slab_free_main(hdr, flags);
            return;
        }
    }
    pion_destroy_full(hdr, obj, mt);
}
#endif

PION_MINSIZE_WHOLE void pion_destroy_obj(void *obj) {
    pion_destroy(pion_hdr(obj), obj);
}

/* Header flags as an atomic, for objects several threads may reach: marking a
 * frozen object immortal (pion_rc_immortalize) races with their RC checks. */
#define PION_HDR_AFLAGS(hdr) ((_Atomic uint16_t *)&(hdr)->flags)
#define PION_HDR_FLAGS(hdr) atomic_load_explicit(PION_HDR_AFLAGS(hdr), memory_order_relaxed)
#define PION_HDR_IMMORTAL(hdr) ((PION_HDR_FLAGS(hdr) & PION_FLAG_IMMORTAL) != 0)
_Static_assert(sizeof(_Atomic uint16_t) == sizeof(uint16_t) && _Alignof(_Atomic uint16_t) == _Alignof(uint16_t),
               "PionHeader.flags must be accessible as an atomic");

/* A count that reaches this aborts. Half the 32-bit range is left for other
 * threads still counting while one of them aborts, so it never wraps to 0. */
#define PION_RC_MAX 0x80000000u

static PION_NOINLINE PION_HOT void pion_rc_inc_slow(void *obj) {
    PionHeader *hdr = pion_hdr(obj);
    uint32_t mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    uint32_t owner_tid = hdr->owner_tid;
    if (owner_tid != 0u) {
        /* Another thread's unfrozen object: its local_rc is not ours to touch, and
         * counting it in shared_rc would let a 1 -> 0 drop free a live object. */
        if (__builtin_expect(!mt || PION_TLS_HOT()->tid != owner_tid, 0)) PION_FAIL(rc_owner);
        if (__builtin_expect(++hdr->local_rc >= PION_RC_MAX, 0)) goto overflow;
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_inc(hdr->type_tag, 0, 0);
#endif
        return;
    }
    if (__builtin_expect(!mt, 1)) {
        uint32_t rc = atomic_load_explicit(&hdr->shared_rc, memory_order_relaxed) + 1u;
        atomic_store_explicit(&hdr->shared_rc, rc, memory_order_relaxed);
        if (__builtin_expect(rc >= PION_RC_MAX, 0)) goto overflow;
    } else if (__builtin_expect(
                   atomic_fetch_add_explicit(&hdr->shared_rc, 1u, memory_order_relaxed) + 1u >= PION_RC_MAX, 0)) {
        goto overflow;
    }
#ifdef PION_PROF
    if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_inc(hdr->type_tag, 1, 0);
#endif
    return;
overflow:
    PION_FAIL(rc_overflow);
}

PION_NOINLINE PION_HOT void pion_rc_inc(void *obj) {
    if (!obj) return;
    PionHeader *hdr = pion_hdr(obj);
    if (__builtin_expect(atomic_load_explicit(&g_pion_mt, memory_order_relaxed) == 0 && hdr->owner_tid == 1u, 1)) {
        if (__builtin_expect(++hdr->local_rc >= PION_RC_MAX, 0)) PION_FAIL(rc_overflow);
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_inc(hdr->type_tag, 0, 0);
#endif
        return;
    }
    if (PION_HDR_IMMORTAL(hdr)) {
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_inc(hdr->type_tag, 0, 1);
#endif
        return;
    }
    pion_rc_inc_slow(obj);
}

static PION_NOINLINE PION_HOT void pion_rc_dec_slow(void *obj) {
    PionHeader *hdr = pion_hdr(obj);
    uint32_t mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    uint32_t owner_tid = hdr->owner_tid;
    if (owner_tid != 0u) {
        if (__builtin_expect(!mt || PION_TLS_HOT()->tid != owner_tid, 0)) PION_FAIL(rc_owner);
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_dec(hdr->type_tag, 0, 0);
#endif
        if (__builtin_expect(--hdr->local_rc == 0, 0) &&
            atomic_load_explicit(&hdr->shared_rc, memory_order_acquire) == 0) {
            pion_destroy(hdr, obj);
        }
        return;
    }
    if (__builtin_expect(!mt, 1)) {
        uint32_t rc = atomic_load_explicit(&hdr->shared_rc, memory_order_relaxed);
        atomic_store_explicit(&hdr->shared_rc, rc - 1u, memory_order_relaxed);
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_dec(hdr->type_tag, 1, 0);
#endif
        if (rc == 1u) {
            pion_destroy(hdr, obj);
        }
        return;
    }
#ifdef PION_PROF
    uint16_t prof_tag = hdr->type_tag;
#endif
#if defined(PION_MODEL_CHECK) && MC_MUTANT == 2
    if (atomic_fetch_sub_explicit(&hdr->shared_rc, 1, memory_order_relaxed) == 1) {
#else
    if (atomic_fetch_sub_explicit(&hdr->shared_rc, 1, memory_order_acq_rel) == 1) {
#endif
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_dec(prof_tag, 1, 0);
#endif
        pion_destroy(hdr, obj);
    } else {
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_dec(prof_tag, 1, 0);
#endif
    }
}

PION_NOINLINE PION_HOT void pion_rc_dec(void *obj) {
    if (!obj) return;
    PionHeader *hdr = pion_hdr(obj);
    if (__builtin_expect(atomic_load_explicit(&g_pion_mt, memory_order_relaxed) == 0 && hdr->owner_tid == 1u, 1)) {
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_dec(hdr->type_tag, 0, 0);
#endif
        if (__builtin_expect(--hdr->local_rc == 0, 0)) {
            pion_destroy(hdr, obj);
        }
        return;
    }
    if (PION_HDR_IMMORTAL(hdr)) {
#ifdef PION_PROF
        if (PION_PROF_ACTIVE(PION_PROF_RC)) pion_prof_on_rc_dec(hdr->type_tag, 0, 1);
#endif
        return;
    }
    pion_rc_dec_slow(obj);
}

/* One COFF COMDAT per entry, collectible by both ld and link /OPT:REF.
 * Leaf tail branches preserve the return address and stack (including
 * Win64 shadow space), so the entries need no unwind records. */
#ifdef _WIN32
#define PION_COFF_RCSTUB(name, align) \
    ".section .text$" name ",\"xr\"\n.linkonce one_only\n" \
    align ".globl " name "\n" name ":\n"
#endif

/* RC entry stubs (ARM64): the compiler turns `mov x0, xN;
 * bl pion_rc_{dec,inc}` into `bl pion_rc_{dec,inc}_xN` (vendor/qbe/arm64,
 * arm64_rcstub), one instruction less per call site. Each stub is its own
 * section (ELF, COFF) or atom (Mach-O), so a program links only the ones it calls.
 * On ELF and Mach-O they are hidden. Lazy binding through a PLT entry
 * (glibc saves x0-x9 only) would clobber x10-x15 before the stub reads xN. */
#if !defined(PION_MODEL_CHECK) && defined(__aarch64__)
#ifdef _WIN32
#define PION_RCSTUB(op, n) \
    PION_COFF_RCSTUB("pion_rc_" #op "_x" #n, ".p2align 2\n") \
    "mov x0, x" #n "\nb pion_rc_" #op "\n"
#define PION_RCSTUBS_BEGIN ""
#define PION_RCSTUBS_END ".text\n"
#elif defined(__APPLE__)
#define PION_RCSTUB(op, n) \
    ".p2align 2\n.globl _pion_rc_" #op "_x" #n "\n.private_extern _pion_rc_" #op "_x" #n "\n" \
    "_pion_rc_" #op "_x" #n ":\n" \
    "mov x0, x" #n "\nb _pion_rc_" #op "\n"
#define PION_RCSTUBS_BEGIN ".text\n"
#define PION_RCSTUBS_END ""
#else
#define PION_RCSTUB(op, n) \
    ".section .text.pion_rc_" #op "_x" #n ",\"ax\",%progbits\n.p2align 2\n" \
    ".globl pion_rc_" #op "_x" #n "\n.hidden pion_rc_" #op "_x" #n "\n" \
    ".type pion_rc_" #op "_x" #n ", %function\n" \
    "pion_rc_" #op "_x" #n ":\nmov x0, x" #n "\nb pion_rc_" #op "\n" \
    ".size pion_rc_" #op "_x" #n ", 8\n"
#define PION_RCSTUBS_BEGIN ".pushsection .text\n"
#define PION_RCSTUBS_END ".popsection\n"
#endif
#define PION_RCSTUB2(n) PION_RCSTUB(dec, n) PION_RCSTUB(inc, n)
__asm__(PION_RCSTUBS_BEGIN
    PION_RCSTUB2(1) PION_RCSTUB2(2) PION_RCSTUB2(3) PION_RCSTUB2(4) PION_RCSTUB2(5)
    PION_RCSTUB2(6) PION_RCSTUB2(7) PION_RCSTUB2(8) PION_RCSTUB2(9) PION_RCSTUB2(10)
    PION_RCSTUB2(11) PION_RCSTUB2(12) PION_RCSTUB2(13) PION_RCSTUB2(14) PION_RCSTUB2(15)
    PION_RCSTUB2(19) PION_RCSTUB2(20) PION_RCSTUB2(21) PION_RCSTUB2(22) PION_RCSTUB2(23)
    PION_RCSTUB2(24) PION_RCSTUB2(25) PION_RCSTUB2(26) PION_RCSTUB2(27) PION_RCSTUB2(28)
    PION_RCSTUBS_END);
#endif

/* RC entry stubs (x86_64 ELF and COFF): the compiler turns a move into
 * %rdi (Windows: %rcx) and a call into `call pion_rc_{dec,inc}_<reg>`
 * (vendor/qbe/amd64, amd64_rcstub), 3 bytes less per call site. Each
 * stub is its own section, so a program links only the ones it calls.
 * On ELF they are hidden: a call never goes through a PLT entry, whose lazy
 * binding may clobber registers that carry no argument before the stub
 * reads <reg>. Only direct calls reach them, so no endbr64. */
#if !defined(PION_MODEL_CHECK) && defined(__x86_64__) && defined(_WIN32)
#define PION_WIN_RCSTUB(op, r) \
    PION_COFF_RCSTUB("pion_rc_" #op "_" #r, "") \
    "movq %" #r ", %rcx\njmp pion_rc_" #op "\n"
#define PION_WIN_RCSTUB2(r) PION_WIN_RCSTUB(dec, r) PION_WIN_RCSTUB(inc, r)
__asm__(
    PION_WIN_RCSTUB2(rax) PION_WIN_RCSTUB2(rdi) PION_WIN_RCSTUB2(rdx) PION_WIN_RCSTUB2(rsi)
    PION_WIN_RCSTUB2(r8) PION_WIN_RCSTUB2(r9) PION_WIN_RCSTUB2(r10) PION_WIN_RCSTUB2(r11)
    PION_WIN_RCSTUB2(rbx) PION_WIN_RCSTUB2(r12) PION_WIN_RCSTUB2(r13) PION_WIN_RCSTUB2(r14)
    PION_WIN_RCSTUB2(r15)
    ".text\n");
#elif !defined(PION_MODEL_CHECK) && defined(__x86_64__) && !defined(__APPLE__)
#define PION_X64_RCSTUB(op, r) \
    ".section .text.pion_rc_" #op "_" #r ",\"ax\",@progbits\n" \
    ".globl pion_rc_" #op "_" #r "\n.hidden pion_rc_" #op "_" #r "\n" \
    ".type pion_rc_" #op "_" #r ", @function\n" \
    "pion_rc_" #op "_" #r ":\nmovq %" #r ", %rdi\njmp pion_rc_" #op "@PLT\n" \
    ".size pion_rc_" #op "_" #r ", .-pion_rc_" #op "_" #r "\n"
#define PION_X64_RCSTUB2(r) PION_X64_RCSTUB(dec, r) PION_X64_RCSTUB(inc, r)
__asm__(".pushsection .text\n"
    PION_X64_RCSTUB2(rax) PION_X64_RCSTUB2(rcx) PION_X64_RCSTUB2(rdx) PION_X64_RCSTUB2(rsi)
    PION_X64_RCSTUB2(r8) PION_X64_RCSTUB2(r9) PION_X64_RCSTUB2(r10) PION_X64_RCSTUB2(r11)
    PION_X64_RCSTUB2(rbx) PION_X64_RCSTUB2(r12) PION_X64_RCSTUB2(r13) PION_X64_RCSTUB2(r14)
    PION_X64_RCSTUB2(r15)
    ".popsection\n");
#endif

static PION_NOINLINE PION_HOT void pion_rc_mask(void *base, uint64_t mask, int is_dec) {
    if (!base || !mask) return;
    void **slots = (void **)base;
#ifndef PION_PROF
    uint32_t mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    uint32_t cur_tid = __builtin_expect(!mt, 1) ? 1u : pion_tls_raw()->tid;
#endif
#if defined(__clang__)
#pragma clang loop unroll(disable) vectorize(disable)
#endif
    while (mask) {
        unsigned idx = (unsigned)__builtin_ctzll(mask);
        mask &= mask - 1u;
        void *child = slots[idx];
        if (!child) continue;
#ifdef PION_PROF
        if (!is_dec) pion_rc_inc(child);
        else pion_rc_dec(child);
#else
        PionHeader *hdr = pion_hdr(child);
        uint32_t owner_tid = hdr->owner_tid;
        if (__builtin_expect(owner_tid == cur_tid && cur_tid != 0u, 1)) {
            if (!is_dec) {
                if (__builtin_expect(++hdr->local_rc >= PION_RC_MAX, 0)) PION_FAIL(rc_overflow);
            } else if (__builtin_expect(--hdr->local_rc == 0u, 0)) {
                if (!mt || atomic_load_explicit(&hdr->shared_rc, memory_order_acquire) == 0u) {
                    pion_destroy(hdr, child);
                }
            }
        } else if (PION_HDR_IMMORTAL(hdr)) {
            continue;
        } else if (__builtin_expect(owner_tid != 0u, 0)) {
            PION_FAIL(rc_owner);
        } else if (!is_dec) {
            pion_rc_inc(child); /* checks for overflow */
        } else if (__builtin_expect(!mt, 1)) {
            /* Single-threaded frozen object (`owner_tid == 0`): update shared_rc
             * inline without calling out to `pion_rc_dec`. */
            uint32_t next = atomic_load_explicit(&hdr->shared_rc, memory_order_relaxed) - 1u;
            atomic_store_explicit(&hdr->shared_rc, next, memory_order_relaxed);
            if (__builtin_expect(next == 0u, 0)) {
                pion_destroy(hdr, child);
            }
        } else {
            pion_rc_dec(child);
        }
#endif
    }
}

PION_NOINLINE PION_HOT void pion_rc_inc_mask(void *base, uint64_t mask) {
    pion_rc_mask(base, mask, 0);
}

PION_NOINLINE PION_HOT void pion_rc_dec_mask(void *base, uint64_t mask) {
    pion_rc_mask(base, mask, 1);
}

/* Compact native constructors: one call replaces pion_alloc_uninit + N slot
 * stores + the retains of borrowed slots at every small struct / tuple / enum /
 * Option / Result / dyn box and escaping closure (fn + 0..4 captures) site.
 * meta = tag | drop_mask << 4 | rc_mask << 9 (see pion_rt.h).
 * pion_box1 and pion_box<n>_r (n = 2..5, meta last: what the compiler calls,
 * and what the pion_box<n>_m<hex> entry stubs below branch to after loading
 * meta) are written as leaves: with no borrowed slot (meta < 512), one thread
 * and a free slot of their constant size class, they pop and fill it in place;
 * anything else tail-calls the one cold pion_box_slow_n with the slots still in
 * their argument registers. A call in the fast path would make every
 * constructor save callee-saved registers on each allocation.
 * pion_box2..5 (meta first) only forward to pion_box<n>_r: the compiler no
 * longer calls them (SPEC.md §4.2). */

/* The one slow body: allocates through pion_alloc_uninit, stores the first n
 * slots (the others are ignored) and retains the borrowed ones;
 * nmeta = n << 16 | meta (meta < 2^14). */
static PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void *pion_box_slow_n(uint64_t v0, uint64_t v1, uint64_t v2,
                                                                  uint64_t v3, uint64_t v4, uint32_t nmeta) {
    uint32_t n = nmeta >> 16, m = (1u << n) - 1u, dm = (nmeta >> 4) & m, rc = (nmeta >> 9) & m;
    uint64_t *p = (uint64_t *)pion_alloc_uninit(8u * n,
        (uint16_t)((nmeta & 15u) | (dm ? PION_FLAG_DROP_MASK : 0u)), (PionDropFn)(uintptr_t)dm);
    p[0] = v0;
    if (n > 1u) p[1] = v1;
    if (n > 2u) p[2] = v2;
    if (n > 3u) p[3] = v3;
    if (n > 4u) p[4] = v4;
    if (rc) pion_rc_inc_mask(p, rc);
    return p;
}

#if PION_USE_SLAB && !defined(PION_PROF)
#define PION_BOX_BODY(n, STORES, v0, v1, v2, v3, v4) \
    uint32_t cls = pion_slab_cls_for(sizeof(PionHeader) + 8u * (n)); \
    if (__builtin_expect(meta >= 512u || atomic_load_explicit(&g_pion_mt, memory_order_relaxed) != 0, 0)) \
        return pion_box_slow_n(v0, v1, v2, v3, v4, (uint32_t)(n) << 16 | meta); \
    PionHeader *hdr = (PionHeader *)g_main_slab.local_free[cls]; \
    if (__builtin_expect(hdr == NULL, 0)) \
        return pion_box_slow_n(v0, v1, v2, v3, v4, (uint32_t)(n) << 16 | meta); \
    g_main_slab.local_free[cls] = pion_slab_get_next(hdr); \
    uint32_t dm = (meta >> 4) & ((1u << (n)) - 1u); \
    hdr->owner_tid = 1u; \
    hdr->local_rc = 1; \
    atomic_init(&hdr->shared_rc, 0); \
    hdr->type_tag = (uint16_t)(meta & 15u); \
    hdr->flags = (uint16_t)(PION_FLAG_SLAB | (cls << PION_FLAG_SLAB_CLS_SHIFT) | (dm ? PION_FLAG_DROP_MASK : 0u)); \
    hdr->drop_fn = (PionDropFn)(uintptr_t)dm; \
    uint64_t *p = (uint64_t *)(void *)(hdr + 1); \
    STORES; \
    return p
#else
/* No ST slab (ASan, PION_TEST_NO_SLAB) or profiling: the slow path itself. */
#define PION_BOX_BODY(n, STORES, v0, v1, v2, v3, v4) \
    return pion_box_slow_n(v0, v1, v2, v3, v4, (uint32_t)(n) << 16 | meta)
#endif

/* Targets of the pion_box<n>_m<hex> stubs: external (so they keep their names
 * and signatures for the asm below) but hidden on ELF and Mach-O. Not `used`:
 * that marks them no-dead-strip on Mach-O and retained on ELF, so every
 * program would carry them. */
#define PION_BOX_ENTRY PION_HIDDEN PION_NOINLINE

PION_NOINLINE PION_HOT void *pion_box1(uint32_t meta, uint64_t v0) {
    PION_BOX_BODY(1, p[0] = v0, v0, 0u, 0u, 0u, 0u);
}

PION_BOX_ENTRY PION_HOT void *pion_box2_r(uint64_t v0, uint64_t v1, uint32_t meta) {
    PION_BOX_BODY(2, p[0] = v0; p[1] = v1, v0, v1, 0u, 0u, 0u);
}

PION_BOX_ENTRY PION_HOT void *pion_box3_r(uint64_t v0, uint64_t v1, uint64_t v2, uint32_t meta) {
    PION_BOX_BODY(3, p[0] = v0; p[1] = v1; p[2] = v2, v0, v1, v2, 0u, 0u);
}

PION_BOX_ENTRY PION_HOT void *pion_box4_r(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint32_t meta) {
    PION_BOX_BODY(4, p[0] = v0; p[1] = v1; p[2] = v2; p[3] = v3, v0, v1, v2, v3, 0u);
}

PION_BOX_ENTRY PION_HOT void *pion_box5_r(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4,
                                          uint32_t meta) {
    PION_BOX_BODY(5, p[0] = v0; p[1] = v1; p[2] = v2; p[3] = v3; p[4] = v4, v0, v1, v2, v3, v4);
}

/* C ABI / older-compiler entries (meta first): a register shuffle and a tail
 * branch to pion_box<n>_r. */
PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void *pion_box2(uint32_t meta, uint64_t v0, uint64_t v1) {
    return pion_box2_r(v0, v1, meta);
}

PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void *pion_box3(uint32_t meta, uint64_t v0, uint64_t v1, uint64_t v2) {
    return pion_box3_r(v0, v1, v2, meta);
}

PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void *pion_box4(uint32_t meta, uint64_t v0, uint64_t v1, uint64_t v2,
                                                     uint64_t v3) {
    return pion_box4_r(v0, v1, v2, v3, meta);
}

PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void *pion_box5(uint32_t meta, uint64_t v0, uint64_t v1, uint64_t v2,
                                                     uint64_t v3, uint64_t v4) {
    return pion_box5_r(v0, v1, v2, v3, v4, meta);
}
#undef PION_BOX_BODY
#undef PION_BOX_ENTRY

/* Constant-meta entry stubs pion_box<n>_m<hex> (SPEC.md §4.2): the compiler
 * calls one in place of pion_box<n>_r(..., w <meta>) for the 16 (n, meta) pairs
 * below (compiler/src/core/qbe_p2.pion, qbe_box_spec_sym), which saves the
 * meta load and one argument register at each call site. A stub loads meta
 * into the register after the slots and branches to pion_box<n>_r, whose
 * first test sends a borrowed slot (meta >= 512) to the slow path. Each stub
 * is its own section (ELF, COFF) or atom (Mach-O), so a program links only
 * the ones it calls. X(n, hex, meta, target, meta register on arm64 / x86_64
 * ELF / Win64 when in a register). */
#define PION_BOX_SPECS(X) \
    X(2, 0004, 4u, pion_box2_r, w2, edx, r8d) \
    X(2, 0005, 5u, pion_box2_r, w2, edx, r8d) \
    X(2, 0006, 6u, pion_box2_r, w2, edx, r8d) \
    X(2, 0014, 20u, pion_box2_r, w2, edx, r8d) \
    X(2, 0025, 37u, pion_box2_r, w2, edx, r8d) \
    X(2, 0034, 52u, pion_box2_r, w2, edx, r8d) \
    X(2, 0426, 1062u, pion_box2_r, w2, edx, r8d) \
    X(3, 0045, 69u, pion_box3_r, w3, ecx, r9d) \
    X(3, 0065, 101u, pion_box3_r, w3, ecx, r9d) \
    X(3, 0074, 116u, pion_box3_r, w3, ecx, r9d) \
    X(3, 0c66, 3174u, pion_box3_r, w3, ecx, r9d) \
    X(4, 0004, 4u, pion_box4_r, w4, r8d, -) \
    X(4, 00e5, 229u, pion_box4_r, w4, r8d, -) \
    X(4, 1ce6, 7398u, pion_box4_r, w4, r8d, -) \
    X(5, 01e5, 485u, pion_box5_r, w5, r9d, -) \
    X(5, 3de6, 15846u, pion_box5_r, w5, r9d, -)
#define PION_BOX_ARGS2 v0, v1
#define PION_BOX_ARGS3 v0, v1, v2
#define PION_BOX_ARGS4 v0, v1, v2, v3
#define PION_BOX_ARGS5 v0, v1, v2, v3, v4
#define PION_BOX_PARAMS2 uint64_t v0, uint64_t v1
#define PION_BOX_PARAMS3 uint64_t v0, uint64_t v1, uint64_t v2
#define PION_BOX_PARAMS4 uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3
#define PION_BOX_PARAMS5 uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3, uint64_t v4
/* Plain C entry: what a target without an asm stub (or Win64 n = 4, 5, whose
 * meta goes on the stack) compiles; -ffunction-sections keeps each apart. */
#define PION_BOX_C_STUB(n, hex, meta, target) \
    PION_HIDDEN PION_NOINLINE PION_MINSIZE void *pion_box##n##_m##hex(PION_BOX_PARAMS##n) { \
        return target(PION_BOX_ARGS##n, meta); \
    }
#if !defined(PION_MODEL_CHECK) && defined(__aarch64__)
#ifdef _WIN32
#define PION_BOX_ASM(n, hex, meta, target, a64, x64, w64) \
    PION_COFF_RCSTUB("pion_box" #n "_m" #hex, ".p2align 2\n") \
    "mov " #a64 ", #0x" #hex "\nb " #target "\n"
#define PION_BOX_ASM_BEGIN ""
#define PION_BOX_ASM_END ".text\n"
#elif defined(__APPLE__)
#define PION_BOX_ASM(n, hex, meta, target, a64, x64, w64) \
    ".p2align 2\n.globl _pion_box" #n "_m" #hex "\n.private_extern _pion_box" #n "_m" #hex "\n" \
    "_pion_box" #n "_m" #hex ":\n" \
    "mov " #a64 ", #0x" #hex "\nb _" #target "\n"
#define PION_BOX_ASM_BEGIN ".text\n"
#define PION_BOX_ASM_END ""
#else
#define PION_BOX_ASM(n, hex, meta, target, a64, x64, w64) \
    ".section .text.pion_box" #n "_m" #hex ",\"ax\",%progbits\n.p2align 2\n" \
    ".globl pion_box" #n "_m" #hex "\n.hidden pion_box" #n "_m" #hex "\n" \
    ".type pion_box" #n "_m" #hex ", %function\n" \
    "pion_box" #n "_m" #hex ":\nmov " #a64 ", #0x" #hex "\nb " #target "\n" \
    ".size pion_box" #n "_m" #hex ", 8\n"
#define PION_BOX_ASM_BEGIN ".pushsection .text\n"
#define PION_BOX_ASM_END ".popsection\n"
#endif
__asm__(PION_BOX_ASM_BEGIN PION_BOX_SPECS(PION_BOX_ASM) PION_BOX_ASM_END);
#elif !defined(PION_MODEL_CHECK) && defined(__x86_64__) && defined(_WIN32)
/* Win64: slots in rcx, rdx, r8, r9, then the stack; n = 2, 3 put meta in a
 * register and tail-branch, n = 4, 5 are C entries (meta on the stack). */
#define PION_BOX_ASM_W2(n, hex, meta, target, a64, x64, w64) \
    PION_COFF_RCSTUB("pion_box" #n "_m" #hex, "") \
    "movl $0x" #hex ", %" #w64 "\njmp " #target "\n"
#define PION_BOX_ASM_W3 PION_BOX_ASM_W2
#define PION_BOX_ASM_W4(n, hex, meta, target, a64, x64, w64)
#define PION_BOX_ASM_W5 PION_BOX_ASM_W4
#define PION_BOX_ASM_W(n, hex, meta, target, a64, x64, w64) \
    PION_BOX_ASM_W##n(n, hex, meta, target, a64, x64, w64)
__asm__(PION_BOX_SPECS(PION_BOX_ASM_W) ".text\n");
#define PION_BOX_C_W2(n, hex, meta, target)
#define PION_BOX_C_W3 PION_BOX_C_W2
#define PION_BOX_C_W4 PION_BOX_C_STUB
#define PION_BOX_C_W5 PION_BOX_C_STUB
#define PION_BOX_C_W(n, hex, meta, target, a64, x64, w64) PION_BOX_C_W##n(n, hex, meta, target)
PION_BOX_SPECS(PION_BOX_C_W)
#elif !defined(PION_MODEL_CHECK) && defined(__x86_64__) && !defined(__APPLE__)
/* x86_64 ELF: hidden, so a call never goes through a PLT entry; only direct
 * calls reach them, so no endbr64. */
#define PION_BOX_ASM(n, hex, meta, target, a64, x64, w64) \
    ".section .text.pion_box" #n "_m" #hex ",\"ax\",@progbits\n" \
    ".globl pion_box" #n "_m" #hex "\n.hidden pion_box" #n "_m" #hex "\n" \
    ".type pion_box" #n "_m" #hex ", @function\n" \
    "pion_box" #n "_m" #hex ":\nmovl $0x" #hex ", %" #x64 "\njmp " #target "@PLT\n" \
    ".size pion_box" #n "_m" #hex ", .-pion_box" #n "_m" #hex "\n"
__asm__(".pushsection .text\n" PION_BOX_SPECS(PION_BOX_ASM) ".popsection\n");
#else
#define PION_BOX_C(n, hex, meta, target, a64, x64, w64) PION_BOX_C_STUB(n, hex, meta, target)
PION_BOX_SPECS(PION_BOX_C)
#undef PION_BOX_C
#endif
#if !defined(PION_MODEL_CHECK) && defined(__aarch64__)
#undef PION_BOX_ASM
#undef PION_BOX_ASM_BEGIN
#undef PION_BOX_ASM_END
#elif !defined(PION_MODEL_CHECK) && defined(__x86_64__) && defined(_WIN32)
#undef PION_BOX_ASM_W2
#undef PION_BOX_ASM_W3
#undef PION_BOX_ASM_W4
#undef PION_BOX_ASM_W5
#undef PION_BOX_ASM_W
#undef PION_BOX_C_W2
#undef PION_BOX_C_W3
#undef PION_BOX_C_W4
#undef PION_BOX_C_W5
#undef PION_BOX_C_W
#elif !defined(PION_MODEL_CHECK) && defined(__x86_64__) && !defined(__APPLE__)
#undef PION_BOX_ASM
#endif
#undef PION_BOX_C_STUB
#undef PION_BOX_SPECS
#undef PION_BOX_ARGS2
#undef PION_BOX_ARGS3
#undef PION_BOX_ARGS4
#undef PION_BOX_ARGS5
#undef PION_BOX_PARAMS2
#undef PION_BOX_PARAMS3
#undef PION_BOX_PARAMS4
#undef PION_BOX_PARAMS5

static PionWorklist g_imm_roots;

PION_MINSIZE void pion_enter_mt(void) {
#if PION_USE_SLAB
    atomic_store_explicit(&g_slab_vm.tls_op_fn, pion_slab_tls_op_cold, memory_order_release);
#ifdef PION_SLAB_VM
    pion_slab_arm();
#else
    atomic_store_explicit(&g_slab_vm.remote_pop_fn, pion_slab_pop_remote_cold, memory_order_release);
#endif
#endif
    uint32_t st = 0u;
    if (atomic_compare_exchange_strong_explicit(&g_pion_mt, &st, 1u, memory_order_acq_rel, memory_order_acquire)) {
        PionThreadTLS *tls = pion_tls_raw();
        /* Keep an existing #thread_local claim on tid 1 and the main slab.
         * A different caller borrows tid 1 only to freeze roots. */
        uint32_t own = tls->tid == 1u ||
            !atomic_exchange_explicit(&g_tl.st_bound, 1u, memory_order_acq_rel);
        tls->tid = 1u;
#if PION_USE_SLAB
        if (own && tls->slab == NULL) tls->slab = &g_main_slab;
#endif
        atomic_store_explicit(&pion_mt_flag, 1u, memory_order_release);
        uint32_t key = atomic_load_explicit(&pion_rc_key, memory_order_relaxed);
        atomic_store_explicit(&pion_rc_key, key & ~1u, memory_order_relaxed);
        void **roots = g_imm_roots.q;
        uint32_t n = g_imm_roots.len;
        g_imm_roots.q = NULL;
        g_imm_roots.len = 0u;
        g_imm_roots.cap = 0u;
        void **p = roots;
#if defined(PION_MODEL_CHECK) && MC_MUTANT == 1
        atomic_store_explicit(&g_pion_mt, 2u, memory_order_release);
        PION_MC_JITTER();
#endif
        while (n--) {
            /* Deep-freeze reachable children (keeping ST-populated entries
             * reclaimable when later removed), then immortalize only the root. */
            void *r = *p++;
            pion_rc_freeze(r);
            PionHeader *hdr = pion_hdr(r);
            hdr->local_rc = 0;
            (void)atomic_fetch_or_explicit(PION_HDR_AFLAGS(hdr), PION_FLAG_IMMORTAL, memory_order_relaxed);
        }
        pion_rt_free(roots);
        if (!own) tls->tid = 0u;
#if !defined(PION_MODEL_CHECK) || MC_MUTANT != 1
        atomic_store_explicit(&g_pion_mt, 2u, memory_order_release);
#endif
        return;
    }
    /* Another thread is switching: its roots are not all immortal yet. The
     * switch calls only freeze functions, which never enter here. */
    while (st != 2u) {
#if defined(PION_MODEL_CHECK)
        PION_MC_SPIN_ASSUME((st = atomic_load_explicit(&g_pion_mt, memory_order_acquire)) == 2u);
#elif defined(_WIN32)
        Sleep(0);
#else
        sched_yield();
#endif
#if !defined(PION_MODEL_CHECK) || !defined(__GENMC__)
        st = atomic_load_explicit(&g_pion_mt, memory_order_acquire);
#endif
    }
}

static PION_MINSIZE void pion_thread_exit(void *arg) {
    PionThreadExit *ed = (PionThreadExit *)arg;
#if PION_TP_CACHE
    if (ed->tp_slot >= 0) {
        g_tp_cache[ed->tp_slot].tls = NULL;
        atomic_store_explicit(&g_tp_cache[ed->tp_slot].tp, (uintptr_t)0u, memory_order_release);
    }
#endif
    /* Runs on the exiting thread, whose TLS block may already be a fresh one
     * (macOS): restore the owner identity from the hook data. */
    PionThreadTLS *tls = pion_tls_raw();
    tls->tid = ed->tid;
#if PION_USE_SLAB
    tls->slab = ed->slab;
#endif
    /* Drop #thread_local objects while the slab is live; later accesses trap. */
    tls->tl = (PionTlSlot *)(uintptr_t)1u;
    tls->tl_cap = 0u;
#if PION_TP_CACHE
    tls->ed = ed;
#else
    tls->ed = NULL;
#endif
    for (uint32_t i = 0; i < ed->tl_cap; i++) {
        if (ed->tl[i].st == 3u) pion_rc_dec((void *)(uintptr_t)ed->tl[i].val);
    }
    pion_rt_free(ed->tl);
    if (ed->tl_cap) pion_heap_uncharge((size_t)ed->tl_cap * sizeof(PionTlSlot));
#if PION_TP_CACHE
    tls->ed = NULL;
#endif
#if PION_USE_SLAB
    tls->slab = NULL;
    if (ed->slab) {
        PionSlabTlsOpFn op = atomic_load_explicit(&g_slab_vm.tls_op_fn, memory_order_acquire);
        if (op) (void)op(ed->slab);
    }
#endif
    pion_rt_free(ed);
    /* Later host destructors may still see this TLS block. Clear the ST
     * identity before releasing it. The host must synchronize with exit. */
    if (tls->tid == 1u && !atomic_load_explicit(&g_pion_mt, memory_order_acquire)) {
        tls->tid = 0u;
        atomic_store_explicit(&g_tl.st_bound, 0u, memory_order_release);
    }
}

#ifdef _WIN32
/* PE TLS callback (.CRT$XLB runs before the CRT's own XLC/XLD callbacks):
 * DLL_THREAD_DETACH comes only on the exiting OS thread itself, never for
 * fibers or other threads. */
static VOID NTAPI pion_tls_callback(PVOID h, DWORD reason, PVOID reserved) {
    (void)h;
    (void)reserved;
    if (reason != DLL_THREAD_DETACH) return;
    PionThreadExit *ed = tls_state.ed;
    if (ed) pion_thread_exit(ed);
}
#ifdef _MSC_VER
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:pion_tls_callback_p")
#pragma section(".CRT$XLB", read)
__declspec(allocate(".CRT$XLB")) const PIMAGE_TLS_CALLBACK pion_tls_callback_p = pion_tls_callback;
#else
__attribute__((section(".CRT$XLB"), used)) const PIMAGE_TLS_CALLBACK pion_tls_callback_p = pion_tls_callback;
#endif
#endif

static PION_NOINLINE PION_COLD PION_MINSIZE uint64_t pion_tl_slow(uint32_t *id_cell, uint64_t (*init_fn)(void), int32_t is_obj) {
    PionThreadTLS *tls = pion_tls_raw();
    _Atomic uint32_t *cell = (_Atomic uint32_t *)id_cell;
    uint32_t id = atomic_load_explicit(cell, memory_order_relaxed);
    if (!id) {
        uint32_t fresh = atomic_fetch_add_explicit(&g_tl.next_id, 1u, memory_order_relaxed);
        if (atomic_compare_exchange_strong_explicit(cell, &id, fresh, memory_order_relaxed, memory_order_relaxed)) id = fresh;
    }
    PionTlSlot *s = tls->tl;
    uint32_t cap = tls->tl_cap;
    if ((uintptr_t)s == 1u) PION_FAIL(tl_bad);
    if (id > cap) {
        /* First use on this thread. Claim tid 1 and the main slab if still
         * in ST and unbound, or enter MT if another thread holds the claim.
         * pion_tls_mt installs the exit hook and assigns a tid if needed. */
        if (!s) {
            if (!atomic_load_explicit(&g_pion_mt, memory_order_acquire) &&
                !atomic_exchange_explicit(&g_tl.st_bound, 1u, memory_order_acq_rel)) {
                tls->tid = 1u;
#if PION_USE_SLAB
                atomic_store_explicit(&g_slab_vm.tls_op_fn, pion_slab_tls_op_cold, memory_order_release);
                tls->slab = &g_main_slab;
#endif
            } else {
                pion_enter_mt();
            }
            (void)pion_tls_mt();
        }
        uint32_t ncap = (id + 7u) & ~7u;
        pion_heap_charge((size_t)(ncap - cap) * sizeof(PionTlSlot));
        s = (PionTlSlot *)PION_RT_REALLOC(s, (size_t)ncap * sizeof(PionTlSlot));
        if (!s) pion_oom();
        memset(s + cap, 0, (size_t)(ncap - cap) * sizeof(PionTlSlot));
        tls->tl = s;
        tls->tl_cap = ncap;
        tls->ed->tl = s;
        tls->ed->tl_cap = ncap;
    }
    s += id - 1u;
    if (s->st == 1u) PION_FAIL(tl_bad);
    if (!s->st) {
        s->st = 1u;
        uint64_t v = init_fn();
        s = tls->tl + (id - 1u); /* init_fn may have grown the slot array */
        s->val = v;
        s->st = 2u | (uint32_t)is_obj; /* is_obj is 0 or 1 */
    }
    return s->val;
}

/* Borrowed bits of the calling thread's #thread_local value (caller retains). */
PION_HOT uint64_t pion_tl_get(uint32_t *id_cell, uint64_t (*init_fn)(void), int32_t is_obj) {
    PionThreadTLS *tls = PION_TLS_HOT();
    uint32_t i = atomic_load_explicit((_Atomic uint32_t *)id_cell, memory_order_relaxed) - 1u;
    PionTlSlot *s;
    if (__builtin_expect(i < tls->tl_cap && (s = tls->tl + i)->st >= 2u, 1)) return s->val;
    return pion_tl_slow(id_cell, init_fn, is_obj);
}

PION_MINSIZE void pion_once_call(uint32_t *guard, void (*init_fn)(void)) {
    _Atomic uint32_t *ag = (_Atomic uint32_t *)guard;
    if (atomic_load_explicit(ag, memory_order_acquire) == 1u) return;
    PionThreadTLS *tls = PION_TLS_HOT();
    /* A running initializer calls back into its own package: go on. The thread
     * is told by its own list, not by `pion_cur_tid()`, which is 1 on every
     * thread until `pion_enter_mt()`. */
    for (PionOnceFrame *f = tls->once; f; f = f->up) {
        if (f->guard == guard) return;
    }
    for (;;) {
        uint32_t cur = 0u;
        if (atomic_compare_exchange_strong_explicit(
                ag, &cur, 2u, memory_order_acquire, memory_order_acquire)) {
            PionOnceFrame f = { guard, tls->once };
            tls->once = &f;
            init_fn();
            tls->once = f.up;
            atomic_store_explicit(ag, 1u, memory_order_release);
            return;
        }
        if (cur == 1u) return;
#if defined(PION_MODEL_CHECK)
        PION_MC_SPIN_ASSUME(atomic_load_explicit(ag, memory_order_acquire) == 1u);
#elif defined(_WIN32)
        Sleep(0);
#else
        sched_yield();
#endif
    }
}

enum {
    PION_RC_OP_DEC = 0,
    PION_RC_OP_INC = 1,
    PION_RC_OP_FREEZE = 2,
    PION_RC_OP_IMM = 3
};

/* Resolve the global RC entrypoint once per container traversal so callers pass
 * a small integer op instead of materializing per-callsite PIC GOT relocations,
 * while keeping the inner traversal loops identical to direct fn pointers. */
static PION_NOINLINE PION_MINSIZE_WHOLE PionDropFn pion_rc_op_fn(int op) {
    if (op == PION_RC_OP_DEC) return pion_rc_dec;
    if (op == PION_RC_OP_INC) return pion_rc_inc;
    if (op == PION_RC_OP_FREEZE) return pion_rc_freeze;
    return pion_rc_immortalize;
}

static PION_NOINLINE PION_MINSIZE void pion_arr_foreach_obj_from(PionArray *a, int64_t start, int op);
#define pion_arr_foreach_obj(a, op) pion_arr_foreach_obj_from((a), 0, (op))

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_map_foreach_obj(PionMap *m, int op) {
    PionDropFn fn = pion_rc_op_fn(op);
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->entries[i].state == 1) {
            if (!m->key_is_int) fn(m->entries[i].key);
            if (m->val_is_obj) fn((void *)(uintptr_t)m->entries[i].val);
        }
    }
}

static PION_MINSIZE void pion_slots_freeze(void *base, uint64_t mask) {
    void **slots = (void **)base;
    while (mask) {
        unsigned idx = (unsigned)__builtin_ctzll(mask);
        mask &= mask - 1u;
        void *child = slots[idx];
        if (child) pion_rc_freeze(child);
    }
}

static PION_NOINLINE PION_MINSIZE void pion_freeze_children(
    PionThreadTLS *tls, void *obj, int immortal) {
    PionHeader *hdr = pion_hdr(obj);
    uint16_t flags = PION_HDR_FLAGS(hdr);
    if (!hdr->drop_fn && !(flags & PION_FLAG_CLO_FREEZE)) {
        return;
    }
    PionWorklist *wl = &tls->freeze;
    uint32_t d = wl->depth;
    if (__builtin_expect(d >= 64u, 0)) {
        pion_wl_push(wl, (void *)((uintptr_t)obj | (uintptr_t)immortal));
        return;
    }
    wl->depth = d + 1u;
    void *cur = obj;
    PionHeader *ch = hdr;
    uint16_t cf = flags;
    int ci = immortal;
    for (;;) {
        if (ch->type_tag == PION_TAG_MAP) {
            pion_map_foreach_obj((PionMap *)cur, PION_RC_OP_FREEZE + ci);
        } else if (ch->type_tag == PION_TAG_ARRAY) {
            pion_arr_foreach_obj((PionArray *)cur, PION_RC_OP_FREEZE + ci);
        } else if ((cf & PION_FLAG_DROP_MASK) && ch->drop_fn) {
            pion_slots_freeze(cur, (uint64_t)(uintptr_t)ch->drop_fn);
        } else if ((cf & PION_FLAG_DROP_OPS) && ch->drop_fn) {
            PionDropFn fz = ((const PionTypeOps *)(const void *)ch->drop_fn)->freeze;
            if (fz) fz(cur);
        } else if (cf & PION_FLAG_CLO_FREEZE) {
            ((PionDropFn *)cur)[1](cur);
        }
        if (__builtin_expect(d != 0u || wl->len == 0u, 1)) break;
        uintptr_t item = (uintptr_t)wl->q[--wl->len];
        cur = (void *)(item & ~(uintptr_t)1u);
        ch = pion_hdr(cur);
        cf = PION_HDR_FLAGS(ch);
        ci = (int)(item & 1u);
    }
    wl->depth = d;
    if (__builtin_expect(d == 0u && wl->q != NULL, 0)) {
        pion_rt_free(wl->q);
        wl->q = NULL;
        wl->cap = 0u;
    }
}

PION_NOINLINE PION_MINSIZE_WHOLE void pion_rc_freeze(void *obj) {
    if (!obj) return;
    PionHeader *hdr = pion_hdr(obj);
    if (PION_HDR_IMMORTAL(hdr) || hdr->owner_tid == 0) {
#ifdef PION_PROF
        if (PION_HDR_IMMORTAL(hdr) && PION_PROF_ACTIVE(PION_PROF_RC)) {
            pion_prof_on_rc_freeze(hdr->type_tag, 1);
        }
#endif
        return;
    }
#if PION_USE_SLAB
    atomic_store_explicit(&g_slab_vm.remote_pop_fn, pion_slab_pop_remote_cold, memory_order_release);
#endif
    uint32_t mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    PionThreadTLS *tls = __builtin_expect(!mt, 1) ? &g_main_tls : pion_tls_raw();
    tls->map_hint.map = NULL;
    uint32_t cur_tid = __builtin_expect(!mt, 1) ? 1u : tls->tid;
    if (__builtin_expect(cur_tid == 0u || hdr->owner_tid != cur_tid, 0)) {
        PION_FAIL(rc_owner);
    }
    /* No other thread counts an unfrozen object, so shared_rc is ours alone. */
    uint64_t rc = (uint64_t)atomic_load_explicit(&hdr->shared_rc, memory_order_relaxed) + hdr->local_rc;
    if (__builtin_expect(rc >= PION_RC_MAX, 0)) PION_FAIL(rc_overflow);
    hdr->local_rc = 0;
    atomic_store_explicit(&hdr->shared_rc, (uint32_t)rc, memory_order_relaxed);
    hdr->flags = (uint16_t)((hdr->flags & (uint16_t)~PION_FLAG_DEFERRED_IMM) | PION_FLAG_FROZEN);
    hdr->owner_tid = 0;
    pion_freeze_children(tls, obj, 0);
}

PION_MINSIZE_WHOLE void pion_rc_immortalize(void *obj) {
    if (!obj) return;
    PionHeader *hdr = pion_hdr(obj);
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    if (__builtin_expect(!mt && hdr->owner_tid != 0u, 1)) {
        if (hdr->flags & PION_FLAG_DEFERRED_IMM) return;
        hdr->local_rc = 0x40000000u;
        hdr->flags = (uint16_t)(hdr->flags | PION_FLAG_DEFERRED_IMM);
        pion_wl_push(&g_imm_roots, obj);
        return;
    }
    if (PION_HDR_IMMORTAL(hdr)) return; /* static objects may be read-only: no store */
    /* An object that is already frozen (a `Mutex`, a child of a shared value) may
     * be marked by several threads at once: one of them gets to do the rest. */
    if (atomic_fetch_or_explicit(PION_HDR_AFLAGS(hdr), PION_FLAG_FROZEN | PION_FLAG_IMMORTAL,
                                 memory_order_acq_rel) & PION_FLAG_IMMORTAL) return;
    if (hdr->owner_tid != 0u) {
        hdr->owner_tid = 0;
        hdr->local_rc = 0;
    }
    PionThreadTLS *tls = __builtin_expect(!mt, 1) ? &g_main_tls : pion_tls_raw();
    tls->map_hint.map = NULL;
    pion_freeze_children(tls, obj, 1);
}

/* Native class-2 mutable `!Send` top-level global read guard: `slot[1]` is 1
 * for static tables and roots published in ST (owned by tid 1).
 * Sequential ST handoffs (`g_pion_mt == 0`), MT owner (`tid == 1`), and
 * dynamically MT-initialized slots (`slot[1] == 0`) load `slot[0]`;
 * foreign threads in MT mode abort before reading `slot[0]` or any header. */
PION_HOT uint64_t pion_rc_mg_load(const uint64_t *slot) {
    if (__builtin_expect(
            slot[1] != 0u &&
            atomic_load_explicit(&g_pion_mt, memory_order_relaxed) != 0u &&
            PION_TLS_HOT()->tid != 1u, 0)) {
        PION_FAIL(mg_owner);
    }
    return slot[0];
}

/* Bodied `extern "C" fn` entry check for a borrowed managed-object parameter
 * (`obj` is 0 or a live handle with a valid `PionHeader` that the caller keeps
 * alive): the same owner rule as `pion_rc_inc`, without touching any count.
 * Frozen (`owner_tid == 0`), immortal, and the calling thread's own objects
 * (tid 1 while single-threaded, so sequential ST handoffs pass) are allowed;
 * a foreign thread whose tid is still 0 never owns an unfrozen object. */
PION_HOT void pion_rc_param_owner(void *obj) {
    if (!obj) return;
    const PionHeader *hdr = pion_hdr(obj);
    uint32_t owner_tid = hdr->owner_tid;
    if (__builtin_expect(owner_tid == 0u, 0)) return;
    uint32_t mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    uint32_t cur_tid = __builtin_expect(!mt, 1) ? 1u : PION_TLS_HOT()->tid;
    if (__builtin_expect(owner_tid == cur_tid, 1)) return;
    if (PION_HDR_IMMORTAL(hdr)) return;
    PION_FAIL(rc_owner);
}

static PION_SIZE_SHARED void pion_adopt(void *container, int64_t val) {
    if (__builtin_expect(pion_hdr(container)->owner_tid == 0, 0)) {
        pion_rc_freeze((void *)(uintptr_t)val);
    }
}

/* Native RC field / boxed-cell store `*(container + off) = val` taking the
 * owned `val`: adopts it into a frozen container (`owner_tid == 0`, e.g. a
 * struct shared through a `Mutex`) and releases the slot's old value. One call
 * replaces the compiler's inline adopt branch + load + store + `pion_rc_dec`. */
PION_NOINLINE PION_HOT void pion_rc_slot_set(void *container, int64_t off, uint64_t val) {
    if (__builtin_expect(pion_hdr(container)->owner_tid == 0u, 0)) {
        pion_rc_freeze((void *)(uintptr_t)val);
    }
    uint64_t *slot = (uint64_t *)((char *)container + off);
    uint64_t old = *slot;
    *slot = val;
    if (old) {
        pion_rc_dec((void *)(uintptr_t)old);
    }
}


/* ============================================================================
 * 2. String
 * ============================================================================ */

static const char pion_digits200[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

static PION_NOINLINE char *pion_fmt_i64_end(int64_t v, char *end) {
    char *p = end;
    int neg = v < 0;
    uint64_t u = neg ? ((uint64_t)(-(v + 1)) + 1ULL) : (uint64_t)v;
    while (u >= 10000ULL) {
        uint64_t q = u / 10000ULL;
        uint32_t r = (uint32_t)(u - q * 10000ULL);
        uint32_t hi = (r / 100u) * 2u;
        uint32_t lo = (r % 100u) * 2u;
        p -= 4;
        memcpy(p, pion_digits200 + hi, 2);
        memcpy(p + 2, pion_digits200 + lo, 2);
        u = q;
    }
    uint32_t u32 = (uint32_t)u;
    if (u32 >= 100u) {
        uint32_t q = u32 / 100u;
        p -= 2;
        memcpy(p, pion_digits200 + (u32 - q * 100u) * 2u, 2);
        u32 = q;
    }
    if (u32 >= 10u) {
        p -= 2;
        memcpy(p, pion_digits200 + u32 * 2u, 2);
    } else {
        *--p = (char)('0' + u32);
    }
    if (neg) *--p = '-';
    return p;
}

static PION_SIZE_SHARED void pion_copy_short(char *dst, const char *src, size_t n) {
    if (__builtin_expect(n <= 16, 1)) {
        if (n >= 8) {
            uint64_t a, b;
            memcpy(&a, src, 8);
            memcpy(&b, src + n - 8, 8);
            memcpy(dst, &a, 8);
            memcpy(dst + n - 8, &b, 8);
        } else if (n >= 4) {
            uint32_t a, b;
            memcpy(&a, src, 4);
            memcpy(&b, src + n - 4, 4);
            memcpy(dst, &a, 4);
            memcpy(dst + n - 4, &b, 4);
        } else if (n >= 2) {
            uint16_t a, b;
            memcpy(&a, src, 2);
            memcpy(&b, src + n - 2, 2);
            memcpy(dst, &a, 2);
            memcpy(dst + n - 2, &b, 2);
        } else if (n == 1) {
            dst[0] = src[0];
        }
        return;
    }
    memcpy(dst, src, n);
}

static _Noreturn PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_die_len(void) {
    PION_FAIL(length);
}

PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE_WHOLE PionString *pion_str_alloc_checked(int64_t len) {
    if (__builtin_expect((uint64_t)len > (uint64_t)PION_MAX_CONTAINER_LEN, 0)) {
        pion_die_len();
    }
    PionString *out = (PionString *)pion_alloc_uninit(
        (uint32_t)(sizeof(PionString) + (size_t)len + 1), PION_TAG_STRING, NULL);
    out->len = len;
    out->data[len] = '\0';
    return out;
}

/* Relies on the supported native target ABI layout matching PionHeader and
 * PION_STATIC_STRING_DEF (runtime/pion_rt.h:120-132, SPEC.md §4.1); not a
 * guarantee of strict UB-freeness on arbitrary C11 implementations. */
typedef struct PionImmStr {
    PionHeader hdr;
    int64_t len;
    char data[8];
} PionImmStr;

_Static_assert(offsetof(PionImmStr, len) == sizeof(PionHeader),
               "PionImmStr.len must follow PionHeader");
_Static_assert(offsetof(PionImmStr, data) == sizeof(PionHeader) + offsetof(PionString, data),
               "PionImmStr.data must match PionString.data");

static const PionImmStr g_pion_empty_str = {
    { 0u, 1u, 1u, PION_TAG_STRING,
      (uint16_t)(PION_FLAG_FROZEN | PION_FLAG_IMMORTAL | PION_FLAG_DEEP_FROZEN), NULL },
    0,
    { '\0' }
};
static PionImmStr g_pion_ascii_strs[128];
static _Atomic uint32_t g_pion_ascii_init;

#ifdef PION_TEST_IMMORTAL_ASCII_HOOK
void (*pion_test_immortal_ascii_init_hook)(void);
#endif

static PION_NOINLINE PION_COLD PION_MINSIZE PION_SEC_BASE void *pion_ascii_str_init_slow(unsigned char c) {
    uint32_t expected = 0u;
    if (!atomic_compare_exchange_strong_explicit(
            &g_pion_ascii_init, &expected, 1u,
            memory_order_acq_rel, memory_order_acquire)) {
        if (expected != 2u) return NULL;
    } else {
        for (uint32_t i = 0u; i < 128u; i++) {
            PionImmStr *entry = &g_pion_ascii_strs[i];
            memcpy(&entry->hdr, &g_pion_empty_str.hdr, sizeof(PionHeader));
            atomic_init(&entry->hdr.shared_rc, 1u);
            entry->len = 1;
            entry->data[0] = (char)i;
            entry->data[1] = '\0';
        }
#ifdef PION_TEST_IMMORTAL_ASCII_HOOK
        if (pion_test_immortal_ascii_init_hook) pion_test_immortal_ascii_init_hook();
#endif
        atomic_store_explicit(&g_pion_ascii_init, 2u, memory_order_release);
    }
    return (void *)&g_pion_ascii_strs[c].len;
}

PION_NOINLINE PION_HOT void *pion_str_from_cstr(const char *s, int64_t len) {
    if (!s) {
        len = 0;
    } else if (len < 0) {
        len = (int64_t)strlen(s);
    }
    if (len == 0) {
        return (void *)&g_pion_empty_str.len;
    }
    if (len == 1 && (unsigned char)s[0] < 128u) {
        unsigned char c = (unsigned char)s[0];
        void *imm = __builtin_expect(
                        atomic_load_explicit(&g_pion_ascii_init, memory_order_acquire) == 2u, 1)
                        ? (void *)&g_pion_ascii_strs[c].len
                        : pion_ascii_str_init_slow(c);
        if (__builtin_expect(imm != NULL, 1)) {
            return imm;
        }
    }
#if defined(__OPTIMIZE_SIZE__) && !defined(__clang__)
    PionString *str = pion_str_alloc_checked(len);
    if (len > 0 && s) {
        pion_copy_short(str->data, s, (size_t)len);
    }
#else
    if (__builtin_expect((uint64_t)len > (uint64_t)PION_MAX_CONTAINER_LEN, 0)) {
        pion_die_len();
    }
    uint32_t payload_size = (uint32_t)(sizeof(PionString) + (size_t)len + 1);
    PionString *str = (PionString *)pion_alloc_uninit(payload_size, PION_TAG_STRING, NULL);
    str->len = len;
    if (len > 0 && s) {
        pion_copy_short(str->data, s, (size_t)len);
    }
    str->data[len] = '\0';
#endif
    return str;
}

PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE void *pion_empty_str(void) {
    return (void *)&g_pion_empty_str.len;
}

PION_MINSIZE int64_t pion_str_len(void *s) {
    if (!s) return 0;
    return ((PionString *)s)->len;
}

PION_MINSIZE int32_t pion_str_byte_at(void *s, int64_t idx) {
    PionString *str = (PionString *)s;
    if (__builtin_expect(!str || (uint64_t)idx >= (uint64_t)str->len, 0)) {
        PION_FAIL(str_index);
    }
    return (int32_t)(unsigned char)str->data[idx];
}

static PION_NOINLINE PION_HOT void pion_copy_small(char *dst, const char *src, size_t n) {
    pion_copy_short(dst, src, n);
}

PION_HOT void *pion_str_concat(void *a, void *b) {
    PionString *sa = (PionString *)a;
    PionString *sb = (PionString *)b;
    int64_t la = sa ? sa->len : 0;
    int64_t lb = sb ? sb->len : 0;
    if (__builtin_expect((uint64_t)la > (uint64_t)PION_MAX_CONTAINER_LEN ||
                         (uint64_t)lb > (uint64_t)(PION_MAX_CONTAINER_LEN - la), 0)) {
        pion_die_len();
    }
    int64_t total = la + lb;
    if (__builtin_expect(total == 0, 0)) {
        return pion_empty_str();
    }
#if defined(__OPTIMIZE_SIZE__) && !defined(__clang__)
    PionString *out = pion_str_alloc_checked(total);
#else
    PionString *out = (PionString *)pion_alloc_uninit(
        (uint32_t)(sizeof(PionString) + (size_t)total + 1), PION_TAG_STRING, NULL);
    out->len = total;
#endif
    if (la > 0) pion_copy_small(out->data, sa->data, (size_t)la);
    if (lb > 0) pion_copy_small(out->data + la, sb->data, (size_t)lb);
    out->data[total] = '\0';
    return out;
}

/* One-allocation concatenation of n parts: PionString pointers (NULL = empty) or, with
 * spans, PionStrSpan pairs. Reads only each part's len bytes and never changes a part's
 * reference count; the aggregate length is checked before allocating. */
static PION_NOINLINE PION_MINSIZE_BULK void *pion_concat_parts(int64_t n, const void *parts, int spans) {
    int64_t total = 0;
    char *dst = NULL;
    PionString *out = NULL;
    for (int pass = 0; pass < 2; pass++) {
        for (int64_t i = 0; i < n; i++) {
            const char *data;
            int64_t len;
            if (spans) {
                data = ((const PionStrSpan *)parts)[i].data;
                len = ((const PionStrSpan *)parts)[i].len;
            } else {
                const PionString *s = ((PionString *const *)parts)[i];
                data = s ? s->data : NULL;
                len = s ? s->len : 0;
            }
            if (pass == 0) {
                if ((uint64_t)len > (uint64_t)(PION_MAX_CONTAINER_LEN - total)) pion_die_len();
                total += len;
            } else if (len > 0) {
                memcpy(dst, data, (size_t)len);
                dst += len;
            }
        }
        if (pass == 0) {
            out = pion_str_alloc_checked(total);
            dst = out->data;
        }
    }
    return out;
}

PION_HOT void *pion_str_concat_n(int64_t n, void **parts) {
    return pion_concat_parts(n, parts, 0);
}

PION_MINSIZE_WHOLE void *pion_str_concat_spans(int64_t count, const PionStrSpan *parts) {
    return pion_concat_parts(count, parts, 1);
}

/* String `+` chain of n <= 64 parts: slot i is an int64 spelled in decimal when
 * bit i of ints is set, else a PionString pointer (0 = empty); every slot is read
 * as an int64 (one integer ABI, no pointer/integer aliasing). n outside 0..64
 * breaks the compiler's contract and dies like an over-long string. Each int is
 * formatted once, into its own 20-byte stack slot (sign + 19 digits), then one
 * allocation is filled; no part's reference count changes. */
PION_MINSIZE_WHOLE void *pion_str_concat_mix(int64_t n, const int64_t *parts, uint64_t ints) {
    char digits[64 * 20];
    PionStrSpan spans[64];
    if ((uint64_t)n > 64) pion_die_len();
    for (int64_t i = 0; i < n; i++) {
        if ((ints >> i) & 1) {
            char *end = digits + 20 * (i + 1);
            const char *start = pion_fmt_i64_end(parts[i], end);
            spans[i].data = start;
            spans[i].len = (int64_t)(end - start);
        } else {
            const PionString *s = (const PionString *)(intptr_t)parts[i];
            spans[i].data = s ? s->data : NULL;
            spans[i].len = s ? s->len : 0;
        }
    }
    return pion_concat_parts(n, spans, 1);
}

/* Equality of n bytes; n may be 0 and neither buffer is read past n. */
static PION_SIZE_EQ int32_t pion_mem_eq_fast(const char *a, const char *b, size_t n) {
    if (n == 0) return 1;
    if (__builtin_expect(n <= 16, 1)) {
        if (n >= 8) {
            uint64_t a0, b0, a1, b1;
            memcpy(&a0, a, 8);
            memcpy(&b0, b, 8);
            memcpy(&a1, a + n - 8, 8);
            memcpy(&b1, b + n - 8, 8);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0 ? 1 : 0;
        }
        if (n >= 4) {
            uint32_t a0, b0, a1, b1;
            memcpy(&a0, a, 4);
            memcpy(&b0, b, 4);
            memcpy(&a1, a + n - 4, 4);
            memcpy(&b1, b + n - 4, 4);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0 ? 1 : 0;
        }
        if (n >= 2) {
            uint16_t a0, b0, a1, b1;
            memcpy(&a0, a, 2);
            memcpy(&b0, b, 2);
            memcpy(&a1, a + n - 2, 2);
            memcpy(&b1, b + n - 2, 2);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0 ? 1 : 0;
        }
        return a[0] == b[0] ? 1 : 0;
    }
    uint64_t a0, b0;
    memcpy(&a0, a, 8);
    memcpy(&b0, b, 8);
    if (a0 != b0) return 0;
    return memcmp(a + 8, b + 8, n - 8) == 0 ? 1 : 0;
}

static inline int32_t pion_str_eq_fast(const PionString *sa, const PionString *sb) {
    if (sa == sb) return 1;
    if (!sa || !sb) return 0;
    if (sa->len != sb->len) return 0;
    return pion_mem_eq_fast(sa->data, sb->data, (size_t)sa->len);
}

PION_NOINLINE PION_HOT int32_t pion_str_eq(void *a, void *b) {
    return pion_str_eq_fast((const PionString *)a, (const PionString *)b);
}

PION_MINSIZE int32_t pion_str_cmp(void *a, void *b) {
    if (a == b) return 0;
    PionString *sa = (PionString *)a;
    PionString *sb = (PionString *)b;
    int64_t la = sa ? sa->len : 0;
    int64_t lb = sb ? sb->len : 0;
    int64_t min_len = la < lb ? la : lb;
    if (min_len > 0) {
        int r = memcmp(sa->data, sb->data, (size_t)min_len);
        if (r != 0) return r < 0 ? -1 : 1;
    }
    if (la < lb) return -1;
    if (la > lb) return 1;
    return 0;
}

/* A borrowed span is two native words. Validate at the original slice site
 * before evaluating the next operand. Its owner must outlive the copy. */
PION_HOT const char *pion_str_slice_data(const PionString *s, int64_t lo, int64_t hi) {
    if (!s || (uint64_t)lo > (uint64_t)hi || (uint64_t)hi > (uint64_t)s->len)
        PION_FAIL(slice);
    return s->data + lo;
}


PION_HOT void *pion_str_slice(void *s, int64_t start, int64_t end) {
    PionString *str = (PionString *)s;
    if (__builtin_expect(!str || (uint64_t)start > (uint64_t)end || (uint64_t)end > (uint64_t)str->len, 0)) {
        PION_FAIL(slice);
    }
    return pion_str_from_cstr(str->data + start, end - start);
}

PION_HOT void *pion_int_to_str(int64_t v) {
    char tmp[24];
    char *end = tmp + sizeof(tmp);
    char *p = pion_fmt_i64_end(v, end);
    return pion_str_from_cstr(p, (int64_t)(end - p));
}

typedef struct { uint64_t hi; uint64_t lo; } PionU128;

static inline PionU128 pion_umul128(uint64_t a, uint64_t b) {
#if defined(__SIZEOF_INT128__)
    __uint128_t p = (__uint128_t)a * (__uint128_t)b;
    PionU128 r = { (uint64_t)(p >> 64), (uint64_t)p };
    return r;
#else
    uint64_t a0 = (uint32_t)a, a1 = a >> 32;
    uint64_t b0 = (uint32_t)b, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    PionU128 r = {
        p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32),
        (mid << 32) | (uint32_t)p00
    };
    return r;
#endif
}

static inline int pion_clz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_clzll(x);
#else
    int n = 0;
    if ((x >> 32) == 0) { n += 32; x <<= 32; }
    if ((x >> 48) == 0) { n += 16; x <<= 16; }
    if ((x >> 56) == 0) { n += 8;  x <<= 8;  }
    if ((x >> 60) == 0) { n += 4;  x <<= 4;  }
    if ((x >> 62) == 0) { n += 2;  x <<= 2;  }
    if ((x >> 63) == 0) { n += 1; }
    return n;
#endif
}

/* Exact floor(5^q * 2^s) normalized to [2^127, 2^128) for q in [-348, 324].
 * Derived from four 192-bit floor seeds (-348, -186, -27, 162; 0 is 2^191)
 * with <= 6 steps of 5^27 (max 1 step on [-27, 27]); bit-exact over the full
 * range while keeping read-only tables at 104 B (down from 901 B). */
static PION_NOINLINE PION_MINSIZE PionU128 pion_pow5_128_floor(int32_t q) {
    static const uint64_t kSeeds[4][3] = {
        { 0xfa8fd5a0081c0288ULL, 0x1732c869cd60e453ULL, 0xb03a73cf2ab376f2ULL }, /* 5^-348 */
        { 0x8b3c113c38f9f37eULL, 0xde83bc408dd3dd04ULL, 0x9826023bbfa880caULL }, /* 5^-186 */
        { 0x9e74d1b791e07e48ULL, 0x775ea264cf55347dULL, 0xca49f1c05120c9c7ULL }, /* 5^-27  */
        { 0x8e41ade9fbebc27dULL, 0x14588f13be847307ULL, 0x23bd6a2059c002f5ULL }, /* 5^162  */
    };
    static const int16_t kBase[4] = { -348, -186, -27, 162 };
    uint64_t w[3];
    uint32_t r;
    if (q >= 0 && q < 162) {
        w[0] = 1ULL << 63; w[1] = 0ULL; w[2] = 0ULL;
        r = (uint32_t)q;
    } else {
        int32_t si = (q >= 162) ? 3 : (q >= -27) ? 2 : (q >= -186) ? 1 : 0;
        w[0] = kSeeds[si][0]; w[1] = kSeeds[si][1]; w[2] = kSeeds[si][2];
        r = (uint32_t)(q - kBase[si]);
    }
    while (r > 0u) {
        uint64_t f = 7450580596923828125ULL; /* 5^27 */
        if (r < 27u) {
            f = 1ULL;
            for (uint64_t b = 5ULL; ; b *= b) {
                if (r & 1u) f *= b;
                r >>= 1;
                if (!r) break;
            }
        } else {
            r -= 27u;
        }
        PionU128 p0 = pion_umul128(w[2], f);
        PionU128 p1 = pion_umul128(w[1], f);
        p1.lo += p0.hi;
        if (p1.lo < p0.hi) p1.hi++;
        PionU128 p2 = pion_umul128(w[0], f);
        p2.lo += p1.hi;
        if (p2.lo < p1.hi) p2.hi++;
        int sh = 64 - pion_clz64(p2.hi);
        w[0] = (p2.hi << (64 - sh)) | (p2.lo >> sh);
        w[1] = (p2.lo << (64 - sh)) | (p1.lo >> sh);
        w[2] = (p1.lo << (64 - sh)) | (p0.lo >> sh);
    }
    PionU128 out = { w[0], w[1] };
    return out;
}

static inline uint64_t pion_schubfach_rop(PionU128 g, uint64_t cp) {
    PionU128 hi = pion_umul128(g.hi, cp);
    PionU128 lo = pion_umul128(g.lo, cp);
    hi.lo += lo.hi;
    if (hi.lo < lo.hi) hi.hi++;
    return hi.hi | (uint64_t)(hi.lo != 0u);
}

/* Shortest round-trip IEEE-754 double formatter (Schubfach).
 * Writes into `buf` (caller must provide >= 48 bytes), NUL-terminates, returns length. */
static PION_NOINLINE PION_MINSIZE int pion_fmt_double_buf(double v, char *buf) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof(bits));
    uint64_t neg = bits >> 63;
    uint64_t abs_bits = bits & 0x7fffffffffffffffULL;
    uint32_t exp = (uint32_t)(abs_bits >> 52);
    uint64_t sig = abs_bits & ((1ULL << 52) - 1ULL);

    if (exp == 0x7ffu && sig != 0) { memcpy(buf, "nan", 4); return 3; }
    char *out = buf;
    if (neg) *out++ = '-';
    if (exp == 0x7ffu) { memcpy(out, "inf", 4); return (int)neg + 3; }
    if (abs_bits == 0) { memcpy(out, "0", 2); return (int)neg + 1; }

    uint64_t c;
    int32_t q;
    int is_irregular;
    if (exp != 0) {
        c = (1ULL << 52) | sig;
        q = (int32_t)exp - 1075;
        is_irregular = (sig == 0 && exp > 1u);
    } else {
        c = sig;
        q = -1074;
        is_irregular = 0;
    }

    uint64_t cb = c << 2;
    int c_even = (c & 1ULL) == 0;
    uint64_t vb_lo = cb - (is_irregular ? 1ULL : 2ULL);
    uint64_t vb_hi = cb + 2ULL;

    int32_t k = is_irregular
        ? (int32_t)(((int64_t)q * 1262611 - 524031) >> 22)
        : (int32_t)(((int64_t)q * 315653) >> 20);
    int32_t mk = -k;
    PionU128 g = pion_pow5_128_floor(mk);
    if (mk < 0 || mk > 55) {
        if (++g.lo == 0) g.hi++;
    }
    int32_t h = q + (int32_t)(((int64_t)mk * 1741647) >> 19) + 1;

    uint64_t vb = pion_schubfach_rop(g, cb << h);
    uint64_t vbl = pion_schubfach_rop(g, vb_lo << h);
    uint64_t vbr = pion_schubfach_rop(g, vb_hi << h);
    uint64_t lower = vbl + (uint64_t)(!c_even);
    uint64_t upper = vbr - (uint64_t)(!c_even);

    uint64_t s = vb >> 2;
    uint64_t digits;
    int32_t exp10 = k;
    int decided = 0;
    if (s >= 10ULL) {
        uint64_t q10 = s / 10ULL;
        uint64_t vp = q10 * 10ULL;
        uint64_t wp = vp + 10ULL;
        int u_in = (vp << 2) >= lower;
        int w_in = (wp << 2) <= upper;
        if (u_in != w_in) {
            digits = u_in ? q10 : (q10 + 1ULL);
            exp10 = k + 1;
            decided = 1;
        }
    }
    if (!decided) {
        uint64_t t = s + 1ULL;
        int u_in = (s << 2) >= lower;
        int w_in = (t << 2) <= upper;
        if (u_in != w_in) {
            digits = u_in ? s : t;
        } else {
            int64_t cmp = (int64_t)vb - (int64_t)((s + t) << 1);
            digits = (cmp < 0 || (cmp == 0 && (s & 1ULL) == 0)) ? s : t;
        }
    }

    /* At most 17 digits in [31,48); output plus NUL uses at most 25 bytes. */
    char *dend = buf + 48;
    char *dptr = pion_fmt_i64_end((int64_t)digits, dend);
    while (dend > dptr + 1 && dend[-1] == '0') {
        dend--;
        exp10++;
    }
    int ndig = (int)(dend - dptr);
    int32_t dec_exp = exp10 + ndig - 1;

    /* Scientific notation always has one digit before the point. */
    int scientific = dec_exp < -5 || dec_exp > 15;
    int point = scientific ? 1 : dec_exp + 1;
    if (point <= 0) {
        *out++ = '0';
        *out++ = '.';
    }
    int lo_i = point < 0 ? point : 0;
    int hi_i = point > ndig ? point : ndig;
    for (int i = lo_i; i < hi_i; i++) {
        if (i == point && point > 0) *out++ = '.';
        *out++ = (i >= 0 && i < ndig) ? dptr[i] : '0';
    }
    if (scientific) {
        *out++ = 'e';
        if (dec_exp >= 0) *out++ = '+';
        /* The significand is consumed, so reuse its scratch space. */
        char *end = buf + 48;
        char *start = pion_fmt_i64_end(dec_exp, end);
        memcpy(out, start, (size_t)(end - start));
        out += end - start;
    }
    *out = '\0';
    return (int)(out - buf);
}

PION_MINSIZE void *pion_double_to_str(double v) {
    char buf[48];
    int n = pion_fmt_double_buf(v, buf);
    return pion_str_from_cstr(buf, (int64_t)n);
}

static inline int pion_is_ascii_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

PION_MINSIZE int64_t pion_str_to_int(void *s, int32_t *ok_out) {
    if (ok_out) *ok_out = 0;
    PionString *str = (PionString *)s;
    if (!str || str->len <= 0) return 0;
    char c0 = str->data[0];
    if ((unsigned char)(c0 - '0') > 9u && c0 != '-' && c0 != '+') return 0;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(str->data, &end, 10);
    if (errno == ERANGE || end != str->data + str->len) return 0;
    if (ok_out) *ok_out = 1;
    return (int64_t)v;
}

/* Single caller (pion_parse_double_span, itself PION_NOINLINE PION_MINSIZE). */
static PION_ALWAYS_INLINE double pion_parse_double_strtod_fallback(
    const char *p, size_t len, int32_t *ok_out
) {
    PionString *str = (PionString *)pion_str_from_cstr(p, (int64_t)len); /* NUL-terminated */
    char *end = NULL;
    double v = strtod(str->data, &end);
    int ok = end == str->data + len;
    pion_rc_dec(str);
    if (!ok) return 0.0;
    if (ok_out) *ok_out = 1;
    return v;
}

/* Strict decimal double parser: [+-]?([0-9]+(\.[0-9]*)?|\.[0-9]+)([eE][+-]?[0-9]+)?
 * Eisel-Lemire 128-bit fast path (sharing kPionPow5*), exact strtod fallback. */
static PION_NOINLINE PION_MINSIZE double pion_parse_double_span(const char *p, size_t len, int32_t *ok_out) {
    if (ok_out) *ok_out = 0;
    if (!p || len == 0) return 0.0;

    size_t i = 0;
    int neg = 0;
    if (p[i] == '-') { neg = 1; i++; }
    else if (p[i] == '+') { i++; }
    if (i >= len) return 0.0;

    uint64_t w = 0;
    int truncated = 0;
    int64_t exp_adj = 0;
    int saw_digit = 0;
    for (int frac = 0; frac < 2; frac++) {
        if (frac) {
            if (i >= len || p[i] != '.') break;
            i++;
        }
        while (i < len && (unsigned char)(p[i] - '0') <= 9u) {
            saw_digit = 1;
            uint32_t d = (uint32_t)(p[i] - '0');
            if (w < 1000000000000000000ULL) {
                w = w * 10ULL + d;
                exp_adj -= frac;
            } else {
                if (d != 0) truncated = 1;
                exp_adj += !frac;
            }
            i++;
        }
    }

    if (!saw_digit) return 0.0;

    int64_t exp_val = 0;
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        int exp_neg = 0;
        if (i < len && (p[i] == '+' || p[i] == '-')) {
            exp_neg = (p[i] == '-');
            i++;
        }
        if (i >= len || (unsigned char)(p[i] - '0') > 9u) return 0.0;
        while (i < len && (unsigned char)(p[i] - '0') <= 9u) {
            if (exp_val < 1000000LL) exp_val = exp_val * 10LL + (int64_t)(p[i] - '0');
            else truncated = 1;
            i++;
        }
        if (exp_neg) exp_val = -exp_val;
    }

    if (i != len) return 0.0;

    double out;
    uint64_t bits;
    int64_t q = exp_val + exp_adj;
    if (exp_adj < -1000000LL || exp_adj > 1000000LL) truncated = 1;
    if (w == 0 || (!truncated && q < -342LL)) {
        bits = (uint64_t)neg << 63;
        goto ok_bits;
    }
    if (!truncated) {
        if (q > 308LL) {
            bits = ((uint64_t)neg << 63) | 0x7ff0000000000000ULL;
            goto ok_bits;
        }
        int lz = pion_clz64(w);
        uint64_t wn = w << lz;
        PionU128 p5 = pion_pow5_128_floor((int32_t)q);
        PionU128 hi = pion_umul128(wn, p5.hi);
        PionU128 lo = pion_umul128(wn, p5.lo);
        hi.lo += lo.hi;
        if (hi.lo < lo.hi) hi.hi++;
        if (hi.lo < UINT64_MAX - 1ULL) {
            int upperbit = (int)(hi.hi >> 63);
            int shift = upperbit + 9;
            int32_t power2 = (int32_t)((q * 1741647LL) >> 19) + 63 - lz + upperbit + 1023;
            if (power2 > 0 && power2 < 2047) {
                uint64_t mant = hi.hi >> shift;
                uint64_t rem = hi.hi & ((1ULL << shift) - 1ULL);
                if (!((mant & 1ULL) == 1ULL && rem == 0ULL)) {
                    mant = (mant + 1ULL) >> 1;
                    if (mant == (1ULL << 53)) {
                        mant >>= 1;
                        power2++;
                    }
                    if (power2 < 2047) {
                        bits = ((uint64_t)neg << 63) | ((uint64_t)power2 << 52) | (mant & ((1ULL << 52) - 1ULL));
                        goto ok_bits;
                    }
                }
            }
        }
    }

    {
        int32_t fb_ok = 0;
        out = pion_parse_double_strtod_fallback(p, len, &fb_ok);
        if (!fb_ok) return 0.0;
        goto ok;
    }
ok_bits:
    memcpy(&out, &bits, sizeof(out));
ok:
    if (ok_out) *ok_out = 1;
    return out;
}

PION_MINSIZE double pion_str_to_double(void *s, int32_t *ok_out) {
    PionString *str = (PionString *)s;
    if (!str || str->len <= 0) {
        if (ok_out) *ok_out = 0;
        return 0.0;
    }
    return pion_parse_double_span(str->data, (size_t)str->len, ok_out);
}

PION_MINSIZE double pion_str_slice_to_double(void *s, int64_t start, int64_t end, int32_t *ok_out) {
    PionString *str = (PionString *)s;
    if (__builtin_expect(!str || (uint64_t)start > (uint64_t)end || (uint64_t)end > (uint64_t)str->len, 0)) {
        PION_FAIL(slice);
    }
    return pion_parse_double_span(str->data + start, (size_t)(end - start), ok_out);
}

PION_NOINLINE PION_MINSIZE_WHOLE static const char *pion_memmem(const char *hay, int64_t hlen, const char *ndl, int64_t nlen) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    const char *cur = hay;
    const char *last = hay + (hlen - nlen);
    unsigned char first = (unsigned char)ndl[0];
    while (cur <= last) {
        const char *hit = (const char *)memchr(cur, first, (size_t)(last - cur + 1));
        if (!hit) return NULL;
        if (nlen == 1 || memcmp(hit + 1, ndl + 1, (size_t)(nlen - 1)) == 0) return hit;
        cur = hit + 1;
    }
    return NULL;
}

static PION_NOINLINE PION_MINSIZE int32_t pion_str_affix(void *s, void *a, int at_end) {
    PionString *ss = (PionString *)s;
    PionString *sa = (PionString *)a;
    int64_t sl = ss ? ss->len : 0;
    int64_t al = sa ? sa->len : 0;
    if (al == 0) return 1;
    if (al > sl) return 0;
    return memcmp(ss->data + (at_end ? sl - al : 0), sa->data, (size_t)al) == 0 ? 1 : 0;
}

PION_MINSIZE int32_t pion_str_starts_with(void *s, void *prefix) {
    return pion_str_affix(s, prefix, 0);
}

PION_MINSIZE int32_t pion_str_ends_with(void *s, void *suffix) {
    return pion_str_affix(s, suffix, 1);
}

PION_MINSIZE_WHOLE int64_t pion_str_index_of(void *s, void *needle) {
    PionString *ss = (PionString *)s;
    PionString *sn = (PionString *)needle;
    int64_t sl = ss ? ss->len : 0;
    int64_t nl = sn ? sn->len : 0;
    if (nl == 0) return 0;
    if (nl > sl) return -1;
    const char *hit = pion_memmem(ss->data, sl, sn->data, nl);
    return hit ? (int64_t)(hit - ss->data) : -1;
}

PION_MINSIZE int32_t pion_str_contains(void *s, void *needle) {
    return pion_str_index_of(s, needle) >= 0 ? 1 : 0;
}

PION_MINSIZE void *pion_str_trim(void *s) {
    PionString *str = (PionString *)s;
    int64_t lo = 0;
    int64_t hi = str ? str->len : 0;
    while (lo < hi && pion_is_ascii_ws(str->data[lo])) lo++;
    while (hi > lo && pion_is_ascii_ws(str->data[hi - 1])) hi--;
    return pion_str_from_cstr(hi > lo ? str->data + lo : "", hi - lo);
}

static PION_NOINLINE PION_MINSIZE void pion_arr_grow(PionArray *a);

/* Called only inside pion_str_split_cold (PION_NOINLINE PION_MINSIZE). */
static PION_ALWAYS_INLINE void pion_split_emit(PionArray *a, const char *s, int64_t len) {
    pion_arr_push_owned(a, (int64_t)(uintptr_t)pion_str_from_cstr(s, len));
}

static PION_NOINLINE PION_MINSIZE void *pion_str_split_cold(
    PionString *ss, PionString *sp, int64_t sl, int64_t pl) {
    PionArray *arr = (PionArray *)pion_arr_new(8, 1);
    if (pl == 0) {
        /* One part per UTF-8 scalar (Go `strings.Split(s, "")`). A byte that
         * does not start a well-formed scalar (Unicode Table 3-7: truncated,
         * bad continuation, overlong, surrogate or > U+10FFFF) is a 1-byte part. */
        for (int64_t i = 0; i < sl;) {
            const unsigned char *q = (const unsigned char *)ss->data + i;
            unsigned c = *q, n = 1, k = 1, cp;
            if (c - 0xC2u < 0x33u) {
#if defined(__clang__) || defined(__GNUC__)
                n = (unsigned)__builtin_clz(~c << 24);
#else
                n = 2u + (c >= 0xE0u) + (c >= 0xF0u);
#endif
                cp = c & (0x7Fu >> n);
                for (; k < n && k < sl - i && (q[k] & 0xC0) == 0x80; k++) cp = cp << 6 | (q[k] & 0x3F);
                if (k < n || cp >> (5 * n - 4) == 0 || cp - 0xD800u < 0x800u || cp > 0x10FFFFu) n = 1;
            }
            pion_split_emit(arr, (const char *)q, n);
            i += n;
        }
        return arr;
    }
    if (!ss || sl == 0) {
        pion_split_emit(arr, "", 0);
        return arr;
    }
    int64_t pos = 0;
    for (;;) {
        const char *hit = pion_memmem(ss->data + pos, sl - pos, sp->data, pl);
        int64_t off = hit ? (int64_t)(hit - ss->data) : sl;
        pion_split_emit(arr, ss->data + pos, off - pos);
        if (!hit) break;
        pos = off + pl;
    }
    return arr;
}

static PION_NOINLINE PION_MINSIZE int64_t pion_split_est_cap(const char *base, int64_t sl, int sep_ch) {
    uint64_t sample_cnt = 0;
    for (int i = 0; i < 4096; i++) {
        if ((unsigned char)base[i] == (unsigned char)sep_ch) sample_cnt++;
    }
    uint64_t est = ((uint64_t)sl / 4096u) * (sample_cnt + 1u) + 64u;
    if (est > 16777216u) est = 16777216u;
    if (est > (uint64_t)sl + 1u) est = (uint64_t)sl + 1u;
    return (int64_t)est;
}

/* Splits s by sep into PionArray of PionString*.
 * Empty sep splits into UTF-8 scalars (empty string -> empty array). */
PION_HOT void *pion_str_split(void *s, void *sep) {
    PionString *ss = (PionString *)s;
    PionString *sp = (PionString *)sep;
    int64_t sl = ss ? ss->len : 0;
    int64_t pl = sp ? sp->len : 0;
    if (__builtin_expect(pl != 1 || !ss || sl == 0, 0)) {
        return pion_str_split_cold(ss, sp, sl, pl);
    }
    int sep_ch = (unsigned char)sp->data[0];
    const char *base = ss->data;
    int64_t init_cap = 8;
    if (sl >= 4096) {
        init_cap = pion_split_est_cap(base, sl, sep_ch);
    } else if (sl >= 256) {
        init_cap = sl / 6;
    }
    PionArray *arr = (PionArray *)pion_arr_new(init_cap, 1);
    int64_t pos = 0;
    const char *lim = base + sl;
#if PION_USE_SLAB && !defined(PION_PROF)
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
#endif
    while (pos <= sl) {
        const char *p = base + pos;
        const char *fast_lim = (lim - p > 16) ? p + 16 : lim;
#if defined(__clang__)
#pragma clang loop unroll(disable) vectorize(disable)
#endif
        while (p < fast_lim && (unsigned char)*p != (unsigned char)sep_ch) {
            p++;
        }
        const char *hit;
        if (p < fast_lim) {
            hit = p;
        } else if (p < lim) {
            hit = (const char *)memchr(p, sep_ch, (size_t)(lim - p));
        } else {
            hit = NULL;
        }
        int64_t end = hit ? (int64_t)(hit - base) : sl;
        int64_t tok_len = end - pos;
        void *part;
#if PION_USE_SLAB && !defined(PION_PROF)
        if (__builtin_expect(!mt && tok_len >= 2 && tok_len <= 7, 1)) {
            PionHeader *hdr = (PionHeader *)g_main_slab.local_free[1];
            if (__builtin_expect(hdr != NULL, 0)) {
                g_main_slab.local_free[1] = pion_slab_get_next(hdr);
#ifndef PION_SLAB_VM
            } else {
                char *cur = g_main_slab.chunk_cur;
                if (__builtin_expect((uintptr_t)g_main_slab.chunk_end - (uintptr_t)cur >= 40u, 1)) {
                    g_main_slab.chunk_cur = cur + 40u;
                    hdr = (PionHeader *)cur;
                }
#endif
            }
            if (__builtin_expect(hdr != NULL, 1)) {
                hdr->owner_tid = 1u;
                hdr->local_rc = 1;
                atomic_init(&hdr->shared_rc, 0);
                hdr->type_tag = PION_TAG_STRING;
                hdr->flags = (uint16_t)(PION_FLAG_SLAB | (1u << PION_FLAG_SLAB_CLS_SHIFT));
                hdr->drop_fn = NULL;
                PionString *str = (PionString *)(hdr + 1);
                str->len = tok_len;
                const char *src = base + pos;
                char *dst = str->data;
                if (__builtin_expect(tok_len >= 4, 1)) {
                    uint32_t w0, w1;
                    memcpy(&w0, src, 4);
                    memcpy(&w1, src + tok_len - 4, 4);
                    memcpy(dst, &w0, 4);
                    memcpy(dst + tok_len - 4, &w1, 4);
                } else {
                    uint16_t h0;
                    memcpy(&h0, src, 2);
                    memcpy(dst, &h0, 2);
                    dst[tok_len - 1] = src[tok_len - 1];
                }
                dst[tok_len] = '\0';
                part = str;
                goto push_part;
            }
        }
#endif
        part = pion_str_from_cstr(base + pos, tok_len);
#if PION_USE_SLAB && !defined(PION_PROF)
    push_part:
#endif
        if (__builtin_expect(arr->len == arr->cap, 0)) pion_arr_grow(arr);
        arr->data[arr->len++] = (int64_t)(uintptr_t)part;
        if (!hit) break;
        pos = end + 1;
    }
    return arr;
}

PION_MINSIZE void *pion_str_replace(void *s, void *from, void *to) {
    PionString *ss = (PionString *)s;
    if (!ss) return pion_empty_str();
    PionString *sf = (PionString *)from;
    int64_t sl = ss->len, fl = sf ? sf->len : 0;
    const char *hit = (fl > 0 && fl <= sl) ? pion_memmem(ss->data, sl, sf->data, fl) : NULL;
    if (!hit) {
        pion_rc_inc(ss);
        return ss;
    }
    void *sb = pion_strbuf_new(sl);
    int64_t pos = 0;
    do {
        int64_t off = (int64_t)(hit - ss->data);
        pion_strbuf_push_slice(sb, ss, pos, off);
        pion_strbuf_push_str(sb, to);
        pos = off + fl;
        hit = (pos <= sl - fl) ? pion_memmem(ss->data + pos, sl - pos, sf->data, fl) : NULL;
    } while (hit);
    pion_strbuf_push_slice(sb, ss, pos, sl);
    void *out = pion_strbuf_to_str(sb);
    pion_rc_dec(sb);
    return out;
}

/* ============================================================================
 * 2b. Bytes
 * ============================================================================ */

PION_MINSIZE static void pion_bytes_drop(void *payload) {
    PionBytes *b = (PionBytes *)payload;
    if (b->data) {
        size_t bytes = (size_t)(b->cap > 0 ? b->cap : (b->cap < 0 ? -b->cap : b->len));
        pion_slab_raw_free(b->data, bytes,
                           (pion_hdr(b)->flags & PION_FLAG_FROZEN) != 0);
        b->data = NULL;
    }
}

/* Bytes of up to PION_BYTES_INLINE_MAX bytes live in the same allocation as
 * their PionBytes (data == (uint8_t *)(b + 1), drop_fn NULL): one allocation
 * and one free instead of two. The bound keeps header + PionBytes + data within
 * the 512 B slab class: the next class is 1 KiB, where a 512 B payload would
 * take twice its memory. Longer Bytes keep a separate buffer released by
 * pion_bytes_drop, which take_imm can steal. */
#define PION_BYTES_INLINE_MAX \
    (512u - (uint32_t)sizeof(PionHeader) - (uint32_t)sizeof(PionBytes))
#if PION_USE_SLAB
_Static_assert(sizeof(PionHeader) + sizeof(PionBytes) + PION_BYTES_INLINE_MAX == 512u,
               "inline Bytes must fill exactly the 512 B slab class");
#endif

PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE_WHOLE PionBytes *pion_bytes_alloc_uninit(int64_t len) {
    if (__builtin_expect((uint64_t)len > (uint64_t)PION_MAX_CONTAINER_LEN, 0)) {
        pion_die_len();
    }
    PionBytes *b;
    if ((uint64_t)len <= (uint64_t)PION_BYTES_INLINE_MAX) {
        b = (PionBytes *)pion_alloc_uninit(
            (uint32_t)(sizeof(PionBytes) + (size_t)len), PION_TAG_BYTES, NULL);
        b->data = len > 0 ? (uint8_t *)(b + 1) : NULL;
    } else {
        b = (PionBytes *)pion_alloc_uninit((uint32_t)sizeof(PionBytes), PION_TAG_BYTES, pion_bytes_drop);
        b->data = (uint8_t *)pion_slab_raw_alloc((size_t)len);
    }
    b->len = len;
    b->cap = len;
    return b;
}

PION_MINSIZE_BULK void *pion_bytes_new(int64_t len) {
    if (__builtin_expect(len < 0, 0)) {
        PION_FAIL(bytes_length);
    }
#if PION_USE_SLAB
    if (__builtin_expect(len <= (int64_t)PION_MED_MAX_BYTES, 1)) {
#else
    if (len <= (int64_t)PION_BYTES_INLINE_MAX) {
#endif
        PionBytes *b = pion_bytes_alloc_uninit(len);
        if (len > 0) memset(b->data, 0, (size_t)len);
        return b;
    }
    if (__builtin_expect((uint64_t)len > (uint64_t)PION_MAX_CONTAINER_LEN, 0)) {
        pion_die_len();
    }
    /* len > PION_BYTES_INLINE_MAX: a separate zeroed buffer (calloc / zeroed
     * pages for large sizes), released by pion_bytes_drop. */
    PionBytes *b = (PionBytes *)pion_alloc_uninit((uint32_t)sizeof(PionBytes), PION_TAG_BYTES, pion_bytes_drop);
    b->len = len;
    b->cap = len;
    b->data = (uint8_t *)pion_slab_raw_alloc_zero((size_t)len);
    return b;
}

PION_MINSIZE int64_t pion_bytes_len(void *b) {
    return b ? ((PionBytes *)b)->len : 0;
}

PION_MINSIZE_WHOLE int32_t pion_bytes_get(void *b_ptr, int64_t idx) {
    PionBytes *b = (PionBytes *)b_ptr;
    if (__builtin_expect(!b || (uint64_t)idx >= (uint64_t)b->len, 0)) {
        pion_panic_oob(idx, b ? b->len : 0);
    }
    return (int32_t)b->data[idx];
}

PION_MINSIZE_WHOLE void pion_bytes_set(void *b_ptr, int64_t idx, int32_t val) {
    PionBytes *b = (PionBytes *)b_ptr;
    if (__builtin_expect(!b || (uint64_t)idx >= (uint64_t)b->len, 0)) {
        pion_panic_oob(idx, b ? b->len : 0);
    }
    if (__builtin_expect(b->cap < 0, 0)) {
        PION_FAIL(mmap_write);
    }
    b->data[idx] = (uint8_t)(val & 0xFF);
}

PION_MINSIZE_BULK void *pion_bytes_from_ptr(void *p, int64_t len) {
    if (len < 0 || !p) len = 0;
    PionBytes *out = pion_bytes_alloc_uninit(len);
    if (len > 0) memcpy(out->data, p, (size_t)len);
    return out;
}

PION_MINSIZE void *pion_bytes_to_imm(void *b_ptr) {
    PionBytes *b = (PionBytes *)b_ptr;
    if (!b) return pion_bytes_alloc_uninit(0);
    if (b->cap < 0) {
        pion_rc_inc(b);
        return b;
    }
    return pion_bytes_from_ptr(b->data, b->len);
}

/* Steals a uniquely owned PionBytes / PionStrBuf (bit 0 = 0) or PionArray
 * (bit 0 = 1) backing buffer into a fresh object using drop_fn (passed in so
 * neither take_imm pulls the other's destructor into section-GC builds).
 * flags: bit 0 = is_arr, bit 1 = check_waste (>2x past 64), bit 2 = is_sep. */
static PION_NOINLINE PION_MINSIZE void *pion_steal_buf(void *src, int flags, PionDropFn drop_fn) {
    _Static_assert(offsetof(PionBytes, len) == 0 && offsetof(PionBytes, cap) == 8 &&
                   offsetof(PionStrBuf, len) == 0 && offsetof(PionStrBuf, cap) == 8 &&
                   offsetof(PionStrBuf, data) == offsetof(PionBytes, data) &&
                   offsetof(PionArray, len) == 0 && offsetof(PionArray, cap) == 8,
                   "steal buffer layout");
    int is_arr = flags & 1;
    size_t data_off = is_arr ? offsetof(PionArray, data) : offsetof(PionBytes, data);
    int64_t len, cap;
    void *data;
    memcpy(&len, src, sizeof len);
    memcpy(&cap, (const char *)src + sizeof len, sizeof cap);
    memcpy(&data, (const char *)src + data_off, sizeof data);
    if (!(flags & 4) || len <= 0 || !data || cap <= 0 || ((flags & 2) && cap > 64 && cap > len * 2)) {
        return NULL;
    }
    const PionHeader *hdr = pion_hdr(src);
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    uint32_t cur_tid = __builtin_expect(!mt, 1) ? 1u : pion_tls_raw()->tid;
    if ((PION_HDR_FLAGS(hdr) & (PION_FLAG_IMMORTAL | PION_FLAG_FROZEN)) ||
        hdr->owner_tid != cur_tid || cur_tid == 0u || hdr->local_rc != 1u ||
        atomic_load_explicit(&hdr->shared_rc, memory_order_acquire) != 0u) {
        return NULL;
    }
    uint32_t obj_sz = is_arr ? (uint32_t)sizeof(PionArray) + 8u /* PION_ARR_MIN_INLINE */ : (uint32_t)sizeof(PionBytes);
    uint16_t tag = is_arr ? PION_TAG_ARRAY : PION_TAG_BYTES;
    void *out = pion_alloc_uninit(obj_sz, tag, drop_fn);
    memcpy(out, src, is_arr ? sizeof(PionArray) : sizeof(PionBytes));
    memset(src, 0, sizeof(int64_t) * 2u);
    memset((char *)src + data_off, 0, sizeof(void *));
    return out;
}

PION_MINSIZE void *pion_bytes_take_imm(void *b_ptr) {
    PionBytes *b = (PionBytes *)b_ptr;
    if (!b) return pion_bytes_alloc_uninit(0);
    if (__builtin_expect(b->cap < 0, 0)) PION_FAIL(mmap_write);
    PionHeader *hdr = pion_hdr(b);
    /* Only a separate buffer (drop_fn pion_bytes_drop) can be stolen: inline
     * data (drop_fn NULL) dies with b, so it is copied. */
    void *stolen = pion_steal_buf(b, 2 | (hdr->drop_fn == pion_bytes_drop ? 4 : 0), pion_bytes_drop);
    if (stolen) return stolen;
    void *out = pion_bytes_from_ptr(b->data, b->len);
    if (!PION_HDR_IMMORTAL(hdr)) b->len = 0;
    return out;
}

PION_MINSIZE void *pion_bytes_slice(void *b_ptr, int64_t start, int64_t end) {
    PionBytes *b = (PionBytes *)b_ptr;
    int64_t len = b ? b->len : 0;
    if (start < 0) start = 0;
    if (start > len) start = len;
    if (end < start) end = start;
    if (end > len) end = len;
    return pion_bytes_from_ptr(b ? b->data + start : NULL, end - start);
}

PION_MINSIZE_BULK void *pion_bytes_concat(void *a_ptr, void *b_ptr) {
    PionBytes *a = (PionBytes *)a_ptr;
    PionBytes *b = (PionBytes *)b_ptr;
    int64_t la = a ? a->len : 0;
    int64_t lb = b ? b->len : 0;
    PionBytes *out = pion_bytes_alloc_uninit(la + lb);
    if (la > 0) memcpy(out->data, a->data, (size_t)la);
    if (lb > 0) memcpy(out->data + la, b->data, (size_t)lb);
    return out;
}

PION_MINSIZE void *pion_str_to_bytes(void *s) {
    PionString *str = (PionString *)s;
    return pion_bytes_from_ptr(str ? str->data : NULL, str ? str->len : 0);
}

PION_MINSIZE void *pion_bytes_to_str(void *b_ptr) {
    PionBytes *b = (PionBytes *)b_ptr;
    return pion_str_from_cstr(b ? (const char *)b->data : NULL, b ? b->len : 0);
}

PION_MINSIZE_BULK void pion_bytes_copy_to_ptr(void *b_ptr, int64_t src_off, void *dst, int64_t len) {
    PionBytes *b = (PionBytes *)b_ptr;
    int64_t blen = b ? b->len : 0;
    if ((uint64_t)src_off > (uint64_t)blen || (uint64_t)len > (uint64_t)(blen - src_off)) {
        pion_panic_oob(src_off + len, blen);
    }
    if (len > 0) {
        if (!dst) PION_FAIL(bytes_dest);
        memcpy(dst, b->data + src_off, (size_t)len);
    }
}

PION_MINSIZE_WHOLE void pion_bytes_blit(
    const uint8_t *src_data, int64_t src_len, int64_t src_off,
    void *dst_ptr, int64_t dst_off, int64_t len) {
    PionBytes *dst = (PionBytes *)dst_ptr;
    int64_t dlen = dst ? dst->len : 0;
    if (__builtin_expect(
            len < 0 || src_off < 0 || src_off > src_len || len > src_len - src_off, 0)) {
        pion_panic_oob(src_off < 0 ? src_off : (len < 0 ? len : src_off + len), src_len);
    }
    if (__builtin_expect(
            !dst || dst_off < 0 || dst_off > dlen || len > dlen - dst_off, 0)) {
        pion_panic_oob(dst_off < 0 ? dst_off : dst_off + len, dlen);
    }
    if (__builtin_expect(dst->cap < 0, 0)) {
        PION_FAIL(mmap_write);
    }
    if (len > 0) {
        memmove(dst->data + dst_off, src_data + src_off, (size_t)len);
    }
}

/* ============================================================================
 * 3. StringBuilder
 * ============================================================================ */

/* Capacity includes the trailing NUL. */
#define PION_STRBUF_INLINE_MAX \
    (128u - (uint32_t)sizeof(PionHeader) - (uint32_t)sizeof(PionStrBuf))
#if PION_USE_SLAB
_Static_assert(sizeof(PionHeader) + sizeof(PionStrBuf) + PION_STRBUF_INLINE_MAX == 128u,
               "inline StrBuf must fill exactly the 128 B slab class");
#endif

static PION_MINSIZE void pion_strbuf_drop(void *payload) {
    PionStrBuf *sb = (PionStrBuf *)payload;
    if (sb->data) {
        pion_slab_raw_free(sb->data, (size_t)sb->cap,
                           (pion_hdr(sb)->flags & PION_FLAG_FROZEN) != 0);
        sb->data = NULL;
    }
}

static PION_NOINLINE PION_MINSIZE void pion_strbuf_grow(PionStrBuf *sb, int64_t need) {
    int64_t max_cap = PION_MAX_CONTAINER_LEN + 1;
    if (__builtin_expect((uint64_t)need > (uint64_t)max_cap, 0)) {
        pion_die_len();
    }
    int64_t ncap = sb->cap > 0 ? sb->cap : 32;
    while (ncap < need) {
        if (ncap >= max_cap / 2) {
            ncap = max_cap;
            break;
        }
        ncap *= 2;
    }
    PionHeader *h = pion_hdr(sb);
    /* A separate allocation can also start at sb + 1. Only inline builders
     * lack a drop_fn; after take_bytes the retained drop_fn sees cap == 0. */
    size_t old_cap = h->drop_fn ? (size_t)sb->cap : 0u;
    sb->data = (char *)pion_slab_raw_realloc(
        sb->data, old_cap, sb->data ? (size_t)sb->len + 1u : 0u, (size_t)ncap,
        (h->flags & PION_FLAG_FROZEN) != 0);
    sb->cap = ncap;
    /* Hide the drop target from GCC 16 as in pion_arr_reserve. */
    if (!h->drop_fn) {
        PionDropFn df = pion_strbuf_drop;
#if defined(__GNUC__) || defined(__clang__)
#ifndef PION_MODEL_CHECK
        __asm__("" : "+r"(df));
#endif
#endif
        h->drop_fn = df;
    }
}

static inline void pion_strbuf_reserve(PionStrBuf *sb, int64_t add) {
    int64_t need = sb->len + add + 1;
    if (__builtin_expect(need > sb->cap, 0)) {
        pion_strbuf_grow(sb, need);
    }
}

PION_MINSIZE void *pion_strbuf_new(int64_t cap) {
    if (__builtin_expect(cap > PION_MAX_CONTAINER_LEN, 0)) {
        pion_die_len();
    }
    PionStrBuf *sb;
    if (cap <= (int64_t)PION_STRBUF_INLINE_MAX) {
        sb = (PionStrBuf *)pion_alloc_uninit(
            (uint32_t)(sizeof(PionStrBuf) + PION_STRBUF_INLINE_MAX), PION_TAG_STRBUF, NULL);
        sb->data = (char *)(sb + 1);
        cap = (int64_t)PION_STRBUF_INLINE_MAX;
    } else {
        sb = (PionStrBuf *)pion_alloc_uninit(
            (uint32_t)sizeof(PionStrBuf), PION_TAG_STRBUF, pion_strbuf_drop);
        sb->data = (char *)pion_slab_raw_alloc((size_t)cap);
    }
    sb->data[0] = '\0';
    sb->len = 0;
    sb->cap = cap;
    return sb;
}

PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE_BULK void pion_strbuf_append_raw(PionStrBuf *sb, const char *p, int64_t n);

static PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void pion_strbuf_push_str_slow(PionStrBuf *sb, PionString *s) {
    pion_strbuf_append_raw(sb, s->data, s->len);
}

PION_HOT void pion_strbuf_push_str(void *sb_ptr, void *s_ptr) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    PionString *s = (PionString *)s_ptr;
    if (__builtin_expect(!sb || !s, 0)) return;
    int64_t slen = s->len;
    if (__builtin_expect(slen == 0, 0)) return;
    int64_t l = sb->len;
    if (__builtin_expect(l + slen + 1 > sb->cap, 0)) {
        pion_strbuf_push_str_slow(sb, s);
        return;
    }
    char *d = sb->data;
    pion_copy_short(d + l, s->data, (size_t)slen);
    d[l + slen] = '\0';
    sb->len = l + slen;
}

PION_RT_SHARED_FN PION_NOINLINE PION_MINSIZE_BULK void pion_strbuf_append_raw(PionStrBuf *sb, const char *p, int64_t n) {
    pion_strbuf_reserve(sb, n);
    pion_copy_small(sb->data + sb->len, p, (size_t)n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

PION_MINSIZE_WHOLE void pion_strbuf_push_slice(void *sb_ptr, void *s_ptr, int64_t start, int64_t end) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    PionString *s = (PionString *)s_ptr;
    if (__builtin_expect(!sb || !s, 0)) return;
    int64_t slen = s->len;
    if (start < 0) start = 0;
    if (end > slen) end = slen;
    if (start >= end) return;
    pion_strbuf_append_raw(sb, s->data + start, end - start);
}

static PION_NOINLINE PION_COLD PION_MINSIZE_WHOLE void pion_strbuf_push_byte_slow(PionStrBuf *sb, int32_t b) {
    char c = (char)(b & 0xFF);
    pion_strbuf_append_raw(sb, &c, 1);
}

PION_HOT void pion_strbuf_push_byte(void *sb_ptr, int32_t b) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (__builtin_expect(!sb, 0)) return;
    int64_t l = sb->len;
    if (__builtin_expect(l + 2 > sb->cap, 0)) {
        pion_strbuf_push_byte_slow(sb, b);
        return;
    }
    char *d = sb->data;
    d[l] = (char)(b & 0xFF);
    d[l + 1] = '\0';
    sb->len = l + 1;
}

PION_MINSIZE_WHOLE void pion_strbuf_push_char(void *sb_ptr, int32_t cp) {
    uint32_t u = (uint32_t)cp;
    if (u < 0x80u) {
        pion_strbuf_push_byte(sb_ptr, cp);
        return;
    }
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (!sb || u > 0x10FFFFu) return;
    char buf[4];
    int n = u < 0x800u ? 2 : (u < 0x10000u ? 3 : 4);
    buf[0] = (char)((0xF00u >> n) | (u >> (6 * (n - 1))));
    for (int i = 1; i < n; i++) {
        buf[i] = (char)(0x80u | ((u >> (6 * (n - 1 - i))) & 0x3Fu));
    }
    pion_strbuf_append_raw(sb, buf, n);
}

PION_MINSIZE_OS void pion_strbuf_push_int(void *sb_ptr, int64_t v) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (__builtin_expect(!sb, 0)) return;
    /* Format into 24 bytes of word-aligned scratch. Checking the actual
     * length lets native concat's headerless 24-byte stack buffer take
     * the fast path without ever growing. */
    uint64_t tmp[3];
    char *end = (char *)tmp + sizeof(tmp);
    char *p = pion_fmt_i64_end(v, end);
    int64_t n = (int64_t)(end - p);
    int64_t l = sb->len;
    if (__builtin_expect(l + n + 1 > sb->cap, 0)) {
        pion_strbuf_append_raw(sb, p, n);
        return;
    }
    char *d = sb->data;
    pion_copy_small(d + l, p, (size_t)n);
    d[l + n] = '\0';
    sb->len = l + n;
}

PION_MINSIZE_WHOLE void pion_strbuf_push_double(void *sb_ptr, double v) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (__builtin_expect(!sb, 0)) return;
    pion_strbuf_reserve(sb, 48);
    int n = pion_fmt_double_buf(v, sb->data + sb->len);
    sb->len += n;
}

PION_MINSIZE void pion_strbuf_reset(void *sb_ptr) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (!sb) return;
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

PION_MINSIZE void *pion_strbuf_to_str(void *sb_ptr) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    return pion_str_from_cstr(sb ? sb->data : NULL, sb ? sb->len : 0);
}

PION_MINSIZE void *pion_strbuf_to_bytes(void *sb_ptr) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    return pion_bytes_from_ptr(sb ? sb->data : NULL, sb ? sb->len : 0);
}

PION_MINSIZE void *pion_strbuf_take_bytes(void *sb_ptr) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (!sb) return pion_bytes_alloc_uninit(0);
    void *stolen = pion_steal_buf(sb, pion_hdr(sb)->drop_fn != NULL ? 4 : 0, pion_bytes_drop);
    if (stolen) return stolen;
    void *out = pion_bytes_from_ptr(sb->data, sb->len);
    pion_strbuf_reset(sb);
    return out;
}

/* `other` is a StringBuilder (`write_builder`) or a `Bytes` / `ImmBytes` (`write_bytes`): the
 * layouts match but the types differ, so its `len` / `data` are read with memcpy (character
 * access, C11 6.5p7) rather than through a `PionStrBuf` lvalue; its `cap` is never read. */
PION_MINSIZE_WHOLE void pion_strbuf_push_buf(void *sb_ptr, void *other_ptr) {
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    const char *other = (const char *)other_ptr;
    if (__builtin_expect(!sb || !other, 0)) return;
    int64_t n;
    const char *src;
    memcpy(&n, other + offsetof(PionStrBuf, len), sizeof n);
    memcpy(&src, other + offsetof(PionStrBuf, data), sizeof src);
    if (__builtin_expect(n <= 0 || !src, 0)) return;
    int64_t old_len = sb->len;
    pion_strbuf_reserve(sb, n);
    if (other_ptr == sb_ptr) src = sb->data; /* self-append: reserve may have moved the buffer */
    memmove(sb->data + old_len, src, (size_t)n);
    sb->len = old_len + n;
    sb->data[sb->len] = '\0';
}

/* ============================================================================
 * 4. Array
 * ============================================================================ */

static inline size_t pion_arr_stride(const PionArray *a) {
    return a->elem_stride ? (size_t)a->elem_stride : sizeof(int64_t);
}

static PION_NOINLINE PION_MINSIZE void pion_arr_foreach_obj_from(PionArray *a, int64_t start, int op) {
    if (!a->elem_is_obj || start >= a->len) return;
    PionDropFn fn = pion_rc_op_fn(op);
    size_t words = a->elem_stride > 8 ? ((size_t)a->elem_stride >> 3) : 1;
    uint32_t mask = (uint32_t)a->elem_is_obj;
    int64_t *slot = a->data + (size_t)start * words;
    for (int64_t i = start; i < a->len; i++, slot += words) {
        for (uint32_t m = mask, k = 0; m; m >>= 1, k++) {
            if (m & 1u) fn((void *)(uintptr_t)slot[k]);
        }
    }
}

#if !defined(PION_PROF) && !defined(__APPLE__)
static PION_NOINLINE PION_MINSIZE_WHOLE void pion_arr_drop_mt(PionArray *a) {
    PionThreadTLS *tls = pion_tls_raw();
    tls->map_hint.map = NULL;
    uint32_t cur_tid = tls->tid;
#if PION_USE_SLAB
    PionSlabTLS *s = tls->slab;
#endif
    int64_t *data = a->data;
    int64_t n = a->len;
#if defined(__clang__)
#pragma clang loop unroll(disable) vectorize(disable)
#endif
    for (int64_t i = 0; i < n; i++) {
        void *e = (void *)(uintptr_t)data[i];
        if (!e) continue;
        PionHeader *h = pion_hdr(e);
        uint16_t flags = PION_HDR_FLAGS(h);
        if (__builtin_expect((flags & PION_FLAG_IMMORTAL) != 0, 0)) continue;
        if (__builtin_expect(h->owner_tid == cur_tid && cur_tid != 0u, 1)) {
            if (--h->local_rc == 0 &&
                atomic_load_explicit(&h->shared_rc, memory_order_acquire) == 0) {
#if PION_USE_SLAB
                if (__builtin_expect(h->drop_fn == NULL && (flags & PION_FLAG_SLAB) != 0 && s != NULL, 1)) {
                    uint32_t cls = (uint32_t)((flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
                    pion_slab_set_next(h, s->local_free[cls]);
                    s->local_free[cls] = h;
                } else
#endif
                {
                    pion_destroy(h, e);
                }
            }
        } else {
            pion_rc_dec(e);
        }
    }
}
#endif

static PION_HOT void pion_arr_drop(void *payload) {
    PionArray *a = (PionArray *)payload;
#if !defined(PION_PROF)
    if (a->elem_is_obj == 1 && a->elem_stride <= 8 && a->len > 0) {
#if defined(__APPLE__)
        int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
        pion_map_hint_tls(mt)->map = NULL;
        PionThreadTLS *tls = __builtin_expect(!mt, 1) ? NULL : pion_tls_raw();
        uint32_t cur_tid = __builtin_expect(!mt, 1) ? 1u : tls->tid;
#if PION_USE_SLAB
        PionSlabTLS *s = __builtin_expect(!mt, 1) ? &g_main_slab : tls->slab;
#endif
        int64_t *data = a->data;
        int64_t n = a->len;
#pragma clang loop unroll(disable) vectorize(disable)
        for (int64_t i = 0; i < n; i++) {
            void *e = (void *)(uintptr_t)data[i];
            if (!e) continue;
            PionHeader *h = pion_hdr(e);
            uint16_t flags = PION_HDR_FLAGS(h);
            if (__builtin_expect((flags & PION_FLAG_IMMORTAL) != 0, 0)) continue;
            if (__builtin_expect(h->owner_tid == cur_tid && cur_tid != 0u, 1)) {
                if (--h->local_rc == 0) {
                    if (__builtin_expect(!mt, 1) ||
                        atomic_load_explicit(&h->shared_rc, memory_order_acquire) == 0) {
#if PION_USE_SLAB
                        if (__builtin_expect(h->drop_fn == NULL && (flags & PION_FLAG_SLAB) != 0 && s != NULL, 1)) {
                            uint32_t cls = (uint32_t)((flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
                            pion_slab_set_next(h, s->local_free[cls]);
                            s->local_free[cls] = h;
                        } else
#endif
                        {
                            pion_destroy(h, e);
                        }
                    }
                }
            } else {
                pion_rc_dec(e);
            }
        }
#else
        if (__builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)) {
            g_main_tls.map_hint.map = NULL;
            int64_t *data = a->data;
            int64_t n = a->len;
#if defined(__clang__)
#pragma clang loop unroll(disable) vectorize(disable)
#endif
            for (int64_t i = 0; i < n; i++) {
                void *e = (void *)(uintptr_t)data[i];
                if (!e) continue;
                PionHeader *h = pion_hdr(e);
                uint16_t flags = h->flags;
                if (__builtin_expect((flags & PION_FLAG_IMMORTAL) != 0, 0)) continue;
                if (__builtin_expect(h->owner_tid != 0, 1)) {
                    if (--h->local_rc == 0) {
#if PION_USE_SLAB
                        if (__builtin_expect(h->drop_fn == NULL && (flags & PION_FLAG_SLAB) != 0, 1)) {
                            uint32_t cls = (uint32_t)((flags >> PION_FLAG_SLAB_CLS_SHIFT) & PION_FLAG_SLAB_CLS_MASK);
                            pion_slab_set_next(h, g_main_slab.local_free[cls]);
                            g_main_slab.local_free[cls] = h;
                        } else
#endif
                        {
                            pion_destroy(h, e);
                        }
                    }
                } else {
                    pion_rc_dec(e);
                }
            }
        } else {
            pion_arr_drop_mt(a);
        }
#endif
    } else
#endif
    {
        pion_arr_foreach_obj(a, PION_RC_OP_DEC);
    }
    if (a->data && a->data != (int64_t *)(a + 1)) {
        pion_slab_raw_free(a->data, (size_t)a->cap * pion_arr_stride(a),
                           (pion_hdr(a)->flags & PION_FLAG_FROZEN) != 0);
    }
    a->data = NULL;
}

static PION_NOINLINE PION_MINSIZE void pion_arr_reserve(PionArray *a, int64_t min_cap) {
    size_t stride = pion_arr_stride(a);
    if (__builtin_expect(min_cap > PION_MAX_CONTAINER_LEN, 0)) {
        pion_die_len();
    }
    int64_t ocap = a->cap;
    int64_t ncap = ocap >= 4 ? ocap : 4;
    while (ncap < min_cap) {
        ncap = (ncap >= PION_MAX_CONTAINER_LEN / 2) ? PION_MAX_CONTAINER_LEN : ncap * 2;
    }
    if (__builtin_expect(ncap < min_cap || (sizeof(size_t) < 8 && (size_t)ncap > SIZE_MAX / stride), 0)) {
        pion_die_len();
    }
    size_t new_bytes = (size_t)ncap * stride;
    PionHeader *h = pion_hdr(a);
    int64_t *old = a->data;
    /* Zero old_bytes copies inline data out without freeing the interior pointer. */
    a->data = (int64_t *)pion_slab_raw_realloc(
        old, old == (int64_t *)(a + 1) ? 0u : (size_t)ocap * stride,
        (size_t)a->len * stride, new_bytes,
        (h->flags & PION_FLAG_FROZEN) != 0);
    a->cap = ncap;
    /* Empty and inline scalar Arrays carry no drop_fn; the separate buffer
     * needs pion_arr_drop to be released. The empty asm hides the stored
     * value from interprocedural analysis: a direct store of pion_arr_drop
     * into hdr->drop_fn lets GCC 16 speculatively devirtualize the drop
     * call in pion_destroy to pion_arr_drop, linking it (with
     * pion_arr_drop_mt and pion_slab_raw_free) into every program. */
    if (!h->drop_fn) {
        PionDropFn df = pion_arr_drop;
#if defined(__GNUC__) || defined(__clang__)
#ifndef PION_MODEL_CHECK
        __asm__("" : "+r"(df));
#endif
#endif
        h->drop_fn = df;
    }
}

static PION_NOINLINE PION_MINSIZE void pion_arr_grow(PionArray *a) {
    pion_arr_reserve(a, a->len + 1);
}

/* Arrays of up to PION_ARR_INLINE_MAX bytes of elements live in the same
 * allocation as their PionArray (data == (int64_t *)(a + 1)), like inline
 * Bytes: header + PionArray + data stay within the 512 B slab class. Growing
 * past cap moves the elements to a separate buffer (pion_arr_reserve); the
 * inline bytes are freed only with the object, and take_imm never steals them.
 * Inline is told by address (data == a + 1), so every PionArray allocation
 * reserves at least PION_ARR_MIN_INLINE bytes past the struct: a + 1 then lies
 * inside the object's own allocation and no separate buffer can start there
 * (a bare 56 B header + PionArray would fill the 56 B slab class exactly and
 * the next slot, possibly a separate buffer, would begin at a + 1). */
#define PION_ARR_MIN_INLINE 8u
#define PION_ARR_INLINE_MAX \
    (512u - (uint32_t)sizeof(PionHeader) - (uint32_t)sizeof(PionArray))
_Static_assert((sizeof(PionHeader) + sizeof(PionArray)) % 8u == 0u,
               "inline Array elements must be 8-byte aligned");
#if PION_USE_SLAB
_Static_assert(sizeof(PionHeader) + sizeof(PionArray) + PION_ARR_INLINE_MAX == 512u,
               "inline Array must fill exactly the 512 B slab class");
#endif

/* Finish arrays that need separate storage or a nonempty zero fill.
 * Keep this a tail call and let the compiler use the normal memset path:
 * optimizing for size here can turn a large fill into bytewise rep stosb. */
static PION_NOINLINE void *pion_arr_new_init(PionArray *a, size_t nbytes, int zero) {
    if (nbytes > PION_ARR_INLINE_MAX) {
        a->data = (int64_t *)(zero ? pion_slab_raw_alloc_zero(nbytes) : pion_slab_raw_alloc(nbytes));
    } else {
        memset(a->data, 0, nbytes);
    }
    if (zero) a->len = a->cap;
    return a;
}

PION_HOT void *pion_arr_new(int64_t cap, int32_t elem_flags) {
    uint32_t f = (uint32_t)elem_flags & ~0x40000000u;
    int zero = (elem_flags & 0x40000000) != 0;
    int32_t elem_stride = f > 2u ? (int32_t)(f & 0xFFu) : (int32_t)(f == 2u);
    int32_t elem_is_obj = f > 2u ? (int32_t)(f >> 8) : (int32_t)(f == 1u);
    size_t stride = elem_stride ? (size_t)elem_stride : sizeof(int64_t);
    if (__builtin_expect(cap > PION_MAX_CONTAINER_LEN || (sizeof(size_t) < 8 && cap > 0 && (size_t)cap > SIZE_MAX / stride), 0)) {
        pion_die_len();
    }
    size_t nbytes = cap > 0 ? (size_t)cap * stride : 0;
    /* Elements of at most PION_ARR_INLINE_MAX bytes live in the same
     * allocation: one allocation and one free; no drop_fn unless elements
     * hold RC. An empty array of <= 8 B elements uses the PION_ARR_MIN_INLINE
     * bytes every array reserves anyway as its first slots (1 x 8 B, 2 x 4 B
     * or 8 x 1 B; 8 / stride is 0 for wider elements, which keep
     * data == NULL, cap == 0), so `let xs = []; xs.push(x)` needs no buffer.
     * Larger arrays get a separate buffer released by pion_arr_drop.
     * Keep a single allocation site across element kinds to avoid duplicating
     * the allocation and initialization code. */
    int inl = nbytes <= (size_t)PION_ARR_INLINE_MAX;
    int64_t icap = cap > 0 ? cap : (int64_t)(PION_ARR_MIN_INLINE / stride);
    size_t extra = (inl && nbytes > PION_ARR_MIN_INLINE) ? nbytes : PION_ARR_MIN_INLINE;
    PionArray *a = (PionArray *)pion_alloc_uninit((uint32_t)(sizeof(PionArray) + extra), PION_TAG_ARRAY,
                                                  (!inl || (elem_is_obj && icap)) ? pion_arr_drop : NULL);
    a->len = 0;
    a->cap = icap;
    a->elem_is_obj = elem_is_obj;
    a->elem_stride = elem_stride;
    a->data = icap ? (int64_t *)(a + 1) : NULL;
    if (!inl || (zero && nbytes)) return pion_arr_new_init(a, nbytes, zero);
    return a;
}

PION_NOINLINE PION_MINSIZE void *pion_arr_push_flat_grow(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    pion_arr_grow(a);
    return (char *)a->data + (size_t)a->len * pion_arr_stride(a);
}

PION_MINSIZE int64_t pion_arr_len(void *a_ptr) {
    if (!a_ptr) return 0;
    return ((PionArray *)a_ptr)->len;
}

PION_HOT void pion_arr_push(void *a_ptr, int64_t val) {
    PionArray *a = (PionArray *)a_ptr;
    if (__builtin_expect(a->len == a->cap, 0)) {
        pion_arr_grow(a);
    }
    if (__builtin_expect(a->elem_stride == 1, 0)) {
        ((uint8_t *)a->data)[a->len++] = (uint8_t)val;
        return;
    }
    if (__builtin_expect(a->elem_stride == 4, 0)) {
        ((uint32_t *)a->data)[a->len++] = (uint32_t)val;
        return;
    }
    if (a->elem_is_obj) {
        pion_adopt(a, val);
        pion_rc_inc((void *)(uintptr_t)val);
    }
    a->data[a->len++] = val;
}

PION_HOT void pion_arr_push_owned(void *a_ptr, int64_t val) {
    PionArray *a = (PionArray *)a_ptr;
    if (__builtin_expect(a->len == a->cap, 0)) {
        pion_arr_grow(a);
    }
    if (__builtin_expect(a->elem_stride == 1, 0)) {
        ((uint8_t *)a->data)[a->len++] = (uint8_t)val;
        return;
    }
    if (__builtin_expect(a->elem_stride == 4, 0)) {
        ((uint32_t *)a->data)[a->len++] = (uint32_t)val;
        return;
    }
    if (a->elem_is_obj) {
        pion_adopt(a, val);
    }
    a->data[a->len++] = val;
}

PION_MINSIZE_WHOLE int64_t pion_arr_get(void *a_ptr, int64_t idx) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || (uint64_t)idx >= (uint64_t)a->len) {
        PION_FAIL(arr_get);
    }
    if (a->elem_stride == 1) {
        return (int64_t)((uint8_t *)a->data)[idx];
    }
    if (a->elem_stride == 4) {
        return (int64_t)((uint32_t *)a->data)[idx];
    }
    return a->data[idx];
}

PION_MINSIZE_WHOLE void pion_arr_set(void *a_ptr, int64_t idx, int64_t val) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || (uint64_t)idx >= (uint64_t)a->len) {
        PION_FAIL(arr_set);
    }
    if (a->elem_stride == 1) {
        ((uint8_t *)a->data)[idx] = (uint8_t)val;
        return;
    }
    if (a->elem_stride == 4) {
        ((uint32_t *)a->data)[idx] = (uint32_t)val;
        return;
    }
    if (a->elem_is_obj) {
        pion_adopt(a, val);
        pion_rc_inc((void *)(uintptr_t)val);
        pion_rc_dec((void *)(uintptr_t)a->data[idx]);
    }
    a->data[idx] = val;
}

PION_MINSIZE_WHOLE int64_t pion_arr_pop(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || a->len <= 0) {
        PION_FAIL(arr_pop);
    }
    /* Transfers slot ownership to caller (no RC dec) */
    int64_t idx = a->len - 1;
    int64_t v = pion_arr_get(a, idx);
    a->len = idx;
    return v;
}

PION_MINSIZE void *pion_arr_copy(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a) return pion_arr_new(0, 0);
    int32_t flags = (a->elem_stride > 1) ? (a->elem_stride | (a->elem_is_obj << 8))
                                         : (a->elem_stride == 1 ? 2 : a->elem_is_obj);
    void *cp = pion_arr_new(a->len, flags);
    pion_arr_extend(cp, a_ptr);
    return cp;
}

PION_MINSIZE void *pion_arr_take_imm(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a) return pion_arr_new(0, 0);
    void *stolen = pion_steal_buf(a, 3 | (a->data != (int64_t *)(a + 1) ? 4 : 0), pion_arr_drop);
    if (stolen) return stolen;
    void *out = pion_arr_copy(a_ptr);
    pion_arr_clear(a_ptr);
    return out;
}

PION_MINSIZE void pion_arr_extend(void *dst_ptr, void *src_ptr) {
    PionArray *dst = (PionArray *)dst_ptr;
    PionArray *src = (PionArray *)src_ptr;
    if (!dst || !src || src->len <= 0) return;
    int64_t dlen = dst->len;
    int64_t slen = src->len;
    if (__builtin_expect(slen > PION_MAX_CONTAINER_LEN - dlen, 0)) {
        pion_die_len();
    }
    int64_t nlen = dlen + slen;
    if (nlen > dst->cap) {
        pion_arr_reserve(dst, nlen);
    }
    size_t stride = pion_arr_stride(dst);
    /* Reallocation above runs before copying, so self-alias (dst == src) copies
     * disjoint ranges [0..dlen) -> [dlen..2*dlen). */
    memcpy((char *)dst->data + (size_t)dlen * stride, src->data, (size_t)slen * stride);
    dst->len = nlen;
    if (dst->elem_is_obj) {
        pion_arr_foreach_obj_from(dst, dlen, PION_RC_OP_INC);
        if (pion_hdr(dst)->owner_tid == 0) {
            pion_arr_foreach_obj_from(dst, dlen, PION_RC_OP_FREEZE);
        }
    }
}

PION_MINSIZE void pion_arr_truncate(void *a_ptr, int64_t new_len) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a) return;
    if (new_len < 0) new_len = 0;
    if (new_len >= a->len) return;
    pion_arr_foreach_obj_from(a, new_len, PION_RC_OP_DEC);
    a->len = new_len;
}

PION_MINSIZE void pion_arr_clear(void *a_ptr) {
    pion_arr_truncate(a_ptr, 0);
}

PION_MINSIZE void pion_arr_reverse(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || a->len <= 1) return;
    size_t stride = pion_arr_stride(a);
    uint8_t *lo = (uint8_t *)a->data;
    uint8_t *hi = lo + (size_t)(a->len - 1) * stride;
    while (lo < hi) {
        size_t k = 0;
        for (; k + sizeof(uint64_t) <= stride; k += sizeof(uint64_t)) {
            uint64_t x, y;
            memcpy(&x, lo + k, sizeof(x));
            memcpy(&y, hi + k, sizeof(y));
            memcpy(lo + k, &y, sizeof(y));
            memcpy(hi + k, &x, sizeof(x));
        }
        for (; k < stride; k++) {
            uint8_t t = lo[k];
            lo[k] = hi[k];
            hi[k] = t;
        }
        lo += stride;
        hi -= stride;
    }
}

PION_MINSIZE void *pion_arr_join(void *a_ptr, void *sep_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || a->len <= 0) return pion_empty_str();
    void *sb = pion_strbuf_new(64);
    for (int64_t i = 0; i < a->len; i++) {
        if (i > 0) pion_strbuf_push_str(sb, sep_ptr);
        pion_strbuf_push_str(sb, (void *)(uintptr_t)a->data[i]);
    }
    void *out = pion_strbuf_to_str(sb);
    pion_rc_dec(sb);
    return out;
}

static PION_MINSIZE int pion_cmp_i64_qsort(const void *pa, const void *pb) {
    int64_t a = *(const int64_t *)pa;
    int64_t b = *(const int64_t *)pb;
    return (a > b) - (a < b);
}

static PION_MINSIZE int pion_cmp_u8_qsort(const void *pa, const void *pb) {
    uint8_t a = *(const uint8_t *)pa;
    uint8_t b = *(const uint8_t *)pb;
    return (int)a - (int)b;
}

static PION_MINSIZE int pion_cmp_i32_qsort(const void *pa, const void *pb) {
    int32_t a = *(const int32_t *)pa;
    int32_t b = *(const int32_t *)pb;
    return (a > b) - (a < b);
}

PION_MINSIZE void pion_arr_sort_int(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || a->len <= 1) return;
    size_t sz = sizeof(int64_t);
    int (*cmp)(const void *, const void *) = pion_cmp_i64_qsort;
    if (a->elem_stride == 1) {
        sz = 1;
        cmp = pion_cmp_u8_qsort;
    } else if (a->elem_stride == 4) {
        sz = sizeof(int32_t);
        cmp = pion_cmp_i32_qsort;
    }
    qsort(a->data, (size_t)a->len, sz, cmp);
}

static PION_MINSIZE int pion_cmp_str_qsort(const void *pa, const void *pb) {
    void *sa = (void *)(uintptr_t)(*(const int64_t *)pa);
    void *sb = (void *)(uintptr_t)(*(const int64_t *)pb);
    return (int)pion_str_cmp(sa, sb);
}

PION_MINSIZE void pion_arr_sort_str(void *a_ptr) {
    PionArray *a = (PionArray *)a_ptr;
    if (!a || a->len <= 1) return;
    qsort(a->data, (size_t)a->len, sizeof(int64_t), pion_cmp_str_qsort);
}

/* ============================================================================
 * 5. String-Keyed Hash Map (Open Addressing, 64-bit Block Hash)
 * ============================================================================ */

static uint64_t g_pion_hash_seeds[2];

static inline uint64_t pion_splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint64_t pion_wymix(uint64_t a, uint64_t b) {
#if defined(_MSC_VER) && !defined(__clang__)
    uint64_t hi;
    uint64_t lo = _umul128(a, b, &hi);
    return lo ^ hi;
#else
    __uint128_t r = (__uint128_t)a * (__uint128_t)b;
    return (uint64_t)r ^ (uint64_t)(r >> 64);
#endif
}

#if (defined(__GNUC__) || defined(__clang__)) && !(defined(PION_MODEL_CHECK) && defined(__GENMC__))
static PION_MINSIZE __attribute__((constructor)) void pion_rt_init_hash_seed(void) {
    const char *env = getenv("PION_HASH_SEED");
    uint64_t s0;
    if (env && env[0] != '\0') {
        s0 = (uint64_t)strtoull(env, NULL, 0);
    } else {
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__ANDROID__)
        arc4random_buf(g_pion_hash_seeds, sizeof(g_pion_hash_seeds));
        return;
#else
#if defined(__linux__)
        if (getrandom(g_pion_hash_seeds, sizeof(g_pion_hash_seeds), 0) == (ssize_t)sizeof(g_pion_hash_seeds)) return;
#endif
        /* No kernel randomness: the clock and two randomized addresses. */
        s0 = (uint64_t)pion_clock_monotonic_us() ^ ((uint64_t)(uintptr_t)&s0 << 16) ^ (uint64_t)(uintptr_t)g_pion_hash_seeds;
#ifdef _WIN32
        s0 ^= (uint64_t)GetCurrentProcessId() << 32;
#endif
#endif
    }
    g_pion_hash_seeds[0] = s0;
    g_pion_hash_seeds[1] = pion_splitmix64(s0 ^ 0x9e3779b97f4a7c15ULL);
}
#endif

/* Single caller (pion_map_find_key): always inlined there. */
static inline uint64_t pion_hash_bytes(const unsigned char *p, size_t len) {
    size_t orig_len = len;
    uint64_t s1 = g_pion_hash_seeds[0] ^ 0x517cc1b727220a95ULL;
    uint64_t s2 = g_pion_hash_seeds[1] ^ 0x9e3779b97f4a7c15ULL;
    uint64_t h = s1 ^ ((uint64_t)orig_len * 0x9e3779b97f4a7c15ULL);
    while (__builtin_expect(len > 8, 0)) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = pion_wymix(w ^ s1, h ^ s2);
        p += 8;
        len -= 8;
    }
    uint64_t tail = 0;
    if (__builtin_expect(len >= 4, 1)) {
        uint32_t lo, hi;
        memcpy(&lo, p, 4);
        memcpy(&hi, p + len - 4, 4);
        tail = (uint64_t)lo | ((uint64_t)hi << 32);
    } else if (len >= 2) {
        uint16_t w2;
        memcpy(&w2, p, 2);
        tail = (uint64_t)w2 | ((uint64_t)p[len - 1] << 16);
    } else if (len == 1) {
        tail = (uint64_t)p[0];
    }
    h = pion_wymix(tail ^ s1, h ^ s2);
    h = pion_wymix(h ^ (uint64_t)orig_len, s2 ^ 0x94d049bb133111ebULL);
    if (!h) h = 1;
    return h;
}

/* Merged key-hash + linear-probe hot path: returns matching occupied slot or first empty slot.
 * Caller must ensure m->cap > 0, m->entries != NULL, and (m->key_is_int || k || data).
 * A String key is k (data == NULL) or the bytes (data, len); a non-NULL k also matches
 * a stored key by identity before its bytes are compared. Integer keys use k only. */
static PION_NOINLINE PION_HOT PionMapEntry *pion_map_find_key(
    const PionMap *m, const void *k, const char *data, int64_t len, uint64_t *out_h) {
    uint64_t h;
    if (m->key_is_int) {
        uint64_t x = (uint64_t)(uintptr_t)k;
        uint64_t s1 = g_pion_hash_seeds[0] ^ 0x517cc1b727220a95ULL;
        uint64_t s2 = g_pion_hash_seeds[1] ^ 0x9e3779b97f4a7c15ULL;
        h = pion_wymix(x ^ s1, s2);
        if (!h) h = 1;
    } else {
        if (!data) {
            data = ((const PionString *)k)->data;
            len = ((const PionString *)k)->len;
        }
        h = pion_hash_bytes((const unsigned char *)data, (size_t)len);
    }
    if (out_h) *out_h = h;
    uint64_t mask = (uint64_t)(m->cap - 1);
    uint64_t idx = h & mask;
    PionMapEntry *entries = m->entries;
    for (;;) {
        PionMapEntry *e = &entries[idx];
        if (e->state == 0) {
            return e;
        }
        if (m->key_is_int) {
            if (e->key == (const PionString *)k) {
                return e;
            }
        } else if (e->hash == h && (e->key == (const PionString *)k ||
                   (e->key->len == len && pion_mem_eq_fast(e->key->data, data, (size_t)len)))) {
            return e;
        }
        idx = (idx + 1) & mask;
    }
}

#define pion_map_find(m, k, out_h) pion_map_find_key((m), (k), NULL, 0, (out_h))

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_map_hint_invalidate(const PionMap *m) {
    PionMapHint *mh = __builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)
        ? &g_main_tls.map_hint : &pion_tls_raw()->map_hint;
    if (mh->map == m) {
        mh->map = NULL;
    }
}

PION_MINSIZE_WHOLE static void pion_map_drop(void *payload) {
    PionMap *m = (PionMap *)payload;
    pion_map_hint_invalidate(m);
    if (m->entries) {
        pion_map_foreach_obj(m, PION_RC_OP_DEC);
        pion_slab_raw_free(m->entries, (size_t)m->cap * sizeof(PionMapEntry),
                           (pion_hdr(m)->flags & PION_FLAG_FROZEN) != 0);
        m->entries = NULL;
    }
}

static PION_NOINLINE PION_MINSIZE void pion_map_grow(PionMap *m, int64_t new_cap) {
    pion_map_hint_invalidate(m);
    size_t new_bytes = (size_t)new_cap * sizeof(PionMapEntry);
    PionMapEntry *ne = (PionMapEntry *)pion_slab_raw_alloc_zero(new_bytes);
    uint64_t mask = (uint64_t)(new_cap - 1);
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->entries[i].state == 1) {
            uint64_t idx = m->entries[i].hash & mask;
            while (ne[idx].state == 1) {
                idx = (idx + 1) & mask;
            }
            ne[idx] = m->entries[i];
        }
    }
    if (m->entries) {
        pion_slab_raw_free(m->entries, (size_t)m->cap * sizeof(PionMapEntry),
                           (pion_hdr(m)->flags & PION_FLAG_FROZEN) != 0);
    }
    m->entries = ne;
    m->cap = new_cap;
}

PION_MINSIZE_WHOLE void *pion_map_new(int32_t val_is_obj) {
    PionMap *m = (PionMap *)pion_alloc((uint32_t)sizeof(PionMap), PION_TAG_MAP, pion_map_drop);
    m->val_is_obj = val_is_obj ? 1 : 0;
    return m;
}

PION_MINSIZE_WHOLE void *pion_map_new_int(int32_t val_is_obj) {
    PionMap *m = (PionMap *)pion_map_new(val_is_obj);
    m->key_is_int = 1;
    return m;
}

PION_MINSIZE_WHOLE int64_t pion_map_len(void *m_ptr) {
    if (!m_ptr) return 0;
    return ((PionMap *)m_ptr)->len;
}

PION_HOT void pion_map_set(void *m_ptr, void *key_str, int64_t val) {
    PionMap *m = (PionMap *)m_ptr;
    PionString *k = (PionString *)key_str;
    if (__builtin_expect(!m || (!m->key_is_int && !k), 0)) PION_FAIL(map_null);
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    PionMapHint *mh = pion_map_hint_tls(mt);
    PionMapEntry *e;
    uint64_t h;
    if (__builtin_expect(mh->map == m && mh->key == k, 1)) {
        e = (PionMapEntry *)mh->entry;
        if (__builtin_expect(e->state == 1, 1)) {
            goto update_existing;
        }
        if (__builtin_expect(m->cap > 0 && (m->len + 1) * 10 < m->cap * 7, 1)) {
            h = mh->hash;
            goto insert_new;
        }
    }
    if (__builtin_expect(m->cap == 0, 0)) {
        pion_map_grow(m, 16);
    } else if (__builtin_expect((m->len + 1) * 10 >= m->cap * 7, 0)) {
        pion_map_grow(m, m->cap * 2);
    }
    e = pion_map_find(m, k, &h);
    if (e->state == 1) {
    update_existing:
        if (m->val_is_obj) {
            pion_adopt(m, val);
            pion_rc_inc((void *)(uintptr_t)val);
            int64_t old_val = e->val;
            e->val = val;
            pion_rc_dec((void *)(uintptr_t)old_val);
        } else {
            e->val = val;
        }
        return;
    }
insert_new:
    if (mh->map == m) {
        mh->map = NULL;
    }
    if (!m->key_is_int) {
        pion_adopt(m, (int64_t)(uintptr_t)k);
        pion_rc_inc(k);
    }
    if (m->val_is_obj) {
        pion_adopt(m, val);
        pion_rc_inc((void *)(uintptr_t)val);
    }
    e->key = k;
    e->hash = h;
    e->val = val;
    e->state = 1;
    m->len++;
}

/* Probe a String-keyed scalar map for a key given as a whole String (whole != NULL;
 * matched by identity first) or as validated bytes (data, len). Returns the value
 * slot of a present key, which the caller may overwrite while the map is not
 * otherwise touched, or NULL (the caller then inserts with pion_map_set). */
PION_HOT int64_t *pion_map_scalar_entry(PionMap *m, const char *data, int64_t len, PionString *whole) {
    if (!m || !m->cap) return NULL;
    PionMapEntry *e = pion_map_find_key(m, whole, whole ? NULL : data, len, NULL);
    return e->state ? &e->val : NULL;
}

PION_NOINLINE PION_HOT int32_t pion_map_try_get(void *m_ptr, void *key_str, int64_t *out_val) {
    PionMap *m = (PionMap *)m_ptr;
    PionString *k = (PionString *)key_str;
    if (__builtin_expect(!m || (!m->key_is_int && !k) || m->len == 0, 0)) return 0;
    int mt = atomic_load_explicit(&g_pion_mt, memory_order_relaxed);
    PionMapHint *mh = pion_map_hint_tls(mt);
    if (__builtin_expect(mh->map == m && mh->key == k &&
                         ((PionMapEntry *)mh->entry)->state == 1, 0)) {
        if (out_val) *out_val = ((PionMapEntry *)mh->entry)->val;
        return 1;
    }
    uint64_t h;
    PionMapEntry *e = pion_map_find(m, k, &h);
    int can_hint = !mt;
    if (!can_hint) {
        uint32_t tid = PION_TLS_HOT()->tid;
        if (tid != 0u && pion_hdr(m)->owner_tid == tid) {
            can_hint = m->key_is_int ||
                       pion_hdr(k)->owner_tid == tid ||
                       PION_HDR_IMMORTAL(pion_hdr(k));
        }
    }
    if (__builtin_expect(can_hint, 1)) {
        mh->map = m;
        mh->key = k;
        mh->entry = e;
        mh->hash = h;
    }
    if (e->state == 1) {
        if (out_val) *out_val = e->val;
        return 1;
    }
    return 0;
}

PION_HOT int32_t pion_map_has(void *m_ptr, void *key_str) {
    return pion_map_try_get(m_ptr, key_str, NULL);
}

PION_HOT int64_t pion_map_get(void *m_ptr, void *key_str) {
    int64_t out = 0;
    if (__builtin_expect(!pion_map_try_get(m_ptr, key_str, &out), 0)) {
        PION_FAIL(map_miss);
    }
    return out;
}

PION_MINSIZE_WHOLE void pion_map_remove(void *m_ptr, void *key_str) {
    PionMap *m = (PionMap *)m_ptr;
    PionString *k = (PionString *)key_str;
    if (!m || (!m->key_is_int && !k) || m->len == 0 || m->cap == 0) return;
    PionMapEntry *e = pion_map_find(m, k, NULL);
    if (e->state == 0) return;
    pion_map_hint_invalidate(m);
    uint64_t mask = (uint64_t)(m->cap - 1);
    uint64_t idx = (uint64_t)(e - m->entries);
    if (!m->key_is_int) {
        pion_rc_dec(e->key);
    }
    if (m->val_is_obj) {
        pion_rc_dec((void *)(uintptr_t)e->val);
    }
    m->len--;
    /* Backward-shift deletion to keep probe chains intact without tombstones */
    uint64_t hole = idx;
    uint64_t cur = (idx + 1) & mask;
    while (m->entries[cur].state == 1) {
        uint64_t home = m->entries[cur].hash & mask;
        if (((hole - home) & mask) < ((cur - home) & mask)) {
            m->entries[hole] = m->entries[cur];
            hole = cur;
        }
        cur = (cur + 1) & mask;
    }
    memset(&m->entries[hole], 0, sizeof(PionMapEntry));
}

PION_MINSIZE void pion_map_clear(void *m_ptr) {
    PionMap *m = (PionMap *)m_ptr;
    if (!m || m->len == 0 || !m->entries) return;
    pion_map_hint_invalidate(m);
    pion_map_foreach_obj(m, PION_RC_OP_DEC);
    memset(m->entries, 0, (size_t)m->cap * sizeof(PionMapEntry));
    m->len = 0;
}

PION_MINSIZE void *pion_map_copy(void *m_ptr) {
    PionMap *m = (PionMap *)m_ptr;
    if (!m) return pion_map_new(0);
    PionMap *cp = (PionMap *)(m->key_is_int ? pion_map_new_int(m->val_is_obj) : pion_map_new(m->val_is_obj));
    if (m->cap > 0 && m->entries) {
        size_t bytes = (size_t)m->cap * sizeof(PionMapEntry);
        cp->entries = (PionMapEntry *)pion_slab_raw_alloc(bytes);
        memcpy(cp->entries, m->entries, bytes);
        cp->cap = m->cap;
        cp->len = m->len;
        pion_map_foreach_obj(cp, PION_RC_OP_INC);
    }
    return cp;
}

PION_MINSIZE_WHOLE void *pion_map_keys(void *m_ptr) {
    PionMap *m = (PionMap *)m_ptr;
    int64_t n = m ? m->len : 0;
    void *arr = pion_arr_new(n, (m && m->key_is_int) ? 0 : 1);
    if (!m || !m->entries) return arr;
    for (int64_t i = 0; i < m->cap; i++) {
        if (m->entries[i].state == 1) {
            pion_arr_push(arr, (int64_t)(uintptr_t)m->entries[i].key);
        }
    }
    return arr;
}

/* ============================================================================
 * 6. Concurrency (pthread / Win32 SRWLOCK+CONDITION_VARIABLE)
 * ============================================================================ */

#ifdef _WIN32
typedef SRWLOCK pion_mu_t;
typedef CONDITION_VARIABLE pion_cv_t;
typedef HANDLE pion_thread_t;
#define pion_mu_init(m)      InitializeSRWLock(m)
#define pion_mu_destroy(m)   ((void)(m))
#define pion_mu_lock(m)      AcquireSRWLockExclusive(m)
#define pion_mu_unlock(m)    ReleaseSRWLockExclusive(m)
#define pion_cv_init(c)      InitializeConditionVariable(c)
#define pion_cv_destroy(c)   ((void)(c))
#define pion_cv_wait(c, m)   SleepConditionVariableSRW((c), (m), INFINITE, 0)
#define pion_cv_signal(c)    WakeConditionVariable(c)
#define pion_cv_broadcast(c) WakeAllConditionVariable(c)
#else
typedef pthread_mutex_t pion_mu_t;
#if defined(PION_MODEL_CHECK) && defined(__GENMC__)
typedef McCond pion_cv_t;
#else
typedef pthread_cond_t pion_cv_t;
#endif
typedef pthread_t pion_thread_t;
#define pion_mu_init(m)      pthread_mutex_init((m), NULL)
#define pion_mu_destroy(m)   pthread_mutex_destroy(m)
#define pion_mu_lock(m)      pthread_mutex_lock(m)
#define pion_mu_unlock(m)    pthread_mutex_unlock(m)
#if defined(PION_MODEL_CHECK) && defined(__GENMC__)
#define pion_cv_init(c)      mc_cv_init(c)
#define pion_cv_destroy(c)   mc_cv_destroy(c)
#define pion_cv_wait(c, m)   mc_cv_wait((c), (m))
#define pion_cv_signal(c)    mc_cv_wake((c), 0)
#define pion_cv_broadcast(c) mc_cv_wake((c), 1)
#else
#define pion_cv_init(c)      pthread_cond_init((c), NULL)
#define pion_cv_destroy(c)   pthread_cond_destroy(c)
#define pion_cv_wait(c, m)   pthread_cond_wait((c), (m))
#define pion_cv_signal(c)    pthread_cond_signal(c)
#define pion_cv_broadcast(c) pthread_cond_broadcast(c)
#endif
#endif

/* Before a thread blocks (a sleep, a channel receive): flush its slab caches
 * when a trim asked for it since its last flush, so an idle thread does not
 * keep its free slots from the next trim. The hook is armed by the first
 * trim, so until then this is one load. */
PION_RT_SHARED_FN PION_NOINLINE PION_COLD PION_MINSIZE void pion_slab_idle(void) {
#if PION_USE_SLAB
    if (atomic_load_explicit(&g_pion_mt, memory_order_relaxed)) {
        PionSlabFlushFn fn = atomic_load_explicit(&g_slab_vm.trim_flush_fn, memory_order_acquire);
        if (fn) (void)fn();
    }
#endif
}

typedef struct PionScopeNode {
    struct PionScopeNode *next;
    pion_thread_t th;
    void (*fn)(void *env);
    void *env;
    _Atomic int32_t done;
} PionScopeNode;

typedef struct PionScope {
    pion_mu_t mu;
    PionScopeNode *head;
} PionScope;

#ifdef PION_TEST_SCOPE_REAP_HOOK
pion_atomic_u32 pion_test_scope_done_total = 0;
pion_atomic_u32 pion_test_scope_reaped_total = 0;

/* Test-only: the next thread to take a tid gets `tid`. */
void pion_test_set_next_tid(uint64_t tid) {
    atomic_store_explicit(&g_next_tid, tid, memory_order_relaxed);
}
/* Test-only: free TP cache slots that still point at a thread's TLS. */
int pion_test_tp_cache_stale(void) {
    int n = 0;
#if PION_TP_CACHE
    for (size_t i = 0; i < PION_TP_SLOTS; i++) {
        n += atomic_load_explicit(&g_tp_cache[i].tp, memory_order_acquire) == 0u && g_tp_cache[i].tls != NULL;
    }
#endif
    return n;
}
#endif

#ifdef _WIN32
static PION_COLD PION_MINSIZE unsigned __stdcall pion_spawn_trampoline(void *arg) {
    (void)pion_tls_mt();
    PionScopeNode *node = (PionScopeNode *)arg;
    node->fn(node->env);
    if (node->env) {
        pion_rc_dec(node->env);
    }
    atomic_store_explicit(&node->done, 1, memory_order_release);
#ifdef PION_TEST_SCOPE_REAP_HOOK
    atomic_fetch_add_explicit(&pion_test_scope_done_total, 1u, memory_order_release);
#endif
    return 0;
}
#else
static PION_COLD PION_MINSIZE void *pion_spawn_trampoline(void *arg) {
    (void)pion_tls_mt();
    PionScopeNode *node = (PionScopeNode *)arg;
    node->fn(node->env);
    if (node->env) {
        pion_rc_dec(node->env);
    }
    atomic_store_explicit(&node->done, 1, memory_order_release);
#ifdef PION_TEST_SCOPE_REAP_HOOK
    atomic_fetch_add_explicit(&pion_test_scope_done_total, 1u, memory_order_release);
#endif
    return NULL;
}
#endif

static PION_NOINLINE PION_MINSIZE int pion_scope_reap_pass(PionScope *s, int all) {
    PionScopeNode *reap = NULL;
    pion_mu_lock(&s->mu);
    if (all) {
        reap = s->head;
        s->head = NULL;
    } else {
        PionScopeNode **pp = &s->head;
        while (*pp) {
            PionScopeNode *cur = *pp;
            if (atomic_load_explicit(&cur->done, memory_order_acquire)) {
                *pp = cur->next;
                cur->next = reap;
                reap = cur;
            } else {
                pp = &cur->next;
            }
        }
    }
    pion_mu_unlock(&s->mu);
    int reaped = 0;
    while (reap) {
        PionScopeNode *next = reap->next;
#ifdef _WIN32
        WaitForSingleObject(reap->th, INFINITE);
        CloseHandle(reap->th);
#else
        pthread_join(reap->th, NULL);
#endif
        pion_rt_free(reap);
        pion_heap_uncharge(sizeof(PionScopeNode));
#ifdef PION_TEST_SCOPE_REAP_HOOK
        atomic_fetch_add_explicit(&pion_test_scope_reaped_total, 1u, memory_order_release);
#endif
        reap = next;
        reaped = 1;
    }
    return reaped;
}

PION_MINSIZE static void pion_scope_drop(void *payload) {
    PionScope *s = (PionScope *)payload;
    pion_mu_destroy(&s->mu);
}

PION_MINSIZE void *pion_scope_begin(void) {
    PionScope *s = (PionScope *)pion_alloc((uint32_t)sizeof(PionScope), PION_TAG_SCOPE, pion_scope_drop);
    pion_mu_init(&s->mu);
    pion_rc_freeze(s);
    return s;
}

PION_MINSIZE void pion_scope_spawn(void *scope_ptr, void (*fn)(void *env), void *env) {
    pion_enter_mt();
    PionScope *s = (PionScope *)scope_ptr;
    if (!s || !fn) PION_FAIL(spawn);
    /* Reap already-finished worker threads before launching a new one so long-lived
     * daemon scopes hold O(concurrent_live_threads) handles and memory. */
    (void)pion_scope_reap_pass(s, 0);
    if (env) {
        pion_rc_freeze(env);
        pion_rc_inc(env);
    }
    PionScopeNode *node = (PionScopeNode *)pion_heap_alloc(sizeof(PionScopeNode), 0);
    node->next = NULL;
    node->fn = fn;
    node->env = env;
    atomic_init(&node->done, 0);

    pion_thread_t th;
#ifdef _WIN32
    /* Reserve (not commit) 8 MiB, like the main thread. */
    uintptr_t h = _beginthreadex(NULL, 8u * 1024u * 1024u, pion_spawn_trampoline, node,
                                 STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (h == 0) PION_FAIL(spawn_failed);
    th = (HANDLE)h;
#else
    /* Always an explicit 8 MiB, like the main thread and Windows (SPEC
     * contract): macOS gives secondary pthreads only 512 KiB, glibc
     * RLIMIT_STACK (2 MiB when unlimited), so deep recursion such as
     * pionc's parallel check+emit hit the guard page. Never fall back to a
     * smaller default stack: any attribute failure is fatal. */
#if defined(PION_MODEL_CHECK) && defined(__GENMC__)
    int rc = pthread_create(&th, NULL, pion_spawn_trampoline, node);
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) PION_FAIL(spawn_failed);
    int rc = pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
    if (rc == 0) rc = pthread_create(&th, &attr, pion_spawn_trampoline, node);
    pthread_attr_destroy(&attr);
#endif
    if (rc != 0) PION_FAIL(spawn_failed);
#endif

    node->th = th;
    pion_mu_lock(&s->mu);
    node->next = s->head;
    s->head = node;
    pion_mu_unlock(&s->mu);
}

PION_MINSIZE void pion_scope_end(void *scope_ptr) {
    PionScope *s = (PionScope *)scope_ptr;
    if (!s) return;
    while (pion_scope_reap_pass(s, 1)) {}
    pion_rc_dec(s);
}

/* Channel */
#if defined(PION_MODEL_CHECK)
typedef struct PionChannel {
    pion_mu_t mu;
    pion_cv_t not_empty;
    pion_cv_t not_full;
    int64_t *buf;
    int64_t cap;
    int64_t head;
    int64_t count;
    int32_t bounded;
    int32_t closed;
    int32_t elem_is_obj;
    int32_t recv_waiters;
    int32_t send_waiters;
} PionChannel;

PION_MINSIZE static void pion_chan_drop(void *payload) {
    PionChannel *c = (PionChannel *)payload;
    if (c->elem_is_obj && c->buf) {
        int64_t pos = c->head;
        for (int64_t i = 0; i < c->count; i++) {
            pion_rc_dec((void *)(uintptr_t)c->buf[pos]);
            if (++pos == c->cap) pos = 0;
        }
    }
    if (c->buf) {
        pion_rt_free(c->buf);
        pion_heap_uncharge((size_t)c->cap * sizeof(int64_t));
    }
    pion_cv_destroy(&c->not_empty);
    pion_cv_destroy(&c->not_full);
    pion_mu_destroy(&c->mu);
}

PION_MINSIZE void *pion_chan_new(int64_t cap, int32_t elem_is_obj) {
    PionChannel *c = (PionChannel *)pion_alloc((uint32_t)sizeof(PionChannel), PION_TAG_CHANNEL, pion_chan_drop);
    pion_mu_init(&c->mu);
#if defined(__linux__) && !(defined(PION_MODEL_CHECK) && defined(__GENMC__))
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&c->not_empty, &attr);
    pthread_condattr_destroy(&attr);
#else
    pion_cv_init(&c->not_empty);
#endif
    pion_cv_init(&c->not_full);
    c->bounded = cap > 0 ? 1 : 0;
    c->cap = cap > 0 ? cap : 16;
    if (__builtin_expect((uint64_t)c->cap > SIZE_MAX / sizeof(int64_t), 0)) PION_FAIL(length);
    size_t bsz = (size_t)c->cap * sizeof(int64_t);
    c->buf = (int64_t *)pion_heap_alloc(bsz, 0);
    c->elem_is_obj = elem_is_obj ? 1 : 0;
    pion_rc_freeze(c);
    return c;
}

static PION_NOINLINE PION_MINSIZE_WHOLE int32_t pion_chan_send_impl(
    void *ch_ptr, int64_t val, int nonblock) {
    PionChannel *c = (PionChannel *)ch_ptr;
    int is_obj = c->elem_is_obj && val != 0;
    if (is_obj) pion_rc_freeze((void *)(uintptr_t)val);
    pion_mu_lock(&c->mu);
    if (!nonblock) {
        while (c->bounded && c->count == c->cap && !c->closed) {
            c->send_waiters++;
            pion_cv_wait(&c->not_full, &c->mu);
            c->send_waiters--;
        }
    }
    int32_t res = 1, wake = 0;
    if (__builtin_expect(c->closed, 0)) {
        res = 0;
        goto unlock;
    }
    if (nonblock && __builtin_expect(c->bounded && c->count == c->cap, 0)) {
        res = -1;
        goto unlock;
    }
    if (__builtin_expect(!c->bounded && c->count == c->cap, 0)) {
        if (__builtin_expect((uint64_t)c->cap > SIZE_MAX / (2u * sizeof(int64_t)), 0)) {
            pion_mu_unlock(&c->mu);
            PION_FAIL(length);
        }
        int64_t ncap = c->cap * 2;
        pion_heap_charge((size_t)c->cap * sizeof(int64_t));
        int64_t *nb = (int64_t *)PION_RT_MALLOC((size_t)ncap * sizeof(int64_t));
        if (!nb) pion_oom();
        int64_t pos = c->head;
        for (int64_t i = 0; i < c->count; i++) {
            nb[i] = c->buf[pos];
            if (++pos == c->cap) pos = 0;
        }
        pion_rt_free(c->buf);
        c->buf = nb;
        c->head = 0;
        c->cap = ncap;
    }
    uint64_t tail = (uint64_t)c->head + (uint64_t)c->count;
    if (tail >= (uint64_t)c->cap) tail -= (uint64_t)c->cap;
    if (is_obj) pion_rc_inc((void *)(uintptr_t)val);
    c->buf[tail] = val;
    c->count++;
    wake = c->recv_waiters > 0;
unlock:
    pion_mu_unlock(&c->mu);
    /* Signal after unlocking so the woken receiver does not block straight
     * back on the mutex this thread still holds. Waiters re-check the
     * predicate in their loop; the caller's reference keeps `c` alive. */
    if (wake) pion_cv_signal(&c->not_empty);
    return res;
}

PION_MINSIZE_WHOLE int32_t pion_chan_send(void *ch_ptr, int64_t val) {
    return pion_chan_send_impl(ch_ptr, val, 0);
}

PION_MINSIZE_WHOLE int32_t pion_chan_try_send(void *ch_ptr, int64_t val) {
    return pion_chan_send_impl(ch_ptr, val, 1);
}

typedef struct {
    int64_t prev_us;
    uint64_t rem_ms;
    uint32_t sub_us;
} PionChanTimer;
/* One wait for a value under c->mu; 0 once the time is up. Passed to
 * pion_chan_recv_impl, so a program that never uses a timeout links no timed
 * wait. */
typedef int (*PionChanWaitFn)(PionChannel *c, PionChanTimer *t);

static PION_MINSIZE_WHOLE int pion_chan_wait(PionChannel *c, PionChanTimer *t) {
    (void)t;
    pion_cv_wait(&c->not_empty, &c->mu);
    return 1;
}

static PION_MINSIZE_WHOLE int pion_chan_wait_timed(PionChannel *c, PionChanTimer *t) {
    /* Wait in <= 2^31-1 ms chunks while keeping rem_ms in ms so
     * every positive Int64 up to INT64_MAX never overflows or
     * truncates on Linux, macOS, or Windows. */
    uint64_t chunk_ms = t->rem_ms > 2147483647ULL ? 2147483647ULL : t->rem_ms;
    uint64_t chunk_us = chunk_ms * 1000ULL - (uint64_t)t->sub_us;
#ifdef _WIN32
    DWORD dw = (DWORD)((chunk_us + 999ULL) / 1000ULL);
    if (dw == 0) dw = 1;
    (void)SleepConditionVariableSRW(&c->not_empty, &c->mu, dw, 0);
#elif defined(__APPLE__)
    struct timespec rel;
    rel.tv_sec = (time_t)(chunk_us / 1000000ULL);
    rel.tv_nsec = (long)((chunk_us % 1000000ULL) * 1000ULL);
    (void)pthread_cond_timedwait_relative_np(&c->not_empty, &c->mu, &rel);
#else
    struct timespec dl;
#if defined(__linux__)
    clock_gettime(CLOCK_MONOTONIC, &dl);
#else
    clock_gettime(CLOCK_REALTIME, &dl);
#endif
    uint64_t ns = (uint64_t)dl.tv_nsec + chunk_us * 1000ULL;
    dl.tv_sec += (time_t)(ns / 1000000000ULL);
    dl.tv_nsec = (long)(ns % 1000000000ULL);
#if defined(PION_MODEL_CHECK) && defined(__GENMC__)
    abort(); /* model harnesses use the blocking API */
#else
    (void)pthread_cond_timedwait(&c->not_empty, &c->mu, &dl);
#endif
#endif
    int64_t now_us = pion_clock_monotonic_us();
    uint64_t total_us = t->sub_us + (now_us > t->prev_us ? (uint64_t)(now_us - t->prev_us) : 0ULL);
    uint64_t elapsed_ms = total_us / 1000ULL;
    t->prev_us = now_us;
    t->sub_us = (uint32_t)(total_us % 1000ULL);
    if (elapsed_ms >= t->rem_ms) return 0;
    t->rem_ms -= elapsed_ms;
    return 1;
}

/* wait == NULL: do not wait. */
static PION_NOINLINE PION_MINSIZE_WHOLE int32_t pion_chan_recv_impl(
    void *ch_ptr, int64_t timeout_ms, PionChanWaitFn wait, int64_t *out_val) {
    PionChannel *c = (PionChannel *)ch_ptr;
    pion_mu_lock(&c->mu);
    if (c->count == 0 && !c->closed && wait) {
        pion_mu_unlock(&c->mu);
        pion_slab_idle();
        PionChanTimer t = {timeout_ms ? pion_clock_monotonic_us() : 0, (uint64_t)timeout_ms, 0};
        pion_mu_lock(&c->mu);
        int more = 1;
        while (more && c->count == 0 && !c->closed) {
            c->recv_waiters++;
            more = wait(c, &t);
            c->recv_waiters--;
        }
    }
    if (__builtin_expect(c->count == 0, 0)) {
        int32_t res = c->closed ? 0 : -1;
        pion_mu_unlock(&c->mu);
        return res;
    }
    int64_t v = c->buf[c->head];
    if (++c->head == c->cap) c->head = 0;
    c->count--;
    int32_t wake = c->send_waiters > 0;
    pion_mu_unlock(&c->mu);
    if (wake) pion_cv_signal(&c->not_full); /* after unlock, as in send */
    if (out_val) *out_val = v;
    return 1;
}

PION_MINSIZE_WHOLE int32_t pion_chan_recv(void *ch_ptr, int64_t *out_val) {
    return pion_chan_recv_impl(ch_ptr, 0, pion_chan_wait, out_val);
}

PION_MINSIZE_WHOLE int32_t pion_chan_recv_timeout(void *ch_ptr, int64_t timeout_ms, int64_t *out_val) {
    return pion_chan_recv_impl(ch_ptr, timeout_ms, timeout_ms > 0 ? pion_chan_wait_timed : NULL, out_val);
}

/* `Channel::try_drain(dst, max)`: move up to `max` buffered values into `dst`
 * under one lock. `send` froze each value and the ring holds its reference, so
 * it transfers to `dst` with no RC traffic; a flat `val struct` array copies
 * the boxed fields (+1 each RC field) and drops the box. Returns n > 0, 0 when
 * open & empty (or max <= 0), -1 when closed & empty. */
PION_MINSIZE_WHOLE int32_t pion_chan_try_drain(void *ch_ptr, void *arr_ptr, int64_t max_n) {
    PionChannel *c = (PionChannel *)ch_ptr;
    PionArray *a = (PionArray *)arr_ptr;
    if (max_n <= 0) return 0;
    if (max_n > INT32_MAX) max_n = INT32_MAX;
    pion_mu_lock(&c->mu);
    int64_t n = c->count < max_n ? c->count : max_n;
    if (n == 0) {
        int32_t res = -c->closed;
        pion_mu_unlock(&c->mu);
        return res;
    }
    if (n > a->cap - a->len) pion_arr_reserve(a, a->len + n);
    size_t st = (size_t)a->elem_stride;
    for (int64_t i = 0; i < n; i++) {
        int64_t v = c->buf[c->head];
        if (++c->head == c->cap) c->head = 0;
        if (st >= 16) {
            void *ep = (char *)a->data + (size_t)a->len++ * st;
            memcpy(ep, (void *)(uintptr_t)v, st);
            pion_rc_inc_mask(ep, (uint64_t)(uint32_t)a->elem_is_obj);
            pion_rc_dec((void *)(uintptr_t)v);
        } else {
            pion_arr_push_owned(a, v);
        }
    }
    c->count -= n;
    /* n slots freed: wake every blocked sender (one signal would strand the rest). */
#if defined(PION_MODEL_CHECK) && MC_MUTANT == 4
    if (c->send_waiters) pion_cv_signal(&c->not_full);
#else
    if (c->send_waiters) pion_cv_broadcast(&c->not_full);
#endif
    pion_mu_unlock(&c->mu);
    return (int32_t)n;
}

PION_MINSIZE void pion_chan_close(void *ch_ptr) {
    PionChannel *c = (PionChannel *)ch_ptr;
    pion_mu_lock(&c->mu);
    c->closed = 1;
    pion_cv_broadcast(&c->not_empty);
    pion_cv_broadcast(&c->not_full);
    pion_mu_unlock(&c->mu);
}
#else /* !PION_MODEL_CHECK */
#if defined(__APPLE__)
#include <os/lock.h>
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

/* Pure OS-thread fast Channel: inline ring cells, intrusive stack-allocated
 * waiter FIFO rings, single-wake `coming` handoff (one woken waiter inspects
 * leftovers on arrival), adaptive short spin, and fast per-OS lock/park
 * primitives without adding any link library. */
#define PION_CHAN_CELLS   16
#define PION_CHAN_SPIN_US 20
enum { PION_CHAN_RECV = 0, PION_CHAN_SEND = 1 };
enum { PION_CHAN_WAITING = -1 };
#define PION_CHAN_COMING  1u
#define PION_CHAN_MORE    2u

#if defined(_WIN32)
#define pion_chan_relax() YieldProcessor()
#elif defined(__x86_64__) || defined(__i386__)
#define pion_chan_relax() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define pion_chan_relax() __asm__ volatile("yield" ::: "memory")
#else
#define pion_chan_relax() ((void)0)
#endif

#if defined(__linux__)
typedef _Atomic int32_t pion_chan_mu_t; /* 0: free, 1: taken, 2: waiter may sleep */
#define pion_chan_mu_init(l)    atomic_init((l), 0)
#define pion_chan_mu_destroy(l) ((void)(l))
static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_mu_wait(pion_chan_mu_t *l) {
    while (atomic_exchange_explicit(l, 2, memory_order_acquire) != 0) {
        (void)syscall(SYS_futex, l, FUTEX_WAIT_PRIVATE, 2, NULL, NULL, 0);
    }
}
static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_mu_wake(pion_chan_mu_t *l) {
    (void)syscall(SYS_futex, l, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}
static PION_ALWAYS_INLINE void pion_chan_mu_lock(pion_chan_mu_t *l) {
    int32_t was = 0;
    if (__builtin_expect(!atomic_compare_exchange_strong_explicit(
            l, &was, 1, memory_order_acquire, memory_order_relaxed), 0)) {
        pion_chan_mu_wait(l);
    }
}
static PION_ALWAYS_INLINE void pion_chan_mu_unlock(pion_chan_mu_t *l) {
    if (__builtin_expect(atomic_exchange_explicit(l, 0, memory_order_release) == 2, 0)) {
        pion_chan_mu_wake(l);
    }
}
#elif defined(__APPLE__)
typedef os_unfair_lock pion_chan_mu_t;
#define pion_chan_mu_init(l)    (*(l) = OS_UNFAIR_LOCK_INIT)
#define pion_chan_mu_destroy(l) ((void)(l))
#define pion_chan_mu_lock(l)    os_unfair_lock_lock(l)
#define pion_chan_mu_unlock(l)  os_unfair_lock_unlock(l)
#elif defined(_WIN32)
typedef SRWLOCK pion_chan_mu_t;
#define pion_chan_mu_init(l)    InitializeSRWLock(l)
#define pion_chan_mu_destroy(l) ((void)(l))
#define pion_chan_mu_lock(l)    AcquireSRWLockExclusive(l)
#define pion_chan_mu_unlock(l)  ReleaseSRWLockExclusive(l)
#else
typedef pthread_mutex_t pion_chan_mu_t;
#define pion_chan_mu_init(l)    pthread_mutex_init((l), NULL)
#define pion_chan_mu_destroy(l) pthread_mutex_destroy(l)
#define pion_chan_mu_lock(l)    pthread_mutex_lock(l)
#define pion_chan_mu_unlock(l)  pthread_mutex_unlock(l)
#endif

typedef struct PionChanBed PionChanBed;

typedef struct PionChanWaiter {
    struct PionChanWaiter *next, *before;
    int64_t v;
    _Atomic int32_t got; /* written last under release; waiter may exit right after */
    uint8_t up;          /* waiter is still spinning, no wake syscall needed */
    uint8_t told;        /* waiter owes arrive() for coming[side] */
#if !defined(__linux__)
    PionChanBed *bed;
#endif
} PionChanWaiter;

typedef struct PionChannel {
    pion_chan_mu_t mu;
    _Atomic uint32_t coming[2];
    PionChanWaiter *first[2];
    int64_t *at;
    int64_t room;
    int64_t most;
    int64_t head;
    int64_t count;
    int32_t closed;
    int32_t objects;
    int64_t cells[];
} PionChannel;

typedef struct {
    int64_t prev_us;
    uint64_t rem_ms;
    uint32_t sub_us;
} PionChanTimer;

/* Passed to pion_chan_recv_impl so programs without timeouts omit timed waits. */
typedef int (*PionChanSleepFn)(PionChanWaiter *w, PionChanTimer *t);

#if defined(__linux__)
typedef _Atomic int32_t *pion_chan_thread_at;
#define PION_CHAN_THREAD_AT(w) (&(w)->got)
#define pion_chan_bed_take()   ((void)0)
#define pion_chan_bed_put(w)   ((void)(w))

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_thread_wake(pion_chan_thread_at at) {
    (void)syscall(SYS_futex, at, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_futex_sleep(
    PionChanWaiter *w, const struct timespec *dl) {
    (void)syscall(SYS_futex, &w->got, FUTEX_WAIT_BITSET_PRIVATE,
                  (uint32_t)PION_CHAN_WAITING, dl, NULL, FUTEX_BITSET_MATCH_ANY);
}

static PION_MINSIZE_WHOLE int pion_chan_sleep_forever(PionChanWaiter *w, PionChanTimer *t) {
    (void)t;
    pion_chan_futex_sleep(w, NULL);
    return 1;
}
#else
/* Non-Linux OSes have no futex wait on a waiter stack word: borrow a pooled
 * mutex/cv "bed" that is never freed, so a late wake can at most spuriously
 * wake a subsequent borrower (which re-checks w->got). */
struct PionChanBed {
    PionChanBed *next;
    pion_mu_t mu;
    pion_cv_t cv;
};
#if defined(_WIN32)
static SRWLOCK g_chan_beds_mu = SRWLOCK_INIT;
#else
static pthread_mutex_t g_chan_beds_mu = PTHREAD_MUTEX_INITIALIZER;
#endif
static PionChanBed *g_chan_beds;

static PION_NOINLINE PION_MINSIZE_WHOLE PionChanBed *pion_chan_bed_take(void) {
    pion_mu_lock(&g_chan_beds_mu);
    PionChanBed *b = g_chan_beds;
    if (b) g_chan_beds = b->next;
    pion_mu_unlock(&g_chan_beds_mu);
    if (b) return b;
    b = (PionChanBed *)calloc(1u, sizeof(*b));
    if (__builtin_expect(!b, 0)) pion_oom();
    pion_mu_init(&b->mu);
    pion_cv_init(&b->cv);
    return b;
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_bed_put(PionChanWaiter *w) {
    PionChanBed *b = w->bed;
    if (!b) return;
    w->bed = NULL;
    pion_mu_lock(&g_chan_beds_mu);
    b->next = g_chan_beds;
    g_chan_beds = b;
    pion_mu_unlock(&g_chan_beds_mu);
}

typedef PionChanBed *pion_chan_thread_at;
#define PION_CHAN_THREAD_AT(w) ((w)->bed)

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_thread_wake(PionChanBed *b) {
    pion_mu_lock(&b->mu);
    pion_cv_broadcast(&b->cv);
    pion_mu_unlock(&b->mu);
}

static PION_MINSIZE_WHOLE int pion_chan_sleep_forever(PionChanWaiter *w, PionChanTimer *t) {
    (void)t;
    PionChanBed *b = w->bed;
    pion_mu_lock(&b->mu);
    if (atomic_load_explicit(&w->got, memory_order_acquire) == PION_CHAN_WAITING) {
        pion_cv_wait(&b->cv, &b->mu);
    }
    pion_mu_unlock(&b->mu);
    return 1;
}
#endif

static PION_MINSIZE_WHOLE int pion_chan_sleep_timed(PionChanWaiter *w, PionChanTimer *t) {
    /* Wait in <= 2^31-1 ms chunks while keeping rem_ms in ms so
     * every positive Int64 up to INT64_MAX never overflows or
     * truncates on Linux, macOS, or Windows. */
    uint64_t chunk_ms = t->rem_ms > 2147483647ULL ? 2147483647ULL : t->rem_ms;
    uint64_t chunk_us = chunk_ms * 1000ULL - (uint64_t)t->sub_us;
#if defined(__linux__)
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    uint64_t ns = (uint64_t)dl.tv_nsec + chunk_us * 1000ULL;
    dl.tv_sec += (time_t)(ns / 1000000000ULL);
    dl.tv_nsec = (long)(ns % 1000000000ULL);
    pion_chan_futex_sleep(w, &dl);
#else
    PionChanBed *b = w->bed;
    pion_mu_lock(&b->mu);
    if (atomic_load_explicit(&w->got, memory_order_acquire) == PION_CHAN_WAITING) {
#if defined(_WIN32)
        DWORD dw = (DWORD)((chunk_us + 999ULL) / 1000ULL);
        if (dw == 0) dw = 1;
        (void)SleepConditionVariableSRW(&b->cv, &b->mu, dw, 0);
#elif defined(__APPLE__)
        struct timespec rel;
        rel.tv_sec = (time_t)(chunk_us / 1000000ULL);
        rel.tv_nsec = (long)((chunk_us % 1000000ULL) * 1000ULL);
        (void)pthread_cond_timedwait_relative_np(&b->cv, &b->mu, &rel);
#else
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        uint64_t ns = (uint64_t)dl.tv_nsec + chunk_us * 1000ULL;
        dl.tv_sec += (time_t)(ns / 1000000000ULL);
        dl.tv_nsec = (long)(ns % 1000000000ULL);
        (void)pthread_cond_timedwait(&b->cv, &b->mu, &dl);
#endif
    }
    pion_mu_unlock(&b->mu);
#endif
    int64_t now_us = pion_clock_monotonic_us();
    uint64_t total_us = t->sub_us + (now_us > t->prev_us ? (uint64_t)(now_us - t->prev_us) : 0ULL);
    uint64_t elapsed_ms = total_us / 1000ULL;
    t->prev_us = now_us;
    t->sub_us = (uint32_t)(total_us % 1000ULL);
    if (elapsed_ms >= t->rem_ms) return 0;
    t->rem_ms -= elapsed_ms;
    return 1;
}

typedef struct {
    pion_chan_thread_at thread;
} PionChanBell;

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_ring_bell(PionChanBell *b) {
    if (b->thread) {
        pion_chan_thread_wake(b->thread);
        b->thread = NULL;
    }
}

static PION_ALWAYS_INLINE void pion_chan_unlock_ring(PionChannel *c, PionChanBell *b) {
    pion_chan_mu_unlock(&c->mu);
    if (__builtin_expect(b->thread != NULL, 0)) pion_chan_ring_bell(b);
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_wake(PionChanWaiter *w, int32_t got, PionChanBell *b) {
    if (!w->up) {
        if (__builtin_expect(b->thread != NULL, 0)) pion_chan_ring_bell(b);
        b->thread = PION_CHAN_THREAD_AT(w);
    }
    atomic_store_explicit(&w->got, got, memory_order_release);
}

static PION_NOINLINE PION_MINSIZE_BULK void pion_chan_grow(PionChannel *c) {
    int64_t max_room = (int64_t)(SIZE_MAX / sizeof(int64_t));
    int64_t cap = c->most < max_room ? c->most : max_room;
    if (__builtin_expect(c->room >= cap, 0)) {
        pion_chan_mu_unlock(&c->mu);
        PION_FAIL(length);
    }
    int64_t nroom = c->room > cap / 2 ? cap : c->room * 2;
    int64_t old_charged = c->at == c->cells ? 0 : c->room;
    pion_heap_charge((size_t)(nroom - old_charged) * sizeof(int64_t));
    int64_t *nb = (int64_t *)PION_RT_MALLOC((size_t)nroom * sizeof(int64_t));
    if (!nb) pion_oom();
    size_t first = (size_t)(c->room - c->head);
    memcpy(nb, c->at + c->head, first * sizeof(int64_t));
    if (c->head > 0) memcpy(nb + first, c->at, (size_t)c->head * sizeof(int64_t));
    if (c->at != c->cells) pion_rt_free(c->at);
    c->at = nb;
    c->head = 0;
    c->room = nroom;
}

static PION_ALWAYS_INLINE void pion_chan_put_in(PionChannel *c, int64_t v, int is_obj) {
    if (__builtin_expect(c->count == c->room, 0)) pion_chan_grow(c);
    int64_t at = c->head + c->count;
    if (at >= c->room) at -= c->room;
    if (is_obj) pion_rc_inc((void *)(uintptr_t)v);
    c->at[at] = v;
    c->count++;
}

static PION_ALWAYS_INLINE int64_t pion_chan_take_out(PionChannel *c) {
    int64_t v = c->at[c->head];
    if (++c->head == c->room) c->head = 0;
    c->count--;
    return v;
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_leave(PionChannel *c, PionChanWaiter *w, int side) {
    PionChanWaiter *next = w->next;
    if (next == w) {
        c->first[side] = NULL;
        return;
    }
    w->before->next = next;
    next->before = w->before;
    if (c->first[side] == w) c->first[side] = next;
}

static PION_NOINLINE PION_MINSIZE_WHOLE PionChanWaiter *pion_chan_next_of(PionChannel *c, int side) {
    PionChanWaiter *w = c->first[side];
    if (!w) return NULL;
    uint32_t coming = atomic_load_explicit(&c->coming[side], memory_order_relaxed);
    if (coming & PION_CHAN_COMING) {
        if (coming & PION_CHAN_MORE) return NULL;
        coming = atomic_fetch_or_explicit(&c->coming[side], PION_CHAN_MORE, memory_order_acq_rel);
        if (coming & PION_CHAN_COMING) return NULL;
    }
    return w;
}

static PION_ALWAYS_INLINE int pion_chan_all_told(const PionChannel *c, int side) {
    uint32_t coming;
    return !c->first[side] ||
           ((coming = atomic_load_explicit(&c->coming[side], memory_order_relaxed)) ==
            (PION_CHAN_COMING | PION_CHAN_MORE));
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_take_leave(PionChannel *c, PionChanWaiter *w, int side) {
    pion_chan_leave(c, w, side);
    if (!c->first[side]) return;
    w->told = 1;
    uint32_t coming = atomic_load_explicit(&c->coming[side], memory_order_relaxed);
    if (!(coming & PION_CHAN_COMING)) {
        atomic_store_explicit(&c->coming[side], PION_CHAN_COMING, memory_order_relaxed);
    }
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_let_in(PionChannel *c, PionChanWaiter *w, PionChanBell *b) {
    pion_chan_take_leave(c, w, PION_CHAN_SEND);
    pion_chan_put_in(c, w->v, c->objects && w->v != 0);
    pion_chan_wake(w, 1, b);
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_hand_to(PionChannel *c, PionChanWaiter *w, PionChanBell *b) {
    pion_chan_take_leave(c, w, PION_CHAN_RECV);
    w->v = pion_chan_take_out(c);
    pion_chan_wake(w, 1, b);
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_even_out(PionChannel *c, PionChanBell *b) {
    for (PionChanWaiter *w;;) {
        if (c->count && (w = pion_chan_next_of(c, PION_CHAN_RECV))) pion_chan_hand_to(c, w, b);
        else if (c->count < c->most && (w = pion_chan_next_of(c, PION_CHAN_SEND))) pion_chan_let_in(c, w, b);
        else return;
    }
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_arrive(
    PionChannel *c, const PionChanWaiter *w, int side) {
    if (!w->told || !(atomic_fetch_and_explicit(&c->coming[side], ~PION_CHAN_COMING, memory_order_acq_rel) & PION_CHAN_MORE)) {
        return;
    }
    PionChanBell b = {0};
    pion_chan_mu_lock(&c->mu);
    atomic_fetch_and_explicit(&c->coming[side], ~PION_CHAN_MORE, memory_order_relaxed);
    while (c->count && c->first[PION_CHAN_RECV]) pion_chan_hand_to(c, c->first[PION_CHAN_RECV], &b);
    while (c->count < c->most && c->first[PION_CHAN_SEND]) pion_chan_let_in(c, c->first[PION_CHAN_SEND], &b);
    pion_chan_even_out(c, &b);
    pion_chan_unlock_ring(c, &b);
}

static _Atomic int32_t g_chan_beside;
static _Thread_local uint16_t t_chan_pass, t_chan_vain;

static PION_NOINLINE PION_MINSIZE_WHOLE int pion_chan_side_by_side(void) {
    int32_t n = atomic_load_explicit(&g_chan_beside, memory_order_relaxed);
    if (__builtin_expect(!n, 0)) {
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        n = (int32_t)(si.dwNumberOfProcessors > 0 ? si.dwNumberOfProcessors : 1);
#else
        long c = sysconf(_SC_NPROCESSORS_ONLN);
        n = c > 0 ? (int32_t)c : 1;
#endif
        atomic_store_explicit(&g_chan_beside, n, memory_order_relaxed);
    }
    return n > 1;
}

static PION_ALWAYS_INLINE int pion_chan_may_spin(void) {
    if (t_chan_pass) {
        t_chan_pass--;
        return 0;
    }
    return pion_chan_side_by_side();
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_chan_look_on(PionChannel *c, PionChanWaiter *w) {
    int64_t end = pion_clock_monotonic_us() + PION_CHAN_SPIN_US;
    for (;;) {
        for (int i = 0; i < 32; i++) {
            if (atomic_load_explicit(&w->got, memory_order_acquire) != PION_CHAN_WAITING) {
                t_chan_vain = 0;
                return;
            }
            pion_chan_relax();
        }
        if (pion_clock_monotonic_us() >= end) break;
    }
    uint16_t v = t_chan_vain ? (t_chan_vain < 1024 ? (uint16_t)(t_chan_vain * 2) : t_chan_vain) : 1;
    t_chan_pass = t_chan_vain = v;
#if !defined(__linux__)
    PionChanBed *b = pion_chan_bed_take();
#endif
    pion_chan_mu_lock(&c->mu);
    if (atomic_load_explicit(&w->got, memory_order_relaxed) != PION_CHAN_WAITING) {
        pion_chan_mu_unlock(&c->mu);
#if !defined(__linux__)
        PionChanWaiter tmp = {.bed = b};
        pion_chan_bed_put(&tmp);
#endif
        t_chan_vain = 0;
        return;
    }
    w->up = 0;
#if !defined(__linux__)
    w->bed = b;
#endif
    pion_chan_mu_unlock(&c->mu);
}

/* Called with c->mu held; queues a stack waiter, unlocks c->mu, spins/sleeps,
 * and returns 1 (ok; writes *out_val when non-NULL), 0 (closed), or -1 (timeout). */
static PION_NOINLINE PION_MINSIZE_WHOLE int32_t pion_chan_wait_locked(
    PionChannel *c, int side, int64_t val,
    PionChanSleepFn sleep_fn, int64_t timeout_ms, int64_t *out_val) {
    int spin = pion_chan_may_spin();
    PionChanWaiter w;
    w.v = val;
    w.up = (uint8_t)spin;
    w.told = 0;
#if !defined(__linux__)
    w.bed = spin ? NULL : pion_chan_bed_take();
#endif
    atomic_store_explicit(&w.got, PION_CHAN_WAITING, memory_order_relaxed);
    PionChanWaiter *first = c->first[side];
    if (first) {
        w.next = first;
        w.before = first->before;
        first->before = first->before->next = &w;
    } else {
        c->first[side] = w.next = w.before = &w;
    }
    pion_chan_mu_unlock(&c->mu);

    if (spin) pion_chan_look_on(c, &w);
    int32_t got = atomic_load_explicit(&w.got, memory_order_acquire);
    if (got == PION_CHAN_WAITING) {
        pion_slab_idle();
        PionChanTimer t = {timeout_ms > 0 ? pion_clock_monotonic_us() : 0, (uint64_t)timeout_ms, 0};
        for (;;) {
            int more = sleep_fn(&w, &t);
            got = atomic_load_explicit(&w.got, memory_order_acquire);
            if (got != PION_CHAN_WAITING) break;
            if (!more) {
                PionChanBell b = {0};
                pion_chan_mu_lock(&c->mu);
                got = atomic_load_explicit(&w.got, memory_order_relaxed);
                if (got == PION_CHAN_WAITING) {
                    pion_chan_leave(c, &w, side);
                    if (side == PION_CHAN_RECV && c->count) {
                        w.v = pion_chan_take_out(c);
                        got = 1;
                        pion_chan_even_out(c, &b);
                    }
                    pion_chan_unlock_ring(c, &b);
                    pion_chan_bed_put(&w);
                    if (got > 0 && out_val) *out_val = w.v;
                    return got;
                }
                pion_chan_mu_unlock(&c->mu);
                break;
            }
        }
    }
    pion_chan_bed_put(&w);
    pion_chan_arrive(c, &w, side);
    if (got > 0 && out_val) *out_val = w.v;
    return got;
}

PION_MINSIZE static void pion_chan_drop(void *payload) {
    PionChannel *c = (PionChannel *)payload;
    if (c->objects) {
        while (c->count) {
            int64_t v = pion_chan_take_out(c);
            if (v) pion_rc_dec((void *)(uintptr_t)v);
        }
    }
    if (c->at != c->cells) {
        pion_rt_free(c->at);
        pion_heap_uncharge((size_t)c->room * sizeof(int64_t));
    }
    pion_chan_mu_destroy(&c->mu);
}

PION_MINSIZE void *pion_chan_new(int64_t cap, int32_t elem_is_obj) {
    if (cap > 0 && __builtin_expect((uint64_t)cap > SIZE_MAX / sizeof(int64_t), 0)) PION_FAIL(length);
    int64_t room = (cap > 0 && cap < PION_CHAN_CELLS) ? cap : PION_CHAN_CELLS;
    PionChannel *c = (PionChannel *)pion_alloc(
        (uint32_t)(sizeof(PionChannel) + (size_t)room * sizeof(int64_t)),
        PION_TAG_CHANNEL, pion_chan_drop);
    pion_chan_mu_init(&c->mu);
    atomic_init(&c->coming[PION_CHAN_RECV], 0u);
    atomic_init(&c->coming[PION_CHAN_SEND], 0u);
    c->at = c->cells;
    c->room = room;
    c->most = cap > 0 ? cap : INT64_MAX;
    c->objects = elem_is_obj ? 1 : 0;
    pion_rc_freeze(c);
    return c;
}

static PION_NOINLINE PION_MINSIZE_WHOLE int32_t pion_chan_send_impl(
    void *ch_ptr, int64_t val, int nonblock) {
    PionChannel *c = (PionChannel *)ch_ptr;
    int is_obj = c->objects && val != 0;
    if (is_obj) pion_rc_freeze((void *)(uintptr_t)val);
    PionChanBell b = {0};
    pion_chan_mu_lock(&c->mu);
    if (__builtin_expect(c->closed, 0)) {
        pion_chan_mu_unlock(&c->mu);
        return 0;
    }
    if (__builtin_expect(c->count < c->most, 1)) {
        PionChanWaiter *one = c->first[PION_CHAN_RECV];
        if (one && !c->count && one->next == one) {
            if (is_obj) pion_rc_inc((void *)(uintptr_t)val);
            c->first[PION_CHAN_RECV] = NULL;
            one->v = val;
            pion_chan_wake(one, 1, &b);
        } else {
            pion_chan_put_in(c, val, is_obj);
            if (!pion_chan_all_told(c, PION_CHAN_RECV)) pion_chan_even_out(c, &b);
        }
        pion_chan_unlock_ring(c, &b);
        return 1;
    }
    if (nonblock) {
        pion_chan_mu_unlock(&c->mu);
        return -1;
    }
    return pion_chan_wait_locked(c, PION_CHAN_SEND, val, pion_chan_sleep_forever, 0, NULL) > 0;
}

PION_MINSIZE_WHOLE int32_t pion_chan_send(void *ch_ptr, int64_t val) {
    return pion_chan_send_impl(ch_ptr, val, 0);
}

PION_MINSIZE_WHOLE int32_t pion_chan_try_send(void *ch_ptr, int64_t val) {
    return pion_chan_send_impl(ch_ptr, val, 1);
}

/* sleep_fn == NULL: do not wait. */
static PION_NOINLINE PION_MINSIZE_WHOLE int32_t pion_chan_recv_impl(
    void *ch_ptr, int64_t timeout_ms, PionChanSleepFn sleep_fn, int64_t *out_val) {
    PionChannel *c = (PionChannel *)ch_ptr;
    PionChanBell b = {0};
    pion_chan_mu_lock(&c->mu);
    if (__builtin_expect(c->count > 0, 1)) {
        int64_t v = pion_chan_take_out(c);
        if (!pion_chan_all_told(c, PION_CHAN_SEND)) pion_chan_even_out(c, &b);
        pion_chan_unlock_ring(c, &b);
        if (out_val) *out_val = v;
        return 1;
    }
    if (__builtin_expect(c->closed, 0)) {
        pion_chan_mu_unlock(&c->mu);
        return 0;
    }
    if (!sleep_fn) {
        pion_chan_mu_unlock(&c->mu);
        return -1;
    }
    return pion_chan_wait_locked(c, PION_CHAN_RECV, 0, sleep_fn, timeout_ms, out_val);
}

PION_MINSIZE_WHOLE int32_t pion_chan_recv(void *ch_ptr, int64_t *out_val) {
    return pion_chan_recv_impl(ch_ptr, 0, pion_chan_sleep_forever, out_val);
}

PION_MINSIZE_WHOLE int32_t pion_chan_recv_timeout(void *ch_ptr, int64_t timeout_ms, int64_t *out_val) {
    return pion_chan_recv_impl(ch_ptr, timeout_ms, timeout_ms > 0 ? pion_chan_sleep_timed : NULL, out_val);
}

/* `Channel::try_drain(dst, max)`: move up to `max` buffered values into `dst`
 * under one lock. `send` froze each value and the ring holds its reference, so
 * it transfers to `dst` with no RC traffic; a flat `val struct` array copies
 * the boxed fields (+1 each RC field) and drops the box. Returns n > 0, 0 when
 * open & empty (or max <= 0), -1 when closed & empty. */
PION_MINSIZE_WHOLE int32_t pion_chan_try_drain(void *ch_ptr, void *arr_ptr, int64_t max_n) {
    PionChannel *c = (PionChannel *)ch_ptr;
    PionArray *a = (PionArray *)arr_ptr;
    if (max_n <= 0) return 0;
    if (max_n > INT32_MAX) max_n = INT32_MAX;
    PionChanBell b = {0};
    pion_chan_mu_lock(&c->mu);
    int64_t n = c->count < max_n ? c->count : max_n;
    if (n == 0) {
        int32_t res = -c->closed;
        pion_chan_mu_unlock(&c->mu);
        return res;
    }
    if (n > a->cap - a->len) pion_arr_reserve(a, a->len + n);
    int64_t *at = c->at;
    int64_t head = c->head, room = c->room;
    c->head = (head + n) >= room ? (head + n) - room : (head + n);
    c->count -= n;
    size_t st = (size_t)a->elem_stride;
    for (int64_t i = 0; i < n; i++) {
        int64_t v = at[head];
        if (++head == room) head = 0;
        if (st >= 16) {
            void *ep = (char *)a->data + (size_t)a->len++ * st;
            memcpy(ep, (void *)(uintptr_t)v, st);
            pion_rc_inc_mask(ep, (uint64_t)(uint32_t)a->elem_is_obj);
            pion_rc_dec((void *)(uintptr_t)v);
        } else {
            pion_arr_push_owned(a, v);
        }
    }
    while (c->first[PION_CHAN_SEND] && c->count < c->most) {
        pion_chan_let_in(c, c->first[PION_CHAN_SEND], &b);
    }
    if (c->first[PION_CHAN_RECV] && c->count) pion_chan_even_out(c, &b);
    pion_chan_unlock_ring(c, &b);
    return (int32_t)n;
}

PION_MINSIZE void pion_chan_close(void *ch_ptr) {
    PionChannel *c = (PionChannel *)ch_ptr;
    PionChanBell b = {0};
    pion_chan_mu_lock(&c->mu);
    c->closed = 1;
    while (c->first[PION_CHAN_RECV] && c->count) {
        pion_chan_hand_to(c, c->first[PION_CHAN_RECV], &b);
    }
    for (int side = PION_CHAN_RECV; side <= PION_CHAN_SEND; side++) {
        for (PionChanWaiter *w; (w = c->first[side]);) {
            pion_chan_leave(c, w, side);
            pion_chan_wake(w, 0, &b);
        }
    }
    pion_chan_unlock_ring(c, &b);
}
#endif /* PION_MODEL_CHECK */

/* Mutex */
typedef struct PionMutex {
    pion_mu_t mu;
    int64_t val;
    int32_t val_is_obj;
    /* Non-zero tid of the thread holding mu via pion_mutex_lock, or 0.
     * Fits in the 4-byte tail padding after val_is_obj (0 B struct growth). */
    _Atomic uint32_t owner_tid;
} PionMutex;

PION_MINSIZE static void pion_mutex_drop(void *payload) {
    PionMutex *m = (PionMutex *)payload;
    if (m->val_is_obj && m->val != 0) {
        pion_rc_dec((void *)(uintptr_t)m->val);
    }
    pion_mu_destroy(&m->mu);
}

PION_MINSIZE void *pion_mutex_new(int64_t init_val, int32_t val_is_obj) {
    PionMutex *m = (PionMutex *)pion_alloc((uint32_t)sizeof(PionMutex), PION_TAG_MUTEX, pion_mutex_drop);
    pion_mu_init(&m->mu);
    m->val_is_obj = val_is_obj ? 1 : 0;
    atomic_store_explicit(&m->owner_tid, 0u, memory_order_relaxed);
    if (m->val_is_obj && init_val != 0) {
        pion_rc_freeze((void *)(uintptr_t)init_val);
        pion_rc_inc((void *)(uintptr_t)init_val);
    }
    m->val = init_val;
    pion_rc_freeze(m);
    return m;
}

static inline uint32_t pion_mutex_tid_fast(void) {
    if (__builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)) {
        return 1u;
    }
    uint32_t t = PION_TLS_HOT()->tid;
    if (__builtin_expect(t == 0u, 0)) {
        t = pion_tls_mt()->tid;
    }
    return t;
}

PION_HOT int64_t pion_mutex_lock(void *m_ptr) {
    PionMutex *m = (PionMutex *)m_ptr;
    uint32_t self = pion_mutex_tid_fast();
    /* Only this thread stores its own tid, so a match means it holds mu:
     * locking again would never return. */
    if (__builtin_expect(atomic_load_explicit(&m->owner_tid, memory_order_relaxed) == self, 0)) {
        PION_FAIL(mutex_reentrant);
    }
    pion_mu_lock(&m->mu);
    atomic_store_explicit(&m->owner_tid, self, memory_order_relaxed);
    return m->val;
}

static PION_NOINLINE PION_MINSIZE_WHOLE void pion_mutex_set_impl(void *m_ptr, int64_t new_val, int unlock) {
    PionMutex *m = (PionMutex *)m_ptr;
    int owned = (atomic_load_explicit(&m->owner_tid, memory_order_relaxed) == (uint32_t)pion_cur_tid());
    if (__builtin_expect(unlock && !owned, 0)) {
        PION_FAIL(mutex_unlock);
    }
    int64_t old_val = 0;
    if (m->val_is_obj && new_val != 0) {
        pion_rc_freeze((void *)(uintptr_t)new_val);
        pion_rc_inc((void *)(uintptr_t)new_val);
    }
    if (!owned) {
        pion_mu_lock(&m->mu);
    }
    if (m->val_is_obj) {
        old_val = m->val;
    }
    m->val = new_val;
    if (unlock) {
#if !defined(PION_MODEL_CHECK) || MC_MUTANT != 3
        atomic_store_explicit(&m->owner_tid, 0u, memory_order_relaxed);
#endif
        pion_mu_unlock(&m->mu);
    } else if (!owned) {
        pion_mu_unlock(&m->mu);
    }
    if (m->val_is_obj && old_val != 0) {
        pion_rc_dec((void *)(uintptr_t)old_val);
    }
}

PION_MINSIZE_WHOLE void pion_mutex_set(void *m_ptr, int64_t new_val) {
    pion_mutex_set_impl(m_ptr, new_val, 0);
}

PION_MINSIZE_WHOLE void pion_mutex_set_and_unlock(void *m_ptr, int64_t new_val) {
    pion_mutex_set_impl(m_ptr, new_val, 1);
}

PION_HOT void pion_mutex_unlock(void *m_ptr) {
    PionMutex *m = (PionMutex *)m_ptr;
    uint32_t self = __builtin_expect(!atomic_load_explicit(&g_pion_mt, memory_order_relaxed), 1)
        ? 1u : PION_TLS_HOT()->tid;
    if (__builtin_expect(!self || atomic_load_explicit(&m->owner_tid, memory_order_relaxed) != self, 0)) {
        PION_FAIL(mutex_unlock);
    }
    atomic_store_explicit(&m->owner_tid, 0u, memory_order_relaxed);
    pion_mu_unlock(&m->mu);
}

/* AtomicInt */
typedef struct PionAtomic {
    _Atomic int64_t val;
} PionAtomic;

PION_MINSIZE void *pion_atomic_new(int64_t init_val) {
    PionAtomic *a = (PionAtomic *)pion_alloc((uint32_t)sizeof(PionAtomic), PION_TAG_ATOMIC, NULL);
    atomic_init(&a->val, init_val);
    pion_rc_freeze(a);
    return a;
}

PION_MINSIZE int64_t pion_atomic_load(void *a_ptr) {
    return atomic_load_explicit(&((PionAtomic *)a_ptr)->val, memory_order_seq_cst);
}

PION_MINSIZE void pion_atomic_store(void *a_ptr, int64_t val) {
    atomic_store_explicit(&((PionAtomic *)a_ptr)->val, val, memory_order_seq_cst);
}

PION_MINSIZE int64_t pion_atomic_fetch_add(void *a_ptr, int64_t delta) {
    return atomic_fetch_add_explicit(&((PionAtomic *)a_ptr)->val, delta, memory_order_seq_cst);
}

/* ============================================================================
 * 7. World Capabilities & Pure C SHA-256
 * ============================================================================ */

typedef struct PionWorld {
    int argc;
    char **argv;
} PionWorld;

#ifdef _WIN32
/* UTF-8 argv from GetCommandLineW() (the CRT's narrow argv is in the ANSI
 * code page: non-ASCII args turn into `?`). UCRT parse_cmdline rules:
 * argv[0] ends at the first unquoted blank, quotes toggle, no escapes; then
 * 2n backslashes + `"` -> n backslashes + toggle, 2n+1 -> n + literal `"`,
 * `""` inside quotes -> literal `"`. One never-freed block; NULL on failure. */
/* Single caller (pion_world_init on Windows). */
static PION_MINSIZE PION_SEC_BASE char **pion_win_argv(int *argc_out) {
    const wchar_t *p = GetCommandLineW();
    size_t n = p ? wcslen(p) + 2 : 0;
    if (!n || n > (1u << 24)) return NULL;
    char **av = (char **)malloc(n * (sizeof(char *) + sizeof(wchar_t) + 3));
    if (!av) return NULL;
    wchar_t *buf = (wchar_t *)(av + n), *o = buf;
    char *u = (char *)(buf + n), *ue = u + 3 * n;
    int argc = 0;
    for (;;) {
        if (argc) {
            while (*p == L' ' || *p == L'\t') p++;
            if (!*p) break;
        }
        for (int q = 0;;) {
            size_t bs = 0;
            if (argc) while (*p == L'\\') p++, bs++;
            int is_q = (*p == L'"');
            size_t emit = is_q ? (bs >> 1) : bs;
            while (emit--) *o++ = L'\\';
            if (is_q) {
                if ((bs & 1) || (argc && q && p[1] == L'"')) { *o++ = L'"'; p += 1 + !(bs & 1); }
                else { q = !q; p++; }
                continue;
            }
            if (!*p || (!q && (*p == L' ' || *p == L'\t'))) break;
            *o++ = *p++;
        }
        *o++ = 0;
        argc++;
    }
    o = buf;
    for (int i = 0; i < argc; i++) {
        int m = WideCharToMultiByte(CP_UTF8, 0, o, -1, u, (int)(ue - u), NULL, NULL);
        if (m <= 0) { free(av); return NULL; }
        av[i] = u;
        u += m;
        while (*o++) {}
    }
    av[argc] = NULL;
    *argc_out = argc;
    return av;
}
#endif

PION_MINSIZE PION_SEC_BASE void *pion_world_init(int argc, char **argv) {
#ifdef PION_PROF
    pion_prof_init();
#endif
#ifdef _WIN32
    /* Only the CRT's own argv (MinGW's crtexe hands main a copy of __argv,
     * so compare contents): a host-synthesized one (`--entry-symbol`,
     * `--no-main` embedders) is kept as given. */
    int crt = argv && __argv && argc == __argc;
    for (int i = 0; crt && i < argc; i++) crt = argv[i] && __argv[i] && !strcmp(argv[i], __argv[i]);
    int wargc = 0;
    char **wargv = crt ? pion_win_argv(&wargc) : NULL;
    if (wargv) { argc = wargc; argv = wargv; }
#endif
    PionWorld *w = (PionWorld *)pion_alloc((uint32_t)sizeof(PionWorld), PION_TAG_WORLD, NULL);
    w->argc = argc;
    w->argv = argv;
    /* Mark the freshly allocated leaf PionWorld frozen directly: it has no
     * RC children (drop_fn == NULL) and no other thread can observe it yet
     * (pion_enter_mt arms g_slab_vm.remote_pop_fn before any worker spawns),
     * so single-threaded programs dead-strip pion_rc_freeze and its helpers. */
    PionHeader *wh = pion_hdr(w);
    wh->local_rc = 0;
    atomic_store_explicit(&wh->shared_rc, 1u, memory_order_relaxed);
    wh->flags = (uint16_t)(wh->flags | PION_FLAG_FROZEN);
    wh->owner_tid = 0;
    return w;
}

PION_MINSIZE int64_t pion_world_argc(void *w_ptr) {
    PionWorld *w = (PionWorld *)w_ptr;
    return w ? (int64_t)w->argc : 0;
}

PION_MINSIZE void *pion_world_argv(void *w_ptr, int64_t idx) {
    PionWorld *w = (PionWorld *)w_ptr;
    if (!w || (uint64_t)idx >= (uint64_t)w->argc) {
        PION_FAIL(argv_index);
    }
    return pion_str_from_cstr(w->argv[idx], -1);
}

PION_MINSIZE void *pion_world_args(void *w_ptr) {
    PionWorld *w = (PionWorld *)w_ptr;
    int64_t n = w ? (int64_t)w->argc : 0;
    void *arr = pion_arr_new(n, 1);
    for (int64_t i = 0; i < n; i++) {
        pion_arr_push_owned(arr, (int64_t)(uintptr_t)pion_world_argv(w_ptr, i));
    }
    return arr;
}

/* The text and its '\n' go out in one fwrite: stderr is unbuffered, so a
 * second call is a second write(2), and another thread's line (or a write
 * straight to the fd, which takes no FILE lock) can land between the two. */
static PION_NOINLINE PION_MINSIZE PION_SEC_BASE void pion_write_stream(void *s_ptr, int flags) {
    FILE *f = (flags & 2) ? stderr : stdout;
    PionString *s = (PionString *)s_ptr;
    size_t n = s ? (size_t)s->len : 0;
    char *line = (char *)PION_RT_MALLOC(n + 1);
    if (!line) pion_oom();
    if (n) memcpy(line, s->data, n);
    line[n] = '\n';
    fwrite(line, 1, n + (size_t)(flags & 1), f);
    pion_rt_free(line);
    fflush(f);
}

PION_MINSIZE void pion_world_print(void *w_ptr, void *s_ptr) {
    (void)w_ptr;
    pion_write_stream(s_ptr, 0);
}

PION_MINSIZE void pion_world_println(void *w_ptr, void *s_ptr) {
    (void)w_ptr;
    pion_write_stream(s_ptr, 1);
}

PION_MINSIZE void pion_world_eprintln(void *w_ptr, void *s_ptr) {
    (void)w_ptr;
    pion_write_stream(s_ptr, 3);
}

/* Standard input: one buffer over fd 0 for `io_read_line` and std/os's readers, not
 * libc's `stdin`. A reader waits in read() holding the lock that guards the buffer;
 * were it the lock of a FILE, exit() on another thread would wait for it too (libc
 * locks every FILE to flush or rewind it), until input that may never come. */
#define PION_STDIN_CAP 32768
static struct {
    char *buf; /* allocated by the first read_line */
    size_t pos, len;
    int eof; /* seen; -1: exit() has put the input back, and nothing reads it again */
#ifdef _WIN32
    SRWLOCK mu;
} g_stdin = {.mu = SRWLOCK_INIT};
#else
    pthread_mutex_t mu;
} g_stdin = {.mu = PTHREAD_MUTEX_INITIALIZER};

/* What libc's exit() does for `stdin`: a seekable input goes back to the first byte
 * the program did not take, where the next process of `(a; b) < file` starts. A
 * reader holding the lock may never return, so this never waits for it. */
static PION_MINSIZE void pion_stdin_unread(void) {
    if (pthread_mutex_trylock(&g_stdin.mu)) return;
    if (g_stdin.pos < g_stdin.len) (void)lseek(0, -(off_t)(g_stdin.len - g_stdin.pos), SEEK_CUR);
    g_stdin.pos = g_stdin.len;
    g_stdin.eof = -1;
    pthread_mutex_unlock(&g_stdin.mu);
}
#endif

/* One read of fd 0, with the lock held: > 0 bytes, 0 at the end, -1 (errno).
 * `sticky`: remember an end, as libc does, so that a terminal's Ctrl+D is not asked
 * for twice (the Windows CRT does ask again).
 * Windows reads binary: in text mode the CRT would drop `\r`s and stop at a Ctrl+Z
 * byte in what is buffered here for every reader. Only read_line on a console stays
 * in text mode, where a Ctrl+Z that starts a line ends the input. */
static PION_NOINLINE PION_MINSIZE int64_t pion_stdin_fill(void *buf, size_t max, int32_t sticky) {
#ifdef _WIN32
    (void)sticky;
    int fd = _fileno(stdin); /* negative: started without one, or it was closed */
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (buf != g_stdin.buf || !_isatty(fd)) (void)_setmode(fd, _O_BINARY);
    return _read(fd, buf, (unsigned)max);
#else
    if (g_stdin.eof < 0) return 0;
    ssize_t n;
    do {
        n = read(0, buf, max);
    } while (n < 0 && errno == EINTR);
    if (n > 0) g_stdin.eof = 0;
    if (n == 0 && sticky) g_stdin.eof = 1;
    return n;
#endif
}

/* For std/os: 1..max bytes into `buf`, buffered ones first, else one read; 0 at the
 * end, -1 on an error (errno). With `sticky`, an end already seen is not read past.
 * The caller keeps 0 < max <= INT_MAX. */
PION_MINSIZE int64_t pion_world_stdin_read(void *buf, int64_t max, int32_t sticky) {
    pion_mu_lock(&g_stdin.mu);
    int64_t n = (int64_t)(g_stdin.len - g_stdin.pos);
    if (n > 0) {
        if (n > max) n = max;
        memcpy(buf, g_stdin.buf + g_stdin.pos, (size_t)n);
        g_stdin.pos += (size_t)n;
    } else if (!(sticky && g_stdin.eof)) {
        n = pion_stdin_fill(buf, (size_t)max, sticky);
    }
    pion_mu_unlock(&g_stdin.mu);
    return n;
}

PION_MINSIZE void *pion_world_read_line(void *w_ptr, int32_t *ok_out) {
    (void)w_ptr;
    char *acc = NULL; /* a line that spans reads; one inside the buffer is not copied */
    size_t n = 0, cap = 0;
    const char *line = "", *nl = NULL;
    pion_mu_lock(&g_stdin.mu);
    if (!g_stdin.buf) {
        g_stdin.buf = (char *)PION_RT_MALLOC(PION_STDIN_CAP);
        if (!g_stdin.buf) pion_oom();
#ifndef _WIN32
        atexit(pion_stdin_unread);
#endif
    }
    while (!nl) {
        if (g_stdin.pos == g_stdin.len) {
            int64_t got = g_stdin.eof ? 0 : pion_stdin_fill(g_stdin.buf, PION_STDIN_CAP, 1);
            if (got <= 0) break; /* a last line without '\n', or none */
            g_stdin.pos = 0;
            g_stdin.len = (size_t)got;
        }
        const char *p = g_stdin.buf + g_stdin.pos;
        size_t take = g_stdin.len - g_stdin.pos;
        nl = (const char *)memchr(p, '\n', take);
        if (nl) take = (size_t)(nl - p);
        g_stdin.pos += take + (nl != NULL);
        if (nl && !acc) {
            line = p;
        } else {
            if (n + take > cap) {
                cap = 2 * (n + take);
                acc = (char *)PION_RT_REALLOC(acc, cap);
                if (!acc) pion_oom();
            }
            memcpy(acc + n, p, take);
            line = acc;
        }
        n += take;
    }
    if (ok_out) *ok_out = nl || n;
    if (n && line[n - 1] == '\r') n--;
    void *out = pion_str_from_cstr(line, (int64_t)n);
    pion_mu_unlock(&g_stdin.mu);
    pion_rt_free(acc);
    return out;
}

/* Kept in core: pion_chan_recv_impl calls it for timed waits. */
PION_MINSIZE int64_t pion_clock_monotonic_us(void) {
#ifdef _WIN32
    LARGE_INTEGER qpc, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&qpc);
    return (qpc.QuadPart / freq.QuadPart) * 1000000LL +
           ((qpc.QuadPart % freq.QuadPart) * 1000000LL) / freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000L);
#endif
}

#endif /* !PION_RT_IO_ONLY */

#ifndef PION_RT_CORE_ONLY

/* Optional host I/O (files, processes, sockets, polling): cold, size-optimized. */
#define PION_IO_FN PION_MINSIZE

/* The same gate for Pion code feeding `const char *` entries (the
 * `runtime/pion_cli.c` helpers `pion_fs_mkdir_excl` / `pion_fs_trylock`,
 * which refuse NULL): `data` while its `len` bytes are non-empty and
 * NUL-free, else NULL. Stays here: `pion_path_cstr` below is built on it. */
PION_IO_FN const char *pion_fs_cpath(const char *data, int64_t len) {
    return (data && len > 0 && !memchr(data, 0, (size_t)len)) ? data : NULL;
}

/* `path_str`'s bytes as a C path, or NULL when it is missing, empty or holds
 * an embedded NUL (the OS would silently cut the path short at it). */
static PION_NOINLINE PION_IO_FN const char *pion_path_cstr(void *path_str) {
    PionString *p = (PionString *)path_str;
    return p ? pion_fs_cpath(p->data, p->len) : NULL;
}

#ifdef _WIN32
#ifndef WC_ERR_INVALID_CHARS
#define WC_ERR_INVALID_CHARS 0x80
#endif
#define PION_WBUF 512
#define PION_WSEP(c) ((c) == L'/' || (c) == L'\\')
/* Strict UTF-8 -> NUL-terminated UTF-16 path, in `buf` (PION_WBUF units) or a
 * malloc'd buffer when longer (release with pion_wfree), with room for one
 * more unit before the NUL. NULL for an empty path, an embedded NUL or
 * invalid UTF-8 (never replaced by U+FFFD). */
static PION_NOINLINE PION_IO_FN wchar_t *pion_utf8_to_wide(const char *s, size_t len, wchar_t *buf) {
    if (!s || len == 0 || len >= (size_t)INT_MAX || memchr(s, 0, len)) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)len, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = n < PION_WBUF - 1 ? buf : (wchar_t *)PION_RT_MALLOC(((size_t)n + 2) * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)len, w, n) != n) {
        if (w != buf) pion_rt_free(w);
        return NULL;
    }
    w[n] = L'\0';
    return w;
}

static PION_NOINLINE PION_IO_FN wchar_t *pion_wpath(void *path_str, wchar_t *buf) {
    PionString *p = (PionString *)path_str;
    return p ? pion_utf8_to_wide(p->data, (size_t)p->len, buf) : NULL;
}

static PION_NOINLINE PION_IO_FN void pion_wfree(wchar_t *w, const wchar_t *buf) {
    if (w != buf) pion_rt_free(w);
}

/* An existing file, open to others too; INVALID_HANDLE_VALUE when it cannot be. */
static PION_NOINLINE PION_IO_FN HANDLE pion_win_open_read(void *path_str, DWORD flags) {
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    HANDLE h = wp ? CreateFileW(wp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, flags, NULL)
                  : INVALID_HANDLE_VALUE;
    pion_wfree(wp, wb);
    return h;
}

/* Strict NUL-terminated UTF-16 -> owned UTF-8 String; NULL on an unpaired
 * surrogate (never replaced by U+FFFD). */
static PION_NOINLINE PION_IO_FN void *pion_wide_to_str(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = (char *)PION_RT_MALLOC((size_t)n);
    void *out = NULL;
    if (s && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, -1, s, n, NULL, NULL) == n) {
        out = pion_str_from_cstr(s, (int64_t)n - 1);
    }
    pion_rt_free(s);
    return out;
}
#endif

static PION_NOINLINE PION_IO_FN void *pion_errno_str(int err);

/* Share the EINTR retry test on POSIX. ELF/COFF also benefit from a
 * single relocation for errno and close (see pion_rt_free). Mach-O
 * relocates each call either way, so keep those two inline there. */
#if defined(__APPLE__)
#define pion_errno() (errno)
#define pion_close(fd) close(fd)
#else
static PION_NOINLINE PION_IO_FN int pion_errno(void) {
    return errno;
}

#ifndef _WIN32
static PION_NOINLINE PION_IO_FN int pion_close(int fd) {
    return close(fd);
}
#endif
#endif

#ifndef _WIN32
static PION_NOINLINE PION_IO_FN int pion_eintr(intptr_t r) {
    return r < 0 && errno == EINTR;
}
#endif

#ifdef _WIN32
/* Distinguish true ENOENT (missing leaf or missing parent directory) from
 * ENOTDIR (an ancestor component exists as a non-directory file) or EACCES/EIO
 * on a blocked ancestor lookup when CRT _wopen/_wunlink reports ENOENT. */
static PION_NOINLINE PION_IO_FN int pion_win_check_enoent(const wchar_t *wp) {
    size_t n = wcslen(wp);
    wchar_t *tmp = (wchar_t *)PION_RT_MALLOC((n + 1) * sizeof(wchar_t));
    if (!tmp) return ENOMEM;
    memcpy(tmp, wp, (n + 1) * sizeof(wchar_t));
    int err = ENOENT;
    while (n > 0) {
        while (n > 0 && !PION_WSEP(tmp[n - 1])) n--;
        while (n > 0 && PION_WSEP(tmp[n - 1])) n--;
        if (n == 0 || (n == 2 && tmp[1] == L':')) break;
        tmp[n] = L'\0';
        DWORD attr = GetFileAttributesW(tmp);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) err = ENOTDIR;
            break;
        }
        DWORD gle = GetLastError();
        if (gle != ERROR_FILE_NOT_FOUND && gle != ERROR_PATH_NOT_FOUND) {
            err = (gle == ERROR_ACCESS_DENIED || gle == ERROR_SHARING_VIOLATION) ? EACCES : EIO;
            break;
        }
    }
    pion_rt_free(tmp);
    return err;
}
#endif

#ifdef PION_TEST_SCOPE_REAP_HOOK
/* Test-only: called before every read of a file or pipe. */
void (*pion_test_read_hook)(int fd);
#endif
static PION_NOINLINE PION_IO_FN intptr_t pion_read_fd_once(
    int fd, void *dst, size_t len) {
#ifdef PION_TEST_SCOPE_REAP_HOOK
    if (pion_test_read_hook) pion_test_read_hook(fd);
#endif
#ifdef _WIN32
    unsigned int want = len > 0x40000000u ? 0x40000000u : (unsigned int)len;
    return (intptr_t)_read(fd, dst, want);
#else
    for (;;) {
        intptr_t r = (intptr_t)read(fd, dst, len);
        if (pion_eintr(r)) continue;
        return r;
    }
#endif
}

static PION_NOINLINE PION_IO_FN void *pion_bytes_or_str(const char *buf, int64_t n, int as_bytes) {
    return as_bytes ? pion_bytes_from_ptr((void *)buf, n) : pion_str_from_cstr(buf, n);
}

static PION_NOINLINE PION_IO_FN void *pion_read_fd_all(int fd, size_t cap, int as_bytes, int *err_out) {
    const size_t max_len = (size_t)PION_MAX_CONTAINER_LEN;
    void *out = NULL;
    size_t n = 0;
    if (cap > max_len + 1) cap = max_len + 1;
    char *buf = (char *)pion_slab_raw_realloc(NULL, 0, 0, cap, 0);
    for (;;) {
        if (n == cap) {
            if (cap > max_len) { *err_out = EFBIG; break; }
            size_t grow = cap * 2;
            if (grow > max_len + 1) grow = max_len + 1;
            buf = (char *)pion_slab_raw_realloc(buf, cap, n, grow, 0);
            cap = grow;
        }
        intptr_t got = pion_read_fd_once(fd, buf + n, cap - n);
        if (got < 0) { *err_out = pion_errno(); break; }
        if (got == 0) {
            out = pion_bytes_or_str(buf, (int64_t)n, as_bytes);
            break;
        }
        n += (size_t)got;
    }
    pion_slab_raw_free(buf, cap, 0);
    return out;
}

/* mode bits: bit 0 = as_bytes, bit 1 = strict_tri */
static PION_NOINLINE PION_IO_FN void *pion_read_file_obj(
    void *path_str, int mode, int32_t *status_out) {
    int as_bytes = mode & 1;
    int strict_tri = mode & 2;
    if (status_out) *status_out = strict_tri ? -1 : 0;
    int err = EINVAL;
    int fd = -1;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    if (wp) {
        fd = _wopen(wp, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
        if (fd < 0) {
            err = errno;
            if (strict_tri && err == ENOENT) err = pion_win_check_enoent(wp);
        }
        pion_wfree(wp, wb);
    }
#else
    const char *cpath = pion_path_cstr(path_str);
    if (cpath) {
        int open_flags = O_RDONLY | O_CLOEXEC | (strict_tri ? (O_NONBLOCK | O_NOCTTY) : 0);
        do { fd = open(cpath, open_flags); } while (pion_eintr(fd));
        if (fd < 0) err = pion_errno();
    }
#endif
    if (fd < 0) {
        if (strict_tri && err == ENOENT) {
            if (status_out) *status_out = 0;
            return NULL;
        }
        goto fail;
    }
    void *out = NULL;
    int use_read_all = 0;
#ifdef _WIN32
    struct _stat64 st;
    int st_rc = _fstat64(fd, &st);
#define PION_ST_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#define PION_ST_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#else
    struct stat st;
    int st_rc = fstat(fd, &st);
#define PION_ST_ISDIR(m) S_ISDIR(m)
#define PION_ST_ISREG(m) S_ISREG(m)
#endif
    if (st_rc != 0) {
        err = pion_errno();
    } else if (PION_ST_ISDIR(st.st_mode)) {
        err = EISDIR;
    } else if (PION_ST_ISREG(st.st_mode)) {
        if ((uint64_t)st.st_size > (uint64_t)PION_MAX_CONTAINER_LEN) {
            err = EFBIG;
        } else if (st.st_size > 0) {
            /* Zero-copy regular-file read: allocate the final PionString / PionBytes
             * directly once from fstat().st_size, eliminating the temp buffer and
             * full-file memcpy. A 1-byte EOF probe detects concurrent growth and
             * reads the file again with pion_read_fd_all; short EOF shrinks to an
             * exact-sized copy. */
            size_t want = (size_t)st.st_size;
            void *obj;
            char *dst;
            if (as_bytes) {
                PionBytes *b = pion_bytes_alloc_uninit((int64_t)want);
                obj = b;
                dst = (char *)b->data;
            } else {
                /* NUL-terminated here; the reads below never write past want. */
                PionString *str = pion_str_alloc_checked((int64_t)want);
                obj = str;
                dst = str->data;
            }
            size_t got = 0;
            char probe = 0;
            intptr_t r;
            int full;
            for (;;) {
                full = got == want; /* then a 1-byte EOF probe */
                r = pion_read_fd_once(fd, full ? &probe : dst + got, full ? 1 : want - got);
                if (r <= 0 || full) break;
                got += (size_t)r;
            }
            if (r == 0 && full) {
                out = obj;
            } else {
                if (r < 0) {
                    err = pion_errno();
                } else if (r == 0) {
                    /* Shrunk (EOF before st_size): an exact-sized copy. */
                    out = pion_bytes_or_str(dst, (int64_t)got, as_bytes);
                } else if (lseek(fd, -(off_t)(want + 1u), SEEK_CUR) >= 0) {
                    /* Grown (the probe read a byte): back over the want + 1
                     * bytes read here, then again with doubling capacity.
                     * Not to 0: a /dev/fd path can share its offset. */
                    out = pion_read_fd_all(fd, want * 2u, as_bytes, &err);
                } else {
                    err = pion_errno();
                }
                pion_rc_dec(obj);
            }
        } else {
            use_read_all = 1;
        }
    } else if (strict_tri) {
        err = EINVAL;
    } else {
        use_read_all = 1;
    }
    if (use_read_all) {
        out = pion_read_fd_all(fd, 256u, as_bytes, &err);
    }
#undef PION_ST_ISDIR
#undef PION_ST_ISREG
#ifdef _WIN32
    _close(fd);
#else
    pion_close(fd);
#endif
    if (out) {
        if (status_out) *status_out = 1;
        return out;
    }
fail:
    if (strict_tri) return pion_errno_str(err);
    return pion_bytes_or_str(NULL, 0, as_bytes);
}

PION_IO_FN void *pion_world_fs_read(void *w_ptr, void *path_str, int32_t *ok_out) {
    (void)w_ptr;
    return pion_read_file_obj(path_str, 0, ok_out);
}

PION_IO_FN void *pion_world_fs_read_strict(void *w_ptr, void *path_str, int32_t as_bytes, int32_t *status_out) {
    (void)w_ptr;
    return pion_read_file_obj(path_str, (as_bytes != 0) | 2, status_out);
}

static PION_NOINLINE PION_IO_FN int32_t pion_write_file_raw(void *path_str, int append,
                                                const void *data, int64_t len) {
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    FILE *f = wp ? _wfopen(wp, append ? L"abN" : L"wbN") : NULL;
    pion_wfree(wp, wb);
#else
    const char *cpath = pion_path_cstr(path_str);
    FILE *f = cpath ? fopen(cpath, append ? "abe" : "wbe") : NULL;
#endif
    if (!f) return 0;
    size_t written = len > 0 ? fwrite(data, 1, (size_t)len, f) : 0;
    return (fclose(f) == 0 && written == (size_t)len) ? 1 : 0;
}

PION_IO_FN int32_t pion_world_fs_write(void *w_ptr, void *path_str, void *content_str) {
    (void)w_ptr;
    PionString *c = (PionString *)content_str;
    return c ? pion_write_file_raw(path_str, 0, c->data, c->len) : 0;
}

PION_IO_FN void *pion_world_fs_read_bytes(void *w_ptr, void *path_str, int32_t *ok_out) {
    (void)w_ptr;
    return pion_read_file_obj(path_str, 1, ok_out);
}

PION_IO_FN int32_t pion_world_fs_write_bytes(void *w_ptr, void *path_str, void *bytes_obj) {
    (void)w_ptr;
    PionBytes *b = (PionBytes *)bytes_obj;
    return b ? pion_write_file_raw(path_str, 0, b->data, b->len) : 0;
}

PION_IO_FN int32_t pion_world_fs_append(void *w_ptr, void *path_str, void *content_str) {
    (void)w_ptr;
    PionString *c = (PionString *)content_str;
    return c ? pion_write_file_raw(path_str, 1, c->data, c->len) : 0;
}

#ifdef _WIN32
PION_IO_FN static int64_t pion_win_filetime_to_ms(FILETIME ft) {
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    return (int64_t)((t - 116444736000000000ULL) / 10000ULL);
}
#endif

#ifndef _WIN32
static PION_ALWAYS_INLINE int pion_stat_path(void *path_str, struct stat *st) {
    const char *cpath = pion_path_cstr(path_str);
    return cpath && stat(cpath, st) == 0;
}

static inline int64_t pion_stat_mtime_ms(const struct stat *st) {
#if defined(__APPLE__) && defined(_POSIX_C_SOURCE) && !defined(_DARWIN_C_SOURCE)
    return (int64_t)st->st_mtime * 1000 + (int64_t)(st->st_mtimensec / 1000000);
#elif defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000 + (int64_t)(st->st_mtimespec.tv_nsec / 1000000);
#else
    return (int64_t)st->st_mtim.tv_sec * 1000 + (int64_t)(st->st_mtim.tv_nsec / 1000000);
#endif
}
#endif

PION_IO_FN int64_t pion_world_fs_mtime_ms(void *w_ptr, void *path_str) {
    (void)w_ptr;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    BOOL ok = wp && GetFileAttributesExW(wp, GetFileExInfoStandard, &fad);
    pion_wfree(wp, wb);
    return ok ? pion_win_filetime_to_ms(fad.ftLastWriteTime) : -1;
#else
    struct stat st;
    return pion_stat_path(path_str, &st) ? pion_stat_mtime_ms(&st) : -1;
#endif
}

#ifdef _WIN32
static PION_NOINLINE PION_IO_FN DWORD pion_win_attr(void *path_str) {
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    DWORD attr = wp ? GetFileAttributesW(wp) : INVALID_FILE_ATTRIBUTES;
    pion_wfree(wp, wb);
    return attr;
}
#endif

PION_IO_FN int32_t pion_world_fs_exists(void *w_ptr, void *path_str) {
    (void)w_ptr;
#ifdef _WIN32
    return pion_win_attr(path_str) != INVALID_FILE_ATTRIBUTES;
#else
    const char *cpath = pion_path_cstr(path_str);
    return cpath && access(cpath, F_OK) == 0 ? 1 : 0;
#endif
}

PION_IO_FN int32_t pion_world_fs_is_dir(void *w_ptr, void *path_str) {
    (void)w_ptr;
#ifdef _WIN32
    DWORD attr = pion_win_attr(path_str);
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
#else
    struct stat st;
    return pion_stat_path(path_str, &st) && S_ISDIR(st.st_mode) ? 1 : 0;
#endif
}

PION_IO_FN int32_t pion_world_fs_mkdir_p(void *w_ptr, void *path_str) {
    (void)w_ptr;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *tmp = pion_wpath(path_str, wb);
    if (!tmp) return 0;
    size_t len = wcslen(tmp);
    /* Root prefix, never created and never stripped of its separator: `X:\`,
     * a UNC share `\\server\share\` (either slash), else the leading char. */
    size_t start = (len >= 2 && tmp[1] == L':') ? 2u + (size_t)(len > 2) : 1u;
    int unc = len >= 2 && PION_WSEP(tmp[0]) && PION_WSEP(tmp[1]);
    if (unc) {
        int seps = 0;
        for (start = 2; start < len && seps < 2; start++) {
            if (PION_WSEP(tmp[start])) seps++;
        }
    }
    while (len > start && PION_WSEP(tmp[len - 1])) tmp[--len] = L'\0';
    int ok = 1;
    if (unc && len <= start) {
        /* The share itself cannot be created: it exists when it has non-empty
         * server and share names and GetDiskFreeSpaceExW answers for
         * `\\server\share\` (attribute queries on a share root are not
         * guaranteed). */
        size_t sep = 2;
        while (sep < len && !PION_WSEP(tmp[sep])) sep++;
        ok = sep > 2 && sep + 1 < len && !PION_WSEP(tmp[sep + 1]);
        for (size_t i = 0; i < len; i++) {
            if (tmp[i] == L'/') tmp[i] = L'\\';
        }
        if (tmp[len - 1] != L'\\') {
            tmp[len++] = L'\\';
            tmp[len] = L'\0';
        }
        ok = ok && GetDiskFreeSpaceExW(tmp, NULL, NULL, NULL);
    } else {
        for (size_t i = start; i <= len && ok; i++) {
            if (i == len || PION_WSEP(tmp[i])) {
                wchar_t saved = tmp[i];
                tmp[i] = L'\0';
                if (_wmkdir(tmp) != 0) {
                    if (saved) {
                        ok = (errno == EEXIST);
                    } else {
                        /* An existing directory (a drive root reports EACCES,
                         * not EEXIST) is success. */
                        DWORD attr = GetFileAttributesW(tmp);
                        ok = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY));
                    }
                }
                tmp[i] = saved;
            }
        }
    }
    pion_wfree(tmp, wb);
    return ok;
#else
    const char *cpath = pion_path_cstr(path_str);
    if (!cpath) return 0;
    size_t len = (size_t)((PionString *)path_str)->len;
    char *tmp = (char *)PION_RT_MALLOC(len + 1);
    if (!tmp) return 0;
    memcpy(tmp, cpath, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    int ok = 1;
    for (char *p = tmp + 1; ; p++) {
        if (*p == '/' || *p == '\0') {
            char sv = *p;
            *p = '\0';
            if (mkdir(tmp, 0755) != 0) {
                struct stat st;
                if (errno != EEXIST || (sv == '\0' && (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)))) {
                    ok = 0;
                    break;
                }
            }
            *p = sv;
            if (!sv) break;
        }
    }
    pion_rt_free(tmp);
    return ok;
#endif
}

PION_IO_FN void *pion_world_fs_list_dir(void *w_ptr, void *path_str) {
    (void)w_ptr;
    void *arr = pion_arr_new(8, 1);
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    if (!wp) return arr;
    size_t plen = wcslen(wp);
    wchar_t *pat = (wchar_t *)PION_RT_MALLOC((plen + 3) * sizeof(wchar_t));
    if (pat) memcpy(pat, wp, plen * sizeof(wchar_t));
    pion_wfree(wp, wb);
    if (!pat) return arr;
    if (pat[plen - 1] != L'/' && pat[plen - 1] != L'\\') {
        pat[plen++] = L'\\';
    }
    pat[plen++] = L'*';
    pat[plen] = L'\0';
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    pion_rt_free(pat);
    if (h == INVALID_HANDLE_VALUE) return arr;
    do {
        const wchar_t *fn = fd.cFileName;
        if (fn[0] == L'.' && (fn[1] == L'\0' || (fn[1] == L'.' && fn[2] == L'\0'))) {
            continue;
        }
        /* A name that is not valid UTF-16 (unpaired surrogate) has no UTF-8
         * spelling and could not be opened again by path: it is omitted. */
        void *name = pion_wide_to_str(fn);
        if (name) pion_arr_push_owned(arr, (int64_t)(uintptr_t)name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    const char *cpath = pion_path_cstr(path_str);
    DIR *d = cpath ? opendir(cpath) : NULL;
    if (!d) return arr;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *dn = ent->d_name;
        if (dn[0] == '.' && (dn[1] == '\0' || (dn[1] == '.' && dn[2] == '\0'))) {
            continue;
        }
        pion_arr_push_owned(arr, (int64_t)(uintptr_t)pion_str_from_cstr(dn, -1));
    }
    closedir(d);
#endif
    pion_arr_sort_str(arr);
    return arr;
}

PION_IO_FN void *pion_world_fs_remove_strict(void *w_ptr, void *path_str, int32_t *status_out) {
    (void)w_ptr;
    int err = EINVAL;
    int32_t st = -1;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    if (wp) {
        if (_wunlink(wp) == 0) st = 1;
        else if ((err = errno) == ENOENT && (err = pion_win_check_enoent(wp)) == ENOENT) st = 0;
        pion_wfree(wp, wb);
    }
#else
    const char *cpath = pion_path_cstr(path_str);
    if (cpath) {
        if (unlink(cpath) == 0) st = 1;
        else if ((err = pion_errno()) == ENOENT) st = 0;
    }
#endif
    if (status_out) *status_out = st;
    return st < 0 ? pion_errno_str(err) : NULL;
}

PION_IO_FN int32_t pion_world_fs_remove(void *w_ptr, void *path_str) {
#ifdef _WIN32
    int32_t st = -1;
    void *e = pion_world_fs_remove_strict(w_ptr, path_str, &st);
    if (e) pion_rc_dec(e);
    return st == 1 ? 1 : 0;
#else
    (void)w_ptr;
    const char *cpath = pion_path_cstr(path_str);
    return cpath && unlink(cpath) == 0 ? 1 : 0;
#endif
}

#ifdef _WIN32
/* Retry transient Windows sharing/access violations on rename (e.g. AV scanners
 * briefly inspecting a newly closed temp file). Runtime file opens also pass
 * `_O_NOINHERIT` / `N`, and `pion_world_exec*` spawns restrict handle inheritance
 * via `PROC_THREAD_ATTRIBUTE_HANDLE_LIST`. */
static PION_NOINLINE PION_IO_FN int pion_win_move_replace(const wchar_t *wo, const wchar_t *wn) {
    if (!wo || !wn) return 0;
    for (int tries = 0; tries < 5; tries++) {
        if (MoveFileExW(wo, wn, MOVEFILE_REPLACE_EXISTING)) return 1;
        DWORD err = GetLastError();
        if (tries == 4 || (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED)) return 0;
        Sleep(tries ? (DWORD)(tries * 5) : 1);
    }
    return 0;
}
#endif

PION_IO_FN int32_t pion_world_fs_rename(void *w_ptr, void *old_path, void *new_path) {
    (void)w_ptr;
#ifdef _WIN32
    wchar_t ob[PION_WBUF], nb[PION_WBUF];
    wchar_t *wo = pion_wpath(old_path, ob);
    wchar_t *wn = pion_wpath(new_path, nb);
    int ok = pion_win_move_replace(wo, wn);
    pion_wfree(wo, ob);
    pion_wfree(wn, nb);
    return ok;
#else
    const char *op = pion_path_cstr(old_path);
    const char *np = pion_path_cstr(new_path);
    return op && np && rename(op, np) == 0 ? 1 : 0;
#endif
}

PION_IO_FN int64_t pion_world_fs_size(void *w_ptr, void *path_str) {
    (void)w_ptr;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    struct _stat64 st;
    int ok = wp && _wstat64(wp, &st) == 0;
    pion_wfree(wp, wb);
    return ok ? (int64_t)st.st_size : -1;
#else
    struct stat st;
    return pion_stat_path(path_str, &st) ? (int64_t)st.st_size : -1;
#endif
}

static PION_NOINLINE PION_IO_FN void *pion_errno_str(int err) {
    char errbuf[96];
#ifdef _WIN32
    if (strerror_s(errbuf, sizeof(errbuf), err) != 0) {
        snprintf(errbuf, sizeof(errbuf), "errno %d", err);
    }
#else
    if (strerror_r(err, errbuf, sizeof(errbuf)) != 0) {
        snprintf(errbuf, sizeof(errbuf), "errno %d", err);
    }
#endif
    return pion_str_from_cstr(errbuf, -1);
}

PION_IO_FN void *pion_world_fs_lstat(void *w_ptr, void *path_str, int32_t *ok_out) {
    (void)w_ptr;
    if (ok_out) *ok_out = 0;
    char buf[128];
    int n = -1;
    int err = EINVAL;
    struct PionLstatKinds {
        char file[5];
        char dir[4];
        char link[5];
        char other[6];
    };
    static const struct PionLstatKinds kinds = {"file", "dir", "link", "other"};
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    if (wp) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        BOOL got = GetFileAttributesExW(wp, GetFileExInfoStandard, &fad);
        pion_wfree(wp, wb);
        if (got) {
            size_t koff = (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? offsetof(struct PionLstatKinds, link)
                        : (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? offsetof(struct PionLstatKinds, dir)
                        : offsetof(struct PionLstatKinds, file);
            const char *kind = (const char *)&kinds + koff;
            int64_t fsz = ((int64_t)fad.nFileSizeHigh << 32) | (int64_t)fad.nFileSizeLow;
            n = snprintf(buf, sizeof(buf), "%s|%lld|0|%lld|0",
                         kind, (long long)fsz, (long long)pion_win_filetime_to_ms(fad.ftLastWriteTime));
        } else {
            err = ENOENT;
        }
    }
#else
    const char *cpath = pion_path_cstr(path_str);
    struct stat st;
    if (cpath) {
        if (lstat(cpath, &st) == 0) {
            size_t koff = S_ISREG(st.st_mode) ? offsetof(struct PionLstatKinds, file)
                        : S_ISDIR(st.st_mode) ? offsetof(struct PionLstatKinds, dir)
                        : S_ISLNK(st.st_mode) ? offsetof(struct PionLstatKinds, link)
                        : offsetof(struct PionLstatKinds, other);
            const char *kind = (const char *)&kinds + koff;
            n = snprintf(buf, sizeof(buf), "%s|%lld|%d|%lld|%lld",
                         kind, (long long)st.st_size, (st.st_mode & 0111) != 0,
                         (long long)pion_stat_mtime_ms(&st), (long long)st.st_dev);
        } else {
            err = errno;
        }
    }
#endif
    if (n < 0) return pion_errno_str(err);
    if (ok_out) *ok_out = 1;
    return pion_str_from_cstr(buf, -1);
}

PION_IO_FN void *pion_world_fs_readlink(void *w_ptr, void *path_str, int32_t *ok_out) {
    (void)w_ptr;
    if (ok_out) *ok_out = 0;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    wchar_t *wbuf = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;
    void *out = NULL;
    int err = EINVAL;
    if (!wp) goto fail;
    DWORD attr = GetFileAttributesW(wp);
    if (attr == INVALID_FILE_ATTRIBUTES) { err = ENOENT; goto fail; }
    if (!(attr & FILE_ATTRIBUTE_REPARSE_POINT)) goto fail;
    h = CreateFileW(wp, 0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) { err = ENOENT; goto fail; }
    DWORD cap = 260;
    DWORD n = 0;
    err = 0;
    for (;;) {
        wchar_t *nb = (wchar_t *)PION_RT_REALLOC(wbuf, (size_t)cap * sizeof(wchar_t));
        if (!nb) { err = ENOMEM; break; }
        wbuf = nb;
        n = GetFinalPathNameByHandleW(h, wbuf, cap, FILE_NAME_NORMALIZED);
        if (n == 0) { err = ENOENT; break; }
        if (n < cap) break;
        if (n > (1u << 20)) { err = ENAMETOOLONG; break; }
        cap = n + 1;
    }
    if (err != 0) goto fail;
    wbuf[n] = L'\0';
    wchar_t *src = wbuf;
    DWORD slen = n;
    if (slen >= 8 && memcmp(src, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t)) == 0) {
        src += 6;
        slen -= 6;
        src[0] = L'\\';
    } else if (slen >= 4 && memcmp(src, L"\\\\?\\", 4 * sizeof(wchar_t)) == 0) {
        src += 4;
        slen -= 4;
    }
    if (slen == 0 || slen > (DWORD)INT_MAX) { err = EINVAL; goto fail; }
    out = pion_wide_to_str(src);
    if (!out) { err = EINVAL; goto fail; }
    if (ok_out) *ok_out = 1;
fail:
    pion_wfree(wp, wb);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    pion_rt_free(wbuf);
    return out ? out : pion_errno_str(err);
#else
    const char *cpath = pion_path_cstr(path_str);
    int err = EINVAL;
    if (cpath) {
        /* Larger than PATH_MAX on macOS (1 KiB) and Linux (4 KiB); a single
         * read avoids the realloc loop. */
        const size_t cap = 8192;
        char *buf = (char *)PION_RT_MALLOC(cap);
        if (!buf) {
            err = ENOMEM;
        } else {
            ssize_t n = readlink(cpath, buf, cap);
            err = n < 0 ? pion_errno() : ENAMETOOLONG;
            void *out = (size_t)n < cap ? pion_str_from_cstr(buf, (int64_t)n) : NULL;
            pion_rt_free(buf);
            if (out) {
                if (ok_out) *ok_out = 1;
                return out;
            }
        }
    }
    return pion_errno_str(err);
#endif
}

PION_IO_FN int32_t pion_world_fs_symlink(void *w_ptr, void *target_str, void *linkpath_str) {
    (void)w_ptr;
#ifdef _WIN32
    (void)target_str;
    (void)linkpath_str;
    return 0;
#else
    const char *target = pion_path_cstr(target_str);
    const char *linkpath = pion_path_cstr(linkpath_str);
    return target && linkpath && symlink(target, linkpath) == 0 ? 1 : 0;
#endif
}

PION_IO_FN int32_t pion_world_fs_chmod(void *w_ptr, void *path_str, int32_t mode) {
    (void)w_ptr;
#ifdef _WIN32
    wchar_t wb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, wb);
    int ok = wp && _wchmod(wp, (mode & 0200) ? (_S_IREAD | _S_IWRITE) : _S_IREAD) == 0;
    pion_wfree(wp, wb);
    return ok;
#else
    const char *cpath = pion_path_cstr(path_str);
    return cpath && chmod(cpath, (mode_t)mode) == 0 ? 1 : 0;
#endif
}

#ifndef _WIN32
static inline int pion_stat_is_reg_size(const struct stat *st, int64_t expected_size) {
    return S_ISREG(st->st_mode) && (int64_t)st->st_size == expected_size;
}
#endif

PION_IO_FN void *pion_world_fs_read_range_nofollow(void *w_ptr, void *path_str,
                                                     int64_t offset, int64_t length,
                                                     int64_t expected_size, int32_t *ok_out) {
    (void)w_ptr;
    if (ok_out) *ok_out = 0;
    PionBytes *out = NULL;
#ifdef _WIN32
    HANDLE h = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
    struct stat st;
    const char *cpath = NULL;
#endif
    if (expected_size < 0 || (uint64_t)offset > (uint64_t)expected_size ||
        (uint64_t)length > (uint64_t)(expected_size - offset)) {
        goto changed;
    }
#ifdef _WIN32
    /* Open the link itself (never its target), then check the opened object:
     * no TOCTOU window between the check and the read. */
    h = pion_win_open_read(path_str, FILE_FLAG_OPEN_REPARSE_POINT);
    if (h == INVALID_HANDLE_VALUE) goto changed;
    BY_HANDLE_FILE_INFORMATION bhfi;
    LARGE_INTEGER li_off;
    li_off.QuadPart = offset;
    if (!GetFileInformationByHandle(h, &bhfi) ||
        (bhfi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        (((int64_t)bhfi.nFileSizeHigh << 32) | (int64_t)bhfi.nFileSizeLow) != expected_size ||
        !SetFilePointerEx(h, li_off, NULL, FILE_BEGIN)) {
        goto changed;
    }
    out = pion_bytes_alloc_uninit(length);
    for (int64_t got = 0; got < length; ) {
        DWORD chunk = (length - got) > 0x7fffffffLL ? 0x7fffffffu : (DWORD)(length - got);
        DWORD n = 0;
        if (!ReadFile(h, out->data + got, chunk, &n, NULL) || n == 0) {
            goto changed;
        }
        got += (int64_t)n;
    }
    CloseHandle(h);
    if (ok_out) *ok_out = 1;
    return out;
changed:
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (out) pion_rc_dec(out);
    return pion_str_from_cstr("changed", 7);
#else
    cpath = pion_path_cstr(path_str);
    if (!cpath || lstat(cpath, &st) != 0 || !pion_stat_is_reg_size(&st, expected_size)) {
        goto changed;
    }
    fd = open(cpath, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) != 0 || !pion_stat_is_reg_size(&st, expected_size)) {
        goto changed;
    }
    out = pion_bytes_alloc_uninit(length);
    for (int64_t got = 0; got < length; ) {
        ssize_t n = pread(fd, out->data + got, (size_t)(length - got), (off_t)(offset + got));
        if (n > 0) {
            got += (int64_t)n;
        } else if (pion_eintr(n)) {
            continue;
        } else {
            goto changed;
        }
    }
    pion_close(fd);
    if (ok_out) *ok_out = 1;
    return out;
changed:
    if (fd >= 0) pion_close(fd);
    if (out) pion_rc_dec(out);
    return pion_str_from_cstr("changed", 7);
#endif
}

PION_IO_FN void *pion_world_env_get(void *w_ptr, void *name_str, int32_t *ok_out) {
    (void)w_ptr;
    if (ok_out) *ok_out = 0;
#ifdef _WIN32
    /* UTF-16 environment: unset (ERROR_ENVVAR_NOT_FOUND) vs set-but-empty;
     * a value that grew between the two calls is read again. */
    wchar_t nb[PION_WBUF], vb[PION_WBUF];
    wchar_t *wn = pion_wpath(name_str, nb), *v = vb;
    void *out = NULL;
    DWORD cap = PION_WBUF, r;
    while (wn) {
        SetLastError(0);
        v[0] = 0;
        r = GetEnvironmentVariableW(wn, v, cap);
        if (r < cap) {
            if (r || GetLastError() != ERROR_ENVVAR_NOT_FOUND) out = pion_wide_to_str(v);
            break;
        }
        if (v != vb) pion_rt_free(v);
        cap = r;
        if (!(v = (wchar_t *)PION_RT_MALLOC(cap * sizeof(wchar_t)))) break;
    }
    if (v != vb) pion_rt_free(v);
    pion_wfree(wn, nb);
    if (!out) return pion_empty_str();
    if (ok_out) *ok_out = 1;
    return out;
#else
    PionString *name = (PionString *)name_str;
    const char *v = name ? getenv(name->data) : NULL;
    if (v && ok_out) *ok_out = 1;
    return pion_str_from_cstr(v, -1);
#endif
}

PION_IO_FN int64_t pion_world_clock_ms(void *w_ptr) {
    (void)w_ptr;
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return pion_win_filetime_to_ms(ft);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
#endif
}

PION_IO_FN static void pion_bytes_mmap_drop(void *payload) {
    PionBytes *b = (PionBytes *)payload;
    if (b->data && b->cap < 0) {
#ifdef _WIN32
        UnmapViewOfFile(b->data);
#else
        munmap(b->data, (size_t)(-b->cap));
#endif
    }
    b->data = NULL;
}

PION_IO_FN void *pion_fs_mmap_ro(void *path_str, int32_t *ok_out) {
    if (ok_out) *ok_out = 0;
#ifdef _WIN32
    HANDLE h = pion_win_open_read(path_str, FILE_ATTRIBUTE_NORMAL);
    if (h == INVALID_HANDLE_VALUE) goto fail;
    LARGE_INTEGER li;
    if (GetFileType(h) != FILE_TYPE_DISK || !GetFileSizeEx(h, &li) ||
        li.QuadPart < 0 || (uint64_t)li.QuadPart > (uint64_t)SIZE_MAX) {
        CloseHandle(h);
        goto fail;
    }
    int64_t sz = (int64_t)li.QuadPart;
    if (sz == 0) {
        CloseHandle(h);
        if (ok_out) *ok_out = 1;
        return pion_bytes_alloc_uninit(0);
    }
    HANDLE hm = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(h);
    if (!hm) goto fail;
    void *addr = MapViewOfFile(hm, FILE_MAP_READ, 0, 0, (SIZE_T)sz);
    CloseHandle(hm);
    if (!addr) goto fail;
#else
    const char *cpath = pion_path_cstr(path_str);
    int fd = cpath ? open(cpath, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) goto fail;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { pion_close(fd); goto fail; }
    int64_t sz = (int64_t)st.st_size;
    if (sz == 0) {
        pion_close(fd);
        if (ok_out) *ok_out = 1;
        return pion_bytes_alloc_uninit(0);
    }
    void *addr = mmap(NULL, (size_t)sz, PROT_READ, MAP_PRIVATE, fd, 0);
    pion_close(fd);
    if (addr == MAP_FAILED) goto fail;
#endif
    PionBytes *b = (PionBytes *)pion_alloc_raw((uint32_t)sizeof(PionBytes), PION_TAG_BYTES, pion_bytes_mmap_drop);
    b->len = sz;
    b->cap = -sz;
    b->data = (uint8_t *)addr;
    if (ok_out) *ok_out = 1;
    return b;
fail:
    return pion_str_from_cstr("fs_mmap_ro failed", 17);
}

PION_IO_FN int32_t pion_fs_write_atomic_bytes(void *path_str, void *bytes_obj) {
    static _Atomic uint64_t pion_atomic_tmp_seq = 0;
    const char *cpath = pion_path_cstr(path_str);
    PionBytes *b = (PionBytes *)bytes_obj;
    if (!cpath || !b) return 0;
    uint64_t seq = atomic_fetch_add_explicit(&pion_atomic_tmp_seq, 1, memory_order_relaxed);
    size_t tcap = (size_t)((PionString *)path_str)->len + 48;
    char *tmp = (char *)PION_RT_MALLOC(tcap);
    if (!tmp) return 0;
#ifdef _WIN32
    /* The temporary file is created exclusively (CREATE_NEW): an existing file
     * with the candidate name is never truncated or deleted, the next name is
     * tried instead. Only a file this call created is ever removed. */
    wchar_t tb[PION_WBUF], pb[PION_WBUF];
    wchar_t *wp = pion_wpath(path_str, pb);
    wchar_t *wt = NULL;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int tries = 0; wp && tries < 16; tries++) {
        snprintf(tmp, tcap, "%s.piontmp.%lu.%llu", cpath, (unsigned long)_getpid(), (unsigned long long)seq);
        wt = pion_utf8_to_wide(tmp, strlen(tmp), tb);
        if (!wt) break;
        h = CreateFileW(wt, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) break;
        pion_wfree(wt, tb);
        wt = NULL;
        seq = atomic_fetch_add_explicit(&pion_atomic_tmp_seq, 1, memory_order_relaxed);
    }
    pion_rt_free(tmp);
    int ok = 0;
    if (h != INVALID_HANDLE_VALUE) {
        ok = 1;
        for (int64_t off = 0; ok && off < b->len; ) {
            DWORD chunk = (b->len - off) > 0x7fffffffLL ? 0x7fffffffu : (DWORD)(b->len - off);
            DWORD n = 0;
            if (!WriteFile(h, b->data + off, chunk, &n, NULL) || n == 0) ok = 0;
            off += (int64_t)n;
        }
        if (ok) ok = FlushFileBuffers(h) != 0;
        ok &= CloseHandle(h) != 0;
        if (ok) ok = pion_win_move_replace(wt, wp) != 0;
        if (!ok) DeleteFileW(wt);
    }
    pion_wfree(wt, tb);
    pion_wfree(wp, pb);
    return ok;
#else
    snprintf(tmp, tcap, "%s.piontmp.%ld.%llu", cpath, (long)getpid(), (unsigned long long)seq);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) { pion_rt_free(tmp); return 0; }
    int ok = 1;
    int64_t off = 0;
    while (off < b->len) {
        ssize_t n = write(fd, b->data + off, (size_t)(b->len - off));
        if (n < 0) {
            if (pion_eintr(n)) continue;
            ok = 0;
            break;
        }
        off += (int64_t)n;
    }
    if (ok) ok = fsync(fd) == 0;
    ok &= pion_close(fd) == 0;
    if (ok) ok = rename(tmp, cpath) == 0;
    if (!ok) unlink(tmp);
    pion_rt_free(tmp);
    return ok;
#endif
}

#ifdef _WIN32
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} PionWinSb;

static PION_NOINLINE PION_IO_FN void pion_win_sb_put(PionWinSb *sb, char ch, size_t n) {
    char *buf = sb->buf;
    size_t len = sb->len, cap = sb->cap;
    while (n--) {
        if (len + 2 > cap) {
            cap = cap ? cap * 2u : 256u;
            char *nb = (char *)PION_RT_REALLOC(buf, cap);
            if (!nb) pion_oom();
            buf = nb;
        }
        buf[len++] = ch;
    }
    if (buf) buf[len] = '\0';
    sb->buf = buf;
    sb->len = len;
    sb->cap = cap;
}

PION_IO_FN static char *pion_win_build_cmdline(PionArray *arr, size_t *len_out) {
    PionWinSb sb = {NULL, 0, 0};
    for (int64_t i = 0; i < arr->len; i++) {
        if (i > 0) pion_win_sb_put(&sb, ' ', 1);
        PionString *s = (PionString *)(uintptr_t)arr->data[i];
        const char *arg = s ? s->data : "";
        size_t alen = s ? (size_t)s->len : 0u;
        int need_q = (alen == 0);
        for (size_t j = 0; j < alen && !need_q; j++) {
            char c = arg[j];
            if (c == ' ' || c == '\t' || c == '"' || c == '\n' || c == '\r') need_q = 1;
        }
        if (!need_q) {
            for (size_t j = 0; j < alen; j++) pion_win_sb_put(&sb, arg[j], 1);
            continue;
        }
        pion_win_sb_put(&sb, '"', 1);
        size_t bs = 0;
        for (size_t j = 0; j <= alen; j++) {
            char c = j < alen ? arg[j] : '"';
            if (j < alen && c == '\\') { bs++; continue; }
            pion_win_sb_put(&sb, '\\', c == '"' ? bs * 2 + (j < alen) : bs);
            bs = 0;
            pion_win_sb_put(&sb, c, 1);
        }
    }
    if (len_out) *len_out = sb.len;
    return sb.buf ? sb.buf : (char *)PION_RT_CALLOC(1, 1);
}
#endif

/* A child spawned by one thread must never inherit another thread's capture
 * pipe write end, or that capture's read() waits for the unrelated child to
 * exit. Linux creates pipes/sockets close-on-exec atomically (pipe2/SOCK_CLOEXEC/
 * accept4); macOS spawns lock-free with POSIX_SPAWN_CLOEXEC_DEFAULT while
 * explicitly inheriting open non-CLOEXEC stdio fds; other POSIX platforms
 * serialize pipe()/socket()+FD_CLOEXEC and every spawn under one lock, held
 * only across setup, never across read()/wait. */
#ifdef _WIN32
static SRWLOCK g_pion_spawn_lock = SRWLOCK_INIT;
#else
#if !defined(__linux__) || !defined(SOCK_CLOEXEC)
static PION_NOINLINE PION_IO_FN void pion_set_cloexec(int fd) {
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
}
#endif
#if !PION_NO_SPAWN && !defined(__linux__) && !defined(__APPLE__)
static pthread_mutex_t g_pion_spawn_mu = PTHREAD_MUTEX_INITIALIZER;
#define PION_SPAWN_LOCK() ((void)pthread_mutex_lock(&g_pion_spawn_mu))
#define PION_SPAWN_UNLOCK() ((void)pthread_mutex_unlock(&g_pion_spawn_mu))
#else
#define PION_SPAWN_LOCK() ((void)0)
#define PION_SPAWN_UNLOCK() ((void)0)
#endif
#if !PION_NO_SPAWN && defined(__APPLE__)
static PION_IO_FN int pion_darwin_spawnp(
    pid_t *pid, char *const argv[], int out_fd, int silence_stderr) {
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) != 0) return -1;
    int rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_t actions;
    if (rc != 0) goto out_attr;
    rc = posix_spawn_file_actions_init(&actions);
    if (rc != 0) goto out_attr;
    for (int fd = 0; fd <= 2; fd++) {
        if ((fd == STDOUT_FILENO && out_fd >= 0) ||
            (fd == STDERR_FILENO && silence_stderr)) continue;
        int fl = fcntl(fd, F_GETFD);
        if (fl >= 0 && !(fl & FD_CLOEXEC)) {
            rc = posix_spawn_file_actions_addinherit_np(&actions, fd);
            if (rc != 0) goto out_act;
        }
    }
    if (out_fd >= 0) {
        rc = out_fd == STDOUT_FILENO
                 ? posix_spawn_file_actions_addinherit_np(&actions, out_fd)
                 : posix_spawn_file_actions_adddup2(&actions, out_fd, STDOUT_FILENO);
        if (rc != 0) goto out_act;
    }
    if (silence_stderr) {
        rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        if (rc != 0) goto out_act;
    }
    rc = posix_spawnp(pid, argv[0], &actions, &attr, argv, environ);
out_act:
    posix_spawn_file_actions_destroy(&actions);
out_attr:
    posix_spawnattr_destroy(&attr);
    return rc;
}
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
/* glibc declares pipe2/accept4 only under _GNU_SOURCE */
int pipe2(int fds[2], int flags);
int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags);
#endif
#endif

#ifdef _WIN32
/* Spawn a child process inheriting ONLY the explicit deduplicated inheritable
 * stdio handles via PROC_THREAD_ATTRIBUTE_HANDLE_LIST so unrelated inheritable
 * handles (such as Winsock sockets) are never leaked into child processes. */
static PION_IO_FN BOOL pion_win_spawn_process(
    const char *cmdline, size_t cmdlen, const HANDLE std[3], int use_std, PROCESS_INFORMATION *pi) {
    memset(pi, 0, sizeof(*pi));
    wchar_t wbuf[PION_WBUF];
    wchar_t *wcmd = pion_utf8_to_wide(cmdline, cmdlen, wbuf);
    if (!wcmd) return FALSE;
    STARTUPINFOEXW siex;
    memset(&siex, 0, sizeof(siex));
    siex.StartupInfo.cb = (DWORD)sizeof(STARTUPINFOW);
    if (use_std) {
        siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        siex.StartupInfo.hStdInput = std[0];
        siex.StartupInfo.hStdOutput = std[1];
        siex.StartupInfo.hStdError = std[2];
    }
    HANDLE list[3];
    DWORD n = 0;
    for (int i = 0; i < 3; i++) {
        HANDLE h = std[i];
        DWORD fl = 0;
        if (!h || h == INVALID_HANDLE_VALUE || !GetHandleInformation(h, &fl) || !(fl & HANDLE_FLAG_INHERIT)) {
            continue;
        }
        DWORD j = 0;
        while (j < n && list[j] != h) j++;
        if (j == n) list[n++] = h;
    }
    BOOL inherit = FALSE;
    DWORD flags = 0;
    LPPROC_THREAD_ATTRIBUTE_LIST al = NULL;
    int al_init = 0;
    if (n > 0) {
        SIZE_T attr_sz = 0;
        (void)InitializeProcThreadAttributeList(NULL, 1, 0, &attr_sz);
        al = attr_sz > 0 ? (LPPROC_THREAD_ATTRIBUTE_LIST)PION_RT_MALLOC(attr_sz) : NULL;
        if (al && InitializeProcThreadAttributeList(al, 1, 0, &attr_sz)) {
            al_init = 1;
            if (UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                          list, (SIZE_T)n * sizeof(HANDLE), NULL, NULL)) {
                siex.StartupInfo.cb = (DWORD)sizeof(siex);
                siex.lpAttributeList = al;
                flags = EXTENDED_STARTUPINFO_PRESENT;
            }
        }
        inherit = TRUE;
    }
    BOOL ok = CreateProcessW(NULL, wcmd, NULL, NULL, inherit, flags, NULL, NULL, &siex.StartupInfo, pi);
    if (al_init) DeleteProcThreadAttributeList(al);
    pion_rt_free(al);
    pion_wfree(wcmd, wbuf);
    return ok;
}
#endif

/* mode: 0 = exec (inherit stdio, returns NULL), 1 = capture String, 2 = capture Bytes (silence stderr). */
static PION_NOINLINE PION_IO_FN void *pion_exec_impl(void *argv_arr, int mode, int32_t *exit_code_out) {
    if (exit_code_out) *exit_code_out = -1;
    int as_bytes = (mode == 2);
#ifdef _WIN32
    PionArray *arr = (PionArray *)argv_arr;
    if (!arr || arr->len <= 0) goto empty;
    size_t cmdlen = 0;
    char *cmdline = pion_win_build_cmdline(arr, &cmdlen);
    if (!cmdline) goto empty;
    HANDLE rd = NULL, wr = NULL, nul_h = INVALID_HANDLE_VALUE;
    HANDLE std[3] = {
        GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), GetStdHandle(STD_ERROR_HANDLE),
    };
    PROCESS_INFORMATION pi;
    BOOL ok = TRUE;
    SECURITY_ATTRIBUTES sa = { (DWORD)sizeof(sa), NULL, TRUE };
    AcquireSRWLockExclusive(&g_pion_spawn_lock);
    if (mode) {
        /* wr and nul_h are inheritable until closed below: no other spawn may run meanwhile. */
        ok = CreatePipe(&rd, &wr, &sa, 0);
        if (ok) {
            SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
            std[1] = wr;
            if (as_bytes) {
                nul_h = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                if (nul_h != INVALID_HANDLE_VALUE) std[2] = nul_h;
            }
        }
    }
    if (ok) {
        ok = pion_win_spawn_process(cmdline, cmdlen, std, mode, &pi);
        if (!ok && exit_code_out) *exit_code_out = 127;
    }
    if (wr) CloseHandle(wr);
    if (nul_h != INVALID_HANDLE_VALUE) CloseHandle(nul_h);
    ReleaseSRWLockExclusive(&g_pion_spawn_lock);
    pion_rt_free(cmdline);
    /* The CRT descriptor owns rd from here. */
    int fd = rd ? _open_osfhandle((intptr_t)rd, _O_RDONLY | _O_BINARY) : -1;
    void *out = NULL;
    if (fd >= 0) {
        int dummy_err = 0;
        if (ok) out = pion_read_fd_all(fd, 4096u, as_bytes, &dummy_err);
        _close(fd);
    } else if (rd) {
        CloseHandle(rd);
    }
    if (!ok) goto empty;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    (void)GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (mode && !out) goto empty;
    if (exit_code_out) *exit_code_out = (int32_t)code;
    return out;
#elif PION_NO_SPAWN
    (void)argv_arr;
    errno = ENOSYS;
    goto empty;
#else
    PionArray *arr = (PionArray *)argv_arr;
    if (!arr || arr->len <= 0) goto empty;
    char **argv = (char **)PION_RT_MALLOC(((size_t)arr->len + 1) * sizeof(char *));
    if (!argv) goto empty;
    for (int64_t i = 0; i < arr->len; i++) {
        PionString *s = (PionString *)(uintptr_t)arr->data[i];
        argv[i] = s ? s->data : (char *)"";
    }
    argv[arr->len] = NULL;

    int pfd[2] = {-1, -1};
    pid_t pid = 0;
    int rc = -1;
    int prc = 0;
#ifdef __APPLE__
    if (mode) {
        prc = pipe(pfd);
        if (prc == 0) {
            pion_set_cloexec(pfd[0]);
            pion_set_cloexec(pfd[1]);
        }
    }
    if (prc == 0) rc = pion_darwin_spawnp(&pid, argv, mode ? pfd[1] : -1, as_bytes);
#else
    if (!mode) {
        PION_SPAWN_LOCK();
        rc = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
        PION_SPAWN_UNLOCK();
    } else {
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions) != 0) {
            pion_rt_free(argv);
            goto empty;
        }
        PION_SPAWN_LOCK();
#ifdef __linux__
        prc = pipe2(pfd, O_CLOEXEC);
#else
        prc = pipe(pfd);
        if (prc == 0) {
            pion_set_cloexec(pfd[0]);
            pion_set_cloexec(pfd[1]);
        }
#endif
        if (prc == 0) {
            (void)posix_spawn_file_actions_adddup2(&actions, pfd[1], STDOUT_FILENO);
            if (as_bytes) {
                (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            }
            rc = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
        }
        PION_SPAWN_UNLOCK();
        posix_spawn_file_actions_destroy(&actions);
    }
#endif
    pion_rt_free(argv);
    if (prc != 0) goto empty;
    if (mode) pion_close(pfd[1]);
    if (rc != 0) {
        if (mode) pion_close(pfd[0]);
        if (exit_code_out) *exit_code_out = 127;
        goto empty;
    }

    void *out = NULL;
    if (mode) {
        int dummy_err = 0;
        out = pion_read_fd_all(pfd[0], 4096u, as_bytes, &dummy_err);
        pion_close(pfd[0]);
    }
    int status = 0;
    int32_t code = -1;
    while (waitpid(pid, &status, 0) < 0) {
        if (!pion_eintr(-1)) goto waited;
    }
    if (WIFEXITED(status)) code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) code = 128 + WTERMSIG(status);
waited:
    if (mode && !out) goto empty;
    if (exit_code_out) *exit_code_out = code;
    return out;
#endif
empty:
    if (!mode) return NULL;
    return pion_bytes_or_str(NULL, 0, as_bytes);
}

PION_IO_FN int32_t pion_world_exec(void *w_ptr, void *argv_arr) {
    (void)w_ptr;
    int32_t code = -1;
    (void)pion_exec_impl(argv_arr, 0, &code);
    return code;
}

PION_IO_FN void *pion_world_exec_capture(void *w_ptr, void *argv_arr, int32_t *exit_code_out) {
    (void)w_ptr;
    return pion_exec_impl(argv_arr, 1, exit_code_out);
}

PION_IO_FN void *pion_world_exec_capture_bytes(void *w_ptr, void *argv_arr, int32_t *exit_code_out) {
    (void)w_ptr;
    return pion_exec_impl(argv_arr, 2, exit_code_out);
}

/* Pure C SHA-256 (FIPS 180-4); Apple platforms use CommonCrypto in libSystem. */
#ifdef __APPLE__
PION_MINSIZE void *pion_sha256_hex(void *s_ptr) {
    PionString *s = (PionString *)s_ptr;
    PionString *out = pion_str_alloc_checked(64);
    /* The digest goes to the upper half; digit pair i never reaches a byte not read yet. */
    uint8_t *digest = (uint8_t *)out->data + 64 - CC_SHA256_DIGEST_LENGTH;
    _Static_assert(PION_MAX_CONTAINER_LEN <= UINT32_MAX, "one CC_LONG holds any length");
    CC_SHA256(s ? s->data : "", s && s->len > 0 ? (CC_LONG)s->len : 0u, digest);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
        uint8_t b = digest[i];
        uint32_t hi = (uint32_t)(b >> 4), lo = (uint32_t)(b & 0xFu);
        out->data[i * 2] = (char)(hi < 10u ? '0' + hi : 'a' - 10u + hi);
        out->data[i * 2 + 1] = (char)(lo < 10u ? '0' + lo : 'a' - 10u + lo);
    }
    return out;
}
#else
static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

PION_MINSIZE void *pion_sha256_hex(void *s_ptr) {
    static const uint32_t iv[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    PionString *s = (PionString *)s_ptr;
    const uint8_t *data = s ? (const uint8_t *)s->data : (const uint8_t *)"";
    uint64_t len = s ? (uint64_t)s->len : 0;
    uint32_t st[8];
    memcpy(st, iv, sizeof(st));

    uint64_t full_len = len & ~63ULL;
    uint64_t rem = len - full_len;
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    if (rem > 0) memcpy(tail, data + full_len, (size_t)rem);
    tail[rem] = 0x80u;
    uint64_t pad_bytes = (rem + 9u <= 64u) ? 64u : 128u;
    uint64_t bit_len = len * 8u;
#if (defined(__clang__) || defined(__GNUC__)) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint64_t be_bits = __builtin_bswap64(bit_len);
    memcpy(tail + pad_bytes - 8u, &be_bits, 8);
#else
    for (int i = 0; i < 8; i++) {
        tail[pad_bytes - 8u + (size_t)i] = (uint8_t)(bit_len >> (56 - i * 8));
    }
#endif

    uint64_t total = full_len + pad_bytes;
    for (uint64_t off = 0; off < total; off += 64u) {
        const uint8_t *blk = off < full_len ? data + off : tail + (off - full_len);
        uint32_t w[64], v[8];
        memcpy(v, st, sizeof(v));
        for (int i = 0; i < 64; i++) {
            uint32_t wi;
            if (i < 16) {
#if (defined(__clang__) || defined(__GNUC__)) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
                memcpy(&wi, blk + i * 4, 4);
                wi = __builtin_bswap32(wi);
#else
                wi = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) |
                     ((uint32_t)blk[i * 4 + 2] << 8) | (uint32_t)blk[i * 4 + 3];
#endif
            } else {
                uint32_t a15 = w[i - 15], a2 = w[i - 2];
                uint32_t s0 = rotr32(a15, 7) ^ rotr32(a15, 18) ^ (a15 >> 3);
                uint32_t s1 = rotr32(a2, 17) ^ rotr32(a2, 19) ^ (a2 >> 10);
                wi = w[i - 16] + s0 + w[i - 7] + s1;
            }
            w[i] = wi;
            uint32_t S1 = rotr32(v[4], 6) ^ rotr32(v[4], 11) ^ rotr32(v[4], 25);
            uint32_t ch = (v[4] & v[5]) ^ ((~v[4]) & v[6]);
            uint32_t t1 = v[7] + S1 + ch + sha256_k[i] + wi;
            uint32_t S0 = rotr32(v[0], 2) ^ rotr32(v[0], 13) ^ rotr32(v[0], 22);
            uint32_t maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
            v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1;
            v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + S0 + maj;
        }
        for (int i = 0; i < 8; i++) st[i] += v[i];
    }

    PionString *out = pion_str_alloc_checked(64);
    for (int i = 0; i < 64; i++) {
        uint32_t d = (st[i >> 3] >> (28 - (i & 7) * 4)) & 0xFu;
        out->data[i] = (char)(d < 10u ? '0' + d : 'a' - 10u + d);
    }
    return out;
}
#endif

/* ============================================================================
 * 8. FFI Raw Pointers & CStr Helpers
 * ============================================================================ */

/* FFI boundary: intentionally libc calloc/free (never PION_RT_*), so host C
 * pointers (`malloc`/`strdup`/etc.) can be safely freed by `pion_ptr_free` and
 * `pion_ptr_alloc` buffers can be freed by host C `free`. */
PION_MINSIZE void *pion_ptr_alloc(int64_t bytes) {
    size_t sz = bytes > 0 ? (size_t)bytes : 1u;
    void *p = calloc(1u, sz);
    if (!p) pion_oom();
    return p;
}

PION_MINSIZE void pion_ptr_free(void *p) {
    free(p);
}

PION_MINSIZE void *pion_ptr_offset(void *p, int64_t byte_off) {
    if (!p) return NULL;
    return (void *)((char *)p + byte_off);
}

PION_MINSIZE void *pion_ptr_read_ptr(void *p, int64_t byte_off) {
    void *v = NULL;
    memcpy(&v, (const char *)p + byte_off, sizeof(v));
    return v;
}

PION_MINSIZE void pion_ptr_write_ptr(void *p, int64_t byte_off, void *v) {
    memcpy((char *)p + byte_off, &v, sizeof(v));
}

PION_MINSIZE int32_t pion_ptr_read_u8(void *p, int64_t byte_off) {
    return (int32_t)((const uint8_t *)p)[byte_off];
}

PION_MINSIZE void pion_ptr_write_u8(void *p, int64_t byte_off, int32_t v) {
    ((uint8_t *)p)[byte_off] = (uint8_t)v;
}

PION_MINSIZE int32_t pion_ptr_read_i32(void *p, int64_t byte_off) {
    int32_t v = 0;
    memcpy(&v, (const char *)p + byte_off, sizeof(v));
    return v;
}

PION_MINSIZE void pion_ptr_write_i32(void *p, int64_t byte_off, int32_t v) {
    memcpy((char *)p + byte_off, &v, sizeof(v));
}

PION_MINSIZE int64_t pion_ptr_read_i64(void *p, int64_t byte_off) {
    int64_t v = 0;
    memcpy(&v, (const char *)p + byte_off, sizeof(v));
    return v;
}

PION_MINSIZE void pion_ptr_write_i64(void *p, int64_t byte_off, int64_t v) {
    memcpy((char *)p + byte_off, &v, sizeof(v));
}

PION_MINSIZE void *pion_cstr_to_str(void *cstr) {
    return pion_str_from_cstr((const char *)cstr, -1);
}

/* ============================================================================
 * 9. TCP Socket & Time Helpers (POSIX / Win32 Winsock2)
 * ============================================================================ */

#ifdef _WIN32

static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;

PION_IO_FN static BOOL CALLBACK pion_wsa_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    WSADATA wsa;
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    return TRUE;
}

PION_IO_FN static void pion_net_init(void) {
    InitOnceExecuteOnce(&g_wsa_once, pion_wsa_init_cb, NULL, NULL);
}

static inline SOCKET pion_to_sock(int32_t fd) {
    return (SOCKET)(uintptr_t)(uint32_t)fd;
}

#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif

PION_IO_FN static SOCKET pion_win_socket_noinherit(int proto) {
    SOCKET s = WSASocketW(AF_INET, SOCK_STREAM, proto, NULL, 0,
                          WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        s = socket(AF_INET, SOCK_STREAM, proto);
        if (s != INVALID_SOCKET) {
            (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
        }
    }
    return s;
}

PION_IO_FN static SOCKET pion_win_accept_noinherit(SOCKET lfd) {
    SOCKET cfd;
    do {
        cfd = accept(lfd, NULL, NULL);
    } while (cfd == INVALID_SOCKET && WSAGetLastError() == WSAEINTR);
    if (cfd != INVALID_SOCKET) {
        (void)SetHandleInformation((HANDLE)cfd, HANDLE_FLAG_INHERIT, 0);
    }
    return cfd;
}

PION_IO_FN static int pion_parse_ipv4_addr(void *host_str, int32_t port, int allow_any,
                                             struct sockaddr_in *addr) {
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t)port);
    PionString *h = (PionString *)host_str;
    const char *hs = (h && h->len > 0) ? h->data : "";
    if (hs[0] == '\0') return allow_any;
    if (strcmp(hs, "localhost") == 0) {
        addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return 1;
    }
    return inet_pton(AF_INET, hs, &addr->sin_addr) == 1;
}

static PION_NOINLINE PION_IO_FN void pion_win_set_nodelay(SOCKET s) {
    int yes = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, (int)sizeof(yes));
}

/* Windows can spuriously return WSAENOBUFS once when an ephemeral port
 * allocation wraps past an occupied port (e.g. 65534); retry once with no
 * wait so genuine exhaustion still surfaces WSAENOBUFS. */
static PION_NOINLINE PION_IO_FN int pion_win_sock_ephem(SOCKET s, const struct sockaddr *addr,
                                                        int len, int flags) {
    /* flags: bit 0 = connect (else bind), bit 1 = ephemeral (retry once on WSAENOBUFS) */
    int retried = 0;
    for (;;) {
        int rc = (flags & 1) ? connect(s, addr, len) : bind(s, addr, len);
        if (rc == 0) return 0;
        int err = WSAGetLastError();
        if ((flags & 1) && err == WSAEINTR) continue;
        if ((flags & 2) && err == WSAENOBUFS && !retried) {
            retried = 1;
            continue;
        }
        return SOCKET_ERROR;
    }
}

static PION_NOINLINE PION_IO_FN int32_t pion_tcp_open_impl(void *host_str, int32_t port, int mode) {
    /* mode: 0 = listen, 1 = listen_reuse, 2 = connect */
    pion_net_init();
    if (port < (mode == 2 ? 1 : 0) || port > 65535) return -1;
    struct sockaddr_in addr;
    if (!pion_parse_ipv4_addr(host_str, port, mode != 2, &addr)) return -1;
    SOCKET s = pion_win_socket_noinherit(0);
    if (s == INVALID_SOCKET) return -1;
    int ok;
    if (mode == 2) {
        ok = (pion_win_sock_ephem(s, (struct sockaddr *)&addr, (int)sizeof(addr), 3) == 0);
    } else {
        int yes = 1;
        (void)setsockopt(s, SOL_SOCKET, mode ? SO_REUSEADDR : SO_EXCLUSIVEADDRUSE,
                         (const char *)&yes, (int)sizeof(yes));
        ok = (pion_win_sock_ephem(s, (struct sockaddr *)&addr, (int)sizeof(addr),
                                  addr.sin_port == 0 ? 2 : 0) == 0 && listen(s, 1024) == 0);
    }
    if (!ok) {
        int werr = WSAGetLastError();
        closesocket(s);
        errno = mode == 2 ? ECONNREFUSED
              : (werr == WSAEADDRINUSE || werr == WSAEACCES) ? EADDRINUSE : EIO;
        WSASetLastError(werr);
        return -1;
    }
    if (mode == 2) pion_win_set_nodelay(s);
    return (int32_t)s;
}

PION_IO_FN int32_t pion_tcp_listen(void *w_ptr, void *host_str, int32_t port) {
    (void)w_ptr;
    return pion_tcp_open_impl(host_str, port, 0);
}

PION_IO_FN int32_t pion_tcp_listen_reuse(void *w_ptr, void *host_str, int32_t port) {
    (void)w_ptr;
    return pion_tcp_open_impl(host_str, port, 1);
}

PION_IO_FN int32_t pion_tcp_local_port(void *w_ptr, int32_t fd) {
    (void)w_ptr;
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    int len = (int)sizeof(addr);
    memset(&addr, 0, sizeof(addr));
    if (getsockname(pion_to_sock(fd), (struct sockaddr *)&addr, &len) != 0) return -1;
    return (int32_t)ntohs(addr.sin_port);
}

PION_IO_FN int32_t pion_tcp_accept(void *w_ptr, int32_t listen_fd) {
    (void)w_ptr;
    if (listen_fd < 0) return -1;
    SOCKET cfd = pion_win_accept_noinherit(pion_to_sock(listen_fd));
    if (cfd == INVALID_SOCKET) return -1;
    pion_win_set_nodelay(cfd);
    return (int32_t)cfd;
}

PION_IO_FN int32_t pion_tcp_connect(void *w_ptr, void *host_str, int32_t port) {
    (void)w_ptr;
    return pion_tcp_open_impl(host_str, port, 2);
}

static PION_NOINLINE PION_IO_FN int pion_sock_recv(int32_t fd, void *buf, int cap) {
    int n;
    do {
        n = recv(pion_to_sock(fd), buf, cap, 0);
    } while (n == SOCKET_ERROR && WSAGetLastError() == WSAEINTR);
    return n;
}

PION_IO_FN int32_t pion_tcp_write(void *w_ptr, int32_t fd, void *data_str) {
    if (fd < 0) return -1;
    PionString *s = (PionString *)data_str;
    if (!s || s->len <= 0) return 0;
    int32_t sent = 0;
    while ((int64_t)sent < s->len) {
        int32_t n = pion_tcp_write_nb(w_ptr, fd, data_str, sent);
        if (n <= 0) return -1;
        sent += n;
    }
    return sent;
}

PION_IO_FN int32_t pion_tcp_shutdown_write(void *w_ptr, int32_t fd) {
    (void)w_ptr;
    return (fd >= 0 && shutdown(pion_to_sock(fd), SD_SEND) == 0) ? 0 : -1;
}

PION_IO_FN void pion_tcp_close(void *w_ptr, int32_t fd) {
    (void)w_ptr;
    if (fd >= 0) closesocket(pion_to_sock(fd));
}

#define PION_IO_AGAIN (-2)
#define PION_EV_READ 1
#define PION_EV_WRITE 2
#define PION_EV_ERR 4
#define PION_POLL_MAX 256
#define PION_WIN_POLL_SLOTS 64

PION_IO_FN static int pion_io_would_block(void) {
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
}

PION_IO_FN static int pion_fd_set_nonblock(int32_t fd, int enable) {
    u_long mode = enable ? 1UL : 0UL;
    return ioctlsocket(pion_to_sock(fd), FIONBIO, &mode) == 0;
}

static PION_NOINLINE PION_IO_FN int32_t pion_net_fail(int err, int32_t ret) {
    WSASetLastError(err);
    return ret;
}

PION_IO_FN int32_t pion_net_last_errno(void *w_ptr) {
    (void)w_ptr;
    return (int32_t)WSAGetLastError();
}

PION_IO_FN int32_t pion_tcp_set_nonblock(void *w_ptr, int32_t fd, int32_t enable) {
    (void)w_ptr;
    if (fd < 0) return pion_net_fail(WSAENOTSOCK, 0);
    return pion_fd_set_nonblock(fd, enable);
}

PION_IO_FN int32_t pion_tcp_accept_nb(void *w_ptr, int32_t listen_fd) {
    int32_t cfd = pion_tcp_accept(w_ptr, listen_fd);
    if (cfd == -1) {
        int e = WSAGetLastError();
        return listen_fd >= 0 && (e == WSAEWOULDBLOCK || e == WSAECONNRESET) ? PION_IO_AGAIN : -1;
    }
    if (!pion_fd_set_nonblock(cfd, 1)) {
        int werr = WSAGetLastError();
        closesocket(pion_to_sock(cfd));
        return pion_net_fail(werr, -1);
    }
    return cfd;
}

PION_IO_FN static int32_t pion_tcp_send_raw(int32_t fd, const char *data, int64_t total_len, int32_t offset) {
    if (fd < 0 || offset < 0) return -1;
    if ((int64_t)offset >= total_len) return 0;
    if (!data) return -1;
    size_t len = (size_t)(total_len - offset);
    if (len > (size_t)INT32_MAX) len = (size_t)INT32_MAX;
    int n;
    do {
        n = send(pion_to_sock(fd), data + offset, (int)len, 0);
    } while (n == SOCKET_ERROR && WSAGetLastError() == WSAEINTR);
    if (n >= 0) return (int32_t)n;
    return pion_io_would_block() ? PION_IO_AGAIN : -1;
}

PION_IO_FN int32_t pion_tcp_write_nb(void *w_ptr, int32_t fd, void *data_str, int32_t offset) {
    (void)w_ptr;
    PionString *s = (PionString *)data_str;
    if (!s) return -1;
    return pion_tcp_send_raw(fd, s->data, s->len, offset);
}

PION_IO_FN int32_t pion_tcp_write_buf_nb(void *w_ptr, int32_t fd, void *buf_ptr, int32_t offset) {
    (void)w_ptr;
    PionStrBuf *sb = (PionStrBuf *)buf_ptr;
    if (!sb) return -1;
    return pion_tcp_send_raw(fd, sb->data, sb->len, offset);
}

typedef struct PionWinPoll {
    int in_use;
    int count;
    WSAPOLLFD fds[PION_POLL_MAX];
} PionWinPoll;

static SRWLOCK g_win_poll_mu = SRWLOCK_INIT;
static PionWinPoll g_win_polls[PION_WIN_POLL_SLOTS];

PION_IO_FN int32_t pion_poll_create(void *w_ptr) {
    (void)w_ptr;
    pion_net_init();
    AcquireSRWLockExclusive(&g_win_poll_mu);
    for (int i = 0; i < PION_WIN_POLL_SLOTS; i++) {
        if (!g_win_polls[i].in_use) {
            g_win_polls[i].in_use = 1;
            g_win_polls[i].count = 0;
            ReleaseSRWLockExclusive(&g_win_poll_mu);
            return (int32_t)i;
        }
    }
    ReleaseSRWLockExclusive(&g_win_poll_mu);
    return pion_net_fail(WSAEMFILE, -1);
}

static PION_NOINLINE PION_IO_FN PionWinPoll *pion_win_poll_lock(int32_t pfd) {
    if (pfd < 0 || pfd >= PION_WIN_POLL_SLOTS) return NULL;
    AcquireSRWLockExclusive(&g_win_poll_mu);
    PionWinPoll *p = &g_win_polls[pfd];
    if (p->in_use) return p;
    ReleaseSRWLockExclusive(&g_win_poll_mu);
    return NULL;
}

PION_IO_FN int32_t pion_poll_ctl(void *w_ptr, int32_t pfd, int32_t op, int32_t fd, int32_t events) {
    (void)w_ptr;
    if (pfd < 0 || pfd >= PION_WIN_POLL_SLOTS || fd < 0) return pion_net_fail(WSAENOTSOCK, 0);
    if (op < 1 || op > 3) return pion_net_fail(WSAEINVAL, 0);
    PionWinPoll *p = pion_win_poll_lock(pfd);
    if (!p) return pion_net_fail(WSAENOTSOCK, 0);
    SOCKET s = pion_to_sock(fd);
    SHORT wev = (SHORT)(((events & PION_EV_READ) ? POLLRDNORM : 0) |
                        ((events & PION_EV_WRITE) ? POLLWRNORM : 0));
    int idx = -1;
    for (int i = 0; i < p->count; i++) {
        if (p->fds[i].fd == s) {
            idx = i;
            break;
        }
    }
    int err = 0;
    if (op == 3) {
        if (idx >= 0) p->fds[idx] = p->fds[--p->count];
    } else if (idx >= 0) {
        p->fds[idx].events = wev;
    } else if (op == 2) {
        err = WSAEINVAL;
    } else if (p->count < PION_POLL_MAX) {
        p->fds[p->count].fd = s;
        p->fds[p->count].events = wev;
        p->fds[p->count].revents = 0;
        p->count++;
    } else {
        err = WSAENOBUFS;
    }
    ReleaseSRWLockExclusive(&g_win_poll_mu);
    return err ? pion_net_fail(err, 0) : 1;
}

PION_IO_FN int32_t pion_poll_wait(void *w_ptr, int32_t pfd, void *out_fds, void *out_events,
                                    int32_t max_events, int32_t timeout_ms) {
    (void)w_ptr;
    pion_arr_clear(out_fds);
    pion_arr_clear(out_events);
    if (pfd < 0 || pfd >= PION_WIN_POLL_SLOTS) return pion_net_fail(WSAENOTSOCK, -1);
    if (!out_fds || !out_events) return pion_net_fail(WSAEINVAL, -1);
    PionWinPoll *p = pion_win_poll_lock(pfd);
    if (!p) return pion_net_fail(WSAENOTSOCK, -1);
    WSAPOLLFD local[PION_POLL_MAX];
    int count = p->count;
    if (count > 0) memcpy(local, p->fds, (size_t)count * sizeof(WSAPOLLFD));
    ReleaseSRWLockExclusive(&g_win_poll_mu);
    if (count == 0) {
        if (timeout_ms > 0) Sleep((DWORD)timeout_ms);
        return 0;
    }
    int n = WSAPoll(local, (ULONG)count, timeout_ms < 0 ? -1 : (int)timeout_ms);
    if (n <= 0) return n == 0 ? 0 : -1;
    int cap = max_events <= 0 || max_events > PION_POLL_MAX ? PION_POLL_MAX : (int)max_events;
    int m = 0;
    for (int i = 0; i < count && m < cap; i++) {
        SHORT r = local[i].revents;
        if (r == 0) continue;
        int mask = 0;
        if (r & (POLLRDNORM | POLLIN)) mask |= PION_EV_READ;
        if (r & (POLLWRNORM | POLLOUT)) mask |= PION_EV_WRITE;
        if (r & (POLLERR | POLLHUP | POLLNVAL)) mask |= PION_EV_ERR;
        if (r & POLLHUP) mask |= PION_EV_READ;
        pion_arr_push(out_fds, (int64_t)(int32_t)local[i].fd);
        pion_arr_push(out_events, (int64_t)mask);
        m++;
    }
    return (int32_t)m;
}

PION_IO_FN void pion_poll_close(void *w_ptr, int32_t pfd) {
    (void)w_ptr;
    PionWinPoll *p = pion_win_poll_lock(pfd);
    if (!p) return;
    p->in_use = 0;
    p->count = 0;
    ReleaseSRWLockExclusive(&g_win_poll_mu);
}

PION_IO_FN int64_t pion_poll_wakeup_open(void *w_ptr) {
    (void)w_ptr;
    pion_net_init();
    SOCKET lfd = pion_win_socket_noinherit(IPPROTO_TCP);
    if (lfd == INVALID_SOCKET) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int slen = (int)sizeof(addr);
    if (pion_win_sock_ephem(lfd, (struct sockaddr *)&addr, slen, 2) != 0 ||
        listen(lfd, 1) != 0 ||
        getsockname(lfd, (struct sockaddr *)&addr, &slen) != 0) {
        closesocket(lfd);
        return -1;
    }
    SOCKET wfd = pion_win_socket_noinherit(IPPROTO_TCP);
    if (wfd == INVALID_SOCKET ||
        pion_win_sock_ephem(wfd, (struct sockaddr *)&addr, slen, 3) != 0) {
        if (wfd != INVALID_SOCKET) closesocket(wfd);
        closesocket(lfd);
        return -1;
    }
    SOCKET rfd = pion_win_accept_noinherit(lfd);
    closesocket(lfd);
    struct sockaddr_in wlocal, rpeer;
    int wlen = (int)sizeof(wlocal), rlen = (int)sizeof(rpeer);
    _Static_assert(offsetof(struct sockaddr_in, sin_family) == 0 &&
                   offsetof(struct sockaddr_in, sin_port) == 2 &&
                   offsetof(struct sockaddr_in, sin_addr) == 4 &&
                   sizeof(wlocal.sin_addr) == 4, "Windows sockaddr_in layout");
    if (rfd == INVALID_SOCKET || (uint64_t)rfd > 0x7FFFFFFFULL || (uint64_t)wfd > 0x7FFFFFFFULL ||
        getsockname(wfd, (struct sockaddr *)&wlocal, &wlen) != 0 ||
        getpeername(rfd, (struct sockaddr *)&rpeer, &rlen) != 0 ||
        wlocal.sin_family != AF_INET || memcmp(&wlocal, &rpeer, 8) != 0) {
        if (rfd != INVALID_SOCKET) closesocket(rfd);
        closesocket(wfd);
        return -1;
    }
    pion_win_set_nodelay(rfd);
    pion_win_set_nodelay(wfd);
    if (!pion_fd_set_nonblock((int32_t)rfd, 1) || !pion_fd_set_nonblock((int32_t)wfd, 1)) {
        closesocket(rfd);
        closesocket(wfd);
        return -1;
    }
    return ((int64_t)(uint32_t)rfd << 32) | (int64_t)(uint32_t)wfd;
}

PION_IO_FN int32_t pion_poll_wakeup_signal(void *w_ptr, int32_t write_fd) {
    (void)w_ptr;
    if (write_fd < 0) return 0;
    char b = 1;
    int32_t rc = pion_tcp_send_raw(write_fd, &b, 1, 0);
    return rc == 1 || rc == PION_IO_AGAIN;
}

PION_IO_FN int32_t pion_poll_wakeup_drain(void *w_ptr, int32_t read_fd) {
    (void)w_ptr;
    if (read_fd < 0) return -1;
    char buf[256];
    int64_t total = 0;
    for (;;) {
        int n = pion_sock_recv(read_fd, buf, (int)sizeof(buf));
        if (n > 0) {
            total += n;
            if (n < (int)sizeof(buf)) break;
        } else {
            if (n < 0 && !pion_io_would_block() && total == 0) return -1;
            break;
        }
    }
    return total > INT32_MAX ? INT32_MAX : (int32_t)total;
}

PION_IO_FN void pion_poll_wakeup_close(void *w_ptr, int32_t read_fd, int32_t write_fd) {
    (void)w_ptr;
    if (read_fd >= 0) closesocket(pion_to_sock(read_fd));
    if (write_fd >= 0 && write_fd != read_fd) closesocket(pion_to_sock(write_fd));
}

PION_IO_FN void pion_sleep_ms(void *w_ptr, int32_t ms) {
    (void)w_ptr;
    if (ms <= 0) return;
    pion_slab_idle();
    Sleep((DWORD)ms);
}

#else

static pthread_once_t g_sigpipe_once = PTHREAD_ONCE_INIT;

PION_IO_FN static void pion_ignore_sigpipe_init(void) {
    (void)signal(SIGPIPE, SIG_IGN);
}

static PION_IO_FN int pion_parse_ipv4_addr(void *host_str, int32_t port, int allow_any,
                                         struct sockaddr_in *addr) {
    memset(addr, 0, sizeof(*addr));
#ifdef __APPLE__
    addr->sin_len = (uint8_t)sizeof(*addr);
#endif
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t)port);
    PionString *h = (PionString *)host_str;
    if (!h || h->len <= 0 || h->data[0] == '\0') return allow_any;
    if (h->len == 9 && memcmp(h->data, "localhost", 9) == 0) {
        addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return 1;
    }
    return inet_pton(AF_INET, h->data, &addr->sin_addr) == 1;
}

static PION_NOINLINE PION_IO_FN void pion_tcp_set_conn_opts(int fd) {
    int yes = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, (socklen_t)sizeof(yes));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, (socklen_t)sizeof(yes));
#endif
}

static PION_NOINLINE PION_IO_FN int32_t pion_tcp_open_impl(void *host_str, int32_t port, int mode) {
    /* mode: 0 = listen, 1 = listen_reuse, 2 = connect */
    pthread_once(&g_sigpipe_once, pion_ignore_sigpipe_init);
    if (port < (mode == 2 ? 1 : 0) || port > 65535) return -1;
    struct sockaddr_in addr;
    if (!pion_parse_ipv4_addr(host_str, port, mode != 2, &addr)) return -1;
#ifdef SOCK_CLOEXEC
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    PION_SPAWN_LOCK();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) pion_set_cloexec(fd);
    PION_SPAWN_UNLOCK();
#endif
    if (fd < 0) return -1;
    int ok;
    if (mode == 2) {
        int rc;
        do {
            rc = connect(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr));
        } while (pion_eintr(rc));
        ok = (rc == 0);
    } else {
        int yes = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, (socklen_t)sizeof(yes));
#ifdef SO_REUSEPORT
        if (mode == 1) (void)setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, (socklen_t)sizeof(yes));
#endif
        ok = (bind(fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) == 0 && listen(fd, 1024) == 0);
    }
    if (!ok) {
        int saved = pion_errno();
        pion_close(fd);
        errno = saved;
        return -1;
    }
    if (mode == 2) pion_tcp_set_conn_opts(fd);
    return (int32_t)fd;
}

PION_IO_FN int32_t pion_tcp_listen(void *w_ptr, void *host_str, int32_t port) {
    (void)w_ptr;
    return pion_tcp_open_impl(host_str, port, 0);
}

PION_IO_FN int32_t pion_tcp_listen_reuse(void *w_ptr, void *host_str, int32_t port) {
    (void)w_ptr;
    return pion_tcp_open_impl(host_str, port, 1);
}

PION_IO_FN int32_t pion_tcp_local_port(void *w_ptr, int32_t fd) {
    (void)w_ptr;
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    socklen_t len = (socklen_t)sizeof(addr);
    memset(&addr, 0, sizeof(addr));
    if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0) return -1;
    return (int32_t)ntohs(addr.sin_port);
}

PION_IO_FN int32_t pion_tcp_accept(void *w_ptr, int32_t listen_fd) {
    (void)w_ptr;
    if (listen_fd < 0) return -1;
    int cfd;
    do {
#if defined(__linux__) && defined(SOCK_CLOEXEC)
        cfd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
#else
        cfd = accept(listen_fd, NULL, NULL);
#endif
    } while (pion_eintr(cfd));
    if (cfd < 0) return -1;
#if !(defined(__linux__) && defined(SOCK_CLOEXEC))
    pion_set_cloexec(cfd);
#endif
    pion_tcp_set_conn_opts(cfd);
    return (int32_t)cfd;
}

PION_IO_FN int32_t pion_tcp_connect(void *w_ptr, void *host_str, int32_t port) {
    (void)w_ptr;
    return pion_tcp_open_impl(host_str, port, 2);
}

static PION_IO_FN ssize_t pion_sock_recv(int fd, void *buf, size_t cap) {
    ssize_t n;
    do {
        n = recv(fd, buf, cap, 0);
    } while (pion_eintr(n));
    return n;
}

PION_IO_FN int32_t pion_tcp_write(void *w_ptr, int32_t fd, void *data_str) {
    if (fd < 0) return -1;
    PionString *s = (PionString *)data_str;
    if (!s || s->len <= 0) return 0;
    int32_t sent = 0;
    while ((int64_t)sent < s->len) {
        int32_t n = pion_tcp_write_nb(w_ptr, fd, data_str, sent);
        if (n <= 0) return -1;
        sent += n;
    }
    return sent;
}

PION_IO_FN int32_t pion_tcp_shutdown_write(void *w_ptr, int32_t fd) {
    (void)w_ptr;
    return (fd >= 0 && shutdown(fd, SHUT_WR) == 0) ? 0 : -1;
}

PION_IO_FN void pion_tcp_close(void *w_ptr, int32_t fd) {
    (void)w_ptr;
    if (fd >= 0) pion_close(fd);
}

/* ============================================================================
 * 10. Non-blocking sockets & kqueue/epoll readiness polling (level-triggered)
 * ============================================================================ */

#define PION_IO_AGAIN (-2)
#define PION_EV_READ 1
#define PION_EV_WRITE 2
#define PION_EV_ERR 4
#define PION_POLL_MAX 256

PION_IO_FN static int pion_io_would_block(void) {
    int e = pion_errno();
    return e == EAGAIN || e == EWOULDBLOCK;
}

static PION_NOINLINE PION_IO_FN int pion_fd_set_nonblock(int fd, int enable) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return 0;
    int nfl = enable ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return nfl == fl || fcntl(fd, F_SETFL, nfl) == 0;
}

static PION_NOINLINE PION_IO_FN int32_t pion_net_fail(int err, int32_t ret) {
    errno = err;
    return ret;
}

PION_IO_FN int32_t pion_net_last_errno(void *w_ptr) {
    (void)w_ptr;
    return (int32_t)pion_errno();
}

PION_IO_FN int32_t pion_tcp_set_nonblock(void *w_ptr, int32_t fd, int32_t enable) {
    (void)w_ptr;
    if (fd < 0) return pion_net_fail(EBADF, 0);
    return pion_fd_set_nonblock(fd, enable);
}

PION_IO_FN int32_t pion_tcp_accept_nb(void *w_ptr, int32_t listen_fd) {
    int cfd = (int)pion_tcp_accept(w_ptr, listen_fd);
    if (cfd < 0) return listen_fd >= 0 && (pion_io_would_block() || errno == ECONNABORTED) ? PION_IO_AGAIN : -1;
    if (!pion_fd_set_nonblock(cfd, 1)) {
        pion_close(cfd);
        return -1;
    }
    return (int32_t)cfd;
}

PION_IO_FN static int32_t pion_tcp_send_raw(int32_t fd, const char *data, int64_t total_len, int32_t offset) {
    if (fd < 0 || offset < 0) return -1;
    if ((int64_t)offset >= total_len) return 0;
    if (!data) return -1;
    size_t len = (size_t)(total_len - offset);
    if (len > (size_t)INT32_MAX) len = (size_t)INT32_MAX;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    ssize_t n;
    do {
        n = send(fd, data + offset, len, flags);
    } while (pion_eintr(n));
    if (n >= 0) return (int32_t)n;
    return pion_io_would_block() ? PION_IO_AGAIN : -1;
}

/* One send of data[offset..]: partial writes resume from a new offset, no slicing. */
PION_IO_FN int32_t pion_tcp_write_nb(void *w_ptr, int32_t fd, void *data_str, int32_t offset) {
    (void)w_ptr;
    PionString *s = (PionString *)data_str;
    if (!s) return -1;
    return pion_tcp_send_raw(fd, s->data, s->len, offset);
}

/* Zero-copy send from StringBuilder / Bytes / ImmBytes (shared { len, cap, data } layout). */
PION_IO_FN int32_t pion_tcp_write_buf_nb(void *w_ptr, int32_t fd, void *buf_ptr, int32_t offset) {
    (void)w_ptr;
    PionStrBuf *sb = (PionStrBuf *)buf_ptr;
    if (!sb) return -1;
    return pion_tcp_send_raw(fd, sb->data, sb->len, offset);
}

PION_IO_FN int32_t pion_poll_create(void *w_ptr) {
    (void)w_ptr;
#if defined(__APPLE__)
    /* macOS kqueue() creates the descriptor with FD_CLOEXEC | FD_CLOFORK set. */
    int pfd = kqueue();
    return pfd >= 0 ? (int32_t)pfd : -1;
#elif defined(__linux__)
    return epoll_create1(EPOLL_CLOEXEC);
#else
    errno = ENOSYS;
    return -1;
#endif
}

/* op: 1 ADD, 2 MOD, 3 DEL; events: 1 READ | 2 WRITE. Level-triggered on both
 * backends. kqueue registers both filters on ADD/MOD (enabled or disabled), so a
 * MOD never deletes a filter that was not registered. */
PION_IO_FN int32_t pion_poll_ctl(void *w_ptr, int32_t pfd, int32_t op, int32_t fd, int32_t events) {
    (void)w_ptr;
    if (pfd < 0 || fd < 0) return pion_net_fail(EBADF, 0);
    if (op < 1 || op > 3) return pion_net_fail(EINVAL, 0);
#if defined(__APPLE__)
    struct kevent ch[2];
    for (int i = 0; i < 2; i++) {
        _Static_assert(EVFILT_WRITE == EVFILT_READ - 1 && PION_EV_READ == 1 && PION_EV_WRITE == 2,
                       "bit i of events is filter EVFILT_READ - i");
        int fl = op == 3 ? EV_DELETE : EV_ADD | (((events >> i) & 1) ? EV_ENABLE : EV_DISABLE);
        EV_SET(&ch[i], (uintptr_t)fd, (int16_t)(EVFILT_READ - i), (uint16_t)(fl | EV_RECEIPT), 0, 0, NULL);
    }
    int n;
    do {
        n = kevent(pfd, ch, 2, ch, 2, NULL);
    } while (pion_eintr(n));
    if (n < 0) return 0;
    for (int i = 0; i < n; i++) {
        if ((ch[i].flags & EV_ERROR) && ch[i].data != 0 &&
            !(op == 3 && ch[i].data == ENOENT)) {
            errno = (int)ch[i].data;
            return 0;
        }
    }
    return 1;
#elif defined(__linux__)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = ((events & PION_EV_READ) ? EPOLLIN : 0u) | ((events & PION_EV_WRITE) ? EPOLLOUT : 0u);
    ev.data.fd = fd;
    int eop = op == 1 ? EPOLL_CTL_ADD : (op == 2 ? EPOLL_CTL_MOD : EPOLL_CTL_DEL);
    return epoll_ctl(pfd, eop, fd, &ev) == 0;
#else
    (void)events;
    errno = ENOSYS;
    return 0;
#endif
}

/* Fills out_fds/out_events (cleared first) with one entry per ready fd, its mask
 * 1 READ | 2 WRITE | 4 ERR/HUP/EOF; kqueue's per-filter events are merged by fd. */
PION_IO_FN int32_t pion_poll_wait(void *w_ptr, int32_t pfd, void *out_fds, void *out_events,
                                    int32_t max_events, int32_t timeout_ms) {
    (void)w_ptr;
    pion_arr_clear(out_fds);
    pion_arr_clear(out_events);
    if (pfd < 0 || !out_fds || !out_events) {
        pion_net_fail(pfd < 0 ? EBADF : EINVAL, -1);
        return -1;
    }
    int cap = max_events <= 0 || max_events > PION_POLL_MAX ? PION_POLL_MAX : (int)max_events;
#if defined(__APPLE__)
    struct kevent evs[PION_POLL_MAX];
    struct timespec ts;
    ts.tv_sec = (time_t)(timeout_ms / 1000);
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
    int n;
    do {
        n = kevent(pfd, NULL, 0, evs, cap, timeout_ms < 0 ? NULL : &ts);
    } while (pion_eintr(n));
    if (n < 0) return -1;
    int64_t m = 0;
    /* Aliased outputs interleave fd and mask. Either array may use compact slots. */
    int step = out_fds == out_events ? 2 : 1;
    for (int i = 0; i < n; i++) {
        int64_t fd = (int64_t)(int)evs[i].ident;
        int64_t mask = evs[i].filter == EVFILT_READ ? PION_EV_READ : PION_EV_WRITE;
        if (evs[i].flags & (EV_EOF | EV_ERROR)) mask |= PION_EV_ERR;
        int64_t j = 0;
        while (j < m && pion_arr_get(out_fds, j * step) != fd) j++;
        if (j == m) {
            pion_arr_push(out_fds, fd);
            pion_arr_push(out_events, mask);
            m++;
        } else {
            int64_t ei = j * step + (step - 1);
            pion_arr_set(out_events, ei, pion_arr_get(out_events, ei) | mask);
        }
    }
    return (int32_t)m;
#elif defined(__linux__)
    struct epoll_event evs[PION_POLL_MAX];
    int n;
    do {
        n = epoll_wait(pfd, evs, cap, timeout_ms);
    } while (pion_eintr(n));
    for (int i = 0; i < n; i++) {
        uint32_t e = evs[i].events;
        int mask = ((e & EPOLLIN) ? PION_EV_READ : 0) | ((e & EPOLLOUT) ? PION_EV_WRITE : 0) |
                   ((e & (EPOLLERR | EPOLLHUP)) ? PION_EV_ERR : 0);
        pion_arr_push(out_fds, (int64_t)evs[i].data.fd);
        pion_arr_push(out_events, (int64_t)mask);
    }
    return (int32_t)n;
#else
    (void)cap;
    (void)timeout_ms;
    errno = ENOSYS;
    return -1;
#endif
}

PION_IO_FN void pion_poll_close(void *w_ptr, int32_t pfd) {
    pion_tcp_close(w_ptr, pfd);
}

#if defined(__linux__)
#include <sys/eventfd.h>
#endif

PION_IO_FN int64_t pion_poll_wakeup_open(void *w_ptr) {
    (void)w_ptr;
#if defined(__linux__)
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return -1;
    return ((int64_t)(uint32_t)fd << 32) | (int64_t)(uint32_t)fd;
#else
    /* macOS kqueue registers both EVFILT_READ and EVFILT_WRITE in pion_poll_ctl;
     * AF_UNIX socketpair accepts both filters (unlike a pipe read end). */
    int fds[2];
    PION_SPAWN_LOCK();
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
    if (rc == 0) {
        pion_set_cloexec(fds[0]);
        pion_set_cloexec(fds[1]);
    }
    PION_SPAWN_UNLOCK();
    if (rc < 0) return -1;
    for (int i = 0; i < 2; i++) {
#ifdef SO_NOSIGPIPE
        int yes = 1;
        (void)setsockopt(fds[i], SOL_SOCKET, SO_NOSIGPIPE, &yes, (socklen_t)sizeof(yes));
#endif
        if (!pion_fd_set_nonblock(fds[i], 1)) {
            pion_close(fds[0]);
            pion_close(fds[1]);
            return -1;
        }
    }
    return ((int64_t)(uint32_t)fds[0] << 32) | (int64_t)(uint32_t)fds[1];
#endif
}

PION_IO_FN int32_t pion_poll_wakeup_signal(void *w_ptr, int32_t write_fd) {
    (void)w_ptr;
    if (write_fd < 0) return 0;
#if defined(__linux__)
    uint64_t one = 1;
    ssize_t n;
    do {
        n = write(write_fd, &one, sizeof(one));
    } while (pion_eintr(n));
    return n == (ssize_t)sizeof(one) || (n < 0 && pion_io_would_block());
#else
    char b = 1;
    int32_t rc = pion_tcp_send_raw(write_fd, &b, 1, 0);
    return rc == 1 || rc == PION_IO_AGAIN;
#endif
}

PION_IO_FN int32_t pion_poll_wakeup_drain(void *w_ptr, int32_t read_fd) {
    (void)w_ptr;
    if (read_fd < 0) return -1;
#if defined(__linux__)
    uint64_t val = 0;
    ssize_t n;
    do {
        n = read(read_fd, &val, sizeof(val));
    } while (pion_eintr(n));
    if (n == (ssize_t)sizeof(val)) return val > (uint64_t)INT32_MAX ? INT32_MAX : (int32_t)val;
    return (n < 0 && pion_io_would_block()) ? 0 : -1;
#else
    char buf[256];
    int64_t total = 0;
    for (;;) {
        ssize_t n = pion_sock_recv(read_fd, buf, sizeof(buf));
        if (n > 0) {
            total += n;
            if ((size_t)n < sizeof(buf)) break;
        } else {
            if (n < 0 && !pion_io_would_block() && total == 0) return -1;
            break;
        }
    }
    return total > INT32_MAX ? INT32_MAX : (int32_t)total;
#endif
}

PION_IO_FN void pion_poll_wakeup_close(void *w_ptr, int32_t read_fd, int32_t write_fd) {
    (void)w_ptr;
    if (read_fd >= 0) pion_close(read_fd);
    if (write_fd >= 0 && write_fd != read_fd) pion_close(write_fd);
}

PION_IO_FN void pion_sleep_ms(void *w_ptr, int32_t ms) {
    (void)w_ptr;
    if (ms <= 0) return;
    pion_slab_idle();
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000);
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    struct timespec rem;
    while (pion_eintr(nanosleep(&req, &rem))) {
        req = rem;
    }
}

#endif /* _WIN32 */

PION_IO_FN void *pion_tcp_read(void *w_ptr, int32_t fd, int32_t max_bytes) {
    (void)w_ptr;
    if (fd < 0) return pion_empty_str();
    size_t cap = max_bytes <= 0 ? 4096u : (size_t)max_bytes;
    if (cap > (size_t)(4 * 1024 * 1024)) cap = (size_t)(4 * 1024 * 1024);
    char stack_buf[16384]; /* A malloc per read costs 3 % on a 64-byte message. */
    char *buf = cap <= sizeof(stack_buf) ? stack_buf : (char *)PION_RT_MALLOC(cap);
    if (!buf) return pion_empty_str();
    int32_t n = (int32_t)pion_sock_recv(fd, buf, (int)cap);
    void *out = pion_str_from_cstr(buf, n > 0 ? n : 0);
    if (buf != stack_buf) pion_rt_free(buf);
    return out;
}

/* One recv into a 16 KB stack buffer, then appends exactly the bytes read (an
 * idle connection's StringBuilder never grows to the read window). */
PION_IO_FN int32_t pion_tcp_read_nb(void *w_ptr, int32_t fd, void *sb_ptr, int32_t max_bytes) {
    (void)w_ptr;
    PionStrBuf *sb = (PionStrBuf *)sb_ptr;
    if (fd < 0 || !sb) return -1;
    char buf[16384];
    int cap = max_bytes <= 0 || max_bytes > (int32_t)sizeof(buf) ? (int)sizeof(buf) : (int)max_bytes;
    int32_t n = (int32_t)pion_sock_recv(fd, buf, cap);
    if (n > 0) pion_strbuf_append_raw(sb, buf, n);
    if (n >= 0) return n;
    return pion_io_would_block() ? PION_IO_AGAIN : -1;
}

#undef PION_IO_FN

#endif /* !PION_RT_CORE_ONLY */

#if defined(__clang__)
#pragma clang attribute pop
#endif

/* The `pion_math_*` wrappers, the runtime's only libm users, live in
 * pion_math.c: libpionrt.a archives them as their own member pion_math.o, so a
 * program that never calls one links no libm (no ELF `DT_NEEDED libm.so.6`).
 * A runtime built as one object (pionc's MSVC runtime object) defines
 * PION_RT_WITH_MATH to compile them in here instead. */
#if defined(PION_RT_WITH_MATH) && !defined(PION_RT_IO_ONLY)
#include "pion_math.c"
#endif
#if defined(PION_RT_WITH_BUDGET_STUB) && !defined(PION_RT_IO_ONLY)
#include "pion_budget_stub.c"
#endif
