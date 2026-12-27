// The engine without a browser: in Node, on the bytes of a film.

import { readFile } from 'node:fs/promises';
import { Ffmpeg } from '../src/ffmpeg.js';

/** A file as a worker of a browser reads it. */
export class Film extends Blob {
  constructor(bytes) {
    super();
    this.bytes = bytes;
  }

  get size() {
    return this.bytes.length;
  }

  slice(from, to) {
    return new Film(this.bytes.subarray(from, to));
  }
}

export async function engineInNode() {
  globalThis.FileReaderSync = class {
    readAsArrayBuffer(film) {
      return film.bytes.slice().buffer;
    }
  };
  const { default: createCore } = await import('../dist/ffmpeg-core.mjs');
  const wasm = await readFile(new URL('../dist/ffmpeg-core.wasm', import.meta.url));
  const instantiateWasm = (imports, done) => void WebAssembly.instantiate(wasm, imports).then(({ instance, module }) => done(instance, module));
  return new Ffmpeg(await createCore({ instantiateWasm }));
}
