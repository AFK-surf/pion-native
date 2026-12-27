/* Metal backend of the GPU bridge (macOS, iOS): the system default MTLDevice, one command
 * queue per device, offscreen render targets in private storage.
 *
 * Conventions match the GLES backend exactly: color targets are MTLPixelFormatRGBA8Unorm (never
 * BGRA) / RGBA8Unorm_sRGB / RG16Float / RGBA16Float, depth is Depth32Float, framebuffer row 0
 * is the top of the image (Metal's own viewport origin), viewport and scissor rectangles are
 * passed as they are, and `front_face` is the winding in clip space. Vertex data is always
 * bound at buffer index 16 (`PG_VERTEX_BUFFER_INDEX`), so the uniform slots 0..15 a shader
 * compiler assigns (`[[buffer(0..15)]]`) never collide with it; uniform buffers, textures and
 * samplers are bound to both stages at their slot.
 *
 * Every pass, upload and readback is committed and waited for before the call returns, so the
 * CPU never writes a buffer the GPU is still reading and no object is released while in use.
 * Backend objects are Objective-C objects handed to the core as retained `void *`
 * (`__bridge_retained`), released by the matching `*_free`.
 *
 * Each device caches compiled MSL libraries by source (bounded, least recently used out), so
 * pipelines that differ only in fixed-function state compile their source once.
 * `pgb_pipelines_new` compiles a batch's uncached unique sources, then its pipeline states, on
 * the global concurrent queue (`dispatch_apply`): `MTLDevice` creation methods are thread-safe,
 * and each worker writes only its own result slot; the cache itself is only touched by the
 * calling thread, which holds the device lock. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <TargetConditionals.h>

#include "pion_gpu_backend.h"
#include "pion_gpu_host.h"

#include <dispatch/dispatch.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if !__has_feature(objc_arc)
#error "pion_gpu_metal.m must be compiled with -fobjc-arc"
#endif

#define PG_VERTEX_BUFFER_INDEX 16 /* stream k at 16 + k */
_Static_assert(PG_VERTEX_BUFFER_INDEX + PION_GPU_MAX_VERTEX_BUFFERS <= 31,
               "vertex buffer streams must fit Metal's 31 buffer slots");

/* Library cache bounds: entries and source bytes. */
#define PG_LIB_CACHE_MAX 256
#define PG_LIB_CACHE_MAX_BYTES ((size_t)64 << 20)

@interface PGLibEntry : NSObject {
 @public
  id<MTLLibrary> lib;
  NSString *key;
  size_t bytes;
}
@end
@implementation PGLibEntry
@end

@interface PGDevice : NSObject {
 @public
  id<MTLDevice> dev;
#ifndef PION_GPU_HOST_ONLY
  id<MTLCommandQueue> queue;
#endif
  /* MSL source -> library; `lib_order` least recently used first. All three under `lib_lock`,
   * which is a leaf: held only for the look-up or insertion, never while compiling. The device
   * thread and the threads running pipeline jobs share this cache. */
  os_unfair_lock lib_lock;
  NSMutableDictionary<NSString *, PGLibEntry *> *libs;
  NSMutableArray<PGLibEntry *> *lib_order;
  size_t lib_bytes;
  /* Persistent on-disk MTLBinaryArchive cache: `ro_archive`, `rw_archive`, and `archive_path` are
   * initialized once at device creation and never reassigned (`ro_archive` is read lock-free in
   * `build_pipeline`); `archive_lock` (leaf, never nested with `lib_lock`) serializes mutations
   * and serialization of `rw_archive` along with `archive_dirty`. Concurrent flushes from separate
   * devices use process-unique staging paths (`g_archive_tmp_seq`) and publish best-effort
   * last-writer-wins via atomic `rename`. */
  os_unfair_lock archive_lock;
  id ro_archive;
  id rw_archive;
  NSString *archive_path;
  BOOL archive_dirty;
  BOOL adopted;
}
@end
@implementation PGDevice
@end

/* Process-wide unique sequence for atomic archive temp files so multiple PGDevices in the
 * same process never contend on the same staging filename. */
static _Atomic unsigned long long g_archive_tmp_seq;

#ifdef PION_GPU_TESTING
/* Test hooks (C suite only): library compiles so far, and a smaller cache to reach eviction. */
static _Atomic long long g_test_msl_compiles;
static _Atomic long long g_test_archive_hits;
static _Atomic long long g_test_archive_flushes;
typedef void (*pg_test_flush_hook_fn)(const char *);
static _Atomic(pg_test_flush_hook_fn) g_test_flush_hook;
static _Atomic int g_test_cache_max = PG_LIB_CACHE_MAX;
static _Atomic int g_test_fail_index_copy;
static _Atomic int g_test_force_dev_mismatch;
static _Atomic int g_test_last_color_load;
static _Atomic int g_test_last_depth_load;
long long pion_gpu_test_msl_compiles(void) { return atomic_load(&g_test_msl_compiles); }
long long pion_gpu_test_metal_archive_hits(void) { return atomic_load(&g_test_archive_hits); }
long long pion_gpu_test_metal_archive_flushes(void) { return atomic_load(&g_test_archive_flushes); }
void pion_gpu_test_set_metal_flush_hook(void (*fn)(const char *)) {
  atomic_store(&g_test_flush_hook, fn);
}
int pion_gpu_test_metal_archive_supported(void) {
  if (@available(macOS 13.0, iOS 16.0, *)) {
    return 1;
  }
  return 0;
}
#ifndef PION_GPU_HOST_ONLY
int64_t pion_gpu_test_metal_adopt(char **err) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    pion_gpu_host_device host = {sizeof host, PION_GPU_HOST_METAL, (__bridge void *)dev, NULL};
    return pion_gpu_device_adopt(&host, err);
  }
}
#endif
void pion_gpu_test_set_lib_cache_max(int n) {
  atomic_store(&g_test_cache_max, n > 0 && n <= PG_LIB_CACHE_MAX ? n : PG_LIB_CACHE_MAX);
}
void pion_gpu_test_fail_next_index_copy(void) { atomic_store(&g_test_fail_index_copy, 1); }
void pion_gpu_test_force_device_mismatch(void) { atomic_store(&g_test_force_dev_mismatch, 1); }
void pion_gpu_test_last_load_actions(int *color_load, int *depth_load) {
  if (color_load) {
    *color_load = atomic_load(&g_test_last_color_load);
  }
  if (depth_load) {
    *depth_load = atomic_load(&g_test_last_depth_load);
  }
}
#define PG_CACHE_MAX ((NSUInteger)atomic_load(&g_test_cache_max))
#define PG_COUNT_COMPILE() ((void)atomic_fetch_add(&g_test_msl_compiles, 1))
#define PG_COUNT_ARCHIVE_HIT() ((void)atomic_fetch_add(&g_test_archive_hits, 1))
#define PG_COUNT_ARCHIVE_FLUSH() ((void)atomic_fetch_add(&g_test_archive_flushes, 1))
#define PG_ON_ARCHIVE_STAGED(tmp_cstr)               \
  do {                                               \
    pg_test_flush_hook_fn fn = atomic_load(&g_test_flush_hook); \
    if (fn) {                                        \
      fn(tmp_cstr);                                  \
    }                                                \
  } while (0)
#define PG_TAKE_FAIL_INDEX_COPY() (atomic_exchange(&g_test_fail_index_copy, 0) != 0)
#define PG_TAKE_FORCE_DEV_MISMATCH() (atomic_exchange(&g_test_force_dev_mismatch, 0) != 0)
#define PG_RECORD_LOAD_ACTIONS(c_has, c_clear, d_has, d_clear)               \
  do {                                                                       \
    atomic_store(&g_test_last_color_load, (c_has) ? ((c_clear) ? 2 : 1) : 0); \
    atomic_store(&g_test_last_depth_load, (d_has) ? ((d_clear) ? 2 : 1) : 0); \
  } while (0)
#else
#define PG_CACHE_MAX ((NSUInteger)PG_LIB_CACHE_MAX)
#define PG_COUNT_COMPILE() ((void)0)
#define PG_COUNT_ARCHIVE_HIT() ((void)0)
#define PG_COUNT_ARCHIVE_FLUSH() ((void)0)
#define PG_ON_ARCHIVE_STAGED(tmp_cstr) ((void)0)
#define PG_TAKE_FAIL_INDEX_COPY() (0)
#define PG_TAKE_FORCE_DEV_MISMATCH() (0)
#define PG_RECORD_LOAD_ACTIONS(c_has, c_clear, d_has, d_clear) ((void)0)
#endif

@interface PGBuffer : NSObject {
 @public
  id<MTLBuffer> buf;
  size_t len;
  BOOL dirty_inflight;
}
@end
@implementation PGBuffer
@end

@interface PGTexture : NSObject {
 @public
  id<MTLTexture> tex;
}
@end
@implementation PGTexture
@end

@interface PGSampler : NSObject {
 @public
  id<MTLSamplerState> state;
}
@end
@implementation PGSampler
@end

@interface PGRenderTarget : NSObject {
 @public
  PGTexture *color; /* single-sample, sampleable; the resolve target when multisampled; nil
                       for a depth-only target */
  id<MTLTexture> msaa;
  id<MTLTexture> depth;
  PGTexture *dtex;  /* sampleable depth: `depth` itself (1 sample) or its resolve target (4) */
  int w, h, samples;
  BOOL color_uninit;
  BOOL depth_uninit;
}
@end
@implementation PGRenderTarget
@end

@interface PGPipeline : NSObject {
 @public
  id<MTLRenderPipelineState> pso;
  id<MTLDepthStencilState> dss;
  MTLPrimitiveType prim;
  MTLCullMode cull;
  MTLWinding winding;
  float bias, slope; /* depth bias (polygon offset units / factor), 0 when off */
}
@end
@implementation PGPipeline
@end

const char *pgb_backend_name(void) { return "metal"; }

static void set_err_ns(char **err, const char *what, NSError *e) {
  if (!err || *err) {
    return;
  }
  NSString *s = [NSString stringWithFormat:@"%s: %@", what, e ? e.localizedDescription : @"unknown error"];
  pgb_set_err(err, s.UTF8String);
}

static MTLPixelFormat color_format(int fmt) {
  switch (fmt) {
    case PION_GPU_FMT_RGBA8_UNORM_SRGB:
      return MTLPixelFormatRGBA8Unorm_sRGB;
    case PION_GPU_FMT_RG16_FLOAT:
      return MTLPixelFormatRG16Float;
    case PION_GPU_FMT_RGBA16_FLOAT:
      return MTLPixelFormatRGBA16Float;
    case PION_GPU_FMT_RGBA32_FLOAT:
      return MTLPixelFormatRGBA32Float;
    case PION_GPU_FMT_BGRA8_UNORM:
      return MTLPixelFormatBGRA8Unorm;
    default:
      return MTLPixelFormatRGBA8Unorm;
  }
}

static int texel_size(int fmt) {
  return fmt == PION_GPU_FMT_RGBA32_FLOAT ? 16 : fmt == PION_GPU_FMT_RGBA16_FLOAT ? 8 : 4;
}

static MTLCompareFunction compare_fn(int c) {
  switch (c) {
    case PION_GPU_CMP_NEVER:
      return MTLCompareFunctionNever;
    case PION_GPU_CMP_LESS:
      return MTLCompareFunctionLess;
    case PION_GPU_CMP_EQUAL:
      return MTLCompareFunctionEqual;
    case PION_GPU_CMP_LEQUAL:
      return MTLCompareFunctionLessEqual;
    case PION_GPU_CMP_GREATER:
      return MTLCompareFunctionGreater;
    case PION_GPU_CMP_NOTEQUAL:
      return MTLCompareFunctionNotEqual;
    case PION_GPU_CMP_GEQUAL:
      return MTLCompareFunctionGreaterEqual;
    default:
      return MTLCompareFunctionAlways;
  }
}

#ifndef PION_GPU_HOST_ONLY
/* Submits and waits; a failed command buffer is a lost device. */
static int finish(id<MTLCommandBuffer> cb, char **err) {
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status == MTLCommandBufferStatusError) {
    set_err_ns(err, "command buffer failed", cb.error);
    return PION_GPU_E_DEVICE_LOST;
  }
  return PION_GPU_OK;
}
#endif

static BOOL depth_resolve_supported(id<MTLDevice> dev);

static void fill_caps(id<MTLDevice> dev, pgb_caps *caps, BOOL adopted) {
  int msaa4 = [dev supportsTextureSampleCount:4] ? 1 : 0;
  caps->max_texture_dim = 16384;
  caps->msaa_4x = msaa4;
  caps->float_targets = 1;
  caps->float_msaa = msaa4;
  caps->depth_resolve_4x = (msaa4 && depth_resolve_supported(dev)) ? 1 : 0;
  caps->bgra8_targets = adopted ? 1 : 0;
}

#ifndef PION_GPU_HOST_ONLY
static uint64_t pg_fnv1a64(const char *s) {
  uint64_t h = 14695981039346656037ULL;
  if (!s) {
    return h;
  }
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    h ^= (uint64_t)*p;
    h *= 1099511628211ULL;
  }
  return h;
}

static void init_binary_archive(PGDevice *d) {
  d->archive_lock = OS_UNFAIR_LOCK_INIT;
  if (@available(macOS 13.0, iOS 16.0, *)) {
    const char *no_cache = getenv("PION_GPU_NO_DISK_CACHE");
    if (no_cache && !strcmp(no_cache, "1")) {
      return;
    }
    NSString *dir = nil;
    const char *env_dir = getenv("PION_GPU_CACHE_DIR");
    if (env_dir && env_dir[0]) {
      dir = [NSString stringWithUTF8String:env_dir];
    } else {
#ifdef PION_GPU_TESTING
      /* Keep unit / job tests isolated from ~/Library/Caches unless PION_GPU_CACHE_DIR is set. */
      return;
#else
      NSArray<NSString *> *caches =
          NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
      if (caches.count == 0) {
        return;
      }
      dir = [caches[0] stringByAppendingPathComponent:@"pion-gpu"];
#endif
    }
    if (!dir) {
      return;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil]) {
      return;
    }
    NSString *ident =
        [NSString stringWithFormat:@"%@|%@", d->dev.name ? d->dev.name : @"unknown",
                                   [NSProcessInfo processInfo].operatingSystemVersionString];
    uint64_t dh = pg_fnv1a64(ident.UTF8String);
    NSString *path =
        [dir stringByAppendingPathComponent:
                 [NSString stringWithFormat:@"metal-v1-%016llx.metalbin", (unsigned long long)dh]];
    d->archive_path = path;
    NSURL *url = [NSURL fileURLWithPath:path];
    if ([fm fileExistsAtPath:path]) {
      MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];
      ad.url = url;
      NSError *ae = nil;
      id<MTLBinaryArchive> ro = [d->dev newBinaryArchiveWithDescriptor:ad error:&ae];
      if (ro) {
        id<MTLBinaryArchive> rw = [d->dev newBinaryArchiveWithDescriptor:ad error:&ae];
        d->ro_archive = ro;
        if (rw) {
          d->rw_archive = rw;
          return;
        }
      }
    }
    MTLBinaryArchiveDescriptor *empty = [MTLBinaryArchiveDescriptor new];
    NSError *ae = nil;
    d->rw_archive = [d->dev newBinaryArchiveWithDescriptor:empty error:&ae];
  }
}
#endif

static void archive_record_pipeline(PGDevice *d, MTLRenderPipelineDescriptor *rd) {
  if (@available(macOS 13.0, iOS 16.0, *)) {
    if (!d->rw_archive || !d->archive_path) {
      return;
    }
    os_unfair_lock_lock(&d->archive_lock);
    NSError *ae = nil;
    if ([(id<MTLBinaryArchive>)d->rw_archive addRenderPipelineFunctionsWithDescriptor:rd
                                                                                error:&ae]) {
      d->archive_dirty = YES;
    }
    os_unfair_lock_unlock(&d->archive_lock);
  }
}

static void archive_flush_if_dirty(PGDevice *d) {
  if (@available(macOS 13.0, iOS 16.0, *)) {
    if (!d->rw_archive || !d->archive_path) {
      return;
    }
    os_unfair_lock_lock(&d->archive_lock);
    if (!d->archive_dirty) {
      os_unfair_lock_unlock(&d->archive_lock);
      return;
    }
    unsigned long long seq = atomic_fetch_add_explicit(&g_archive_tmp_seq, 1ULL, memory_order_relaxed) + 1ULL;
    NSString *tmp =
        [NSString stringWithFormat:@"%@.tmp.%d.%llu", d->archive_path, (int)getpid(), seq];
    NSError *se = nil;
    BOOL ok = [(id<MTLBinaryArchive>)d->rw_archive serializeToURL:[NSURL fileURLWithPath:tmp]
                                                            error:&se];
    if (ok) {
      PG_ON_ARCHIVE_STAGED(tmp.UTF8String);
      if (rename(tmp.UTF8String, d->archive_path.UTF8String) == 0) {
        d->archive_dirty = NO;
        PG_COUNT_ARCHIVE_FLUSH();
      } else {
        unlink(tmp.UTF8String);
      }
    } else {
      unlink(tmp.UTF8String);
    }
    os_unfair_lock_unlock(&d->archive_lock);
  }
}

int pgb_device_new(void **out, pgb_caps *caps, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)out, (void)caps;
  pgb_set_err(err, "self-created Metal devices are disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
      pgb_set_err(err, "Metal unavailable: no default device");
      return PION_GPU_E_UNSUPPORTED;
    }
    PGDevice *d = [PGDevice new];
    d->dev = dev;
    d->libs = [NSMutableDictionary new];
    d->lib_order = [NSMutableArray new];
    d->lib_lock = OS_UNFAIR_LOCK_INIT;
    init_binary_archive(d);
    d->queue = [dev newCommandQueue];
    if (!d->queue) {
      pgb_set_err(err, "Metal unavailable: cannot create a command queue");
      return PION_GPU_E_UNSUPPORTED;
    }
    d->adopted = NO;
    fill_caps(dev, caps, NO);
    *out = (__bridge_retained void *)d;
    return PION_GPU_OK;
  }
#endif
}

/* Runtime protocol lookup avoids emitting `@protocol(MTLDevice)` / `@protocol(MTLCommandBuffer)`
 * method-name tables (which contain `newCommandQueue` / `commit` strings) into the object file. */
static BOOL conforms_named(id obj, const char *proto_name) {
  Protocol *p = objc_getProtocol(proto_name);
  return p != nil && [obj conformsToProtocol:p];
}

int pgb_device_adopt(int backend, void *device, void *context, void **out, pgb_caps *caps,
                     char **err) {
  (void)context;
  if (backend != PION_GPU_HOST_METAL) {
    pgb_set_err(err, "this build uses the metal backend");
    return PION_GPU_E_UNSUPPORTED;
  }
  @autoreleasepool {
    id obj = (__bridge id)device;
    if (!conforms_named(obj, "MTLDevice")) {
      pgb_set_err(err, "host device does not conform to MTLDevice");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    id<MTLDevice> dev = (id<MTLDevice>)obj;
    PGDevice *d = [PGDevice new];
    d->dev = dev;
    d->libs = [NSMutableDictionary new];
    d->lib_order = [NSMutableArray new];
    d->lib_lock = OS_UNFAIR_LOCK_INIT;
    /* Adoption can run on the host's render thread. Keep disk I/O and loading
     * unverified binary archives off that thread. */
    d->adopted = YES;
    fill_caps(dev, caps, YES);
    *out = (__bridge_retained void *)d;
    return PION_GPU_OK;
  }
}

void pgb_device_free(void *dev) {
  @autoreleasepool {
    PGDevice *d = (__bridge_transfer PGDevice *)dev;
    (void)d;
  }
}

int pgb_in_batch(void *dev) {
  (void)dev;
  return 0;
}

int pgb_gles3_batch(void *dev, int begin, char **err) {
  (void)dev, (void)begin, (void)err;
  return PION_GPU_E_UNSUPPORTED;
}

int pgb_enter(void *dev) {
  (void)dev;
  return PION_GPU_OK;
}

int pgb_leave(void *dev) {
  (void)dev;
  return PION_GPU_OK;
}

/* ---- Buffers ---- */

int pgb_buffer_new(void *dev, int usage, const void *data, size_t len, void **out) {
  (void)usage;
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGBuffer *b = [PGBuffer new];
    b->buf = [d->dev newBufferWithBytes:data length:len options:MTLResourceStorageModeShared];
    if (!b->buf) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    b->len = len;
    b->dirty_inflight = NO;
    *out = (__bridge_retained void *)b;
    return PION_GPU_OK;
  }
}

int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len) {
  PGDevice *d = (__bridge PGDevice *)dev;
  PGBuffer *b = (__bridge PGBuffer *)buf;
  if (d->adopted && b->dirty_inflight) {
    /* The current MTLBuffer was bound in a host pass that may still be in flight: allocate a
     * fresh buffer so the GPU reads the old contents untouched (retained by its command buffer). */
    @autoreleasepool {
      id<MTLBuffer> nb = [d->dev newBufferWithLength:b->len options:MTLResourceStorageModeShared];
      if (!nb) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
      if (offset > 0) {
        memcpy(nb.contents, b->buf.contents, offset);
      }
      memcpy((unsigned char *)nb.contents + offset, data, len);
      if (offset + len < b->len) {
        memcpy((unsigned char *)nb.contents + offset + len,
               (const unsigned char *)b->buf.contents + offset + len,
               b->len - (offset + len));
      }
      b->buf = nb;
      b->dirty_inflight = NO;
    }
    return PION_GPU_OK;
  }
  /* No pass is in flight: every sync pass completes before its call returns. */
  memcpy((unsigned char *)b->buf.contents + offset, data, len);
  return PION_GPU_OK;
}

void pgb_buffer_free(void *dev, void *buf) {
  (void)dev;
  @autoreleasepool {
    PGBuffer *b = (__bridge_transfer PGBuffer *)buf;
    (void)b;
  }
}

/* ---- Textures and samplers ---- */

int pgb_texture_new(void *dev, int w, int h, int fmt, int mipmaps, const void *data, void **out,
                    char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    size_t row = (size_t)w * (size_t)texel_size(fmt), total = row * (size_t)h;
    if (d->adopted) {
      if (mipmaps) {
        pgb_set_err(err, "mipmapped texture upload is not supported on adopted devices");
        return PION_GPU_E_UNSUPPORTED;
      }
      MTLTextureDescriptor *td =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color_format(fmt)
                                                             width:(NSUInteger)w
                                                            height:(NSUInteger)h
                                                         mipmapped:NO];
#if TARGET_OS_OSX
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
      /* Managed storage is deprecated from the macOS 27 SDK on, but still needed for discrete
       * non-unified GPUs on older Macs. */
      if (@available(macOS 10.15, *)) {
        td.storageMode = d->dev.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
      } else {
        td.storageMode = MTLStorageModeManaged;
      }
#pragma clang diagnostic pop
#else
      td.storageMode = MTLStorageModeShared;
#endif
      td.usage = MTLTextureUsageShaderRead;
      PGTexture *t = [PGTexture new];
      t->tex = [d->dev newTextureWithDescriptor:td];
      if (!t->tex) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
      void *zero = NULL;
      if (!data) {
        zero = calloc(1, total);
        if (!zero) {
          return PION_GPU_E_OUT_OF_MEMORY;
        }
        data = zero;
      }
      [t->tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h)
                mipmapLevel:0
                  withBytes:data
                bytesPerRow:row];
      free(zero);
      *out = (__bridge_retained void *)t;
      return PION_GPU_OK;
    }
#ifdef PION_GPU_HOST_ONLY
    return PION_GPU_E_UNSUPPORTED;
#else
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color_format(fmt)
                                                                                  width:(NSUInteger)w
                                                                                 height:(NSUInteger)h
                                                                              mipmapped:mipmaps ? YES : NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;
    PGTexture *t = [PGTexture new];
    t->tex = [d->dev newTextureWithDescriptor:td];
    if (!t->tex) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    void *zero = NULL;
    if (!data) {
      zero = calloc(1, total);
      if (!zero) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
      data = zero;
    }
    id<MTLBuffer> staging = [d->dev newBufferWithBytes:data length:total options:MTLResourceStorageModeShared];
    free(zero);
    if (!staging) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:staging
               sourceOffset:0
          sourceBytesPerRow:row
        sourceBytesPerImage:total
                 sourceSize:MTLSizeMake((NSUInteger)w, (NSUInteger)h, 1)
                  toTexture:t->tex
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
    if (mipmaps) {
      [blit generateMipmapsForTexture:t->tex];
    }
    [blit endEncoding];
    int rc = finish(cb, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    *out = (__bridge_retained void *)t;
    return PION_GPU_OK;
#endif
  }
}

void pgb_texture_free(void *dev, void *tex) {
  (void)dev;
  @autoreleasepool {
    PGTexture *t = (__bridge_transfer PGTexture *)tex;
    (void)t;
  }
}

int pgb_texture_generate_mipmaps(void *dev, void *tex, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)tex;
  pgb_set_err(err, "generate_mipmaps is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGTexture *t = (__bridge PGTexture *)tex;
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:t->tex];
    [blit endEncoding];
    return finish(cb, err);
  }
#endif
}

static int validate_host_texture(PGDevice *d, void *native_tex, int w, int h, int fmt, int levels,
                                 MTLTextureUsage req_usage, id<MTLTexture> *out_tex, char **err) {
  id obj = (__bridge id)native_tex;
  if (!conforms_named(obj, "MTLTexture")) {
    pgb_set_err(err, "host texture does not conform to MTLTexture");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  id<MTLTexture> mt = (id<MTLTexture>)obj;
  if (PG_TAKE_FORCE_DEV_MISMATCH() || mt.device != d->dev) {
    pgb_set_err(err, "host texture belongs to a different Metal device");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (mt.textureType != MTLTextureType2D || mt.sampleCount != 1) {
    pgb_set_err(err, "host texture must be a single-sample 2D texture");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (mt.storageMode == MTLStorageModeMemoryless) {
    pgb_set_err(err, "host texture cannot use MTLStorageModeMemoryless");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if (@available(macOS 10.15, iOS 13.0, *)) {
    if (mt.hazardTrackingMode == MTLHazardTrackingModeUntracked) {
      pgb_set_err(err, "host texture cannot use MTLHazardTrackingModeUntracked");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
  }
  if (mt.pixelFormat != color_format(fmt)) {
    pgb_set_err(err, "host texture pixelFormat does not match fmt");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if ((int)mt.width != w || (int)mt.height != h) {
    pgb_set_err(err, "host texture dimensions do not match w/h");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if ((int)mt.mipmapLevelCount != levels) {
    pgb_set_err(err, "host texture mipmapLevelCount does not match levels");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  if ((mt.usage & req_usage) != req_usage) {
    pgb_set_err(err, req_usage == MTLTextureUsageRenderTarget
                         ? "host texture lacks MTLTextureUsageRenderTarget"
                         : "host texture lacks MTLTextureUsageShaderRead");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  *out_tex = mt;
  return PION_GPU_OK;
}

int pgb_texture_wrap(void *dev, void *native_tex, int w, int h, int fmt, int levels, void **out,
                     char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    id<MTLTexture> mt = nil;
    int rc = validate_host_texture(d, native_tex, w, h, fmt, levels, MTLTextureUsageShaderRead,
                                   &mt, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    PGTexture *t = [PGTexture new];
    t->tex = mt;
    *out = (__bridge_retained void *)t;
    return PION_GPU_OK;
  }
}

static id<MTLTexture> root_texture(id<MTLTexture> t) {
  while (t.parentTexture != nil) {
    t = t.parentTexture;
  }
  return t;
}

int pgb_textures_alias(void *a, void *b) {
  if (!a || !b) {
    return 0;
  }
  id<MTLTexture> ta = root_texture(((__bridge PGTexture *)a)->tex);
  id<MTLTexture> tb = root_texture(((__bridge PGTexture *)b)->tex);
  if (ta == tb) {
    return 1;
  }
  if (ta.buffer != nil && ta.buffer == tb.buffer) {
    uint64_t a0 = (uint64_t)ta.bufferOffset;
    uint64_t a1 = a0 + (uint64_t)ta.bufferBytesPerRow * (uint64_t)ta.height;
    uint64_t b0 = (uint64_t)tb.bufferOffset;
    uint64_t b1 = b0 + (uint64_t)tb.bufferBytesPerRow * (uint64_t)tb.height;
    if (a0 < b1 && b0 < a1) {
      return 1;
    }
  }
#if TARGET_OS_OSX || TARGET_OS_IOS
  if (ta.iosurface != NULL && ta.iosurface == tb.iosurface &&
      ta.iosurfacePlane == tb.iosurfacePlane) {
    return 1;
  }
#endif
  return 0;
}

static MTLSamplerAddressMode address_mode(int m) {
  return m == PION_GPU_ADDR_REPEAT   ? MTLSamplerAddressModeRepeat
         : m == PION_GPU_ADDR_MIRROR ? MTLSamplerAddressModeMirrorRepeat
                                     : MTLSamplerAddressModeClampToEdge;
}

int pgb_sampler_new(void *dev, const pgb_sampler_desc *sd, void **out) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    MTLSamplerDescriptor *desc = [MTLSamplerDescriptor new];
    desc.sAddressMode = address_mode(sd->wrap_s);
    desc.tAddressMode = address_mode(sd->wrap_t);
    desc.magFilter = sd->mag == PION_GPU_FILTER_NEAREST ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    /* GL's six minification filters: the filter within a level, then between levels
     * (GL_NEAREST / GL_LINEAR read level 0 only). */
    int min_linear = sd->min == PION_GPU_FILTER_LINEAR || sd->min == PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST ||
                     sd->min == PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR;
    desc.minFilter = min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    switch (sd->min) {
      case PION_GPU_FILTER_NEAREST_MIPMAP_NEAREST:
      case PION_GPU_FILTER_LINEAR_MIPMAP_NEAREST:
        desc.mipFilter = MTLSamplerMipFilterNearest;
        break;
      case PION_GPU_FILTER_NEAREST_MIPMAP_LINEAR:
      case PION_GPU_FILTER_LINEAR_MIPMAP_LINEAR:
        desc.mipFilter = MTLSamplerMipFilterLinear;
        break;
      default:
        desc.mipFilter = MTLSamplerMipFilterNotMipmapped;
        break;
    }
    if (sd->compare != PION_GPU_CMP_NONE) {
      desc.compareFunction = compare_fn(sd->compare);
    }
    PGSampler *s = [PGSampler new];
    s->state = [d->dev newSamplerStateWithDescriptor:desc];
    if (!s->state) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    *out = (__bridge_retained void *)s;
    return PION_GPU_OK;
  }
}

void pgb_sampler_free(void *dev, void *samp) {
  (void)dev;
  @autoreleasepool {
    PGSampler *s = (__bridge_transfer PGSampler *)samp;
    (void)s;
  }
}

/* ---- Render targets ---- */

static MTLRenderPassDescriptor *pass_desc(PGRenderTarget *r, BOOL clear_color, MTLClearColor cc,
                                          BOOL clear_depth, double cd) {
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  if (r->color) {
    MTLRenderPassColorAttachmentDescriptor *ca = rp.colorAttachments[0];
    if (r->msaa) {
      ca.texture = r->msaa;
      ca.resolveTexture = r->color->tex;
      ca.storeAction = MTLStoreActionStoreAndMultisampleResolve;
    } else {
      ca.texture = r->color->tex;
      ca.storeAction = MTLStoreActionStore;
    }
    ca.loadAction = clear_color ? MTLLoadActionClear : MTLLoadActionLoad;
    ca.clearColor = cc;
  }
  if (r->depth) {
    rp.depthAttachment.texture = r->depth;
    rp.depthAttachment.loadAction = clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.depthAttachment.clearDepth = cd;
    if (r->samples > 1 && r->dtex) {
      /* Like GLES's blit, the resolved depth is one sample of each pixel (sample 0). */
      rp.depthAttachment.resolveTexture = r->dtex->tex;
      rp.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
      rp.depthAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
    } else {
      rp.depthAttachment.storeAction = MTLStoreActionStore;
    }
  }
  return rp;
}

/* Multisampled depth resolve (`depthAttachment.resolveTexture`): Apple3+ and Mac2 GPUs. Older
 * ones keep their multisampled depth unresolved and `rt_depth_texture` refuses the target. */
static BOOL depth_resolve_supported(id<MTLDevice> dev) {
  if (@available(macOS 10.15, iOS 13.0, *)) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    /* Mac2 is deprecated from the macOS 27 SDK on, but still names the non-Apple GPUs of older
     * Macs that resolve depth. */
    return [dev supportsFamily:MTLGPUFamilyApple3] || [dev supportsFamily:MTLGPUFamilyMac2];
#pragma clang diagnostic pop
  }
  return NO;
}

static int setup_rt_attachments(PGDevice *d, PGRenderTarget *r, int w, int h, int color_fmt,
                                int depth_fmt, int samples, char **err) {
  if (samples > 1 && ![d->dev supportsTextureSampleCount:(NSUInteger)samples]) {
    pgb_set_err(err, "this device does not support 4x multisampling");
    return PION_GPU_E_UNSUPPORTED;
  }
  if (color_fmt != PION_GPU_FMT_NONE && samples > 1) {
    MTLTextureDescriptor *md =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color_format(color_fmt)
                                                           width:(NSUInteger)w
                                                          height:(NSUInteger)h
                                                       mipmapped:NO];
    md.storageMode = MTLStorageModePrivate;
    md.textureType = MTLTextureType2DMultisample;
    md.sampleCount = (NSUInteger)samples;
    md.usage = MTLTextureUsageRenderTarget;
    r->msaa = [d->dev newTextureWithDescriptor:md];
    if (!r->msaa) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
  }
  if (depth_fmt != PION_GPU_FMT_NONE) {
    /* Both depth formats are Depth32Float here (24-bit depth is not on every Apple GPU). */
    MTLTextureDescriptor *dd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                           width:(NSUInteger)w
                                                          height:(NSUInteger)h
                                                       mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    dd.usage = MTLTextureUsageRenderTarget;
    if (samples > 1) {
      dd.textureType = MTLTextureType2DMultisample;
      dd.sampleCount = (NSUInteger)samples;
    } else {
      dd.usage |= MTLTextureUsageShaderRead;
    }
    r->depth = [d->dev newTextureWithDescriptor:dd];
    if (!r->depth) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    if (samples == 1) {
      r->dtex = [PGTexture new];
      r->dtex->tex = r->depth;
    } else if (depth_resolve_supported(d->dev)) {
      /* A single-sample texture every pass resolves the multisampled depth into. */
      MTLTextureDescriptor *rd =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                             width:(NSUInteger)w
                                                            height:(NSUInteger)h
                                                         mipmapped:NO];
      rd.storageMode = MTLStorageModePrivate;
      rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      r->dtex = [PGTexture new];
      r->dtex->tex = [d->dev newTextureWithDescriptor:rd];
      if (!r->dtex->tex) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
    }
  }
  return PION_GPU_OK;
}

int pgb_rt_new(void *dev, int w, int h, int fmt, int depth_fmt, int samples, int mipmaps, void **out,
               void **color, void **depth, char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGRenderTarget *r = [PGRenderTarget new];
    r->w = w;
    r->h = h;
    r->samples = samples;
    if (samples > 1 && ![d->dev supportsTextureSampleCount:(NSUInteger)samples]) {
      pgb_set_err(err, "this device does not support 4x multisampling");
      return PION_GPU_E_UNSUPPORTED;
    }
    if (fmt != PION_GPU_FMT_NONE) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color_format(fmt)
                                                                                    width:(NSUInteger)w
                                                                                   height:(NSUInteger)h
                                                                                mipmapped:mipmaps ? YES : NO];
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      r->color = [PGTexture new];
      r->color->tex = [d->dev newTextureWithDescriptor:td];
      if (!r->color->tex) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
    }
    int rc = setup_rt_attachments(d, r, w, h, fmt, depth_fmt, samples, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    if (d->adopted) {
      /* Adopted devices have no command queue: force a clear on the first pass instead. */
      r->color_uninit = r->color != nil ? YES : NO;
      r->depth_uninit = r->depth != nil ? YES : NO;
    }
#ifndef PION_GPU_HOST_ONLY
    else {
      /* Clear to zero (depth to 1) so a new target never shows earlier memory. */
      id<MTLCommandBuffer> cb = [d->queue commandBuffer];
      id<MTLRenderCommandEncoder> enc =
          [cb renderCommandEncoderWithDescriptor:pass_desc(r, YES, MTLClearColorMake(0, 0, 0, 0), YES, 1.0)];
      [enc endEncoding];
      rc = finish(cb, err);
      if (rc != PION_GPU_OK) {
        return rc;
      }
    }
#endif
    *color = r->color ? (__bridge void *)r->color : NULL; /* owned by the render target */
    *depth = r->dtex ? (__bridge void *)r->dtex : NULL;
    *out = (__bridge_retained void *)r;
    return PION_GPU_OK;
  }
}

int pgb_rt_wrap(void *dev, void *native_color, int w, int h, int fmt, int levels, int depth_fmt,
                int samples, void **out, void **color, void **depth, int *sampleable, char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    id<MTLTexture> mt = nil;
    int rc = validate_host_texture(d, native_color, w, h, fmt, levels, MTLTextureUsageRenderTarget,
                                   &mt, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    PGRenderTarget *r = [PGRenderTarget new];
    r->w = w;
    r->h = h;
    r->samples = samples;
    r->color = [PGTexture new];
    r->color->tex = mt;
    rc = setup_rt_attachments(d, r, w, h, fmt, depth_fmt, samples, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    /* Wrapped targets enforce explicit clears for any internal MSAA/depth attachments in the
     * core, so `color_uninit` / `depth_uninit` apply only to self-created targets. */
    r->color_uninit = NO;
    r->depth_uninit = NO;
    *sampleable = (mt.usage & MTLTextureUsageShaderRead) != 0 ? 1 : 0;
    *color = (__bridge void *)r->color;
    *depth = r->dtex ? (__bridge void *)r->dtex : NULL;
    *out = (__bridge_retained void *)r;
    return PION_GPU_OK;
  }
}

void pgb_rt_free(void *dev, void *rt) {
  (void)dev;
  @autoreleasepool {
    PGRenderTarget *r = (__bridge_transfer PGRenderTarget *)rt;
    (void)r;
  }
}

/* ---- Pipelines ---- */

static MTLBlendFactor blend_factor(int f) {
  static const MTLBlendFactor t[] = {MTLBlendFactorZero,
                                     MTLBlendFactorOne,
                                     MTLBlendFactorSourceColor,
                                     MTLBlendFactorOneMinusSourceColor,
                                     MTLBlendFactorSourceAlpha,
                                     MTLBlendFactorOneMinusSourceAlpha,
                                     MTLBlendFactorDestinationColor,
                                     MTLBlendFactorOneMinusDestinationColor,
                                     MTLBlendFactorDestinationAlpha,
                                     MTLBlendFactorOneMinusDestinationAlpha};
  return t[f];
}

static MTLBlendOperation blend_op(int o) {
  static const MTLBlendOperation t[] = {MTLBlendOperationAdd, MTLBlendOperationSubtract,
                                        MTLBlendOperationReverseSubtract, MTLBlendOperationMin,
                                        MTLBlendOperationMax};
  return t[o];
}

static MTLVertexFormat vertex_format(int f) {
  switch (f) {
    case PION_GPU_VF_FLOAT32:
      return MTLVertexFormatFloat;
    case PION_GPU_VF_FLOAT32X2:
      return MTLVertexFormatFloat2;
    case PION_GPU_VF_FLOAT32X3:
      return MTLVertexFormatFloat3;
    case PION_GPU_VF_FLOAT32X4:
      return MTLVertexFormatFloat4;
    default:
      return MTLVertexFormatUInt;
  }
}

API_AVAILABLE(macos(13.0), ios(16.0))
static void record_bindings(NSArray<id<MTLBinding>> *bindings, int64_t *ub_min_size) {
  for (id<MTLBinding> b in bindings) {
    if (b.type != MTLBindingTypeBuffer || b.index > (NSUInteger)PION_GPU_MAX_BINDING_SLOT) {
      continue;
    }
    if ([b conformsToProtocol:@protocol(MTLBufferBinding)]) {
      int64_t size = (int64_t)((id<MTLBufferBinding>)b).bufferDataSize;
      if (size > ub_min_size[b.index]) {
        ub_min_size[b.index] = size;
      }
    }
  }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void record_arguments(NSArray<MTLArgument *> *args, int64_t *ub_min_size) {
  for (MTLArgument *a in args) {
    if (a.type != MTLArgumentTypeBuffer || a.index > (NSUInteger)PION_GPU_MAX_BINDING_SLOT) {
      continue;
    }
    int64_t size = (int64_t)a.bufferDataSize;
    if (size > ub_min_size[a.index]) {
      ub_min_size[a.index] = size;
    }
  }
}
#pragma clang diagnostic pop

/* Builds a pipeline from its compiled library: entry points, pipeline state with binding
 * reflection, depth state. Thread-safe (only `MTLDevice` / `MTLLibrary` creation methods and the
 * caller's own `out`, `ub_min_size` and `err`), so batches run it on worker threads. */
static int build_pipeline(PGDevice *d, id<MTLLibrary> lib, const pgb_pipeline_desc *pd, void **out,
                          int64_t *ub_min_size, char **err) {
  @autoreleasepool {
    NSError *e = nil;
    NSString *vn = [NSString stringWithUTF8String:pd->msl_vertex_entry];
    NSString *fn = [NSString stringWithUTF8String:pd->msl_fragment_entry];
    id<MTLFunction> vf = vn.length ? [lib newFunctionWithName:vn] : nil;
    id<MTLFunction> ff = fn.length ? [lib newFunctionWithName:fn] : nil;
    /* A depth-only pipeline may leave its fragment entry empty (no fragment stage). */
    if (!vf || (!ff && (fn.length || !pd->depth_only))) {
      NSString *s = [NSString stringWithFormat:@"msl: entry point `%s` not found",
                                               !vf ? pd->msl_vertex_entry : pd->msl_fragment_entry];
      pgb_set_err(err, s.UTF8String);
      return PION_GPU_E_SHADER_COMPILE;
    }
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = vf;
    rd.fragmentFunction = ff;
    rd.rasterSampleCount = (NSUInteger)pd->sample_count;
    MTLRenderPipelineColorAttachmentDescriptor *ca = rd.colorAttachments[0];
    ca.pixelFormat = pd->depth_only ? MTLPixelFormatInvalid : color_format(pd->color_format);
    if (pd->blend_enabled && !pd->depth_only) {
      ca.blendingEnabled = YES;
      ca.sourceRGBBlendFactor = blend_factor(pd->src_rgb);
      ca.destinationRGBBlendFactor = blend_factor(pd->dst_rgb);
      ca.rgbBlendOperation = blend_op(pd->op_rgb);
      ca.sourceAlphaBlendFactor = blend_factor(pd->src_alpha);
      ca.destinationAlphaBlendFactor = blend_factor(pd->dst_alpha);
      ca.alphaBlendOperation = blend_op(pd->op_alpha);
    }
    if (pd->has_depth) {
      rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    }
    if (pd->n_attrs > 0) {
      MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
      int used[PION_GPU_MAX_VERTEX_BUFFERS] = {0};
      for (int i = 0; i < pd->n_attrs; i++) {
        MTLVertexAttributeDescriptor *a = vd.attributes[(NSUInteger)pd->attrs[i].location];
        a.format = vertex_format(pd->attrs[i].format);
        a.offset = (NSUInteger)pd->attrs[i].offset;
        a.bufferIndex = (NSUInteger)(PG_VERTEX_BUFFER_INDEX + pd->attrs[i].slot);
        used[pd->attrs[i].slot] = 1;
      }
      for (int k = 0; k < pd->n_streams; k++) {
        if (!used[k]) {
          continue;
        }
        MTLVertexBufferLayoutDescriptor *l = vd.layouts[(NSUInteger)(PG_VERTEX_BUFFER_INDEX + k)];
        l.stride = (NSUInteger)pd->stream_stride[k];
        l.stepFunction = pd->stream_step[k] == PION_GPU_STEP_INSTANCE ? MTLVertexStepFunctionPerInstance
                                                                      : MTLVertexStepFunctionPerVertex;
        l.stepRate = 1;
      }
      rd.vertexDescriptor = vd;
    }
    PGPipeline *p = [PGPipeline new];
    int have_refl = 0;
    BOOL archive_hit = NO;
    PG_COMPILE_POINT(2);
    if (@available(macOS 13.0, iOS 16.0, *)) {
      if (d->ro_archive) {
        rd.binaryArchives = @[ (id<MTLBinaryArchive>)d->ro_archive ];
        NSError *miss_err = nil;
        MTLAutoreleasedRenderPipelineReflection refl = nil;
        p->pso = [d->dev
            newRenderPipelineStateWithDescriptor:rd
                                         options:MTLPipelineOptionBindingInfo |
                                                 MTLPipelineOptionBufferTypeInfo |
                                                 MTLPipelineOptionFailOnBinaryArchiveMiss
                                      reflection:&refl
                                           error:&miss_err];
        if (p->pso && refl) {
          record_bindings(refl.vertexBindings, ub_min_size);
          record_bindings(refl.fragmentBindings, ub_min_size);
          have_refl = 1;
          archive_hit = YES;
          PG_COUNT_ARCHIVE_HIT();
        } else {
          p->pso = nil;
        }
        rd.binaryArchives = nil;
      }
    }
    if (!archive_hit) {
      if (@available(macOS 13.0, iOS 16.0, *)) {
        MTLAutoreleasedRenderPipelineReflection refl = nil;
        p->pso = [d->dev newRenderPipelineStateWithDescriptor:rd
                                                      options:MTLPipelineOptionBindingInfo |
                                                              MTLPipelineOptionBufferTypeInfo
                                                   reflection:&refl
                                                        error:&e];
        if (p->pso && refl) {
          record_bindings(refl.vertexBindings, ub_min_size);
          record_bindings(refl.fragmentBindings, ub_min_size);
          have_refl = 1;
        }
      } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        /* Before macOS 13 / iOS 16: the argument reflection (deprecated since, same sizes). */
        MTLAutoreleasedRenderPipelineReflection refl = nil;
        p->pso = [d->dev newRenderPipelineStateWithDescriptor:rd
                                                      options:MTLPipelineOptionArgumentInfo |
                                                              MTLPipelineOptionBufferTypeInfo
                                                   reflection:&refl
                                                        error:&e];
        if (p->pso && refl) {
          record_arguments(refl.vertexArguments, ub_min_size);
          record_arguments(refl.fragmentArguments, ub_min_size);
          have_refl = 1;
        }
#pragma clang diagnostic pop
      }
    }
    PG_COMPILE_POINT(3);
    if (!p->pso) {
      set_err_ns(err, "pipeline", e);
      return PION_GPU_E_PIPELINE_LINK;
    }
    if (!have_refl) {
      /* Without reflection the uniform buffer sizes could not be checked: refuse the pipeline
       * rather than let a draw read past a short buffer. */
      p->pso = nil;
      pgb_set_err(err, "pipeline: Metal returned no binding reflection");
      return PION_GPU_E_UNSUPPORTED;
    }
    if (!archive_hit) {
      archive_record_pipeline(d, rd);
    }
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = pd->depth_test ? compare_fn(pd->depth_compare) : MTLCompareFunctionAlways;
    dd.depthWriteEnabled = pd->depth_write ? YES : NO;
    p->dss = [d->dev newDepthStencilStateWithDescriptor:dd];
    if (!p->dss) {
      p->pso = nil;
      pgb_set_err(err, "pipeline: cannot create the depth stencil state");
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    p->prim = pd->topology == PION_GPU_TOPO_LINES    ? MTLPrimitiveTypeLine
              : pd->topology == PION_GPU_TOPO_POINTS ? MTLPrimitiveTypePoint
                                                     : MTLPrimitiveTypeTriangle;
    p->cull = pd->cull_mode == PION_GPU_CULL_FRONT  ? MTLCullModeFront
              : pd->cull_mode == PION_GPU_CULL_BACK ? MTLCullModeBack
                                                    : MTLCullModeNone;
    p->winding = pd->front_face == PION_GPU_FRONT_CW ? MTLWindingClockwise : MTLWindingCounterClockwise;
    p->bias = pd->polygon_offset ? pd->offset_units : 0.0f;
    p->slope = pd->polygon_offset ? pd->offset_factor : 0.0f;
    *out = (__bridge_retained void *)p;
    return PION_GPU_OK;
  }
}

#define LIB_LOCK(d) os_unfair_lock_lock(&(d)->lib_lock)
#define LIB_UNLOCK(d) os_unfair_lock_unlock(&(d)->lib_lock)

/* `lib_lock` held. */
static void lib_cache_touch(PGDevice *d, PGLibEntry *en) {
  [d->lib_order removeObjectIdenticalTo:en];
  [d->lib_order addObject:en];
}

/* The cached library of `src` (most recently used now), or nil. */
static id<MTLLibrary> lib_cache_get(PGDevice *d, NSString *src) {
  id<MTLLibrary> lib = nil;
  LIB_LOCK(d);
  PGLibEntry *en = d->libs[src];
  if (en) {
    lib_cache_touch(d, en);
    lib = en->lib;
  }
  LIB_UNLOCK(d);
  return lib;
}

/* Caches `lib` for `src` (`bytes` long), evicting the least recently used entries past either
 * bound; a source larger than the byte bound alone is not cached. When another thread cached the
 * same source meanwhile, its library stays and `lib` serves only the caller. */
static void lib_cache_put(PGDevice *d, NSString *src, size_t bytes, id<MTLLibrary> lib) {
  if (bytes > PG_LIB_CACHE_MAX_BYTES) {
    return;
  }
  PGLibEntry *en = [PGLibEntry new];
  en->lib = lib;
  en->key = [src copy];
  en->bytes = bytes;
  LIB_LOCK(d);
  PGLibEntry *old = d->libs[src];
  if (old) {
    lib_cache_touch(d, old);
    LIB_UNLOCK(d);
    return;
  }
  d->libs[en->key] = en;
  [d->lib_order addObject:en];
  d->lib_bytes += bytes;
  while (d->lib_order.count > 0 &&
         (d->lib_order.count > PG_CACHE_MAX || d->lib_bytes > PG_LIB_CACHE_MAX_BYTES)) {
    PGLibEntry *victim = d->lib_order[0];
    [d->lib_order removeObjectAtIndex:0];
    [d->libs removeObjectForKey:victim->key];
    d->lib_bytes -= victim->bytes;
  }
  LIB_UNLOCK(d);
}

/* The pipeline's MSL source as a string (nil: refused, `err` set). */
static NSString *msl_string(const pgb_pipeline_desc *pd, char **err) {
  if (!pd->msl_source[0]) {
    pgb_set_err(err, "the metal backend needs msl_source");
    return nil;
  }
  NSString *src = [NSString stringWithUTF8String:pd->msl_source];
  if (!src) {
    pgb_set_err(err, "msl_source is not valid UTF-8");
  }
  return src;
}

static id<MTLLibrary> compile_library(PGDevice *d, NSString *src, char **err) {
  NSError *e = nil;
  PG_COUNT_COMPILE();
  /* Pre-compiled Metal AIR metallib container: `//PION_METALLIB_V1:<base64>` */
  if ([src hasPrefix:@"//PION_METALLIB_V1:"]) {
    NSString *b64 = [[src substringFromIndex:19]
        stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSData *raw = [[NSData alloc] initWithBase64EncodedString:b64 options:0];
    if (!raw || raw.length < 4 || memcmp(raw.bytes, "MTLB", 4) != 0) {
      pgb_set_err(err, "msl: invalid precompiled metallib payload");
      return nil;
    }
    dispatch_data_t dd = dispatch_data_create(raw.bytes, raw.length, nil,
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [d->dev newLibraryWithData:dd error:&e];
    if (!lib) {
      set_err_ns(err, "msl metallib", e);
    }
    return lib;
  }
  PG_COMPILE_POINT(0);
  id<MTLLibrary> lib = [d->dev newLibraryWithSource:src options:nil error:&e];
  PG_COMPILE_POINT(1);
  if (!lib) {
    set_err_ns(err, "msl", e);
  }
  return lib;
}

int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *pd, void **out, int64_t *ub_min_size,
                     char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    NSString *src = msl_string(pd, err);
    if (!src) {
      return PION_GPU_E_SHADER_COMPILE;
    }
    id<MTLLibrary> lib = lib_cache_get(d, src);
    if (!lib) {
      lib = compile_library(d, src, err);
      if (!lib) {
        return PION_GPU_E_SHADER_COMPILE;
      }
      lib_cache_put(d, src, strlen(pd->msl_source), lib);
    }
    int rc = build_pipeline(d, lib, pd, out, ub_min_size, err);
    if (rc == PION_GPU_OK) {
      archive_flush_if_dirty(d);
    }
    return rc;
  }
}

/* One worker's result: a retained object (library or PGPipeline) or a status and message. */
typedef struct pg_result {
  int rc;
  char *msg;
  void *obj;
} pg_result;

/* A batch, on the device thread (`cancelled` NULL) or for a job on any other. It uses only `d->dev`
 * (Metal devices are thread-safe) and the library cache. */
static int build_batch(PGDevice *d, const pgb_pipeline_desc *pds, int n, void **out,
                       int64_t *ub_min_size, pgb_cancelled_fn cancelled, void *ctx, int *failed,
                       char **err) {
  @autoreleasepool {
    *failed = -1;
    for (int i = 0; i < n; i++) {
      out[i] = NULL;
    }
    if (n <= 0 || n > PION_GPU_MAX_BATCH_PIPELINES) {
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    /* Unique sources, in first-use order; cached ones resolved here, the rest compiled below. */
    int src_of[PION_GPU_MAX_BATCH_PIPELINES];
    NSMutableDictionary<NSString *, NSNumber *> *uniq = [NSMutableDictionary dictionaryWithCapacity:(NSUInteger)n];
    NSMutableArray<NSString *> *usrc = [NSMutableArray arrayWithCapacity:(NSUInteger)n];
    size_t ubytes[PION_GPU_MAX_BATCH_PIPELINES];
    for (int i = 0; i < n; i++) {
      NSString *src = msl_string(&pds[i], err);
      if (!src) {
        *failed = i;
        return PION_GPU_E_SHADER_COMPILE;
      }
      NSNumber *u = uniq[src];
      if (!u) {
        u = @(usrc.count);
        uniq[src] = u;
        ubytes[usrc.count] = strlen(pds[i].msl_source);
        [usrc addObject:src];
      }
      src_of[i] = u.intValue;
    }
    const int nu = (int)usrc.count;
    NSMutableArray *ulibs = [NSMutableArray arrayWithCapacity:(NSUInteger)nu];
    int need[PION_GPU_MAX_BATCH_PIPELINES], nneed = 0;
    for (int u = 0; u < nu; u++) {
      id<MTLLibrary> lib = lib_cache_get(d, usrc[(NSUInteger)u]);
      [ulibs addObject:lib ? (id)lib : (id)[NSNull null]];
      if (!lib) {
        need[nneed++] = u;
      }
    }
    pg_result lres[PION_GPU_MAX_BATCH_PIPELINES];
    memset(lres, 0, sizeof lres);
    if (nneed > 0) {
      NSArray<NSString *> *srcs = [usrc copy];
      const int *needp = need;
      pg_result *lp = lres;
      dispatch_apply((size_t)nneed, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t k) {
        @autoreleasepool {
          if (cancelled && cancelled(ctx)) {
            lp[k].rc = PION_GPU_E_INVALID_HANDLE;
            return;
          }
          id<MTLLibrary> lib = compile_library(d, srcs[(NSUInteger)needp[k]], &lp[k].msg);
          if (lib) {
            lp[k].obj = (__bridge_retained void *)lib;
          } else {
            lp[k].rc = PION_GPU_E_SHADER_COMPILE;
          }
        }
      });
    }
    /* Back on this thread: cache what compiled (also when another source failed) and find the
     * first pipeline, by index, whose source did not compile. */
    int lib_fail[PION_GPU_MAX_BATCH_PIPELINES]; /* per unique source: lres index + 1, or 0 */
    memset(lib_fail, 0, sizeof lib_fail);
    for (int k = 0; k < nneed; k++) {
      int u = need[k];
      if (lres[k].obj) {
        id<MTLLibrary> lib = (__bridge_transfer id<MTLLibrary>)lres[k].obj;
        lres[k].obj = NULL;
        ulibs[(NSUInteger)u] = lib;
        lib_cache_put(d, usrc[(NSUInteger)u], ubytes[u], lib);
      } else {
        lib_fail[u] = k + 1;
      }
    }
    int rc = PION_GPU_OK;
    for (int i = 0; i < n && rc == PION_GPU_OK; i++) {
      int k = lib_fail[src_of[i]];
      if (k) {
        rc = lres[k - 1].rc;
        *failed = i;
        pgb_set_err(err, lres[k - 1].msg ? lres[k - 1].msg : "msl: compile failed");
      }
    }
    for (int k = 0; k < nneed; k++) {
      free(lres[k].msg);
    }
    if (rc != PION_GPU_OK) {
      return rc;
    }
    /* Every source compiled: build the pipeline states concurrently. */
    pg_result pres[PION_GPU_MAX_BATCH_PIPELINES];
    memset(pres, 0, sizeof pres);
    {
      NSArray *libs = [ulibs copy];
      const int *srcp = src_of;
      pg_result *pp = pres;
      dispatch_apply((size_t)n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        @autoreleasepool {
          if (cancelled && cancelled(ctx)) {
            pp[i].rc = PION_GPU_E_INVALID_HANDLE;
            return;
          }
          pp[i].rc = build_pipeline(d, (id<MTLLibrary>)libs[(NSUInteger)srcp[i]], &pds[i], &pp[i].obj,
                                    ub_min_size + i * (PION_GPU_MAX_BINDING_SLOT + 1), &pp[i].msg);
        }
      });
    }
    for (int i = 0; i < n; i++) {
      if (rc == PION_GPU_OK && pres[i].rc != PION_GPU_OK) {
        rc = pres[i].rc;
        *failed = i;
        pgb_set_err(err, pres[i].msg ? pres[i].msg : "pipeline: creation failed");
      }
      free(pres[i].msg);
    }
    for (int i = 0; i < n; i++) {
      if (rc == PION_GPU_OK) {
        out[i] = pres[i].obj;
      } else if (pres[i].obj) {
        pgb_pipeline_free(NULL, pres[i].obj);
      }
    }
    if (rc == PION_GPU_OK) {
      archive_flush_if_dirty(d);
    }
    return rc;
  }
}

int pgb_pipelines_new(void *dev, const pgb_pipeline_desc *pds, int n, void **out, int64_t *ub_min_size,
                      int *failed, char **err) {
  return build_batch((__bridge PGDevice *)dev, pds, n, out, ub_min_size, NULL, NULL, failed, err);
}

const int pgb_free_needs_device_thread = 0; /* reference counts, no context */

/* A job shares the whole PGDevice: closing the device only drops the core's reference to it. */
int pgb_job_open(void *dev, void **job, char **err) {
  (void)err;
  PGDevice *d = (__bridge PGDevice *)dev;
  *job = (__bridge_retained void *)d;
  return PION_GPU_OK;
}

void pgb_job_close(void *job) {
  @autoreleasepool {
    PGDevice *d = (__bridge_transfer PGDevice *)job;
    (void)d;
  }
}

int pgb_job_compile(void *job, const pgb_pipeline_desc *pds, int n, void **out, int64_t *ub_min_size,
                    pgb_cancelled_fn cancelled, void *ctx, int *failed, char **err) {
  return build_batch((__bridge PGDevice *)job, pds, n, out, ub_min_size, cancelled, ctx, failed, err);
}

void pgb_job_discard(void *job, void **pipes, int n) {
  for (int i = 0; i < n; i++) {
    pgb_pipeline_free(job, pipes[i]);
    pipes[i] = NULL;
  }
}

int pgb_job_adopt(void *dev, void **pipes, int n, char **err) {
  (void)dev;
  (void)pipes;
  (void)n;
  (void)err;
  return PION_GPU_OK;
}

void pgb_pipeline_free(void *dev, void *pipe) {
  (void)dev;
  @autoreleasepool {
    PGPipeline *p = (__bridge_transfer PGPipeline *)pipe;
    (void)p;
  }
}

/* ---- Render pass ---- */

static int encode_render_pass(PGDevice *d, PGRenderTarget *r, id<MTLCommandBuffer> cb,
                              const pgb_pass *pass, const pgb_draw *draws, int n,
                              BOOL mark_inflight, char **err) {
  /* First pass: build every 4-byte-aligned copy needed for misaligned u16 index ranges BEFORE
   * opening the render encoder or mutating any state, so an OOM encodes nothing into `cb`. */
  NSMutableDictionary<NSNumber *, id<MTLBuffer>> *aligned_ibs = nil;
  for (int i = 0; i < n; i++) {
    const pgb_draw *dr = &draws[i];
    if (dr->count == 0 || dr->instance_count == 0 || (dr->has_scissor && (dr->sw == 0 || dr->sh == 0)) ||
        !dr->index_buffer) {
      continue;
    }
    NSUInteger isz = dr->index_is_u32 ? 4 : 2;
    NSUInteger off = (NSUInteger)dr->first * isz;
    if (off % 4 != 0) {
      if (PG_TAKE_FAIL_INDEX_COPY()) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
      id<MTLBuffer> src = ((__bridge PGBuffer *)dr->index_buffer)->buf;
      id<MTLBuffer> copy = [d->dev newBufferWithBytes:(const unsigned char *)src.contents + off
                                               length:(NSUInteger)dr->count * isz
                                              options:MTLResourceStorageModeShared];
      if (!copy) {
        return PION_GPU_E_OUT_OF_MEMORY;
      }
      if (!aligned_ibs) {
        aligned_ibs = [NSMutableDictionary new];
      }
      aligned_ibs[@(i)] = copy;
    }
  }

  BOOL clear_c = pass->has_clear_color || r->color_uninit;
  MTLClearColor cc = pass->has_clear_color
                         ? MTLClearColorMake(pass->clear_color[0], pass->clear_color[1],
                                             pass->clear_color[2], pass->clear_color[3])
                         : MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
  BOOL clear_d = pass->has_clear_depth || r->depth_uninit;
  double cd = pass->has_clear_depth ? pass->clear_depth : 1.0;
  id<MTLRenderCommandEncoder> enc =
      [cb renderCommandEncoderWithDescriptor:pass_desc(r, clear_c, cc, clear_d, cd)];
  if (!enc) {
    pgb_set_err(err, "failed to create Metal render command encoder (host_cmd may already have an active encoder)");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  PG_RECORD_LOAD_ACTIONS(r->color != nil, clear_c, r->depth != nil, clear_d);
  [enc setViewport:(MTLViewport){pass->vx, pass->vy, pass->vw, pass->vh, 0.0, 1.0}];
  MTLScissorRect full = {0, 0, (NSUInteger)r->w, (NSUInteger)r->h};
  PGPipeline *cur = nil;
  for (int i = 0; i < n; i++) {
    const pgb_draw *dr = &draws[i];
    if (dr->count == 0 || dr->instance_count == 0 || (dr->has_scissor && (dr->sw == 0 || dr->sh == 0))) {
      continue;
    }
    PGPipeline *p = (__bridge PGPipeline *)dr->pipeline;
    if (p != cur) {
      [enc setRenderPipelineState:p->pso];
      [enc setDepthStencilState:p->dss];
      [enc setCullMode:p->cull];
      [enc setFrontFacingWinding:p->winding];
      [enc setDepthBias:p->bias slopeScale:p->slope clamp:0.0f];
      cur = p;
    }
    [enc setScissorRect:dr->has_scissor ? (MTLScissorRect){(NSUInteger)dr->sx, (NSUInteger)dr->sy,
                                                           (NSUInteger)dr->sw, (NSUInteger)dr->sh}
                                        : full];
    for (int k = 0; k < dr->n_vertex_buffers; k++) {
      PGBuffer *vb = (__bridge PGBuffer *)dr->vertex_buffers[k];
      if (mark_inflight) {
        vb->dirty_inflight = YES;
      }
      [enc setVertexBuffer:vb->buf
                    offset:0
                   atIndex:(NSUInteger)(PG_VERTEX_BUFFER_INDEX + k)];
    }
    for (int u = 0; u < dr->n_uniforms; u++) {
      PGBuffer *ub = (__bridge PGBuffer *)dr->uniform_buffer[u];
      if (mark_inflight) {
        ub->dirty_inflight = YES;
      }
      [enc setVertexBuffer:ub->buf offset:0 atIndex:(NSUInteger)dr->uniform_slot[u]];
      [enc setFragmentBuffer:ub->buf offset:0 atIndex:(NSUInteger)dr->uniform_slot[u]];
    }
    for (int t = 0; t < dr->n_textures; t++) {
      id<MTLTexture> tx = ((__bridge PGTexture *)dr->textures[t].texture)->tex;
      id<MTLSamplerState> sm = ((__bridge PGSampler *)dr->textures[t].sampler)->state;
      [enc setVertexTexture:tx atIndex:(NSUInteger)dr->textures[t].tex_slot];
      [enc setFragmentTexture:tx atIndex:(NSUInteger)dr->textures[t].tex_slot];
      [enc setVertexSamplerState:sm atIndex:(NSUInteger)dr->textures[t].samp_slot];
      [enc setFragmentSamplerState:sm atIndex:(NSUInteger)dr->textures[t].samp_slot];
    }
    if (dr->index_buffer) {
      PGBuffer *ib_obj = (__bridge PGBuffer *)dr->index_buffer;
      id<MTLBuffer> copy = aligned_ibs ? aligned_ibs[@(i)] : nil;
      id<MTLBuffer> ib = copy ? copy : ib_obj->buf;
      NSUInteger isz = dr->index_is_u32 ? 4 : 2;
      NSUInteger off = copy ? 0 : (NSUInteger)dr->first * isz;
      if (!copy && mark_inflight) {
        ib_obj->dirty_inflight = YES;
      }
      [enc drawIndexedPrimitives:cur->prim
                      indexCount:(NSUInteger)dr->count
                       indexType:dr->index_is_u32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                     indexBuffer:ib
               indexBufferOffset:off
                   instanceCount:(NSUInteger)dr->instance_count];
    } else {
      [enc drawPrimitives:cur->prim
              vertexStart:(NSUInteger)dr->first
              vertexCount:(NSUInteger)dr->count
            instanceCount:(NSUInteger)dr->instance_count];
    }
  }
  [enc endEncoding];
  r->color_uninit = NO;
  r->depth_uninit = NO;
  return PION_GPU_OK;
}

int pgb_render_pass(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)pass, (void)draws, (void)n;
  pgb_set_err(err, "synchronous render_pass is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGRenderTarget *r = (__bridge PGRenderTarget *)rtp;
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    int rc = encode_render_pass(d, r, cb, pass, draws, n, NO, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    return finish(cb, err);
  }
#endif
}

int pgb_render_pass_host(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                         void *host_cmd, char **err) {
  if (!host_cmd) {
    pgb_set_err(err, "host_cmd must be a non-NULL MTLCommandBuffer");
    return PION_GPU_E_INVALID_ARGUMENT;
  }
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGRenderTarget *r = (__bridge PGRenderTarget *)rtp;
    id obj = (__bridge id)host_cmd;
    if (!conforms_named(obj, "MTLCommandBuffer")) {
      pgb_set_err(err, "host_cmd does not conform to MTLCommandBuffer");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    id<MTLCommandBuffer> cb = (id<MTLCommandBuffer>)obj;
    if (PG_TAKE_FORCE_DEV_MISMATCH() || cb.device != d->dev) {
      pgb_set_err(err, "host_cmd belongs to a different Metal device");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    if (!cb.retainedReferences) {
      pgb_set_err(err, "host_cmd must retain its references");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    MTLCommandBufferStatus st = cb.status;
    if (st != MTLCommandBufferStatusNotEnqueued && st != MTLCommandBufferStatusEnqueued) {
      pgb_set_err(err, "host_cmd is not open for encoding");
      return PION_GPU_E_INVALID_ARGUMENT;
    }
    return encode_render_pass(d, r, cb, pass, draws, n, YES, err);
  }
}

#ifndef PION_GPU_HOST_ONLY
/* Top-down copy of the color texture's level 0, `bpp` bytes per pixel. */
static int read_color(void *dev, void *rtp, int w, int h, int bpp, unsigned char *out, char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGRenderTarget *r = (__bridge PGRenderTarget *)rtp;
    NSUInteger row = (NSUInteger)w * (NSUInteger)bpp, total = row * (NSUInteger)h;
    id<MTLBuffer> staging = [d->dev newBufferWithLength:total options:MTLResourceStorageModeShared];
    if (!staging) {
      return PION_GPU_E_OUT_OF_MEMORY;
    }
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:r->color->tex
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake((NSUInteger)w, (NSUInteger)h, 1)
                        toBuffer:staging
               destinationOffset:0
          destinationBytesPerRow:row
        destinationBytesPerImage:total];
    [blit endEncoding];
    int rc = finish(cb, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    /* Row 0 of a Metal texture is the top of the image. */
    memcpy(out, staging.contents, total);
    return PION_GPU_OK;
  }
}
#endif

int pgb_read_rgba8(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)w, (void)h, (void)out;
  pgb_set_err(err, "readback is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  return read_color(dev, rtp, w, h, 4, out, err);
#endif
}

int pgb_read_rgba16f(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
#ifdef PION_GPU_HOST_ONLY
  (void)dev, (void)rtp, (void)w, (void)h, (void)out;
  pgb_set_err(err, "readback is disabled under PION_GPU_HOST_ONLY");
  return PION_GPU_E_UNSUPPORTED;
#else
  return read_color(dev, rtp, w, h, 8, out, err);
#endif
}
