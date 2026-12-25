// Exports that put the pictures of the file into the MP4 as they are, in a real browser; see engine.test.mjs for what it needs.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { gunzipSync } from 'node:zlib';
import { launch } from './chrome.mjs';
import { serve } from '../serve.mjs';

const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { encoding: 'buffer', maxBuffer: 1 << 28 });
let dir, server, chrome, page;
const at = (name) => join(dir, name);

// 48 pictures of 64x64, 25 a second, no two alike, with B pictures and a key picture every 12: closed groups, and open
// ones, where three pictures that are shown before a key picture come after it. No encoder of FFmpeg's own makes these.
const SAMPLES = {
  closed264: [
    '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',
  ],
  open264: [
    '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',
  ],
  closed265: [
    'H4sICErnLWsCA2Nsb3NlZDI2NS5tcDQAY2BgkEkrqSzILM7PZWBgYgDRQGyUW2BiyMDAwJFWlJrKwMDSkZuSWALkm2owrme98bf0el/FuvzNx92zHn55fJaxalHXeobQWHemx+2HixeXdJSp2am8bd3Dtf9ivIjA',
    'pbQEoEYLJsYLip4PeRJ2X+OoP5TEqvz2cH29bdBm/hN8jx89nMUouMvX7oWu65TN5p/tIiLt9p88t3wzm/2k0w5AvQJMjA9cplYknHx9X2O/2LFuBaAYNwPjA5W/dd1sER07oNy0rX/deCaAubpA2xwmhdYeMZDQ',
    'c/j3cYJhv8ZCOY+K82XFj0VeMrz33hT8PW5O1P0X1xfzcJU+AGrgBVpxSDU0vrBZ55XSAqAAD9DAZV+vX9KRVACbCOI/0g3/LmHkUHsAyJcG2hCxHaiBh417w783EmGap5eJ/dnKu39iUQNIORPjQyfVoPrCZhWY',
    '9odqX/97bEhtAGs3AoVjx9+06u65K/63PGMyrzqy83bL3Y3JBnLXSs41b9qnPOPe+Uf3j/O2x8ke/Gh103kjSJcCLBB3/nvDFvhDYmlU9dmSOa6G1eLRITZ/dx7bBLEZHFin331Sa0AOKA9sAaUJCygL1i6gqVe1',
    '8gy3N1TbLHRhKvH6sPpV/jPB8hNrjonMtPoANRoaSPAwgYRRAthTiDA6AOaLI4XRhL/27/JXc93Y+XONBEr46MC0QsInBRI+GqDwmfE3/eqZq7V2gVNv8Rq1REv99zGISr5ZnTXtpcjHL0pzi5YlZm6AWgNJWn8u',
    '5yceDb/yxHrF6T0HrgCluGCBAfc7JM2A7YAHxQawrAxSmjnwx/HDrE+uGxTfFmQeXXDq7XVU38N9C00hWH0vjJxC/up/qF0/8QxqysDqc0toyug+9IpfS+NSotXaK2eyqix5+DVO2Wz0vHnv7dRJHGLVe4yXaS/f',
    'cU17td7HUp5blpZbuhhBkS0GD4obMe86Nkyb1JJTmBfIjxQSJ+FexxYSEyCBj5x7/ohKJ5p6TJzw60Bg44vu5ZP2R/9fznzFOeTUFv4OvGkCPVQw882EKv5dWatmCCyu3rGB65JKBeF8w/o8Nz+/DCiek1uWkcKA',
    'AphfMDCwNzAwMoAQAjCiqkLnOzDgBUxAO81KihKzgeyYkmywncyYprE3YOgkxl4HuANUUlNKikGJMDWnuAShA2QuC1Qvy7rclMxEUCmQm4LudyMgTmAIPQLm6Gak5BTBZMoyU1KRVYYB+fkeiXkpOakgNSyRuZl5',
    'aUCGSFku2FBkZ6qkQORkUopS05C8wVNalKMAYbNIFpck5QCZnMUlxSlIan5mlCUb4ggKkKcdGDyAtAdMBY9PYlmyQk5mUoWRmSm2iJD4/x9IlgJNdWZkBFUoE8DCch8Y/vz98YOBgZ95AdAeCQdGHsb//0EKmEEq',
    'mEFIbuoUzoVASQ0nRkY0mQUKjazTwiJVTn0Qa2gAiQAJnpZFQMXsLowHi7YogWKHKy0zNQfsB4GCxOICqIdAWCSppAgaW0IHYA4tLgHHJMzjBuBEBIw1YADBxFmgcrxALAnEqkBsU5xSUgBWKCAgIQHFxLCBRk1I',
    'RthpAI0YqP1cDKh8mLuYiJTnwCE/aj4e82WAcZ2MlAYYEfHCcAUoV4WUsEHilqD4B6UnIOaHYlDmEQSlOSiWR2KbgTInlA1Tr4skD8LSSGwdKJ8PSb0CmnpxJLYtEEuhqddBU4/sHpHikuR8JP+C1NqWppSASivT',
    '3FQwDQKKyCUTsDQrSiwoyEHO5RyZwOIPALAlklKTCgAA',
  ],
  open265: [
    'H4sICErnLWsCA29wZW4yNjUubXA0AO1UfVBUVRS/b1k+xFUW3NG1kFZcCQ0UKEERaQVRypwmEhUz2V3e7rC6y677HiuKxjpQfjCjjGGjjhbiV1OOINAQlqiIApKaVqKTJfuhIUpB5kgzrHTu2/fk7WpOf/hnb955',
    '9557vn/nvIsQCtXSa0w6ymhASIDwChRnML0WixAK0Jo1GoSE+QZSRQM/LZKo8r3myu/YWnDUWNsyb4XtL8cFYm3lliqU+f48gWPjGWo/vckSkSzv+fDbwJOXsyXiK1olGE4XEN+Pf8MmUn5zNaCoSe07oedMUdGs',
    'jNqg1pEOu203EXx8QXJXdFp5bcL95CVZySfbLh6u9Xt9e7sCbMUConPOjgJl292bkSdHnyuVwdlwRHTKXR+U+i3Z9DXLar9yzRWVMWw0RFNsz1zfHCOdonjUVxa7LXJfWHrBJQvlkNxBf8yveffh8j1Lb3Z17BcF',
    '5neCwQgI0TQxM3tVcVR3eAUciMDhoQcdV6LGyhiPmLdHL34ojVOsPwV8/GTiSExWwObTape2sHTv54MltwUJa5sbfi755VhOTNhV+mJxTeOEnb9est9sGbFx+bjTfYnXU49hy9EhhC1lYsbiG8q23pC6ksT5o/xb',
    'Lp9lYooJWwQTU8nEwLyaiXmK4WVQ1QaMYcOje37v9EsPLi28QO9Jiy0c897CJFfDuRpsIyBszYBV++9/RljdwNgOYJzSOZxst4dwmgQeKzBO0323gNefJufF1lsLk/bNEdBv9n7ZbbwdvLr1yDnJrsRet2t7ihsj',
    'DhK7R7rA89OdAhApMURal7n+/oVti87aP71bLq97ZNsZ/9Lqri5dQ93U5es+K4m68sqdrtU4WVEIYW9ioGnnALCzTXjM85swBtK3MUM10Bq8UVJ+7eDYE7ZliR+BKFBAOPDMtHNlO9zTwthhlpmWakYaJiAuI3Za',
    'Tg28XBWUtvf8jJ1Vb+vrO0YIM+PcpTuaPEt3eCQGvJ1XegKUXsZOR2lTd9DkExrDnh2pRmpq49Zd2ZstSYc7V8w9mlH53exZqlGJaZNS7pWua8xew2LgZMeDq9kZ4YmBk4+yFJKfzWDwQ9Bx4YruKQtHpRYM9Hxs',
    'dYPgxMPQxlXtPOABgtM9Cgw7Dvwoh36Zh+rijJlnFuR+cbywr7pS6cbgllf7b0V4YnBLzWsORrWgHvRFfsPLXK/mTdAvuT4/6VKjuirPeWN3NusR2l20qlj+2OOhB4Pp1Ror9uD7m8FotMC53mDJJZHH49OFkL8V',
    'EQi/Qw/hqeXNK9AzHwHEjKfNqpWwX0avZGL6POnN3/qE5X+Jq3icgFxD0hSsoRo9RQ9ZYL9C1lZ41EDqVPifN5DeteOBVKLMZoaJziX1Zk5i0ZEavuYi4I3pqjxSr8E6wiyDLk8LG4nFwDjlpykn3bJQ0qzR8soQ',
    '5Zv1MvdeOJai1XrYDqNoiuTp/J1ryYn9Fyhw0QqUDms6pyF6S2XJkel16oK4+GlPa4R0cBC++eA1lSDw7JUxx2G9aMDV349QkE8FxJEqCBExOIgVfLCGD37DdpQP2wfCyBSC8JJUyDb4frIoS36+d7TVik/gIyqp',
    'BGX/OcRpc1047k6gVqfRMzWITSrKxBaESaKmzWy3QkxcohTNdJIrPIYZIugaAMSdC1lZIL77gcKBkiiSZnzIxGKpFJOMXZ+1BwJXZTlDMWPYxrDxA5Enz+Ul+F/+XOQBT5OHQq9zeDNADPUF/QiytbzBxuczcP/x',
    'PAEFsYR/nmA8cywlAr3A4+XsyulH82Ri9krg8y8CjeTph3vJZ3rxoV76473kfHsJRecYefVGAc3KJ2l8W00zaJgVP+P5NxPcZmaVyaTn/+UBOrj+/gGV6RfwgAoAAA==',
  ],
};
const KEYS = [0, 480_000, 960_000, 1_440_000];
const END = 1_920_000;

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-copy-'));
  // A short beep 0.1 s into each group of pictures.
  await ffmpeg('-f', 'lavfi', '-i', "aevalsrc='if(between(mod(t,0.48),0.1,0.15),0.5*sin(2*PI*1000*t),0)':s=48000:d=1.92", at('beeps.wav'));
  await Promise.all(Object.entries(SAMPLES).map(async ([name, text]) => {
    await writeFile(at(`${name}-silent.mp4`), gunzipSync(Buffer.from(text.join(''), 'base64')));
    await ffmpeg('-i', at(`${name}-silent.mp4`), '-i', at('beeps.wav'), '-c:v', 'copy', ...(name.endsWith('265') ? ['-tag:v', 'hvc1'] : []), '-c:a', 'aac', at(`${name}.mp4`));
    for (const ext of ['mkv', 'ts']) {
      // As FFmpeg makes them, the run-in of the sound puts the pictures 21 ms behind; without it both begin at once.
      await ffmpeg('-i', at(`${name}.mp4`), '-c', 'copy', at(`${name}-behind.${ext}`));
      await ffmpeg('-i', at(`${name}.mp4`), '-c', 'copy', '-bsf:a', 'noise=drop=lt(pts\\,0)', at(`${name}.${ext}`));
    }
  }));
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch();
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    window.load = async (name) => engine.open(await (await fetch(`/media/${name}`)).blob());
    window.storedFiles = async () => {
      const names = [];
      for await (const name of (await navigator.storage.getDirectory()).keys()) names.push(name);
      return names.length;
    };
  });
});

after(async () => {
  await chrome?.close();
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

const plan = (name, edit = {}, options = {}) => page.run(async (name, edit, options) => {
  const media = await load(name);
  try {
    return (await media.plan(edit, options)).copy;
  } finally {
    await media.close();
  }
}, name, edit, options);

let made = 0;
/** Exports, checks the file with a full decode, and gives what the engine and ffprobe say of it. */
async function exported(name, edit = {}, options = {}) {
  const { data, ...result } = await page.run(async (name, edit, options) => {
    const media = await load(name);
    try {
      const plan = await media.plan(edit, options);
      const { file, ...done } = await media.export(edit, options);
      const reader = new FileReader();
      const data = await new Promise((resolve) => {
        reader.onload = () => resolve(reader.result.slice(reader.result.indexOf(',') + 1));
        reader.readAsDataURL(file);
      });
      return { ...done, plan, data };
    } finally {
      await media.close();
    }
  }, name, edit, options);
  const path = at(`out-${++made}.mp4`);
  await writeFile(path, Buffer.from(data, 'base64'));
  const { stderr } = await ffmpeg('-xerror', '-i', path, '-f', 'null', '-');
  assert.equal(stderr.toString(), '');
  return { ...result, path };
}

/** Each picture of a file as a decoder of its own gives it: `[seconds, hash]`. */
async function pictures(path) {
  const { stdout } = await ffmpeg('-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-enc_time_base', '1/90000', '-f', 'framehash', '-hash', 'md5', '-');
  return stdout.toString().split('\n').filter((line) => line && line[0] !== '#').map((line) => {
    const cells = line.split(',').map((s) => s.trim());
    return [Number(cells[2]) / 90000, cells[5]];
  });
}

async function streams(path) {
  const { stdout } = await run('ffprobe', ['-v', 'error', '-show_streams', '-show_format', '-of', 'json', path]);
  const { streams, format } = JSON.parse(stdout);
  return { video: streams.find((s) => s.codec_type === 'video'), audio: streams.find((s) => s.codec_type === 'audio'), format };
}

/** The pictures of `parts` of a sample, as they have to come out. */
async function expected(name, parts) {
  const all = (await pictures(at(`${name}-silent.mp4`))).map(([, hash]) => hash);
  return parts.flatMap(([from, until]) => all.slice(from / 40_000, until / 40_000));
}

const edit = (parts, more) => ({ parts: parts.map(([startUs, endUs, own]) => ({ startUs, endUs, ...own })), ...more });

/** That a file shows `hashes`, one each 40 ms from 0 on, those after the first `behind` seconds later. */
async function shows(path, hashes, what, near = 0.0006, behind = 0) {
  const got = await pictures(path);
  assert.deepEqual(got.map(([, hash]) => hash), hashes, what);
  for (const [i, [seconds]] of got.entries()) assert.ok(Math.abs(seconds - i * 0.04 - (i > 0 ? behind : 0)) <= near, `${what}: picture ${i} at ${seconds}`);
}

for (const name of Object.keys(SAMPLES)) {
  test(`a whole file goes into the export as it is: ${name}`, async () => {
    for (const ext of ['mp4', 'mkv', 'ts']) {
      const file = `${name}.${ext}`;
      const out = await exported(file);
      assert.deepEqual([out.copied, out.plan.copy.possible, out.fellBack, out.decodedBy, out.encodedBy], [true, true, null, null, null], file);
      await shows(out.path, await expected(name, [[0, END]]), file, 0.0011);
      const [from, to] = [await streams(at(file)), await streams(out.path)];
      assert.deepEqual([to.video.codec_name, to.audio.codec_name, to.audio.sample_rate], [from.video.codec_name, 'aac', '48000']);
      if (name.endsWith('265')) assert.equal(to.video.codec_tag_string, 'hvc1');
      const sound = async (path) => (await ffmpeg('-i', path, '-map', '0:a', '-c', 'copy', '-f', 'framehash', '-')).stdout.toString()
        .split('\n').filter((line) => line && line[0] !== '#').map((line) => line.split(',').at(-1).trim());
      if (ext !== 'ts') assert.deepEqual(await sound(out.path), await sound(at(file)), `${file}: packets of sound`);
      assert.deepEqual(await beeps(out.path), await beeps(at(`${name}.mp4`)), file);
    }
  });
}

test('pictures that begin a little after the sound are copied, the first one shown from the start on', async () => {
  for (const name of ['closed264', 'closed265', 'open264']) {
    for (const ext of ['mkv', 'ts']) {
      const file = `${name}-behind.${ext}`;
      const [first, second] = await pictures(at(file));
      assert.ok(second[0] - first[0] > 0.03, file);
      for (const change of [{}, { volume: 0.9 }]) { // with the sound of the file and with a new one
        const out = await exported(file, change);
        assert.deepEqual([out.copied, out.fellBack], [true, null], file);
        await shows(out.path, await expected(name, [[0, END]]), file, 0.0015, 0.0213);
        assert.deepEqual((await beeps(out.path)).map((ms) => Math.round((ms - 21) / 10)), [10, 58, 106, 154], file);
      }
    }
  }
  const late = await plan('closed264-behind.mkv', edit([[0, 501_000], [981_000, END]]));
  assert.equal(late.possible, true, JSON.stringify(late));
});

async function beeps(path) {
  const { stdout } = await ffmpeg('-i', path, '-vn', '-ac', '1', '-ar', '8000', '-f', 's16le', '-');
  const out = [];
  let quiet = 0;
  for (let i = 0; i < stdout.length >> 1; i++) {
    if (Math.abs(stdout.readInt16LE(i * 2)) > 3000) {
      if (quiet > 800 || out.length === 0) out.push(Math.round(i / 8));
      quiet = 0;
    } else quiet++;
  }
  return out;
}

test('parts that start and end at closed groups are joined without a new picture', async () => {
  const parts = [[480_000, 960_000], [1_440_000, END], [0, 480_000]];
  for (const name of ['closed264', 'closed265']) {
    for (const ext of ['mp4', 'mkv', 'ts']) {
      const out = await exported(`${name}.${ext}`, edit(parts));
      assert.deepEqual([out.copied, out.plan.copy.possible, out.fellBack], [true, true, null], `${name}.${ext}`);
      assert.equal(out.lengthUs, 1_440_000);
      await shows(out.path, await expected(name, parts), `${name}.${ext}`, 0.0011);
      const { audio } = await streams(out.path);
      assert.ok(Math.abs(Number(audio.duration) - 1.44) < 0.03, `${audio.duration}`);
    }
  }
});

test('smart-cut audio leaks zero deleted sound across a cut boundary', async () => {
  // Keep [0, 480ms] (silent) and [1440ms, 1920ms] (silent), cut out [480ms, 1440ms] (loud 1.5 kHz tone).
  await ffmpeg('-f', 'lavfi', '-i', "aevalsrc='if(between(t,0.48,1.44),0.8*sin(2*PI*1500*t),0)':s=48000:d=1.92", at('middle-loud.wav'));
  await ffmpeg('-i', at('closed264-silent.mp4'), '-i', at('middle-loud.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('middle-loud.mp4'));
  const out = await exported('middle-loud.mp4', edit([[0, 480_000], [1_440_000, END]]));
  assert.equal(out.copied, true);
  const { stdout } = await ffmpeg('-i', out.path, '-vn', '-ac', '1', '-ar', '48000', '-f', 'f32le', '-');
  const pcm = new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  let peak = 0;
  for (let i = 0; i < pcm.length; i++) peak = Math.max(peak, Math.abs(pcm[i]));
  assert.ok(peak < 0.02, `deleted middle audio leaked into export: peak=${peak}`);
});

test('smart-cut audio cut dip (<-20 dB vs surrounding) matches full re-encode within 2 ms with no splice jump', async () => {
  // Continuous harmonic tone across a 512-sample (+10.67 ms) AAC frame-grid mismatch:
  // part0 = [0, 480ms] (23040 = 22.5 * 1024), part1 = [960ms, 1920ms] (start 46080 = 45.0 * 1024).
  await ffmpeg('-f', 'lavfi', '-i',
    "aevalsrc='0.35*sin(2*PI*440*t)+0.25*sin(2*PI*660*t)+0.15*sin(2*PI*1100*t)':s=48000:d=1.92",
    at('steady.wav'));
  await ffmpeg('-i', at('closed264-silent.mp4'), '-i', at('steady.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('steady.mp4'));
  const parts = [[0, 480_000], [960_000, END]];
  const smart = await exported('steady.mp4', edit(parts));
  const full = await exported('steady.mp4', edit(parts), { copy: 'never' });
  assert.deepEqual([smart.copied, full.copied], [true, false]);

  const decodePcm = async (path) => {
    const { stdout } = await ffmpeg('-i', path, '-vn', '-ac', '1', '-ar', '48000', '-f', 'f32le', '-');
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  const measureCut = (pcm, cutSample) => {
    const sr = 48000;
    const win = Math.round(sr * 0.002); // 2 ms sliding RMS window
    const half = win >> 1;
    // Reference surrounding RMS: [cut - 80ms, cut - 20ms] U [cut + 20ms, cut + 80ms].
    let refSq = 0, refN = 0;
    for (const [a, b] of [
      [Math.max(0, cutSample - Math.round(sr * 0.08)), Math.max(0, cutSample - Math.round(sr * 0.02))],
      [Math.min(pcm.length, cutSample + Math.round(sr * 0.02)), Math.min(pcm.length, cutSample + Math.round(sr * 0.08))],
    ]) {
      for (let i = a; i < b; i++) { refSq += pcm[i] * pcm[i]; refN++; }
    }
    const refRms = Math.sqrt(refSq / Math.max(1, refN));
    const thresh = refRms * 0.1; // -20 dB below surrounding energy
    const lo = Math.max(half, cutSample - Math.round(sr * 0.04));
    const hi = Math.min(pcm.length - half, cutSample + Math.round(sr * 0.04));
    // Prefix sums of squares for O(N) sliding RMS.
    let dipSamples = 0;
    let sumSq = 0;
    for (let i = lo - half; i < lo - half + win; i++) sumSq += pcm[i] * pcm[i];
    for (let c = lo; c < hi; c++) {
      if (Math.sqrt(sumSq / win) < thresh) dipSamples++;
      const outIdx = c - half;
      const inIdx = c - half + win;
      if (inIdx < pcm.length) sumSq += pcm[inIdx] * pcm[inIdx] - pcm[outIdx] * pcm[outIdx];
    }
    let maxStep = 0;
    for (let i = Math.max(1, lo); i < hi; i++) {
      const d = Math.abs(pcm[i] - pcm[i - 1]);
      if (d > maxStep) maxStep = d;
    }
    return { dipMs: (dipSamples * 1000) / sr, maxStep, refRms };
  };

  const cutSample = Math.round(48000 * 0.48);
  const sM = measureCut(await decodePcm(smart.path), cutSample);
  const fM = measureCut(await decodePcm(full.path), cutSample);
  assert.ok(sM.refRms > 0.1 && fM.refRms > 0.1, `unexpected quiet signal: smart=${sM.refRms}, full=${fM.refRms}`);
  assert.ok(Math.abs(sM.dipMs - fM.dipMs) <= 2.0, `dip mismatch: smart=${sM.dipMs.toFixed(2)}ms vs full=${fM.dipMs.toFixed(2)}ms`);
  assert.ok(sM.maxStep <= fM.maxStep * 1.4 + 0.02, `splice jump: smart=${sM.maxStep.toFixed(4)} vs full=${fM.maxStep.toFixed(4)}`);

  // Verify AAC packets outside the cut bridge were genuinely copied verbatim (no silent fallback to full audio re-encode).
  const audioHashes = async (p) => {
    const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'a:0', '-show_data_hash', 'md5', '-show_packets', '-show_entries', 'packet=data_hash', '-of', 'csv=p=0', p]);
    return stdout.toString().trim().split('\n').filter(Boolean);
  };
  const inHashes = new Set(await audioHashes(at('steady.mp4')));
  const smartHashes = await audioHashes(smart.path);
  const verbatim = smartHashes.filter((h) => inHashes.has(h)).length;
  assert.ok(verbatim > smartHashes.length * 0.6, `expected verbatim AAC packet copy, got ${verbatim}/${smartHashes.length}`);

  // Also test 2112-sample multi-packet priming (Apple CoreAudio style: pts -2112, -1088, -64 with Skip Samples side data).
  await ffmpeg('-i', at('closed264-silent.mp4'), '-itsoffset', '-0.0226667', '-i', at('steady.wav'),
    '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', '-t', '1.92', at('steady-2112.mp4'));
  const smart2112 = await exported('steady-2112.mp4', edit(parts));
  assert.equal(smart2112.copied, true);
  const in2112 = new Set(await audioHashes(at('steady-2112.mp4')));
  const out2112 = await audioHashes(smart2112.path);
  const verb2112 = out2112.filter((h) => in2112.has(h)).length;
  assert.ok(verb2112 > out2112.length * 0.6, `expected verbatim AAC copy with 2112-sample priming, got ${verb2112}/${out2112.length}`);
  const s2112 = measureCut(await decodePcm(smart2112.path), cutSample);
  assert.ok(Math.abs(s2112.dipMs - fM.dipMs) <= 2.0, `2112 priming dip mismatch: smart=${s2112.dipMs.toFixed(2)}ms vs full=${fM.dipMs.toFixed(2)}ms`);
  assert.ok(s2112.maxStep <= fM.maxStep * 1.4 + 0.02, `2112 priming splice jump: smart=${s2112.maxStep.toFixed(4)} vs full=${fM.maxStep.toFixed(4)}`);
});

test('smart-cut audio handles percussive transients (short blocks) near cuts cleanly', async () => {
  // Build a 3.84 s clip (2x closed264) with sharp drum-like clicks every 50 ms across the cut boundaries.
  await ffmpeg('-stream_loop', '1', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('long-silent.mp4'));
  await ffmpeg('-f', 'lavfi', '-i',
    "aevalsrc='0.3*sin(2*PI*330*t)+if(lt(mod(t,0.05),0.002),0.65*sin(2*PI*2200*t),0)':s=48000:d=3.84",
    at('drums.wav'));
  await ffmpeg('-i', at('long-silent.mp4'), '-i', at('drums.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('drums.mp4'));
  const parts = [[0, 1_440_000], [2_400_000, 3_840_000]];
  const out = await exported('drums.mp4', edit(parts));
  assert.equal(out.copied, true);
  const { audio } = await streams(out.path);
  assert.equal(audio.codec_name, 'aac');
  assert.ok(Math.abs(Number(audio.duration) - 2.88) < 0.04, `drums duration=${audio.duration}`);
});

test('non-AAC-LC audio profiles fall back cleanly to audio re-encode while keeping copied video', async () => {
  // AAC-Main (audioObjectType=1) and MP3 must never be mixed with AAC-LC bridge packets.
  await ffmpeg('-i', at('closed264-silent.mp4'), '-i', at('beeps.wav'), '-c:v', 'copy', '-c:a', 'aac', '-profile:a', 'aac_main', at('aac-main.mp4'));
  const out = await exported('aac-main.mp4', edit([[0, 480_000], [960_000, END]]));
  assert.equal(out.copied, true);
  const { video, audio } = await streams(out.path);
  assert.deepEqual([video.codec_name, audio.codec_name], ['h264', 'aac']);
  assert.deepEqual((await beeps(out.path)).map((ms) => Math.round(ms / 10)), [10, 58, 106]);
});

test('audio with mid-run timestamp gaps or late start falls back cleanly with zero A/V drift', async () => {
  const decodeMono = async (p) => {
    const { stdout } = await ffmpeg('-i', p, '-vn', '-ac', '1', '-ar', '48000', '-f', 'f32le', '-');
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  const lagMs = (a, b, centerS, winS = 0.25, maxLagS = 0.6) => {
    const sr = 48000;
    const c = Math.round(centerS * sr);
    const half = Math.round((winS * sr) / 2);
    const maxL = Math.round(maxLagS * sr);
    let bestLag = 0, bestCorr = -Infinity;
    for (let lag = -maxL; lag <= maxL; lag += 24) { // 0.5 ms coarse
      let s = 0;
      for (let i = -half; i < half; i += 4) {
        const ia = c + i, ib = c + i + lag;
        if (ia >= 0 && ia < a.length && ib >= 0 && ib < b.length) s += a[ia] * b[ib];
      }
      if (s > bestCorr) { bestCorr = s; bestLag = lag; }
    }
    let fineLag = bestLag, fineCorr = -Infinity;
    for (let lag = bestLag - 24; lag <= bestLag + 24; lag++) {
      let s = 0;
      for (let i = -half; i < half; i++) {
        const ia = c + i, ib = c + i + lag;
        if (ia >= 0 && ia < a.length && ib >= 0 && ib < b.length) s += a[ia] * b[ib];
      }
      if (s > fineCorr) { fineCorr = s; fineLag = lag; }
    }
    return (fineLag * 1000) / sr;
  };

  // 1. Mid-run +0.40 s gap inside part 0 (at 0.70 s of a 3.84 s clip): audio after the gap must stay aligned.
  await ffmpeg('-stream_loop', '1', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('gap-silent.mp4'));
  await ffmpeg('-f', 'lavfi', '-i', 'anoisesrc=d=3.84:r=48000:a=0.4:seed=7', '-c:a', 'pcm_s16le', at('noise.wav'));
  await ffmpeg('-i', at('gap-silent.mp4'), '-i', at('noise.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('noise-base.mp4'));
  await ffmpeg('-i', at('noise-base.mp4'), '-c', 'copy',
    '-bsf:a', 'setts=pts=if(gt(PTS\\,33600)\\,PTS+19200\\,PTS):dts=if(gt(PTS\\,33600)\\,PTS+19200\\,PTS)',
    at('audio-gap.mp4'));
  const gapParts = [[0, 1_920_000], [2_400_000, 3_840_000]];
  const gapCopy = await exported('audio-gap.mp4', edit(gapParts));
  const gapFull = await exported('audio-gap.mp4', edit(gapParts), { copy: 'never' });
  assert.deepEqual([gapCopy.copied, gapFull.copied], [true, false]);
  const [gPcm, gfPcm] = [await decodeMono(gapCopy.path), await decodeMono(gapFull.path)];
  for (const t of [0.3, 1.5, 2.7]) {
    const off = lagMs(gfPcm, gPcm, t);
    assert.ok(Math.abs(off) < 5, `mid-run gap drift at ${t}s: ${off.toFixed(2)}ms`);
  }

  // 2. Audio starting +0.15 s after video while part 0 starts at 0: part 0 audio must not shift early.
  await ffmpeg('-i', at('noise-base.mp4'), '-c', 'copy',
    '-bsf:a', 'setts=pts=PTS+7200:dts=PTS+7200',
    at('audio-late.mp4'));
  const lateParts = [[0, 1_440_000], [2_400_000, 3_840_000]];
  const lateCopy = await exported('audio-late.mp4', edit(lateParts));
  const lateFull = await exported('audio-late.mp4', edit(lateParts), { copy: 'never' });
  assert.deepEqual([lateCopy.copied, lateFull.copied], [true, false]);
  const [lPcm, lfPcm] = [await decodeMono(lateCopy.path), await decodeMono(lateFull.path)];
  for (const t of [0.6, 1.1, 2.0]) {
    const off = lagMs(lfPcm, lPcm, t);
    assert.ok(Math.abs(off) < 5, `late-start audio drift at ${t}s: ${off.toFixed(2)}ms`);
  }
});

test('an end may lie anywhere that needs no picture after it', async () => {
  // Shown: 36, 40, 44 come after 28 and before 48 only in the open groups; within a group P pictures are the ends.
  for (const [name, us, nearest] of [
    ['closed264', 480_000, null], ['closed265', 480_000, null], ['open264', 480_000, [360_000, 520_000]], ['open265', 480_000, [360_000, 520_000]],
  ]) {
    const copy = await plan(`${name}.mp4`, edit([[0, us]]));
    if (nearest === null) {
      assert.equal(copy.possible, true, name);
      continue;
    }
    assert.deepEqual(copy, { possible: false, because: 'cut', at: { part: 0, edge: 'end', us, nearest } }, name);
    for (const end of nearest) {
      const out = await exported(`${name}.mp4`, edit([[0, end]]));
      assert.equal(out.copied, true, `${name} until ${end}`);
      await shows(out.path, await expected(name, [[0, end]]), `${name} until ${end}`);
    }
  }
});

test('the first part may start at an open group of HEVC, others and H.264 may not', async () => {
  const out = await exported('open265.mp4', edit([[480_000, END]]));
  assert.equal(out.copied, true);
  await shows(out.path, await expected('open265', [[480_000, END]]), 'without the three that need what is cut away');
  assert.deepEqual(await plan('open265.mp4', edit([[0, 360_000], [480_000, END]])),
    { possible: false, because: 'cut', at: { part: 1, edge: 'start', us: 480_000, nearest: [0, null] } });
  assert.deepEqual(await plan('open264.mp4', edit([[480_000, END]])),
    { possible: false, because: 'cut', at: { part: 0, edge: 'start', us: 480_000, nearest: [0, null] } });
});

test('what is given a frame of its own is encoded anew, as joined files are', async () => {
  const canvas = { width: 64, height: 64, fps: 25 }; // that of the file
  assert.equal((await plan('closed264.mp4')).possible, true);
  assert.deepEqual(await plan('closed264.mp4', { canvas }), { possible: false, because: 'changed' });
  const r = await page.run(async () => {
    const media = await load('closed264.mp4');
    const reel = engine.join({ 1: media });
    try {
      const { copy } = await reel.plan();
      const { copied, lengthUs, fellBack } = await reel.export({}, { sink: 'memory' });
      return { copy, copied, lengthUs, fellBack };
    } finally {
      await reel.close();
      await media.close();
    }
  });
  assert.deepEqual({ ...r, lengthUs: Math.round(r.lengthUs / 1e5) }, { copy: { possible: false, because: 'changed' }, copied: false, lengthUs: 19, fellBack: null });
});

test('a cut elsewhere says where it would do', async () => {
  for (const name of ['closed264.mp4', 'closed265.mkv', 'closed264.ts']) {
    assert.deepEqual(await plan(name, edit([[0, 480_000], [700_000, END]])),
      { possible: false, because: 'cut', at: { part: 1, edge: 'start', us: 700_000, nearest: [480_000, 960_000] } }, name);
    assert.equal((await plan(name, edit([[0, 480_000], [960_000, END]]))).possible, true, name);
  }
  // It names the part of the edit, though two that follow each other are one piece.
  assert.equal((await plan('closed264.mp4', edit([[0, 200_000], [200_000, 480_000], [500_000, END]]))).at.part, 2);
  const out = await exported('closed264.mp4', edit([[100_000, 900_000]]));
  assert.deepEqual([out.copied, out.fellBack, out.encodedBy], [false, null, 'browser']);
});

test('parts of one piece may have a sound of their own', async () => {
  const parts = [[0, 500_000], [500_000, 1_000_000, { volume: 0 }], [1_000_000, END]];
  for (const ext of ['mp4', 'mkv', 'ts']) {
    const out = await exported(`open264.${ext}`, edit(parts));
    assert.equal(out.copied, true, ext);
    await shows(out.path, await expected('open264', [[0, END]]), ext, 0.0011);
    assert.deepEqual((await beeps(out.path)).map((ms) => Math.round(ms / 10)), [10, 106, 154], ext); // not the one at 580 ms
  }
});

test('many joins do not add up', async () => {
  const parts = Array.from({ length: 60 }, (_, i) => [KEYS[(i * 2 + 1) % 4], KEYS[(i * 2 + 1) % 4] + 480_000]);
  // Lossless audio copy across 60 joins: bounded within half an AAC frame (~11 ms), zero cumulative drift.
  const out = await exported('closed264.mp4', edit(parts));
  assert.equal(out.copied, true);
  await shows(out.path, await expected('closed264', parts), 'joined', 0.0001);
  const heard = await beeps(out.path);
  assert.equal(heard.length, 60);
  const off = heard.map((ms, i) => ms - (i * 480 + 100));
  assert.ok(Math.max(...off) <= 13 && Math.min(...off) >= -13, `lossless sound off by ${off} ms`);
  assert.ok(Math.abs(off.at(-1) - off[0]) <= 13, `lossless sound drifted: first=${off[0]} last=${off.at(-1)}`);
  // Re-encoded audio (volume change) stays sample-accurate within 4 ms across 60 joins.
  const exact = await exported('closed264.mp4', edit(parts, { volume: 0.99 }));
  assert.equal(exact.copied, true);
  const exactOff = (await beeps(exact.path)).map((ms, i) => ms - (i * 480 + 100));
  assert.ok(Math.max(...exactOff) <= 4 && Math.min(...exactOff) >= -4, `re-encoded sound off by ${exactOff} ms`);
});

test('plan copy.bytes matches actual copied bytes from packet index', async () => {
  const out = await exported('closed264.mp4', edit([[480_000, 1_440_000]]));
  assert.equal(out.copied, true);
  assert.ok(Math.abs(out.plan.copy.bytes - out.bytes) / out.bytes < 0.08,
    `plan.copy.bytes=${out.plan.copy.bytes} actual=${out.bytes}`);
});

test('pictures of a phone stay upright, and turning them is a change', async () => {
  await ffmpeg('-display_rotation', '90', '-i', at('closed264.mp4'), '-c', 'copy', at('phone.mp4'));
  const out = await exported('phone.mp4', edit([[480_000, END]]));
  assert.equal(out.copied, true);
  assert.deepEqual((await streams(out.path)).video.side_data_list, (await streams(at('phone.mp4'))).video.side_data_list);
  assert.equal((await plan('phone.mp4', { rotate: 1 })).because, 'changed');
});

test('what alters a picture, and files that do not allow it', async () => {
  for (const change of [
    { rotate: 1 }, { flip: true }, { zoom: 1.2 }, { tilt: 1 }, { aspect: 0.5 }, { fadeInUs: 1000 }, { fadeOutUs: 1000 }, { look: 'mono' }, { brightness: 0.1 },
    { saturation: 0.9 }, edit([[0, END, { speed: 2 }]]), edit([[0, END, { contrast: 1.1 }]]), edit([[0, END, { fadeOutUs: 1 }]]),
  ]) assert.deepEqual(await plan('closed264.mp4', change), { possible: false, because: 'changed' }, JSON.stringify(change));
  assert.equal((await plan('closed264.mp4', {}, { shortSide: 32 })).because, 'changed');
  assert.equal((await plan('closed264.mp4', {}, { videoBitRate: 2000 })).because, 'changed');
  // With sounds under the video its own is mixed with them, which copying does not do.
  const mixed = await page.run(async () => {
    const [video, sound] = [await load('closed264.mp4'), await load('beeps.wav')];
    const more = { sounds: [{ media: sound }] };
    const { copy } = await video.plan({}, more);
    const done = await video.export({}, more);
    await done.release();
    for (const media of [video, sound]) await media.close();
    return { copy, copied: done.copied };
  });
  assert.deepEqual(mixed, { copy: { possible: false, because: 'sounds' }, copied: false });
  // So it is where its own is made louder; a file without any has nothing that could be too loud.
  for (const louder of [{ volume: 1.5 }, edit([[0, END, { volume: 2 }]])]) {
    assert.deepEqual(await plan('closed264.mp4', louder), { possible: false, because: 'volume' });
    assert.equal((await exported('closed264.mp4', louder)).copied, false);
  }
  assert.equal((await plan('closed264-silent.mp4', { volume: 1.5 })).possible, true);
  // Nor does it with an image on them.
  const titled = await page.run(async () => {
    const video = await load('closed264.mp4');
    const image = await createImageBitmap(new ImageData(8, 8));
    const more = { overlays: [{ image, x: 0, y: 0, width: 0.5, height: 0.5, fromUs: 0, untilUs: 1e6 }] };
    const { copy } = await video.plan({}, more);
    const done = await video.export({}, more);
    await done.release();
    const unseen = await video.export({}, { overlays: [{ image, x: 3 }, { image, fromUs: 1e9 }] });
    await unseen.release();
    await video.close();
    return { copy, copied: done.copied, unseen: unseen.copied };
  });
  assert.deepEqual(titled, { copy: { possible: false, because: 'overlays' }, copied: false, unseen: true });
  for (const same of [{ volume: 0.5 }, { aspect: 1 }, { rotate: 4 }]) assert.equal((await plan('closed264.mp4', same)).possible, true, JSON.stringify(same));
  assert.equal((await plan('closed264.mp4', {}, { shortSide: 720, videoBitRate: 1e8 })).possible, true);

  await ffmpeg('-i', at('closed264.mp4'), '-c:v', 'mpeg4', '-c:a', 'copy', at('mpeg4.mp4'));
  await ffmpeg('-i', at('closed265.mp4'), '-c', 'copy', '-tag:v', 'hvc1', '-bsf:v', 'hevc_metadata=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9',
    '-color_primaries', 'bt2020', '-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', at('hdr.mp4'));
  await ffmpeg('-i', at('beeps.wav'), '-itsoffset', '0.2', '-i', at('closed264-silent.mp4'), '-map', '1:v', '-map', '0:a', '-c:v', 'copy', '-c:a', 'aac', at('late.mp4'));
  await ffmpeg('-ss', '0.7', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('hidden.mp4')); // the cut of a player, which keeps what is before
  for (const [name, because] of [['mpeg4.mp4', 'codec'], ['hdr.mp4', 'hdr'], ['late.mp4', 'late-picture'], ['hidden.mp4', 'hidden']]) {
    assert.deepEqual(await plan(name), { possible: false, because }, name);
    assert.equal((await exported(name)).copied, false, name);
  }
  // A sound of its own is no reason, whatever its codec.
  await ffmpeg('-i', at('closed264.mp4'), '-c:v', 'copy', '-c:a', 'pcm_s16le', at('pcm.mkv'));
  const pcm = await exported('pcm.mkv');
  assert.deepEqual([pcm.copied, (await streams(pcm.path)).audio.codec_name], [true, 'aac']);
  assert.equal((await exported('closed264.mp4', {}, { copy: 'never' })).copied, false);
  assert.deepEqual(await plan('closed264.mp4', {}, { copy: 'never' }), { possible: false, because: 'never' });
  await assert.rejects(plan('closed264.mp4', {}, { copy: 'maybe' }), /copy/);
  const silent = await exported('closed264-silent.mp4');
  assert.deepEqual([silent.copied, (await streams(silent.path)).audio], [true, undefined]);
});

test('where the check was wrong the pictures are encoded, and nothing is left of the first try', async () => {
  // Two recordings in one file: the times begin again in the middle, where the check does not look.
  const bytes = await Promise.all(['closed264.ts', 'open264.ts', 'closed264.ts'].map((name) => ffmpeg('-i', at(name), '-c', 'copy', '-f', 'mpegts', '-').then((r) => r.stdout)));
  await writeFile(at('twice.ts'), Buffer.concat(bytes));
  const r = await page.run(async () => {
    const before = await storedFiles();
    const media = await load('twice.ts');
    const plan = await media.plan();
    const { copied, fellBack, encodedBy, bytes, file, release } = await media.export();
    const out = { possible: plan.copy.possible, copied, fellBack, encodedBy, same: file.size === bytes, more: (await storedFiles()) - before };
    await release();
    return out;
  });
  assert.deepEqual({ ...r, fellBack: typeof r.fellBack }, { possible: true, copied: false, fellBack: 'string', encodedBy: 'browser', same: true, more: r.more });
  assert.ok(r.more <= 1, `${r.more} files more`);
});

test('a copy that is cancelled leaves nothing', async () => {
  await ffmpeg('-stream_loop', '4000', '-i', at('closed264.mp4'), '-c', 'copy', at('long.mp4'));
  const r = await page.run(async () => {
    const media = await load('long.mp4');
    const before = await storedFiles();
    const abort = new AbortController();
    let progress = 0;
    const why = await media.export({}, { signal: abort.signal, onProgress: (p) => { progress = p.progress; abort.abort(); } }).then(() => 'done', (error) => error.reason);
    return { why, progress, more: (await storedFiles()) - before, option: await media.export({}, { copy: 'yes' }).catch((error) => error.reason) };
  });
  assert.deepEqual([r.why, r.option], ['cancelled', 'bad-edit']);
  assert.ok(r.progress < 1 && r.more <= 0, JSON.stringify(r));
});

test('the browser plays what was joined', async () => {
  const r = await page.run(async (edit) => {
    const video = document.createElement('video');
    const out = {};
    for (const [name, type] of [['closed264.mp4', 'video/mp4; codecs="avc1.64000a"'], ['closed265.mp4', 'video/mp4; codecs="hvc1.1.6.L30.90"']]) {
      if (video.canPlayType(type) === '') continue;
      const media = await load(name);
      const { file, copied } = await media.export(edit);
      video.muted = true;
      video.src = URL.createObjectURL(file);
      const ended = new Promise((resolve) => { video.onended = () => resolve('ended'); video.onerror = () => resolve(video.error.message); });
      await video.play().catch(() => {});
      out[name] = [copied, await ended, Math.abs(video.duration - 1.44) < 0.05, video.getVideoPlaybackQuality().totalVideoFrames > 20];
    }
    return out;
  }, edit([[480_000, 960_000], [1_440_000, END], [0, 480_000]]));
  assert.ok('closed264.mp4' in r);
  for (const [name, got] of Object.entries(r)) assert.deepEqual(got, [true, 'ended', true, true], name);
});
