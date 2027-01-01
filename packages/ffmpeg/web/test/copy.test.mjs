// Exports that put the pictures of the file into the MP4 as they are, in a real browser; see engine.test.mjs for what it needs.

import assert from 'node:assert/strict';
import { execFile, spawn } from 'node:child_process';
import { mkdtemp, readFile, rm, stat, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { basename, join } from 'node:path';
import { after, before, test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { gunzipSync } from 'node:zlib';
import { launch } from './chrome.mjs';
import { engineInNode, Film, withEdits } from './node.mjs';
import { serve } from '../serve.mjs';
import { STEP } from '../src/ffmpeg.js';
import { h264SpsInfo } from '../src/codecs.js';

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
    // ADTS does not say how long the run-in is: FFmpeg 9 would write it into the MKV, and the sound would begin before 0.
    await ffmpeg('-i', at(`${name}.mp4`), '-vn', '-c', 'copy', at(`${name}.aac`));
    for (const ext of ['mkv', 'ts']) {
      // With the run-in of the sound the pictures are 21 ms behind; without it both begin at once.
      // Shift the video input in seconds. In FFmpeg 6 setts can count in MP4 ticks but add them in MKV ticks.
      await ffmpeg('-itsoffset', String(1024 / 48_000), '-i', at(`${name}.mp4`), '-i', at(`${name}.aac`),
        '-map', '0:v', '-map', '1:a', '-c', 'copy', at(`${name}-behind.${ext}`));
      await ffmpeg('-i', at(`${name}.mp4`), '-c', 'copy', '-bsf:a', 'noise=drop=lt(pts\\,0)', at(`${name}.${ext}`));
    }
  }));
  server = await serve(0, { '/media/': `${dir}/` });
  chrome = await launch();
  page = await chrome.page(`http://localhost:${server.address().port}/test/engine.html`);
  await page.until(() => window.ready);
  await page.run(() => {
    const others = new Map();
    /** An engine with `prefer`, which holds for all that an engine does and is no option of a plan or an export. */
    const engineWith = (prefer) => {
      const key = JSON.stringify(prefer);
      if (!others.has(key)) others.set(key, new Engine({ prefer }));
      return others.get(key);
    };
    window.load = async (name) => engine.open(await (await fetch(`/media/${name}`)).blob());
    window.loadWith = async (prefer, name) => (prefer ? engineWith(prefer) : engine).open(await bytes(name));
    window.bytes = async (name) => (await fetch(`/media/${name}`)).blob();
    window.faulty = (prefer) => {
      const [eng, Real] = [new Engine({ prefer }), Worker];
      window.Worker = class extends Real {
        constructor(url, options) {
          super(String(url).replace('/src/worker.js', '/test/worker.js'), options);
        }
      };
      for (const who of ['screen', 'player', 'exporter']) eng[who].start();
      window.Worker = Real;
      return Object.assign(eng, {
        fail: (who, fault) => eng[who].worker.postMessage(fault),
      });
    };
    window.storedFiles = async () => {
      const names = await storedNames();
      return names.length;
    };
  });
});

after(async () => {
  await chrome?.close();
  server?.close();
  await rm(dir, { recursive: true, force: true });
});

const plan = (name, edit = {}, options = {}, prefer = null) => page.run(async (name, edit, options, prefer) => {
  const media = await loadWith(prefer, name);
  try {
    return (await media.plan(edit, options)).copy;
  } finally {
    await media.close();
  }
}, name, edit, options, prefer);

let made = 0;
/** Exports, checks the file with a full decode, and gives what the engine and ffprobe say of it. */
async function exported(name, edit = {}, options = {}, prefer = null) {
  const { data, ...result } = await page.run(async (name, edit, options, prefer) => {
    const media = await loadWith(prefer, name);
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
  }, name, edit, options, prefer);
  const path = at(`out-${++made}.mp4`);
  await writeFile(path, Buffer.from(data, 'base64'));
  const { stderr } = await ffmpeg('-xerror', '-i', path, '-f', 'null', '-');
  assert.equal(stderr.toString(), '');
  const { copied, bytes, plan: { copy } } = result;
  if (copied) {
    if (!copy.encodedUs) assert.equal(copy.reserveBytes, copy.bytes);
    assert.ok(copy.reserveBytes >= copy.bytes);
    assert.ok(bytes <= copy.reserveBytes, `more came than was reserved: ${copy.reserveBytes} bytes for ${bytes} made of ${name}, ${JSON.stringify(edit)}`);
  }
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

/** One hash per packet. FFmpeg 9 puts what goes with a packet into columns after it. */
async function packetHashes(path, stream, ...filters) {
  const { stdout } = await ffmpeg('-i', path, '-map', stream, '-c', 'copy', ...filters, '-f', 'framehash', '-');
  return stdout.toString().split('\n').filter((line) => line && line[0] !== '#').map((line) => line.split(',')[5].trim());
}

function soundPackets(path) {
  return packetHashes(path, '0:a:0');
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

/** For a plan of a copy without a new picture: a browser that encodes HEVC, as on a Mac, makes those around a cut anew. */
const NO_NEW_ONES = { encode: 'ffmpeg' };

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
      if (ext !== 'ts') assert.deepEqual(await soundPackets(out.path), await soundPackets(at(file)), `${file}: packets of sound`);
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

test('an AVI does not say when a picture is shown, and those that lie there in another order still come where they belong', async () => {
  for (const name of Object.keys(SAMPLES)) {
    const file = `${name}.avi`;
    await ffmpeg('-i', at(`${name}.mp4`), '-c', 'copy', at(file));
    // All are shown later than in the MP4, by as many as a decoder holds back. The first one is on screen until then.
    const later = (await streams(at(file))).video.has_b_frames * 40_000;
    assert.ok(later > 0, file);
    const whole = await exported(file, {}, {}, NO_NEW_ONES);
    assert.deepEqual([whole.copied, whole.fellBack], [true, null], file);
    await shows(whole.path, await expected(name, [[0, END]]), file, 0.0011, later / 1e6);
    if (!name.startsWith('closed')) continue;
    const parts = [[480_000, 960_000], [1_440_000, END], [480_000, 1_440_000]];
    const cut = await exported(file, edit(parts.map(([from, until]) => [from + later, until + later])), {}, NO_NEW_ONES);
    assert.deepEqual([cut.copied, cut.fellBack], [true, null], `${file}, cut`);
    await shows(cut.path, await expected(name, parts), `${file}, cut`, 0.0011);
  }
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

test('a copy lacks no sound that the file has ahead of its pictures', async () => {
  // As films are sent live: each second of sound comes 1.5 s before the pictures that it belongs to.
  for (const ext of ['mkv', 'ts']) {
    const file = `ahead.${ext}`;
    // Without the run-in of the sound both begin at once in MPEG-TS too, or no cut would lie at a picture.
    await ffmpeg('-stream_loop', '3', '-i', at('closed264-silent.mp4'), '-stream_loop', '3', '-i', at('beeps.wav'), '-map', '0:v', '-map', '1:a',
      '-c:v', 'copy', '-c:a', 'aac', ...(ext === 'ts' ? ['-bsf:a', 'noise=drop=lt(pts\\,0)'] : []), '-audio_preload', '1500000', '-max_interleave_delta', '0', at(file));
    // From one key picture to another; then between them, where the pictures up to the next one are encoded.
    for (const [parts, meant] of [
      [[[2_400_000, 2_880_000], [5_760_000, 6_720_000]], [100, 580, 1060]],
      [[[2_600_000, 3_640_000], [5_960_000, 6_520_000]], [380, 860, 1420]],
    ]) {
      const out = await exported(file, edit(parts));
      assert.deepEqual([out.copied, out.fellBack], [true, null], file);
      // The plan has to look for the sound as the export does, or it says that it cannot be copied, as it always does of AAC in MPEG-TS.
      if (ext === 'mkv') assert.deepEqual([out.plan.copy.sound, out.sound], ['copy', 'copy'], JSON.stringify(out.plan.copy));
      const heard = await beeps(out.path);
      // Copied packets go in as they are, which puts the sound of a part up to half of one beside its pictures.
      assert.ok(heard.length === meant.length && heard.every((ms, i) => Math.abs(ms - meant[i]) <= 13), `${file}: beeps at ${heard} instead of ${meant}`);
    }
  }
});

test('a film is not taken for one that breaks off when something goes on after its pictures that is not copied', async () => {
  // Of Matroska FFmpeg knows no length but that of the whole. Here it is that of a sound that cannot be decoded, then that of a second one.
  await ffmpeg('-f', 'lavfi', '-i', 'sine=1000:r=48000:d=2.5', '-ac', '2', at('goes-on.wav'));
  const [film, beside] = [['-i', at('closed264-silent.mp4')], ['-c:v', 'copy', '-bsf:a', 'noise=drop=lt(pts\\,0)']];
  await ffmpeg(...film, '-i', at('goes-on.wav'), ...beside, '-c:a', 'dca', '-strict', '-2', at('unheard.mkv'));
  await ffmpeg(...film, '-i', at('beeps.wav'), '-i', at('goes-on.wav'), '-map', '0:v', '-map', '1:a', '-map', '2:a', ...beside, '-c:a', 'aac', at('second.mkv'));
  const all = (await pictures(at('closed264-silent.mp4'))).map(([, hash]) => hash);
  for (const [name, sound] of [['unheard.mkv', undefined], ['second.mkv', 'aac']]) {
    // The whole film; then from between two key pictures on, where the pictures up to the next one are encoded.
    for (const [from, copied] of [[0, 0], [600_000, 960_000]]) {
      const out = await exported(name, edit([[from, 2_500_000]]));
      assert.deepEqual([out.copied, out.fellBack], [true, null], `${name} from ${from}`);
      const made = (await pictures(out.path)).map(([, hash]) => hash);
      assert.equal(made.length, all.length - from / 40_000, `${name} from ${from}`);
      assert.deepEqual(made.slice((copied - from) / 40_000), all.slice(copied / 40_000), `${name} from ${from}`);
      assert.equal((await streams(out.path)).audio?.codec_name, sound, name);
    }
    // One that does break off is not taken for whole.
    const bytes = await readFile(at(name));
    await writeFile(at(`half-${name}`), bytes.subarray(0, Math.floor(bytes.length / 2)));
    const why = await page.run(async (name) => {
      const media = await load(name);
      return media.export().then(() => null, (error) => error.reason).finally(() => media.close());
    }, `half-${name}`);
    assert.equal(why, 'incomplete', name);
  }
});

test('a film that breaks off is not taken for a whole one because a subtitle goes on behind that', async () => {
  await writeFile(at('words.srt'), '1\n00:00:00,600 --> 00:00:01,920\nwords\n');
  await ffmpeg('-i', at('closed264-silent.mp4'), '-i', at('words.srt'), '-map', '0:v', '-map', '1', '-c:v', 'copy', '-c:s', 'srt', at('words.mkv'));
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v', '-show_entries', 'packet=pts_time,pos', '-of', 'csv=p=0', at('words.mkv')]);
  const end = Number(stdout.split('\n').find((line) => line.startsWith('0.96')).split(',')[1]); // two of the four stretches between key pictures lie before this
  const whole = await readFile(at('words.mkv'));
  // The same where nothing says how many bytes there were, as when it was never written to its end. And with nothing in the rest of them, as when a download only made room.
  const unsaid = Buffer.from(whole);
  unsaid.set([1, 255, 255, 255, 255, 255, 255, 255], whole.indexOf('18538067', 0, 'hex') + 4);
  const films = { whole, said: whole.subarray(0, end), unsaid: unsaid.subarray(0, end), empty: Buffer.from(whole).fill(0, end) };
  for (const [name, film] of Object.entries(films)) await writeFile(at(`words-${name}.mkv`), film);
  const copied = await page.run(async (names) => {
    const all = {};
    for (const name of names) {
      const media = await load(`words-${name}.mkv`);
      all[name] = await media.export().then((made) => made.copied, (error) => error.reason).finally(() => media.close());
    }
    return all;
  }, Object.keys(films));
  assert.deepEqual(copied, { whole: true, said: 'incomplete', unsaid: false, empty: false });
});

test('the space for a short copy includes whole AAC packets at the input rate', async () => {
  const name = 'low-rate.mp4';
  await ffmpeg('-i', at('closed264-silent.mp4'), '-f', 'lavfi', '-i', 'anoisesrc=r=16000:d=1.92:seed=37:amplitude=0.8',
    '-c:v', 'copy', '-c:a', 'aac', '-ac', '2', '-b:a', '64k', at(name));
  const out = await exported(name, edit([[0, 20_000]], { volume: 0.8 }), {}, NO_NEW_ONES);
  assert.ok(out.copied);
  assert.equal(out.sound, 'encode');
  assert.equal(out.soundBy, 'ffmpeg');
  assert.equal((await streams(out.path)).audio.sample_rate, '16000');
  const silent = await plan('closed264-silent.mp4', edit([[0, 20_000]]), {}, NO_NEW_ONES);
  assert.ok(out.plan.copy.reserveBytes >= silent.reserveBytes + 2 * 1280);
});

test('a cut within the first AAC frame keeps its sound when the pictures are copied', async () => {
  // At 8 kHz the first 300 ms fit within the packets held back to make a join.
  // The first microsecond still rounds to sample 0. After 63 µs one sample is gone.
  for (const rate of [8000, 48000]) {
    const name = `short-${rate}.mp4`;
    await ffmpeg('-i', at('closed264-silent.mp4'), '-f', 'lavfi', '-i', `sine=f=500:r=${rate}:d=1.92`,
      '-c:v', 'copy', '-c:a', 'aac', at(name));
    const length = rate === 8000 ? 300_000 : 40_000;
    for (const from of [1, 63]) {
      const out = await exported(name, edit([[from, from + length]]));
      assert.equal(out.copied, true);
      assert.equal((await streams(out.path)).audio?.codec_name, 'aac');
      const { stdout } = await ffmpeg('-i', out.path, '-map', '0:a:0', '-ar', '8000', '-ac', '1', '-f', 'f32le', '-');
      const pcm = new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
      assert.ok(pcm.length >= 320);
      assert.ok(pcm.slice(0, 320).reduce((sum, v) => sum + v * v, 0) > 320 * 0.05 ** 2);
    }
  }
});

test('AAC priming does not round the end of a short MP4 edit down to zero', async () => {
  // At 48 kHz, 1024 samples of encoder delay and 1024 + 5 samples both
  // round up to 22 ms. The difference must be taken before rounding.
  const name = 'very-short.mp4';
  await ffmpeg('-i', at('closed264-silent.mp4'), '-f', 'lavfi', '-i', 'sine=f=500:r=48000:d=1.92',
    '-c:v', 'copy', '-c:a', 'aac', at(name));
  for (const length of [100, 133_333, 166_666, 333_333]) {
    const out = await exported(name, edit([[0, length]], { volume: 0.8 }), {}, NO_NEW_ONES);
    assert.equal(out.soundBy, 'ffmpeg');
    const { audio } = await streams(out.path);
    assert.equal(audio.time_base, '1/48000');
    assert.ok(audio.duration_ts >= Math.round(length * 48000 / 1e6), JSON.stringify(audio));
    const { stdout } = await ffmpeg('-i', out.path, '-map', '0:a:0', '-ac', '1', '-f', 's16le', '-');
    assert.ok(stdout.length >= 2 * Math.round(length * 48000 / 1e6));
  }
});

test('a few milliseconds inside an AAC packet give sound even with a leading edit', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'sine=f=500:r=48000:d=2.2', '-c:a', 'aac', at('early.m4a'));
  await ffmpeg('-i', at('closed264-silent.mp4'), '-itsoffset', '-0.1', '-i', at('early.m4a'), '-c', 'copy', at('early.mp4'));
  for (const start of [1, 0]) {
    const out = await exported('early.mp4', edit([[start, start + 5_000]]));
    assert.equal(out.copied, true);
    assert.equal(out.plan.copy.sound, 'copy');
    const { stdout } = await ffmpeg('-i', out.path, '-map', '0:a:0', '-f', 'f32le', '-');
    const samples = new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
    assert.ok(samples.length >= 240);
    assert.ok(samples.slice(0, 240).reduce((sum, v) => sum + v * v, 0) > 240 * 0.05 ** 2);
  }
});

test('a later part jumping into the first AAC frame keeps the sound after the join', async () => {
  const name = 'again.mp4';
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=96x64:r=25:d=1.92', '-f', 'lavfi', '-i', 'sine=f=500:r=8000:d=1.92',
    '-c:v', 'mpeg4', '-bf', '0', '-g', '12', '-c:a', 'aac', at(name));
  const parts = edit([[480_000, 960_000], [5_000, 305_000]]);
  const out = await exported(name, parts, {}, NO_NEW_ONES);
  const { stdout } = await ffmpeg('-i', out.path, '-vn', '-ac', '1', '-ar', '8000', '-f', 'f32le', '-');
  const pcm = new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  // At 8 kHz the first frame lasts 128 ms. Listen 10 to 50 ms past the join, after the fade.
  const after = pcm.subarray(3920, 4240);
  assert.equal(after.length, 320);
  const rms = Math.sqrt(after.reduce((sum, v) => sum + v * v, 0) / after.length);
  assert.ok(rms > 0.05, String(rms));
});

test('the last AAC packets of a short cut can be all there is to write', async () => {
  // Remove the priming packet. There may be no packet at all to copy before the tail.
  await ffmpeg('-i', at('closed264-silent.mp4'), '-f', 'lavfi', '-i', 'sine=f=500:r=48000:d=1.92',
    '-c:v', 'copy', '-c:a', 'aac', '-bsf:a', 'noise=drop=lt(pts\\,0)', at('no-prime.mp4'));
  const out = await exported('no-prime.mp4', edit([[0, 40_000]]));
  assert.equal(out.copied, true);
  assert.equal((await streams(out.path)).audio?.codec_name, 'aac');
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
  const inHashes = new Set(await soundPackets(at('steady.mp4')));
  const smartHashes = await soundPackets(smart.path);
  const verbatim = smartHashes.filter((h) => inHashes.has(h)).length;
  assert.ok(verbatim > smartHashes.length * 0.6, `expected verbatim AAC packet copy, got ${verbatim}/${smartHashes.length}`);

  // Also test 2112-sample multi-packet priming (Apple CoreAudio style: pts -2112, -1088, -64 with Skip Samples side data).
  await ffmpeg('-i', at('closed264-silent.mp4'), '-itsoffset', '-0.0226667', '-i', at('steady.wav'),
    '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', '-t', '1.92', at('steady-2112.mp4'));
  const smart2112 = await exported('steady-2112.mp4', edit(parts));
  assert.equal(smart2112.copied, true);
  const in2112 = new Set(await soundPackets(at('steady-2112.mp4')));
  const out2112 = await soundPackets(smart2112.path);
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
  // FFmpeg 9 no longer makes AAC-Main. AAC-LC is that without its predictor, so another name in the header is enough.
  const file = await readFile(at('closed264.mp4'));
  const config = file.indexOf(Buffer.from([0x11, 0x88]), file.indexOf('esds')); // LC, 48 kHz, one channel
  assert.ok(config > 0 && config - file.indexOf('esds') < 64);
  file[config] = 0x09;
  await writeFile(at('aac-main.mp4'), file);
  assert.equal((await streams(at('aac-main.mp4'))).audio.profile, 'Main');
  const out = await exported('aac-main.mp4', edit([[0, 480_000], [960_000, END]]));
  assert.equal(out.copied, true);
  const { video, audio } = await streams(out.path);
  assert.deepEqual([video.codec_name, audio.codec_name], ['h264', 'aac']);
  assert.deepEqual((await beeps(out.path)).map((ms) => Math.round(ms / 10)), [10, 58, 106]);
});

test('audio with mid-run timestamp gaps bridges locally, late start plans sound encode, and huge jumps fall back with a reason', async () => {
  const decodeMono = async (p) => {
    const { stdout } = await ffmpeg('-i', p, '-vn', '-ac', '1', '-ar', '48000', '-f', 'f32le', '-');
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  const lagMs = (a, b, centerS, winS = 0.25, maxFineMs = 25) => {
    const sr = 48000;
    const c = Math.round(centerS * sr);
    const half = Math.round((winS * sr) / 2);
    const maxL = Math.round((maxFineMs * sr) / 1000);
    let bestLag = 0, bestCorr = -Infinity;
    for (let lag = -maxL; lag <= maxL; lag++) {
      let s = 0;
      for (let i = -half; i < half; i += 8) {
        const ia = c + i, ib = c + i + lag;
        if (ia >= 0 && ia < a.length && ib >= 0 && ib < b.length) s += a[ia] * b[ib];
      }
      if (s > bestCorr) { bestCorr = s; bestLag = lag; }
    }
    let fineLag = bestLag, fineCorr = -Infinity;
    for (let lag = bestLag - 4; lag <= bestLag + 4; lag++) {
      let s = 0;
      for (let i = -half; i < half; i++) {
        const ia = c + i, ib = c + i + lag;
        if (ia >= 0 && ia < a.length && ib >= 0 && ib < b.length) s += a[ia] * b[ib];
      }
      if (s > fineCorr) { fineCorr = s; fineLag = lag; }
    }
    return (fineLag * 1000) / sr;
  };

  // 1. Mid-run +0.40 s gap inside part 0 (at 0.70 s of a 3.84 s clip): smart-cuts across the gap as a local seam,
  //    copying both sides verbatim with <= half-frame (10.67 ms) A/V quantization and zero cumulative drift.
  await ffmpeg('-stream_loop', '1', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('gap-silent.mp4'));
  await ffmpeg('-f', 'lavfi', '-i', 'anoisesrc=d=3.84:r=48000:a=0.4:seed=7', '-af', 'lowpass=f=2500', '-c:a', 'pcm_s16le', at('noise.wav'));
  await ffmpeg('-i', at('gap-silent.mp4'), '-i', at('noise.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('noise-base.mp4'));
  await ffmpeg('-i', at('noise-base.mp4'), '-c', 'copy',
    '-bsf:a', 'setts=pts=if(gt(PTS\\,33600)\\,PTS+19200\\,PTS):dts=if(gt(PTS\\,33600)\\,PTS+19200\\,PTS)',
    at('audio-gap.mp4'));
  const gapParts = [[0, 1_920_000], [2_400_000, 3_840_000]];
  const gapCopy = await exported('audio-gap.mp4', edit(gapParts));
  const gapFull = await exported('audio-gap.mp4', edit(gapParts), { copy: 'never' });
  assert.deepEqual([gapCopy.copied, gapCopy.fellBack, gapFull.copied], [true, null, false]);
  const inGap = new Set(await soundPackets(at('audio-gap.mp4')));
  const outGap = await soundPackets(gapCopy.path);
  const verbGap = outGap.filter((h) => inGap.has(h)).length;
  assert.ok(verbGap > outGap.length * 0.6, `expected verbatim AAC copy around mid-run gap, got ${verbGap}/${outGap.length}`);
  const [gPcm, gfPcm] = [await decodeMono(gapCopy.path), await decodeMono(gapFull.path)];
  for (const t of [0.3, 1.5, 2.7]) {
    const off = lagMs(gfPcm, gPcm, t);
    assert.ok(Math.abs(off) <= 11, `mid-run gap drift at ${t}s: ${off.toFixed(2)}ms`);
  }

  // 2. Audio starting +0.15 s after video while part 0 starts at 0: plan detects the late start up front
  //    (sound: 'encode') and exports straight via COPY.PICTURES with fellBack: null and < 5 ms drift.
  await ffmpeg('-i', at('noise-base.mp4'), '-c', 'copy',
    '-bsf:a', 'setts=pts=PTS+7200:dts=PTS+7200',
    at('audio-late.mp4'));
  const lateParts = [[0, 1_440_000], [2_400_000, 3_840_000]];
  const lateCopy = await exported('audio-late.mp4', edit(lateParts));
  const lateFull = await exported('audio-late.mp4', edit(lateParts), { copy: 'never' });
  assert.deepEqual([lateCopy.plan.copy.possible, lateCopy.plan.copy.sound], [true, 'encode']);
  assert.deepEqual([lateCopy.copied, lateCopy.sound, lateCopy.fellBack, lateFull.copied], [true, 'encode', null, false]);
  const [lPcm, lfPcm] = [await decodeMono(lateCopy.path), await decodeMono(lateFull.path)];
  for (const t of [0.6, 1.1, 2.0]) {
    const off = lagMs(lfPcm, lPcm, t);
    assert.ok(Math.abs(off) < 5, `late-start audio drift at ${t}s: ${off.toFixed(2)}ms`);
  }

  // 3. Huge (+2.5 s > 2 s cap) mid-run audio jump exceeds local-splice cap: plan detects it up front
  //    (sound: 'encode') and exports straight via COPY.PICTURES without fallback.
  await ffmpeg('-i', at('noise-base.mp4'), '-c', 'copy',
    '-bsf:a', 'setts=pts=if(gt(PTS\\,33600)\\,PTS+120000\\,PTS):dts=if(gt(PTS\\,33600)\\,PTS+120000\\,PTS)',
    at('audio-huge-jump.mp4'));
  const hugeCopy = await exported('audio-huge-jump.mp4', edit([[0, 3_600_000]]));
  assert.deepEqual([hugeCopy.plan.copy.possible, hugeCopy.plan.copy.sound], [true, 'encode']);
  assert.deepEqual([hugeCopy.copied, hugeCopy.sound, hugeCopy.fellBack], [true, 'encode', null]);

  // 4. Huge (+3.0 s > 2 s cap) audio hole that lies AFTER the preceding video keyframe (4.80 s) but ends
  //    entirely BEFORE the cut (hole 5.50..8.50 s, cut at 8.80 s / 8.52 s): both plan and export ignore the
  //    pre-cut hole and copy audio verbatim (single MP4, joined MP4, and unindexed MKV), while a cut spanning
  //    the hole still plans and exports with re-encoded audio.
  await ffmpeg('-i', at('closed264-silent.mp4'), '-c:v', 'copy', '-bsf:v', 'setts=pts=PTS*10:dts=DTS*10', at('wide-gop-silent.mp4'));
  await ffmpeg('-f', 'lavfi', '-i', 'anoisesrc=d=19.2:r=48000:a=0.4:seed=11', '-af', 'lowpass=f=2500', '-c:a', 'pcm_s16le', at('noise19.wav'));
  await ffmpeg('-i', at('wide-gop-silent.mp4'), '-i', at('noise19.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('wide-gop-base.mp4'));
  await ffmpeg('-i', at('wide-gop-base.mp4'), '-c', 'copy', '-bsf:a', 'noise=drop=between(pts\\,264000\\,408000)', at('precut-gap3.mp4'));
  await ffmpeg('-i', at('precut-gap3.mp4'), '-c', 'copy', at('precut-gap3.mkv'));
  for (const name of ['precut-gap3.mp4', 'precut-gap3.mkv']) {
    const afterHole = await exported(name, edit([[8_800_000, 14_000_000]]));
    assert.deepEqual([afterHole.plan.copy.possible, afterHole.plan.copy.sound], [true, 'copy'], `${name} plan after pre-cut hole`);
    assert.deepEqual([afterHole.copied, afterHole.sound, afterHole.fellBack], [true, 'copy', null], `${name} export after pre-cut hole`);
    const inPkts = new Set(await soundPackets(at(name)));
    const outPkts = await soundPackets(afterHole.path);
    const verbatim = outPkts.filter((h) => inPkts.has(h)).length;
    assert.ok(verbatim > outPkts.length * 0.6, `${name}: expected verbatim AAC copy after pre-cut hole, got ${verbatim}/${outPkts.length}`);
    const spanHole = await exported(name, edit([[4_800_000, 14_000_000]]));
    assert.deepEqual([spanHole.plan.copy.possible, spanHole.plan.copy.sound], [true, 'encode'], `${name} plan spanning hole`);
    assert.deepEqual([spanHole.copied, spanHole.sound, spanHole.fellBack], [true, 'encode', null], `${name} export spanning hole`);
  }
  const joinedGap = await page.run(async () => {
    const [a, b] = await Promise.all(['wide-gop-base.mp4', 'precut-gap3.mp4'].map(load));
    const reel = engine.join({ 1: a, 2: b });
    try {
      const e = { parts: [{ file: 1, startUs: 0, endUs: 2_000_000 }, { file: 2, startUs: 8_520_000, endUs: 14_000_000 }] };
      const p = await reel.plan(e);
      const out = await reel.export(e, { sink: 'memory' });
      const data = new Uint8Array(await out.file.arrayBuffer());
      await out.release?.();
      return { planSound: p.copy.sound, planPossible: p.copy.possible, copied: out.copied, sound: out.sound, fellBack: out.fellBack, bytes: data.length };
    } finally {
      await reel.close();
      await Promise.all([a, b].map((m) => m.close()));
    }
  });
  assert.deepEqual(
    [joinedGap.planPossible, joinedGap.planSound, joinedGap.copied, joinedGap.sound, joinedGap.fellBack],
    [true, 'copy', true, 'copy', null],
    `joined precut-gap3: ${JSON.stringify(joinedGap)}`,
  );
});

test('an end may lie anywhere that needs no picture after it', async () => {
  // Shown: 36, 40, 44 come after 28 and before 48 only in the open groups; within a group P pictures are the ends.
  for (const [name, us, nearest] of [
    ['closed264', 480_000, null], ['closed265', 480_000, null], ['open265', 480_000, [360_000, 520_000]],
  ]) {
    const copy = await plan(`${name}.mp4`, edit([[0, us]]), {}, NO_NEW_ONES);
    if (nearest === null) {
      assert.equal(copy.possible, true, name);
      continue;
    }
    assert.deepEqual(copy, { possible: false, because: 'cut', sound: 'encode', at: { part: 0, edge: 'end', us, nearest } }, name);
    for (const end of nearest) {
      const out = await exported(`${name}.mp4`, edit([[0, end]]));
      assert.equal(out.copied, true, `${name} until ${end}`);
      await shows(out.path, await expected(name, [[0, end]]), `${name} until ${end}`);
    }
  }
  // Open-GOP H.264 cutting at 480ms smart-cuts: copies [0, 360ms) verbatim and re-encodes only the [360ms, 480ms) tail bridge.
  const openPlan = await plan('open264.mp4', edit([[0, 480_000]]));
  assert.deepEqual([openPlan.possible, openPlan.smart], [true, true]);
  const openOut = await exported('open264.mp4', edit([[0, 480_000]]));
  assert.deepEqual([openOut.copied, openOut.fellBack], [true, null]);
  const openGot = await pictures(openOut.path);
  const openExp = await expected('open264', [[0, 480_000]]);
  assert.equal(openGot.length, openExp.length, `open264 tail bridge frame count: ${openGot.length} vs ${openExp.length}`);
  assert.deepEqual(openGot.slice(0, 9).map(([, h]) => h), openExp.slice(0, 9), 'open264 copied prefix must be bit-exact');
});

test('the first part may start at an open group of HEVC, others and H.264 may not', async () => {
  const out = await exported('open265.mp4', edit([[480_000, END]]));
  assert.equal(out.copied, true);
  await shows(out.path, await expected('open265', [[480_000, END]]), 'without the three that need what is cut away');
  assert.deepEqual(await plan('open265.mp4', edit([[0, 360_000], [480_000, END]]), {}, NO_NEW_ONES),
    { possible: false, because: 'cut', sound: 'encode', at: { part: 1, edge: 'start', us: 480_000, nearest: [0, null] } });
  // Open-GOP HEVC (CRA with RASL) at non-zero cut never smart-cuts.
  assert.deepEqual(await plan('open265.mp4', edit([[100_000, 900_000]])),
    { possible: false, because: 'cut', sound: 'encode', at: { part: 0, edge: 'start', us: 100_000, nearest: [0, 480_000] } });
  assert.deepEqual(await plan('open264.mp4', edit([[480_000, END]])),
    { possible: false, because: 'cut', sound: 'encode', at: { part: 0, edge: 'start', us: 480_000, nearest: [0, null] } });
});

test('a matching canvas or single-file reel copies, while a differing canvas encodes anew', async () => {
  const sameCanvas = { width: 64, height: 64, fps: 25 }; // that of the file
  const diffSize = { width: 96, height: 64, fps: 25 };
  const diffFps = { width: 64, height: 64, fps: 30 };
  assert.equal((await plan('closed264.mp4')).possible, true);
  assert.equal((await plan('closed264.mp4', { canvas: sameCanvas })).possible, true);
  assert.deepEqual(await plan('closed264.mp4', { canvas: diffSize }), { possible: false, because: 'changed', sound: 'encode' });
  assert.deepEqual(await plan('closed264.mp4', { canvas: diffFps }), { possible: false, because: 'changed', sound: 'encode' });
  const r = await page.run(async () => {
    const media = await load('closed264.mp4');
    const reel = engine.join({ 1: media });
    try {
      const samePlan = await reel.plan();
      const sameExp = await reel.export({}, { sink: 'memory' });
      const diffPlan = await reel.plan({ canvas: { width: 96, height: 64, fps: 25 } });
      const diffExp = await reel.export({ canvas: { width: 96, height: 64, fps: 25 } }, { sink: 'memory' });
      return {
        samePossible: samePlan.copy.possible, sameBytes: samePlan.copy.bytes,
        sameCopied: sameExp.copied, sameLen: Math.round(sameExp.lengthUs / 1e5), sameFell: sameExp.fellBack,
        diffCopy: diffPlan.copy, diffCopied: diffExp.copied, diffLen: Math.round(diffExp.lengthUs / 1e5), diffFell: diffExp.fellBack,
      };
    } finally {
      await reel.close();
      await media.close();
    }
  });
  assert.deepEqual(
    { ...r, sameBytes: r.sameBytes > 0 },
    { samePossible: true, sameBytes: true, sameCopied: true, sameLen: 19, sameFell: null, diffCopy: { possible: false, because: 'changed', sound: 'encode' }, diffCopied: false, diffLen: 19, diffFell: null },
  );
});

test('a cut elsewhere says where it would do', async () => {
  for (const name of ['closed265.mkv', 'closed265.ts']) {
    assert.deepEqual(await plan(name, edit([[0, 480_000], [700_000, END]]), {}, NO_NEW_ONES),
      { possible: false, because: 'cut', sound: 'encode', at: { part: 1, edge: 'start', us: 700_000, nearest: [480_000, 960_000] } }, name);
    assert.equal((await plan(name, edit([[0, 480_000], [960_000, END]]), {}, NO_NEW_ONES)).possible, true, name);
  }
  // MPEG-TS H.264 with Annex B packets also smart-cuts across non-keyframe boundaries.
  const tsOut = await exported('closed264.ts', edit([[0, 480_000], [700_000, END]]));
  assert.deepEqual([tsOut.copied, tsOut.fellBack, tsOut.plan.copy.smart], [true, null, true]);
  assert.equal((await pictures(tsOut.path)).length, 43);
  // It names the part of the edit, though two that follow each other are one piece.
  assert.equal((await plan('closed265.mp4', edit([[0, 200_000], [200_000, 480_000], [500_000, END]]), {}, NO_NEW_ONES)).at.part, 2);
  // A cut with no interior clean keyframe (all within one GOP) still refuses copy and encodes cleanly.
  assert.deepEqual(await plan('closed264.mp4', edit([[100_000, 400_000]])),
    { possible: false, because: 'cut', sound: 'encode', at: { part: 0, edge: 'start', us: 100_000, nearest: [0, null] } });
  const out = await exported('closed264.mp4', edit([[100_000, 400_000]]));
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
  // The sound at either end is made anew: nine packets at most, which count as much as the encoder gives for loud sound. Here they are nearly silent.
  const ends = 2 * 9 * 700;
  assert.ok(out.plan.copy.bytes - out.bytes < out.bytes * 0.08 + ends, `plan.copy.bytes=${out.plan.copy.bytes} actual=${out.bytes}`);
});

test('the plan counts the copied pictures even when they are decoded before they are shown', async () => {
  // Key pictures as large as many others, each decoded two pictures before it is shown: one that is left out where a stretch begins, or
  // counted where the next one does, is seen in the sum.
  const even = at('num-bytes-b3.mp4');
  await makeNumberedH264(even, { fileId: 1, frames: 240, gop: 60, bf: 3, highDetail: true, crf: 20, audioHz: 440 });
  const packets = async (path) => JSON.parse((await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts,dts,size,flags', '-of', 'json', path])).stdout).packets.map((p) => ({ pts: Number(p.pts), dts: Number(p.dts), size: Number(p.size), isKey: p.flags.includes('K') }));
  // All six files have the same H.264 slices. A copied key picture can acquire parameter sets at a join,
  // so identify pictures by their slices alone, then count the full packets, headers included.
  const slices = (path) => packetHashes(path, '0:v:0', '-bsf:v', 'filter_units=pass_types=1-5');
  const original = new Set(await slices(even));
  assert.equal(original.size, 240);
  const all = await packets(even), tick = all[2].dts - all[1].dts, turn = all[60].pts;
  const key = Math.min(...all.filter(({ isKey }) => isKey).map(({ size }) => size));
  assert.ok(all[0].dts < all[0].pts, 'the film has no picture that is decoded before its time');
  assert.ok(key > 15_000, `its key pictures are too small to be missed: ${key}`);
  const keysAt = async (name, seconds) => assert.deepEqual((await packets(at(name))).filter(({ isKey }) => isKey).map(({ pts }) => pts / (30 * tick)), seconds, `${name}: when its key pictures are shown`);
  // The same pictures at an uneven pace, three times as slow from the second key picture on, and before it. Those that make films tell in one of two
  // ways how much earlier each is decoded: as many places as the first one ('place'), or by as much time.
  const slower = (t) => `if(lt(${t},${turn}),${t},${turn}+(${t}-${turn})*3)`, faster = (t) => `if(lt(${t},${turn}),${t}*3,${turn * 3}+(${t}-${turn}))`;
  const paced = async (name, pace, by, seconds) => {
    const dts = by === 'place' ? pace('DTS') : `${pace(`(N*${tick})`)}-${6 * tick}`;
    await ffmpeg('-i', even, '-an', '-c', 'copy', '-bsf:v', `setts=pts='${pace('PTS')}':dts='${dts}'`, at(name));
    await keysAt(name, seconds);
  };
  // And one that was cut in the middle of its first group, whose pictures are all in the file: an edit list hides the first second.
  const hidden = async () => {
    await ffmpeg('-ss', '1', '-i', even, '-c', 'copy', at('num-bytes-hidden.mp4'));
    await keysAt('num-bytes-hidden.mp4', [-1, 1, 3, 5]);
  };
  await Promise.all([hidden(), ...['place', 'time'].flatMap((by) => [paced(`num-bytes-slower-${by}.mp4`, slower, by, [0, 2, 8, 14]), paced(`num-bytes-faster-${by}.mp4`, faster, by, [0, 6, 8, 10])])]);
  for (const [name, mores, stretches] of [
    ['num-bytes-b3', [{}, { volume: 0.99 }], [[[0, 4]], [[2, 8]], [[6, 8]], [[2, 4]], [[4, 6], [0, 2]], [[1.7, 4]], [[1, 5]]]],
    ['num-bytes-hidden', [{}], [[[1, 3]], [[1, 7]], [[5, 7], [1, 3]], [[2, 5.1]]]],
    ...['place', 'time'].flatMap((by) => [
      [`num-bytes-slower-${by}`, [{}], [[[0, 2]], [[2, 8]], [[8, 14]], [[8, 14], [2, 8]], [[5, 14.1]]]],
      [`num-bytes-faster-${by}`, [{}], [[[0, 6]], [[6, 8]], [[8, 10]], [[8, 10], [6, 8]], [[1, 8.1]]]],
    ]),
  ]) {
    for (const cuts of stretches) {
      for (const more of mores) {
        const { plan: { copy }, bytes, path, copied, sound } = await exported(`${name}.mp4`, edit(cuts.map((cut) => cut.map((s) => s * 1e6)), more));
        const of = `${name}, ${JSON.stringify(cuts)} s, sound ${sound}: ${copy.bytes} planned, ${bytes} made`;
        assert.equal(copied, true, of);
        assert.ok(copy.encodedUs ? copy.encodedBytes > 0 && copy.encodedBytes < copy.bytes : copy.encodedBytes === 0, of);
        // What the encoder makes can overshoot its target. Do not let an undershoot hide a missing
        // copied picture either. Check the two parts of the file against their own budgets.
        const rest = copy.bytes - copy.encodedBytes;
        let encoded = 0;
        if (copy.encodedUs) {
          const [out, hashes] = await Promise.all([packets(path), slices(path)]);
          assert.equal(hashes.length, out.length, of);
          for (const [i, packet] of out.entries()) if (!original.has(hashes[i])) encoded += packet.size;
          const room = copy.reserveBytes - rest;
          assert.ok(encoded > 0 && encoded <= room, `${of}, ${room} reserved for new pictures, ${encoded} written`);
        }
        const written = bytes - encoded;
        assert.ok(written <= rest, `${of}, ${rest} for the rest of the file, ${written} written`);
        if (sound !== 'encode') assert.ok(rest - written < key / 2, `a picture too many was counted: ${of}, ${rest - written} spare for the rest, a key picture has ${key}`);
      }
    }
  }
  // A stretch so short that its start and its end meet the same key picture has none of its own, and the rest is counted as if it were not there.
  const [alone, beside] = await Promise.all([[[2, 4]], [[2, 4], [5.9995, 6.0005]]].map((cuts) => plan('num-bytes-b3.mp4', edit(cuts.map((cut) => cut.map((s) => s * 1e6)), { volume: 0.99 }))));
  assert.ok(alone.possible && beside.possible && !beside.smart);
  assert.ok(beside.bytes >= alone.bytes && beside.bytes - alone.bytes < 100, `${alone.bytes} without it, ${beside.bytes} with it`);
});

test('plan copy.bytes holds for either half of a film that is quiet first and busy then, without an index too', async () => {
  // Who goes by the rate of the whole file says far too much of the one half and too little of the other, for the pictures and for the sound.
  const [first, second] = [[0, 4], [4, 8]];
  await ffmpeg(
    '-f', 'lavfi', '-i', 'color=c=0x305070:size=320x180:rate=30:duration=8',
    '-f', 'lavfi', '-i', "aevalsrc='if(lt(t,4),0,0.4*(random(0)*2-1))|if(lt(t,4),0,0.4*(random(1)*2-1))':s=48000:d=8",
    '-vf', "noise=alls=20:allf=t:enable='gte(t,4)',format=yuv420p", '-c:v', 'libx264', '-preset', 'veryfast', '-crf', '30', '-bf', '3',
    '-g', '60', '-keyint_min', '60', '-sc_threshold', '0', '-c:a', 'aac', '-b:a', '320k', at('halves.mp4'),
  );
  // Each begins with a picture and no sound before it, or its key pictures would lie beside the cuts.
  const even = ['-bsf:a', 'noise=drop=lt(pts\\,0)'];
  const films = { 'halves.mp4': [], 'halves.mkv': even, 'halves.ts': even, 'halves.frag.mp4': ['-movflags', '+frag_keyframe+delay_moov+default_base_moof'] };
  await Promise.all(Object.entries(films).slice(1).map(([name, how]) => ffmpeg('-i', at('halves.mp4'), '-c', 'copy', ...how, at(name))));
  const cut = (...cuts) => edit(cuts.map((times) => times.map((s) => s * 1e6)));
  for (const name of Object.keys(films)) {
    const isTs = name === 'halves.ts'; // (it has more around its packets than an MP4, and as soon as it is cut its sound is made anew, which counts as loud)
    const { size } = await stat(at(name));
    const quiet = await exported(name, cut(first));
    const ofQuiet = quiet.plan.copy.bytes - (isTs ? (160_000 * 1.05 * 4) / 8 : 0);
    assert.ok(quiet.copied && !quiet.plan.copy.smart && ofQuiet < size / 5, `${name} of ${size} bytes: ${quiet.plan.copy.bytes} planned of its quiet half, ${quiet.bytes} made`);
    for (const cuts of [[second], [[2, 6]], [second, first], [[6, 8], [4, 6], [6, 8]], null]) {
      const { plan: { copy }, bytes, copied, sound } = await exported(name, cuts ? cut(...cuts) : {});
      const of = `${name}, ${JSON.stringify(cuts)} s, sound ${sound}: ${copy.bytes} planned, ${bytes} made`;
      assert.deepEqual([copied, copy.smart, sound], [true, undefined, isTs && cuts ? 'encode' : 'copy'], of);
      // Nothing is in there twice, neither a group of pictures nor the sound.
      assert.ok(isTs || copy.bytes < bytes * 1.2, `far too much was said: ${of}`);
    }
    await exported(name, { ...cut(second), volume: 0.99 });
  }
  // Two files in one film, one with an index and one without.
  const joined = await page.run(async () => {
    const files = await Promise.all(['halves.mp4', 'halves.mkv'].map(load));
    const reel = engine.join({ 1: files[0], 2: files[1] });
    try {
      const edit = { parts: [{ file: 2, startUs: 4e6, endUs: 8e6 }, { file: 1, startUs: 4e6, endUs: 8e6 }, { file: 2, startUs: 2e6, endUs: 6e6 }] };
      const { copy } = await reel.plan(edit);
      const { file, ...done } = await reel.export(edit);
      return { copy, ...done };
    } finally {
      await reel.close();
      await Promise.all(files.map((file) => file.close()));
    }
  });
  const of = `${joined.copy.bytes} planned, ${joined.bytes} made`;
  assert.deepEqual([joined.copied, joined.sound, joined.copy.encodedUs], [true, 'copy', 0], of);
  assert.ok(joined.bytes <= joined.copy.bytes && joined.copy.bytes < joined.bytes * 1.2, `joined: ${of}`);
});

test('plan copy.bytes has the parameter sets that go before each key picture beside new ones', async () => {
  // Nothing but small key pictures, so that these sets come to more than what is kept in reserve for the few that are made anew.
  await ffmpeg('-f', 'lavfi', '-i', 'color=c=0x305070:size=320x180:rate=30:duration=80', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-crf', '40', '-g', '1', at('all-keys.mp4'));
  await ffmpeg('-i', at('all-keys.mp4'), '-c', 'copy', at('all-keys.mkv'));
  for (const name of ['all-keys.mp4', 'all-keys.mkv']) {
    const { plan: { copy }, bytes, copied, patch } = await exported(name, { fadeInUs: 200_000 });
    const of = `${name}: ${copy.bytes} planned, ${bytes} made`;
    assert.deepEqual([copied, patch], [true, true], of);
    assert.ok(bytes <= copy.bytes, `more came than was said: ${of}`);
  }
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
    { rotate: 1 }, { flip: true }, { zoom: 1.2 }, { tilt: 1 }, { aspect: 0.5 }, ...['whole', 'blur'].map((fit) => ({ aspect: 0.5, ...edit([[0, END, { fit }]]) })), { fadeInUs: 1000 }, { fadeOutUs: 1000 }, { look: 'mono' }, { brightness: 0.1 },
    { saturation: 0.9 }, edit([[0, END, { speed: 2 }]]), edit([[0, END, { contrast: 1.1 }]]), edit([[0, END, { fadeOutUs: 1 }]]),
  ]) assert.deepEqual(await plan('closed264.mp4', change), { possible: false, because: 'changed', sound: 'encode' }, JSON.stringify(change));
  assert.equal((await plan('closed264.mp4', {}, { shortSide: 32 })).because, 'changed');
  assert.equal((await plan('closed264.mp4', edit([[0, END, { fit: 'blur' }]]))).possible, true); // of the same shape there is nothing beside it
  assert.equal((await plan('closed264.mp4', {}, { videoBitRate: 2000 })).because, 'changed');
  // With sounds under the video or raised volume, pictures are still copied verbatim while sound is re-encoded.
  const mixed = await page.run(async () => {
    const [video, sound] = [await load('closed264.mp4'), await load('beeps.wav')];
    const more = { sounds: [{ media: sound }] };
    const { copy } = await video.plan({}, more);
    const done = await video.export({}, more);
    await done.release();
    for (const media of [video, sound]) await media.close();
    return { copy: { possible: copy.possible, sound: copy.sound }, copied: done.copied, sound: done.sound };
  });
  assert.deepEqual(mixed, { copy: { possible: true, sound: 'encode' }, copied: true, sound: 'encode' });
  for (const louder of [{ volume: 1.5 }, edit([[0, END, { volume: 2 }]])]) {
    const p = await plan('closed264.mp4', louder);
    assert.deepEqual({ possible: p.possible, sound: p.sound }, { possible: true, sound: 'encode' });
    const exp = await exported('closed264.mp4', louder);
    assert.deepEqual({ copied: exp.copied, sound: exp.sound }, { copied: true, sound: 'encode' });
  }
  const silentLouder = await plan('closed264-silent.mp4', { volume: 1.5 });
  assert.deepEqual({ possible: silentLouder.possible, sound: silentLouder.sound }, { possible: true, sound: 'none' });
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
  assert.deepEqual(titled, { copy: { possible: false, because: 'overlays', sound: 'encode' }, copied: false, unseen: true });
  for (const same of [{ volume: 0.5 }, { aspect: 1 }, { rotate: 4 }]) assert.equal((await plan('closed264.mp4', same)).possible, true, JSON.stringify(same));
  assert.equal((await plan('closed264.mp4', {}, { shortSide: 720, videoBitRate: 1e8 })).possible, true);

  await ffmpeg('-i', at('closed264.mp4'), '-c:v', 'mpeg4', '-c:a', 'copy', at('mpeg4.mp4'));
  await ffmpeg('-i', at('closed265.mp4'), '-c', 'copy', '-tag:v', 'hvc1', '-bsf:v', 'hevc_metadata=colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9',
    '-color_primaries', 'bt2020', '-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', at('hdr.mp4'));
  await ffmpeg('-i', at('beeps.wav'), '-itsoffset', '0.2', '-i', at('closed264-silent.mp4'), '-map', '1:v', '-map', '0:a', '-c:v', 'copy', '-c:a', 'aac', at('late.mp4'));
  await ffmpeg('-ss', '0.7', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('hidden.mp4')); // the cut of a player, which keeps what is before
  for (const [name, because, sound] of [['mpeg4.mp4', 'codec', 'encode'], ['hdr.mp4', 'hdr', 'encode'], ['late.mp4', 'late-picture', 'encode'], ['hidden.mp4', 'hidden', 'none']]) {
    assert.deepEqual(await plan(name), { possible: false, because, sound }, name);
    assert.equal((await exported(name)).copied, false, name);
  }
  // A sound of its own is no reason, whatever its codec.
  await ffmpeg('-i', at('closed264.mp4'), '-c:v', 'copy', '-c:a', 'pcm_s16le', at('pcm.mkv'));
  const pcm = await exported('pcm.mkv');
  assert.deepEqual([pcm.copied, pcm.sound, (await streams(pcm.path)).audio.codec_name], [true, 'encode', 'aac']);
  assert.equal((await exported('closed264.mp4', {}, { copy: 'never' })).copied, false);
  assert.deepEqual(await plan('closed264.mp4', {}, { copy: 'never' }), { possible: false, because: 'never', sound: 'encode' });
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

// `smart-h264.mp4`: 3.84 s of 2x closed264 (8 closed 12-frame GOPs with B-frames at 25 fps, 480ms per GOP) + steady audio.
let smartMade = null;
const smartFile = () => (smartMade ??= (async () => {
  await ffmpeg('-stream_loop', '1', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('smart-silent.mp4'));
  await ffmpeg('-f', 'lavfi', '-i',
    "aevalsrc='0.35*sin(2*PI*440*t)+0.25*sin(2*PI*660*t)':s=48000:d=3.84",
    at('smart-tone.wav'));
  await ffmpeg('-i', at('smart-silent.mp4'), '-i', at('smart-tone.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('smart-h264.mp4'));
})());

test('non-keyframe H.264 smart-cut bridges boundary GOPs, copies interior packets verbatim, has zero hidden frames, and seeks cleanly', async () => {
  await smartFile();
  // Helper: decode every frame as mean RGB (3 bytes) to verify frame identity even across re-encoded bridge frames.
  const frameRgb = async (p) => {
    const { stdout } = await ffmpeg('-i', p, '-map', '0:v:0', '-fps_mode', 'passthrough', '-vf', 'scale=1:1:flags=area', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-');
    const out = [];
    for (let i = 0; i + 2 < stdout.length; i += 3) out.push([stdout[i], stdout[i + 1], stdout[i + 2]]);
    return out;
  };
  const packetInfo = async (p) => {
    const { stdout } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0', '-show_data_hash', 'md5',
      '-show_packets', '-show_entries', 'packet=pts_time,flags,data_hash', '-of', 'json', p,
    ]);
    return JSON.parse(stdout).packets;
  };

  // Multi-piece non-keyframe cut:
  // Piece 0: [120ms, 1320ms] -> head bridge [120, 480), copy [480, 960+clean), optional tail bridge to 1320
  // Piece 1: [1600ms, 3720ms] -> head bridge [1600, 1920), copy [1920, 3360+clean), optional tail bridge to 3720
  const parts = [[120_000, 1_320_000], [1_600_000, 3_720_000]];
  const pPlan = await plan('smart-h264.mp4', edit(parts));
  assert.deepEqual([pPlan.possible, pPlan.smart], [true, true], JSON.stringify(pPlan));

  const smart = await exported('smart-h264.mp4', edit(parts));
  const full = await exported('smart-h264.mp4', edit(parts), { copy: 'never' });
  assert.deepEqual([smart.copied, smart.fellBack, full.copied], [true, null, false]);
  assert.equal(smart.lengthUs, 3_320_000);

  // 1. Zero hidden frames (no AV_PKT_FLAG_DISCARD / edit-list hidden preroll) & exact frame count.
  const [inPkts, outPkts] = [await packetInfo(at('smart-h264.mp4')), await packetInfo(smart.path)];
  assert.equal(outPkts.filter((p) => (p.flags || '').includes('D')).length, 0, 'must have zero discard/hidden packets');
  const [smartPics, fullPics] = [await pictures(smart.path), await pictures(full.path)];
  assert.equal(smartPics.length, 83, `expected exact 83 frames (3.32s @ 25fps), got ${smartPics.length}`);
  assert.equal(smartPics.length, fullPics.length, `frame count mismatch vs full: ${smartPics.length} vs ${fullPics.length}`);
  for (let i = 0; i < smartPics.length; i++) {
    assert.ok(Math.abs(smartPics[i][0] - i * 0.04) < 0.005, `frame ${i} pts=${smartPics[i][0]}s`);
  }

  // 2. Per-frame visual identity parity vs full re-encode (catches shifted, duplicated, or hidden frames).
  const [smartRgb, fullRgb] = [await frameRgb(smart.path), await frameRgb(full.path)];
  assert.equal(smartRgb.length, fullRgb.length);
  for (let i = 0; i < smartRgb.length; i++) {
    const diff = Math.max(
      Math.abs(smartRgb[i][0] - fullRgb[i][0]),
      Math.abs(smartRgb[i][1] - fullRgb[i][1]),
      Math.abs(smartRgb[i][2] - fullRgb[i][2]),
    );
    assert.ok(diff <= 14, `frame ${i} RGB mismatch: smart=${smartRgb[i]} full=${fullRgb[i]} diff=${diff}`);
  }

  // 3. Verbatim video packet copy: non-keyframe packets in interior GOPs match input MD5 byte-for-byte.
  const inNonKeyHashes = new Set(inPkts.filter((p) => !(p.flags || '').includes('K')).map((p) => p.data_hash));
  const copiedNonKey = outPkts.filter((p) => !(p.flags || '').includes('K') && inNonKeyHashes.has(p.data_hash)).length;
  assert.ok(copiedNonKey >= 45, `expected >= 45 verbatim copied P/B video packets, got ${copiedNonKey}/${outPkts.length}`);

  // 4. Remux stability: `ffmpeg -c copy` + `-xerror` decode must succeed with zero errors.
  const remuxPath = at('smart-remux.mp4');
  const { stderr: remuxErr } = await ffmpeg('-i', smart.path, '-c', 'copy', remuxPath);
  assert.equal(remuxErr.toString(), '');
  const { stderr: decErr } = await ffmpeg('-xerror', '-i', remuxPath, '-f', 'null', '-');
  assert.equal(decErr.toString(), '');

  // 5. Browser <video> playback + seek-from-end + random seek across bridge/copy seams.
  const seekOk = await page.run(async (edit) => {
    const media = await load('smart-h264.mp4');
    try {
      const { file, copied } = await media.export(edit);
      const video = document.createElement('video');
      video.muted = true;
      video.src = URL.createObjectURL(file);
      await new Promise((resolve, reject) => {
        video.onloadedmetadata = resolve;
        video.onerror = () => reject(new Error(video.error?.message || 'load error'));
      });
      const seekTo = (t) => new Promise((resolve, reject) => {
        video.onseeked = () => resolve(video.currentTime);
        video.onerror = () => reject(new Error(video.error?.message || `seek error at ${t}`));
        video.currentTime = t;
      });
      const visited = [];
      for (const t of [video.duration - 0.12, 0.08, 1.25, 0.52, 2.4, 0]) {
        visited.push(await seekTo(Math.max(0, Math.min(video.duration - 0.04, t))));
      }
      const ended = new Promise((resolve) => {
        video.onended = () => resolve('ended');
        video.onerror = () => resolve(video.error?.message || 'play error');
      });
      await video.play().catch(() => {});
      const state = await ended;
      URL.revokeObjectURL(video.src);
      return { copied, state, duration: video.duration, visitedCount: visited.length, frames: video.getVideoPlaybackQuality().totalVideoFrames };
    } finally {
      await media.close();
    }
  }, edit(parts));
  assert.deepEqual([seekOk.copied, seekOk.state, seekOk.visitedCount], [true, 'ended', 6], JSON.stringify(seekOk));
  assert.ok(Math.abs(seekOk.duration - 3.32) < 0.06 && seekOk.frames > 40, JSON.stringify(seekOk));

  // 6. Rotated phone video non-keyframe smart-cut preserves display matrix without transposing bridge dimensions.
  await ffmpeg('-display_rotation', '90', '-i', at('smart-h264.mp4'), '-c', 'copy', at('smart-phone.mp4'));
  const phoneOut = await exported('smart-phone.mp4', edit([[120_000, 1_320_000]]));
  assert.deepEqual([phoneOut.copied, phoneOut.fellBack], [true, null]);
  const [phoneInS, phoneOutS] = [await streams(at('smart-phone.mp4')), await streams(phoneOut.path)];
  assert.deepEqual([phoneOutS.video.width, phoneOutS.video.height], [phoneInS.video.width, phoneInS.video.height]);
  assert.deepEqual(phoneOutS.video.side_data_list, phoneInS.video.side_data_list);

  // 7. Multi-subpart volume changes inside one smart-cut run (before copy window, inside copy window, after copy window).
  for (const subParts of [
    [[120_000, 320_000], [320_000, 1_320_000, { volume: 0.5 }]],
    [[120_000, 720_000], [720_000, 1_320_000, { volume: 0.5 }]],
    [[120_000, 1_080_000], [1_080_000, 1_320_000, { volume: 0.5 }]],
  ]) {
    const sub = await exported('smart-h264.mp4', edit(subParts));
    assert.deepEqual([sub.copied, sub.fellBack, sub.lengthUs], [true, null, 1_200_000], JSON.stringify(subParts));
    const subPics = await pictures(sub.path);
    assert.equal(subPics.length, 30, `subpart frame count for ${JSON.stringify(subParts)}: ${subPics.length}`);
  }
});

test('joined H.264 files via engine.join smart-cut non-keyframe boundaries and fall back cleanly when incompatible', async () => {
  // Build two distinct H.264 MP4 files with different content, bitrates, and SPS/PPS, same 64x64 @ 25fps + 48kHz AAC-LC.
  await ffmpeg('-stream_loop', '1', '-i', at('closed264-silent.mp4'), '-c', 'copy', at('join-a-v.mp4'));
  await ffmpeg('-f', 'lavfi', '-i', "aevalsrc='0.3*sin(2*PI*330*t)':s=48000:d=3.84", at('join-a.wav'));
  await ffmpeg('-i', at('join-a-v.mp4'), '-i', at('join-a.wav'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('join-a.mp4'));

  // File B is independently encoded via libx264 (different SPS/PPS, B-frames, GOP=12) + 48kHz AAC-LC.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=64x64:r=25:d=3.84',
    '-f', 'lavfi', '-i', "aevalsrc='0.3*sin(2*PI*550*t)':s=48000:d=3.84",
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-profile:v', 'high', '-g', '12', '-keyint_min', '12', '-sc_threshold', '0',
    '-bf', '2', '-b:v', '180k', '-c:a', 'aac', '-b:a', '128k', at('join-b.mp4'),
  );

  // Also build an incompatible 96x64 clip to verify clean fallback on mismatched dimensions.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=96x64:r=25:d=1.92',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '12', at('join-wide.mp4'),
  );

  const packetInfo = async (p) => {
    const { stdout } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0', '-show_data_hash', 'md5',
      '-show_packets', '-show_entries', 'packet=pts_time,flags,data_hash', '-of', 'json', p,
    ]);
    return JSON.parse(stdout).packets;
  };

  // Combo 1: File 1 (non-keyframe head+tail) -> File 2 (non-keyframe head+tail) -> File 1 (keyframe return) via public engine.join().
  const joinEdit = {
    parts: [
      { file: 1, startUs: 120_000, endUs: 1_320_000 }, // 1.20s from File A (non-keyframe head & tail)
      { file: 2, startUs: 160_000, endUs: 1_440_000 }, // 1.28s from File B (non-keyframe head & tail)
      { file: 1, startUs: 1_920_000, endUs: 3_120_000 }, // 1.20s from File A (keyframe-aligned return)
    ],
  };
  // Combo 2: Starts on file 2 + volume change on part 1 (smart-video copy with joined audio re-encode).
  const startSecondEdit = {
    parts: [
      { file: 2, startUs: 160_000, endUs: 1_440_000 },
      { file: 1, startUs: 120_000, endUs: 1_320_000, volume: 0.5 },
    ],
  };

  const res = await page.run(async ({ joinEdit, startSecondEdit }) => {
    const [mA, mB, mWide, mHevc] = await Promise.all(['join-a.mp4', 'join-b.mp4', 'join-wide.mp4', 'closed265.mp4'].map(load));
    const reel = engine.join({ 1: mA, 2: mB });
    const wideReel = engine.join({ 1: mA, 2: mWide });
    const hevcReel = engine.join({ 1: mA, 2: mHevc });
    try {
      const p = await reel.plan(joinEdit);
      const exp = await reel.export(joinEdit, { sink: 'memory' });
      const bytes = Array.from(new Uint8Array(await exp.file.arrayBuffer()));

      // Verify browser <video> plays and seeks across File 1 -> File 2 -> File 1 seams cleanly.
      const video = document.createElement('video');
      video.muted = true;
      video.src = URL.createObjectURL(exp.file);
      await new Promise((resolve, reject) => {
        video.onloadedmetadata = resolve;
        video.onerror = () => reject(new Error(video.error?.message || 'load error'));
      });
      const seekTo = (t) => new Promise((resolve, reject) => {
        video.onseeked = () => resolve(video.currentTime);
        video.onerror = () => reject(new Error(video.error?.message || `seek error at ${t}`));
        video.currentTime = t;
      });
      for (const t of [video.duration - 0.12, 1.24, 2.52, 0.08, 0]) await seekTo(t);
      const ended = new Promise((resolve) => {
        video.onended = () => resolve('ended');
        video.onerror = () => resolve(video.error?.message || 'play error');
      });
      await video.play().catch(() => {});
      const state = await ended;
      URL.revokeObjectURL(video.src);

      // Combo 2: start on file 2 with per-part volume change (video smart-copied, audio re-encoded via joined path).
      const p2 = await reel.plan(startSecondEdit);
      const exp2 = await reel.export(startSecondEdit, { sink: 'memory' });
      const bytes2 = Array.from(new Uint8Array(await exp2.file.arrayBuffer()));

      // Combo 3: incompatible pairs cleanly plan possible: false and export via full re-encode with zero error.
      const wideEdit = { parts: [{ file: 1, startUs: 120_000, endUs: 960_000 }, { file: 2, startUs: 0, endUs: 960_000 }] };
      const widePlan = await wideReel.plan(wideEdit);
      const wideExp = await wideReel.export(wideEdit, { sink: 'memory' });
      const hevcPlan = await hevcReel.plan({ parts: [{ file: 1, startUs: 0, endUs: 960_000 }, { file: 2, startUs: 0, endUs: 960_000 }] });
      const fitPlan = await reel.plan({ parts: [{ file: 1, startUs: 0, endUs: 960_000, fit: 'whole' }, { file: 2, startUs: 0, endUs: 960_000 }], aspect: 9 / 16 });
      const sameShapePlan = await reel.plan({ parts: [{ file: 1, startUs: 0, endUs: 960_000, fit: 'whole' }, { file: 2, startUs: 0, endUs: 960_000 }], aspect: 1 });
      const speedPlan = await reel.plan({ parts: [{ file: 1, startUs: 120_000, endUs: 960_000, speed: 2 }, { file: 2, startUs: 0, endUs: 960_000 }] });
      const speedAllPlan = await reel.plan({ parts: [{ file: 1, startUs: 120_000, endUs: 960_000, speed: 2 }, { file: 2, startUs: 0, endUs: 960_000, speed: 2 }] });
      const lookPlan = await reel.plan({ parts: [{ file: 1, startUs: 120_000, endUs: 960_000, look: 'mono' }, { file: 2, startUs: 0, endUs: 960_000 }] });
      const lookAllPlan = await reel.plan({ parts: [{ file: 1, startUs: 120_000, endUs: 960_000, look: 'mono' }, { file: 2, startUs: 0, endUs: 960_000, look: 'mono' }] });
      return {
        plan: p.copy, copied: exp.copied, fellBack: exp.fellBack, lengthUs: exp.lengthUs,
        bytes, state, duration: video.duration, frames: video.getVideoPlaybackQuality().totalVideoFrames,
        plan2: p2.copy, copied2: exp2.copied, fellBack2: exp2.fellBack, lengthUs2: exp2.lengthUs, bytes2,
        widePlan: widePlan.copy, wideCopied: wideExp.copied, wideFell: wideExp.fellBack,
        hevcPlan: hevcPlan.copy, fitPlan: fitPlan.copy, sameShape: sameShapePlan.copy.possible,
        speedPlan: speedPlan.copy, speedAllPlan: speedAllPlan.copy, lookPlan: lookPlan.copy, lookAllPlan: lookAllPlan.copy,
      };
    } finally {
      await Promise.all([reel, wideReel, hevcReel].map((r) => r.close()));
      await Promise.all([mA, mB, mWide, mHevc].map((m) => m.close()));
    }
  }, { joinEdit, startSecondEdit });

  assert.deepEqual([res.plan.possible, res.plan.smart, res.plan.bytes > 0], [true, true, true], JSON.stringify(res.plan));
  assert.deepEqual([res.copied, res.fellBack, res.lengthUs, res.state], [true, null, 3_680_000, 'ended']);
  assert.ok(Math.abs(res.duration - 3.68) < 0.08 && res.frames > 40, JSON.stringify({ duration: res.duration, frames: res.frames }));
  assert.deepEqual([res.plan2.possible, res.plan2.smart, res.copied2, res.fellBack2, res.lengthUs2], [true, true, true, null, 2_480_000]);
  assert.deepEqual(res.widePlan, { possible: false, because: 'changed', sound: 'encode' });
  assert.deepEqual([res.wideCopied, res.wideFell], [false, null]);
  assert.deepEqual(res.hevcPlan, { possible: false, because: 'changed', sound: 'encode' });
  assert.deepEqual(res.fitPlan, { possible: false, because: 'changed', sound: 'encode' });
  assert.equal(res.sameShape, true); // there are no bars then
  assert.deepEqual([res.speedPlan.possible, res.speedPlan.patch], [true, true]);
  assert.deepEqual(res.speedAllPlan, { possible: false, because: 'changed', sound: 'encode' });
  assert.deepEqual([res.lookPlan.possible, res.lookPlan.patch], [true, true]);
  assert.deepEqual(res.lookAllPlan, { possible: false, because: 'changed', sound: 'encode' });

  const outPath = at('joined-smart.mp4');
  await writeFile(outPath, Buffer.from(res.bytes));
  const [pktsA, pktsB, pktsOut] = await Promise.all([packetInfo(at('join-a.mp4')), packetInfo(at('join-b.mp4')), packetInfo(outPath)]);
  assert.equal(pktsOut.filter((p) => (p.flags || '').includes('D')).length, 0, 'zero hidden/discard packets in joined output');
  const pics = await pictures(outPath);
  assert.equal(pics.length, 92, `expected 92 frames (3.68s @ 25fps), got ${pics.length}`);

  // Confirm verbatim P/B packet copy from BOTH File A and File B!
  const hashesA = new Set(pktsA.filter((p) => !(p.flags || '').includes('K')).map((p) => p.data_hash));
  const hashesB = new Set(pktsB.filter((p) => !(p.flags || '').includes('K')).map((p) => p.data_hash));
  const fromA = pktsOut.filter((p) => !(p.flags || '').includes('K') && hashesA.has(p.data_hash)).length;
  const fromB = pktsOut.filter((p) => !(p.flags || '').includes('K') && hashesB.has(p.data_hash)).length;
  assert.ok(fromA >= 35, `expected >= 35 verbatim P/B packets from File A, got ${fromA}`);
  assert.ok(fromB >= 18, `expected >= 18 verbatim P/B packets from File B, got ${fromB}`);

  // Remux + strict decode check with zero errors across the File A <-> File B SPS/PPS switches.
  const remuxPath = at('joined-remux.mp4');
  const { stderr: rErr } = await ffmpeg('-i', outPath, '-c', 'copy', remuxPath);
  assert.equal(rErr.toString(), '');
  const { stderr: dErr } = await ffmpeg('-xerror', '-i', remuxPath, '-f', 'null', '-');
  assert.equal(dErr.toString(), '');

  // Combo 2 remux + strict decode check (file 2 first + volume re-encode).
  const out2Path = at('joined-smart-2.mp4');
  await writeFile(out2Path, Buffer.from(res.bytes2));
  assert.equal((await pictures(out2Path)).length, 62);
  const { stderr: d2Err } = await ffmpeg('-xerror', '-i', out2Path, '-f', 'null', '-');
  assert.equal(d2Err.toString(), '');
});

async function grey(path) {
  const { stdout } = await ffmpeg('-i', path, '-fps_mode', 'passthrough', '-pix_fmt', 'gray', '-f', 'rawvideo', '-');
  return (i) => stdout.subarray(i * 64 * 64, (i + 1) * 64 * 64);
}

async function twoEdits(name, { gop, bf, first, length, second, sound = false }) {
  // Make a video track with one edit, in milliseconds, with its index after the pictures.
  await makeNumberedH264(at('all.mp4'), { fileId: 1, frames: 200, fps: 25, gop, bf, width: 320, height: 192 });
  const audio = sound ? ['-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=4', '-c:a', 'aac'] : ['-an'];
  await ffmpeg('-i', at('all.mp4'), ...audio, '-c:v', 'copy', '-video_track_timescale', '1000', '-movie_timescale', '1000', at(name));
  await setEdits(name, [[length, first], [4000 - length, second]]);
}

const setEdits = async (name, edits) => writeFile(at(name), withEdits(await readFile(at(name)), edits));

async function videoTimes(name) {
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(await readFile(at(name)))), { audio: false });
  try {
    const times = [];
    for (let picture; (picture = reader.readVideo());) times.push(picture.ptsUs);
    return times;
  } finally {
    reader.close();
  }
}

test('a seek to zero leaves no picture of the preceding HEVC group waiting in the decoder', async () => {
  const ff = await engineInNode();
  for (const [name, count] of [['closed265', 11], ['open265', 47]]) {
    const reader = ff.openReader(new Film(new Uint8Array(await readFile(at(name + '-silent.mp4')))), { audio: false });
    try {
      // Stop one picture short of the end of a group. Its last picture
      // can still be waiting in the single-threaded decoder after a flush.
      for (let i = 0; i < count; i++) assert.equal(reader.readVideo().ptsUs, i * 40_000);
      reader.seekVideo(0);
      assert.equal(reader.readVideo().ptsUs, 0, name);
      assert.equal(reader.readVideo().ptsUs, 40_000, name);
    } finally {
      reader.close();
    }
  }
});

test('an open HEVC group can precede its references in the file', async () => {
  // Both groups belong to the same edit. Put the chunk before the
  // second key picture at the end of the file, leaving the times alone.
  const path = at('open265.mp4');
  const bytes = await readFile(path);
  const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pos,flags', '-of', 'json', path]);
  const key = JSON.parse(stdout).packets.filter((p) => p.flags.includes('K'))[1];
  const stco = bytes.indexOf('stco');
  const chunks = Array.from({ length: bytes.readUInt32BE(stco + 8) }, (_, i) => bytes.readUInt32BE(stco + 12 + 4 * i));
  const i = chunks.indexOf(Number(key.pos)) - 1;
  assert.ok(i >= 0);
  const data = bytes.subarray(chunks[i], chunks[i + 1]);
  const header = Buffer.from('0000mdat');
  header.writeUInt32BE(data.length + 8);
  bytes.writeUInt32BE(bytes.length + 8, stco + 12 + 4 * i);
  const name = 'out-of-order.mp4';
  await writeFile(at(name), Buffer.concat([bytes, header, data]));
  assert.deepEqual(await videoTimes(name), Array.from({ length: 48 }, (_, i) => i * 40_000));
});

test('a chunk out of file order within one of two HEVC edits keeps its references', async () => {
  // Move the index in front of both data sections before editing in place.
  // The packets, including the one at the end, are the same as in the test above.
  // exiftool -QuickTime:Title=example -o two-ranges.mp4 out-of-order.mp4
  // MP4Box -edits 1=re0/1000-920/1000,80/1000e920/1000-320/1000,80/1000 two-ranges.mp4
  const name = 'two-ranges.mp4';
  await writeFile(at(name), gunzipSync(Buffer.from([
    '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',
  ].join(''), 'base64')));
  // The packet of picture 7 is after the key picture 12 in the file. Forgetting
  // the references at 12 loses pictures 9..11, decoded after it but shown before.
  const out = await exported(name, {}, { copy: 'never' }, { decode: 'ffmpeg' });
  const frame = await grey(out.path);
  const original = await grey(at('open265-silent.mp4'));
  for (const i of [9, 10, 11]) {
    const got = frame(i);
    const distance = (ref) => got.reduce((sum, v, j) => sum + Math.abs(v - ref[j]), 0);
    assert.ok(distance(original(i)) < distance(original(8)), 'picture ' + i);
  }
  const times = await videoTimes(name);
  assert.deepEqual(times.slice(0, 23), Array.from({ length: 23 }, (_, i) => i * 40_000));
  assert.equal(times.length, 23 + 8);
});

test('an open HEVC group after an empty edit keeps its first pictures', async () => {
  // Play 0..3 and then 60..74 of a repeated sample. The gap makes both DTS
  // and file position advance from the last hidden key to the new group.
  const name = 'forward-hevc.mp4';
  await ffmpeg('-stream_loop', '1', '-i', at('open265-silent.mp4'), '-c', 'copy',
    '-video_track_timescale', '1000', '-movie_timescale', '1000', at(name));
  await setEdits(name, [[160, 0], [1000, null], [600, 2400]]);
  const out = await exported(name, {}, {}, { decode: 'ffmpeg' });
  const frame = await grey(out.path);
  const original = await grey(at('open265-silent.mp4'));
  // At 1.16 s picture 60 follows the gap. Check the next four pictures
  // before the next key picture.
  for (let i = 1; i <= 4; i++) {
    const got = frame(29 + i);
    const distance = (ref) => got.reduce((sum, v, j) => sum + Math.abs(v - ref[j]), 0);
    assert.ok(distance(original(12 + i)) < distance(original(12)), 'picture ' + (60 + i));
  }

  const { clock, edits, index } = await page.run(async (name) => {
    const { CLOCK } = await import('/src/engine.js');
    const media = await load(name);
    try {
      const index = media.times instanceof Blob ? Array.from(new Float64Array(await media.times.arrayBuffer())) : null;
      return { clock: CLOCK, edits: media.videoEdits, index };
    } finally {
      await media.close();
    }
  }, name);
  assert.equal(clock, 2);
  assert.deepEqual(edits, [
    { startUs: 0, previousFirstUs: 0, firstUs: 0, previousUntilUs: 1_280_000 },
    { startUs: 1_160_000, previousFirstUs: 1_280_000, firstUs: 1_160_000, previousUntilUs: null },
  ]);
  const times = await videoTimes(name);
  assert.deepEqual(index, times);
  assert.deepEqual(times, [0, 40_000, 80_000, 120_000, ...Array.from({ length: 15 }, (_, i) => 1_160_000 + i * 40_000)]);
});

test('an old cover lasts until a later MP4 range replaces the picture', async () => {
  // ffmpeg -f lavfi -i color=s=64x48:r=25:d=4 -c:v mpeg4 -g 12 -bf 3 -movie_timescale 1000 -video_track_timescale 1000 source.mp4
  // MP4Box -edits 1=re0/1000-800/1000,440/1000e800/1000-80/1000,520/1000e880/1000-80/1000,760/1000e960/1000-400/1000,40/1000 -out crossing.mp4 source.mp4
  const bytes = gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1XTWjUQBR+qd22/nbVKmIrxD/wYMturYqCVBHaCgq1Wm1FdOPObHcxMSFJ159LwYsnoT9W+yPiwUO9iWL1pgd/TuJFTx7sRfSm',
    'FUTBQ32TZNnkpZrdg3hx2JeZl/dm5n3zvXlhAaAhY180cpauAVSA6FGaNaMlCQA1GZNzgKpZTdfzqKtaPssg0BZ8Aoh1ggTiV2xS0Ivqe+GPrQL3',
    'bLBN5SyOT9pnnT0XCMPHntqJ4mq4L/x5n3n3FY+Eo3ZwZlviDVct23OpxK1knPjYm4t7VNT4xj/csTSIjy3uOGZoLKfgQNbYfOdTe7v7maM0Zplq',
    'Fiz5HON+z2Oo6x3KOaZy4ROr13LnMjioy2vOon4om5hra2Amz/igLuk3VdkdV76z7DMqjt9btsV8Pq+R3PxvjkscTgI6xNEUPFYeVPLpHcmm5K6m',
    'ZCIpawbvawnMWDM3h89ubjHLAdwuDrFVXu4oS/Gwa9/E8Lile7P4eHh3pburJNe8uVoDryoqq+rirajfD+xTJWEOQNxQLMMLU0jdGdt0efIWFttb',
    'tsNhAQ5zeAFpKl18v82zbfH624V8+q//E/2Ce8ed1oLpWeBpoWdfhLIaZQNKE8pulDaULpRTgkecky7WCjf1vX6he4edinQH/S75UpV5a8UjRPis',
    '8Ml//7/nj/yn9SL/1evws7Mdh5sxDVYBLI6hfEN6PwAsfQuw7Dn6Kf3MFvW2V+NOL9p6f23FemwqhqH669TWnFvkN921dd2pnYoz2amBWHwyWHx2',
    'Yu3BYlH9VUMjmh5AvBq76Xjq8OU9j2an3794N1Cv/cSMHgrqT4kuTXcZGz+j3y203RL64Ax7gl+QPoBUn9CHUkQn9qOp4PxhYh8h80eC9kLkq8uP',
    '/NoMw75TH8ClxEOaHk2F3oR8egje6yTeGyTeG8R+guAdI/ZxMn98frwN5eOdCGGZDOGdDPlkfyz/7o93KtF82h/flEH0e0H9yAzhl+CL4BvxtovX',
    'q2bK5zeErhTGj38h/JJ4o/juJXjHiD2C7wLe+vLxToSwlMJ49nGQ35sk3ii+j5B8pvc7gm/Ee8Xht/x8HgmhK4Xx4+T+jpJ4o/juJXjp/Y7gu4C3',
    'vny84yEspTCevRDkd5LEG8V3F8nnqHo+HMrnl+J1Xfn5PBJCVwrjx8j9HSXxRvHdQ/BG1fOx+fGuLR/veAhLKYyfJPk8SeIN8g27xV/dA5Z+iONf',
    'Obktp3K509RZf5oz+XzOzsrtnfv2y807mhI7G02eN7nKFYvDL6kl/15BDwAA',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false, video: false });
  try {
    // Range 3 ends at 840 ms on the old clock. The picture at 880 ms
    // already went by in range 2. Range 4 starts at 920 ms, replacing
    // range 3 but tying range 2, whose cover lasts to 960 ms.
    assert.deepEqual(reader.videoEdits(0), [
      { startUs: 0, previousFirstUs: 0, firstUs: 0, previousUntilUs: 880_000 },
      { startUs: 800_000, previousFirstUs: 880_000, firstUs: 800_000, previousUntilUs: 960_000 },
      { startUs: 880_000, previousFirstUs: 800_000, firstUs: 880_000, previousUntilUs: 920_000 },
      { startUs: 960_000, previousFirstUs: 920_000, firstUs: 960_000, previousUntilUs: null },
    ]);
  } finally {
    reader.close();
  }
});

test('seeking near the next MP4 key reads from the current group', async () => {
  // ffmpeg -f lavfi -i color=s=64x48:r=25:d=7 -c:v mpeg4 -g 20 -bf 3 -movie_timescale 1000 -video_track_timescale 1000 key20.mp4
  // MP4Box -edits 1=re0/1000-1920/1000,270/1000e1920/1000-2400/1000,510/1000 -out edits.mp4 key20.mp4
  const bytes = gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1YTWgTQRSexJ+2amvSVhQVWVGkBy1JWyoWREWwFfyp1tZWC2abmTShu+6yu40/F8WLIIjW1v5YKaKXelIUozcVRE+iBw9CDwYU',
    '9KbiQUH8ebO7IbtvtWsQCmKWzs+b7715M+9nXighZHnCOKamdEUmJEj4CK1OVhuihJDShMYYIWU7ZUVJAy3J6SQlrm/WO0JCWRIg/C//BdxcmN5M',
    'pv2CoPqooYl9MO82+kydszjwtrNez+8Gesn0en6pl3cRk4wwavD9apikG3ndJSdBsMKSLYvB/Ls1L3kj05QIE0Gmv7LDss72RyaxLkklLYekU5Q5',
    'OTuAVlrEw1RinKfknJw6nIBJdVo2N3UeeTW1sOVUYwnHlRb0a5JgzUt260aPBPNXuqFTB88zcGL6N2bhRoiQFhhbchxVO8R0vDFaG91QG41EBVll',
    'vQ0uiSU/fkDfznSqmxduhm72JiFsEuVg1IrEHDBr4OZH6O5cr7K0BoTSF2dLydPg7LnVoU1A33LpmRsIckeqoq7ax+StusfQLH/YG3P1umH6Kned',
    'G9xv4K6X8fx6l43V2OOVXNwU6SL9D9CtjlRtgHTOxXWZvV4JbQ20Jmi7oPXw5wXaGWgTPO5BJp5/x6ynwh4X8rfGmgefA99xR2rfsPcM/WVrss+Y',
    'a8X9ivvNxH47dCOu2LEMcV52jJB5kAfz2yD8oQ6VQ46VQ1WquA3wNRABLAxY5RZCqgCr+gQlB7BFgBGxnxq8xnfJzBz5t9JZz+E3gCaqquSsjWtT',
    '1g+I1dcNRTHrtWgKm8kMBS8BBW891Lt6ONBVGUCAbpMQ5GMgE4rtObXx7sfMq8dTJ5bJX+FVGHDTDxAdyOxVV70HPkj5BxOcPp+l9+H16CUk1svp',
    'gRiiEb4v5pa/gPBBJD+I8A6kfwjhF5H8RYR3Iv3DCB9B8iNuPGe5pYVbbjRLYWxVTsBWvAtkxmKeFQ9PN7rvJXTecXTecYQnP4Q/O+UnI3WHnPik',
    'iuibbrrtA/IX0ufnv/Ys8hfCffwH9m7my4uzBdt72GPdYY91Rzw8Xei+o+i8o+i8Ywg/iO57CeF+/kvec/vrMsL9/NeG4hvnn4//wN6n+fKiwuN7',
    '0GPdIY91hzw8+1F843wdRufF+dqF7ovy1dd/B5H+MYT7+S+puv2F88/Hf2DvJ3y5svD4HvBYd8Bj3Qsenn0ovv3eW5yvHSi+/d5b7L9OpN/nvfX4',
    '7wDSj/PPx385e9dEah6umPoypbyW75/NfPsTe497bDnusfdlD89/Xy/DxXo5o/UyXKyXM1ovw8V6WUi97Eb63flHmvi/fbfryk5GU6KwLSUxoVVT',
    'aH+cUeFIykgKza1btgp1jbWR9es0ltaYxESdkZ9Ru9TGTRYAAA==',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false });
  try {
    // A search on decoding times alone lands one group too late and
    // retries from the previous edit, reading 40 pictures instead of 6.
    reader.seekVideo(2_130_000);
    assert.deepEqual(Array.from({ length: 6 }, () => reader.readVideo().ptsUs),
      [1_930_000, 1_970_000, 2_010_000, 2_050_000, 2_090_000, 2_130_000]);
  } finally {
    reader.close();
  }
});

test('an MP4 probe can find the first sound packet on only one clock', async () => {
  // ffmpeg -f lavfi -i color=s=48x32:r=10:d=10 -f lavfi -i anullsrc=r=8000:cl=mono:d=12 \
  //   -vf 'setpts=PTS+14*gte(N\,68)' -fps_mode vfr -c:v mpeg4 -g 150 -bf 0 -c:a aac -use_editlist 0 \
  //   -movie_timescale 1000 -video_track_timescale 1000 slow68-1400.mp4
  // MP4Box -edits 1=re0-1600/1000e1600/1000-1780/1000,6850/1000e3380/1000-480/1000,0/1000 -out edits.mp4 slow68-1400.mp4
  const bytes = gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1YXWgcVRQ+sz+pJLuTidlgKNFObR6ktGk2Da1/1NVCG4uVNk1iKlo7ydxN1s5klrmTFS2IqEgqVPrkgy+CFqEiUpXmoT40lOKj',
    'Dz74JGmprfqkIOKb6Hdn7jp3p7v5eSlFe8nHPffcc+49e/7uECLqKwevVivcc4lSJGZgyK0OF4nonrLPGFH7Ztfzalg7bm3WpoaR/oVox3HSSPzF',
    'Q2uUSq5LtOJIE2WfCHzrBOgXghPhnWmx8fPkzrfi0zoLt2iu5d5BwAyXjzM74JiHmcOD+O620t8YkW7bH0QbL0e0di0+M/Oha1cscZJrN/PJtrPj',
    'V8LF9lnb8es7tYrNVMkJrL0Ra852mJDJHHArc2UQhZobHqqa329He322z8rKz8vN+44Z0Zl2Hkw5oJd5wG1F5lsEtNbCRcIhJo1gHqlLdD9j1aZ3',
    'FQeKjwwUB4umW2Uzww0avXAP0RjjNg9/8D5h/B6zK1zk4eX0ZHYHDjov8uLCqe7oVs2kK6cXaFx7O1PYi+WXDde0aSnIGFWLV6WVAoWpwI9CI88F',
    '9TAPwrCJkZVyN4CnAOm17A+YN8XrcBTgFa54QeAz8KYlLy95aTmnlPMFLyPpjCKTVfgdCj+n8LsUfrdy933yDkH3KvL3K/IPxLR2Fra+pkRB/LZ+',
    'eddd3BlY4MG0J+OD2LUfBD4BfkV6bAWeB94HvoO4DhwA3gEuA78jBQeAlwHo5K8T6ThDfxZ4HYCe/jnwDbCM9ofc6dwDICc6FwHoG9A3jiGV8iu0',
    'z1RkHtq20ii1dbft9LnWLXBTibST1KwFcm9+TpU8grUdt8D0mGyBBncbDl1D+0v3yvbnJ9rfFNqfdctP0siQpoqx9d9m1idKsVDqCdlfvwHBbDbb',
    'szBxk6IWFbckuStcoLQkIXMsqubQKjE/pLSZVKLNmDFPO5Mo8ZeAHtka7uL244xSzohT+ykAZdmBsuxAWXa8C6Acc4hfDqWYQ+xyKMXcTyjfBwHk',
    'Qf4D4HuU7L0Anigdaa5DT/8IuAigFeh/onyHAJRG56cA9A3oG6PAm8B7AM6hjXymaouk8T3HqedN+Bj38akZ8XDWdzSZPWK25u1A5P9RlwX1Otis',
    'FiUK2beqVUctzG2V6KOo/1zgeWHhWaFyWEB4uct4uXfj4d6Jj6QXXWxi6ysyNmBaNJY+zpz0fnQvnV78i+iLLcpCWzx8bf8lMB8T9OhSRC+nqOFj',
    'gFKDJV3rNTcICMEjitLYUkyPK/wJhf+c5NfPqJ8zqcgcVXRnj2+5WqcPt9AdVXSb2ZOUX8021Z6k7mq2qfYkddfjq6RuM9ta2ZPUbWbbneCr9cZR',
    'tSepu5ptqj1J3dXiqNqT1P2v5HxSPjjf9dtKOdzKD63uXUu8bqd//m+5tN6eoMo3A96aR8V/IZ7m3kGGz01zX8Vh5iHfs+enmW2+Uglmzf2Hntxr',
    'Du0aGNy93Wc1nznM4oz+ASERBDTcEAAA',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false });
  try {
    // On the old clock the long hidden run exhausted the probe before
    // it saw sound. Its zero was the end of the empty 1.6 s edit.
    const edits = reader.videoEdits(0);
    assert.deepEqual(edits, [
      { startUs: 1_600_000, previousFirstUs: 0, firstUs: 3_078_000, previousUntilUs: 1_780_000 },
      { startUs: 3_380_000, previousFirstUs: 1_780_000, firstUs: 3_380_000, previousUntilUs: null },
    ]);
    assert.equal(reader.readVideo().ptsUs, 3_078_000);
  } finally {
    reader.close();
  }
});

test('a hidden key picture in a short first edit cannot prolong a cover', async () => {
  // The first 6 ms fall between pictures. The next edit starts with a
  // picture at 6 ms, earlier than the hidden key of that first edit.
  // ffmpeg -f lavfi -i color=s=64x48:r=25:d=4 -c:v mpeg4 -g 4 -bf 3 -threads 1 \
  //   -movie_timescale 1000 -video_track_timescale 1000 black.mp4
  // MP4Box -edits 1=re0/1000-6/1000,1631/1000e6/1000-800/1000,40/1000e806/1000-840/1000,421/1000 -out short.mp4 black.mp4
  const bytes = gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+2XS2jUQBjHZ/u2aq12bWtb2igiq2jZraVF8S20KlZUrKj4Sndm7WLShCRdq5eCCJ4EbdXW1oOgQnsrPupRFNGTePHWg4oHvQoe',
    'BB/1m0m+fU2VuXkx7D/zfZnJbzb5z3zLEkIaEt55O+laJiEFhLegFtNujRFCyhIOY4SUrjYtKwW5YaZ6Kck5Cj8TUtJHQoR/Mkcod1R+vo389SgA',
    '5iHP0c9CfNw7K+Ys5B2fjnQlMzSYl/x9njnn5aeoSDcx6rnQtjLD9fCBOBg+p/x7CzU4RYJ4FwDv+3HxI5MmdQg0k871Thbd6X4hknW91HCwJ5Wk',
    'LHvkYcitXXofNRgfU3zKTPYlIAinTAHN/vorqd/XQB2WyHq8Bf2OoflxcZPr9RgQv3M9l2aNeQOGpv7wivgLiRJ4NCExomqvnoq3xZpjG5pj0Zhm',
    '2uxMa84dtbOzcO5mLnXFA3fCqWirtlgkC+EFV3wthlccmvoCp8eTVf6sIa3s7ZUy8rqgqCRcuxXyBznzlITAd1Jp664dfE2ucI/n+N4EYD696wnf',
    '8HGo8IiEJuKZ6+uDvkjQ3sE19D//J/mAv6/FMQDLE32qC/oL/H1HykEVoCWg6qC/EbQCtAq0BtQMagG1gTaCtoB2gDpAe0D7QAf59gIdA50E9fC1',
    'APPGMzXG3z5BO48vYT8O3YNxF7KWOw0qRjQYh/qf/7u81fXiVuAP5KXd8HN1AkJYC+VNhMyHy/M/gL3PCVl4F5bUJbig91OP1+yjJhMtP5Zn12eo',
    '6Y5u20Z2rVub9H8cVk56liXqry5uFnUUClgCClg71C8oOKUXTeiEroekshSa6crTBy5ufvJl+t3LmcF684c5V/g9a/wSxfHTV9/TWRFcO41BcAVR',
    'YVXUEKKGETWch6pWRV1H1A1E3chD1aqibiJqBFEjeag6VdQoom4h6lYeqkEVNYaocUSNZ1CdPF/8XtVBJEhWIqpKFTWEKMlKRC1VRV1HlGQlompU',
    'UTcRJVmJqGWqqFFESVYiql4VNYYoyUpERaYizxpnvs1YH82nV6Z/tc0V/uQDbyNqItoyKK5M2H4AqMvCQdV1hZtXthJRS1VRuHllKxFVo4rCzStb',
    'iahlqijcvLKViKpXReHmla1EVMRWdBA3r2wloF6Jgqy6rqQ6nLYSUWFVlFSH01YiqloVJdXhtJWIqlVFSXU4bSWi6lRRUh1OW4ko5YKcX4fJRv6X',
    'dbdrdTH4e6Z1JA2m7Xcs2h9nVDuX9Hq1zv3bd2otbc3R9nUOSznMYLrLyG8hobUOCQ8AAA==',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false, video: false });
  try {
    const times = reader.pictureTimes(0);
    assert.equal(times[0], 6_000);
    assert.equal(reader.firstAt(0), times[0]);
    assert.deepEqual(reader.stayAt(0, 0), { fromUs: 0, untilUs: 46_000 });
    assert.deepEqual(reader.nextTo(0, 100_000), { before: 86_000, after: 126_000 });
  } finally {
    reader.close();
  }

  const name = 'hidden-first.mp4';
  await writeFile(at(name), bytes);
  const out = await exported(name, {
    covers: [{ startUs: 0, endUs: 100_000, x: 0, y: 0, width: 1, height: 1, look: 'plain', colour: '#ffffff' }],
  });
  const { stdout } = await ffmpeg('-i', out.path, '-vf', 'scale=1:1,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
  assert.ok(stdout[2] > 225 && stdout[3] < 32, 'the first picture past 100 ms should be black again');
});

test('uneven picture intervals keep the export rate across MP4 edits', async () => {
  // ffmpeg -filter_threads 1 -f lavfi -i color=s=64x48:r=24 \
  //   -vf 'geq=lum=16+2*N:cb=128:cr=128,settb=1/1200,setpts=PTS+24*floor(N/6)+1200*gte(N\,37)+600*gte(N\,60)' \
  //   -frames:v 96 -fps_mode vfr -c:v mpeg4 -enc_time_base 1/1200 -g 12 -bf 0 \
  //   -movie_timescale 1200 -video_track_timescale 1200 r24-jumps.mp4
  // MP4Box -edits 1=re0/1200-149/1200,1/1200e149/1200-1800/1200,662/1200 -out edits.mp4 r24-jumps.mp4
  const bytes = gunzipSync(Buffer.from([
    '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',
    'oObX3CFN/APH1HZzjRwAAA==',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false, video: false });
  try {
    // Moving the second range changes the guess from 48 to 11520/691.
    // Only 20 of the 26 pictures would survive an export at that rate.
    const { fpsNum, fpsDen } = reader.info().streams[0];
    assert.deepEqual([fpsNum, fpsDen], [48, 1]);
    assert.deepEqual(reader.videoEdits(0).map(e => e.firstUs), [40_833, 154_167]);
  } finally {
    reader.close();
  }
});

test('the first visible key picture of adjacent MP4 edits can fill a cut', async () => {
  // ffmpeg -f lavfi -i 'color=s=64x48:r=2:d=5,geq=lum=16+20*N:cb=128:cr=128' \
  //   -c:v libx264 -preset veryfast -g 1 -bf 0 -threads 1 \
  //   -movie_timescale 1000 -video_track_timescale 1000 tiny.mp4
  // MP4Box -edits 1=re0/1000-1975/1000,1025/1000e1975/1000-1500/1000,3000/1000 -out adjacent.mp4 tiny.mp4
  const name = 'adjacent.mp4';
  await writeFile(at(name), gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/31VXWgcVRS+m03SkAgGGtEHlWutpYVkM7MbtsnG0fw0NoLBgLS1oK53Z+5khp2/3Hv3r6itUiRvPtSfB6UvfZCCPqmkeZCqBATz',
    'oChCAkpSqa1SbbEEjUo7nju7yW5i0mHPvefe853vnDnn7C5CCJuiEtjcdxFqQnIHSZKirrpBn4oQajMZpQjFuev7RTg7btEy0KYn/gtCHa+jGJKf',
    '+hPbjNp6HkJ3fJrgc1Ywkgf9OZGPYsal4eqzh96ss0FcdOc428aVixIdFWoIDvt+6nBRj71rFqHmWNU3/jXEuVDVm9pdwyagYNfYrg67Z47MR4ce',
    'y3DYuqVoG7QReRTO/jjxDIdKTOwT1/ZMULqKbkTamPJeo2q732DUbHiluwrMwVU9VuAi54A+xwU3GjDnZSN3KIssgoLGYR9fR9zzFODTakIdSKiK',
    'ih07V06m+xo87gtDWHsBNRozOtvDS6hrCvYPLrzx4h7Znia5tLXFULN1/e6FW2tr0qkzIDyoJSClKydYrdKtB9aJuYi6sJ5oO2yrsivwQnq9Kxsc',
    'NcyG/ijgTjQkCrYmORn7tsgjNWm86+dC9+t+8XPVvFqfBimAvAvyOcgVmIoOECjormOAJQVDyEk47tJol89DjV2HSWEkCJzGmnfb1THbe174ftRV',
    'EjlH3YHym1D+g1D9FCTykwtGeJHnW1vC8PgPY79+emVpfPbt7kW89PD1G7I1uAfrPqNYBZWlVKUfp1SqDpgDYBhPAKB3YnLscE8fHj46CkiD6mAY',
    '9YOKQ02Bk4qS6kkqyRRcWkIEmd7eUqmUkMPqO8RL+GyqV0ZJWMJ1AOMHwvY9nsE6yRFdUzEMJKwGzTm+ntfUjJJRMPGIU+FUU8qpjFJW1RR2qWbR',
    'MuaFHGhJHPAKOMGaZYamJhRwggW7dpkaWckIOs0y4k1RTU1j3WK+S7LgqmLBqOPYHBD95X5DF3ClT7twNCgxTvge0KvdqopNwkU24Hk7kIgqwXSQ',
    '9U2TUwFwYTFw4GB0fD9PLDhk63fcsXVav1Cwx6IQuu0SIdOwPUGZQwAE9zmnwEglq/tuQCS3DhWCny3bAwoAMiIxJiMulVQlak9ZIgAtTytgBraq',
    'koVfABlbpx7VC0LrU3DkLSvCKLfAg+mazkzswteHUhmJmVoylVDwtAyuKYk0qIHkiXZS1tIDoHBBA60P2wHUFPoHJQduMg3tksVHp+TU0pnTzRcv',
    'hy0rt1cHs6WPbv/75Sv2WyOFpdaPv/uj82Zu/ncA7aEzr8VO/hZ+cSRc/PPQg4+Hyy/NXauw+e9X0ge+emxucPWBtSrqdEtYQ418G4Yv37z64c8L',
    'u4+dWnx//z+Xb3xTurSVa+izbVArW7kGz4S3/lo4O/tO98QL8dx7566duTi8/Go1+TrXvuX/p/V37Q03qDqmT24L2pTVwI/3bh9vU1ZDz4ztmHud',
    'a4TugMrIP9cnuT9B4U8FP2E7FE8y3yjAaOGSLSx8eHJ4FCfTCeVgD6NFGH9KOEX/AdMoVVO3BwAA',
  ].join(''), 'base64')));
  const packets = async (path, ...options) => {
    const { stdout } = await run('ffprobe', [
      '-v', 'error', ...options, '-show_packets', '-show_data_hash', 'md5',
      '-show_entries', 'packet=pts_time,data_hash', '-of', 'json', path,
    ]);
    return JSON.parse(stdout).packets;
  };
  // The edit begins 25 ms past picture 2. Picture 3 comes at 475 ms
  // but fills the screen from the start until picture 4 at 975 ms.
  const source = await packets(at(name), '-ignore_editlist', '1');
  assert.equal(new Set(source.map(p => p.data_hash)).size, 10);
  const five = [0, 975, 1475, 1975, 2475];
  for (const [parts, times] of [
    [[[0, 2_800_000]], five],
    [[[0, 100_000]], [0]],
    [[[42_000, 600_000]], [0]],
    [[[0, 2_850_000], [0, 100_000]], [...five, 2850]],
  ]) {
    const out = await exported(name, edit(parts));
    assert.deepEqual([out.plan.copy.possible, out.copied, out.fellBack], [true, true, null]);
    const copied = await packets(out.path);
    assert.deepEqual(copied.map(p => p.data_hash), times.map((_, i) => source[3 + i % five.length].data_hash));
    assert.deepEqual(copied.map(p => Math.round(Number(p.pts_time) * 1000)), times);
    assert.equal(out.lengthUs, parts.reduce((sum, [start, end]) => sum + end - start, 0));
  }
});

test('a cut keeps the last picture with a negative composition offset', async () => {
  // ffmpeg -f lavfi -i 'color=s=64x48:r=4:d=3,geq=lum=20+18*N:cb=128:cr=128' -c:v libx264 -threads 1 \
  //   -preset ultrafast -g 1 -bf 0 -video_track_timescale 1000 grey.mp4
  // seq 0 11 | awk 'BEGIN { print "#timescale=1000" } { print 250*$1, 250*($1-1) }' > times.txt
  // MP4Box -add grey.mp4:times=times.txt:negctts -new timed.mp4
  // MP4Box -new -add timed.mp4:noedit:negctts earlier.mp4
  // The second pass folds the twelve equal offsets into one entry in ctts.
  const name = 'earlier.mp4';
  await writeFile(at(name), gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/31UzW8bRRSfJSRtadXw0ZYcOIzERwKqN7u25TqWVqKEEBcRNUhthVDAGs/Melee3dnMjO24pwjl0L8AOAQJiQNXbuWCxIED4cC1',
    'VOoBhFTgAudywLxZJ/IGnK73zbz3m9+8r5k1QmghNMMs1jJBCDl2BqkiNPNyImUfMJH0IwYz+u299z+xAmu/I3T2a+Qg+06eY8b/7dfRY58nQC7G',
    'kmlrPH0KXR+NRv+MAN83inQB2zLdPJGZo2QmISAZ9PjgU5Oxg5fHricsJqDghI2LncQYF3vzuxwqRUyoo/V+zHjR5y2wZZOkTHDLcX5N4jQE5UI/',
    'yZ0WU3iJjddeYIqHhRTP9ZTAY935Qpu2AP2uNpoVOF+SPvVPKNMW5aEmzM0jxsV3gF/zXX/F9T0fi7i9U65VCzsWRiNbGrBWnTe+fWr0C7rUgfnB',
    '+lfP2G47djg9/+ziroOejH6c/96eT0Z0dhjeyoW2UQb6COk+D+mfWbJutTG6WBrI3xangDsFHA56zvaeatE5yukQQ4XzXYI20MJlcQrzXEF/E3i3',
    'C+WdG+eFFqbIcyfgEIvKw/3ge2YNodkDkEdgvgpyA2QP8EHCiK373bnZ0Wjjwdof3zy837z78eWf8P0X//zL9hmXMJWKYx9UVfG9Oq743F8JV2Ch',
    '6QJheWNzbb1UxVdvrQKTcQoLqzIbCh4aXPa8SqnslSsARsZkjeXlwWDg2psnBUldqTrLNoobmUQAR2YmlqluYErahAYehtsV+JjxtpC0G3gN+GGS',
    'EjHU3Fo44QHcfKx7bdA8nOkh0GFsKRb4rgcUGHAS73DWsr7sjpYiaYcHfg3TSMmEtGCrj43iQsQaGPWdOqMGFLqdwMg4YbdlyoOyf9n3cUi0aWW6',
    'G2ew6dDBdtaSYai53WQiBRs0LAopuyQCozXBtIgpnwAeTlUegsYJMTaNODVcCQIkwNuip8iwRWWSkTwh6A38m8QpuACiIpYTKpJw62rA405kMtC6',
    'fAjL4G2stOBDtrEpTzntWUf5ZtsQxXVk20wDqkKcwGfAbR/BCMoV18PbNnbguTVQM+smn8lOUFsBRRueBVUcZ9BSODjoeBWOZzvw0K69nPzOXuOV',
    'JXT60cHBwb0PevD+bL81fucj523Az2/9F9+bXfr0c1S9vri4mMP3dov8sz9M5792ajr/TP0Yfz7n7+/vf5ZTPzxOvTbd9exJqUznVzem889vHeM3',
    'oO/8mpYb3F7et2LB8aaSrAenjgexifD65tVVXK653pWS4n24mZxojv4FHi5IxO4GAAA=',
  ].join(''), 'base64')));

  // The fifth and sixth pictures are shown at 1 and 1.25 s. The sixth
  // has a decoding time of 1.5 s, right at the excluded end of the cut.
  const part = edit([[500_000, 1_500_000]]);
  const out = await exported(name, part);
  assert.deepEqual([out.copied, out.fellBack], [true, null]);
  const source = await packetHashes(at(name), '0:v:0');
  assert.deepEqual(await packetHashes(out.path, '0:v:0'), source.slice(2, 6));

  const encoded = await exported(name, part, { copy: 'never' }, { decode: 'ffmpeg' });
  const { stdout } = await ffmpeg('-i', encoded.path, '-vf', 'extractplanes=y', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
  assert.ok(Math.abs(stdout.at(-1) - 110) < 6); // picture six has luma 110, picture five has 92
});

test('a key picture with earlier visible HEVC pictures cannot fill the start', async () => {
  // ffmpeg -f lavfi -i color=s=64x48:r=25:d=2.2 -c:v libx265 -preset veryfast -g 12 -bf 3 -threads 1 \
  //   -x265-params pools=1:frame-threads=1:open-gop=1:b-adapt=0:scenecut=0:info=0 \
  //   -tag:v hvc1 -movie_timescale 1000 -video_track_timescale 1000 open.mp4
  // The key picture at 560 ms is decoded before the ones at 480 and 520 ms.
  // MP4Box -edits 1=re0/1000-1060/1000,460/1000 -out leading.mp4 open.mp4
  await writeFile(at('leading.mp4'), gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1WX0gcRxifuVN7Gq3X9Cr3YMKmnGJKlDtblZRSLiqJYgrSYKxQyO3d7nGLu+6xu15tSNKIIcTggwSFvMVICAQKJoG8tC9WJPiQ',
    'h1wJ9DX3z+QhhPRBMBi5fDO7d7c7tdLHFrrctzPfn/lmfvP79uMQQs1x48ekpKsKQi5ERpBOJflFCCHkiWuiiFDNVUVVU6DLSiohIMfjfolQVQBh',
    'RH6VBzujWD2M9n1cCFU/MDR+HObfG+N0TzdxvPjua6mSDfZF+++z577kFaRqQBQMHcZmUdaNygqSFz8x11YfVQSJhwmnCHth96yOrFOlPSHIWsmT',
    'kgTRHnkWdHWAnxBkkcRUPVOkiThMfCmFJrUfMyCYvmZBE+M2GPWTmsxZB1zQjagM01rd0AVbzNtEKhb6m6sgwINoAMaBUsQnp/lUrDvUETreEQqG',
    'OFmKTnV2d9lW+ItFeE9C1j6MIzCdp+bDb9C73e1thBrdS7CPP4zrcbFIAtwkwk1+hxcXam+D82gvxoxniZtpGhubOL2CEx5ioK+N8DJE1/Tj3/Sn',
    's7BHXVwSZYrBm+T1pAWIiC9qaBZbDcnSQXWDMlkC3gPSBtONWMXeY/mGrXGD0Utr2/73/yv8UzY9AIVe4rHasteBNIF8CtJB4iAmVukg5kdjjWTN',
    'B9b8DcSdtxU5qQsfqTOQRmskchDkI5v4Gf2/Eg93F1Mrd1fzEK7iCnSuMwjVwt3V/gn2Pl0w6LfEeb1+PxHOGv/RnByFnxQM0ijHFJGO5Dlib4rQ',
    'SDU+mZTtLemYZHbewD1DVWnT4+liWg/QneLQnXqgOX0OLeIXBZwEWxteOXT5dctocfvWT+e65PuEZxd+emQwU8+9enuBxBxw4ef9i1Pc4NxXl2kZ',
    '4OeB3UuzrpvXL5X0+KPd3mqvqX8Iy8M3Ri72B7m8maABEqy1jJwbnj5mpmiAJXe3/vg9UMeZa4gh2z665fGFTYPvM/xzcMwz+5h7Hfi4uOPqmtv5',
    'tZkEHsSZ3pZvR5+VTtPgxZlWmipipQJDlKZatc4H55kmcPJlOJl1gDNUhpO5Q+BcK8PJbDJwllg42V4GTtZ5BjA4zkDgRAicyF/gZNconKEynKzz',
    'ZsDguBkCJ+NkJ9fvgJNj2MlRdoJlOGlkwnlVhpNj2cmx7OSyLJz5vdnJs+zkWxk4eZad9AknnPy6o9jyd5xw8gw76QjLToFlp9DKwClE2WJb3Zud',
    'whoDp3CXKbYCy076trPYNp3sbDLsbDLfTvr+4siWd3Vm3oIDEcv2C/uS/I8c1NVvRPgvxZ2UZJEb1lRhMiYK3A+SkeBODZ/o4zq7O4I97ZqY0kRZ',
    '5HURvQdFzjP+ngoAAA==',
  ].join(''), 'base64')));
  assert.equal((await plan('leading.mp4')).because, 'hidden');
  // MP4Box -edits 1=re0/1000-580/1000,460/1000e580/1000-480/1000,1040/1000 -out leading-two.mp4 open.mp4
  await writeFile(at('leading-two.mp4'), gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1WTWgTWxS+N2lrWluNGiWLPhklLVVsSapteSIS26AtKhSh1oLQTDITMjjTCTPTWOX5h5vXh4siFt7OKiIIgm7c+FBqKdKFCyOC',
    '2+avuhBxU6hoiefemSQz1youn+CQM/ecc8/9+c535hCEUHPCOJeSdFVByIXICNKppPaFEEKehCaKCNVdV1Q1DbaspJMCcjzudwjVBBBG5Fd9sDOK',
    'tcPoh48LodonhsafAf20cYae6SYTb08dlKq7wbnox+eseS55BakZFAVDh7FNlHWjerYrAgtfmGvxIpzjNfXaXYog8aBwirBWHjyzQ/PUaE8Kslae',
    'SUuCaI88Cbbaz48Jskhial4r0lgCFF9aoZvarxwQzLlmQRMTNkiN45rMmXrNDd2IyaDW64Yu2GI+JdPx0HfSQpIQRP0w9pcjth7j0/HuUEfoz45Q',
    'MMTJUmyis7vLtsJfKsF7HHbtwzgK6hR1b/+IvqyurCC00T0D5/jDuBGXSiTATSLc5Ld9+kb9LZjc1YsxMzPDXd02MjJ27AFOeoiDvhbCtyG6LoKf',
    '6S8n4YyGhCTKFIM3xespCxARX8zQLOaaUuWL6gZltQy8hzAM6kK86u+x5gatcYGxy2vbfs//L+YnbHYACr3MY63lbwDZBrITpIPEQUy8+kWbH401',
    'kjXrLP0jxJ23FTmpCx+pM5CN1khkM8gmm/gZ+1eJh9zF1Wru6p5CKuBb9IwiVA95q18Ff58uGPRb4rxev58IZ40/pZOr8OOCQRrliCLSkTw77E0R',
    'GqnGp1KyvSXtkcwuHLhnqCptejxdTOsBulMCulMPNKe90CIeKzBJsLXhB39c/tAyXFq5eWm0S35IeHbhlzsGso3c+09/kZj1LrwYmZ7gBq4duEzL',
    'AC8GVi9Ouv7952LZTjxa7a31mvYGWB6+PnQhEuQK5gZNsMFcy9Do4JU95hZNsOTu8ptXgQbOXEMcufbhZY8vbDp8u/H94Ihn8jn3IbCl9NnVde3z',
    'f80kcDPO9racGH5dvk2TF2db6VZRaytwxOhWs9b94D5XCJxCBU52HuAcrcDJ3iFw/q7AyS4xcGZYOLleBk7OeQdwOO5A4EQJnOg3cHJzFM7RCpyc',
    'MzPgcGSGwMk62clHHHDyDDt5yk6wAieDTDjvK3DyLDt5lp18joUztTY7BZadQisDp8CykznkhFOYdxRb4Y4TToFhJxNl2Smy7BRbGTjFGFtss2uz',
    'U5xj4BTvMsVWZNnJ3HIW25KTnSWGnSXm28k8nB5a9s5enbLgQMRte8L2k/+UA7p6XIT/UtxhSRa5QU0VxuOiwJ2VjCR3ZPBQH9fZ3RHsadfEtCbK',
    'Iq+L6CvCTeFkqgoAAA==',
  ].join(''), 'base64')));
  assert.deepEqual((await videoTimes('leading-two.mp4')).slice(0, 3), [20_000, 60_000, 100_000]);
  assert.equal((await plan('leading-two.mp4')).because, 'times');
});

test('an MP4 edit with no picture leaves the only visible range on its old clock', async () => {
  // ffmpeg -f lavfi -i color=s=64x48:r=25:d=4 -c:v mpeg4 -g 12 -bf 3 -movie_timescale 1000 -video_track_timescale 1000 mp4.mp4
  // MP4Box -edits 1=re0/1000-2/1000,821/1000e2/1000-800/1000,251/1000 -out edits.mp4 mp4.mp4
  const bytes = gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1XTWgTQRSeNOmPP9WoVcRUWLWHHmxIalUUREWwFRRqtbWVqlkzkyZ01112t/HnInjxJGhjtT9SPHioB0EUoxfRg+hJvPQiRZqb',
    'XkTrRUFE3+xuyO7b6CYH8eLQNzNv35uZ98335pUQQppTxnk1oysyITWEjyDtstoRJ4Q0pDTGCKl7KytKFnRJzqYpcbXgB5CNJED4X6kF3F5Y30P+',
    '2GrgzJChicMwHzSGzTOD3PC+v+1EaTc4l/z5nLLn8i5mqjFGDR3GVibpRulsLsGt1tqgAN13a16ryjQjwkSQabl7WH6794WptKWppBUt2QxlTs8+',
    '0JUu8QyVGPepjciZMymYNGVlc1NnyC3UsjVTjaUckJaOaJJgzUNzunFagvm8bujU4fMGSMz+5lr4JcRIF4xdRY9VB8Vscls8Gt8RjcfigqyyoQ7X',
    'irU/f0Lfy3Sqm4A7oQvtFlaYSiNc6vLZWrjWwP0F6B7dXWWdGhAaZq80kNc1obqm8G7QH7jOqQvw+w6roq7aYXJpOm1oFh/2xvx43TC5KsLhUFth',
    'OpMsfd9i21rt8XYxb/7r/0Q/Z78n3jogPYs8LbLti0HWgPB3HAXZCbIfpAfkJOcR1iQd79JMfXvke4SseeAO+F1wpCq19wr7CPdZ6ZD//n/PH/hP',
    'KiX+62vh38t6mDaC/IBU+EjIkndA72tCGp8Ssuwe+Ikj1OD1dkBm5sjbBmdthXqsiaoqOevU5oxVzFvuGopi1k7RXGzWQCg+KSg+26H2QLGo/yKD',
    'EUwPSbgehnw4cfjSrscL+fmXcxcj8nfI6Gtu/TnSA/keddMn8JsG2zTXrxboM0K6hwhJDHH9WgLpyH404V4/iuw5tD7nthcjX1N95NcLFMZu5SJs',
    'xbtAfizh+eLx6Ud4b6B4b6J4byL7cYR3HNkn0PqJ8nibq8c76cEy5cE75fFJf1vx1RnvTKz9lDO+GRXp9936kQLiF+Hz4RvwdvLPqwvV8+tBVwnj',
    'xz4jflG8fnwPILzjyO7DdxFvpHq8kx4slTCefuLm9xaK14/vIyif8fv24RvwXjb5rT6fcx50lTB+DL3fMRSvH98DCC9+3z58F/FGqsc74cFSCePp',
    'c25+p1C8fnz3oHz2q+ejnnx+xT83VZ/POQ+6ShjvQ+93DMXrx3c/wutXz8fL411XPd4JD5ZKGB9E+TyF4nXzTXbyn7QHdOUQg59ywv6MxIRuTaEj',
    'SUaFsxkjLXR2790ntG+Lxra3aSyrMYmJOiO/AMoUY7cpDwAA',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false });
  try {
    // The first 2 ms contain no picture. Their hidden key still precedes
    // the next edit in the index and would hide its first two pictures.
    assert.deepEqual(reader.videoEdits(0), []);
    const expected = Array.from({ length: 20 }, (_, i) => i * 40_000);
    const read = [];
    for (let p; (p = reader.readVideo());) read.push(p.ptsUs);
    assert.deepEqual(read, expected);
    assert.deepEqual(Array.from(reader.pictureTimes(0)), expected);
  } finally {
    reader.close();
  }
});

test('the old MP4 clock can put a picture before zero with signed composition offsets', async () => {
  // ffmpeg -f lavfi -i color=s=64x48:r=25:d=4 -c:v mpeg4 -g 12 -bf 3 -movie_timescale 1000 -video_track_timescale 1000 -movflags +negative_cts_offsets neg.mp4
  // MP4Box -edits 1=re0/1000-40/1000,40/1000e40/1000-480/1000,1040/1000 -out edits.mp4 neg.mp4
  const bytes = gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1XTUwTQRSexQIVRaogMcJhUQ4chLRIMJoYNCaAiSYIImBQu3amtGGX3ewu9edC4sWTiYDInyEcPMANNaI3NTF6MsaEg4YD9aQ3',
    'fy6aeKhvtm3YfYtsezBe3PTNzJv3ZuZ98715SQkhYtS8psUNtYmQAsJ7EAWkUdGaQoQQf1RnjJCiD4qqJkCXlUSMEse35TOs9ROB8N/6Jzi9sH6M',
    'bPoVwJk+U5cGYdxvDlpnbuGGT731F9Z3g3PJ5udseC5vgpYaZNQ0oK9jsmGun03qLLHWCklCfIH0uFBTaFyCgajQje6hbL77paXUx6isZy2JOGV2',
    'z3Ogq+3SEJUZ9ymsUuJDURhUJBRrU3vItTRtq6Y6i9ogbR/WZTE99q0a5mUZxmuGaVCbz1sgMfGHa+GXECTt0LdnPcpPSYlIc6ghdLghFAyJisYG',
    'mhwr9qRS0HYzgxoW4DZofC3iTksphUstWymEaxWWvkHzeLE8faog+ldu+cmbAl9RRaAF9IeOc4oEft8BTTK0TJhcKi6bepqPzMb8eMO0uMrCoWme',
    'hIUIzGfwHbRB5f1VvkMqlXr/X/8negd/Txm9CdIzy9/WjL0EpBJkH0gDyBGQVpBOkIucX1gTsb1LK/UzPd/Dlx4L98Hvui1VaWavgIdwn102+e//',
    '9/yB/4i6zn8xiL8GhlA/SoDDEqga2z4Cve8IKX1ByI4H4CcNU5PX2z6FWT3/auy1FeqxLmmabK9TB+LpYl67aKqqVTsla7FVGKD4RKH4HILaA8Wi',
    '+LsCRjA9IoFi6JYD4TM3jj75trz2anWkSvlFyPyoU3+OdGG5U9v/BfzmwDbH9dtJ+gwyf4CQ8ADXR8NIR/azYef6MWQfR+vHnfZs5JX5R34nSaHv',
    'UEdgK94IyxNh14zLpxfhvYvinUTxTiL7eYR3Ctmn0frpjfFW5493xoVl1oV31uUT+7nzhz3ehWDjJXt8CxrSl5x6VxLxi/B58A142/j07mT+/LrQ',
    '5cJ4z1fEL4rXi+8+hHcK2T34zuKtyh/vjAtLLozHnjr5vYfi9eK7C+Uzft8efAPemxa/+efzuAtdLoz3oPc7geL14rsP4cXv24PvLN6q/PFOu7Dk',
    'wnjsqpPfWRSvF9+dKJ+96vmYK59f8+mK/PN53IUuF8bPofc7geL14rsX4fWq51Mb492bP95pF5ZcGO9H+TyL4nXyTY7wv7QnDfU0g79yYmtcZmKH',
    'rtLhCKPilbgZE9s6jp8QG5sbgofqdZbQmcwkg5Hf9eJQdi0PAAA=',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false });
  try {
    // The old reader replaced the negative minimum at the next picture.
    // A cover must follow the time it actually gave each picture.
    assert.deepEqual(reader.videoEdits(0), [
      { startUs: 0, previousFirstUs: -120_000, firstUs: 0, previousUntilUs: 0 },
      { startUs: 40_000, previousFirstUs: 0, firstUs: 40_000, previousUntilUs: null },
    ]);
  } finally {
    reader.close();
  }
});

test('seeking again across HEVC edits forgets the time of a buffered picture', async () => {
  // From the open265 sample above, with a long final frame.
  // ffmpeg -i open265.mp4 -c copy -bsf:v 'setts=pts=(PTS/512)*1000+38812:dts=N*1000:duration=250000:time_base=1/60000' -video_track_timescale 60000 -movie_timescale 30000 short0.mp4
  // MP4Box -edits 1=re0/60000-19000/60000,38812/60000e19000/60000-51000/60000,84812/60000e70000/60000-46524/60000,38651/60000 -out edits.mp4 short0.mp4
  const bytes = gunzipSync(Buffer.from([
    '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',
    'oEj0D0uIpbwOCwAA',
  ].join(''), 'base64'));
  const ff = await engineInNode();
  const reader = ff.openReader(new Film(new Uint8Array(bytes)), { audio: false });
  try {
    reader.seekVideo(316_666);
    for (let i = 0; i < 20; i++) assert.ok(reader.readVideo());
    // The second range keeps two pictures. The third goes back to the
    // first key, 161 track ticks into the range. Its DTS is 555817 us.
    reader.seekVideo(1_166_668);
    assert.deepEqual(Array.from({ length: 4 }, () => reader.readVideo().ptsUs),
      [316_667, 333_333, 1_169_350, 1_186_017]);
  } finally {
    reader.close();
  }
});

test('the browser decodes a film of several MP4 edits, wherever in the file each goes on', async () => {
  // Five pictures each. The first two edits begin with the same key picture, and the last shows some that an open group stores after the next one.
  const far = [600, 520, 1560, 80, 1000, 880];
  const hevc = (await exported('closed265.mp4', {}, { copy: 'never' })).decodedBy;
  for (const [sample, starts, by] of [
    ['closed264', far, 'browser'],
    ['open264', [200, 40, 400], 'browser'],
    ['open264', far, 'ffmpeg'], // most of its key pictures are no IDR pictures
    ['closed265', far, hevc],
    ['open265', far, hevc],
  ]) {
    const name = `${sample}-${starts.length}-edits.mp4`;
    await writeFile(at(name), withEdits(await readFile(at(`${sample}-silent.mp4`)), starts.map((start) => [200, start])));
    const wanted = starts.flatMap((start) => Array.from({ length: 5 }, (_, i) => start / 40 + i));
    const original = await grey(at(`${sample}-silent.mp4`));
    const off = (one, n) => original(n).reduce((sum, v, i) => sum + Math.abs(v - one[i]), 0);
    const nearest = (one) => Array.from({ length: 48 }, (_, n) => off(one, n)).reduce((best, by, n, all) => (by < all[best] ? n : best), 0);

    const out = await exported(name, {}, { copy: 'never' });
    assert.deepEqual([out.decodedBy, out.fellBack], [by, null], name);
    const made = await grey(out.path);
    assert.deepEqual((await pictures(out.path)).map((_, i) => nearest(made(i))), wanted, name);
    // The preview, asked for the first and the last one of each edit, but not in this order.
    const order = wanted.map((_, i) => (i * 7) % wanted.length).filter((i) => i % 5 === 0 || i % 5 === 4);
    const stills = await page.run(async (name, times) => {
      const media = await load(name);
      const canvas = new OffscreenCanvas(64, 64).getContext('2d', { willReadFrequently: true });
      const stills = [];
      for (const us of times) {
        const bitmap = await media.frame(us);
        canvas.drawImage(bitmap, 0, 0, 64, 64);
        bitmap.close();
        stills.push(Array.from(canvas.getImageData(0, 0, 64, 64).data.filter((_, i) => i % 4 === 1)));
      }
      await media.close();
      return stills;
    }, name, order.map((i) => i * 40_000 + 20_000));
    assert.deepEqual(stills.map(nearest), order.map((i) => wanted[i]), `${name}: stills`);
  }
});

test('a cut across two edits of one MP4 keeps only visible pictures and can go back', async () => {
  // Play pictures 27..79 and 129..175. Before 129 the decoder sees the hidden tail
  // of the first edit, with times already beyond the end of the cut, then 125..128.
  const name = 'two-edits.mp4';
  await twoEdits(name, { gop: 25, bf: 3, first: 1080, length: 2120, second: 5160 });
  // Picture 129 belongs at 2.12 s, regardless of where it comes in
  // decoding order. The next cut goes back to picture 37 at 0.4 s.
  for (const decode of ['browser', 'ffmpeg']) {
    for (const copy of ['auto', 'never']) {
      const out = await exported(name, edit([[2_000_000, 2_400_000], [400_000, 720_000]]), { copy }, { decode });
      const numbers = (await decodeNumbered(out.path)).map((p) => p.frameIdx);
      assert.deepEqual(numbers, [77, 78, 79, 129, 130, 131, 132, 133, 134, 135, 37, 38, 39, 40, 41, 42, 43, 44], decode + ' ' + copy);
    }
  }
});

test('two edits with adjacent index ranges can still hide a key picture', async () => {
  // The second edit starts 10 ms inside picture 25. The demuxer keeps
  // that packet right after 24, for decoding only. The first visible picture,
  // 26, starts at 1.030 s. Keep 24 at 1.000 s.
  const name = 'adjacent-edits.mp4';
  await twoEdits(name, { gop: 1, bf: 0, first: 0, length: 1000, second: 1010 });
  const out = await exported(name, edit([[800_000, 1_200_000]]));
  assert.deepEqual((await decodeNumbered(out.path)).map((p) => p.frameIdx), [20, 21, 22, 23, 24, 24, 26, 27, 28, 29]);
});

test('a leading empty edit and one range ending on a B picture still allow copying', async () => {
  const name = 'empty-edit.mp4';
  await twoEdits(name, { gop: 25, bf: 3, first: null, length: 500, second: 1100 });
  const part = edit([[900_000, 3_300_000]]);
  const out = await exported(name, part);
  assert.equal(out.copied, true);
  const layers = await page.run(async (name, part) => {
    const own = faulty({ decode: 'browser' });
    try {
      const seen = [];
      own.exporter.worker.addEventListener('message', ({ data }) => {
        if (data.fault === 'layers') seen.push(data.count);
      });
      own.fail('exporter', { fault: 'layers' });
      const media = await own.open(await bytes(name));
      try {
        const result = await media.export(part, { sink: 'memory' });
        await result.release();
        return result.copied ? seen : [];
      } finally {
        await media.close();
      }
    } finally {
      own.close();
    }
  }, name, part);
  assert.deepEqual([...new Set(layers)], [1]);
  // The visible range is [1100, 4600) ms, pictures 28..114. To decode
  // the last B picture the browser also needs a later reference.
  const whole = await exported(name, {}, { copy: 'never' }, { decode: 'browser' });
  assert.equal(whole.decodedBy, 'browser');
  const pictures = (await decodeNumbered(whole.path)).map((p) => p.frameIdx);
  assert.deepEqual([...new Set(pictures)], Array.from({ length: 87 }, (_, i) => 28 + i));
});

test('sound that starts before a single MP4 edit reveals neither its run-in nor its tail', async () => {
  const name = 'empty-edit-with-sound.mp4';
  await twoEdits(name, { gop: 25, bf: 3, first: null, length: 500, second: 1100, sound: true });
  const whole = await exported(name, {}, {}, { decode: 'browser' });
  assert.equal(whole.decodedBy, 'browser');
  const pictures = (await decodeNumbered(whole.path)).map((p) => p.frameIdx);
  assert.deepEqual([...new Set(pictures)], Array.from({ length: 87 }, (_, i) => 28 + i));
});

// libaom-av1, 32 numbered pictures at 25 fps, a key picture every 8. Two edits
// play [0, 200) and [840, 1200) ms. Picture 5 (hidden) and 21 (visible) both start at 200 ms.
async function av1Edits(name) {
  await writeFile(at(name), gunzipSync(Buffer.from([
    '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',
    'wSdzYYf+BxakrK8OCgAA',
  ].join(''), 'base64')));
}

test('AV1 references hidden by an edit list stay out even where the next edit repeats their times', async () => {
  const name = 'two-edits-av1.mp4';
  await av1Edits(name);
  const out = await exported(name);
  assert.equal(out.decodedBy, 'browser');
  assert.deepEqual((await decodeNumbered(out.path)).map((p) => p.frameIdx), [0, 1, 2, 3, 4, 21, 22, 23, 24, 25, 26, 27, 28, 29]);
});

async function firstPackets(name) {
  const ff = await engineInNode();
  const film = new Film(new Uint8Array(await readFile(at(name))));
  // Picture 5 is the first one shown, at time zero. End the search right
  // there, as for a cut that ends in the gap before the first picture.
  const job = ff.openJob(film, null, {
    parts: [{ startUs: 0, endUs: 40_000, fromUs: 0, untilUs: 0, speed: 1 }],
    video: true, audio: false, decodeOutside: true, encodeOutside: true,
    width: 640, height: 360, fpsNum: 25, fpsDen: 1, videoBitRate: 0, audioBitRate: 0,
    videoFilters: '', audioFilters: '',
  });
  const packets = [];
  try {
    for (let step; (step = job.step()) !== STEP.DONE; ) {
      if (step === STEP.PACKET) {
        const { ptsUs, key, hidden } = job.packet();
        packets.push({ ptsUs, key, hidden });
      }
    }
  } finally {
    job.close();
  }
  return packets;
}

async function fragmentTimes(name, startUs, endUs) {
  const ff = await engineInNode();
  const film = new Film(new Uint8Array(await readFile(at(name))));
  const job = ff.openJob(film, null, {
    parts: [{ startUs, endUs, fromUs: startUs, untilUs: endUs - 16_667, speed: 1 }],
    video: true, audio: true, decodeOutside: true, encodeOutside: true,
    width: 160, height: 96, fpsNum: 30, fpsDen: 1, videoBitRate: 0, audioBitRate: 0,
    videoFilters: '', audioFilters: '',
  });
  const times = [];
  try {
    for (let step; (step = job.step()) !== STEP.DONE; ) {
      if (step === STEP.PACKET) times.push(job.packet().ptsUs);
      while (job.pullSound()) {
        // Drain the decoded sound as we collect the video packets.
      }
    }
  } finally {
    job.close();
  }
  return times;
}

test('an MP4 with one index entry for four fragments starts at the requested key picture', async () => {
  // ffmpeg -f lavfi -i color=s=160x96:r=30:d=6 -f lavfi -i anullsrc=r=48000:cl=mono:d=6 \
  //   -af asetpts=PTS+1024 -c:v mpeg4 -g 60 -bf 0 -c:a aac source.mp4
  // MP4Box -dash 2000 -frag 500 -single-file -profile onDemand -out local.mpd source.mp4
  const name = 'four-fragments.mp4';
  await writeFile(at(name), gunzipSync(Buffer.from([
    'H4sIAAAAAAAC/+1aTWzcRBR+9u4m/GTpRmxCBDmY0AqElLBBEAQqKKioBCmgtNls0zSN1sl4u6Z2vPI424CQQBwgHBAcekCIAwcORXBAoC5/lbhE',
    'HDjljkQvRSCERJAAVahqeDOxs+7G68m23Ra142Q888aTb57nfe89PcUAoJW8lyomdUYAQGE9oTb+mMtEp2Wce6LkGsZz1HneIKau7TctQ5twHbK0',
    'YBDthOmVtWcnnt6nPTwylHts0DWqrmEZOjXwD5MXbcep4sCyq2WCPfwynRhnDSDxK5NB4b/16xJhuzwKsVcC27RdNZaxz9jG5p4Ad72BN81z+XyA',
    'ik0N7xF+rm7OJrcEvO/yXP04Dma94xw3EbxPhNatvc+H2Ir84Sc2njDTxSaB7sEee/l4apV3g2ViucHzqkmMMGYBZWdMXySWwdYoBdtcLOEgW7U5',
    'aFiF3WTzWT9xjVJIxa4l19J88/RSb97C8Q/UoyS05hu78ki1yWuylyrCGPZjTVc0Xn0bG3jPG5RQbsv9jEFPad1cSONJDbyXegiBPmNKnX7rTt+M',
    'Gqy+vQJ/p5Jd2X0ofj6uVxdGhoeGHx8azg13KMx6mYpOK3WzQ4Z6Hg3tjDJdCMlZlF9u0A7XLDghO34dQwc1ighKy/RWpprT4dvXmtGBOkuLYZRJ',
    'lEmIDuDTIUPtOujOqACrPhXmGqjwAlJB3/ZKCmRYt6kqPLhl2H5m2OxoD1+TXgHoSKdS3SuFn8E315WbB+6mxyqEqeI6lhV4NCfYi0vEY7rO24YX',
    '6Hxv+ADx0F29UrHC8I+aFvXYSX/sOWybPUTnf8xfloW/wYjw9wCLmyC+nqEmCUWmvQ0RLT0JsAzvcrHrt/o4/V19rIxjpOVWtUvlsGVeQZryeY/N',
    'q1vzKBMvtE/ecxlt1BSOd+GSvM/hNWwDl9m+ithbjdi7n84fY+4Z2Irp1+f3nq+XP8cjMiNOsn0tscdG6+L2X0CmE7tapnjg9Se//LN29vsfX73H',
    'vmA3DNEMJ3cX39n+IBj+AXBKtOCMaMGaaME50QKlNrF+3wbT9v6LqBG7nWG3NXY7x25K7UBRuEKIcVCIcVCIMSnEmBRi5IUYeSHGlBBjSohREGIU',
    'hBiHYjF+UuGSrAdqbvQOpU/rbFdDRzkZEXCYc+d8p8/6Tp/xHXmAz3Fn5jIGGfgA23jEetV3xrjAEMbCOfV9bCXfcWuHhAc6LTTKtBDjsBDjsBBj',
    'RogxI8Q4IsQ4IsSYFWLMCjGOCjGOCjHmhBhzsRjtZH0M8xP/F+aXc90bZ2PPTyaBGzMJXCfmJ68B83simN/jM39GxnwZ89vC9vUItqd2VlItR5RU',
    'cP4qlFSzMZ5T31/xoLUckvgIW7Ze9rwpyx6Z8WTGi854HbLKkRnvpqxyOmWVI2P+TRnzb7kGzO+NYH6vz/w5GfNlzG8b46MqnVt3VumsX99KR/39',
    'yiqdbvkPHpn1ZNZrkvVuk5WOzHo3fKUTlf1ub5H557GdavK5QwufN6j/tOmzhtAnE+oJWUXJfHL1PSn2IwSk3l8RbtbVoptdwPbpZSYY39WUwNX+',
    'betHRHxLmcBkAmt3AvsPL4xYuMAtAAA=',
  ].join(''), 'base64')));
  // At a seek the demuxer may only know the first fragment of each segment.
  // An earlier entry for sound may be seconds away from the requested cut.
  for (const start of [2_000_000, 4_000_000]) {
    const times = await fragmentTimes(name, start, start + 400_000);
    assert.equal(times[0], start);
    assert.equal(times.length, 12);
  }
});

test('seeking into a fragment without a key picture reads the intervening fragments', async () => {
  // A key picture every two seconds, but a fragment every half-second. Going
  // to the end of the first group needs the pictures in all four fragments.
  // Offset the AAC encoder delay to leave the video timing intact.
  const name = 'between-keys.mp4';
  await ffmpeg('-f', 'lavfi', '-i', 'color=s=160x96:r=30:d=4', '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=4',
    '-af', 'asetpts=PTS+1024', '-c:v', 'mpeg4', '-g', '60', '-bf', '0', '-c:a', 'aac', '-frag_duration', '500000',
    '-movflags', '+empty_moov+default_base_moof+global_sidx', at(name));
  const times = await fragmentTimes(name, 1_980_000, 2_280_000);
  assert.ok(times[0] < 40_000 && times.at(-1) >= 2_200_000);
  for (let i = 1; i < times.length; i++) assert.ok(times[i] - times[i - 1] <= 33_334, 'missing pictures before ' + times[i]);
});

test('an MP4 cut has sound before the first picture when a later edit decodes from an earlier time', async () => {
  // The video starts at 600 ms. The second edit starts at 760 ms, but decodes from 360 ms.
  // Seeking between 360 and 600 ms by that earlier timestamp can skip all the sound to 600 ms.
  const name = 'sound-in-the-gap.mp4';
  // ffmpeg -f lavfi -i 'nullsrc=s=64x64:r=25:d=1.28,geq=lum=24+6*N:cb=128:cr=128' -f lavfi -i sine=f=440:r=48000:d=0.57 \
  //   -c:v libaom-av1 -cpu-used 8 -g 16 -lag-in-frames 0 -crf 14 -threads 1 -c:a aac -b:a 16k -video_track_timescale 1000 plain.mp4
  // MP4Box -edits 1=re0-600/1000e600/1000-160/1000,0e760/1000-120/1000,1040/1000 -out clip.mp4 plain.mp4
  await writeFile(at(name), gunzipSync(Buffer.from([
    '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',
    'Nc3B2cbOxZrHSuKx2CwGnwX+B/J+CoYXDwAA',
  ].join(''), 'base64')));

  const out = await exported(name, edit([[470_000, 590_000]]));
  const { stdout } = await ffmpeg('-i', out.path, '-vf', 'scale=1:1,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
  assert.equal(stdout.length, 3);
  assert.ok(stdout.every((y) => y < 64), 'a picture came from the next edit');
  const pcm = await pcmFloat48k(out.path);
  assert.ok(pcm.length >= 2 * 48_000 * 0.09);
  assert.ok(rmsDb(pcm, 0, 0.01) > -36 && rmsDb(pcm, 0.08, 0.09) > -36);
});

test('a short cut still gets its first visible packet after a hidden key picture', async () => {
  const name = 'av1-after-key.mp4';
  await av1Edits('numbered-av1.mp4');
  await ffmpeg('-ignore_editlist', '1', '-ss', '0.2', '-i', at('numbered-av1.mp4'), '-c', 'copy', at(name));
  const packets = await firstPackets(name);
  assert.deepEqual(packets[0], { ptsUs: -200_000, key: true, hidden: true });
  assert.deepEqual(packets.filter((p) => !p.hidden), [{ ptsUs: 0, key: false, hidden: false }]);
});

test('rewinding by sound keeps the first video edit and the sound before it', async () => {
  // The first edit shows four dark pictures from 200 ms. The next shows three bright ones from
  // 360 ms, but starts decoding at -40 ms, before even the first audio packet.
  const name = 'rewind-with-sound.mp4';
  // ffmpeg -f lavfi -i 'nullsrc=s=64x64:r=25:d=1.28,geq=lum=24+6*N:cb=128:cr=128' -f lavfi -i sine=f=440:r=48000:d=0.20 \
  //   -c:v libaom-av1 -cpu-used 8 -g 16 -lag-in-frames 0 -crf 14 -threads 1 -c:a aac -b:a 16k -video_track_timescale 1000 plain.mp4
  // MP4Box -edits 1=re0-200/1000e200/1000-160/1000,0e360/1000-120/1000,1040/1000 -out clip.mp4 plain.mp4
  await writeFile(at(name), gunzipSync(Buffer.from([
    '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',
  ].join(''), 'base64')));

  // The cut sits entirely before the first picture. Hold that picture and play the sound from the cut.
  const out = await exported(name, edit([[33_333, 180_000]]));
  assert.equal(out.decodedBy, 'browser');
  const { stdout } = await ffmpeg('-i', out.path, '-vf', 'scale=1:1,format=gray', '-fps_mode', 'passthrough', '-f', 'rawvideo', '-');
  assert.equal(stdout.length, 4);
  assert.ok(stdout.every((y) => y < 64), 'a picture came from the next edit');
  const pcm = await pcmFloat48k(out.path);
  assert.ok(pcm.length >= 2 * 48_000 * 0.14);
  assert.ok(rmsDb(pcm, 0, 0.01) > -36 && rmsDb(pcm, 0.12, 0.14) > -36);
});

test('a short cut waits for B pictures shown before the first visible packet', async () => {
  const name = 'leading-b.mp4';
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x160:r=25:d=1',
    '-c:v', 'libx264', '-bf', '3', '-x264-params', 'scenecut=0:b-adapt=0:b-pyramid=none', at('b-source.mp4'));
  await ffmpeg('-ss', '0.2', '-i', at('b-source.mp4'), '-c', 'copy', at(name));
  // Pictures 0 through 4 are hidden. Picture 8 comes before 5 in the
  // file, but the caller needs 5 to show at the start of the cut.
  const packets = await firstPackets(name);
  assert.deepEqual(packets.filter((p) => !p.hidden).map((p) => p.ptsUs), [120_000, 0]);
});

test('an AV1 fragment can hide pictures after the first index has been read', async () => {
  await av1Edits('av1.mp4');
  const name = 'fragments-av1.mp4';
  await ffmpeg('-stream_loop', '7', '-ignore_editlist', '1', '-i', at('av1.mp4'), '-c', 'copy', '-video_track_timescale', '1000',
    '-movflags', '+frag_keyframe+empty_moov+default_base_moof+global_sidx', at(name));
  // A table of fragments (sidx) lets the reader leave later ones until needed.
  // Start the last one two pictures early. Decode 24 and 25 but do not show them.
  const bytes = await readFile(at(name));
  const last = bytes.lastIndexOf('tfdt');
  assert.ok(bytes.indexOf('sidx') > 0);
  assert.equal(bytes.readBigUInt64BE(last + 8), 9920n);
  bytes.writeBigUInt64BE(9840n, last + 8);
  await writeFile(at(name), bytes);
  const out = await exported(name, edit([[9_760_000, 10_160_000]]));
  assert.equal(out.decodedBy, 'browser');
  assert.deepEqual((await decodeNumbered(out.path)).map((p) => p.frameIdx),
    [20, 21, 22, 23, 26, 27, 28, 29, 30, 31]);
});

test('just before the first copied key picture, the shorter piece of a cut picture stays out', async () => {
  const name = 'closed264-silent.mp4';
  const original = await grey(at(name));
  // Picture 11 lasts from 440 to 480 ms. Move its start to 455 ms without touching the key picture.
  // At 466 ms there are still 14 ms before the key, but that is now more than half of picture 11.
  const short = 'short-before-key.mp4';
  await ffmpeg('-i', at(name), '-c:v', 'copy', '-bsf:v', "setts=pts='if(eq(PTS,round(0.44/TB)),round(0.455/TB),PTS)':dts=DTS", at(short));
  assert.deepEqual((await pictures(at(short))).slice(11, 13).map(([s]) => s), [0.455, 0.48]);
  for (const decode of ['browser', 'ffmpeg']) {
    for (const [file, startUs, expected] of [
      [name, 466_000, 12], [name, 454_000, 11],
      [short, 466_000, 11], [short, 467_500, 11], [short, 469_000, 12],
    ]) {
      const out = await exported(file, edit([[startUs, 1_440_000]]), {}, { decode });
      assert.deepEqual([out.copied, out.plan.copy.encodedUs], [true, 480_000 - startUs]);
      const frame = await grey(out.path);
      const first = frame(0);
      const distance = (ref) => first.reduce((sum, v, i) => sum + Math.abs(v - ref[i]), 0);
      assert.ok(distance(original(expected)) < distance(original(expected === 11 ? 12 : 11)), `${file}, ${decode}, cut at ${startUs}`);
      for (let i = 12; i < 36; i++) assert.deepEqual(frame(i - 11), original(i));
      assert.equal(frame(25).length, 0);
    }
  }
});

test('non-keyframe smart-cut at sub-frame timestamps produces strictly monotonic frame ticks with zero flash frames', async () => {
  // Cuts landing 14 ms after a frame (tail) and 1 ms before the next frame (head) must never emit two frames on the
  // same 1/r_frame_rate tick (which causes `ffmpeg -xerror -f null -` non-monotonic DTS errors).
  const subParts = [
    [0, 1_174_000],          // 14 ms past 1.16s (frame 29 @ 25fps)
    [1_319_000, 2_454_000],  // 1 ms before 1.32s (frame 33 @ 25fps), 14 ms past 2.44s
    [2_679_000, 3_840_000],  // 1 ms before 2.68s
  ];
  await smartFile();
  const out = await exported('smart-h264.mp4', edit(subParts));
  assert.deepEqual([out.copied, out.fellBack], [true, null]);
  const remuxPath = at('subframe-remux.mp4');
  const { stderr: rErr } = await ffmpeg('-i', out.path, '-c', 'copy', remuxPath);
  assert.equal(rErr.toString(), '');
  const { stderr: dErr } = await ffmpeg('-xerror', '-i', remuxPath, '-f', 'null', '-');
  assert.equal(dErr.toString(), '');
});

test('planCopy allows picture copy with added sounds or raised volume, and still refuses overlays', async () => {
  await smartFile();
  const res = await page.run(async () => {
    const { planCopy } = await import('/src/copy.js');
    const { complete } = await import('/src/edit.js');
    const [m, bgm] = [await load('smart-h264.mp4'), await load('beeps.wav')];
    const reel = engine.join({ 1: m, 2: m });
    try {
      const f = m.file;
      const singleEdit = complete({ parts: [{ startUs: 0, endUs: m.durationUs }] }, m.durationUs);
      const size = m.size(singleEdit, 0);
      const withOverlays = await planCopy(null, { ...f, edit: singleEdit, size, overlays: [{ atUs: 0 }] });
      const withSounds = (await m.plan({}, { sounds: [{ media: bgm }] })).copy;
      const withRaised = (await m.plan({ volume: 1.5 })).copy;
      const joinedFiles = [{ number: 1, ...f }, { number: 2, ...f }];
      const joinedEdit = complete({
        canvas: { width: size.width, height: size.height, fps: size.fpsNum / size.fpsDen },
        parts: [{ file: 1, startUs: 0, endUs: 960_000 }, { file: 2, startUs: 120_000, endUs: 960_000 }],
      }, { 1: m.durationUs, 2: m.durationUs });
      const joinOverlays = await planCopy(null, { files: joinedFiles, edit: joinedEdit, size, overlays: [{ atUs: 0 }] });
      const joinSounds = (await reel.plan(joinedEdit, { sounds: [{ media: bgm }] })).copy;
      const joinRaised = (await reel.plan({ ...joinedEdit, parts: [{ ...joinedEdit.parts[0], volume: 1.5 }, joinedEdit.parts[1]] })).copy;
      return { withSounds, withOverlays, withRaised, joinSounds, joinOverlays, joinRaised };
    } finally {
      await reel.close();
      await m.close();
      await bgm.close();
    }
  });
  assert.deepEqual([res.withSounds.possible, res.withSounds.sound], [true, 'encode']);
  assert.deepEqual(res.withOverlays, { possible: false, because: 'overlays', sound: 'encode' });
  assert.deepEqual([res.withRaised.possible, res.withRaised.sound], [true, 'encode']);
  assert.deepEqual([res.joinSounds.possible, res.joinSounds.sound], [true, 'encode']);
  assert.deepEqual(res.joinOverlays, { possible: false, because: 'overlays', sound: 'encode' });
  assert.deepEqual([res.joinRaised.possible, res.joinRaised.sound], [true, 'encode']);
});

// --- Burned-in frame-number barcode helpers (font-free, deterministic across all OSes and encoders) ---

/** Generates a numbered BT.709 H.264+AAC clip whose top 16x192 strip encodes 12-bit (fileId<<10 | frameIdx). */
async function makeNumberedH264(outPath, {
  fileId, frames, gop = 60, bf = 0, width = 640, height = 360, fps = 30, fpsArg = String(fps),
  profile = 'high', crf = 22, preset = 'ultrafast', extraVideoArgs = [], audioHz = 440, audioBitRate = '128k', lowMotion = false, highDetail = false,
}) {
  const dur = (frames / fps).toFixed(4);
  const args = [
    '-v', 'error', '-y',
    '-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-s', `${width}x${height}`, '-r', fpsArg, '-i', 'pipe:0',
    '-f', 'lavfi', '-i', `sine=f=${audioHz}:r=48000:d=${dur}`,
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-profile:v', profile, '-preset', preset, '-crf', String(crf),
    '-g', String(gop), '-keyint_min', String(gop), '-sc_threshold', '0', '-bf', String(bf),
    '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
    ...extraVideoArgs,
    '-c:a', 'aac', '-b:a', audioBitRate, '-movflags', '+faststart', outPath,
  ];
  const proc = spawn('ffmpeg', args, { stdio: ['pipe', 'ignore', 'pipe'] });
  let stderr = '';
  proc.stderr.on('data', (c) => { stderr += c.toString(); });
  const ySize = width * height;
  const uvSize = (width >> 1) * (height >> 1);
  const frameBuf = Buffer.allocUnsafe(ySize + uvSize * 2);
  // Precompute a deterministic 8x8-block high-detail texture pool so CRF 18 yields a realistic 3-10 MB (~4-13 Mbps) stream.
  const texPool = highDetail ? Buffer.allocUnsafe(width * 64) : null;
  if (texPool) {
    let seed = (fileId * 0x9e3779b1 + 0x1234567) >>> 0;
    for (let by = 0; by < 8; by++) {
      for (let bx = 0; bx < width; bx += 8) {
        seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
        const v = 32 + ((seed >>> 24) % 192);
        const endX = Math.min(width, bx + 8);
        for (let dy = 0; dy < 8; dy++) texPool.fill(v, (by * 8 + dy) * width + bx, (by * 8 + dy) * width + endX);
      }
    }
  }
  // Fill base chroma once; vary subtly per fileId.
  frameBuf.fill(fileId === 1 ? 110 : fileId === 2 ? 148 : 128, ySize, ySize + uvSize);
  frameBuf.fill(fileId === 1 ? 144 : fileId === 2 ? 112 : 128, ySize + uvSize);
  for (let f = 0; f < frames; f++) {
    if (highDetail) {
      // Smoothly panning 8x8 mosaic below y=16 so CRF 18 produces a realistic multi-MB high-bitrate stream.
      for (let y = 16; y < height; y++) {
        const srcRow = (y + f * 3) & 63;
        const shift = (f * 5 + ((y >> 3) * 11)) % (width - 16);
        const srcOff = srcRow * width;
        const dstOff = y * width;
        texPool.copy(frameBuf, dstOff, srcOff + shift, srcOff + width);
        if (shift > 0) texPool.copy(frameBuf, dstOff + (width - shift), srcOff, srcOff + shift);
      }
    } else if (lowMotion) {
      // Static dark background + crisp high-contrast bars (reproduces ultra-low-bitrate ~40–130 kbps 720p clips).
      frameBuf.fill(40, 16 * width, ySize);
      for (let bit = 0; bit < 12; bit++) {
        const val = ((f >> (11 - bit)) & 1) ? 235 : 16;
        const x0 = 64 + bit * Math.min(80, Math.floor((width - 128) / 12));
        for (let y = Math.floor(height * 0.3); y < Math.floor(height * 0.72); y++) {
          frameBuf.fill(val, y * width + x0, y * width + x0 + 48);
        }
      }
    } else {
      // Smooth moving luma background below y=16 so motion estimation and B-frames are genuinely active.
      const baseY = 48 + ((f * 3 + fileId * 41) % 140);
      frameBuf.fill(baseY, 16 * width, ySize);
      // Moving bright bar in body.
      const barY = 32 + ((f * 5) % (height - 64));
      frameBuf.fill(210, barY * width, (barY + 12) * width);
    }
    // Top 16px barcode strip: 12 bits, each a solid 16x16 macroblock (Y=232 for 1, Y=20 for 0).
    const code = ((fileId & 3) << 10) | (f & 0x3ff);
    frameBuf.fill(128, 0, 16 * width);
    for (let bit = 0; bit < 12; bit++) {
      const val = ((code >> (11 - bit)) & 1) ? 232 : 20;
      const x0 = bit * 16;
      for (let y = 0; y < 16; y++) {
        frameBuf.fill(val, y * width + x0, y * width + x0 + 16);
      }
    }
    if (!proc.stdin.write(frameBuf)) {
      await new Promise((resolve) => proc.stdin.once('drain', resolve));
    }
  }
  proc.stdin.end();
  const exitCode = await new Promise((resolve, reject) => {
    proc.on('error', reject);
    proc.on('close', resolve);
  });
  assert.equal(exitCode, 0, `ffmpeg makeNumberedH264 failed: ${stderr}`);
}

/** Clears `bitstream_restriction_flag` in an H.264 SPS NALU (simulates hardware encoders like VideoToolbox). */
function clearSpsBitstreamRestriction(nalu) {
  const rbsp = [];
  for (let i = 1, zeros = 0; i < nalu.length; i++) {
    const b = nalu[i];
    if (zeros === 2 && b === 3) { zeros = 0; continue; }
    rbsp.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  let bit = 0;
  const totalBits = rbsp.length * 8;
  const u = (n) => {
    let v = 0;
    for (let k = 0; k < n; k++, bit++) v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1);
    return v;
  };
  const ue = () => {
    let lz = 0;
    while (bit < totalBits && u(1) === 0) lz++;
    return lz === 0 ? 0 : ((1 << lz) - 1) + u(lz);
  };
  const se = () => { const k = ue(); return k & 1 ? (k + 1) >> 1 : -(k >> 1); };
  const skipHrd = () => {
    const cnt = ue() + 1;
    u(8);
    for (let i = 0; i < cnt; i++) { ue(); ue(); u(1); }
    u(20);
  };
  const HIGH = new Set([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135]);
  const profile = u(8);
  u(16);
  ue();
  if (HIGH.has(profile)) {
    const cf = ue();
    if (cf === 3) u(1);
    ue(); ue(); u(1);
    if (u(1)) {
      const count = cf !== 3 ? 8 : 12;
      for (let i = 0; i < count; i++) {
        if (!u(1)) continue;
        const sz = i < 6 ? 16 : 64;
        for (let j = 0, last = 8, next = 8; j < sz; j++) {
          if (next !== 0) next = (last + se() + 256) & 255;
          last = next === 0 ? last : next;
        }
      }
    }
  }
  ue();
  const poc = ue();
  if (poc === 0) ue();
  else if (poc === 1) { u(1); se(); se(); const n = ue(); for (let i = 0; i < n; i++) se(); }
  ue(); u(1); ue(); ue();
  if (!u(1)) u(1);
  u(1);
  if (u(1)) { ue(); ue(); ue(); ue(); }
  if (!u(1)) return nalu; // already no VUI
  if (u(1) && u(8) === 255) u(32);
  if (u(1)) u(1);
  if (u(1)) { u(4); if (u(1)) u(24); }
  if (u(1)) { ue(); ue(); }
  if (u(1)) { u(32); u(32); u(1); }
  const nalHrd = u(1); if (nalHrd) skipHrd();
  const vclHrd = u(1); if (vclHrd) skipHrd();
  if (nalHrd || vclHrd) u(1);
  u(1); // pic_struct_present_flag
  const brBit = bit;
  if (!u(1)) return nalu; // already has bitstream_restriction_flag=0
  // Rebuild RBSP up to `brBit`, write 0 for bitstream_restriction_flag, then trailing stop bit 1 + zero-pad.
  const outBits = [];
  for (let i = 0; i < brBit; i++) outBits.push((rbsp[i >> 3] >> (7 - (i & 7))) & 1);
  outBits.push(0, 1);
  while (outBits.length % 8 !== 0) outBits.push(0);
  const newRbsp = [];
  for (let i = 0; i < outBits.length; i += 8) {
    let byte = 0;
    for (let k = 0; k < 8; k++) byte = (byte << 1) | outBits[i + k];
    newRbsp.push(byte);
  }
  const ebsp = [nalu[0]];
  for (let i = 0, zeros = 0; i < newRbsp.length; i++) {
    const b = newRbsp[i];
    if (zeros === 2 && b <= 3) { ebsp.push(3); zeros = 0; }
    ebsp.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  return Buffer.from(ebsp);
}

/** Copies `srcMp4` into `dstMp4` with `bitstream_restriction_flag` cleared in its `avcC` H.264 SPS (preserving all timestamps/ctts/B-frames). */
async function stripMp4BitstreamRestriction(srcMp4, dstMp4) {
  const moovEnd = `${dstMp4}.moovend.mp4`;
  const patched = `${dstMp4}.patched.mp4`;
  await ffmpeg('-i', srcMp4, '-c', 'copy', moovEnd);
  const buf = Buffer.from(await readFile(moovEnd));
  const findAvcC = (start, end) => {
    let off = start;
    while (off + 8 <= end) {
      let size = buf.readUInt32BE(off);
      if (size === 0) size = end - off;
      if (size < 8 || off + size > end) break;
      const type = buf.toString('ascii', off + 4, off + 8);
      if (type === 'avcC') {
        const spsLenOff = off + 8 + 6;
        const spsLen = buf.readUInt16BE(spsLenOff);
        return { off, spsLenOff, spsLen, ancestors: [off] };
      }
      const header = type === 'stsd' ? 16 : type === 'avc1' ? 86 : ['moov', 'trak', 'mdia', 'minf', 'stbl'].includes(type) ? 8 : -1;
      if (header > 0) {
        const hit = findAvcC(off + header, off + size);
        if (hit) { hit.ancestors.push(off); return hit; }
      }
      off += size;
    }
    return null;
  };
  const hit = findAvcC(0, buf.length);
  assert.ok(hit, `avcC box not found in ${srcMp4}`);
  const spsStart = hit.spsLenOff + 2;
  const oldSps = buf.subarray(spsStart, spsStart + hit.spsLen);
  const newSps = clearSpsBitstreamRestriction(oldSps);
  const delta = newSps.length - hit.spsLen;
  buf.writeUInt16BE(newSps.length, hit.spsLenOff);
  for (const anc of hit.ancestors) buf.writeUInt32BE(buf.readUInt32BE(anc) + delta, anc);
  await writeFile(patched, Buffer.concat([buf.subarray(0, spsStart), newSps, buf.subarray(spsStart + hit.spsLen)]));
  await ffmpeg('-i', patched, '-c', 'copy', '-movflags', '+faststart', dstMp4);
  await Promise.all([rm(moovEnd, { force: true }), rm(patched, { force: true })]);
}

/** Decodes every frame via real ffmpeg -xerror and reads back exact PTS (ms) + burned-in (fileId, frameIdx) from the top 192x16 barcode strip. */
async function decodeNumbered(path) {
  const { stdout: pktsOut } = await run('ffprobe', [
    '-v', 'error', '-select_streams', 'v:0', '-show_packets', '-show_entries', 'packet=pts_time', '-of', 'csv=p=0', path,
  ]);
  const ptsList = pktsOut.toString().trim().split('\n').filter(Boolean).map((s) => Number(s) * 1000).sort((a, b) => a - b);

  const cropW = 192;
  const cropH = 16;
  const { stdout: gray, stderr: grayErr } = await ffmpeg(
    '-xerror', '-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-enc_time_base', '1/90000', '-vf', `crop=${cropW}:${cropH}:0:0`, '-f', 'rawvideo', '-pix_fmt', 'gray', '-',
  );
  assert.equal(grayErr.toString(), '', `decode gray stderr for ${path}`);
  const frameBytes = cropW * cropH;
  const count = Math.floor(gray.length / frameBytes);
  assert.equal(count, ptsList.length, `decoded frame count mismatch: gray=${count} vs packets=${ptsList.length}`);
  const out = [];
  for (let i = 0; i < count; i++) {
    const base = i * frameBytes;
    let code = 0;
    for (let bit = 0; bit < 12; bit++) {
      // Sample center 4x4 average of each 16x16 macroblock for total immunity to compression noise.
      let sum = 0;
      const x0 = bit * 16 + 6;
      for (let dy = 6; dy < 10; dy++) {
        const row = base + dy * cropW + x0;
        sum += gray[row] + gray[row + 1] + gray[row + 2] + gray[row + 3];
      }
      code = (code << 1) | (sum / 16 > 128 ? 1 : 0);
    }
    out.push({ ptsMs: ptsList[i], fileId: (code >> 10) & 3, frameIdx: code & 0x3ff });
  }
  return out;
}

/** Expected burned-in (fileId, frameIdx) sequence for a list of parts `[fileId, startUs, endUs]` matching BridgeCoder/Timeline frameTick. */
function expectedNumberedFrames(parts, fps = 30) {
  const stepUs = 1e6 / fps;
  const halfFrameUs = Math.floor(0.5e6 / fps);
  const frameTick = (us) => Math.round((us * fps) / 1e6);
  const out = [];
  let outOffsetUs = 0;
  for (let idx = 0; idx < parts.length; idx++) {
    const [fileId, startUs, endUs] = parts[idx];
    const outStartRounded = Math.round(outOffsetUs);
    let prevIdx = -1;
    let nextIdx = 0;
    for (let f = 0; ; f++) {
      const tUs = Math.round(f * stepUs);
      if (tUs < startUs - 1000) {
        prevIdx = f;
        nextIdx = f + 1;
      } else {
        nextIdx = f;
        break;
      }
    }
    const nextTUs = Math.round(nextIdx * stepUs);
    const rawNextOutPts = Math.round(outOffsetUs + Math.max(0, nextTUs - startUs));
    const keepBefore = prevIdx >= 0 && nextTUs > startUs + 1000 &&
      rawNextOutPts - outStartRounded >= halfFrameUs && frameTick(rawNextOutPts) > frameTick(outStartRounded);
    if (keepBefore) out.push({ fileId, frameIdx: prevIdx });
    for (let f = nextIdx; ; f++) {
      const tUs = Math.round(f * stepUs);
      if (tUs >= endUs - 1000) break;
      out.push({ fileId, frameIdx: f });
    }
    outOffsetUs += endUs - startUs;
  }
  return out;
}

/** Exports single or joined clips and verifies exact container packet count, FFmpeg-decoded frame count, every burned-in frame number, t=0 start, and remux. */
async function exportAndVerifyNumbered(fileNames, editSpec, { expectCopied = true, expectFrames, width = 640, height = 360, strictNull = true, titles = [], label }) {
  const r = await page.run(async ({ fileNames, editSpec, titles }) => {
    const opened = await Promise.all(fileNames.map(load));
    const image = await createImageBitmap(new ImageData(new Uint8ClampedArray(8 * 8 * 4).fill(255), 8));
    const more = { overlays: titles.map(([fromUs, untilUs]) => ({ image, x: 0.6, y: 0.6, width: 0.3, height: 0.3, fromUs, untilUs })) };
    const target = opened.length === 1 ? opened[0] : engine.join(Object.fromEntries(opened.map((m, i) => [i + 1, m])));
    try {
      const p = await target.plan(editSpec, more);
      const { file, ...done } = await target.export(editSpec, { sink: 'memory', ...more });
      const b64 = await new Promise((resolve) => {
        const fr = new FileReader();
        fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
        fr.readAsDataURL(file);
      });
      return { plan: p.copy, ...done, b64 };
    } finally {
      if (opened.length > 1) await target.close();
      await Promise.all(opened.map((m) => m.close()));
    }
  }, { fileNames, editSpec, titles });
  const outPath = at(`num-out-${++made}.mp4`);
  await writeFile(outPath, Buffer.from(r.b64, 'base64'));
  assert.equal(r.copied, expectCopied, `${label}: copied=${r.copied} fellBack=${r.fellBack} plan=${JSON.stringify(r.plan)}`);
  if (expectCopied) assert.equal(r.fellBack, null, `${label}: unexpected fallback=${r.fellBack}`);
  // Remux + container video packet count + strict CFR null decode + burned-in frame-number readback.
  const remuxPath = at(`num-remux-${made}.mp4`);
  const { stderr: rErr } = await ffmpeg('-i', outPath, '-c', 'copy', remuxPath);
  assert.equal(rErr.toString(), '', `${label}: remux stderr`);
  if (strictNull) {
    const { stderr: nErr } = await ffmpeg('-xerror', '-i', remuxPath, '-f', 'null', '-');
    assert.equal(nErr.toString(), '', `${label}: ffmpeg -xerror -f null stderr`);
  }
  const { stdout: nbOut } = await run('ffprobe', [
    '-v', 'error', '-select_streams', 'v:0', '-count_packets', '-show_entries', 'stream=nb_read_packets', '-of', 'csv=p=0', remuxPath,
  ]);
  const packetCount = Number(nbOut.toString().trim());
  const decoded = await decodeNumbered(remuxPath, width, height);
  assert.ok(decoded.length > 0, `${label}: zero decoded frames`);
  assert.equal(decoded.length, packetCount, `${label}: FFmpeg decoded ${decoded.length} != container packets ${packetCount}`);
  assert.ok(decoded[0].ptsMs <= 1.0, `${label}: black leading gap, first frame pts=${decoded[0].ptsMs.toFixed(2)}ms`);
  for (let i = 1; i < decoded.length; i++) {
    assert.ok(decoded[i].ptsMs > decoded[i - 1].ptsMs, `${label}: non-monotonic pts at frame ${i}: ${decoded[i - 1].ptsMs} -> ${decoded[i].ptsMs}`);
  }
  if (expectFrames) {
    assert.equal(decoded.length, expectFrames.length, `${label}: frame count ${decoded.length} != expected ${expectFrames.length}`);
    for (let i = 0; i < expectFrames.length; i++) {
      assert.deepEqual(
        [decoded[i].fileId, decoded[i].frameIdx],
        [expectFrames[i].fileId, expectFrames[i].frameIdx],
        `${label}: frame ${i} mismatch (got f${decoded[i].fileId}#${decoded[i].frameIdx} @ ${decoded[i].ptsMs.toFixed(1)}ms, want f${expectFrames[i].fileId}#${expectFrames[i].frameIdx})`,
      );
    }
  }
  return { ...r, path: outPath, remuxPath, packetCount, decoded };
}

test('copy and smart-cut matrix: exact decoded frame count and burned-in frame numbers across single/multi-file, bf=0/bf=3, seams, interlaced, and truncated files', async () => {
  await Promise.all([
    makeNumberedH264(at('num-cam1.mp4'), { fileId: 1, frames: 360, gop: 60, bf: 0, audioHz: 440 }),
    makeNumberedH264(at('num-cam2.mp4'), { fileId: 2, frames: 360, gop: 60, bf: 0, audioHz: 660 }),
    makeNumberedH264(at('num-b3.mp4'), { fileId: 3, frames: 360, gop: 60, bf: 3, audioHz: 520 }),
    makeNumberedH264(at('num-interlaced.mp4'), {
      fileId: 1, frames: 180, gop: 60, bf: 0, extraVideoArgs: ['-flags', '+ilme+ildct', '-x264-params', 'tff=1'], audioHz: 440,
    }),
  ]);

  // 1. Single file, bf=0: keyframe cut, non-keyframe cut, <0.5f leading cut (zero black first frame), and 1.45s half-tick seam (zero dropped bridge frames).
  await exportAndVerifyNumbered(['num-cam1.mp4'], { parts: [{ startUs: 2_000_000, endUs: 8_000_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[1, 2_000_000, 8_000_000]]), label: 'single-bf0-kf',
  });
  await exportAndVerifyNumbered(['num-cam1.mp4'], { parts: [{ startUs: 1_300_000, endUs: 7_700_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[1, 1_300_000, 7_700_000]]), label: 'single-bf0-nonkf',
  });
  await exportAndVerifyNumbered(['num-cam1.mp4'], { parts: [{ startUs: 1_010_000, endUs: 5_000_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[1, 1_010_000, 5_000_000]]), label: 'single-bf0-subhalf-t0-keep',
  });
  await exportAndVerifyNumbered(['num-cam1.mp4'], { parts: [{ startUs: 1_020_000, endUs: 5_000_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[1, 1_020_000, 5_000_000]]), label: 'single-bf0-subhalf-t0-snap',
  });
  await exportAndVerifyNumbered(['num-cam1.mp4'], {
    parts: [{ startUs: 0, endUs: 1_450_000 }, { startUs: 2_500_000, endUs: 7_050_000 }],
  }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[1, 0, 1_450_000], [1, 2_500_000, 7_050_000]]), label: 'single-bf0-halftick-1.45s',
  });

  // 2. Single file, bf=3 (-bf 3 -g 60, B-pyramid max_num_reorder_frames=2): keyframe + non-keyframe cuts (bridge SPS reorder/DPB patch).
  await exportAndVerifyNumbered(['num-b3.mp4'], { parts: [{ startUs: 2_000_000, endUs: 10_000_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[3, 2_000_000, 10_000_000]]), label: 'single-bf3-kf',
  });
  await exportAndVerifyNumbered(['num-b3.mp4'], { parts: [{ startUs: 6_733_333, endUs: 11_500_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[3, 6_733_333, 11_500_000]]), label: 'single-bf3-nonkf-6.733',
  });
  await exportAndVerifyNumbered(['num-b3.mp4'], { parts: [{ startUs: 8_161_000, endUs: 12_000_000 }] }, {
    expectCopied: true, expectFrames: expectedNumberedFrames([[3, 8_161_000, 12_000_000]]), label: 'single-bf3-nonkf-8.161',
  });

  // 3. Two files joined: multi-cam contiguous switches (next part starts at previous end!) + same file used twice + bf=3/bf=0 mix.
  await exportAndVerifyNumbered(['num-cam1.mp4', 'num-cam2.mp4'], {
    canvas: { width: 640, height: 360, fps: 30 },
    parts: [
      { file: 1, startUs: 0, endUs: 4_000_000 },
      { file: 2, startUs: 4_000_000, endUs: 8_000_000 },
      { file: 1, startUs: 8_000_000, endUs: 12_000_000 },
    ],
  }, {
    expectCopied: true,
    expectFrames: expectedNumberedFrames([[1, 0, 4_000_000], [2, 4_000_000, 8_000_000], [1, 8_000_000, 12_000_000]]),
    label: 'twofile-multicam-contiguous-kf',
  });
  await exportAndVerifyNumbered(['num-cam1.mp4', 'num-cam2.mp4'], {
    canvas: { width: 640, height: 360, fps: 30 },
    parts: [
      { file: 1, startUs: 1_300_000, endUs: 5_100_000 },
      { file: 2, startUs: 5_100_000, endUs: 9_700_000 },
    ],
  }, {
    expectCopied: true,
    expectFrames: expectedNumberedFrames([[1, 1_300_000, 5_100_000], [2, 5_100_000, 9_700_000]]),
    label: 'twofile-multicam-contiguous-nonkf',
  });
  await exportAndVerifyNumbered(['num-cam1.mp4', 'num-cam2.mp4'], {
    canvas: { width: 640, height: 360, fps: 30 },
    parts: [
      { file: 1, startUs: 0, endUs: 3_000_000 },
      { file: 1, startUs: 3_000_000, endUs: 6_000_000 },
      { file: 2, startUs: 1_500_000, endUs: 5_500_000 },
    ],
  }, {
    expectCopied: true,
    expectFrames: expectedNumberedFrames([[1, 0, 6_000_000], [2, 1_500_000, 5_500_000]]),
    label: 'twofile-samefile-twice-and-switch',
  });
  await exportAndVerifyNumbered(['num-b3.mp4', 'num-cam2.mp4'], {
    canvas: { width: 640, height: 360, fps: 30 },
    parts: [
      { file: 1, startUs: 1_300_000, endUs: 5_500_000 },
      { file: 2, startUs: 2_500_000, endUs: 6_500_000 },
    ],
  }, {
    expectCopied: true,
    expectFrames: expectedNumberedFrames([[3, 1_300_000, 5_500_000], [2, 2_500_000, 6_500_000]]),
    label: 'twofile-bf3-plus-bf0-nonkf',
  });

  // 4. Interlaced H.264 (frame_mbs_only_flag=0): non-keyframe cut MUST refuse smart-cut and re-encode cleanly.
  const interPlan = await plan('num-interlaced.mp4', { parts: [{ startUs: 500_000, endUs: 5_500_000 }] });
  assert.equal(interPlan.possible, false, `interlaced non-kf plan should refuse copy: ${JSON.stringify(interPlan)}`);
  const interOut = await exportAndVerifyNumbered(['num-interlaced.mp4'], { parts: [{ startUs: 500_000, endUs: 5_500_000 }] }, {
    expectCopied: false, label: 'interlaced-nonkf-fallback',
  });
  assert.equal(interOut.decoded.length, 150, `interlaced fallback frame count=${interOut.decoded.length}`);

  // 5. Truncated faststart MP4 (cut past truncation point) MUST copy only the intact prefix cleanly without writing the trailing half-packet (#217).
  const { stdout: pktsJson } = await run('ffprobe', [
    '-v', 'error', '-select_streams', 'v:0', '-show_packets', '-show_entries', 'packet=pts_time,pos,size', '-of', 'json', at('num-b3.mp4'),
  ]);
  const b3Pkts = JSON.parse(pktsJson).packets;
  const at723 = b3Pkts.find((p) => Number(p.pts_time) >= 7.23);
  assert.ok(at723 && Number(at723.pos) > 0, 'expected packet at >= 7.23s');
  const b3Bytes = await readFile(at('num-b3.mp4'));
  await writeFile(at('num-b3-trunc.mp4'), b3Bytes.subarray(0, Number(at723.pos) + 100));
  const truncOut = await exportAndVerifyNumbered(['num-b3-trunc.mp4'], { parts: [{ startUs: 1_310_000, endUs: 8_770_000 }] }, {
    expectCopied: true, label: 'truncated-b3-smart-copy',
  });
  assert.ok(truncOut.decoded.length >= 170, `truncated smart-cut should decode intact prefix cleanly, got ${truncOut.decoded.length}`);

  // 6. Corrupt AVCC NAL length inside a copied packet MUST fall back cleanly to re-encoding.
  const midPkt = b3Pkts.find((p) => Number(p.pts_time) >= 4.5 && Number(p.size) >= 16);
  const badNalBytes = Buffer.from(b3Bytes);
  badNalBytes.writeUInt32BE(0x7fffffff, Number(midPkt.pos));
  await writeFile(at('num-b3-badnal.mp4'), badNalBytes);
  const badNalOut = await exportAndVerifyNumbered(['num-b3-badnal.mp4'], { parts: [{ startUs: 1_300_000, endUs: 8_500_000 }] }, {
    expectCopied: false, label: 'bad-nal-len-fallback',
  });
  assert.ok(badNalOut.decoded.length >= 180, `bad-nal fallback should decode cleanly, got ${badNalOut.decoded.length}`);

  // 7. Regression: ultra-low-bitrate 720p30 bf=3 clip MUST NOT drop bridge frames in WebCodecs encoder (quality mode + count check).
  await makeNumberedH264(at('num-lowbr-720p.mp4'), {
    fileId: 1, frames: 360, gop: 60, bf: 3, width: 1280, height: 720, crf: 28, preset: 'medium', audioBitRate: '64k', lowMotion: true,
  });
  const lowParts = [[1, 0, Math.round(105.5e6 / 30)], [1, Math.round(219.5e6 / 30), 12_000_000]];
  await exportAndVerifyNumbered(['num-lowbr-720p.mp4'], {
    parts: lowParts.map(([, startUs, endUs]) => ({ startUs, endUs })),
  }, {
    expectCopied: true, expectFrames: expectedNumberedFrames(lowParts), width: 1280, height: 720, label: 'lowbr-720p-bf3-cut',
  });
  await exportAndVerifyNumbered(['num-lowbr-720p.mp4'], {
    parts: [{ startUs: Math.round(180.5e6 / 30), endUs: 12_000_000 }],
  }, {
    expectCopied: true,
    expectFrames: expectedNumberedFrames([[1, Math.round(180.5e6 / 30), 12_000_000]]),
    width: 1280, height: 720, label: 'lowbr-720p-bf3-180.5',
  });

  // 8. Regression: multi-file join where File 1 has reorder=0 (Baseline 29.97fps) and File 2 has reorder=2 (High bf=3).
  // Bridge SPS must pre-scan all inputs so FFmpeg decodes every single packet (decoded === packetCount, zero drops).
  await Promise.all([
    makeNumberedH264(at('num-base2997.mp4'), { fileId: 1, frames: 300, gop: 60, bf: 0, fps: 30000 / 1001, fpsArg: '30000/1001', profile: 'baseline', audioHz: 440 }),
    makeNumberedH264(at('num-b3-2997.mp4'), { fileId: 2, frames: 300, gop: 60, bf: 3, fps: 30000 / 1001, fpsArg: '30000/1001', profile: 'high', audioHz: 660 }),
  ]);
  await exportAndVerifyNumbered(['num-base2997.mp4', 'num-b3-2997.mp4'], {
    canvas: { width: 640, height: 360, fps: 30000 / 1001 },
    parts: [
      { file: 1, startUs: 1_518_954, endUs: 3_131_707 },
      { file: 2, startUs: 5_227_685, endUs: 8_811_544 },
    ],
  }, {
    expectCopied: true,
    strictNull: false, // arbitrary microsecond cuts on 29.97fps create VFR seam durations so ffmpeg -f null's default CFR resampler drifts; decodeNumbered still runs -xerror -fps_mode passthrough on every frame
    expectFrames: expectedNumberedFrames([[1, 1_518_954, 3_131_707], [2, 5_227_685, 8_811_544]], 30000 / 1001),
    label: 'join-base2997-then-b3-nonkf',
  });
  await exportAndVerifyNumbered(['num-base2997.mp4', 'num-b3-2997.mp4'], {
    canvas: { width: 640, height: 360, fps: 30000 / 1001 },
    parts: [
      { file: 1, startUs: 0, endUs: 4_004_000 },
      { file: 2, startUs: 4_004_000, endUs: 8_008_000 },
    ],
  }, {
    expectCopied: true,
    expectFrames: expectedNumberedFrames([[1, 0, 4_004_000], [2, 4_004_000, 8_008_000]], 30000 / 1001),
    label: 'join-base2997-then-b3-kf',
  });

  // 9. Regression: multi-file join mixing a stream without `bitstream_restriction_flag` (bf=1) and one with reorder=2 (bf=3).
  // Bridge SPS must keep explicit `bitstream_restriction_flag=1` with global max reorder/DPB across all 5 interleaved parts.
  await makeNumberedH264(at('num-b1-raw.mp4'), { fileId: 1, frames: 360, gop: 60, bf: 1, audioHz: 440 });
  await stripMp4BitstreamRestriction(at('num-b1-raw.mp4'), at('num-b1-nobr.mp4'));
  await exportAndVerifyNumbered(['num-b1-nobr.mp4', 'num-b3.mp4'], {
    canvas: { width: 640, height: 360, fps: 30 },
    parts: [
      { file: 1, startUs: 4_418_268, endUs: 5_090_636 },
      { file: 2, startUs: 4_128_086, endUs: 6_894_947 },
      { file: 1, startUs: 165_729, endUs: 817_018 },
      { file: 1, startUs: 2_543_950, endUs: 3_090_385 },
      { file: 2, startUs: 2_162_857, endUs: 2_571_799 },
    ],
  }, {
    expectCopied: true,
    strictNull: false, // 5 arbitrary microsecond joins can land <0.5 frame before next part on copied B-frame refs
    label: 'join-nobr-plus-b3-5parts',
  });

  // 10. Regression: B-frame (bf=1 and bf=3) multi-cut where part 1 ends <0.5 frame past a reference P-frame MUST stay copied (zero spurious JOIN_OPEN fallback).
  for (const [src, endUs, tag] of [
    ['num-b1-raw.mp4', 3_041_333, 'b1-3.041'],
    ['num-b1-raw.mp4', 3_241_333, 'b1-3.241'],
    ['num-b1-raw.mp4', 3_641_333, 'b1-3.641'],
    ['num-b3.mp4', 3_041_333, 'b3-3.041'],
    ['num-b3.mp4', 3_441_333, 'b3-3.441'],
  ]) {
    const out = await exportAndVerifyNumbered([src], {
      parts: [{ startUs: 1_200_000, endUs }, { startUs: 6_000_000, endUs: 9_100_000 }],
    }, {
      expectCopied: true, strictNull: false, label: `bframe-subhalf-tail-${tag}`,
    });
    assert.ok(out.decoded.length >= 145, `${tag}: unexpected decoded count ${out.decoded.length}`);
  }
});

test('an AVI with B pictures can be cut at any of them, and only those around the cut are made anew', async () => {
  await makeNumberedH264(at('num-b3-as-mp4.mp4'), { fileId: 3, frames: 240, gop: 60, bf: 3, audioHz: 520 });
  await ffmpeg('-i', at('num-b3-as-mp4.mp4'), '-c', 'copy', at('num-b3.avi'));
  const later = 2e6 / 30; // a decoder holds back two; see above
  for (const [label, ...parts] of [
    ['whole', [0, 8e6 + later]],
    ['from a key picture on', [2e6 + later, 5e6]],
    ['from another one on', [1.3e6, 5.5e6]],
    ['to the last one', [3.1e6, 8e6 + later]],
    ['three parts', [0, 1.7e6], [6.5e6, 8e6 + later], [3.1e6, 4.6e6]],
  ]) {
    const out = await exportAndVerifyNumbered(['num-b3.avi'], edit(parts), {
      expectCopied: true, expectFrames: expectedNumberedFrames(parts.map(([from, until]) => [3, Math.max(0, from - later), until - later])), label: `AVI, ${label}`,
    });
    assert.ok(out.plan.encodedUs < 3e6, `AVI, ${label}: ${JSON.stringify(out.plan)}`);
    if (label !== 'whole') continue;
    // What was made says of each picture when it is shown, and is copied as well.
    await exportAndVerifyNumbered([basename(out.path)], {}, { expectCopied: true, expectFrames: expectedNumberedFrames([[3, 0, 8e6]]), label: 'the MP4 made of the AVI' });
  }
});

test('an AVI with B pictures keeps those that no title lies over, and all of them where they belong', async () => {
  await makeNumberedH264(at('num-title-as-mp4.mp4'), { fileId: 3, frames: 240, gop: 60, bf: 3, audioHz: 520 });
  await ffmpeg('-i', at('num-title-as-mp4.mp4'), '-c', 'copy', '-bsf:v', 'h264_mp4toannexb', '-tag:v', 'H264', at('num-title.avi')); // start codes, as most programs write it
  const later = 2e6 / 30;
  const first = Array.from({ length: 2 }, () => ({ fileId: 3, frameIdx: 0 })); // shown from the beginning on, not from its own time on
  for (const [label, titles, held, ...parts] of [
    ['in the middle', [[3e6, 5e6]], [], [0, 8e6 + later]],
    ['at the beginning', [[0, 1e6]], first, [0, 8e6 + later]],
    ['at the end', [[6.5e6, 8e6 + later]], [], [0, 8e6 + later]],
    ['two, and cut', [[0.2e6, 0.6e6], [5e6, 5.4e6]], [], [1.3e6, 8e6 + later]],
  ]) {
    const out = await exportAndVerifyNumbered(['num-title.avi'], edit(parts), {
      titles, expectFrames: [...held, ...expectedNumberedFrames(parts.map(([from, until]) => [3, Math.max(0, from - later), until - later]))], label: `AVI with a title, ${label}`,
    });
    assert.equal(out.patch, true, label);
    assert.ok(out.plan.encodedUs < 5e6, `${label}: ${JSON.stringify(out.plan)}`);
  }
});

test('frame-by-frame GOP cut-in and cut-out sweep across both low-bitrate and high-bitrate 720p30 bf=3 numbered clips', async () => {
  const gop = 30;
  const totalFrames = 180;
  const fps = 30;
  await Promise.all([
    makeNumberedH264(at('num-sweep-lowbr.mp4'), {
      fileId: 1, frames: totalFrames, gop, bf: 3, width: 1280, height: 720, crf: 30, preset: 'medium', audioBitRate: '64k', lowMotion: true,
    }),
    makeNumberedH264(at('num-sweep-highbr.mp4'), {
      fileId: 2, frames: totalFrames, gop, bf: 3, width: 1280, height: 720, crf: 22, preset: 'ultrafast', audioBitRate: '128k', highDetail: true,
    }),
  ]);
  const [lowStat, highStat] = await Promise.all([stat(at('num-sweep-lowbr.mp4')), stat(at('num-sweep-highbr.mp4'))]);
  assert.ok(lowStat.size >= 50_000 && lowStat.size <= 450_000, `expected low-bitrate clip in 50-450 KB, got ${lowStat.size}`);
  assert.ok(highStat.size >= 2_000_000 && highStat.size <= 25_000_000, `expected high-bitrate clip in 2-25 MB, got ${highStat.size}`);

  // Verify exported MP4 files concurrently with bounded parallelism while Chrome exports the next cut position.
  const verifyExport = async ({ outPath, remuxPath, expectFrames, label }) => {
    const { stderr: rErr } = await ffmpeg('-i', outPath, '-c', 'copy', remuxPath);
    assert.equal(rErr.toString(), '', `${label}: remux stderr`);
    const { stderr: nErr } = await ffmpeg('-xerror', '-i', remuxPath, '-f', 'null', '-');
    assert.equal(nErr.toString(), '', `${label}: ffmpeg -xerror -f null stderr`);
    const { stdout: nbOut } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0', '-count_packets', '-show_entries', 'stream=nb_read_packets', '-of', 'csv=p=0', remuxPath,
    ]);
    const packetCount = Number(nbOut.toString().trim());
    const decoded = await decodeNumbered(remuxPath, 1280, 720);
    assert.equal(decoded.length, packetCount, `${label}: decoded ${decoded.length} != packets ${packetCount}`);
    assert.equal(decoded.length, expectFrames.length, `${label}: frame count ${decoded.length} != expected ${expectFrames.length}`);
    assert.ok(decoded[0].ptsMs <= 1.0, `${label}: leading gap pts=${decoded[0].ptsMs.toFixed(2)}ms`);
    for (let i = 0; i < expectFrames.length; i++) {
      if (i > 0) assert.ok(decoded[i].ptsMs > decoded[i - 1].ptsMs, `${label}: non-monotonic pts at ${i}`);
      assert.deepEqual(
        [decoded[i].fileId, decoded[i].frameIdx],
        [expectFrames[i].fileId, expectFrames[i].frameIdx],
        `${label}: frame ${i} mismatch (got f${decoded[i].fileId}#${decoded[i].frameIdx}, want f${expectFrames[i].fileId}#${expectFrames[i].frameIdx})`,
      );
    }
    await Promise.all([rm(outPath, { force: true }), rm(remuxPath, { force: true })]);
  };

  const pending = new Set();
  let firstErr = null;
  const enqueueVerify = async (task) => {
    if (firstErr) throw firstErr;
    while (pending.size >= 4) {
      await Promise.race(pending).catch(() => {});
      if (firstErr) throw firstErr;
    }
    const p = verifyExport(task).catch((err) => {
      firstErr ??= err;
    });
    pending.add(p);
    p.finally(() => pending.delete(p));
  };

  for (const [fileName, fileId, tag] of [
    ['num-sweep-lowbr.mp4', 1, 'lowbr'],
    ['num-sweep-highbr.mp4', 2, 'highbr'],
  ]) {
    // Build all 60 cut specs across a full 30-frame GOP: every cut-in frame 0..29 AND every cut-out frame 0..29.
    const specs = [];
    for (let k = 0; k < gop; k++) {
      const startUs = Math.round(((gop + k) * 1e6) / fps);
      specs.push({
        label: `${tag}-cutin-f${gop + k}`,
        editSpec: { parts: [{ startUs, endUs: 6_000_000 }] },
        expectFrames: expectedNumberedFrames([[fileId, startUs, 6_000_000]], fps),
      });
    }
    for (let k = 0; k < gop; k++) {
      const endUs = Math.round(((gop * 2 + k) * 1e6) / fps);
      specs.push({
        label: `${tag}-cutout-f${gop * 2 + k}`,
        editSpec: { parts: [{ startUs: 0, endUs }, { startUs: 4_000_000, endUs: 6_000_000 }] },
        expectFrames: expectedNumberedFrames([[fileId, 0, endUs], [fileId, 4_000_000, 6_000_000]], fps),
      });
    }
    // Open the file once per clip and sweep all 60 cut positions.
    const mId = await page.run(async (name) => {
      window._sweepMedia = await load(name);
      return true;
    }, fileName);
    assert.equal(mId, true);
    try {
      for (const spec of specs) {
        const r = await page.run(async (editSpec) => {
          const { file, ...done } = await window._sweepMedia.export(editSpec, { sink: 'memory' });
          const b64 = await new Promise((resolve) => {
            const fr = new FileReader();
            fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
            fr.readAsDataURL(file);
          });
          return { ...done, b64 };
        }, spec.editSpec);
        assert.equal(r.copied, true, `${spec.label}: expected smart-cut copy, fellBack=${r.fellBack}`);
        assert.equal(r.fellBack, null, `${spec.label}: unexpected fellBack=${r.fellBack}`);
        const id = ++made;
        const outPath = at(`sweep-${id}.mp4`);
        const remuxPath = at(`sweep-remux-${id}.mp4`);
        await writeFile(outPath, Buffer.from(r.b64, 'base64'));
        await enqueueVerify({ outPath, remuxPath, expectFrames: spec.expectFrames, label: spec.label });
      }
      await Promise.all(pending);
      if (firstErr) throw firstErr;
    } finally {
      await page.run(async () => {
        await window._sweepMedia?.close();
        window._sweepMedia = null;
      });
    }
  }
});

test('studio-range I420 mislabelled as full range keeps its levels, both in a whole export and at a cut', async () => {
  const name = 'num-range.mp4';
  await makeNumberedH264(at(name), {
    fileId: 1, frames: 180, gop: 60, bf: 3,
    extraVideoArgs: ['-x264-params', 'colorprim=bt709:transfer=bt709:colormatrix=bt709'],
  });
  for (const copy of ['never', 'auto']) {
    const out = await page.run(async (name, copy) => {
      const engine = faulty();
      try {
        for (const worker of ['screen', 'exporter']) engine.fail(worker, { fault: 'range', fullRange: true, always: true });
        // High gives pictures out of order, so the bridge retries with Baseline. Both mislabel I420.
        if (copy === 'auto') engine.fail('exporter', { fault: 'reorder' });
        const media = await engine.open(await bytes(name));
        const edit = { parts: [{ startUs: 1_000_000, endUs: 5_000_000 }] };
        try {
          const planned = [(await media.plan(edit)).copy.possible, (await media.plan(edit)).copy.possible];
          const { file, copied, encodedBy, fellBack } = await media.export(edit, { sink: 'memory', copy });
          const data = await new Promise((resolve) => {
            const reader = new FileReader();
            reader.onload = () => resolve(reader.result.split(',')[1]);
            reader.readAsDataURL(file);
          });
          return { planned, copied, encodedBy, fellBack, data };
        } finally {
          await media.close();
        }
      } finally {
        engine.close();
      }
    }, name, copy);
    const data = Buffer.from(out.data, 'base64');
    const dst = at(`range-${copy}.mp4`);
    await writeFile(dst, data);
    if (copy === 'auto') {
      assert.deepEqual(out.planned, [true, true]);
      assert.equal(out.copied, true, out.fellBack ?? 'only the ends need encoding');
    } else {
      assert.equal(out.encodedBy, 'browser');
      assert.equal(out.copied, false);
    }
    const box = data.indexOf('colrnclx');
    assert.ok(box >= 0 && (data[box + 14] & 128) === 0, `MP4 range with copy=${copy}`);
    const avcc = data.indexOf('avcC');
    assert.ok(avcc >= 0);
    assert.equal(h264SpsInfo(data.subarray(avcc + 4))?.fullRange, false, `avcC range with copy=${copy}`);
    const { stdout } = await ffmpeg('-i', dst, '-map', '0:v', '-c', 'copy', '-bsf:v', 'h264_mp4toannexb', '-f', 'h264', '-');
    let headers = 0;
    for (let i = stdout.indexOf('\0\0\x01'); i >= 0; i = stdout.indexOf('\0\0\x01', i + 3)) {
      if ((stdout[i + 3] & 31) !== 7) continue;
      assert.equal(h264SpsInfo(stdout.subarray(i, i + 256))?.fullRange, false, `SPS ${++headers} with copy=${copy}`);
    }
    assert.ok(headers >= 2);
    const ids = (await decodeNumbered(dst)).map(({ fileId, frameIdx }) => ({ fileId, frameIdx }));
    assert.deepEqual(ids, expectedNumberedFrames([[1, 1_000_000, 5_000_000]]));
  }
});

test('always-on frame-count and timestamp integrity gates catch silent encoder drops and bad timestamps on both smart-cut and full re-encode', async () => {
  await makeNumberedH264(at('num-gate.mp4'), { fileId: 1, frames: 180, gop: 60, bf: 3, audioHz: 440 });

  const runFaulted = async (editSpec, options, fault) => {
    const r = await page.run(async ({ name, editSpec, options, fault }) => {
      const own = faulty();
      try {
        own.fail('exporter', { ...fault, width: 640 });
        const media = await own.open(await bytes(name));
        try {
          const { file, ...done } = await media.export(editSpec, { sink: 'memory', ...options });
          const b64 = await new Promise((resolve) => {
            const fr = new FileReader();
            fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
            fr.readAsDataURL(file);
          });
          return { ...done, b64 };
        } finally {
          await media.close();
        }
      } finally {
        own.close();
      }
    }, { name: 'num-gate.mp4', editSpec, options, fault });
    const outPath = at(`gate-out-${++made}.mp4`);
    await writeFile(outPath, Buffer.from(r.b64, 'base64'));
    const { stderr: nErr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
    assert.equal(nErr.toString(), '', `gate ${fault.fault}: ffmpeg -xerror stderr`);
    const info = await streams(outPath);
    const decoded = await decodeNumbered(outPath, 640, 360);
    return { ...r, ...info, decoded };
  };

  const smartEdit = { parts: [{ startUs: 1_000_000, endUs: 5_000_000 }] };
  const expectedSmart = expectedNumberedFrames([[1, 1_000_000, 5_000_000]], 30);

  // 1. Smart-cut bridge silently drops a frame -> bridge gate catches it, falls back cleanly to full re-encode with H.264 and all 120 frames intact.
  const bridgeDrop = await runFaulted(smartEdit, {}, { fault: 'drop', at: 5 });
  assert.equal(bridgeDrop.copied, false, `bridge drop must fall back: ${JSON.stringify(bridgeDrop.fellBack)}`);
  assert.equal(bridgeDrop.encodedBy, 'browser', `bridge drop fallback must stay H.264 browser encoder, got ${bridgeDrop.encodedBy}`);
  assert.equal(bridgeDrop.video.codec_name, 'h264', `bridge drop fallback codec must be h264, got ${bridgeDrop.video.codec_name}`);
  assert.match(bridgeDrop.fellBack ?? '', /bridge frame mismatch/, `unexpected bridge drop fellBack: ${bridgeDrop.fellBack}`);
  assert.equal(bridgeDrop.decoded.length, expectedSmart.length, `bridge drop fallback frame count ${bridgeDrop.decoded.length} != ${expectedSmart.length}`);

  // 2. Smart-cut bridge emits an unexpected timestamp -> bridge gate catches it, falls back cleanly to full re-encode with H.264 and all 120 frames intact.
  const bridgeBadTs = await runFaulted(smartEdit, {}, { fault: 'badts', at: 5 });
  assert.equal(bridgeBadTs.copied, false, `bridge badts must fall back: ${JSON.stringify(bridgeBadTs.fellBack)}`);
  assert.equal(bridgeBadTs.encodedBy, 'browser', `bridge badts fallback must stay H.264 browser encoder, got ${bridgeBadTs.encodedBy}`);
  assert.equal(bridgeBadTs.video.codec_name, 'h264', `bridge badts fallback codec must be h264, got ${bridgeBadTs.video.codec_name}`);
  assert.match(bridgeBadTs.fellBack ?? '', /bridge frame timestamp mismatch/, `unexpected bridge badts fellBack: ${bridgeBadTs.fellBack}`);
  assert.equal(bridgeBadTs.decoded.length, expectedSmart.length, `bridge badts fallback frame count ${bridgeBadTs.decoded.length} != ${expectedSmart.length}`);

  // 3. Regular re-encode (copy: 'never') browser VideoEncoder drops one frame -> retries another H.264 config (NOT MPEG-4), output is H.264 with all 120 frames.
  const encDropRetry = await runFaulted(smartEdit, { copy: 'never' }, { fault: 'drop', at: 5 });
  assert.equal(encDropRetry.copied, false);
  assert.equal(encDropRetry.encodedBy, 'browser', `one-shot drop must retry H.264 instead of dropping to ffmpeg, got ${encDropRetry.encodedBy}`);
  assert.equal(encDropRetry.video.codec_name, 'h264', `one-shot drop output must be h264, got ${encDropRetry.video.codec_name}`);
  assert.match(encDropRetry.fellBack ?? '', /video encoder frame mismatch/, `unexpected transcode drop fellBack: ${encDropRetry.fellBack}`);
  assert.equal(encDropRetry.decoded.length, expectedSmart.length, `transcode drop retry frame count ${encDropRetry.decoded.length} != ${expectedSmart.length}`);

  // 4. Regular re-encode (copy: 'never') browser VideoEncoder persistently drops frames across all H.264 configs -> exhausts H.264 ladder and falls back to FFmpeg with all 120 frames.
  const encDropAlways = await runFaulted(smartEdit, { copy: 'never' }, { fault: 'drop', at: 5, always: true });
  assert.equal(encDropAlways.copied, false);
  assert.equal(encDropAlways.encodedBy, 'ffmpeg', `persistent drop must eventually fall back to ffmpeg, got ${encDropAlways.encodedBy}`);
  assert.match(encDropAlways.fellBack ?? '', /video encoder frame mismatch/, `unexpected persistent drop fellBack: ${encDropAlways.fellBack}`);
  assert.equal(encDropAlways.decoded.length, expectedSmart.length, `persistent drop fallback frame count ${encDropAlways.decoded.length} != ${expectedSmart.length}`);

  // 5. Regular re-encode (copy: 'never') browser VideoEncoder returns timestamps jittered by +1 us on every chunk -> frame-index check accepts them with H.264 and zero fallback.
  const encJitter = await runFaulted(smartEdit, { copy: 'never' }, { fault: 'badts', every: true, delta: 1 });
  assert.equal(encJitter.copied, false);
  assert.equal(encJitter.encodedBy, 'browser', `+1 us jitter must stay on browser H.264, got ${encJitter.encodedBy}`);
  assert.equal(encJitter.fellBack, null, `+1 us jitter must not trigger fallback, got ${encJitter.fellBack}`);
  assert.equal(encJitter.video.codec_name, 'h264', `+1 us jitter output must be h264, got ${encJitter.video.codec_name}`);
  assert.equal(encJitter.decoded.length, expectedSmart.length, `+1 us jitter frame count ${encJitter.decoded.length} != ${expectedSmart.length}`);

  // 6. Regular re-encode (copy: 'never') browser VideoEncoder emits a genuinely wrong frame timestamp (+1s) -> catches mismatch, retries H.264, output is H.264 with all 120 frames.
  const encBadTs = await runFaulted(smartEdit, { copy: 'never' }, { fault: 'badts', at: 5, delta: 1_000_000 });
  assert.equal(encBadTs.copied, false);
  assert.equal(encBadTs.encodedBy, 'browser', `one-shot badts must retry H.264, got ${encBadTs.encodedBy}`);
  assert.equal(encBadTs.video.codec_name, 'h264', `one-shot badts output must be h264, got ${encBadTs.video.codec_name}`);
  assert.match(encBadTs.fellBack ?? '', /video encoder frame index mismatch/, `unexpected transcode badts fellBack: ${encBadTs.fellBack}`);
  assert.equal(encBadTs.decoded.length, expectedSmart.length, `transcode badts retry frame count ${encBadTs.decoded.length} != ${expectedSmart.length}`);

  // 7a. Real expansion in plan(): the encoder turns studio range into full range and the SPS agrees ->
  // plan() refuses smart-cut with because:'cut' (and caches it per engine), while keyframe-aligned cuts still copy.
  const planRange = await page.run(async ({ name, smartEdit }) => {
    const own = faulty();
    try {
      own.fail('screen', { fault: 'range', fullRange: true, expand: true, at: 2 }); // behind the one that tells the order
      const media = await own.open(await bytes(name));
      try {
        const smart1 = await media.plan(smartEdit);
        const kf = await media.plan({ parts: [{ startUs: 2_000_000, endUs: 4_000_000 }] });
        const smart2 = await media.plan(smartEdit);
        return { smart1: smart1.copy, kf: kf.copy, smart2: smart2.copy };
      } finally {
        await media.close();
      }
    } finally {
      own.close();
    }
  }, { name: 'num-gate.mp4', smartEdit });
  assert.equal(planRange.smart1.possible, false, `plan must refuse full-range bridge encoder: ${JSON.stringify(planRange.smart1)}`);
  assert.equal(planRange.smart1.because, 'cut', `plan mismatch because must be 'cut': ${JSON.stringify(planRange.smart1)}`);
  assert.equal(planRange.kf.possible, true, `keyframe-aligned cut must still copy when bridge encoder mismatches range: ${JSON.stringify(planRange.kf)}`);
  assert.equal(planRange.kf.encodedUs, 0);
  assert.equal(planRange.smart2.possible, false, `cached probe must keep refusing smart-cut: ${JSON.stringify(planRange.smart2)}`);
  assert.equal(planRange.smart2.because, 'cut');

  // 7b. Bridge colour range mismatch on decoder-side only (as in Safari): VideoEncoder preserves range on synthetic I420,
  // while VideoDecoder outputs fullRange:true -> plan() routes bridge decode to WASM FFmpeg (possible:true) and export copies cleanly!
  const planDecodeRange = await page.run(async ({ name, smartEdit }) => {
    const own = faulty();
    try {
      own.fail('screen', { fault: 'full-range-decode' });
      const media = await own.open(await bytes(name));
      try {
        const smart = await media.plan(smartEdit);
        const kf = await media.plan({ parts: [{ startUs: 2_000_000, endUs: 4_000_000 }] });
        const { file, ...done } = await media.export(smartEdit, { sink: 'memory' });
        const b64 = await new Promise((resolve) => {
          const fr = new FileReader();
          fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
          fr.readAsDataURL(file);
        });
        return { smart: smart.copy, kf: kf.copy, done, b64 };
      } finally {
        await media.close();
      }
    } finally {
      own.close();
    }
  }, { name: 'num-gate.mp4', smartEdit });
  assert.equal(planDecodeRange.smart.possible, true, `plan must route full-range bridge decoder to WASM FFmpeg: ${JSON.stringify(planDecodeRange.smart)}`);
  assert.ok(planDecodeRange.smart.encodedUs > 0, `expected bridged encodedUs > 0: ${JSON.stringify(planDecodeRange.smart)}`);
  assert.equal(planDecodeRange.kf.possible, true, `keyframe-aligned cut must still copy: ${JSON.stringify(planDecodeRange.kf)}`);
  assert.equal(planDecodeRange.kf.encodedUs, 0);
  assert.equal(planDecodeRange.done.copied, true, `Safari-like decoder range fallback must copy via WASM FFmpeg: fellBack=${planDecodeRange.done.fellBack}`);
  assert.equal(planDecodeRange.done.fellBack, null, `unexpected fellBack=${planDecodeRange.done.fellBack}`);
  const safariPath = at(`gate-safari-dec-${++made}.mp4`);
  await writeFile(safariPath, Buffer.from(planDecodeRange.b64, 'base64'));
  const { stderr: safariErr } = await ffmpeg('-xerror', '-i', safariPath, '-f', 'null', '-');
  assert.equal(safariErr.toString(), '', `Safari-like bridge decode ffmpeg -xerror stderr`);
  const safariDecoded = await decodeNumbered(safariPath, 640, 360);
  assert.equal(safariDecoded.length, expectedSmart.length, `Safari-like bridge decode frame count ${safariDecoded.length} != ${expectedSmart.length}`);
  for (let i = 0; i < expectedSmart.length; i++) {
    assert.deepEqual([safariDecoded[i].fileId, safariDecoded[i].frameIdx], [expectedSmart[i].fileId, expectedSmart[i].frameIdx], `Safari-like bridge frame ${i} mismatch`);
  }

  // 8. Export-time bridge colour range gate: probe passes (keyframes #1 for the order, #2 seed + #3 round-trip untouched), real bridge keyframe (#4)
  // emits full-range SPS -> BridgeCoder catches the mismatch, aborts copy, and falls back cleanly to full H.264 re-encode.
  const bridgeRange = await runFaulted(smartEdit, {}, { fault: 'range', fullRange: true, at: 4 });
  assert.equal(bridgeRange.copied, false, `bridge range mismatch must fall back: ${JSON.stringify(bridgeRange.fellBack)}`);
  assert.equal(bridgeRange.encodedBy, 'browser', `bridge range fallback must stay H.264 browser encoder, got ${bridgeRange.encodedBy}`);
  assert.equal(bridgeRange.video.codec_name, 'h264', `bridge range fallback codec must be h264, got ${bridgeRange.video.codec_name}`);
  assert.match(bridgeRange.fellBack ?? '', /^cut:.*bridge colour range mismatch/, `unexpected bridge range fellBack: ${bridgeRange.fellBack}`);
  assert.equal(bridgeRange.decoded.length, expectedSmart.length, `bridge range fallback frame count ${bridgeRange.decoded.length} != ${expectedSmart.length}`);
});

test('plan and export report encodedUs for keyframe, bridged, single-GOP, and joined copies', async () => {
  // 8s H.264 clips at 30 fps with exact 2s closed GOPs (keyframes at 0, 2s, 4s, 6s) and B-frames so mid-GOP ends need tail bridges.
  for (const [name, freq] of [['enc-us-1.mp4', 440], ['enc-us-2.mp4', 660]]) {
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=640x360:r=30:d=8',
      '-f', 'lavfi', '-i', `sine=f=${freq}:r=48000:d=8`,
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-profile:v', 'high', '-preset', 'veryfast',
      '-g', '60', '-keyint_min', '60', '-sc_threshold', '0', '-bf', '2', '-x264-params', 'open-gop=0:b-adapt=0',
      '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at(name),
    );
  }
  const r = await page.run(async () => {
    const [b1, b2] = await Promise.all([
      fetch('/media/enc-us-1.mp4').then((x) => x.blob()),
      fetch('/media/enc-us-2.mp4').then((x) => x.blob()),
    ]);
    const m1 = await window.engine.open(b1);
    const m2 = await window.engine.open(b2);
    const joined = await window.engine.join({ 1: m1, 2: m2 });
    const run = async (media, edit, opts = {}) => {
      const plan = await media.plan(edit, opts);
      const out = await media.export(edit, opts);
      const res = {
        planCopy: plan.copy,
        copied: out.copied,
        encodedUs: out.encodedUs,
        lengthUs: out.lengthUs,
        fellBack: out.fellBack,
      };
      await out.release?.();
      return res;
    };
    try {
      // 1. Keyframe-aligned cut [0..4s] -> 0 us re-encoded.
      const keyframe = await run(m1, { parts: [{ startUs: 0, endUs: 4_000_000 }] });
      // 2. Mid-GOP cuts [1s..5s] with bf=2 -> head [1s..2s] (1_000_000 us) + 2-frame B-frame tail [4_933_333..5s] (66_667 us) = 1_066_667 us.
      const bridged = await run(m1, { parts: [{ startUs: 1_000_000, endUs: 5_000_000 }] });
      // 3. Asymmetric mid-GOP cut [500ms..4s] -> head [0.5s..2s] (1_500_000 us) + no tail = 1_500_000 us.
      const headOnly = await run(m1, { parts: [{ startUs: 500_000, endUs: 4_000_000 }] });
      // 4. Whole segment inside a single GOP [0.5s..1.5s] (1_000_000 us) + keyframe-aligned [2s..6s] (0 us) = 1_000_000 us.
      const singleGop = await run(m1, {
        parts: [
          { startUs: 500_000, endUs: 1_500_000 },
          { startUs: 2_000_000, endUs: 6_000_000 },
        ],
      });
      // 5. Joined two files, both keyframe-aligned -> 0 us re-encoded.
      const joinedKf = await run(joined, {
        parts: [
          { file: 1, startUs: 0, endUs: 4_000_000 },
          { file: 2, startUs: 2_000_000, endUs: 6_000_000 },
        ],
      });
      // 6. Joined two files with non-keyframe cuts: file 1 [1s..5s] (1_066_667 us) + file 2 [0.5s..4s] (1_500_000 us) = 2_566_667 us.
      const joinedBridged = await run(joined, {
        parts: [
          { file: 1, startUs: 1_000_000, endUs: 5_000_000 },
          { file: 2, startUs: 500_000, endUs: 4_000_000 },
        ],
      });
      // 7. Full re-encode (copy: 'never') -> copied: false, encodedUs === lengthUs.
      const fullEncode = await run(m1, { parts: [{ startUs: 1_000_000, endUs: 5_000_000 }] }, { copy: 'never' });
      return { keyframe, bridged, headOnly, singleGop, joinedKf, joinedBridged, fullEncode };
    } finally {
      await joined.close();
      await m2.close();
      await m1.close();
    }
  });
  assert.deepEqual([r.keyframe.planCopy.possible, r.keyframe.planCopy.encodedUs, r.keyframe.copied, r.keyframe.encodedUs, r.keyframe.fellBack], [true, 0, true, 0, null]);
  assert.deepEqual([r.bridged.planCopy.possible, r.bridged.planCopy.encodedUs, r.bridged.copied, r.bridged.encodedUs, r.bridged.fellBack], [true, 1_066_667, true, 1_066_667, null]);
  assert.deepEqual([r.headOnly.planCopy.possible, r.headOnly.planCopy.encodedUs, r.headOnly.copied, r.headOnly.encodedUs, r.headOnly.fellBack], [true, 1_500_000, true, 1_500_000, null]);
  assert.deepEqual([r.singleGop.planCopy.possible, r.singleGop.planCopy.encodedUs, r.singleGop.copied, r.singleGop.encodedUs, r.singleGop.fellBack], [true, 1_000_000, true, 1_000_000, null]);
  assert.deepEqual([r.joinedKf.planCopy.possible, r.joinedKf.planCopy.encodedUs, r.joinedKf.copied, r.joinedKf.encodedUs, r.joinedKf.fellBack], [true, 0, true, 0, null]);
  assert.deepEqual([r.joinedBridged.planCopy.possible, r.joinedBridged.planCopy.encodedUs, r.joinedBridged.copied, r.joinedBridged.encodedUs, r.joinedBridged.fellBack], [true, 2_566_667, true, 2_566_667, null]);
  assert.deepEqual([r.fullEncode.planCopy.possible, r.fullEncode.copied, r.fullEncode.encodedUs, r.fullEncode.lengthUs], [false, false, 4_000_000, 4_000_000]);
});

test('head-bridged B-frame smart-cut writes consistent elst/dts so Chrome seeks every frame before every keyframe', async () => {
  // 12s (360 frames at 30 fps) numbered clip with 60-frame closed GOPs and bf=2 (video_delay=2),
  // matching the exact failure mode where cutting in at frame 106 (mid-GOP) skipped frames 119, 178-179, 238-239, 298-299 in Chrome seek.
  const srcPath = at('seek-numbered-bf2.mp4');
  await makeNumberedH264(srcPath, {
    fileId: 1, width: 320, height: 180, frames: 360, gop: 60, fps: 30, bf: 2, crf: 18,
    preset: 'veryfast', extraVideoArgs: ['-x264-params', 'open-gop=0:b-adapt=0'],
  });
  const r = await page.run(async () => {
    const blob = await fetch('/media/seek-numbered-bf2.mp4').then((x) => x.blob());
    const media = await window.engine.open(blob);
    // Keep frames [106..360) -> 254 frames: head bridge [106..120) (14 frames) + copied GOPs [120..360).
    const startUs = Math.round((106 * 1_000_000) / 30);
    const out = await media.export({ parts: [{ startUs, endUs: 12_000_000 }] });
    const bytes = new Uint8Array(await out.file.arrayBuffer());
    const url = URL.createObjectURL(out.file);
    const v = document.createElement('video');
    v.muted = true;
    v.preload = 'auto';
    v.src = url;
    document.body.appendChild(v);
    await new Promise((res, rej) => {
      v.onloadeddata = res;
      v.onerror = () => rej(new Error(`video error ${v.error?.code}`));
    });
    const canvas = document.createElement('canvas');
    canvas.width = 320;
    canvas.height = 180;
    const ctx = canvas.getContext('2d', { willReadFrequently: true });
    // Decode the 12-bit top barcode strip written by makeNumberedH264 (16x16 macroblocks, MSB first, low 10 bits = frame index).
    const readFrame = () => {
      ctx.drawImage(v, 0, 0, 320, 180);
      const px = ctx.getImageData(0, 0, 320, 16).data;
      let code = 0;
      for (let bit = 0; bit < 12; bit++) {
        let sum = 0;
        for (let y = 4; y < 12; y++) {
          for (let x = bit * 16 + 4; x < bit * 16 + 12; x++) {
            const off = (y * 320 + x) * 4;
            sum += 0.299 * px[off] + 0.587 * px[off + 1] + 0.114 * px[off + 2];
          }
        }
        code = (code << 1) | (sum / 64 > 128 ? 1 : 0);
      }
      return code & 0x3ff;
    };
    // Seek every bridge frame and +/- 4 frames around every keyframe boundary (14, 74, 134, 194, 253).
    const indices = new Set();
    for (let i = 0; i < 20; i++) indices.add(i);
    for (const kf of [14, 74, 134, 194, 253]) {
      for (let d = -4; d <= 3; d++) {
        const idx = kf + d;
        if (idx >= 0 && idx < 254) indices.add(idx);
      }
    }
    const mismatches = [];
    for (const idx of [...indices].sort((a, b) => a - b)) {
      const t = (idx + 0.5) / 30;
      await new Promise((res) => {
        const onSeeked = () => { v.removeEventListener('seeked', onSeeked); res(); };
        v.addEventListener('seeked', onSeeked);
        v.currentTime = t;
      });
      // Wait for headless Chrome's compositor to present the sought video frame before drawImage().
      await new Promise((res) => requestAnimationFrame(() => requestAnimationFrame(res)));
      const got = readFrame();
      const want = 106 + idx;
      if (got !== want) mismatches.push({ idx, t: +t.toFixed(4), want, got });
    }
    v.remove();
    URL.revokeObjectURL(url);
    await out.release?.();
    await media.close();
    return { copied: out.copied, fellBack: out.fellBack, encodedUs: out.encodedUs, bytes: Array.from(bytes), checked: indices.size, mismatches };
  });
  assert.equal(r.copied, true);
  assert.equal(r.fellBack, null);
  assert.deepEqual(r.mismatches, [], `Chrome currentTime seek skipped frames: ${JSON.stringify(r.mismatches)}`);
  assert.ok(r.checked >= 40, `expected >= 40 seek checkpoints, got ${r.checked}`);
  // Also verify packet-level monotonic DTS with no 1-tick stts clamping at the bridge->copy seam.
  const outPath = at('seek-numbered-bf2-out.mp4');
  await writeFile(outPath, Uint8Array.from(r.bytes));
  const { stdout: pktsOut } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts,dts,duration', '-of', 'csv=p=0', outPath]);
  const pkts = pktsOut.trim().split('\n').map((l) => l.split(',').map(Number));
  assert.equal(pkts.length, 254, `expected 254 packets, got ${pkts.length}`);
  assert.ok(pkts[0][1] < pkts[0][0], `first bridge packet must have dts < pts for B-frame reorder elst, got pts=${pkts[0][0]} dts=${pkts[0][1]}`);
  for (let i = 1; i < pkts.length; i++) {
    const dt = pkts[i][1] - pkts[i - 1][1];
    assert.ok(dt >= 256, `non-uniform DTS step ${dt} at packet ${i} (prev=${pkts[i - 1][1]}, cur=${pkts[i][1]})`);
  }
});

test('truncated MP4 drops trailing half-packet across whole, non-keyframe smart-cut, and joined copy exports, while mid-file corruption falls back to re-encode', async () => {
  for (const [name, freq] of [['trunc-src.mp4', 440], ['trunc-whole.mp4', 660]]) {
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=640x360:r=30:d=6',
      '-f', 'lavfi', '-i', `sine=f=${freq}:r=48000:d=6`,
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-profile:v', 'high', '-preset', 'veryfast',
      '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0',
      '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at(name),
    );
  }
  const { stdout: pktCsv } = await run('ffprobe', [
    '-v', 'error', '-show_entries', 'packet=stream_index,pts_time,dts_time,pos,size', '-of', 'csv=p=0', at('trunc-src.mp4'),
  ]);
  const packets = pktCsv.trim().split('\n').map((line) => {
    const [stream, pts, dts, size, pos] = line.split(',').map(Number);
    return { stream, pts, dts, size, pos };
  });
  const allBytes = await readFile(at('trunc-src.mp4'));
  // Truncate right in the middle of a video packet around 3.5 s so the final packet is a half-packet at EOF.
  const cutPkt = packets.find((p) => p.stream === 0 && p.dts >= 3.5);
  assert.ok(cutPkt && cutPkt.size > 16, 'expected a video packet at >= 3.5s');
  const cutSize = cutPkt.pos + Math.floor(cutPkt.size / 2);
  await writeFile(at('trunc-half.mp4'), allBytes.subarray(0, cutSize));

  // Also create an MP4 damaged in the middle of mdat (not truncated at EOF).
  const midPkt = packets.find((p) => p.stream === 0 && p.dts >= 2.0 && p.dts < 2.5);
  assert.ok(midPkt && midPkt.size > 16, 'expected a mid-file video packet around 2.0s');
  const midCorrupt = Buffer.from(allBytes);
  midCorrupt.fill(0x55, midPkt.pos, midPkt.pos + midPkt.size);
  await writeFile(at('trunc-mid-corrupt.mp4'), midCorrupt);

  const wholeVideo = packets.filter((p) => p.stream === 0 && p.pos + p.size <= cutSize);
  assert.ok(wholeVideo.length >= 90 && wholeVideo.length < 180, `unexpected readable video packet count: ${wholeVideo.length}`);

  const r = await page.run(async () => {
    const [bHalf, bWhole, bMid] = await Promise.all([
      fetch('/media/trunc-half.mp4').then((x) => x.blob()),
      fetch('/media/trunc-whole.mp4').then((x) => x.blob()),
      fetch('/media/trunc-mid-corrupt.mp4').then((x) => x.blob()),
    ]);
    const mHalf = await window.engine.open(bHalf);
    const mWhole = await window.engine.open(bWhole);
    const mMid = await window.engine.open(bMid);
    const joined = await window.engine.join({ 1: mHalf, 2: mWhole });
    const runExport = async (media, edit) => {
      const out = await media.export(edit, { sink: 'memory' });
      const b64 = await new Promise((resolve) => {
        const fr = new FileReader();
        fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
        fr.readAsDataURL(out.file);
      });
      const res = { copied: out.copied, fellBack: out.fellBack, encodedUs: out.encodedUs, b64 };
      await out.release?.();
      return res;
    };
    try {
      const truncDurUs = mHalf.durationUs;
      const wholeRes = await runExport(mHalf, {});
      const nonKfRes = await runExport(mHalf, { parts: [{ startUs: 500_000, endUs: truncDurUs }] });
      const joinedRes = await runExport(joined, {
        parts: [
          { file: 1, startUs: 500_000, endUs: truncDurUs },
          { file: 2, startUs: 0, endUs: 2_000_000 },
        ],
      });
      const midRes = await runExport(mMid, {});
      return { truncDurUs, missing: mHalf.missing, wholeRes, nonKfRes, joinedRes, midRes };
    } finally {
      await joined.close();
      await mMid.close();
      await mWhole.close();
      await mHalf.close();
    }
  });

  assert.ok(r.missing && r.missing.fromUs === r.truncDurUs, `expected missing.fromUs === durationUs: ${JSON.stringify(r.missing)}`);
  const cutEndSec = r.truncDurUs / 1e6;
  const expectNonKf = wholeVideo.filter((p) => p.pts >= 0.5 - 1e-4 && p.dts < cutEndSec - 1e-4).length;

  const countDecodedFrames = async (p) => {
    const { stdout } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-count_frames', '-show_entries', 'stream=nb_read_frames', '-of', 'csv=p=0', p]);
    return Number(stdout.trim());
  };

  for (const [label, res, wantFrames] of [
    ['truncated-whole', r.wholeRes, wholeVideo.length],
    ['truncated-nonkf', r.nonKfRes, expectNonKf],
    ['truncated-joined', r.joinedRes, expectNonKf + 60],
  ]) {
    assert.equal(res.copied, true, `${label}: expected stream copy, fellBack=${res.fellBack}`);
    assert.equal(res.fellBack, null, `${label}: unexpected fellBack=${res.fellBack}`);
    const outPath = at(`${label}.mp4`);
    await writeFile(outPath, Buffer.from(res.b64, 'base64'));
    const { stderr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${label}: ffmpeg -xerror reported errors: ${stderr.toString()}`);
    const decodedFrames = await countDecodedFrames(outPath);
    assert.equal(decodedFrames, wantFrames, `${label}: decoded frame count ${decodedFrames} != ${wantFrames}`);
    const { stdout: flagsOut } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=flags', '-of', 'csv=p=0', outPath]);
    assert.ok(!flagsOut.split('\n').some((f) => f.includes('C')), `${label}: output contains a corrupt/half packet`);
  }

  // Mid-file corruption (not EOF truncation) must NOT silently copy corrupt data; it falls back to full re-encode with a reason.
  assert.equal(r.midRes.copied, false, `mid-file corruption must fall back to full re-encode, got copied=${r.midRes.copied}`);
  assert.ok(typeof r.midRes.fellBack === 'string' && r.midRes.fellBack.length > 0, `mid-file corruption must populate fellBack, got ${JSON.stringify(r.midRes.fellBack)}`);
  const midOutPath = at('mid-corrupt-out.mp4');
  await writeFile(midOutPath, Buffer.from(r.midRes.b64, 'base64'));
  const { stderr: midErr } = await ffmpeg('-xerror', '-i', midOutPath, '-f', 'null', '-');
  assert.equal(midErr.toString(), '', `mid-corrupt fallback output ffmpeg -xerror: ${midErr.toString()}`);
  const midDecodedFrames = await countDecodedFrames(midOutPath);
  assert.ok(midDecodedFrames > 0, `mid-corrupt fallback must produce readable frames, got ${midDecodedFrames}`);
});

test('B-frame H.264 without SPS VUI still advances head-bridge DTS to match copied GOPs', async () => {
  // Generate a 6s B-frame H.264 MP4 with moov at EOF (so shrinking avcC does not shift stco offsets), then strip VUI from its SPS.
  const withVui = at('novui-src.mp4');
  const noVui = at('novui-bf3.mp4');
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=6',
    '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=6',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-profile:v', 'high', '-preset', 'ultrafast',
    '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '3', '-x264-params', 'open-gop=0:b-adapt=0',
    '-c:a', 'aac', '-b:a', '128k', withVui,
  );
  const stripSpsVui = (sps) => {
    const rbsp = [];
    for (let i = 1; i < sps.length; i++) {
      if (i >= 3 && sps[i] === 3 && sps[i - 1] === 0 && sps[i - 2] === 0) continue;
      rbsp.push(sps[i]);
    }
    let bp = 0;
    const u = (n) => { let v = 0; for (let i = 0; i < n; i++) v = (v << 1) | ((rbsp[bp >> 3] >> (7 - (bp++ & 7))) & 1); return v; };
    const ue = () => { let z = 0; while (u(1) === 0) z++; return z === 0 ? 0 : ((1 << z) - 1) + u(z); };
    const se = () => { const v = ue(); return (v & 1) ? (v + 1) >> 1 : -(v >> 1); };
    const profileIdc = u(8); u(8); u(8); ue();
    if ([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135].includes(profileIdc)) {
      const chroma = ue();
      if (chroma === 3) u(1);
      ue(); ue(); u(1);
      if (u(1)) {
        const cnt = chroma !== 3 ? 8 : 12;
        for (let i = 0; i < cnt; i++) if (u(1)) {
          const sz = i < 6 ? 16 : 64;
          let last = 8, next = 8;
          for (let j = 0; j < sz; j++) { if (next !== 0) next = (last + se() + 256) % 256; last = next === 0 ? last : next; }
        }
      }
    }
    ue();
    const poc = ue();
    if (poc === 0) ue();
    else if (poc === 1) { u(1); se(); se(); const n = ue(); for (let i = 0; i < n; i++) se(); }
    ue(); u(1); ue(); ue();
    if (!u(1)) u(1);
    u(1);
    if (u(1)) { ue(); ue(); ue(); ue(); }
    const outBits = [];
    for (let i = 0; i < bp; i++) outBits.push((rbsp[i >> 3] >> (7 - (i & 7))) & 1);
    outBits.push(0, 1); // vui_parameters_present_flag=0, rbsp_stop_one_bit=1
    while (outBits.length % 8 !== 0) outBits.push(0);
    const outRbsp = [];
    for (let i = 0; i < outBits.length; i += 8) {
      let b = 0;
      for (let k = 0; k < 8; k++) b = (b << 1) | outBits[i + k];
      outRbsp.push(b);
    }
    const nal = [sps[0]];
    let zeros = 0;
    for (const b of outRbsp) {
      if (zeros === 2 && b <= 3) { nal.push(3); zeros = 0; }
      nal.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    return Buffer.from(nal);
  };
  const buf = await readFile(withVui);
  const avccStart = buf.indexOf(Buffer.from('avcC')) - 4;
  const spsLenOff = avccStart + 8 + 6;
  const spsLen = buf.readUInt16BE(spsLenOff);
  const newSps = stripSpsVui(buf.subarray(spsLenOff + 2, spsLenOff + 2 + spsLen));
  const delta = spsLen - newSps.length;
  assert.ok(delta > 0, `expected SPS to shrink when stripping VUI, got delta=${delta}`);
  const patched = Buffer.concat([buf.subarray(0, spsLenOff), Buffer.from([newSps.length >> 8, newSps.length & 255]), newSps, buf.subarray(spsLenOff + 2 + spsLen)]);
  const fixBoxes = (start, end) => {
    for (let p = start; p + 8 <= end;) {
      const sz = buf.readUInt32BE(p);
      const t = buf.toString('latin1', p + 4, p + 8);
      if (sz < 8) break;
      if (avccStart >= p && avccStart < p + sz) {
        patched.writeUInt32BE(sz - delta, p);
        if (['moov', 'trak', 'mdia', 'minf', 'stbl'].includes(t)) fixBoxes(p + 8, p + sz);
        else if (t === 'stsd') fixBoxes(p + 16, p + sz);
        else if (t === 'avc1') fixBoxes(p + 86, p + sz);
      }
      p += sz;
    }
  };
  fixBoxes(0, buf.length);
  await writeFile(noVui, patched);

  // Two-part non-keyframe cut: [0.5s..2.5s] + [3.5s..5.5s] -> both parts have a 15-frame head bridge followed by copied B-frame GOPs.
  const r = await page.run(async () => {
    const blob = await fetch('/media/novui-bf3.mp4').then((x) => x.blob());
    const media = await window.engine.open(blob);
    try {
      const out = await media.export({
        parts: [
          { startUs: 500_000, endUs: 2_500_000 },
          { startUs: 3_500_000, endUs: 5_500_000 },
        ],
      }, { sink: 'memory' });
      const bytes = Array.from(new Uint8Array(await out.file.arrayBuffer()));
      await out.release?.();
      return { copied: out.copied, fellBack: out.fellBack, bytes };
    } finally {
      await media.close();
    }
  });
  assert.equal(r.copied, true, `expected smart-cut copy for no-VUI B-frame clip, fellBack=${r.fellBack}`);
  assert.equal(r.fellBack, null);
  const outPath = at('novui-bf3-out.mp4');
  await writeFile(outPath, Uint8Array.from(r.bytes));
  const { stderr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
  assert.equal(stderr.toString(), '', `novui output ffmpeg -xerror: ${stderr.toString()}`);
  const { stdout: pktsOut } = await run('ffprobe', ['-v', 'error', '-select_streams', 'v:0', '-show_entries', 'packet=pts,dts,flags', '-of', 'csv=p=0', outPath]);
  const pkts = pktsOut.trim().split('\n').map((line) => {
    const [pts, dts, flags] = line.split(',');
    return { pts: Number(pts), dts: Number(dts), key: flags.includes('K') };
  });
  // Head bridge packet 0 must have non-zero (pts - dts) matching the first copied keyframe (packet 15).
  const bridgeShift = pkts[0].pts - pkts[0].dts;
  const copiedKey = pkts.find((p, i) => i >= 12 && p.key);
  assert.ok(copiedKey, 'expected a copied keyframe after the head bridge');
  const copiedShift = copiedKey.pts - copiedKey.dts;
  assert.ok(bridgeShift > 0, `head bridge must advance DTS (pts-dts > 0) for no-VUI B-frame stream, got ${bridgeShift}`);
  assert.equal(bridgeShift, copiedShift, `head bridge pts-dts (${bridgeShift}) must match copied keyframe pts-dts (${copiedShift})`);
});

test('smart-cut outputs report true frame rate across 200 cuts, NTSC/ms rates, and keep true VFR at 60 fps', async () => {
  const clips = [
    ['fps-30.mp4', ['-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=12', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast']],
    ['fps-2997.mp4', ['-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30000/1001:d=6', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast']],
    ['fps-23976.mp4', ['-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=24000/1001:d=6', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '24', '-keyint_min', '24', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast']],
    ['fps-5994.mp4', ['-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=60000/1001:d=6', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '60', '-keyint_min', '60', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast']],
    ['fps-ms2997.mp4', ['-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30000/1001:d=6', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast', '-video_track_timescale', '1000']],
  ];
  for (const [name, args] of clips) await ffmpeg(...args, at(name));
  // Genuine VFR screen recording: 1s @ 60 + 4s @ 30 + 1s @ 60 + 4s @ 30 (360f, avg 36 fps, r_frame_rate 60) -> must stay 60 fps.
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=60:d=1', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-video_track_timescale', '60000', at('fps-vfr-hi.mp4'));
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=4', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-video_track_timescale', '60000', at('fps-vfr-lo.mp4'));
  await writeFile(at('fps-vfr.txt'), `file '${at('fps-vfr-hi.mp4')}'\nfile '${at('fps-vfr-lo.mp4')}'\nfile '${at('fps-vfr-hi.mp4')}'\nfile '${at('fps-vfr-lo.mp4')}'\n`);
  await ffmpeg('-f', 'concat', '-safe', '0', '-i', at('fps-vfr.txt'), '-c', 'copy', at('fps-vfr60.mp4'));

  const r = await page.run(async () => {
    const checkFps = async (blob) => {
      const m = await window.engine.open(blob);
      try {
        const v = m.info.streams[m.info.video];
        return v.fpsNum / v.fpsDen;
      } finally {
        await m.close();
      }
    };

    const bad = [];
    // 1. Exact repro: 30 fps no-B-frame, 1.234567..3.51 + 6.54321..7.77 -> previously 120 fps.
    const b30 = await fetch('/media/fps-30.mp4').then((x) => x.blob());
    const m30 = await window.engine.open(b30);
    const repro = await m30.export({ parts: [{ startUs: 1_234_567, endUs: 3_510_000 }, { startUs: 6_543_210, endUs: 7_770_000 }] }, { sink: 'memory' });
    const reproFps = await checkFps(repro.file);
    await repro.release?.();
    if (!repro.copied || Math.abs(reproFps - 30) > 0.05) bad.push({ case: 'repro', copied: repro.copied, fps: reproFps });

    // 2. 200 distinct non-keyframe smart-cut exports across 30 fps (plus NTSC & ms-timebase clips below).
    let totalChecked = 1;
    for (let i = 0; i < 180; i++) {
      const s1 = 150_000 + ((i * 37_123) % 1_700_000);
      const e1 = s1 + 2_300_000 + ((i * 19_333) % 1_200_000);
      const s2 = 5_600_000 + ((i * 41_777) % 1_500_000);
      const e2 = s2 + 2_300_000 + ((i * 23_111) % 1_200_000);
      const out = await m30.export({ parts: [{ startUs: s1, endUs: e1 }, { startUs: s2, endUs: e2 }] }, { sink: 'memory' });
      const fps = await checkFps(out.file);
      await out.release?.();
      totalChecked++;
      if (!out.copied || Math.abs(fps - 30) > 0.5) {
        bad.push({ case: `cut30-${i}`, s1, e1, s2, e2, copied: out.copied, fellBack: out.fellBack, fps });
        if (bad.length >= 10) break;
      }
    }
    await m30.close();

    // 3. NTSC 29.97, 23.976, 59.94, and ms-timebase 29.97 (5 cuts each -> total 201 smart-cut exports).
    const others = [
      ['fps-2997.mp4', 30000 / 1001, 0.5],
      ['fps-23976.mp4', 24000 / 1001, 0.5],
      ['fps-5994.mp4', 60000 / 1001, 0.8],
      ['fps-ms2997.mp4', 30000 / 1001, 0.5],
    ];
    for (const [file, want, tol] of others) {
      const blob = await fetch(`/media/${file}`).then((x) => x.blob());
      const m = await window.engine.open(blob);
      for (let k = 0; k < 5; k++) {
        const s = 234_567 + k * 171_111;
        const e = s + 2_345_678 + k * 91_333;
        const out = await m.export({ parts: [{ startUs: s, endUs: e }] }, { sink: 'memory' });
        const fps = await checkFps(out.file);
        await out.release?.();
        totalChecked++;
        if (!out.copied || Math.abs(fps - want) > tol) bad.push({ case: `${file}-${k}`, copied: out.copied, fellBack: out.fellBack, fps, want });
      }
      await m.close();
    }

    // 4. Genuine VFR screen recording (60 + 30 mixed, avg 36 fps) must still report 60 fps.
    const vfrBlob = await fetch('/media/fps-vfr60.mp4').then((x) => x.blob());
    const vfrFps = await checkFps(vfrBlob);
    return { totalChecked, reproFps, vfrFps, bad };
  });
  assert.deepEqual(r.bad, [], `smart-cut fps mismatches: ${JSON.stringify(r.bad)}`);
  assert.ok(r.totalChecked >= 200, `expected >= 200 smart-cut outputs checked, got ${r.totalChecked}`);
  assert.ok(Math.abs(r.vfrFps - 60) < 0.5, `true VFR 60/30 clip must stay 60 fps, got ${r.vfrFps}`);
});

test('probeBridgeFullRange does not cache a transient encoder failure', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=4', '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast', at('probe-again.mp4'));
  const r = await page.run(async () => {
    const own = faulty();
    try {
      const media = await own.open(await bytes('probe-again.mp4'));
      try {
        const edit = { parts: [{ startUs: 500_000, endUs: 3_500_000 }] };
        // First plan() hits a one-shot VideoEncoder.configure error during the range probe -> must refuse once without caching.
        own.fail('screen', { fault: 'encoder', after: 0 });
        const first = await media.plan(edit);
        // Second plan() on the SAME engine must probe cleanly and allow smart-cut.
        const second = await media.plan(edit);
        return { first: first.copy, second: second.copy };
      } finally {
        await media.close();
      }
    } finally {
      own.close();
    }
  });
  assert.equal(r.first.possible, false);
  assert.equal(r.first.because, 'cut');
  assert.equal(r.second.possible, true);
  assert.ok(r.second.encodedUs > 0);
});

test('joined-export re-cut preserves exact FFmpeg decoded frame count across inline SPS reorder changes', async () => {
  // Three shortest joined-export pairs where segment 1 has 0 reorder (avcC SPS) and segment 2 carries an
  // inline SPS with B-frame reordering (no VUI / bf=3 / bf=2). Re-cutting the joined export as a single file
  // must scan inline SPS reorder bounds so FFmpeg decodes every packet without -strict strict.
  const mk = (name, fps, x264) => ffmpeg(
    '-f', 'lavfi', '-i', `testsrc2=s=160x90:r=${fps}:d=2.4`,
    '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=2.4',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '24', '-keyint_min', '24', '-sc_threshold', '0',
    '-preset', 'ultrafast', ...x264,
    '-c:a', 'aac', '-b:a', '128k', at(name),
  );
  await Promise.all([
    mk('rc-nobnv.mp4', '30', ['-bf', '0', '-x264-params', 'vui=0:pic_order_cnt_type=2']),
    mk('rc-novui.mp4', '30', ['-bf', '2', '-x264-params', 'b-pyramid=strict:vui=0']),
    mk('rc-b0-2997.mp4', '30000/1001', ['-bf', '0']),
    mk('rc-b3-2997.mp4', '30000/1001', ['-bf', '3', '-x264-params', 'b-pyramid=strict']),
    mk('rc-x0.mp4', '30', ['-bf', '0', '-profile:v', 'main']),
    mk('rc-x2.mp4', '30', ['-bf', '2', '-x264-params', 'b-pyramid=normal', '-profile:v', 'high']),
  ]);
  const countPktsAndDecoded = async (path) => {
    const { stdout: pOut } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0', '-count_packets', '-show_entries', 'stream=nb_read_packets', '-of', 'csv=p=0', path,
    ]);
    const pkts = Number(pOut.trim().replace(/,/g, ''));
    const { stdout: dOut } = await ffmpeg('-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-f', 'framemd5', '-');
    const decoded = dOut.toString().split('\n').filter((l) => l && !l.startsWith('#')).length;
    const { stdout: sOut } = await ffmpeg('-strict', 'strict', '-i', path, '-map', '0:v:0', '-fps_mode', 'passthrough', '-f', 'framemd5', '-');
    const decodedStrict = sOut.toString().split('\n').filter((l) => l && !l.startsWith('#')).length;
    return { pkts, decoded, decodedStrict };
  };

  const pairs = [
    { name: 'nobnv+novui', a: 'rc-nobnv.mp4', b: 'rc-novui.mp4', fps: 30 },
    { name: 'base2997+b3', a: 'rc-b0-2997.mp4', b: 'rc-b3-2997.mp4', fps: 30000 / 1001 },
    { name: 'x0+x2', a: 'rc-x0.mp4', b: 'rc-x2.mp4', fps: 30 },
  ];
  for (const pair of pairs) {
    const res = await page.run(async ({ a, b, fps }) => {
      const [ma, mb] = await Promise.all([
        window.engine.open(await bytes(a)),
        window.engine.open(await bytes(b)),
      ]);
      const joined = window.engine.join({ 1: ma, 2: mb });
      try {
        const exp1 = await joined.export({
          canvas: { width: 160, height: 90, fps },
          parts: [
            { file: 1, startUs: 0, endUs: 1_900_000 },
            { file: 2, startUs: 200_000, endUs: 2_200_000 },
          ],
        }, { sink: 'memory', copy: 'auto' });
        const joinedBlob = exp1.file;
        const m2 = await window.engine.open(joinedBlob);
        try {
          const exp2 = await m2.export({
            parts: [
              { startUs: 250_000, endUs: 1_350_000 },
              { startUs: 1_550_000, endUs: 3_550_000 },
            ],
          }, { sink: 'memory', copy: 'auto' });
          const outBytes = Array.from(new Uint8Array(await exp2.file.arrayBuffer()));
          const info = {
            joinCopied: exp1.copied,
            recutCopied: exp2.copied,
            recutFellBack: exp2.fellBack ?? null,
            outBytes,
          };
          await exp2.release?.();
          return info;
        } finally {
          await m2.close();
          await exp1.release?.();
        }
      } finally {
        await joined.close();
        await ma.close();
        await mb.close();
      }
    }, pair);

    assert.equal(res.joinCopied, true, `${pair.name}: initial join must copy`);
    assert.equal(res.recutCopied, true, `${pair.name}: re-cut must copy`);
    assert.equal(res.recutFellBack, null, `${pair.name}: unexpected fallback ${res.recutFellBack}`);
    const outPath = at(`recut-${pair.name.replace('+', '-')}.mp4`);
    await writeFile(outPath, Buffer.from(res.outBytes));
    const { pkts, decoded, decodedStrict } = await countPktsAndDecoded(outPath);
    assert.ok(pkts > 60, `${pair.name}: expected >60 packets, got ${pkts}`);
    assert.equal(decoded, pkts, `${pair.name}: FFmpeg dropped frames (${decoded} decoded vs ${pkts} packets, strict=${decodedStrict})`);
    assert.equal(decoded, decodedStrict, `${pair.name}: default decode (${decoded}) != strict decode (${decodedStrict})`);
  }
});

test('smart-cut audio seams: keep-to-EOF verbatim tail, Apple/FFmpeg drum long-only retry within +3 dB, and +-257 sample jumps', async () => {
  const appleM4a = fileURLToPath(new URL('./fixtures/drums-apple.m4a', import.meta.url));
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=30:d=3.84',
    '-i', appleM4a,
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast',
    '-c:a', 'copy', '-shortest', at('drums-apple.mp4'),
  );
  await ffmpeg('-i', at('drums-apple.mp4'), '-c:v', 'copy', '-c:a', 'aac', '-b:a', '128k', at('drums-ffmpeg.mp4'));

  const decodeMono = async (p, af = null) => {
    const args = ['-i', p, '-vn', ...(af ? ['-af', af] : []), '-ac', '1', '-ar', '48000', '-f', 'f32le', '-'];
    const { stdout } = await ffmpeg(...args);
    return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength / 4);
  };
  const bestShift = (ref, cand, refStart, candStart, len, maxShift = 512) => {
    let best = 0, bc = -Infinity;
    for (let sh = -maxShift; sh <= maxShift; sh++) {
      let s = 0;
      for (let i = 0; i < len; i += 4) {
        const ir = refStart + i, ic = candStart + i + sh;
        if (ir >= 0 && ir < ref.length && ic >= 0 && ic < cand.length) s += ref[ir] * cand[ic];
      }
      if (s > bc) { bc = s; best = sh; }
    }
    let fine = best, be = Infinity;
    for (let sh = best - 4; sh <= best + 4; sh++) {
      let e = 0, n = 0;
      for (let i = 0; i < len; i++) {
        const ir = refStart + i, ic = candStart + i + sh;
        if (ir >= 0 && ir < ref.length && ic >= 0 && ic < cand.length) {
          const d = ref[ir] - cand[ic];
          e += d * d; n++;
        }
      }
      if (n > 0 && e / n < be) { be = e / n; fine = sh; }
    }
    return fine;
  };
  const rmsRange = (a, as, b, bs, len) => {
    let s = 0, n = 0;
    for (let i = 0; i < len; i++) {
      const ia = as + i, ib = bs + i;
      if (ia >= 0 && ia < a.length && ib >= 0 && ib < b.length) {
        const d = a[ia] - b[ib];
        s += d * d; n++;
      }
    }
    return n > 0 ? Math.sqrt(s / n) : 0;
  };

  // 1. Keep-to-EOF copies the final packets verbatim (zero tail bridge re-encode) on both Apple and FFmpeg AAC.
  for (const name of ['drums-apple.mp4', 'drums-ffmpeg.mp4']) {
    const eof = await exported(name, edit([[760_000, 3_840_000]]));
    assert.deepEqual([eof.copied, eof.fellBack], [true, null], `${name} EOF`);
    const srcH = await soundPackets(at(name));
    const outH = await soundPackets(eof.path);
    assert.deepEqual(outH.slice(-10), srcH.slice(-10), `${name}: last 10 audio packets must be verbatim at EOF`);
  }

  // 2. Cuts right across sharp drum transients (including cuts triggering aac_window_long_only=1) never fall back
  //    to full audio re-encode and stay within +3 dB of full-reencode neighbor RMS error.
  for (const [name, cutUs, p2Us] of [
    ['drums-apple.mp4', 1_450_000, 2_250_000],
    ['drums-apple.mp4', 1_510_000, 2_310_000],
    ['drums-ffmpeg.mp4', 1_450_000, 2_250_000],
    ['drums-ffmpeg.mp4', 1_510_000, 2_310_000],
  ]) {
    const parts = [[0, cutUs], [p2Us, 3_840_000]];
    const sm = await exported(name, edit(parts));
    const fu = await exported(name, edit(parts), { copy: 'never' });
    assert.deepEqual([sm.copied, sm.fellBack], [true, null], `${name} @ ${cutUs}`);
    const [srcPcm, smPcm, fuPcm] = await Promise.all([decodeMono(at(name)), decodeMono(sm.path), decodeMono(fu.path)]);
    const sr = 48000, cutS = cutUs / 1e6, p2S = p2Us / 1e6;
    const shSmL = bestShift(srcPcm, smPcm, Math.round((cutS - 0.6) * sr), Math.round((cutS - 0.6) * sr), 16000, 128);
    const shFuL = bestShift(srcPcm, fuPcm, Math.round((cutS - 0.6) * sr), Math.round((cutS - 0.6) * sr), 16000, 128);
    const shSmR = bestShift(srcPcm, smPcm, Math.round((p2S + 0.35) * sr), Math.round((cutS + 0.35) * sr), 16000, 512);
    const shFuR = bestShift(srcPcm, fuPcm, Math.round((p2S + 0.35) * sr), Math.round((cutS + 0.35) * sr), 16000, 512);
    const smL = rmsRange(srcPcm, Math.round((cutS - 0.12) * sr), smPcm, Math.round((cutS - 0.12) * sr) + shSmL, Math.round(0.105 * sr));
    const smR = rmsRange(srcPcm, Math.round((p2S + 0.015) * sr), smPcm, Math.round((cutS + 0.015) * sr) + shSmR, Math.round(0.105 * sr));
    const smBridge = Math.sqrt((smL * smL + smR * smR) / 2);
    const fuL = rmsRange(srcPcm, Math.round((cutS - 0.12) * sr), fuPcm, Math.round((cutS - 0.12) * sr) + shFuL, Math.round(0.105 * sr));
    const fuR = rmsRange(srcPcm, Math.round((p2S + 0.015) * sr), fuPcm, Math.round((cutS + 0.015) * sr) + shFuR, Math.round(0.105 * sr));
    const fuBridge = Math.sqrt((fuL * fuL + fuR * fuR) / 2);
    const db = 20 * Math.log10(Math.max(1e-7, smBridge) / Math.max(1e-7, fuBridge));
    assert.ok(db <= 3.0, `${name} @ ${cutUs}: seam RMS ${smBridge.toFixed(5)} vs full-reencode ${fuBridge.toFixed(5)} (${db.toFixed(2)} dB > +3 dB)`);
  }

  // 3. Periodic +-257-sample mid-run timestamp discontinuities splice locally (copying >= 80% packets verbatim)
  //    and track container PTS within half an AAC frame (<= 11 ms) with zero cumulative drift.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=30:d=7.0',
    '-f', 'lavfi', '-i', 'anoisesrc=d=7.0:r=48000:a=0.4:seed=23', '-af', 'lowpass=f=2000',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '30', '-keyint_min', '30', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast',
    '-c:a', 'aac', '-b:a', '128k', at('disc-base.mp4'),
  );
  for (const [label, expr] of [
    ['pos257', 'setts=pts=PTS+257*floor(N/48):dts=DTS+257*floor(N/48)'],
    ['neg257', 'setts=pts=PTS-257*floor(N/48):dts=DTS-257*floor(N/48)'],
  ]) {
    const fn = `disc-${label}.mp4`;
    await ffmpeg('-i', at('disc-base.mp4'), '-c', 'copy', '-bsf:a', expr, at(fn));
    const out = await exported(fn, edit([[0, 6_000_000]]));
    assert.deepEqual([out.copied, out.fellBack], [true, null], `${label} must bridge locally without fallback`);
    const srcH = new Set(await soundPackets(at(fn)));
    const outH = await soundPackets(out.path);
    const verb = outH.filter((h) => srcH.has(h)).length;
    assert.ok(verb / outH.length >= 0.80, `${label}: expected >=80% verbatim packets, got ${verb}/${outH.length}`);
    const refPcm = await decodeMono(at(fn), 'aresample=async=1000:min_hard_comp=0.001:first_pts=0');
    const outPcm = await decodeMono(out.path);
    for (const t of [1.5, 3.5, 5.2]) {
      const sh = bestShift(refPcm, outPcm, Math.round(t * 48000), Math.round(t * 48000), 12000, 1500);
      const ms = (Math.abs(sh) * 1000) / 48000;
      assert.ok(ms <= 11.0, `${label} drift at ${t}s: ${ms.toFixed(2)}ms (${sh} samples)`);
    }
  }

  // 4. Fragmented MP4 with global_sidx (partial initial sample index): early cuts MUST NOT trigger copy_to_eof
  //    or leak trailing audio beyond the requested cut end, while a true keep-to-EOF cut still copies tail verbatim.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=30:d=24',
    '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=24',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '45', '-keyint_min', '45', '-sc_threshold', '0', '-bf', '0', '-preset', 'ultrafast',
    '-c:a', 'aac', '-b:a', '128k',
    '-movflags', 'frag_keyframe+empty_moov+default_base_moof+global_sidx',
    at('frag-sidx-24s.mp4'),
  );
  for (const [label, parts, wantS] of [
    ['frag-sidx [0,1.51s]', [[0, 1_510_000]], 1.51],
    ['frag-sidx [0,2.12s]', [[0, 2_120_000]], 2.12],
    ['frag-sidx join [0,1s]+[0.5,2.0s]', [[0, 1_000_000], [500_000, 2_000_000]], 2.5],
  ]) {
    const out = await exported('frag-sidx-24s.mp4', edit(parts));
    assert.deepEqual([out.copied, out.fellBack], [true, null], label);
    const info = await streams(out.path);
    const aDur = Number(info.audio.duration);
    assert.ok(Math.abs(aDur - wantS) < 0.15, `${label}: leaked audio duration ${aDur.toFixed(3)}s (want ~${wantS.toFixed(3)}s)`);
  }
  const fragEof = await exported('frag-sidx-24s.mp4', edit([[1_000_000, 24_000_000]]));
  assert.deepEqual([fragEof.copied, fragEof.fellBack], [true, null], 'frag-sidx keep-to-EOF');
  const fragSrcH = await soundPackets(at('frag-sidx-24s.mp4'));
  const fragOutH = await soundPackets(fragEof.path);
  assert.deepEqual(fragOutH.slice(-10), fragSrcH.slice(-10), 'frag-sidx keep-to-EOF must keep last 10 audio packets verbatim');
});

async function pcmFloat48k(path) {
  const { stdout } = await ffmpeg('-i', path, '-ac', '2', '-ar', '48000', '-f', 'f32le', '-');
  return new Float32Array(stdout.buffer, stdout.byteOffset, stdout.byteLength >> 2);
}

function rmsDb(pcm, startSec, endSec) {
  const s0 = Math.max(0, Math.floor(startSec * 48000) * 2);
  const s1 = Math.min(pcm.length, Math.floor(endSec * 48000) * 2);
  let sum = 0;
  for (let i = s0; i < s1; i++) sum += pcm[i] * pcm[i];
  const rms = Math.sqrt(sum / Math.max(1, s1 - s0));
  return 20 * Math.log10(Math.max(rms, 1e-9));
}

function burstCentersMs(pcm, threshold = 0.08) {
  const step = 48; // 1 ms
  const out = [];
  let inBurst = false;
  let startMs = 0;
  for (let ms = 0; ms * step * 2 < pcm.length; ms++) {
    let peak = 0;
    const base = ms * step * 2;
    for (let i = 0; i < step * 2 && base + i < pcm.length; i++) peak = Math.max(peak, Math.abs(pcm[base + i]));
    if (!inBurst && peak >= threshold) {
      inBurst = true;
      startMs = ms;
    } else if (inBurst && peak < threshold * 0.4) {
      if (ms - startMs >= 10) out.push((startMs + ms) / 2);
      inBurst = false;
    }
  }
  if (inBurst) out.push((startMs + Math.floor(pcm.length / (step * 2))) / 2);
  return out;
}

test('copy pictures with sound re-encode: music, volume, fades, multi-track, silent+music, and partial-audio join', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'sine=f=330:r=48000:d=2.2', '-c:a', 'pcm_s16le', at('bgm-330.wav'));
  await ffmpeg('-f', 'lavfi', '-i', 'sine=f=660:r=48000:d=1.2', '-c:a', 'pcm_s16le', at('bgm-660.wav'));
  const origFrames = await expected('closed264', [[0, END]]);

  const r = await page.run(async () => {
    const [vid, silent, bg1, bg2] = await Promise.all([
      load('closed264.mp4'), load('closed264-silent.mp4'), load('bgm-330.wav'), load('bgm-660.wav'),
    ]);
    const ffEng = new Engine({ prefer: { encode: 'ffmpeg' } });
    const [ffVid, ffBg1] = await Promise.all([ffEng.open(await bytes('closed264.mp4')), ffEng.open(await bytes('bgm-330.wav'))]);
    const reel = engine.join({ 1: silent, 2: vid });
    try {
      const hasBrowserAac = typeof AudioEncoder === 'function' && Boolean(
        await AudioEncoder.isConfigSupported({ codec: 'mp4a.40.2', sampleRate: 48000, numberOfChannels: 2, bitrate: 160000 })
          .then((x) => x?.supported)
          .catch(() => false),
      );
      const save = async (exp) => {
        const buf = Array.from(new Uint8Array(await exp.file.arrayBuffer()));
        await exp.release();
        return { copied: exp.copied, sound: exp.sound, soundBy: exp.soundBy, fellBack: exp.fellBack, lengthUs: exp.lengthUs, buf };
      };
      const musicOpts = { sounds: [{ media: bg1, volume: 0.4, fadeInUs: 300_000, fadeOutUs: 300_000 }], sink: 'memory' };
      const pMusic = (await vid.plan({}, musicOpts)).copy;
      const eMusic = await save(await vid.export({}, musicOpts));
      const eMusicFf = await save(await ffVid.export({}, { sounds: [{ media: ffBg1, volume: 0.4, fadeInUs: 300_000, fadeOutUs: 300_000 }], sink: 'memory' }));

      const eRaised = await save(await vid.export({ volume: 1.8 }, { sink: 'memory' }));
      const eRaisedFf = await save(await ffVid.export({ volume: 1.8 }, { sink: 'memory' }));

      const eMute = await save(await vid.export({ volume: 0 }, { sink: 'memory' }));
      const eMulti = await save(await vid.export({}, {
        sounds: [{ media: bg1, volume: 0.3 }, { media: bg2, atUs: 400_000, volume: 0.3 }],
        sink: 'memory',
      }));
      const pSilentMusic = (await silent.plan({}, { sounds: [{ media: bg1, volume: 0.5, fadeInUs: 300_000, fadeOutUs: 300_000 }] })).copy;
      const eSilentMusic = await save(await silent.export({}, { sounds: [{ media: bg1, volume: 0.5, fadeInUs: 300_000, fadeOutUs: 300_000 }], sink: 'memory' }));

      const joinEdit = { parts: [{ file: 1, startUs: 0, endUs: 960_000 }, { file: 2, startUs: 0, endUs: 960_000 }] };
      const pPartial = (await reel.plan(joinEdit)).copy;
      const ePartial = await save(await reel.export(joinEdit, { sink: 'memory' }));
      const ePartialMusic = await save(await reel.export(joinEdit, { sounds: [{ media: bg1, volume: 0.25 }], sink: 'memory' }));

      const pUntouched = (await vid.plan()).copy;
      const eUntouched = await save(await vid.export({}, { sink: 'memory' }));
      const pSilent = (await silent.plan()).copy;
      const eSilent = await save(await silent.export({}, { sink: 'memory' }));

      return {
        hasBrowserAac, pMusic, eMusic, eMusicFf, eRaised, eRaisedFf, eMute, eMulti,
        pSilentMusic, eSilentMusic, pPartial, ePartial, ePartialMusic,
        pUntouched, eUntouched, pSilent, eSilent,
      };
    } finally {
      await reel.close();
      await Promise.all([vid, silent, bg1, bg2, ffVid, ffBg1].map((m) => m.close()));
      ffEng.close();
    }
  });

  // 1. Copy + music with fades: copied pictures, sound='encode', soundBy matches platform, exact frame match, loudness & fade parity vs FFmpeg.
  const wantSoundBy = r.hasBrowserAac ? 'browser' : 'ffmpeg';
  assert.deepEqual([r.pMusic.possible, r.pMusic.sound, r.eMusic.copied, r.eMusic.sound, r.eMusic.soundBy, r.eMusic.fellBack], [true, 'encode', true, 'encode', wantSoundBy, null]);
  assert.deepEqual([r.eMusicFf.copied, r.eMusicFf.sound, r.eMusicFf.soundBy, r.eMusicFf.fellBack], [true, 'encode', 'ffmpeg', null]);
  await writeFile(at('sa-music.mp4'), Buffer.from(r.eMusic.buf));
  await writeFile(at('sa-music-ff.mp4'), Buffer.from(r.eMusicFf.buf));
  await shows(at('sa-music.mp4'), origFrames, 'copy+music keeps verbatim pictures');
  assert.equal((await ffmpeg('-xerror', '-i', at('sa-music.mp4'), '-f', 'null', '-')).stderr.toString(), '');
  const [pcmMusic, pcmMusicFf] = await Promise.all([pcmFloat48k(at('sa-music.mp4')), pcmFloat48k(at('sa-music-ff.mp4'))]);
  assert.ok(Math.abs(pcmMusic.length - pcmMusicFf.length) / (48000 * 2) < 0.05, 'music duration parity');
  assert.ok(Math.abs(rmsDb(pcmMusic, 0.35, 1.55) - rmsDb(pcmMusicFf, 0.35, 1.55)) <= 0.2, 'music loudness parity <= 0.2 dB');

  // 2. Raised volume (1.8x) + fadeIn: copied pictures, sound='encode', soundBy matches platform, parity vs FFmpeg.
  assert.deepEqual([r.eRaised.copied, r.eRaised.sound, r.eRaised.soundBy, r.eRaised.fellBack], [true, 'encode', wantSoundBy, null]);
  assert.equal(r.eRaisedFf.soundBy, 'ffmpeg');
  await writeFile(at('sa-raised.mp4'), Buffer.from(r.eRaised.buf));
  await writeFile(at('sa-raised-ff.mp4'), Buffer.from(r.eRaisedFf.buf));
  await shows(at('sa-raised.mp4'), origFrames, 'copy+raised volume keeps verbatim pictures');
  const [pcmRaised, pcmRaisedFf] = await Promise.all([pcmFloat48k(at('sa-raised.mp4')), pcmFloat48k(at('sa-raised-ff.mp4'))]);
  assert.ok(Math.abs(rmsDb(pcmRaised, 0.05, 1.85) - rmsDb(pcmRaisedFf, 0.05, 1.85)) <= 0.2, 'raised volume loudness parity <= 0.2 dB');

  // 3. Muted (volume: 0): copied pictures, silent audio stream.
  assert.deepEqual([r.eMute.copied, r.eMute.sound, r.eMute.fellBack], [true, 'encode', null]);
  await writeFile(at('sa-mute.mp4'), Buffer.from(r.eMute.buf));
  const pcmMute = await pcmFloat48k(at('sa-mute.mp4'));
  assert.ok(rmsDb(pcmMute, 0, 1.9) < -60, `muted track should be silent, got ${rmsDb(pcmMute, 0, 1.9).toFixed(1)} dB`);

  // 4. Multi-track overlapping sounds + silent video + music.
  assert.deepEqual([r.eMulti.copied, r.eMulti.sound, r.eMulti.fellBack], [true, 'encode', null]);
  assert.deepEqual([r.pSilentMusic.possible, r.pSilentMusic.sound, r.eSilentMusic.copied, r.eSilentMusic.sound], [true, 'encode', true, 'encode']);
  await writeFile(at('sa-silent-music.mp4'), Buffer.from(r.eSilentMusic.buf));
  assert.equal((await streams(at('sa-silent-music.mp4'))).audio.codec_name, 'aac');
  const pcmSilentMusic = await pcmFloat48k(at('sa-silent-music.mp4'));
  const silentMusicRms = rmsDb(pcmSilentMusic, 0.4, 1.5);
  assert.ok(silentMusicRms > -32 && silentMusicRms < -22, `silent video + music carries audible audio (~-27 dB), got ${silentMusicRms.toFixed(1)} dB`);
  assert.ok(rmsDb(pcmSilentMusic, 0.02, 0.12) < rmsDb(pcmSilentMusic, 0.6, 1.2) - 4, 'fadeIn curve present');
  assert.ok(rmsDb(pcmSilentMusic, 1.78, 1.9) < rmsDb(pcmSilentMusic, 0.6, 1.2) - 4, 'fadeOut curve present');

  // 5. Partial-audio join (silent clip + audio clip), both alone and with music.
  assert.deepEqual([r.pPartial.possible, r.pPartial.sound, r.ePartial.copied, r.ePartial.sound, r.ePartial.fellBack], [true, 'encode', true, 'encode', null]);
  assert.deepEqual([r.ePartialMusic.copied, r.ePartialMusic.sound, r.ePartialMusic.fellBack], [true, 'encode', null]);
  await writeFile(at('sa-partial.mp4'), Buffer.from(r.ePartial.buf));
  await writeFile(at('sa-partial-music.mp4'), Buffer.from(r.ePartialMusic.buf));
  assert.equal((await pictures(at('sa-partial.mp4'))).length, 48);
  assert.equal((await pictures(at('sa-partial-music.mp4'))).length, 48);
  const pcmPartial = await pcmFloat48k(at('sa-partial.mp4'));
  assert.ok(rmsDb(pcmPartial, 0.05, 0.9) < -50, 'silent half of partial join stays silent');
  assert.ok(rmsDb(pcmPartial, 1.0, 1.9) > -35, 'audible half of partial join keeps sound');

  // 6. Untouched audio -> 'copy' (soundBy: null), untouched silent -> 'none' (soundBy: null).
  assert.deepEqual([r.pUntouched.sound, r.eUntouched.sound, r.eUntouched.soundBy], ['copy', 'copy', null]);
  assert.deepEqual([r.pSilent.sound, r.eSilent.sound, r.eSilent.soundBy], ['none', 'none', null]);
});

test('non-keyframe smart-cut + music and 2-file join + music stay A/V synced within 20 ms', async () => {
  // 2.4s 25fps H.264 clip (GOP=12 = 480ms) with white flashes & 1 kHz 50ms bursts at 0.24s, 1.20s, 2.04s.
  const vf = "color=c=black:s=64x64:r=25:d=2.4,drawbox=x=0:y=0:w=64:h=64:color=white:t=fill:enable='between(t,0.23,0.29)+between(t,1.19,1.25)+between(t,2.03,2.09)'";
  const af = "aevalsrc='if(between(t,0.24,0.29)+between(t,1.20,1.25)+between(t,2.04,2.09),0.7*sin(2*PI*1000*t),0)':s=48000:d=2.4";
  await ffmpeg(
    '-f', 'lavfi', '-i', vf, '-f', 'lavfi', '-i', af,
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '12', '-keyint_min', '12', '-sc_threshold', '0', '-bf', '0',
    '-colorspace', 'bt709', '-color_primaries', 'bt709', '-color_trc', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at('sync-src.mp4'),
  );
  await ffmpeg('-f', 'lavfi', '-i', 'sine=f=220:r=48000:d=5.0,volume=0.02', '-c:a', 'pcm_s16le', at('sync-quiet-bgm.wav'));

  const r = await page.run(async () => {
    const [src, bgm] = [await load('sync-src.mp4'), await load('sync-quiet-bgm.wav')];
    const reel = engine.join({ 1: src, 2: src });
    try {
      const save = async (exp) => {
        const buf = Array.from(new Uint8Array(await exp.file.arrayBuffer()));
        await exp.release();
        return { copied: exp.copied, sound: exp.sound, fellBack: exp.fellBack, buf };
      };
      const full = await save(await src.export({}, { sounds: [{ media: bgm, volume: 0.5 }], sink: 'memory' }));
      const smartCut = await save(await src.export({ parts: [{ startUs: 160_000, endUs: 2_280_000 }] }, { sounds: [{ media: bgm, volume: 0.5 }], sink: 'memory' }));
      const joined = await save(await reel.export({
        parts: [{ file: 1, startUs: 0, endUs: 1_440_000 }, { file: 2, startUs: 0, endUs: 1_440_000 }],
      }, { sounds: [{ media: bgm, volume: 0.5 }], sink: 'memory' }));
      return { full, smartCut, joined };
    } finally {
      await reel.close();
      await src.close();
      await bgm.close();
    }
  });

  assert.deepEqual([r.full.copied, r.full.sound, r.full.fellBack], [true, 'encode', null]);
  assert.deepEqual([r.smartCut.copied, r.smartCut.sound, r.smartCut.fellBack], [true, 'encode', null]);
  assert.deepEqual([r.joined.copied, r.joined.sound, r.joined.fellBack], [true, 'encode', null]);

  const checkSync = async (name, buf, expectedMs, tolMs) => {
    const p = at(name);
    await writeFile(p, Buffer.from(buf));
    const centers = burstCentersMs(await pcmFloat48k(p), 0.15);
    assert.equal(centers.length, expectedMs.length, `${name}: expected ${expectedMs.length} bursts, got ${JSON.stringify(centers)}`);
    for (let i = 0; i < expectedMs.length; i++) {
      const err = Math.abs(centers[i] - expectedMs[i]);
      assert.ok(err <= tolMs, `${name} burst #${i}: got ${centers[i].toFixed(1)} ms vs expected ${expectedMs[i]} ms (err ${err.toFixed(1)} ms > ${tolMs} ms)`);
    }
  };
  await checkSync('sync-full.mp4', r.full.buf, [265, 1225, 2065], 10);
  await checkSync('sync-smart.mp4', r.smartCut.buf, [105, 1065, 1905], 20);
  await checkSync('sync-join.mp4', r.joined.buf, [265, 1225, 1705, 2665], 20);
});

test('worker AudioEncoder faults fall back to FFmpeg AAC while preserving picture copy, and cancel leaves no stale state', async () => {
  await ffmpeg('-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=2.2', '-c:a', 'pcm_s16le', at('fault-bgm.wav'));
  const origFrames = await expected('closed264', [[0, END]]);

  const r = await page.run(async () => {
    const own = faulty();
    try {
      // Arm BEFORE own.open() so warmSound calibration runs under the fault harness (even on Linux where native AAC is absent).
      own.fail('exporter', { fault: 'audio-encoder', mode: 'error', after: 0, skipProbes: 3 });
      const [vid, bgm] = [await own.open(await bytes('closed264.mp4')), await own.open(await bytes('fault-bgm.wav'))];
      try {
        // 1. Copy + music with AudioEncoder configure error: MUST stay copied:true via FFmpeg AAC fallback.
        const copyFallback = await vid.export({}, { sounds: [{ media: bgm, volume: 0.4 }], sink: 'memory' });
        const copyBytes = Array.from(new Uint8Array(await copyFallback.file.arrayBuffer()));
        await copyFallback.release();

        // 2. Transcode + music with AudioEncoder async error: falls back to FFmpeg AAC cleanly.
        own.fail('exporter', { fault: 'audio-encoder', mode: 'error', after: 1, skipProbes: 0 });
        const transFallback = await vid.export({ brightness: 0.1 }, { sounds: [{ media: bgm, volume: 0.4 }], sink: 'memory' });
        const transBytes = Array.from(new Uint8Array(await transFallback.file.arrayBuffer()));
        await transFallback.release();

        // 3. Cancel during copy + music export, then immediately export again on the normal engine.
        const [vid2, bgm2] = [await load('closed264.mp4'), await load('fault-bgm.wav')];
        try {
          const beforeCancel = await storedFiles();
          const ac = new AbortController();
          const cancelPromise = vid2.export({}, {
            sounds: [{ media: bgm2, volume: 0.4 }],
            onProgress: () => ac.abort(),
            signal: ac.signal,
          });
          ac.abort();
          let cancelReason = null;
          try {
            const unexpected = await cancelPromise;
            await unexpected.release();
          } catch (err) {
            cancelReason = err.reason ?? err.name;
          }
          const afterCancel = await storedFiles();

          const afterReuse = await vid2.export({}, { sounds: [{ media: bgm2, volume: 0.4 }], sink: 'memory' });
          const reuseBytes = Array.from(new Uint8Array(await afterReuse.file.arrayBuffer()));
          await afterReuse.release();

          return {
            copyFallback: { copied: copyFallback.copied, sound: copyFallback.sound, soundBy: copyFallback.soundBy, fellBack: copyFallback.fellBack },
            copyBytes,
            transFallback: { copied: transFallback.copied, sound: transFallback.sound, soundBy: transFallback.soundBy, fellBack: transFallback.fellBack },
            transBytes,
            cancelReason,
            leakedCount: afterCancel - beforeCancel,
            afterReuse: { copied: afterReuse.copied, sound: afterReuse.sound, fellBack: afterReuse.fellBack },
            reuseBytes,
          };
        } finally {
          await vid2.close();
          await bgm2.close();
        }
      } finally {
        await vid.close();
        await bgm.close();
      }
    } finally {
      own.close();
    }
  });

  assert.equal(r.copyFallback.copied, true, 'AudioEncoder fault must keep picture copy');
  assert.equal(r.copyFallback.sound, 'encode');
  assert.equal(r.copyFallback.soundBy, 'ffmpeg');
  assert.ok(r.copyFallback.fellBack, 'AudioEncoder fault must record fellBack');
  await writeFile(at('fault-copy.mp4'), Buffer.from(r.copyBytes));
  await shows(at('fault-copy.mp4'), origFrames, 'fault fallback keeps verbatim pictures');
  assert.equal((await ffmpeg('-xerror', '-i', at('fault-copy.mp4'), '-f', 'null', '-')).stderr.toString(), '');

  assert.equal(r.transFallback.copied, false);
  assert.equal(r.transFallback.sound, 'encode');
  assert.equal(r.transFallback.soundBy, 'ffmpeg');
  assert.ok(r.transFallback.fellBack);
  await writeFile(at('fault-trans.mp4'), Buffer.from(r.transBytes));
  assert.equal((await ffmpeg('-xerror', '-i', at('fault-trans.mp4'), '-f', 'null', '-')).stderr.toString(), '');

  assert.equal(r.cancelReason, 'cancelled');
  assert.equal(r.leakedCount, 0);
  assert.deepEqual(r.afterReuse, { copied: true, sound: 'encode', fellBack: null });
  await writeFile(at('fault-reuse.mp4'), Buffer.from(r.reuseBytes));
  await shows(at('fault-reuse.mp4'), origFrames, 'post-cancel reuse keeps verbatim pictures');
});

test('WASM FFmpeg raw bridge decode (prefer.decode=ffmpeg) and HEVC smart-cut preserve exact frames and studio colour range', async () => {
  // 1. Solid studio-range clips (BT.709 and BT.601, bf=3) exported with prefer:{decode:'ffmpeg'} must copy cleanly with zero seam colour shift.
  for (const [tag, cs, cp, trc] of [
    ['709', 'bt709', 'bt709', 'bt709'],
    ['601', 'smpte170m', 'smpte170m', 'smpte170m'],
  ]) {
    const fn = `raw-bridge-${tag}.mp4`;
    await ffmpeg(
      '-f', 'lavfi', '-i', 'color=c=#B07040:s=320x180:r=30:d=6',
      '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=6',
      '-vf', `scale=out_color_matrix=${cs}:out_range=tv,format=yuv420p`,
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-profile:v', 'high', '-preset', 'ultrafast',
      '-g', '60', '-keyint_min', '60', '-sc_threshold', '0', '-bf', '3', '-x264-params', 'open-gop=0:b-adapt=0',
      '-colorspace', cs, '-color_primaries', cp, '-color_trc', trc, '-color_range', 'tv',
      '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at(fn),
    );
    const out = await exported(fn, edit([[1_300_000, 4_700_000]]), {}, { decode: 'ffmpeg' });
    assert.deepEqual([out.copied, out.fellBack], [true, null], `${tag} prefer.decode=ffmpeg must smart-cut copy`);
    const { stderr } = await ffmpeg('-xerror', '-i', out.path, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${tag} ffmpeg -xerror`);
    // Compare Y/U/V across the head bridge (0.2s) and copied interior (1.5s): studio-range colours must match within <=2.
    const sampleYuv = async (p, seekS) => {
      const { stdout } = await ffmpeg('-ss', String(seekS), '-i', p, '-frames:v', '1', '-pix_fmt', 'yuv420p', '-f', 'rawvideo', '-');
      const w = 320, h = 180;
      const y = stdout[Math.floor(h / 2) * w + Math.floor(w / 2)];
      const u = stdout[w * h + Math.floor(h / 4) * (w / 2) + Math.floor(w / 4)];
      const v = stdout[w * h + (w * h) / 4 + Math.floor(h / 4) * (w / 2) + Math.floor(w / 4)];
      return [y, u, v];
    };
    const bYuv = await sampleYuv(out.path, 0.2);
    const cYuv = await sampleYuv(out.path, 1.5);
    const maxD = Math.max(Math.abs(bYuv[0] - cYuv[0]), Math.abs(bYuv[1] - cYuv[1]), Math.abs(bYuv[2] - cYuv[2]));
    assert.ok(maxD <= 2, `${tag} seam YUV drift too large: bridge=${bYuv} copy=${cYuv} maxD=${maxD}`);
    // Also verify bridge and copied frames carry identical VUI colour tags and matching RGB24 pixels (catches encoders omitting VUI colour_description).
    const frameTags = async (interval) => {
      const { stdout } = await run('ffprobe', [
        '-v', 'error', '-select_streams', 'v:0', '-show_frames', '-read_intervals', interval,
        '-show_entries', 'frame=color_range,color_space,color_primaries,color_transfer', '-of', 'compact=p=0', out.path,
      ]);
      return stdout.toString().trim().split('|').filter((s) => s.startsWith('color_')).join('|');
    };
    const bTags = await frameTags('%+#1');
    const cTags = await frameTags('1.2%+#1');
    assert.equal(bTags, cTags, `${tag} bridge vs copied VUI colour tags diverged: bridge=[${bTags}] copy=[${cTags}]`);
    const sampleRgb = async (seekS) => {
      const { stdout } = await ffmpeg('-ss', String(seekS), '-i', out.path, '-frames:v', '1', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-');
      const off = (Math.floor(180 / 2) * 320 + Math.floor(320 / 2)) * 3;
      return [stdout[off], stdout[off + 1], stdout[off + 2]];
    };
    const bRgb = await sampleRgb(0.2);
    const cRgb = await sampleRgb(1.5);
    const maxRgbD = Math.max(Math.abs(bRgb[0] - cRgb[0]), Math.abs(bRgb[1] - cRgb[1]), Math.abs(bRgb[2] - cRgb[2]));
    assert.ok(maxRgbD <= 4, `${tag} seam RGB24 drift too large: bridge=${bRgb} copy=${cRgb} maxRgbD=${maxRgbD}`);
  }

  // 2. 8-bit SDR HEVC (if libx265 is installed): keyframe cut always copies; non-keyframe cut smart-cuts when browser HEVC VideoEncoder is available, or falls back cleanly when absent.
  const encList = (await run('ffmpeg', ['-hide_banner', '-encoders'])).stdout.toString();
  if (encList.includes('libx265')) {
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=6',
      '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=6',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-tag:v', 'hvc1',
      '-x265-params', 'keyint=60:min-keyint=60:scenecut=0:open-gop=0:bframes=2:log-level=error',
      '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at('hevc-sdr.mp4'),
    );
    const kfPlan = await plan('hevc-sdr.mp4', edit([[0, 4_000_000]]));
    assert.deepEqual([kfPlan.possible, kfPlan.encodedUs], [true, 0], `HEVC keyframe copy plan: ${JSON.stringify(kfPlan)}`);
    const kfOut = await exported('hevc-sdr.mp4', edit([[0, 4_000_000]]));
    assert.deepEqual([kfOut.copied, kfOut.fellBack], [true, null], 'HEVC keyframe copy export');
    const smartPlan = await plan('hevc-sdr.mp4', edit([[1_300_000, 4_700_000]]));
    const smartOut = await exported('hevc-sdr.mp4', edit([[1_300_000, 4_700_000]]));
    assert.equal(smartOut.copied, smartPlan.possible, `HEVC non-kf copy=${smartOut.copied} must match plan=${smartPlan.possible} (fellBack=${smartOut.fellBack})`);
    const { stderr } = await ffmpeg('-xerror', '-i', smartOut.path, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', 'HEVC non-kf ffmpeg -xerror');

    // Open-GOP HEVC (CRAs at 2s/4s/8s/10s, clean IDR at 0s and 6s): non-keyframe cut on piece 0 must bridge past CRAs to the clean IDR at 6s so copy_video never rejects it.
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=6',
      '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=6',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-tag:v', 'hvc1',
      '-x265-params', 'keyint=60:min-keyint=60:scenecut=0:open-gop=1:bframes=2:log-level=error',
      '-c:a', 'aac', '-b:a', '128k', at('hevc-opengop-seg.mp4'),
    );
    await writeFile(at('hevc-opengop.txt'), `file '${at('hevc-opengop-seg.mp4')}'\nfile '${at('hevc-opengop-seg.mp4')}'\n`);
    await ffmpeg('-f', 'concat', '-safe', '0', '-i', at('hevc-opengop.txt'), '-c', 'copy', '-movflags', '+faststart', at('hevc-opengop.mp4'));
    const openPlan = await plan('hevc-opengop.mp4', edit([[500_000, 10_500_000]]));
    const openOut = await exported('hevc-opengop.mp4', edit([[500_000, 10_500_000]]));
    assert.equal(openOut.copied, openPlan.possible, `Open-GOP HEVC copy=${openOut.copied} must match plan=${openPlan.possible} (fellBack=${openOut.fellBack})`);
    if (openPlan.possible) {
      assert.equal(openOut.fellBack, null, `Open-GOP HEVC fell back: ${openOut.fellBack}`);
      assert.ok(openPlan.encodedUs >= 5_000_000, `expected bridge past CRA to 6s IDR, got encodedUs=${openPlan.encodedUs}`);
    }
    const { stderr: openErr } = await ffmpeg('-xerror', '-i', openOut.path, '-f', 'null', '-');
    assert.equal(openErr.toString(), '', 'Open-GOP HEVC ffmpeg -xerror');

    // MPEG-TS (Annex B) HEVC source: multi-stsd hvc1 via AV_PKT_DATA_NEW_EXTRADATA must decode cleanly with full frame count.
    await ffmpeg('-i', at('hevc-sdr.mp4'), '-c', 'copy', '-bsf:v', 'hevc_mp4toannexb', at('hevc-sdr.ts'));
    const tsPlan = await plan('hevc-sdr.ts', edit([[1_300_000, 4_700_000]]));
    const tsOut = await exported('hevc-sdr.ts', edit([[1_300_000, 4_700_000]]));
    assert.equal(tsOut.copied, tsPlan.possible, `HEVC MPEG-TS copy=${tsOut.copied} must match plan=${tsPlan.possible} (fellBack=${tsOut.fellBack})`);
    const { stderr: tsErr } = await ffmpeg('-xerror', '-i', tsOut.path, '-f', 'null', '-');
    assert.equal(tsErr.toString(), '', 'HEVC MPEG-TS ffmpeg -xerror');
    const { stdout: tsCnt } = await run('ffprobe', ['-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries', 'stream=nb_read_frames', '-of', 'default=nw=1:nk=1', tsOut.path]);
    assert.ok(Math.abs(Number(tsCnt.trim()) - 102) <= 1, `HEVC MPEG-TS frame count: got ${tsCnt.trim()}, want ~102`);

    // HEVC with RADL leading frames (IDR_W_RADL + radl=2): bridges must decode past IDR_W_RADL so leading frames are never dropped.
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=6',
      '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=6',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-tag:v', 'hvc1',
      '-x265-params', 'keyint=60:min-keyint=60:scenecut=0:open-gop=0:bframes=3:b-adapt=0:radl=2:log-level=error',
      '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at('hevc-radl.mp4'),
    );
    // Regression check at the WASM demux layer (runs even without a browser HEVC HW encoder):
    // BridgeCoder opens a preview demux job (output=null, decodeOutside=true, encodeOutside=true);
    // IDR_W_RADL keyframes MUST report pkt.clean === false so browser-decode bridges never stop before RADL leading frames,
    // while closed-GOP IDR_N_LP keyframes (hevc-sdr.mp4) still report pkt.clean === true.
    const demuxClean = await page.run(async () => {
      const code = `
        import { loadFfmpeg } from '${location.origin}/src/load.js';
        onunhandledrejection = ({ reason }) => { throw reason; };
        onmessage = async ({ data: { radl, sdr } }) => {
          const ff = await loadFfmpeg();
          const inspect = (blob) => {
            const job = ff.openJob(blob, null, {
              parts: [{ startUs: 0, endUs: 6_000_000, speed: 1 }],
              video: true, audio: false, decodeOutside: true, encodeOutside: true,
              width: 320, height: 180, fpsNum: 30, fpsDen: 1, videoBitRate: 0, audioBitRate: 0,
              videoFilters: '', audioFilters: '',
            });
            const keys = [];
            try {
              for (let step; (step = job.step()) !== 0; ) {
                if (step === 2) {
                  const pkt = job.packet();
                  if (pkt.key) keys.push({ ptsUs: pkt.ptsUs, clean: pkt.clean });
                }
              }
            } finally {
              job.close();
            }
            return keys;
          };
          postMessage({ radl: inspect(radl), sdr: inspect(sdr) });
        };
      `;
      const worker = new Worker(URL.createObjectURL(new Blob([code], { type: 'text/javascript' })), { type: 'module' });
      const done = new Promise((resolve, reject) => Object.assign(worker, {
        onmessage: ({ data }) => resolve(data),
        onerror: (event) => reject(new Error(event.message)),
      }));
      worker.postMessage({ radl: await bytes('hevc-radl.mp4'), sdr: await bytes('hevc-sdr.mp4') });
      return done.finally(() => worker.terminate());
    });
    const radlInterior = demuxClean.radl.filter((k) => k.ptsUs > 0);
    assert.ok(radlInterior.length >= 2, `expected >=2 interior IDR_W_RADL keys, got ${JSON.stringify(demuxClean.radl)}`);
    assert.ok(radlInterior.every((k) => !k.clean), `IDR_W_RADL must report clean=false on bridge demux: ${JSON.stringify(demuxClean.radl)}`);
    assert.ok(demuxClean.sdr.length >= 2 && demuxClean.sdr.every((k) => k.clean), `IDR_N_LP must report clean=true: ${JSON.stringify(demuxClean.sdr)}`);

    for (const [label, parts, wantFrames] of [
      ['HEVC RADL [1.3,4.7]', [[1_300_000, 4_700_000]], 102],
      ['HEVC RADL [0,2.0]', [[0, 2_000_000]], 60],
    ]) {
      const rPlan = await plan('hevc-radl.mp4', edit(parts));
      const rOut = await exported('hevc-radl.mp4', edit(parts));
      assert.equal(rOut.copied, rPlan.possible, `${label} copy=${rOut.copied} must match plan=${rPlan.possible} (fellBack=${rOut.fellBack})`);
      const { stderr: rErr } = await ffmpeg('-xerror', '-i', rOut.path, '-f', 'null', '-');
      assert.equal(rErr.toString(), '', `${label} ffmpeg -xerror`);
      const { stdout: rCnt } = await run('ffprobe', ['-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries', 'stream=nb_read_frames', '-of', 'default=nw=1:nk=1', rOut.path]);
      assert.equal(Number(rCnt.trim()), wantFrames, `${label}: expected exact ${wantFrames} frames (no dropped RADL leading frames), got ${rCnt.trim()}`);
    }

    // 1-frame bridge immediately before a 2.0s IDR + 2-file HEVC join (with different CTU/SPS), then play & seek all 4
    // HEVC smart-cut outputs in browser <video> to ensure Chrome/WebKit never hit PIPELINE_ERROR_DECODE across seams.
    if (smartPlan.possible) {
      const oneFrameOut = await exported('hevc-sdr.mp4', edit([[1_966_667, 4_700_000]]));
      assert.deepEqual([oneFrameOut.copied, oneFrameOut.fellBack], [true, null], 'HEVC 1-frame bridge copy');
      const { stderr: ofErr } = await ffmpeg('-xerror', '-i', oneFrameOut.path, '-f', 'null', '-');
      assert.equal(ofErr.toString(), '', 'HEVC 1-frame bridge ffmpeg -xerror');

      await ffmpeg(
        '-f', 'lavfi', '-i', 'testsrc2=s=320x180:r=30:d=6',
        '-f', 'lavfi', '-i', 'sine=f=660:r=48000:d=6',
        '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast', '-tag:v', 'hvc1',
        '-x265-params', 'keyint=60:min-keyint=60:scenecut=0:open-gop=0:bframes=2:ctu=32:log-level=error',
        '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at('hevc-sdr-b.mp4'),
      );
      const joined = await page.run(async () => {
        const [a, b] = await Promise.all(['hevc-sdr.mp4', 'hevc-sdr-b.mp4'].map(load));
        const reel = engine.join({ 1: a, 2: b });
        try {
          const parts = [1, 2].map((file) => ({ file, startUs: 1_300_000, endUs: 3_300_000 }));
          const { file, copied, fellBack } = await reel.export({ parts }, { sink: 'memory' });
          return { copied, fellBack, bytes: Array.from(new Uint8Array(await file.arrayBuffer())) };
        } finally {
          await reel.close();
          await Promise.all([a, b].map((m) => m.close()));
        }
      });
      assert.deepEqual([joined.copied, joined.fellBack], [true, null], 'HEVC 2-file join copy');
      await writeFile(at('hevc-join.mp4'), Buffer.from(joined.bytes));
      const { stderr: jErr } = await ffmpeg('-xerror', '-i', at('hevc-join.mp4'), '-f', 'null', '-');
      assert.equal(jErr.toString(), '', 'HEVC 2-file join ffmpeg -xerror');
      assert.equal((await pictures(at('hevc-join.mp4'))).length, 120, 'HEVC 2-file join: 2 s of each, 30 pictures a second');

      const playCheck = async (label, filePath) => {
        const name = filePath.slice(dir.length + 1);
        const res = await page.run(async (rel) => {
          const v = document.createElement('video');
          v.muted = true;
          v.preload = 'auto';
          document.body.append(v);
          const url = URL.createObjectURL(await bytes(rel));
          try {
            let frames = 0;
            const onFrame = () => {
              frames++;
              if (v.requestVideoFrameCallback) v.requestVideoFrameCallback(onFrame);
            };
            if (v.requestVideoFrameCallback) v.requestVideoFrameCallback(onFrame);
            const how = await new Promise((resolve) => {
              const t = setTimeout(() => resolve('timeout'), 15_000);
              v.onerror = () => { clearTimeout(t); resolve(`error ${v.error?.code} ${v.error?.message || ''}`); };
              v.onended = () => { clearTimeout(t); resolve('ended'); };
              v.src = url;
              v.play().catch((e) => { clearTimeout(t); resolve(`play-reject ${e?.message || e}`); });
            });
            const seeks = [];
            if (how === 'ended' && Number.isFinite(v.duration) && v.duration > 0) {
              for (const f of [0.05, 0.3, 0.5, 0.75, 0.95]) {
                const s = await new Promise((resolve) => {
                  const t = setTimeout(() => resolve('hang'), 5000);
                  v.onseeked = () => { clearTimeout(t); resolve('ok'); };
                  v.onerror = () => { clearTimeout(t); resolve(`error ${v.error?.code} ${v.error?.message || ''}`); };
                  v.currentTime = v.duration * f;
                });
                seeks.push(s);
                if (s !== 'ok') break;
              }
            }
            return { how, frames, at: v.currentTime, len: v.duration, seeks };
          } finally {
            v.remove();
            URL.revokeObjectURL(url);
          }
        }, name);
        assert.equal(res.how, 'ended', `${label} <video> playback failed: ${JSON.stringify(res)}`);
        assert.deepEqual(res.seeks, ['ok', 'ok', 'ok', 'ok', 'ok'], `${label} <video> seeks failed: ${JSON.stringify(res)}`);
        assert.ok(res.frames > 0, `${label} <video> rendered 0 frames: ${JSON.stringify(res)}`);
      };
      await playCheck('HEVC MP4 smart-cut', smartOut.path);
      await playCheck('HEVC MPEG-TS smart-cut', tsOut.path);
      await playCheck('HEVC 1-frame bridge', oneFrameOut.path);
      await playCheck('HEVC 2-file join', at('hevc-join.mp4'));
    }
  }
});

test('joined MPEG-TS copies whole when same size, preserves mid-stream HEVC sets, and falls back on incompatible SPS, ADTS change, truncation, or real corruption', async () => {
  const lastPidCC = (buf, wantPid) => {
    let cc = -1;
    for (let i = 0; i < Math.floor(buf.length / 188); i++) {
      const o = i * 188;
      if ((((buf[o + 1] & 0x1f) << 8) | buf[o + 2]) === wantPid) cc = buf[o + 3] & 0xf;
    }
    return cc;
  };
  // Shifts every packet's CC on `wantPid` by a constant delta mod 16 so intra-segment continuity stays valid
  // while guaranteeing the last CC is never 15 (forcing a CC jump into the next segment's CC=0 regardless of x264/x265 version).
  const forceJoinJump = (src, wantPid = 0x0100) => {
    if (lastPidCC(src, wantPid) !== 15) return src;
    const out = Buffer.from(src);
    for (let i = 0; i < Math.floor(out.length / 188); i++) {
      const o = i * 188;
      if ((((out[o + 1] & 0x1f) << 8) | out[o + 2]) === wantPid) {
        out[o + 3] = (out[o + 3] & 0xf0) | (((out[o + 3] & 0x0f) + 5) & 0x0f);
      }
    }
    return out;
  };
  const cutMidLastPicture = (buf, wantPid = 0x0100) => {
    const starts = [];
    for (let i = 0; i < Math.floor(buf.length / 188); i++) {
      const o = i * 188;
      if ((((buf[o + 1] & 0x1f) << 8) | buf[o + 2]) === wantPid && (buf[o + 1] & 0x40)) starts.push(i);
    }
    const last = starts.at(-1);
    const tail = [];
    for (let i = last; i < Math.floor(buf.length / 188); i++) {
      const o = i * 188;
      if ((((buf[o + 1] & 0x1f) << 8) | buf[o + 2]) === wantPid) tail.push(i);
    }
    assert.ok(tail.length >= 2, 'expected multi-packet last picture');
    return buf.subarray(0, tail[Math.floor(tail.length / 2)] * 188);
  };
  // Two H.264 MPEG-TS segments concatenated with continuous non-overlapping timestamps: CC resets at the join seam.
  const h264A = forceJoinJump((await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=1.8',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-output_ts_offset', '0', '-f', 'mpegts', '-',
  )).stdout);
  assert.notEqual(lastPidCC(h264A, 0x0100), 15, 'expected H.264 segment 1 to force a CC jump at the join seam');
  const h264B = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-output_ts_offset', '1.8', '-f', 'mpegts', '-',
  )).stdout;
  const joinedH264 = Buffer.concat([h264A, h264B]);
  await writeFile(at('joined-same-264.ts'), joinedH264);

  // Drop one mid-PES (PUSI=0) video TS packet and flip TEI=1 on another copy: both must still fall back.
  let midIdx = -1;
  for (let i = 50; i < Math.floor(joinedH264.length / 188) - 20; i++) {
    const o = i * 188;
    const pid = ((joinedH264[o + 1] & 0x1f) << 8) | joinedH264[o + 2];
    const pusi = (joinedH264[o + 1] >> 6) & 1;
    if (pid === 0x0100 && pusi === 0) {
      midIdx = i;
      break;
    }
  }
  assert.ok(midIdx > 0, 'expected a mid-PES video TS packet');
  await writeFile(at('joined-drop-264.ts'), Buffer.concat([joinedH264.subarray(0, midIdx * 188), joinedH264.subarray((midIdx + 1) * 188)]));
  const teiBuf = Buffer.from(joinedH264);
  teiBuf[midIdx * 188 + 1] |= 0x80;
  await writeFile(at('joined-tei-264.ts'), teiBuf);

  // First segment cut off mid-last-picture must fall back instead of passing as a clean join.
  await writeFile(at('joined-cutlast-264.ts'), Buffer.concat([forceJoinJump(cutMidLastPicture(h264A)), h264B]));

  // Mid-stream H.264 incompatibilities (size, 4:2:2, interlaced) must all fall back to re-encoding.
  const h264Small = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=240x320:r=25:d=2',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-output_ts_offset', '1.8', '-f', 'mpegts', '-',
  )).stdout;
  const h264_422 = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-c:v', 'libx264', '-pix_fmt', 'yuv422p', '-g', '25', '-bf', '0',
    '-output_ts_offset', '1.8', '-f', 'mpegts', '-',
  )).stdout;
  const h264Inter = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-flags', '+ilme+ildct', '-x264-params', 'tff=1',
    '-output_ts_offset', '1.8', '-f', 'mpegts', '-',
  )).stdout;
  await writeFile(at('joined-size-264.ts'), Buffer.concat([h264A, h264Small]));
  await writeFile(at('joined-422-264.ts'), Buffer.concat([h264A, h264_422]));
  await writeFile(at('joined-inter-264.ts'), Buffer.concat([h264A, h264Inter]));

  // Joined H.264 + AAC: same ADTS copies both; changed sample rate or channel count re-encodes audio while copying video.
  const sndA = forceJoinJump((await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=1.93',
    '-map', '0:v', '-map', '1:a',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-c:a', 'aac', '-ac', '2', '-b:a', '96k',
    '-output_ts_offset', '10', '-f', 'mpegts', '-',
  )).stdout);
  const sndSame = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=2',
    '-map', '0:v', '-map', '1:a',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-c:a', 'aac', '-ac', '2', '-b:a', '96k',
    '-output_ts_offset', '12', '-f', 'mpegts', '-',
  )).stdout;
  const snd44 = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-f', 'lavfi', '-i', 'sine=f=1000:r=44100:d=2',
    '-map', '0:v', '-map', '1:a',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-c:a', 'aac', '-ac', '2', '-ar', '44100', '-b:a', '96k',
    '-output_ts_offset', '12', '-f', 'mpegts', '-',
  )).stdout;
  const sndMono = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
    '-f', 'lavfi', '-i', 'sine=f=1000:r=48000:d=2',
    '-map', '0:v', '-map', '1:a',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-c:a', 'aac', '-ac', '1', '-b:a', '64k',
    '-output_ts_offset', '12', '-f', 'mpegts', '-',
  )).stdout;
  await writeFile(at('joined-snd-same.ts'), Buffer.concat([sndA, sndSame]));
  await writeFile(at('joined-snd-44.ts'), Buffer.concat([sndA, snd44]));
  await writeFile(at('joined-snd-mono.ts'), Buffer.concat([sndA, sndMono]));

  // Container-cropped MP4 whose stsd height (232) is smaller than its inline SPS height (240) must still copy.
  const croppedMp4 = Buffer.from((await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=1',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-x264-params', 'repeat-headers=1',
    '-movflags', 'frag_keyframe+empty_moov', '-f', 'mp4', '-',
  )).stdout);
  const stsdOff = croppedMp4.indexOf(Buffer.from('stsd'));
  const avc1Off = stsdOff > 0 ? croppedMp4.indexOf(Buffer.from('avc1'), stsdOff) : -1;
  assert.ok(avc1Off > 0 && croppedMp4.readUInt16BE(avc1Off + 30) === 240, 'expected avc1 height 240');
  croppedMp4.writeUInt16BE(232, avc1Off + 30);
  await writeFile(at('cropped-inline-sps.mp4'), croppedMp4);

  // Large >512 KiB pictures joined cleanly must copy; dropping 8 TS packets past 512 KiB from the seam's preceding
  // picture start must still be seen and fall back rather than being truncated by a fixed scan window.
  const bigA = forceJoinJump((await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=800x450:r=25:d=0.12,noise=alls=80:allf=t',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-qp', '2', '-pix_fmt', 'yuv420p', '-g', '3', '-bf', '0',
    '-output_ts_offset', '10', '-f', 'mpegts', '-',
  )).stdout);
  const bigB = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=800x450:r=25:d=0.12,noise=alls=80:allf=t,negate',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-qp', '2', '-pix_fmt', 'yuv420p', '-g', '3', '-bf', '0',
    '-output_ts_offset', '10.12', '-f', 'mpegts', '-',
  )).stdout;
  const bigBStarts = [];
  for (let i = 0; i < Math.floor(bigB.length / 188); i++) {
    const o = i * 188;
    if ((((bigB[o + 1] & 0x1f) << 8) | bigB[o + 2]) === 0x0100 && (bigB[o + 1] & 0x40)) bigBStarts.push(i);
  }
  assert.ok(bigBStarts.length >= 2 && (bigBStarts[1] - bigBStarts[0]) * 188 > 512 * 1024, 'expected >512 KiB picture');
  const dropAt = bigBStarts[0] + Math.floor((80 * 1024) / 184);
  await writeFile(at('joined-big-clean.ts'), Buffer.concat([bigA, bigB]));
  await writeFile(at('joined-big-dmg.ts'), Buffer.concat([bigA, bigB.subarray(0, dropAt * 188), bigB.subarray((dropAt + 8) * 188)]));

  // Open-GOP H.264 cuts concatenated with continuous timestamps: the second part starts on an open-GOP
  // recovery point (not an IDR), so it must fall back to re-encoding instead of copying broken references.
  const open264Whole = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=6',
    '-c:v', 'libx264', '-preset', 'veryfast', '-pix_fmt', 'yuv420p',
    '-g', '27', '-keyint_min', '27', '-sc_threshold', '0', '-bf', '2', '-b_strategy', '0',
    '-x264-params', 'open-gop=1', '-f', 'mpegts', '-',
  )).stdout;
  await writeFile(at('open264-whole.ts'), open264Whole);
  const open264A = forceJoinJump((await ffmpeg('-copyts', '-i', at('open264-whole.ts'), '-t', '2', '-c', 'copy', '-f', 'mpegts', '-')).stdout);
  const open264B = (await ffmpeg('-copyts', '-ss', '4.5', '-i', at('open264-whole.ts'), '-c', 'copy', '-f', 'mpegts', '-')).stdout;
  await writeFile(at('joined-opengop-264.ts'), Buffer.concat([open264A, open264B]));

  // [name, wantCopied, wantSound ('none'|'copy'|'encode'|null), wantFrames]
  const cases = [
    ['joined-same-264.ts', true, 'none', 95],
    ['joined-size-264.ts', false, null, 95],
    ['joined-422-264.ts', false, null, 95],
    ['joined-inter-264.ts', false, null, null],
    ['joined-opengop-264.ts', false, null, null],
    ['joined-cutlast-264.ts', false, null, null],
    ['joined-drop-264.ts', false, null, null],
    ['joined-tei-264.ts', false, null, null],
    ['joined-big-clean.ts', true, 'none', 6],
    ['joined-big-dmg.ts', false, null, null],
    ['joined-snd-same.ts', true, 'copy', 100],
    ['joined-snd-44.ts', true, 'encode', 100],
    ['joined-snd-mono.ts', true, 'encode', 100],
    ['cropped-inline-sps.mp4', true, 'none', 25],
  ];

  // MP3 sample-rate or channel change across a join must copy video and re-encode audio.
  const encList = (await ffmpeg('-hide_banner', '-encoders')).stdout.toString();
  if (encList.includes('libmp3lame')) {
    const mp3A = forceJoinJump((await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-f', 'lavfi', '-i', 'sine=f=440:r=48000:d=2',
      '-map', '0:v', '-map', '1:a',
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
      '-c:a', 'libmp3lame', '-ac', '2', '-ar', '48000', '-b:a', '128k',
      '-output_ts_offset', '10', '-f', 'mpegts', '-',
    )).stdout);
    const mp3Same = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-f', 'lavfi', '-i', 'sine=f=880:r=48000:d=2',
      '-map', '0:v', '-map', '1:a',
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
      '-c:a', 'libmp3lame', '-ac', '2', '-ar', '48000', '-b:a', '128k',
      '-output_ts_offset', '12.1', '-f', 'mpegts', '-',
    )).stdout;
    const mp3Rate44 = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-f', 'lavfi', '-i', 'sine=f=880:r=44100:d=2',
      '-map', '0:v', '-map', '1:a',
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
      '-c:a', 'libmp3lame', '-ac', '2', '-ar', '44100', '-b:a', '128k',
      '-output_ts_offset', '12.1', '-f', 'mpegts', '-',
    )).stdout;
    const mp3Mono = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-f', 'lavfi', '-i', 'sine=f=880:r=48000:d=2',
      '-map', '0:v', '-map', '1:a',
      '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
      '-c:a', 'libmp3lame', '-ac', '1', '-ar', '48000', '-b:a', '96k',
      '-output_ts_offset', '12.1', '-f', 'mpegts', '-',
    )).stdout;
    await writeFile(at('joined-mp3-same.ts'), Buffer.concat([mp3A, mp3Same]));
    await writeFile(at('joined-mp3-44.ts'), Buffer.concat([mp3A, mp3Rate44]));
    await writeFile(at('joined-mp3-mono.ts'), Buffer.concat([mp3A, mp3Mono]));
    cases.push(
      ['joined-mp3-same.ts', true, 'copy', 100],
      ['joined-mp3-44.ts', true, 'encode', 100],
      ['joined-mp3-mono.ts', true, 'encode', 100],
    );
  }

  // Also test joined HEVC MPEG-TS (same VPS/SPS with different PPS -> copy; different size / CTU / 10-bit / level / stored height / open-GOP / truncated -> fall back).
  if (encList.includes('libx265')) {
    const hevcA = forceJoinJump((await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ref=1:level-idc=2.0:info=0:log-level=error',
      '-output_ts_offset', '0', '-f', 'mpegts', '-',
    )).stdout);
    assert.notEqual(lastPidCC(hevcA, 0x0100), 15, 'expected HEVC segment 1 to force a CC jump at the join seam');
    const hevcB = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ref=1:level-idc=2.0:deblock=-1,-1:info=0:log-level=error',
      '-output_ts_offset', '2', '-f', 'mpegts', '-',
    )).stdout;
    const hevcLevel = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ref=1:level-idc=2.1:info=0:log-level=error',
      '-output_ts_offset', '2', '-f', 'mpegts', '-',
    )).stdout;
    const hevcSmall = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=240x320:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ref=1:level-idc=2.0:info=0:log-level=error',
      '-output_ts_offset', '2', '-f', 'mpegts', '-',
    )).stdout;
    const hevcCtu16 = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ctu=16:max-tu-size=16:info=0:log-level=error',
      '-output_ts_offset', '2', '-f', 'mpegts', '-',
    )).stdout;
    const hevc10 = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p10le', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:info=0:log-level=error',
      '-output_ts_offset', '2', '-f', 'mpegts', '-',
    )).stdout;
    // Same 320x248 display size, chroma, depth, CTU, and level, but 248 vs 256 stored lines (min-cu-size 8 vs 16).
    const hevcStored248 = forceJoinJump((await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x248:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ref=1:min-cu-size=8:info=0:log-level=error',
      '-output_ts_offset', '0', '-f', 'mpegts', '-',
    )).stdout);
    const hevcStored256 = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x248:r=25:d=2',
      '-c:v', 'libx265', '-pix_fmt', 'yuv420p', '-preset', 'ultrafast',
      '-x265-params', 'keyint=25:min-keyint=25:bframes=0:ref=1:min-cu-size=16:info=0:log-level=error',
      '-output_ts_offset', '2', '-f', 'mpegts', '-',
    )).stdout;
    // Open-GOP HEVC cuts concatenated: second part begins on a CRA (not IDR/BLA), so it must fall back.
    const open265Whole = (await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=s=320x240:r=25:d=6',
      '-c:v', 'libx265', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p',
      '-x265-params', 'keyint=27:min-keyint=27:scenecut=0:bframes=2:b-adapt=0:open-gop=1:info=0:log-level=error',
      '-f', 'mpegts', '-',
    )).stdout;
    await writeFile(at('open265-whole.ts'), open265Whole);
    const open265A = forceJoinJump((await ffmpeg('-copyts', '-i', at('open265-whole.ts'), '-t', '2', '-c', 'copy', '-f', 'mpegts', '-')).stdout);
    const open265B = (await ffmpeg('-copyts', '-ss', '4.5', '-i', at('open265-whole.ts'), '-c', 'copy', '-f', 'mpegts', '-')).stdout;
    await writeFile(at('joined-same-265.ts'), Buffer.concat([hevcA, hevcB]));
    await writeFile(at('joined-level-265.ts'), Buffer.concat([hevcA, hevcLevel]));
    await writeFile(at('joined-stored-265.ts'), Buffer.concat([hevcStored248, hevcStored256]));
    await writeFile(at('joined-opengop-265.ts'), Buffer.concat([open265A, open265B]));
    await writeFile(at('joined-size-265.ts'), Buffer.concat([hevcA, hevcSmall]));
    await writeFile(at('joined-ctu-265.ts'), Buffer.concat([hevcA, hevcCtu16]));
    await writeFile(at('joined-10bit-265.ts'), Buffer.concat([hevcA, hevc10]));
    await writeFile(at('joined-cutlast-265.ts'), Buffer.concat([forceJoinJump(cutMidLastPicture(hevcA)), hevcB]));
    cases.push(
      ['joined-same-265.ts', true, 'none', 100],
      ['joined-level-265.ts', false, null, 100],
      ['joined-stored-265.ts', false, null, 100],
      ['joined-opengop-265.ts', false, null, null],
      ['joined-size-265.ts', false, null, 100],
      ['joined-ctu-265.ts', false, null, 100],
      ['joined-10bit-265.ts', false, null, 100],
      ['joined-cutlast-265.ts', false, null, null],
    );
  }

  for (const [name, wantCopied, wantSound, wantFrames] of cases) {
    const r = await page.run(async (file) => {
      const media = await load(file);
      try {
        const { file: out, copied, sound, fellBack } = await media.export({}, { sink: 'memory' });
        return { copied, sound, fellBack, bytes: Array.from(new Uint8Array(await out.arrayBuffer())) };
      } finally {
        await media.close();
      }
    }, name);
    assert.equal(r.copied, wantCopied, `${name}: copied=${r.copied}, sound=${r.sound}, fellBack=${r.fellBack}`);
    if (wantSound !== null) {
      assert.equal(r.sound, wantSound, `${name}: sound=${r.sound}, fellBack=${r.fellBack}`);
    }
    if (wantCopied && wantSound !== 'encode') {
      assert.equal(r.fellBack, null, `${name}: unexpected fellBack=${r.fellBack}`);
    } else {
      assert.equal(typeof r.fellBack, 'string', `${name}: expected fellBack string`);
    }
    const outPath = at(`${name}.mp4`);
    await writeFile(outPath, Buffer.from(r.bytes));
    const { stderr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${name}: ffmpeg -xerror`);
    if (wantFrames !== null) {
      assert.equal((await pictures(outPath)).length, wantFrames, `${name}: frame count`);
    }
  }

  // Joining a container-cropped H.264 MP4 (display 232, SPS 240) with a true 232-line H.264 MP4 must still copy in both orders.
  const true232Mp4 = (await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=s=320x232:r=25:d=1',
    '-c:v', 'libx264', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '0',
    '-x264-params', 'repeat-headers=1',
    '-movflags', 'frag_keyframe+empty_moov', '-f', 'mp4', '-',
  )).stdout;
  await writeFile(at('true-232-inline-sps.mp4'), true232Mp4);
  for (const [f1, f2, label] of [
    ['cropped-inline-sps.mp4', 'true-232-inline-sps.mp4', 'cropped-then-true'],
    ['true-232-inline-sps.mp4', 'cropped-inline-sps.mp4', 'true-then-cropped'],
  ]) {
    const r = await page.run(async (aName, bName) => {
      const [a, b] = await Promise.all([aName, bName].map(load));
      const reel = engine.join({ 1: a, 2: b });
      try {
        const e = { parts: [{ file: 1, startUs: 0, endUs: 1_000_000 }, { file: 2, startUs: 0, endUs: 1_000_000 }] };
        const out = await reel.export(e, { sink: 'memory' });
        const bytes = Array.from(new Uint8Array(await out.file.arrayBuffer()));
        await out.release?.();
        return { copied: out.copied, fellBack: out.fellBack, bytes };
      } finally {
        await reel.close();
        await a.close();
        await b.close();
      }
    }, f1, f2);
    assert.deepEqual([r.copied, r.fellBack], [true, null], `${label}: fellBack=${r.fellBack}`);
    const outPath = at(`join-${label}.mp4`);
    await writeFile(outPath, Buffer.from(r.bytes));
    const { stderr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${label}: ffmpeg -xerror`);
    assert.equal((await pictures(outPath)).length, 50, `${label}: frame count`);
  }
});

test('high-bitrate MPEG-TS keeps late audio beyond 5 MB and trailing video frames beyond 250 KB', async () => {
  // 1. 160 Mbps H.264 (B-frames, 30 frames @ 25 fps = 1.2 s) + AAC from t=0:
  //    last video frame is ~800 KB (> FFmpeg's 250 KB DURATION_MAX_READ_SIZE tail scan).
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=1280x720:rate=25:duration=1.2',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=1.2',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '2',
    '-b:v', '160M', '-minrate', '160M', '-maxrate', '160M', '-bufsize', '160M',
    '-x264-params', 'nal-hrd=cbr:filler=1',
    '-c:a', 'aac', '-b:a', '128k',
    '-f', 'mpegts', at('hbr-160m.ts'),
  );
  // 2. 80 Mbps H.264 (B-frames, 50 frames @ 25 fps = 2.0 s) + AAC delayed 0.7 s (~7.5 MB > 5 MB probesize).
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=1280x720:rate=25:duration=2',
    '-itsoffset', '0.7', '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=1.3',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '2',
    '-b:v', '80M', '-minrate', '80M', '-maxrate', '80M', '-bufsize', '80M',
    '-x264-params', 'nal-hrd=cbr:filler=1',
    '-c:a', 'aac', '-b:a', '128k',
    '-f', 'mpegts', at('hbr-80m-late.ts'),
  );

  for (const [name, wantFrames, minDurUs, expectCopyAll] of [
    ['hbr-160m.ts', 30, 1_190_000, true],
    ['hbr-80m-late.ts', 50, 1_990_000, false],
  ]) {
    const r = await page.run(async (file) => {
      const media = await load(file);
      try {
        const meta = { durationUs: media.durationUs, audio: media.audio };
        const { file: out, copied, sound, fellBack } = await media.export({}, { sink: 'memory' });
        const b64 = await new Promise((resolve) => {
          const fr = new FileReader();
          fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
          fr.readAsDataURL(out);
        });
        await out.release?.();
        return { meta, copied, sound, fellBack, b64 };
      } finally {
        await media.close();
      }
    }, name);
    assert.equal(r.meta.audio?.decodable, true, `${name}: audio must be decodable, got ${JSON.stringify(r.meta.audio)}`);
    assert.equal(r.meta.audio?.sampleRate, 48000, `${name}: sampleRate`);
    assert.ok(r.meta.durationUs >= minDurUs, `${name}: durationUs=${r.meta.durationUs} must cover final video frame`);
    assert.notEqual(r.sound, 'none', `${name}: export must keep audio, fellBack=${r.fellBack}`);
    if (expectCopyAll) {
      assert.deepEqual([r.copied, r.sound, r.fellBack], [true, 'copy', null], `${name}: expected full copy`);
    }
    const outPath = at(`out-${name}.mp4`);
    await writeFile(outPath, Buffer.from(r.b64, 'base64'));
    const { stderr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${name}: ffmpeg -xerror`);
    assert.equal((await pictures(outPath)).length, wantFrames, `${name}: all ${wantFrames} video frames must be preserved`);
    const info = await streams(outPath);
    assert.ok(info.audio, `${name}: output must contain an audio stream`);
  }

  // 3. Trimmed export on the >5 MB delayed-audio TS must also keep audio and stay clean (exercises smart_probe_plain_aac_lc).
  const trim = await page.run(async (file) => {
    const media = await load(file);
    try {
      const { file: out, copied, sound, fellBack } = await media.export({ parts: [{ startUs: 800_000, endUs: 1_800_000 }] }, { sink: 'memory' });
      const b64 = await new Promise((resolve) => {
        const fr = new FileReader();
        fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
        fr.readAsDataURL(out);
      });
      await out.release?.();
      return { copied, sound, fellBack, b64 };
    } finally {
      await media.close();
    }
  }, 'hbr-80m-late.ts');
  assert.notEqual(trim.sound, 'none', `trimmed late TS must keep audio, fellBack=${trim.fellBack}`);
  const trimPath = at('out-hbr-80m-late-trim.mp4');
  await writeFile(trimPath, Buffer.from(trim.b64, 'base64'));
  const { stderr: trimErr } = await ffmpeg('-xerror', '-i', trimPath, '-f', 'null', '-');
  assert.equal(trimErr.toString(), '', 'trimmed late TS: ffmpeg -xerror');
  const trimInfo = await streams(trimPath);
  assert.ok(trimInfo.audio, 'trimmed late TS: output must contain an audio stream');
});

test('media.plan() caches copy plan for matching export() and invalidates on edit changes', async () => {
  const fn = 'plan-cache-check.mp4';
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=2',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=2',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-g', '25',
    '-c:a', 'aac', '-b:a', '128k', '-movflags', '+faststart', at(fn),
  );
  const r = await page.run(async (file) => {
    const own = faulty();
    try {
      const countsOf = () => new Promise((resolve) => {
        const w = own.exporter.worker;
        const onMsg = (ev) => {
          if (ev.data?.fault === 'counts') {
            w.removeEventListener('message', onMsg);
            resolve(ev.data);
          }
        };
        w.addEventListener('message', onMsg);
        own.fail('exporter', { fault: 'counts' });
      });
      const media = await own.open(await bytes(file));
      try {
        const p = await media.plan();
        const beforeHit = await countsOf();
        const res1 = await media.export({}, { sink: 'memory' });
        const afterHit = await countsOf();
        await res1.release();

        // Changing edit without calling plan() must miss cache and re-plan cleanly.
        const res2 = await media.export({ parts: [{ startUs: 0, endUs: 1_000_000 }] }, { sink: 'memory' });
        const afterMiss = await countsOf();
        await res2.release();

        return {
          planPossible: p.copy.possible,
          hitReaders: afterHit.readers - beforeHit.readers,
          missReaders: afterMiss.readers - afterHit.readers,
          res1: { copied: res1.copied, sound: res1.sound, lengthUs: res1.lengthUs },
          res2: { copied: res2.copied, sound: res2.sound, lengthUs: res2.lengthUs },
        };
      } finally {
        await media.close();
      }
    } finally {
      own.close();
    }
  }, fn);
  assert.equal(r.planPossible, true);
  assert.equal(r.hitReaders, 0, 'matching export after plan must reuse cached copy plan without opening exporter readers');
  assert.ok(r.missReaders > 0, 'modified edit without re-planning must miss cache and re-plan');
  assert.deepEqual([r.res1.copied, r.res1.sound], [true, 'copy']);
  assert.equal(r.res2.copied, true);
  assert.ok(r.res2.lengthUs >= 950_000 && r.res2.lengthUs <= 1_100_000, `trimmed lengthUs=${r.res2.lengthUs}`);
});

test('fast MPEG-TS SPS probe preserves BT.709 full-range colours, non-square SAR, and interlaced fallback', async () => {
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30:duration=2',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=2',
    '-vf', 'setsar=4/3',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuvj420p',
    '-x264-params', 'colorprim=bt709:transfer=bt709:colormatrix=bt709:fullrange=on', '-bf', '2',
    '-c:a', 'aac', '-b:a', '128k', '-f', 'mpegts', at('ts-bt709-sar.ts'),
  );
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=1.5',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=1.5',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p', '-flags', '+ilme+ildct',
    '-c:a', 'aac', '-b:a', '128k', '-f', 'mpegts', at('ts-interlaced.ts'),
  );
  for (const name of ['ts-bt709-sar.ts', 'ts-interlaced.ts']) {
    const r = await page.run(async (file) => {
      const media = await load(file);
      try {
        const res = await media.export({}, { sink: 'memory' });
        const b64 = await new Promise((resolve) => {
          const fr = new FileReader();
          fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
          fr.readAsDataURL(res.file);
        });
        await res.release();
        return { copied: res.copied, sound: res.sound, fellBack: res.fellBack, b64 };
      } finally {
        await media.close();
      }
    }, name);
    assert.deepEqual([r.copied, r.sound, r.fellBack], [true, 'copy', null], `${name} copy`);
    const outPath = at(`out-${name}.mp4`);
    await writeFile(outPath, Buffer.from(r.b64, 'base64'));
    const { stderr } = await ffmpeg('-xerror', '-i', outPath, '-f', 'null', '-');
    assert.equal(stderr.toString(), '', `${name} ffmpeg -xerror`);
    if (name === 'ts-bt709-sar.ts') {
      const { stdout } = await run('ffprobe', [
        '-v', 'error', '-select_streams', 'v:0',
        '-show_entries', 'stream=pix_fmt,color_space,color_primaries,color_transfer,color_range,sample_aspect_ratio',
        '-of', 'json', outPath,
      ]);
      const st = JSON.parse(stdout.toString()).streams[0];
      assert.equal(st.color_space, 'bt709');
      assert.equal(st.color_primaries, 'bt709');
      assert.equal(st.color_transfer, 'bt709');
      assert.equal(st.color_range, 'pc');
      assert.equal(st.sample_aspect_ratio, '4:3');
    }
  }
});

test('fast MPEG-TS probe preserves non-BT.709 primaries on re-encode, detects SEI-only HLG, aligns late-audio M2TS and no-BR H.264 trims', async () => {
  // 1. BT.601 H.264 MPEG-TS re-encoded (not stream-copied) must preserve smpte170m primaries & matrix.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=1.5',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=1.5',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p',
    '-x264-params', 'colorprim=smpte170m:transfer=smpte170m:colormatrix=smpte170m',
    '-c:a', 'aac', '-b:a', '128k', '-f', 'mpegts', at('ts-bt601-reenc.ts'),
  );
  const reenc = await page.run(async (file) => {
    const media = await load(file);
    try {
      const res = await media.export({}, { sink: 'memory', copy: 'never' });
      const b64 = await new Promise((resolve) => {
        const fr = new FileReader();
        fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
        fr.readAsDataURL(res.file);
      });
      await res.release();
      return { copied: res.copied, b64 };
    } finally {
      await media.close();
    }
  }, 'ts-bt601-reenc.ts');
  assert.equal(reenc.copied, false, 'copy: never must re-encode');
  const reencOut = at('out-ts-bt601-reenc.mp4');
  await writeFile(reencOut, Buffer.from(reenc.b64, 'base64'));
  {
    const { stdout } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0',
      '-show_entries', 'stream=color_space,color_primaries,color_transfer',
      '-of', 'json', reencOut,
    ]);
    const st = JSON.parse(stdout.toString()).streams[0];
    assert.equal(st.color_primaries, 'smpte170m');
    assert.equal(st.color_space, 'smpte170m');
  }

  // 2. Broadcast HLG signalled only via SEI payload 147 (`atc-sei=18`, SPS says bt2020-10 transfer 14):
  //    must be detected as HDR on fast open AND re-encoded to BT.709 on whole-file export.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=1.5',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=1.5',
    '-c:v', 'libx265', '-preset', 'ultrafast', '-pix_fmt', 'yuv420p10le',
    '-x265-params', 'log-level=error:info=0:pools=1:frame-threads=1:colorprim=bt2020:transfer=bt2020-10:colormatrix=bt2020nc:atc-sei=18',
    '-c:a', 'aac', '-b:a', '128k', '-f', 'mpegts', at('ts-hlg-sei.ts'),
  );
  const hlg = await page.run(async (file) => {
    const media = await load(file);
    try {
      const v = media.info.streams[media.info.video];
      const plan = await media.plan({});
      const res = await media.export({}, { sink: 'memory' });
      const b64 = await new Promise((resolve) => {
        const fr = new FileReader();
        fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
        fr.readAsDataURL(res.file);
      });
      await res.release();
      return { hdr: v.hdr, planPossible: plan.copy.possible, planBecause: plan.copy.because, copied: res.copied, b64 };
    } finally {
      await media.close();
    }
  }, 'ts-hlg-sei.ts');
  assert.equal(hlg.hdr?.transfer, 18, `expected HLG (transfer 18) detected from SEI payload 147, got ${JSON.stringify(hlg.hdr)}`);
  assert.equal(hlg.planPossible, false, 'SEI-only HLG must not plan stream copy');
  assert.equal(hlg.planBecause, 'hdr');
  assert.equal(hlg.copied, false, 'SEI-only HLG whole-file export must re-encode to BT.709');
  const hlgOut = at('out-ts-hlg-sei.mp4');
  await writeFile(hlgOut, Buffer.from(hlg.b64, 'base64'));
  {
    const { stdout } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0',
      '-show_entries', 'stream=color_space,color_primaries,color_transfer',
      '-of', 'json', hlgOut,
    ]);
    const st = JSON.parse(stdout.toString()).streams[0];
    assert.equal(st.color_primaries, 'bt709');
    assert.equal(st.color_transfer, 'bt709');
  }

  // 3. Late-audio M2TS (HEVC 3 s, AAC starting at 1.2 s): page fast open and export job open must see
  //    the same streams so both trimmed export and `copy: 'never'` export succeed without invalid argument.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25:duration=3',
    '-itsoffset', '1.2', '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=1.8',
    '-c:v', 'libx265', '-preset', 'ultrafast', '-b:v', '2M', '-pix_fmt', 'yuv420p',
    '-x265-params', 'log-level=error:info=0:pools=1:frame-threads=1',
    '-c:a', 'aac', '-b:a', '96k', '-f', 'mpegts', '-mpegts_m2ts_mode', '1', at('ts-late-audio.m2ts'),
  );
  const lateM2ts = await page.run(async (file) => {
    const media = await load(file);
    try {
      const rTrim = await media.export({ parts: [{ startUs: 500_000, endUs: 2_500_000 }] }, { sink: 'memory' });
      const trimOut = { bytes: rTrim.bytes, lengthUs: rTrim.lengthUs };
      await rTrim.release();
      const rReenc = await media.export({}, { sink: 'memory', copy: 'never' });
      const reencOut = { bytes: rReenc.bytes, copied: rReenc.copied, lengthUs: rReenc.lengthUs };
      await rReenc.release();
      return { trimOut, reencOut };
    } finally {
      await media.close();
    }
  }, 'ts-late-audio.m2ts');
  assert.ok(lateM2ts.trimOut.bytes > 0 && lateM2ts.trimOut.lengthUs >= 1_900_000, `late-audio M2TS trim failed: ${JSON.stringify(lateM2ts.trimOut)}`);
  assert.equal(lateM2ts.reencOut.copied, false);
  assert.ok(lateM2ts.reencOut.bytes > 0 && lateM2ts.reencOut.lengthUs >= 2_900_000, `late-audio M2TS re-encode failed: ${JSON.stringify(lateM2ts.reencOut)}`);

  // 4. H.264 stream without `bitstream_restriction` whose keyframes lead DTS by 2 frames even though
  //    post-cut GOPs only reorder by 1 frame (matching Apple VideoToolbox `-bf 2` at 50/60 fps):
  //    both fragmented MP4 and MPEG-TS trims must keep full video track duration and uniform DTS spacing.
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=50:duration=4',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
    '-c:v', 'libx264', '-preset', 'veryfast', '-pix_fmt', 'yuv420p', '-g', '25', '-bf', '1',
    '-x264-params', 'b-adapt=0:scenecut=0:colorprim=bt709:transfer=bt709:colormatrix=bt709',
    '-c:a', 'aac', '-b:a', '96k', at('ts-h264-br50.mp4'),
  );
  await stripMp4BitstreamRestriction(at('ts-h264-br50.mp4'), at('ts-h264-nobr50.mp4'));
  // Shift PTS +1 frame (+1800 ticks @ 90 kHz, +256 @ 12800 Hz) relative to DTS so keyframes carry 2-frame
  // `pts - dts` while GOPs only have 1-frame B-reorder.
  await ffmpeg('-i', at('ts-h264-nobr50.mp4'), '-c', 'copy', '-bsf:v', 'setts=pts=PTS+1800', '-f', 'mpegts', at('ts-h264-lead2.ts'));
  await ffmpeg('-i', at('ts-h264-lead2.ts'), '-c', 'copy', '-bsf:a', 'aac_adtstoasc', '-movflags', 'frag_keyframe+empty_moov', at('ts-h264-lead2.fmp4.mp4'));
  for (const name of ['ts-h264-lead2.ts', 'ts-h264-lead2.fmp4.mp4']) {
    const r = await page.run(async (file) => {
      const media = await load(file);
      try {
        const res = await media.export({ parts: [{ startUs: 600_000, endUs: 3_600_000 }] }, { sink: 'memory' });
        const b64 = await new Promise((resolve) => {
          const fr = new FileReader();
          fr.onload = () => resolve(fr.result.slice(fr.result.indexOf(',') + 1));
          fr.readAsDataURL(res.file);
        });
        await res.release();
        return { copied: res.copied, lengthUs: res.lengthUs, b64 };
      } finally {
        await media.close();
      }
    }, name);
    assert.equal(r.copied, true, `${name}: should smart-copy`);
    const outPath = at(`out-${name}.mp4`);
    await writeFile(outPath, Buffer.from(r.b64, 'base64'));
    const { stdout: sOut } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0',
      '-show_entries', 'stream=duration,nb_frames,time_base',
      '-of', 'json', outPath,
    ]);
    const st = JSON.parse(sOut.toString()).streams[0];
    const nFrames = Number(st.nb_frames);
    const dur = Number(st.duration);
    const frameDur = 1 / 50;
    assert.ok(Math.abs(dur - nFrames * frameDur) < frameDur * 0.5,
      `${name}: track duration ${dur}s differs from ${nFrames} * ${frameDur}s = ${(nFrames * frameDur).toFixed(4)}s`);
    const { stdout: pOut } = await run('ffprobe', [
      '-v', 'error', '-select_streams', 'v:0',
      '-show_entries', 'packet=dts_time',
      '-of', 'csv=p=0', outPath,
    ]);
    const dts = pOut.toString().trim().split('\n').map(Number);
    assert.equal(dts.length, nFrames, `${name}: packet count matches nb_frames`);
    for (let k = 1; k < dts.length; k++) {
      const step = dts[k] - dts[k - 1];
      assert.ok(Math.abs(step - frameDur) < 0.004,
        `${name}: non-uniform DTS step ${step.toFixed(4)}s at packet ${k} (want ~${frameDur}s)`);
    }
  }

  // 5. Concatenated TS (10 s B-frame + 2 s zerolatency non-B-frame, silent and with audio):
  //    tail scan must skip second segment's pre-start_time PTS within 60 s instead of wrapping +26.5 h.
  for (const withAudio of [false, true]) {
    const tag = withAudio ? 'aud' : 'sil';
    const audioIn = withAudio ? ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=10'] : [];
    const audioInB = withAudio ? ['-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=2'] : [];
    const audioEnc = withAudio ? ['-c:a', 'aac', '-b:a', '96k'] : [];
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=25:duration=10,noise=alls=40:allf=t',
      ...audioIn,
      '-c:v', 'libx264', '-preset', 'superfast', '-g', '50', '-b:v', '12M', '-maxrate', '12M', '-bufsize', '12M',
      '-pix_fmt', 'yuv420p', ...audioEnc, '-f', 'mpegts', at(`cat-a-${tag}.ts`),
    );
    await ffmpeg(
      '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=25:duration=2,noise=alls=40:allf=t',
      ...audioInB,
      '-c:v', 'libx264', '-preset', 'superfast', '-tune', 'zerolatency', '-g', '50', '-b:v', '12M', '-maxrate', '12M', '-bufsize', '12M',
      '-pix_fmt', 'yuv420p', ...audioEnc, '-f', 'mpegts', at(`cat-b-${tag}.ts`),
    );
    await writeFile(at(`cat-ab-${tag}.ts`), Buffer.concat([
      await readFile(at(`cat-a-${tag}.ts`)),
      await readFile(at(`cat-b-${tag}.ts`)),
    ]));
    const cat = await page.run(async (file) => {
      const media = await load(file);
      try {
        return { durationUs: media.info.durationUs };
      } finally {
        await media.close();
      }
    }, `cat-ab-${tag}.ts`);
    assert.ok(cat.durationUs >= 9_950_000 && cat.durationUs <= 10_100_000,
      `concatenated ${tag} TS durationUs=${cat.durationUs}, want ~10s (pre-start_time wrap bug?)`);
  }
});

test('a >=16 MiB copy runs through the real async OPFS writer byte-for-byte and reports file-gone if its close() hangs', async () => {
  await ffmpeg(
    '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=25:duration=5,noise=alls=50:allf=t',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=5',
    '-c:v', 'libx264', '-preset', 'ultrafast', '-g', '25', '-b:v', '32M', '-maxrate', '32M', '-bufsize', '32M',
    '-pix_fmt', 'yuv420p', '-c:a', 'aac', '-b:a', '128k', '-ac', '2',
    at('big18.mp4'),
  );
  const srcSize = (await stat(at('big18.mp4'))).size;
  assert.ok(srcSize >= 16 * 1024 * 1024, `expected >=16 MiB input, got ${srcSize}`);

  const result = await page.run(async () => {
    const shaHex = async (blob) => {
      const digest = await crypto.subtle.digest('SHA-256', await blob.arrayBuffer());
      return Array.from(new Uint8Array(digest), (b) => b.toString(16).padStart(2, '0')).join('');
    };
    const askCounts = (eng) => new Promise((resolve) => {
      const onMsg = ({ data }) => {
        if (data.fault === 'counts') {
          eng.exporter.worker.removeEventListener('message', onMsg);
          resolve(data);
        }
      };
      eng.exporter.worker.addEventListener('message', onMsg);
      eng.fail('exporter', { fault: 'counts' });
    });

    // 1. >=16 MiB private OPFS export must run through real opfs-writer.js (zero sync fallback) and match memory export byte-for-byte.
    const blob = await bytes('big18.mp4');
    const eng1 = faulty();
    let memBytes, memSha, privBytes, privSha, privStoredIn, privCopied, reopenInfo, counts1;
    try {
      const media = await eng1.open(blob);
      const mem = await media.export({}, { sink: 'memory' });
      memBytes = mem.bytes;
      memSha = await shaHex(mem.file);
      await mem.release();

      const priv = await media.export({});
      privBytes = priv.bytes;
      privSha = await shaHex(priv.file);
      privStoredIn = priv.storedIn;
      privCopied = priv.copied;
      counts1 = await askCounts(eng1);
      const reopened = await eng1.open(priv.file);
      reopenInfo = { durationUs: reopened.info.durationUs, hasVideo: reopened.info.video !== null, hasAudio: reopened.info.audio !== null };
      await reopened.close();
      await priv.release();
      await media.close();
    } finally {
      eng1.close();
    }

    // 2. Holding close() inside the real opfs-writer.js on a >=16 MiB export must still send closing:true and trigger file-gone promptly.
    const eng2 = faulty();
    const timeout = window.setTimeout;
    const clear = window.clearTimeout;
    const stop = new AbortController();
    let guard;
    let stuckReason = null, stuckElapsed = 0, heldCloseOpened = false;
    const closingSignals = [];
    let nextBytes = 0, nextSha = '', nextStoredIn = '', nextCopied = false, leftover = -1;
    try {
      const media = await eng2.open(blob);
      eng2.exporter.worker.addEventListener('message', ({ data }) => {
        if (data.progress?.closing !== undefined) closingSignals.push(data.progress.closing);
        if (data.fault === 'async-writer-opened' && data.heldClose) heldCloseOpened = true;
      });
      eng2.fail('exporter', { fault: 'hold-nested-close', ms: 60_000 });
      window.setTimeout = (f, ms, ...args) => timeout(f, ms === 30_000 ? 250 : ms, ...args);
      guard = timeout(() => stop.abort(), 20_000);
      const t0 = performance.now();
      try {
        await media.export({}, { signal: stop.signal });
      } catch (e) {
        stuckReason = e.reason ?? e.name ?? String(e);
      }
      stuckElapsed = performance.now() - t0;
      clear(guard);
      window.setTimeout = timeout;

      // Subsequent >=16 MiB export after file-gone succeeds byte-identically and leaves no temporary files behind.
      const next = await media.export({});
      nextBytes = next.bytes;
      nextSha = await shaHex(next.file);
      nextStoredIn = next.storedIn;
      nextCopied = next.copied;
      await next.release();
      await media.close();
      leftover = await storedFiles();
    } finally {
      clear(guard);
      window.setTimeout = timeout;
      eng2.close();
    }

    return {
      memBytes, memSha, privBytes, privSha, privStoredIn, privCopied, reopenInfo,
      asyncWriters: counts1.asyncWriters, syncWrites: counts1.syncWrites,
      heldCloseOpened, closingSignals, stuckReason, stuckElapsed,
      nextBytes, nextSha, nextStoredIn, nextCopied, leftover,
    };
  });

  assert.equal(result.privCopied, true);
  assert.equal(result.privStoredIn, 'private');
  assert.ok(result.privBytes >= 16 * 1024 * 1024, `expected >=16 MiB output, got ${result.privBytes}`);
  assert.equal(result.privBytes, result.memBytes);
  assert.equal(result.privSha, result.memSha, 'async OPFS output must be byte-identical to memory export');
  assert.equal(result.asyncWriters, 1, 'must use the nested opfs-writer.js worker');
  assert.equal(result.syncWrites, 0, 'must not silently fall back to synchronous OPFS writes');
  assert.ok(result.reopenInfo.durationUs >= 4_900_000 && result.reopenInfo.hasVideo && result.reopenInfo.hasAudio);

  assert.equal(result.heldCloseOpened, true, 'must reach hold-nested-close wrapper around real opfs-writer.js');
  assert.ok(result.closingSignals.includes(true), `expected closing:true before close() returns, got ${JSON.stringify(result.closingSignals)}`);
  assert.equal(result.stuckReason, 'file-gone');
  assert.ok(result.stuckElapsed < 20_000, `expected prompt file-gone on shortened timer, took ${result.stuckElapsed.toFixed(1)} ms`);
  assert.equal(result.nextCopied, true);
  assert.equal(result.nextStoredIn, 'private');
  assert.equal(result.nextBytes, result.memBytes);
  assert.equal(result.nextSha, result.memSha);
  assert.equal(result.leftover, 0);
});
