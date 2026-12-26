// Web Worker for RNNoise v0.1.1 standalone Wasm chunked denoising (48 kHz mono chunks).
// Reuses a single Wasm instance and fixed ~2 MB scratch buffer across chunks so hour-long files stay bounded in memory.

const FRAME = 480;
const BLOCK_FRAMES = 100; // 1.0 s per Wasm call (~192 KB Float32 scratch; reports progress every ~1 s)

let modPromise = null;
let cachedInst = null;
let cachedPtr = 0;

async function getModule(wasmUrl) {
  modPromise ??= (async () => {
    const resp = await fetch(wasmUrl);
    if (!resp.ok) throw new Error(`rnnoise.wasm fetch failed: ${resp.status}`);
    if (WebAssembly.compileStreaming) {
      try {
        return await WebAssembly.compileStreaming(resp.clone());
      } catch {
        // Fallback when server omits application/wasm MIME type.
      }
    }
    return WebAssembly.compile(await resp.arrayBuffer());
  })();
  return modPromise;
}

async function getInstance(wasmUrl, wasmModule) {
  if (cachedInst !== null) return cachedInst;
  const mod = wasmModule ?? (await getModule(wasmUrl));
  cachedInst = await WebAssembly.instantiate(mod, {
    env: { emscripten_notify_memory_growth: () => {} },
  });
  cachedPtr = cachedInst.exports.malloc(BLOCK_FRAMES * FRAME * 4);
  return cachedInst;
}

self.onmessage = async (ev) => {
  const { id, wasmUrl, wasmModule, samples, warmupFrames, keepFrames, keepSamples } = ev.data;
  try {
    const inst = await getInstance(wasmUrl, wasmModule);
    const e = inst.exports;
    // RNNoise overlap-add synthesis has a 1-frame (480-sample, 10 ms) algorithmic delay:
    // feed 1 extra flush frame and discard the first output frame (matching rnnoise_demo.c) so output stays sample-aligned.
    const skipFrames = warmupFrames + 1;
    const totalFrames = skipFrames + keepFrames;
    const st = e.rn_create();
    const out = new Int16Array(keepSamples);
    let outAt = 0;
    try {
      for (let f = 0; f < totalFrames; f += BLOCK_FRAMES) {
        const n = Math.min(BLOCK_FRAMES, totalFrames - f);
        const nSamples = n * FRAME;
        const srcOff = f * FRAME;
        const heap = new Float32Array(e.memory.buffer, cachedPtr, nSamples);
        const avail = Math.max(0, Math.min(nSamples, samples.length - srcOff));
        if (avail > 0) heap.set(samples.subarray(srcOff, srcOff + avail));
        if (avail < nSamples) heap.fill(0, avail);
        e.rn_process_buf(st, cachedPtr, n);
        const res = new Float32Array(e.memory.buffer, cachedPtr, nSamples);
        const skipInBlock = Math.max(0, (skipFrames - f) * FRAME);
        for (let i = skipInBlock; i < nSamples && outAt < keepSamples; i++) {
          const v = Math.round(res[i] * 32768);
          out[outAt++] = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
        }
        if (outAt > 0 && outAt < keepSamples) self.postMessage({ id, progress: outAt });
      }
    } finally {
      e.rn_destroy(st);
    }
    self.postMessage({ id, out }, [out.buffer]);
  } catch (err) {
    self.postMessage({ id, error: err?.message ?? String(err) });
  }
};
