// Pictures of the browser's decoder made on the graphics card, as FFmpeg's filters would make them: preview and playback
// never copy into FFmpeg's memory, and ExportCard packs studio-range I420 via PBOs for WebCodecs VideoEncoder. What is to
// be done to them, and with which numbers, says edit.js for both.

import { isMadeRgb, matrixOf } from './codecs.js';
import { BEFORE_SMALL, BEHIND, colourTables, cubicOf, frameStartUs, overlayLayout, placeBehind, placeOf } from './edit.js';
import { Hider } from './hider.js';
import { AREA, BICUBIC, cardError, CUBIC, SCALED, SPLINE, TENT } from './shaders.js';
import { breathe, isSurface, spaceOf } from './transcode.js';

// What red and blue are of the light, by the name that a picture of the browser gives its matrix, and FFmpeg's number.
const [HD, SD, WIDE] = [[0.2126, 0.0722], [0.299, 0.114], [0.2627, 0.0593]];
const MATRICES = { bt709: HD, smpte170m: SD, bt470bg: SD, 'bt2020-ncl': WIDE, 1: HD, 5: SD, 6: SD, 9: WIDE };
// The spaces in which a canvas can hold what a file with such primaries has, by FFmpeg's numbers (2: it does not say).
// BT.601's of America are taken for those of BT.709, as browsers do; but see `curveOf` for Safari.
const SPACES = { 1: 'srgb', 2: 'srgb', 6: 'srgb', 12: 'display-p3' };
// From such primaries to those of BT.709, for the light and column by column: joined files all become that. The same as
// in FFmpeg's place, `to_primaries` in the bridge.
const P3 = [1.22494, -0.042057, -0.019638, -0.22494, 1.042057, -0.078636, 0, 0, 1.098274];
const TO_709 = {
  5: [1.044043, 0, 0, -0.044043, 1, 0.011793, 0, 0, 0.988207],
  9: [1.660491, -0.12455, -0.018151, -0.587641, 1.1329, -0.100579, -0.07285, -0.008349, 1.11873],
  11: P3, 12: P3,
};

const VERTEX = `#version 300 es
in vec2 corner;
out vec2 at;
void main() {
  at = vec2(corner.x + 1.0, 1.0 - corner.y) / 2.0;
  gl_Position = vec4(corner, 0, 1);
}`;

// One picture at one go. What the browser made of its YUV is turned back with the matrix of the browser and rounded, so that
// the tables get the very numbers of the file.
const FRAGMENT = `#version 300 es
precision highp float;
precision highp int;
in vec2 at;
out vec4 result;
uniform sampler2D picture;
uniform sampler2D tables; // 256 x 3, for Y, U and V
uniform vec3 placeX, placeY; // see placeOf
uniform vec4 piece; // of the picture, its left, top, right and bottom
uniform vec2 pixels; // of the picture that go into one of the result, at least 1
uniform vec2 edge; // so many of the result it is large where its edges may lie between two of them; else 0; below that it has none
uniform int kind;
uniform bool tabled;
uniform bool isBlurred; // what is beyond the picture is not black, but this small one
uniform sampler2D behind;
uniform vec3 behindX, behindY; // see placeBehind
uniform mat3 toYuv, toRgb;
uniform float light;
uniform bool bent, american, wide;
uniform mat3 to709; // where it is wide
uniform sampler2D curve; // see curveOf

vec3 lightOf(vec3 x) { return mix(x / 12.92, pow((x + 0.055) / 1.055, vec3(2.4)), step(0.04045, x)); }
vec3 signalOf(vec3 x) { return mix(x * 12.92, 1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, x)); }

${SCALED}

void main() {
  vec2 where = vec2(dot(placeX, vec3(at, 1)), dot(placeY, vec3(at, 1)));
  // How much of this pixel the picture has.
  bool isBeyond = any(lessThan(where, piece.xy - 1e-6)) || any(greaterThan(where, piece.zw + 1e-6));
  vec2 within = clamp(min(where - piece.xy, piece.zw - where) * edge + 0.5, 0.0, 1.0);
  float much = edge.x > 0.0 ? within.x * within.y : edge.x < 0.0 || !isBeyond ? 1.0 : 0.0;
  vec3 rgb = vec3(0); // the bars
  if (much < 1.0 && isBlurred) rgb = float(${BEHIND.light}) * scaled(behind, vec2(dot(behindX, vec3(at, 1)), dot(behindY, vec3(at, 1))), vec2(1), SPLINE, vec4(0, 0, 1, 1));
  if (much > 0.0) rgb = mix(rgb, scaled(picture, where, pixels, kind, piece), much);
  if (wide) rgb = signalOf(clamp(to709 * lightOf(rgb), 0.0, 1.0));
  if (tabled) {
    ivec3 n = ivec3(clamp(floor(toYuv * rgb * vec3(219, 224, 224) + vec3(16.5, 128.5, 128.5)), 0.0, 255.0));
    vec3 yuv = vec3(texelFetch(tables, ivec2(n.x, 0), 0).r, texelFetch(tables, ivec2(n.y, 1), 0).r, texelFetch(tables, ivec2(n.z, 2), 0).r) * 255.0;
    rgb = toRgb * ((yuv - vec3(16, 128, 128)) / vec3(219, 224, 224));
  }
  rgb = clamp(rgb * light, 0.0, 1.0); // cut off last, since the fades of FFmpeg still have what is brighter than white
  if (bent) {
    vec3 x = (rgb * 219.0 + 0.5) / 220.0;
    rgb = vec3(texture(curve, vec2(x.r, 0.5)).r, texture(curve, vec2(x.g, 0.5)).r, texture(curve, vec2(x.b, 0.5)).r);
    if (american) {
      rgb = signalOf(clamp(mat3(0.9395, 0.0178, -0.0016, 0.0502, 0.9658, -0.0044, 0.0103, 0.0164, 1.0060) * lightOf(rgb), 0.0, 1.0));
    }
  }
  result = vec4(rgb, 1);
}`;

// Makes `picture` as small as `target`, its first row again the first one in memory.
const SHRINK = `#version 300 es
precision highp float;
precision highp int;
out vec4 result;
uniform sampler2D picture;
uniform vec2 target;
uniform int kind;
${SCALED}

void main() {
  result = vec4(scaled(picture, gl_FragCoord.xy / target, max(vec2(1), vec2(textureSize(picture, 0)) / target), kind, vec4(0, 0, 1, 1)), 1);
}`;

// 1D separable bicubic downscale (top-down): pass 0 horizontal (srcW x srcH -> outW x srcH), pass 1 vertical + grade + fade.
const SEP_BICUBIC = `#version 300 es
precision highp float;
precision highp int;
out vec4 result;
uniform sampler2D picture;
uniform sampler2D tables;
uniform float scale;
uniform int dir;
uniform vec2 target;
uniform bool tabled, wide;
uniform mat3 toYuv, toRgb, to709;
uniform float light;

vec3 lightOf(vec3 x) { return mix(x / 12.92, pow((x + 0.055) / 1.055, vec3(2.4)), step(0.04045, x)); }
vec3 signalOf(vec3 x) { return mix(x * 12.92, 1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, x)); }

float bicubic(float x) {
  x = abs(x);
  if (x < 1.0) return 1.0 + x * x * (1.4 * x - 2.4);
  return x < 2.0 ? 2.4 + x * (-4.8 + x * (3.0 - 0.6 * x)) : 0.0;
}

void main() {
  ivec2 size = textureSize(picture, 0);
  int limit = (dir == 0 ? size.x : size.y) - 1;
  float coord = (dir == 0 ? gl_FragCoord.x / target.x * float(size.x) : gl_FragCoord.y / target.y * float(size.y)) - 0.5;
  int fixedC = dir == 0 ? int(gl_FragCoord.y) : int(gl_FragCoord.x);
  float reach = scale * 2.0;
  int first = int(floor(coord - reach)) + 1;
  int last = int(ceil(coord + reach)) - 1;
  vec3 sum = vec3(0);
  float all = 0.0;
  for (int i = first; i <= last; i++) {
    float w = bicubic((float(i) - coord) / scale);
    int c = clamp(i, 0, limit);
    sum += w * texelFetch(picture, dir == 0 ? ivec2(c, fixedC) : ivec2(fixedC, c), 0).rgb;
    all += w;
  }
  vec3 rgb = clamp(sum / all, 0.0, 1.0);
  if (dir == 1) {
    if (wide) rgb = signalOf(clamp(to709 * lightOf(rgb), 0.0, 1.0));
    if (tabled) {
      ivec3 n = ivec3(clamp(floor(toYuv * rgb * vec3(219, 224, 224) + vec3(16.5, 128.5, 128.5)), 0.0, 255.0));
      vec3 yuv = vec3(texelFetch(tables, ivec2(n.x, 0), 0).r, texelFetch(tables, ivec2(n.y, 1), 0).r, texelFetch(tables, ivec2(n.z, 2), 0).r) * 255.0;
      rgb = toRgb * ((yuv - vec3(16, 128, 128)) / vec3(219, 224, 224));
    }
    rgb = clamp(rgb * light, 0.0, 1.0);
  }
  result = vec4(rgb, 1.0);
}`;

// Composites a premultiplied overlay texture onto a top-down RGBA8 target. Moving or scaled overlays integrate each
// source texel with the exact curve of `overlay_until` / `overlay_line` in `native/pion_ffmpeg_web_overlay.h` so
// edges move smoothly without snapping to whole pixels and shrinking images retain fine detail.
const OVERLAY = `#version 300 es
precision highp float;
precision highp int;
out vec4 result;
uniform sampler2D picture;
uniform vec4 rect;
uniform float share;
uniform bool isWhole;

float overlayUntil(float x) {
  float beyond = abs(x) - 0.5;
  if (beyond <= 0.0) return 0.5 + x;
  float reach = beyond < 1.0 ? 1.0 + 0.4 * beyond * (1.0 - beyond) : 1.0;
  return x > 0.0 ? reach : 1.0 - reach;
}

float overlayWeight(float from, float each, float apart) {
  return 0.5 * (
    overlayUntil((from + 1.0 - apart) / each) + overlayUntil((from + 1.0 + apart) / each) -
    overlayUntil((from - apart) / each) - overlayUntil((from + apart) / each)
  );
}

void main() {
  if (isWhole) {
    result = texelFetch(picture, ivec2(gl_FragCoord.xy - rect.xy), 0) * share;
    return;
  }
  vec2 texSize = vec2(textureSize(picture, 0));
  vec2 each = texSize / rect.zw;
  vec2 apart = max(vec2(0.0), 1.0 - each) * 0.5;
  vec2 middle = (gl_FragCoord.xy - rect.xy) * each;
  vec2 reach = 1.5 * max(vec2(1.0), each);
  ivec2 first = max(ivec2(floor(middle - reach)), ivec2(0));
  ivec2 last = min(ivec2(ceil(middle + reach)), ivec2(texSize) - 1);
  vec4 sum = vec4(0.0);
  for (int y = first.y; y <= last.y; y++) {
    vec4 row = vec4(0.0);
    for (int x = first.x; x <= last.x; x++) {
      row += overlayWeight(float(x) - middle.x, each.x, apart.x) * texelFetch(picture, ivec2(x, y), 0);
    }
    sum += overlayWeight(float(y) - middle.y, each.y, apart.y) * row;
  }
  // Divide out premultiplied alpha before clamping, matching native/pion_ffmpeg_web_overlay.h:
  // otherwise sharp weights > 1.0 at edges brighten non-white colours.
  if (sum.a <= 0.5 / 255.0) {
    result = vec4(0.0);
    return;
  }
  float all = min(sum.a, 1.0);
  result = vec4(clamp(sum.rgb / sum.a, 0.0, 1.0) * all, all) * share;
}`;

// Packs a top-down RGBA8 image (W x H, both even) into planar studio-range I420 bytes inside an RGBA8 FBO.
const PACK_I420 = `#version 300 es
precision highp float;
precision highp int;
out vec4 result;
uniform sampler2D picture;
uniform ivec2 outSize;
uniform int packWidth;
uniform bool aligned4;
uniform vec3 yRow, uRow, vRow;

float luma(vec3 c) { return clamp(dot(yRow, c) * 219.0 + 16.0, 16.0, 235.0) / 255.0; }
float cb(vec3 c) { return clamp(dot(uRow, c) * 224.0 + 128.0, 16.0, 240.0) / 255.0; }
float cr(vec3 c) { return clamp(dot(vRow, c) * 224.0 + 128.0, 16.0, 240.0) / 255.0; }

vec3 sample2x2(int cx, int cy) {
  int x = cx * 2, y = cy * 2;
  return 0.25 * (
    texelFetch(picture, ivec2(x, y), 0).rgb +
    texelFetch(picture, ivec2(x + 1, y), 0).rgb +
    texelFetch(picture, ivec2(x, y + 1), 0).rgb +
    texelFetch(picture, ivec2(x + 1, y + 1), 0).rgb
  );
}

vec3 chromaSample(int linearIdx, int halfW) {
  int cy = linearIdx / halfW;
  return sample2x2(linearIdx - cy * halfW, cy);
}

float byteAt(int idx, int W, int H) {
  int yBytes = W * H;
  if (idx < yBytes) {
    int y = idx / W;
    return luma(texelFetch(picture, ivec2(idx - y * W, y), 0).rgb);
  }
  int halfW = W >> 1;
  int uvBytes = halfW * (H >> 1);
  int rel = idx - yBytes;
  if (rel < uvBytes) {
    int cy = rel / halfW;
    return cb(sample2x2(rel - cy * halfW, cy));
  }
  int vRel = rel - uvBytes;
  if (vRel < uvBytes) {
    int cy = vRel / halfW;
    return cr(sample2x2(vRel - cy * halfW, cy));
  }
  return 0.0;
}

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  int W = outSize.x, H = outSize.y;
  if (aligned4) {
    if (p.y < H) {
      int x = p.x * 4;
      result = vec4(
        luma(texelFetch(picture, ivec2(x, p.y), 0).rgb),
        luma(texelFetch(picture, ivec2(x + 1, p.y), 0).rgb),
        luma(texelFetch(picture, ivec2(x + 2, p.y), 0).rgb),
        luma(texelFetch(picture, ivec2(x + 3, p.y), 0).rgb)
      );
      return;
    }
    int quarterH = H >> 2;
    int rel = p.y - H;
    bool isV = rel >= quarterH;
    int cRow = isV ? rel - quarterH : rel;
    int halfW = W >> 1;
    int lin = cRow * W + p.x * 4;
    // When W % 8 == 4, a chroma row has (W / 2) % 4 == 2 bytes and wraps mid-texel.
    vec3 c0 = chromaSample(lin, halfW);
    vec3 c1 = chromaSample(lin + 1, halfW);
    vec3 c2 = chromaSample(lin + 2, halfW);
    vec3 c3 = chromaSample(lin + 3, halfW);
    result = isV ? vec4(cr(c0), cr(c1), cr(c2), cr(c3)) : vec4(cb(c0), cb(c1), cb(c2), cb(c3));
    return;
  }
  int base = (p.y * packWidth + p.x) * 4;
  result = vec4(byteAt(base, W, H), byteAt(base + 1, W, H), byteAt(base + 2, W, H), byteAt(base + 3, W, H));
}`;

// Column by column, as WebGL wants them.
const toYuv = ([r, b]) => {
  const g = 1 - r - b;
  const [u, v] = [2 * (1 - b), 2 * (1 - r)];
  return [r, -r / u, (1 - r) / v, g, -g / u, -g / v, b, (1 - b) / u, -b / v];
};
const toRgb = ([r, b]) => {
  const g = 1 - r - b;
  const [u, v] = [2 * (1 - b), 2 * (1 - r)];
  return [1, 1, 1, 0, (-b * u) / g, u, v, (-r * v) / g, 0];
};

/**
 * What this browser shows for each of the 220 greys of a video, of black to white; null where that is what the file says.
 * Safari shows BT.709 lighter than that wherever it knows it for a video: in a <video>, in a picture that FFmpeg made and
 * in one of an export. A canvas is none, so what is drawn there has to be as light by itself. Safari also takes the
 * primaries of BT.601's America for what they are (`american`), of the light itself.
 */
function curveOf() {
  const [width, height] = [220, 2];
  const yuv = new Uint8Array(width * height * 1.5).fill(128);
  for (let i = 0; i < width * height; i++) yuv[i] = 16 + (i % width);
  const picture = new VideoFrame(yuv, { format: 'I420', codedWidth: width, codedHeight: height, timestamp: 0, colorSpace: spaceOf(1) });
  const c = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
  c.drawImage(picture, 0, 0);
  picture.close();
  const { data } = c.getImageData(0, 0, width, 1);
  const shown = Uint8Array.from({ length: width }, (_, i) => data[i * 4]);
  return shown.every((v, i) => Math.abs(v - (i * 255) / 219) <= 1.5) ? null : shown;
}

let shared = null; // one canvas for a worker: browsers let a page have only a few
let losses = 0;
// So many pictures may wait for the card at once. Drawing only asks for it: where the card is slower than the video, all that
// is asked for piles up with the pictures it needs, without a limit.
const MOST_ASKED = 3;
const LOOK_MS = 4;
// WebGL that the processor stands in for. Some browsers do not count that as a major caveat.
const SOFTWARE = /swiftshader|llvmpipe|softpipe|software|basic render/i;
// Of what kinds of streams the pictures came with another matrix: Safari calls H.264 in BT.601 BT.709, told or not.
const misnamed = new Set();
const kindOf = (stream) => `${stream.codec} ${stream.hdr ? 'HDR' : matrixOf(stream)}`;

/**
 * The graphics card, for pictures of `stream`; null where it cannot be had, or is not to be trusted with them. With
 * `draw: 'card'` one that the processor stands in for will do, though it is slower than FFmpeg.
 */
export function cardFor(stream, { draw } = {}) {
  if ((!stream.wide && SPACES[stream.primaries ?? 2] === undefined) || typeof OffscreenCanvas === 'undefined' || losses > 1 || misnamed.has(kindOf(stream))) return null;
  if (shared?.released || shared?.gl.isContextLost()) shared = null;
  try {
    shared ??= new Card(draw === 'card');
  } catch {
    return null;
  }
  return Math.max(stream.width, stream.height) <= shared.largest ? shared : null;
}

/** Which of its ways are Firefox's own no page can ask, only for the name. The one on an iPhone is Safari and does not say this. */
export const isFirefox = () => /\bGecko\/\d/.test(globalThis.navigator?.userAgent);

/** WebKit (Safari / WKWebView), whose VideoDecoder labels BT.601 streams as BT.709 regardless of container/height. */
export const isWebKit = () => /\bAppleWebKit\b/.test(globalThis.navigator?.userAgent) && !/Chrome\/|Chromium\/|CriOS\/|Edg\/|OPR\/|FxiOS\//.test(globalThis.navigator?.userAgent);

/**
 * Whether a worker had better not ask for what WebGL has drawn by `transferToImageBitmap`. Firefox (162) reads all of it back while the
 * worker waits. With little else to do that takes 40 ms on a Mac for 1280 x 720 and 60 to 80 for 1920 x 1080, on a busy one several
 * times as much, and of 30 pictures a second some 20 came, or 4. On Linux it takes 5 and 9. `Card.readBack` goes another way.
 */
const isSlowToGive = () => isFirefox() && /\bMacintosh\b/.test(navigator.userAgent);

/** Whether this worker currently holds a live shared WebGL 2 context. */
export const hasSharedCard = () => Boolean(shared && !shared.released && !shared.gl.isContextLost());

/** Releases the worker's shared WebGL 2 context while idle, without counting as a context loss. */
export function releaseSharedCard() {
  shared?.release();
}

class Card {
  constructor(anyCard) {
    this.canvas = new OffscreenCanvas(16, 16);
    // Not `alpha: false`, though nothing is clear: Chrome's page dies when it hands a bitmap of such a canvas to WebGPU.
    const gl = this.canvas.getContext('webgl2', { antialias: false, depth: false, failIfMajorPerformanceCaveat: !anyCard });
    if (gl === null) throw cardError('no WebGL 2');
    const names = gl.getExtension('WEBGL_debug_renderer_info');
    if (!anyCard && SOFTWARE.test(gl.getParameter(names?.UNMASKED_RENDERER_WEBGL ?? gl.RENDERER))) throw cardError('no card');
    this.gl = gl;
    this.largest = gl.getParameter(gl.MAX_TEXTURE_SIZE);
    this.program = this.link(FRAGMENT);
    gl.useProgram(this.program);
    this.at = this.places(this.program, ['picture', 'tables', 'placeX', 'placeY', 'piece', 'pixels', 'edge', 'kind', 'cubic', 'tabled', 'toYuv', 'toRgb', 'light', 'bent', 'american', 'curve', 'wide', 'to709', 'isBlurred', 'behind', 'behindX', 'behindY']);
    gl.uniform1i(this.at.tables, 1);
    gl.uniform1i(this.at.curve, 2);
    gl.uniform1i(this.at.behind, 3);
    gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer());
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 3, -1, -1, 3]), gl.STATIC_DRAW);
    gl.enableVertexAttribArray(0);
    gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    const curve = curveOf();
    this.hasCurve = curve !== null;
    gl.uniform1i(this.at.bent, this.hasCurve);
    if (curve === null) return;
    gl.activeTexture(gl.TEXTURE2);
    this.texture(gl.LINEAR);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, curve.length, 1, 0, gl.RED, gl.UNSIGNED_BYTE, curve);
  }

  link(fragment) {
    const { gl } = this;
    const program = gl.createProgram();
    for (const [kind, source] of [[gl.VERTEX_SHADER, VERTEX], [gl.FRAGMENT_SHADER, fragment]]) {
      const shader = gl.createShader(kind);
      gl.shaderSource(shader, source);
      gl.compileShader(shader);
      gl.attachShader(program, shader);
    }
    gl.bindAttribLocation(program, 0, 'corner');
    gl.linkProgram(program);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
      this.check(); // then that is why
      throw cardError(gl.getProgramInfoLog(program));
    }
    return program;
  }

  places(program, names) {
    return Object.fromEntries(names.map((name) => [name, this.gl.getUniformLocation(program, name)]));
  }

  /** Draws `from` as small as each of `steps`, `{ texture, width, height, kind }`, one out of the other. */
  shrink(from, steps) {
    const { gl } = this;
    if (this.shrinker === undefined) {
      const program = this.link(SHRINK);
      this.shrinker = { program, at: this.places(program, ['target', 'kind']), buffer: gl.createFramebuffer() };
    }
    const { program, at, buffer } = this.shrinker;
    gl.useProgram(program);
    gl.bindFramebuffer(gl.FRAMEBUFFER, buffer);
    gl.activeTexture(gl.TEXTURE0);
    for (const { texture, width, height, kind } of steps) {
      gl.bindTexture(gl.TEXTURE_2D, from);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
      gl.viewport(0, 0, width, height);
      gl.uniform2f(at.target, width, height);
      gl.uniform1i(at.kind, kind);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      from = texture;
    }
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.useProgram(this.program);
  }

  texture(filter = this.gl.NEAREST) {
    const { gl } = this;
    const texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, texture);
    for (const [name, value] of [
      [gl.TEXTURE_MIN_FILTER, filter], [gl.TEXTURE_MAG_FILTER, filter], [gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE], [gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE],
    ]) gl.texParameteri(gl.TEXTURE_2D, name, value);
    return texture;
  }

  looking = null;
  flat = null; // the canvas for what is read back, and its `pixels`
  pixels = null;
  asked = []; // a fence behind each picture that the card may not have drawn yet
  released = false;

  /** Notes that a picture was asked for. */
  ask() {
    const { gl } = this;
    const fence = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (fence !== null) this.asked.push(fence); // else nobody could say when it is done
    gl.flush();
  }

  /** Whether the card has so much to do that nothing more is to be asked for. The answer changes only between two tasks. */
  get isBusy() {
    const { gl, asked } = this;
    while (asked.length > 0 && (this.released || gl.isContextLost() || gl.getSyncParameter(asked[0], gl.SYNC_STATUS) !== gl.UNSIGNALED)) gl.deleteSync(asked.shift());
    return asked.length >= MOST_ASKED;
  }

  /**
   * The picture that was just drawn, standing on its head, as an ImageBitmap, once the card has copied it into a buffer. Meanwhile the
   * worker is free: only 2 to 5 ms of it are its own.
   */
  async readBack({ width, height }) {
    const { gl } = this;
    let [buffer, fence] = [null, null];
    try {
      buffer = gl.createBuffer();
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, buffer);
      gl.bufferData(gl.PIXEL_PACK_BUFFER, width * height * 4, gl.STREAM_READ);
      gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, 0);
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
      fence = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
      this.ask();
      let state;
      do {
        await breathe(); // a timer that is set in another's turn waits for 4 ms, and here one would follow the other as long as it plays
        await new Promise((resolve) => setTimeout(resolve, 1));
        this.check();
        state = fence && gl.getSyncParameter(fence, gl.SYNC_STATUS);
      } while (state === gl.UNSIGNALED);
      if (state !== gl.SIGNALED) throw cardError('nothing says when it is read back');
      if (this.flat?.canvas.width !== width || this.flat.canvas.height !== height) {
        this.dropFlat();
        this.flat = new OffscreenCanvas(width, height).getContext('2d', { alpha: false, willReadFrequently: true });
        if (this.flat === null) throw cardError('no canvas');
        this.pixels = new ImageData(width, height);
      }
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, buffer);
      gl.getBufferSubData(gl.PIXEL_PACK_BUFFER, 0, this.pixels.data);
      const error = gl.getError(); // else the picture before would come once more
      this.check();
      if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
      // Not `createImageBitmap`, which has the page itself copy what a worker gives it, and waits for that.
      this.flat.putImageData(this.pixels, 0, 0);
      if (this.flat.isContextLost?.()) throw cardError('the canvas has gone');
      return this.flat.canvas.transferToImageBitmap();
    } catch (error) {
      this.dropFlat(); // in whatever state it is
      this.check();
      throw error.outside ? error : cardError(error.message);
    } finally {
      gl.deleteSync(fence);
      gl.deleteBuffer(buffer);
    }
  }

  dropFlat() {
    if (this.flat !== null) this.flat.canvas.width = this.flat.canvas.height = 0;
    this.flat = this.pixels = null;
  }

  /** Until it is no longer busy. */
  ready() {
    const look = async () => {
      while (this.isBusy) await new Promise((resolve) => setTimeout(resolve, LOOK_MS));
    };
    // Not in `look`, which may end before it is noted here.
    return (this.looking ??= look().finally(() => {
      this.looking = null;
    }));
  }

  /**
   * Intentionally releases the WebGL 2 context and backing canvas while idle so the GPU process frees driver
   * allocations without counting as a hardware context loss (`losses` stays unchanged).
   */
  release() {
    if (this.released) return;
    this.released = true;
    const { gl, asked } = this;
    while (asked.length > 0) gl.deleteSync(asked.shift());
    this.canvas.width = this.canvas.height = 0;
    this.dropFlat();
    if (shared === this) shared = null;
    if (!gl.isContextLost()) gl.getExtension('WEBGL_lose_context')?.loseContext();
  }

  /** Throws when the card has gone: what was drawn since may be black. */
  check() {
    if (this.released) throw cardError('the graphics card was released');
    if (!this.gl.isContextLost()) return;
    if (shared === this) {
      shared = null;
      losses++;
    }
    throw cardError('the graphics card has gone');
  }
}

const colourKey = (part) => (part.look === 'none' && part.contrast === 1 && part.brightness === 0 && part.saturation === 1 && part.warmth === 0
  ? null
  : `${part.look}|${part.brightness}|${part.contrast}|${part.saturation}|${part.warmth}`);

/** The pictures of a file, or of joined ones, for one that shows them. It holds a picture and the table of the active look. */
export class Painter {
  tableTexture = null;
  tableKey = null;
  light = null; // the canvas for HDR
  small = null; // { key, steps } of the pictures for what lies behind; `key` is null when they are of another one
  hider = null; // has the picture with its covers, once there are some
  picture = null; // { width, height, matrix, stream } of what is in the texture

  constructor(card) {
    Object.assign(this, { card, texture: null });
  }

  /** Takes on a picture of `stream` by the decoder, which is no longer needed then. */
  load(frame, stream) {
    const { gl } = this.card;
    const { width, height } = frame.visibleRect;
    if (stream.hdr) return this.loadHdr(frame, stream);
    const matrix = MATRICES[stream.matrix < 1 ? frame.colorSpace.matrix : matrixOf(stream)];
    const isRgb = isMadeRgb(frame, stream);
    // Firefox makes RGB by the matrix of the file and then says BT.709 of all, and that no range is full.
    if (isRgb && stream.fullRange) throw cardError('RGB that was made of a full range');
    const isNamed = matrix !== undefined && (isRgb || MATRICES[frame.colorSpace.matrix] === matrix);
    if (!isNamed) {
      misnamed.add(kindOf(stream));
      throw cardError(`a picture in ${frame.colorSpace.matrix}, ${stream.matrix}`);
    }
    this.upload(frame, { width, height, matrix, stream });
  }

  /**
   * HDR, brought down to the light and the colours of others by a canvas of the browser, as `push` gives it to FFmpeg. Only
   * pictures without a format: of others FFmpeg gets the numbers of the file, and brings them down itself.
   */
  loadHdr(frame, stream) {
    const { width, height } = frame.visibleRect;
    if (isMadeRgb(frame, stream) || !isSurface(frame)) {
      misnamed.add(kindOf(stream));
      throw cardError(`HDR in ${frame.format}`);
    }
    if (this.light?.canvas.width !== width || this.light.canvas.height !== height) {
      this.light = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: false });
      if (this.light === null) throw cardError('no canvas');
      this.light.globalCompositeOperation = 'copy';
    }
    this.light.drawImage(frame, 0, 0, width, height);
    if (this.light.isContextLost?.()) throw cardError('the canvas has gone');
    // Its colours are changed in the matrix in which FFmpeg gets it, `yuv_of` in the bridge.
    const own = matrixOf(stream);
    this.upload(this.light.canvas, { width, height, matrix: MATRICES[[1, 5, 6].includes(own) ? own : matrixOf({ matrix: 2, height })], stream });
  }

  upload(source, about) {
    const { gl } = this.card;
    const { width, height } = about;
    gl.activeTexture(gl.TEXTURE0);
    this.texture ??= this.card.texture();
    gl.bindTexture(gl.TEXTURE_2D, this.texture);
    const isAnother = this.picture?.width !== width || this.picture?.height !== height;
    // The browser makes RGB of it, by the matrix and the range that it says the picture has, and nothing else. By another
    // one than the file's, strong colours are cut off there for good.
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, source);
    this.picture = null;
    if (this.small !== null) this.small.key = null;
    this.hider?.forget();
    // Asking waits for the card, so only where something is new.
    const error = isAnother ? gl.getError() : gl.NO_ERROR;
    this.card.check();
    if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
    this.picture = about;
  }

  /**
   * The picture as `part` of `edit` shows it, with that much `light`, as an ImageBitmap or the promise of one; `fine`: scaled as in an
   * export. `view`: the piece of that which alone is seen (see `viewsOf`), or null. `covers`: those that lie on it (see `coversAt`).
   */
  paint(edit, part, size, light, { fine = false, view = null, covers = [] } = {}) {
    const { card, picture } = this;
    const { stream } = picture;
    const joined = edit.canvas !== null; // then all is BT.709 before its colours are changed
    const primaries = joined ? 1 : (stream.primaries ?? 2);
    const matrix = joined ? HD : picture.matrix;
    const { gl, canvas, at } = card;
    this.card.check();
    // First they are covered, and everything else is done to what is there then.
    if (covers.length > 0) this.hider ??= new Hider(card);
    const texture = covers.length > 0 ? this.hider.cover(this.texture, picture, covers) : this.texture;
    const behind = placeBehind(stream, edit, part, size, view);
    if (behind !== null) this.useBehind(behind, texture, covers.length > 0 ? this.hider.key : '');
    if (canvas.width !== size.width || canvas.height !== size.height) Object.assign(canvas, { width: size.width, height: size.height });
    const space = SPACES[primaries];
    if ((gl.drawingBufferColorSpace ?? 'srgb') !== space) {
      gl.drawingBufferColorSpace = space;
      if (gl.drawingBufferColorSpace !== space) throw cardError(`no canvas in ${space}`);
    }
    // Rows are read from the bottom up, so there the first one is drawn at the bottom.
    const isRead = isSlowToGive() && space === 'srgb';
    const across = (x, y, from) => (isRead ? [x, -y, y + from] : [x, y, from]);
    gl.viewport(0, 0, size.width, size.height);
    const key = colourKey(part);
    if (key !== null) this.useTables(key, part);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    const { ax, bx, cx, ay, by, cy, piece } = placeOf(stream, edit, part, size, picture, view);
    gl.uniform3f(at.placeX, ...across(ax, bx, cx));
    gl.uniform3f(at.placeY, ...across(ay, by, cy));
    gl.uniform4f(at.piece, ...piece);
    const pixels = [Math.hypot(ax / size.width, bx / size.height) * picture.width, Math.hypot(ay / size.width, by / size.height) * picture.height];
    gl.uniform2f(at.pixels, Math.max(1, pixels[0]), Math.max(1, pixels[1]));
    // On whole pixels it would move in steps. A picture in the picture has its edges where it is laid on.
    const each = Math.sqrt(pixels[0] * pixels[1]);
    gl.uniform2f(at.edge, ...(edit.way ? [-1, -1] : view === null || pixels[0] === 0 ? [0, 0] : [picture.width / pixels[0], picture.height / pixels[1]]));
    gl.uniform1i(at.kind, !fine ? TENT : view === null ? BICUBIC : CUBIC);
    if (view !== null) gl.uniform2f(at.cubic, ...(edit.way ? cubicOf({ width: Math.min(1, each) }, 1) : cubicOf(view, each / view.width)));
    gl.uniform1i(at.isBlurred, behind !== null);
    if (behind !== null) {
      const { place } = behind;
      gl.uniform3f(at.behindX, ...across(place.ax, place.bx, place.cx));
      gl.uniform3f(at.behindY, ...across(place.ay, place.by, place.cy));
    }
    gl.uniform1i(at.tabled, key !== null);
    gl.uniformMatrix3fv(at.toYuv, false, toYuv(matrix));
    gl.uniformMatrix3fv(at.toRgb, false, toRgb(matrix));
    gl.uniform1f(at.light, light);
    gl.uniform1i(at.american, primaries === 6);
    gl.uniform1i(at.wide, stream.wide !== undefined);
    if (stream.wide) gl.uniformMatrix3fv(at.to709, false, TO_709[stream.wide.primaries]);
    if (edit.way) { // nobody sees more of it, and it may be small in there
      const [left, right] = [Math.floor(view.x) - 1, Math.ceil(view.x + view.width) + 1];
      const [top, bottom] = [Math.floor(view.y) - 1, Math.ceil(view.y + view.height) + 1];
      if (isRead) gl.clear(gl.COLOR_BUFFER_BIT); // of the picture before, which a bitmap would have taken along
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(left, isRead ? top : size.height - bottom, right - left, bottom - top);
    }
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.disable(gl.SCISSOR_TEST);
    if (isRead) return card.readBack(size);
    let bitmap = null;
    try {
      bitmap = canvas.transferToImageBitmap();
      card.ask();
      card.check();
      return bitmap;
    } catch (error) {
      bitmap?.close();
      card.check(); // it says no more than that there is no picture
      throw error.outside ? error : cardError(error.message);
    }
  }

  /** Has the small picture for what lies behind made of the one in `texture`, which has the covers `covered`, once. */
  useBehind({ columns, rows }, texture, covered) {
    const { card, picture } = this;
    const { gl } = card;
    const key = `${columns}x${rows}${covered}`;
    if (this.small?.key !== key) {
      const sizes = [
        { width: Math.min(picture.width, columns * BEFORE_SMALL), height: Math.min(picture.height, rows * BEFORE_SMALL), kind: AREA },
        { width: columns, height: rows, kind: SPLINE },
      ];
      if (sizes.some((to) => Math.max(to.width, to.height) > card.largest)) throw cardError('too large for the card');
      gl.activeTexture(gl.TEXTURE3);
      this.small ??= { key: null, steps: sizes.map(() => ({ texture: card.texture() })) };
      this.small.key = null; // until all of it is there
      const { steps } = this.small;
      for (const [i, to] of sizes.entries()) {
        const step = steps[i];
        if (step.width !== to.width || step.height !== to.height) {
          step.width = 0;
          gl.bindTexture(gl.TEXTURE_2D, step.texture);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, to.width, to.height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
          // Without room for it nothing would be drawn, and black lie behind.
          const error = gl.getError();
          card.check();
          if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
        }
        Object.assign(step, to);
      }
      card.shrink(texture, steps);
      this.small.key = key;
    }
    gl.activeTexture(gl.TEXTURE3);
    gl.bindTexture(gl.TEXTURE_2D, this.small.steps[1].texture);
  }

  useTables(key, part) {
    const { gl } = this.card;
    gl.activeTexture(gl.TEXTURE1);
    if (this.tableTexture === null) {
      this.tableTexture = this.card.texture();
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, 256, 3, 0, gl.RED, gl.UNSIGNED_BYTE, null);
    } else {
      gl.bindTexture(gl.TEXTURE_2D, this.tableTexture);
    }
    if (this.tableKey === key) return;
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 256, 3, gl.RED, gl.UNSIGNED_BYTE, colourTables(part));
    this.tableKey = key;
  }

  /** Zeroes and drops the HDR staging canvas while keeping the uploaded WebGL texture for slider tweaks. */
  releaseLight() {
    if (this.light?.canvas) this.light.canvas.width = this.light.canvas.height = 0;
    this.light = null;
  }

  /** Releases GPU textures and staging canvases while idle; recreated lazily on the next `load`. */
  rest() {
    if (!this.card.released && !this.card.gl.isContextLost()) {
      this.card.gl.deleteTexture(this.tableTexture);
      this.card.gl.deleteTexture(this.texture);
      for (const { texture } of this.small?.steps ?? []) this.card.gl.deleteTexture(texture);
      this.hider?.close();
    }
    this.releaseLight();
    this.tableTexture = this.tableKey = this.texture = this.picture = this.small = this.hider = null;
  }

  close() {
    this.rest();
  }
}

/** Shared shader programs on `Card` for GPU-accelerated video export (separable bicubic, overlays, I420 packer). */
class ExportTools {
  constructor(card) {
    const { gl } = card;
    this.sep = card.link(SEP_BICUBIC);
    this.sepAt = card.places(this.sep, ['tables', 'scale', 'dir', 'target', 'tabled', 'wide', 'toYuv', 'toRgb', 'to709', 'light']);
    gl.useProgram(this.sep);
    gl.uniform1i(this.sepAt.tables, 1);
    this.overlay = card.link(OVERLAY);
    this.overlayAt = card.places(this.overlay, ['rect', 'share', 'isWhole']);
    this.pack = card.link(PACK_I420);
    this.packAt = card.places(this.pack, ['outSize', 'packWidth', 'aligned4', 'yRow', 'uRow', 'vRow']);
    gl.useProgram(card.program);
  }
}

/** Renders an overlay image into an OffscreenCanvas sized by `overlayLayout` for premultiplied GPU upload. */
async function overlayCanvas(given, { width, height, image: box }) {
  const image = given instanceof Blob ? await createImageBitmap(given) : given;
  try {
    const canvas = new OffscreenCanvas(width, height);
    // Match `overlayPixels`: a GPU-backed 2D canvas downscales images differently from software 2D.
    const ctx = canvas.getContext('2d', { willReadFrequently: true });
    if (ctx === null) throw cardError('no canvas');
    ctx.imageSmoothingQuality = 'high';
    ctx.drawImage(image, box.left, box.top, box.width, box.height);
    return canvas;
  } finally {
    if (image !== given) image.close();
  }
}

/**
 * Renders decoded pictures on the graphics card directly into studio-range planar I420 bytes via double-buffered PBOs,
 * matching FFmpeg's scaling, colour grading, covers, blurs, fades, zooms and overlays without CPU frame readback.
 */
export class ExportCard {
  constructor(card, size, outMatrix) {
    const { gl } = card;
    this.card = card;
    this.size = size;
    this.outMatrix = outMatrix;
    this.painter = new Painter(card);
    this.tools = (card.exportTools ??= new ExportTools(card));
    const { width: W, height: H } = size;
    this.totalBytes = (W * H * 3) >> 1;
    this.aligned4 = (W & 3) === 0 && (H & 3) === 0;
    this.packW = this.aligned4 ? W >> 2 : Math.min(card.largest, Math.max(1, (W + 3) >> 2));
    this.packH = this.aligned4 ? (H * 3) >> 1 : Math.ceil(Math.ceil(this.totalBytes / 4) / this.packW);
    if (Math.max(W, H, this.packW, this.packH) > card.largest) throw cardError('too large for the card');
    this.buf = new Uint8Array(this.packW * this.packH * 4);
    this.rgbTex = this.allocTex(W, H);
    this.fboRgb = this.makeFbo(this.rgbTex);
    this.videoTex = null;
    this.fboVideo = null;
    this.midTex = null;
    this.fboMid = null;
    this.midSize = null;
    this.i420Tex = this.allocTex(this.packW, this.packH);
    this.fboPack = this.makeFbo(this.i420Tex);
    this.pbos = [gl.createBuffer(), gl.createBuffer()];
    for (const pbo of this.pbos) {
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, pbo);
      gl.bufferData(gl.PIXEL_PACK_BUFFER, this.buf.byteLength, gl.STREAM_READ);
    }
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    this.overlays = [];
    this.activeOverlays = [];
    this.nextOverlay = 0;
    const m = toYuv(MATRICES[outMatrix] ?? HD);
    this.yRow = [m[0], m[3], m[6]];
    this.uRow = [m[1], m[4], m[7]];
    this.vRow = [m[2], m[5], m[8]];
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.useProgram(card.program);
    const error = gl.getError();
    card.check();
    if (error !== gl.NO_ERROR) {
      this.close();
      throw cardError(`WebGL ${error}`);
    }
  }

  allocTex(width, height) {
    const { gl } = this.card;
    gl.activeTexture(gl.TEXTURE0);
    const texture = this.card.texture();
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, width, height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    return texture;
  }

  makeFbo(texture) {
    const { gl } = this.card;
    const fbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
    return fbo;
  }

  /** Computes layouts for all overlays; textures are uploaded lazily when active and freed as soon as they end. */
  prepareOverlays(overlays, end) {
    if (overlays.length === 0) return;
    const items = [];
    for (const [nth, { image, ...overlay }] of overlays.entries()) {
      const layout = overlayLayout(overlay, this.size, 0, end);
      if (layout.poses.length === 0) continue;
      items.push({ nth, image, fromUs: overlay.fromUs, untilUs: overlay.untilUs, layout, at: 0, texture: null });
    }
    items.sort((a, b) => a.fromUs - b.fromUs || a.nth - b.nth);
    this.overlays = items;
  }

  /** Allocates the video cache texture lazily, only when a decoded picture is reused across overlay changes. */
  ensureVideoTex() {
    if (this.videoTex !== null) return;
    const { gl } = this.card;
    this.videoTex = this.allocTex(this.size.width, this.size.height);
    this.fboVideo = this.makeFbo(this.videoTex);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    const error = gl.getError();
    this.card.check();
    if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
  }

  /** Uploads a browser-decoded VideoFrame; rejects software RGB and software 10/12-bit YUV (libyuv short-blue) and wraps upload errors for FFmpeg fallback. */
  load(frame, stream) {
    if (isMadeRgb(frame, stream)) throw cardError('RGB decoder output');
    if (/P1[02]$/.test(frame.format ?? '')) throw cardError(`high-bit-depth software frame ${frame.format}`);
    try {
      this.painter.load(frame, stream);
    } catch (error) {
      this.card.check();
      throw error?.outside ? error : cardError(error?.message ?? String(error));
    }
  }

  /** Advances active overlays and their pose cursors to frame `number`, freeing textures of expired overlays. */
  advanceOverlays(number) {
    if (this.overlays.length === 0) return;
    const us = frameStartUs(this.size, number);
    while (this.nextOverlay < this.overlays.length && this.overlays[this.nextOverlay].fromUs <= us) {
      const o = this.overlays[this.nextOverlay++];
      if (us < o.untilUs) {
        let pos = this.activeOverlays.length;
        while (pos > 0 && this.activeOverlays[pos - 1].nth > o.nth) pos--;
        this.activeOverlays.splice(pos, 0, o);
      }
    }
    const { gl } = this.card;
    for (let i = this.activeOverlays.length - 1; i >= 0; i--) {
      if (us >= this.activeOverlays[i].untilUs) {
        const [dead] = this.activeOverlays.splice(i, 1);
        if (dead.texture !== null) {
          gl.deleteTexture(dead.texture);
          dead.texture = null;
        }
      }
    }
    for (const o of this.activeOverlays) {
      const { poses } = o.layout;
      while ((o.at + 1) * 6 < poses.length && poses[(o.at + 1) * 6] <= number) o.at++;
    }
  }

  /**
   * Read-only: first frame in `(from, limit]` where any overlay starts, ends, or moves to its next pose,
   * so consecutive frames in `[from, to)` share identical overlay pixels without re-rendering or re-reading.
   */
  overlayRunEnd(from, limit) {
    if (this.overlays.length === 0 || limit <= from + 1) return limit;
    let to = limit;
    for (const o of this.activeOverlays) {
      const nextPose = (o.at + 1) * 6;
      if (nextPose < o.layout.poses.length) to = Math.min(to, o.layout.poses[nextPose]);
    }
    let nextTimeUs = this.nextOverlay < this.overlays.length ? this.overlays[this.nextOverlay].fromUs : Infinity;
    for (const o of this.activeOverlays) if (o.untilUs < nextTimeUs) nextTimeUs = o.untilUs;
    if (nextTimeUs < Infinity) {
      const { fpsNum, fpsDen } = this.size;
      let k = Math.max(from + 1, Math.floor((nextTimeUs * fpsNum) / (1e6 * fpsDen)));
      while (k > from + 1 && frameStartUs(this.size, k - 1) >= nextTimeUs) k--;
      while (k < to && frameStartUs(this.size, k) < nextTimeUs) k++;
      to = Math.min(to, k);
    }
    return Math.max(from + 1, to);
  }

  /** Renders the loaded video frame (scaled, graded, covered, zoomed, faded) into `fboVideo` (when reused) or `fboRgb`. */
  renderVideo(edit, part, light, { view = null, covers = [], preserveVideo = false } = {}) {
    const { card, painter, size, tools } = this;
    const { gl, at } = card;
    const { picture } = painter;
    const { stream } = picture;
    const joined = edit.canvas !== null;
    const matrix = joined ? HD : picture.matrix;
    card.check();
    if (preserveVideo) this.ensureVideoTex();
    if (covers.length > 0) painter.hider ??= new Hider(card);
    const texture = covers.length > 0 ? painter.hider.cover(painter.texture, picture, covers) : painter.texture;
    const behind = placeBehind(stream, edit, part, size, view);
    if (behind !== null) painter.useBehind(behind, texture, covers.length > 0 ? painter.hider.key : '');
    const key = colourKey(part);
    if (key !== null) painter.useTables(key, part);
    const targetFbo = preserveVideo ? this.fboVideo : this.fboRgb;
    const { ax, bx, cx, ay, by, cy, piece } = placeOf(stream, edit, part, size, picture, view);
    const pixels = [
      Math.hypot(ax / size.width, bx / size.height) * picture.width,
      Math.hypot(ay / size.width, by / size.height) * picture.height,
    ];
    const canSep = part.tilt === 0 && view === null && behind === null && edit.rotate === 0 && !edit.flip
      && (stream.rotation % 360) === 0 && Math.max(pixels[0], pixels[1]) > 1.05
      && piece[0] === 0 && piece[1] === 0 && piece[2] === 1 && piece[3] === 1
      && Math.abs(ax - 1) < 1e-6 && Math.abs(by - 1) < 1e-6 && Math.abs(bx) < 1e-6 && Math.abs(ay) < 1e-6
      && Math.abs(cx) < 1e-6 && Math.abs(cy) < 1e-6 && Math.max(size.width, picture.height) <= card.largest;
    if (canSep) {
      if (this.midTex === null || this.midSize.width !== size.width || this.midSize.height !== picture.height) {
        if (this.midTex !== null) gl.deleteTexture(this.midTex);
        if (this.fboMid !== null) gl.deleteFramebuffer(this.fboMid);
        this.midTex = this.allocTex(size.width, picture.height);
        this.fboMid = this.makeFbo(this.midTex);
        this.midSize = { width: size.width, height: picture.height };
        const error = gl.getError();
        card.check();
        if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
      }
      const s = tools.sepAt;
      gl.useProgram(tools.sep);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, texture);
      gl.bindFramebuffer(gl.FRAMEBUFFER, this.fboMid);
      gl.viewport(0, 0, size.width, picture.height);
      gl.uniform1f(s.scale, Math.max(1, picture.width / size.width));
      gl.uniform1i(s.dir, 0);
      gl.uniform2f(s.target, size.width, picture.height);
      gl.uniform1i(s.tabled, 0);
      gl.uniform1i(s.wide, 0);
      gl.uniform1f(s.light, 1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      gl.bindTexture(gl.TEXTURE_2D, this.midTex);
      gl.bindFramebuffer(gl.FRAMEBUFFER, targetFbo);
      gl.viewport(0, 0, size.width, size.height);
      gl.uniform1f(s.scale, Math.max(1, picture.height / size.height));
      gl.uniform1i(s.dir, 1);
      gl.uniform2f(s.target, size.width, size.height);
      gl.uniform1i(s.tabled, key !== null);
      gl.uniformMatrix3fv(s.toYuv, false, toYuv(matrix));
      gl.uniformMatrix3fv(s.toRgb, false, toRgb(matrix));
      gl.uniform1i(s.wide, stream.wide !== undefined);
      if (stream.wide) gl.uniformMatrix3fv(s.to709, false, TO_709[stream.wide.primaries]);
      gl.uniform1f(s.light, light);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      gl.useProgram(card.program);
      return;
    }

    // Standard Painter fragment shader, rendered top-down (flipY) with bent/american disabled for export.
    const across = (x, y, from) => [x, -y, y + from];
    gl.useProgram(card.program);
    gl.bindFramebuffer(gl.FRAMEBUFFER, targetFbo);
    gl.viewport(0, 0, size.width, size.height);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.uniform3f(at.placeX, ...across(ax, bx, cx));
    gl.uniform3f(at.placeY, ...across(ay, by, cy));
    gl.uniform4f(at.piece, ...piece);
    gl.uniform2f(at.pixels, Math.max(1, pixels[0]), Math.max(1, pixels[1]));
    const each = Math.sqrt(pixels[0] * pixels[1]);
    gl.uniform2f(at.edge, ...(view === null || pixels[0] === 0 ? [0, 0] : [picture.width / pixels[0], picture.height / pixels[1]]));
    gl.uniform1i(at.kind, view === null ? BICUBIC : CUBIC);
    if (view !== null) gl.uniform2f(at.cubic, ...cubicOf(view, each / view.width));
    gl.uniform1i(at.isBlurred, behind !== null);
    if (behind !== null) {
      const { place } = behind;
      gl.uniform3f(at.behindX, ...across(place.ax, place.bx, place.cx));
      gl.uniform3f(at.behindY, ...across(place.ay, place.by, place.cy));
    }
    gl.uniform1i(at.tabled, key !== null);
    gl.uniformMatrix3fv(at.toYuv, false, toYuv(matrix));
    gl.uniformMatrix3fv(at.toRgb, false, toRgb(matrix));
    gl.uniform1f(at.light, light);
    gl.uniform1i(at.bent, 0);
    gl.uniform1i(at.american, 0);
    gl.uniform1i(at.wide, stream.wide !== undefined);
    if (stream.wide) gl.uniformMatrix3fv(at.to709, false, TO_709[stream.wide.primaries]);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    if (card.hasCurve) gl.uniform1i(at.bent, 1);
  }

  /** Whether any currently visible active overlay still needs its image uploaded to a texture. */
  hasUnloadedOverlay() {
    for (const o of this.activeOverlays) {
      if (o.texture === null && Math.round(o.layout.poses[o.at * 6 + 1] * 256) > 0) return true;
    }
    return false;
  }

  /** Lazily decodes and uploads any active overlays that do not yet have GPU textures. */
  async ensureOverlays(signal) {
    const { card } = this;
    const { gl } = card;
    for (const o of this.activeOverlays) {
      if (o.texture !== null) continue;
      if (Math.round(o.layout.poses[o.at * 6 + 1] * 256) === 0) continue;
      const canvas = await overlayCanvas(o.image, o.layout).catch((error) => {
        if (error?.outside === 'draw') throw error;
        throw new RangeError(`edit.overlays has an image that cannot be read: ${error.message}`);
      });
      signal?.throwIfAborted();
      gl.activeTexture(gl.TEXTURE0);
      const tex = card.texture(gl.LINEAR);
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, true);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, canvas);
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
      canvas.width = canvas.height = 0;
      const error = gl.getError();
      card.check();
      if (error !== gl.NO_ERROR) {
        gl.deleteTexture(tex);
        throw cardError(`WebGL ${error}`);
      }
      o.texture = tex;
    }
  }

  /**
   * Synchronously composites active overlays (if any) onto `fboRgb`, packs to planar I420, and starts an async PBO readback.
   * When `fromVideoCache` is true, blits from `fboVideo` first so `videoTex` remains clean for subsequent overlay poses.
   */
  compositeAndPack(pboIdx, fromVideoCache = false) {
    const { card, size, tools } = this;
    const { gl } = card;
    const { width: W, height: H } = size;
    let sourceTex = fromVideoCache ? this.videoTex : this.rgbTex;
    if (this.activeOverlays.length > 0) {
      if (fromVideoCache) {
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, this.fboVideo);
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, this.fboRgb);
        gl.blitFramebuffer(0, 0, W, H, 0, 0, W, H, gl.COLOR_BUFFER_BIT, gl.NEAREST);
      }
      gl.bindFramebuffer(gl.FRAMEBUFFER, this.fboRgb);
      gl.viewport(0, 0, W, H);
      gl.useProgram(tools.overlay);
      gl.enable(gl.BLEND);
      gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
      gl.enable(gl.SCISSOR_TEST);
      gl.activeTexture(gl.TEXTURE0);
      for (const o of this.activeOverlays) {
        const off = o.at * 6;
        const share = Math.round(o.layout.poses[off + 1] * 256) / 256;
        if (share <= 0 || o.texture === null) continue;
        const [x, y, w, h] = [o.layout.poses[off + 2], o.layout.poses[off + 3], o.layout.poses[off + 4], o.layout.poses[off + 5]];
        if (w < 0.5 || h < 0.5) continue;
        const isWhole = w === o.layout.width && h === o.layout.height && x === Math.floor(x) && y === Math.floor(y);
        const marginX = isWhole ? 0 : Math.ceil(1.5 * Math.max(1, w / o.layout.width) + 0.5);
        const marginY = isWhole ? 0 : Math.ceil(1.5 * Math.max(1, h / o.layout.height) + 0.5);
        const sx = Math.max(0, Math.floor(x) - marginX);
        const sy = Math.max(0, Math.floor(y) - marginY);
        const ex = Math.min(W, Math.ceil(x + w) + marginX);
        const ey = Math.min(H, Math.ceil(y + h) + marginY);
        if (ex <= sx || ey <= sy) continue;
        gl.bindTexture(gl.TEXTURE_2D, o.texture);
        gl.scissor(sx, sy, ex - sx, ey - sy);
        gl.uniform4f(tools.overlayAt.rect, x, y, w, h);
        gl.uniform1f(tools.overlayAt.share, share);
        gl.uniform1i(tools.overlayAt.isWhole, isWhole ? 1 : 0);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
      }
      gl.disable(gl.SCISSOR_TEST);
      gl.disable(gl.BLEND);
      sourceTex = this.rgbTex;
    }

    // Pack top-down RGBA8 -> studio-range planar I420 and initiate async PBO readPixels.
    const pk = tools.packAt;
    gl.useProgram(tools.pack);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, sourceTex);
    gl.bindFramebuffer(gl.FRAMEBUFFER, this.fboPack);
    gl.viewport(0, 0, this.packW, this.packH);
    gl.uniform2i(pk.outSize, W, H);
    gl.uniform1i(pk.packWidth, this.packW);
    gl.uniform1i(pk.aligned4, this.aligned4);
    gl.uniform3f(pk.yRow, ...this.yRow);
    gl.uniform3f(pk.uRow, ...this.uRow);
    gl.uniform3f(pk.vRow, ...this.vRow);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[pboIdx]);
    gl.readPixels(0, 0, this.packW, this.packH, gl.RGBA, gl.UNSIGNED_BYTE, 0);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.useProgram(card.program);
    gl.flush();
    card.check();
  }

  /** Completes the PBO readback for `pboIdx` into the reusable I420 view; checks `getError()` so non-context-loss OOM falls back instead of repeating stale pixels. */
  readPbo(pboIdx) {
    const { card } = this;
    const { gl } = card;
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[pboIdx]);
    gl.getBufferSubData(gl.PIXEL_PACK_BUFFER, 0, this.buf);
    const error = gl.getError();
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    card.check();
    if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
    return this.buf.subarray(0, this.totalBytes);
  }

  close() {
    const { card } = this;
    if (!card.released && !card.gl.isContextLost()) {
      const { gl } = card;
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
      gl.disable(gl.BLEND);
      gl.disable(gl.SCISSOR_TEST);
      gl.useProgram(card.program);
      if (card.hasCurve) gl.uniform1i(card.at.bent, 1);
      for (const tex of [this.rgbTex, this.videoTex, this.midTex, this.i420Tex]) if (tex) gl.deleteTexture(tex);
      for (const fbo of [this.fboRgb, this.fboVideo, this.fboMid, this.fboPack]) if (fbo) gl.deleteFramebuffer(fbo);
      for (const pbo of this.pbos ?? []) gl.deleteBuffer(pbo);
      for (const o of this.activeOverlays ?? []) if (o.texture) gl.deleteTexture(o.texture);
    }
    this.painter.close();
    this.rgbTex = this.videoTex = this.midTex = this.i420Tex = null;
    this.fboRgb = this.fboVideo = this.fboMid = this.fboPack = null;
    this.pbos = [];
    this.overlays = [];
    this.activeOverlays = [];
  }
}
