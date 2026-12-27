// What comes, goes and moves over a video, in a real browser; see engine.test.mjs for what it needs. It has to be where `motionAt`
// says, by which a page shows it, to a tenth of a pixel. And from one frame to the next it may go neither further nor less far
// than that by half as much, or a slow way looks as if it went in steps. So most of this looks at pictures before any encoder.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, rename, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { frameStartUs } from '../src/edit.js';
import { motionAt, motionDurs, restOf } from '../src/motion.js';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 30 });
const S = 1e6;
const SIZE = { width: 640, height: 360, fpsNum: 30, fpsDen: 1 };
const [OFF, STEP_OFF] = [0.1, 0.05]; // pixels
const SECONDS = 4;
let dir, server, chrome, page;

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-motion-'));
  await Promise.all([
    ffmpeg('-f', 'lavfi', '-i', 'color=gray:s=64x36:r=30:d=8', '-c:v', 'ffv1', join(dir, 'still.mkv')), // (it is all painted over)
    ffmpeg('-f', 'lavfi', '-i', 'color=black:s=640x360:r=30:d=6', '-f', 'lavfi', '-i', 'sine=d=6', '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'aac', join(dir, 'black.mp4')),
  ]);
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] });
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
});

after(async () => {
  await chrome?.close();
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

/** An image of `pixels`, those as far as `margin` from its edges of one `colour` and the others transparent, or with `text` on it. */
function paint({ pixels: [w, h], colour = '#fff', margin = 0, text }) {
  const c = new OffscreenCanvas(w, h).getContext('2d');
  c.fillStyle = colour;
  c.font = `${0.7 * h}px sans-serif`;
  if (text) c.fillText(text, 0.1 * h, 0.75 * h);
  else c.fillRect(margin, margin, w - 2 * margin, h - 2 * margin);
  return c.canvas.transferToImageBitmap();
}

/**
 * What `look(planes, size, ...given)` says of each picture of `size` that a job gives in a worker with nothing but FFmpeg: each is
 * of `colour`, `[y, u, v]`, but for the `overlays` on it, whose `drawn` is what `paint` takes. A plane is `{ data, stride }`.
 */
const laid = (overlays, { size = SIZE, seconds = SECONDS, colour = [16, 128, 128] } = {}, look, ...given) => page.run(async (overlays, size, seconds, colour, paint, look, given) => {
  const code = `
    import { loadFfmpeg } from '${location.origin}/src/load.js';
    import { framesUntil } from '${location.origin}/src/edit.js';
    import { layOver } from '${location.origin}/src/transcode.js';
    onunhandledrejection = ({ reason }) => { throw new Error(reason.stack); };
    const [paint, look] = [${paint}, ${look}];
    onmessage = async ({ data: { blob, overlays, size, seconds, colour: [y, u, v], given } }) => {
      const ff = await loadFfmpeg();
      const { width, height, fpsNum, fpsDen } = size;
      const job = ff.openJob(blob, null, {
        parts: [{ startUs: 0, endUs: seconds * 1e6, speed: 1 }], joined: true, video: true, audio: false, decodeOutside: false, encodeOutside: true,
        width, height, fpsNum, fpsDen, videoBitRate: 0, audioBitRate: 0, audioFilters: '',
        videoFilters: ['setpts=PTS+600', 'fps=fps=' + fpsNum + '/' + fpsDen + ':start_time=0', 'scale=' + width + ':' + height, 'lutyuv=y=' + y + ':u=' + u + ':v=' + v].join(),
      });
      await layOver(job, overlays.map(({ drawn, ...overlay }) => ({ ...overlay, image: paint(drawn) })), { size, end: framesUntil(size, seconds * 1e6) });
      const out = [];
      for (;;) {
        const f = job.pull();
        if (f === false) break;
        if (f === null) job.step();
        else if (f.number !== out.length) throw new Error('frame ' + f.number + ' came as number ' + out.length);
        else out.push(look(f.planes.map(({ offset, stride }) => ({ data: ff.heap.subarray(offset), stride })), size, ...given));
      }
      job.close();
      postMessage(out);
    };`;
  const worker = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
  const done = new Promise((resolve, reject) => Object.assign(worker, { onmessage: ({ data }) => resolve(data), onerror: (event) => reject(new Error(event.message)) }));
  worker.postMessage({ blob: await (await fetch('/media/still.mkv')).blob(), overlays, size, seconds, colour, given });
  return done.finally(() => worker.terminate());
}, overlays, size, seconds, colour, String(paint), String(look), given);

/** The box that has as much light as there is on a black picture, spread as far: `{ light, x, y, width, height }`, null without any. */
const lightBox = ([{ data, stride }], { width, height }, black = 16, white = 235) => {
  const [across, down] = [new Float64Array(width), new Float64Array(height)];
  let light = 0;
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const more = data[y * stride + x] - black;
      if (more === 0) continue;
      light += more;
      across[x] += more;
      down[y] += more;
    }
  }
  if (light === 0) return null;
  const [[x, w], [y, h]] = [across, down].map((all) => {
    const mean = all.reduce((sum, more, i) => sum + more * (i + 0.5), 0) / light;
    const long = Math.sqrt((12 * all.reduce((sum, more, i) => sum + more * (i + 0.5 - mean) ** 2, 0)) / light + 1);
    return [mean - long / 2, long];
  });
  return { light: light / (white - black), x, y, width: w, height: h };
};

/** A number for all that is in a picture. */
const sumOf = (planes, { width, height }) => {
  let sum = 2166136261;
  for (const [i, { data, stride }] of planes.entries()) {
    const half = i > 0 ? 2 : 1;
    for (let y = 0; y < height / half; y++) for (let at = y * stride; at < y * stride + width / half; at++) sum = Math.imul(sum ^ data[at], 16777619);
  }
  return sum >>> 0;
};

const inShares = ([x, y, width, height], size = SIZE) => ({ x: x / size.width, y: y / size.height, width: width / size.width, height: height / size.height });
const timesOf = (size, seconds = SECONDS) => Array.from({ length: Math.round((seconds * size.fpsNum) / size.fpsDen) }, (_, number) => frameStartUs(size, number));

/** Holds the `boxes` that were found in the frames at `times` against what `motionAt` says; answers how many there were to compare. */
function isWhere(what, overlay, size, times, boxes, { most = OFF, mostOfStep = STEP_OFF, least = 0.2, mostLight = 0.02 } = {}) {
  let [worst, worstStep, n] = [0, 0, 0];
  let last = null;
  for (const [i, us] of times.entries()) {
    const [is, wanted] = [boxes[i], motionAt(overlay, us, size)];
    if (!wanted.visible || wanted.opacity < 1 / 512) assert.equal(is, null, `${what}: something is there at ${us}`);
    if (!wanted.visible || wanted.opacity < least) {
      last = null;
      continue;
    }
    n++;
    const off = Object.fromEntries(['x', 'y', 'width', 'height'].map((key) => [key, is[key] - wanted[key]]));
    for (const [key, value] of Object.entries(off)) {
      assert.ok(Math.abs(value) < most, `${what}, ${us}: ${key} is ${is[key].toFixed(3)} and not ${wanted[key].toFixed(3)}`);
      worst = Math.max(worst, Math.abs(value));
      if (last === null) continue;
      const step = Math.abs(value - last[key]);
      assert.ok(step < mostOfStep, `${what}, ${us}: ${key} went ${step.toFixed(3)} further or less far than it should`);
      worstStep = Math.max(worstStep, step);
    }
    const light = is.light / (wanted.opacity * wanted.width * wanted.height);
    assert.ok(Math.abs(light - 1) < mostLight, `${what}, ${us}: ${(100 * light).toFixed(1)}% of the light`);
    last = off;
  }
  if (process.env.LOOK) console.log(`${what}: ${n} frames, off by ${worst.toFixed(3)} pixels, a step by ${worstStep.toFixed(3)}`);
  return n;
}

const DRAWN = { pixels: [180, 90] };
const HERE = [101, 151, 180, 90];
const WAYS = {
  'up and down': { enter: { kind: 'slide' }, leave: { kind: 'slide' } },
  'pops': { enter: { kind: 'pop', durUs: 0.8 * S }, leave: { kind: 'pop', durUs: 0.8 * S } },
  'less than half a pixel a frame': { move: { ...inShares([133, 142, 180, 90]), easeUs: 1.4 * S } },
  'a little larger, slowly': { box: [101, 151, 160, 80], move: { ...inShares([95, 148, 180, 90]), easeUs: 1.4 * S } },
  'far away and small': { enter: { kind: 'slide' }, leave: { kind: 'pop' }, move: { ...inShares([431, 37, 91, 45]), easeUs: 0.7 * S } },
};

test('what comes, goes and moves is where the page shows it, with even steps', async () => {
  for (const [what, { box = HERE, ...motion }] of Object.entries(WAYS)) {
    for (const size of [SIZE, { ...SIZE, fpsNum: 24000, fpsDen: 1001 }]) {
      const overlay = { ...inShares(box), fromUs: 0.2 * S, untilUs: 3.7 * S, ...motion };
      const found = await laid([{ ...overlay, drawn: DRAWN }], { size }, lightBox);
      const n = isWhere(`${what} at ${(size.fpsNum / size.fpsDen).toFixed(2)}`, overlay, size, timesOf(size), found);
      assert.ok(n > 75, `${n} frames`);
    }
  }
});

test('while it rests it is the image as it always was, to the last bit', async () => {
  const words = { pixels: [180, 90], text: 'Rest', colour: '#fc3' };
  const [first, second] = [inShares(HERE), inShares([300, 40, 180, 90])];
  const [fromUs, untilUs] = [0.2 * S, 3.7 * S];
  const still = await laid([
    { ...first, fromUs, untilUs: 0.9 * S, drawn: words }, { ...second, fromUs: 0.9 * S, untilUs: 3.1 * S, drawn: words }, { ...first, fromUs: 3.1 * S, untilUs, drawn: words },
  ], {}, sumOf);
  const overlay = { ...first, fromUs, untilUs, enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...second, easeUs: 0.6 * S } };
  const moving = await laid([{ ...overlay, drawn: words }], {}, sumOf);
  const rest = restOf(overlay);
  let [same, other] = [0, 0];
  for (const [i, us] of timesOf(SIZE).entries()) {
    const isAt = us < fromUs || us >= untilUs || (us >= rest.fromUs && us < rest.untilUs);
    if (isAt) assert.equal(moving[i], still[i], `frame ${i}`);
    else if (moving[i] !== still[i]) other++;
    same += isAt ? 1 : 0;
  }
  assert.ok(same > 60 && other > 40, `${same} rest, ${other} do not`);
});

test('cut in two while it rests it stays as it is in every frame', async () => {
  const drawn = { pixels: [180, 90], text: 'Cut', colour: '#fc3' };
  const whole = { ...inShares(HERE), fromUs: 0.2 * S, untilUs: 3.7 * S, enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...inShares([301, 41, 120, 60]), easeUs: 0.6 * S } };
  const { enterUs, leaveUs, easeUs } = motionDurs(whole);
  const cutUs = 1.93 * S;
  const halves = [
    { ...whole, untilUs: cutUs, enter: { kind: 'pop', durUs: enterUs }, leave: null, move: { ...whole.move, easeUs, back: false } },
    { ...whole, fromUs: cutUs, enter: null, leave: { kind: 'slide', durUs: leaveUs }, move: { ...whole.move, easeUs, go: false } },
  ];
  assert.deepEqual(await laid(halves.map((half) => ({ ...half, drawn })), {}, sumOf), await laid([{ ...whole, drawn }], {}, sumOf));
});

test('what lies beyond the edges of the frame is cut off there, and changes nothing else', async () => {
  // The same on a frame that has 320 more pixels at the left and the right, and 180 above and below. (`slide` goes by its height.)
  const large = { ...SIZE, width: 2 * SIZE.width, height: 2 * SIZE.height };
  const at = (size, box) => inShares([box[0] + (size.width - SIZE.width) / 2, box[1] + (size.height - SIZE.height) / 2, box[2], box[3]], size);
  const beside = (size) => ({ ...at(size, [-211, -37, 300, 120]), fromUs: 0, untilUs: 2 * S, enter: { kind: 'pop' }, move: { ...at(size, [463, 287, 240, 96]), easeUs: 0.6 * S }, leave: { kind: 'pop' } });
  // Every pixel that is nearer to an edge than 8, and of the others some.
  const edges = (planes, { width, height }, left, top) => planes.map(({ data, stride }, p) => {
    const [half, out] = [p > 0 ? 2 : 1, []];
    const [w, h] = [(width - 2 * left) / half, (height - 2 * top) / half];
    for (let y = 0; y < h; y++) for (let x = 0; x < w; x += x < 8 || y < 8 || x >= w - 8 || y >= h - 8 ? 1 : 7) out.push(data[(y + top / half) * stride + x + left / half]);
    return out;
  });
  const drawn = { pixels: [300, 120], text: 'Edges', colour: '#fc3' };
  const [cut, whole] = [
    await laid([{ ...beside(SIZE), drawn }], { seconds: 2 }, edges, 0, 0),
    await laid([{ ...beside(large), drawn }], { seconds: 2, size: large }, edges, 320, 180),
  ];
  let [seen, off] = [0, 0];
  for (const [i, planes] of cut.entries()) {
    for (const [p, all] of planes.entries()) for (const [k, value] of all.entries()) [seen, off] = [seen + (value !== [16, 128, 128][p] ? 1 : 0), Math.max(off, Math.abs(value - whole[i][p][k]))];
  }
  assert.ok(seen > 5000 && off <= 1, `${off} off, ${seen} seen`); // (where it lies is a number of 24 bits, a little less exact far away)
});

test('what only fades is the image as it always was, as much of it as is said', async () => {
  const drawn = { pixels: [180, 90], text: 'Fades', colour: '#fc3' };
  const some = (planes) => planes.flatMap(({ data, stride }, p) => {
    const [half, out] = [p > 0 ? 2 : 1, []];
    for (let y = 150 / half; y < 242 / half; y++) for (let x = 100 / half; x < 284 / half; x += 3) out.push(data[y * stride + x]);
    return out;
  });
  const overlay = { ...inShares(HERE), fromUs: 0.2 * S, untilUs: 1.8 * S };
  const colour = [120, 100, 160];
  const [[below], still] = [await laid([], { seconds: 0.1, colour }, some), await laid([{ ...overlay, drawn }], { seconds: 2, colour }, some)];
  const fades = { ...overlay, enter: { kind: 'fade', durUs: 0.7 * S }, leave: { kind: 'fade', durUs: 0.5 * S } };
  const shares = new Set();
  for (const [i, frame] of (await laid([{ ...fades, drawn }], { seconds: 2, colour }, some)).entries()) {
    const { visible, opacity } = motionAt(fades, frameStartUs(SIZE, i), SIZE);
    if (!visible || opacity === 1) {
      assert.deepEqual(frame, still[i], `frame ${i}`);
      continue;
    }
    shares.add(opacity);
    const off = Math.max(...frame.map((value, k) => Math.abs(value - below[k] - (still[i][k] - below[k]) * opacity)));
    assert.ok(off < 1.5, `frame ${i}, ${opacity} of it: ${off} off`);
  }
  assert.ok(shares.size > 30, `${shares.size} shares`);
});

test('red words that move over white and over grey have no other colour at their edges', async () => {
  // Between red, which is (63, 102, 240) here, and what is below, all three go by the same share.
  const [red, seen] = [[63, 102, 240], []];
  for (const colour of [[235, 128, 128], [126, 128, 128], [16, 128, 128]]) {
    const overlay = { ...inShares([100, 100, 300, 80]), fromUs: 0, untilUs: 2 * S, enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...inShares([133, 111, 260, 70]), easeUs: 0.7 * S } };
    const worst = await laid([{ ...overlay, drawn: { pixels: [300, 80], text: 'Redwords', colour: '#f00' } }], { seconds: 2, colour }, (planes, { width, height }, red, below) => {
      const at = (p, x, y) => planes[p].data[y * planes[p].stride + x];
      let [beyond, tint, words] = [0, 0, 0];
      for (let y = 0; y < height; y += 2) {
        for (let x = 0; x < width; x += 2) {
          const four = [at(0, x, y), at(0, x + 1, y), at(0, x, y + 1), at(0, x + 1, y + 1)];
          const [low, high] = [Math.min(red[0], below[0]), Math.max(red[0], below[0])];
          beyond = Math.max(beyond, low - Math.min(...four), Math.max(...four) - high);
          const share = (at(2, x / 2, y / 2) - 128) / (red[2] - 128); // of red, by how red the four are
          const wanted = below[0] + (red[0] - below[0]) * share;
          tint = Math.max(tint, Math.abs(four.reduce((a, b) => a + b) / 4 - wanted), Math.abs(at(1, x / 2, y / 2) - 128 - (red[1] - 128) * share));
          if (share > 0.5) words++;
        }
      }
      return [beyond, tint, words];
    }, red, colour);
    seen.push([0, 1, 2].map((i) => Math.max(...worst.map((one) => one[i]))));
  }
  if (process.env.LOOK) console.log('beyond both colours, off the way between them, squares of words', seen);
  for (const [beyond, tint, words] of seen) assert.ok(beyond <= 1 && tint <= 3 && words > 500, `${beyond} beyond, ${tint} off, ${words} squares`);
});

/** Exports a film of `dir` with `overlays`, each with its image as `drawn`: what is said of it, and `boxes`, where the light of each picture is. */
async function exported(film, overlays, options = {}, prefer = {}) {
  const { data, ...said } = await page.run(async (film, overlays, options, prefer, paint) => {
    const draw = (0, eval)(`(${paint})`);
    const engine = new Engine({ prefer });
    const media = await engine.open(await (await fetch(`/media/${film}`)).blob());
    const { file, release, ...said } = await media.export({}, { ...options, overlays: overlays.map(({ drawn, ...overlay }) => ({ ...overlay, image: draw(drawn) })) });
    const data = await new Promise((resolve) => Object.assign(new FileReader(), { onload: ({ target }) => resolve(target.result.split(',')[1]) }).readAsDataURL(file));
    await release();
    await media.close();
    engine.close();
    return { ...said, data };
  }, film, overlays, options, prefer, String(paint));
  const path = join(dir, `out.${options.format ?? 'mp4'}`);
  await writeFile(path, Buffer.from(data, 'base64'));
  const { stdout } = await ffmpeg('-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
  const [{ width, height }, all] = [SIZE, []];
  // (what an encoder leaves around an edge is no light)
  for (let at = 0; at < stdout.length; at += (width * height * 3) / 2) all.push(stdout.subarray(at, at + width * height).map((v) => (v < 24 ? 16 : v)));
  return { ...said, path, boxes: all.map((data) => lightBox([{ data, stride: width }], SIZE)) };
}

test('it is there in every export, whoever encodes it, and also when only some of the pictures are made anew', async () => {
  const overlay = { ...inShares(HERE), fromUs: 1.5 * S, untilUs: 3.4 * S, enter: { kind: 'slide' }, leave: { kind: 'pop' }, move: { ...inShares([401, 57, 220, 110]), easeUs: 0.5 * S } };
  const overlays = [{ ...overlay, drawn: { pixels: [220, 110] } }];
  const how = { videoBitRate: 2e7 };
  const film = await exported('black.mp4', [], { ...how, copy: 'never' });
  await rename(film.path, join(dir, 'film.mp4'));
  const ways = { // options, whom to prefer, and who encodes then: nobody all of it where the rest is copied
    'the encoder of the browser': [{ ...how, copy: 'never' }, {}, 'browser'],
    'the encoder of FFmpeg': [{ ...how, copy: 'never' }, { decode: 'ffmpeg', encode: 'ffmpeg' }, 'ffmpeg'],
    'only what it touches': [how, {}, null],
    'a GIF': [{ format: 'gif', longSide: 640, fps: 12.5 }, {}, 'ffmpeg'],
  };
  for (const [what, [options, prefer, by]] of Object.entries(ways)) {
    const r = await exported('film.mp4', overlays, options, prefer);
    const size = { ...SIZE, ...(options.format ? { fpsNum: 25, fpsDen: 2 } : {}) };
    assert.equal(r.boxes.length, Math.round((6 * size.fpsNum) / size.fpsDen), what);
    assert.deepEqual([Boolean(r.patch), r.encodedBy], [by === null, by], what);
    const n = isWhere(what, overlay, size, timesOf(size, 6), r.boxes, { most: 0.4, mostOfStep: 0.6, least: 0.5, mostLight: 0.05 });
    assert.ok(n > (options.format ? 18 : 48), `${what}: ${n} frames`);
  }
});

test('captions of hours that fade and slide take no more room than those that do not', async () => {
  // Each is there for three frames, on some 25 others. All 1500 as they are drawn would be 200 MB, and nothing beside them needs 70.
  const captions = (more) => Array.from({ length: 1500 }, (_, i) => ({ x: 0, y: 0.6, width: 1, height: 0.15, fromUs: i * 4000, untilUs: i * 4000 + 100_000, drawn: { pixels: [640, 54], text: String(i) }, ...more }));
  for (const kind of [null, 'fade', 'slide']) {
    const { memoryBytes, boxes } = await exported('black.mp4', captions(kind && { enter: { kind, durUs: 34_000 }, leave: { kind, durUs: 34_000 } }), {}, { encode: 'ffmpeg', decode: 'ffmpeg' });
    if (process.env.LOOK) console.log(`${kind}: ${(memoryBytes / 1e6).toFixed(1)} MB`);
    assert.ok(memoryBytes < 90e6, `${kind}: ${(memoryBytes / 1e6).toFixed(1)} MB`);
    assert.deepEqual(boxes.flatMap((box, i) => (box === null ? [i] : [])), kind === null ? [] : [0]); // where the first one begins to come
  }
});
