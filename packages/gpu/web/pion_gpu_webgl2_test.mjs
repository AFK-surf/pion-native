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
  const s = { calls: [], live: new Set(), compiled: false, broken: null, lost: false, signaled: false, error: 0 };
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
    fenceSync: make("sync"),
    getSyncParameter: () => (s.signaled ? gl.SIGNALED : gl.UNSIGNALED),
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
  const { fns } = attachGpuBridge(rt, { memory, createContext: () => gl });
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
  "samplers and known render targets, which a first draw makes, ask nothing"() {
    const t = open();
    const sampler = () => t.fns.pion_gpu_sampler_new(t.dev, 0, 0, 0, 0, 0, t.err);
    const target = () => t.fns.pion_gpu_rt_new_ex(t.dev, 8, 8, FMT_RGBA8, -1, 1, 0, t.err);
    assert.ok(target() > 0n, t.takeErr());
    t.s.calls.length = 0;
    assert.ok(sampler() > 0n, t.takeErr());
    assert.ok(target() > 0n, t.takeErr());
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
