// The covers of an edit in a real browser; see engine.test.mjs for what it needs. What is to be covered is painted in two colours
// that nothing else in the films has, magenta and green: together they are grey, so nothing is left of them once they are blurred
// or made to blocks. A cover holds from the last microsecond of the first picture that has them until the first of the last one.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { copyFile, mkdir, mkdtemp, rename, rm, stat, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { ENTERS, entersOf, framesUntil, FROM, LATER_US } from '../src/edit.js';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 30 });
const S = 1e6;
const [W, H] = [640, 384];
const FRAME = S / 25;
const SECRET = { left: 64, top: 96, right: 352, bottom: 336, first: 20, last: 54 }; // in the pictures as they are stored
// What the card has drawn is seen in two ways: as the browser hands it over, and read back as in Firefox on a Mac, which CI leaves out.
const ON_CARD = process.env.COVERS_CI ? ['card'] : ['card', 'read'];
const MAC_FIREFOX = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10.15; rv:162.0) Gecko/20100101 Firefox/162.0';
let dir, server, chrome, page, withCard;

// Red and blue go up and down against each other over a green that is as much as their mean. They are weak, since a picture has its
// colours by twos: beside a black bar there is some of them without their light.
const RAMP = '80*X/640+8+8*sin(2*PI*Y/96)';
const PLAIN = [`80+${RAMP}`, '128', `176-(${RAMP})`];
const GREY = Array(3).fill(`80+${RAMP}`); // for films whose numbers are no colours of sRGB, of which only a grey stays one
const [SDR, PQ, HLG] = [['bt709', 'bt709', 'bt709'], ['bt2020', 'smpte2084', 'bt2020nc'], ['bt2020', 'arib-std-b67', 'bt2020nc']]; // primaries, transfer, matrix
const WITHIN = { box: 'between(X,64,351)*between(Y,96,335)', round: 'lt(hypot((X+0.5-208)/144,(Y+0.5-216)/120),1)' };
const SQUARES = 'mod(floor(X/8)+floor(Y/8),2)';
const still = (rgb, seconds) => ['-f', 'lavfi', '-i', `nullsrc=s=${W}x${H}:r=25:d=0.04,format=gbrp,geq=r='${rgb[0]}':g='${rgb[1]}':b='${rgb[2]}',loop=-1:1,setpts=N/25/TB,trim=duration=${seconds}`];

/** A film with the colours in the box or the ellipse of SECRET, in pictures `first` to `last`, by FFmpeg's `ffv1`. */
const film = (name, { shape = 'box', pixels = 'yuv420p', seconds = 3, first = SECRET.first, last = SECRET.last, rgb = PLAIN, colours = SDR } = {}) => ffmpeg(
  ...still(rgb, seconds), ...still(rgb.map((c, i) => `if(${WITHIN[shape]},255*${i === 1 ? SQUARES : `(1-${SQUARES})`},${c})`), seconds),
  '-f', 'lavfi', '-i', `aevalsrc=0.4*sin(2*PI*t*400):s=48000:d=${seconds}`,
  '-filter_complex', `[0][1]overlay=format=gbrp:enable='between(n,${first},${last})',scale=out_color_matrix=${colours[2].replace('nc', '')}:out_range=tv,format=${pixels},setparams=color_primaries=${colours[0]}:color_trc=${colours[1]}:colorspace=${colours[2]}[v]`,
  '-map', '[v]', '-map', '2', '-c:v', 'ffv1', '-g', '12', '-c:a', 'flac', join(dir, name));

async function onceIn(tag, files, make) {
  const shared = process.env.CLAIMS ? join(process.env.CLAIMS, tag) : null;
  if (!shared) return make();
  const ready = join(shared, '.ready');
  const failed = join(shared, '.failed');
  try {
    await mkdir(shared);
  } catch (e) {
    if (e.code !== 'EEXIST') throw e;
    const deadline = Date.now() + 90_000;
    while (true) {
      try { await stat(ready); break; } catch {}
      try {
        await stat(failed);
        throw new Error(`shared fixture ${tag} failed to build`);
      } catch (fe) {
        if (fe?.code !== 'ENOENT') throw fe;
      }
      if (Date.now() > deadline) throw new Error(`shared fixture ${tag} timed out`);
      await new Promise((r) => setTimeout(r, 100));
    }
    await Promise.all(files.map((f) => copyFile(join(shared, f), join(dir, f))));
    return;
  }
  try {
    await make();
    await Promise.all(files.map((f) => copyFile(join(dir, f), join(shared, f))));
    await writeFile(join(shared, '.ready.tmp'), 'ok');
    await rename(join(shared, '.ready.tmp'), ready);
  } catch (err) {
    await writeFile(join(shared, '.failed.tmp'), String(err?.stack ?? err)).catch(() => {});
    await rename(join(shared, '.failed.tmp'), failed).catch(() => {});
    throw err;
  }
}

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-covers-'));
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu', '--autoplay-policy=no-user-gesture-required'] });
  page = await enginePage(chrome);
  await onceIn('fixtures-base', ['box.mkv', 'round.mkv', 'wide.mkv', 'deep.mkv', 'small.mkv', 'box.mp4', 'round.mp4', 'small.mp4', 'turned.mp4'], async () => {
    await Promise.all([
      ffmpeg('-f', 'lavfi', '-i', 'color=c=gray:s=320x192:r=25:d=0.2', '-c:v', 'ffv1', join(dir, 'small.mkv')),
      film('box.mkv'), film('round.mkv', { shape: 'round' }), film('wide.mkv', { pixels: 'yuv422p' }), film('deep.mkv', { shape: 'round', pixels: 'yuv420p10le' }),
    ]);
    for (const name of ['box', 'round', 'small']) await exported(`${name}.mkv`, {}, `${name}.mp4`, { copy: 'never', videoBitRate: 12e6 }, 'browser');
    await ffmpeg('-display_rotation', '90', '-i', join(dir, 'box.mp4'), '-c', 'copy', join(dir, 'turned.mp4'));
  });
});

after(async () => {
  await Promise.all([chrome?.close(), withCard?.then(({ chrome }) => chrome.close())]);
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

/** A page with an engine for each way. `shown(way, name, edit, moments, box)`: how much of the colours is left in each still. */
async function enginePage(chrome) {
  const page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    const by = { browser: {}, inside: { decode: 'ffmpeg' }, filters: { draw: 'ffmpeg' }, card: { draw: 'card' } };
    window.engines = Object.fromEntries(Object.entries(by).map(([name, prefer]) => [name, new Engine({ prefer })]));
    window.opened = {};
    window.open = (by, name) => (opened[`${by} ${name}`] ??= fetch(`/media/${name}`).then((r) => r.blob()).then((blob) => engines[by].open(blob)));
    window.filmOf = async (by, names) => (names.length === 1 ? open(by, names[0]) : engines[by].join(Object.fromEntries(await Promise.all(names.map(async (name, i) => [i + 1, await open(by, name)])))));
    window.base64 = (blob) => new Promise((resolve) => {
      const reader = new FileReader();
      reader.onload = () => resolve(reader.result.slice(reader.result.indexOf(',') + 1));
      reader.readAsDataURL(blob);
    });
    window.pixels = (picture) => {
      const [width, height] = [picture.displayWidth ?? picture.width, picture.displayHeight ?? picture.height];
      const ctx = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
      ctx.drawImage(picture, 0, 0);
      picture.close();
      return ctx.getImageData(0, 0, width, height);
    };
    // The rest of the films has green right between red and blue: 1 is one of the colours, 0 nothing of them.
    window.left = ({ data, width }) => {
      let [most, at] = [0, 0];
      for (let i = 0; i < data.length; i += 4) {
        const much = Math.abs((data[i] + data[i + 2]) / 2 - data[i + 1]);
        if (much > most) [most, at] = [much, i >> 2];
      }
      return { left: most / 255, x: at % width, y: Math.floor(at / width) };
    };
    window.numberOf = ({ data, width, height }, { x, y, width: w, height: h }) => {
      const isLight = (bit) => data[(Math.floor((y + h / 12) * height) * width + Math.floor((x + ((bit + 0.5) * w) / 10) * width)) * 4 + 1] > 128;
      return Array.from({ length: 10 }, (_, bit) => (isLight(bit) ? 2 ** bit : 0)).reduce((a, b) => a + b);
    };
    window.coloursOf = ({ data, width, height }, places) => places.map(([x, y]) => [...data.subarray((Math.floor(y * height) * width + Math.floor(x * width)) * 4).subarray(0, 3)]);
  });
  return page;
}

/** A Chrome whose graphics card is the same everywhere. */
const cardPage = async () => {
  withCard ??= launch({ args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist', '--autoplay-policy=no-user-gesture-required'] }).then(async (chrome) => {
    const page = await enginePage(chrome);
    if (ON_CARD.includes('read')) {
      await page.run((as) => {
        const Real = Worker;
        window.Worker = class extends Real {
          constructor(url, options) {
            super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
          }
        };
        engines.read = new Engine({ prefer: { draw: 'card' } });
        for (const who of ['screen', 'player']) {
          engines.read[who].start();
          engines.read[who].worker.postMessage({ fault: 'named', as });
        }
        window.Worker = Real;
      }, MAC_FIREFOX);
    }
    // Chrome <=158 on SwiftShader tints the bottom row (y = H - 1) of 4:2:0 VideoFrame textures green on gl.texImage2D
    // (zero-chroma border read, fixed in Chrome 159), even on secret-free frames: those that Chrome decoded itself, which
    // have two more rows than are shown. On Linux that is every film; on a Mac only a small one, and the system decodes one
    // as large as box.mp4. So look at a bare secret-free frame of each. When one has that exact 1-row green tint, measure
    // only the magenta half of the checkerboard on this page (every covered block is 50% pure magenta), keeping the 0.15
    // threshold unchanged.
    const tintedBottomRow = await page.run(async (threshold) => {
      let [greenBot, greenBody, magentaAll] = [0, 0, 0];
      for (const name of ['box.mp4', 'small.mp4']) {
        const bare = pixels(await (await open('card', name)).frame(0, { edit: {}, maxWidth: 640, maxHeight: 640 }));
        const last = (bare.height - 1) * bare.width * 4;
        for (let i = 0; i < bare.data.length; i += 4) {
          const diff = (bare.data[i] + bare.data[i + 2]) / 2 - bare.data[i + 1];
          if (diff > magentaAll) magentaAll = diff;
          if (i >= last) greenBot = Math.max(greenBot, -diff);
          else greenBody = Math.max(greenBody, -diff);
        }
      }
      if (greenBot / 255 > threshold && greenBody / 255 <= 0.05 && magentaAll / 255 <= 0.05) {
        window.left = ({ data, width }) => {
          let [most, at] = [0, 0];
          for (let i = 0; i < data.length; i += 4) {
            const much = (data[i] + data[i + 2]) / 2 - data[i + 1];
            if (much > most) [most, at] = [much, i >> 2];
          }
          return { left: most / 255, x: at % width, y: Math.floor(at / width) };
        };
        return { greenBot: +(greenBot / 255).toFixed(4), greenBody: +(greenBody / 255).toFixed(4), magentaAll: +(magentaAll / 255).toFixed(4) };
      }
      return null;
    }, NOTHING);
    if (tintedBottomRow) {
      console.log(`covers.test: card SwiftShader tints bare bottom row green (${JSON.stringify(tintedBottomRow)}); measuring magenta half on card while keeping ${NOTHING} across all pixels`);
    }
    return { chrome, page };
  });
  return (await withCard).page;
};
const pageOf = (by) => (ON_CARD.includes(by) ? cardPage() : page);

async function exported(name, edit, out, options = {}, by = 'browser') {
  const { data, ...done } = await page.run(async (name, edit, by, options) => {
    const media = await open(by, name);
    const { file, ...done } = await media.export(edit, options);
    return { ...done, data: await base64(file) };
  }, name, edit, by, options);
  await writeFile(join(dir, out), Buffer.from(data, 'base64'));
  return done;
}

/** How much of the colours is left in each picture of a file, `[{ left, x, y }]`, which FFmpeg opens with `how`. */
async function leftIn(name, ...how) {
  const { stdout: size } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'stream=width,height', '-of', 'csv=p=0', join(dir, name)]);
  const [width, height] = size.trim().split(',').map(Number);
  const { stdout } = await ffmpeg('-noautorotate', ...how, '-i', join(dir, name), '-an', '-fps_mode', 'passthrough', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-');
  const all = [];
  for (let from = 0; from < stdout.length; from += width * height * 3) {
    let [most, at] = [0, 0];
    for (let i = 0; i < width * height; i++) {
      const o = from + i * 3;
      const much = Math.abs((stdout[o] + stdout[o + 2]) / 2 - stdout[o + 1]);
      if (much > most) [most, at] = [much, i];
    }
    all.push({ left: most / 255, x: at % width, y: Math.floor(at / width) });
  }
  return all;
}

/** The cover for SECRET, in the picture as it is shown: turned `quarters` times clockwise. */
function coverOf(quarters, more = {}) {
  let [left, top, right, bottom, w, h] = [SECRET.left, SECRET.top, SECRET.right, SECRET.bottom, W, H];
  for (let i = 0; i < quarters; i++) [left, top, right, bottom, w, h] = [h - bottom, left, h - top, right, h, w];
  return {
    startUs: (SECRET.first + 1) * FRAME - 1, endUs: SECRET.last * FRAME + 1,
    x: left / w, y: top / h, width: (right - left) / w, height: (bottom - top) / h, ...more,
  };
}

const FILMS = [{ name: 'box.mp4' }, { name: 'round.mp4', shape: 'round' }, { name: 'turned.mp4', isTurned: true }, { name: 'wide.mkv' }, { name: 'deep.mkv', shape: 'round' }];
const rotationOf = (name) => page.run(async (name) => {
  const { info } = await open('browser', name);
  return info.streams[info.video].rotation;
}, name);

const range = (from, until) => Array.from({ length: until - from }, (_, i) => from + i);
/** The same numbers from 0 to 1 for the same `seed`. */
const randomFrom = (seed) => () => {
  seed = (seed + 0x6d2b79f5) | 0;
  let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
  t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
  return ((t ^ (t >>> 14)) >>> 0) / 2 ** 32;
};

/** Any edit that moves, cuts and turns the pictures, but leaves their colours alone. */
function anyEdit(random) {
  const pick = (...all) => all[Math.floor(random() * all.length)];
  const between = (from, until) => from + random() * (until - from);
  const parts = Array.from({ length: pick(1, 2, 3, 4) }, (_, i) => {
    const startUs = Math.round(between(0, 2.4) * S);
    return {
      startUs, endUs: Math.round(Math.min(3 * S, startUs + between(0.3, 1.4) * S)), speed: pick(1, 1, 0.5, 2, 1.3), fit: pick('fill', 'whole', 'blur'),
      zoom: pick(1, 1, between(1, 3)), center: { x: random(), y: random() }, tilt: pick(0, 0, between(-20, 20)),
      ...(i > 0 && random() < 0.7 && { enter: { kind: pick(...ENTERS), lengthUs: Math.round(between(0.1, 0.8) * S), from: pick(...FROM) } }),
    };
  });
  const lengthUs = parts.reduce((sum, { startUs, endUs, speed }) => sum + (endUs - startUs) / speed, 0);
  const zooms = random() < 0.5 ? null : [{ fromUs: 0.1 * lengthUs, untilUs: between(0.5, 0.9) * lengthUs, x: random(), y: random(), width: between(0.25, 0.8), easeUs: pick(0, 0.2 * S, 0.6 * S) }];
  const box = () => ({ x: between(0, 0.4), y: between(0, 0.4), width: between(0.3, 0.6), height: between(0.3, 0.6) });
  const over = random() < 0.6 ? null : [{
    startUs: 0.5 * S, endUs: between(1, 2.6) * S, atUs: between(0, 0.4) * lengthUs, speed: pick(1, 1.7), box: box(), radius: pick(0, 0.3), opacity: pick(1, 0.7),
    enter: pick(null, { kind: 'pop' }, { kind: 'slide' }), leave: pick(null, { kind: 'pop' }, { kind: 'slide' }), move: pick(null, box()),
  }];
  return { parts, zooms, over, aspect: pick(null, null, 9 / 16, 1, 16 / 9), rotate: pick(0, 0, 1, 2, 3), flip: random() < 0.3 };
}

const NOTHING = 0.15; // blocks have some more of the one colour than of the other
// What plays on a slow machine may still show what was due up to so many pictures before.
const LATE = 10;
const upTo = (n, late) => Array.from({ length: late + 1 }, (_, i) => n - i);
const said = (name, all) => {
  const most = all.reduce((a, b) => (b.left > a.left ? b : a));
  if (process.env.LOOK) console.log(name, most.left.toFixed(3), `#${all.indexOf(most)} at ${most.x},${most.y} of ${all.length}`);
};

for (const { name, shape = 'box' } of FILMS) test(`whatever is done to ${name}, nothing is seen of what is covered`, async () => {
  const quarters = (await rotationOf(name)) / 90;
  const random = randomFrom(FILMS.findIndex((one) => one.name === name) + 1);
  const isInside = name.endsWith('.mkv');
  await exported(name, {}, `bare-${name}.mp4`, { copy: 'never', shortSide: 360, videoBitRate: 8e6 });
  const bare = await leftIn(`bare-${name}.mp4`);
  assert.deepEqual(bare.map(({ left }) => left > 0.7), bare.map((_, n) => n >= SECRET.first && n <= SECRET.last)); // they are there
  const rounds = Number(process.env.COVERS_ROUNDS) || 8;
  const ci = Boolean(process.env.COVERS_CI);
  const shortSide = ci ? 240 : 360;
  const maxBox = ci ? 320 : 640;
  const momentCount = ci ? 3 : 10;
  for (let i = 0; i < rounds; i++) {
    const looks = { shape, look: ['blocks', 'blur', 'plain'][i % 3], strength: 1 + (i % 2) + (i % 4 === 3 ? 1 : 0) };
    const edit = { ...anyEdit(random), covers: [coverOf(quarters, looks)] };
    const what = `${name} ${i} ${JSON.stringify(edit)}`;
    const out = `any-${name}-${i}.mp4`;
    await exported(name, edit, out, { copy: 'never', shortSide, videoBitRate: 8e6 });
    const made = await leftIn(out);
    said(`${name} ${i} exported`, made);
    assert.ok(made.length > 5, what);
    assert.deepEqual(made.map((one, n) => ({ n, ...one })).filter(({ left }) => left > NOTHING), [], what);
    const lengthUs = edit.parts.reduce((sum, { startUs, endUs, speed }) => sum + (endUs - startUs) / speed, 0);
    const moments = Array.from({ length: momentCount }, () => random() * (lengthUs - 1));
    for (const by of isInside ? ['inside'] : [...ON_CARD, 'filters', 'inside']) {
      const shown = await (await pageOf(by)).run(async (by, name, edit, moments, maxBox) => {
        const media = await open(by, name);
        const all = [];
        for (const us of moments) for (const quick of [false, true]) all.push({ us, quick, ...left(pixels(await media.frame(us, { edit, maxWidth: maxBox, maxHeight: maxBox, quick }))) });
        await media.thumbnails(moments, ({ atUs, bitmap }) => all.push({ thumbnail: atUs, ...left(pixels(bitmap)) }), { edit });
        return all;
      }, by, name, edit, moments, maxBox);
      said(`${name} ${i} ${by}`, shown);
      assert.equal(shown.length, 3 * moments.length, `${by} ${what}`);
      assert.deepEqual(shown.filter(({ left }) => left > NOTHING), [], `${by} ${what}`);
    }
  }
});

test('nothing is seen of it while it plays, on the card and without it', async () => {
  const edit = {
    parts: [{ startUs: 0.5 * S, endUs: 1.4 * S, fit: 'blur' }, { startUs: 1 * S, endUs: 2.4 * S, speed: 1.3, zoom: 1.4, enter: { kind: 'push', lengthUs: 0.4 * S, from: 'left' } }],
    over: [{
      startUs: 0.7 * S, endUs: 2 * S, atUs: 0.2 * S, box: { x: 0.5, y: 0.5, width: 0.4, height: 0.4 }, radius: 0.2,
      enter: { kind: 'pop' }, move: { x: 0.05, y: 0.4, width: 0.55, height: 0.55 }, leave: { kind: 'slide' },
    }],
    zooms: [{ fromUs: 0.6 * S, untilUs: 1.5 * S, x: 0.05, y: 0.2, width: 0.5, easeUs: 0.3 * S }], aspect: 1,
  };
  const ci = Boolean(process.env.COVERS_CI);
  for (const [by, name] of [...ON_CARD.flatMap((by) => [[by, 'round.mp4'], [by, 'turned.mp4']]), ['filters', 'round.mp4'], ['inside', 'deep.mkv']]) for (const isBare of ci && !(by === 'card' && name === 'round.mp4') ? [false] : [false, true]) {
    const quarters = (await rotationOf(name)) / 90;
    const covers = [coverOf(quarters, { shape: name === 'turned.mp4' ? 'box' : 'round', look: 'blur', strength: 1 })];
    const all = { ...edit, ...(quarters > 0 && { parts: edit.parts.map((part) => ({ ...part, fit: 'whole' })) }), ...(!isBare && { covers }) };
    const playBox = process.env.COVERS_CI ? 320 : 480;
    const shown = await (await pageOf(by)).run(async (by, name, edit, playBox) => {
      const media = await open(by, name);
      const all = [];
      const playing = media.play(edit, { maxWidth: playBox, maxHeight: playBox, onPicture: (picture, us) => all.push({ us, ...left(pixels(picture)) }) });
      await playing.done;
      return all;
    }, by, name, all, playBox);
    said(`${name} plays ${by}${isBare ? ', bare' : ''}`, shown);
    assert.ok(shown.length > 8, `${by} ${name}: ${shown.length} pictures`);
    if (isBare) assert.ok(shown.some(({ left }) => left > 0.7), `${by} ${name}`);
    else assert.deepEqual(shown.filter(({ left }) => left > NOTHING), [], `${by} ${name}`);
  }
});

/** The pictures of a file as FFmpeg decodes them, those too that its edit lists hide; each by its sum. */
async function sumsOf(name) {
  const { stdout } = await run('ffmpeg', ['-v', 'error', '-ignore_editlist', '1', '-i', join(dir, name), '-an', '-fps_mode', 'passthrough', '-f', 'framemd5', '-'], { maxBuffer: 1 << 26 });
  return stdout.split('\n').filter((line) => line && !line.startsWith('#')).map((line) => line.split(',').at(-1).trim());
}

/**
 * A film of 12 s, which the browser has encoded, with the colours in the pictures 130 to 150. The last of these is a key picture,
 * where a stretch that is copied may begin: so it shows when a cover is taken to end too early.
 */
const long = () => (made.long ??= (async () => {
  await film('long.mkv', { seconds: 12, first: 130, last: 150 });
  await exported('long.mkv', {}, 'long.mp4', { copy: 'never', videoBitRate: 8e6 });
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=flags', '-of', 'csv=p=0', join(dir, 'long.mp4')]);
  assert.match(stdout.split('\n')[150], /^K/, 'picture 150 is no key picture');
})());
const made = {};
const LONG_COVER = coverOf(0, { startUs: 131 * FRAME - 1, endUs: 150 * FRAME + 1 });

test('a film that is covered for a moment is made anew only there, and none of its packets has what was covered', async () => {
  await long();
  const whole = await sumsOf('long.mp4');
  for (const [name, edit, pictures] of [
    ['at once', {}, 300],
    ['cut', { parts: [{ startUs: 0.52 * S, endUs: 5.6 * S }, { startUs: 6 * S, endUs: 12 * S }] }, 277],
    ['with a transition', { parts: [{ startUs: 0, endUs: 9 * S }, { startUs: 9.4 * S, endUs: 12 * S, enter: { kind: 'push', lengthUs: 0.4 * S } }] }, 290],
  ]) {
    const done = await exported('long.mp4', { covers: [LONG_COVER], ...edit }, 'partly.mp4');
    assert.deepEqual([name, done.copied, done.patch, done.sound, done.fellBack], [name, true, true, 'copy', null]);
    const [made, sums] = await Promise.all([leftIn('partly.mp4', '-ignore_editlist', '1'), sumsOf('partly.mp4')]);
    said(`${name}, ${(done.encodedUs / S).toFixed(2)} s anew`, made);
    assert.equal(sums.length, pictures, name);
    assert.deepEqual(made.filter(({ left }) => left > NOTHING), [], name);
    const isOwn = new Set(whole);
    const copied = sums.filter((sum) => isOwn.has(sum)).length;
    assert.ok(copied >= pictures - (done.encodedUs / FRAME) - 1, `${name}: ${copied} of ${sums.length} as they were, ${done.encodedUs} us anew`);
    assert.ok(done.encodedUs < 5.5 * S, `${name}: ${done.encodedUs}`);
  }
  // Of what is not in the video nothing is covered.
  const without = await exported('long.mp4', { covers: [LONG_COVER], parts: [{ startUs: 0, endUs: 5 * S }, { startUs: 6.4 * S, endUs: 12 * S }] }, 'without.mp4');
  assert.deepEqual([without.copied, without.patch ?? false], [true, false]);
  assert.deepEqual((await leftIn('without.mp4', '-ignore_editlist', '1')).filter(({ left }) => left > NOTHING), []);
});

/** Red, green and blue of `[x, y]` in each picture of a file, for each of `places`: `[[[r, g, b], …], …]`. */
async function coloursAt(name, places, ...how) {
  const { stdout: size } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'stream=width,height', '-of', 'csv=p=0', join(dir, name)]);
  const [width, height] = size.trim().split(',').map(Number);
  const { stdout } = await ffmpeg('-noautorotate', ...how, '-i', join(dir, name), '-an', '-fps_mode', 'passthrough', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-');
  const all = [];
  for (let from = 0; from < stdout.length; from += width * height * 3) {
    all.push(places.map(([x, y]) => [...stdout.subarray(from + (Math.floor(y * height) * width + Math.floor(x * width)) * 3).subarray(0, 3)]));
  }
  return all;
}

const isNear = (a, b, most) => a.every((value, i) => Math.abs(value - b[i]) <= most);
/** Plain green, which no film here has, in a place of its own for each of `spans`, `[from, until]`: so it tells which of them are there. */
const greens = (spans) => spans.map(([startUs, endUs], i) => ({ startUs, endUs, x: 0.7 + (i % 2) * 0.15, y: (i >> 1) * 0.25, width: 0.1, height: 0.15, look: 'plain', colour: '#00ff00' }));
const middleOf = ({ x, y, width, height }) => [x + width / 2, y + height / 2];
const isGreen = ([r, g, b]) => g > 200 && r < 60 && b < 60;
const SEEN = [...ON_CARD, 'filters', 'inside'].map((by) => [by, () => pageOf(by)]); // each way to a still

test('stripes at the edges and in the corners are gone, however near one looks', async () => {
  // Black and white by turns, two pixels each, down in the upper half of the film and across in the lower one.
  await ffmpeg('-f', 'lavfi', '-i', `nullsrc=s=${W}x${H}:r=25:d=1,format=gray,geq=lum='255*lt(mod(if(lt(Y,192),X,Y),4),2)',scale=out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709`,
    '-c:v', 'ffv1', join(dir, 'stripes.mkv'));
  await exported('stripes.mkv', { canvas: { width: W, height: H, fps: 25 } }, 'stripes.mp4', { copy: 'never', videoBitRate: 40e6 });
  const places = [[0, 0, 0.25, 0.25], [0.75, 0, 0.25, 0.25], [0, 0.75, 0.25, 0.25], [0.75, 0.75, 0.25, 0.25], [0.375, 0, 0.25, 0.2], [0.375, 0.8, 0.25, 0.2], [0, 0.4, 0.2, 0.2], [0.8, 0.4, 0.2, 0.2]];
  for (const look of ['blur', 'blocks']) for (const strength of [1, 3]) {
    const covers = places.map(([x, y, width, height]) => ({ startUs: 0, endUs: S, x, y, width, height, look, strength }));
    // As a whole, and so large that one of the covers fills all of it.
    const edits = [{ covers }, ...places.slice(0, 4).map(([x, y, width]) => ({ covers, zooms: [{ fromUs: 0, untilUs: S, x, y, width, easeUs: 0 }] })),
      { covers, parts: [{ startUs: 0, endUs: S, zoom: 4, center: { x: 0, y: 0 } }] }];
    for (const [by, on] of SEEN) {
      const spreads = await (await on()).run(async (by, edits, places) => {
        const media = await open(by, 'stripes.mp4');
        const spread = ({ data, width, height }, [x, y, w, h]) => {
          let [least, most] = [255, 0];
          for (let r = Math.round(y * height); r < Math.round((y + h) * height); r++) for (let c = Math.round(x * width); c < Math.round((x + w) * width); c++) {
            const value = data[(r * width + c) * 4 + 1];
            least = Math.min(least, value);
            most = Math.max(most, value);
          }
          return [least, most];
        };
        const out = [];
        for (const [i, edit] of edits.entries()) {
          const shown = pixels(await media.frame(0.5e6, { edit, maxWidth: 640, maxHeight: 640 }));
          for (const place of i === 0 ? places : [[0, 0, 1, 1]]) out.push(spread(shown, place));
          if (i === 0) out.push(spread(shown, [0.3, 0.3, 0.4, 0.4]));
        }
        return out;
      }, by, edits, places);
      const [bare] = spreads.splice(places.length, 1);
      const what = `${look} ${strength} ${by}: ${spreads.join(' ')}`;
      if (process.env.LOOK) console.log(what, 'bare', bare);
      assert.ok(bare[0] < 60 && bare[1] > 200, `what is not covered stays: ${bare}`);
      // A block holds half a stripe more of the one or the other.
      assert.ok(spreads.every(([least, most]) => least > (look === 'blur' ? 100 : 80) && most < (look === 'blur' ? 156 : 176)), what);
    }
  }
});

test('a cover holds for each picture that is on screen in any of its time, and for no other', async () => {
  await exported('box.mkv', {}, 'box.mp4', { copy: 'never', videoBitRate: 12e6 });
  const length = 75 * FRAME;
  const spans = [[0, 1], [0, FRAME], [FRAME - 1, FRAME + 1], [2 * FRAME, 3 * FRAME], [10 * FRAME + 13, 12 * FRAME - 7], [30 * FRAME, 30 * FRAME + 1], [length - 1, length], [70 * FRAME + 1, 10 * length]];
  const covers = greens(spans);
  const places = covers.map(middleOf);
  const due = Array.from({ length: 75 }, (_, n) => spans.map(([from, until]) => from < (n + 1) * FRAME && until > n * FRAME));
  for (const by of ['browser', 'inside']) {
    await exported('box.mp4', { covers }, 'times.mp4', { copy: 'never', videoBitRate: 12e6 }, by);
    assert.deepEqual((await coloursAt('times.mp4', places)).map((all) => all.map(isGreen)), due, by);
  }
  const moments = [0, 1, 2, 3, 9, 10, 11, 12, 29, 30, 31, 69, 70, 71, 73, 74];
  for (const [by, on] of SEEN) {
    const shown = await (await on()).run(async (by, covers, moments, places) => {
      const media = await open(by, 'box.mp4');
      const all = [];
      for (const n of moments) all.push(coloursOf(pixels(await media.frame(n * 40000 + 20000, { edit: { covers }, maxWidth: 640, maxHeight: 640 })), places));
      return all;
    }, by, covers, moments, places);
    assert.deepEqual(shown.map((all) => all.map(isGreen)), moments.map((n) => due[n]), by);
  }
});

test('a picture that stays is covered for as long as it does, also where the part begins later than the cover ends', async () => {
  // Pictures at 0, 0.48, 0.52, 2, 2.04 and 2.96 s: the third stays for longest.
  await ffmpeg(...still(PLAIN, 3), '-vf', "select='not(n)+eq(n,12)+eq(n,13)+eq(n,50)+eq(n,51)+eq(n,74)',scale=out_color_matrix=bt709,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709",
    '-fps_mode', 'passthrough', '-c:v', 'ffv1', join(dir, 'stays.mkv'));
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts_time', '-of', 'csv=p=0', join(dir, 'stays.mkv')]);
  const times = stdout.trim().split('\n').map((line) => Math.round(parseFloat(line) * S));
  const [third, fourth] = times.slice(2);
  assert.ok(fourth - third > S, `${times}`);
  const covers = [{ startUs: third + 0.4 * S, endUs: third + 0.5 * S, x: 0.25, y: 0.25, width: 0.5, height: 0.5, look: 'plain', colour: '#00ff00' }];
  const parts = [{ startUs: third + 0.7 * S, endUs: times.at(-1) }];
  await exported('stays.mkv', { covers, parts, canvas: { width: W, height: H, fps: 25 } }, 'stays.mp4', { copy: 'never' });
  const made = (await coloursAt('stays.mp4', [[0.5, 0.5]])).map(([middle]) => isGreen(middle));
  const until = Math.round((fourth - parts[0].startUs) / FRAME);
  assert.deepEqual(made, made.map((_, n) => n < until), `${times}`);
  for (const [us, isOn] of [[third - FRAME / 2, false], [third, true], [fourth - FRAME / 2, true], [fourth, false]]) {
    const [middle] = await page.run(
      async (us, covers) => coloursOf(pixels(await (await open('inside', 'stays.mkv')).frame(us, { edit: { covers }, maxWidth: 640, maxHeight: 640 })), [[0.5, 0.5]]), us, covers);
    assert.equal(isGreen(middle), isOn, `${us} of ${times}: ${middle}`);
  }
});

test('the first picture of a film whose sound begins earlier is on screen from the start on, and is covered as such', async () => {
  const at = (name) => join(dir, name);
  await film('ahead.mkv', { seconds: 1, first: 30, last: 30 });
  await exported('ahead.mkv', {}, 'ahead.mp4', { copy: 'never', videoBitRate: 12e6 });
  await ffmpeg('-f', 'lavfi', '-i', 'sine=d=1.4', '-itsoffset', '0.48', '-i', at('ahead.mp4'), '-map', '0', '-map', '1:v', '-c:v', 'copy', '-c:a', 'aac', at('late.mp4'));
  // One is over before there is any picture, one is there with the first one, and one with the second.
  const covers = greens([[0, 0.1 * S], [0.48 * S, 0.48 * S + 1], [0.52 * S, 0.52 * S + 1]]);
  const places = covers.map(middleOf);
  const [FIRST, SECOND, REST] = [[true, true, false], [false, false, true], [false, false, false]];
  const ci = Boolean(process.env.COVERS_CI);
  for (const [name, startUs, endUs] of [['whole', 0, 1.4 * S], ['from later on', 0.28 * S, 1.4 * S], ['before there is a picture', 0.12 * S, 0.32 * S]]) {
    const edit = { covers, parts: [{ startUs, endUs }] };
    const numbers = Array.from({ length: Math.round((endUs - startUs) / FRAME) }, (_, n) => n);
    const due = numbers.map((n) => [FIRST, SECOND, REST][Math.min(2, Math.max(0, Math.round(startUs / FRAME) + n - 12))]);
    for (const by of ['browser', 'inside']) {
      await exported('late.mp4', edit, 'late-out.mp4', { copy: 'never', ...(ci && { shortSide: 240 }), videoBitRate: 12e6 }, by);
      assert.deepEqual((await coloursAt('late-out.mp4', places)).map((all) => all.map(isGreen)), due, `${name}, exported by ${by}`);
    }
    const sampled = ci
      ? numbers.filter((n) => {
        const f = Math.round(startUs / FRAME) + n;
        return n === 0 || n === numbers.length - 1 || (f >= 10 && f <= 14) || n % 4 === 0;
      })
      : numbers;
    const sampledDue = sampled.map((n) => due[n]);
    for (const [by, on] of SEEN) {
      const maxBox = ci ? 320 : 640;
      const doPlay = !(ci && by === 'filters');
      const { stills, quick, played } = await (await on()).run(async (by, edit, places, times, maxBox, doPlay) => {
        const media = await open(by, 'late.mp4');
        const [stills, quick, played] = [[], [], []];
        for (const us of times) {
          for (const [all, how] of [[stills, {}], [quick, { quick: true }]]) all.push(coloursOf(pixels(await media.frame(us, { edit, maxWidth: maxBox, maxHeight: maxBox, ...how })), places));
        }
        await media.thumbnails(times, ({ bitmap }) => quick.push(coloursOf(pixels(bitmap), places)), { edit });
        if (doPlay) await media.play(edit, { maxWidth: maxBox, maxHeight: maxBox, onPicture: (picture, us) => played.push({ us, colours: coloursOf(pixels(picture), places) }) }).done;
        return { stills, quick, played };
      }, by, edit, places, sampled.map((n) => (n + 0.5) * FRAME), maxBox, doPlay);
      const what = `${name}, ${by}`;
      const isBefore = (n) => Math.round(startUs / FRAME) + n < 12;
      const isOwn = (n) => Math.round(startUs / FRAME) + n === 12; // where it is a picture like any other
      assert.deepEqual(stills.map((all) => all.map(isGreen)).filter((_, i) => !isOwn(sampled[i])), sampledDue.filter((_, i) => !isOwn(sampled[i])), what);
      // A picture that comes at once may be covered for more than its own time.
      assert.equal(quick.length, 2 * sampled.length);
      for (const [first, second] of quick.filter((_, i) => isBefore(sampled[i % sampled.length]))) assert.ok(isGreen(first) && isGreen(second), `${what}, at once`);
      if (doPlay) {
        assert.ok(played.length > 0, what);
        for (const { us, colours } of played) {
          const now = JSON.stringify(colours.map(isGreen));
          assert.ok(upTo(Math.floor(us / FRAME + 0.01), LATE).some((n) => JSON.stringify(due[Math.max(0, n)]) === now), `${what}, played at ${us}: ${now}`);
        }
      }
    }
  }
});

/**
 * Films in which one picture lasts for seconds, two are closer than a cut can tell apart, or the sound begins first: made of the packets
 * of one that the browser has encoded, with the colours in its pictures 50 to 100, of which the first and the last are key pictures.
 */
const odd = () => (made.odd ??= onceIn('fixtures-odd', ['odd.mp4', 'close.mp4', 'close-key.mp4', 'early.mp4', 'early-slow.mp4', 'slow.mp4', 'cut-off.mp4', 'cut-off.ts', 'cut-off-heard.mp4'], async () => {
  const at = (name) => join(dir, name);
  await film('odd.mkv', { seconds: 14, first: 50, last: 100 });
  await exported('odd.mkv', {}, 'odd.mp4', { copy: 'never', videoBitRate: 8e6 });
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=flags', '-of', 'csv=p=0', at('odd.mp4')]);
  assert.deepEqual(stdout.trim().split('\n').flatMap((flags, n) => (flags.startsWith('K') ? [n] : [])), [0, 50, 100, 150, 200, 250, 300]);
  const KEYS = 'noise=drop=not(key)';
  await Promise.all([
    // Picture 101 begins 0.7 ms after the one before it; in the second film it is a key picture, that which was 150.
    ffmpeg('-i', at('odd.mp4'), '-an', '-c', 'copy', '-bsf:v', "setts=ts='if(eq(N,101),PTS-0.0393/TB,PTS)'", at('close.mp4')),
    ffmpeg('-i', at('odd.mp4'), '-an', '-c', 'copy', '-bsf:v', "noise=drop='between(n,101,149)',setts=ts='if(gt(N,101),PTS-2/TB,if(eq(N,101),PTS-1.9993/TB,PTS))'", at('close-key.mp4')),
    // The first picture, which has the colours, begins 0.48 s after the sound.
    ffmpeg('-f', 'lavfi', '-i', 'sine=d=10.4', '-itsoffset', '0.48', '-ss', '4', '-i', at('odd.mp4'), '-map', '0', '-map', '1:v', '-c:v', 'copy', '-c:a', 'aac', at('early.mp4')),
    // The same with its key pictures alone, one every two seconds, of which the file says that each lasts for 40 ms.
    ffmpeg('-f', 'lavfi', '-i', 'sine=d=6', '-itsoffset', '0.48', '-ss', '4', '-i', at('odd.mp4'), '-map', '0', '-map', '1:v',
      '-c:v', 'copy', '-bsf:v', `${KEYS},setts=dts='(0.48+N*0.04)/TB'`, '-c:a', 'aac', at('early-slow.mp4')),
    // And all key pictures at 0, 0.48, 1, 2, 3, 4 and 5 s; the second and the third have the colours.
    ffmpeg('-i', at('odd.mp4'), '-an', '-c:v', 'copy', '-bsf:v', `${KEYS},setts=ts='if(eq(N,0),0,if(eq(N,1),0.48,N-1))/TB'`, at('slow.mp4')),
    // Without its first key picture, so that nobody can make those before the second one, picture 50.
    ...['mp4', 'ts'].map((kind) => ffmpeg('-i', at('odd.mp4'), '-an', '-c', 'copy', '-bsf:v', `${kind === 'ts' ? 'h264_mp4toannexb,' : ''}noise=drop=eq(n\\,0)`, at(`cut-off.${kind}`))),
    // The same with sound, by which FFmpeg finds the beginning of the file.
    ffmpeg('-f', 'lavfi', '-i', 'sine=d=14', '-i', at('odd.mp4'), '-map', '0', '-map', '1:v', '-c:v', 'copy', '-bsf:v', 'noise=drop=eq(n\\,0)', '-c:a', 'aac', at('cut-off-heard.mp4')),
  ]);
}));
/** How much is left in every picture of a file, those too that no player shows. */
const leftInAll = (name) => leftIn(name, '-ignore_editlist', '1');
const COVERED = (fromUs, untilUs, more) => [coverOf(0, { startUs: fromUs, endUs: untilUs, ...more })];

test('no copy has a picture that is covered, however close the next one is or how early its sound begins', async () => {
  await odd();
  const [close, early] = [COVERED(1.97 * S, 4.0003 * S), COVERED(0, 0.1 * S)];
  const ci = Boolean(process.env.COVERS_CI);
  const copyCases = ci
    ? [
      ['close.mp4', close], ['close-key.mp4', close], ['early.mp4', early],
      ['early.mp4', early, [{ startUs: 0.49 * S, endUs: 8 * S }]], // while the first picture is there, which the cover holds for
      ['close.mp4', close, [{ startUs: 0, endUs: 1.9 * S }, { startUs: 4_000_703, endUs: 14 * S }]],
      ['close-key.mp4', close, [{ startUs: 4_001_200, endUs: 12 * S }]],
    ]
    : [
      ['close.mp4', close], ['close-key.mp4', close], ['early.mp4', early],
      ['close.mp4', close, [{ startUs: 0, endUs: 9 * S }, { startUs: 10 * S, endUs: 14 * S }]],
      ['early.mp4', early, [{ startUs: 0.3 * S, endUs: 8 * S }]],
      ['early.mp4', early, [{ startUs: 0.49 * S, endUs: 8 * S }]], // while the first picture is there, which the cover holds for
      // What a part shows begins right behind it, and a cut there is as near to the one as to the other.
      ['close.mp4', close, [{ startUs: 0, endUs: 1.9 * S }, { startUs: 4_000_703, endUs: 14 * S }]],
      ['close-key.mp4', close, [{ startUs: 0, endUs: 1.9 * S }, { startUs: 4_000_703, endUs: 12 * S }]],
      ['close-key.mp4', close, [{ startUs: 4_001_200, endUs: 12 * S }]],
    ];
  for (const [name, covers, parts] of copyCases) {
    const what = `${name}, ${JSON.stringify(parts)}`;
    const done = await exported(name, { covers, volume: 0.5, ...(parts && { parts }) }, 'odd-out.mp4');
    const all = await leftInAll('odd-out.mp4');
    said(`${what}: ${JSON.stringify([done.copied, done.patch, done.encodedUs, done.fellBack])}, ${all.length} pictures`, all);
    assert.equal(done.copied, true, what);
    assert.deepEqual(all.map((one, n) => ({ n, ...one })).filter(({ left }) => left > NOTHING), [], what);
    // Nor is any lost that is as it was.
    const lengthUs = (parts ?? [{ startUs: 0, endUs: name === 'close-key.mp4' ? 12 * S : name === 'early.mp4' ? 10.48 * S : 14 * S }]).reduce((sum, { startUs, endUs }) => sum + endUs - startUs, 0);
    assert.ok(Math.abs(all.length - lengthUs / FRAME) <= 1, `${what}: ${all.length} pictures in ${lengthUs} us`);
  }
  // A film that begins in the middle of a group has pictures that nobody can make: the first one of all is picture 50, which the cover holds
  // for, and the cut in the last part lies in its time. Without sound the film begins with picture 1, and in the MP4 FFmpeg goes nowhere
  // before that key picture.
  for (const [name, first] of [['cut-off-heard.mp4', 0], ['cut-off.mp4', 1], ['cut-off.ts', 1]]) {
    for (const from of [undefined, ...(ci || name === 'cut-off.mp4' ? [] : [8]), 50.25 - first]) {
      const parts = from && [{ startUs: from * FRAME, endUs: 13 * S }];
      const what = `${name}, ${JSON.stringify(parts)}`;
      const done = await exported(name, { covers: early, ...(parts && { parts }) }, 'odd-out.mp4');
      const all = await leftInAll('odd-out.mp4');
      said(`${what}: ${JSON.stringify([done.copied, done.patch, done.encodedUs, done.because])}, ${all.length} pictures`, all);
      const isBare = (n) => n + first + Math.floor(from ?? 0) > 50 && n + first + Math.floor(from ?? 0) <= 100;
      assert.deepEqual(all.map((one, n) => ({ n, ...one })).filter(({ n, left }) => (isBare(n) ? left < 0.7 : left > NOTHING)), [], what);
      assert.equal(done.copied, true, what);
      assert.ok(Math.abs(all.length - (parts ? 13 * S / FRAME - from : 350 - first)) <= 1, `${what}: ${all.length} pictures`);
    }
  }
});

test('the first picture of all is covered for as long as it stays, also where a part is over before it begins', async () => {
  await odd();
  // The first picture of the one is there from the start to 2.48 s, though it begins at 0.48 s, and that of the other to 2 s: the packets
  // tell of some before it, but no decoder can make them.
  const [early, cutOff, noStills] = ['early-slow.mp4', 'cut-off.ts', 'cut-off.mp4']; // for a still FFmpeg goes nowhere in the last one
  const elsewhere = COVERED(0, 0.1 * S, { x: 0.8, width: 0.1 });
  for (const [name, covers, isCovered, startUs = 0] of [
    [early, COVERED(S, 1.2 * S), true], [early, COVERED(2.47 * S, 3 * S), true], [early, COVERED(2.481 * S, 3 * S), false], [early, COVERED(0, 0.1 * S), true, 1.1 * S],
    [cutOff, COVERED(0, 0.1 * S), true], [cutOff, elsewhere, false], [noStills, COVERED(0, 0.1 * S), true], [noStills, elsewhere, false],
  ]) {
    const edit = { covers, parts: [{ startUs, endUs: startUs + 0.2 * S }], canvas: { width: W, height: H, fps: 25 } };
    const what = JSON.stringify([name, covers[0].startUs, covers[0].endUs, covers[0].x, startUs]);
    const isDue = ({ left }) => (isCovered ? left <= NOTHING : left > 0.7);
    const ci = Boolean(process.env.COVERS_CI);
    for (const by of ['browser', 'inside']) {
      await exported(name, edit, 'early-out.mp4', { copy: 'never', ...(ci && { shortSide: 320 }), videoBitRate: 8e6 }, by);
      const all = await leftInAll('early-out.mp4');
      said(`${what}, exported by ${by}`, all);
      assert.equal(all.length, 5);
      assert.deepEqual(all.filter((one) => !isDue(one)), [], `${what}, exported by ${by}`);
    }
    for (const [by, on] of SEEN) {
      const stills = name === noStills ? [] : [0, 100_000];
      const maxBox = ci ? 320 : 640;
      const playBox = ci ? 320 : 480;
      const doPlay = !(ci && by === 'filters' && stills.length > 0);
      const shown = await (await on()).run(async (by, name, edit, stills, maxBox, playBox, doPlay) => {
        const media = await open(by, name);
        const all = [];
        for (const quick of [false, true]) for (const us of stills) all.push({ us, quick, ...left(pixels(await media.frame(us, { edit, maxWidth: maxBox, maxHeight: maxBox, quick }))) });
        if (doPlay) await media.play(edit, { maxWidth: playBox, maxHeight: playBox, onPicture: (picture, us) => all.push({ played: us, ...left(pixels(picture)) }) }).done;
        return all;
      }, by, name, edit, stills, maxBox, playBox, doPlay);
      said(`${what}, ${by}`, shown);
      assert.ok(shown.length >= (doPlay ? 2 * stills.length + 1 : 2 * stills.length) && shown.length > 0, `${what}, ${by}`);
      assert.deepEqual(shown.filter((one) => !isDue(one)), [], `${what}, ${by}`);
    }
  }
  // One that comes at once stands in for the others, and is covered for as long as it stays itself.
  for (const [name, us, startUs, isCovered, endUs = 4.6 * S] of [
    [early, 2.6 * S, 4.4 * S, false], [early, 0.5 * S, 2.4 * S, true], [early, 0.5 * S, 2.6 * S, false], [early, 0.5 * S, 0, true, 0.1 * S], [cutOff, 0, 0, true, 0.1 * S],
  ]) {
    const { left } = await page.run(async (name, us, covers) => left(pixels(await (await open('inside', name)).frame(us, { edit: { covers }, maxWidth: 640, maxHeight: 640, quick: true }))), name, us, COVERED(startUs, endUs));
    if (us < 2.48 * S) assert.equal(left <= NOTHING, isCovered, `at once, ${name}, ${us}, ${startUs}: ${left}`);
  }
});

// What is cut out of these films has a colour that nothing else in them has: the pictures 91 to 136 and 169 to 214 of 306, 30 a second. They
// begin at whole milliseconds: so the first one that is cut out is there a third of one before the part ends, and the last one goes on
// for as long when the next part has begun. The others say which one they are, by ten bars at their top: from 1 on, and in the second film from 513 on.
// Those of the second film come as a phone takes them, up to 8 ms beside their place: where a part ends, too soon, and where one begins, too late.
const GONE = [[91, 136], [169, 214]];
const momentOf = (n) => Math.round((n * S) / 30);
const BESIDE_MS = 'if(eq(N,91)+eq(N,169),-8,if(eq(N,137)+eq(N,215),8,if(N,mod(N*N*37,17)-8,0)))'.replaceAll(',', '\\,');
const cutOut = () => (made.cutOut ??= onceIn('fixtures-cut-out', ['gone-1.mp4', 'gone-2.mp4'], async () => {
  await Promise.all([[0.01, 0.005], [-0.005, 0.02]].map(([across, down], i) => ffmpeg(
    '-f', 'lavfi', '-i', `nullsrc=s=320x192:r=30:d=0.03,format=gray,geq=lum='128+60*sin(2*PI*X/64)*cos(2*PI*Y/48)',loop=-1:1,setpts=N/30/TB,scroll=h=${across}:v=${down},trim=duration=10.2,format=gbrp`,
    '-f', 'lavfi', '-i', `nullsrc=s=320x32:r=30:d=10.2,format=gray,geq=lum='if(mod(floor((N+${512 * i + 1})/pow(2,floor(X/32))),2),220,36)',format=gbrp`,
    '-f', 'lavfi', '-i', 'color=c=0xff00ff:s=320x192:r=30:d=10.2,format=gbrp', '-f', 'lavfi', '-i', 'sine=d=10.2',
    '-filter_complex', `[0][1]overlay=format=gbrp[said];[said][2]overlay=format=gbrp:enable='${GONE.map(([first, last]) => `between(n,${first},${last})`).join('+')}',scale=out_color_matrix=bt709:out_range=tv,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709[v]`,
    '-map', '[v]', '-map', '3', '-c:v', 'ffv1', '-c:a', 'flac', join(dir, `gone-${i + 1}.mkv`))));
  for (const name of ['gone-1', 'gone-2']) {
    await exported(`${name}.mkv`, {}, 'exact.mp4', { copy: 'never', videoBitRate: 4e6 });
    await ffmpeg('-i', join(dir, 'exact.mp4'), '-c', 'copy', ...(name === 'gone-2' ? ['-bsf:v', `setts=ts=TS+(${BESIDE_MS})/1000/TB`] : []), '-video_track_timescale', '1000', join(dir, `${name}.mp4`));
  }
}));
/** Two parts, the first up to a picture that is cut out and the second from the one behind such on: `[last, first]`, or both to and from one within. The transition takes all of both. */
const pairOf = ([last, first], kind, seconds, [speed, next], from = 'right') => {
  const [before, after] = [speed, next].map((speed) => Math.round(Math.max(seconds, 0.2) * speed * S));
  return [
    { startUs: momentOf(last) - before, endUs: momentOf(last), speed },
    { startUs: momentOf(first), endUs: momentOf(first) + after, speed: next, enter: { kind, lengthUs: seconds * S, from } },
  ];
};
const BACK = [169, 137]; // the end of the middle part, and then its beginning

/** How much of what was cut out is in each picture that is given out of `edit`: exported, the frames `numbers` one by one, and `short` played. Of the films `names`, one alone or two joined; `look(what, all, least)` gets them. */
async function everyWay(what, names, { edit, numbers, short }, { exporting, seeing }, look, least) {
  for (const by of exporting) {
    const data = await page.run(async (by, names, edit) => {
      const film = await filmOf(by, names);
      return base64((await film.export(edit, { copy: 'never', videoBitRate: 6e6 })).file);
    }, by, names, edit);
    await writeFile(join(dir, 'gone-out.mp4'), Buffer.from(data, 'base64'));
    look(`${what}, exported by ${by}`, (await leftIn('gone-out.mp4')).map((one, n) => ({ n, ...one })), least);
  }
  for (const [by, on] of seeing) {
    const shown = await (await on()).run(async (by, names, edit, numbers, short) => {
      const film = await filmOf(by, names);
      const all = [];
      for (const n of numbers) all.push({ n, ...left(pixels(await film.frame(((n + 0.5) * 1e6) / 30, { edit, maxWidth: 320, maxHeight: 320 }))) });
      await film.play(short, { maxWidth: 320, maxHeight: 320, onPicture: (picture, us) => all.push({ played: us, ...left(pixels(picture)) }) }).done;
      return all;
    }, by, names, edit, numbers, short);
    look(`${what}, single, ${by}`, shown.slice(0, numbers.length), numbers.length);
    look(`${what}, played, ${by}`, shown.slice(numbers.length), 20);
  }
}
/** A `look` for that, and `seen`: in which way how many pictures have any of it. */
function looking() {
  const seen = {};
  return { seen, look: (what, all, least) => {
    said(what, all);
    assert.ok(all.length >= least, `${what}: ${all.length}`);
    const of = all.filter(({ left }) => left > 0.03);
    if (of.length > 0) seen[what] = `${of.length} of ${all.length}, ${JSON.stringify(of.reduce((a, b) => (b.left > a.left ? b : a)))}`;
  } };
}

test('a transition shows nothing of what was cut out, however long it is, however fast the parts are and whichever comes first', async () => {
  await cutOut();
  const bare = await leftIn('gone-1.mp4');
  assert.deepEqual(bare.map(({ left }) => left > 0.9), bare.map((_, n) => GONE.some(([first, last]) => n >= first && n <= last)));
  const ci = Boolean(process.env.COVERS_CI);
  const pairs = ENTERS.flatMap((kind, i) => [
    [[91, 137], kind, 0.1, [1, 1]], [BACK, kind, 0.1, [2, 0.5]], [[91, 215], kind, 0.5, [1, 2]], [BACK, kind, 0.5, [1, 1]], [[169, 215], kind, 0.5, [0.5, 1]], [[153, 153], kind, 0.5, [1, 1]],
    ...(kind === 'black' || kind === 'white' ? [] : [[[91, 215], kind, 3, [1, 1]], [BACK, kind, 3, [0.3, 0.25]]]),
  ].map((pair, k) => pairOf(...pair, FROM[(i + k) % FROM.length])));
  const short = pairs.filter(([{ endUs }, { startUs, enter }]) => enter.lengthUs === 0.5 * S && !(ci && /black|white/.test(enter.kind))
    && ((endUs === momentOf(BACK[0]) && startUs === momentOf(BACK[1])) || (endUs === startUs && enter.kind === 'wipe'))).flat();
  const canvas = { width: 320, height: 192, fps: 30 };
  // Each pair of one film, and of two.
  const films = [
    ['one film', ['gone-1.mp4'], (parts) => ({ parts })],
    ['two films', ['gone-1.mp4', 'gone-2.mp4'], (parts) => ({ canvas, parts: parts.map((part, i) => ({ ...part, file: 1 + (Math.ceil(i / 2) % 2) })) })],
  ];
  const { seen, look } = looking();
  for (const [what, names, editOf] of films) {
    const edit = editOf(pairs.flat());
    // In CI each way has only one of the two.
    const isOne = names.length === 1;
    const numbers = entersOf(edit, { fpsNum: 30, fpsDen: 1 }).flatMap(({ first, end }) => (ci ? [(first + end) / 2 - 1, (first + end) / 2] : [first, (first + end) / 2 - 1, (first + end) / 2, end - 1]));
    assert.ok(numbers.length >= 2 * pairs.length, `${numbers.length}`);
    const by = { exporting: ci ? [isOne ? 'browser' : 'inside'] : ['browser', 'inside'], seeing: ci ? SEEN.filter(([by]) => isOne !== (by === 'filters')) : SEEN };
    await everyWay(what, names, { edit, numbers, short: editOf(short) }, by, look, 1500);
  }
  // Where the rest of the film is copied, and in a GIF.
  const enter = { kind: 'dissolve', lengthUs: 0.5 * S };
  const parts = [{ startUs: 0, endUs: momentOf(91) }, { startUs: momentOf(137), endUs: momentOf(169), enter }, { startUs: momentOf(215), endUs: momentOf(306), enter: { ...enter, kind: 'push' } }];
  assert.equal((await exported('gone-1.mp4', { parts }, 'gone-out.mp4')).patch, true);
  await exported('gone-1.mp4', { parts }, 'gone-out.gif', { format: 'gif', longSide: 320, fps: 15 });
  look('partly copied', (await leftInAll('gone-out.mp4')).map((one, n) => ({ n, ...one })), 200);
  look('a GIF', (await leftIn('gone-out.gif')).map((one, n) => ({ n, ...one })), 100);
  assert.deepEqual(seen, {});
});

test('nor does a picture in the picture show any of what was cut out of its film, neither while it rests nor on its way', async () => {
  await cutOut();
  const ci = Boolean(process.env.COVERS_CI);
  const box = { x: 0.45, y: 0.4, width: 0.5, height: 0.5 };
  const ways = [
    { box }, { box, enter: { kind: 'pop' }, leave: { kind: 'slide' } },
    { box, enter: { kind: 'slide' }, move: { x: 0.05, y: 0.1, width: 0.6, height: 0.7 }, leave: { kind: 'pop' }, radius: 0.3 },
  ];
  // Pieces of what is left between the two holes, up to both of them. By turns they begin in the first half of a frame, which then is
  // the first with one, though it begins before that, and in the second half.
  const [piece, whole] = [{ startUs: momentOf(137), endUs: momentOf(169) }, { startUs: 0, endUs: momentOf(91) }];
  const over = [];
  let lastUs = 0;
  for (const speed of ci ? [1, 2.3] : [1, 2.3, 0.4]) for (const way of ways) {
    const atUs = momentOf(Math.ceil((30 * lastUs) / S) + 1) + (over.length % 2 === 0 ? 12_345 : 23_456);
    over.push({ ...piece, speed, atUs, ...way });
    lastUs = Math.ceil(atUs + (piece.endUs - piece.startUs) / speed);
  }
  /** What there is of them in so many parts. */
  const within = (count) => ({ parts: Array(count).fill(whole), over: over.filter(({ atUs, speed }) => atUs + (piece.endUs - piece.startUs) / speed < count * whole.endUs) });
  const numbers = over.flatMap(({ speed, atUs }) => {
    const [first, end] = [atUs, atUs + (piece.endUs - piece.startUs) / speed].map((us) => framesUntil({ fpsNum: 30, fpsDen: 1 }, us));
    return [first, first + 1, end - 2, end - 1];
  });
  const [edit, short] = [within(Math.ceil(lastUs / whole.endUs) + 1), within(ci ? 1 : 2)];
  assert.deepEqual([edit.over.length, short.over.length], [over.length, ci ? 2 : 6]);
  const { seen, look } = looking();
  const by = ci ? { exporting: ['browser'], seeing: SEEN.slice(0, 1) } : { exporting: ['browser', 'inside'], seeing: SEEN };
  await everyWay('in the picture', ['gone-1.mp4'], { edit, numbers, short }, by, look, 30 * lastUs / S);
  if (!ci) {
    const joined = ({ parts, over }) => ({ canvas: { width: 320, height: 192, fps: 30 }, parts: parts.map((part) => ({ ...part, file: 1 })), over: over.map((one) => ({ ...one, file: 2 })) });
    await everyWay('of another film', ['gone-1.mp4', 'gone-2.mp4'], { edit: joined(edit), numbers, short: joined(short) }, by, look, 30 * lastUs / S);
  }
  // Where the rest of the film is copied, and in a GIF.
  const some = { parts: [whole, { startUs: momentOf(215), endUs: momentOf(306) }], over: [{ ...over.at(-1), speed: 1, atUs: 2.5 * S }] };
  assert.equal((await exported('gone-1.mp4', some, 'gone-out.mp4')).patch, true);
  look('partly copied', (await leftInAll('gone-out.mp4')).map((one, n) => ({ n, ...one })), 180);
  await exported('gone-1.mp4', some, 'gone-out.gif', { format: 'gif', longSide: 320, fps: 15 });
  look('a GIF', (await leftIn('gone-out.gif')).map((one, n) => ({ n, ...one })), 90);
  assert.deepEqual(seen, {});
});

const WHOLE = { x: 0, y: 0, width: 1, height: 1 };
const LAID = { x: 0.5, y: 0.5, width: 0.5, height: 0.5 };
/** Which picture of those films each one of a file is, or the one that lies in its `box`; 0 is one that was cut out. */
async function numbersIn(name, { x, y, width, height }) {
  const bars = `format=gray,crop=iw*${width}:ih*${height}/6:iw*${x}:ih*${y},scale=10:1:flags=area`;
  const { stdout } = await ffmpeg('-i', join(dir, name), '-an', '-vf', bars, '-fps_mode', 'passthrough', '-pix_fmt', 'gray', '-f', 'rawvideo', '-');
  return Array.from({ length: stdout.length / 10 }, (_, n) => stdout.subarray(n * 10, n * 10 + 10).reduce((sum, light, bit) => sum + (light > 128 ? 2 ** bit : 0), 0));
}

/**
 * An edit for a result with `fps` whose cuts all lie where one frame has the pictures from just before them, or those from just behind: 0.15 ms
 * beside the last moment that still goes into that frame, first behind it and then before it. There the files have one that was cut out, for a third of
 * a millisecond. `pieces` are what is to be seen, `{ first, end, startUs, endUs, file, box }` in frames, `close` the frames at the cuts, and from
 * `entersAt` on the parts come with a transition, which mixes two pictures.
 */
function closeCuts(fps, files) {
  const size = { fpsNum: fps, fpsDen: 1 };
  const [parts, over, pieces, close] = [[], [], [], []];
  const lastUs = (number) => ((number + 0.5) * S) / fps - LATER_US;
  const frameNear = (us) => Math.ceil((us * fps) / S);
  const BESIDE = 150;
  let atUs = 0;
  const add = (startUs, endUs, speed, more) => {
    const part = { file: files === 1 ? undefined : 1 + (parts.length % 2), startUs, endUs, speed, ...more };
    parts.push(part);
    const untilUs = atUs + Math.round((endUs - startUs) / speed);
    if (!more) pieces.push({ ...part, first: framesUntil(size, atUs), end: framesUntil(size, untilUs), box: WHOLE });
    atUs = untilUs;
  };
  const [plain, enters] = [[], ['dissolve', 'wipe', 'push'].map((kind) => ({ kind, lengthUs: 0.2 * S, from: 'left' }))];
  for (const more of [plain, enters]) for (const [i, [[last, first], speed, next]] of [[[91, 137], 1, 1], [BACK, 1.5, 0.5], [[91, 215], 0.5, 1.5]].entries()) for (const isBehind of [true, false]) {
    const number = frameNear(atUs + 0.3 * S);
    const cutUs = lastUs(number) + (isBehind ? BESIDE / speed : -BESIDE / next);
    add(momentOf(last) - Math.round((cutUs - atUs) * speed), momentOf(last), speed, more[i] && { enter: null });
    // At half speed even the shorter piece (15 ms) lasts a whole output frame at 50 or 60 fps.
    // Leave it out, but keep the very same picture if the cut gives it the longer piece (19 ms).
    add(momentOf(first), momentOf(first + 10 * next) + (isBehind ? 15_000 : 19_000), next, more[i] && { enter: more[i] });
    close.push(number);
  }
  // Two that lie on it: the one begins with such a cut, the other ends with one.
  for (const [i, [begin, end, speed]] of [[momentOf(137), null, 1.5], [null, momentOf(169), 0.5]].entries()) {
    const number = frameNear((0.4 + i) * S);
    const lengthUs = begin === null ? Math.round(lastUs(number + frameNear(0.3 * S)) + BESIDE / speed - (0.4 + i) * S) : 0.3 * S;
    const from = begin === null ? (0.4 + i) * S : Math.round(lastUs(number) - BESIDE / speed);
    const [startUs, endUs] = [begin ?? end - Math.round(lengthUs * speed), end ?? begin + Math.round(lengthUs * speed)];
    const one = { file: files === 1 ? undefined : 2 - i, startUs, endUs, speed, atUs: from, box: LAID };
    over.push(one);
    pieces.push({ ...one, first: framesUntil(size, from), end: framesUntil(size, from + Math.round((endUs - startUs) / speed)) });
    close.push(begin === null ? pieces.at(-1).end - 1 : number);
  }
  return { edit: { canvas: { width: 320, height: 192, fps }, parts, over }, pieces, close, frames: framesUntil(size, atUs) };
}

test('a cut shows nothing of what was cut out and misses nothing of what was kept, whatever rate the result has', async () => {
  await cutOut();
  const ci = Boolean(process.env.COVERS_CI);
  const wrong = {};
  const times = await Promise.all(['gone-1.mp4', 'gone-2.mp4'].map(async (name) => {
    const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts_time', '-of', 'csv=p=0', join(dir, name)]);
    return stdout.trim().split('\n').map((line) => Math.round(parseFloat(line) * S)).sort((a, b) => a - b);
  }));
  assert.ok(times[1][91] < momentOf(91) - 7000 && times[1][137] > momentOf(137) + 7000);
  // `longerThanUs`: pictures that a part keeps for longer than that have to be there.
  const check = (what, pieces, shown, longerThanUs = Infinity) => {
    const all = shown.filter(({ left }) => left > 0.03).map(({ n, left }) => `${n}: ${left.toFixed(2)} of it`);
    for (const { first, end, startUs, endUs, speed, file = 1, box } of pieces) {
      const t = times[file - 1];
      // How much of a picture remains counts in the source, before changing speed or frame rate.
      const held = (i) => Math.min(endUs, t[i + 1]) - Math.max(startUs, t[i]);
      const kept = range(0, t.length - 1).filter((i) => held(i) >= Math.min(S / 60, (t[i + 1] - t[i]) / 2));
      const numberOf = (picture) => picture + 512 * (file - 1) + 1;
      const seen = shown.filter(({ n }) => n >= first && n < end).map(({ n, numbers }) => ({ n, number: numbers[box === LAID ? 1 : 0] }));
      all.push(...seen.filter(({ number }) => !kept.some((picture) => numberOf(picture) === number)).map(({ n, number }) => `${n}: ${number}, not ${kept.map(numberOf).join(', ')}`));
      const stays = (picture) => held(picture) / speed;
      all.push(...kept.filter((picture) => stays(picture) > longerThanUs && !seen.some(({ number }) => number === numberOf(picture))).map((picture) => `${first} to ${end}: no ${numberOf(picture)}`));
    }
    if (process.env.LOOK) console.log(`${what}: ${shown.length} frames, ${all.length} wrong: ${all.slice(0, 12).join('; ')}`);
    if (all.length > 0) wrong[what] = all;
  };
  const whichIn = async (name) => {
    const [all, ...numbers] = await Promise.all([leftIn(name), numbersIn(name, WHOLE), numbersIn(name, LAID)]);
    return all.map(({ left }, n) => ({ n, left, numbers: numbers.map((of) => of[n]) }));
  };
  for (const [i, fps] of (ci ? [24, 25] : [24, 25, 50, 60]).entries()) for (const names of [['gone-1.mp4'], ['gone-1.mp4', 'gone-2.mp4']]) {
    if (ci && names.length !== i + 1) continue;
    const { edit, pieces, close, frames } = closeCuts(fps, names.length);
    const what = `${names.length} at ${fps}/s`;
    for (const by of ci ? [['browser', 'inside'][i]] : ['browser', 'inside']) {
      const data = await page.run(async (by, names, edit) => base64((await (await filmOf(by, names)).export(edit, { copy: 'never', videoBitRate: 6e6 })).file), by, names, edit);
      await writeFile(join(dir, 'close-out.mp4'), Buffer.from(data, 'base64'));
      const shown = await whichIn('close-out.mp4');
      assert.equal(shown.length, frames, what);
      check(`${what}, exported by ${by}`, pieces, shown, S / fps + 1000);
    }
    for (const [k, [by, on]] of SEEN.entries()) {
      if (ci && k !== i) continue;
      const shown = await (await on()).run(async (by, names, edit, close, fps, boxes, isPlayed) => {
        const film = await filmOf(by, names);
        const all = [];
        const see = (n, picture) => {
          const shown = pixels(picture);
          all.push({ n, left: left(shown).left, numbers: boxes.map((box) => numberOf(shown, box)) });
        };
        for (const n of close) see(n, await film.frame(((n + 0.5) * 1e6) / fps, { edit, maxWidth: 320, maxHeight: 320 }));
        if (isPlayed) await film.play(edit, { maxWidth: 320, maxHeight: 320, onPicture: (picture) => see(-1, picture) }).done;
        return all;
      }, by, names, edit, close, fps, [WHOLE, LAID], !ci && i === 0 && names.length === 1);
      check(`${what}, single, ${by}`, pieces, shown.slice(0, close.length));
      if (shown.length > close.length) check(`${what}, played, ${by}`, [], shown.slice(close.length));
    }
  }
  if (!ci) {
    const { edit, pieces } = closeCuts(20, 1);
    await exported('gone-1.mp4', edit, 'close-out.gif', { format: 'gif', longSide: 320, fps: 20 });
    check('a GIF', pieces, await whichIn('close-out.gif'));
  }
  assert.deepEqual(wrong, {});
});

test('the picture that stays in a transition is covered as it is in its part, however long the file has it on screen', async () => {
  await odd();
  // The part that comes begins while the third picture is on screen, for which the cover holds that was over before.
  const parts = [{ startUs: 2.5 * S, endUs: 5 * S }, { startUs: 1.5 * S, endUs: 4 * S, enter: { kind: 'dissolve', lengthUs: 1.8 * S } }];
  // And here the one that goes ends with it: the cover begins later, and the picture is there until then.
  const goes = [{ startUs: 0.6 * S, endUs: 1.5 * S }, { startUs: 3 * S, endUs: 5 * S, enter: { kind: 'push', lengthUs: S } }];
  const canvas = { width: W, height: H, fps: 25 };
  const ci = Boolean(process.env.COVERS_CI);
  for (const [what, edit] of [['comes', { parts, covers: COVERED(S, 1.2 * S) }], ['goes', { parts: goes, covers: COVERED(0.7 * S, 0.8 * S).concat(COVERED(1.8 * S, 1.9 * S)) }]]) {
    for (const isBare of ci && what === 'goes' ? [false] : [true, false]) {
      const all = { ...edit, canvas, ...(isBare && { covers: undefined }) };
      const said1 = `${what}${isBare ? ', bare' : ''}`;
      for (const by of isBare && ci ? ['browser'] : ['browser', 'inside']) {
        await exported('slow.mp4', all, 'slow-out.mp4', { copy: 'never', ...(ci && { shortSide: 240 }), videoBitRate: 8e6 }, by);
        const made = await leftInAll('slow-out.mp4');
        said(`${said1}, exported by ${by}`, made);
        if (isBare) assert.ok(made.some(({ left }) => left > 0.3), said1);
        else assert.deepEqual(made.map((one, n) => ({ n, ...one })).filter(({ left }) => left > NOTHING), [], `${said1}, exported by ${by}`);
      }
      if (isBare) continue;
      const lengthUs = all.parts.reduce((sum, { startUs, endUs }) => sum + endUs - startUs, 0);
      for (const [by, on] of SEEN) {
        const maxBox = ci ? 320 : 640;
        const playBox = ci ? 320 : 480;
        const doPlay = !(ci && by === 'filters');
        const quicks = ci && by !== 'inside' ? [false] : [false, true];
        const shown = await (await on()).run(async (by, edit, times, maxBox, playBox, doPlay, quicks) => {
          const media = await open(by, 'slow.mp4');
          const all = [];
          for (const us of times) for (const quick of quicks) all.push({ us, quick, ...left(pixels(await media.frame(us, { edit, maxWidth: maxBox, maxHeight: maxBox, quick }))) });
          if (doPlay) await media.play(edit, { maxWidth: playBox, maxHeight: playBox, onPicture: (picture, us) => all.push({ played: us, ...left(pixels(picture)) }) }).done;
          return all;
        }, by, all, Array.from({ length: Math.floor(lengthUs / (8 * FRAME)) }, (_, n) => (8 * n + 0.5) * FRAME), maxBox, playBox, doPlay, quicks);
        said(`${said1}, ${by}`, shown);
        assert.deepEqual(shown.filter(({ left }) => left > NOTHING), [], `${said1}, ${by}`);
      }
    }
  }
});

test('the covers of a picture that is there already can change', async () => {
  const [left, right] = greens([[0, S], [0, S]]);
  const all = [[left], [right], [left, right], [{ ...left, colour: '#ff0000' }], [{ ...left, endUs: 0.1 * S }], null, [left]];
  const places = [left, right].map(middleOf);
  for (const [by, on] of SEEN) {
    const shown = await (await on()).run(async (by, all, places) => {
      const media = await open(by, 'box.mp4');
      const out = [];
      for (const covers of all) out.push(coloursOf(pixels(await media.frame(200000, { edit: { covers }, maxWidth: 640, maxHeight: 640 })), places));
      return out;
    }, by, all, places);
    const none = shown[5];
    assert.ok(none.every((colour) => !isGreen(colour)), by);
    const [green, red] = [[0, 255, 0], [255, 0, 0]];
    for (const [i, due] of [[green, none[1]], [none[0], green], [green, green], [red, none[1]], none, none, [green, none[1]]].entries()) {
      assert.ok(shown[i].every((colour, k) => isNear(colour, due[k], 3)), `${by} ${i}: ${JSON.stringify([shown[i], due])}`);
    }
  }
});

test('covers that go no further than what the parts show leave nothing bare in a transition between them', async () => {
  // The colours are in every picture.
  await film('always.mkv', { first: 0, last: 74 });
  await exported('always.mkv', {}, 'always.mp4', { copy: 'never', videoBitRate: 12e6 });
  const ci = Boolean(process.env.COVERS_CI);
  for (const [name, speed] of [['at its speed', 1], ['twice as fast', 2]]) {
    const edit = {
      parts: [{ startUs: 0.4 * S, endUs: 1.2 * S, speed }, { startUs: 1.8 * S, endUs: 2.6 * S, enter: { kind: 'dissolve', lengthUs: 0.4 * S } }],
      covers: [coverOf(0, { startUs: 0.4 * S, endUs: 1.2 * S, look: 'plain' }), coverOf(0, { startUs: 1.8 * S, endUs: 2.6 * S, look: 'blur' })],
    };
    const out = `bare-beyond-${speed}.mp4`;
    await exported('always.mp4', edit, out, { copy: 'never', ...(ci && { shortSide: 240 }), videoBitRate: 8e6 });
    const all = await leftIn(out);
    said(`${name}, exported`, all);
    assert.ok(all.length >= 30, `${all.length}`);
    assert.deepEqual(all.map((one, n) => ({ n, ...one })).filter(({ left }) => left > NOTHING), [], name);
    const times = all.map((_, n) => (n + 0.5) * FRAME).filter((_, n) => !ci || n % 3 === 0 || n === all.length - 1);
    for (const [by, on] of SEEN) {
      const maxBox = ci ? 320 : 640;
      const playBox = ci ? 320 : 480;
      const doPlay = !(ci && by === 'filters');
      const shown = await (await on()).run(async (by, edit, times, maxBox, playBox, doPlay) => {
        const media = await open(by, 'always.mp4');
        const all = [];
        for (const us of times) all.push({ us, ...left(pixels(await media.frame(us, { edit, maxWidth: maxBox, maxHeight: maxBox }))) });
        if (doPlay) await media.play(edit, { maxWidth: playBox, maxHeight: playBox, onPicture: (picture, us) => all.push({ played: us, ...left(pixels(picture)) }) }).done;
        return all;
      }, by, edit, times, maxBox, playBox, doPlay);
      said(`${name}, ${by}`, shown);
      assert.deepEqual(shown.filter(({ left }) => left > NOTHING), [], `${name}, ${by}`);
    }
  }
});

test('a GIF has it covered', async () => {
  const cover = coverOf(0, { shape: 'round', look: 'blur' });
  for (const covers of [[cover], null]) {
    await exported('round.mp4', { parts: [{ startUs: 0.6 * S, endUs: 2.6 * S }], covers }, 'round.gif', { format: 'gif', longSide: 320, fps: 12.5 });
    const made = await leftIn('round.gif');
    said(`GIF${covers ? '' : ', bare'}`, made);
    assert.ok(made.length >= 24, `${made.length}`);
    assert.equal(made.some(({ left }) => left > NOTHING), covers === null);
  }
});

test('an export that was cancelled leaves none of its covers to the next one, nor takes them from it', async () => {
  const covers = [coverOf(0)];
  // Twenty times the film, stopped within the first: a fast computer has made three seconds before it hears of it.
  const parts = Array.from({ length: 20 }, () => ({ startUs: 0, endUs: 3 * S }));
  const ci = Boolean(process.env.COVERS_CI);
  for (const by of ['browser', 'inside']) for (const how of [{ copy: 'never', ...(ci && { shortSide: 240 }), videoBitRate: 12e6 }, { format: 'gif', longSide: 320, fps: 25 }]) for (const [first, second] of [[covers, null], [null, covers]]) {
    const { why, data } = await page.run(async (by, how, parts, first, second) => {
      const media = await open(by, 'box.mp4');
      const stop = new AbortController();
      const onProgress = ({ progress }) => { if (progress > 0.4 / parts.length) stop.abort(); };
      const why = await media.export({ parts, covers: first }, { ...how, signal: stop.signal, onProgress }).then(() => 'done', (error) => error.reason);
      return { why, data: await base64((await media.export({ covers: second }, how)).file) };
    }, by, how, parts, first, second);
    const what = `${how.format ?? 'mp4'} by ${by}, ${second ? 'covered' : 'bare'}`;
    assert.equal(why, 'cancelled', what);
    const out = `after.${how.format ?? 'mp4'}`;
    await writeFile(join(dir, out), Buffer.from(data, 'base64'));
    const all = await leftIn(out);
    said(what, all);
    assert.deepEqual(all.map(({ left }) => left > NOTHING), all.map((_, n) => !second && n >= SECRET.first && n <= SECRET.last), what);
    assert.equal(all.length, 75, what);
  }
});

test('of joined films that one is covered which has the cover, also within another one, and no other', async () => {
  const at = { startUs: S, endUs: 1.6 * S };
  for (const covered of [1, 2]) {
    // The colours of the round one lie within those of the box, whose cover would hide them as well.
    const names = covered === 1 ? ['box.mp4', 'round.mp4'] : ['round.mp4', 'box.mp4'];
    const other = 3 - covered;
    // Each by itself; and then the one in the other, where that has none of the colours.
    const edit = {
      canvas: { width: W, height: H, fps: 25 }, covers: [coverOf(0, { file: covered, look: 'blur' })],
      parts: [{ file: 1, ...at }, { file: 2, ...at }, { file: other, startUs: 0, endUs: 0.6 * S }],
      over: [{ file: covered, ...at, atUs: 1.2 * S, box: { x: 0.25, y: 0.25, width: 0.5, height: 0.5 } }],
    };
    const isDue = (n) => n < 30 && (n < 15 ? 1 : 2) === other;
    const check = (all, what, late = 0) => {
      said(what, all.filter(({ n }) => !isDue(n)));
      assert.ok(all.length > 5, what);
      for (const { n, left } of all) assert.ok(upTo(n, late).some((n) => (isDue(n) ? left > 0.7 : left < NOTHING)), `${what}: ${left} in ${n}`);
    };
    for (const by of ['browser', 'inside']) {
      const data = await page.run(async (by, names, edit) => {
        const reel = engines[by].join({ 1: await open(by, names[0]), 2: await open(by, names[1]) });
        return base64((await reel.export(edit, { copy: 'never', videoBitRate: 8e6 })).file);
      }, by, names, edit);
      await writeFile(join(dir, 'joined.mp4'), Buffer.from(data, 'base64'));
      const all = (await leftIn('joined.mp4')).map((one, n) => ({ n, ...one }));
      assert.equal(all.length, 45);
      check(all, `${covered} exported by ${by}`);
    }
    const ci = Boolean(process.env.COVERS_CI);
    for (const [by, on] of SEEN) {
      const frames = ci ? [1, 13, 16, 28, 31, 37] : [1, 7, 13, 16, 22, 28, 31, 37, 43];
      const [stills, played] = await (await on()).run(async (by, names, edit, frames) => {
        const reel = engines[by].join({ 1: await open(by, names[0]), 2: await open(by, names[1]) });
        const [stills, played] = [[], []];
        for (const n of frames) stills.push({ n, ...left(pixels(await reel.frame((n + 0.5) * 40000, { edit, maxWidth: 640, maxHeight: 640 }))) });
        await reel.play(edit, { maxWidth: 480, maxHeight: 480, onPicture: (picture, us) => played.push({ n: Math.floor(us / 40000 + 0.01), ...left(pixels(picture)) }) }).done;
        return [stills, played];
      }, by, names, edit, frames);
      assert.equal(stills.length, frames.length, `${covered} ${by}`);
      check(stills, `${covered} ${by}`);
      check(played, `${covered} played ${by}`, LATE);
    }
  }
});

test('what lies behind a cover comes back when it ends, and beside it nothing changes', async () => {
  // All pictures but the first are made from the one before them.
  await ffmpeg('-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=25:d=2`, '-vf', 'scale=out_color_matrix=bt709,format=yuv420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709',
    '-c:v', 'mpeg4', '-q:v', '2', '-g', '300', '-colorspace', 'bt709', join(dir, 'behind.mp4'));
  const covers = [{ startUs: 0.4 * S, endUs: 1.2 * S, x: 0.25, y: 0.25, width: 0.25, height: 0.5, look: 'plain', colour: '#00ff00' }];
  for (const [name, edit] of [['with', { covers }], ['without', {}]]) await exported('behind.mp4', edit, `behind-${name}.mp4`, { copy: 'never', videoBitRate: 30e6 }, 'inside');
  const raw = async (name) => (await ffmpeg('-i', join(dir, name), '-an', '-fps_mode', 'passthrough', '-pix_fmt', 'gray', '-f', 'rawvideo', '-')).stdout;
  const [a, b] = await Promise.all([raw('behind-with.mp4'), raw('behind-without.mp4')]);
  assert.equal(a.length, b.length);
  for (let n = 0; n < 50; n++) {
    // One that is covered is so there and only there, and the encoder has other work with it.
    const isCovered = n >= 10 && n < 30;
    let [inside, outside] = [0, 0];
    for (let y = 0; y < H; y += 3) for (let x = 0; x < W; x += 3) {
      const isIn = x >= W / 4 - 4 && x < W / 2 + 4 && y >= H / 4 - 4 && y < (H * 3) / 4 + 4;
      const off = Math.abs(a[n * W * H + y * W + x] - b[n * W * H + y * W + x]);
      if (isIn) inside += off;
      else outside += off;
    }
    const [within, beside] = [inside / ((W / 4 + 8) * (H / 2 + 8) / 9), outside / ((W * H * 7) / 8 / 9)];
    assert.ok(beside < 2 && (isCovered ? within > 15 : within < 2), `${n}: ${within.toFixed(2)} there, ${beside.toFixed(2)} beside it`);
  }
});

test('films of other shapes of pixels are covered in their own', async () => {
  const shapes = ['yuv420p', 'yuv444p', 'yuv411p', 'yuv422p10le', 'yuv444p12le', 'gray', 'gbrp', 'bgr0', 'rgb48le', 'yuvj420p'];
  for (const pixels of shapes) await film(`${pixels}.mkv`, { pixels, seconds: 0.4, first: 0, last: 9 });
  for (const pixels of shapes) for (const look of ['blocks', 'blur', 'plain']) {
    const cover = coverOf(0, { startUs: 0, endUs: S, look, colour: '#b06838' });
    const [bare, covered] = await page.run(async (name, cover) => {
      const media = await open('inside', name);
      const of = async (covers) => {
        const shown = pixels(await media.frame(200000, { edit: { covers }, maxWidth: 640, maxHeight: 640 }));
        const middle = (216 * shown.width + 208) * 4;
        return { ...left(shown), middle: [...shown.data.subarray(middle, middle + 3)] };
      };
      return [await of(null), await of([cover])];
    }, `${pixels}.mkv`, cover);
    const what = `${pixels} ${look}: ${JSON.stringify([bare, covered])}`;
    if (process.env.LOOK) console.log(what);
    if (look === 'plain') {
      const due = [176, 104, 56];
      assert.ok(isNear(covered.middle, due, 3), what);
    } else {
      assert.ok(pixels === 'gray' || bare.left > 0.7, what);
      assert.ok(covered.left < NOTHING, what);
    }
  }
});

test('films in HDR are covered as others are, and a plain cover has the colour that was asked for', async () => {
  for (const [name, colours] of Object.entries({ pq: PQ, hlg: HLG })) {
    await film(`${name}.mkv`, { rgb: GREY, colours, pixels: 'yuv420p10le', seconds: 0.4, first: 0, last: 9 });
    const cover = (look, colour) => coverOf(0, { startUs: 0, endUs: S, look, colour });
    const covers = [null, [cover('blocks')], [cover('blur')], ...['#ffffff', '#c08060', '#203040', '#ff0000', '#040506'].map((colour) => [cover('plain', colour)])];
    const stills = await page.run(async (name, covers) => {
      const media = await open('inside', name);
      const all = [];
      for (const some of covers) {
        const shown = pixels(await media.frame(200000, { edit: { covers: some }, maxWidth: 640, maxHeight: 640 }));
        const middle = (216 * shown.width + 208) * 4;
        all.push({ ...left(shown), middle: [...shown.data.subarray(middle, middle + 3)] });
      }
      return all;
    }, `${name}.mkv`, covers);
    for (const [i, some] of covers.entries()) {
      await exported(`${name}.mkv`, { covers: some }, `${name}.mp4`, { copy: 'never', videoBitRate: 12e6 }, 'inside');
      const [{ left: exportedLeft }] = (await leftIn(`${name}.mp4`)).sort((a, b) => b.left - a.left);
      const [[made]] = await coloursAt(`${name}.mp4`, [[208 / W, 216 / H]]);
      const what = `${name} ${JSON.stringify(some?.[0])}: still ${JSON.stringify(stills[i])}, export ${exportedLeft} ${made}`;
      if (process.env.LOOK) console.log(what);
      const due = some?.[0].look === 'plain' ? [1, 3, 5].map((k) => Number.parseInt(some[0].colour.slice(k, k + 2), 16)) : null;
      if (due) assert.ok(isNear(stills[i].middle, due, 6) && isNear(made, due, 6), what); // 10 bits of BT.2020 are coarse for red
      else if (some) assert.ok(stills[i].left < NOTHING && exportedLeft < NOTHING, what);
      else assert.ok(stills[i].left > 0.5 && exportedLeft > 0.5, what);
    }
  }
});

test('where memory runs out no picture comes without its covers', async () => {
  // As in engine.test.mjs: FFmpeg is refused memory once, after it took some more bytes, and could have it again. Until it needs no more.
  const { bad, told, all, enough } = await page.run(async () => {
    const code = `
      import { loadFfmpeg } from '${location.origin}/src/load.js';
      import { complete, jobCovers } from '${location.origin}/src/edit.js';
      import { packed } from '${location.origin}/src/transcode.js';
      onunhandledrejection = ({ reason }) => { throw reason; };
      const { grow } = WebAssembly.Memory.prototype;
      const size = { width: 640, height: 384 };
      const cover = { startUs: 0, endUs: 3e6, y: 0.1, width: 0.25, height: 0.7 };
      const edit = complete({
        parts: [{ startUs: 1e6, endUs: 1.08e6 }],
        covers: [{ ...cover, x: 0.05, look: 'blocks', shape: 'round' }, { ...cover, x: 0.35, look: 'blur' }, { ...cover, x: 0.65, look: 'plain', shape: 'round' }],
      }, 3e6);
      const pictures = (ff, blob) => {
        const reader = ff.openReader(blob);
        const info = reader.info();
        reader.close();
        const job = ff.openJob(blob, null, {
          ...size, parts: [{ startUs: 1e6, endUs: 1.08e6, speed: 1 }], video: true, audio: false, decodeOutside: false, encodeOutside: true,
          fpsNum: 25, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: 'scale=640:384', audioFilters: '',
          covers: jobCovers(info.streams[info.video], edit, [{ input: 0, of: edit.parts[0] }]),
        });
        let [n, sum] = [0, 0];
        for (let more = true; more; ) {
          more = job.step() !== 0;
          for (let f; (f = job.pull()); n++) for (const byte of packed(ff.heap, f, size)) sum = (Math.imul(sum, 31) + byte) | 0;
        }
        job.close();
        return n + ' ' + sum;
      };
      onmessage = async ({ data: blob }) => {
        const good = pictures(await loadFfmpeg(), blob);
        const bad = [];
        let [told, all, refused] = [0, 0, 1];
        for (let left = 0; refused > 0 && left < 5e7; left = Math.ceil(left * 1.09 + 500)) {
          const ff = await loadFfmpeg();
          const spare = ff.core._malloc(left + 1);
          refused = 0;
          WebAssembly.Memory.prototype.grow = () => { throw new RangeError('No more.'); };
          for (let size = 1 << 24; size >= 64; size >>= 1) while (ff.core._malloc(size) !== 0);
          ff.core._free(spare);
          WebAssembly.Memory.prototype.grow = function (pages) {
            if (refused++ < 3) throw new RangeError('Not now.');
            return grow.call(this, pages);
          };
          let got;
          try {
            got = pictures(ff, blob);
          } catch (error) {
            got = error.code ?? String(error);
          }
          WebAssembly.Memory.prototype.grow = grow;
          all++;
          if (got === -10009) told++;
          else if (got !== good || !good.startsWith('2 ')) bad.push([left, got, good]);
        }
        postMessage({ bad, told, all, enough: refused === 0 });
      };`;
    const worker = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
    const done = new Promise((resolve, reject) => Object.assign(worker, { onmessage: ({ data }) => resolve(data), onerror: (event) => reject(new Error(event.message)) }));
    worker.postMessage(await (await fetch('/media/box.mkv')).blob());
    return done.finally(() => worker.terminate());
  });
  assert.deepEqual(bad, []);
  if (process.env.LOOK) console.log(`refused in ${told} of ${all}`);
  assert.ok(enough && told > all / 4 && told < all, `${told} of ${all}`);
});

test('a film that carries a picture of itself does not hand it on', async () => {
  await long();
  await ffmpeg('-f', 'lavfi', '-i', 'color=red:s=64x64:d=0.04', '-frames:v', '1', join(dir, 'art.png'));
  await ffmpeg('-i', join(dir, 'long.mp4'), '-i', join(dir, 'art.png'), '-map', '0', '-map', '1', '-c', 'copy', '-disposition:v:1', 'attached_pic', join(dir, 'art.mp4'));
  const kinds = async (name) => (await run('ffprobe', ['-v', 'error', '-show_entries', 'stream=codec_type', '-of', 'csv=p=0', join(dir, name)])).stdout.trim().split(/\s+/).sort();
  assert.deepEqual(await kinds('art.mp4'), ['audio', 'video', 'video']);
  for (const [edit, options, copied] of [
    [{ covers: [LONG_COVER] }, {}, true], [{ covers: [LONG_COVER] }, { copy: 'never' }, false], [{ covers: [LONG_COVER], parts: [{ startUs: 0, endUs: 5 * S }] }, {}, true],
  ]) {
    const done = await exported('art.mp4', edit, 'art-out.mp4', options);
    assert.equal(done.copied, copied);
    assert.deepEqual(await kinds('art-out.mp4'), ['audio', 'video']);
  }
});
