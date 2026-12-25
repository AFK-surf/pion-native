// The parts of the engine that need no browser: `node --test test/unit.test.mjs`.

import assert from 'node:assert/strict';
import { request } from 'node:http';
import { test } from 'node:test';
import { canDirectEdit, checkDirectPicture } from '../src/card.js';
import { decoderFor } from '../src/codecs.js';
import { colourTables, complete, jobParts, LOOKS, placeOf, shapeFilters, uprightSize } from '../src/edit.js';
import { openOutput } from '../src/files.js';
import { Pace } from '../src/pace.js';
import { Playback } from '../src/playback.js';
import { Timeline } from '../src/timeline.js';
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

test('a picture that would be too large with square pixels keeps its shape', () => {
  const size = (width, height, sarNum, sarDen, rotation = 0) => Object.values(uprightSize({ width, height, sarNum, sarDen, rotation }));
  assert.deepEqual(size(16384, 16384, 2, 1), [16384, 8192]); // 2^28 pixels are the most there may be
  assert.deepEqual(size(16384, 16384, 1, 2), [8192, 16384]);
  assert.deepEqual(size(8192, 16384, 2, 1), [16384, 16384]);
  assert.deepEqual(size(16384, 16384, 1, 2, 270), [16384, 8192]);
  assert.deepEqual(size(4096, 64, 1000, 1), [4096, 64]); // no side can be 0
  assert.deepEqual(size(64, 4096, 1, 1000), [64, 4096]);
  assert.deepEqual(size(640, 360, 0, 1), [640, 360]); // the file does not say
  assert.deepEqual(size(640, 360, 1, 2, 30), [640, 720]); // at an angle: not on its side
});

test('a picture at an angle that is no quarter turn is left as it lies by the card, by the filters and in its size', () => {
  const edit = complete({}, 2 * S);
  const size = { width: 640, height: 360 };
  const laid = (rotation) => {
    const stream = { ...size, sarNum: 1, sarDen: 1, rotation };
    return [uprightSize(stream), placeOf(stream, edit, edit.parts[0], size, size), shapeFilters(stream, edit, edit.parts[0], size)];
  };
  for (const angle of [30, 135, 210, 300, 359]) assert.deepEqual(laid(angle), laid(0), `${angle}`);
  for (const angle of [90, 180, 270]) for (const i of [1, 2]) assert.notDeepEqual(laid(angle)[i], laid(0)[i], `${angle}`);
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

test('the sound goes on when the pictures do not keep up, and stops only where it ends itself', async () => {
  const { context, makes, playback, give, soon } = playing();
  give(0, 0.6, { picture: { close() {} }, atUs: 0, picturesUntilUs: 0.3 * S });
  await soon();
  assert.equal(playback.state, 'playing');
  context.currentTime = 0.5; // beyond the pictures
  playback.tick();
  assert.deepEqual([playback.state, Math.round(playback.positionUs / 1e4)], ['playing', 49]);
  context.currentTime = 0.7;
  playback.tick();
  assert.equal(playback.state, 'waiting');
  // On a device that never has the pictures in time, it goes on with the sound alone after a moment.
  give(0.6, 1.2, { picturesUntilUs: 0.3 * S });
  await soon();
  assert.equal(playback.state, 'waiting');
  await new Promise((resolve) => setTimeout(resolve, 350));
  playback.tick();
  await soon();
  assert.equal(playback.state, 'playing');
  playback.stop();
  makes[0].resolve();
});

test('the last picture is waited for at the end, though not for ever', async (t) => {
  let ms = 5000;
  t.mock.method(performance, 'now', () => ms);
  for (const comes of [true, false]) {
    const { context, makes, shown, playback, give, soon } = playing();
    const picture = { close() {} };
    give(0, 1, { picture, atUs: 0, soundUntilUs: Infinity });
    await soon();
    context.currentTime = 1.1;
    playback.tick();
    assert.equal(playback.state, 'playing');
    assert.equal(playback.positionUs, S);
    if (comes) {
      give(1, 1, { picture, atUs: 0.9 * S, picturesUntilUs: Infinity, soundUntilUs: Infinity, sound: undefined });
      makes[0].resolve();
      await soon();
    } else {
      ms += 2001;
      playback.tick();
    }
    assert.deepEqual([playback.state, shown], ['ended', comes ? [0, 0.9 * S] : [0]]);
  }
});

test('pictures are shown one after the other though the clock of the sound goes in long steps', async (t) => {
  let ms = 5000;
  t.mock.method(performance, 'now', () => ms);
  const { context, shown, playback, give, soon } = playing();
  give(0, 2, { picturesUntilUs: 2 * S });
  for (let i = 0; i < 60; i++) playback.take({ picture: { close() {} }, atUs: (i * S) / 60, picturesUntilUs: 2 * S, soundUntilUs: 2 * S });
  await soon();
  const from = shown.length;
  for (let i = 0; i < 48; i++) {
    ms += 1000 / 60;
    context.currentTime = Math.floor((ms - 5000) / 64) * 0.064; // by about four pictures
    const before = shown.length;
    playback.tick();
    if (i > 12) assert.equal(shown.length - before, 1, `at ${i}`);
  }
  assert.ok(shown.length - from > 40);
  // Where the sound stands still, so do the pictures soon.
  ms += 1000;
  playback.tick();
  assert.ok(playback.pictures.length > 5, `${playback.pictures.length}`);
  playback.stop();
});

test('a video without sound plays no further than there are pictures', async () => {
  const { context, makes, playback, soon } = playing({ hasSound: false });
  makes[0].onProgress({ picture: { close() {} }, atUs: 0, picturesUntilUs: 0.4 * S, soundUntilUs: Infinity });
  await soon();
  assert.equal(playback.state, 'playing');
  context.currentTime = 0.6;
  playback.tick();
  assert.deepEqual([playback.state, playback.positionUs], ['waiting', 0.4 * S]);
  playback.stop();
});

test('a picture is left out once the next one is late too, and never all of them', () => {
  const closed = [];
  const picture = (us) => ({ timestamp: us, close: () => closed.push(us) });
  const made = { pictures: { untilUs: 0 }, sound: { untilUs: 3 * S }, soundUntil: () => 3 * S };
  const playhead = { us: 0, moving: false };
  const pace = new Pace({ job: null, parts: [{ startUs: S, endUs: 5 * S, speed: 2 }], fromUs: 0, playhead, made, hasRoom: () => true, lacksPictures: () => false, isOutside: true });
  const all = () => [0.92, 0.96, 1, 1.04, 1.08, 1.12, 1.16].map((s) => picture(s * S));
  // Before the clock runs only those ahead of the part are superfluous.
  let pictures = all();
  assert.equal(pace.pick(pictures, null, 0).timestamp, S);
  assert.deepEqual([closed.splice(0), pace.skipped], [[0.92 * S, 0.96 * S], false]);
  // At double speed, what begins at 1.12 s is due at 0.06 s.
  pictures = all();
  Object.assign(playhead, { us: 0.065 * S, moving: true });
  assert.equal(pace.pick(pictures, null, 0).timestamp, 1.12 * S);
  assert.deepEqual([closed.splice(0).length, pace.skipped, Math.round(made.pictures.untilUs)], [5, true, 0.06 * S]);
  // Far too late: the newest, unless the decoder may soon have a better one; but not for longer than one picture takes.
  playhead.us = 2 * S;
  pictures = all();
  assert.equal(pace.pick(pictures, null, 0).timestamp, 1.16 * S);
  pace.took(200);
  pace.gave();
  pictures = all();
  assert.deepEqual([pace.pick(pictures, null, 3), pictures.length, pace.kept], [null, 1, 1]);
  // Of a part that ends, the last picture is not given up for one behind the end.
  pictures = [4.96, 5, 5.04].map((s) => picture(s * S));
  playhead.us = 3 * S;
  assert.equal(pace.pick(pictures, 'one', 0).timestamp, 4.96 * S);
  pictures = all();
  playhead.us = 2 * S;
  assert.equal(pace.pick(pictures, null, 3), null);
  pace.madeAt -= 201;
  assert.equal(pace.pick(pictures, null, 3).timestamp, 1.16 * S);
  // One that is soon due is made even where there is no room, one that is not waits.
  pace.hasRoom = () => false;
  playhead.us = 0;
  assert.equal(pace.pick([picture(1.98 * S)], null, 3).timestamp, 1.98 * S);
  assert.equal(pace.pick([picture(2 * S)], null, 3), null);
  // But it is made where nothing else is in hand to show.
  pace.lacksPictures = () => true;
  assert.equal(pace.pick([picture(2 * S)], null, 3).timestamp, 2 * S);
});

test('the clock waits for pictures that are ever later, and only for those', (t) => {
  let ms = 5000;
  t.mock.method(performance, 'now', () => ms);
  const playhead = { us: 0, moving: true };
  const made = { pictures: { untilUs: 0 }, sound: { untilUs: 9 * S }, soundUntil: () => 9 * S };
  const from = (keys) => {
    const pace = new Pace({ job: null, parts: [{ startUs: 0, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead, made, hasRoom: () => true, lacksPictures: () => false, isOutside: true });
    for (let us = 0; us < 5 * S; us += 0.04 * S) pace.read({ ptsUs: us, clean: keys.includes(us) }, true);
    pace.decoded({ timestamp: 3 * S });
    return pace;
  };
  const isHeld = (pace, us, waiting = 20) => {
    playhead.us = us;
    pace.look(waiting);
    return pace.held;
  };
  let pace = from([0]); // a key picture that others refer past, as in an open GOP, is none of them
  assert.deepEqual([isHeld(pace, 3.9 * S), isHeld(pace, 4.1 * S)], [false, true]);
  playhead.moving = false;
  // Those that nobody sees any more are left out, but for one now and then.
  const pictures = [3.04, 3.08, 3.12].map((s) => ({ timestamp: s * S, close() {} }));
  pace.gave();
  assert.deepEqual([pace.pick(pictures, null, 20), pictures.length], [null, 1]);
  ms += 501;
  assert.equal(pace.pick(pictures, null, 20).timestamp, 3.12 * S);
  pace.decoded({ timestamp: 4 * S });
  assert.equal(isHeld(pace, 4.1 * S), true);
  pace.decoded({ timestamp: 4.12 * S });
  assert.equal(isHeld(pace, 4.1 * S), false);
  playhead.moving = true;
  assert.equal(isHeld(from([0, 4 * S]), 4.1 * S), false); // more key pictures will come
  assert.equal(isHeld(from([0]), 4.1 * S, 0), false); // the decoder has nothing left
  pace = from([0]);
  assert.equal(isHeld(pace, 4.1 * S), true);
  ms += 2001; // it is stuck
  assert.equal(isHeld(pace, 4.1 * S), false);
  // A picture that is simply shown for long is not late.
  pace = from([0]);
  pace.restarted();
  pace.read({ ptsUs: 8 * S, clean: false }, true);
  assert.equal(isHeld(pace, 7 * S), false);
  // Nor are those that lead up to a cut and are not shown: the first one that is shown is due where the part begins.
  pace = new Pace({ job: null, parts: [{ startUs: 0, endUs: S, speed: 1 }, { startUs: 9 * S, endUs: 10 * S, speed: 1 }], fromUs: 0, playhead, made, hasRoom: () => true, lacksPictures: () => false, isOutside: true });
  pace.nextPart();
  for (let us = 5 * S; us < 10 * S; us += 0.04 * S) pace.read({ ptsUs: us, clean: us === 5 * S }, true);
  assert.deepEqual([isHeld(pace, 0.9 * S), pace.isBehind()], [false, false]);
  pace.decoded({ timestamp: 8 * S });
  assert.deepEqual([isHeld(pace, 1.9 * S), isHeld(pace, 2.1 * S)], [false, true]);
  // One of them may be all that there is to show for long.
  pace = new Pace({ job: null, parts: [{ startUs: 3 * S, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead, made, hasRoom: () => true, lacksPictures: () => false, isOutside: true });
  for (const s of [0, 8]) pace.read({ ptsUs: s * S, clean: s === 0 }, true);
  pace.gaveAt = ms;
  assert.equal(isHeld(pace, 2 * S), true);
  pace.decoded({ timestamp: 0 });
  assert.equal(isHeld(pace, 2 * S), false);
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
  assert.deepEqual([playback.state, makes[1].fromUs % 40000, makes[1].without], ['waiting', 0, ['decode']]);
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

test('each picture is on screen from its own time to that of the next', () => {
  const closed = [];
  const picture = (ms) => ({ timestamp: ms * 1000, close: () => closed.push(ms) });
  const size = { fpsNum: 25, fpsDen: 1 };
  const timeline = (parts, edit = {}) => {
    const all = complete({ parts, ...edit }, 100 * S);
    return new Timeline({ parts: all.parts, edit: all, size, fromNumber: 0 });
  };
  const taken = (t) => {
    const out = [];
    for (let next; (next = t.take()) !== null; ) out.push([next.picture.timestamp / 1000, next.number, next.until, next.part]);
    return out;
  };
  // The last one that begins by then is on screen where a part begins; the one behind it is told by the next.
  let t = timeline([{ startUs: 0.1 * S, endUs: 0.3 * S }, { startUs: S, endUs: 1.4 * S, speed: 2 }]);
  for (const ms of [0, 40, 80, 120, 200]) t.push(picture(ms));
  assert.deepEqual(taken(t), [[80, 0, 1, 0], [120, 1, 3, 0]]);
  assert.deepEqual(closed.splice(0), [0, 40, 80, 120]);
  t.push(picture(320)); // behind the end
  t.endPart();
  for (const ms of [960, 1040, 1080, 1200]) t.push(picture(ms));
  t.end();
  assert.deepEqual(taken(t), [[200, 3, 5, 0], [960, 5, 6, 1], [1080, 6, 8, 1], [1200, 8, 10, 1]]);
  assert.deepEqual([t.isDone, closed.splice(0).sort((a, b) => a - b)], [true, [200, 320, 960, 1040, 1080, 1200]]);
  // A part whose first picture comes late begins with it.
  t = timeline([{ startUs: 0, endUs: 0.2 * S }]);
  t.push(picture(120));
  t.end();
  assert.deepEqual(taken(t), [[120, 0, 5, 0]]);
  // One that fades comes again for each frame, but for those that are over; and nothing is left open.
  t = timeline([{ startUs: 0, endUs: 0.4 * S }], { fadeInUs: 0.16 * S });
  t.push(picture(0));
  t.push(picture(320));
  const lights = [t.take(), t.take(2), t.take(2), t.take(2)].map(({ number, until, light, isNew }) => [number, until, Math.round(light * 100), isNew]);
  assert.deepEqual(lights, [[0, 1, 0, true], [2, 3, 50, false], [3, 4, 75, false], [4, 8, 100, false]]);
  closed.length = 0;
  t.close();
  assert.deepEqual(closed, [0, 320]);
});

test('colour tables stay in studio range and leave plain edits alone', () => {
  assert.equal(colourTables(complete({}, S).parts[0]), null);
  for (const look of Object.keys(LOOKS)) {
    for (const edit of [{ look, brightness: -1, contrast: 2, saturation: 2, warmth: -1 }, { look, brightness: 1, contrast: 0, saturation: 0, warmth: 1 }]) {
      const t = colourTables(complete(edit, S).parts[0]);
      assert.equal(t.length, 768);
      for (let i = 0; i < 256; i++) {
        assert.ok(t[i] >= 16 && t[i] <= 235, `${look} Y[${i}]=${t[i]}`);
        assert.ok(t[256 + i] >= 16 && t[256 + i] <= 240, `${look} U[${i}]=${t[256 + i]}`);
        assert.ok(t[512 + i] >= 16 && t[512 + i] <= 240, `${look} V[${i}]=${t[512 + i]}`);
      }
    }
  }
  const mono = colourTables(complete({ look: 'mono' }, S).parts[0]);
  for (let i = 0; i < 256; i++) assert.deepEqual([mono[256 + i], mono[512 + i]], [128, 128]);
});

test('canDirectEdit and checkDirectPicture allow only untouched SDR frames matching stream metadata', () => {
  const sdr = { width: 1920, height: 1080, hdr: false, primaries: 1, matrix: 1, fullRange: false, rotation: 0, sarNum: 1, sarDen: 1 };
  const plain = complete({}, 5 * S);
  assert.equal(canDirectEdit(sdr, plain, plain.parts[0], 1), true);
  assert.equal(canDirectEdit(sdr, plain, plain.parts[0], 0.5), false);
  assert.equal(canDirectEdit({ ...sdr, hdr: true }, plain, plain.parts[0], 1), false);
  assert.equal(canDirectEdit({ ...sdr, rotation: 90 }, plain, plain.parts[0], 1), false);
  assert.equal(canDirectEdit({ ...sdr, sarNum: 4, sarDen: 3 }, plain, plain.parts[0], 1), false);
  for (const tweak of [{ rotate: 90 }, { flip: true }, { aspect: 1 }, { brightness: 0.2 }, { look: 'mono' }, { parts: [{ startUs: 0, endUs: S, zoom: 1.5 }] }, { parts: [{ startUs: 0, endUs: S, tilt: 5 }] }]) {
    const ed = complete(tweak, 5 * S);
    assert.equal(canDirectEdit(sdr, ed, ed.parts[0], 1), false, JSON.stringify(tweak));
  }
  const origVF = globalThis.VideoFrame;
  class FakeVideoFrame {
    constructor({ visibleRect = { x: 0, y: 0, width: 1920, height: 1080 }, displayWidth = 1920, displayHeight = 1080, format = 'NV12', colorSpace = { primaries: 'bt709', matrix: 'bt709', fullRange: false } } = {}) {
      Object.assign(this, { visibleRect, displayWidth, displayHeight, format, colorSpace });
    }
  }
  globalThis.VideoFrame = FakeVideoFrame;
  try {
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame()), true);
    assert.equal(checkDirectPicture(sdr, { visibleRect: { x: 0, y: 0, width: 1920, height: 1080 } }), false);
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame({ visibleRect: { x: 2, y: 0, width: 1920, height: 1080 } })), false);
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame({ visibleRect: { x: 0, y: 0, width: 1280, height: 720 }, displayWidth: 1280, displayHeight: 720 })), false);
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame({ displayWidth: 1280 })), false);
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame({ format: 'RGBA' })), false);
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame({ colorSpace: { primaries: 'bt709', matrix: 'bt709', fullRange: true } })), false);
    assert.equal(checkDirectPicture(sdr, new FakeVideoFrame({ colorSpace: { primaries: 'smpte170m', matrix: 'bt709', fullRange: false } })), false);
    assert.throws(() => checkDirectPicture(sdr, new FakeVideoFrame({ colorSpace: { primaries: 'bt709', matrix: 'smpte170m', fullRange: false } })), { outside: 'draw' });
  } finally {
    globalThis.VideoFrame = origVF;
  }
});

test('Playback starts on 3 pictures, throttles tellPlayhead, and acknowledges direct frames once replaced', async (t) => {
  let ms = 1000;
  t.mock.method(performance, 'now', () => ms);
  const told = [];
  const shown = [];
  const closed = [];
  const asked = [];
  const context = { currentTime: 0, resume: () => Promise.resolve(), suspend: () => Promise.resolve(), createBuffer: () => ({ copyToChannel() {} }) };
  const origRAF = globalThis.requestAnimationFrame;
  const origCAF = globalThis.cancelAnimationFrame;
  globalThis.requestAnimationFrame = (fn) => (asked.push(fn), asked.length);
  globalThis.cancelAnimationFrame = () => {};
  try {
    let makeArgs;
    const playback = new Playback({
      context, fromUs: 0, align: (u) => u, lengthUs: 2 * S, hasSound: false,
      make: (args) => { makeArgs = args; return new Promise(() => {}); },
      tellPlayhead: (us, moving, directClosed) => told.push([Math.round(us / 1000), moving, directClosed]),
      onPicture: (p, atUs) => shown.push(atUs / 1000),
    });
    const mk = (id) => ({ id, close: () => closed.push(id) });
    // Frame 1 at 0 is shown right away; 3 queued future frames (< 250 ms at 60 fps) start playback without waiting PATIENCE_MS.
    makeArgs.onProgress({ picture: mk(1), atUs: 0, direct: true, picturesUntilUs: 16_667, soundUntilUs: Infinity });
    assert.deepEqual([playback.moving, shown], [false, [0]]);
    makeArgs.onProgress({ picture: mk(2), atUs: 16_667, direct: true, picturesUntilUs: 33_333, soundUntilUs: Infinity });
    assert.equal(playback.moving, false);
    makeArgs.onProgress({ picture: mk(3), atUs: 33_333, direct: true, picturesUntilUs: 50_000, soundUntilUs: Infinity });
    assert.equal(playback.moving, false);
    makeArgs.onProgress({ picture: mk(4), atUs: 50_000, direct: true, picturesUntilUs: 100_000, soundUntilUs: Infinity });
    assert.equal(playback.moving, true);
    // Frame 1 is still displayed -> not yet acknowledged as closed.
    const callsAfterStart = told.length;
    // Steady ticks within 50 ms without directClosed do not spam tellPlayhead.
    ms += 16;
    context.currentTime = 0.012;
    playback.tick();
    assert.equal(told.length, callsAfterStart);
    // Advancing past origin (0.01) + 16.7 ms replaces frame 1 with frame 2 -> 1 closed direct frame is batched within 50 ms.
    ms += 16;
    context.currentTime = 0.030;
    playback.tick();
    assert.equal(shown.length, 2);
    assert.equal(told.length, callsAfterStart);
    // Skipping past frame 3 directly to frame 4 closes dropped frame 3 and replaced frame 2 -> 3 total closed frames flush immediately.
    ms += 16;
    context.currentTime = 0.070;
    playback.tick();
    assert.deepEqual(closed, [3]);
    assert.equal(told[told.length - 1][2], 3);
    playback.stop();
  } finally {
    globalThis.requestAnimationFrame = origRAF;
    globalThis.cancelAnimationFrame = origCAF;
  }
});
