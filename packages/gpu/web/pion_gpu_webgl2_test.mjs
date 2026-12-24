#!/usr/bin/env node
// What `pion_gpu_webgl2.mjs` asks WebGL2, and when: a query that waits for the shader compiler or for the GPU
// stops the page. Runs over a WebGL2 context that only records its calls.
//
//   node packages/gpu/web/pion_gpu_webgl2_test.mjs

import assert from "node:assert/strict";
import { attachGpuBridge } from "./pion_gpu_webgl2.mjs";

const COMPLETION = 0x91b1;
// Calls Chrome answers only after the GPU process ran everything sent before.
const WAITS = new Set(["getError", "getShaderParameter", "getProgramParameter", "getShaderInfoLog", "getProgramInfoLog",
  "checkFramebufferStatus", "readPixels", "getUniformLocation", "getUniformBlockIndex", "getActiveUniformBlockParameter"]);

function fakeGl({ parallel = true } = {}) {
  const s = { calls: [], live: new Set(), compiled: false, broken: null, lost: false, signaled: false, error: 0, refuse: null, fences: 0, passed: 0 };
  const consts = new Map();
  const make = (kind) => () => { const o = { kind }; s.live.add(o); return o; };
  const drop = (o) => s.live.delete(o);
  const impl = {
    getExtension: (n) => (n === "KHR_parallel_shader_compile" ? (parallel ? { COMPLETION_STATUS_KHR: COMPLETION } : null) : {}),
    isContextLost: () => s.lost,
    getError: () => { const e = s.error; s.error = 0; return e; },
    getParameter: () => 4096,
    getInternalformatParameter: () => [4],
    checkFramebufferStatus: () => gl.FRAMEBUFFER_COMPLETE,
    createShader: (kind) => { const o = { kind: "shader", type: kind }; s.live.add(o); return o; },
    createProgram: make("program"), createVertexArray: make("vao"), createBuffer: make("buffer"),
    createTexture: make("texture"), createFramebuffer: make("fbo"), createRenderbuffer: make("rbo"),
    deleteShader: drop, deleteProgram: drop, deleteVertexArray: drop, deleteBuffer: drop, deleteTexture: drop,
    deleteFramebuffer: drop, deleteRenderbuffer: drop, deleteSync: drop,
    getShaderParameter: (sh) => !(s.broken && sh.type === s.broken),
    getProgramParameter: (_p, what) => (what === COMPLETION ? s.compiled : !s.broken),
    getShaderInfoLog: () => "nope", getProgramInfoLog: () => "no link",
    getUniformBlockIndex: () => 0, getActiveUniformBlockParameter: () => 16, getUniformLocation: () => ({}),
    // (`s.passed`: the fences up to here are passed; `s.signaled`: all are)
    fenceSync: () => { const o = { kind: "sync", n: ++s.fences }; s.live.add(o); return o; },
    getSyncParameter: (f) => (s.signaled || f.n <= s.passed ? gl.SIGNALED : gl.UNSIGNALED),
  };
  const gl = new Proxy({}, {
    get(_t, name) {
      if (typeof name !== "string") return undefined;
      if (name === "NO_ERROR") return 0;
      if (/^[A-Z][A-Z0-9_]*$/.test(name)) {
        if (!consts.has(name)) consts.set(name, 0x10000 + consts.size);
        return consts.get(name);
      }
      return (...args) => {
        if (s.refuse && s.refuse[0] === name) { s.error = s.refuse[1]; s.refuse = null; }
        s.calls.push(name === "getProgramParameter" && args[1] === COMPLETION ? "completion" : name);
        return impl[name] ? impl[name](...args) : undefined;
      };
    },
  });
  return { gl, s };
}

function open(o) {
  const memory = new WebAssembly.Memory({ initial: 32 });
  let top = 4096;
  const alloc = (n) => { const p = top; top += (n + 15) & ~15; return BigInt(p); };
  const u8 = () => new Uint8Array(memory.buffer);
  const dv = () => new DataView(memory.buffer);
  const put = (bytes) => { const p = alloc(bytes.length + 1); u8().set(bytes, Number(p)); return p; };
  const rt = {
    imports: { pion_rt: { pion_ptr_alloc: alloc } },
    mkCStr: (t) => put(new TextEncoder().encode(t + "\0")),
    freePtr() {},
  };
  const { gl, s } = fakeGl(o);
  // (`shared`: every device of the bridge is on the one context it keeps, as in a page)
  globalThis.OffscreenCanvas = class { getContext() { return gl; } };
  const { fns } = attachGpuBridge(rt, o?.shared ? { memory } : { memory, createContext: () => gl });
  const err = alloc(8);
  const takeErr = () => {
    const p = Number(dv().getBigInt64(Number(err), true));
    dv().setBigInt64(Number(err), 0n, true);
    if (!p) return "";
    const m = u8();
    let e = p;
    while (m[e]) e++;
    return new TextDecoder().decode(m.slice(p, e));
  };
  const dev = fns.pion_gpu_device_new(err);
  assert.ok(dev > 0n);
  s.calls.length = 0;
  return { gl, s, fns, dev, err, takeErr, put, alloc, dv };
}

// A serialized descriptor (`encode_pipeline` in src/gpu.pion): one vec2 attribute, one uniform block, one texture.
function desc() {
  const out = [];
  const i32 = (...vs) => vs.forEach((v) => out.push(v & 255, (v >> 8) & 255, (v >> 16) & 255, (v >> 24) & 255));
  const str = (t) => { const b = new TextEncoder().encode(t); i32(b.length); out.push(...b); };
  str("#version 300 es\nin vec2 p;\nvoid main() { gl_Position = vec4(p, 0.0, 1.0); }\n");
  str("#version 300 es\nprecision highp float;\nout vec4 o;\nvoid main() { o = vec4(1.0); }\n");
  str(""); str(""); str("");
  i32(1, 0); str("Block");
  i32(1, 0, 0); str("tex");
  i32(8, 1, 0, 1, 0); // stride, one attribute: location 0, Float32x2, offset 0
  i32(FMT_RGBA8, 0, 1); // color, depth, samples
  i32(...new Array(13).fill(0));
  return out;
}
const FMT_RGBA8 = 0;
const FMT_DEPTH24 = 4;

function batch(t, n, call) {
  const d = desc();
  const le = (v) => [v & 255, (v >> 8) & 255, (v >> 16) & 255, (v >> 24) & 255];
  const frame = le(n);
  for (let i = 0; i < n; i++) frame.push(...le(d.length), ...d);
  const p = t.put(Uint8Array.from(frame));
  const out = t.alloc(n * 8);
  const failed = t.alloc(4);
  const rc = t.fns[call](t.dev, p, BigInt(frame.length), out, BigInt(n), failed, t.err);
  const pipes = [];
  for (let i = 0; rc > 0 && i < n; i++) pipes.push(t.dv().getBigInt64(Number(out) + i * 8, true));
  return { rc, pipes, failed: t.dv().getInt32(Number(failed), true) };
}

// A pass that clears and, with `pipe`, draws one triangle.
function pass(t, dev, rt, { pipe, vb, ub, tex, samp } = {}) {
  const b = new DataView(new ArrayBuffer(512));
  let at = 0;
  const i32 = (...vs) => vs.forEach((v) => { b.setInt32(at, v, true); at += 4; });
  const f32 = (...vs) => vs.forEach((v) => { b.setFloat32(at, v, true); at += 4; });
  const i64 = (...vs) => vs.forEach((v) => { b.setBigInt64(at, v, true); at += 8; });
  i32(1); f32(0, 0, 0, 0); i32(0); f32(1); i32(0, 0, 8, 8, pipe ? 1 : 0);
  if (pipe) {
    i64(pipe, vb, 0n); i32(0, 3, 0);
    i32(1, 0); i64(ub);
    i32(1, 0, 0); i64(tex, samp);
    i32(0, 0, 0, 0, 0);
  }
  const p = t.put(new Uint8Array(b.buffer, 0, at));
  return t.fns.pion_gpu_render_pass(dev, rt, p, BigInt(at), t.err);
}

// What a small renderer has, each made anew on every call.
function kit(t, dev = t.dev) {
  const data = t.put(new Uint8Array(256));
  const ok = (h) => { assert.ok(h > 0n, t.takeErr()); return h; };
  return {
    vertex: () => ok(t.fns.pion_gpu_buffer_new(dev, 0, data, 64n, t.err)),
    uniform: () => ok(t.fns.pion_gpu_buffer_new(dev, 3, data, 64n, t.err)),
    texture: () => ok(t.fns.pion_gpu_texture_new(dev, 4, 4, FMT_RGBA8, 0, data, 64n, t.err)),
    sampler: () => ok(t.fns.pion_gpu_sampler_new(dev, 0, 0, 0, 0, 0, t.err)),
    target: () => ok(t.fns.pion_gpu_rt_new_ex(dev, 8, 8, FMT_RGBA8, -1, 1, 0, t.err)),
    read: (rt) => t.fns.pion_gpu_read_rgba8(dev, rt, data, 256n, t.err),
  };
}
const E_OOM = -7;
const E_IO = -8;

const waits = (calls) => calls.filter((c) => WAITS.has(c));
const kinds = (s) => [...s.live].map((o) => o.kind).sort();
const tests = {
  "begin sends every compile and link and asks nothing"() {
    const t = open();
    const b = batch(t, 5, "pion_gpu_pipelines_begin");
    assert.equal(b.rc, 5, t.takeErr());
    assert.equal(t.s.calls.filter((c) => c === "linkProgram").length, 5);
    assert.deepEqual(waits(t.s.calls), []);
    assert.equal(t.s.calls.at(-1), "flush");
  },
  "status only asks for the completion until it is there"() {
    const t = open();
    const { pipes } = batch(t, 3, "pion_gpu_pipelines_begin");
    t.s.calls.length = 0;
    for (const p of pipes) assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, p, t.err), 0);
    assert.deepEqual(t.s.calls.filter((c) => c !== "isContextLost"), ["completion", "completion", "completion"]);
    t.s.compiled = true;
    for (const p of pipes) assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, p, t.err), 1);
    assert.ok(!t.s.calls.includes("getError"));
    t.s.calls.length = 0;
    assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err), 1);
    assert.deepEqual(waits(t.s.calls), []);
    assert.deepEqual(kinds(t.s), ["program", "program", "program", "vao", "vao", "vao"]);
  },
  "without the extension the first ask gives the page a turn"() {
    const t = open({ parallel: false });
    const { pipes } = batch(t, 2, "pion_gpu_pipelines_begin");
    assert.deepEqual(waits(t.s.calls), []);
    assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err), 0);
    assert.deepEqual(waits(t.s.calls), []);
    assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err), 1);
  },
  "pipelines_new sends the whole batch before its first question"() {
    const t = open();
    const b = batch(t, 4, "pion_gpu_pipelines_new");
    assert.equal(b.rc, 4, t.takeErr());
    const last = t.s.calls.lastIndexOf("linkProgram");
    assert.deepEqual(waits(t.s.calls.slice(0, last)), []);
  },
  "a broken shader fails its pipeline, names it, and leaves nothing"() {
    const t = open();
    t.s.broken = t.gl.FRAGMENT_SHADER;
    const n = batch(t, 3, "pion_gpu_pipelines_new");
    assert.ok(n.rc < 0);
    assert.equal(n.failed, 0);
    assert.equal(t.takeErr(), "pipeline 0: fragment shader: nope");
    assert.deepEqual(kinds(t.s), []);
    const { pipes } = batch(t, 1, "pion_gpu_pipelines_begin");
    t.s.compiled = true;
    const rc = t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err);
    assert.equal(rc, n.rc);
    assert.equal(t.takeErr(), "fragment shader: nope");
    assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err), rc);
    t.fns.pion_gpu_pipeline_destroy(t.dev, pipes[0]);
    assert.deepEqual(kinds(t.s), []);
  },
  "destroyed, or its device closed, while it compiles: nothing is left"() {
    const t = open();
    const { pipes } = batch(t, 3, "pion_gpu_pipelines_begin");
    t.fns.pion_gpu_pipeline_destroy(t.dev, pipes[0]);
    assert.equal(t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err), -3, "a dead handle");
    t.fns.pion_gpu_device_close(t.dev);
    assert.deepEqual(kinds(t.s), []);
    assert.deepEqual(waits(t.s.calls), []);
  },
  "a context lost while it compiles is an error, not a wait"() {
    const t = open();
    const { pipes } = batch(t, 1, "pion_gpu_pipelines_begin");
    t.s.lost = true;
    assert.ok(t.fns.pion_gpu_pipeline_status(t.dev, pipes[0], t.err) < 0);
    assert.match(t.takeErr(), /context lost/);
    assert.ok(t.fns.pion_gpu_device_idle(t.dev, t.err) < 0);
  },
  "samplers and render targets, which come before a first draw, ask nothing"() {
    const t = open();
    const sampler = () => t.fns.pion_gpu_sampler_new(t.dev, 0, 0, 0, 0, 0, t.err);
    const target = () => t.fns.pion_gpu_rt_new_ex(t.dev, 8, 8, FMT_RGBA8, FMT_DEPTH24, 4, 0, t.err);
    assert.ok(target() > 0n, t.takeErr());
    assert.ok(sampler() > 0n, t.takeErr());
    assert.deepEqual(waits(t.s.calls), []);
  },
  "idle polls a fence and then reports an error of the commands before it"() {
    const t = open();
    assert.equal(t.fns.pion_gpu_device_idle(t.dev, t.err), 1, "nothing was sent");
    const data = t.put(new Uint8Array(16));
    const buf = () => t.fns.pion_gpu_buffer_new(t.dev, 0, data, 16n, t.err);
    assert.ok(buf() > 0n);
    assert.deepEqual(waits(t.s.calls), []);
    assert.equal(t.fns.pion_gpu_device_idle(t.dev, t.err), 0);
    assert.equal(t.fns.pion_gpu_device_idle(t.dev, t.err), 0);
    assert.deepEqual(waits(t.s.calls), []);
    t.s.signaled = true;
    assert.equal(t.fns.pion_gpu_device_idle(t.dev, t.err), 1);
    assert.ok(buf() > 0n);
    assert.equal(t.fns.pion_gpu_device_idle(t.dev, t.err), 0);
    t.s.error = t.gl.INVALID_OPERATION;
    assert.ok(t.fns.pion_gpu_device_idle(t.dev, t.err) < 0);
    assert.match(t.takeErr(), /GL error/);
    assert.ok(!kinds(t.s).includes("sync"));
  },
  "out of memory at an upload is told by the read back, and what was made then is refused from there on"() {
    for (const [what, call] of [["texture", "texStorage2D"], ["vertex", "bufferData"], ["target", "texStorage2D"]]) {
      const t = open();
      const k = kit(t);
      const [pipe] = batch(t, 1, "pion_gpu_pipelines_new").pipes;
      const good = { pipe, vb: k.vertex(), ub: k.uniform(), tex: k.texture(), samp: k.sampler() };
      const rt = k.target();
      assert.equal(pass(t, t.dev, rt, good), 0, t.takeErr());
      assert.equal(k.read(rt), 0);
      t.s.refuse = [call, t.gl.OUT_OF_MEMORY];
      const made = k[what]();
      const use = what === "target" ? [made, good] : [rt, { ...good, [what === "texture" ? "tex" : "vb"]: made }];
      t.s.calls.length = 0;
      assert.equal(pass(t, t.dev, ...use), 0, "nobody knows yet");
      assert.deepEqual(waits(t.s.calls), []);
      assert.equal(k.read(use[0]), E_OOM);
      assert.match(t.takeErr(), /^out of GPU memory in one of: .*render pass, glReadPixels$/);
      for (let i = 0; i < 3; i++) {
        t.s.calls.length = 0;
        assert.equal(pass(t, t.dev, ...use), E_OOM, `${what}: drawn with again`);
        assert.match(t.takeErr(), /ran out of memory/);
        assert.deepEqual(t.s.calls, [], "a refused pass draws nothing");
      }
      // What was there before is as good as it was, and so is what is made again.
      assert.equal(pass(t, t.dev, rt, good), 0, t.takeErr());
      assert.equal(k.read(rt), 0, t.takeErr());
      const again = k[what]();
      assert.equal(pass(t, t.dev, ...(what === "target" ? [again, good] : [rt, { ...good, [what === "texture" ? "tex" : "vb"]: again }])), 0);
      assert.equal(k.read(rt), 0, t.takeErr());
      t.fns.pion_gpu_device_close(t.dev);
      assert.deepEqual(kinds(t.s), []);
    }
  },
  "an error is its own device's: another one on the same context neither gets it nor hides it"() {
    const t = open({ shared: true });
    const other = t.fns.pion_gpu_device_new(t.err);
    const a = kit(t);
    const b = kit(t, other);
    const rtA = a.target();
    const rtB = b.target();
    assert.equal(a.read(rtA), 0);
    assert.equal(b.read(rtB), 0);
    for (const [e, rc, why] of [[t.gl.OUT_OF_MEMORY, E_OOM, /out of GPU memory in one of: texture upload/], [t.gl.INVALID_OPERATION, E_IO, /GL error .* in one of: texture upload/]]) {
      t.s.refuse = ["texStorage2D", e];
      a.texture();
      assert.equal(pass(t, other, rtB), 0, t.takeErr());
      assert.equal(b.read(rtB), 0, t.takeErr());
      t.s.signaled = true;
      while (t.fns.pion_gpu_device_idle(other, t.err) === 0);
      assert.equal(t.takeErr(), "");
      const got = a.read(rtA);
      assert.equal(got, rc);
      assert.match(t.takeErr(), why);
      assert.equal(a.read(rtA), 0, "told once");
      // A device opened, and one closed, in between.
      t.s.refuse = ["texStorage2D", e];
      a.texture();
      const third = t.fns.pion_gpu_device_new(t.err);
      const c = kit(t, third);
      assert.equal(c.read(c.target()), 0, t.takeErr());
      t.s.refuse = ["texStorage2D", e];
      c.texture();
      t.fns.pion_gpu_device_close(third);
      assert.ok(t.fns.pion_gpu_device_idle(t.dev, t.err) < 0);
      assert.match(t.takeErr(), why);
      assert.equal(b.read(rtB), 0, t.takeErr());
      assert.equal(a.read(rtA), 0, t.takeErr());
    }
  },
  "a device that waits is told in time while another one draws every frame, and is not made to wait for it"() {
    const t = open({ shared: true });
    const other = t.fns.pion_gpu_device_new(t.err);
    const b = kit(t, other);
    const rtB = b.target();
    const idle = (dev) => t.fns.pion_gpu_device_idle(dev, t.err);
    for (const error of [0, t.gl.OUT_OF_MEMORY]) {
      if (error) t.s.refuse = ["texStorage2D", error];
      kit(t).texture();
      assert.equal(idle(t.dev), 0);
      assert.equal(pass(t, other, rtB), 0, t.takeErr()); // (the change of turn settles A's own calls)
      if (!error) assert.equal(idle(t.dev), 0, "its own commands are not through yet");
      t.s.calls.length = 0;
      let said = 0;
      for (let frame = 0; frame < 5 && said === 0; frame++) {
        t.s.passed = t.s.fences;
        assert.equal(pass(t, other, rtB), 0, t.takeErr());
        said = idle(t.dev);
      }
      assert.equal(said, error ? E_OOM : 1, "told once its own fence is passed");
      assert.deepEqual(waits(t.s.calls), [], "nobody waited for B's commands");
      if (error) assert.match(t.takeErr(), /one of: texture upload$/);
      // B's commands of the last frame are still on their way, and B is told so.
      assert.equal(idle(other), 0);
      assert.equal(idle(other), 0);
      t.s.passed = t.s.fences;
      assert.equal(idle(other), 1);
      assert.equal(idle(t.dev), 1);
    }
    // Closing lets go of a fence nobody asks about any more.
    kit(t).texture();
    assert.equal(idle(t.dev), 0);
    const syncs = () => kinds(t.s).filter((k) => k === "sync").length;
    const before = syncs();
    t.fns.pion_gpu_device_close(t.dev);
    assert.equal(syncs(), before - 1);
  },
  "a float format refused at once is not blamed for what was sent before"() {
    const t = open();
    const k = kit(t);
    const FMT_RGBA16F = 3;
    const data = t.put(new Uint8Array(128));
    const float = (mips) => t.fns.pion_gpu_texture_new(t.dev, 4, 4, FMT_RGBA16F, mips, data, 128n, t.err);
    t.s.refuse = ["bufferData", t.gl.OUT_OF_MEMORY];
    k.vertex();
    assert.ok(t.fns.pion_gpu_rt_new_ex(t.dev, 8, 8, FMT_RGBA16F, -1, 1, 0, t.err) > 0n, t.takeErr());
    assert.equal(t.fns.pion_gpu_device_idle(t.dev, t.err), E_OOM);
    assert.match(t.takeErr(), /one of: glBufferData$/);
    t.s.refuse = ["generateMipmap", t.gl.INVALID_OPERATION];
    assert.ok(float(1) < 0n);
    assert.match(t.takeErr(), /mipmap generation is not supported/);
    assert.ok(float(1) > 0n, t.takeErr());
  },
};
let failed = 0;
for (const [name, run] of Object.entries(tests)) {
  try {
    run();
    console.log(`ok ${name}`);
  } catch (e) {
    failed++;
    console.error(`FAILED ${name}\n${e.stack}`);
  }
}
if (failed) process.exit(1);
