// The parts of the engine that need no browser: `node --test test/unit.test.mjs`.

import assert from 'node:assert/strict';
import { request } from 'node:http';
import { test } from 'node:test';
import { decoderFor } from '../src/codecs.js';
import { complete, jobParts } from '../src/edit.js';
import { openOutput } from '../src/files.js';
import { Playback } from '../src/playback.js';
import { serve } from '../serve.mjs';

const S = 1e6;

test('an edit that cannot be is refused, whatever it holds', () => {
  const bad = [
    { brightness: NaN }, { volume: '1' }, { zoom: Infinity }, { center: { x: NaN, y: 0 } }, { center: null }, { fadeInUs: Infinity }, { fadeOutUs: -1 },
    { aspect: NaN }, { aspect: '1' }, { rotate: 0.5 }, { rotate: NaN }, { flip: 1 }, { look: 'toString' }, { colour: 1 },
    { parts: {} }, { parts: 'all' }, { parts: [null] }, { parts: [] }, { parts: Array(10_001).fill({ startUs: 0, endUs: S }) },
    ...[
      {}, { startUs: 0 }, { startUs: NaN, endUs: S }, { startUs: 0, endUs: NaN }, { startUs: '0', endUs: S }, { startUs: -1, endUs: S },
      { startUs: 0, endUs: Infinity }, { startUs: S, endUs: S }, { startUs: 20 * S, endUs: 21 * S }, { startUs: 0, endUs: 4, speed: 16 },
      { startUs: 0, endUs: S, speed: NaN }, { startUs: 0, endUs: S, speed: 0 }, { startUs: 0, endUs: S, speed: '2' }, { startUs: 0, endUs: S, keepPitch: 0 },
      { startUs: 0, endUs: S, volume: NaN }, { startUs: 0, endUs: S, rotate: 1 }, { startUs: 0, endUs: S, colour: 1 },
    ].map((part) => ({ parts: [part] })),
  ];
  for (const edit of bad) assert.throws(() => complete(edit, 10 * S), { name: 'RangeError', message: /^edit\..* is not possible$/ }, JSON.stringify(edit));
  assert.equal(complete({ parts: [{ startUs: 0, endUs: 99 * S }] }, 10 * S).parts[0].endUs, 10 * S); // a page may round the end up
});

test('the sound of parts is only ramped where it jumps', () => {
  const filters = (parts) => jobParts(null, complete({ parts }, 10 * S), {}).map((part) => part.audioFilters.split(',').filter(Boolean).length);
  const part = (startUs, endUs, more) => ({ startUs: startUs * S, endUs: endUs * S, ...more });
  assert.deepEqual(filters([part(0, 1), part(1, 2), part(2, 3)]), [0, 0, 0]);
  assert.deepEqual(filters([part(0, 1), part(5, 6), part(6, 7)]), [1, 1, 0]);
  assert.deepEqual(filters([part(0, 1), part(0, 1)]), [1, 1]);
  assert.deepEqual(filters([part(0, 1), part(1, 2, { speed: 2 }), part(2, 3, { speed: 2 })]), [1, 1, 0]);
});

test('a codec description that is cut short is not read beyond its end', async () => {
  globalThis.VideoDecoder = { isConfigSupported: async () => ({ supported: true }) };
  try {
    const name = async (codec, bytes) => (await decoderFor({ codec, width: 2, height: 2 }, { description: bytes && new Uint8Array(bytes), profile: 0, depth: 8 }))?.codec ?? null;
    assert.equal(await name('h264', [1, 0x64, 0, 0x1f, 0xff, 0xe1, 0]), 'avc1.64001f');
    assert.equal(await name('av1', [0x81, 8, 0, 0]), 'av01.0.08M.08');
    for (const cut of [[1], [1, 0x64, 0, 0x1f, 0xff, 0xe1], [], null, [0, 0, 1, 0x67]]) assert.equal(await name('h264', cut), null);
    for (const cut of [[0x81], [0x81, 8, 0], null]) assert.equal(await name('av1', cut), null);
    assert.equal(await name('hevc', [1, 1, 0]), null);
  } finally {
    delete globalThis.VideoDecoder;
  }
});

test('an export into a file that is given up does not write what waits', async () => {
  const log = [];
  const output = await openOutput({
    createWritable: async () => ({
      write: () => new Promise((resolve) => setTimeout(() => resolve(log.push('written')), 50)),
      abort: async () => log.push('aborted'),
    }),
  });
  const block = new Uint8Array(4 << 20);
  for (let i = 0; i < 20; i++) output.write(block, i * block.length);
  assert.ok(output.settle() instanceof Promise);
  await new Promise((resolve) => setTimeout(resolve, 20));
  await output.abort();
  assert.deepEqual(log, ['written', 'aborted']);
});

// A page with a clock that the test moves.
function playing(options = {}) {
  const context = {
    currentTime: 0, state: 'running', destination: {},
    async resume() {
      this.state = 'running';
    },
    async suspend() {
      this.state = 'suspended';
    },
    createBuffer: (_, length, rate) => ({ duration: length / rate, copyToChannel() {} }),
  };
  const started = [];
  const asked = [];
  globalThis.requestAnimationFrame = (f) => asked.push(f);
  globalThis.cancelAnimationFrame = () => {};
  globalThis.AudioBufferSourceNode = class {
    constructor(_, { buffer }) {
      this.buffer = buffer;
    }
    connect() {}
    stop() {}
    start(when, offset) {
      started.push({ when, offset });
    }
  };
  const makes = [];
  const shown = [];
  const playback = new Playback({
    context, fromUs: 0, align: (us) => Math.floor(us / 40000) * 40000, lengthUs: S, hasSound: true, tellPlayhead() {}, onPicture: (_, us) => shown.push(us),
    make: (how) => new Promise((resolve, reject) => makes.push({ ...how, resolve, reject })), ...options,
  });
  const soon = () => new Promise((resolve) => setTimeout(resolve));
  const give = (fromS, untilS, more) => makes.at(-1).onProgress({
    sound: [new Float32Array(Math.round((untilS - fromS) * 48000))], picturesUntilUs: untilS * S, soundUntilUs: untilS * S, ...more,
  });
  return { context, started, asked, makes, shown, playback, give, soon };
}

test('the end of the sound is heard though it came late', async () => {
  const { context, started, makes, playback, give, soon } = playing();
  give(0, 0.5);
  await soon();
  assert.equal(playback.state, 'playing');
  context.currentTime = 0.8; // the page was asleep: the clock ran on beyond what there was
  playback.tick();
  assert.equal(playback.state, 'waiting');
  give(0.5, 1);
  makes[0].resolve();
  await soon();
  assert.equal(playback.state, 'playing');
  assert.deepEqual(started.map(({ offset }) => offset), [0, 0]);
  assert.ok(Math.abs(playback.positionUs - 0.5 * S) < 100, `${playback.positionUs}`);
});

test('a pause after everything has come does not move the clock back', async () => {
  const { context, makes, playback, give, soon } = playing();
  give(0, 0.5); // the sound ends here, and the picture goes on to the end
  makes[0].onProgress({ picturesUntilUs: S, soundUntilUs: 0.5 * S });
  makes[0].resolve();
  await soon();
  context.currentTime = 0.8;
  playback.tick();
  const at = playback.positionUs;
  playback.pause();
  playback.resume();
  await soon();
  assert.ok(at > 0.7 * S && playback.positionUs === at, `${at} ${playback.positionUs}`);
});

test('a playback that is paused leaves the page alone', async () => {
  const { asked, playback, give, soon } = playing();
  const frame = () => asked.splice(0).forEach((f) => f(0));
  give(0, 0.5);
  await soon();
  frame();
  assert.equal(asked.length, 1);
  playback.pause();
  frame();
  assert.equal(asked.length, 0);
  give(0.5, 0.6);
  assert.equal(asked.length, 0);
  playback.resume();
  assert.equal(asked.length, 1);
  playback.stop();
});

test('when FFmpeg goes on for the browser, the sound stands still and it begins with a whole frame', async () => {
  const { context, makes, playback, give, soon } = playing();
  give(0, 0.5);
  await soon();
  context.currentTime = 0.31;
  playback.tick();
  makes[0].reject(Object.assign(new Error('decode'), { outside: 'decode' }));
  await soon();
  assert.deepEqual([playback.state, makes[1].fromUs % 40000, makes[1].again], ['waiting', 0, true]);
  assert.ok(Math.abs(playback.positionUs - 0.28 * S) < 1, `${playback.positionUs}`);
  give(0, 0.5, { picturesUntilUs: 0.78 * S, soundUntilUs: 0.78 * S });
  await soon();
  assert.equal(playback.state, 'playing');
  playback.stop();
});

test('an address that is none is refused, and the server goes on', async () => {
  const server = await serve(0);
  const { port } = server.address();
  const status = (path) => new Promise((resolve, reject) => request({ port, path, agent: false }, (r) => resolve(r.resume().statusCode)).on('error', reject).end());
  assert.deepEqual([await status('/%zz'), await status('/README.md'), await status('/none')], [400, 200, 404]);
  server.close();
});
