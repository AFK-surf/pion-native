// Pictures in the picture that come, go and move, in a real browser; see engine.test.mjs for what it needs. Each has to be where
// `motionAt` says, to a tenth of a pixel, what is in it as well as its edges, and from one frame to the next it may go neither
// further nor less far than that by half as much: on the screen, by the graphics card and by FFmpeg, and in every export.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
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
const CANVAS = { width: 640, height: 360, fps: 30 };
const [OFF, STEP_OFF] = [0.1, 0.05]; // pixels
// One film for all: black, on which the others lie; then white, which shows its edges; black with a soft light, which shows what is in
// it; red (160, 40, 40), of which only the colours, half as many as pixels, make the most; and lines in all colours, which show the
// least change.
const [WHITE, LIGHT, RED, LINES] = [6, 8, 10, 12].map((from) => ({ startUs: from * S, endUs: (from + 2) * S }));
const SPOT = [250, 220]; // the middle of that light
let dir, server, chrome, page, withCard;

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-over-motion-'));
  const [x, y] = SPOT;
  // (in the numbers of the file: `color` turns a colour into them by BT.601, and since FFmpeg 9 `concat` would do so with one of BT.709)
  const still = (numbers) => ['-f', 'lavfi', '-i', `nullsrc=s=640x360:r=30:d=2,format=yuv420p,trim=end_frame=1,geq=${numbers},loop=59:1,setpts=N/30/TB`];
  await ffmpeg('-f', 'lavfi', '-i', 'color=black:s=640x360:r=30:d=6', '-f', 'lavfi', '-i', 'color=white:s=640x360:r=30:d=2',
    ...still(`lum='16+219*exp(-(pow(X+0.5-${x},2)+pow(Y+0.5-${y},2))/400)':cb=128:cr=128`), ...still('lum=72:cb=116:cr=181'), '-f', 'lavfi', '-i', 'testsrc2=s=640x360:r=30:d=2', '-f', 'lavfi', '-i', 'sine=d=14',
    '-filter_complex', '[0][1][2][3][4]concat=n=5,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709:range=tv',
    '-c:v', 'mpeg4', '-q:v', '2', '-g', '15', '-c:a', 'aac', join(dir, 'made.mp4'));
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] });
  page = await enginePage(chrome);
  await writeFile(join(dir, 'film.mp4'), Buffer.from(await page.run(async () => {
    const media = await engines.browser.open(await bytes('made.mp4'));
    const { file } = await media.export({}, { copy: 'never', videoBitRate: 1.2e7 });
    await media.close();
    return base64(file);
  }), 'base64'));
  await ffmpeg('-display_rotation', '-90', '-i', join(dir, 'film.mp4'), '-c', 'copy', join(dir, 'upright.mp4'));
});

after(async () => {
  await Promise.all([chrome?.close(), withCard?.then(({ chrome }) => chrome.close())]);
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

/** The box that has as much light as `pixels`, one of `each` bytes, spread as far: `{ light, x, y, width, height }`, null without any. */
function lightBox(pixels, width, height, each = 4) {
  const [across, down] = [new Float64Array(width), new Float64Array(height)];
  let light = 0;
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const more = pixels[each * (y * width + x)];
      if (more < 4) continue; // (the encoder that made the film leaves up to three steps in what is black)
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
  return { light: light / 255, x, y, width: w, height: h };
}

/** A page with an engine for each way, whose workers fail when they are told to (see faults.js), and `boxOf(picture)`, which closes that. */
async function enginePage(chrome) {
  const page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run((lightBox) => {
    const by = { browser: {}, ffmpeg: { decode: 'ffmpeg', encode: 'ffmpeg' }, filters: { draw: 'ffmpeg' }, card: { draw: 'card' } };
    const Real = Worker;
    window.Worker = class extends Real {
      constructor(url, options) {
        super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
      }
    };
    window.engines = Object.fromEntries(Object.entries(by).map(([name, prefer]) => [name, new Engine({ prefer })]));
    window.bytes = async (name) => (await fetch(`/media/${name}`)).blob();
    window.base64 = (blob) => new Promise((resolve) => Object.assign(new FileReader(), { onload: ({ target }) => resolve(target.result.split(',')[1]) }).readAsDataURL(blob));
    window.pixelsOf = (picture) => {
      const c = (window.canvas ??= new OffscreenCanvas(1, 1).getContext('2d', { willReadFrequently: true }));
      Object.assign(c.canvas, { width: picture.width ?? picture.displayWidth, height: picture.height ?? picture.displayHeight });
      c.drawImage(picture, 0, 0);
      picture.close();
      return c.getImageData(0, 0, c.canvas.width, c.canvas.height).data;
    };
    const found = (0, eval)(`(${lightBox})`);
    window.boxOf = (picture) => found(window.pixelsOf(picture), window.canvas.canvas.width, window.canvas.canvas.height);
    /** Of each corner of the light how much of 255 there is, in the row and in the column where it ends, and in the corner itself. */
    window.cornersOf = (picture) => {
      const pixels = window.pixelsOf(picture);
      const { width, height } = window.canvas.canvas;
      const [box, light] = [found(pixels, width, height), (x, y) => pixels[4 * (y * width + x)]];
      if (box === null) return [];
      const [x, y] = [box.x + box.width / 2, box.y + box.height / 2].map(Math.floor);
      const ends = (long, at) => [...Array(long).keys()].filter((i) => at(i) >= 4).filter((_, i, all) => i === 0 || i === all.length - 1);
      return ends(width, (i) => light(i, y)).flatMap((left) => ends(height, (i) => light(x, i)).map((top) => [light(x, top), light(left, y), light(left, top)]));
    };
    window.sumOf = (picture) => window.pixelsOf(picture).reduce((sum, value) => Math.imul(sum ^ value, 0x01000193), 0x811c9dc5);
  }, String(lightBox));
  return page;
}

/** That of a Chrome whose graphics card is the same everywhere. */
const pageOf = async (by) => {
  if (by !== 'card') return page;
  withCard ??= launch({ args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist'] }).then(async (chrome) => ({ chrome, page: await enginePage(chrome) }));
  return (await withCard).page;
};

const inShares = ([x, y, width, height]) => ({ x: x / SIZE.width, y: y / SIZE.height, width: width / SIZE.width, height: height / SIZE.height });
/** An edit of the black part with `over` on it from `atUs` on. */
const under = (over, more = {}) => ({ parts: [{ startUs: 0, endUs: 6 * S }], over: [].concat(over), ...more });
/** What a page asks `motionAt` for: `over` in the time of the edited video; and how bright it is in there. */
const asItem = ({ box, atUs, startUs, endUs, speed = 1, enter, leave, move, opacity }) => ({ ...box, fromUs: atUs, untilUs: atUs + (endUs - startUs) / speed, enter, leave, move, opacity, bright: startUs === RED.startUs ? 160 / 255 : 1 });

/** Where the light of the film is that fills `pose`, around its middle, which it is `zoom` times as large as it has to be for that and turned by `tilt`. */
function spotIn({ x, y, width, height }, { zoom = 1, tilt = 0 } = {}) {
  const [cos, sin] = [Math.cos, Math.sin].map((f) => f((tilt * Math.PI) / 180));
  const each = (Math.min(SIZE.width / (width * Math.abs(cos) + height * Math.abs(sin)), SIZE.height / (width * Math.abs(sin) + height * Math.abs(cos))) / zoom) * (tilt === 0 ? 1 : 0.995);
  const [across, down] = [(SPOT[0] - SIZE.width / 2) / each, (SPOT[1] - SIZE.height / 2) / each];
  return { x: x + width / 2 + cos * across - sin * down, y: y + height / 2 + cos * down + sin * across };
}

/** Where the light is in the single pictures of `edit`, or of one for each, at `numbers`, a frame of the edited video each. */
const stills = async (by, edit, numbers) => (await pageOf(by)).run(async (by, edits, times) => {
  const media = await engines[by].open(await bytes('film.mp4'));
  const out = [];
  for (const [i, us] of times.entries()) out.push(boxOf(await media.frame(us, { edit: edits[i % edits.length], maxWidth: 640, maxHeight: 360 })));
  await media.close();
  return out;
}, by, [].concat(edit), numbers.map((number) => frameStartUs(SIZE, number) + 10_000));

/** The same of `edit` when the `files` are joined, the first being file 1. */
const joinedStills = async (by, files, edit, numbers) => (await pageOf(by)).run(async (by, files, edit, times) => {
  const medias = await Promise.all(files.map(async (name) => engines[by].open(await bytes(name))));
  const reel = engines[by].join(Object.fromEntries(medias.map((media, i) => [i + 1, media])));
  const out = [];
  for (const us of times) out.push(boxOf(await reel.frame(us, { edit })));
  await reel.close();
  for (const media of medias) await media.close();
  return out;
}, by, files, edit, numbers.map((number) => frameStartUs(SIZE, number) + 10_000));

/** How far any colour of any pixel is apart in the single pictures of two edits, at `numbers`: the most of each. */
const apart = async (by, edit, other, numbers) => (await pageOf(by)).run(async (by, edits, times) => {
  const media = await engines[by].open(await bytes('film.mp4'));
  const out = [];
  for (const us of times) {
    const [a, b] = [await media.frame(us, { edit: edits[0] }), await media.frame(us, { edit: edits[1] })].map(pixelsOf);
    out.push(a.reduce((most, value, i) => Math.max(most, Math.abs(value - b[i])), 0));
  }
  await media.close();
  return out;
}, by, [edit, other], numbers.map((number) => frameStartUs(SIZE, number) + 10_000));

/** Exports `edit` of the film: what is said of it, and `boxes`, where the light of each picture is. */
async function exported(by, edit, options) {
  const { data, ...said } = await page.run(async (by, edit, options) => {
    const media = await engines[by].open(await bytes('film.mp4'));
    const { file, release, ...said } = await media.export(edit, options);
    const data = await base64(file);
    await release();
    await media.close();
    return { ...said, data };
  }, by, edit, options);
  const path = join(dir, `out.${options.format ?? 'mp4'}`);
  await writeFile(path, Buffer.from(data, 'base64'));
  const { stdout } = await ffmpeg('-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
  const [each, boxes] = [SIZE.width * SIZE.height, []];
  // (what an encoder leaves around an edge is no light)
  for (let at = 0; at < stdout.length; at += each * 1.5) boxes.push(lightBox(stdout.subarray(at, at + each).map((v) => (v < 24 ? 0 : Math.min(255, ((v - 16) * 255) / 219))), SIZE.width, SIZE.height, 1));
  return { ...said, boxes };
}

/** What `give(picture)` says of the pictures of `edit` as they are played, `[number, it]` of each; with a `fault` of the worker. */
const played = async (by, edit, give = 'boxOf', fault = null) => (await pageOf(by)).run(async (by, edit, give, fault) => {
  const engine = engines[by];
  const media = await engine.open(await bytes('film.mp4'));
  if (!engine.player.worker) engine.player.start();
  if (fault) engine.player.worker.postMessage(fault);
  const out = [];
  await media.play(edit, { onPicture: (picture, us) => out.push([Math.round((us * 30) / 1e6), window[give](picture)]) }).done;
  if (fault) engine.player.worker.postMessage({ ...fault, ms: 0 });
  await media.close();
  return out;
}, by, edit, give, fault);

/** The frames of `item` in which it does not rest, and some in which it does, in rows of at least two. */
function askedFrames(item) {
  const [{ fromUs, untilUs }, first, end] = [restOf(item), ...[item.fromUs, item.untilUs].map((us) => Math.ceil((us * SIZE.fpsNum) / S - 1e-6))];
  return Array.from({ length: end - first + 2 }, (_, i) => first - 1 + i).filter((n) => {
    const us = frameStartUs(SIZE, n);
    return us < fromUs + 0.07 * S || us > untilUs - 0.07 * S;
  });
}

/** Holds what was `found` in the frames `numbers`, `{ x, y }` and maybe more, against `wantedAt(us)`, null where there is nothing. */
function isWhere(what, numbers, found, wantedAt, { most = OFF, mostOfStep = STEP_OFF, mostLight = 0.02, size = SIZE } = {}) {
  let [worst, worstStep, n, last] = [0, 0, 0, null];
  for (const [i, number] of numbers.entries()) {
    const wanted = wantedAt(frameStartUs(size, number));
    if (wanted === null) {
      assert.equal(found[i] ?? null, null, `${what}, frame ${number}: there is something`);
      last = null;
      continue;
    }
    if (wanted === undefined) { // too little of it is seen
      last = null;
      continue;
    }
    n++;
    const off = Object.fromEntries(Object.keys(wanted).filter((key) => key !== 'light').map((key) => [key, found[i][key] - wanted[key]]));
    for (const [key, value] of Object.entries(off)) {
      assert.ok(Math.abs(value) < most, `${what}, frame ${number}: ${key} is ${found[i][key].toFixed(3)} and not ${wanted[key].toFixed(3)}`);
      worst = Math.max(worst, Math.abs(value));
      if (last === null || numbers[i - 1] !== number - 1) continue;
      const step = Math.abs(value - last[key]);
      assert.ok(step < mostOfStep, `${what}, frame ${number}: ${key} went ${step.toFixed(3)} further or less far than it should`);
      worstStep = Math.max(worstStep, step);
    }
    if (wanted.light) assert.ok(Math.abs(found[i].light / wanted.light - 1) < mostLight, `${what}, frame ${number}: ${((100 * found[i].light) / wanted.light).toFixed(1)}% of the light`);
    last = off;
  }
  if (process.env.LOOK) console.log(`${what}: ${n} frames, off by ${worst.toFixed(3)} pixels, a step by ${worstStep.toFixed(3)}`);
  return n;
}

/** The box of `item` for `isWhere`, by its edges, as far as they are in the frame. */
const edgesAt = (item, least = 0.2) => (us) => {
  const pose = motionAt(item, us, SIZE);
  if (!pose.visible || pose.opacity < 1 / 512) return null;
  const [x, y] = [Math.max(0, pose.x), Math.max(0, pose.y)];
  const [width, height] = [Math.min(SIZE.width, pose.x + pose.width) - x, Math.min(SIZE.height, pose.y + pose.height) - y];
  return pose.opacity < least ? undefined : { x, y, width, height, light: item.bright * pose.opacity * width * height };
};
/** And the middle of the light in it, from how that is `found`. */
const spotAt = (item, more) => (us) => {
  const pose = motionAt(item, us, SIZE);
  if (!pose.visible || pose.opacity < 1 / 512) return null;
  return pose.opacity < 0.2 ? undefined : spotIn(pose, more);
};
const middleOf = (box) => box && { x: box.x + box.width / 2, y: box.y + box.height / 2 };

// All rest on even pixels, where the box is the one that a page shows.
const HERE = [100, 150, 180, 90];
const WAYS = {
  'up and down': { enter: { kind: 'slide' }, leave: { kind: 'slide' } },
  'pops': { enter: { kind: 'pop', durUs: 0.5 * S }, leave: { kind: 'pop', durUs: 0.4 * S } },
  'a few pixels, slowly': { ...RED, move: { ...inShares([132, 142, 180, 90]), easeUs: 0.9 * S } },
  'a little larger, slowly': { box: inShares([100, 150, 160, 80]), move: { ...inShares([94, 148, 180, 90]), easeUs: 0.9 * S } },
  'only fades': { enter: { kind: 'fade', durUs: 0.7 * S }, leave: { kind: 'fade' }, opacity: 0.8 },
  'pops up as large as the frame': { box: { x: 0, y: 0, width: 1, height: 1 }, enter: { kind: 'pop' }, leave: { kind: 'pop' } },
  'from all of the frame to a corner': { box: { x: 0, y: 0, width: 1, height: 1 }, enter: { kind: 'fade' }, leave: { kind: 'pop' }, move: { ...inShares([430, 38, 120, 100]), easeUs: 0.5 * S } },
};

for (const by of ['card', 'filters', 'ffmpeg']) {
  test(`a picture in the picture that comes, goes and moves is on the screen where it is to be, by ${by}`, async () => {
    for (const [what, way] of Object.entries(WAYS)) {
      const over = { ...WHITE, atUs: 0.5 * S, box: inShares(HERE), ...way };
      const item = asItem(over);
      const numbers = askedFrames(item);
      const n = isWhere(`${by}, ${what}`, numbers, await stills(by, under(over), numbers), edgesAt(item));
      assert.ok(n > 20, `${n} frames`);
    }
  });

  test(`what is in it goes along, by ${by}`, async () => {
    const ways = {
      'far away': { enter: { kind: 'slide' }, leave: { kind: 'pop' }, move: { ...inShares([300, 40, 260, 180]), easeUs: 0.5 * S } },
      'larger and tilted': { zoom: 1.5, tilt: 12, enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...inShares([330, 60, 260, 180]), easeUs: 0.5 * S } },
    };
    for (const [what, way] of Object.entries(ways)) {
      const over = { ...LIGHT, atUs: 0.5 * S, box: inShares([60, 120, 240, 140]), ...way };
      const item = asItem(over);
      const numbers = askedFrames(item);
      const n = isWhere(`${by}, what is in it, ${what}`, numbers, (await stills(by, under(over), numbers)).map(middleOf), spotAt(item, over));
      assert.ok(n > 30, `${n} frames`);
    }

    // Each time that somebody drags it a little further, while the film stands still, it is somewhere else.
    const dragged = Array.from({ length: 6 }, (_, i) => ({ ...LIGHT, atUs: 0.5 * S, box: inShares([60, 120, 240, 140]), move: { ...inShares([300, 40 + 2 * i, 260, 180]), easeUs: 0.5 * S } }));
    const found = await stills(by, dragged.map((over) => under(over)), dragged.map(() => 22));
    for (const [i, over] of dragged.entries()) assert.equal(isWhere(`${by}, dragged ${i} times`, [22], [middleOf(found[i])], spotAt(asItem(over), over)), 1);
  });
}

test('it is there in every export, whoever encodes it, and also when only some of the pictures are made anew', async () => {
  // At half its speed, so that each picture of it is there for two frames, and in another place in each.
  const over = { startUs: WHITE.startUs, endUs: WHITE.startUs + 1 * S, speed: 0.5, atUs: 1.5 * S, box: inShares(HERE), enter: { kind: 'slide' }, leave: { kind: 'pop' }, move: { ...inShares([400, 58, 220, 110]), easeUs: 0.5 * S } };
  const how = { videoBitRate: 2e7 };
  const ways = { // options, whom to prefer, and who encodes then: nobody all of it where the rest is copied
    'the encoder of the browser': [{ ...how, copy: 'never' }, 'browser', 'browser'],
    'the encoder of FFmpeg': [{ ...how, copy: 'never' }, 'ffmpeg', 'ffmpeg'],
    'only what it touches': [how, 'browser', null],
    'a GIF': [{ format: 'gif', longSide: 640, fps: 12.5 }, 'browser', 'ffmpeg'],
  };
  for (const [what, [options, by, encodedBy]] of Object.entries(ways)) {
    const r = await exported(by, under(over), options);
    const size = { ...SIZE, ...(options.format ? { fpsNum: 25, fpsDen: 2 } : {}) };
    assert.equal(r.boxes.length, Math.round((6 * size.fpsNum) / size.fpsDen), what);
    assert.deepEqual([Boolean(r.patch), r.encodedBy], [encodedBy === null, encodedBy], what);
    // (what an encoder leaves around an edge moves it too)
    const n = isWhere(what, r.boxes.map((_, i) => i), r.boxes, edgesAt(asItem(over), 0.5), { most: 0.4, mostOfStep: 0.6, mostLight: 0.05, size });
    assert.ok(n > (options.format ? 18 : 48), `${what}: ${n} frames`);
  }
});

test('films in HDR and with other primaries have their colours up to the edge on such a way', async () => {
  // What makes those of the result out of them looks at the pixels around each, so nothing but the film may lie there.
  const films = {
    'HDR': 'yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc:range=tv',
    'Display P3': 'yuv420p,setparams=color_primaries=smpte432:color_trc=bt709:colorspace=bt709:range=tv',
  };
  for (const [what, format] of Object.entries(films)) {
    await ffmpeg('-f', 'lavfi', '-i', 'color=0xc83c28:s=640x360:r=30:d=2', '-vf', `format=${format}`, '-c:v', 'ffv1', join(dir, 'other.mkv'));
    const over = { startUs: 0, endUs: 2 * S, atUs: 0.5 * S, box: inShares(HERE), enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...inShares([400, 58, 220, 110]), easeUs: 0.5 * S } };
    const item = asItem(over);
    const numbers = askedFrames(item);
    const edit = { canvas: CANVAS, parts: [{ file: 1, startUs: 0, endUs: 6 * S }], over: [{ ...over, file: 2 }] };
    const found = await joinedStills('filters', ['film.mp4', 'other.mkv'], edit, numbers);
    const { light, width, height } = found[numbers.findIndex((n) => frameStartUs(SIZE, n) >= restOf(item).fromUs)];
    const n = isWhere(what, numbers, found, edgesAt({ ...item, bright: light / (width * height) }));
    assert.ok(n > 30, `${n} frames`);
  }
});

test('a way that needs more memory than 32 bits can count is refused, and FFmpeg goes on', async () => {
  // Such a film can have no edit like that, for what lies on another fills its box: so this is told to FFmpeg itself.
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=65534x16:r=30:d=0.1', '-pix_fmt', 'yuv420p', '-c:v', 'ffv1', join(dir, 'wide.mkv'));
  const said = await page.run(async () => {
    const code = `
      import { loadFfmpeg } from '${location.origin}/src/load.js';
      onunhandledrejection = ({ reason }) => { throw new Error(reason.stack); };
      onmessage = async ({ data: blob }) => {
        const ff = await loadFfmpeg();
        postMessage([32770, 640].map((width) => {
          const view = 'view=w=' + width + ':h=16:across=2:down=16:tent=0:fromx=-100:fromy=0:fromw=' + width / 2 + ':fromh=1:onx=200:ony=0:onw=2:onh=16';
          let job = null;
          try {
            job = ff.openJob(blob, null, {
              parts: [{ startUs: 0, endUs: 1e5, speed: 1 }], joined: true, video: true, audio: false, decodeOutside: false, encodeOutside: true,
              width, height: 16, fpsNum: 30, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, audioFilters: '', videoFilters: 'setpts=PTS+600,fps=fps=30:start_time=0,' + view,
            });
            let n = 0;
            for (let f = job.pull(); f !== false; f = job.pull()) f === null ? job.step() : n++;
            return n;
          } catch (error) {
            return error.code ?? error.message;
          } finally {
            job?.close();
          }
        }));
      };`;
    const worker = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
    const done = new Promise((resolve, reject) => Object.assign(worker, { onmessage: ({ data }) => resolve(data), onerror: (event) => reject(new Error(event.message)) }));
    worker.postMessage(await bytes('wide.mkv'));
    return done.finally(() => worker.terminate());
  });
  assert.deepEqual(said, [-10009, 3]);
});

for (const by of ['card', 'filters', 'ffmpeg']) {
  // While it plays, what lies on a frame is not waited for. FFmpeg then gives what it made last once more, which has to lie where
  // it did; the card draws the last picture where it is to be by now.
  const slowly = by === 'card' ? { fault: 'slowly', ms: 100, of: 2 } : { fault: 'slow-out', ms: 60 };
  for (const fault of [null, slowly]) test(`what plays shows it where it is to be${fault ? ', also what comes too late' : ''}, by ${by}`, async () => {
    const over = { ...WHITE, atUs: 0.3 * S, box: inShares(HERE), enter: { kind: 'pop', durUs: 0.6 * S }, leave: { kind: 'slide', durUs: 0.5 * S }, move: { ...inShares([400, 58, 220, 110]), easeUs: 0.4 * S } };
    const edit = under(over, { parts: [{ startUs: 0, endUs: 2.5 * S }] });
    const [item, wantedAt] = [asItem(over), edgesAt(asItem(over))];
    const rest = restOf(item);
    const isAt = (box, wanted) => box !== null && Object.keys(wanted).every((key) => Math.abs(key === 'light' ? box.light / wanted.light - 1 : box[key] - wanted[key]) < (key === 'light' ? 0.02 : OFF));
    const [onTime, late] = [new Set(), new Set()];
    const isEnough = () => (fault && by !== 'card' ? late : onTime).size >= (fault ? 6 : 15);
    for (let again = 0; again < 8 && !isEnough(); again++) {
      let least = 0;
      for (const [n, box] of await played(by, edit, 'boxOf', fault)) {
        const wanted = wantedAt(frameStartUs(SIZE, n));
        if (wanted === undefined || (wanted !== null && box === null)) continue;
        if (wanted === null) {
          assert.equal(box, null, `frame ${n}: there is something`);
          continue;
        }
        let k = n;
        while (k >= least && !isAt(box, wantedAt(frameStartUs(SIZE, k)) ?? {})) k--;
        assert.ok(k >= least && (by !== 'card' || k === n), `frame ${n}: ${JSON.stringify(box)} and not ${JSON.stringify(wanted)}`);
        const us = frameStartUs(SIZE, n);
        if (us < rest.fromUs || us >= rest.untilUs) (k === n ? onTime : late).add(n);
        least = k;
      }
      if (process.env.LOOK) console.log(`played by ${by}${fault ? ', slowly' : ''}: ${onTime.size} frames of its ways on time, ${late.size} not always`);
    }
    assert.ok(isEnough(), `${onTime.size} frames of its ways, and ${late.size} late`);
  });

  test(`a corner that is not round is as much there as its row and its column are, by ${by}`, async () => {
    const over = { ...WHITE, atUs: 0.2 * S, box: inShares(HERE), move: { ...inShares([132, 168, 220, 110]), easeUs: 0.9 * S } };
    let between = 0;
    for (let again = 0; again < 8 && between < 40; again++) {
      for (const [n, corners] of await played(by, under(over, { parts: [{ startUs: 0, endUs: 2.2 * S }] }), 'cornersOf')) {
        for (const [row, column, corner] of corners) {
          assert.ok(Math.abs(corner - (row * column) / 255) < 6, `frame ${n}: ${corner} where the row has ${row} and the column ${column}`);
          between += Math.min(row, column) > 32 && Math.max(row, column) < 224;
        }
      }
    }
    assert.ok(between >= 40, `${between} corners that lie between two pixels`);
  });

  test(`while it rests it is as it always was, and stays so where it is cut in two there, by ${by}`, async () => {
    // By FFmpeg to the last bit; the card counts otherwise where all is one picture and where it is a part of a larger one.
    const most = by === 'card' ? 2 : 0;
    const there = inShares([300, 40, 180, 90]);
    const over = { ...WHITE, opacity: 0.7, atUs: 0.5 * S, box: inShares(HERE), enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...there, easeUs: 0.4 * S } };
    const still = { ...WHITE, opacity: 0.7, atUs: 0.5 * S, box: there };
    const [rest, atRest] = [restOf(asItem(over)), [38, 46, 55]];
    const isAtRest = (n) => frameStartUs(SIZE, n) >= rest.fromUs && frameStartUs(SIZE, n) < rest.untilUs;
    assert.ok(atRest.every(isAtRest));
    const all = await apart(by, under(over), under(still), atRest);
    assert.ok(Math.max(...all) <= most, `${all}`);
    // What is in it is the same picture too, but for what is rounded.
    const inside = await apart(by, under({ ...over, ...LIGHT }), under({ ...still, ...LIGHT }), atRest);
    assert.ok(Math.max(...inside) <= 2, `${inside}`);
    // Its corners as exports have them, which only what FFmpeg plays shows: to a browser all of a pixel is in a round shape at rest, or none.
    if (by !== 'card') {
      const [are, were] = [new Map(), new Map()];
      for (let again = 0; again < 8 && [...are.keys()].filter((n) => were.has(n)).length < 10; again++) {
        for (const [sums, one] of [[are, over], [were, still]]) {
          const edit = under({ ...one, radius: 0.3 }, { parts: [{ startUs: 0, endUs: 1.9 * S }] });
          for (const [n, sum] of await played(by, edit, 'sumOf')) if (isAtRest(n)) sums.set(n, sum);
        }
      }
      const both = [...are.keys()].filter((n) => were.has(n));
      assert.ok(both.length >= 10, `${both.length} frames`);
      for (const n of both) assert.equal(are.get(n), were.get(n), `frame ${n}`);
    }

    // Here it has less time to move than it is given, a third of what no three can share, and is cut in the middle of a frame.
    const whole = { ...over, ...LINES, radius: 0.3, tilt: 12, move: { ...there, easeUs: 0.6 * S } };
    const { enterUs, leaveUs, easeUs } = motionDurs(asItem(whole));
    const cutUs = 1_052_500; // of the film, and as long after it began in the edited video
    const halves = [
      { ...whole, endUs: whole.startUs + cutUs, enter: { kind: 'pop', durUs: enterUs }, leave: null, move: { ...whole.move, easeUs, back: false } },
      { ...whole, startUs: whole.startUs + cutUs, atUs: whole.atUs + cutUs, enter: null, leave: { kind: 'slide', durUs: leaveUs }, move: { ...whole.move, easeUs, go: false } },
    ];
    const numbers = [15, 17, 19, 24, 28, 33, 39, 46, 47, 48, 54, 58, 62, 66, 69, 72, 74];
    const cut = await apart(by, under(whole), under(halves), numbers);
    assert.equal(Math.max(...cut), 0, `${numbers.map((n, i) => `${n}: ${cut[i]}`)}`);
  });

  test(`round corners and a fade of the whole go along, by ${by}`, async () => {
    const over = { ...WHITE, atUs: 0.5 * S, opacity: 0.9, box: inShares([60, 120, 240, 140]), enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...inShares([420, 40, 120, 100]), easeUs: 0.6 * S } };
    for (const [radius, fadeInUs] of [[0.5, 0], [0.2, 0], [0.1, 1.5 * S]]) {
      const item = asItem(over);
      const numbers = askedFrames(item);
      const found = await stills(by, under({ ...over, radius }, { fadeInUs }), numbers);
      const n = isWhere(`${by}, corners of ${radius}`, numbers, found.map((box) => box && { ...middleOf(box), light: box.light }), (us) => {
        const { visible, opacity, x, y, width, height } = motionAt(item, us, SIZE);
        const light = opacity * (fadeInUs === 0 ? 1 : Math.min(1, us / fadeInUs)) * (width * height - (4 - Math.PI) * (radius * Math.min(width, height)) ** 2);
        if (!visible || opacity < 1 / 512) return null;
        return light < 0.2 * width * height ? undefined : { x: x + width / 2, y: y + height / 2, light };
      }, { mostOfStep: OFF }); // (to a browser an arc is some straight lines)
      assert.ok(n > 30, `${n} frames`);
    }
  });

  test(`a film that was held upright, and one of several files, go such ways as well, by ${by}`, async () => {
    const way = { atUs: 0.5 * S, enter: { kind: 'pop' }, leave: { kind: 'slide' }, move: { ...inShares([420, 30, 90, 180]), easeUs: 0.6 * S } };
    const over = { ...LIGHT, box: inShares([60, 100, 140, 240]), ...way };
    const item = asItem(over);
    const numbers = askedFrames(item);
    // What was at `SPOT` is there once all is turned: 360 x 640, of which the middle is seen, as wide or as high as the box has it.
    const spot = [SIZE.height - SPOT[1], SPOT[0]];
    const wantedAt = (us) => {
      const { visible, opacity, x, y, width, height } = motionAt(item, us, SIZE);
      if (!visible || opacity < 1 / 512) return null;
      const each = Math.min(SIZE.height / width, SIZE.width / height);
      return opacity < 0.2 ? undefined : { x: x + width / 2 + (spot[0] - SIZE.height / 2) / each, y: y + height / 2 + (spot[1] - SIZE.width / 2) / each };
    };
    const edit = { canvas: CANVAS, parts: [{ file: 1, startUs: 0, endUs: 6 * S }], over: [{ ...over, file: 2 }] };
    const found = await joinedStills(by, ['film.mp4', 'upright.mp4'], edit, numbers);
    const n = isWhere(`${by}, held upright`, numbers, found.map(middleOf), wantedAt);
    assert.ok(n > 30, `${n} frames`);
  });
}
