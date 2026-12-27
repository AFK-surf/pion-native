// What is on screen while the engine skips ahead, as it does where playback falls behind: it is told to ahead of each step in turn, which
// no player does at the same moment twice. So there is no browser here and no clock. The engine runs in Node, and gives the same each time.
// And how soon it tells what is on screen up to a cut, without which playback falls behind there.

import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { before, test } from 'node:test';
import { gunzipSync } from 'node:zlib';
import { audioFilters, complete, jobParts, SOUND_RATE, videoFilters } from '../src/edit.js';
import { Ffmpeg, STEP } from '../src/ffmpeg.js';

// 6 s of 64 x 36 at 25 fps in open-GOP H.264 (-g 50 -bf 2): magenta up to 3 s, green up to 4 s, then blue. Its key pictures are at 0, 2 and 4 s.
const FILM = [
  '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',
];
// 8 s of the same size and silence, with a picture every 2 s, as where a screen was recorded (-g 2): magenta, blue, green, red. Its key pictures are
// at 0 and 4 s.
const SCREEN = [
  'H4sIAAAAAAACA+1XXWhcRRSeu5tNgxasktoogU5NRMFkc+/umibRaxPTaPCPolgQf5bZe2d3L3v/MjOb7Eax6w/S91YLPoSCT6KICOKDFir4VwWJzYvBPLQG6x/UBxESsVnP3N3N3vw01BfzksvOzJk53zlz5pzv',
  'cmcRQjgryr7FPQehCJIjtASZNDTHT2kIobYsoxSG3xyTCKUD7wKc3RqrVvMLY7+euTQ//tEbPd/j+a7Lf5QS/Snciw2PUayByJKaOoCTGtUGs4OgGI8DoO/RI2MP9qbwyNFRQJrUAMWo55dtmhU4oarJ3oSaSMJi',
  'Xgh/qK9vamoqPmmZ1LOJG/dYrk/uEs8LxwaM5wvLc/kQNkiGGLqGGc3qSWzSjO0ZBV0bUodUTFxilznV1VJySC1pWhI7VM/TEubFDEgHsc/LYAp9mpm6FlfBCDrsWCVqpqVHDSzSjLg5qmv92MgzzyFpMNWwYNS2',
  'LQ7SQGnANAQIxoSjqxACMac9l+oJrUfTcJZwkfZ5wfIlouZgwk972SynQu9NYJFnYCEd2Z5XIHmYpJtr3LYM2lxQscuCPQzLIULGYbmCMpsACNYzdpGRctrwHJ8ImBuQIsGI5YILADIiMVlGHCpdTVErlxe+nsAF',
  'Wgb1qpB2LBcm3KAuNYrSUWAsM8Ioz8OcGenVaAHJDN1gWexkICsyKJjoSUglnpCh6Gq8H0Rfeg1GUtL7B0Hggvp6Cls+pBjKCRVIQdEmoHqyFqgCHOyix1+NHVtZfGep/fy5idkriyfv52c65v78vGuOjD78WFHp',
  'uUwkNXfa/9+gPO0jbw78/NLS9f6h6OlDaH7EW3l77vRObratHvC6vKx4K5eK8LokbnvowsnDB7++Zy+b8W/+Vsxe/OvxyhdT2k6qtq08d9Zel9ZPbjg7rfwTXY4de31x8MTZ5fjYh+ePLLx14NSJW56/65Uvl/FO',
  'vrajPjHH8bxJqJPtTOZNtOaJ/oLQ/mGkIPlrPspa1Pr5MNryicKNyoAvawHkZ0Qh2DO60dv+jW6uZV/ZdQfTbmoKDmMntbloWtT9BrbKD45pERCwY25+9ic/Cya9edNmDY28n4WRR+V9bZy4pk0lRnkNvvlZ+Z2Y',
  'dAKn4TC7zZqu04R7RegYu4vMxjVZeYCLjA3ye1xwM4SZkdfUq6RCHrwbjcM43kDsfgTw2LYy8gq5WSE6qlXoU4AaVUx0XfUi2peD8d0P2qr3YlmTYdmN/Hj4nIJa879/etNX719ZWpKW7XDnqac0Gml44yJIdyO6',
  'FoR2zdbWeWM9UtfJcnfCuhHCh1s36KZDkYKvyCnpC9od0HpkybgwvKYewRFbRoHOc7AvlCHy1BYUi2xCMUX579TegmItDYp9d3WKfVxBsQtoM4pxr+iGkU/A3AxR7IU6xfZwZ43Ta6HXcJ1eL66jlwv/gMiGYyto',
  'Tz1U+fRTbgbFjFYqldshjy0w7hveGyjvA0xsIQYrsRuPH/0JtYKkRNbSpYbZSBelVKsiSoVoEV1HC+nrubocg/ZsXW4P0aWl5ktSaJUeEquC+TegfhqmfwNFZmDtVp7zTemAebbdoGfwUnTyTM5HTU09wmA3vWgK',
  'mae7HSoa+ToQLh4UnBHft8MFbLOAIf8CAtvwH38OAAA=',
];
const S = 1e6;
const size = { width: 64, height: 36, fpsNum: 25, fpsDen: 1 };
// Blue, then green: all that leads up to the green from the key picture before it is magenta, and was cut out.
const edit = complete({ parts: [{ startUs: 5 * S, endUs: 5.4 * S }, { startUs: 3 * S, endUs: 3.88 * S }] }, 6 * S);
const FIRST = 10; // frames of the first part, and of the second
const SECOND = 22;

/** A file as a worker of a browser reads it. */
class Film extends Blob {
  constructor(bytes) {
    super();
    this.bytes = bytes;
  }

  get size() {
    return this.bytes.length;
  }

  slice(from, to) {
    return new Film(this.bytes.subarray(from, to));
  }
}

let ff, blob, screen;

before(async () => {
  globalThis.FileReaderSync = class {
    readAsArrayBuffer(film) {
      return film.bytes.slice().buffer;
    }
  };
  const { default: createCore } = await import('../dist/ffmpeg-core.mjs');
  const wasm = await readFile(new URL('../dist/ffmpeg-core.wasm', import.meta.url));
  const instantiateWasm = (imports, done) => void WebAssembly.instantiate(wasm, imports).then(({ instance, module }) => done(instance, module));
  ff = new Ffmpeg(await createCore({ instantiateWasm }));
  [blob, screen] = [FILM, SCREEN].map((film) => new Film(new Uint8Array(gunzipSync(Buffer.from(film.join(''), 'base64')))));
});

const open = (decodeOutside, film = blob, what = edit, sound = false) =>
  ff.openJob([{ blob: film, decodeOutside, sound }], null, {
    ...size, parts: jobParts(null, what, size), joined: false, video: true, audio: sound, encodeOutside: true, videoBitRate: 0, audioBitRate: 0,
    videoFilters: videoFilters(what, size), audioFilters: audioFilters(what),
  });

/** Which step of the second part reads the first picture that is its own. */
function ownStep() {
  const job = open(true);
  let steps = 0;
  for (let [part, step] = [0]; step !== STEP.DONE; ) {
    step = job.step();
    if (step === STEP.PART) part++;
    else if (part === 1 && step === STEP.PACKET && job.packet().ptsUs >= 3 * S) break;
    else steps += part;
  }
  job.close();
  return steps;
}

/** The colour of each frame if the engine is told to skip ahead of step `at` of the second part, and `lasts`: ahead of each one after it as well. */
function played(at, lasts = false, what = edit, second = SECOND) {
  const job = open(false, blob, what);
  const frames = Array(FIRST + second).fill('none');
  const take = () => {
    for (let frame; (frame = job.pull()); ) {
      const [blue, red] = frame.planes.slice(1).map(({ offset, stride }) => ff.heap[offset + 9 * stride + 16] > 128);
      frames[frame.number] = blue ? (red ? 'magenta' : 'blue') : red ? 'red' : 'green';
    }
  };
  let steps = 0;
  for (let [part, step] = [0]; step !== STEP.DONE; ) {
    if (part === 1) {
      if (steps === at || (lasts && at >= 0 && steps > at)) job.hurry(null, true);
      steps++;
    }
    step = job.step();
    if (step === STEP.PART) part++;
    take();
  }
  take();
  job.close();
  return { steps, second: frames.slice(FIRST), first: frames.slice(0, FIRST) };
}

function check(lasts) {
  const { first, second, steps } = played(-1);
  assert.deepEqual([first, second], [Array(FIRST).fill('blue'), Array(SECOND).fill('green')]);
  const own = ownStep();
  assert.ok(own > 20 && steps - own > 20, `step ${own} of ${steps}`);
  const wrong = [];
  for (let at = 0; at < steps; at++) {
    const seen = new Set(played(at, lasts).second); // blue is what stays of the first part
    if ([...seen].some((colour) => colour !== 'green' && colour !== 'blue')) wrong.push(`ahead of step ${at}: ${[...seen]}`);
    else if (at > own && !seen.has('green')) wrong.push(`ahead of step ${at}: nothing of the part`);
  }
  assert.deepEqual(wrong, []);
}

test('skipping ahead of any step shows nothing that was cut out, and loses no part of which a picture was read', () => check(false));
test('nor does it where the engine goes on skipping from then on', () => check(true));

test('a part begins with the first picture of its own that comes, where what leads up to it was skipped', () => {
  // Magenta; then green, before which there is magenta that was cut out, and from the next key picture on blue.
  const keyed = complete({ parts: [{ startUs: 0, endUs: 0.4 * S }, { startUs: 3 * S, endUs: 4.6 * S }] }, 6 * S);
  const { second, steps } = played(-1, false, keyed, 40);
  assert.deepEqual(second, [...Array(25).fill('green'), ...Array(15).fill('blue')]);
  const late = [];
  for (const lasts of [false, true]) {
    for (let at = 0; at < steps; at++) {
      const own = played(at, lasts, keyed, 40).second.findIndex((colour) => colour !== 'magenta');
      if (own !== 0) late.push(`ahead of step ${at}${lasts ? ' and all after it' : ''}: from frame ${own} on`);
    }
  }
  assert.deepEqual(late, []);
});

test('a cut at a picture ends the part before it at once, however far away the next picture is', () => {
  for (const at of [2, 4]) { // the one of 2 s is decoded from the one before, that of 4 s is a key picture
    const job = open(false, screen, complete({ parts: [{ startUs: 0, endUs: 0.4 * S }, { startUs: at * S, endUs: (at + 1.6) * S }] }, 8 * S), true);
    let [samples, frames] = [0, 0];
    for (let step; step !== STEP.DONE && frames < FIRST; ) {
      step = job.step();
      for (let sound; (sound = job.pullSound()); ) samples += sound[0].length;
      while (job.pull()) frames++;
    }
    job.close();
    assert.ok(samples < 0.6 * SOUND_RATE, `at ${at} s: only after ${samples / SOUND_RATE} s of sound`); // 0.4 s of it are the first part's
  }
});
