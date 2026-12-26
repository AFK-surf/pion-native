// Speech denoising via xiph/rnnoise v0.1.1 standalone Wasm (lazy-loaded on first use).
// Streams audio in 30 s chunks across up to 2 Web Workers (bounded concurrency, O(1) memory)
// with reverse-2s warmup at t=0 and forward-2s warmup at chunk boundaries, writing directly
// to an OPFS-backed output (with MemoryOutput fallback) as a 48 kHz Int16 WAV File/Blob.

import { SOUND_RATE } from './edit.js';

export const RNNOISE_FRAME = 480; // 10 ms at 48 kHz
export const WARMUP_FRAMES = 200; // 2.0 s warmup overlap for seamless chunk stitching
export const CHUNK_FRAMES = 3000; // 30.0 s per streaming chunk (~5.76 MB Float32 / ch)
export const DEFAULT_WORKERS = 2; // 2 workers saturate stereo (L+R) while keeping V8 worker RSS under +150 MB on 1h+ files
const MIN_FRAMES_PER_WORKER = 200; // 2.0 s minimum per worker
const SAME_CHANNEL_EPS = 1e-5;
const IN_THREAD_BLOCK_FRAMES = 100;

/** True when `left` and `right` carry the same signal (within float rounding), so denoising one suffices. */
export function isIdenticalChannels(left, right) {
  if (!left || !right || left.length !== right.length) return false;
  for (let i = 0; i < left.length; i++) {
    if (Math.abs(left[i] - right[i]) > SAME_CHANNEL_EPS) return false;
  }
  return true;
}

/** Splits `totalSamples` into chunk descriptors `{ startSample, warmupFrames, keepFrames, keepSamples }`. */
export function planChunks(totalSamples, maxWorkers = DEFAULT_WORKERS) {
  if (totalSamples <= 0) return [];
  const totalFrames = Math.ceil(totalSamples / RNNOISE_FRAME);
  const workers = Math.max(1, Math.min(maxWorkers, Math.floor(totalFrames / MIN_FRAMES_PER_WORKER) || 1));
  const chunks = [];
  for (let w = 0; w < workers; w++) {
    const startFrame = Math.floor((w * totalFrames) / workers);
    const endFrame = Math.floor(((w + 1) * totalFrames) / workers);
    const keepFrames = endFrame - startFrame;
    if (keepFrames <= 0) continue;
    const warmupFrames = Math.min(startFrame, WARMUP_FRAMES);
    const startSample = (startFrame - warmupFrames) * RNNOISE_FRAME;
    const keepStartSample = startFrame * RNNOISE_FRAME;
    const keepSamples = Math.min(keepFrames * RNNOISE_FRAME, totalSamples - keepStartSample);
    chunks.push({ startSample, warmupFrames, keepFrames, keepSamples, keepStartSample });
  }
  return chunks;
}

/**
 * Prepends up to `maxWarmupFrames` (default 2.0 s) of reversed leading audio before `t = 0`
 * so the waveform is continuous across `t = 0` and RNNoise's GRU is warmed before sample 0.
 */
export function prependReverseWarmup(samples, keepSamples = samples.length, maxWarmupFrames = WARMUP_FRAMES) {
  const realLen = Math.min(samples.length, Math.max(0, keepSamples));
  if (realLen === 0) return { samples: samples.slice(), warmupFrames: 0 };
  const warmupFrames = Math.min(maxWarmupFrames, Math.ceil(realLen / RNNOISE_FRAME));
  const prefixLen = warmupFrames * RNNOISE_FRAME;
  const out = new Float32Array(prefixLen + samples.length);
  for (let i = 0; i < prefixLen; i++) {
    const idx = prefixLen - 1 - i;
    out[i] = idx < realLen ? samples[idx] : 0;
  }
  out.set(samples, prefixLen);
  return { samples: out, warmupFrames };
}

const WAV_MAX_U32 = 0xFFFFFFFF;

/** Builds a 44-byte standard PCM16 RIFF WAV header for `numChannels` x `numSamples` at `sampleRate`. */
export function makeWavHeader(numChannels, numSamples, sampleRate = SOUND_RATE) {
  const dataBytes = numSamples * numChannels * 2;
  // Standard 32-bit RIFF/data size fields overflow past ~6.2 h of 48 kHz stereo PCM16; write 0xFFFFFFFF so FFmpeg reads to EOF.
  const riffSize = 36 + dataBytes > WAV_MAX_U32 ? WAV_MAX_U32 : 36 + dataBytes;
  const dataSize = dataBytes > WAV_MAX_U32 ? WAV_MAX_U32 : dataBytes;
  const buf = new ArrayBuffer(44);
  const view = new DataView(buf);
  const str = (off, s) => {
    for (let i = 0; i < s.length; i++) view.setUint8(off + i, s.charCodeAt(i));
  };
  str(0, 'RIFF');
  view.setUint32(4, riffSize, true);
  str(8, 'WAVE');
  str(12, 'fmt ');
  view.setUint32(16, 16, true);
  view.setUint16(20, 1, true); // PCM
  view.setUint16(22, numChannels, true);
  view.setUint32(24, sampleRate, true);
  view.setUint32(28, sampleRate * numChannels * 2, true);
  view.setUint16(32, numChannels * 2, true);
  view.setUint16(34, 16, true);
  str(36, 'data');
  view.setUint32(40, dataSize, true);
  return new Uint8Array(buf);
}

let silence = null; // 1 MiB of zeros: a Blob shares the parts that are Blobs, and copies all others

/** Creates an O(1)-memory 48 kHz mono PCM16 WAV Blob of silence lasting `durationUs` microseconds. */
export function makeSilentWavBlob(durationUs, sampleRate = SOUND_RATE) {
  const numSamples = Math.max(1, Math.ceil((Math.max(0, durationUs) * sampleRate) / 1e6));
  const totalBytes = numSamples * 2;
  const parts = [makeWavHeader(1, numSamples, sampleRate)];
  silence ??= new Blob([new Uint8Array(1024 * 1024)]);
  for (let left = totalBytes; left > 0; left -= silence.size) {
    parts.push(left < silence.size ? silence.slice(0, left) : silence);
  }
  return new Blob(parts, { type: 'audio/wav' });
}

/** Interleaves 1 or 2 Int16Array channels (duplicating mono into stereo when `outChannels === 2`) into little-endian bytes. */
export function interleaveInt16(channels, numSamples, outChannels = channels.length) {
  const pcm = new Int16Array(numSamples * outChannels);
  if (outChannels === 1) {
    pcm.set(channels[0].subarray(0, numSamples));
  } else {
    const left = channels[0];
    const right = channels.length > 1 ? channels[1] : channels[0];
    for (let i = 0, j = 0; i < numSamples; i++, j += 2) {
      pcm[j] = left[i];
      pcm[j + 1] = right[i];
    }
  }
  return new Uint8Array(pcm.buffer, pcm.byteOffset, pcm.byteLength);
}

/** Encodes planar Int16Array channels at `sampleRate` into a standard PCM16 RIFF WAV Blob. */
export function encodeWavInt16(channels, sampleRate = SOUND_RATE) {
  const numChannels = channels.length;
  const numSamples = channels[0]?.length ?? 0;
  const header = makeWavHeader(numChannels, numSamples, sampleRate);
  const body = interleaveInt16(channels, numSamples, numChannels);
  return new Blob([header, body], { type: 'audio/wav' });
}

let cachedModulePromise = null;

async function loadWasmModule(wasmUrl) {
  cachedModulePromise ??= (async () => {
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
  try {
    return await cachedModulePromise;
  } catch (err) {
    cachedModulePromise = null;
    throw err;
  }
}

/** In-thread fallback when nested module Workers are unavailable. */
async function processInThread(wasmModule, samples, warmupFrames, keepFrames, keepSamples, onProgress) {
  const inst = await WebAssembly.instantiate(wasmModule, {
    env: { emscripten_notify_memory_growth: () => {} },
  });
  const e = inst.exports;
  const skipFrames = warmupFrames + 1;
  const totalFrames = skipFrames + keepFrames;
  const blockFrames = Math.min(IN_THREAD_BLOCK_FRAMES, Math.max(1, totalFrames));
  const st = e.rn_create();
  const ptr = e.malloc(blockFrames * RNNOISE_FRAME * 4);
  const out = new Int16Array(keepSamples);
  let outAt = 0;
  try {
    for (let f = 0; f < totalFrames; f += blockFrames) {
      const n = Math.min(blockFrames, totalFrames - f);
      const nSamples = n * RNNOISE_FRAME;
      const srcOff = f * RNNOISE_FRAME;
      const heap = new Float32Array(e.memory.buffer, ptr, nSamples);
      const avail = Math.max(0, Math.min(nSamples, samples.length - srcOff));
      if (avail > 0) heap.set(samples.subarray(srcOff, srcOff + avail));
      if (avail < nSamples) heap.fill(0, avail);
      e.rn_process_buf(st, ptr, n);
      const res = new Float32Array(e.memory.buffer, ptr, nSamples);
      const skipInBlock = Math.max(0, (skipFrames - f) * RNNOISE_FRAME);
      for (let i = skipInBlock; i < nSamples && outAt < keepSamples; i++) {
        const v = Math.round(res[i] * 32768);
        out[outAt++] = v < -32768 ? -32768 : v > 32767 ? 32767 : v;
      }
      if (outAt > 0 && outAt < keepSamples) onProgress?.(outAt);
    }
  } finally {
    e.free(ptr);
    e.rn_destroy(st);
  }
  return out;
}

/**
 * Reusable pool of RNNoise Wasm workers (falls back to in-thread execution if nested module workers are unavailable).
 * Each `process` transfers `samples.buffer` and returns a denoised Int16Array of length `keepSamples`.
 */
async function createDenoisePool(maxWorkers, signal) {
  const wasmUrl = new URL('../dist/rnnoise.wasm', import.meta.url).href;
  const wasmModule = await loadWasmModule(wasmUrl);
  signal?.throwIfAborted();

  const workers = [];
  const idle = [];
  const queue = [];
  const active = new Set();
  let nextId = 0;
  let closed = false;
  let workerAlive = false;

  const runInThread = (job) => {
    processInThread(wasmModule, job.samples, job.warmupFrames, job.keepFrames, job.keepSamples, job.onProgress)
      .then(job.resolve, job.reject);
  };

  const fallbackAllInThread = () => {
    for (const w of workers) {
      w.onmessage = null;
      w.onerror = null;
      w.terminate();
    }
    workers.length = 0;
    idle.length = 0;
    const pending = [...active, ...queue];
    active.clear();
    queue.length = 0;
    for (const job of pending) runInThread(job);
  };

  const canSpawn = typeof Worker === 'function';
  if (canSpawn) {
    for (let i = 0; i < maxWorkers; i++) {
      try {
        // Inline `new URL(...)` inside `new Worker(...)` so Vite/bundlers recognize it as a module worker instead of inlining a `data:` URL.
        const w = new Worker(new URL('./denoise-worker.js', import.meta.url), { type: 'module' });
        w.onerror = () => {
          if (!closed && !workerAlive) fallbackAllInThread();
        };
        workers.push(w);
        idle.push(w);
      } catch {
        break;
      }
    }
  }

  const pump = () => {
    while (!closed && idle.length > 0 && queue.length > 0) {
      const w = idle.pop();
      const job = queue.shift();
      const { id, samples, warmupFrames, keepFrames, keepSamples, onProgress, resolve, reject } = job;
      active.add(job);
      w.onmessage = (ev) => {
        workerAlive = true;
        if (ev.data.progress !== undefined) {
          onProgress?.(ev.data.progress);
          return;
        }
        w.onmessage = null;
        w.onerror = null;
        active.delete(job);
        if (!closed) {
          idle.push(w);
          pump();
        }
        if (ev.data.error) reject(new Error(ev.data.error));
        else resolve(ev.data.out);
      };
      w.onerror = (ev) => {
        w.onmessage = null;
        w.onerror = null;
        if (!closed && !workerAlive && samples.byteLength > 0) {
          fallbackAllInThread();
          return;
        }
        active.delete(job);
        reject(new Error(ev.message || 'denoise worker error'));
      };
      // Avoid transferring `samples.buffer` until a worker has responded once, so a 404/CSP worker startup error can fall back in-thread.
      const transfer = workerAlive ? [samples.buffer] : [];
      w.postMessage({ id, wasmUrl, wasmModule, samples, warmupFrames, keepFrames, keepSamples }, transfer);
    }
  };

  const close = () => {
    if (closed) return;
    closed = true;
    for (const w of workers) w.terminate();
    workers.length = 0;
    idle.length = 0;
    for (const job of active) job.reject(new Error('denoise pool closed'));
    active.clear();
    while (queue.length > 0) queue.shift().reject(new Error('denoise pool closed'));
  };

  return {
    process(samples, { warmupFrames, keepFrames, keepSamples, onProgress }) {
      if (closed) return Promise.reject(new Error('denoise pool closed'));
      if (workers.length === 0) {
        return processInThread(wasmModule, samples, warmupFrames, keepFrames, keepSamples, onProgress);
      }
      return new Promise((resolve, reject) => {
        queue.push({ id: ++nextId, samples, warmupFrames, keepFrames, keepSamples, onProgress, resolve, reject });
        pump();
      });
    },
    close,
  };
}

/**
 * Streams 48 kHz planar Float32 audio from `nextPiece()` through RNNoise v0.1.1 in bounded 30 s chunks
 * across up to 2 Web Workers, writing interleaved Int16 PCM directly into `output` (OPFS `PrivateOutput` or `MemoryOutput`).
 * Peak RAM stays O(1) regardless of file duration.
 */
export async function streamDenoise({
  nextPiece, numChannels, output, expectedSamples = 1, workers = DEFAULT_WORKERS, signal, onProgress, breathe,
}) {
  signal?.throwIfAborted();
  const chunkSamples = CHUNK_FRAMES * RNNOISE_FRAME;
  const warmupMaxSamples = WARMUP_FRAMES * RNNOISE_FRAME;
  const lookahead = RNNOISE_FRAME;
  const maxInFlight = numChannels === 2 ? 1 : Math.max(1, workers);

  const pool = await createDenoisePool(workers, signal);
  const onAbort = () => pool.close();
  signal?.addEventListener('abort', onAbort, { once: true });

  const ready = new Map(); // chunkIndex -> { bytes: Uint8Array, samples: number }
  const inFlight = new Set();
  const inFlightSamples = new Map(); // chunkIndex -> completed samples so far
  let nextWrite = 0;
  let writePos = 44;
  let writtenSamples = 0;
  let totalSamples = 0;
  let chunkIndex = 0;
  let firstError = null;
  let lastReported = 0;

  const reportProgress = () => {
    if (!onProgress) return;
    let activeSamples = 0;
    for (const s of inFlightSamples.values()) activeSamples += s;
    const p = Math.min(0.99, (writtenSamples + activeSamples) / Math.max(1, expectedSamples));
    if (p > lastReported) {
      lastReported = p;
      onProgress(p);
    }
  };

  const drain = () => {
    while (ready.has(nextWrite)) {
      const { bytes, samples } = ready.get(nextWrite);
      ready.delete(nextWrite);
      inFlightSamples.delete(nextWrite);
      output.write(bytes, writePos);
      writePos += bytes.length;
      writtenSamples += samples;
      nextWrite++;
      reportProgress();
    }
  };

  try {
    output.write(new Uint8Array(44), 0); // placeholder RIFF WAV header
    const bufCap = chunkSamples + lookahead + 8192;
    const buf = Array.from({ length: numChannels }, () => new Float32Array(bufCap));
    let carry = Array.from({ length: numChannels }, () => new Float32Array(0));
    let prevTail = Array.from({ length: numChannels }, () => new Float32Array(0));
    let eof = false;
    let told = performance.now();

    while (!eof) {
      signal?.throwIfAborted();
      if (firstError) throw firstError;

      // Wait for backpressure before filling the next chunk.
      while (inFlight.size >= maxInFlight || ready.size >= maxInFlight) {
        await Promise.race(inFlight);
        signal?.throwIfAborted();
        if (firstError) throw firstError;
        drain();
      }

      let filled = 0;
      if (carry[0].length > 0) {
        const take = Math.min(carry[0].length, bufCap);
        for (let c = 0; c < numChannels; c++) buf[c].set(carry[c].subarray(0, take), 0);
        filled = take;
        carry = take < carry[0].length
          ? carry.map((ch) => ch.slice(take))
          : Array.from({ length: numChannels }, () => new Float32Array(0));
      }

      while (filled < chunkSamples + lookahead) {
        const piece = nextPiece();
        if (piece === null) {
          eof = true;
          break;
        }
        const n = piece[0].length;
        const chIn = piece.length;
        if (filled + n > buf[0].length) {
          // Rare: an unusually large filtered audio chunk overflows bufCap; spill excess to carry.
          const fit = buf[0].length - filled;
          const spill = n - fit;
          for (let c = 0; c < numChannels; c++) {
            const src = piece[Math.min(c, chIn - 1)];
            buf[c].set(src.subarray(0, fit), filled);
            const nextCarry = new Float32Array(carry[c].length + spill);
            nextCarry.set(carry[c], 0);
            nextCarry.set(src.subarray(fit, n), carry[c].length);
            carry[c] = nextCarry;
          }
          filled += fit;
          break;
        }
        for (let c = 0; c < numChannels; c++) {
          buf[c].set(piece[Math.min(c, chIn - 1)], filled);
        }
        filled += n;
        if (breathe && performance.now() - told > 10) {
          await breathe();
          signal?.throwIfAborted();
          if (firstError) throw firstError;
          drain();
          told = performance.now();
        }
      }

      if (filled === 0) break;

      const isLast = eof && carry[0].length === 0;
      const keepSamples = isLast ? filled : Math.min(filled, chunkSamples);
      const sliceLen = Math.min(filled, keepSamples + lookahead);
      const keepFrames = Math.ceil(keepSamples / RNNOISE_FRAME);

      const inBufs = [];
      let warmupFrames = 0;
      if (chunkIndex === 0) {
        for (let c = 0; c < numChannels; c++) {
          const prep = prependReverseWarmup(buf[c].subarray(0, sliceLen), keepSamples, WARMUP_FRAMES);
          inBufs.push(prep.samples);
          warmupFrames = prep.warmupFrames;
        }
      } else {
        warmupFrames = Math.floor(prevTail[0].length / RNNOISE_FRAME);
        const prefixLen = warmupFrames * RNNOISE_FRAME;
        for (let c = 0; c < numChannels; c++) {
          const combined = new Float32Array(prefixLen + sliceLen);
          combined.set(prevTail[c].subarray(prevTail[c].length - prefixLen), 0);
          combined.set(buf[c].subarray(0, sliceLen), prefixLen);
          inBufs.push(combined);
        }
      }

      if (!isLast) {
        const tailStart = Math.max(0, keepSamples - warmupMaxSamples);
        for (let c = 0; c < numChannels; c++) prevTail[c] = buf[c].slice(tailStart, keepSamples);
        if (filled > keepSamples) {
          const extra = filled - keepSamples;
          for (let c = 0; c < numChannels; c++) {
            const nextCarry = new Float32Array(extra + carry[c].length);
            nextCarry.set(buf[c].subarray(keepSamples, filled), 0);
            nextCarry.set(carry[c], extra);
            carry[c] = nextCarry;
          }
        }
      }

      const idx = chunkIndex++;
      totalSamples += keepSamples;
      const dedup = numChannels === 2 && isIdenticalChannels(inBufs[0], inBufs[1]);
      const meta = { warmupFrames, keepFrames, keepSamples };

      const job = (async () => {
        let outs;
        if (dedup || numChannels === 1) {
          outs = [await pool.process(inBufs[0], {
            ...meta,
            onProgress: (s) => { inFlightSamples.set(idx, s); reportProgress(); },
          })];
        } else {
          const chDone = [0, 0];
          const onCh = (c) => (s) => {
            chDone[c] = s;
            inFlightSamples.set(idx, Math.floor((chDone[0] + chDone[1]) / 2));
            reportProgress();
          };
          outs = await Promise.all([
            pool.process(inBufs[0], { ...meta, onProgress: onCh(0) }),
            pool.process(inBufs[1], { ...meta, onProgress: onCh(1) }),
          ]);
        }
        inFlightSamples.set(idx, keepSamples);
        const bytes = interleaveInt16(outs, keepSamples, numChannels);
        ready.set(idx, { bytes, samples: keepSamples });
        drain();
      })().catch((err) => {
        firstError ??= err;
      });
      inFlight.add(job);
      job.finally(() => inFlight.delete(job));
    }

    await Promise.all(inFlight);
    signal?.throwIfAborted();
    if (firstError) throw firstError;
    drain();

    output.write(makeWavHeader(numChannels, totalSamples, SOUND_RATE), 0);
    onProgress?.(1);
    return { totalSamples, numChannels };
  } finally {
    signal?.removeEventListener('abort', onAbort);
    pool.close();
  }
}

/**
 * Denoises in-memory 48 kHz planar Float32Array `channels` (1 or 2 channels) using RNNoise v0.1.1 Wasm.
 * Uses reverse-2s warmup at t=0 and forward-2s warmup between chunks.
 */
export async function denoiseChannels(channels, { workers = DEFAULT_WORKERS, signal, onProgress } = {}) {
  signal?.throwIfAborted();
  const totalSamples = channels[0]?.length ?? 0;
  if (totalSamples === 0) return { channels: channels.map(() => new Int16Array(0)), monoDedup: false };

  const monoDedup = channels.length === 2 && isIdenticalChannels(channels[0], channels[1]);
  const workChannels = monoDedup ? [channels[0]] : channels.slice(0, 2);
  const chunks = planChunks(totalSamples, workers);
  const pool = await createDenoisePool(Math.min(workers, chunks.length * workChannels.length), signal);
  const onAbort = () => pool.close();
  signal?.addEventListener('abort', onAbort, { once: true });

  const outputs = workChannels.map(() => new Int16Array(totalSamples));
  let done = 0;
  const totalTasks = workChannels.length * chunks.length;

  try {
    const jobs = [];
    for (let ch = 0; ch < workChannels.length; ch++) {
      for (const chunk of chunks) {
        const sliceEnd = Math.min(totalSamples, chunk.startSample + (chunk.warmupFrames + chunk.keepFrames + 1) * RNNOISE_FRAME);
        const rawSlice = workChannels[ch].slice(chunk.startSample, sliceEnd);
        const prep = chunk.keepStartSample === 0
          ? prependReverseWarmup(rawSlice, chunk.keepSamples, WARMUP_FRAMES)
          : { samples: rawSlice, warmupFrames: chunk.warmupFrames };
        jobs.push(pool.process(prep.samples, {
          warmupFrames: prep.warmupFrames,
          keepFrames: chunk.keepFrames,
          keepSamples: chunk.keepSamples,
        }).then((out) => {
          outputs[ch].set(out, chunk.keepStartSample);
          done++;
          onProgress?.(done / totalTasks);
        }));
      }
    }
    try {
      await Promise.all(jobs);
    } catch (err) {
      signal?.throwIfAborted();
      throw err;
    }
    return { channels: monoDedup ? [outputs[0]] : outputs, monoDedup };
  } finally {
    signal?.removeEventListener('abort', onAbort);
    pool.close();
  }
}
