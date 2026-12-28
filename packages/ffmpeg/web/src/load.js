// Static loader for the Emscripten Wasm core, kept separate from `ffmpeg.js` so Node unit tests
// can import `ffmpeg.js` and `transcode.js` without building `dist/ffmpeg-core.mjs`.

import createCore from '../dist/ffmpeg-core.mjs';
import { Ffmpeg } from './ffmpeg.js';

// The generated loader retries a failed fetch with a synchronous request
// and can hand an HTTP error page to the Wasm compiler.
async function instantiate(url, imports, retry = true) {
  try {
    const response = await fetch(url);
    if (!response.ok) throw new Error(`ffmpeg-core.wasm fetch failed: HTTP ${response.status}`);
    if (WebAssembly.instantiateStreaming && response.headers.get('content-type')?.toLowerCase() === 'application/wasm') {
      return await WebAssembly.instantiateStreaming(response, imports);
    }
    // A server can send good bytes without the content type required for streaming.
    return WebAssembly.instantiate(await response.arrayBuffer(), imports);
  } catch (error) {
    // A broken connection can interrupt the fetch or the body. Firefox calls
    // the latter AbortError, which the worker would report as a cancelled job.
    if (!(error instanceof TypeError) && error.name !== 'AbortError') throw error;
    if (retry) return instantiate(url, imports, false);
    throw new Error(`ffmpeg-core.wasm fetch failed: ${error.message}`, { cause: error });
  }
}

export async function loadFfmpeg(options = {}) {
  if (options.instantiateWasm) return new Ffmpeg(await createCore(options));
  const own = new URL('../dist/ffmpeg-core.wasm', import.meta.url);
  const url = options.locateFile ? options.locateFile('ffmpeg-core.wasm', new URL('.', own).href) : own;
  const core = await new Promise((resolve, reject) => {
    createCore({
      ...options,
      instantiateWasm(imports, ready) {
        // Emscripten only accepts a success callback. Forward failures to the caller too.
        instantiate(url, imports).then(({ instance, module }) => ready(instance, module)).catch(reject);
      },
    }).then(resolve, reject);
  });
  return new Ffmpeg(core);
}
