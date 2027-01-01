// What the films of exports say of their colours, in a real browser. An MP4 says it twice, and each player listens to one of the two:
// Safari to the box of the file, Firefox and Chrome on macOS to the headers of the pictures. So here each is read by itself, and the
// films are shown with their headers alone too. Of what copies pictures, all pictures have to say the same, or colours jump.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { gunzipSync } from 'node:zlib';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { h264SpsInfo } from '../src/codecs.js';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });
const S = 1e6;
const [SMALL, LARGE] = [{ width: 320, height: 180, fps: 10 }, { width: 1280, height: 720, fps: 10 }];
// Red, green, blue and skin, one beside the other: by the other matrix each is off by 13 or more somewhere, by its encoder by 6 at most.
const PATCHES = [[200, 40, 32], [40, 160, 60], [40, 60, 200], [220, 180, 150]];
// Nine steps of grey from black to white (0, 32, ..., 255), in 288 x 64 full-range BT.709 H.264 (0.5 s at 10 fps).
const GREYS = [0, 32, 64, 96, 128, 160, 192, 224, 255];
const FULL_RANGE_GREYS = [
  'H4sIADu0MGsC/41UTWgkRRSunpiQDXqRFUSClBo14Mykq2fMZgYaEsPiBFbYg4YVXdua6up0M1VdPVU1k5k9DeJBBEFYWGRR0KMHz3oRFLwsgoIXDXjxInrR',
  'i/fxVWfGzEZ3seiq9+r91/eqGiGEEzsuMqMkQhXkKMyADhmRRZMgtPScVGqIEBJymMborrH0G0LeX8hD7jsb3t1W5/e76L6jAt+h1bQH/Ou2V+Zc+nc0yIvu',
  'n+e/8nr4nwI2eGwN0HUujD3zmMUtfb3vZJxRYLCMz599E+ZF9Mo35aaWxkLPNcMs5ouWh7BXHZrHgjsbbyyzPHHeQ1kGXSxzIz7VrceaJwvHeHCgBZ4V2DK2',
  'K4D/zFgTL9h85Jp2DyjcwXdRB5jOXPDIFbDfJnXSqhOfYJF1R8F2c8Hl0ekU1gZY7XsvfLU2/QU9dgT0xHsy+2J1dc11peKWzcc3rrzvoZX028l+deIO1rV6',
  'hmi1mAcztkR7XtwyQg84/iIcYlHu5jrI2DnZ8oxugu7GQpEgr3wCdG02L8wmxGXqLMbSa0DpILaum69KXlI3nljsHHRb06IQi8BVs9PrsfGpVarsDC2dS4QB',
  'wgQgvAQINmC7mmgOra98L8EIaHNleTr1f778+5e/nnQ+v1X9CZ889cefDmZcw0xpjgmwukH8HdwgnLSSFig6dTDYeunq5RdrTbx3uA+WMWeg2FfFWPDE4sD3',
  'G7XADxogTK0t2ltbx8fHdXfxlKB5XemjLZelnlopwEYVNlO5aWNGu5SFPobLFTZwzLtCsV5I2n7bxzSnYmx46I9gPyKEYMnDlI+wGXSBu4QLMw6JWyMdh6Tu',
  'gxMsWGYjHkcuovOINM2PeEi2MUu1kjQCV4Kt5kJkBrid0U7MLJTA+hLWmNP4hsp5GJAqZEyosVFhelkBprMA/SJSSWK4DWsBtqkGDxMGWCjVoylsormMYCMy',
  'xs8EPs51mYNlklpXR5ZbrgUFI5B3xUDTccSULGhZEUAE/50shxBgqKmzSTSV3IU65tlRagvgenwM6jB4fs5G8KBD4mPDeM7ZwIZNH5cBHCqam9QhzkLWL7CE',
  'p8EBY9wvnEdWAF7QG4ATfGg/9JF7QJy/83b7mU300Nd37ryLKtd+0N0JutX88IOP0dPvPQuKC+zgHoprBz9eH/yv7w1ItLJ3u7V7MDnlXr768JvuRe3d7k5u',
  'njJvTW7+DXYwfLoiBgAA',
];

let dir, server, chrome, page;
const at = (name) => join(dir, name);

/** A lossless film of the four patches. `named` are FFmpeg's words for its primaries and its matrix. */
async function film(name, { width, height, fps }, seconds, [primaries, matrix] = ['bt709', 'bt709'], patches = PATCHES) {
  const side = width / patches.length;
  const boxes = patches.map((rgb, i) => `drawbox=x=${i * side}:y=0:w=${side}:h=${height}:color=0x${Buffer.from(rgb).toString('hex')}:t=fill`);
  await ffmpeg('-f', 'lavfi', '-i', `color=black:s=${width}x${height}:r=${fps}:d=${seconds},format=gbrp,${boxes}`, '-vf',
    `scale=out_color_matrix=${matrix === 'bt709' ? 'bt709' : 'bt601'}:out_range=tv:flags=accurate_rnd+full_chroma_int,format=yuv420p,setparams=color_primaries=${primaries}:color_trc=bt709:colorspace=${matrix}`,
    '-c:v', 'ffv1', at(name));
}

/** Exports `edit` of `name`, or of several files joined, as the file `to`. */
async function exported(name, to, edit = {}, options = {}) {
  const { data, ...done } = await page.run(async (names, edit, { overlay, ...options }) => {
    const media = await Promise.all(names.map(async (name) => engine.open(await (await fetch(`/media/${name}`)).blob())));
    const source = names.length > 1 || edit.canvas ? engine.join(Object.fromEntries(media.map((one, i) => [i + 1, one]))) : media[0];
    if (overlay) options.overlays = [{ image: await createImageBitmap(new ImageData(8, 8)), ...overlay }];
    const { file, release, ...done } = await source.export(edit, { videoBitRate: 3e6, ...options });
    const data = new Uint8Array(await file.arrayBuffer());
    let text = '';
    for (let i = 0; i < data.length; i += 32768) text += String.fromCharCode(...data.subarray(i, i + 32768));
    await release?.();
    for (const one of media) await one.close();
    return { ...done, data: btoa(text) };
  }, [name].flat(), edit, options);
  await writeFile(at(to), Buffer.from(data, 'base64'));
  return done;
}

const names = ({ primaries, transfer, matrix }) => [primaries, transfer, matrix].join(' ');
const boxAt = (data) => {
  const i = data.indexOf('colrnclx');
  assert.ok(i > 0, 'the file has no box with its colours');
  return i;
};

/** What a film says of its colours, in the numbers of FFmpeg: in its box, in the headers at its head, and in those of its pictures, each once. */
async function says(name) {
  const data = await readFile(at(name));
  const i = boxAt(data) + 8;
  const headers = [];
  const { stdout } = await ffmpeg('-i', at(name), '-map', '0:v', '-c', 'copy', '-bsf:v', 'h264_mp4toannexb', '-f', 'h264', '-');
  for (let p = stdout.indexOf('\0\0\x01'); p >= 0; p = stdout.indexOf('\0\0\x01', p + 3)) {
    if ((stdout[p + 3] & 31) === 7) headers.push(h264SpsInfo(stdout.subarray(p, p + 256)));
  }
  const head = names(h264SpsInfo(data.subarray(data.indexOf('avcC') + 4)));
  return { box: [0, 2, 4].map((k) => data.readUInt16BE(i + k)).join(' '), head, headers: [...new Set(headers.map(names))] };
}

/** A copy of the film `name` that says something else of its colours, in its box and in the headers of its pictures. */
async function saying(name, to, box, headers) {
  const [primaries, transfer, matrix] = headers.split(' ');
  await ffmpeg('-i', at(name), '-c', 'copy', '-bsf:v', `h264_metadata=colour_primaries=${primaries}:transfer_characteristics=${transfer}:matrix_coefficients=${matrix}`,
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', at(to)); // for the muxer to write the box at all
  const data = await readFile(at(to));
  box.split(' ').forEach((v, k) => data.writeUInt16BE(Number(v), boxAt(data) + 8 + 2 * k));
  await writeFile(at(to), data);
  assert.deepEqual(await says(to), { box, head: headers, headers: [headers] });
}

/** The colours of the patches in the browser's own player, at each of `times` in seconds. */
async function shown(name, times, isBoxed = true, count = PATCHES.length) {
  let media = name;
  if (!isBoxed) {
    const data = await readFile(at(name));
    data.write('free', boxAt(data));
    await writeFile(at(media = `bare-${name}`), data);
  }
  return page.run(async (name, times, count) => {
    const video = Object.assign(document.createElement('video'), { muted: true, preload: 'auto' });
    // `seeked` may come before the picture does, and then the one before is drawn, or nothing. So each picture is waited for by its own
    // time, and asked for before it can come, the first one too: nobody is told later of one that came while nobody asked. The timer also
    // holds on to the video: Chrome throws one away to which nothing but such a question refers, and then the test would wait for ever.
    const picture = (time, go) => new Promise((resolve, reject) => {
      const told = [];
      const look = (_, { mediaTime }) => {
        told.push(mediaTime);
        if (Math.abs(mediaTime - time) <= 0.1) resolve();
        else video.requestVideoFrameCallback(look);
      };
      video.requestVideoFrameCallback(look);
      video.onerror = () => reject(new Error(video.error.message));
      setTimeout(() => reject(new Error(`no picture for ${time} s in 20 s, only for [${told}]`)), 20000);
      go();
    });
    await picture(0, () => { video.src = `/media/${name}`; });
    const canvas = new OffscreenCanvas(video.videoWidth, video.videoHeight).getContext('2d', { willReadFrequently: true });
    const seen = [];
    for (const time of times) {
      await picture(time, () => { video.currentTime = time; });
      canvas.drawImage(video, 0, 0);
      const y = video.videoHeight / 2;
      seen.push(Array.from({ length: count }, (_, i) => [...canvas.getImageData((i + 0.5) * (video.videoWidth / count), y, 1, 1).data.slice(0, 3)]));
    }
    video.removeAttribute('src');
    video.load();
    return seen;
  }, media, times, count);
}

/** The checksum of each picture as the file has it. */
async function pictures(name) {
  const { stdout } = await ffmpeg('-i', at(name), '-map', '0:v', '-c', 'copy', '-f', 'framemd5', '-');
  return stdout.toString().split('\n').filter((line) => /^\d/.test(line)).map((line) => line.split(',').at(-1).trim());
}

/** Runs `f` with an engine whose decoders have `fault` (`faults.js`). */
async function withFault(fault, f) {
  await page.run((fault) => {
    const [Real, plain] = [Worker, engine];
    window.Worker = class extends Real {
      constructor(url, options) {
        super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
      }
    };
    window.engine = new Engine();
    for (const who of ['screen', 'exporter']) {
      engine[who].start();
      engine[who].worker.postMessage({ fault });
    }
    window.Worker = Real;
    window.mend = () => {
      engine.close();
      window.engine = plain;
    };
  }, fault);
  try {
    return await f();
  } finally {
    await page.run(() => mend());
  }
}

const isNear = (a, b, most) => a.flat(2).every((v, i) => Math.abs(v - b.flat(2)[i]) <= most);

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-colours-'));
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

test('the headers of what an export makes say what its box says, in words that every browser takes right', async () => {
  // Firefox takes BT.709 for all three as soon as one of them is it, so with the matrix of BT.601 none may be.
  const cases = [
    ['small', SMALL, ['bt709', 'bt709'], {}, '1 1 6', '2 6 6'],
    ['large', LARGE, ['bt709', 'bt709'], {}, '1 1 1', '1 1 1'],
    ['small, joined', SMALL, ['bt709', 'bt709'], { canvas: SMALL }, '1 1 1', '1 1 1'],
    ['small, NTSC', SMALL, ['smpte170m', 'smpte170m'], {}, '6 1 6', '6 6 6'],
    ['small, PAL', SMALL, ['bt470bg', 'bt470bg'], {}, '5 1 6', '5 6 6'],
    ['small, P3', SMALL, ['smpte432', 'bt709'], {}, '12 1 6', '12 6 6'],
    ['large, P3', LARGE, ['smpte432', 'bt709'], {}, '12 1 1', '12 1 1'],
    ['small, BT.2020', SMALL, ['bt2020', 'bt709'], {}, '9 1 6', '2 6 6'],
    ['small, without names', SMALL, ['unknown', 'unknown'], {}, '1 1 6', '2 6 6'],
  ];
  for (const [n, [what, size, named, edit, box, headers]] of cases.entries()) {
    await film(`whole-${n}.mkv`, size, 0.5, named);
    const { copied, encodedBy } = await exported(`whole-${n}.mkv`, `whole-${n}.mp4`, edit);
    assert.deepEqual([copied, encodedBy], [false, 'browser'], what);
    assert.deepEqual(await says(`whole-${n}.mp4`), { box, head: headers, headers: [headers] }, what);
    if (named[0] === 'bt2020') continue; // which only the box may say here
    const [both, alone] = [await shown(`whole-${n}.mp4`, [0.25]), await shown(`whole-${n}.mp4`, [0.25], false)];
    assert.ok(isNear(both, alone, 2), `${what}: ${JSON.stringify({ both, alone })}`);
    if (/709|unknown/.test(named[0])) assert.ok(isNear(alone, [PATCHES], 7), `${what}: ${JSON.stringify(alone)}`);
  }
});

test('pictures made anew beside copied ones say what these say, so that no colour jumps', async () => {
  await Promise.all([film('six.mkv', SMALL, 6), film('six-large.mkv', LARGE, 6)]);
  await exported('six.mkv', 'own.mp4');
  await exported('six.mkv', 'own-joined.mp4', { canvas: SMALL });
  await exported('six-large.mkv', 'own-large.mp4');
  const films = [
    ['an export of our own', 'own.mp4', null],
    ['BT.601 in both', 'own.mp4', ['6 6 6', '6 6 6']],
    ['BT.601 in the box alone', 'own.mp4', ['6 6 6', '2 2 2']],
    ['BT.709 in the box alone, below 720 lines', 'own-joined.mp4', ['1 1 1', '2 2 2']],
    ['BT.601 in the box alone, from 720 lines on', 'own-large.mp4', ['1 1 6', '2 2 2']],
    ['other primaries in the headers', 'own.mp4', ['1 1 6', '6 1 6']],
    ['another number for the matrix of BT.601 in the headers', 'own.mp4', ['1 1 6', '1 1 5']],
  ];
  // A key picture comes every two seconds, or each 20 pictures. What is copied: from which picture of the source, how many, to where.
  const jobs = {
    'an image': [{}, { overlay: { x: 0, y: 0, width: 0.1, height: 0.1, fromUs: 2.5 * S, untilUs: 3 * S } }, [1, 2.75, 3.5, 5], [[0, 20, 0], [40, 20, 40]]],
    'a cut': [{ parts: [{ startUs: 0, endUs: 2.5 * S }, { startUs: 3.2 * S, endUs: 6 * S }] }, {}, [1, 2.9, 4], [[0, 25, 0], [40, 20, 33]]],
    'a cut between key pictures': [{ parts: [{ startUs: 0, endUs: 2 * S }, { startUs: 4 * S, endUs: 6 * S }] }, {}, [1, 3], [[0, 20, 0], [40, 20, 20]]],
  };
  for (const [n, [what, from, said]] of films.entries()) {
    const name = said ? `named-${n}.mp4` : from;
    if (said) await saying(from, name, ...said);
    const [source, given] = [await says(name), await pictures(name)];
    for (const [job, [edit, options, times, copies]] of Object.entries(jobs)) {
      const to = `${job.replaceAll(' ', '-')}-${n}.mp4`;
      const done = await exported(name, to, edit, options);
      assert.deepEqual([done.copied, done.fellBack], [true, null], `${what}, ${job}`);
      assert.deepEqual(await says(to), source, `${what}, ${job}`);
      const made = await pictures(to);
      for (const [from, count, there] of copies) assert.deepEqual(made.slice(there, there + count), given.slice(from, from + count), `${what}, ${job}`);
      for (const isBoxed of [true, false]) {
        const seen = await shown(to, times, isBoxed);
        assert.ok(seen.every((one) => isNear(one, seen[0], 3)), `${what}, ${job}, ${isBoxed ? 'box and headers' : 'headers alone'}: ${JSON.stringify(seen)}`);
      }
    }
  }
});

test('an export that is cut, and cut once more, still says the same of its colours', async () => {
  await film('twice.mkv', SMALL, 8);
  await exported('twice.mkv', 'twice.mp4');
  const source = await says('twice.mp4');
  assert.deepEqual(source, { box: '1 1 6', head: '2 6 6', headers: ['2 6 6'] });
  const [before] = await shown('twice.mp4', [1]);
  assert.ok(isNear(before, PATCHES, 7), JSON.stringify(before));
  // Each cut ends between two key pictures, so each makes some pictures anew.
  await exported('twice.mp4', 'once.mp4', { parts: [{ startUs: 0, endUs: 1.5 * S }, { startUs: 2.3 * S, endUs: 8 * S }] });
  await exported('once.mp4', 'again.mp4', { parts: [{ startUs: 0.5 * S, endUs: 3 * S }, { startUs: 4 * S, endUs: 7 * S }] });
  for (const name of ['once.mp4', 'again.mp4']) {
    assert.deepEqual(await says(name), source, name);
    for (const isBoxed of [true, false]) {
      const seen = await shown(name, [0.2, 1.2, 1.7, 2.6, 4.5], isBoxed);
      assert.ok(seen.every((one) => isNear(one, before, 3)), `${name}: ${JSON.stringify(seen)}`);
    }
  }
});

test('films that are joined and copied all say the same of their colours, whatever the headers of each said', async () => {
  await film('pair.mkv', SMALL, 4);
  await exported('pair.mkv', 'named.mp4', { canvas: SMALL });
  await saying('named.mp4', 'silent.mp4', '1 1 1', '2 2 2'); // as the encoders of Firefox and of Safari leave it
  const parts = [{ file: 1, startUs: 0, endUs: 1.5 * S }, { file: 2, startUs: 1.3 * S, endUs: 2.8 * S }, { file: 3, startUs: 1.2 * S, endUs: 4 * S }];
  const done = await exported(['silent.mp4', 'named.mp4', 'silent.mp4'], 'joined.mp4', { parts });
  assert.deepEqual([done.copied, done.fellBack], [true, null]);
  // What counts are the headers that each key picture has; those at the head of the file are the first film's.
  assert.deepEqual(await says('joined.mp4'), { box: '1 1 1', head: '2 2 2', headers: ['1 1 1'] });
  for (const isBoxed of [true, false]) {
    const seen = await shown('joined.mp4', [0.7, 1.8, 2.6, 3.3, 5], isBoxed);
    assert.ok(seen.every((one) => isNear(one, PATCHES, 7)), JSON.stringify(seen));
  }
});

/** That the nine steps of grey of the film `name` are what they should be, as a single picture and in an export; and who decoded that. */
async function greysStay(name, expected = GREYS.map((v) => [v, v, v])) {
  const frame = await page.run(async (name, count) => {
    const media = await engine.open(await (await fetch(`/media/${name}`)).blob());
    const bmp = await media.frame(200_000);
    const c = new OffscreenCanvas(bmp.width, bmp.height).getContext('2d', { willReadFrequently: true });
    c.drawImage(bmp, 0, 0);
    const y = bmp.height / 2;
    const got = Array.from({ length: count }, (_, i) => [...c.getImageData((i + 0.5) * (bmp.width / count), y, 1, 1).data.slice(0, 3)]);
    bmp.close();
    await media.close();
    return got;
  }, name, GREYS.length);
  assert.ok(isNear(frame, expected, 4), `${name} frame: ${JSON.stringify(frame)}`);
  const out = `out-${name}.mp4`;
  const { decodedBy, fellBack } = await exported(name, out, {}, { copy: 'never' });
  for (const isBoxed of [true, false]) {
    const [seen] = await shown(out, [0.2], isBoxed, GREYS.length);
    assert.ok(isNear(seen, expected, 4), `${name} export (${isBoxed ? 'boxed' : 'bare'}): ${JSON.stringify(seen)}`);
  }
  return { decodedBy, fellBack };
}

const fullGreys = () => writeFile(at('full-greys.mp4'), gunzipSync(Buffer.from(FULL_RANGE_GREYS.join(''), 'base64')));

test('a full-range film keeps all nine steps of grey from black to white, on screen and in an export', async () => {
  await fullGreys();
  const boxes = GREYS.map((v, i) => `drawbox=x=${i * 32}:y=0:w=32:h=64:color=0x${Buffer.from([v, v, v]).toString('hex')}:t=fill`);
  await ffmpeg('-f', 'lavfi', '-i', `color=black:s=288x64:r=10:d=0.5,format=gbrp,${boxes}`, '-vf',
    'scale=out_color_matrix=bt709:out_range=pc:flags=accurate_rnd+full_chroma_int,format=yuvj420p,setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709:range=full',
    '-c:v', 'ffv1', at('full-greys.mkv'));
  for (const name of ['full-greys.mp4', 'full-greys.mkv']) await greysStay(name);
});

// A phone can write studio range in the MP4 box even though its H.264 says full and the samples are full.
async function mixedGreys() {
  await fullGreys();
  const name = 'mixed-greys.mp4';
  await ffmpeg('-i', at('full-greys.mp4'), '-c', 'copy', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', at(name));
  const data = await readFile(at(name));
  data[boxAt(data) + 14] = 0;
  assert.equal(h264SpsInfo(data.subarray(data.indexOf('avcC') + 4)).fullRange, true);
  await writeFile(at(name), data);
  return name;
}

test('a copy of full-range H.264 says full range in the MP4 box too, even when the input box is wrong', async () => {
  const { copied } = await exported(await mixedGreys(), 'copied-greys.mp4');
  assert.equal(copied, true);
  const data = await readFile(at('copied-greys.mp4'));
  assert.equal(data[boxAt(data) + 14] >> 7, 1);
  assert.equal(h264SpsInfo(data.subarray(data.indexOf('avcC') + 4)).fullRange, true);
});

// The same nine greys, exported by 0.3.4 on iOS 26.4.1. The samples are 16 to 235. The MP4 says so,
// but both the track header and the two key pictures say full range.
const OLD_GREYS = [
  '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',
];

test('a WebKit export with the wrong range can be opened, encoded again and copied without turning grey', async () => {
  const name = 'old-greys.mp4', data = gunzipSync(Buffer.from(OLD_GREYS.join(''), 'base64'));
  const avcc = data.subarray(data.indexOf('avcC') + 4);
  const old = avcc.subarray(8, 8 + avcc.readUInt16BE(6));
  assert.equal(data[boxAt(data) + 14] >> 7, 0);
  assert.equal(h264SpsInfo(avcc).fullRange, true);
  await writeFile(at(name), data);
  // Use the actual colours of these compressed patches. Only the range flag is wrong.
  await ffmpeg('-i', at(name), '-c', 'copy', '-bsf:v', 'h264_metadata=video_full_range_flag=0', '-color_range', 'tv', at('studio.mp4'));
  const [expected] = await shown('studio.mp4', [0.2], true, GREYS.length);
  assert.ok(isNear(expected.map((rgb) => rgb[1]), GREYS, 3), JSON.stringify(expected));
  await greysStay(name, expected);
  await page.run(() => {
    window.plainEngine = window.engine;
    window.engine = new Engine({ prefer: { decode: 'ffmpeg' } });
  });
  try {
    assert.equal((await greysStay(name, expected)).decodedBy, 'ffmpeg');
  } finally {
    await page.run(() => {
      engine.close();
      window.engine = window.plainEngine;
      delete window.plainEngine;
    });
  }
  const copy = 'old-copy.mp4';
  assert.equal((await exported(name, copy)).copied, true);
  const copied = await readFile(at(copy));
  assert.equal(copied[boxAt(copied) + 14] >> 7, 0);
  assert.equal(h264SpsInfo(copied.subarray(copied.indexOf('avcC') + 4)).fullRange, false);
  assert.ok(!copied.includes(old), 'a key picture still says full range');
  await greysStay(copy, expected);
});

test('it keeps them where the browser squashes full range too, as Firefox does on a Mac, and the browser still decodes it', async () => {
  await fullGreys();
  await withFault('squashed', async () => {
    assert.deepEqual(await greysStay('full-greys.mp4'), { decodedBy: 'browser', fellBack: null });
    assert.deepEqual(await greysStay(await mixedGreys()), { decodedBy: 'browser', fellBack: null });
  });
});

test('blue is as blue as it was where the browser decodes to RGB that has too little of it, as Firefox does', async () => {
  // The fault makes its RGB with a canvas of the processor, and so with libyuv, as Firefox does: (0, 0, 255) becomes (1, 0, 243).
  const patches = [[0, 0, 255], [40, 60, 200], [200, 40, 32], [255, 255, 0]];
  await film('blues.mkv', LARGE, 0.5, ['bt709', 'bt709'], patches);
  await exported('blues.mkv', 'blues.mp4');
  await exported('blues.mp4', 'blues-yuv.mp4', { flip: true });
  const { decodedBy, fellBack } = await withFault('rgb', () => exported('blues.mp4', 'blues-rgb.mp4', { flip: true }));
  assert.deepEqual([decodedBy, fellBack], ['browser', null]);
  const levels = async (name) => {
    const { stdout } = await ffmpeg('-ss', '0.2', '-i', at(name), '-frames:v', '1', '-vf', `scale=${patches.length}:1:flags=area,format=yuv444p`, '-f', 'rawvideo', '-');
    return [...stdout];
  };
  const [yuv, rgb] = [await levels('blues-yuv.mp4'), await levels('blues-rgb.mp4')];
  assert.equal(yuv.length, 3 * patches.length);
  assert.ok(isNear(rgb, yuv, 2), JSON.stringify({ yuv, rgb }));
});

const MAC_FIREFOX = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10.15; rv:162.0) Gecko/20100101 Firefox/162.0';

test('what is read back from the graphics card, as in Firefox on a Mac, has the colours of the film and lies the right way up', async () => {
  await film('four.mkv', LARGE, 1);
  await exported('four.mkv', 'four.mp4');
  // The film is turned, which puts its first colour at the top, and all of it lies on itself, upright and small, at the right.
  const box = { x: 0.55, y: 0.05, width: 0.4, height: 0.4 * (9 / 16) ** 2 };
  const edit = { rotate: 1, over: [{ startUs: 0, endUs: S, atUs: 0, box }] };
  const places = [...PATCHES.map((_, i) => [0.25, (i + 0.5) / PATCHES.length]), ...PATCHES.map((_, i) => [box.x + (box.width * (i + 0.5)) / PATCHES.length, box.y + box.height / 2])];
  const withCard = await launch({ args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist'] });
  try {
    const page = await withCard.page(`http://localhost:${server.address().port}/test/engine.html`);
    await page.until(() => window.ready);
    const [usual, read] = await page.run(async (edit, places, names) => {
      const Real = Worker;
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      const engines = names.map(() => new Engine({ prefer: { draw: 'card' } }));
      for (const engine of engines) for (const who of ['screen', 'player']) engine[who].start();
      window.Worker = Real;
      return Promise.all(engines.map(async (engine, i) => {
        const workers = ['screen', 'player'].map((who) => engine[who].worker);
        if (names[i]) for (const worker of workers) worker.postMessage({ fault: 'named', as: names[i] });
        const media = await engine.open(await (await fetch('/media/four.mp4')).blob());
        const coloursOf = (picture) => {
          const [width, height] = [picture.displayWidth ?? picture.width, picture.displayHeight ?? picture.height];
          const c = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
          c.drawImage(picture, 0, 0);
          picture.close();
          return places.map(([x, y]) => [...c.getImageData(x * width, y * height, 1, 1).data.slice(0, 3)]);
        };
        const box = { maxWidth: 640, maxHeight: 640 };
        const still = coloursOf(await media.frame(500_000, { edit, ...box }));
        let playing;
        await media.play(edit, { ...box, onPicture: (picture) => (playing = coloursOf(picture)) }).done;
        const counts = await Promise.all(workers.map((worker) => new Promise((resolve) => {
          worker.addEventListener('message', ({ data }) => data.fault === 'counts' && resolve(data));
          worker.postMessage({ fault: 'counts' });
        })));
        engine.close();
        return { still, playing, drawn: counts.map(({ drawn }) => drawn), readBack: counts.map(({ readBack }) => readBack) };
      }));
    }, edit, places, [null, MAC_FIREFOX]);
    if (process.env.LOOK) console.log(JSON.stringify({ usual, read }));
    assert.deepEqual([usual.readBack, read.readBack], [[0, 0], read.drawn]);
    assert.ok([...usual.drawn, ...read.drawn].every((drawn) => drawn > 0), JSON.stringify([usual.drawn, read.drawn]));
    for (const how of ['still', 'playing']) {
      assert.ok(isNear(read[how], [PATCHES, PATCHES], 7), `${how}: ${JSON.stringify(read[how])}`);
      assert.ok(isNear(read[how], usual[how], 2), `${how}: ${JSON.stringify([read[how], usual[how]])}`);
    }
  } finally {
    await withCard.close();
  }
});

test('GPU-accelerated export matches FFmpeg filters plane-by-plane across sizes, colours, sub-pixel overlays, routing, and fault fallbacks', async () => {
  await Promise.all([
    film('gpu-hd.mkv', LARGE, 1),
    film('gpu-sd.mkv', SMALL, 1, ['smpte170m', 'smpte170m']),
    film('gpu-port.mkv', { width: 720, height: 1280, fps: 10 }, 1),
    ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=1280x720:r=10:d=1', '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=1',
      '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuvj420p',
      '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'pc',
      '-x264-params', 'colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=on',
      '-c:a', 'aac', '-b:a', '96k', at('gpu-full.mp4')),
    ffmpeg('-f', 'lavfi', '-i', 'color=black:s=640x360:r=30:d=1.5', '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=1.5',
      '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p',
      '-x264-params', 'colorprim=bt709:transfer=bt709:colormatrix=bt709',
      '-c:a', 'aac', '-b:a', '96k', at('gpu-black.mp4')),
    ffmpeg('-f', 'lavfi', '-i', 'color=0x0000ff:s=640x360:r=10:d=0.5',
      '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p10le',
      '-x264-params', 'colorprim=bt709:transfer=bt709:colormatrix=bt709',
      at('gpu-10b-blue.mp4')),
  ]);
  await exported('gpu-hd.mkv', 'gpu-hd.mp4');
  await exported('gpu-sd.mkv', 'gpu-sd.mp4');
  await exported('gpu-port.mkv', 'gpu-port.mp4');
  await ffmpeg('-display_rotation', '-90', '-i', at('gpu-hd.mp4'), '-c', 'copy', at('gpu-rot.mp4'));

  const withCard = await launch({ args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader', '--ignore-gpu-blocklist'] });
  try {
    const cardPage = await withCard.page(`http://localhost:${server.address().port}/test/engine.html`);
    await cardPage.until(() => window.ready);
    const out = await cardPage.run(async () => {
      const Real = Worker;
      const faulty = (prefer) => {
        window.Worker = class extends Real {
          constructor(url, options) {
            super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
          }
        };
        const eng = new Engine({ prefer });
        eng.exporter.start();
        window.Worker = Real;
        return eng;
      };
      const countsOf = (eng) => new Promise((resolve) => {
        const w = eng.exporter.worker;
        const onMsg = ({ data }) => {
          if (data.fault === 'counts') { w.removeEventListener('message', onMsg); resolve(data); }
        };
        w.addEventListener('message', onMsg);
        w.postMessage({ fault: 'counts' });
      });
      const makeSolidOverlay = async (w, h, color) => {
        const c = new OffscreenCanvas(w, h);
        const ctx = c.getContext('2d');
        ctx.fillStyle = color;
        ctx.fillRect(0, 0, w, h);
        return c.convertToBlob({ type: 'image/png' });
      };
      const makeTextOverlay = async () => {
        const c = new OffscreenCanvas(320, 80);
        const ctx = c.getContext('2d');
        ctx.fillStyle = '#e08030'; // non-white without a backing plate catches edge brightening
        ctx.font = 'bold 48px sans-serif';
        ctx.fillText('HELLO 123', 16, 56);
        return c.convertToBlob({ type: 'image/png' });
      };
      const captureExport = async (eng, blobs, edit, opts, faults = [], expectedW = null, expectedH = null) => {
        const w = eng.exporter.worker;
        const captured = [];
        const pending = [];
        const onMsg = ({ data }) => {
          if (data.fault === 'encoded') {
            const pic = data.picture;
            const { codedWidth: pw, codedHeight: ph, timestamp: ts } = pic;
            if ((expectedW === null || pw === expectedW) && (expectedH === null || ph === expectedH)) {
              const buf = new Uint8Array((pw * ph * 3) >> 1);
              const idx = captured.length;
              captured.push({ w: pw, h: ph, ts, buf });
              pending.push(pic.copyTo(buf).finally(() => pic.close()));
              void idx;
            } else {
              pic.close();
            }
          }
        };
        w.addEventListener('message', onMsg);
        w.postMessage({ fault: 'pictures' });
        for (const f of faults) w.postMessage(f);
        const list = Array.isArray(blobs) ? blobs : [blobs];
        const medias = await Promise.all(list.map((b) => eng.open(b)));
        const src = list.length > 1 || edit.canvas ? eng.join(Object.fromEntries(medias.map((m, i) => [i + 1, m]))) : medias[0];
        try {
          const res = await src.export(edit, { copy: 'never', videoBitRate: 4_000_000, ...opts });
          await Promise.all(pending);
          const counts = await countsOf(eng);
          const bytes = res.file.size;
          await res.release?.();
          // Keep only the final (post-fallback, if any) run starting at timestamp 0.
          let start = 0;
          for (let i = captured.length - 1; i >= 0; i--) {
            if (captured[i].ts === 0) { start = i; break; }
          }
          return { frames: captured.slice(start), fellBack: res.fellBack, counts, bytes };
        } finally {
          w.removeEventListener('message', onMsg);
          if (src !== medias[0]) await src.close();
          for (const m of medias) await m.close();
        }
      };
      const planeDiff = (aFrames, bFrames) => {
        if (aFrames.length !== bFrames.length || aFrames.length === 0) {
          return { countMatch: false, aLen: aFrames.length, bLen: bFrames.length };
        }
        const { w, h } = aFrames[0];
        const yLen = w * h;
        const cw = w >> 1;
        const ch = h >> 1;
        const uvLen = cw * ch;
        let maxY = 0, maxU = 0, maxV = 0, maxLeftU = 0, maxLeftV = 0, totalExact = 0, mostY = 0;
        for (let f = 0; f < aFrames.length; f++) {
          const a = aFrames[f].buf, b = bFrames[f].buf;
          let ySum = 0, uSum = 0, vSum = 0, luSum = 0, lvSum = 0, exact = 0;
          for (let i = 0; i < yLen; i++) { const d = Math.abs(a[i] - b[i]); ySum += d; exact += d; if (d > mostY) mostY = d; }
          for (let i = 0; i < uvLen; i++) {
            const du = Math.abs(a[yLen + i] - b[yLen + i]);
            const dv = Math.abs(a[yLen + uvLen + i] - b[yLen + uvLen + i]);
            uSum += du; vSum += dv; exact += du + dv;
            if ((i % cw) < 2) { luSum += du; lvSum += dv; }
          }
          maxY = Math.max(maxY, ySum / yLen);
          maxU = Math.max(maxU, uSum / uvLen);
          maxV = Math.max(maxV, vSum / uvLen);
          maxLeftU = Math.max(maxLeftU, luSum / (ch * 2));
          maxLeftV = Math.max(maxLeftV, lvSum / (ch * 2));
          totalExact += exact;
        }
        return { countMatch: true, n: aFrames.length, w, h, maxY, maxU, maxV, maxLeftU, maxLeftV, totalExact, mostY };
      };
      const lightBoxY = (buf, w, h) => {
        const across = new Float64Array(w);
        let light = 0;
        for (let y = 0; y < h; y++) {
          for (let x = 0; x < w; x++) {
            const more = buf[y * w + x] - 16;
            if (more <= 0) continue;
            light += more;
            across[x] += more;
          }
        }
        if (light === 0) return null;
        let mean = 0;
        for (let x = 0; x < w; x++) mean += across[x] * (x + 0.5);
        mean /= light;
        let varSum = 0;
        for (let x = 0; x < w; x++) varSum += across[x] * (x + 0.5 - mean) ** 2;
        const width = Math.sqrt((12 * varSum) / light + 1);
        return { x: mean - width / 2, width };
      };

      const [hdBlob, sdBlob, portBlob, fullBlob, rotBlob, blackBlob, blue10Blob, whiteOv, textOv] = await Promise.all([
        (await fetch('/media/gpu-hd.mp4')).blob(),
        (await fetch('/media/gpu-sd.mp4')).blob(),
        (await fetch('/media/gpu-port.mp4')).blob(),
        (await fetch('/media/gpu-full.mp4')).blob(),
        (await fetch('/media/gpu-rot.mp4')).blob(),
        (await fetch('/media/gpu-black.mp4')).blob(),
        (await fetch('/media/gpu-10b-blue.mp4')).blob(),
        makeSolidOverlay(128, 64, '#ffffff'),
        makeTextOverlay(),
      ]);

      // 1. Plane-by-plane accuracy across odd-4, W%8==4 (540x960 & 852x480), BT.601, full-range, rotated, fit:blur, joined canvas, cover+zoom.
      const planeCases = [
        ['mod8-4-port', portBlob, {}, { shortSide: 540 }, 540, 960],
        ['mod8-4-land', hdBlob, { canvas: { width: 852, height: 480, fps: 10 }, parts: [{ file: 1, startUs: 0, endUs: 1_000_000 }] }, {}, 852, 480],
        ['odd4-scale', hdBlob, {}, { shortSide: 480 }, 854, 480],
        ['bt709-grade', hdBlob, { look: 'film', brightness: 0.1, contrast: 1.15, saturation: 1.2 }, { shortSide: 480 }, 854, 480],
        ['bt601-sd', sdBlob, { brightness: 0.05, contrast: 1.1 }, { shortSide: 120 }, 214, 120],
        ['full-range', fullBlob, {}, { shortSide: 480 }, 854, 480],
        ['rotated-90', rotBlob, {}, { shortSide: 480 }, 480, 854],
        ['fit-blur', hdBlob, { canvas: { width: 360, height: 640, fps: 10 }, parts: [{ file: 1, startUs: 0, endUs: 1_000_000, fit: 'blur' }] }, {}, 360, 640],
        ['joined-canvas', [hdBlob, portBlob], { canvas: { width: 640, height: 360, fps: 10 }, parts: [{ file: 1, startUs: 0, endUs: 500_000 }, { file: 2, startUs: 0, endUs: 500_000, fit: 'blur' }] }, {}, 640, 360],
        ['cover-zoom', hdBlob, { covers: [{ startUs: 0, endUs: 1_000_000, x: 0.1, y: 0.1, width: 0.25, height: 0.25, shape: 'round', look: 'blocks', strength: 2 }], zooms: [{ fromUs: 0, untilUs: 1_000_000, x: 0.1, y: 0.1, width: 0.6, easeUs: 300_000 }], fadeInUs: 250_000 }, { shortSide: 480 }, 854, 480],
      ];
      const planes = {};
      for (const [name, blobs, edit, opts, ew, eh] of planeCases) {
        const [eGpu, eFf] = [faulty({ draw: 'card' }), faulty({ draw: 'ffmpeg' })];
        const [rGpu, rFf] = await Promise.all([
          captureExport(eGpu, blobs, edit, opts, [], ew, eh),
          captureExport(eFf, blobs, edit, opts, [], ew, eh),
        ]);
        planes[name] = {
          diff: planeDiff(rGpu.frames, rFf.frames),
          gpuFellBack: rGpu.fellBack, gpuCopied: rGpu.counts.copied, gpuDrawn: rGpu.counts.drawn, ffCopied: rFf.counts.copied,
        };
        eGpu.close();
        eFf.close();
      }

      // 2. P1-3: Sub-pixel moving box & shrinking text overlay on GPU export.
      const moveOv = [{ image: whiteOv, x: 0.1, y: 0.2, width: 0.2, height: 0.2, fromUs: 0, untilUs: 1_500_000, move: { x: 0.1 + 25.6 / 640, y: 0.2, width: 0.2, height: 0.2, easeUs: 1_400_000 } }];
      const shrinkOv = [{ image: textOv, x: 0.1, y: 0.2, width: 0.5, height: 0.25, fromUs: 0, untilUs: 1_500_000, move: { x: 0.1, y: 0.2, width: 0.2, height: 0.1, easeUs: 1_400_000 } }];
      const [eOvGpu, eOvFf] = [faulty({ draw: 'card' }), faulty({ draw: 'ffmpeg' })];
      const [rMoveGpu, rMoveFf] = await Promise.all([
        captureExport(eOvGpu, blackBlob, {}, { overlays: moveOv }, [], 640, 360),
        captureExport(eOvFf, blackBlob, {}, { overlays: moveOv }, [], 640, 360),
      ]);
      const gpuBoxes = rMoveGpu.frames.map((f) => lightBoxY(f.buf, 640, 360));
      const ffBoxes = rMoveFf.frames.map((f) => lightBoxY(f.buf, 640, 360));
      let maxEdgeDiff = 0, stalledSteps = 0, maxStepUneven = 0;
      for (let i = 1; i < gpuBoxes.length; i++) {
        maxEdgeDiff = Math.max(maxEdgeDiff, Math.abs(gpuBoxes[i].x - ffBoxes[i].x));
        const dxGpu = gpuBoxes[i].x - gpuBoxes[i - 1].x;
        const dxFf = ffBoxes[i].x - ffBoxes[i - 1].x;
        if (dxFf > 0.1 && Math.abs(dxGpu) < 0.02) stalledSteps++;
        maxStepUneven = Math.max(maxStepUneven, Math.abs(dxGpu - dxFf));
      }
      const [rShrinkGpu, rShrinkFf] = await Promise.all([
        captureExport(eOvGpu, blackBlob, {}, { overlays: shrinkOv }, [], 640, 360),
        captureExport(eOvFf, blackBlob, {}, { overlays: shrinkOv }, [], 640, 360),
      ]);
      const shrinkDiff = planeDiff(rShrinkGpu.frames, rShrinkFf.frames);
      eOvGpu.close();
      eOvFf.close();

      // 3. P1-4: Default `prefer: {}` with hardware GPU routes unscaled exports to FFmpeg (0 byte diff) and scaled exports to GPU.
      const [eDefUnscaled, eDefScaled, eRefUnscaled] = [faulty({}), faulty({}), faulty({ draw: 'ffmpeg' })];
      const [rDefUnscaled, rDefScaled, rRefUnscaled] = await Promise.all([
        captureExport(eDefUnscaled, hdBlob, { brightness: 0.1 }, {}, [{ fault: 'hardware-card' }], 1280, 720),
        captureExport(eDefScaled, hdBlob, {}, { shortSide: 480 }, [{ fault: 'hardware-card' }], 854, 480),
        captureExport(eRefUnscaled, hdBlob, { brightness: 0.1 }, {}, [], 1280, 720),
      ]);
      const routing = {
        unscaledDrawn: rDefUnscaled.counts.drawn, unscaledCopied: rDefUnscaled.counts.copied,
        unscaledDiff: planeDiff(rDefUnscaled.frames, rRefUnscaled.frames),
        scaledDrawn: rDefScaled.counts.drawn, scaledCopied: rDefScaled.counts.copied, scaledFellBack: rDefScaled.fellBack,
      };
      // Exports where any part keeps its pixel size (including zooms at source size) also stay on FFmpeg filters,
      // while a fully blurred off-screen crop (`isBlack && behind !== null`) still resamples and stays on GPU.
      const ePartly = faulty({});
      const rPartly = await captureExport(ePartly, hdBlob, {
        parts: [{ startUs: 0, endUs: 500_000 }, { startUs: 500_000, endUs: 1_000_000, tilt: 2 }],
        zooms: [{ fromUs: 0, untilUs: 300_000, x: 0.25, y: 0.25, width: 0.5 }],
      }, {}, [{ fault: 'hardware-card' }], 1280, 720);
      routing.partlyDrawn = rPartly.counts.drawn;
      ePartly.close();
      const eBlurOnly = faulty({});
      const rBlurOnly = await captureExport(eBlurOnly, hdBlob, {
        canvas: { width: 360, height: 640, fps: 10 },
        parts: [
          { file: 1, startUs: 0, endUs: 500_000, fit: 'blur', zoom: 4, center: { x: 0.5, y: 0 } },
          { file: 1, startUs: 500_000, endUs: 1_000_000, tilt: 2 },
        ],
      }, {}, [{ fault: 'hardware-card' }], 360, 640);
      routing.blurOnlyDrawn = rBlurOnly.counts.drawn;
      routing.blurOnlyCopied = rBlurOnly.counts.copied;
      routing.blurOnlyFellBack = rBlurOnly.fellBack;
      eBlurOnly.close();
      eDefUnscaled.close();
      eDefScaled.close();
      eRefUnscaled.close();

      // 4. P1-5: Software-decoded 10-bit H.264 pure blue falls back cleanly and preserves pure blue (no libyuv 255 -> 241 drop).
      const [e10Gpu, e10Ff] = [faulty({ draw: 'card' }), faulty({ draw: 'ffmpeg' })];
      const [r10Gpu, r10Ff] = await Promise.all([
        captureExport(e10Gpu, blue10Blob, {}, { shortSide: 240 }, [], 426, 240),
        captureExport(e10Ff, blue10Blob, {}, { shortSide: 240 }, [], 426, 240),
      ]);
      const tenBit = { fellBack: r10Gpu.fellBack, diff: planeDiff(r10Gpu.frames, r10Ff.frames) };
      e10Gpu.close();
      e10Ff.close();

      // 5. P1-2 (OUT_OF_MEMORY without context loss at upload/draw/readPixels/readBack), P2-1 (upload throw), and mid-export context loss with overlay & audio.
      const faultCases = [
        ['oom-upload', { fault: 'gl-oom', on: 'upload', after: 2 }],
        ['oom-draw', { fault: 'gl-oom', on: 'draw', after: 4 }],
        ['oom-readPixels', { fault: 'gl-oom', on: 'readPixels', after: 2 }],
        ['oom-readBack', { fault: 'gl-oom', on: 'readBack', after: 2 }],
        ['oom-readBack-last', { fault: 'gl-oom', on: 'readBack', after: 9 }],
        ['throw-upload', { fault: 'gl-throw-upload', after: 2 }],
        ['gone-mid', { fault: 'gone', after: 8 }],
      ];
      const eFaultRef = faulty({ draw: 'ffmpeg' });
      const faultOv = [{ image: whiteOv, x: 0.1, y: 0.1, width: 0.2, height: 0.2, fromUs: 0, untilUs: 1_000_000 }];
      const rFaultRef = await captureExport(eFaultRef, fullBlob, {}, { shortSide: 360, overlays: faultOv }, [], 640, 360);
      eFaultRef.close();
      const faultsOut = {};
      for (const [name, fault] of faultCases) {
        const eF = faulty({ draw: 'card' });
        const rF = await captureExport(eF, fullBlob, {}, { shortSide: 360, overlays: faultOv }, [fault], 640, 360);
        faultsOut[name] = { fellBack: rF.fellBack, bytes: rF.bytes, diff: planeDiff(rF.frames, rFaultRef.frames) };
        eF.close();
      }

      return { planes, overlayMotion: { maxEdgeDiff, stalledSteps, maxStepUneven, shrinkDiff, gpuDrawn: rMoveGpu.counts.drawn }, routing, tenBit, faultsOut };
    });

    for (const [name, r] of Object.entries(out.planes)) {
      assert.equal(r.gpuFellBack, null, `${name}: unexpected fallback ${r.gpuFellBack}`);
      assert.ok(r.gpuCopied <= (name === 'full-range' ? 1 : 0), `${name}: GPU export copied ${r.gpuCopied} frames to CPU`);
      assert.ok(r.gpuDrawn > 0, `${name}: GPU export must draw on WebGL`);
      assert.ok(r.ffCopied >= r.diff.n, `${name}: FFmpeg baseline must copy all frames to CPU (${r.ffCopied} < ${r.diff.n})`);
      assert.equal(r.diff.countMatch, true, `${name}: frame count mismatch ${JSON.stringify(r.diff)}`);
      assert.ok(r.diff.maxY < 2.0, `${name}: max frame Y MAE ${r.diff.maxY.toFixed(2)} >= 2.0`);
      assert.ok(r.diff.maxU < 2.0, `${name}: max frame U MAE ${r.diff.maxU.toFixed(2)} >= 2.0`);
      assert.ok(r.diff.maxV < 2.0, `${name}: max frame V MAE ${r.diff.maxV.toFixed(2)} >= 2.0`);
      assert.ok(r.diff.maxLeftU < 2.0, `${name}: left-2-col U MAE ${r.diff.maxLeftU.toFixed(2)} >= 2.0`);
      assert.ok(r.diff.maxLeftV < 2.0, `${name}: left-2-col V MAE ${r.diff.maxLeftV.toFixed(2)} >= 2.0`);
    }

    assert.ok(out.overlayMotion.gpuDrawn > 0, 'overlay motion must run on GPU');
    assert.equal(out.overlayMotion.stalledSteps, 0, `moving overlay froze on ${out.overlayMotion.stalledSteps} steps`);
    assert.ok(out.overlayMotion.maxEdgeDiff < 0.1, `moving overlay edge diff ${out.overlayMotion.maxEdgeDiff.toFixed(3)} >= 0.1 px`);
    assert.ok(out.overlayMotion.maxStepUneven < 0.05, `moving overlay step error ${out.overlayMotion.maxStepUneven.toFixed(3)} >= 0.05 px`);
    assert.ok(out.overlayMotion.shrinkDiff.mostY < 4, `shrinking text overlay max Y diff ${out.overlayMotion.shrinkDiff.mostY} >= 4`);

    assert.equal(out.routing.unscaledDrawn, 0, 'unscaled export must stay on FFmpeg filters');
    assert.ok(out.routing.unscaledCopied > 0, 'unscaled export must use FFmpeg filter copy');
    assert.equal(out.routing.unscaledDiff.totalExact, 0, 'unscaled default export must match FFmpeg filters byte-for-byte');
    assert.equal(out.routing.partlyDrawn, 0, 'mixed/zoom export with unscaled frames must stay on FFmpeg filters');
    assert.ok(out.routing.blurOnlyDrawn > 0, 'blur-only off-screen crop + tilted export must stay on GPU');
    assert.equal(out.routing.blurOnlyCopied, 0, 'blur-only off-screen crop + tilted export must not copy frames to CPU');
    assert.equal(out.routing.blurOnlyFellBack, null, `blur-only off-screen crop unexpectedly fell back: ${out.routing.blurOnlyFellBack}`);
    assert.ok(out.routing.scaledDrawn > 0, 'scaled default export must use GPU');
    assert.equal(out.routing.scaledCopied, 0, 'scaled default export must not copy frames to CPU');
    assert.equal(out.routing.scaledFellBack, null, `scaled default export unexpectedly fell back: ${out.routing.scaledFellBack}`);

    assert.match(out.tenBit.fellBack ?? '', /draw:/, 'software 10-bit H.264 must fall back to FFmpeg filters');
    assert.equal(out.tenBit.diff.countMatch, true, 'software 10-bit frame count mismatch');
    assert.equal(out.tenBit.diff.totalExact, 0, 'software 10-bit fallback must match FFmpeg filters byte-for-byte');

    for (const [name, r] of Object.entries(out.faultsOut)) {
      assert.match(r.fellBack ?? '', /draw:/, `${name}: must record draw fallback`);
      assert.ok(r.bytes > 0, `${name}: output file empty`);
      assert.equal(r.diff.countMatch, true, `${name}: frame count mismatch ${JSON.stringify(r.diff)}`);
      assert.equal(r.diff.totalExact, 0, `${name}: fallback output must match FFmpeg filters byte-for-byte (no stale/frozen frames)`);
    }
  } finally {
    await withCard.close();
  }
});
