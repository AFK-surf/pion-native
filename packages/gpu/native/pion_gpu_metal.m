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
 * (`__bridge_retained`), released by the matching `*_free`. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "pion_gpu_backend.h"

#include <stdlib.h>
#include <string.h>

#if !__has_feature(objc_arc)
#error "pion_gpu_metal.m must be compiled with -fobjc-arc"
#endif

#define PG_VERTEX_BUFFER_INDEX 16 /* stream k at 16 + k */
_Static_assert(PG_VERTEX_BUFFER_INDEX + PION_GPU_MAX_VERTEX_BUFFERS <= 31,
               "vertex buffer streams must fit Metal's 31 buffer slots");

@interface PGDevice : NSObject {
 @public
  id<MTLDevice> dev;
  id<MTLCommandQueue> queue;
}
@end
@implementation PGDevice
@end

@interface PGBuffer : NSObject {
 @public
  id<MTLBuffer> buf;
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

/* Commits and waits; a failed command buffer is a lost device. */
static int finish(id<MTLCommandBuffer> cb, char **err) {
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status == MTLCommandBufferStatusError) {
    set_err_ns(err, "command buffer failed", cb.error);
    return PION_GPU_E_DEVICE_LOST;
  }
  return PION_GPU_OK;
}

int pgb_device_new(void **out, pgb_caps *caps, char **err) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
      pgb_set_err(err, "Metal unavailable: no default device");
      return PION_GPU_E_UNSUPPORTED;
    }
    PGDevice *d = [PGDevice new];
    d->dev = dev;
    d->queue = [dev newCommandQueue];
    if (!d->queue) {
      pgb_set_err(err, "Metal unavailable: cannot create a command queue");
      return PION_GPU_E_UNSUPPORTED;
    }
    caps->max_texture_dim = 16384;
    caps->float_targets = 1;
    caps->float_msaa = [dev supportsTextureSampleCount:4] ? 1 : 0;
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
    *out = (__bridge_retained void *)b;
    return PION_GPU_OK;
  }
}

int pgb_buffer_write(void *dev, void *buf, size_t offset, const void *data, size_t len) {
  (void)dev;
  PGBuffer *b = (__bridge PGBuffer *)buf;
  /* No pass is in flight: every pass completes before its call returns. */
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
    size_t row = (size_t)w * (size_t)texel_size(fmt), total = row * (size_t)h;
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
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGTexture *t = (__bridge PGTexture *)tex;
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:t->tex];
    [blit endEncoding];
    return finish(cb, err);
  }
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
    return [dev supportsFamily:MTLGPUFamilyApple3] || [dev supportsFamily:MTLGPUFamilyMac2];
  }
  return NO;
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
      if (samples > 1) {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color_format(fmt)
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
    }
    if (depth_fmt != PION_GPU_FMT_NONE) {
      /* Both depth formats are Depth32Float here (24-bit depth is not on every Apple GPU). */
      MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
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
    /* Clear to zero (depth to 1) so a new target never shows earlier memory. */
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc =
        [cb renderCommandEncoderWithDescriptor:pass_desc(r, YES, MTLClearColorMake(0, 0, 0, 0), YES, 1.0)];
    [enc endEncoding];
    int rc = finish(cb, err);
    if (rc != PION_GPU_OK) {
      return rc;
    }
    *color = r->color ? (__bridge void *)r->color : NULL; /* owned by the render target */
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

int pgb_pipeline_new(void *dev, const pgb_pipeline_desc *pd, void **out, int64_t *ub_min_size,
                     char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    if (!pd->msl_source[0]) {
      pgb_set_err(err, "the metal backend needs msl_source");
      return PION_GPU_E_SHADER_COMPILE;
    }
    NSError *e = nil;
    NSString *src = [NSString stringWithUTF8String:pd->msl_source];
    if (!src) {
      pgb_set_err(err, "msl_source is not valid UTF-8");
      return PION_GPU_E_SHADER_COMPILE;
    }
    id<MTLLibrary> lib = [d->dev newLibraryWithSource:src options:nil error:&e];
    if (!lib) {
      set_err_ns(err, "msl", e);
      return PION_GPU_E_SHADER_COMPILE;
    }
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
    if (@available(macOS 13.0, iOS 16.0, *)) {
      MTLAutoreleasedRenderPipelineReflection refl = nil;
      p->pso = [d->dev newRenderPipelineStateWithDescriptor:rd
                                                    options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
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
                                                    options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo
                                                 reflection:&refl
                                                      error:&e];
      if (p->pso && refl) {
        record_arguments(refl.vertexArguments, ub_min_size);
        record_arguments(refl.fragmentArguments, ub_min_size);
        have_refl = 1;
      }
#pragma clang diagnostic pop
    }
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
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = pd->depth_test ? compare_fn(pd->depth_compare) : MTLCompareFunctionAlways;
    dd.depthWriteEnabled = pd->depth_write ? YES : NO;
    p->dss = [d->dev newDepthStencilStateWithDescriptor:dd];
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

void pgb_pipeline_free(void *dev, void *pipe) {
  (void)dev;
  @autoreleasepool {
    PGPipeline *p = (__bridge_transfer PGPipeline *)pipe;
    (void)p;
  }
}

/* ---- Render pass ---- */

int pgb_render_pass(void *dev, void *rtp, const pgb_pass *pass, const pgb_draw *draws, int n,
                    char **err) {
  @autoreleasepool {
    PGDevice *d = (__bridge PGDevice *)dev;
    PGRenderTarget *r = (__bridge PGRenderTarget *)rtp;
    MTLClearColor cc = MTLClearColorMake(pass->clear_color[0], pass->clear_color[1],
                                         pass->clear_color[2], pass->clear_color[3]);
    id<MTLCommandBuffer> cb = [d->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc =
        [cb renderCommandEncoderWithDescriptor:pass_desc(r, pass->has_clear_color ? YES : NO, cc,
                                                         pass->has_clear_depth ? YES : NO,
                                                         pass->clear_depth)];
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
        [enc setVertexBuffer:((__bridge PGBuffer *)dr->vertex_buffers[k])->buf
                      offset:0
                     atIndex:(NSUInteger)(PG_VERTEX_BUFFER_INDEX + k)];
      }
      for (int u = 0; u < dr->n_uniforms; u++) {
        id<MTLBuffer> b = ((__bridge PGBuffer *)dr->uniform_buffer[u])->buf;
        [enc setVertexBuffer:b offset:0 atIndex:(NSUInteger)dr->uniform_slot[u]];
        [enc setFragmentBuffer:b offset:0 atIndex:(NSUInteger)dr->uniform_slot[u]];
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
        id<MTLBuffer> ib = ((__bridge PGBuffer *)dr->index_buffer)->buf;
        NSUInteger isz = dr->index_is_u32 ? 4 : 2;
        NSUInteger off = (NSUInteger)dr->first * isz;
        if (off % 4 != 0) {
          /* Index buffer offsets must be 4-byte aligned: draw from a copy of the range. */
          ib = [d->dev newBufferWithBytes:(const unsigned char *)ib.contents + off
                                   length:(NSUInteger)dr->count * isz
                                  options:MTLResourceStorageModeShared];
          if (!ib) {
            [enc endEncoding];
            return PION_GPU_E_OUT_OF_MEMORY;
          }
          off = 0;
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
    return finish(cb, err);
  }
}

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

int pgb_read_rgba8(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
  return read_color(dev, rtp, w, h, 4, out, err);
}

int pgb_read_rgba16f(void *dev, void *rtp, int w, int h, unsigned char *out, char **err) {
  return read_color(dev, rtp, w, h, 8, out, err);
}
