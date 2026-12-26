// Pictures of the browser's decoder made on the graphics card, as FFmpeg's filters would make them: nothing is copied
// into FFmpeg's memory nor read back. What is to be done to them, and with which numbers, says edit.js for both.

import { isMadeRgb, matrixOf } from './codecs.js';
import { BEFORE_SMALL, BEHIND, colourTables, cubicOf, placeBehind, placeOf } from './edit.js';
import { isSurface, spaceOf } from './transcode.js';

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

// A picture made smaller or larger as swscale does it, which looks at all the pixels that go into one and weighs them: by a
// tent (`bilinear`), by the curve of `bicubic` with 0 and 0.6, by that with 1 and 0, a B-spline, by how much of each lies in there
// (`area`), or by the one that `cubicOf` gives.
const SCALED = `
const int TENT = 0, BICUBIC = 1, SPLINE = 2, AREA = 3, CUBIC = 4;
uniform vec2 cubic; // the two numbers of the last

// How far \`x\` is from the middle, in pixels of the result, of which one of the picture measures \`each\`.
float weight(int kind, float x, float each) {
  x = abs(x);
  if (kind == TENT) return max(0.0, 1.0 - x);
  if (kind == AREA) return clamp((min(x + 0.5 * each, 0.5) - max(x - 0.5 * each, -0.5)) / each, 0.0, 1.0);
  if (kind == SPLINE) return x < 1.0 ? (4.0 + x * x * (3.0 * x - 6.0)) / 6.0 : x < 2.0 ? (2.0 - x) * (2.0 - x) * (2.0 - x) / 6.0 : 0.0;
  if (kind == CUBIC) {
    float b = cubic.x, c = cubic.y;
    if (x < 1.0) return (6.0 - 2.0 * b + x * x * (12.0 * b + 6.0 * c - 18.0 + x * (12.0 - 9.0 * b - 6.0 * c))) / 6.0;
    return x < 2.0 ? (8.0 * b + 24.0 * c + x * (-12.0 * b - 48.0 * c + x * (6.0 * b + 30.0 * c - x * (b + 6.0 * c)))) / 6.0 : 0.0;
  }
  if (x < 1.0) return 1.0 + x * x * (1.4 * x - 2.4);
  return x < 2.0 ? 2.4 + x * (-4.8 + x * (3.0 - 0.6 * x)) : 0.0;
}

// What is at \`where\`, 0..1, of which \`pixels\` go into one, at least 1. Beyond \`piece\` it is as at its edge.
vec3 scaled(sampler2D from, vec2 where, vec2 pixels, int kind, vec4 piece) {
  ivec2 size = textureSize(from, 0);
  ivec2 least = ivec2(round(piece.xy * vec2(size)));
  ivec2 most = ivec2(round(piece.zw * vec2(size))) - 1;
  vec2 centre = where * vec2(size) - 0.5;
  vec2 reach = kind == AREA ? 0.5 * pixels + 0.5 : pixels * (kind == TENT ? 1.0 : 2.0);
  ivec2 first = ivec2(floor(centre - reach)) + 1;
  ivec2 last = ivec2(ceil(centre + reach)) - 1;
  vec3 sum = vec3(0);
  float all = 0.0;
  for (int y = first.y; y <= last.y; y++) {
    float down = weight(kind, (float(y) - centre.y) / pixels.y, 1.0 / pixels.y);
    if (down == 0.0) continue;
    vec3 row = vec3(0);
    float along = 0.0;
    for (int x = first.x; x <= last.x; x++) {
      float w = weight(kind, (float(x) - centre.x) / pixels.x, 1.0 / pixels.x);
      row += w * texelFetch(from, clamp(ivec2(x, y), least, most), 0).rgb;
      along += w;
    }
    sum += down * row;
    all += down * along;
  }
  return clamp(sum / all, 0.0, 1.0);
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
uniform vec2 edge; // so many of the result it is large where its edges may lie between two of them; else 0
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
  float much = edge.x > 0.0 ? within.x * within.y : isBeyond ? 0.0 : 1.0;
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
const [TENT, BICUBIC, SPLINE, AREA, CUBIC] = [0, 1, 2, 3, 4]; // as in the shaders

/** Marks what went wrong here: FFmpeg can do it in its place. */
const cardError = (message) => Object.assign(new Error(`draw: ${message}`), { outside: 'draw' });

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
  if (shared?.gl.isContextLost()) shared = null;
  try {
    shared ??= new Card(draw === 'card');
  } catch {
    return null;
  }
  return Math.max(stream.width, stream.height) <= shared.largest ? shared : null;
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
    gl.uniform1i(this.at.bent, curve !== null);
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
  asked = []; // a fence behind each picture that the card may not have drawn yet

  /** Notes that a picture was asked for. */
  ask() {
    const { gl } = this;
    this.asked.push(gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0));
    gl.flush();
  }

  /** Whether the card has so much to do that nothing more is to be asked for. The answer changes only between two tasks. */
  get isBusy() {
    const { gl, asked } = this;
    while (asked.length > 0 && (gl.isContextLost() || gl.getSyncParameter(asked[0], gl.SYNC_STATUS) === gl.SIGNALED)) gl.deleteSync(asked.shift());
    return asked.length >= MOST_ASKED;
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

  /** Throws when the card has gone: what was drawn since may be black. */
  check() {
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
    // Asking waits for the card, so only where something is new.
    const error = isAnother ? gl.getError() : gl.NO_ERROR;
    this.card.check();
    if (error !== gl.NO_ERROR) throw cardError(`WebGL ${error}`);
    this.picture = about;
  }

  /**
   * The picture as `part` of `edit` shows it, with that much `light`, as an ImageBitmap; `fine`: scaled as in an export. `view`: the
   * piece of that which alone is seen (see `viewsOf`), or null.
   */
  paint(edit, part, size, light, { fine = false, view = null } = {}) {
    const { card, picture } = this;
    const { stream } = picture;
    const joined = edit.canvas !== null; // then all is BT.709 before its colours are changed
    const primaries = joined ? 1 : (stream.primaries ?? 2);
    const matrix = joined ? HD : picture.matrix;
    const { gl, canvas, at } = card;
    this.card.check();
    const behind = placeBehind(stream, edit, part, size, view);
    if (behind !== null) this.useBehind(behind);
    if (canvas.width !== size.width || canvas.height !== size.height) Object.assign(canvas, { width: size.width, height: size.height });
    const space = SPACES[primaries];
    if ((gl.drawingBufferColorSpace ?? 'srgb') !== space) {
      gl.drawingBufferColorSpace = space;
      if (gl.drawingBufferColorSpace !== space) throw cardError(`no canvas in ${space}`);
    }
    gl.viewport(0, 0, size.width, size.height);
    const key = colourKey(part);
    if (key !== null) this.useTables(key, part);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, this.texture);
    const { ax, bx, cx, ay, by, cy, piece } = placeOf(stream, edit, part, size, picture, view);
    gl.uniform3f(at.placeX, ax, bx, cx);
    gl.uniform3f(at.placeY, ay, by, cy);
    gl.uniform4f(at.piece, ...piece);
    const pixels = [Math.hypot(ax / size.width, bx / size.height) * picture.width, Math.hypot(ay / size.width, by / size.height) * picture.height];
    gl.uniform2f(at.pixels, Math.max(1, pixels[0]), Math.max(1, pixels[1]));
    // On whole pixels it would move in steps.
    gl.uniform2f(at.edge, ...(view === null || pixels[0] === 0 ? [0, 0] : [picture.width / pixels[0], picture.height / pixels[1]]));
    gl.uniform1i(at.kind, !fine ? TENT : view === null ? BICUBIC : CUBIC);
    if (view !== null) gl.uniform2f(at.cubic, ...cubicOf(view, Math.sqrt(pixels[0] * pixels[1]) / view.width));
    gl.uniform1i(at.isBlurred, behind !== null);
    if (behind !== null) {
      const { place } = behind;
      gl.uniform3f(at.behindX, place.ax, place.bx, place.cx);
      gl.uniform3f(at.behindY, place.ay, place.by, place.cy);
    }
    gl.uniform1i(at.tabled, key !== null);
    gl.uniformMatrix3fv(at.toYuv, false, toYuv(matrix));
    gl.uniformMatrix3fv(at.toRgb, false, toRgb(matrix));
    gl.uniform1f(at.light, light);
    gl.uniform1i(at.american, primaries === 6);
    gl.uniform1i(at.wide, stream.wide !== undefined);
    if (stream.wide) gl.uniformMatrix3fv(at.to709, false, TO_709[stream.wide.primaries]);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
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

  /** Has the small picture for what lies behind made of the one that is here, once. */
  useBehind({ columns, rows }) {
    const { card, picture } = this;
    const { gl } = card;
    const key = `${columns}x${rows}`;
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
      card.shrink(this.texture, steps);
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

  close() {
    this.card.gl.deleteTexture(this.tableTexture);
    this.card.gl.deleteTexture(this.texture);
    for (const { texture } of this.small?.steps ?? []) this.card.gl.deleteTexture(texture);
    this.tableTexture = this.tableKey = this.texture = this.picture = this.light = this.small = null;
  }
}
