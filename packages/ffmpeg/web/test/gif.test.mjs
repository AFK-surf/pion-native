// Exports as GIF, in a real browser; see engine.test.mjs for what it needs.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, readFile, rm, stat, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });
const S = 1e6;
let dir, server, chrome, page;
const at = (name) => join(dir, name);

// Something in every colour that moves all over the picture, so that no two pictures are alike and 256 colours are few.
const COLOURS = 'gradients=s=640x360:r=24:d=4:speed=0.05:n=6:x0=100:y0=40:x1=500:y1=330:c0=red:c1=0x00ff80:c2=0x2040ff:c3=yellow:c4=0x808080:c5=0xff00c0,format=yuv420p';
// Colours that were never there before in every picture; and a few that stand and move, as on a screen that was filmed.
const NOISE = 'testsrc2=s=480x270:r=12:d=20,format=yuv420p,noise=alls=50:allf=t';
const FLAT = 'color=0x3a6ea5:s=640x360:r=24:d=4,drawbox=20:20:300:200:0xf6f3ee:fill,drawbox=360:40:220:60:0xf5f4ee:fill[a];'
  + 'color=0xc8452d:s=90x80:r=24:d=4[b];[a][b]overlay=x=40+20*t:y=240';
const TALL = 'testsrc2=s=360x640:r=24:d=3';
// A single picture, in colours that are in none of these.
const CARD = 'gradients=s=640x360:r=24:d=0.04:n=4:x0=0:y0=0:x1=639:y1=359:c0=0x3a2414:c1=0xd9a878:c2=0x24301c:c3=0xf2e6d0,format=yuv420p,loop=-1:1';

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-gif-'));
  const sound = ['-f', 'lavfi', '-i', 'sine=d=4', '-c:a', 'aac', '-shortest'];
  await Promise.all([
    ffmpeg('-f', 'lavfi', '-i', COLOURS, ...sound, '-c:v', 'mpeg4', '-q:v', '2', at('wide.mp4')),
    ffmpeg('-f', 'lavfi', '-i', TALL, '-c:v', 'mpeg4', '-q:v', '2', at('tall.mp4')),
    ffmpeg('-f', 'lavfi', '-i', NOISE, '-c:v', 'mpeg4', '-q:v', '2', at('noise.mp4')),
    ffmpeg('-f', 'lavfi', '-i', FLAT, '-c:v', 'mpeg4', '-q:v', '2', '-pix_fmt', 'yuv420p', at('flat.mp4')),
    ffmpeg('-f', 'lavfi', '-i', CARD, '-t', '4', '-c:v', 'ffv1', at('card.mkv')),
    ffmpeg('-f', 'lavfi', '-i', 'sine=d=2', '-c:a', 'aac', at('sound.m4a')),
  ]);
  await ffmpeg('-i', at('wide.mp4'), '-c', 'copy', '-f', 'matroska', at('wide.mkv'));
  await writeFile(at('broken.mkv'), (await readFile(at('wide.mkv'))).subarray(0, (await stat(at('wide.mkv'))).size * 0.6));
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch({ args: ['--disable-gpu'] });
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    window.bytes = async (name) => (await fetch(`/media/${name}`)).blob();
    window.engines = { browser: engine, ffmpeg: new Engine({ prefer: { decode: 'ffmpeg', encode: 'ffmpeg' } }) };
    /** A file by its name, or several by their numbers, joined. */
    window.load = async (what, by) => {
      const own = engines[by];
      if (typeof what === 'string') return own.open(await bytes(what));
      const files = await Promise.all(Object.entries(what).map(async ([id, name]) => [id, await own.open(await bytes(name))]));
      return own.join(Object.fromEntries(files));
    };
    window.faulty = () => {
      const [engine, Real] = [new Engine(), Worker];
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      engine.exporter.start();
      window.Worker = Real;
      return Object.assign(engine, { fail: (fault) => engine.exporter.worker.postMessage(fault) });
    };
    window.painted = async ({ colour, ...place }) => {
      const c = new OffscreenCanvas(60, 40).getContext('2d');
      c.fillStyle = colour;
      c.fillRect(0, 0, 60, 40);
      c.clearRect(20, 10, 20, 20);
      return { ...place, image: await createImageBitmap(c.canvas) };
    };
    window.stored = async () => {
      const names = await storedNames();
      return names.join();
    };
    window.base64 = (blob) => new Promise((resolve) => {
      const reader = Object.assign(new FileReader(), { onload: () => resolve(reader.result.slice(reader.result.indexOf(',') + 1)) });
      reader.readAsDataURL(blob);
    });
    window.why = (work) => Promise.resolve().then(work).then(() => 'none', (error) => error.reason ?? String(error));
  });
  // H.264, which the browser decodes by itself.
  const { data } = await page.run(async () => {
    const media = await load('wide.mp4', 'browser');
    return { data: await base64((await media.export({}, { copy: 'never', videoBitRate: 8e6 })).file) };
  });
  await writeFile(at('wide264.mp4'), Buffer.from(data, 'base64'));
});

after(async () => {
  await chrome?.close();
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

/** What is in the bytes of a GIF: its size, how often it shows (0: for ever), and how long each picture stays, in hundredths. */
function read(bytes) {
  assert.equal(bytes.subarray(0, 6).toString('latin1'), 'GIF89a');
  const found = { width: bytes.readUInt16LE(6), height: bytes.readUInt16LE(8), times: null, delays: [], tables: 0 };
  const tableOf = (flags) => (flags & 0x80 ? 3 << ((flags & 7) + 1) : 0);
  let i = 13 + tableOf(bytes[10]);
  const blocks = () => {
    while (bytes[i] !== 0) i += bytes[i] + 1;
    i++;
  };
  for (;;) {
    const kind = bytes[i++];
    if (kind === 0x3b) break;
    if (kind === 0x21) {
      const label = bytes[i++];
      if (label === 0xf9) found.delays.push(bytes.readUInt16LE(i + 2));
      if (label === 0xff && bytes.subarray(i + 1, i + 12).toString('latin1') === 'NETSCAPE2.0') found.times = bytes.readUInt16LE(i + 14);
      blocks();
    } else {
      assert.equal(kind, 0x2c, `at ${i - 1} of ${bytes.length} is no picture`);
      if (bytes[i + 8] & 0x80) found.tables++;
      i += 9 + tableOf(bytes[i + 8]) + 1;
      blocks();
    }
  }
  assert.equal(i, bytes.length, 'something lies behind the end');
  return found;
}

let made = 0;
/** Exports `what` as a GIF, reads the file in full, and gives what the engine and the file say. */
async function gif(what, edit = {}, options = {}, by = 'browser') {
  const { data, ...done } = await page.run(async (what, edit, options, by) => {
    const media = await load(what, by);
    const overlays = options.overlays ? await Promise.all(options.overlays.map(painted)) : undefined;
    const told = [];
    const asked = { format: 'gif', ...options, overlays };
    const plan = await media.plan(edit, asked);
    const { file, ...done } = await media.export(edit, { ...asked, onProgress: (p) => told.push([p.progress, p.bytes]) });
    const data = await base64(file);
    await media.close();
    return { ...done, plan, told, type: file.type, data };
  }, what, edit, options, by);
  const path = at(`out-${++made}.gif`);
  const bytes = Buffer.from(data, 'base64');
  await writeFile(path, bytes);
  const { stderr } = await ffmpeg('-xerror', '-i', path, '-f', 'null', '-');
  assert.equal(stderr.toString(), '');
  const file = read(bytes);
  assert.deepEqual([file.width, file.height, bytes.length, done.type], [done.width, done.height, done.bytes, 'image/gif']);
  assert.deepEqual([done.copied, done.encodedBy, done.plan.encodedBy, done.plan.bytes], [false, 'ffmpeg', 'ffmpeg', null]);
  assert.deepEqual([done.plan.width, done.plan.height, done.plan.lengthUs], [done.width, done.height, done.lengthUs]);
  return { ...done, path, file };
}

/** All pictures of a file as RGB, one after the other as it holds them. */
const pictures = async (path, { width, height }, filters = 'null') => {
  const { stdout } = await ffmpeg('-i', path, '-vf', `${filters},format=rgb24`, '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
  const each = width * height * 3;
  assert.equal(stdout.length % each, 0);
  return Array.from({ length: stdout.length / each }, (_, i) => stdout.subarray(i * each, (i + 1) * each));
};

/** The mean difference of two pictures, 0..255. */
function apart(a, b) {
  let sum = 0;
  for (let i = 0; i < a.length; i++) sum += Math.abs(a[i] - b[i]);
  return sum / a.length;
}

const EVEN = Array.from({ length: 48 }, (_, i) => Math.round(((i + 1) * 100) / 12) - Math.round((i * 100) / 12));

for (const [name, by] of [['wide264.mp4', 'browser'], ['wide.mp4', 'ffmpeg']]) {
  test(`a GIF has all its pictures, each in its time, and shows for ever, by ${by}`, async () => {
    const r = await gif(name, {}, {}, by);
    assert.deepEqual([r.width, r.height, r.lengthUs, r.decodedBy, r.plan.fps], [480, 270, 4 * S, by, 12]);
    assert.deepEqual(r.file.delays, EVEN);
    assert.deepEqual([r.file.times, r.file.tables], [0, 0], 'for ever, and one table of colours for all');
    assert.deepEqual(r.told, r.told.toSorted((a, b) => a[0] - b[0]));
    assert.deepEqual(r.told.toSorted((a, b) => a[1] - b[1]).at(-1), r.told.at(-1));
    assert.ok(r.told.at(-1)[0] === 1 && r.told.at(-1)[1] <= r.bytes && r.told.at(-1)[1] > r.bytes * 0.9, `${r.told.at(-1)} of ${r.bytes}`);
    const { stdout } = await run('ffprobe', ['-v', 'error', '-count_frames', '-show_entries', 'stream=nb_read_frames:format=duration', '-of', 'csv=p=0', r.path]);
    assert.deepEqual(stdout.trim().split('\n').map(Number), [48, 4]);
  });
}

test('whatever the rate and the length, the times of a GIF do not run away from those of the video', async () => {
  for (const [fps, endUs] of [[12, 3.3 * S], [7, 4 * S], [15, 2.01 * S], [30000 / 1001, 2 * S], [50, 1 * S], [1, 3.4 * S], [12, 0.03 * S]]) {
    const { file, lengthUs } = await gif('wide.mp4', { parts: [{ startUs: 0, endUs }] }, { fps, longSide: 64 });
    const said = `${fps} pictures a second for ${endUs / S} s: ${file.delays}`;
    assert.equal(file.delays.length, Math.max(1, Math.round((lengthUs * fps) / S + 0.0006 * fps)), said);
    let sum = 0;
    for (const [i, delay] of file.delays.entries()) {
      if (i > 0) assert.ok(Math.abs(sum - (i * 100) / fps) <= 0.501, `${said}, picture ${i}`);
      sum += delay;
    }
    assert.ok(Math.abs(sum - lengthUs / 1e4) <= 1, said);
  }
});

test('a GIF of a video shorter than a picture has one, the one shown there', async () => {
  const parts = [[0, 1], [0, 500], [0, 1000], [0, 1100], [0, 1200], [0, 19_000], [2_010_300, 2_010_800], [1 * S, 1_010_000, 16]];
  const edits = parts.map(([startUs, endUs, speed = 1]) => ({ parts: [{ startUs, endUs, speed }] }));
  edits.push({ parts: [{ startUs: 0, endUs: 200 }, { startUs: 3 * S, endUs: 3 * S + 200 }] });
  for (const by of ['browser', 'ffmpeg']) {
    for (const edit of edits) {
      for (const fps of [12, 50]) {
        const r = await gif('wide264.mp4', edit, { fps }, by);
        const said = `${by}, ${fps} a second: ${JSON.stringify(edit)}`;
        if (r.lengthUs < 9000) assert.deepEqual(r.file.delays, [2], said); // the least that browsers heed
        assert.deepEqual([r.file.delays.length, r.plan.fps], [1, fps], said);
        const shown = await page.run(async (us, w, h) => {
          const media = await load('wide264.mp4', 'browser');
          const bitmap = await media.frame(us, { maxWidth: w, maxHeight: h });
          const c = new OffscreenCanvas(w, h).getContext('2d');
          c.drawImage(bitmap, 0, 0);
          bitmap.close();
          await media.close();
          return await base64(new Blob([c.getImageData(0, 0, w, h).data]));
        }, edit.parts[0].startUs, r.width, r.height);
        const want = Buffer.from(shown, 'base64').filter((_, i) => i % 4 < 3);
        const [got] = await pictures(r.path, r);
        assert.ok(apart(got, want) < 6, `${said}: ${apart(got, want)}`);
      }
    }
  }
});

const COLOURED = 'split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse=dither=bayer:bayer_scale=3:diff_mode=rectangle';
const FADED = { fadeInUs: 0.5 * S, fadeOutUs: 1 * S };
const CASES = [
  ['as it is', 'wide264.mp4', {}],
  ['turned, cut and in other colours', 'wide.mp4', { rotate: 1, zoom: 1.3, center: { x: 0.4, y: 0.6 }, look: 'film', saturation: 0.6 }],
  ['joined', { 1: 'wide264.mp4', 2: 'tall.mp4' }, {
    canvas: { width: 640, height: 360, fps: 24 },
    parts: [{ file: 1, startUs: 1 * S, endUs: 2 * S }, { file: 2, startUs: 0.5 * S, endUs: 2 * S }, { file: 1, startUs: 0, endUs: 0.5 * S }],
  }],
  // One the browser decodes and one FFmpeg does. No bars of a single colour, which are now and then among the 256 just as they are.
  ['with transitions', { 1: 'wide264.mp4', 2: 'wide.mp4' }, {
    canvas: { width: 640, height: 360, fps: 24 },
    parts: [
      { file: 1, startUs: 0, endUs: 1.5 * S },
      { file: 2, startUs: 2.2 * S, endUs: 3.7 * S, enter: { kind: 'dissolve', lengthUs: 1 * S } },
      { file: 1, startUs: 0.5 * S, endUs: 1.5 * S, enter: { kind: 'push', lengthUs: 0.5 * S } },
    ],
  }],
  ['with a picture in the picture', { 1: 'wide264.mp4', 2: 'wide.mp4' }, {
    canvas: { width: 640, height: 360, fps: 24 }, parts: [{ file: 1, startUs: 0, endUs: 2 * S }],
    over: [{ file: 2, startUs: 1 * S, endUs: 2 * S, atUs: 0.5 * S, box: { x: 0.3, y: 0.1, width: 0.6, height: 0.6 }, radius: 0.2 }],
  }],
  ['tall in a wide canvas', { 1: 'tall.mp4' }, { canvas: { width: 640, height: 360, fps: 24 }, parts: [{ file: 1, startUs: 0, endUs: 2 * S, fit: 'whole' }] }],
  ['tall, with itself out of focus around it', { 1: 'tall.mp4' }, { canvas: { width: 640, height: 360, fps: 24 }, parts: [{ file: 1, startUs: 0, endUs: 2 * S, fit: 'blur' }] }],
  ['quick and slow', 'wide264.mp4', { parts: [{ startUs: 0, endUs: 2 * S, speed: 2 }, { startUs: 2 * S, endUs: 3 * S, speed: 0.5 }] }],
  ['faded', 'wide264.mp4', FADED],
  ['nearer for a while', 'wide264.mp4', { zooms: [{ fromUs: 0.7 * S, untilUs: 3.1 * S, x: 0.5, y: 0.1, width: 0.4 }] }],
  ['with images on it, one of them for a while', 'wide264.mp4', {}, [
    { colour: '#f0c', x: 0.1, y: 0.1, width: 0.3, height: 0.3 },
    { colour: '#0f4', x: 0.5, y: 0.55, width: 0.3, height: 0.3, fromUs: 1 * S, untilUs: 2.5 * S },
  ]],
];
for (const [how, what, edit, overlays = null] of CASES) {
  test(`a GIF shows the edit at the chosen frame rate: ${how}`, async () => {
    const r = await gif(what, edit, { overlays });
    const got = await pictures(r.path, r);
    assert.equal(got.length, Math.round((r.lengthUs * 12) / S));
    // Of a quicker part, which of several pictures is taken goes by the rate of the video, and so does how far a transition
    // is, so there it is one of 12 a second. Only there: with a canvas, the colours of an edit are changed after those of the file became BT.709.
    const goesByRate = edit.parts?.some((part) => part.speed > 1 || part.enter);
    const slow = goesByRate ? { ...edit, canvas: { width: 640, height: 360, ...edit.canvas, fps: 12 } } : edit;
    const shown = await page.run(async (what, edit, overlays, n, w, h) => {
      const media = await load(what, 'browser');
      const images = await Promise.all((overlays ?? []).map(painted));
      const c = new OffscreenCanvas(w, h).getContext('2d', { willReadFrequently: true });
      const out = [];
      for (let i = 0; i < n; i++) {
        const us = Math.ceil((i * 1e6) / 12);
        const bitmap = await media.frame(us, { edit, maxWidth: w, maxHeight: h });
        if (bitmap.width !== w || bitmap.height !== h) throw new Error(`${bitmap.width}x${bitmap.height}, not ${w}x${h}`);
        c.drawImage(bitmap, 0, 0);
        bitmap.close();
        for (const { image, x, y, width, height, fromUs = 0, untilUs = Infinity } of images) {
          if (us >= fromUs && us < untilUs) c.drawImage(image, x * w, y * h, width * w, height * h);
        }
        const { data } = c.getImageData(0, 0, w, h);
        const rgb = new Uint8Array(w * h * 3);
        for (let p = 0, q = 0; p < data.length; p += 4) for (let k = 0; k < 3; k++) rgb[q++] = data[p + k];
        out.push(await base64(new Blob([rgb])));
      }
      await media.close();
      return out;
    }, what, slow, overlays, got.length, r.width, r.height);
    const want = shown.map((one) => Buffer.from(one, 'base64'));
    // 256 colours are few: what the ffmpeg command makes of these very pictures is as far from them.
    await writeFile(at('shown.rgb'), Buffer.concat(want));
    await ffmpeg('-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', `${r.width}x${r.height}`, '-r', '12', '-i', at('shown.rgb'), '-lavfi', `format=bgra,${COLOURED}`, at('shown.gif'));
    const native = await pictures(at('shown.gif'), r);
    const [off, least] = [got, native].map((all) => all.map((one, i) => apart(one, want[i])));
    const said = `${how}: ${off.map((v, i) => `${v.toFixed(1)}/${least[i].toFixed(1)}`)}`;
    console.log(`# ${said}`);
    for (const [i, v] of off.entries()) assert.ok(v < least[i] * 1.6 + 0.5, `picture ${i} of ${said}`); // the rest: the browser scales otherwise
    // Nor is any of them its neighbour.
    for (const [i, one] of got.entries()) {
      for (const j of [i - 1, i + 1]) {
        if (want[j] && apart(want[i], want[j]) > 2 * off[i]) assert.ok(apart(one, want[j]) > off[i], `${how}: picture ${i} looks like ${j}`);
      }
    }
  });
}

test('a single green picture at the cut survives at 20 fps but gives way to blue at 8 and 12 fps', async () => {
  // Red ends at the cut. Green starts there and blue starts 1/30 s later. At 12 fps both starts round to frame 0.
  const source = "color=blue:s=96x64:r=30:d=2,drawbox=c=red:t=fill:enable='lt(n,30)',drawbox=c=lime:t=fill:enable='eq(n,30)'";
  await ffmpeg('-f', 'lavfi', '-i', source, '-c:v', 'mpeg4', '-q:v', '2', at('marker.mp4'));
  const edit = { parts: [{ startUs: S, endUs: 1.4 * S }] };
  const still = await page.run(async (edit) => {
    const media = await load('marker.mp4', 'ffmpeg');
    const bitmap = await media.frame(0, { edit });
    const c = new OffscreenCanvas(1, 1).getContext('2d');
    c.drawImage(bitmap, 0, 0, 1, 1);
    bitmap.close();
    await media.close();
    return [...c.getImageData(0, 0, 1, 1).data];
  }, edit);
  const only = (rgb, channel) => [0, 1, 2].every((i) => i === channel ? rgb[i] > 200 : rgb[i] < 50);
  assert.ok(only(still, 1), `green at the cut: ${still}`);
  for (const [fps, channel] of [[8, 2], [12, 2], [20, 1]]) {
    const r = await gif('marker.mp4', edit, { fps }, 'ffmpeg');
    const [first] = await pictures(r.path, r);
    assert.ok(only(first, channel), `${fps} fps: ${first.subarray(0, 3).join()}`);
  }
});

for (const film of ['wide.mp4', 'noise.mp4', 'flat.mp4']) {
  test(`a GIF of ${film} matches ffmpeg in size and quality given the same scaled pictures`, async () => {
    // Compare the two encoders on the same YUV 4:2:0 pictures. This excludes scaling and chroma subsampling,
    // which alone can change the size and quality of a GIF of flat colours.
    const r = await page.run(async (film) => {
      const own = faulty();
      const written = [];
      own.exporter.worker.addEventListener('message', ({ data }) => data.fault === 'written' && written.push(data));
      own.fail({ fault: 'gif' });
      const media = await own.open(await bytes(film));
      const { file, width, height } = await media.export({}, { format: 'gif' });
      const pictures = [];
      for (const { planes } of written) {
        const rows = planes.flatMap(({ data, stride }, i) => {
          const [w, h] = i === 0 ? [width, height] : [width / 2, height / 2];
          return Array.from({ length: h }, (_, y) => data.subarray(y * stride, y * stride + w));
        });
        pictures.push(await base64(new Blob(rows)));
      }
      const done = { width, height, pictures, matrices: [...new Set(written.map((one) => one.matrix))], file: await base64(file) };
      await own.close();
      return done;
    }, film);
    assert.deepEqual(r.matrices, [1]); // BT.709
    await writeFile(at('ours.gif'), Buffer.from(r.file, 'base64'));
    await writeFile(at('written.yuv'), Buffer.concat(r.pictures.map((one) => Buffer.from(one, 'base64'))));
    const written = ['-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-s', `${r.width}x${r.height}`, '-r', '12', '-i', at('written.yuv')];
    // Without these flags the command takes a quicker way to RGB, in blocks of four pixels.
    const rgb = 'scale=in_color_matrix=bt709:flags=bicubic+accurate_rnd+full_chroma_int+full_chroma_inp,format=bgra';
    await ffmpeg(...written, '-lavfi', `${rgb},${COLOURED}`, at('native.gif'));
    // Pair by picture number. setpts alone truncates 1/12 s to 8 hundredths on the GIF clock,
    // so psnr can compare a picture with its neighbour on the raw video's 1/12 s clock.
    const byNumber = 'settb=1/12,setpts=N';
    const [native, ours] = await Promise.all(['native.gif', 'ours.gif'].map(async (name) => {
      const { stdout, stderr } = await run('ffmpeg', ['-hide_banner', '-i', at(name), ...written, '-lavfi',
        `[0:v]${byNumber},format=rgb24[a];[1:v]${rgb},format=rgb24,${byNumber}[b];[a][b]psnr=stats_file=-`, '-f', 'null', '-']);
      assert.equal(stdout.trim().split('\n').length, r.pictures.length, name);
      return { psnr: Number(/average:([\d.]+)/.exec(stderr)[1]), bytes: (await stat(at(name))).size };
    }));
    console.log(`# ${JSON.stringify({ native, ours })}`);
    assert.ok(ours.psnr >= native.psnr - 0.3, JSON.stringify({ native, ours }));
    assert.ok(Math.abs(ours.bytes / native.bytes - 1) <= 0.05, JSON.stringify({ native, ours }));
  });
}

test('what a GIF is asked for goes with it, and nothing larger than the video comes out', async () => {
  const r = await page.run(async () => {
    const [media, sound] = [await load('wide.mp4', 'browser'), await load('sound.m4a', 'browser')];
    const size = async (edit, options) => {
      const { width, height } = await media.plan(edit, { format: 'gif', ...options });
      return `${width}x${height}`;
    };
    const no = async (options, of = media) => [await why(() => of.plan({}, options)), await why(() => of.export({}, options))].join();
    const out = {
      sizes: [await size({}, {}), await size({ rotate: 1 }, {}), await size({}, { longSide: 1080 }), await size({ aspect: 1 }, { longSide: 1080 }), await size({}, { longSide: 16 })],
      refused: [],
      silent: await no({ format: 'gif', sounds: [{ media: sound, atUs: 0 }], longSide: 32 }),
      noPicture: await no({ format: 'gif' }, sound),
    };
    for (const options of [
      { format: 'webp' }, { format: 'GIF' }, { format: 'toString' }, { shortSide: 240 }, { videoBitRate: 1e6 }, { copy: 'never' }, { copy: 'auto' },
      { longSide: 15 }, { longSide: 1081 }, { longSide: '480' }, { longSide: NaN }, { fps: 0 }, { fps: 51 }, { fps: null }, { format: undefined, longSide: 480 }, { format: 'mp4', fps: 12 },
    ]) out.refused.push(`${JSON.stringify(options)} ${await no({ format: 'gif', ...options })}`);
    await Promise.all([media.close(), sound.close()]);
    return out;
  });
  assert.deepEqual(r.sizes, ['480x270', '270x480', '640x360', '360x360', '16x10']);
  assert.deepEqual([r.silent, r.noPicture], ['none,none', 'no-picture,no-picture']);
  for (const one of r.refused) assert.ok(one.endsWith(' bad-edit,bad-edit'), one);
});

test('a GIF that is called off or fails leaves nothing behind, says why, and the next one is whole', async () => {
  const r = await page.run(async () => {
    const root = await navigator.storage.getDirectory();
    const handle = await root.getFileHandle('chosen.gif', { create: true });
    const old = await handle.createWritable();
    await old.write('before');
    await old.close();
    const own = faulty();
    const media = await own.open(await bytes('wide264.mp4'));
    const first = await media.export({}, { format: 'gif' });
    const whole = await base64(first.file);
    const before = await stored();
    const out = [];
    const tried = async (what, options, fault) => {
      if (fault) own.fail(fault);
      const reason = await why(() => media.export({}, { format: 'gif', ...options }));
      out.push([what, reason, (await stored()) === before, (await base64(first.file)) === whole, await (await handle.getFile()).text()]);
    };
    // In the first round nothing is written yet, in the second some of it.
    for (const to of [undefined, handle]) {
      for (const share of [0.1, 0.6]) {
        const abort = new AbortController();
        let written = 0;
        await tried(`cancelled at ${share}`, {
          handle: to, signal: abort.signal, onProgress: ({ progress, bytes }) => { if (progress >= share) { written = bytes; abort.abort(); } },
        });
        out.at(-1).push(share < 0.5 || written > 0);
      }
      for (const fault of [{ fault: 'write', how: 'short', after: 1000 }, { fault: 'write', how: 'QuotaExceededError', after: whole.length >> 1 }]) {
        if (!to || fault.how !== 'short') await tried(`full: ${fault.how}`, { handle: to }, fault);
      }
    }
    await tried('gone', {}, { fault: 'unreadable' });
    const busy = media.export({}, { format: 'gif' });
    const second = await why(() => media.export({}, { format: 'gif' }));
    const next = await busy;
    const same = (await base64(next.file)) === whole;
    own.close();
    await root.removeEntry('chosen.gif');
    return { out, second, same, fellBack: next.fellBack };
  });
  for (const [what, reason, same, first, chosen, written = true] of r.out) {
    const want = what.startsWith('cancelled') ? 'cancelled' : what === 'gone' ? 'file-gone' : 'no-space';
    assert.deepEqual([reason, same, first, chosen, written], [want, true, true, 'before', true], what);
  }
  assert.deepEqual([r.out.length, r.second, r.same, r.fellBack], [8, 'busy', true, null]);
});

test('a GIF that is given up leaves nothing in the memory of FFmpeg, and no more of it is written', async () => {
  const { spare, sizes, late } = await page.run(async () => {
    const code = `
      import { loadFfmpeg } from '${location.origin}/src/load.js';
      onunhandledrejection = ({ reason }) => { throw reason; };
      const { grow } = WebAssembly.Memory.prototype;
      onmessage = async ({ data: blob }) => {
        const ff = await loadFfmpeg();
        const size = { width: 480, height: 270 };
        const spare = () => { // the bytes that it can have before its memory has to grow
          const taken = [];
          WebAssembly.Memory.prototype.grow = () => { throw new RangeError('No more.'); };
          for (let n = 1 << 24; n >= 1024; n >>= 1) for (let p; (p = ff.core._malloc(n)) !== 0; ) taken.push([p, n]);
          WebAssembly.Memory.prototype.grow = grow;
          for (const [p] of taken) ff.core._free(p);
          return taken.reduce((sum, [, n]) => sum + n, 0);
        };
        const told = { spare: [], sizes: [], late: 0 };
        for (let i = 0; i < 6; i++) {
          let isOver = false;
          const file = {
            size: 0,
            write(bytes, at) {
              if (isOver) told.late += bytes.length;
              this.size = Math.max(this.size, at + bytes.length);
            },
          };
          const gif = ff.openGif(file, size);
          for (const round of [1, 2]) {
            const job = ff.openJob(blob, null, {
              ...size, parts: [{ startUs: 0, endUs: 3e5, speed: 1 }], joined: true, video: true, audio: false, decodeOutside: false, encodeOutside: true,
              fpsNum: 12, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: 'fps=fps=12:start_time=0', audioFilters: '',
            });
            for (let f = job.pull(); f !== false; f = job.pull()) f === null ? job.step() : gif.push(job);
            job.close();
            if (round === 1) gif.colours();
          }
          isOver = true;
          gif.close();
          told.spare.push(spare());
          told.sizes.push(file.size);
        }
        postMessage(told);
      };`;
    const worker = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
    const done = new Promise((resolve, reject) => Object.assign(worker, { onmessage: ({ data }) => resolve(data), onerror: (event) => reject(new Error(event.message)) }));
    worker.postMessage(await bytes('noise.mp4'));
    return done.finally(() => worker.terminate());
  });
  console.log(`# ${spare} bytes to spare, ${sizes} written, ${late} too late`);
  assert.ok(sizes.every((size) => size > 1e5), `${sizes}`);
  assert.ok(Math.abs(spare.at(-1) - spare[1]) < 5e4, `${spare}`);
  assert.equal(late, 0);
});

test('a GIF of a film that breaks off or has no good picture is an error, as an MP4 of it is', async () => {
  const r = await page.run(async () => {
    const out = [];
    const good = new Uint8Array(await (await bytes('wide264.mp4')).arrayBuffer());
    const view = new DataView(good.buffer);
    for (let at = 0; at < good.length; at += view.getUint32(at)) {
      if (String.fromCharCode(...good.subarray(at + 4, at + 8)) === 'mdat') good.fill(0, at + 8, at + view.getUint32(at));
    }
    for (const file of [await bytes('broken.mkv'), new Blob([good])]) {
      for (const by of ['browser', 'ffmpeg']) {
        const media = await engines[by].open(file);
        const before = await stored();
        out.push([await why(() => media.export({}, { copy: 'never' })), await why(() => media.export({}, { format: 'gif' })), (await stored()) === before]);
        await media.close();
      }
    }
    return out;
  });
  assert.deepEqual(r, [...Array(2).fill(['incomplete', 'incomplete', true]), ...Array(2).fill(['no-picture', 'no-picture', true])]);
});

test('a decoder of the browser that fails in either round is replaced, and the GIF begun anew', async () => {
  const r = await page.run(async () => {
    const out = [];
    for (const from of [0.1, 0.6]) {
      const own = faulty();
      const media = await own.open(await bytes('wide264.mp4'));
      let armed = false;
      const onProgress = ({ progress }) => {
        if (progress < from || armed) return;
        armed = true;
        own.fail({ fault: 'dies', after: 0 });
      };
      const { decodedBy, fellBack, file } = await media.export({}, { format: 'gif', onProgress });
      out.push([decodedBy, typeof fellBack, await base64(file)]);
      own.close();
    }
    return out;
  });
  for (const [decodedBy, fellBack, data] of r) {
    assert.deepEqual([decodedBy, fellBack, read(Buffer.from(data, 'base64')).delays], ['ffmpeg', 'string', EVEN]);
  }
});

test('an MP4 is the same to the byte whether a GIF was made before it or not', async () => {
  const [before, after] = await page.run(async () => {
    const out = [];
    const own = new Engine({ prefer: { decode: 'ffmpeg', encode: 'ffmpeg' } });
    const media = await own.open(await bytes('wide.mp4'));
    for (let i = 0; i < 2; i++) {
      out.push(await base64((await media.export({ brightness: 0.1 })).file));
      await media.export({ brightness: 0.1 }, { format: 'gif', longSide: 100 });
    }
    own.close();
    return out;
  });
  assert.ok(before === after && before.length > 0);
});

const STAYS = [
  ['a picture that comes later', { 1: 'wide264.mp4', 2: 'card.mkv' }, [[1, 0, 1], [1, 1, 2], [2, 0, 2]], [[1, 0, 1], [2, 0, 2], [1, 1, 2]]],
  ['an image that comes later, on a picture that was there all along,', { 2: 'card.mkv' }, [[2, 0, 4]], [[2, 0, 4]], { colour: '#0f4', x: 0.2, y: 0.2, width: 0.6, height: 0.6, fromUs: 1 * S }],
];
for (const [what, files, last, before, image] of STAYS) {
  test(`${what} has its colours where it stays to the end of a GIF, as where it goes again`, async () => {
    const canvas = { width: 640, height: 360, fps: 24 };
    // How far the picture at 2.5 s, or the last one, is from the one shown there.
    const offAt = async (order, untilUs, us) => {
      const edit = { canvas, parts: order.map(([file, from, until]) => ({ file, startUs: from * S, endUs: until * S })) };
      const overlays = image ? [{ ...image, untilUs }] : null;
      const r = await gif(files, edit, { overlays });
      const shown = await page.run(async (files, edit, overlays, us, w, h) => {
        const media = await load(files, 'browser');
        const c = new OffscreenCanvas(w, h).getContext('2d');
        const bitmap = await media.frame(us, { edit, maxWidth: w, maxHeight: h });
        c.drawImage(bitmap, 0, 0);
        bitmap.close();
        for (const { image, x, y, width, height } of await Promise.all((overlays ?? []).map(painted))) c.drawImage(image, x * w, y * h, width * w, height * h);
        await media.close();
        return await base64(new Blob([c.getImageData(0, 0, w, h).data]));
      }, files, edit, overlays, us, r.width, r.height);
      return apart((await pictures(r.path, r))[Math.floor((us * 12) / S)], Buffer.from(shown, 'base64').filter((_, i) => i % 4 < 3));
    };
    const [stays, goes] = [await offAt(last, 4 * S, 3.9 * S), await offAt(before, 3 * S, 2.5 * S)];
    console.log(`# ${what}: ${stays.toFixed(2)} of 255 off where it stays, ${goes.toFixed(2)} where it goes`);
    assert.ok(goes < 6 && stays < goes * 1.2 + 0.2, `${stays} and ${goes}`);
  });
}

test('a GIF needs no more memory the longer it is, even where each picture has new colours', async () => {
  const peakOf = (film, parts) => page.run(async (film, parts) => {
    const own = new Engine({ prefer: { decode: 'ffmpeg' } }); // each with an FFmpeg of its own, whose memory only grows
    const media = await own.open(await bytes(film));
    const { memoryBytes } = await media.export({ parts }, { format: 'gif' });
    own.close();
    return memoryBytes / 2 ** 20;
  }, film, parts);
  const same = [await peakOf('wide.mp4', [{ startUs: 0, endUs: 4 * S }]), await peakOf('wide.mp4', Array(15).fill({ startUs: 0, endUs: 4 * S }))];
  const fresh = [await peakOf('noise.mp4', [{ startUs: 0, endUs: 1 * S }]), await peakOf('noise.mp4', [{ startUs: 0, endUs: 20 * S }])];
  console.log(`# MiB ${same} ${fresh}`);
  assert.ok(same[1] - same[0] <= 16, `${same}`);
  assert.ok(fresh[1] - fresh[0] <= 50, `${fresh}`);
});
