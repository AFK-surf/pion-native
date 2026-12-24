// WebGL2 (wasm32) offscreen 3D GPU backend for `AFK-surf/pion-native` (`packages/gpu`).
// Zero-dependency, self-contained ES module implementing the full `pion_gpu_*` FFI contract
// from `native/pion_gpu.c` + `native/pion_gpu_gles3.c` over browser WebGL2.
//
// Usage:
//   import { createPionRuntime } from "./pion_wasm_rt_web.mjs";
//   import { attachGpuBridge } from "./pion_gpu_webgl2.mjs";
//   const rt = createPionRuntime();
//   attachGpuBridge(rt); // MUST be called before rt.bindExports(...) (or pass opts.memory)
//   const { instance } = await WebAssembly.instantiate(wasmBytes, rt.imports);
//   rt.bindExports(instance.exports);
//
// Notes:
// - `attachGpuBridge(rt)` must be called before `rt.bindExports(...)` so it can capture the
//   wasm linear memory on ABI 5 runtimes (or pass `opts.memory` explicitly).
// - By default a single offscreen WebGL2 context is lazily created and shared across all
//   `Device` instances on the bridge (preventing host canvas context eviction); closing a
//   device frees only its own GL resources, and `bridge.dispose()` releases the shared context.
// - If `opts.createContext` is supplied, it must return a dedicated WebGL2 context (not one
//   shared with a host canvas renderer).
// - Wire-protocol changes in `packages/gpu/src/gpu.pion` (`encode_pipeline*` / `encode_pass*`)
//   must be kept in sync with `parsePipeline` / `parsePass` in this file.

const PION_GPU_OK = 0;
const E_UNSUPPORTED = -1;
const E_DEVICE_LOST = -2;
const E_INVALID_HANDLE = -3;
const E_INVALID_ARGUMENT = -4;
const E_SHADER_COMPILE = -5;
const E_PIPELINE_LINK = -6;
const E_OUT_OF_MEMORY = -7;
const E_IO = -8;

const FMT_NONE = -1;
const FMT_RGBA8_UNORM = 0;
const FMT_RGBA8_UNORM_SRGB = 1;
const FMT_RG16_FLOAT = 2;
const FMT_RGBA16_FLOAT = 3;
const FMT_DEPTH24_STENCIL8 = 4;
const FMT_DEPTH32_FLOAT = 5;
const FMT_RGBA32_FLOAT = 6;
const FMT_BGRA8_UNORM = 7;

const BUF_VERTEX = 0;
const BUF_INDEX16 = 1;
const BUF_INDEX32 = 2;
const BUF_UNIFORM = 3;

const ADDR_CLAMP = 0;
const ADDR_REPEAT = 1;
const ADDR_MIRROR = 2;

const FILTER_NEAREST = 0;
const FILTER_LINEAR = 1;
const FILTER_LINEAR_MIPMAP_LINEAR = 2;
const FILTER_NEAREST_MIPMAP_NEAREST = 3;
const FILTER_LINEAR_MIPMAP_NEAREST = 4;
const FILTER_NEAREST_MIPMAP_LINEAR = 5;

const CMP_NONE = 0;
const CMP_NEVER = 1;
const CMP_ALWAYS = 8;

const VF_FLOAT32 = 0;
const VF_FLOAT32X2 = 1;
const VF_FLOAT32X3 = 2;
const VF_FLOAT32X4 = 3;
const VF_UINT32 = 4;

const TOPO_TRIANGLES = 0;
const TOPO_LINES = 1;
const TOPO_POINTS = 2;

const STEP_VERTEX = 0;
const STEP_INSTANCE = 1;

const CULL_NONE = 0;
const CULL_FRONT = 1;
const CULL_BACK = 2;

const FRONT_CCW = 0;
const FRONT_CW = 1;

const MAX_SLOTS = 16384;
const MAX_BINDING_SLOT = 15;
const MAX_ATTRS = 16;
const MAX_TEXTURE_BINDINGS = 16;
const MAX_STRIDE = 2048;
const MAX_VERTEX_BUFFERS = 8;
const MAX_INSTANCES = 1 << 24;
const MAX_BUFFER_BYTES = 256 * 1024 * 1024;
const MAX_TEXTURE_DIM = 16384;
const MAX_DRAWS = 65536;
const MAX_DESC_BYTES = 64 * 1024 * 1024;
const MAX_BATCH_PIPELINES = 256;
const MAX_BATCH_BYTES = 256 * 1024 * 1024;
const SRC_MAX = 16 * 1024 * 1024;

const GEN_MAX = (1n << 47n) - 1n;

const K_FREE = 0;
const K_DEVICE = 1;
const K_BUFFER = 2;
const K_TEXTURE = 3;
const K_SAMPLER = 4;
const K_RT = 5;
const K_PIPELINE = 6;

const utf8Dec = new TextDecoder("utf-8", { fatal: false });
const _f32Buf = new ArrayBuffer(4);
const _f32View = new Float32Array(_f32Buf);
const _u32View = new Uint32Array(_f32Buf);

// IEEE binary32 -> binary16, round to nearest even (exact match with pion_gpu_gles3.c).
function f32ToF16(f) {
  _f32View[0] = f;
  const u = _u32View[0];
  const sign = (u >>> 16) & 0x8000;
  const exp = (u >>> 23) & 0xff;
  const man = u & 0x7fffff;
  if (exp === 0xff) {
    return sign | 0x7c00 | (man ? 0x200 : 0);
  }
  const e = exp - 127 + 15;
  if (e >= 31) {
    return sign | 0x7c00;
  }
  if (e <= 0) {
    if (e < -10) {
      return sign;
    }
    const m = man | 0x800000;
    const shift = 14 - e;
    let h = m >>> shift;
    const rem = m & ((1 << shift) - 1);
    const half = 1 << (shift - 1);
    if (rem > half || (rem === half && (h & 1))) {
      h += 1;
    }
    return sign | h;
  }
  let h = (e << 10) | (man >>> 13);
  const rem = man & 0x1fff;
  if (rem > 0x1000 || (rem === 0x1000 && (h & 1))) {
    h += 1;
  }
  return sign | h;
}

function texelBytes(fmt) {
  switch (fmt) {
    case FMT_RGBA8_UNORM:
    case FMT_RGBA8_UNORM_SRGB:
    case FMT_RG16_FLOAT:
      return 4;
    case FMT_RGBA16_FLOAT:
      return 8;
    case FMT_RGBA32_FLOAT:
      return 16;
    default:
      return 0;
  }
}

function isTargetFmt(fmt) {
  return texelBytes(fmt) !== 0 && fmt !== FMT_RGBA32_FLOAT;
}

function isHostTargetFmt(fmt) {
  return isTargetFmt(fmt) || fmt === FMT_BGRA8_UNORM;
}

function isFloatFmt(fmt) {
  return fmt === FMT_RG16_FLOAT || fmt === FMT_RGBA16_FLOAT;
}

function isDepthFmt(fmt) {
  return fmt === FMT_DEPTH24_STENCIL8 || fmt === FMT_DEPTH32_FLOAT;
}

function mipLevels(w, h) {
  let m = w > h ? w : h;
  let n = 1;
  while (m > 1) {
    m >>= 1;
    n++;
  }
  return n;
}

function indexSize(usage) {
  return usage === BUF_INDEX16 ? 2 : usage === BUF_INDEX32 ? 4 : 0;
}

function vfBytes(f) {
  switch (f) {
    case VF_FLOAT32:
    case VF_UINT32:
      return 4;
    case VF_FLOAT32X2:
      return 8;
    case VF_FLOAT32X3:
      return 12;
    case VF_FLOAT32X4:
      return 16;
    default:
      return 0;
  }
}

function inRange(v, lo, hi) {
  return v >= lo && v <= hi;
}

function isIdent(s) {
  if (!s || s.length === 0 || s.length > 255) return false;
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    const ok =
      (c >= 97 && c <= 122) || // a-z
      (c >= 65 && c <= 90) || // A-Z
      c === 95 || // _
      (i > 0 && c >= 48 && c <= 57) || // 0-9
      (i > 0 && (c === 46 || c === 91 || c === 93)); // . [ ]
    if (!ok) return false;
  }
  return true;
}

function readIndex(u8, isz, i) {
  if (isz === 2) {
    const o = i * 2;
    return u8[o] | (u8[o + 1] << 8);
  }
  const o = i * 4;
  return (u8[o] | (u8[o + 1] << 8) | (u8[o + 2] << 16) | (u8[o + 3] << 24)) >>> 0;
}

function maxIndexOf(u8, isz, first, count) {
  let m = 0;
  const end = first + count;
  for (let i = first; i < end; i++) {
    const v = readIndex(u8, isz, i);
    if (v > m) m = v;
  }
  return m;
}

// Shader source wrapping (exact port of pion_gpu_gles3.c insertion_point / splice / wrap_*).
function insertionPoint(src, what) {
  let i = 0;
  const n = src.length;
  while (i < n) {
    const ch = src.charCodeAt(i);
    if (ch === 32 || ch === 9 || ch === 13 || ch === 10) i++;
    else break;
  }
  if (!src.startsWith("#version", i)) {
    return { err: `${what}: GLSL source must start with \`#version 300 es\`` };
  }
  let q = i + 8;
  let at = -1;
  let spanned = false;
  while (q < n) {
    if (src.charCodeAt(q) === 47 && q + 1 < n && src.charCodeAt(q + 1) === 42) {
      // /* ... */
      const end = src.indexOf("*/", q + 2);
      if (end === -1) {
        return { err: `${what}: unterminated block comment after #version` };
      }
      if (src.indexOf("\n", q) !== -1 && src.indexOf("\n", q) < end) {
        spanned = true;
      }
      q = end + 2;
    } else if (src.charCodeAt(q) === 47 && q + 1 < n && src.charCodeAt(q + 1) === 47) {
      // // ...
      while (q < n && src.charCodeAt(q) !== 10) q++;
    } else if (src.charCodeAt(q) === 10) {
      at = q + 1;
      break;
    } else if (spanned) {
      const ch = src.charCodeAt(q);
      if (ch !== 32 && ch !== 9 && ch !== 13) {
        at = q;
        break;
      }
      q++;
    } else {
      q++;
    }
  }
  if (at === -1) {
    return { err: `${what}: no code after the #version line` };
  }
  let line = 1;
  for (let c = 0; c < at; c++) {
    if (src.charCodeAt(c) === 10) line++;
  }
  return { at, line };
}

function spliceShader(src, what, head, tail) {
  const ip = insertionPoint(src, what);
  if (ip.err) return { err: ip.err };
  const nl = ip.at > 0 && src.charCodeAt(ip.at - 1) === 10 ? "" : "\n";
  const out =
    src.slice(0, ip.at) +
    nl +
    head +
    `#line ${ip.line}\n` +
    src.slice(ip.at) +
    tail;
  return { src: out };
}

function wrapVertex(src) {
  return spliceShader(
    src,
    "vertex shader",
    "#define main pion_gpu_user_main\n",
    "\n#undef main\nvoid main() {\n  pion_gpu_user_main();\n  gl_Position.y = -gl_Position.y;\n}\n"
  );
}

function wrapFragment(src) {
  if (!src.includes("gl_PointCoord")) {
    return { src };
  }
  return spliceShader(
    src,
    "fragment shader",
    "#define gl_PointCoord vec2(gl_PointCoord.x, 1.0 - gl_PointCoord.y)\n",
    ""
  );
}

// Binary descriptor reader over a Uint8Array slice.
class Reader {
  constructor(bytes) {
    this.u8 = bytes;
    this.dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    this.len = bytes.byteLength;
    this.pos = 0;
    this.bad = false;
  }
  i32() {
    if (this.bad || this.len - this.pos < 4) {
      this.bad = true;
      return 0;
    }
    const v = this.dv.getInt32(this.pos, true);
    this.pos += 4;
    return v;
  }
  i64() {
    if (this.bad || this.len - this.pos < 8) {
      this.bad = true;
      return 0n;
    }
    const v = this.dv.getBigInt64(this.pos, true);
    this.pos += 8;
    return v;
  }
  f32() {
    if (this.bad || this.len - this.pos < 4) {
      this.bad = true;
      return 0;
    }
    const v = this.dv.getFloat32(this.pos, true);
    this.pos += 4;
    return v;
  }
  str(max) {
    const n = this.i32();
    if (this.bad || n < 0 || n > max || this.len - this.pos < n) {
      this.bad = true;
      return null;
    }
    const start = this.pos;
    const end = start + n;
    for (let i = start; i < end; i++) {
      if (this.u8[i] === 0) {
        this.bad = true;
        return null;
      }
    }
    this.pos = end;
    return utf8Dec.decode(this.u8.subarray(start, end));
  }
}

function parsePipeline(bytes) {
  const r = new Reader(bytes);
  const pd = {
    glsl_vertex: r.str(SRC_MAX),
    glsl_fragment: r.str(SRC_MAX),
    msl_source: r.str(SRC_MAX),
    msl_vertex_entry: r.str(255),
    msl_fragment_entry: r.str(255),
    hlsl_source: null,
    hlsl_vertex_entry: null,
    hlsl_fragment_entry: null,
    uniform_blocks: [],
    texture_bindings: [],
    stride: 0,
    attrs: [],
    n_streams: 1,
    stream_stride: [0],
    stream_step: [STEP_VERTEX],
    color_format: 0,
    has_depth: 0,
    sample_count: 1,
    topology: 0,
    cull_mode: 0,
    front_face: 0,
    depth_only: false,
    depth_test: 0,
    depth_write: 0,
    depth_compare: 0,
    blend_enabled: 0,
    src_rgb: 0,
    dst_rgb: 0,
    op_rgb: 0,
    src_alpha: 0,
    dst_alpha: 0,
    op_alpha: 0,
    polygon_offset: 0,
    offset_factor: 0,
    offset_units: 0,
  };
  const nub = r.i32();
  if (r.bad || !inRange(nub, 0, MAX_BINDING_SLOT + 1)) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
  }
  for (let i = 0; i < nub; i++) {
    const slot = r.i32();
    const name = r.str(255);
    if (r.bad || !inRange(slot, 0, MAX_BINDING_SLOT) || !isIdent(name)) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
    }
    for (let j = 0; j < i; j++) {
      if (pd.uniform_blocks[j].slot === slot || pd.uniform_blocks[j].name === name) {
        return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
      }
    }
    pd.uniform_blocks.push({ slot, name });
  }
  const ntb = r.i32();
  if (r.bad || !inRange(ntb, 0, MAX_TEXTURE_BINDINGS)) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
  }
  for (let i = 0; i < ntb; i++) {
    const slot = r.i32();
    const slot2 = r.i32();
    const name = r.str(255);
    if (r.bad || !inRange(slot, 0, MAX_BINDING_SLOT) || !inRange(slot2, 0, MAX_BINDING_SLOT) || !isIdent(name)) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
    }
    for (let j = 0; j < i; j++) {
      const prev = pd.texture_bindings[j];
      if (prev.name === name || (prev.slot === slot && prev.slot2 === slot2)) {
        return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
      }
    }
    pd.texture_bindings.push({ slot, slot2, name });
  }
  pd.stride = r.i32();
  const na = r.i32();
  if (r.bad || !inRange(na, 0, MAX_ATTRS)) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
  }
  for (let i = 0; i < na; i++) {
    const location = r.i32();
    const format = r.i32();
    const offset = r.i32();
    if (r.bad) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
    }
    if (!inRange(location, 0, MAX_ATTRS - 1) || vfBytes(format) === 0) {
      return { rc: E_INVALID_ARGUMENT, msg: "vertex attribute location or format out of range" };
    }
    for (let j = 0; j < i; j++) {
      if (pd.attrs[j].location === location) {
        return { rc: E_INVALID_ARGUMENT, msg: "duplicate vertex attribute location" };
      }
    }
    pd.attrs.push({ location, format, offset, slot: 0 });
  }
  pd.color_format = r.i32();
  pd.has_depth = r.i32();
  pd.sample_count = r.i32();
  pd.topology = r.i32();
  pd.cull_mode = r.i32();
  pd.front_face = r.i32();
  pd.depth_test = r.i32();
  pd.depth_write = r.i32();
  pd.depth_compare = r.i32();
  pd.blend_enabled = r.i32();
  pd.src_rgb = r.i32();
  pd.dst_rgb = r.i32();
  pd.op_rgb = r.i32();
  pd.src_alpha = r.i32();
  pd.dst_alpha = r.i32();
  pd.op_alpha = r.i32();
  pd.n_streams = 1;
  pd.stream_stride = [pd.stride];
  pd.stream_step = [STEP_VERTEX];
  if (!r.bad && r.pos < r.len) {
    pd.polygon_offset = r.i32();
    pd.offset_factor = r.f32();
    pd.offset_units = r.f32();
    const ns = r.i32();
    if (r.bad || !inRange(ns, 1, MAX_VERTEX_BUFFERS)) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
    }
    pd.n_streams = ns;
    pd.stream_stride = new Array(ns);
    pd.stream_step = new Array(ns);
    for (let i = 0; i < ns; i++) {
      pd.stream_stride[i] = r.i32();
      pd.stream_step[i] = r.i32();
    }
    for (let i = 0; i < pd.attrs.length; i++) {
      pd.attrs[i].slot = r.i32();
    }
    if (r.bad) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
    }
    if (pd.stream_stride[0] !== pd.stride) {
      return { rc: E_INVALID_ARGUMENT, msg: "stream 0 stride differs from the vertex layout stride" };
    }
    if (!r.bad && r.pos < r.len) {
      pd.hlsl_source = r.str(SRC_MAX);
      pd.hlsl_vertex_entry = r.str(255);
      pd.hlsl_fragment_entry = r.str(255);
    }
  }
  if (r.bad || r.pos !== r.len) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed pipeline descriptor" };
  }
  for (let s = 0; s < pd.n_streams; s++) {
    if (!inRange(pd.stream_step[s], STEP_VERTEX, STEP_INSTANCE)) {
      return { rc: E_INVALID_ARGUMENT, msg: "unknown vertex step mode" };
    }
  }
  for (let i = 0; i < pd.attrs.length; i++) {
    const a = pd.attrs[i];
    if (!inRange(a.slot, 0, pd.n_streams - 1)) {
      return { rc: E_INVALID_ARGUMENT, msg: "vertex attribute stream out of range" };
    }
    const st = pd.stream_stride[a.slot];
    if (!inRange(st, 4, MAX_STRIDE) || st % 4 !== 0) {
      return { rc: E_INVALID_ARGUMENT, msg: "vertex stride must be a multiple of 4 in 4..2048" };
    }
    if (a.offset < 0 || a.offset % 4 !== 0 || a.offset > st - vfBytes(a.format)) {
      return { rc: E_INVALID_ARGUMENT, msg: "vertex attribute out of range of the stride" };
    }
  }
  pd.depth_only = isDepthFmt(pd.color_format);
  if (!isHostTargetFmt(pd.color_format) && !pd.depth_only) {
    return { rc: E_INVALID_ARGUMENT, msg: "pipeline color format must be a color format" };
  }
  if (pd.depth_only && (pd.has_depth !== 1 || pd.sample_count !== 1)) {
    return {
      rc: E_INVALID_ARGUMENT,
      msg: "a depth-only pipeline (depth color_format) needs has_depth and 1 sample",
    };
  }
  if (!inRange(pd.polygon_offset, 0, 1) || !Number.isFinite(pd.offset_factor) || !Number.isFinite(pd.offset_units)) {
    return { rc: E_INVALID_ARGUMENT, msg: "polygon offset must be finite" };
  }
  if (
    !inRange(pd.has_depth, 0, 1) ||
    (pd.sample_count !== 1 && pd.sample_count !== 4) ||
    !inRange(pd.topology, 0, 2) ||
    !inRange(pd.cull_mode, 0, 2) ||
    !inRange(pd.front_face, 0, 1) ||
    !inRange(pd.depth_test, 0, 1) ||
    !inRange(pd.depth_write, 0, 1) ||
    !inRange(pd.depth_compare, 0, 8) ||
    !inRange(pd.blend_enabled, 0, 1) ||
    !inRange(pd.src_rgb, 0, 9) ||
    !inRange(pd.dst_rgb, 0, 9) ||
    !inRange(pd.src_alpha, 0, 9) ||
    !inRange(pd.dst_alpha, 0, 9) ||
    !inRange(pd.op_rgb, 0, 4) ||
    !inRange(pd.op_alpha, 0, 4)
  ) {
    return { rc: E_INVALID_ARGUMENT, msg: "pipeline state value out of range" };
  }
  if (pd.depth_test && pd.depth_compare === CMP_NONE) {
    return { rc: E_INVALID_ARGUMENT, msg: "depth test needs a compare function" };
  }
  if (!pd.has_depth) {
    pd.depth_test = 0;
    pd.depth_write = 0;
    pd.polygon_offset = 0;
  }
  if (!pd.polygon_offset) {
    pd.offset_factor = 0;
    pd.offset_units = 0;
  }
  return { rc: PION_GPU_OK, pd };
}

function parsePass(bytes) {
  const r = new Reader(bytes);
  const pass = {
    has_clear_color: r.i32(),
    clear_color: [r.f32(), r.f32(), r.f32(), r.f32()],
    has_clear_depth: r.i32(),
    clear_depth: r.f32(),
    vx: r.i32(),
    vy: r.i32(),
    vw: r.i32(),
    vh: r.i32(),
  };
  const n = r.i32();
  if (r.bad || !inRange(pass.has_clear_color, 0, 1) || !inRange(pass.has_clear_depth, 0, 1) || !inRange(n, 0, MAX_DRAWS)) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
  }
  for (let i = 0; i < 4; i++) {
    if (!Number.isFinite(pass.clear_color[i])) {
      return { rc: E_INVALID_ARGUMENT, msg: "clear color must be finite" };
    }
  }
  if (!Number.isFinite(pass.clear_depth) || pass.clear_depth < 0 || pass.clear_depth > 1) {
    return { rc: E_INVALID_ARGUMENT, msg: "clear depth must be in 0..1" };
  }
  if (n * 52 > r.len - r.pos) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
  }
  if (n === 0) {
    return r.pos === r.len
      ? { rc: PION_GPU_OK, pass, raw: [] }
      : { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
  }
  const raw = new Array(n);
  for (let i = 0; i < n; i++) {
    const pipe = r.i64();
    const vb0 = r.i64();
    const ib = r.i64();
    const index_u32 = r.i32();
    const count = r.i32();
    const first = r.i32();
    const n_u = r.i32();
    if (r.bad || !inRange(n_u, 0, MAX_BINDING_SLOT + 1)) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
    }
    const u_slot = new Array(n_u);
    const u_buf = new Array(n_u);
    for (let k = 0; k < n_u; k++) {
      u_slot[k] = r.i32();
      u_buf[k] = r.i64();
    }
    const n_t = r.i32();
    if (r.bad || !inRange(n_t, 0, MAX_TEXTURE_BINDINGS)) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
    }
    const t_slot = new Array(n_t);
    const s_slot = new Array(n_t);
    const t_tex = new Array(n_t);
    const t_samp = new Array(n_t);
    for (let k = 0; k < n_t; k++) {
      t_slot[k] = r.i32();
      s_slot[k] = r.i32();
      t_tex[k] = r.i64();
      t_samp[k] = r.i64();
    }
    const has_sc = r.i32();
    const sx = r.i32();
    const sy = r.i32();
    const sw = r.i32();
    const sh = r.i32();
    if (r.bad || !inRange(index_u32, 0, 1) || !inRange(has_sc, 0, 1)) {
      return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
    }
    raw[i] = {
      pipe,
      vb: [vb0],
      ib,
      index_u32,
      count,
      first,
      instances: 1,
      u_slot,
      u_buf,
      t_slot,
      s_slot,
      t_tex,
      t_samp,
      has_sc,
      sx,
      sy,
      sw,
      sh,
    };
  }
  if (r.pos < r.len) {
    for (let i = 0; i < n; i++) {
      const d = raw[i];
      d.instances = r.i32();
      const n_vb = r.i32();
      if (r.bad || !inRange(n_vb, 1, MAX_VERTEX_BUFFERS)) {
        return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
      }
      for (let k = 1; k < n_vb; k++) {
        d.vb.push(r.i64());
      }
    }
  }
  if (r.bad || r.pos !== r.len) {
    return { rc: E_INVALID_ARGUMENT, msg: "malformed render pass descriptor" };
  }
  return { rc: PION_GPU_OK, pass, raw };
}

export function attachGpuBridge(rt, opts = {}) {
  if (!rt || !rt.imports || !rt.imports.pion_rt) {
    throw new TypeError("attachGpuBridge: expected a Pion runtime with imports.pion_rt");
  }

  let capturedMem = opts.memory || null;
  if (typeof rt.bindExports === "function") {
    const origBind = rt.bindExports.bind(rt);
    rt.bindExports = (e) => {
      if (e && e.memory) capturedMem = e.memory;
      return origBind(e);
    };
  }

  let memBuf = null;
  let dv = null;
  let u8 = null;
  let backendNamePtr = 0n;

  function getMem() {
    if (typeof rt.getMemory === "function") {
      const m = rt.getMemory();
      if (m) return m;
    }
    return capturedMem || rt.memory || null;
  }

  function sync() {
    const m = getMem();
    if (!m) throw new Error("pion_gpu_webgl2: wasm memory is not bound");
    if (memBuf !== m.buffer) {
      memBuf = m.buffer;
      dv = new DataView(memBuf);
      u8 = new Uint8Array(memBuf);
    }
  }

  const pNum = (v) => (typeof v === "bigint" ? Number(v) : (v | 0));

  function setErr(errPtr, msg) {
    const ep = pNum(errPtr);
    if (!ep || !msg) return;
    sync();
    if (dv.getBigInt64(ep, true) !== 0n) return;
    const cptr = rt.mkCStr(String(msg));
    sync(); // mkCStr may grow wasm memory
    dv.setBigInt64(ep, cptr, true);
  }

  function fail(errPtr, status, msg) {
    if (msg) setErr(errPtr, msg);
    return status;
  }

  function fail64(errPtr, status, msg) {
    if (msg) setErr(errPtr, msg);
    return BigInt(status);
  }

  // ---- 47-bit generation-checked slot table ----
  const slots = new Array(MAX_SLOTS);
  for (let i = 0; i < MAX_SLOTS; i++) {
    slots[i] = { gen: 0n, kind: K_FREE, devSlot: 0, devGen: 0n, obj: null };
  }
  const freeList = [];
  let usedSlots = 0;

  function makeHandle(idx) {
    return (slots[idx].gen << 16n) | BigInt(idx);
  }

  function lookup(h, kind, devIdx) {
    if (typeof h !== "bigint" || h <= 0n) return -1;
    const idx = Number(h & 0xffffn);
    const gen = h >> 16n;
    if (idx < 0 || idx >= MAX_SLOTS || gen <= 0n || gen > GEN_MAX) return -1;
    const s = slots[idx];
    if (s.kind !== kind || s.gen !== gen) return -1;
    if (kind !== K_DEVICE) {
      if (devIdx < 0 || s.devSlot !== devIdx || s.devGen !== slots[devIdx].gen) return -1;
    }
    return idx;
  }

  function availSlots() {
    return freeList.length + (MAX_SLOTS - usedSlots);
  }

  function allocSlot(kind, obj, devIdx) {
    let idx;
    if (freeList.length > 0) {
      idx = freeList.pop();
    } else if (usedSlots < MAX_SLOTS) {
      idx = usedSlots++;
    } else {
      return -1n;
    }
    const s = slots[idx];
    s.gen += 1n;
    s.kind = kind;
    s.obj = obj;
    if (kind === K_DEVICE) {
      s.devSlot = idx;
      s.devGen = s.gen;
    } else {
      s.devSlot = devIdx;
      s.devGen = slots[devIdx].gen;
    }
    return makeHandle(idx);
  }

  function freeSlot(idx) {
    const s = slots[idx];
    s.kind = K_FREE;
    s.obj = null;
    if (s.gen < GEN_MAX) {
      freeList.push(idx);
    }
  }

  // ---- WebGL2 helpers ----
  function drainGlErrors(gl) {
    for (let i = 0; i < 32 && gl.getError() !== gl.NO_ERROR; i++) {}
  }

  function glStatus(gl, errPtr, what) {
    if (gl.isContextLost()) {
      setErr(errPtr, `WebGL2 context lost in ${what}`);
      return E_DEVICE_LOST;
    }
    const e = gl.getError();
    if (e === gl.NO_ERROR) return PION_GPU_OK;
    drainGlErrors(gl);
    if (e === gl.OUT_OF_MEMORY) return E_OUT_OF_MEMORY;
    setErr(errPtr, `GL error 0x${e.toString(16).padStart(4, "0")} in ${what}`);
    return E_IO;
  }

  // What one WebGL2 context has open: devices may share it.
  //   ext    KHR_parallel_shader_compile, whose COMPLETION_STATUS_KHR never waits for the compiler
  //   rtOk   float attachment formats known to make a complete framebuffer
  //   batch  what was sent since the last `getError` (`openBatch`), always one device's
  const PIPE_COMPILING = 1;
  const BAD_OBJECT = "the device ran out of memory in the calls that made an object used here";
  const ctxStates = new WeakMap();
  function ctxState(gl) {
    let st = ctxStates.get(gl);
    if (!st) {
      st = { ext: gl.getExtension("KHR_parallel_shader_compile"), rtOk: new Set(), batch: null };
      ctxStates.set(gl, st);
    }
    return st;
  }

  // `gl.getError` waits until the GPU process has run everything sent before it, the first draw's shader
  // translation too. Calls that only send commands leave it to the next one that waits anyway (a read) or knows
  // that nothing is left to wait for (`pion_gpu_device_idle`): the error of everything sent in between, the batch,
  // is reported there, and its message names the calls of the batch.
  //
  // The error is the context's, and devices share one: a batch is closed before another device sends anything, and
  // its error is kept for the device it belongs to (`dev.late`).
  //
  // Which call of a batch ran out of memory is unknown then, so everything the batch made is `bad`: a pass that uses
  // it is refused, as if it had not been made. Without that a texture with no storage samples black and is no error.
  function openBatch(dev) {
    const st = ctxState(dev.gl);
    if (st.batch && st.batch.dev !== dev) closeBatch(dev.gl);
    if (!st.batch) st.batch = { dev, calls: new Set(), made: new Set() };
    return st.batch;
  }

  // Its error, if any. Waits for the GPU process.
  function endBatch(gl) {
    const st = ctxState(gl);
    const { batch } = st;
    st.batch = null;
    const errs = [];
    for (let e = gl.getError(); e !== gl.NO_ERROR && errs.length < 32; e = gl.getError()) errs.push(e);
    if (!errs.length || !batch) return null;
    const calls = [...batch.calls].join(", ");
    if (errs.includes(gl.OUT_OF_MEMORY)) {
      // (a draw with what has no storage is an error of its own beside it)
      for (const o of batch.made) o.bad = true;
      return { dev: batch.dev, rc: E_OUT_OF_MEMORY, msg: `out of GPU memory in one of: ${calls}` };
    }
    return { dev: batch.dev, rc: E_IO, msg: `GL error 0x${errs[0].toString(16).padStart(4, "0")} in one of: ${calls}` };
  }

  function closeBatch(gl) {
    const e = endBatch(gl);
    if (e && (!e.dev.late || e.rc === E_OUT_OF_MEMORY)) e.dev.late = e;
  }

  // (a target's attachment is as good as its target)
  const isBad = (o) => Boolean(o && (o.bad || o.rt?.bad));

  // The error of what this device sent before, told once. Waits for the GPU process.
  function lateStatus(dev, errPtr, what) {
    if (dev.gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, `WebGL2 context lost in ${what}`);
    openBatch(dev).calls.add(what);
    closeBatch(dev.gl);
    return takeLate(dev, errPtr);
  }

  function takeLate(dev, errPtr) {
    const late = dev.late;
    dev.late = null;
    return late ? fail(errPtr, late.rc, late.msg) : PION_GPU_OK;
  }

  // `made`: what the call gave storage to.
  function sent(dev, errPtr, what, made) {
    if (dev.gl.isContextLost()) {
      setErr(errPtr, `WebGL2 context lost in ${what}`);
      return E_DEVICE_LOST;
    }
    const batch = openBatch(dev);
    batch.calls.add(what);
    if (made) batch.made.add(made);
    dev.dirty = true;
    return PION_GPU_OK;
  }

  // Makes the levels of the bound texture. Only a float format may be refused, and says so at once: what was sent
  // before is settled first, so that its error is not taken for the refusal.
  function makeMipmaps(dev, t, errPtr) {
    const gl = dev.gl;
    if (!isFloatFmt(t.fmt)) {
      gl.generateMipmap(gl.TEXTURE_2D);
      return sent(dev, errPtr, "generateMipmap");
    }
    closeBatch(gl);
    if (t.bad) return takeLate(dev, errPtr);
    gl.generateMipmap(gl.TEXTURE_2D);
    const rc = glStatus(gl, null, "generateMipmap");
    if (rc !== E_IO) return rc;
    return fail(errPtr, E_UNSUPPORTED, "mipmap generation is not supported for this format on this device");
  }

  function maxSamplesFor(gl, internalFmt) {
    try {
      const arr = gl.getInternalformatParameter(gl.RENDERBUFFER, internalFmt, gl.SAMPLES);
      if (arr && arr.length > 0) return arr[0];
    } catch (_) {}
    return 0;
  }

  function fmtGl(gl, fmt) {
    switch (fmt) {
      case FMT_RGBA8_UNORM_SRGB:
        return { ifmt: gl.SRGB8_ALPHA8, f: gl.RGBA, type: gl.UNSIGNED_BYTE, bpp: 4 };
      case FMT_RG16_FLOAT:
        return { ifmt: gl.RG16F, f: gl.RG, type: gl.HALF_FLOAT, bpp: 4 };
      case FMT_RGBA16_FLOAT:
        return { ifmt: gl.RGBA16F, f: gl.RGBA, type: gl.HALF_FLOAT, bpp: 8 };
      case FMT_RGBA32_FLOAT:
        return { ifmt: gl.RGBA32F, f: gl.RGBA, type: gl.FLOAT, bpp: 16 };
      case FMT_DEPTH24_STENCIL8:
        return { ifmt: gl.DEPTH24_STENCIL8, f: gl.DEPTH_STENCIL, type: gl.UNSIGNED_INT_24_8, bpp: 4 };
      case FMT_DEPTH32_FLOAT:
        return { ifmt: gl.DEPTH_COMPONENT32F, f: gl.DEPTH_COMPONENT, type: gl.FLOAT, bpp: 4 };
      default:
        return { ifmt: gl.RGBA8, f: gl.RGBA, type: gl.UNSIGNED_BYTE, bpp: 4 };
    }
  }

  function bufTargetGl(gl, usage) {
    if (usage === BUF_INDEX16 || usage === BUF_INDEX32) return gl.ELEMENT_ARRAY_BUFFER;
    if (usage === BUF_UNIFORM) return gl.UNIFORM_BUFFER;
    return gl.ARRAY_BUFFER;
  }

  function wrapGl(gl, m) {
    return m === ADDR_REPEAT ? gl.REPEAT : m === ADDR_MIRROR ? gl.MIRRORED_REPEAT : gl.CLAMP_TO_EDGE;
  }

  function cmpGl(gl, c) {
    const v = c < CMP_NEVER || c > CMP_ALWAYS ? CMP_ALWAYS : c;
    return gl.NEVER + (v - CMP_NEVER);
  }

  function minFilterGl(gl, f) {
    switch (f) {
      case FILTER_NEAREST:
        return gl.NEAREST;
      case FILTER_LINEAR:
        return gl.LINEAR;
      case FILTER_NEAREST_MIPMAP_NEAREST:
        return gl.NEAREST_MIPMAP_NEAREST;
      case FILTER_LINEAR_MIPMAP_NEAREST:
        return gl.LINEAR_MIPMAP_NEAREST;
      case FILTER_NEAREST_MIPMAP_LINEAR:
        return gl.NEAREST_MIPMAP_LINEAR;
      default:
        return gl.LINEAR_MIPMAP_LINEAR;
    }
  }

  function blendGl(gl, f) {
    switch (f) {
      case 0: return gl.ZERO;
      case 1: return gl.ONE;
      case 2: return gl.SRC_COLOR;
      case 3: return gl.ONE_MINUS_SRC_COLOR;
      case 4: return gl.SRC_ALPHA;
      case 5: return gl.ONE_MINUS_SRC_ALPHA;
      case 6: return gl.DST_COLOR;
      case 7: return gl.ONE_MINUS_DST_COLOR;
      case 8: return gl.DST_ALPHA;
      default: return gl.ONE_MINUS_DST_ALPHA;
    }
  }

  function opGl(gl, o) {
    switch (o) {
      case 0: return gl.FUNC_ADD;
      case 1: return gl.FUNC_SUBTRACT;
      case 2: return gl.FUNC_REVERSE_SUBTRACT;
      case 3: return gl.MIN;
      default: return gl.MAX;
    }
  }

  function depthAttachmentGl(gl, depthFmt) {
    return depthFmt === FMT_DEPTH32_FLOAT ? gl.DEPTH_ATTACHMENT : gl.DEPTH_STENCIL_ATTACHMENT;
  }

  let sharedGl = null;
  let sharedCaps = null;
  let sharedExtCBF = false;

  function initGlCaps(gl) {
    ctxState(gl); // (its extension is asked for before the first compile)
    const extCBF = gl.getExtension("EXT_color_buffer_float");
    const extCBHF = gl.getExtension("EXT_color_buffer_half_float");
    gl.getExtension("OES_texture_float_linear");

    let maxTex = gl.getParameter(gl.MAX_TEXTURE_SIZE) | 0;
    if (maxTex <= 0 || maxTex > MAX_TEXTURE_DIM) maxTex = MAX_TEXTURE_DIM;
    const floatTargets = Boolean(extCBF || extCBHF);
    const floatMsaa =
      floatTargets &&
      maxSamplesFor(gl, gl.RG16F) >= 4 &&
      maxSamplesFor(gl, gl.RGBA16F) >= 4;
    const msaa4x = maxSamplesFor(gl, gl.RGBA8) >= 4;
    drainGlErrors(gl);

    return {
      extCBF: Boolean(extCBF),
      caps: {
        max_texture_dim: maxTex,
        float_targets: floatTargets,
        float_msaa: floatMsaa,
        msaa_4x: msaa4x,
        depth_resolve_4x: msaa4x,
        bgra8_targets: false,
      },
    };
  }

  function acquireWebGL2Context() {
    if (typeof opts.createContext === "function") {
      const gl = opts.createContext();
      if (!gl || gl.isContextLost()) return null;
      const { extCBF, caps } = initGlCaps(gl);
      return { gl, shared: false, extCBF, caps };
    }
    if (sharedGl && !sharedGl.isContextLost()) {
      // (an error from before is not this device's)
      closeBatch(sharedGl);
      return { gl: sharedGl, shared: true, extCBF: sharedExtCBF, caps: sharedCaps };
    }
    sharedGl = null;
    sharedCaps = null;
    sharedExtCBF = false;
    const ctxAttrs = {
      alpha: true,
      depth: false,
      stencil: false,
      antialias: false,
      premultipliedAlpha: false,
      preserveDrawingBuffer: false,
      powerPreference: "high-performance",
    };
    let canvas = null;
    if (typeof OffscreenCanvas !== "undefined") {
      canvas = new OffscreenCanvas(1, 1);
    } else if (typeof document !== "undefined" && typeof document.createElement === "function") {
      canvas = document.createElement("canvas");
      canvas.width = 1;
      canvas.height = 1;
    }
    if (!canvas || typeof canvas.getContext !== "function") {
      return null;
    }
    const gl = canvas.getContext("webgl2", ctxAttrs);
    if (!gl || gl.isContextLost()) return null;
    const { extCBF, caps } = initGlCaps(gl);
    sharedGl = gl;
    sharedCaps = caps;
    sharedExtCBF = extCBF;
    return { gl, shared: true, extCBF, caps };
  }

  // ---- Object teardown ----
  function freeObj(dev, kind, obj) {
    const gl = dev.gl;
    const alive = gl && !gl.isContextLost();
    if (gl) ctxState(gl).batch?.made.delete(obj);
    switch (kind) {
      case K_BUFFER:
        if (alive && obj.glBuf) gl.deleteBuffer(obj.glBuf);
        obj.glBuf = null;
        obj.shadow = null;
        break;
      case K_TEXTURE:
        if (!obj.rt && alive && obj.glTex) {
          gl.deleteTexture(obj.glTex);
        }
        if (!obj.rt) obj.glTex = null;
        break;
      case K_SAMPLER:
        if (alive && obj.glSamp) gl.deleteSampler(obj.glSamp);
        obj.glSamp = null;
        break;
      case K_RT:
        if (alive) {
          if (obj.fbo) gl.deleteFramebuffer(obj.fbo);
          if (obj.msaaFbo) gl.deleteFramebuffer(obj.msaaFbo);
          if (obj.msaaColor) gl.deleteRenderbuffer(obj.msaaColor);
          if (obj.msaaDepth) gl.deleteRenderbuffer(obj.msaaDepth);
          if (obj.color && obj.color.glTex) gl.deleteTexture(obj.color.glTex);
          if (obj.depth && obj.depth.glTex) gl.deleteTexture(obj.depth.glTex);
        }
        obj.fbo = obj.msaaFbo = obj.msaaColor = obj.msaaDepth = null;
        if (obj.color) obj.color.glTex = null;
        if (obj.depth) obj.depth.glTex = null;
        break;
      case K_PIPELINE:
        if (alive) {
          if (obj.vao) gl.deleteVertexArray(obj.vao);
          if (obj.prog) gl.deleteProgram(obj.prog);
          if (obj.vs) gl.deleteShader(obj.vs);
          if (obj.fs) gl.deleteShader(obj.fs);
        }
        obj.vao = obj.prog = obj.vs = obj.fs = null;
        break;
    }
  }

  function destroyObj(devH, objH, kind) {
    const di = lookup(devH, K_DEVICE, -1);
    if (di < 0) return;
    const oi = lookup(objH, kind, di);
    if (oi < 0) return;
    const dev = slots[di].obj;
    const obj = slots[oi].obj;
    if (kind === K_TEXTURE && obj.rt) {
      const rt = obj.rt;
      if (rt.view === objH) rt.view = 0n;
      if (rt.dview === objH) rt.dview = 0n;
      freeSlot(oi);
      return;
    }
    if (kind === K_RT) {
      if (obj.view !== 0n) {
        const vi = lookup(obj.view, K_TEXTURE, di);
        if (vi >= 0) freeSlot(vi);
        obj.view = 0n;
      }
      if (obj.dview !== 0n) {
        const dvi = lookup(obj.dview, K_TEXTURE, di);
        if (dvi >= 0) freeSlot(dvi);
        obj.dview = 0n;
      }
    }
    freeSlot(oi);
    freeObj(dev, kind, obj);
  }

  // ---- Pipeline compilation ----
  // In two steps, so that many compile at once and nobody has to wait: `submitPipeline` sends the shaders and the
  // link and asks nothing; `finishPipeline` reads the result, which waits for the compiler unless
  // `pipelineCompiled` said it is there. Asking for a status between two compiles would run them one by one.
  function sendShader(gl, kind, src) {
    const sh = gl.createShader(kind);
    if (sh) {
      gl.shaderSource(sh, src);
      gl.compileShader(sh);
    }
    return sh;
  }

  function checkPipelineMeta(dev, pd, errPtr) {
    if (isFloatFmt(pd.color_format) && (!dev.caps.float_targets || (pd.sample_count > 1 && !dev.caps.float_msaa))) {
      return fail(errPtr, E_UNSUPPORTED, "float render targets are not supported by this device");
    }
    if (pd.color_format === FMT_BGRA8_UNORM && !dev.caps.bgra8_targets) {
      return fail(errPtr, E_UNSUPPORTED, "Bgra8Unorm pipelines are not supported by this device");
    }
    return PION_GPU_OK;
  }

  function submitPipeline(dev, pd) {
    const gl = dev.gl;
    if (gl.isContextLost()) return { rc: E_DEVICE_LOST, msg: "WebGL2 context lost" };
    if (!pd.glsl_vertex || !pd.glsl_fragment) {
      return { rc: E_SHADER_COMPILE, msg: "the webgl2 backend needs glsl_vertex and glsl_fragment" };
    }
    const wv = wrapVertex(pd.glsl_vertex);
    if (wv.err) return { rc: E_SHADER_COMPILE, msg: wv.err };
    const wf = wrapFragment(pd.glsl_fragment);
    if (wf.err) return { rc: E_SHADER_COMPILE, msg: wf.err };

    const vs = sendShader(gl, gl.VERTEX_SHADER, wv.src);
    const fs = sendShader(gl, gl.FRAGMENT_SHADER, wf.src);
    const prog = gl.createProgram();
    if (!vs || !fs || !prog) {
      if (vs) gl.deleteShader(vs);
      if (fs) gl.deleteShader(fs);
      if (prog) gl.deleteProgram(prog);
      return { rc: E_SHADER_COMPILE, msg: "gl.createShader or gl.createProgram failed" };
    }
    gl.attachShader(prog, vs);
    gl.attachShader(prog, fs);
    gl.linkProgram(prog);

    const streamUsed = new Array(pd.n_streams).fill(false);
    for (let i = 0; i < pd.attrs.length; i++) {
      streamUsed[pd.attrs[i].slot] = true;
    }
    const pipe = {
      prog,
      vs,
      fs,
      pd, // until finished
      rc: PIPE_COMPILING,
      msg: "",
      asked: false,
      vao: null,
      color_format: pd.color_format,
      has_depth: pd.has_depth,
      sample_count: pd.sample_count,
      n_streams: pd.n_streams,
      stream_stride: pd.stream_stride.slice(),
      stream_step: pd.stream_step.slice(),
      stream_used: streamUsed,
      attrs: pd.attrs.map((a) => ({ ...a })),
      ub_slots: pd.uniform_blocks.map((u) => u.slot),
      ub_min: null,
      tb_tex: null,
      tb_samp: null,
      mode: pd.topology === TOPO_LINES ? gl.LINES : pd.topology === TOPO_POINTS ? gl.POINTS : gl.TRIANGLES,
      cull_mode: pd.cull_mode,
      front_face: pd.front_face,
      depth_test: pd.depth_test,
      depth_write: pd.depth_write,
      depth_compare: pd.depth_compare,
      blend_enabled: pd.blend_enabled,
      src_rgb: pd.src_rgb,
      dst_rgb: pd.dst_rgb,
      op_rgb: pd.op_rgb,
      src_alpha: pd.src_alpha,
      dst_alpha: pd.dst_alpha,
      op_alpha: pd.op_alpha,
      polygon_offset: pd.polygon_offset,
      offset_factor: pd.offset_factor,
      offset_units: pd.offset_units,
    };
    return { rc: PION_GPU_OK, pipe };
  }

  // Whether `finishPipeline` would not wait. Without the extension nobody can tell: the first ask says no, so that
  // the page gets a turn while the compiler works, and the next one goes on to wait.
  function pipelineCompiled(gl, pipe) {
    if (pipe.rc !== PIPE_COMPILING || gl.isContextLost()) return true;
    const ext = ctxState(gl).ext;
    if (ext) return Boolean(gl.getProgramParameter(pipe.prog, ext.COMPLETION_STATUS_KHR));
    const asked = pipe.asked;
    pipe.asked = true;
    return asked;
  }

  // Reads the compiled program (once; the result, a failure too, is kept in `pipe.rc`).
  function finishPipeline(dev, pipe) {
    if (pipe.rc !== PIPE_COMPILING) return pipe.rc;
    const gl = dev.gl;
    const { prog, vs, fs, pd } = pipe;
    const failed = (rc, msg) => {
      pipe.rc = rc;
      pipe.msg = msg;
      pipe.pd = null;
      freeObj(dev, K_PIPELINE, pipe);
      return rc;
    };
    if (gl.isContextLost()) return failed(E_DEVICE_LOST, "WebGL2 context lost");
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
      if (gl.isContextLost()) return failed(E_DEVICE_LOST, "WebGL2 context lost");
      for (const [sh, what] of [[vs, "vertex shader"], [fs, "fragment shader"]]) {
        if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
          return failed(E_SHADER_COMPILE, `${what}: ${gl.getShaderInfoLog(sh) || ""}`);
        }
      }
      return failed(E_PIPELINE_LINK, `link: ${gl.getProgramInfoLog(prog) || ""}`);
    }
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    pipe.vs = pipe.fs = null;

    const ubMin = new Array(MAX_BINDING_SLOT + 1).fill(0);
    for (let i = 0; i < pd.uniform_blocks.length; i++) {
      const ub = pd.uniform_blocks[i];
      const bi = gl.getUniformBlockIndex(prog, ub.name);
      if (bi !== gl.INVALID_INDEX) {
        gl.uniformBlockBinding(prog, bi, ub.slot);
        const sz = gl.getActiveUniformBlockParameter(prog, bi, gl.UNIFORM_BLOCK_DATA_SIZE) | 0;
        ubMin[ub.slot] = sz;
      }
    }

    gl.useProgram(prog);
    const tbTex = new Array(pd.texture_bindings.length);
    const tbSamp = new Array(pd.texture_bindings.length);
    for (let i = 0; i < pd.texture_bindings.length; i++) {
      const tb = pd.texture_bindings[i];
      const loc = gl.getUniformLocation(prog, tb.name);
      if (loc !== null) {
        gl.uniform1i(loc, i);
      }
      tbTex[i] = tb.slot;
      tbSamp[i] = tb.slot2;
    }
    gl.useProgram(null);

    pipe.ub_min = ubMin;
    pipe.tb_tex = tbTex;
    pipe.tb_samp = tbSamp;
    pipe.vao = gl.createVertexArray();
    pipe.pd = null;
    pipe.rc = PION_GPU_OK;
    return PION_GPU_OK;
  }

  function applyPipeline(gl, p) {
    gl.useProgram(p.prog);
    gl.bindVertexArray(p.vao);
    if (p.cull_mode === CULL_NONE) {
      gl.disable(gl.CULL_FACE);
    } else {
      gl.enable(gl.CULL_FACE);
      gl.cullFace(p.cull_mode === CULL_FRONT ? gl.FRONT : gl.BACK);
    }
    // Clip-space y is negated (top-left origin), which mirrors winding.
    gl.frontFace(p.front_face === FRONT_CCW ? gl.CW : gl.CCW);
    if (p.depth_test || p.depth_write) {
      gl.enable(gl.DEPTH_TEST);
      gl.depthFunc(p.depth_test ? cmpGl(gl, p.depth_compare) : gl.ALWAYS);
      gl.depthMask(Boolean(p.depth_write));
    } else {
      gl.disable(gl.DEPTH_TEST);
      gl.depthMask(false);
    }
    if (p.polygon_offset) {
      gl.enable(gl.POLYGON_OFFSET_FILL);
      gl.polygonOffset(p.offset_factor, p.offset_units);
    } else {
      gl.disable(gl.POLYGON_OFFSET_FILL);
    }
    if (p.blend_enabled) {
      gl.enable(gl.BLEND);
      gl.blendFuncSeparate(
        blendGl(gl, p.src_rgb),
        blendGl(gl, p.dst_rgb),
        blendGl(gl, p.src_alpha),
        blendGl(gl, p.dst_alpha)
      );
      gl.blendEquationSeparate(opGl(gl, p.op_rgb), opGl(gl, p.op_alpha));
    } else {
      gl.disable(gl.BLEND);
    }
  }

  // `wait`: read every result before returning (`pion_gpu_pipelines_new`), or leave that to
  // `pion_gpu_pipeline_status` (`pion_gpu_pipelines_begin`).
  function createPipelines(devH, descsPtr, lenBig, outPtr, capBig, failedIndexPtr, errPtr, wait) {
    const fp = pNum(failedIndexPtr);
    const setFailed = (idx) => {
      if (fp) {
        sync();
        dv.setInt32(fp, idx | 0, true);
      }
    };
    setFailed(-1);

    const dp = pNum(descsPtr);
    const len = Number(lenBig);
    const op = pNum(outPtr);
    const cap = Number(capBig);
    if (!dp || len < 4 || len > MAX_BATCH_BYTES) {
      return fail(errPtr, E_INVALID_ARGUMENT, "malformed pipeline batch");
    }
    sync();
    const bytes = u8.slice(dp, dp + len);
    const bdv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const count = bdv.getUint32(0, true);
    if (count > MAX_BATCH_PIPELINES) {
      return fail(errPtr, E_INVALID_ARGUMENT, "too many pipelines in one batch (at most 256)");
    }
    if (count > 0 && (!op || cap < count)) {
      return fail(errPtr, E_INVALID_ARGUMENT, "pipeline batch output too small");
    }

    const offs = new Array(count);
    const dlens = new Array(count);
    let pos = 4;
    for (let i = 0; i < count; i++) {
      if (len - pos < 4) return fail(errPtr, E_INVALID_ARGUMENT, "malformed pipeline batch");
      const n = bdv.getUint32(pos, true);
      pos += 4;
      if (n <= 0 || n > MAX_DESC_BYTES || len - pos < n) {
        return fail(errPtr, E_INVALID_ARGUMENT, "malformed pipeline batch");
      }
      offs[i] = pos;
      dlens[i] = n;
      pos += n;
    }
    if (pos !== len) return fail(errPtr, E_INVALID_ARGUMENT, "malformed pipeline batch");

    if (count === 0) {
      const di = lookup(devH, K_DEVICE, -1);
      return di < 0 ? E_INVALID_HANDLE : 0;
    }

    const pds = new Array(count);
    for (let i = 0; i < count; i++) {
      const parsed = parsePipeline(bytes.subarray(offs[i], offs[i] + dlens[i]));
      if (parsed.rc !== PION_GPU_OK) {
        setFailed(i);
        return fail(errPtr, parsed.rc, `pipeline ${i}: ${parsed.msg || "failed"}`);
      }
      pds[i] = parsed.pd;
    }

    const di = lookup(devH, K_DEVICE, -1);
    if (di < 0) return E_INVALID_HANDLE;
    const dev = slots[di].obj;

    for (let i = 0; i < count; i++) {
      let localMsg = null;
      const fakeErr = (msg) => { localMsg = msg; };
      if (isFloatFmt(pds[i].color_format) && (!dev.caps.float_targets || (pds[i].sample_count > 1 && !dev.caps.float_msaa))) {
        fakeErr("float render targets are not supported by this device");
        setFailed(i);
        return fail(errPtr, E_UNSUPPORTED, `pipeline ${i}: ${localMsg}`);
      }
      if (pds[i].color_format === FMT_BGRA8_UNORM && !dev.caps.bgra8_targets) {
        fakeErr("Bgra8Unorm pipelines are not supported by this device");
        setFailed(i);
        return fail(errPtr, E_UNSUPPORTED, `pipeline ${i}: ${localMsg}`);
      }
    }

    // Every pipeline is sent before any result is asked for.
    const built = [];
    let failed = null;
    for (let i = 0; i < count && !failed; i++) {
      const res = submitPipeline(dev, pds[i]);
      if (res.rc === PION_GPU_OK) {
        built.push(res.pipe);
      } else {
        failed = { i, rc: res.rc, msg: res.msg };
      }
    }
    if (!failed) dev.gl.flush();
    for (let i = 0; wait && i < count && !failed; i++) {
      if (finishPipeline(dev, built[i]) !== PION_GPU_OK) {
        failed = { i, rc: built[i].rc, msg: built[i].msg };
      }
    }
    if (failed) {
      for (let j = built.length - 1; j >= 0; j--) {
        freeObj(dev, K_PIPELINE, built[j]);
      }
      setFailed(failed.i);
      return fail(errPtr, failed.rc, `pipeline ${failed.i}: ${failed.msg || "failed"}`);
    }

    if (availSlots() < count) {
      for (let j = built.length - 1; j >= 0; j--) {
        freeObj(dev, K_PIPELINE, built[j]);
      }
      return fail(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
    }

    sync();
    for (let i = 0; i < count; i++) {
      const h = allocSlot(K_PIPELINE, built[i], di);
      dv.setBigInt64(op + i * 8, h, true);
    }
    return count;
  }

  // ---- Exported pion_gpu_* symbols ----
  const fns = {
    pion_gpu_backend_name() {
      if (backendNamePtr === 0n) {
        backendNamePtr = rt.mkCStr("webgl2");
      }
      return backendNamePtr;
    },

    pion_gpu_host_api_v1() {
      return 0n;
    },

    pion_gpu_free(p) {
      const addr = pNum(p);
      if (addr) rt.freePtr(p);
    },

    pion_gpu_device_new(errPtr) {
      const ctx = acquireWebGL2Context();
      if (!ctx) {
        return fail64(errPtr, E_UNSUPPORTED, "WebGL2 unavailable: failed to create WebGL2 context");
      }
      const dev = {
        gl: ctx.gl,
        shared: ctx.shared,
        extCBF: ctx.extCBF,
        caps: ctx.caps,
        late: null,
        // Commands were sent since `fence`, a sync object the GPU process has not passed yet. Each device has its own:
        // one that draws every frame would otherwise put off for ever the answer to another that waits.
        dirty: false,
        fence: null,
      };
      const h = allocSlot(K_DEVICE, dev, 0);
      if (h < 0n) {
        return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      }
      return h;
    },

    pion_gpu_device_close(devH) {
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return;
      const dev = slots[di].obj;
      const dgen = slots[di].gen;
      // Pass 0: non-RT objects; Pass 1: RT objects.
      for (let pass = 0; pass < 2; pass++) {
        for (let i = 0; i < usedSlots; i++) {
          const s = slots[i];
          if (s.kind === K_FREE || s.kind === K_DEVICE || s.devSlot !== di || s.devGen !== dgen) {
            continue;
          }
          if ((pass === 0) === (s.kind === K_RT)) continue;
          const kind = s.kind;
          const obj = s.obj;
          freeSlot(i);
          freeObj(dev, kind, obj);
        }
      }
      freeSlot(di);
      if (dev.fence && !dev.gl.isContextLost()) dev.gl.deleteSync(dev.fence);
      dev.fence = null;
      if (!dev.shared && typeof opts.destroyContext === "function" && dev.gl) {
        opts.destroyContext(dev.gl);
      }
      dev.gl = null;
    },

    pion_gpu_buffer_new(devH, usage, dataPtr, lenBig, errPtr) {
      usage = usage | 0;
      const len = Number(lenBig);
      const dp = pNum(dataPtr);
      if (usage < BUF_VERTEX || usage > BUF_UNIFORM) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "unknown buffer usage");
      }
      if (len <= 0 || len > MAX_BUFFER_BYTES || !dp) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "buffer size must be 1..256 MiB with data");
      }
      const isz = indexSize(usage);
      if (isz && len % isz !== 0) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "index buffer size is not a multiple of the index size");
      }
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return BigInt(E_INVALID_HANDLE);
      const dev = slots[di].obj;
      const gl = dev.gl;
      if (gl.isContextLost()) return fail64(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      openBatch(dev);
      sync();
      const copy = u8.slice(dp, dp + len);
      const target = bufTargetGl(gl, usage);
      if (target === gl.ELEMENT_ARRAY_BUFFER) gl.bindVertexArray(null);
      const glBuf = gl.createBuffer();
      gl.bindBuffer(target, glBuf);
      gl.bufferData(target, copy, usage === BUF_UNIFORM ? gl.DYNAMIC_DRAW : gl.STATIC_DRAW);
      gl.bindBuffer(target, null);
      const bufObj = {
        glBuf,
        usage,
        size: len,
        shadow: isz ? copy : null,
        maxIndex: isz ? maxIndexOf(copy, isz, 0, len / isz) : 0,
        bad: false,
      };
      const rc = sent(dev, errPtr, "glBufferData", bufObj);
      if (rc !== PION_GPU_OK) {
        freeObj(dev, K_BUFFER, bufObj);
        return BigInt(rc);
      }
      const h = allocSlot(K_BUFFER, bufObj, di);
      if (h < 0n) {
        freeObj(dev, K_BUFFER, bufObj);
        return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      }
      return h;
    },

    pion_gpu_buffer_update(devH, bufH, offsetBig, dataPtr, lenBig, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const bi = di >= 0 ? lookup(bufH, K_BUFFER, di) : -1;
      if (bi < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const b = slots[bi].obj;
      const offset = Number(offsetBig);
      const len = Number(lenBig);
      const dp = pNum(dataPtr);
      const isz = indexSize(b.usage);
      if (offset < 0 || len < 0 || offset > b.size || len > b.size - offset || (len > 0 && !dp)) {
        return fail(errPtr, E_INVALID_ARGUMENT, "update range is outside the buffer");
      }
      if (isz && (offset % isz !== 0 || len % isz !== 0)) {
        return fail(errPtr, E_INVALID_ARGUMENT, "index buffer update is not index-aligned");
      }
      if (len === 0) return PION_GPU_OK;
      const gl = dev.gl;
      if (gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      openBatch(dev);
      sync();
      const copy = u8.slice(dp, dp + len);
      const target = bufTargetGl(gl, b.usage);
      if (target === gl.ELEMENT_ARRAY_BUFFER) gl.bindVertexArray(null);
      gl.bindBuffer(target, b.glBuf);
      gl.bufferSubData(target, offset, copy);
      gl.bindBuffer(target, null);
      const rc = sent(dev, errPtr, "glBufferSubData");
      if (rc === PION_GPU_OK && isz) {
        b.shadow.set(copy, offset);
        b.maxIndex = maxIndexOf(b.shadow, isz, 0, b.size / isz);
      }
      return rc;
    },

    pion_gpu_buffer_destroy(devH, bufH) {
      destroyObj(devH, bufH, K_BUFFER);
    },

    pion_gpu_texture_new(devH, w, h, fmt, mipmaps, dataPtr, lenBig, errPtr) {
      w = w | 0;
      h = h | 0;
      fmt = fmt | 0;
      mipmaps = mipmaps | 0;
      const len = Number(lenBig);
      const dp = pNum(dataPtr);
      const bpp = texelBytes(fmt);
      if (bpp === 0) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "texture format must be a color format");
      }
      if (w <= 0 || h <= 0 || w > MAX_TEXTURE_DIM || h > MAX_TEXTURE_DIM) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "texture size must be 1..16384");
      }
      if (fmt === FMT_RGBA32_FLOAT && mipmaps) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "Rgba32Float textures cannot be mipmapped");
      }
      const need = w * h * bpp;
      if (len !== 0 && (len !== need || !dp)) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "texture data must be empty or exactly w * h * texel bytes");
      }
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return BigInt(E_INVALID_HANDLE);
      const dev = slots[di].obj;
      if (w > dev.caps.max_texture_dim || h > dev.caps.max_texture_dim) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "texture size exceeds the device limit");
      }
      const gl = dev.gl;
      if (gl.isContextLost()) return fail64(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      const info = fmtGl(gl, fmt);
      const levels = mipmaps ? mipLevels(w, h) : 1;

      openBatch(dev);
      const glTex = gl.createTexture();
      const texObj = { glTex, w, h, fmt, levels, rt: null, bad: false };
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, glTex);
      // WebGL2 texStorage2D guarantees zero-initialized storage, so len === 0 skips allocation & upload.
      gl.texStorage2D(gl.TEXTURE_2D, levels, info.ifmt, w, h);
      if (len > 0) {
        sync();
        const rawBytes = u8.slice(dp, dp + len);
        let uploadView;
        if (info.type === gl.HALF_FLOAT) {
          uploadView = new Uint16Array(rawBytes.buffer, rawBytes.byteOffset, rawBytes.byteLength >>> 1);
        } else if (info.type === gl.FLOAT) {
          uploadView = new Float32Array(rawBytes.buffer, rawBytes.byteOffset, rawBytes.byteLength >>> 2);
        } else {
          uploadView = rawBytes;
        }
        gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, w, h, info.f, info.type, uploadView);
      }
      let rc = sent(dev, errPtr, "texture upload", texObj);
      if (rc === PION_GPU_OK && mipmaps) rc = makeMipmaps(dev, texObj, errPtr);
      gl.bindTexture(gl.TEXTURE_2D, null);
      if (rc !== PION_GPU_OK) {
        freeObj(dev, K_TEXTURE, texObj);
        return BigInt(rc);
      }
      const handle = allocSlot(K_TEXTURE, texObj, di);
      if (handle < 0n) {
        freeObj(dev, K_TEXTURE, texObj);
        return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      }
      return handle;
    },

    pion_gpu_texture_destroy(devH, texH) {
      destroyObj(devH, texH, K_TEXTURE);
    },

    pion_gpu_texture_generate_mipmaps(devH, texH, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const ti = di >= 0 ? lookup(texH, K_TEXTURE, di) : -1;
      if (ti < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const t = slots[ti].obj;
      if (isDepthFmt(t.fmt)) {
        return fail(errPtr, E_INVALID_ARGUMENT, "depth textures have no mipmaps");
      }
      if (t.levels <= 1) {
        return fail(errPtr, E_INVALID_ARGUMENT, "texture has no mip levels (create it with mipmaps)");
      }
      if (isFloatFmt(t.fmt) && !dev.caps.float_targets) {
        return fail(errPtr, E_UNSUPPORTED, "float mipmap generation is not supported by this device");
      }
      const gl = dev.gl;
      if (gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, "WebGL2 context lost");
      if (isBad(t)) return fail(errPtr, E_OUT_OF_MEMORY, BAD_OBJECT);
      openBatch(dev);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, t.glTex);
      const rc = makeMipmaps(dev, t, errPtr);
      gl.bindTexture(gl.TEXTURE_2D, null);
      return rc;
    },

    pion_gpu_sampler_new(devH, wrapS, wrapT, mag, min, compare, errPtr) {
      wrapS = wrapS | 0;
      wrapT = wrapT | 0;
      mag = mag | 0;
      min = min | 0;
      compare = compare | 0;
      if (wrapS < 0 || wrapS > ADDR_MIRROR || wrapT < 0 || wrapT > ADDR_MIRROR) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "unknown address mode");
      }
      if (mag < 0 || mag > FILTER_LINEAR) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "mag_filter must be Nearest or Linear");
      }
      if (min < 0 || min > FILTER_NEAREST_MIPMAP_LINEAR) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "unknown min_filter");
      }
      if (compare < CMP_NONE || compare > CMP_ALWAYS) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "unknown compare function");
      }
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return BigInt(E_INVALID_HANDLE);
      const dev = slots[di].obj;
      const gl = dev.gl;
      if (gl.isContextLost()) return fail64(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      openBatch(dev);
      const glSamp = gl.createSampler();
      gl.samplerParameteri(glSamp, gl.TEXTURE_WRAP_S, wrapGl(gl, wrapS));
      gl.samplerParameteri(glSamp, gl.TEXTURE_WRAP_T, wrapGl(gl, wrapT));
      gl.samplerParameteri(glSamp, gl.TEXTURE_MAG_FILTER, mag === FILTER_NEAREST ? gl.NEAREST : gl.LINEAR);
      gl.samplerParameteri(glSamp, gl.TEXTURE_MIN_FILTER, minFilterGl(gl, min));
      if (compare !== CMP_NONE) {
        gl.samplerParameteri(glSamp, gl.TEXTURE_COMPARE_MODE, gl.COMPARE_REF_TO_TEXTURE);
        gl.samplerParameteri(glSamp, gl.TEXTURE_COMPARE_FUNC, cmpGl(gl, compare));
      }
      const rc = sent(dev, errPtr, "sampler");
      if (rc !== PION_GPU_OK) {
        if (glSamp) gl.deleteSampler(glSamp);
        return BigInt(rc);
      }
      const sampObj = { glSamp, mag, min, compare };
      const handle = allocSlot(K_SAMPLER, sampObj, di);
      if (handle < 0n) {
        freeObj(dev, K_SAMPLER, sampObj);
        return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      }
      return handle;
    },

    pion_gpu_sampler_destroy(devH, sampH) {
      destroyObj(devH, sampH, K_SAMPLER);
    },

    pion_gpu_rt_new_ex(devH, w, h, colorFmt, depthFmt, samples, mipmaps, errPtr) {
      w = w | 0;
      h = h | 0;
      colorFmt = colorFmt | 0;
      depthFmt = depthFmt | 0;
      samples = samples | 0;
      mipmaps = mipmaps | 0;
      if (colorFmt !== FMT_NONE && !isTargetFmt(colorFmt)) {
        return fail64(
          errPtr,
          E_INVALID_ARGUMENT,
          "render target color format must be Rgba8Unorm, Rgba8UnormSrgb, Rg16Float or Rgba16Float"
        );
      }
      if (depthFmt !== FMT_NONE && !isDepthFmt(depthFmt)) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "render target depth format must be a depth format");
      }
      if (colorFmt === FMT_NONE && depthFmt === FMT_NONE) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "render target needs a color or a depth format");
      }
      if (w <= 0 || h <= 0 || w > MAX_TEXTURE_DIM || h > MAX_TEXTURE_DIM) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "render target size must be 1..16384");
      }
      if (samples !== 1 && samples !== 4) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "sample_count must be 1 or 4");
      }
      if (mipmaps !== 0 && mipmaps !== 1) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "mipmaps must be 0 or 1");
      }
      if (colorFmt === FMT_NONE && (samples !== 1 || mipmaps)) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "a depth-only render target takes 1 sample and no mipmaps");
      }
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return BigInt(E_INVALID_HANDLE);
      const dev = slots[di].obj;
      if (w > dev.caps.max_texture_dim || h > dev.caps.max_texture_dim) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "render target size exceeds the device limit");
      }
      if (isFloatFmt(colorFmt) && (!dev.caps.float_targets || (samples > 1 && !dev.caps.float_msaa))) {
        return fail64(errPtr, E_UNSUPPORTED, "float render targets are not supported by this device");
      }
      const gl = dev.gl;
      if (gl.isContextLost()) return fail64(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      const hasColor = colorFmt !== FMT_NONE;
      const hasDepth = depthFmt !== FMT_NONE;
      const cInfo = hasColor ? fmtGl(gl, colorFmt) : null;
      const dInfo = hasDepth ? fmtGl(gl, depthFmt) : null;

      const rt = {
        fbo: null,
        msaaFbo: null,
        msaaColor: null,
        msaaDepth: null,
        w,
        h,
        samples,
        has_color: hasColor,
        has_depth: hasDepth,
        color_fmt: colorFmt,
        depth_fmt: depthFmt,
        fmt: hasColor ? colorFmt : depthFmt,
        color: { glTex: null, w, h, fmt: colorFmt, levels: mipmaps ? mipLevels(w, h) : 1, rt: null },
        depth: { glTex: null, w, h, fmt: depthFmt, levels: 1, rt: null },
        view: 0n,
        dview: 0n,
        bad: false,
      };
      rt.color.rt = rt;
      rt.depth.rt = rt;

      // Every combination of the other formats is complete by the specification (OpenGL ES 3.0, 4.4.4). A float one is
      // asked once, since the question waits; it gets a batch of its own, so that its answer is this target's alone.
      const st = ctxState(gl);
      const rtKey = `${colorFmt}:${depthFmt}:${samples}`;
      const known = !isFloatFmt(colorFmt) || st.rtOk.has(rtKey);
      if (!known) closeBatch(gl);
      openBatch(dev);
      gl.activeTexture(gl.TEXTURE0);
      rt.fbo = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, rt.fbo);
      if (hasColor) {
        rt.color.glTex = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, rt.color.glTex);
        gl.texStorage2D(gl.TEXTURE_2D, rt.color.levels, cInfo.ifmt, w, h);
        gl.bindTexture(gl.TEXTURE_2D, null);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, rt.color.glTex, 0);
      } else {
        gl.drawBuffers([gl.NONE]);
        gl.readBuffer(gl.NONE);
      }
      if (hasDepth) {
        rt.depth.glTex = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, rt.depth.glTex);
        gl.texStorage2D(gl.TEXTURE_2D, 1, dInfo.ifmt, w, h);
        gl.bindTexture(gl.TEXTURE_2D, null);
        gl.framebufferTexture2D(gl.FRAMEBUFFER, depthAttachmentGl(gl, depthFmt), gl.TEXTURE_2D, rt.depth.glTex, 0);
      }
      let ok = known || gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE;
      if (samples > 1) {
        rt.msaaColor = gl.createRenderbuffer();
        gl.bindRenderbuffer(gl.RENDERBUFFER, rt.msaaColor);
        gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, cInfo.ifmt, w, h);
        rt.msaaFbo = gl.createFramebuffer();
        gl.bindFramebuffer(gl.FRAMEBUFFER, rt.msaaFbo);
        gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rt.msaaColor);
        if (hasDepth) {
          rt.msaaDepth = gl.createRenderbuffer();
          gl.bindRenderbuffer(gl.RENDERBUFFER, rt.msaaDepth);
          gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, dInfo.ifmt, w, h);
          gl.framebufferRenderbuffer(
            gl.FRAMEBUFFER,
            depthAttachmentGl(gl, depthFmt),
            gl.RENDERBUFFER,
            rt.msaaDepth
          );
        }
        ok = ok && (known || gl.checkFramebufferStatus(gl.FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE);
      }
      gl.bindRenderbuffer(gl.RENDERBUFFER, null);
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);

      let rc = sent(dev, errPtr, "render target", rt);
      if (rc === PION_GPU_OK && !known) {
        const e = endBatch(gl);
        if (e) rc = fail(errPtr, e.rc, e.msg);
      }
      if (rc === PION_GPU_OK && !ok) {
        setErr(errPtr, "render target configuration is not supported by this device");
        rc = E_UNSUPPORTED;
      }
      if (rc !== PION_GPU_OK) {
        freeObj(dev, K_RT, rt);
        return BigInt(rc);
      }

      st.rtOk.add(rtKey);
      openBatch(dev).made.add(rt);

      // Clear target to transparent black (depth 1).
      const clearMask =
        (hasColor ? gl.COLOR_BUFFER_BIT : 0) |
        (hasDepth ? (depthFmt === FMT_DEPTH24_STENCIL8 ? gl.DEPTH_BUFFER_BIT | gl.STENCIL_BUFFER_BIT : gl.DEPTH_BUFFER_BIT) : 0);
      gl.bindFramebuffer(gl.FRAMEBUFFER, rt.msaaFbo || rt.fbo);
      gl.disable(gl.SCISSOR_TEST);
      gl.colorMask(true, true, true, true);
      gl.depthMask(true);
      gl.clearColor(0, 0, 0, 0);
      gl.clearDepth(1.0);
      gl.clear(clearMask);
      if (rt.msaaFbo) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, rt.fbo);
        gl.clear(clearMask);
      }
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);

      const handle = allocSlot(K_RT, rt, di);
      if (handle < 0n) {
        freeObj(dev, K_RT, rt);
        return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      }
      return handle;
    },

    pion_gpu_rt_new(devH, w, h, colorFmt, hasDepth, samples, errPtr) {
      if ((colorFmt | 0) === FMT_NONE) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "render target color format must be a color format");
      }
      return fns.pion_gpu_rt_new_ex(
        devH,
        w,
        h,
        colorFmt,
        hasDepth ? FMT_DEPTH24_STENCIL8 : FMT_NONE,
        samples,
        0,
        errPtr
      );
    },

    pion_gpu_rt_texture(devH, rtH, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const ri = di >= 0 ? lookup(rtH, K_RT, di) : -1;
      if (ri < 0) return BigInt(E_INVALID_HANDLE);
      const rt = slots[ri].obj;
      if (!rt.color.glTex) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "a depth-only render target has no color texture");
      }
      if (rt.view !== 0n && lookup(rt.view, K_TEXTURE, di) >= 0) {
        return rt.view;
      }
      const h = allocSlot(K_TEXTURE, rt.color, di);
      if (h < 0n) return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      rt.view = h;
      return h;
    },

    pion_gpu_rt_depth_texture(devH, rtH, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const ri = di >= 0 ? lookup(rtH, K_RT, di) : -1;
      if (ri < 0) return BigInt(E_INVALID_HANDLE);
      const rt = slots[ri].obj;
      if (!rt.depth.glTex) {
        return fail64(
          errPtr,
          E_INVALID_ARGUMENT,
          "render target has no sampleable depth (no depth buffer, or multisampled depth this device cannot resolve)"
        );
      }
      if (rt.dview !== 0n && lookup(rt.dview, K_TEXTURE, di) >= 0) {
        return rt.dview;
      }
      const h = allocSlot(K_TEXTURE, rt.depth, di);
      if (h < 0n) return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      rt.dview = h;
      return h;
    },

    pion_gpu_rt_size(devH, rtH, outPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const ri = di >= 0 ? lookup(rtH, K_RT, di) : -1;
      if (ri < 0) return E_INVALID_HANDLE;
      const op = pNum(outPtr);
      if (op) {
        const rt = slots[ri].obj;
        sync();
        dv.setBigInt64(op, BigInt(rt.w), true);
        dv.setBigInt64(op + 8, BigInt(rt.h), true);
      }
      return PION_GPU_OK;
    },

    pion_gpu_rt_destroy(devH, rtH) {
      destroyObj(devH, rtH, K_RT);
    },

    pion_gpu_pipeline_new(devH, descPtr, lenBig, errPtr) {
      const dp = pNum(descPtr);
      const len = Number(lenBig);
      if (!dp || len <= 0 || len > MAX_DESC_BYTES) {
        return fail64(errPtr, E_INVALID_ARGUMENT, "malformed pipeline descriptor");
      }
      sync();
      const parsed = parsePipeline(u8.slice(dp, dp + len));
      if (parsed.rc !== PION_GPU_OK) {
        return fail64(errPtr, parsed.rc, parsed.msg);
      }
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return BigInt(E_INVALID_HANDLE);
      const dev = slots[di].obj;
      const mrc = checkPipelineMeta(dev, parsed.pd, errPtr);
      if (mrc !== PION_GPU_OK) return BigInt(mrc);

      const built = submitPipeline(dev, parsed.pd);
      if (built.rc !== PION_GPU_OK) return fail64(errPtr, built.rc, built.msg);
      if (finishPipeline(dev, built.pipe) !== PION_GPU_OK) return fail64(errPtr, built.pipe.rc, built.pipe.msg);

      const h = allocSlot(K_PIPELINE, built.pipe, di);
      if (h < 0n) {
        freeObj(dev, K_PIPELINE, built.pipe);
        return fail64(errPtr, E_OUT_OF_MEMORY, "too many live GPU objects");
      }
      return h;
    },

    pion_gpu_pipelines_new(devH, descsPtr, lenBig, outPtr, capBig, failedIndexPtr, errPtr) {
      return createPipelines(devH, descsPtr, lenBig, outPtr, capBig, failedIndexPtr, errPtr, true);
    },

    pion_gpu_pipelines_begin(devH, descsPtr, lenBig, outPtr, capBig, failedIndexPtr, errPtr) {
      return createPipelines(devH, descsPtr, lenBig, outPtr, capBig, failedIndexPtr, errPtr, false);
    },

    pion_gpu_pipeline_status(devH, pipeH, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const pi = di >= 0 ? lookup(pipeH, K_PIPELINE, di) : -1;
      if (pi < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const pipe = slots[pi].obj;
      if (!pipelineCompiled(dev.gl, pipe)) return 0;
      const rc = finishPipeline(dev, pipe);
      return rc === PION_GPU_OK ? 1 : fail(errPtr, rc, pipe.msg);
    },

    pion_gpu_device_idle(devH, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const gl = dev.gl;
      if (gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, "WebGL2 context lost");
      if (dev.late) return takeLate(dev, errPtr);
      if (dev.fence) {
        if (gl.getSyncParameter(dev.fence, gl.SYNC_STATUS) !== gl.SIGNALED) return 0;
        gl.deleteSync(dev.fence);
        dev.fence = null;
        if (!dev.dirty) {
          // (another device's batch is not through yet, and this device's was closed before it: `dev.late`)
          if (ctxState(gl).batch?.dev === dev) closeBatch(gl);
          const rc = takeLate(dev, errPtr);
          return rc === PION_GPU_OK ? 1 : rc;
        }
      }
      if (!dev.dirty) return 1;
      dev.fence = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
      gl.flush();
      dev.dirty = false;
      return dev.fence ? 0 : 1;
    },

    pion_gpu_pipeline_destroy(devH, pipeH) {
      destroyObj(devH, pipeH, K_PIPELINE);
    },

    pion_gpu_render_pass(devH, rtH, passPtr, lenBig, errPtr) {
      const pp = pNum(passPtr);
      const len = Number(lenBig);
      if (!pp || len <= 0 || len > MAX_DESC_BYTES) {
        return fail(errPtr, E_INVALID_ARGUMENT, "malformed render pass descriptor");
      }
      sync();
      const parsed = parsePass(u8.slice(pp, pp + len));
      if (parsed.rc !== PION_GPU_OK) {
        return fail(errPtr, parsed.rc, parsed.msg);
      }
      const { pass, raw } = parsed;

      const di = lookup(devH, K_DEVICE, -1);
      if (di < 0) return E_INVALID_HANDLE;
      const ri = lookup(rtH, K_RT, di);
      if (ri < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const rt = slots[ri].obj;

      // Resolve all draw handles up front.
      const resolved = new Array(raw.length);
      for (let i = 0; i < raw.length; i++) {
        const r = raw[i];
        const pi = lookup(r.pipe, K_PIPELINE, di);
        if (pi < 0) return E_INVALID_HANDLE;
        // (a draw may come before its pipeline was asked for: it waits here)
        if (finishPipeline(dev, slots[pi].obj) !== PION_GPU_OK) {
          return fail(errPtr, slots[pi].obj.rc, slots[pi].obj.msg);
        }
        const vbs = new Array(r.vb.length);
        for (let k = 0; k < r.vb.length; k++) {
          const vbi = lookup(r.vb[k], K_BUFFER, di);
          if (vbi < 0) return E_INVALID_HANDLE;
          vbs[k] = slots[vbi].obj;
        }
        let ib = null;
        if (r.ib !== 0n) {
          const ibi = lookup(r.ib, K_BUFFER, di);
          if (ibi < 0) return E_INVALID_HANDLE;
          ib = slots[ibi].obj;
        }
        const ubs = new Array(r.u_buf.length);
        for (let k = 0; k < r.u_buf.length; k++) {
          const ubi = lookup(r.u_buf[k], K_BUFFER, di);
          if (ubi < 0) return E_INVALID_HANDLE;
          ubs[k] = slots[ubi].obj;
        }
        const texs = new Array(r.t_tex.length);
        const samps = new Array(r.t_samp.length);
        for (let k = 0; k < r.t_tex.length; k++) {
          const ti = lookup(r.t_tex[k], K_TEXTURE, di);
          const si = lookup(r.t_samp[k], K_SAMPLER, di);
          if (ti < 0 || si < 0) return E_INVALID_HANDLE;
          texs[k] = slots[ti].obj;
          samps[k] = slots[si].obj;
        }
        if (vbs.some(isBad) || isBad(ib) || ubs.some(isBad) || texs.some(isBad)) {
          return fail(errPtr, E_OUT_OF_MEMORY, BAD_OBJECT);
        }
        resolved[i] = { pipe: slots[pi].obj, vbs, ib, ubs, texs, samps };
      }
      if (rt.bad) return fail(errPtr, E_OUT_OF_MEMORY, BAD_OBJECT);

      // Validate viewport.
      if (
        pass.vw <= 0 ||
        pass.vh <= 0 ||
        pass.vx < 0 ||
        pass.vy < 0 ||
        pass.vw > rt.w - pass.vx ||
        pass.vh > rt.h - pass.vy
      ) {
        return fail(errPtr, E_INVALID_ARGUMENT, "viewport must be non-empty and inside the target");
      }

      // Validate every draw before touching GL (a refused pass draws nothing).
      const draws = new Array(raw.length);
      for (let i = 0; i < raw.length; i++) {
        const r = raw[i];
        const o = resolved[i];
        const pipe = o.pipe;
        if (
          pipe.color_format !== rt.fmt ||
          Boolean(pipe.has_depth) !== rt.has_depth ||
          pipe.sample_count !== rt.samples
        ) {
          return fail(errPtr, E_INVALID_ARGUMENT, "pipeline color format, depth or sample count does not match the target");
        }
        if (r.vb.length !== pipe.n_streams) {
          return fail(errPtr, E_INVALID_ARGUMENT, "the draw's vertex buffers do not match the pipeline's vertex streams");
        }
        for (let k = 0; k < r.vb.length; k++) {
          if (o.vbs[k].usage !== BUF_VERTEX) {
            return fail(errPtr, E_INVALID_ARGUMENT, "vertex_buffer is not a Vertex buffer");
          }
        }
        if (r.count < 0 || r.first < 0) {
          return fail(errPtr, E_INVALID_ARGUMENT, "draw count and first must be >= 0");
        }
        if (r.instances < 0 || r.instances > MAX_INSTANCES) {
          return fail(errPtr, E_INVALID_ARGUMENT, "instance_count must be in 0..16777216");
        }
        let nverts = Number.MAX_SAFE_INTEGER;
        for (let k = 0; k < pipe.n_streams; k++) {
          if (!pipe.stream_used[k]) continue;
          const held = Math.floor(o.vbs[k].size / pipe.stream_stride[k]);
          if (pipe.stream_step[k] === STEP_VERTEX) {
            if (held < nverts) nverts = held;
          } else if (r.instances > held) {
            return fail(errPtr, E_INVALID_ARGUMENT, "instance range is outside an instance buffer");
          }
        }
        if (o.ib) {
          const isz = indexSize(o.ib.usage);
          if (isz === 0 || (isz === 4) !== (r.index_u32 !== 0)) {
            return fail(errPtr, E_INVALID_ARGUMENT, "index_buffer usage does not match index_is_u32");
          }
          const nidx = o.ib.size / isz;
          if (r.first + r.count > nidx) {
            return fail(errPtr, E_INVALID_ARGUMENT, "index range is outside the index buffer");
          }
          if (r.count > 0 && o.ib.maxIndex >= nverts && maxIndexOf(o.ib.shadow, isz, r.first, r.count) >= nverts) {
            return fail(errPtr, E_INVALID_ARGUMENT, "an index points past the vertex buffer");
          }
        } else if (r.first + r.count > nverts) {
          return fail(errPtr, E_INVALID_ARGUMENT, "vertex range is outside the vertex buffer");
        }

        for (let k = 0; k < r.u_slot.length; k++) {
          if (!inRange(r.u_slot[k], 0, MAX_BINDING_SLOT)) {
            return fail(errPtr, E_INVALID_ARGUMENT, "uniform slot out of range");
          }
          if (o.ubs[k].usage !== BUF_UNIFORM) {
            return fail(errPtr, E_INVALID_ARGUMENT, "uniform binding is not a Uniform buffer");
          }
          for (let j = 0; j < k; j++) {
            if (r.u_slot[j] === r.u_slot[k]) {
              return fail(errPtr, E_INVALID_ARGUMENT, "duplicate uniform slot");
            }
          }
        }
        for (let u = 0; u < pipe.ub_slots.length; u++) {
          const slot = pipe.ub_slots[u];
          const found = r.u_slot.indexOf(slot);
          if (found < 0) {
            return fail(errPtr, E_INVALID_ARGUMENT, "a uniform slot of the pipeline is not bound");
          }
          if (o.ubs[found].size < pipe.ub_min[slot]) {
            return fail(errPtr, E_INVALID_ARGUMENT, "uniform buffer is smaller than the shader's block");
          }
        }

        for (let k = 0; k < r.t_slot.length; k++) {
          if (!inRange(r.t_slot[k], 0, MAX_BINDING_SLOT) || !inRange(r.s_slot[k], 0, MAX_BINDING_SLOT)) {
            return fail(errPtr, E_INVALID_ARGUMENT, "texture or sampler slot out of range");
          }
          for (let j = 0; j < k; j++) {
            if (r.t_slot[j] === r.t_slot[k]) {
              return fail(errPtr, E_INVALID_ARGUMENT, "duplicate texture slot");
            }
            if (r.s_slot[j] === r.s_slot[k] && o.samps[j] !== o.samps[k]) {
              return fail(errPtr, E_INVALID_ARGUMENT, "one sampler slot bound to two samplers");
            }
          }
          if (o.texs[k] === rt.color || o.texs[k] === rt.depth) {
            return fail(errPtr, E_INVALID_ARGUMENT, "the render target's own texture is bound");
          }
        }
        for (let t = 0; t < pipe.tb_tex.length; t++) {
          let ft = -1;
          let fs = -1;
          for (let k = 0; k < r.t_slot.length; k++) {
            if (r.t_slot[k] === pipe.tb_tex[t]) ft = k;
            if (r.s_slot[k] === pipe.tb_samp[t]) fs = k;
          }
          if (ft < 0 || fs < 0) {
            return fail(errPtr, E_INVALID_ARGUMENT, "a texture binding of the pipeline is not bound");
          }
          const tx = o.texs[ft];
          const sm = o.samps[fs];
          const nearest =
            sm.mag === FILTER_NEAREST &&
            (sm.min === FILTER_NEAREST || sm.min === FILTER_NEAREST_MIPMAP_NEAREST);
          if (sm.compare !== CMP_NONE && !isDepthFmt(tx.fmt)) {
            return fail(errPtr, E_INVALID_ARGUMENT, "a compare sampler can only sample a depth texture");
          }
          if (tx.fmt === FMT_RGBA32_FLOAT && !nearest) {
            return fail(errPtr, E_INVALID_ARGUMENT, "an Rgba32Float texture needs Nearest filters");
          }
          if (sm.compare === CMP_NONE && isDepthFmt(tx.fmt) && !nearest) {
            return fail(errPtr, E_INVALID_ARGUMENT, "a depth texture sampled without compare needs Nearest filters");
          }
        }

        let hasSc = false, sx = 0, sy = 0, sw = 0, sh = 0;
        if (r.has_sc) {
          if (r.sw < 0 || r.sh < 0) {
            return fail(errPtr, E_INVALID_ARGUMENT, "scissor width and height must be >= 0");
          }
          const x0 = r.sx < 0 ? 0 : r.sx;
          const y0 = r.sy < 0 ? 0 : r.sy;
          const x1 = Math.min(r.sx + r.sw, rt.w);
          const y1 = Math.min(r.sy + r.sh, rt.h);
          hasSc = true;
          sx = x0;
          sy = y0;
          sw = x1 > x0 ? x1 - x0 : 0;
          sh = y1 > y0 ? y1 - y0 : 0;
        }
        draws[i] = { r, o, hasSc, sx, sy, sw, sh };
      }

      // Execute pass on WebGL2.
      const gl = dev.gl;
      if (gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      openBatch(dev);
      gl.bindFramebuffer(gl.FRAMEBUFFER, rt.msaaFbo || rt.fbo);
      gl.disable(gl.DITHER);
      gl.disable(gl.SCISSOR_TEST);
      gl.colorMask(true, true, true, true);

      let clearMask = 0;
      if (pass.has_clear_color && rt.has_color) {
        gl.clearColor(pass.clear_color[0], pass.clear_color[1], pass.clear_color[2], pass.clear_color[3]);
        clearMask |= gl.COLOR_BUFFER_BIT;
      }
      if (pass.has_clear_depth && rt.has_depth) {
        gl.depthMask(true);
        gl.clearDepth(pass.clear_depth);
        clearMask |= gl.DEPTH_BUFFER_BIT;
      }
      if (clearMask) gl.clear(clearMask);

      gl.viewport(pass.vx, pass.vy, pass.vw, pass.vh);

      let cur = null;
      let maxTexUnit = 0;
      const boundUboSlots = new Set();

      for (let i = 0; i < draws.length; i++) {
        const { r, o, hasSc, sx, sy, sw, sh } = draws[i];
        if (r.count === 0 || r.instances === 0 || (hasSc && (sw === 0 || sh === 0))) {
          continue;
        }
        const p = o.pipe;
        if (p !== cur) {
          if (cur) {
            for (let a = 0; a < cur.attrs.length; a++) {
              gl.vertexAttribDivisor(cur.attrs[a].location, 0);
              gl.disableVertexAttribArray(cur.attrs[a].location);
            }
          }
          applyPipeline(gl, p);
          cur = p;
        }
        if (hasSc) {
          gl.enable(gl.SCISSOR_TEST);
          gl.scissor(sx, sy, sw, sh);
        } else {
          gl.disable(gl.SCISSOR_TEST);
        }

        for (let a = 0; a < p.attrs.length; a++) {
          const at = p.attrs[a];
          const stride = p.stream_stride[at.slot];
          gl.bindBuffer(gl.ARRAY_BUFFER, o.vbs[at.slot].glBuf);
          gl.enableVertexAttribArray(at.location);
          if (at.format === VF_UINT32) {
            gl.vertexAttribIPointer(at.location, 1, gl.UNSIGNED_INT, stride, at.offset);
          } else {
            gl.vertexAttribPointer(at.location, at.format + 1, gl.FLOAT, false, stride, at.offset);
          }
          gl.vertexAttribDivisor(at.location, p.stream_step[at.slot] === STEP_INSTANCE ? 1 : 0);
        }

        for (let u = 0; u < r.u_slot.length; u++) {
          gl.bindBufferBase(gl.UNIFORM_BUFFER, r.u_slot[u], o.ubs[u].glBuf);
          boundUboSlots.add(r.u_slot[u]);
        }

        for (let t = 0; t < p.tb_tex.length; t++) {
          let glTex = null;
          let glSamp = null;
          for (let k = 0; k < r.t_slot.length; k++) {
            if (r.t_slot[k] === p.tb_tex[t]) glTex = o.texs[k].glTex;
            if (r.s_slot[k] === p.tb_samp[t]) glSamp = o.samps[k].glSamp;
          }
          gl.activeTexture(gl.TEXTURE0 + t);
          gl.bindTexture(gl.TEXTURE_2D, glTex);
          gl.bindSampler(t, glSamp);
        }
        if (p.tb_tex.length > maxTexUnit) maxTexUnit = p.tb_tex.length;

        if (o.ib) {
          const isz = r.index_u32 ? 4 : 2;
          gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, o.ib.glBuf);
          gl.drawElementsInstanced(
            p.mode,
            r.count,
            r.index_u32 ? gl.UNSIGNED_INT : gl.UNSIGNED_SHORT,
            r.first * isz,
            r.instances
          );
        } else {
          gl.drawArraysInstanced(p.mode, r.first, r.count, r.instances);
        }
      }

      if (cur) {
        for (let a = 0; a < cur.attrs.length; a++) {
          gl.vertexAttribDivisor(cur.attrs[a].location, 0);
          gl.disableVertexAttribArray(cur.attrs[a].location);
        }
      }
      gl.bindVertexArray(null);
      gl.useProgram(null);
      // Unbind textures, samplers, and UBOs to prevent WebGL2 feedback-loop errors on later passes.
      for (let t = 0; t < maxTexUnit; t++) {
        gl.activeTexture(gl.TEXTURE0 + t);
        gl.bindTexture(gl.TEXTURE_2D, null);
        gl.bindSampler(t, null);
      }
      for (const slot of boundUboSlots) {
        gl.bindBufferBase(gl.UNIFORM_BUFFER, slot, null);
      }
      gl.disable(gl.SCISSOR_TEST);
      gl.disable(gl.POLYGON_OFFSET_FILL);

      if (rt.msaaFbo) {
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, rt.msaaFbo);
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, rt.fbo);
        gl.blitFramebuffer(0, 0, rt.w, rt.h, 0, 0, rt.w, rt.h, gl.COLOR_BUFFER_BIT, gl.NEAREST);
        if (rt.depth.glTex) {
          const dMask =
            rt.depth_fmt === FMT_DEPTH24_STENCIL8
              ? gl.DEPTH_BUFFER_BIT | gl.STENCIL_BUFFER_BIT
              : gl.DEPTH_BUFFER_BIT;
          gl.blitFramebuffer(0, 0, rt.w, rt.h, 0, 0, rt.w, rt.h, dMask, gl.NEAREST);
        }
      }

      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      return sent(dev, errPtr, "render pass");
    },

    pion_gpu_read_rgba8(devH, rtH, outPtr, capBig, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const ri = di >= 0 ? lookup(rtH, K_RT, di) : -1;
      if (ri < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const rt = slots[ri].obj;
      if (rt.color_fmt !== FMT_RGBA8_UNORM && rt.color_fmt !== FMT_RGBA8_UNORM_SRGB) {
        return fail(errPtr, E_UNSUPPORTED, "read_rgba8 needs an Rgba8Unorm or Rgba8UnormSrgb target");
      }
      const need = rt.w * rt.h * 4;
      const op = pNum(outPtr);
      sync();
      if (rt.bad) return fail(errPtr, E_OUT_OF_MEMORY, BAD_OBJECT);
      if (!op || op < 0 || Number(capBig) < need || op + need > u8.length) {
        return fail(errPtr, E_INVALID_ARGUMENT, "output buffer is smaller than w * h * 4");
      }
      const gl = dev.gl;
      if (gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      openBatch(dev);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, rt.fbo);
      gl.readBuffer(gl.COLOR_ATTACHMENT0);
      gl.pixelStorei(gl.PACK_ALIGNMENT, 4);
      try {
        // Row 0 of the framebuffer is the top of the image (vertex shader negates gl_Position.y).
        // WebGL2 dstOffset overload reads directly into wasm linear memory without temporary copies.
        gl.readPixels(0, 0, rt.w, rt.h, gl.RGBA, gl.UNSIGNED_BYTE, u8, op);
      } catch (e) {
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
        return fail(errPtr, E_OUT_OF_MEMORY, String(e && e.message ? e.message : e));
      }
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
      return lateStatus(dev, errPtr, "glReadPixels");
    },

    pion_gpu_read_rgba16f(devH, rtH, outPtr, capBig, errPtr) {
      const di = lookup(devH, K_DEVICE, -1);
      const ri = di >= 0 ? lookup(rtH, K_RT, di) : -1;
      if (ri < 0) return E_INVALID_HANDLE;
      const dev = slots[di].obj;
      const rt = slots[ri].obj;
      if (rt.color_fmt !== FMT_RGBA16_FLOAT) {
        return fail(errPtr, E_UNSUPPORTED, "read_rgba16f needs an Rgba16Float target");
      }
      const need = rt.w * rt.h * 8;
      const op = pNum(outPtr);
      sync();
      if (rt.bad) return fail(errPtr, E_OUT_OF_MEMORY, BAD_OBJECT);
      if (!op || op < 0 || Number(capBig) < need || op + need > u8.length) {
        return fail(errPtr, E_INVALID_ARGUMENT, "output buffer is smaller than w * h * 8");
      }
      const gl = dev.gl;
      if (gl.isContextLost()) return fail(errPtr, E_DEVICE_LOST, "WebGL2 context lost");

      const nElems = rt.w * rt.h * 4;
      openBatch(dev);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, rt.fbo);
      gl.readBuffer(gl.COLOR_ATTACHMENT0);
      gl.pixelStorei(gl.PACK_ALIGNMENT, 4);
      const implType = gl.getParameter(gl.IMPLEMENTATION_COLOR_READ_TYPE);
      if (implType === gl.HALF_FLOAT || !dev.extCBF) {
        let tmp16;
        try {
          tmp16 = new Uint16Array(nElems);
          gl.readPixels(0, 0, rt.w, rt.h, gl.RGBA, gl.HALF_FLOAT, tmp16);
        } catch (e) {
          gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
          return fail(errPtr, E_OUT_OF_MEMORY, String(e && e.message ? e.message : e));
        }
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
        const rc = lateStatus(dev, errPtr, "glReadPixels");
        if (rc === PION_GPU_OK) {
          sync();
          u8.set(new Uint8Array(tmp16.buffer, tmp16.byteOffset, tmp16.byteLength), op);
        }
        return rc;
      }

      let tmp;
      try {
        tmp = new Float32Array(nElems);
        gl.readPixels(0, 0, rt.w, rt.h, gl.RGBA, gl.FLOAT, tmp);
      } catch (e) {
        gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
        return fail(errPtr, E_OUT_OF_MEMORY, String(e && e.message ? e.message : e));
      }
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
      const rc = lateStatus(dev, errPtr, "glReadPixels");
      if (rc === PION_GPU_OK) {
        sync();
        for (let i = 0; i < nElems; i++) {
          const h16 = f32ToF16(tmp[i]);
          u8[op + i * 2] = h16 & 0xff;
          u8[op + i * 2 + 1] = (h16 >>> 8) & 0xff;
        }
      }
      return rc;
    },
  };

  Object.assign(rt.imports.pion_rt, fns);
  return {
    fns,
    dispose() {
      for (let i = 0; i < usedSlots; i++) {
        if (slots[i].kind === K_DEVICE) {
          fns.pion_gpu_device_close(makeHandle(i));
        }
      }
      if (sharedGl) {
        if (!sharedGl.isContextLost()) {
          const lose = sharedGl.getExtension("WEBGL_lose_context");
          if (lose) lose.loseContext();
        }
        sharedGl = null;
        sharedCaps = null;
        sharedExtCBF = false;
      }
      if (backendNamePtr !== 0n) {
        rt.freePtr(backendNamePtr);
        backendNamePtr = 0n;
      }
    },
  };
}
