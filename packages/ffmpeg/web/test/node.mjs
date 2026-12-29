// The engine without a browser: in Node, on the bytes of a film.

import assert from 'node:assert/strict';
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

/** An MP4 file whose track `track`, 0 for the pictures, has other edits than its one: each `[lengthMs, startMs]`, with null for the start of a gap. */
export function withEdits(bytes, edits, track = 0) {
  const file = Buffer.from(bytes);
  const at = file.lastIndexOf('moov') - 4;
  const index = Buffer.from(file.subarray(at, at + file.readUInt32BE(at)));
  let from = 0;
  for (let n = track; n >= 0; n--) from = index.indexOf('trak', from + 1);
  const box = (type) => index.indexOf(type, type === 'moov' || type === 'mvhd' ? 0 : from) - 4;
  const list = box('elst');
  assert.equal(index.readUInt32BE(list), 28);
  const shift = index.readUInt32BE(list + 20);
  const [movie, media] = ['mvhd', 'mdhd'].map((type) => index.readUInt32BE(box(type) + 20) / 1000); // units in a millisecond

  const entries = edits.map(([length, start]) => {
    const entry = Buffer.from(index.subarray(list + 16, list + 28));
    entry.writeUInt32BE(Math.round(length * movie), 0);
    entry.writeInt32BE(start === null ? -1 : Math.round(start * media) + shift, 4);
    return entry;
  });
  const duration = entries.reduce((sum, entry) => sum + entry.readUInt32BE(0), 0);
  for (const type of ['moov', 'trak', 'edts', 'elst']) {
    const pos = box(type);
    index.writeUInt32BE(index.readUInt32BE(pos) + 12 * (edits.length - 1), pos);
  }
  index.writeUInt32BE(duration, box('mvhd') + 24);
  index.writeUInt32BE(duration, box('tkhd') + 28);
  index.writeUInt32BE(edits.length, list + 12);
  // It has grown. Behind all else it moves no picture away from where it says.
  const isLast = at + index.length === file.length;
  if (!isLast) file.write('free', at + 4);
  return Buffer.concat([isLast ? file.subarray(0, at) : file, index.subarray(0, list + 16), ...entries, index.subarray(list + 28)]);
}

/** An MP4 file of `withEdits` whose first track has other contents in one of its tables: `make` gets those that it has. One that is missing is added. */
export function withTable(bytes, type, make) {
  const file = Buffer.from(bytes);
  const movie = file.lastIndexOf('moov');
  const box = (name) => file.indexOf(name, movie) - 4;
  const [tables, found] = [box('stbl'), box(type)];
  const last = tables + file.readUInt32BE(tables);
  const [at, end] = found > tables && found < last ? [found, found + file.readUInt32BE(found)] : [last, last];
  const table = Buffer.concat([Buffer.alloc(4), Buffer.from(type), make(file.subarray(at + 8, end))]);
  table.writeUInt32BE(table.length);
  for (const name of ['moov', 'trak', 'mdia', 'minf', 'stbl']) file.writeUInt32BE(file.readUInt32BE(box(name)) + table.length - (end - at), box(name));
  return Buffer.concat([file.subarray(0, at), table, file.subarray(end)]);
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
