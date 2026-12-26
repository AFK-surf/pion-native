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
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';
import { h264SpsInfo } from '../src/codecs.js';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });
const S = 1e6;
const [SMALL, LARGE] = [{ width: 320, height: 180, fps: 10 }, { width: 1280, height: 720, fps: 10 }];
// Red, green, blue and skin, one beside the other: by the other matrix each is off by 13 or more somewhere, by its encoder by 6 at most.
const PATCHES = [[200, 40, 32], [40, 160, 60], [40, 60, 200], [220, 180, 150]];

let dir, server, chrome, page;
const at = (name) => join(dir, name);

/** A lossless film of the four patches. `named` are FFmpeg's words for its primaries and its matrix. */
async function film(name, { width, height, fps }, seconds, [primaries, matrix] = ['bt709', 'bt709']) {
  const side = width / PATCHES.length;
  const boxes = PATCHES.map((rgb, i) => `drawbox=x=${i * side}:y=0:w=${side}:h=${height}:color=0x${Buffer.from(rgb).toString('hex')}:t=fill`);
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
async function shown(name, times, isBoxed = true) {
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
  }, media, times, PATCHES.length);
}

/** The checksum of each picture as the file has it. */
async function pictures(name) {
  const { stdout } = await ffmpeg('-i', at(name), '-map', '0:v', '-c', 'copy', '-f', 'framemd5', '-');
  return stdout.toString().split('\n').filter((line) => /^\d/.test(line)).map((line) => line.split(',').at(-1).trim());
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
