// One export: FFmpeg takes the container apart, runs the filters, does the sound and writes the MP4;
// the pictures are decoded and encoded by the browser where it can, else by FFmpeg.

import { COPY, CUT_SHORT, FfmpegError, FRAME_COUNT, NO_MEMORY, NO_PICTURE, NO_SOUND, STEP } from './ffmpeg.js';
import { bridgeRangeMatches, browserError, colorSpaceOf, isMadeRgb, isShortOfBlue, matrixOf, normalizeBridgeChunk, RGB, videoSpsInfo, Decoder, decoderFor, encoderFor, nextEncoder, rememberBrokenEncoder, rememberGoodEncoder, simplerEncoder } from './codecs.js';
import { STALL_QUEUE, STALL_TICK_MS, StallWatch } from './stall.js';
import { AUDIO_BIT_RATE, audioFilters, coversAt, CUT_NEAR_US, cutWindow, framesUntil, jobCovers, jobParts, jobViews, keepsPixels, layered, lengthUs, mpeg4Rate, OTHER_PRIMARIES, outputRate, overlayLayout, SOUND_RATE, surfaceReadSize, videoBitRate, videoFilters } from './edit.js';
import { AHEAD_US, ENOUGH } from './pace.js';
import { cardFor, ExportCard, isFirefox, isWebKit } from './card.js';
import { framesOf, Timeline } from './timeline.js';
import { mixFor, openDenoisedSound, pullOwnSound } from './mix.js';
import { Sides } from './side.js';
import { SoundEncoder } from './sound-encoder.js';
import { mayBreakOff } from './whole.js';
import { probeBridgeFullRange } from './copy.js';

// WebCodecs' names for pixel formats, and FFmpeg's.
const FORMATS = {
  I420: 'yuv420p', I420P10: 'yuv420p10le', I420P12: 'yuv420p12le', I422: 'yuv422p', I422P10: 'yuv422p10le',
  I444: 'yuv444p', I444P10: 'yuv444p10le', NV12: 'nv12', RGBA: 'rgba', RGBX: 'rgb0', BGRA: 'bgra', BGRX: 'bgr0',
};
// FFmpeg's AVColorSpace; 2 is "not known".
const MATRICES = { rgb: 0, bt709: 1, bt470bg: 5, smpte170m: 6, 'bt2020-ncl': 9 };

// FFmpeg's AVColorPrimaries, of those WebCodecs has names for.
const PRIMARIES = { 1: 'bt709', 5: 'bt470bg', 6: 'smpte170m', 9: 'bt2020', 12: 'smpte432' };

const SRGB = { primaries: 1, transfer: 1 };
const UNKNOWN = { primaries: 2, transfer: 2 };

// Lets messages (a cancel) in between long stretches of work; timers would wait 4 ms each.
const channel = new MessageChannel();
const breathing = [];
channel.port1.onmessage = () => {
  const next = breathing.shift();
  if (breathing.length === 0) channel.port1.unref?.();
  next();
};
channel.port1.unref?.();
channel.port2.unref?.();
export const breathe = () =>
  new Promise((resolve) => {
    if (breathing.length === 0) channel.port1.ref?.();
    breathing.push(resolve);
    channel.port2.postMessage(0);
  });

/** Wakes the loop when a decoder or encoder has moved on. */
export class Bell {
  ring = () => {
    this.rung = true;
    this.wake?.();
  };

  async wait() {
    if (!this.rung) {
      await new Promise((resolve) => {
        this.wake = resolve;
      });
    }
    this.rung = false;
    this.wake = null;
  }
}

const READ_STRIP_ROWS = 256;

/** Zeroes and releases a GPU 2D/WebGL scratch object so its backing textures and context are freed immediately. */
export function clearScratch(scratch) {
  if (!scratch) return;
  if (scratch.gl) {
    const { gl } = scratch;
    if (!gl.isContextLost()) {
      if (scratch.glFbo) gl.deleteFramebuffer(scratch.glFbo);
      if (scratch.glMidTex) gl.deleteTexture(scratch.glMidTex);
      if (scratch.glTex) gl.deleteTexture(scratch.glTex);
      if (scratch.glProg) gl.deleteProgram(scratch.glProg);
      gl.getExtension('WEBGL_lose_context')?.loseContext();
    }
  }
  if (scratch.glCanvas) scratch.glCanvas.width = scratch.glCanvas.height = 0;
  if (scratch.canvas) scratch.canvas.width = scratch.canvas.height = 0;
  scratch.ctx = null;
  scratch.canvas = null;
  scratch.gl = null;
  scratch.glCanvas = null;
  scratch.glTex = null;
  scratch.glTexW = 0;
  scratch.glTexH = 0;
  scratch.glMidTex = null;
  scratch.glMidW = 0;
  scratch.glMidH = 0;
  scratch.glFbo = null;
  scratch.glProg = null;
  scratch.glLoc = null;
  scratch.glLimits = null;
  scratch.readBuf = null;
  scratch.hBuf = null;
  scratch.xPlan = null;
}

const SCALE_VERT = `#version 300 es
void main() {
  const vec2 p[3] = vec2[3](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);
}`;

// 1D separable bicubic pass (B=0, C=0.6, identical to FFmpeg swscale bicubic and shaders.js BICUBIC).
// Supports both full-frame and sub-strip scaling via uTotalDim / uOutOffset / uSrcOffset / uStripRows.
const SCALE_FRAG = `#version 300 es
precision highp float;
precision highp int;
uniform sampler2D uTex;
uniform vec2 uTotalDim; // (totalSrcDim, totalOutDim) along the active axis
uniform int uVertical;
uniform int uOutOffset;
uniform int uSrcOffset;
uniform int uStripRows;
out vec4 outColor;
float bicubic(float x) {
  x = abs(x);
  if (x < 1.0) return 1.0 + x * x * (1.4 * x - 2.4);
  return x < 2.0 ? 2.4 + x * (-4.8 + x * (3.0 - 0.6 * x)) : 0.0;
}
void main() {
  float srcDim = uTotalDim.x;
  float outDim = uTotalDim.y;
  float coord = (uVertical == 0 ? gl_FragCoord.x : gl_FragCoord.y) + float(uOutOffset);
  int fixedCoord = int(floor(uVertical == 0 ? gl_FragCoord.y : gl_FragCoord.x));
  float scale = max(1.0, srcDim / outDim);
  float centre = (coord / outDim) * srcDim - 0.5;
  float reach = scale * 2.0;
  int first = int(floor(centre - reach)) + 1;
  int last = int(ceil(centre + reach)) - 1;
  int maxGlobal = int(srcDim) - 1;
  int maxLocal = (uVertical == 0 ? int(srcDim) : uStripRows) - 1;
  vec3 sum = vec3(0.0);
  float all = 0.0;
  for (int i = first; i <= last; i++) {
    float w = bicubic((float(i) - centre) / scale);
    if (w == 0.0) continue;
    int clamped = clamp(clamp(i, 0, maxGlobal) - uSrcOffset, 0, maxLocal);
    ivec2 tc = uVertical == 0 ? ivec2(clamped, fixedCoord) : ivec2(fixedCoord, clamped);
    sum += w * texelFetch(uTex, tc, 0).rgb;
    all += w;
  }
  outColor = vec4(clamp(sum / all, 0.0, 1.0), 1.0);
}`;

function ensureScaleGl(scratch, canvasW, canvasH) {
  if (scratch.glFailed) return false;
  if (scratch.gl && !scratch.gl.isContextLost()) return true;
  if (scratch.glCanvas) scratch.glCanvas.width = scratch.glCanvas.height = 0;
  scratch.glCanvas = new OffscreenCanvas(Math.min(canvasW, 256), Math.min(canvasH, 256));
  const gl = scratch.glCanvas.getContext('webgl2', { antialias: false, depth: false, stencil: false, alpha: true, preserveDrawingBuffer: false });
  if (!gl) {
    scratch.glFailed = true;
    return false;
  }
  const compile = (type, src) => {
    const sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
      gl.deleteShader(sh);
      return null;
    }
    return sh;
  };
  const vs = compile(gl.VERTEX_SHADER, SCALE_VERT);
  const fs = compile(gl.FRAGMENT_SHADER, SCALE_FRAG);
  const prog = vs && fs ? gl.createProgram() : null;
  if (!prog) {
    if (vs) gl.deleteShader(vs);
    if (fs) gl.deleteShader(fs);
    scratch.glFailed = true;
    return false;
  }
  gl.attachShader(prog, vs);
  gl.attachShader(prog, fs);
  gl.linkProgram(prog);
  gl.deleteShader(vs);
  gl.deleteShader(fs);
  if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
    gl.deleteProgram(prog);
    scratch.glFailed = true;
    return false;
  }
  const mkTex = () => {
    const t = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    return t;
  };
  const tex = mkTex();
  const midTex = mkTex();
  const fbo = gl.createFramebuffer();
  const maxTex = gl.getParameter(gl.MAX_TEXTURE_SIZE) || 4096;
  const maxVp = gl.getParameter(gl.MAX_VIEWPORT_DIMS) || [maxTex, maxTex];
  const maxRb = gl.getParameter(gl.MAX_RENDERBUFFER_SIZE) || maxTex;
  gl.pixelStorei(gl.PACK_ALIGNMENT, 1);
  gl.useProgram(prog);
  gl.uniform1i(gl.getUniformLocation(prog, 'uTex'), 0);
  scratch.gl = gl;
  scratch.glProg = prog;
  scratch.glTex = tex;
  scratch.glTexW = 0;
  scratch.glTexH = 0;
  scratch.glMidTex = midTex;
  scratch.glMidW = 0;
  scratch.glMidH = 0;
  scratch.glFbo = fbo;
  scratch.glLimits = { maxTex, maxVpW: maxVp[0] || maxTex, maxVpH: maxVp[1] || maxTex, maxRb };
  scratch.glLoc = {
    uTotalDim: gl.getUniformLocation(prog, 'uTotalDim'),
    uVertical: gl.getUniformLocation(prog, 'uVertical'),
    uOutOffset: gl.getUniformLocation(prog, 'uOutOffset'),
    uSrcOffset: gl.getUniformLocation(prog, 'uSrcOffset'),
    uStripRows: gl.getUniformLocation(prog, 'uStripRows'),
  };
  return !gl.isContextLost();
}

/**
 * Downscales one strip (`srcW x texH`, valid rows `sRows` covering source `[sy0, sy0 + sRows)`) of the tone-mapped
 * sRGB `scratch.canvas` to output rows `[oy0, oy1)` of `dstW x dstH` on the GPU using 2-pass separable `BICUBIC`
 * (`B=0, C=0.6`, matching FFmpeg `swscale`), checking device limits and `gl.getError()` before committing any cache
 * dimensions or reporting success.
 */
function downscaleStripViaWebGL(ff, plane, scratch, srcW, srcH, sy0, sRows, texH, dstW, dstH, oy0, oy1, canvasH) {
  if (!ensureScaleGl(scratch, dstW, canvasH)) return false;
  try {
    const { gl, glCanvas, glProg, glTex, glMidTex, glFbo, glLoc, glLimits } = scratch;
    const { maxTex, maxVpW, maxVpH, maxRb } = glLimits;
    const outRows = oy1 - oy0;
    if (
      srcW > maxTex || texH > maxTex || dstW > maxTex || canvasH > maxTex
      || dstW > maxRb || canvasH > maxRb
      || dstW > maxVpW || texH > maxVpH || canvasH > maxVpH
    ) {
      return false;
    }
    while (gl.getError() !== gl.NO_ERROR) {}
    if (glCanvas.width !== dstW || glCanvas.height !== canvasH) {
      glCanvas.width = dstW;
      glCanvas.height = canvasH;
    }
    if (gl.drawingBufferWidth !== dstW || gl.drawingBufferHeight !== canvasH) return false;
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, glTex);
    if (scratch.glTexW === srcW && scratch.glTexH === texH) {
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, scratch.canvas);
    } else {
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, scratch.canvas);
    }
    if (gl.getError() !== gl.NO_ERROR || gl.isContextLost()) {
      scratch.glTexW = scratch.glTexH = 0;
      return false;
    }
    scratch.glTexW = srcW;
    scratch.glTexH = texH;
    if (scratch.glMidW !== dstW || scratch.glMidH !== texH) {
      gl.bindTexture(gl.TEXTURE_2D, glMidTex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, dstW, texH, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
      gl.bindFramebuffer(gl.FRAMEBUFFER, glFbo);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, glMidTex, 0);
      const ok = gl.getError() === gl.NO_ERROR && gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE;
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      if (!ok || gl.isContextLost()) {
        scratch.glMidW = scratch.glMidH = 0;
        return false;
      }
      scratch.glMidW = dstW;
      scratch.glMidH = texH;
    }
    gl.useProgram(glProg);
    // Pass 1: horizontal bicubic (srcW x sRows -> dstW x sRows).
    gl.bindFramebuffer(gl.FRAMEBUFFER, glFbo);
    gl.viewport(0, 0, dstW, sRows);
    gl.bindTexture(gl.TEXTURE_2D, glTex);
    gl.uniform2f(glLoc.uTotalDim, srcW, dstW);
    gl.uniform1i(glLoc.uVertical, 0);
    gl.uniform1i(glLoc.uOutOffset, 0);
    gl.uniform1i(glLoc.uSrcOffset, 0);
    gl.uniform1i(glLoc.uStripRows, sRows);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    // Pass 2: vertical bicubic (dstW x sRows -> dstW x outRows).
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.viewport(0, 0, dstW, outRows);
    gl.bindTexture(gl.TEXTURE_2D, glMidTex);
    gl.uniform2f(glLoc.uTotalDim, srcH, dstH);
    gl.uniform1i(glLoc.uVertical, 1);
    gl.uniform1i(glLoc.uOutOffset, oy0);
    gl.uniform1i(glLoc.uSrcOffset, sy0);
    gl.uniform1i(glLoc.uStripRows, sRows);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    if (gl.getError() !== gl.NO_ERROR || gl.isContextLost()) return false;
    const rowBytes = dstW * 4;
    if (plane.stride === rowBytes) {
      for (let r0 = 0; r0 < outRows; r0 += READ_STRIP_ROWS) {
        const rows = Math.min(READ_STRIP_ROWS, outRows - r0);
        const start = plane.offset + (oy0 + r0) * plane.stride;
        gl.readPixels(0, r0, dstW, rows, gl.RGBA, gl.UNSIGNED_BYTE, ff.heap.subarray(start, start + rows * rowBytes));
      }
    } else {
      const need = Math.min(READ_STRIP_ROWS, outRows) * rowBytes;
      if (!scratch.readBuf || scratch.readBuf.length < need) scratch.readBuf = new Uint8Array(need);
      const buf = scratch.readBuf;
      for (let r0 = 0; r0 < outRows; r0 += READ_STRIP_ROWS) {
        const rows = Math.min(READ_STRIP_ROWS, outRows - r0);
        gl.readPixels(0, r0, dstW, rows, gl.RGBA, gl.UNSIGNED_BYTE, buf);
        for (let r = 0; r < rows; r++) {
          ff.heap.set(buf.subarray(r * rowBytes, (r + 1) * rowBytes), plane.offset + (oy0 + r0 + r) * plane.stride);
        }
      }
    }
    return gl.getError() === gl.NO_ERROR && !gl.isContextLost();
  } catch {
    return false;
  }
}

/** Bicubic kernel matching FFmpeg `swscale` `bicubic` (`B=0, C=0.6`) and `shaders.js` `BICUBIC`. */
function bicubicWeight(x) {
  x = Math.abs(x);
  if (x < 1) return 1 + x * x * (1.4 * x - 2.4);
  return x < 2 ? 2.4 + x * (-4.8 + x * (3 - 0.6 * x)) : 0;
}

/** Precomputes normalized horizontal bicubic tap spans and weights for `srcW` -> `dstW`. */
function horizontalBicubicPlan(scratch, srcW, dstW) {
  if (scratch.xPlan?.srcW === srcW && scratch.xPlan?.dstW === dstW) return scratch.xPlan;
  const scale = Math.max(1, srcW / dstW);
  const reach = scale * 2;
  const offsets = new Int32Array(dstW + 1);
  const idxs = [];
  const weights = [];
  for (let ox = 0; ox < dstW; ox++) {
    offsets[ox] = idxs.length;
    const centre = ((ox + 0.5) / dstW) * srcW - 0.5;
    const first = Math.floor(centre - reach) + 1;
    const last = Math.ceil(centre + reach) - 1;
    const start = idxs.length;
    let sum = 0;
    for (let i = first; i <= last; i++) {
      const w = bicubicWeight((i - centre) / scale);
      if (w === 0) continue;
      idxs.push(i < 0 ? 0 : i >= srcW ? srcW - 1 : i);
      weights.push(w);
      sum += w;
    }
    const inv = 1 / (sum || 1);
    for (let k = start; k < weights.length; k++) weights[k] *= inv;
  }
  offsets[dstW] = idxs.length;
  scratch.xPlan = { srcW, dstW, offsets, idx: Int32Array.from(idxs), w: Float32Array.from(weights) };
  return scratch.xPlan;
}

/** Source row range `[sy0, sy1)` needed by the vertical bicubic filter for output rows `[oy0, oy1)`. */
function bicubicSourceSpan(srcH, dstH, oy0, oy1) {
  const scale = Math.max(1, srcH / dstH);
  const reach = scale * 2;
  const first = Math.floor(((oy0 + 0.5) / dstH) * srcH - 0.5 - reach) + 1;
  const last = Math.ceil(((oy1 - 0.5) / dstH) * srcH - 0.5 + reach) - 1;
  return [Math.max(0, first), Math.min(srcH, last + 1)];
}

/**
 * Downscales one RGBA strip (`srcW x sRows`, covering source rows `[sy0, sy0 + sRows)`) directly into
 * `heap` output rows `[oy0, oy1)` (`dstW` wide) using a 2-pass separable `BICUBIC` (`B=0, C=0.6`) low-pass
 * filter matching FFmpeg `swscale` and the WebGL 2 shader, eliminating aliasing/flicker across all frequencies.
 */
export function bicubicDownscaleStrip(data, srcW, srcH, sy0, sRows, heap, plane, dstW, dstH, oy0, oy1, scratch) {
  const srcStride = srcW * 4;
  const { offsets, idx, w: xw } = horizontalBicubicPlan(scratch, srcW, dstW);
  const need = sRows * dstW * 4;
  if (!scratch.hBuf || scratch.hBuf.length < need) scratch.hBuf = new Float32Array(need);
  const hBuf = scratch.hBuf;
  for (let sr = 0; sr < sRows; sr++) {
    const rowIn = sr * srcStride;
    const rowOut = sr * dstW * 4;
    for (let ox = 0; ox < dstW; ox++) {
      let r = 0, g = 0, b = 0, a = 0;
      for (let k = offsets[ox], end = offsets[ox + 1]; k < end; k++) {
        const p = rowIn + idx[k] * 4;
        const wk = xw[k];
        r += data[p] * wk;
        g += data[p + 1] * wk;
        b += data[p + 2] * wk;
        a += data[p + 3] * wk;
      }
      const d = rowOut + ox * 4;
      hBuf[d] = r <= 0 ? 0 : r >= 255 ? 255 : r;
      hBuf[d + 1] = g <= 0 ? 0 : g >= 255 ? 255 : g;
      hBuf[d + 2] = b <= 0 ? 0 : b >= 255 ? 255 : b;
      hBuf[d + 3] = a <= 0 ? 0 : a >= 255 ? 255 : a;
    }
  }
  const scaleY = Math.max(1, srcH / dstH);
  const reachY = scaleY * 2;
  const hStride = dstW * 4;
  const maxLocal = sRows - 1;
  const yRows = [];
  const yWeights = [];
  for (let oy = oy0; oy < oy1; oy++) {
    const centre = ((oy + 0.5) / dstH) * srcH - 0.5;
    const first = Math.floor(centre - reachY) + 1;
    const last = Math.ceil(centre + reachY) - 1;
    yRows.length = 0;
    yWeights.length = 0;
    let sum = 0;
    for (let i = first; i <= last; i++) {
      const wy = bicubicWeight((i - centre) / scaleY);
      if (wy === 0) continue;
      const gi = i < 0 ? 0 : i >= srcH ? srcH - 1 : i;
      const li = gi - sy0;
      yRows.push((li < 0 ? 0 : li > maxLocal ? maxLocal : li) * hStride);
      yWeights.push(wy);
      sum += wy;
    }
    const inv = 1 / (sum || 1);
    for (let k = 0; k < yWeights.length; k++) yWeights[k] *= inv;
    let dst = plane.offset + oy * plane.stride;
    const nTaps = yRows.length;
    for (let ox = 0; ox < dstW; ox++, dst += 4) {
      const o = ox * 4;
      let r = 0, g = 0, b = 0, a = 0;
      for (let k = 0; k < nTaps; k++) {
        const p = yRows[k] + o;
        const wy = yWeights[k];
        r += hBuf[p] * wy;
        g += hBuf[p + 1] * wy;
        b += hBuf[p + 2] * wy;
        a += hBuf[p + 3] * wy;
      }
      heap[dst] = r <= 0 ? 0 : r >= 255 ? 255 : Math.round(r);
      heap[dst + 1] = g <= 0 ? 0 : g >= 255 ? 255 : Math.round(g);
      heap[dst + 2] = b <= 0 ? 0 : b >= 255 ? 255 : Math.round(b);
      heap[dst + 3] = a <= 0 ? 0 : a >= 255 ? 255 : Math.round(a);
    }
  }
}

const CPU_SCALE_STRIP_ROWS = 64;

/**
 * Reads a format-less hardware surface (e.g. 10-bit HLG/PQ CVPixelBuffer) via GPU 2D canvas instead of slow CPU copyTo.
 * Tone-maps 1:1 unscaled onto `scratch.canvas` (avoiding Canvas 2D GPU downscale aliasing and PQ-space bilinear
 * shifts), then when downscaling uses a 2-pass separable WebGL 2 bicubic low-pass shader (matching FFmpeg `swscale`,
 * zero V8 GC churn, direct `readPixels` into `ff.heap`; split into 2 halves in compact 4K mode to halve GPU scratch)
 * with an identical 2-pass CPU `bicubicDownscaleStrip` fallback whenever WebGL 2 is unavailable or hits a GL error.
 */
function readViaCanvas(ff, [plane], picture, scratch, target = null) {
  if (!scratch || typeof OffscreenCanvas !== 'function') return false;
  const { width: srcW, height: srcH } = picture.visibleRect;
  const dstW = target?.width ?? srcW;
  const dstH = target?.height ?? srcH;
  const isScaled = dstW !== srcW || dstH !== srcH;
  const ensure2d = (w, h) => {
    if (!scratch.ctx || scratch.ctx.isContextLost?.() || scratch.canvas.width !== w || scratch.canvas.height !== h) {
      if (scratch.canvas) scratch.canvas.width = scratch.canvas.height = 0;
      scratch.canvas = new OffscreenCanvas(w, h);
      scratch.ctx = scratch.canvas.getContext('2d', { willReadFrequently: false });
      if (scratch.ctx) scratch.ctx.globalCompositeOperation = 'copy';
    }
    return Boolean(scratch.ctx && !scratch.ctx.isContextLost?.());
  };
  try {
    const canSubRect = (picture.displayWidth ?? srcW) === srcW && (picture.displayHeight ?? srcH) === srcH;
    // In compact mobile mode on 4K+ surfaces, split WebGL bicubic downscaling into 4 horizontal strips with full
    // bicubic apron so GPU 2D canvas + GL texture + FBO memory drops ~75% while producing identical pixels.
    if (isScaled && !scratch.glFailed) {
      const numStrips = scratch.compact && canSubRect && srcW * srcH >= 2_000_000 && dstH >= 128 ? 4 : 1;
      const strips = [];
      let maxSRows = 0;
      let maxOutRows = 0;
      for (let s = 0; s < numStrips; s++) {
        const oy0 = Math.floor((s * dstH) / numStrips);
        const oy1 = Math.floor(((s + 1) * dstH) / numStrips);
        const [sy0, sy1] = numStrips === 1 ? [0, srcH] : bicubicSourceSpan(srcH, dstH, oy0, oy1);
        const sRows = sy1 - sy0;
        const outRows = oy1 - oy0;
        if (sRows > maxSRows) maxSRows = sRows;
        if (outRows > maxOutRows) maxOutRows = outRows;
        strips.push({ oy0, oy1, sy0, sRows });
      }
      if (ensure2d(srcW, maxSRows)) {
        let glOk = true;
        for (const { oy0, oy1, sy0, sRows } of strips) {
          if (numStrips === 1) scratch.ctx.drawImage(picture, 0, 0, srcW, srcH);
          else scratch.ctx.drawImage(picture, 0, sy0, srcW, sRows, 0, 0, srcW, sRows);
          if (!downscaleStripViaWebGL(ff, plane, scratch, srcW, srcH, sy0, sRows, maxSRows, dstW, dstH, oy0, oy1, maxOutRows) || scratch.ctx.isContextLost?.()) {
            glOk = false;
            break;
          }
        }
        if (glOk) return true;
        if (scratch.ctx.isContextLost?.()) {
          clearScratch(scratch);
          return false;
        }
      } else {
        clearScratch(scratch);
        return false;
      }
    }
    // Full-frame 1:1 draw + strip CPU readback (with 2-pass separable bicubic downscale when scaled).
    if (!ensure2d(srcW, srcH)) {
      clearScratch(scratch);
      return false;
    }
    // Canvas 2D maps VideoFrame's visibleRect to (0, 0, srcW, srcH); passing visibleRect.x/y would double-offset.
    scratch.ctx.drawImage(picture, 0, 0, srcW, srcH);
    const outStripRows = isScaled ? Math.min(dstH, CPU_SCALE_STRIP_ROWS) : Math.min(srcH, READ_STRIP_ROWS);
    const rowBytes = srcW * 4;
    for (let oy0 = 0; oy0 < dstH; oy0 += outStripRows) {
      const oy1 = Math.min(dstH, oy0 + outStripRows);
      const [sy0, sy1] = isScaled ? bicubicSourceSpan(srcH, dstH, oy0, oy1) : [oy0, oy1];
      const sRows = sy1 - sy0;
      const { data } = scratch.ctx.getImageData(0, sy0, srcW, sRows);
      if (scratch.ctx.isContextLost?.()) {
        clearScratch(scratch);
        return false;
      }
      if (isScaled) {
        bicubicDownscaleStrip(data, srcW, srcH, sy0, sRows, ff.heap, plane, dstW, dstH, oy0, oy1, scratch);
      } else if (plane.stride === rowBytes) {
        ff.heap.set(data, plane.offset + oy0 * plane.stride);
      } else {
        for (let r = 0; r < sRows; r++) {
          ff.heap.set(data.subarray(r * rowBytes, (r + 1) * rowBytes), plane.offset + (oy0 + r) * plane.stride);
        }
      }
    }
    return true;
  } catch {
    clearScratch(scratch);
    return false;
  }
}

/**
 * Tells whether the graphics card went away. Pictures without a format that wait in its memory are black or white from
 * then on, and neither a copy of them nor `isContextLost` says so. But what was painted there does not come back either.
 */
class Mark {
  constructor() {
    if (typeof OffscreenCanvas !== 'function') return;
    this.ctx = new OffscreenCanvas(256, 256).getContext('2d', { willReadFrequently: false }); // smaller ones may stay off the card
    if (!this.ctx) return;
    this.ctx.fillStyle = '#5a3cc8';
    this.ctx.fillRect(0, 0, 256, 256);
    const painted = this.read();
    if (this.read() === painted) this.painted = painted; // some browsers add noise, against being recognised by it
  }

  read = () => this.ctx.getImageData(128, 128, 1, 1).data.join();

  check() {
    if (this.painted !== undefined && this.read() !== this.painted) throw browserError('decode', new Error('the graphics card went away'));
  }
}

/** Whether `picture` has no format that FFmpeg knows: it lies on the graphics card, and can only be had as RGB. */
export const isSurface = ({ format }) => !FORMATS[format];

/**
 * Gives a picture of the browser's decoder to the filters of `job`; `hdr`, `matrix`, `fullRange`, `onlyBrowser` and `isSquashed` (`decoderFor`) are
 * those of its stream, `wide` its primaries where they are to be changed.
 */
export async function push(ff, job, picture, ptsUs, durationUs, { hdr, matrix, fullRange: isFullFilm, onlyBrowser, isSquashed = false, wide }, scratch = null, target = null) {
  const { width: srcW, height: srcH } = picture.visibleRect;
  const isRgb = isMadeRgb(picture, { hdr, matrix, onlyBrowser }); // throws where FFmpeg is to decode
  const surface = isSurface(picture);
  const format = surface ? 'RGBA' : picture.format;
  const scaled = surface && target !== null && target.width > 0 && target.height > 0 && target.width <= srcW && target.height <= srcH && (target.width < srcW || target.height < srcH) ? target : null;
  let layout = job.frame(FORMATS[format], scaled ? scaled.width : srcW, scaled ? scaled.height : srcH);
  let wasScaled = scaled !== null;
  if (!surface || !readViaCanvas(ff, layout, picture, scratch, scaled)) {
    if (scaled) {
      layout = job.frame(FORMATS[format], srcW, srcH);
      wasScaled = false;
    }
    const options = { layout, rect: picture.visibleRect };
    if (format !== picture.format) options.format = format;
    // Another job may make the memory grow meanwhile, which leaves the copy in the old one.
    for (let heap = null; heap !== ff.heap; ) {
      heap = ff.heap;
      await picture.copyTo(heap, options).catch((error) => {
        if (heap === ff.heap) throw browserError('decode', error);
      });
    }
  }
  const { matrix: named, fullRange } = picture.colorSpace;
  // As RGBA the browser gives it in sRGB, whatever it was.
  const { primaries, transfer } = format === 'RGBA' && (hdr || wide) ? SRGB : (hdr ?? wide ?? UNKNOWN);
  // Browsers guess where a file does not say it, each in its way, and Safari says BT.709 even where the file names another
  // one. So it is as the file has it, as when FFmpeg decodes; the browser is asked only where that is not known.
  let said = matrix < 1 || (named === 'rgb' && !isRgb) ? (MATRICES[named] ?? 2) : matrix;
  // Pre-scaling a surface below 720 px tall would make `yuv_of` switch an unspecified/BT.2020 matrix from BT.709 to BT.601;
  // preserve the source-height matrix choice so scaled and unscaled paths match identically.
  if (wasScaled && ![1, 5, 6].includes(said)) said = srcH >= 720 ? 1 : 6;
  // RGB is full range whatever the browser says of the film, unless its decoder squashed it.
  const isFull = RGB.test(format) ? !(isRgb && isSquashed) : (fullRange ?? false);
  // What is made of full range has all its blue.
  const isShort = isRgb && !isFullFilm && (await isShortOfBlue());
  job.push(ptsUs, durationUs, said, isFull, primaries, transfer, isShort);
}

/** The planes of a yuv420p picture in `heap`, one after the other with nothing between their rows. */
export function packed(heap, { planes }, { width, height }) {
  const out = new Uint8Array((width * height * 3) / 2);
  let at = 0;
  for (const [i, { offset, stride }] of planes.entries()) {
    const [w, h] = i === 0 ? [width, height] : [width / 2, height / 2];
    for (let from = offset; from < offset + h * stride; from += stride, at += w) out.set(heap.subarray(from, from + w), at);
  }
  return out;
}

/** What the browser is told of the colours of FFmpeg's pictures, by FFmpeg's numbers. */
export const spaceOf = (matrix, primaries) => ({
  matrix: matrix === 1 ? 'bt709' : 'smpte170m', primaries: PRIMARIES[primaries] ?? 'bt709', transfer: 'bt709', fullRange: false,
});

/**
 * What the filters gave, as a picture of the browser. FFmpeg's planes lie anywhere in its memory; Safari's encoder
 * takes wrong colours from such a layout, so they are packed. Its primaries are those of `stream`, as in the file.
 */
export function pictureOf(ff, f, size, stream, timestamp, duration) {
  const bytes = packed(ff.heap, f, size);
  return new VideoFrame(bytes, {
    format: 'I420', codedWidth: size.width, codedHeight: size.height, timestamp, duration, transfer: [bytes.buffer],
    colorSpace: spaceOf(f.matrix, stream.primaries),
  });
}

/**
 * What a job needs to know of each file: `{ blob, info, config, sound, number }` of `sources` with its `stream`, and the
 * `decoder` of the browser where that is to decode. `ofPart` says which one a part of the edit is from; `joined`: all
 * are brought to the same colours and sound, which a caller can also ask for of a single one; `stream`: what the result says of its colours.
 */
export async function inputsOf(sources, edit, prefer = {}, { likeJoined = false } = {}) {
  const joined = (likeJoined || edit.canvas !== null) && sources.every((one) => one.info.video !== null);
  const inputs = await Promise.all(sources.map(async (source) => {
    const { info, config } = source;
    let stream = info.video === null ? null : info.streams[info.video];
    if (joined && !stream.hdr && OTHER_PRIMARIES.includes(stream.primaries)) stream = { ...stream, wide: { primaries: stream.primaries, transfer: 1 } };
    return { ...source, stream, decoder: stream === null || prefer.decode === 'ffmpeg' ? null : await decoderFor(stream, config) };
  }));
  const ofPart = ({ file }) => (file === null ? 0 : inputs.findIndex((one) => one.number === file));
  return { inputs, ofPart, joined, stream: joined ? { primaries: 1 } : inputs[0].stream };
}

/** For `ff.openJob`, of what `inputsOf` gave. */
export const jobInputs = (inputs) => inputs.map(({ blob, decoder, sound }) => ({ blob, decodeOutside: decoder !== null, sound }));

/**
 * The browser's encoder for an export, or null.
 * `size` is `{ width, height, fpsNum, fpsDen, bitRate }`, the last where the page names one; `prefer` turns it off with `'ffmpeg'`.
 */
export const outsideEncoder = async (size, prefer = {}) => (prefer.encode === 'ffmpeg' || size.width === 0 ? null : encoderFor({
  width: size.width, height: size.height, fps: size.fpsNum / size.fpsDen, bitRate: videoBitRate(size, true),
}));

/** Who does what, as the page is told. */
export const madeBy = (inputs, encoder) => ({ decodedBy: inputs.every((one) => one.decoder) ? 'browser' : 'ffmpeg', encodedBy: encoder ? 'browser' : 'ffmpeg' });

// How long before a part from another file begins the decoding of its first pictures does, and how far it goes.
const EARLY_US = 3_000_000;
const EARLY_PICTURES = 4;

/**
 * The beginning of the next `part` of what plays, where that is from another file. A job of its own reads it and its
 * decoder `dec` is given it while the part before still plays: the key picture can lie seconds before the part, and
 * without this the picture stopped until all from there on were decoded.
 */
class Early {
  input;
  pictures = [];
  read = []; // the times of the packets that were read, which the job of what plays gives once more

  constructor(ff, inputs, part, dec) {
    Object.assign(this, { input: part.input, part, dec });
    this.job = ff.openJob(jobInputs(inputs).map((one) => ({ ...one, sound: false })), null, {
      parts: [part], joined: true, video: true, audio: false, encodeOutside: true,
      width: 2, height: 2, fpsNum: 1, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
    });
  }

  /** Of those that lead up to the part only the last can be shown. */
  add(picture) {
    this.pictures.push(picture);
    while (this.pictures.length > 1 && this.pictures[1].timestamp <= this.part.startUs) this.pictures.shift().close();
  }

  move() {
    const isEnough = () => this.pictures.length >= EARLY_PICTURES || this.read.at(-1) > this.part.startUs + AHEAD_US || this.dec.waiting >= 8;
    for (let n = 0; n < 16 && this.job !== null && !isEnough(); n++) {
      const step = this.job.step();
      if (step === STEP.DONE) this.leave();
      if (step !== STEP.PACKET) continue;
      const packet = this.job.packet();
      this.read.push(packet.ptsUs);
      this.dec.decode(packet);
    }
  }

  leave() {
    this.job?.close();
    this.job = null;
  }

  close() {
    this.leave();
    for (const picture of this.pictures) picture.close();
    this.pictures = [];
  }
}

/**
 * Takes a job through its `inputs`: demuxes, and has the browser decode those with a `decoder`. `move` is
 * called whenever something may have come out of the filters; it takes that on and says whether there is
 * room for more. Whatever it waits for rings the `bell`.
 *
 * What plays also gives a `pace` (see pace.js), since it cannot wait for its pictures, and where the graphics card
 * makes them the `timeline` that takes them in the place of the filters, and the `card`. `parts` are those of the job;
 * an export gives `frameOf` (see framesOf), so that what its frame rate has no room for is left out before it costs anything.
 * `giveWay` is waited for before each step, by what others go before.
 */
export class Pump {
  bell = new Bell();
  pictures = []; // decoded, not yet in the filters
  failure = null;
  dec = null;
  decs = new Map(); // input -> its decoder
  part = 0;
  kept = 0; // how many of the pictures wait for the one behind them
  begun = false; // the filters have a picture of the part
  leadUs = -Infinity; // when the last picture of the part begins, of those that were read, which is no later than the part does
  scratch = {};
  early = null; // of the next part
  known = []; // the times of packets of the part that its decoder already has

  constructor(ff, job, { inputs, fps, signal, move, pace = null, timeline = null, card = null, parts, targets = null, frameOf = null, giveWay = null, compact = false, prepare = null }) {
    Object.assign(this, { ff, job, inputs, fps, signal, move, pace, timeline, card, parts, targets, frameOf, giveWay, compact, prepare });
    this.enough = compact ? (pace ? 4 : 3) : ENOUGH;
    this.scratch = compact ? { compact: true } : {};
    signal?.addEventListener('abort', this.bell.ring);
  }

  /** Ends the work with an error of the browser's. The first one counts: others may only follow from it. */
  fail = (error) => {
    this.failure ??= error;
    this.bell.ring();
  };

  get input() {
    return this.parts[this.part].input;
  }

  /** The decoder of an input, which is made when it is first asked for. */
  decoderOf(input) {
    const { decoder } = this.inputs[input];
    if (decoder === null || this.decs.has(input)) return this.decs.get(input) ?? null;
    const marked = (error) => Object.assign(error, { input: error.input ?? input });
    try {
      this.decs.set(input, new Decoder(decoder, {
        onPicture: (picture) => {
          if (this.failure || this.signal?.aborted) return picture.close();
          if (this.early?.input === input) this.early.add(picture);
          else {
            this.pictures.push(picture);
            this.pace?.decoded(picture);
          }
          this.bell.ring();
        },
        onError: (error) => this.fail(marked(error)),
        onMove: this.bell.ring,
      }));
    } catch (error) {
      throw marked(error);
    }
    return this.decs.get(input);
  }

  /**
   * Has the decoder of the current part ready. What plays also gets that of the next file that comes, so that the picture
   * does not stop there; all others are closed, since each holds memory and there may be few.
   */
  enterPart() {
    const { input, parts, part, pace } = this;
    const next = pace ? parts.slice(part).find((p) => p.input !== input)?.input : undefined;
    for (const [i, dec] of this.decs) {
      if (i === input || i === next) continue;
      dec.close();
      this.decs.delete(i);
    }
    this.dec = this.decoderOf(input);
    this.known = [];
    this.leadUs = -Infinity;
    if (this.early !== null) {
      this.early.leave();
      this.known = this.early.read;
      this.pictures.push(...this.early.pictures);
      this.early = null;
    }
    if (next !== undefined) this.decoderOf(next);
    pace?.reads(this.dec !== null);
  }

  /** Goes on with the beginning of the next part, once that is near. */
  lookAhead() {
    const { pace, parts, inputs } = this;
    const next = parts[this.part + 1];
    if (!pace || next === undefined || next.input === this.input || inputs[next.input].decoder === null) return;
    if (pace.isShort() || pace.parts[this.part + 1].atUs - pace.playhead.us > EARLY_US) return;
    try {
      if (!this.early) this.prepare?.(this.part + 1);
      this.early ??= new Early(this.ff, inputs, next, this.decoderOf(next.input));
      this.early.move();
    } catch (error) {
      error.input ??= next.input; // not that of what plays
      throw error;
    }
  }

  /** Whether the decoder was given the packet before the part began. */
  isKnown({ ptsUs }) {
    if (this.known.length === 0) return false;
    if (this.known.shift() === ptsUs) return true;
    // It does not begin where the other job did: all of it once more.
    this.known = [];
    for (const picture of this.pictures.splice(0)) picture.close();
    this.dec.restart();
    return false;
  }

  check() {
    this.signal?.throwIfAborted();
    if (this.failure) throw this.failure;
  }

  firstUs() {
    const { startUs, endUs, fromUs = startUs, untilUs = endUs } = this.parts[this.part];
    return Math.min(fromUs, untilUs - 1);
  }

  /**
   * What the decoder still has is given up. Of the pictures that lead up to the part only the last is on screen where it begins:
   * an earlier one is not shown in the place of that. None of the decoder's comes after this, for it goes on with a clean key picture.
   */
  dropPreroll() {
    while (this.pictures.length > 0 && this.pictures[0].timestamp < this.leadUs) this.pictures.shift().close();
    if (this.timeline) this.timeline.dropBefore(this.leadUs);
    else this.job.hurry(null, { skip: true });
  }

  /**
   * The next picture for the filters, or null. Of those between the key picture and the part only the last can be
   * shown, so the others are closed before they are copied, which can take longer than all else; and one of them waits
   * for the next, unless it is the last `one`. So does any whose frame the next one takes over.
   */
  next(rest) {
    const { pictures } = this;
    const { startUs, endUs, fromUs = startUs, untilUs = endUs } = this.parts[this.part];
    const firstUs = Math.min(fromUs, untilUs - 1); // where the first that is shown is on screen
    while (pictures.length > 1 && pictures[1].timestamp <= firstUs) pictures.shift().close();
    this.kept = pictures.length === 1 && pictures[0].timestamp < firstUs && rest !== 'one' ? 1 : 0;
    // Not the first of a part, which may stand in from where that begins.
    if (this.frameOf !== null && this.kept === 0 && this.begun && pictures.length > 0) {
      const number = (us) => this.frameOf(this.part, us);
      while (pictures.length > 1 && pictures[1].timestamp < untilUs && number(pictures[1].timestamp) === number(pictures[0].timestamp)) this.leaveOut();
      const [{ timestamp, duration }] = pictures;
      if (pictures.length === 1 && rest !== 'one' && duration > 0 && number(timestamp + duration) === number(timestamp)) this.kept = 1;
    }
    this.begun ||= this.kept === 0 && pictures.length > 0;
    return this.kept === 0 ? (pictures.shift() ?? null) : null;
  }

  /** The first of the decoded pictures is not made. The one before it was on screen no longer than until it begins. */
  leaveOut() {
    const picture = this.pictures.shift();
    (this.timeline ?? this.job).pass(picture.timestamp);
    picture.close();
  }

  /**
   * Moves everything on that is ready; waits while there is no room for more. `rest`: nothing more is read before this
   * is done, and the decoder is giving its `last` pictures, or gave the last `one`.
   */
  async settle(rest = null) {
    const { pace } = this;
    for (;;) {
      this.check();
      pace?.look(this.dec?.waiting ?? 0, this.compact);
      this.lookAhead();
      if (rest === null && pace?.soundFirst()) {
        await this.move();
        pace.leaveOut(this.pictures, rest);
        if (pace.soundFirst()) return;
      }
      if (this.card?.isBusy) {
        // Those that are late by the time it can go on are left out, and the sound comes first as ever.
        pace?.leaveOut(this.pictures, rest);
        this.card.ready().then(this.bell.ring);
        await this.move();
        await this.bell.wait();
        continue;
      }
      // What plays never gets that far ahead of its clock.
      const isFull = !pace && (this.timeline ?? this.job).isFull;
      const picture = pace ? pace.pick(this.pictures, rest, this.dec?.waiting ?? 0) : isFull ? null : this.next(rest);
      if (picture !== null) {
        const began = performance.now();
        if (this.timeline) this.timeline.push(picture);
        else {
          try {
            await push(this.ff, this.job, picture, picture.timestamp, picture.duration ?? 1e6 / this.fps, this.inputs[this.input].stream, this.scratch, this.targets?.[this.part] ?? null);
          } finally {
            picture.close();
          }
        }
        this.check();
        if (pace) {
          await this.move();
          pace.took(performance.now() - began);
          await breathe(); // how far the clock is, and what the decoder has by now
        }
        continue;
      }
      let room = await this.move();
      if (isFull && !(this.timeline ?? this.job).isFull) continue; // nothing else rings for the pictures that had to wait
      // A decoder that has nothing left to do gives no more by itself.
      if (!room && (this.dec?.waiting ?? 0) === 0) room = pace?.lacksPictures() ?? false;
      if (room && this.pictures.length <= (rest === 'one' ? 0 : (pace ?? this).kept) && (this.dec?.waiting ?? 0) < this.enough) return;
      await this.bell.wait();
    }
  }

  /** Until the input is used up and all of it is in the filters. `tick` is called about ten times a second. */
  async run(tick) {
    try {
      await this.runParts(tick);
    } catch (error) {
      // What the encoder failed at has nothing to do with the file that is read.
      if (error.outside !== 'encode' && error.outside !== 'audio-encode' && error !== this.signal?.reason) error.input ??= this.input;
      throw error;
    }
  }

  async runParts(tick) {
    this.enterPart();
    let told = 0;
    for (let step = STEP.MORE; step !== STEP.DONE; ) {
      const now = performance.now();
      if (now - told > 100) {
        told = now;
        tick?.();
        await breathe();
      }
      await this.settle();
      if (this.giveWay !== null) await this.giveWay();
      this.pace?.beforeStep();
      step = this.job.step(this.pace?.forSound((this.dec?.waiting ?? 0) + this.pictures.length, this.enough) ?? false);
      this.pace?.afterStep(step);
      if (step === STEP.PACKET) {
        const packet = this.job.packet();
        if (packet.hidden) {
          if (!this.isKnown(packet)) this.dec.decode(packet);
          continue;
        }
        if (packet.ptsUs <= this.firstUs()) this.leadUs = Math.max(this.leadUs, packet.ptsUs);
        if (this.isKnown(packet)) {
          this.pace.read(packet, false);
          continue;
        }
        if (packet.clean && this.dec.waiting > 0 && this.pace?.isBehind()) {
          this.dropPreroll();
          this.dec.restart();
          this.pace.restarted();
        }
        const isTaken = this.dec.decode(packet);
        this.pace?.read(packet, isTaken);
      } else if (step === STEP.PART) {
        if (this.dec !== null) await this.finishDecoding();
        this.timeline?.endPart((us) => this.job.after(us));
        this.prepare?.(this.part + 1);
        this.pace?.nextPart();
        this.part++;
        this.begun = false;
        this.enterPart();
        if (this.known.length > 0) step = this.job.step(); // which takes pictures of the part only from then on
      }
    }
    if (this.dec !== null) {
      await this.finishDecoding();
      this.timeline?.end((us) => this.job.after(us));
      this.job.pushEnd();
    }
  }

  // Waits for the last pictures of a part; they go into the filters as they come.
  async finishDecoding() {
    if (this.pace) await this.move(); // which says how much sound there is
    let done = false;
    const flushed = this.dec.flush().then(() => {
      done = true;
      this.bell.ring();
    }, (error) => done || this.fail(error));
    while (!done) {
      if (this.pace?.isLost()) {
        done = true; // before the flush fails for it
        this.dropPreroll();
        this.dec.restart();
        break;
      }
      await this.settle('last');
      if (!done) await this.bell.wait();
    }
    await flushed;
    await this.settle('one');
  }

  close() {
    this.signal?.removeEventListener('abort', this.bell.ring);
    for (const picture of this.pictures) picture.close();
    this.early?.close();
    this.timeline?.close();
    for (const dec of this.decs.values()) dec.close();
    clearScratch(this.scratch);
  }
}

/** Whether an Annex B H.264 or HEVC access unit carries inline parameter sets and a keyframe slice. */
function annexbHasKeyHeaders(codec, bytes) {
  let vps = codec !== 'hevc', sps = false, pps = false, irap = false;
  for (let i = 0; i + 4 < bytes.length; i++) {
    if (bytes[i] === 0 && bytes[i + 1] === 0) {
      let nalu = -1;
      if (bytes[i + 2] === 1) nalu = i + 3;
      else if (bytes[i + 2] === 0 && bytes[i + 3] === 1) nalu = i + 4;
      if (nalu > 0 && nalu < bytes.length) {
        if (codec === 'hevc') {
          const nt = (bytes[nalu] >> 1) & 0x3f;
          if (nt === 32) vps = true;
          else if (nt === 33) sps = true;
          else if (nt === 34) pps = true;
          else if (nt >= 16 && nt <= 21) irap = true;
        } else {
          const nt = bytes[nalu] & 0x1f;
          if (nt === 7) sps = true;
          else if (nt === 8) pps = true;
          else if (nt === 5) irap = true;
        }
        if (vps && sps && pps && irap) return true;
        i = nalu;
      }
    }
  }
  return vps && sps && pps && irap;
}

/** For waits: `aborted` fails with the reason once `signal` is aborted; `letGo` when that is no longer of interest. */
export function abortOf(signal) {
  let abort;
  const aborted = new Promise((_, reject) => {
    abort = () => reject(signal.reason);
    signal?.addEventListener('abort', abort);
  });
  aborted.catch(() => {});
  return { aborted, letGo: () => signal?.removeEventListener('abort', abort) };
}

/**
 * Reuses one WebCodecs `VideoEncoder` (and one `Decoder` or raw FFmpeg `Reader` per input file) across all
 * non-keyframe H.264/HEVC bridges of a smart-cut export, enforcing a strict half-open `[startTick, endTick)`
 * frame-tick interval so consecutive frames across cut seams never collide in CFR muxers.
 */
class BridgeCoder {
  decoders = new Map();
  readers = new Map();
  enc = null;
  encCfg = null;
  encDesc = null;
  encHandlers = null;
  decHandlers = new Map();

  constructor(ff, encoderCfg, bridgeDecode = 'browser') {
    this.ff = ff;
    this.encCfg = encoderCfg;
    this.bridgeDecode = bridgeDecode;
  }

  ensureReader(inputKey, blob) {
    let reader = this.readers.get(inputKey);
    if (reader) return reader;
    reader = this.ff.openReader(blob, { video: true, audio: false });
    this.readers.set(inputKey, reader);
    return reader;
  }

  resetReader(inputKey) {
    const reader = this.readers.get(inputKey);
    if (reader) {
      reader.close();
      this.readers.delete(inputKey);
    }
  }

  ensureDecoder(inputKey, decoderCfg) {
    let dec = this.decoders.get(inputKey);
    if (dec) {
      dec.wantsKey = true;
      return dec;
    }
    dec = new Decoder(decoderCfg, {
      onOriginal: (f, ptsUs) => {
        const h = this.decHandlers.get(inputKey);
        if (h) h.onPicture(f, ptsUs);
        else f.close();
      },
      onError: (err) => {
        this.decHandlers.get(inputKey)?.onError(err);
      },
      onMove: () => {
        this.decHandlers.get(inputKey)?.onMove();
      },
    });
    this.decoders.set(inputKey, dec);
    return dec;
  }

  resetDecoder(inputKey) {
    const dec = this.decoders.get(inputKey);
    if (dec) {
      dec.close();
      this.decoders.delete(inputKey);
    }
  }

  ensureEncoder(cfg) {
    if (this.enc !== null && this.enc.state !== 'closed' && this.encCfg === cfg) return this.enc;
    if (this.enc !== null && this.enc.state !== 'closed') this.enc.close();
    this.encCfg = cfg;
    this.encDesc = null;
    const enc = new VideoEncoder({
      output: (chunk, meta) => {
        if (meta?.decoderConfig?.description) {
          this.encDesc = new Uint8Array(meta.decoderConfig.description);
        }
        this.encHandlers?.onChunk(chunk);
      },
      error: (err) => this.encHandlers?.onError(err),
    });
    enc.ondequeue = () => this.encHandlers?.onMove();
    enc.configure(cfg);
    this.enc = enc;
    return enc;
  }

  resetEncoder() {
    if (this.enc !== null && this.enc.state !== 'closed') this.enc.close();
    this.enc = null;
    this.encDesc = null;
  }

  async prepare({ inputKey, blob, info, stream, decoderCfg, startUs, endUs, outStartUs, isHeadBridge, hasCopy, runEndUs, isLastRun = true, label = 'bridge', signal, aborted, onProgress = null }) {
    const codec = stream.codec;
    const rate = outputRate(stream);
    const frameTick = (us) => Math.round((us * rate.fpsNum) / (1e6 * rate.fpsDen));
    const halfFrameUs = Math.floor((0.5e6 * rate.fpsDen) / rate.fpsNum);
    const bridgeLenUs = endUs - startUs;
    if (bridgeLenUs <= 0 || (hasCopy && bridgeLenUs <= CUT_NEAR_US)) return [];
    // When the first copied picture is also the first one the edit shows, use it for the
    // short gap before its own packet. Leave that packet and its time alone.
    const readKey = isHeadBridge && hasCopy && startUs > 0 && bridgeLenUs < cutWindow(stream, runEndUs - startUs);
    const outStartRounded = Math.round(outStartUs);
    const outEndRounded = Math.round(outStartUs + bridgeLenUs);
    const readEndUs = Math.min(info.durationUs, endUs + 500_000);
    const frameColorSpace = colorSpaceOf(stream) ?? { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: Boolean(stream.fullRange) };

    const runOnce = async (encCfg, freshEncoder = false) => {
      if (freshEncoder) this.resetEncoder();
      const useFfmpegDecode = this.bridgeDecode === 'ffmpeg';
      // A retry with another profile can use a different encoder. Its range must be checked in its own right.
      if (useFfmpegDecode && this.encCfg !== encCfg && !await probeBridgeFullRange(this.ff, codec, encCfg, stream, null, 'ffmpeg', signal)) {
        throw Object.assign(new Error('cut: replacement encoder cannot keep the colour range'), { copying: true, videoCopyFailed: true });
      }
      const demux = useFfmpegDecode ? null : this.ff.openJob(blob, null, {
        parts: [{ startUs, endUs: readEndUs, speed: 1, keepPitch: true, videoFilters: '', audioFilters: '' }],
        video: true, audio: false, decodeOutside: true, encodeOutside: true,
        width: stream.width, height: stream.height, fpsNum: rate.fpsNum, fpsDen: rate.fpsDen,
        videoBitRate: 1_000_000, audioBitRate: 0, videoFilters: '', audioFilters: '',
      });
      const bell = new Bell();
      signal?.addEventListener('abort', bell.ring);
      const packets = [];
      const durs = new Map();
      let failure = null;
      let prevOutPts = -Infinity;
      let lastKeyPts = -Infinity;
      let lastEmittedUs = -Infinity;
      let encodedCount = 0;
      let fedUs = 0;
      let emittedUs = 0;
      let preFirstPts = null;
      let beforeFrame = null;
      let beforeUs = null;
      let prev = null;
      let dec = null;
      let enc = null;
      const watch = new StallWatch();
      let stallTimer = null;
      let onStall;
      const stalled = new Promise((_, reject) => { onStall = reject; });
      stalled.catch(() => {});

      const notifyProgress = () => {
        if (onProgress !== null) onProgress(Math.min(bridgeLenUs, Math.max(emittedUs, fedUs * 0.35)));
      };
      const fail = (err) => {
        failure ??= err;
        bell.ring();
      };
      const check = () => {
        signal?.throwIfAborted();
        if (failure) throw failure;
      };
      const emitFrame = (frame, outPtsUs, outDurUs) => {
        const pts = Math.round(outPtsUs);
        if (pts <= lastEmittedUs || (encodedCount > 0 && pts >= outEndRounded)) return false;
        lastEmittedUs = pts;
        const dur = Math.max(1, Math.round(outDurUs));
        const keyFrame = encodedCount === 0 || pts - lastKeyPts >= 2_000_000;
        if (keyFrame) lastKeyPts = pts;
        encodedCount++;
        durs.set(pts, dur);
        const wrapped = new VideoFrame(frame, { timestamp: pts, duration: dur });
        try {
          enc.encode(wrapped, { keyFrame });
          watch.fed(enc.encodeQueueSize, performance.now());
        } finally {
          wrapped.close();
        }
        fedUs = Math.max(fedUs, Math.min(bridgeLenUs, pts + dur - outStartRounded));
        notifyProgress();
        return true;
      };
      const handleDecoded = (f, t = f.timestamp) => {
        if (failure || signal?.aborted) return f.close();
        if (t >= endUs - CUT_NEAR_US) {
          // If another picture began in the gap, it has already taken the place of beforeFrame.
          if (readKey && t === endUs && beforeFrame !== null && bridgeLenUs < startUs - beforeUs) {
            beforeFrame.close();
            beforeFrame = f;
            beforeUs = t;
          } else {
            f.close();
          }
          bell.ring();
          return;
        }
        if (t < startUs - CUT_NEAR_US) {
          if (isHeadBridge) {
            beforeFrame?.close();
            beforeFrame = f;
            beforeUs = t;
          } else {
            f.close();
          }
          bell.ring();
          return;
        }
        const rawOutPts = Math.round(outStartUs + Math.max(0, t - startUs));
        if (rawOutPts >= outEndRounded && (encodedCount > 0 || prev !== null)) {
          f.close();
          bell.ring();
          return;
        }
        try {
          if (beforeFrame !== null) {
            // Keep the frame active at startUs iff it spans at least half a frame AND lands on a strictly earlier
            // CFR tick than the first in-range frame, preventing both <0.5f flash slivers and same-tick collisions.
            if (t > startUs + CUT_NEAR_US && rawOutPts - outStartRounded >= halfFrameUs && frameTick(rawOutPts) > frameTick(outStartRounded)) {
              emitFrame(beforeFrame, outStartRounded, rawOutPts - outStartRounded);
            }
            beforeFrame.close();
            beforeFrame = null;
          }
          const thisOutPts = encodedCount === 0 && prev === null ? outStartRounded : rawOutPts;
          if (prev !== null) {
            if (thisOutPts <= prev.outPtsUs) {
              f.close();
              bell.ring();
              return;
            }
            emitFrame(prev.frame, prev.outPtsUs, thisOutPts - prev.outPtsUs);
            prev.frame.close();
            prev = null;
          }
          prev = { frame: f, outPtsUs: thisOutPts };
        } catch (err) {
          f.close();
          fail(Object.assign(browserError('encode', err), { copying: true }));
        }
        bell.ring();
      };

      const wasReused = this.enc !== null && this.enc.state !== 'closed' && this.encCfg === encCfg;
      this.encHandlers = {
        onChunk: (chunk) => {
          const rawBytes = new Uint8Array(chunk.byteLength);
          chunk.copyTo(rawBytes);
          const bytes = normalizeBridgeChunk(codec, rawBytes, chunk.type === 'key', this.encDesc);
          if (chunk.timestamp < prevOutPts) {
            return fail(Object.assign(browserError('encode', new Error('bridge pictures out of order')), { disorder: true, copying: true }));
          }
          if (packets.length === 0 && chunk.type === 'key' && !annexbHasKeyHeaders(codec, bytes)) {
            return fail(Object.assign(browserError('encode', new Error('bridge keyframe missing parameter sets')), { missingHeaders: wasReused, copying: true }));
          }
          if (chunk.type === 'key') {
            const sps = videoSpsInfo(codec, bytes);
            if ((packets.length === 0 && sps === null) || (sps !== null && !bridgeRangeMatches(sps, stream.fullRange, encCfg))) {
              const got = sps === null ? 'unknown' : (sps.fullRange ? 'full' : 'limited');
              const want = stream.fullRange ? 'full' : 'limited';
              const msg = `cut: bridge colour range mismatch at ${label} (encoder ${got}, source ${want})`;
              console.warn(`[ffmpeg/web] ${msg}; falling back to full re-encode`);
              return fail(Object.assign(new Error(msg), { copying: true, videoCopyFailed: true }));
            }
          }
          let matchedPts = null;
          if (durs.has(chunk.timestamp)) {
            matchedPts = chunk.timestamp;
          } else {
            for (const delta of [-1, 1, -2, 2]) {
              if (durs.has(chunk.timestamp + delta)) {
                matchedPts = chunk.timestamp + delta;
                break;
              }
            }
          }
          if (matchedPts === null) {
            const msg = `bridge frame timestamp mismatch at ${label}: unexpected ts=${chunk.timestamp}`;
            console.warn(`[ffmpeg/web] ${msg}; falling back to full re-encode`);
            return fail(Object.assign(browserError('encode', new Error(msg)), { copying: true, videoCopyFailed: true }));
          }
          prevOutPts = matchedPts;
          const durUs = durs.get(matchedPts);
          durs.delete(matchedPts);
          packets.push({ bytes, ptsUs: matchedPts, durUs, key: chunk.type === 'key' });
          emittedUs = Math.max(emittedUs, Math.min(bridgeLenUs, matchedPts + durUs - outStartRounded));
          notifyProgress();
          watch.out(enc?.encodeQueueSize ?? 0, performance.now());
          bell.ring();
        },
        onError: (err) => fail(Object.assign(browserError('encode', err), { copying: true })),
        onMove: bell.ring,
      };
      if (!useFfmpegDecode) {
        this.decHandlers.set(inputKey, {
          onPicture: handleDecoded,
          onError: (err) => fail(Object.assign(err, { copying: true })),
          onMove: bell.ring,
        });
      }

      try {
        enc = this.ensureEncoder(encCfg);
        stallTimer = setInterval(() => {
          if (enc !== null && watch.tick(enc.encodeQueueSize, performance.now())) {
            clearInterval(stallTimer);
            stallTimer = null;
            rememberBrokenEncoder(encCfg);
            const err = Object.assign(browserError('encode', new Error(`bridge video encoder stalled at ${label}`)), { stalled: true, copying: true });
            fail(err);
            onStall(err);
          }
        }, STALL_TICK_MS);
        if (useFfmpegDecode) {
          const reader = this.ensureReader(inputKey, blob);
          reader.seekVideo(startUs);
          // readVideo stops just before a clean key picture at or within CUT_NEAR_US of the cut.
          const stopUs = readKey ? endUs + CUT_NEAR_US + 1 : endUs;
          const defaultDur = Math.max(1, Math.round((1e6 * rate.fpsDen) / rate.fpsNum));
          let preBytes = null;
          let preMeta = null;
          const flushPre = () => {
            if (preMeta === null) return;
            const copy = preBytes.slice();
            const vf = new VideoFrame(copy, {
              format: 'I420', codedWidth: preMeta.width, codedHeight: preMeta.height,
              timestamp: preMeta.ptsUs, duration: preMeta.durUs, transfer: [copy.buffer],
              colorSpace: frameColorSpace,
            });
            preMeta = null;
            handleDecoded(vf);
          };
          for (;;) {
            check();
            while (enc.encodeQueueSize >= STALL_QUEUE) {
              check();
              await bell.wait();
            }
            const raw = reader.readVideo(stopUs, readEndUs);
            if (raw === null) break;
            if (raw.ptsUs >= endUs - CUT_NEAR_US && !(readKey && raw.ptsUs === endUs)) {
              await breathe();
              continue;
            }
            if (raw.ptsUs < startUs - CUT_NEAR_US) {
              if (preFirstPts === null) preFirstPts = raw.ptsUs;
              const preSpan = startUs - preFirstPts;
              if (onProgress !== null && preSpan > 0) {
                onProgress(Math.min(bridgeLenUs * 0.1, ((raw.ptsUs - preFirstPts) / preSpan) * bridgeLenUs * 0.1));
              }
              if (!isHeadBridge) {
                await breathe();
                continue;
              }
              const need = (raw.width * raw.height * 3) >> 1;
              if (preBytes === null || preBytes.length !== need) preBytes = new Uint8Array(need);
              const heap = this.ff.heap;
              let at = 0;
              for (let pi = 0; pi < 3; pi++) {
                const { offset, stride } = raw.planes[pi];
                const pw = pi === 0 ? raw.width : raw.width >> 1;
                const ph = pi === 0 ? raw.height : raw.height >> 1;
                for (let from = offset; from < offset + ph * stride; from += stride, at += pw) {
                  preBytes.set(heap.subarray(from, from + pw), at);
                }
              }
              preMeta = { width: raw.width, height: raw.height, ptsUs: raw.ptsUs, durUs: raw.durationUs > 0 ? raw.durationUs : defaultDur };
              await breathe();
              continue;
            }
            flushPre();
            const bytes = packed(this.ff.heap, raw, raw);
            const vf = new VideoFrame(bytes, {
              format: 'I420', codedWidth: raw.width, codedHeight: raw.height,
              timestamp: raw.ptsUs, duration: raw.durationUs > 0 ? raw.durationUs : defaultDur, transfer: [bytes.buffer],
              colorSpace: frameColorSpace,
            });
            handleDecoded(vf);
            if (raw.ptsUs === endUs) break;
            await breathe();
          }
          flushPre();
        } else {
          dec = this.ensureDecoder(inputKey, decoderCfg);
          for (let step = STEP.MORE; step !== STEP.DONE; ) {
            check();
            while (dec.waiting >= 8 || enc.encodeQueueSize >= STALL_QUEUE) {
              check();
              await bell.wait();
            }
            step = demux.step();
            if (step === STEP.PACKET) {
              const pkt = demux.packet();
              // A clean IDR at or past endUs is a strict decode/display barrier: nothing after it can precede endUs.
              if (pkt.clean && pkt.ptsUs >= endUs - CUT_NEAR_US) {
                if (readKey && pkt.ptsUs === endUs) dec.decode(pkt);
                break;
              }
              dec.decode(pkt);
            }
          }
          await Promise.race([dec.flush(), aborted]);
        }
        check();
        if (prev !== null) {
          const tailDur = outEndRounded - prev.outPtsUs;
          if ((encodedCount === 0 && !hasCopy) || (isHeadBridge && hasCopy) || isLastRun ||
              (tailDur >= halfFrameUs && frameTick(outEndRounded) > frameTick(prev.outPtsUs))) {
            emitFrame(prev.frame, prev.outPtsUs, Math.max(1, tailDur));
          }
          prev.frame.close();
          prev = null;
        } else if (beforeFrame !== null) {
          emitFrame(beforeFrame, outStartRounded, Math.max(1, outEndRounded - outStartRounded));
          beforeFrame.close();
          beforeFrame = null;
        }
        if (encodedCount === 0) {
          if (hasCopy) return [];
          throw Object.assign(new Error(`smart-cut bridge at ${label} produced no pictures`), { copying: true, videoCopyFailed: true });
        }
        watch.flushing(enc.encodeQueueSize, performance.now());
        await Promise.race([enc.flush(), aborted, stalled]);
        check();
        if (packets.length !== encodedCount || durs.size !== 0) {
          const missing = [...durs.keys()].slice(0, 8).join(',');
          const msg = `bridge frame mismatch at ${label}: fed ${encodedCount}, encoded ${packets.length}, missing [${missing}]`;
          console.warn(`[ffmpeg/web] ${msg}; falling back to full re-encode`);
          throw Object.assign(
            browserError('encode', new Error(msg)),
            { copying: true, videoCopyFailed: true },
          );
        }
        onProgress?.(bridgeLenUs);
        return packets;
      } catch (err) {
        this.resetDecoder(inputKey);
        this.resetReader(inputKey);
        this.resetEncoder();
        throw err;
      } finally {
        if (stallTimer !== null) clearInterval(stallTimer);
        signal?.removeEventListener('abort', bell.ring);
        this.encHandlers = null;
        this.decHandlers.delete(inputKey);
        beforeFrame?.close();
        prev?.frame.close();
        demux?.close();
      }
    };

    let cfg = this.encCfg;
    let firstBroken = null;
    let fresh = false;
    for (;;) {
      try {
        const res = await runOnce(cfg, fresh);
        if (firstBroken !== null) {
          rememberGoodEncoder(firstBroken, cfg);
          this.encCfg = cfg;
        }
        return res;
      } catch (err) {
        if (err.missingHeaders && !fresh) {
          fresh = true;
          continue;
        }
        if (err.disorder) {
          const simple = await simplerEncoder(cfg);
          if (simple) { cfg = simple; fresh = true; continue; }
          throw Object.assign(err, { copying: true });
        }
        if (err.stalled) {
          rememberBrokenEncoder(cfg);
          firstBroken ??= cfg;
          const next = await nextEncoder(cfg);
          if (next) { cfg = next; fresh = true; continue; }
          throw Object.assign(err, { copying: true, videoCopyFailed: true });
        }
        throw err instanceof FfmpegError && err.code === NO_MEMORY ? err : Object.assign(err, { copying: true });
      }
    }
  }

  close() {
    this.encHandlers = null;
    this.decHandlers.clear();
    for (const dec of this.decoders.values()) dec.close();
    this.decoders.clear();
    for (const reader of this.readers.values()) reader.close();
    this.readers.clear();
    this.resetEncoder();
  }
}

/**
 * Shared audio pipeline for both `copyPictures` (COPY.PICTURES) and `transcode`: pulls filtered 48 kHz
 * PCM from `job`, optionally mixes added sound tracks / raised volume through `mix`, and feeds either
 * WebCodecs `SoundEncoder` (queuing raw AAC-LC packets into `job.writeAudioPacket`) or FFmpeg's AAC
 * encoder (`job.pushSound` when `mix !== null && soundEncoderInfo === null`).
 */
export function openAudioPipe(job, { mix, ownSoundJob = null, soundEncoderInfo, total, hasOwnSound, signal, onError, check }) {
  const audioPackets = [];
  let audioDone = false;
  const soundEncoder = soundEncoderInfo !== null
    ? new SoundEncoder({
        config: soundEncoderInfo.config,
        priming: soundEncoderInfo.priming,
        lead: soundEncoderInfo.lead,
        tail: soundEncoderInfo.tail,
        sampleRate: soundEncoderInfo.sampleRate,
        channels: soundEncoderInfo.channels,
        signal,
        onPacket: (pkt) => audioPackets.push(pkt),
      })
    : null;
  if (soundEncoder !== null && onError) soundEncoder.failed.catch(onError);

  const drainPackets = (wrap = (f) => f()) => {
    while (audioPackets.length > 0) {
      const { bytes, ptsSamples, durSamples } = audioPackets.shift();
      wrap(() => job.writeAudioPacket(bytes, ptsSamples, durSamples));
    }
  };

  const drain = async (wrap = (f) => f(), untilUs = null) => {
    drainPackets(wrap);
    if (mix !== null) {
      for (let n = 1; !mix.done; n++) {
        // Where the video has no sound of its own, this keeps in step with the pictures, for the order in the file.
        const targetUs = untilUs !== null ? untilUs : wrap(() => job.positionUs()) + 1e6;
        if (ownSoundJob !== null) {
          // Read the cleaned WAV a second at a time even when the target jumps to the end.
          const targetSamples = Math.min(mix.total, mix.made + SOUND_RATE, Math.round((targetUs * SOUND_RATE) / 1e6));
          while (!mix.ended && mix.came < targetSamples) mix.take(wrap(() => pullOwnSound(ownSoundJob)));
        } else {
          for (let own = null; !mix.ended && (own = wrap(() => job.pullSound())) !== null; ) mix.take(own);
        }
        const piece = mix.next(mix.ended ? total : hasOwnSound ? 0 : targetUs);
        if (piece === null) break;
        if (soundEncoder !== null) {
          await soundEncoder.encode(piece);
          drainPackets(wrap);
        } else {
          wrap(() => job.pushSound(piece));
        }
        if (n % 50 === 0) {
          await breathe(); // it can be an hour of it at once, where the video's own sound ended early
          check();
        }
      }
      if (mix.done) audioDone = true;
    } else if (soundEncoder !== null) {
      for (let n = 1; !audioDone; n++) {
        const own = wrap(() => job.pullSound());
        if (own === null) break;
        if (own === false) {
          audioDone = true;
          break;
        }
        await soundEncoder.encode(own);
        drainPackets(wrap);
        if (n % 50 === 0) {
          await breathe();
          check();
        }
      }
    }
    drainPackets(wrap);
  };

  const finish = async (wrap = (f) => f()) => {
    await drain(wrap);
    if (soundEncoder !== null) {
      await soundEncoder.flush();
      drainPackets(wrap);
    }
  };

  const close = () => {
    soundEncoder?.close();
    audioPackets.length = 0;
  };

  return {
    soundEncoder,
    get done() {
      return mix !== null ? mix.done : audioDone;
    },
    drain,
    drainPackets,
    finish,
    close,
  };
}

/**
 * Runs an export whose pictures go into `output` as they are, with the sound too where `copy` is COPY.ALL or COPY.PARTS.
 * Accepts either a single `{ blob, info }` or joined `{ inputs }` matching `edit.parts[{ file, ... }]`.
 * When `smartRuns` is given, non-keyframe H.264/HEVC boundaries are bridged via WebCodecs while interior GOPs are copied verbatim.
 * Gives what `transcode` gives. Where FFmpeg or a bridge codec finds on the way that it cannot be, the error has `copying`.
 */
export async function copyPictures(ff, {
  blob, denoisedBlob = null, output, info, inputs = null, edit, size, copy, sound, sounds = [], soundEncoder = null, smartRuns = null, smartDecoders = null, smartDecoder = null, smartEncoder = null, smartBridgeDecode = 'browser', compact = false, signal, onProgress,
}) {
  const sources = inputs && inputs.length > 0 ? inputs : [{ number: undefined, blob, denoisedBlob, info }];
  const joined = inputs !== null && inputs.length > 0 && edit.parts.some((p) => p.file !== null && p.file !== undefined);
  const inputOf = new Map(sources.map((s, i) => [joined ? s.number : undefined, i]));
  const streamOf = (part) => {
    const src = sources[inputOf.get(joined ? part.file : undefined)];
    return src.info.video === null ? null : src.info.streams[src.info.video];
  };
  const total = lengthUs(edit);
  // That nothing can be written, or read, or that there is no memory: this would be so in any other way too.
  const copying = (work) => {
    try {
      return work();
    } catch (error) {
      if (error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY && error.code !== CUT_SHORT) {
        error.copying = true;
        if (error.code === FRAME_COUNT) error.videoCopyFailed = true;
      }
      throw error;
    }
  };
  const hasOwnSound = sound && sources.some((s) => s.info.audio !== null);
  const mix = copy === COPY.PICTURES ? mixFor(ff, sounds, edit, hasOwnSound) : null;
  const hasOutSound = copy === COPY.PICTURES ? (hasOwnSound || mix !== null) : hasOwnSound;
  const audioInfo = copy === COPY.PICTURES && hasOutSound ? soundEncoder : null;
  const parts = jobParts(streamOf, edit, size, { input: (part) => inputOf.get(joined ? part.file : undefined) });
  const copyParts = copy === COPY.ALL ? [{ ...parts[0], endUs: parts.at(-1).endUs, untilUs: parts.at(-1).untilUs }] : parts;
  const copyFlags = smartRuns !== null || sources.length > 1 ? copy | COPY.SMART_VIDEO : copy;
  const from = sources.length > 1
    ? sources.map((s) => ({ blob: s.blob, decodeOutside: true, sound: sound && s.info.audio !== null, cutShort: mayBreakOff(s.info) }))
    : sources[0].blob;
  let job, ownSoundJob = null;
  try {
    ownSoundJob = copy === COPY.PICTURES && hasOwnSound ? openDenoisedSound(ff, sources, copyParts, sources.length > 1, edit, audioFilters(edit)) : null;
    job = copying(() => ff.openJob(from, output, {
      parts: copyParts, copy: copyFlags, joined: sources.length > 1, video: true, audio: hasOwnSound && ownSoundJob === null,
      mix: mix !== null, encodeAudio: audioInfo !== null, audioPadding: audioInfo?.priming ?? 0,
      cutShort: mayBreakOff(sources[0].info),
      decodeOutside: false, encodeOutside: false, width: 0, height: 0, fpsNum: 0, fpsDen: 0, videoBitRate: 0,
      audioBitRate: audioInfo?.bitRate ?? AUDIO_BIT_RATE,
      videoFilters: '', audioFilters: audioFilters(edit),
    }));
  } catch (error) {
    ownSoundJob?.close();
    mix?.close();
    throw error;
  }
  job.enablePrefetch(compact);
  const bridgeAbort = new AbortController();
  let abort;
  const aborted = new Promise((_, reject) => {
    abort = () => {
      bridgeAbort.abort(signal.reason);
      reject(signal.reason);
    };
    signal?.addEventListener('abort', abort);
  });
  aborted.catch(() => {});
  const bridgeAborted = new Promise((_, reject) => {
    bridgeAbort.signal.addEventListener('abort', () => reject(bridgeAbort.signal.reason));
  });
  bridgeAborted.catch(() => {});

  let audioPipe = null;
  const checkCopy = () => {
    signal?.throwIfAborted();
    audioPipe?.soundEncoder?.check();
  };
  const raceStop = (promise) => {
    const racers = [promise, aborted];
    if (audioPipe?.soundEncoder) racers.push(audioPipe.soundEncoder.failed);
    return Promise.race(racers);
  };

  // Build ordered bridge queue so the next bridge encodes on hardware Media Engine while the current run copies.
  const bridgeQueue = [];
  if (smartRuns !== null) {
    for (let i = 0; i < smartRuns.length; i++) {
      const r = smartRuns[i];
      if (r.headBridge) bridgeQueue.push({ runIdx: i, kind: 'head', run: r, bridge: r.headBridge });
      if (r.tailBridge) bridgeQueue.push({ runIdx: i, kind: 'tail', run: r, bridge: r.tailBridge });
    }
  }
  const coder = bridgeQueue.length > 0 ? new BridgeCoder(ff, smartEncoder, smartBridgeDecode) : null;
  const bridgeLengths = bridgeQueue.map((b) => Math.max(0, b.bridge.endUs - b.bridge.startUs));
  const bridgeTotalUs = bridgeLengths.reduce((sum, d) => sum + d, 0);
  const copyTotalUs = Math.max(0, total - bridgeTotalUs);
  const bridgeDone = new Float64Array(bridgeQueue.length);
  let flushedBridgeUs = 0;
  let maxProgress = 0;
  let peak = ff.memoryBytes;
  let told = performance.now();
  const BRIDGE_WEIGHT = 20;
  const computeProgress = () => {
    if (bridgeTotalUs <= 0) return Math.min(1, job.positionUs() / total);
    let bDone = 0;
    for (let i = 0; i < bridgeDone.length; i++) bDone += bridgeDone[i];
    const copyDone = Math.max(0, Math.min(copyTotalUs, job.positionUs() - flushedBridgeUs));
    const denom = bridgeTotalUs * BRIDGE_WEIGHT + copyTotalUs;
    return denom > 0 ? Math.min(0.999, (bDone * BRIDGE_WEIGHT + copyDone) / denom) : 0;
  };
  const reportProgress = () => {
    const now = performance.now();
    if (now - told <= 100) return;
    const p = Math.max(maxProgress, computeProgress());
    maxProgress = p;
    peak = Math.max(peak, ff.memoryBytes);
    onProgress?.(p);
    told = now;
  };
  let nextBridgeIdx = 0;
  let inflight = null;

  const startBridge = (item, idx) => {
    const inputKey = item.run.input ?? 0;
    const src = sources[inputKey];
    const srcStream = src.info.streams[src.info.video];
    const decoderCfg = smartDecoders ? smartDecoders.get(joined ? item.run.file : undefined) : smartDecoder;
    const label = `run ${item.runIdx} ${item.kind} [${item.bridge.startUs}..${item.bridge.endUs}us]`;
    const promise = coder.prepare({
      inputKey, blob: src.blob, info: src.info, stream: srcStream, decoderCfg,
      startUs: item.bridge.startUs, endUs: item.bridge.endUs, outStartUs: item.bridge.outStartUs,
      runEndUs: item.run.endUs, isHeadBridge: item.kind === 'head', hasCopy: item.run.copyEndUs > item.run.copyStartUs,
      isLastRun: item.runIdx === smartRuns.length - 1, label,
      signal: bridgeAbort.signal, aborted: bridgeAborted,
      onProgress: (doneUs) => {
        bridgeDone[idx] = Math.max(bridgeDone[idx], Math.min(bridgeLengths[idx], doneUs));
        reportProgress();
      },
    });
    promise.catch(() => {});
    return promise;
  };
  let expectedBridgePackets = 0;
  const prefetchNext = () => {
    if (inflight === null && nextBridgeIdx < bridgeQueue.length && !bridgeAbort.signal.aborted) {
      inflight = { idx: nextBridgeIdx, promise: startBridge(bridgeQueue[nextBridgeIdx], nextBridgeIdx) };
    }
  };
  const flushBridge = async (runIdx, kind) => {
    const item = bridgeQueue[nextBridgeIdx];
    if (!item || item.runIdx !== runIdx || item.kind !== kind) return;
    prefetchNext();
    const { idx, promise } = inflight;
    inflight = null;
    nextBridgeIdx++;
    const packets = await promise;
    bridgeDone[idx] = bridgeLengths[idx];
    flushedBridgeUs += bridgeLengths[idx];
    reportProgress();
    // Kick off the subsequent bridge immediately so it runs on the GPU while packets write and the next run copies.
    prefetchNext();
    expectedBridgePackets += packets.length;
    for (const pkt of packets) {
      copying(() => job.writeBridgePacket(pkt.bytes, pkt.ptsUs, pkt.durUs, pkt.key));
      const written = output.settle();
      if (written) await raceStop(written);
    }
  };
  try {
    if (mix !== null || audioInfo !== null) {
      audioPipe = openAudioPipe(job, { mix, ownSoundJob, soundEncoderInfo: audioInfo, total, hasOwnSound, signal, check: checkCopy });
    }
    let runIdx = 0;
    if (smartRuns !== null) {
      const r0 = smartRuns[0];
      copying(() => job.setCopyWindow(r0.copyStartUs, r0.copyEndUs));
      await flushBridge(0, 'head');
      prefetchNext();
    }
    for (;;) {
      const step = copying(() => job.step());
      if (audioPipe !== null) await audioPipe.drain(copying);
      const written = output.settle();
      if (written) await raceStop(written);
      const ready = job.settleInputs();
      if (ready) await raceStop(ready);
      await breathe();
      checkCopy();
      reportProgress();
      if (step === STEP.PART && smartRuns !== null) {
        await flushBridge(runIdx, 'tail');
        runIdx++;
        const nextRun = smartRuns[runIdx];
        if (nextRun) {
          copying(() => job.setCopyWindow(nextRun.copyStartUs, nextRun.copyEndUs));
          await flushBridge(runIdx, 'head');
          prefetchNext();
        }
        continue;
      }
      if (step === STEP.DONE) {
        if (smartRuns !== null) {
          await flushBridge(runIdx, 'tail');
        }
        break;
      }
    }
    if (audioPipe !== null) {
      await audioPipe.finish(copying);
      const written = output.settle();
      if (written) await raceStop(written);
    }
    copying(() => job.finish());
    const counts = copying(() => job.videoFrames());
    const expectedTotal = expectedBridgePackets + counts.copied;
    if (counts.bridge !== expectedBridgePackets || counts.muxed !== expectedTotal || counts.muxed <= 0) {
      const msg = `copy export frame count mismatch: expected ${expectedTotal} (${expectedBridgePackets} bridge + ${counts.copied} copied), muxed ${counts.muxed} (${counts.bridge} bridge)`;
      console.warn(`[ffmpeg/web] ${msg}; falling back to full re-encode`);
      throw Object.assign(browserError('encode', new Error(msg)), { copying: true, videoCopyFailed: true });
    }
    onProgress?.(1);
    const copiedSound = typeof job.soundCopied === 'function' ? job.soundCopied() : copy !== COPY.PICTURES;
    const soundKind = !hasOutSound ? 'none' : copiedSound ? 'copy' : 'encode';
    return {
      memoryBytes: Math.max(peak, ff.memoryBytes), decodedBy: null, encodedBy: null, lengthUs: total,
      sound: soundKind,
      soundBy: soundKind === 'encode' ? (audioInfo !== null ? 'browser' : 'ffmpeg') : null,
    };
  } finally {
    signal?.removeEventListener('abort', abort);
    if (!bridgeAbort.signal.aborted) bridgeAbort.abort(new DOMException('Export finished.', 'AbortError'));
    if (inflight !== null) await inflight.promise.catch(() => {});
    audioPipe?.close();
    ownSoundJob?.close();
    mix?.close();
    coder?.close();
    job.close();
  }
}

/** The `data` of an image that is drawn as `overlayLayout` says. */
async function overlayPixels(given, { width, height, image: box }) {
  const image = given instanceof Blob ? await createImageBitmap(given) : given;
  try {
    const ctx = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
    ctx.imageSmoothingQuality = 'high';
    ctx.drawImage(image, box.left, box.top, box.width, box.height);
    return ctx.getImageData(0, 0, width, height).data;
  } finally {
    if (image !== given) image.close();
  }
}

/**
 * Has `job` lay `overlays`, of which something is seen (`isSeen`), on its pictures, which are frames `first` to `end` of the
 * result: one after the other, since there can be thousands, and the job keeps them small until they are seen.
 */
export async function layOver(job, overlays, { size, first = 0, end }, signal) {
  for (const { image, ...overlay } of overlays) {
    const layout = overlayLayout(overlay, size, first, end);
    if (layout.poses.length === 0) continue; // it comes and goes between two frames
    const data = await overlayPixels(image, layout).catch((error) => {
      throw new RangeError(`edit.overlays has an image that cannot be read: ${error.message}`);
    });
    signal?.throwIfAborted();
    job.overlay({ data, width: layout.width, height: layout.height, poses: layout.poses, fromUs: overlay.fromUs, untilUs: overlay.untilUs });
  }
}

/**
 * The job of an export that makes its pictures anew, of what `inputsOf` gave, and its `parts`. Without `output` the
 * caller takes the pictures. `more` is what else `ff.openJob` is to know.
 */
export function openExport(ff, { inputs, ofPart, joined, stream, edit, size }, output, more = {}) {
  const streamOf = (part) => inputs[ofPart(part)].stream;
  const parts = jobParts(streamOf, edit, size, { input: ofPart });
  const wantAudio = Boolean(more.audio);
  const job = ff.openJob(
    jobInputs(inputs).map((one, i) => ({ ...one, sound: wantAudio && one.sound, cutShort: mayBreakOff(inputs[i].info) })),
    output,
    {
      parts, joined, video: stream !== null, audio: false, encodeOutside: true,
      width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen, videoBitRate: 0, audioBitRate: 0,
      videoFilters: stream === null ? '' : videoFilters(edit, size), views: stream === null ? [] : jobViews(edit, size), audioFilters: '',
      covers: stream === null ? [] : jobCovers(streamOf, edit, parts), ...more,
    },
  );
  return { job, parts };
}

export const pumpOf = (ff, job, { inputs, parts, edit = null, size, signal, move, timeline = null, compact = false }) => {
  const targets = edit === null || timeline !== null ? null : parts.map((part) => surfaceReadSize(inputs[part.input].stream, edit, part.of, size));
  return new Pump(ff, job, { inputs, fps: size.fpsNum / size.fpsDen, signal, move, parts, timeline, targets, frameOf: framesOf(parts, size), compact });
};

/**
 * What the transitions and pictures in the picture of an export need beside what its `pump` goes through, or null where it
 * has none; `begin` comes behind the overlays.
 */
export const sidesOf = (ff, pump, { stream, edit, ...from }) =>
  (stream !== null && layered(edit) ? new Sides(ff, { ...from, stream, edit, bell: pump.bell }) : null);

/**
 * Takes an export through its input and until `isDone`, and then has `flush` get what is still on its way. `hasPictures`
 * says whether any came of a video. `tick` is called about ten times a second.
 */
export async function runExport(pump, { tick, isDone, flush, hasPictures }) {
  const { inputs, parts } = pump;
  const mark = inputs.some((one) => one.decoder !== null) ? new Mark() : null;
  await pump.run(tick);
  mark?.check(); // once is enough: every picture has been read by now
  while (!isDone()) await pump.settle();
  await flush?.();
  pump.check();
  if (inputs[0].stream === null || hasPictures()) return;
  const error = new FfmpegError(NO_PICTURE, 'no picture could be decoded');
  error.input = parts[0].input;
  throw inputs[error.input].decoder === null ? error : Object.assign(browserError('decode', error), { input: error.input }); // FFmpeg may see more
}

/**
 * Runs the export into `output`: `inputs`, `ofPart`, `joined` and `stream` are as `inputsOf` gives them. Returns what was
 * done; throws the signal's reason when it is aborted.
 */
export async function transcode(ff, { inputs, ofPart, joined, stream, output, edit, size: wanted, encoder, prefer = {}, sound = true, sounds = [], soundEncoder = null, overlays = [], compact = false, signal, onProgress, stall: stallOpts = null }) {
  const size = encoder === null ? { ...wanted, ...mpeg4Rate(wanted) } : wanted;
  const total = lengthUs(edit);
  const totalFrames = framesUntil(size, total);
  const fps = size.fpsNum / size.fpsDen;
  const hasOwnSound = sound && inputs.some((one) => one.info.audio !== null);
  const useDenoised = hasOwnSound && edit.denoise && inputs.some((one) => one.denoisedBlob);
  const mix = mixFor(ff, sounds, edit, hasOwnSound);
  const hasOutSound = hasOwnSound || mix !== null;
  const audioInfo = hasOutSound ? soundEncoder : null;
  const usedInputs = stream === null ? [] : [...new Set(edit.parts.map((part) => ofPart(part)))].map((i) => inputs[i]);
  const outMatrix = joined || size.height >= 720 ? 1 : 6;
  // Exports where any part keeps source pixels stay on FFmpeg filters to preserve 4:2:0 chroma sharpness on fine coloured text;
  // GPU export runs when every part scales, tilts, or blurs behind (or `prefer.draw === 'card'`), since it draws all frames or none.
  const needsResample = stream !== null && edit.parts.every((part) => !keepsPixels(inputs[ofPart(part)].stream, edit, part, size));
  const canGpu = stream !== null && encoder !== null && prefer.draw !== 'ffmpeg' && (needsResample || prefer.draw === 'card') && !isFirefox() && !layered(edit) && totalFrames > 0
    && usedInputs.every((one) => one.decoder !== null && !one.stream.hdr && !one.stream.isSquashed
      && (joined || (one.stream.primaries ?? 2) !== 12) && cardFor(one.stream, prefer) !== null);
  const gpuCard = canGpu ? cardFor(usedInputs[0].stream, prefer) : null;
  // WebKit's VideoDecoder labels BT.601 streams (H.264 and HEVC) as BT.709; skip GPU export up front to avoid a guaranteed draw fallback.
  const gpuReady = gpuCard !== null && usedInputs.every((one) => !((gpuCard.hasCurve || isWebKit()) && matrixOf(one.stream) !== 1));
  let gpu = null;
  if (gpuReady) {
    try {
      gpu = new ExportCard(gpuCard, size, outMatrix);
    } catch {
      gpu = null; // e.g. output exceeds card.largest; stay on FFmpeg filters without a retry
    }
  }
  let job, parts, ownSoundJob = null;
  try {
    ({ job, parts } = openExport(ff, { inputs, ofPart, joined, stream, edit, size }, output, {
      audio: hasOwnSound && !useDenoised, mix: mix !== null, encodeOutside: encoder !== null, drawOutside: gpu !== null,
      encodeAudio: audioInfo !== null, audioPadding: audioInfo?.priming ?? 0,
      videoBitRate: videoBitRate(size, encoder !== null), audioBitRate: audioInfo?.bitRate ?? AUDIO_BIT_RATE,
      audioFilters: audioFilters(edit),
      ...(gpu !== null ? { videoFilters: '', views: [], covers: [] } : {}),
    }));
    if (useDenoised) ownSoundJob = openDenoisedSound(ff, inputs, parts, joined, edit, audioFilters(edit));
  } catch (error) {
    gpu?.close();
    ownSoundJob?.close();
    job?.close();
    mix?.close();
    throw error;
  }

  const timeline = gpu !== null ? new Timeline({ parts, edit, size, fromNumber: 0 }) : null;
  const packets = []; // encoded, not yet in the file
  let numberDue = 0; // no picture before this one can still go into the file
  let keyAt = -Infinity;
  let ended = stream === null || encoder === null;
  let enc = null;
  let audioPipe = null;
  let encodedCount = 0;
  let receivedCount = 0;
  const pendingFrames = new Set();
  const watch = encoder !== null && stream !== null ? new StallWatch(stallOpts ?? {}) : null;
  const now = stallOpts?.now ?? (() => performance.now());
  let stallTimer = null;
  let onStall = null;
  const stalled = new Promise((_, reject) => { onStall = reject; });
  stalled.catch(() => {});

  const encoding = (work) => {
    try {
      return work();
    } catch (error) {
      throw pump.failure ?? browserError('encode', error); // why the encoder is closed, if it is
    }
  };
  const give = (f) => {
    const keyFrame = f.number - keyAt >= fps * 2;
    if (keyFrame) keyAt = f.number;
    encoding(() => {
      const ts = Math.round((f.number * 1e6) / fps);
      const picture = pictureOf(ff, f, size, stream, ts, Math.round(1e6 / fps));
      try {
        enc.encode(picture, { keyFrame });
        encodedCount++;
        pendingFrames.add(f.number);
        watch?.fed(enc.encodeQueueSize, now());
      } finally {
        picture.close();
      }
    });
  };
  // GPU double-PBO export state: overlap GPU draw+pack of run N with CPU readback+encode of run N-1.
  const gpuColorSpace = gpu !== null ? spaceOf(outMatrix, joined ? undefined : stream.primaries) : null;
  const frameDurUs = Math.round(1e6 / fps);
  let activeStretch = null; // { part, next, until, light, view, times, rendered }
  let pboPending = null; // { idx, from, to }
  let pboFlip = 0;
  let drainRun = null; // { view, next, to }
  const encodeI420Frame = (view, number) => {
    const keyFrame = number - keyAt >= fps * 2;
    if (keyFrame) keyAt = number;
    encoding(() => {
      const ts = Math.round((number * 1e6) / fps);
      const vf = new VideoFrame(view, {
        format: 'I420', codedWidth: size.width, codedHeight: size.height, timestamp: ts, duration: frameDurUs, colorSpace: gpuColorSpace,
      });
      try {
        enc.encode(vf, { keyFrame });
        encodedCount++;
        pendingFrames.add(number);
        watch?.fed(enc.encodeQueueSize, now());
      } finally {
        vf.close();
      }
    });
  };
  const drainPendingPbo = () => {
    const { idx, from, to } = pboPending;
    pboPending = null;
    drainRun = { view: gpu.readPbo(idx), next: from, to };
  };
  const nextGpuRun = () => {
    if (activeStretch === null) {
      const taken = timeline.take(0);
      if (taken === null) return null;
      if (taken.isNew) {
        try {
          gpu.load(taken.picture, inputs[parts[taken.part].input].stream);
        } finally {
          taken.picture.close();
        }
      }
      activeStretch = { part: taken.part, next: taken.number, until: taken.until, light: taken.light, view: taken.view, times: taken.times, rendered: false };
    }
    const s = activeStretch;
    const from = s.next;
    gpu.advanceOverlays(from);
    const to = gpu.overlayRunEnd(from, s.until);
    const needVideo = !s.rendered;
    // Only preserve rendered video in `fboVideo` when overlays split a single video frame into multiple runs.
    const preserveVideo = s.preserved || (needVideo && to < s.until);
    s.rendered = true;
    s.preserved = preserveVideo;
    s.next = to;
    if (s.next >= s.until) activeStretch = null;
    return { stretch: s, needVideo, preserveVideo, from, to };
  };
  const move = async () => {
    while (packets.length > 0) {
      const { bytes, number, key } = packets.shift();
      job.writePacket(bytes, number, key);
    }
    // The browser may keep the last pictures until flush, which itself waits for the mix.
    // Once it has every picture, let the mix finish even if positionUs() is still behind.
    if (audioPipe !== null) await audioPipe.drain(undefined, ended && enc !== null ? total : null);
    // Where FFmpeg encodes, that goes on within `join`.
    if (sides !== null && encoder === null) while (job.waits && sides.join());
    if (gpu !== null) {
      while (!ended && enc.encodeQueueSize < STALL_QUEUE) {
        if (drainRun !== null) {
          encodeI420Frame(drainRun.view, drainRun.next++);
          if (drainRun.next >= drainRun.to) drainRun = null;
          continue;
        }
        const run = nextGpuRun();
        if (run === null) {
          if (timeline.isDone) {
            if (pboPending !== null) {
              drainPendingPbo();
              continue;
            }
            ended = true;
          }
          break;
        }
        if (gpu.hasUnloadedOverlay()) await gpu.ensureOverlays(signal);
        if (run.needVideo) {
          const { stretch } = run;
          const partOf = parts[stretch.part].of;
          gpu.renderVideo(edit, partOf, stretch.light, {
            view: stretch.view, covers: coversAt(edit, partOf, stretch.times), preserveVideo: run.preserveVideo,
          });
        }
        const idx = pboFlip;
        pboFlip ^= 1;
        gpu.compositeAndPack(idx, run.preserveVideo);
        if (pboPending !== null) drainPendingPbo();
        pboPending = { idx, from: run.from, to: run.to };
      }
    } else {
      while (!ended && enc.encodeQueueSize < STALL_QUEUE) {
        const f = job.pull();
        if (f === null && sides !== null && job.waits && sides.join()) continue;
        if (f === null) break;
        if (f === false) ended = true;
        else give(f);
      }
    }
    const written = output.settle();
    if (written) await Promise.race([written, aborted]);
    sides?.lookAhead(job.positionUs());
    return (enc?.encodeQueueSize ?? 0) < STALL_QUEUE && !(sides !== null && job.waits);
  };
  const { aborted, letGo } = abortOf(signal);
  const pump = pumpOf(ff, job, { inputs, parts, edit, size, signal, move, timeline, compact });
  const sides = sidesOf(ff, pump, { inputs, ofPart, joined, stream, edit, size, signal });

  try {
    if (gpu !== null) gpu.prepareOverlays(overlays, Math.max(1, totalFrames));
    else await layOver(job, overlays, { size, end: Math.max(1, totalFrames) }, signal);
    if (mix !== null || audioInfo !== null) {
      audioPipe = openAudioPipe(job, {
        mix, ownSoundJob, soundEncoderInfo: audioInfo, total, hasOwnSound, signal,
        onError: (err) => pump.fail(err),
        check: () => {
          pump.check();
          audioPipe?.soundEncoder?.check();
        },
      });
    }
    sides?.begin(job);
    if (encoder !== null && stream !== null) {
      enc = encoding(() => new VideoEncoder({
        output: (chunk) => {
          const bytes = new Uint8Array(chunk.byteLength);
          chunk.copyTo(bytes);
          const number = Math.round((chunk.timestamp * fps) / 1e6);
          if (!pendingFrames.delete(number)) {
            const msg = `video encoder frame index mismatch: unexpected frame ${number} (ts=${chunk.timestamp})`;
            console.warn(`[ffmpeg/web] ${msg}`);
            return pump.fail(Object.assign(browserError('encode', new Error(msg)), { retryEncode: true }));
          }
          receivedCount++;
          watch?.out(enc.encodeQueueSize, now());
          if (number < numberDue) return pump.fail(Object.assign(browserError('encode', new Error('pictures out of order')), { disorder: true }));
          numberDue = number + 1;
          packets.push({ bytes, number, key: chunk.type === 'key' });
          pump.bell.ring();
        },
        error: (error) => pump.fail(browserError('encode', error)),
      }));
      enc.ondequeue = pump.bell.ring;
      encoding(() => enc.configure(encoder));
      stallTimer = setInterval(() => {
        if (enc !== null && watch.tick(enc.encodeQueueSize, now())) {
          clearInterval(stallTimer);
          stallTimer = null;
          rememberBrokenEncoder(encoder);
          const err = Object.assign(browserError('encode', new Error('video encoder stalled')), { stalled: true });
          pump.fail(err);
          onStall(err);
        }
      }, stallOpts?.tickMs ?? STALL_TICK_MS);
    }
    let peak = ff.memoryBytes;
    await runExport(pump, {
      tick: () => {
        peak = Math.max(peak, ff.memoryBytes);
        onProgress?.(Math.min(1, job.positionUs() / total));
      },
      isDone: () => ended && (audioPipe === null || audioPipe.done) && !(sides !== null && job.waits),
      flush: (audioPipe !== null || enc !== null) ? (async () => {
        if (audioPipe !== null) await audioPipe.finish();
        if (enc !== null) {
          watch?.flushing(enc.encodeQueueSize, now());
          await Promise.race([enc.flush(), aborted, stalled]).catch((error) => {
            throw signal?.aborted ? signal.reason : (pump.failure ?? browserError('encode', error));
          });
          await pump.settle();
        }
        pump.check();
        audioPipe?.soundEncoder?.check();
        if (gpu !== null && encodedCount !== totalFrames) throw browserError('draw', new Error(`encoded ${encodedCount} of ${totalFrames} frames`));
        // Before it is asked whether there is any picture at all: an encoder that gave none is no decoder that did.
        if (enc === null || (receivedCount === encodedCount && pendingFrames.size === 0 && packets.length === 0)) return;
        const missing = [...pendingFrames].slice(0, 8).join(',');
        const msg = `video encoder frame mismatch: fed ${encodedCount}, encoded ${receivedCount}, missing [${missing}]`;
        console.warn(`[ffmpeg/web] ${msg}`);
        throw Object.assign(browserError('encode', new Error(msg)), { retryEncode: true });
      }) : null,
      hasPictures: () => job.positionUs() > 0,
    });
    if (stream === null && job.positionUs() === 0) throw new FfmpegError(NO_SOUND, 'no sound could be decoded');
    try {
      job.finish();
    } catch (error) {
      if (error instanceof FfmpegError && error.code === FRAME_COUNT && encoder !== null) {
        throw Object.assign(browserError('encode', error), { retryEncode: true });
      }
      throw error;
    }
    onProgress?.(1);
    return {
      memoryBytes: Math.max(peak, ff.memoryBytes), ...madeBy(inputs, encoder), lengthUs: total,
      sound: hasOutSound ? 'encode' : 'none',
      soundBy: hasOutSound ? (audioInfo !== null ? 'browser' : 'ffmpeg') : null,
    };
  } finally {
    if (stallTimer !== null) clearInterval(stallTimer);
    letGo();
    pump.close();
    gpu?.close();
    if (enc !== null && enc.state !== 'closed') enc.close();
    await sides?.close();
    audioPipe?.close();
    ownSoundJob?.close();
    mix?.close();
    job.close();
  }
}
