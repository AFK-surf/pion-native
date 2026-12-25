// Times the engine on a file: `node bench/bench.mjs <video> [seconds] [browser|ffmpeg|both]`.
// Memory is the resident size of all of the browser's processes, over what they had before.

import { execFileSync } from 'node:child_process';
import { readFileSync } from 'node:fs';
import { cpus, loadavg } from 'node:os';
import { basename, dirname, resolve } from 'node:path';
import { promisify } from 'node:util';
import { brotliCompress, gzip } from 'node:zlib';
import { launch } from '../test/chrome.mjs';
import { serve } from '../serve.mjs';

const file = resolve(process.argv[2]);
const seconds = Number(process.argv[3] ?? 60);
const paths = !process.argv[4] || process.argv[4] === 'both' ? ['browser', 'ffmpeg'] : [process.argv[4]];
const wasm = readFileSync(new URL('../dist/ffmpeg-core.wasm', import.meta.url));
const out = (what, values) => console.log(`${what.padEnd(16)} ${JSON.stringify(values)}`);
const round = (n, digits = 1) => Number(n.toFixed(digits));

const server = await serve(0, { '/media/': dirname(file) });
const chrome = await launch();
/** MiB of each process of the browser, by its type. */
const memory = () => {
  const rows = execFileSync('ps', ['-axww', '-o', 'pid=,ppid=,rss=,command='], { maxBuffer: 1 << 26 }).toString().trim().split('\n')
    .map((l) => /^\s*(\d+)\s+(\d+)\s+(\d+)\s+(.*)$/.exec(l)).filter(Boolean);
  const mine = new Set([String(chrome.pid)]);
  for (let before = 0; before !== mine.size; ) {
    before = mine.size;
    for (const [, pid, parent] of rows) if (mine.has(parent)) mine.add(pid);
  }
  const sum = {};
  for (const [, pid, , rss, command] of rows) {
    if (!mine.has(pid)) continue;
    const type = /--type=([\w-]+)/.exec(command)?.[1] ?? 'main';
    sum[type] = (sum[type] ?? 0) + rss / 1024;
  }
  return { ...sum, all: Object.values(sum).reduce((a, b) => a + b, 0) };
};

try {
  const url = `http://localhost:${server.address().port}/test/engine.html`;
  const page = await chrome.page(url);
  await page.until(() => window.ready);
  out('machine', { cpu: cpus()[0].model, cores: cpus().length, load: round(loadavg()[0]), browser: await chrome.version() });
  const [gz, br] = await Promise.all([promisify(gzip)(wasm, { level: 9 }), promisify(brotliCompress)(wasm)]);
  out('wasm KiB', { raw: round(wasm.length / 1024), gzip: round(gz.length / 1024), brotli: round(br.length / 1024) });
  out('load ms', await page.run(async () => {
    const times = [];
    for (let i = 0; i < 5; i++) {
      const started = performance.now();
      const fresh = new Engine();
      await fresh.load();
      times.push(Math.round(performance.now() - started));
      fresh.close();
    }
    return times;
  }));
  for (const by of paths) {
    const before = memory();
    const peak = { ...before };
    const watch = setInterval(() => {
      for (const [type, mib] of Object.entries(memory())) peak[type] = Math.max(peak[type] ?? 0, mib);
    }, 500);
    const r = await page.run(async (name, seconds, by) => {
      const engine = new Engine({ prefer: by === 'ffmpeg' ? { decode: 'ffmpeg', encode: 'ffmpeg' } : {} });
      const blob = await (await fetch(`/media/${name}`)).blob();
      const time = async (work) => {
        const started = performance.now();
        const value = await work();
        return [Math.round(performance.now() - started), value];
      };
      const [openMs, media] = await time(() => engine.open(blob));
      const end = Math.min(seconds * 1e6, media.durationUs);
      const frames = [];
      for (let i = 0; i < 7; i++) frames.push((await time(() => media.frame((((i * 5) % 7) + 0.5) * (end / 7))))[0]);
      const [stripMs] = await time(() => media.thumbnails(Array.from({ length: 20 }, (_, i) => (i + 0.5) * (end / 20)), () => {}));
      const done = await media.export({ parts: [{ startUs: 0, endUs: end }], saturation: 1.2 });
      engine.close();
      return { openMs, frameMs: frames.sort((a, b) => a - b), stripOf20Ms: stripMs, ...done, file: undefined };
    }, basename(file), seconds, by);
    clearInterval(watch);
    out(by, {
      openMs: r.openMs, frameMs: r.frameMs, stripOf20Ms: r.stripOf20Ms, exportS: round(r.ms / 1000), ofS: r.lengthUs / 1e6, size: `${r.width}x${r.height}`,
      timesRealtime: round(r.lengthUs / 1000 / r.ms, 2), fileMiB: round(r.bytes / 2 ** 20), wasmMemoryMiB: r.memoryBytes / 2 ** 20,
      decodedBy: r.decodedBy, encodedBy: r.encodedBy, fellBack: r.fellBack,
      peakMiB: Object.fromEntries(Object.entries(peak).map(([type, mib]) => [type, Math.round(mib - (before[type] ?? 0))])),
    });
  }
} finally {
  await chrome.close();
  server.close();
}
