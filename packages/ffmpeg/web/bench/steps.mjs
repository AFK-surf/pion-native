// Whether an export got slower: `node bench/steps.mjs <another version of this directory, with its dist/> [rounds]`.
// Both versions export the same films in turns. Each has a browser of its own, since on a Mac the one of two pages that is not
// in front gets less of the processor; and one engine for all rounds, which compiles what a film needs in an export that does
// not count. What counts is the time that each picture spends in FFmpeg, in the quickest round: that hardly depends on what
// else the machine does. Ends with 1 where this version takes more than one and a half times as long. Needs Chrome, ffmpeg
// and ffprobe.

import { execFile } from 'node:child_process';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { loadavg, tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { serve } from '../serve.mjs';
import { launch } from '../test/chrome.mjs';

const MOST = 1.5;
const [before, rounds = 5] = [resolve(process.argv[2]), Number(process.argv[3] ?? 5) || 5];
const here = fileURLToPath(new URL('..', import.meta.url));
const dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-steps-'));
const ffmpeg = (...args) => promisify(execFile)('ffmpeg', ['-v', 'error', '-y', ...args]);
const source = ['-f', 'lavfi', '-i', 'testsrc2=s=1920x1080:r=25:d=1'];

// The pages and the faults of this version drive both.
const mounts = { '/media/': `${dir}/` };
for (const [name, root] of Object.entries({ before, now: here })) {
  Object.assign(mounts, { [`/${name}/src/`]: join(root, 'src'), [`/${name}/dist/`]: join(root, 'dist'), [`/${name}/test/`]: join(here, 'test') });
}
const server = await serve(0, mounts);
const chromes = [];
let slower = false;
try {
  const pages = {};
  for (const name of ['before', 'now']) {
    const chrome = await launch();
    chromes.push(chrome);
    pages[name] = await chrome.page(`http://localhost:${server.address().port}/${name}/test/engine.html`);
    await pages[name].until(() => window.ready);
    await pages[name].run(() => {
      const Real = Worker;
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      window.own = new Engine();
      own.exporter.start();
      window.Worker = Real;
    });
  }
  /** What an export of `film` took: milliseconds a picture, and the file itself where `keep`. */
  const once = (name, film, edit = {}, keep = false) => pages[name].run(async (film, edit, keep) => {
    const counted = () => new Promise((resolve) => {
      const { worker } = own.exporter;
      const hear = ({ data }) => {
        if (data.fault !== 'counts') return;
        worker.removeEventListener('message', hear);
        resolve(data.ffmpegMs);
      };
      worker.addEventListener('message', hear);
      worker.postMessage({ fault: 'counts' });
    });
    const media = await own.open(await (await fetch(`/media/${film}`)).blob());
    const was = await counted();
    const done = await media.export(edit, { copy: 'never' }); // or no picture is touched
    const ms = await counted() - was;
    const data = keep && await new Promise((resolve) => {
      const reader = Object.assign(new FileReader(), { onload: () => resolve(reader.result.slice(reader.result.indexOf(',') + 1)) });
      reader.readAsDataURL(done.file);
    });
    await done.release();
    media.close();
    return { ms: ms / 25, by: done.decodedBy, data };
  }, film, edit, keep);

  // No encoder of FFmpeg's own makes H.264, so the browser does.
  await ffmpeg(...source, '-c:v', 'mpeg4', '-q:v', '2', join(dir, 'source.mp4'));
  await writeFile(join(dir, 'h264.mp4'), Buffer.from((await once('now', 'source.mp4', {}, true)).data, 'base64'));
  const named = (name, matrix, full) => ffmpeg('-i', join(dir, 'h264.mp4'), '-c', 'copy', '-bsf:v', `h264_metadata=matrix_coefficients=${matrix}:video_full_range_flag=${full}`,
    '-colorspace', matrix === 5 ? 'bt470bg' : 'bt709', '-color_range', full ? 'pc' : 'tv', join(dir, name));
  await Promise.all([
    named('studio range, BT.709.mp4', 1, 0), named('studio range, BT.601.mp4', 5, 0),
    named('full range, BT.709.mp4', 1, 1), named('full range, BT.601.mp4', 5, 1),
    ffmpeg(...source, '-vf', 'format=yuv422p10le,setparams=color_primaries=bt2020:color_trc=arib-std-b67:colorspace=bt2020nc', '-c:v', 'prores_ks',
      '-color_primaries', 'bt2020', '-color_trc', 'arib-std-b67', '-colorspace', 'bt2020nc', join(dir, 'HDR, HLG.mov')),
    ffmpeg(...source, '-vf', 'format=yuv422p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc', '-c:v', 'prores_ks',
      '-color_primaries', 'bt2020', '-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', join(dir, 'HDR, PQ.mov')),
  ]);
  console.log(`milliseconds in FFmpeg for each picture of 1920x1080, the least of ${rounds} rounds; ${await chromes[0].version()}, load ${loadavg()[0].toFixed(1)}`);
  for (const film of ['studio range, BT.709.mp4', 'studio range, BT.601.mp4', 'full range, BT.709.mp4', 'full range, BT.601.mp4', 'HDR, HLG.mov', 'HDR, PQ.mov']) {
    const took = { before: [], now: [] };
    let by;
    for (const name of ['before', 'now']) await once(name, film);
    for (let i = 0; i < rounds; i++) for (const name of i % 2 === 0 ? ['before', 'now'] : ['now', 'before']) {
      const r = await once(name, film);
      took[name].push(r.ms);
      by = r.by;
    }
    const [was, is] = [Math.min(...took.before), Math.min(...took.now)];
    const bad = is > MOST * was;
    slower ||= bad;
    console.log(`${bad ? 'SLOWER' : 'ok    '} ${film.padEnd(26)} ${was.toFixed(2).padStart(8)} -> ${is.toFixed(2).padStart(8)}  x${(is / was).toFixed(2)}  decoded by ${by}`);
  }
} finally {
  for (const chrome of chromes) await chrome.close();
  server.close();
  await rm(dir, { recursive: true, force: true });
}
process.exitCode = slower ? 1 : 0;
