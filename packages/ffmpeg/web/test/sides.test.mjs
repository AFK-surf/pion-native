// Transitions, pictures in the picture and zooms in a real browser; see engine.test.mjs for what it needs. What comes out is held
// against pictures that the `ffmpeg` program took out of the files, put together here by the formulas of the README.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { complete, entersOf, fadedTo } from '../src/edit.js';
import { viewAt } from '../src/zoom.js';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 29 });
const S = 1e6;
const [W, H] = [320, 180];
let dir, server, chrome, page, withCard;

// Films twice as wide as the canvas. `dots`: light or dark ones on grey, the first at `x` and `y`, that go `by` times 2 pixels to the
// left and 1 up from each picture to the next. `STAR`: 24 spokes, which look the same from however near by, and an edge.
const EVERY = 48;
const [LIGHT, DARK] = [{ sign: 1, x: 24, y: 24 }, { sign: -1, x: 8, y: 28 }]; // in the dissolve below these lie right between those
const dots = ({ sign, x, y }, by) => `nullsrc=s=960x480:r=25,trim=end_frame=1,geq=lum='118+${sign * 80}*exp(-(pow(mod(X+${72 - x},${EVERY})-24,2)+pow(mod(Y+${72 - y},${EVERY})-24,2))/50)':cb=128:cr=128,`
  + `loop=-1:1,setpts=N/25/TB,format=yuv444p,crop=640:360:${2 * by}*n:${by}*n,trim=duration=3`;
const STAR = "nullsrc=s=640x360:r=25,trim=end_frame=1,geq=lum='if(lt(X,40),60,if(lt(X,80),180,118+70*cos(24*atan2(Y-179.5,X-319.5))))':cb=128:cr=128,loop=-1:1,setpts=N/25/TB,trim=duration=3";

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-sides-'));
  const colours = 'scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709';
  const file = (name, source, tone, ...args) => ffmpeg('-f', 'lavfi', '-i', source, '-f', 'lavfi', '-i', `aevalsrc=0.4*sin(2*PI*t*${tone}):s=48000:d=3`,
    '-vf', colours, '-c:v', 'mpeg4', '-q:v', '2', '-g', '12', '-colorspace', 'bt709', '-color_range', 'tv', '-c:a', 'aac', '-shortest', ...args, join(dir, name));
  await Promise.all([
    file('a.mp4', `testsrc2=s=${W}x${H}:r=25:d=3`, 300),
    file('b.mp4', `mandelbrot=s=${W}x${H}:r=25:end_scale=0.1,trim=duration=3,hue=h=t*90`, 500),
    file('tall.mp4', `testsrc=s=180x320:r=25:d=3`, 400),
    file('film.mp4', `testsrc2=s=${W}x${H}:r=24:d=3`, 400),
    file('light.mp4', dots(LIGHT, 1), 400),
    file('dark.mp4', dots(DARK, 1), 400),
    file('stays.mp4', `${dots(LIGHT, 0)},fps=2`, 400),
    file('star.mp4', STAR, 400),
    file('grey.mp4', 'color=c=gray:s=180x320:r=25:d=3', 400),
    ffmpeg('-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=25:d=3`, '-vf', 'scale=out_color_matrix=bt2020:out_range=tv,format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=smpte2084:colorspace=bt2020nc', '-c:v', 'ffv1', '-g', '12', join(dir, 'hdr.mkv')),
    ...Object.entries({ pq: 'smpte2084', hlg: 'arib-std-b67' }).map(([name, curve]) => ffmpeg('-f', 'lavfi', '-i', 'color=c=gray:s=180x320:r=25:d=3',
      '-vf', `format=yuv420p10le,setparams=color_primaries=bt2020:color_trc=${curve}:colorspace=bt2020nc:range=tv`, '-c:v', 'ffv1', '-g', '12', join(dir, `grey-${name}.mkv`))),
  ]);
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] });
  page = await enginePage(chrome);
  for (const name of ['a', 'b', 'tall', 'film', 'light', 'dark', 'stays', 'star', 'grey']) {
    const data = await page.run(async (name) => {
      const media = await engines.browser.open(await bytes(name));
      const { file } = await media.export({}, { copy: 'never', videoBitRate: 6e6 });
      await media.close();
      return base64(file);
    }, `${name}.mp4`);
    await writeFile(join(dir, `${name}264.mp4`), Buffer.from(data, 'base64'));
  }
});

/** A page with an engine for each way, whose workers fail when they are told to (see faults.js). */
async function enginePage(chrome) {
  const page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    const by = { browser: {}, ffmpeg: { decode: 'ffmpeg', encode: 'ffmpeg' }, decoder: { encode: 'ffmpeg' }, filters: { draw: 'ffmpeg' }, card: { draw: 'card' } };
    const Real = Worker;
    window.Worker = class extends Real {
      constructor(url, options) {
        super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
      }
    };
    window.engines = Object.fromEntries(Object.entries(by).map(([name, prefer]) => [name, new Engine({ prefer })]));
    window.counts = (engine, who) => new Promise((resolve) => {
      const { worker } = engine[who];
      worker.addEventListener('message', function listen({ data }) {
        if (data.fault !== 'counts') return;
        worker.removeEventListener('message', listen);
        resolve(data);
      });
      worker.postMessage({ fault: 'counts' });
    });
    window.bytes = async (name) => (await fetch(`/media/${name}`)).blob();
    window.base64 = (blob) => new Promise((resolve) => {
      const reader = new FileReader();
      reader.onload = () => resolve(reader.result.slice(reader.result.indexOf(',') + 1));
      reader.readAsDataURL(blob);
    });
  });
  return page;
}

/** A Chrome whose graphics card is the same everywhere. */
const cardPage = async () => {
  withCard ??= launch({ args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist'] }).then(async (chrome) => ({ chrome, page: await enginePage(chrome) }));
  return (await withCard).page;
};

after(async () => {
  await Promise.all([chrome?.close(), withCard?.then(({ chrome }) => chrome.close())]);
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

const SIZE = (W * H * 3) / 2;

/** The pictures of a file as yuv420p in BT.709, by the `ffmpeg` program: exports of FFmpeg's encoder are in BT.601. */
async function frames(name, filters = 'scale=out_color_matrix=bt709:out_range=tv:flags=accurate_rnd+full_chroma_int', size = SIZE) {
  const { stdout } = await ffmpeg('-i', join(dir, name), '-an', '-vf', filters, '-fps_mode', 'passthrough', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
  return Array.from({ length: stdout.length / size }, (_, i) => stdout.subarray(i * size, (i + 1) * size));
}

/** Exports files that are joined, `files` as their numbers go. */
async function exported(files, edit, out, by = 'ffmpeg', options = {}) {
  const { data, ...done } = await page.run(async (files, edit, by, options) => {
    const engine = engines[by];
    const medias = await Promise.all(files.map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join(Object.fromEntries(medias.map((media, i) => [i + 1, media])));
    try {
      const { file, ...done } = await reel.export(edit, { copy: 'never', videoBitRate: 12e6, ...options });
      return { ...done, data: await base64(file) };
    } finally {
      await reel.close();
      for (const media of medias) await media.close();
    }
  }, files, edit, by, options);
  await writeFile(join(dir, out), Buffer.from(data, 'base64'));
  return done;
}

/** How far two pictures are apart. */
function apart(a, b) {
  let [sum, most] = [0, 0];
  for (let i = 0; i < a.length; i++) {
    const off = Math.abs(a[i] - b[i]);
    sum += off;
    if (off > most) most = off;
  }
  return { mean: sum / a.length, most };
}

const mixed = (a, b, t) => a.map((v, i) => v + (b[i] - v) * t);

/** What is due in frame `k` of the `count` of a transition, by the words of the README: `a` goes and `b` comes. */
function joined(a, b, { kind, from = 'right' }, k, count, [w, h] = [W, H]) {
  const t = (k + 1) / (count + 1);
  [a, b] = [Float32Array.from(a), Float32Array.from(b)];
  if (kind === 'dissolve') return mixed(a, b, t);
  if (kind === 'black' || kind === 'white') {
    const isGoing = k < count / 2;
    const much = (isGoing ? k + 1 : count - k) / (count / 2);
    return (isGoing ? a : b).map((v, i) => v + ((i >= w * h ? 128 : kind === 'black' ? 16 : 235) - v) * much);
  }
  const lies = from === 'top' || from === 'bottom';
  const side = lies ? h : w;
  const edge = 2 * Math.round((t * t * (3 - 2 * t) * side) / 2);
  const out = new Float32Array(a.length);
  let at = 0;
  for (const by of [1, 2, 2]) {
    const [pw, ph, length, e] = [w / by, h / by, side / by, edge / by];
    for (let y = 0; y < ph; y++) for (let x = 0; x < pw; x++) {
      // Counted from the side that the one which comes is from.
      const p = lies ? y : x;
      const q = from === 'left' || from === 'top' ? p : length - 1 - p;
      const isIn = q < e;
      const r = kind === 'wipe' ? q : isIn ? q + length - e : q - e;
      const back = from === 'left' || from === 'top' ? r : length - 1 - r;
      out[at + y * pw + x] = (isIn ? b : a)[at + (lies ? back * pw + x : y * pw + back)];
    }
    at += pw * ph;
  }
  return out;
}

/** What a canvas shows, as yuv420p in BT.709 with the range of a file. */
function yuvOf(rgba) {
  const out = new Float32Array(SIZE);
  const [us, vs] = [W * H, W * H * 1.25];
  for (let y = 0, i = 0; y < H; y++) for (let x = 0; x < W; x++, i += 4) {
    const [r, g, b] = [rgba[i], rgba[i + 1], rgba[i + 2]];
    const l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    const at = (y >> 1) * (W / 2) + (x >> 1);
    out[y * W + x] = 16 + (l * 219) / 255;
    out[us + at] += (128 + (((b - l) / 1.8556) * 224) / 255) / 4;
    out[vs + at] += (128 + (((r - l) / 1.5748) * 224) / 255) / 4;
  }
  return out;
}

/** The pictures of an edit of joined files on the screen: `{ number: rgba }` of those played, or of single ones at `numbers`. */
async function onScreen(files, edit, by, { numbers = null, fromUs = 0, untilUs = 1e12, planes = false, isDrawn = by === 'card' } = {}) {
  const { shown, counted } = await (by === 'card' ? await cardPage() : page).run(async (files, edit, by, { numbers, fromUs, untilUs, planes }) => {
    const engine = engines[by];
    const medias = await Promise.all(files.map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join(Object.fromEntries(medias.map((media, i) => [i + 1, media])));
    const { width, height, fps } = edit.canvas;
    const who = numbers === null ? 'player' : 'screen';
    const before = engine[who].worker ? (await counts(engine, who)).drawn : 0;
    const pixels = (picture) => {
      if (planes) {
        const data = new Uint8Array(picture.allocationSize());
        return picture.copyTo(data).then(() => (picture.close(), new Blob([data])));
      }
      const c = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
      c.drawImage(picture, 0, 0);
      picture.close();
      return new Blob([c.getImageData(0, 0, width, height).data]);
    };
    const out = [];
    try {
      if (numbers !== null) {
        for (const n of numbers) out.push([n, pixels(await reel.frame(((n + 0.5) * 1e6) / fps, { edit }))]);
      } else {
        const playback = reel.play(edit, { fromUs, onPicture: (picture, us) => {
          out.push([Math.round((us * fps) / 1e6), pixels(picture)]);
          if (us >= untilUs) playback.stop();
        } });
        await playback.done;
      }
    } finally {
      await reel.close();
      for (const media of medias) await media.close();
    }
    let counted = await counts(engine, who);
    // What was stopped is told at once, and cleared away behind that.
    for (let n = 0; n < 60 && counted.decoders + counted.held > 0; n++) counted = await new Promise((resolve) => setTimeout(resolve, 50)).then(() => counts(engine, who));
    counted.drawn -= before;
    return { counted, shown: await Promise.all(out.map(async ([n, blob]) => [n, await base64(await blob)])) };
  }, files, edit, by, { numbers, fromUs, untilUs, planes });
  const { drawn, decoders, held } = counted;
  assert.equal(drawn > 0, isDrawn, `${drawn} by the card`);
  assert.deepEqual([decoders, held], [0, 0], 'decoders and pictures that are left');
  return shown.map(([n, data]) => [n, (planes ? (x) => x : yuvOf)(Buffer.from(data, 'base64'))]);
}

/**
 * How far each frame that is played is `off(n, picture)`, as `{ mean }` and more. On a busy machine the second picture of a frame may
 * come too late and is not waited for. So it is played again while one is not `isRight`, or fewer than `least` of `among` came: what is
 * wrong is so each time.
 */
async function measured(play, offOf, isRight, least, among = null) {
  const off = new Map();
  for (let again = 0; again < 8; again++) {
    for (const [n, picture] of await play()) {
      const one = offOf(n, picture);
      if (one && !(off.get(n)?.mean <= one.mean)) off.set(n, one);
    }
    if ((among?.filter((n) => off.has(n)).length ?? off.size) >= least && [...off.values()].every(isRight)) break;
  }
  return [...off].sort(([a], [b]) => a - b);
}

/** The same with how far each is from the one of `wanted(n)`. */
const playedOff = (play, wanted, ...rest) => measured(play, (n, picture) => {
  const due = wanted(n);
  return due && apart(picture, due);
}, ...rest);

const DISSOLVE = {
  canvas: { width: W, height: H, fps: 25 },
  parts: [{ file: 1, startUs: 0, endUs: 1.2 * S }, { file: 2, startUs: 0.4 * S, endUs: 1.6 * S, enter: { kind: 'dissolve', lengthUs: 0.4 * S } }],
};
// Ten frames around the cut, which is at 30: 25 to 34. Up to there the second film waits with its first picture, and then the first one stays with its last.
const [playedOfA, playedOfB] = [(n) => Math.min(n, 29), (n) => Math.max(n, 30) - 20];
const dissolved = (a, b) => (n) => (n < 25 ? a[n] : n > 34 ? b[n - 20] : mixed(Float32Array.from(a[playedOfA(n)]), Float32Array.from(b[playedOfB(n)]), (n - 24) / 11));
const look = (name, off) => process.env.LOOK && console.log(name, off.map(([n, { mean, most }]) => `${n}:${mean.toFixed(2)}/${most.toFixed(0)}`).join(' '));

for (const by of ['ffmpeg', 'browser', 'decoder']) {
  test(`a dissolve has what is played of one file and what stays of the other, by ${by}`, async () => {
    const names = by === 'ffmpeg' ? ['a.mp4', 'b.mp4'] : ['a264.mp4', 'b264.mp4'];
    const done = await exported(names, DISSOLVE, `dissolve-${by}.mp4`, by);
    assert.equal(done.fellBack, null);
    const [a, b, is] = await Promise.all([frames(names[0]), frames(names[1]), frames(`dissolve-${by}.mp4`)]);
    assert.equal(is.length, 60);
    const wanted = dissolved(a, b);
    const off = is.map((picture, n) => [n, apart(picture, wanted(n))]);
    look(by, off);
    for (const [n, { mean }] of off) assert.ok(mean < 1.5, `frame ${n}: ${mean}`);
  });
}

for (const by of ['ffmpeg', 'filters', 'card']) {
  test(`a dissolve is on the screen as in an export, by ${by}`, async () => {
    const names = by === 'ffmpeg' ? ['a.mp4', 'b.mp4'] : ['a264.mp4', 'b264.mp4'];
    const wanted = dissolved(...await Promise.all(names.map((name) => frames(name))));
    const check = async (what, options, least = 1) => {
      const off = await playedOff(() => onScreen(names, DISSOLVE, by, options), wanted, ({ mean }) => mean < 2, least);
      look(`${by}, ${what}`, off);
      for (const [n, { mean }] of off) assert.ok(mean < 2, `${what}, frame ${n}: ${mean}`);
      return off.map(([n]) => n);
    };
    await check('single', { numbers: [0, 24, 25, 28, 29, 30, 31, 34, 35, 27, 33] });
    const played = await check('played', {}, 55);
    assert.ok(played.length >= 55, `${played.length} of 60: ${played}`);
    const middle = await check('played from the middle', { fromUs: 27 / 25 * S }, 30);
    assert.equal(middle[0], 27);
    assert.ok(middle.length >= 30, `${middle}`);
  });
}

const isExact = ({ mean, most }) => mean <= 1 && most <= 3;
const KINDS = [{ kind: 'dissolve' }, { kind: 'black' }, { kind: 'white' }, ...['push', 'wipe'].flatMap((kind) => ['right', 'left', 'top', 'bottom'].map((from) => ({ kind, from })))];
const entering = (enter, lengthUs = 0.4 * S) => ({ ...DISSOLVE, parts: [DISSOLVE.parts[0], { ...DISSOLVE.parts[1], enter: { ...enter, lengthUs } }] });

test('each kind of transition is what its name says, to the pixel', async () => {
  const names = ['a.mp4', 'b.mp4'];
  const [a, b] = await Promise.all(names.map((name) => frames(name)));
  for (const enter of KINDS) {
    const wanted = (n) => (n < 25 ? a[n] : n > 34 ? b[n - 20] : joined(a[playedOfA(n)], b[playedOfB(n)], enter, n - 25, 10));
    const off = await playedOff(() => onScreen(names, entering(enter), 'ffmpeg', { fromUs: 24 / 25 * S, untilUs: 35 / 25 * S, planes: true }), wanted, isExact, 10);
    look(`${enter.kind} ${enter.from ?? ''}`, off);
    assert.ok(off.length >= 10, `${enter.kind}: ${off.map(([n]) => n)}`);
    for (const [n, { mean, most }] of off) assert.ok(isExact({ mean, most }), `${enter.kind} ${enter.from}, frame ${n}: ${mean}, ${most}`);
  }
});

test('each kind of transition is the same on the graphics card', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const numbers = [25, 28, 29, 30, 33];
  for (const enter of KINDS) {
    const [card, filters] = await Promise.all([onScreen(names, entering(enter), 'card', { numbers }), onScreen(names, entering(enter), 'filters', { numbers })]);
    const off = card.map(([n, picture], i) => [n, apart(picture, filters[i][1])]);
    look(`${enter.kind} ${enter.from ?? ''}, card`, off);
    for (const [n, { mean }] of off) assert.ok(mean <= 2, `${enter.kind} ${enter.from}, frame ${n}: ${mean}`);
  }
});

test('white is no lighter than the fade of the whole film leaves it', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const [a, b] = await Promise.all(names.map((name) => frames(name)));
  const edit = { ...entering({ kind: 'white' }), fadeOutUs: 1.4 * S }; // from frame 25 on
  const wanted = (n) => {
    const light = 1 - (n - 25) / 35;
    return joined(a[n], b[n - 20], { kind: 'white' }, n - 25, 10).map((v, i) => (i < W * H ? 16 + (v - 16) * light : 128 + (v - 128) * light));
  };
  const numbers = [25, 27, 29, 30, 32, 34];
  await exported(names, edit, 'white.mp4', 'decoder');
  const is = await frames('white.mp4');
  const ways = { export: numbers.map((n) => [n, is[n]]) };
  for (const by of ['card', 'filters']) ways[by] = await onScreen(names, edit, by, { numbers });
  for (const by of ['card', 'filters']) {
    const played = ways[`${by}, played`] = [];
    for (let again = 0; again < 8 && played.length === 0; again++) {
      played.push(...(await onScreen(names, edit, by, { fromUs: S, untilUs: 1.4 * S })).filter(([n]) => n === 29 || n === 30));
    }
  }
  for (const [by, shown] of Object.entries(ways)) {
    const off = shown.map(([n, picture]) => [n, apart(picture, wanted(n))]);
    look(`white, ${by}`, off);
    assert.ok(off.length > 0, by);
    for (const [n, { mean }] of off) assert.ok(mean < 2, `${by}, frame ${n}: ${mean}`);
  }
});

test('what is played from the later half of a transition needs the file of the earlier half too', async () => {
  const names = ['a.mp4', 'b264.mp4']; // the browser decodes only the second
  const wanted = dissolved(...await Promise.all(names.map((name) => frames(name))));
  const off = await playedOff(() => onScreen(names, DISSOLVE, 'card', { fromUs: 31 / 25 * S, isDrawn: false }), wanted, ({ mean }) => mean < 2, 4, [31, 32, 33, 34]);
  look('from the later half', off);
  assert.equal(off[0][0], 31);
  assert.ok(off.length >= 25, `${off.length} of 29`);
  for (const [n, { mean }] of off) assert.ok(mean < 2, `frame ${n}: ${mean}`);
});

const ONE = { kind: 'dissolve', lengthUs: 0.4 * S };
const PUSH = { kind: 'push', lengthUs: 0.4 * S };
/** `[file, start, end, more]` in seconds: whatever has no `enter` gets a dissolve, but for the first. */
const parted = (parts, edit = {}) => ({ canvas: DISSOLVE.canvas, parts: parts.map(([file, start, end, more], i) => ({ file, startUs: start * S, endUs: end * S, ...(i > 0 && { enter: ONE }), ...more })), ...edit });
const CASES = {
  'the middle of one file is cut out': [['a.mp4'], parted([[1, 0, 1.2], [1, 1.8, 3, { enter: PUSH }]])],
  'one file is cut in two': [['a.mp4'], parted([[1, 0, 1.44], [1, 1.44, 2.6, { enter: PUSH }]])],
  'one file is cut in two between key pictures': [['a.mp4'], parted([[1, 0.4, 1.2], [1, 1.2, 2.4]])],
  'three pictures are cut out': [['a.mp4'], parted([[1, 0, 1], [1, 1.12, 2.4, { enter: { ...PUSH, lengthUs: 0.5 * S } }]])],
  'two parts of one file change places': [['a.mp4'], parted([[1, 1.6, 2.6], [1, 0.6, 1.6]])],
  'the parts begin and end with their files': [['a.mp4', 'b.mp4'], parted([[1, 2, 3], [2, 0, 1]])],
  'the parts begin and end between two pictures': [['a.mp4', 'b.mp4'], parted([[1, 1.93, 2.94], [2, 0.09, 1.09, { enter: PUSH }]])],
  'one part is slower and one faster': [['a.mp4', 'b.mp4'], parted([[1, 0, 0.6, { speed: 0.5 }], [2, 0.8, 2.4, { speed: 2 }]])],
  'one lies in bars out of focus': [['a.mp4', 'tall.mp4'], parted([[1, 0, 1], [2, 0.4, 1.4, { fit: 'blur' }]])],
  'one lies in black bars': [['tall.mp4', 'b.mp4'], parted([[1, 0, 1, { fit: 'whole' }], [2, 0.4, 1.4, { enter: PUSH }]])],
  'HDR meets a file without': [['hdr.mkv', 'b.mp4'], parted([[1, 0, 1], [2, 0.4, 1.4]])],
  'there are 60 pictures a second, and 24 in the file': [['film.mp4', 'b.mp4'], parted([[1, 0, 1], [2, 0.4, 1.4]], { canvas: { width: W, height: H, fps: 60 } })],
  'three follow each other in short parts': [['a.mp4', 'b.mp4'], parted([[1, 0, 1], [2, 0.4, 0.8], [1, 1.2, 1.44, { enter: { ...ONE, kind: 'wipe', from: 'top' } }], [2, 1, 2, { enter: PUSH }]])],
  'all of it fades out': [['a.mp4', 'b.mp4'], parted([[1, 0, 1], [2, 0.4, 0.8]], { fadeOutUs: 0.6 * S })],
  'the parts have colours, places and lights of their own': [['a.mp4', 'b.mp4'], parted([[1, 0, 1, { look: 'warm', zoom: 2 }], [2, 0.4, 1.4, { brightness: 0.4, tilt: 10, fadeOutUs: 0.8 * S }]])],
};

/** What is due in each frame of `edit`: its parts, each played alone, and put together. */
async function due(files, edit) {
  const { fps, width, height } = edit.canvas;
  const size = { fpsNum: fps, fpsDen: 1, width, height };
  const whole = complete(edit, Object.fromEntries(files.map((_, i) => [i + 1, 3 * S])));
  const enters = entersOf(whole, size);
  let begin = 0;
  const alone = [];
  for (const [i, { enter, ...part }] of edit.parts.entries()) {
    const speed = part.speed ?? 1;
    const own = { ...part, ...whole.parts[i], enter: null, fadeInUs: 0, fadeOutUs: 0 };
    const frames = Math.round(((own.endUs - own.startUs) / S / speed) * fps);
    const pictures = new Map();
    // What one time leaves out on a busy machine, another has.
    for (let again = 0; again < 8 && pictures.size < frames; again++) {
      for (const [n, picture] of await onScreen(files, { canvas: edit.canvas, parts: [own] }, 'ffmpeg', { planes: true })) pictures.set(n, picture);
    }
    alone.push({ pictures, begin, frames });
    begin += frames;
  }
  // Before a part begins its first picture is there already, and once it is over the last one stays.
  const of = ({ pictures, begin, frames }, n) => pictures.get(Math.max(0, Math.min(frames - 1, n - begin)));
  return (n) => {
    const enter = enters.find(({ first, end }) => n >= first && n < end);
    const index = enter?.index ?? alone.findLastIndex((one) => one.begin <= n);
    const [a, b] = [enter && of(alone[index - 1], n), of(alone[index], n)];
    if (b === undefined || (enter && a === undefined)) return null; // left out as it was played
    const is = enter ? joined(a, b, enter, n - enter.first, enter.end - enter.first) : Float32Array.from(b);
    const light = fadedTo({ ...whole, parts: enter ? whole.parts.map((part) => ({ ...part, fadeInUs: 0, fadeOutUs: 0 })) : whole.parts }, size, n);
    return light === 1 ? is : is.map((v, i) => (i < W * H ? 16 + (v - 16) * light : 128 + (v - 128) * light));
  };
}

for (const [what, [files, edit]] of Object.entries(CASES)) {
  test(`a transition is right where ${what}`, async () => {
    const wanted = await due(files, edit);
    const whole = complete(edit, Object.fromEntries(files.map((_, i) => [i + 1, 3 * S])));
    const inside = entersOf(whole, { fpsNum: edit.canvas.fps, fpsDen: 1 }).flatMap(({ first, end }) => Array.from({ length: end - first }, (_, k) => first + k));
    const off = await playedOff(() => onScreen(files, edit, 'ffmpeg', { planes: true }), wanted, isExact, inside.length * 0.8, inside);
    look(what, off);
    assert.ok(off.filter(([n]) => inside.includes(n)).length >= inside.length * 0.8, `${off.map(([n]) => n)} of ${inside}`);
    for (const [n, { mean, most }] of off) assert.ok(isExact({ mean, most }), `frame ${n}: ${mean}, ${most}`);
  });
}

test('a transition changes neither the sound nor how long the film is, and its pictures are never copied', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const edit = parted([[1, 0, 1], [2, 0.4, 1.4], [1, 1.5, 2.5, { enter: { kind: 'black', lengthUs: 0.5 * S } }]]);
  const plain = { ...edit, parts: edit.parts.map((part) => ({ ...part, enter: null })) };
  const sound = async (name) => (await ffmpeg('-i', join(dir, name), '-map', '0:a', '-c', 'copy', '-f', 'framemd5', '-')).stdout.toString();
  for (const by of ['ffmpeg', 'browser']) {
    const [without, joint] = [await exported(names, plain, `plain-${by}.mp4`, by), await exported(names, edit, `joint-${by}.mp4`, by)];
    assert.deepEqual([joint.lengthUs, joint.fellBack], [without.lengthUs, null]);
    assert.equal(await sound(`joint-${by}.mp4`), await sound(`plain-${by}.mp4`));
    assert.deepEqual([(await frames(`joint-${by}.mp4`)).length, (await frames(`plain-${by}.mp4`)).length], [75, 75]);
  }
  assert.deepEqual(await page.run(async (edit) => {
    const media = await engines.browser.open(await bytes('a264.mp4'));
    const single = { parts: edit.parts.map(({ file, ...part }) => part) };
    const { copy } = await media.plan(single);
    const { copied } = await media.export(single);
    // When transitions + non-keyframe cuts exceed the 60% patch cap, fall back to full re-encode with because: 'transition'.
    const full = { parts: [{ startUs: 0, endUs: 1.5e6 }, { startUs: 1.5e6, endUs: 3e6, enter: { kind: 'black', lengthUs: 1.4e6 } }] };
    const { copy: fullCopy } = await media.plan(full);
    const { copied: fullCopied } = await media.export(full);
    await media.close();
    return [copy.possible, copy.patch, copied, fullCopy, fullCopied];
  }, edit), [true, true, true, { possible: false, because: 'transition', sound: 'encode' }, false]);
});

// A piece of another film in the upper right corner from frame 10 to 50, over the transition at 25 to 34.
const BOX = { x: 0.6, y: 0.1, width: 0.35, height: 0.5 };
const [LEFT, TOP, WIDE, HIGH] = [192, 18, 112, 90];
const PIECE = `crop=224:180:48:0,scale=${WIDE}:${HIGH}:flags=bicubic`; // what is seen of a file there
const lying = (more = {}, edit = {}) => ({ ...DISSOLVE, ...edit, over: [{ file: 2, startUs: 1.2 * S, endUs: 2.8 * S, atUs: 0.4 * S, box: BOX, ...more }] });

for (const [what, edit] of [['a transition', entering({ kind: 'push' })], ['a picture in the picture', lying({ radius: 0.2 })]]) test(`images lie on top of ${what}`, async () => {
  const names = ['a.mp4', 'b.mp4'];
  const [data, bare] = await page.run(async (names, edit) => {
    const engine = engines.ffmpeg;
    const medias = await Promise.all(names.map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join({ 1: medias[0], 2: medias[1] });
    const c = new OffscreenCanvas(80, 60).getContext('2d');
    c.fillStyle = '#fff';
    c.fillRect(0, 0, 80, 60);
    const out = [];
    for (const overlays of [[{ image: await createImageBitmap(c.canvas), x: 0.5, y: 1 / 3, width: 0.25, height: 1 / 3, fromUs: 0, untilUs: 9e6 }], []]) {
      out.push(await base64((await reel.export(edit, { copy: 'never', videoBitRate: 12e6, overlays })).file));
    }
    await reel.close();
    for (const media of medias) await media.close();
    return out;
  }, names, edit);
  await Promise.all([writeFile(join(dir, 'titled.mp4'), Buffer.from(data, 'base64')), writeFile(join(dir, 'bare.mp4'), Buffer.from(bare, 'base64'))]);
  const [titled, without] = await Promise.all([frames('titled.mp4'), frames('bare.mp4')]);
  assert.equal(titled.length, 60);
  for (let n = 22; n < 38; n++) {
    let [on, beside, most] = [0, 0, 0];
    for (let y = 0; y < H; y++) for (let x = 0; x < W; x++) {
      const is = titled[n][y * W + x];
      if (x >= 164 && x < 236 && y >= 64 && y < 116) on = Math.max(on, 235 - is);
      else if (x < 144 || x >= 256 || y < 44 || y >= 136) (beside += Math.abs(is - without[n][y * W + x])), most++;
    }
    assert.ok(on < 12 && beside / most < 2, `frame ${n}: ${on} on it, ${beside / most} beside it`);
  }
});

// Pictures of a colour each, which come at uneven times: every one tells which it is.
const uneven = async (name, off) => {
  await ffmpeg('-f', 'lavfi', '-i', `nullsrc=s=${W}x${H}:r=25:d=3,geq=lum='${off}+mod(N*67,150)+24*sin(X/20)':cb='96+mod(N*41,64)':cr='96+mod(N*23,64)'`, '-f', 'lavfi', '-i', 'sine=d=3', '-pix_fmt', 'yuv420p',
    '-c:v', 'mpeg4', '-q:v', '2', '-g', '12', '-c:a', 'aac', join(dir, `${name}-even.mp4`));
  await exported([`${name}-even.mp4`], { canvas: DISSOLVE.canvas, parts: [{ file: 1, startUs: 0, endUs: 3 * S }] }, `${name}-even264.mp4`, 'browser');
  // Up to 29 ms late, and each tenth one stays for three.
  const times = "setts=ts='(floor(N/10)*0.48+mod(N\\,10)*0.04+mod(N*37\\,30)/1000)/TB'";
  for (const kind of ['', '264']) await ffmpeg('-i', join(dir, `${name}-even${kind}.mp4`), '-c', 'copy', '-bsf:v', times, '-video_track_timescale', '1000', join(dir, `${name}${kind}.mp4`));
};

test('a transition is made of the pictures that the same edit has without it, also where these are covered and their times uneven', async () => {
  await uneven('one', 40);
  await uneven('two', 50);
  const rounds = Number(process.env.SIDES_ROUNDS) || 3;
  let seed = Number(process.env.SIDES_SEED) || 1;
  const random = () => (seed = (seed * 48271) % 2147483647) / 2147483647;
  const oneOf = (all) => all[Math.floor(random() * all.length)];
  const ms = (from, until) => 1000 * Math.round((from + random() * (until - from)) * 1000);
  const size = { fpsNum: 25, fpsDen: 1 };
  for (let round = 0; round < rounds; round++) {
    const files = random() < 0.5 ? ['one.mp4'] : ['one.mp4', 'two.mp4'];
    const parts = [0, 1, 2].map((i) => {
      const speed = oneOf([0.5, 1, 1, 2, 4]);
      const length = Math.min(3, (0.5 + random() * 0.7) * speed);
      const startUs = random() < 0.2 ? 0 : ms(0, 3.4 - length);
      const enter = i > 0 && { kind: oneOf(['dissolve', 'push', 'wipe']), from: oneOf(['right', 'left', 'top', 'bottom']), lengthUs: ms(0.1, 1) };
      return { file: 1 + (i % files.length), startUs, endUs: startUs + 1000 * Math.round(length * 1000), speed, ...(random() < 0.3 && { tilt: 5 }), ...(random() < 0.3 && { brightness: 0.2 }), ...(enter && { enter }) };
    });
    // Each begins or ends near a cut.
    const covers = parts.flatMap(({ file, startUs, endUs }, i) => [startUs, endUs].map((us, k) => {
      const at = Math.max(0, us + ms(-0.1, 0.1));
      return { file, ...(random() < 0.5 ? { startUs: Math.max(0, at - 3e5), endUs: at + 1000 } : { startUs: at, endUs: at + 3e5 }), x: 0.1 + 0.4 * k, y: 0.1 + 0.25 * i, width: 0.35, height: 0.2, look: 'plain', colour: k ? '#ffffff' : '#000000' };
    }));
    const edit = { canvas: DISSOLVE.canvas, parts, covers };
    const plain = { ...edit, parts: parts.map(({ enter, ...part }) => part) };
    const enters = entersOf(complete(edit, Object.fromEntries(files.map((_, i) => [i + 1, 3.7 * S]))), size);
    const numbers = enters.flatMap(({ first, end }) => Array.from({ length: end - first }, (_, k) => first + k));
    assert.ok(numbers.length > 0);
    // Up to the cut it is the first picture of the part that comes, and then the last one of the other.
    const wantedOf = (without) => (n) => {
      const { first, end, ...enter } = enters.find(({ first, end }) => n >= first && n < end);
      const cut = (first + end) / 2;
      return joined(without(Math.min(n, cut - 1)), without(Math.max(n, cut)), enter, n - first, end - first);
    };
    const check = (what, shown, wanted, most) => {
      const off = shown.map(([n, picture]) => [n, apart(picture, wanted(n))]);
      look(`${round}, ${what}`, off);
      assert.equal(off.length, numbers.length, what);
      for (const [n, { mean }] of off) assert.ok(mean < most, `${round}, ${what}, frame ${n}: ${mean}, ${JSON.stringify(edit)}`);
    };
    for (const by of ['ffmpeg', 'browser']) {
      const names = by === 'ffmpeg' ? files : files.map((name) => name.replace('.', '264.'));
      const [is, without] = [await exported(names, edit, `made-${by}.mp4`, by), await exported(names, plain, `made-plain-${by}.mp4`, by)];
      assert.deepEqual([is.fellBack, without.fellBack], [null, null]);
      const [made, bare] = await Promise.all([frames(`made-${by}.mp4`), frames(`made-plain-${by}.mp4`)]);
      check(`exported by ${by}`, numbers.map((n) => [n, made[n]]), wantedOf((n) => bare[n]), 4); // both have lost a little, each its own
    }
    for (const by of ['ffmpeg', 'filters', 'card']) {
      const names = by === 'ffmpeg' ? files : files.map((name) => name.replace('.', '264.'));
      const cuts = enters.flatMap(({ first, end }) => Array.from({ length: end - first }, (_, k) => first + k));
      const bare = new Map(await onScreen(names, plain, by, { numbers: cuts }));
      check(`single, ${by}`, await onScreen(names, edit, by, { numbers }), wantedOf((n) => bare.get(n)), 2);
    }
  }
});

const ON_CARD = Object.entries(CASES).filter(([, [files]]) => !files.includes('hdr.mkv'));

test('a transition is the same on the graphics card, whatever its parts are', async () => {
  for (const [what, [files, edit]] of ON_CARD) {
    const names = files.map((name) => name.replace('.', '264.'));
    const whole = complete(edit, Object.fromEntries(files.map((_, i) => [i + 1, 3 * S])));
    const numbers = entersOf(whole, { fpsNum: edit.canvas.fps, fpsDen: 1 }).flatMap(({ first, end }) => [first, (first + end) / 2 - 1, (first + end) / 2, end - 1]);
    const [card, filters] = [await onScreen(names, edit, 'card', { numbers }), await onScreen(names, edit, 'filters', { numbers })];
    const off = card.map(([n, picture], i) => [n, apart(picture, filters[i][1])]);
    look(`${what}, card`, off);
    for (const [n, { mean }] of off) assert.ok(mean <= 2, `${what}, frame ${n}: ${mean}`);
  }
});

/** Arms a fault in a worker of the engine `by`. */
const fail = async (by, who, fault) => (by === 'card' ? await cardPage() : page).run((by, who, fault) => {
  const call = engines[by][who];
  if (!call.worker) call.start();
  call.worker.postMessage(fault);
}, by, who, fault);

test('a decoder that dies in a transition, whichever it is, costs no picture', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const wanted = dissolved(...await Promise.all(names.map((name) => frames(name))));
  const check = (what, shown) => {
    const off = shown.map(([n, picture]) => [n, apart(picture, wanted(n))]);
    look(what, off);
    for (const [n, { mean }] of off) assert.ok(mean < 2, `${what}, frame ${n}: ${mean}`);
  };
  let [again, whole] = [0, 0];
  for (let of = 1; of <= 4; of++) {
    await fail('decoder', 'exporter', { fault: 'dies', after: 3, of });
    const done = await exported(names, DISSOLVE, 'died.mp4', 'decoder');
    again += done.fellBack !== null;
    const is = await frames('died.mp4');
    assert.equal(is.length, 60);
    check(`export, decoder ${of} dies`, is.map((picture, n) => [n, picture]));
    const off = await playedOff(async () => {
      await fail('filters', 'player', { fault: 'dies', after: 3, of });
      return onScreen(names, DISSOLVE, 'filters');
    }, wanted, ({ mean }) => mean < 2, 50);
    for (const [n, { mean }] of off) assert.ok(mean < 2, `played, decoder ${of} dies, frame ${n}: ${mean}`);
    whole += off.length >= 50;
    await fail('filters', 'screen', { fault: 'dies', after: 3, of });
    check(`single, decoder ${of} dies`, await onScreen(names, DISSOLVE, 'filters', { numbers: [27, 32] }));
  }
  for (const [by, who] of [['decoder', 'exporter'], ['filters', 'player'], ['filters', 'screen']]) await fail(by, who, { fault: 'dies', after: 1e9 }); // JSON has no Infinity
  assert.ok(again >= 3, `${again} exports made again`);
  assert.equal(whole, 4);
});

for (const what of ['a transition', 'a picture in the picture']) test(`a second picture that comes late for ${what} holds up neither the sound nor the first, and an export waits for it`, async () => {
  const isOver = what === 'a picture in the picture';
  // All of one file: its first decoder is for what is played, and the second for the pictures beside that.
  const [names, edit] = [['a264.mp4'], isOver ? { ...parted([[1, 0, 2.4]]), over: [{ file: 1, startUs: 1.6 * S, endUs: 2.2 * S, atUs: 1 * S, box: BOX }] } : parted([[1, 0, 1.2], [1, 1.8, 3]])];
  const a = await frames(names[0]);
  const above = isOver && (await frames(names[0], PIECE, WIDE * HIGH * 1.5));
  const wanted = isOver ? (n) => (n >= 25 && n < 40 ? laid(a[n], above[n + 15], {}) : a[n]) : dissolved(a, a.slice(35)); // the second part begins with picture 45
  const slow = { fault: 'slowly', ms: 150, of: 2 };
  await fail('decoder', 'exporter', slow);
  assert.equal((await exported(names, edit, 'waited.mp4', 'decoder')).fellBack, null);
  await fail('decoder', 'exporter', { fault: 'slowly', ms: 0, of: 0 });
  for (const [n, picture] of (await frames('waited.mp4')).entries()) ((off) => assert.ok(off.mean < (isOver ? 3 : 1.5), `frame ${n}: ${off.mean}, ${off.most}`))(apart(picture, wanted(n)));
  await fail('filters', 'player', { ...slow, ms: 600 });
  const { states, tookMs, joint, decoded } = await page.run(async (names, edit) => {
    const engine = engines.filters;
    const before = (await counts(engine, 'player')).decoded;
    const medias = await Promise.all(names.map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join({ 1: medias[0] });
    const states = [];
    let [from, joint] = [0, 0];
    await reel.play(edit, { onState: (state) => (states.push(state), state === 'playing' && (from = performance.now())), onPicture: (picture, us) => (picture.close(), joint += us >= 1e6 && us < 1.4e6) }).done;
    const tookMs = performance.now() - from;
    await reel.close();
    for (const media of medias) await media.close();
    return { states, tookMs, joint, decoded: (await counts(engine, 'player')).decoded - before };
  }, names, edit);
  await fail('filters', 'player', { fault: 'slowly', ms: 0, of: 0 });
  assert.ok(decoded >= 60, `the browser decoded ${decoded} pictures`); // not FFmpeg, which nothing slows down
  assert.deepEqual(states, ['playing', 'ended']);
  assert.ok(joint >= 5, `${joint} of the 10 pictures of the transition`);
  assert.ok(tookMs < 3400, `${tookMs} ms for 2400`);
});

test('what a transition, a picture in the picture or a zoom needed is closed behind it', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const film = parted(Array.from({ length: 8 }, (_, i) => [1 + (i % 2), 0.4 + 0.1 * i, 0.8 + 0.1 * i]));
  const plain = { ...film, parts: film.parts.map((part) => ({ ...part, enter: null })) };
  const over = Array.from({ length: 6 }, (_, i) => ({ file: 1 + (i % 2), startUs: 0.3 * S * i, endUs: 0.3 * S * (i + 1), atUs: 0.5 * S * i, box: BOX, radius: 0.1 }));
  const near = { ...film, zooms: Array.from({ length: 5 }, (_, i) => ({ fromUs: 0.5 * S * i, untilUs: 0.5 * S * i + (i % 2 ? 0.3 : 0.5) * S, x: 0.1 * i, y: 0.3, width: 0.4 })) };
  const r = await page.run(async (names, film, plain, over, near) => {
    const out = {};
    await Promise.all(['decoder', 'ffmpeg'].map(async (by) => {
      out[by] = {};
      for (const [what, edit, times] of [['plain', plain, 1], ['joint', film, 1], ['again', film, 3], ['over', { ...film, over }, 1], ['overAgain', { ...film, over }, 3], ['near', near, 1], ['nearAgain', near, 3]]) {
        const engine = new Engine({ prefer: by === 'ffmpeg' ? { decode: 'ffmpeg', encode: 'ffmpeg' } : { encode: 'ffmpeg', draw: 'ffmpeg' } });
        engine.exporter.start();
        const medias = await Promise.all(names.map(async (name) => engine.open(await bytes(name))));
        const reel = engine.join({ 1: medias[0], 2: medias[1] });
        for (let i = 0; i < times; i++) {
          await Promise.all([reel.export(edit, { copy: 'never' }), reel.play({ ...edit, parts: edit.parts.slice(0, 4) }, { onPicture: (picture) => picture.close() }).done]);
        }
        out[by][what] = await Promise.all(['exporter', 'player'].map((who) => counts(engine, who)));
        engine.close();
      }
    }));
    return out;
  }, names, film, plain, over, near);
  for (const [by, { plain, joint, again, over, overAgain, near, nearAgain }] of Object.entries(r)) for (const i of [0, 1]) {
    for (const one of [plain, joint, again, over, overAgain, near, nearAgain]) assert.deepEqual([one[i].decoders, one[i].held], [0, 0], by);
    assert.ok(joint[i].mostDecoders <= plain[i].mostDecoders + 2, `${by}: ${joint[i].mostDecoders} decoders, ${plain[i].mostDecoders} without`);
    assert.ok(over[i].mostDecoders <= plain[i].mostDecoders + 3, `${by}: ${over[i].mostDecoders} decoders, ${plain[i].mostDecoders} without`);
    assert.ok(overAgain[i].memoryBytes <= over[i].memoryBytes * 1.1, `${by}: ${overAgain[i].memoryBytes} bytes after three, ${over[i].memoryBytes} after one`);
    assert.ok(again[i].memoryBytes <= joint[i].memoryBytes * 1.1, `${by}: ${again[i].memoryBytes} bytes after three, ${joint[i].memoryBytes} after one`);
    assert.ok(nearAgain[i].memoryBytes <= near[i].memoryBytes * 1.1, `${by}: ${nearAgain[i].memoryBytes} bytes after three, ${near[i].memoryBytes} after one`);
  }
});

/** `below` with `above` on it, by the words of the README. */
function laid(below, above, { radius = 0, opacity = 1, light = 1 }) {
  const out = Float32Array.from(below);
  const [r, count] = [radius * Math.min(WIDE, HIGH), WIDE * HIGH];
  for (const [by, to, from] of [[1, 0, 0], [2, W * H, count], [2, W * H * 1.25, count * 1.25]]) {
    const [w, h] = [WIDE / by, HIGH / by];
    for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) {
      const [px, py] = [(x + 0.5) * by, (y + 0.5) * by];
      const [dx, dy] = [Math.max(0, r - Math.min(px, WIDE - px)), Math.max(0, r - Math.min(py, HIGH - py))];
      const much = opacity * (dx > 0 && dy > 0 ? Math.min(1, Math.max(0, (r - Math.hypot(dx, dy)) / by + 0.5)) : 1);
      const at = to + ((TOP / by + y) * W) / by + LEFT / by + x;
      const black = by === 1 ? 16 : 128;
      out[at] += (black + (above[from + y * w + x] - black) * light - out[at]) * much;
    }
  }
  return out;
}

/** What `lying` is to look like, frame by frame, of files that are joined by a dissolve. */
async function lain(names, how, scaler) {
  const [a, b, over] = await Promise.all([frames(names[0]), frames(names[1]), frames(names[1], PIECE.replace('bicubic', scaler), WIDE * HIGH * 1.5)]);
  const below = dissolved(a, b);
  return (n) => (n >= 10 && n < 50 ? laid(below(n), over[n + 20], how) : below(n));
}

const HOWS = [{}, { opacity: 0.5 }, { radius: 0.2 }, { radius: 0.5, opacity: 0.8 }];

test('a picture in the picture lies where it is to, with its corners, to the pixel', async () => {
  const names = ['a.mp4', 'b.mp4'];
  for (const how of HOWS) {
    const wanted = await lain(names, how, 'bilinear');
    const isRight = ({ mean, most }) => mean <= 1 && most <= 4;
    const off = await playedOff(() => onScreen(names, lying(how), 'ffmpeg', { planes: true }), wanted, isRight, 55);
    look(`over ${JSON.stringify(how)}`, off);
    assert.ok(off.length >= 55, `${off.length} of 60`);
    for (const [n, one] of off) assert.ok(isRight(one), `${JSON.stringify(how)}, frame ${n}: ${one.mean}, ${one.most}`);
  }
});

for (const by of ['ffmpeg', 'browser', 'decoder']) {
  test(`a picture in the picture is in an export, by ${by}`, async () => {
    const names = by === 'ffmpeg' ? ['a.mp4', 'b.mp4'] : ['a264.mp4', 'b264.mp4'];
    const how = { radius: 0.2, opacity: 0.8 };
    const done = await exported(names, lying(how), `over-${by}.mp4`, by);
    assert.equal(done.fellBack, null);
    const [wanted, is] = [await lain(names, how, 'bicubic'), await frames(`over-${by}.mp4`)];
    assert.equal(is.length, 60);
    const off = is.map((picture, n) => [n, apart(picture, wanted(n))]);
    look(`over, export by ${by}`, off);
    // What is so small and lively costs the encoder more than what lies below.
    for (const [n, { mean }] of off) assert.ok(mean < 2.5, `frame ${n}: ${mean}`);
  });
}

const OVERS = {
  ...Object.fromEntries(HOWS.map((how) => [JSON.stringify(how), lying(how)])),
  'in a fade of the whole': lying({ radius: 0.2, opacity: 0.8 }, { fadeOutUs: 1.6 * S }),
  'twice as fast, turned, larger and grey': lying({ endUs: 2.9 * S, speed: 2, tilt: 10, zoom: 2, look: 'mono' }),
  'one behind the other, the last beyond the end': lying({}, {}).over.length && {
    ...DISSOLVE, over: [{ file: 1, startUs: 0, endUs: 0.8 * S, atUs: 0.4 * S, box: BOX }, { file: 2, startUs: 0, endUs: 3 * S, atUs: 1.2 * S, box: { x: 0, y: 0, width: 1, height: 1 }, opacity: 0.5 }],
  },
};

test('a picture in the picture is the same on the graphics card, single, played and in an export', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const numbers = [9, 10, 25, 29, 30, 34, 49, 50, 59];
  for (const [what, edit] of Object.entries(OVERS)) {
    const [card, filters] = await Promise.all([onScreen(names, edit, 'card', { numbers }), onScreen(names, edit, 'filters', { numbers })]);
    await exported(names, edit, 'over.mp4', 'decoder');
    const is = await frames('over.mp4');
    const single = new Map(card);
    // The first half second from anywhere is made before the clock goes: a processor in place of a card is late with the rest.
    const played = [];
    for (const from of [8, 24, 47]) {
      const near = numbers.filter((n) => n >= from && n < from + 8);
      played.push(...await playedOff(() => onScreen(names, edit, 'card', { fromUs: (from * S) / 25, untilUs: ((from + 8) * S) / 25 }), (n) => near.includes(n) && single.get(n), ({ mean }) => mean <= 2, near.length));
    }
    for (const [how, off] of [['filters', card.map(([n, picture], i) => [n, apart(picture, filters[i][1])])], ['export', card.map(([n, picture]) => [n, apart(picture, is[n])])], ['played', played]]) {
      look(`over ${what}, card and ${how}`, off);
      assert.ok(off.length >= (how === 'played' ? 4 : numbers.length), `${what}, ${how}: ${off.length}`);
      for (const [n, { mean }] of off) assert.ok(mean <= 2, `${what}, ${how}, frame ${n}: ${mean}`);
    }
  }
});

test('a piece that covers all is what it is alone, with settings of its own and none of the edit', async () => {
  const [names, box] = [['a.mp4', 'b.mp4', 'hdr.mkv', 'tall.mp4'], { x: 0, y: 0, width: 1, height: 1 }];
  const [below, numbers] = [{ canvas: DISSOLVE.canvas, parts: [{ file: 1, startUs: 0, endUs: 2 * S }] }, [9, 10, 24, 39, 40]];
  const plain = await onScreen(names, below, 'ffmpeg', { numbers });
  for (const [file, more] of [[2, {}], [3, {}], [4, {}], [2, { look: 'warm', brightness: 0.2, zoom: 2, center: { x: 0.2, y: 0.8 }, tilt: 10 }], [2, { speed: 2, endUs: 2.8 * S }]]) {
    const piece = { file, startUs: 0.4 * S, endUs: 1.6 * S, ...more };
    const alone = await onScreen(names, { canvas: below.canvas, parts: [piece] }, 'ffmpeg', { numbers: [0, 14, 29] });
    const edit = { ...below, over: [{ ...piece, atUs: 0.4 * S, box }] };
    for (const [n, picture] of await onScreen(names, edit, 'ffmpeg', { numbers })) {
      const due = (n < 10 || n >= 40 ? plain : alone.map(([k, one]) => [k + 10, one])).find(([k]) => k === n)[1];
      const off = apart(picture, due);
      assert.ok(isExact(off), `file ${file} ${JSON.stringify(more)}, frame ${n}: ${off.mean}, ${off.most}`);
    }
  }
  const { parts, over } = lying();
  const graded = await onScreen(names, { ...below, parts, over: [{ ...over[0], box }], look: 'mono', zoom: 2, rotate: 2, flip: true }, 'ffmpeg', { numbers: [20] });
  const [[, own]] = await onScreen(names, { canvas: below.canvas, parts: [{ file: 2, startUs: 1.2 * S, endUs: 2.8 * S }] }, 'ffmpeg', { numbers: [10] });
  assert.ok(isExact(apart(graded[0][1], own)), 'the settings of the edit are for what lies below');
});

test('a picture in the picture changes neither the sound nor how long the film is, and is never a copy', async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const { over, ...plain } = lying({ endUs: 3 * S, atUs: 1.5 * S });
  const sound = async (name) => (await ffmpeg('-i', join(dir, name), '-map', '0:a', '-c', 'copy', '-f', 'framemd5', '-')).stdout.toString();
  const [without, done] = [await exported(names, plain, 'nothing-over.mp4'), await exported(names, { ...plain, over }, 'over.mp4')];
  assert.deepEqual([done.lengthUs, done.fellBack], [without.lengthUs, null]);
  assert.equal(await sound('over.mp4'), await sound('nothing-over.mp4'));
  assert.equal((await frames('over.mp4')).length, 60);
  assert.deepEqual(await page.run(async (box) => {
    const media = await engines.browser.open(await bytes('a264.mp4'));
    const edit = { over: [{ startUs: 0, endUs: 1e6, atUs: 1e6, box }] };
    const { copy } = await media.plan(edit);
    const { copied, lengthUs } = await media.export(edit);
    // When PiP covers > 60% of the clip, fall back to full re-encode with because: 'over'.
    const heavy = { over: [{ startUs: 0, endUs: 2.5e6, atUs: 0, box }] };
    const { copy: heavyCopy } = await media.plan(heavy);
    const { copied: heavyCopied } = await media.export(heavy);
    await media.close();
    return [copy.possible, copy.patch, copied, lengthUs, heavyCopy, heavyCopied];
  }, BOX), [true, true, true, 3 * S, { possible: false, because: 'over', sound: 'encode' }, false]);
});

for (const by of ['card', 'filters']) test(`who moves a picture in the picture waits for no decoder, however long it lay still, by ${by}`, async () => {
  const names = ['a264.mp4', 'b264.mp4'];
  const number = 30; // in the dissolve of what lies below, of which both are needed too
  const at = ((number + 0.5) * S) / 25;
  const place = (x, y, width = BOX.width) => ({ ...BOX, x, y, width });
  const moves = [{ box: place(0.1, 0.1) }, { box: place(0.2, 0.3), radius: 0.3 }, { box: place(0.2, 0.3), radius: 0.3, opacity: 0.4 }].map((how) => lying(how));
  const resized = lying({ box: { x: 0.1, y: 0.1, width: 0.7 * BOX.width, height: 0.7 * BOX.height }, opacity: 0.4 });
  const r = await (by === 'card' ? await cardPage() : page).run(async (names, by, at, edits) => {
    const engine = new Engine({ prefer: { draw: by === 'card' ? 'card' : 'ffmpeg' } });
    const medias = await Promise.all(names.map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join({ 1: medias[0], 2: medias[1] });
    const { width, height } = edits.first.canvas;
    const shown = async (edit, us = at, media = reel, quick = false) => {
      const picture = await media.frame(us, { edit, quick });
      const c = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
      c.drawImage(picture, 0, 0);
      picture.close();
      return base64(new Blob([c.getImageData(0, 0, width, height).data]));
    };
    const rested = async () => {
      for (let n = 0; n < 100; n++) {
        await new Promise((resolve) => setTimeout(resolve, 50));
        const now = await counts(engine, 'screen');
        if (now.decoders + now.held === 0) return now;
      }
      throw new Error('a decoder stays');
    };
    const out = { moved: [] };
    await shown(edits.first);
    out.before = await rested();
    for (const edit of edits.moves) out.moved.push(await shown(edit));
    out.after = await counts(engine, 'screen');
    out.quick = await shown(edits.resized, at, reel, true);
    out.afterQuick = await counts(engine, 'screen');
    out.resized = await shown(edits.resized);
    out.afterSize = await counts(engine, 'screen');
    // The graphics card goes: what was kept went with it, and is made anew.
    await shown(edits.moves[1]);
    out.beforeBlank = await counts(engine, 'screen');
    engine.screen.worker.postMessage({ fault: 'blank' });
    out.blank = await shown(edits.moves[0]);
    out.afterBlank = await counts(engine, 'screen');
    // Also where both pictures are new, and only the canvas is an old one.
    engine.screen.worker.postMessage({ fault: 'blank' });
    out.blankLater = await shown(edits.moves[0], at + 24e4); // behind the dissolve, which has a canvas of its own
    // Another moment, and back: never the old picture.
    out.other = await shown(edits.moves[0], at + 4e4);
    out.back = await shown(edits.moves[0]);
    // Of many that were asked for at once only the last comes, whatever the others left behind.
    const many = edits.moves.map((edit, i) => reel.frame(at + 4e4 * i, { edit }).then((picture) => (picture?.close(), picture !== null)));
    out.last = await shown(edits.moves[2]);
    out.many = await Promise.all(many);
    // Once none lies there its decoder goes, and what is kept of it: then it has to be decoded again, and nothing else.
    const before = 0.7e6; // the transition: what that needs goes at rest anyway
    out.anew = [];
    for (const isRested of [true, false]) {
      await shown(edits.first, before);
      if (isRested) await rested();
      await shown(edits.none, before);
      const { decoded } = await rested();
      await shown(edits.none, before);
      const none = (await counts(engine, 'screen')).decoded - decoded;
      await shown(edits.first, before);
      out.anew.push([none, (await counts(engine, 'screen')).decoded - decoded]);
    }
    // A file by itself, whose edit does not say how large its pictures become.
    const small = async (engine) => {
      const alone = await engine.open(await bytes(names[0]));
      const of = async (width) => shown({ over: [{ startUs: 0, endUs: 2e6, atUs: 0, box: { x: 0, y: 0, width, height: width } }] }, 1e6, alone);
      return [engine === other ? null : await of(0.4), await of(0.2)][1];
    };
    const other = new Engine({ prefer: { draw: by === 'card' ? 'card' : 'ffmpeg' } });
    out.isSmallSame = (await small(engine)) === (await small(other));
    other.close();
    engine.close();
    return out;
  }, names, by, at, { first: lying(), moves, resized, none: { ...lying(), over: [] } });
  const fresh = async (edit, n = number) => (await onScreen(names, edit, by, { numbers: [n] }))[0][1];
  const check = async (what, data, edit, n) => {
    const { mean, most } = apart(yuvOf(Buffer.from(data, 'base64')), await fresh(edit, n));
    assert.ok(mean === 0 && most === 0, `${what}: ${mean}, ${most}`);
  };
  for (const [i, edit] of moves.entries()) await check(`move ${i}`, r.moved[i], edit);
  await check('smaller', r.resized, resized);
  const quick = apart(yuvOf(Buffer.from(r.quick, 'base64')), await fresh(resized));
  assert.ok(quick.mean > 0 && quick.mean < 1, `quick: ${quick.mean}`);
  assert.deepEqual([r.afterQuick.decoded, r.afterQuick.drawn, r.afterQuick.copied], [r.after.decoded, r.after.drawn, r.after.copied], 'only stretched');
  await check('after the card went', r.blank, moves[0]);
  await check('another moment, after the card went', r.blankLater, moves[0], number + 6);
  await check('another moment', r.other, moves[0], number + 1);
  await check('back', r.back, moves[0]);
  await check('the last of many', r.last, moves[2]);
  assert.deepEqual([r.after.decoded, r.after.drawn, r.after.copied, r.after.decoders], [r.before.decoded, r.before.drawn, r.before.copied, 0], 'nothing was made anew for a move');
  if (by === 'card') assert.deepEqual([r.afterSize.decoded, r.afterSize.drawn], [r.after.decoded, r.after.drawn + 1], 'only drawn once for another size');
  assert.ok(r.afterBlank.drawn + r.afterBlank.ffmpegMs > r.beforeBlank.drawn + r.beforeBlank.ffmpegMs, 'nothing old is shown once the card went');
  for (const [none, anew] of r.anew) assert.ok(none === 0 && anew > 0, `${none}, ${anew}`);
  assert.ok(r.isSmallSame, 'a file by itself');
});

test('what is kept of a picture in the picture goes with its file, with another one in its place and when something plays', async () => {
  const names = ['a264.mp4', 'b264.mp4', 'film264.mp4'];
  const r = await page.run(async (names, canvas, box) => {
    const engine = new Engine({ prefer: { draw: 'ffmpeg' } });
    const medias = await Promise.all(names.map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join({ 1: medias[0], 2: medias[1] });
    const by = (file, x = 0) => ({ canvas, parts: [{ file: 1, startUs: 0, endUs: 2e6 }], over: [{ file, startUs: 0, endUs: 2e6, atUs: 0, box: { ...box, x } }] });
    const ask = async (media, edit) => {
      const picture = await Promise.race([media.frame(1e6, { edit }), new Promise((_, reject) => setTimeout(() => reject(new Error('no picture ever comes')), 20_000))]);
      picture.close();
      return counts(engine, 'screen');
    };
    const until = async (is) => {
      for (let n = 0; n < 100; n++) {
        const now = await counts(engine, 'screen');
        if (is(now)) return now;
        await new Promise((resolve) => setTimeout(resolve, 50));
      }
      return counts(engine, 'screen');
    };
    const out = {};
    // A file by itself with a canvas goes the way of joined ones.
    const alone = ({ over: [{ file, ...over }], parts: [{ startUs, endUs }] }) => ({ canvas, parts: [{ startUs, endUs }], over: [over] });
    const first = await ask(medias[0], alone(by(1)));
    out.alone = (await ask(medias[0], alone(by(1, 0.2)))).decoded - first.decoded;
    out.aloneKept = first.bitmaps;
    await ask(medias[0], { ...alone(by(1)), over: [] });
    out.none = (await until(({ bitmaps }) => bitmaps === 0)).bitmaps;
    // Another file lies there: that of the one before is closed, so that it is decoded again.
    await ask(reel, by(2));
    await until(({ decoders }) => decoders === 0);
    await ask(reel, by(1));
    const { decoded } = await until(({ decoders }) => decoders === 0);
    out.back = (await ask(reel, by(2))).decoded - decoded;
    // A file that was added later takes its pictures along.
    reel.add(3, medias[2]);
    out.added = (await ask(reel, by(3))).bitmaps;
    await medias[2].close();
    out.closed = (await until(({ bitmaps }) => bitmaps === 0)).bitmaps;
    // What plays has the memory.
    out.again = (await ask(reel, by(2))).bitmaps;
    const playback = reel.play(by(2), { onPicture: (picture) => picture.close() });
    out.playing = (await until(({ bitmaps }) => bitmaps === 0)).bitmaps;
    playback.stop();
    engine.close();
    return out;
  }, names, DISSOLVE.canvas, BOX);
  assert.ok(r.back > 0, `${r.back} pictures decoded for the file that came back`);
  assert.deepEqual({ ...r, back: 1 }, { alone: 0, aloneKept: 2, none: 0, back: 1, added: 2, closed: 0, again: 2, playing: 0 });
});

test('closing the file of a picture in the picture ends what plays with it, and nothing else', async () => {
  assert.deepEqual(await page.run(async (edit) => {
    const engine = engines.filters;
    const medias = await Promise.all(['a264.mp4', 'b264.mp4'].map(async (name) => engine.open(await bytes(name))));
    const reel = engine.join({ 1: medias[0], 2: medias[1] });
    const why = (error) => error.reason;
    const under = { canvas: edit.canvas, parts: edit.parts.slice(0, 1) };
    const over = { ...under, over: [{ ...edit.over[0], atUs: 0 }] };
    let shown;
    const first = new Promise((resolve) => (shown = resolve));
    const playback = reel.play(over, { onPicture: (picture) => (picture.close(), shown()) });
    await first;
    const asked = reel.frame(0, { edit: over }).then((picture) => (picture.close(), 'there'), why);
    await medias[1].close();
    const out = [await playback.done.catch(why), await asked, await reel.frame(0, { edit: over }).catch(why)];
    const picture = await reel.frame(0, { edit: under });
    out.push(picture.width ?? picture.displayWidth);
    picture.close();
    out.push(await reel.play(under, { onPicture: (picture) => picture.close() }).done);
    await reel.close();
    await medias[0].close();
    return out;
  }, lying()), ['stopped', 'cancelled', 'closed', W, 'ended']);
});

// Nearer to one piece, from there to another one in the middle of the dissolve, and back.
const NEARER = {
  ...DISSOLVE,
  zooms: [{ fromUs: 0.4 * S, untilUs: 1.2 * S, x: 0.6, y: 0.5, width: 0.4, easeUs: 0.24 * S }, { fromUs: 1.2 * S, untilUs: 2.2 * S, x: 0.1, y: 0.05, width: 0.3, easeUs: 0.32 * S }],
};

/**
 * How far the dots of a picture are from where they are to be when `view` is seen of the film's: `[to the right, downwards]` in
 * pixels of the canvas, for each that is seen whole. `dots` moved on `k` times, and have as `much` of their light as they had.
 */
function dotsOff(picture, view, dots, k = 0, much = 1) {
  const scale = 1 / (2 * view.width);
  const half = 11 * scale; // with less light than this there is nothing left of a dot
  const all = [];
  const places = (first, from, size) => {
    const out = [];
    for (let at = (first % EVERY) - EVERY; at < 2 * size + EVERY; at += EVERY) out.push((at - from * 2 * size) * scale);
    return out.filter((at) => at > half && at < size - half);
  };
  for (const y of places(dots.y + 0.5 - k, view.y, H)) for (const x of places(dots.x + 0.5 - 2 * k, view.x, W)) {
    let [sum, right, down] = [0, 0, 0];
    for (let row = Math.ceil(y - half - 0.5); row + 0.5 < y + half; row++) for (let column = Math.ceil(x - half - 0.5); column + 0.5 < x + half; column++) {
      const light = Math.max(0, dots.sign * (picture[row * W + column] - 118) - 12 * much);
      sum += light;
      right += light * (column + 0.5 - x);
      down += light * (row + 0.5 - y);
    }
    all.push(sum > 300 * much * scale * scale ? [right / sum, down / sum] : [Infinity, Infinity]);
  }
  return all;
}

/** How far the dots of frame `n` of `NEARER` are at most from where `viewAt` has them: those of each file that are to be seen. */
function nearerOff(n, picture) {
  const view = viewAt(NEARER.zooms, (n * S) / 25);
  const t = Math.min(1, Math.max(0, (n - 24) / 11));
  // Of a fainter one the noise of the encoder counts for more. In the middle, two frames show both.
  const all = [[LIGHT, playedOfA(n), 1 - t], [DARK, playedOfB(n), t]].filter(([, , much]) => much > 0.45).map((dots) => dotsOff(picture, view, ...dots));
  const most = all.some((some) => some.length === 0) ? Infinity : Math.max(...all.flat().map((off) => Math.hypot(...off)));
  return { mean: most, most };
}

for (const by of ['ffmpeg', 'browser', 'decoder']) {
  test(`a zoom shows its piece of each frame of an export, both of a transition, by ${by}`, async () => {
    const names = by === 'ffmpeg' ? ['light.mp4', 'dark.mp4'] : ['light264.mp4', 'dark264.mp4'];
    const done = await exported(names, NEARER, `nearer-${by}.mp4`, by);
    assert.equal(done.fellBack, null);
    const is = await frames(`nearer-${by}.mp4`);
    assert.equal(is.length, 60);
    const off = is.map((picture, n) => [n, nearerOff(n, picture)]);
    look(`nearer, export by ${by}`, off);
    for (const [n, { most }] of off) assert.ok(most < 0.3, `frame ${n}: ${most} pixels`);
  });
}

for (const by of ['ffmpeg', 'filters', 'card']) {
  test(`a zoom shows the same piece on the screen, by ${by}`, async () => {
    const names = by === 'ffmpeg' ? ['light.mp4', 'dark.mp4'] : ['light264.mp4', 'dark264.mp4'];
    const isRight = ({ most }) => most < 0.3;
    const check = (what, off) => {
      look(`nearer, ${what} by ${by}`, off);
      for (const [n, { most }] of off) assert.ok(isRight({ most }), `${what}, frame ${n}: ${most} pixels`);
    };
    const numbers = Array.from({ length: 30 }, (_, i) => 2 * i + (i % 2));
    check('single', (await onScreen(names, NEARER, by, { numbers })).map(([n, picture]) => [n, nearerOff(n, picture)]));
    const played = await measured(() => onScreen(names, NEARER, by), nearerOff, isRight, 50);
    check('played', played);
    assert.ok(played.length >= 50, `${played.length} of 60`);
    const later = await measured(() => onScreen(names, NEARER, by, { fromUs: 1.28 * S }), nearerOff, isRight, 20);
    check('played from within', later);
    assert.equal(later[0][0], 32);
  });
}

for (const [what, by, fault, least, healed] of [
  ['the graphics card goes away', 'card', { fault: 'gone', after: 8 }, 20],
  ['the graphics card is slow', 'card', { fault: 'slow-card', ms: 100 }, 6, { ms: 0 }],
  ['a decoder dies', 'filters', { fault: 'dies', after: 5, of: 1 }, 20],
  ['the decoder is slow', 'filters', { fault: 'slowly', ms: 70 }, 5, { ms: 0, of: 0 }],
  ['FFmpeg is slow', 'filters', { fault: 'slow', ms: 120 }, 5, { ms: 0 }],
  ['what FFmpeg makes comes slowly to the page', 'filters', { fault: 'slow-out', ms: 120 }, 5, { ms: 0 }],
]) {
  test(`where ${what}, a zoom shows the piece of the moment with each picture that comes`, async () => {
    // Pictures that move on, two a second, and one for all of it.
    for (const [name, speed] of [['light264.mp4', 1], ['stays264.mp4', 1], ['stays264.mp4', 0.25]]) {
      const isMoving = name === 'light264.mp4';
      const edit = { canvas: NEARER.canvas, parts: [{ file: 1, startUs: 0, endUs: 1.6 * speed * S, speed }], zooms: NEARER.zooms };
      const came = new Set();
      for (let again = 0; again < 5 && came.size < least; again++) {
        if (fault.fault === 'gone') await (await cardPage()).run(() => (engines.card.close(), (engines.card = new Engine({ prefer: { draw: 'card' } })), null)); // no worker trusts one for ever
        await fail(by, 'player', fault);
        let last = 0;
        const off = (await onScreen([name], edit, by)).map(([n, picture]) => {
          const view = viewAt(edit.zooms, (n * S) / 25);
          const offOf = (k) => Math.max(...dotsOff(picture, view, LIGHT, k).map((off) => Math.hypot(...off)));
          // Where pictures were left out, the one before them stays.
          let [k, most] = [n, Infinity];
          for (; k >= last && most > 0.3; k--) most = offOf(isMoving ? k : 0);
          last = isMoving ? k + 1 : 0;
          return [n, { mean: isMoving ? n - last : 0, most }];
        });
        look(`${what}, ${name} at ${speed}: pictures behind, pixels`, off);
        for (const [n, { most }] of off) assert.ok(most > 0 && most < 0.3, `${name} at ${speed}, frame ${n}: ${most} pixels`);
        for (const [n] of off) came.add(n);
      }
      if (healed) await fail(by, 'player', { fault: fault.fault, ...healed });
      assert.ok(came.size >= least, `${name} at ${speed}: ${came.size} pictures`);
    }
  });
}

/** That all in all the dots of the pictures `shown` are where they are to be, and from each to the next moved as far as they are to. */
function evenly(what, shown, zooms) {
  const views = shown.map(([n]) => viewAt(zooms, (n * S) / 25));
  const offs = shown.map(([, picture], i) => {
    const all = dotsOff(picture, views[i], LIGHT);
    return [0, 1].map((i) => all.reduce((sum, off) => sum + off[i], 0) / all.length);
  });
  const uneven = offs.slice(1).map((off, n) => Math.hypot(off[0] - offs[n][0], off[1] - offs[n][1]));
  if (process.env.LOOK) console.log(what, 'off', offs.map((off) => Math.hypot(...off).toFixed(3)).join(' '), 'uneven', uneven.map((v) => v.toFixed(3)).join(' '));
  // A tenth of a pixel of the canvas or, where those are larger, of the film, whose encoder leaves no dot quite where it was.
  for (const [i, off] of offs.entries()) assert.ok(Math.hypot(...off) < 0.1 * Math.max(1, 1 / (2 * views[i].width)), `${what}, frame ${shown[i][0]}: ${off}`);
  for (const [i, off] of uneven.entries()) assert.ok(off < 0.05, `${what}, from frame ${shown[i][0]} to the next: ${off} pixels too much or too little`);
}

test('a slow zoom goes on evenly from frame to frame, also over a picture that stays for long', async () => {
  const zooms = [{ fromUs: 0, untilUs: 2.4 * S, x: 0.06, y: 0.02, width: 0.9, easeUs: 0.8 * S }];
  // Two pictures a second, and here not even one.
  const edit = { canvas: DISSOLVE.canvas, parts: [{ file: 1, startUs: 0, endUs: 0.72 * S, speed: 0.3 }], zooms };
  const numbers = Array.from({ length: 22 }, (_, n) => n);
  for (const by of ['filters', 'card']) evenly(by, await onScreen(['stays264.mp4'], edit, by, { numbers }), zooms);
});

test('where bars lie beside a picture, its edges go as evenly in a zoom as what is in it, in HDR too', async () => {
  const zooms = [{ fromUs: 0, untilUs: 2.4 * S, x: 0.06, y: 0.02, width: 0.9, easeUs: 0.8 * S }];
  const numbers = Array.from({ length: 22 }, (_, n) => n);
  const CASES = [['grey264.mp4', 'filters'], ['grey264.mp4', 'card'], ['grey-pq.mkv', 'filters'], ['grey-hlg.mkv', 'filters']];
  for (const fit of ['whole', 'blur']) for (const [name, by] of CASES) {
    const edit = { canvas: DISSOLVE.canvas, parts: [{ file: 1, startUs: 0, endUs: S, fit }], zooms };
    const shown = await onScreen([name], edit, by, { numbers });
    for (const side of ['left', 'right']) {
      const at = (picture, x) => Array.from({ length: H }, (_, y) => picture[y * W + (side === 'left' ? x : W - 1 - x)]).reduce((a, b) => a + b) / H;
      // Both are the same all over, since the film is plain and so is what lies blurred behind it.
      const [bar, film] = [at(shown[0][1], 2), at(shown[0][1], W / 2)];
      const near = Math.max(0.05, 2 / (film - bar)); // of blurred bars the film is only some twenty levels away
      // How much of the film is there, so many pixels from that side.
      const lightAt = (picture, x) => (at(picture, x) - bar) / (film - bar);
      const edgeAt = (picture, about) => {
        const at = Math.floor(about);
        const inside = (lightAt(picture, at + 3) + lightAt(picture, at + 4) + lightAt(picture, at + 5)) / 3;
        return at + 2 - [-2, -1, 0, 1].reduce((sum, x) => sum + lightAt(picture, at + x) / inside, 0);
      };
      const first = Array.from({ length: W / 2 }, (_, x) => x).find((x) => lightAt(shown[0][1], x) > 0.9); // all is seen there: it lies on a whole one
      const off = shown.map(([n, picture]) => {
        const { x, width } = viewAt(zooms, (n * S) / 25);
        const wanted = side === 'left' ? ((first / W - x) / width) * W : W - (((W - first) / W - x) / width) * W;
        return edgeAt(picture, wanted) - wanted;
      });
      if (process.env.LOOK) console.log(`${name}, ${fit}, ${by}, ${side} edge from ${first}, ${film} beside ${bar}:`, off.map((v) => v.toFixed(3)).join(' '));
      assert.ok(first > 100, `${first}`);
      for (const [n, v] of off.entries()) assert.ok(Math.abs(v) < 0.1, `${name}, ${fit}, ${by}, ${side} edge in frame ${n}: ${v} pixels`);
      for (const [n, v] of off.slice(1).entries()) assert.ok(Math.abs(v - off[n]) < near, `${name}, ${fit}, ${by}, ${side} edge from frame ${n} to the next: ${v - off[n]} pixels too much or too little`);
    }
  }
});

test('from one zoom to the next that meets it, within one part, the picture goes straight and evenly, on the screen as in an export', async () => {
  const zooms = [{ fromUs: 0.2 * S, untilUs: 1.2 * S, x: 0.6, y: 0.5, width: 0.4 }, { fromUs: 1.2 * S, untilUs: 2.2 * S, x: 0.1, y: 0.05, width: 0.3 }];
  const edit = { canvas: DISSOLVE.canvas, parts: [{ file: 1, startUs: 0, endUs: 0.768 * S, speed: 0.32 }], zooms };
  const numbers = Array.from({ length: 34 }, (_, n) => 12 + n); // from the first piece, where it stays, to where it has long been on the second
  const shown = {};
  for (const by of ['filters', 'card']) evenly(by, (shown[by] = await onScreen(['stays264.mp4'], edit, by, { numbers })), zooms);
  for (const by of ['ffmpeg', 'browser']) {
    const { fellBack } = await exported([by === 'ffmpeg' ? 'stays.mp4' : 'stays264.mp4'], edit, `meeting-${by}.mp4`, by);
    assert.equal(fellBack, null);
    const is = await frames(`meeting-${by}.mp4`);
    assert.equal(is.length, 60);
    const off = numbers.map((n) => {
      const all = dotsOff(is[n], viewAt(zooms, (n * S) / 25), LIGHT);
      const most = all.length === 0 ? Infinity : Math.max(...all.map((off) => Math.hypot(...off)));
      return [n, { mean: most, most }];
    });
    look(`meeting, export by ${by}`, off);
    for (const [n, { most }] of off) assert.ok(most < 0.3, `export by ${by}, frame ${n}: ${most} pixels`);
    if (by === 'browser') for (const [way, pictures] of Object.entries(shown)) {
      const apartBy = pictures.map(([n, picture]) => [n, apart(picture, is[n])]);
      look(`meeting, ${way} and the export`, apartBy);
      for (const [n, { mean }] of apartBy) assert.ok(mean < 1, `${way}, frame ${n}: ${mean} from the export`);
    }
  }
});

/** How much is left of the light and dark of the star's spokes where it is so many pixels of the canvas from one light one to the next. */
function contrastAt(picture, pixels) {
  const [r, steps] = [(24 * pixels) / (2 * Math.PI), 24 * 40];
  let [a, b] = [0, 0];
  for (let i = 0; i < steps; i++) {
    const turn = (2 * Math.PI * i) / steps;
    const [x, y] = [W / 2 + r * Math.cos(turn) - 0.5, H / 2 + r * Math.sin(turn) - 0.5];
    const [column, row] = [Math.floor(x), Math.floor(y)];
    const [right, down] = [x - column, y - row];
    const line = (row) => picture[row * W + column] * (1 - right) + picture[row * W + column + 1] * right;
    const light = line(row) * (1 - down) + line(row + 1) * down;
    a += light * Math.cos(24 * turn);
    b += light * Math.sin(24 * turn);
  }
  return (2 * Math.hypot(a, b)) / steps / 70;
}

test('a zoom from half the size of the film to twice of it never becomes sharper, nor less sharp all at once, and leaves no seams', async () => {
  const slow = {
    canvas: DISSOLVE.canvas, parts: [{ file: 1, startUs: 0, endUs: 3 * S, speed: 0.3 }],
    zooms: [{ fromUs: 0, untilUs: 9.6 * S, x: 0.375, y: 0.375, width: 0.25, easeUs: 3.2 * S }],
  };
  const numbers = Array.from({ length: 82 }, (_, n) => n);
  for (const by of ['filters', 'card']) {
    const shown = await onScreen(['star264.mp4'], slow, by, { numbers });
    for (const pixels of [10, 7, 5]) {
      const all = shown.map(([, picture]) => contrastAt(picture, pixels));
      if (process.env.LOOK) console.log(by, pixels, all.map((v) => v.toFixed(3)).join(' '));
      assert.ok(all[0] > 0.8 && Math.max(...all) < 1.02 * all[0], `${by}: from ${all[0]} to ${Math.max(...all)}`);
      for (const [n, now] of all.slice(1).entries()) assert.ok(now > 0.95 * all[n], `${by}, spokes ${pixels} pixels apart, from frame ${n} to the next: ${all[n]}, ${now}`);
    }
    // From 60 to 180, 40 pixels of the film from its left.
    for (const width of [0.25, 0.3, 0.4]) {
      const [[, picture]] = await onScreen(['star264.mp4'], { ...slow, zooms: [{ fromUs: 0, untilUs: 3 * S, x: 0, y: 0.3, width, easeUs: 0 }] }, by, { numbers: [10] });
      const light = Array.from({ length: W }, (_, x) => Array.from({ length: H }, (_, y) => picture[y * W + x]).reduce((a, b) => a + b, 0) / H);
      const at = Math.round((40 / (2 * W) / width) * W);
      const [dark, bright] = [60 - Math.min(...light.slice(at - 15, at)), Math.max(...light.slice(at, at + 15)) - 180];
      if (process.env.LOOK) console.log(by, width, dark.toFixed(1), bright.toFixed(1));
      assert.ok(dark < 7 && bright < 7, `${by}, ${width} of the frame: an edge from 60 to 180 is ${dark} darker and ${bright} lighter beside it`);
    }
  }
});

test('an export hands on what FFmpeg shows of each frame, and outside of its zooms the very pictures it has without them', async () => {
  const names = ['a264.mp4', 'b264.mp4', 'tall264.mp4', 'stays264.mp4'];
  const { canvas } = DISSOLVE;
  const zooms = [{ fromUs: 0.4 * S, untilUs: 1.2 * S, x: 0.6, y: 0.5, width: 0.4, easeUs: 0.24 * S }, { fromUs: 1.2 * S, untilUs: 2 * S, x: 0.1, y: 0, width: 0.6 }];
  const cases = {
    'a dissolve': { ...DISSOLVE, zooms },
    'other speeds, and a picture that stays': { canvas, parts: [{ file: 1, startUs: 0, endUs: 0.4 * S, speed: 0.5 }, { file: 4, startUs: 0, endUs: 0.4 * S, speed: 0.4 }, { file: 2, startUs: 0, endUs: 1.2 * S, speed: 2 }], zooms },
    'bars, blurred and not, turned, tilted and in other colours': {
      canvas, parts: [{ file: 3, startUs: 0, endUs: 0.8 * S, fit: 'blur', look: 'warm' }, { file: 3, startUs: S, endUs: 1.6 * S, fit: 'whole', tilt: 9 }, { file: 1, startUs: 0, endUs: S, zoom: 1.4, center: { x: 0.2, y: 0.7 } }],
      rotate: 2, flip: true, saturation: 1.4, fadeOutUs: S, zooms,
    },
  };
  for (const [what, edit] of Object.entries(cases)) {
    const { zooms, ...without } = edit;
    const r = await page.run(async (names, edits) => {
      const engine = new Engine({ prefer: { draw: 'ffmpeg' } });
      const reel = engine.join(Object.fromEntries(await Promise.all(names.map(async (name, i) => [i + 1, await engine.open(await bytes(name))]))));
      const { width, height } = edits[0].canvas;
      const c = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
      const sumOf = async (picture) => {
        c.drawImage(picture, 0, 0);
        picture.close();
        return [...new Uint32Array(await crypto.subtle.digest('SHA-256', c.getImageData(0, 0, width, height).data))].join();
      };
      const out = { exported: [], shown: [] };
      engine.exporter.start();
      engine.exporter.worker.postMessage({ fault: 'pictures' });
      for (const edit of edits) {
        const made = [];
        const listen = ({ data }) => {
          if (data.fault === 'encoded' && data.picture.codedWidth === width) made.push(createImageBitmap(data.picture).then((bitmap) => (data.picture.close(), bitmap)));
        };
        engine.exporter.worker.addEventListener('message', listen);
        const { fellBack } = await reel.export(edit, { copy: 'never' });
        engine.exporter.worker.removeEventListener('message', listen);
        if (fellBack !== null) throw new Error(fellBack);
        const sums = [];
        for (const picture of made) sums.push(await sumOf(await picture));
        out.exported.push(sums);
      }
      for (let n = 0; n < out.exported[0].length; n++) out.shown.push(await sumOf(await reel.frame((n * 1e6) / 25, { edit: edits[0], maxWidth: width, maxHeight: height })));
      engine.close();
      return out;
    }, names, [edit, without]);
    const [zoomed, plain] = r.exported;
    assert.deepEqual([zoomed.length, plain.length], [r.shown.length, r.shown.length], what);
    const isNear = (n) => viewAt(zooms, (n * S) / 25).width < 1;
    const isJoint = (n) => edit.parts.some(({ enter }) => enter) && n > 24 && n < 35; // both ways round their sums a little differently there
    const unlike = zoomed.flatMap((sum, n) => (sum === r.shown[n] || isJoint(n) ? [] : [n]));
    const changed = zoomed.flatMap((sum, n) => (sum === plain[n] ? [n] : []));
    if (process.env.LOOK) console.log(`${what}: ${zoomed.length} frames, unlike what is shown ${unlike}, the same without the zooms ${changed}`);
    assert.deepEqual(unlike, [], `${what}: unlike what is shown`);
    assert.deepEqual(zoomed.flatMap((sum, n) => (!isNear(n) && sum !== plain[n] ? [n] : [])), [], `${what}: changed outside of the zooms`);
    assert.ok(zoomed.filter((sum, n) => isNear(n) && sum !== plain[n]).length > 30, what);
  }
});
