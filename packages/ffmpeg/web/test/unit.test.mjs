// The parts of the engine that need no browser: `node --test test/unit.test.mjs`.

import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { request } from 'node:http';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { cardFor, Painter, releaseSharedCard } from '../src/card.js';
import { bridgeEncoderFor, bridgeRangeMatches, Decoder, decoderFor, encoderFor, h264SpsInfo, hevcSpsInfo, inOrder, isBrokenEncoder, nextEncoder, normalizeBridgeChunk, readEncoderMemory, rememberBrokenEncoder, rememberGoodEncoder, resetBrokenEncoders, seedEncoderMemory } from '../src/codecs.js';
import { copiedPictures, estimateEncodedSpanBytes, isHevcBridgeWorthwhile, largestSize, packetsOf, planCopy, probeBridgeFullRange, soundStays } from '../src/copy.js';
import { cellsOf, coverContains, coverGrid, coverRect, coverStrength, heldBy } from '../src/cover.js';
import { encodeWavInt16, interleaveInt16, isIdenticalChannels, makeSilentWavBlob, makeWavHeader, planChunks, prependReverseWarmup, RNNOISE_FRAME, WARMUP_FRAMES } from '../src/denoise.js';
import { inputFile, sweepPrivate } from '../src/files.js';
import { dirtyIntervalsOf, patchExport, planPatch } from '../src/patch.js';
import { COPY, CUT, Ffmpeg, FfmpegError, NO_MEMORY, Reader, STEP } from '../src/ffmpeg.js';
import { StallWatch } from '../src/stall.js';
import { bicubicDownscaleStrip, copyPictures, Pump, push, transcode } from '../src/transcode.js';
import { atCut, BEHIND, besideAt, besideEdit, besideOf, canvasOf, colourTables, complete, completeOverlay, completeSound, coversAt, cubicOf, editedSize, entersOf, fadedTo, flipped, frameStartUs, framesUntil, gifSize, isSeen, jobParts, jobViews, joinOf, keepsPixels, LOOKS, overAt, overBox, overlayBox, overlayLayout, oversOf, paintFor, picturesAsNeeded, picturesStay, placeBehind, placeOf, shapeFilters, shownAt, soundFilters, surfaceReadSize, turned, uprightSize, videoFilters, viewsOf, withPicture, withPictures } from '../src/edit.js';
import { Engine, EngineError, isConstrainedMemory } from '../src/engine.js';
import { openOutput } from '../src/files.js';
import { Duck, DUCK_WARMUP_SPANS_US, heard, Mix, mixFor } from '../src/mix.js';
import { boxAround, easePopEnter, isMoving, motionAt, motionDurs, poseAt, restOf } from '../src/motion.js';
import { biquadCoeffs, LOUDNESS_RATE, LoudnessMeter } from '../src/loudness.js';
import { Pace } from '../src/pace.js';
import { play } from '../src/play.js';
import { Playback } from '../src/playback.js';
import { Preview } from '../src/preview.js';
import { samplesOf, Thinner } from '../src/samples.js';
import { Sides } from '../src/side.js';
import { AAC_FRAME_SAMPLES, extractAudioSpecificConfig, readSoundCalibration, resetSoundEncoderCache, seedSoundCalibration, snapAudioBitRate, SoundEncoder, warmSoundEncoder } from '../src/sound-encoder.js';
import { Timeline } from '../src/timeline.js';
import { isCutShort, isIndexCutOff } from '../src/whole.js';
import { viewAt } from '../src/zoom.js';
import { serve } from '../serve.mjs';
import { fileAt, staged } from './stage.mjs';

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

test('a GIF is as large and has as many pictures a second as was asked for, but is never larger than the video', () => {
  const of = (width, height, edit, options) => {
    const { width: w, height: h, fpsNum, fpsDen } = gifSize({ width, height, rotation: 0 }, complete(edit, 10 * S), options);
    return [w, h, fpsNum / fpsDen];
  };
  assert.deepEqual(of(1920, 1080, {}), [480, 270, 12]);
  assert.deepEqual(of(1080, 1920, {}, { longSide: 320, fps: 25 }), [180, 320, 25]);
  assert.deepEqual(of(1920, 1080, { rotate: 1 }, { longSide: 640 }), [360, 640, 12]);
  assert.deepEqual(of(1920, 1080, { aspect: 1 }, { longSide: 1080 }), [1080, 1080, 12]);
  assert.deepEqual(of(320, 240, {}, { longSide: 1080, fps: 50 }), [320, 240, 50]);
  assert.deepEqual(of(1920, 1080, { parts: [{ startUs: 0, endUs: 500 }] }), [480, 270, 12]); // however short it is
  for (const options of [{ longSide: 15 }, { longSide: 1081 }, { longSide: '480' }, { longSide: null }, { longSide: NaN }, { fps: 0.9 }, { fps: 50.1 }, { fps: '12' }]) {
    assert.throws(() => of(1920, 1080, {}, options), { name: 'RangeError', message: / is not possible: / }, JSON.stringify(options));
  }
});

test('a video too short for a picture at the rate asked for has one all the same', () => {
  for (const fps of [1, 7, 12, 30000 / 1001, 50]) {
    const size = gifSize({ width: 640, height: 360, rotation: 0 }, complete({}, 10 * S), { fps });
    for (let us = 1; us < 600_000; us += us < 3000 ? 1 : 97) {
      const edit = complete({ parts: [{ startUs: 0, endUs: us }] }, 10 * S);
      const used = withPicture(size, edit);
      const said = `${us} us at ${fps}: ${used.fpsNum}/${used.fpsDen}`;
      if (framesUntil(size, us) > 0) assert.equal(used, size, said);
      else assert.deepEqual([framesUntil(used, 0), framesUntil(used, us)], [0, 1], said); // it begins with frame 0 and ends before the next
      assert.ok(used.fpsNum / used.fpsDen <= 1000, said); // more is refused
    }
  }
});

test('an image covers whole pixels, and those that meet have no gap between them', () => {
  const size = { width: 1280, height: 720 };
  assert.deepEqual(overlayBox(completeOverlay({}, 0), size), { left: 0, top: 0, width: 1280, height: 720 });
  assert.deepEqual(overlayBox({ x: 101 / 1280, y: -7 / 720, width: 333 / 1280, height: 55 / 720 }, size), { left: 101, top: -7, width: 333, height: 55 });
  assert.deepEqual(overlayBox({ x: 0.5, y: 0.5, width: 1e-6, height: 1e-6 }, size), { left: 640, top: 360, width: 1, height: 1 });
  for (let i = 0; i < 100; i++) {
    const [x, y, width, height] = [i / 97, i / 89, (i + 1) / 61, (i + 1) / 53];
    const [a, right, below] = [overlayBox({ x, y, width, height }, size), overlayBox({ x: x + width, y, width, height }, size), overlayBox({ x, y: y + height, width, height }, size)];
    assert.deepEqual([a.left + a.width, a.top + a.height], [right.left, below.top], `${i}`);
  }
  for (const overlay of [{ x: NaN }, { width: 0 }, { height: -1 }, { fromUs: -1 }, { fromUs: 5, untilUs: 5 }, { x: 101 }, { y: '0' }, { turn: 1 }]) {
    assert.throws(() => completeOverlay(overlay, 2), { name: 'RangeError', message: /^edit\.overlays\[2\].* is not possible$/ }, JSON.stringify(overlay));
  }
});

test('an image beside the picture or behind the end of the video is not seen', () => {
  const edit = complete({ parts: [{ startUs: 0, endUs: 2 * S }] }, 2 * S);
  const seen = (overlay) => isSeen(completeOverlay({ width: 0.1, height: 0.1, ...overlay }, 0), edit, { width: 1280, height: 720 });
  for (const overlay of [{}, { x: -0.09 }, { y: -0.09 }, { x: 0.99 }, { y: 0.99 }, { fromUs: 2 * S - 1 }, { untilUs: 1 }]) assert.ok(seen(overlay), JSON.stringify(overlay));
  for (const overlay of [{ x: 3 }, { x: -0.1 }, { x: 1 }, { y: 1 }, { y: -0.1 }, { fromUs: 2 * S }, { fromUs: 5 * S, untilUs: 6 * S }]) assert.ok(!seen(overlay), JSON.stringify(overlay));
  // Or it is only while it comes, goes or moves: from below, larger than it is for a moment, or at the other place.
  const [slide, pop, move] = [{ kind: 'slide' }, { kind: 'pop' }, { x: 0.5, y: 0.5, width: 0.1, height: 0.1 }];
  for (const overlay of [{ y: -0.12, enter: slide }, { y: -0.12, leave: slide }, { x: 1.001, enter: pop }, { x: 1, move }, { x: 0.5, y: 0.5, move: { ...move, x: 3 } }]) assert.ok(seen(overlay), JSON.stringify(overlay));
  for (const overlay of [{ y: -0.17, enter: slide }, { y: 1, enter: slide }, { x: 1.002, enter: pop }, { x: 1.001, leave: pop }, { x: 1, move: { ...move, x: 3 } }]) assert.ok(!seen(overlay), JSON.stringify(overlay));
});

/** `n` images that come, go and move in all ways that there are, the same with every run; some are there for hardly any time. `isInside`: no place reaches beyond the frame. */
function* motions(n, isInside = false) {
  let state = 1;
  const next = () => (state = (state * 48271) % 2147483647) / 2147483647;
  const edge = () => (next() < 0.3 ? null : { kind: ['fade', 'slide', 'pop'][Math.floor(3 * next())], durUs: Math.round(9e5 * next()) });
  const box = () => {
    if (!isInside) return { x: 1.4 * next() - 0.4, y: 1.4 * next() - 0.4, width: 0.02 + 1.3 * next(), height: 0.02 + 1.3 * next() };
    const [width, height] = [0.01 + 0.99 * next(), 0.01 + 0.99 * next()];
    return { x: (1 - width) * next(), y: (1 - height) * next(), width, height };
  };
  for (let i = 0; i < n; i++) {
    const fromUs = Math.round(5 * S * next());
    const untilUs = fromUs + 1 + Math.round((next() < 0.4 ? 0.8 : 8) * S * next());
    const move = next() < 0.5 ? null : { ...box(), easeUs: Math.round(S * next()), go: next() < 0.8, back: next() < 0.8 };
    yield { item: completeOverlay({ ...box(), fromUs, untilUs, enter: edge(), leave: edge(), move }, i), next };
  }
}
const isNear = (a, b, most, what) => {
  for (const key of ['x', 'y', 'width', 'height', 'opacity']) assert.ok(Math.abs(a[key] - b[key]) <= most, `${key} is ${a[key]} and ${b[key]}: ${what()}`);
};

test('a way to come, go or move that cannot be is refused, and what it leaves out is filled in', () => {
  const place = { x: 0.1, y: 0.2, width: 0.3, height: 0.4 };
  const motion = (more) => {
    const { enter, leave, move } = completeOverlay({ untilUs: 9 * S, ...more }, 2);
    return { enter, leave, move };
  };
  assert.deepEqual(motion({}), { enter: null, leave: null, move: null });
  assert.deepEqual(motion({ enter: null, leave: { kind: 'none' }, move: null }), motion({}));
  assert.deepEqual(motion({ enter: { kind: 'pop' }, leave: { kind: 'fade' }, move: place }), {
    enter: { kind: 'pop', durUs: 350_000 }, leave: { kind: 'fade', durUs: 245_000 }, move: { ...place, easeUs: 600_000, go: true, back: true },
  });
  assert.deepEqual(motion({ enter: { kind: 'slide', durUs: 1e5 + 0.4 }, leave: { kind: 'slide' } }).leave, { kind: 'slide', durUs: 70_000 }); // faster than it came
  const bad = [
    { enter: 'fade' }, { enter: {} }, { enter: { kind: 'type' } }, { leave: { kind: 'spin' } }, { enter: { kind: 'fade', durUs: -1 } }, { leave: { kind: 'pop', durUs: NaN } }, { enter: { kind: 'pop', ease: 1 } },
    { move: true }, { move: {} }, { move: { ...place, width: 0 } }, { move: { ...place, x: '0' } }, { move: { ...place, easeUs: -1 } }, { move: { ...place, go: 1 } }, { move: { ...place, scale: 2 } },
  ];
  for (const one of bad) assert.throws(() => motion(one), { name: 'RangeError', message: /^edit\.overlays\[2\]\.(enter|leave|move) is not possible$/ }, JSON.stringify(one));
});

test('what comes, goes and moves never jumps, and rests to the digit in the box that is given', () => {
  const size = { width: 1920, height: 1080 };
  let rests = 0;
  for (const { item, next } of motions(3000)) {
    const [what, durs, rest] = [() => JSON.stringify(item), motionDurs(item), restOf(item)];
    const { enterUs, leaveUs, easeUs } = durs;
    const turns = [item.fromUs + enterUs, item.fromUs + enterUs + easeUs, item.untilUs - leaveUs - easeUs, item.untilUs - leaveUs, item.untilUs - 1, item.fromUs + durs.dur * next()];
    const least = Math.min(...[item.enter && enterUs, item.leave && leaveUs, item.move && easeUs].filter((us) => us !== null)); // (none: Infinity)
    for (const us of least > 1000 ? turns.map(Math.round) : []) {
      if (us > item.fromUs && us < item.untilUs) isNear(motionAt(item, us - 1, size), motionAt(item, us, size), 2e4 / least, what);
    }
    const [from, until] = [Math.ceil(rest.fromUs), Math.ceil(rest.untilUs)];
    const { left, top, width, height } = overlayBox(item.move ?? item, size);
    for (const us of from < until ? [from, until - 1, Math.floor(from + (until - from) * next())] : []) {
      assert.deepEqual(motionAt(item, us, size), { visible: true, x: left, y: top, width, height, scale: 1, opacity: 1, reveal: 1 }, what());
      rests++;
    }
  }
  assert.ok(rests > 6000, `${rests}`);
  assert.deepEqual([easePopEnter(0), easePopEnter(1)].map((x) => Math.round(1e9 * x) / 1e9), [0.6, 1]);
  const most = Math.max(...Array.from({ length: 1001 }, (_, i) => easePopEnter(i / 1000)));
  assert.ok(most > 1.03 && most < 1.034, `${most}`);
});

test('something that is cut in two while it rests is at every time just where it was before', () => {
  const size = { width: 1280, height: 720 };
  let cuts = 0;
  for (const { item, next } of motions(4000)) {
    const [{ enterUs, leaveUs, easeUs }, rest] = [motionDurs(item), restOf(item)];
    // (as an edit has them, which would round them in the halves)
    assert.ok([enterUs, leaveUs, easeUs].every((us) => us >= 0 && Number.isInteger(us)), JSON.stringify({ item, enterUs, leaveUs, easeUs }));
    const cutUs = Math.round(rest.fromUs + (rest.untilUs - rest.fromUs) * next());
    if (cutUs < rest.fromUs || cutUs > rest.untilUs || cutUs <= item.fromUs || cutUs >= item.untilUs) continue;
    cuts++;
    const [enter, leave, move] = [item.enter && { ...item.enter, durUs: enterUs }, item.leave && { ...item.leave, durUs: leaveUs }, item.move && { ...item.move, easeUs }];
    const halves = [{ ...item, untilUs: cutUs, enter, leave: null, move: move && { ...move, back: false } }, { ...item, fromUs: cutUs, enter: null, leave, move: move && { ...move, go: false } }];
    for (let k = 0; k < 20; k++) {
      const us = item.fromUs + Math.floor((item.untilUs - item.fromUs) * next());
      assert.deepEqual(motionAt(halves[us < cutUs ? 0 : 1], us, size), motionAt(item, us, size), JSON.stringify({ item, cutUs, us }));
    }
  }
  assert.ok(cuts > 2000, `${cuts}`);
});

test('an image that keeps its place is drawn as far as it is seen, and one that moves once and whole, as large as it ever rests', () => {
  const size = { width: 1280, height: 720, fpsNum: 30, fpsDen: 1 };
  const of = (overlay, first = 0, end = 300) => overlayLayout(completeOverlay({ x: 0.9, y: -0.1, width: 0.2, height: 0.3, fromUs: S, untilUs: 3 * S, ...overlay }, 0), size, first, end);
  const image = { left: 0, top: -72, width: 256, height: 216 };
  assert.deepEqual(of({}), { width: 128, height: 144, image, poses: [0, 1, 1152, 0, 128, 144] });
  const fades = of({ enter: { kind: 'fade', durUs: 100_000 }, leave: { kind: 'fade', durUs: 0 } });
  assert.deepEqual({ ...fades, poses: null }, { width: 128, height: 144, image, poses: null });
  assert.deepEqual([fades.poses.length, fades.poses.slice(0, 6), fades.poses.slice(-6)], [4 * 6, [0, 0, 1152, 0, 128, 144], [33, 1, 1152, 0, 128, 144]]);
  const moves = of({ move: { x: 0.1, y: 0.1, width: 0.1, height: 0.5, easeUs: 100_000 } });
  assert.deepEqual({ ...moves, poses: null }, { width: 256, height: 360, image: { left: 0, top: 0, width: 256, height: 360 }, poses: null });
  assert.deepEqual([moves.poses.slice(2, 6), moves.poses.slice(4 * 6 - 5, 4 * 6)], [[1152, -72, 256, 216], [1, 128, 72, 128, 360]]);
  const large = of({ width: 90, height: 60, enter: { kind: 'pop' } }); // no canvas may be as large as that
  assert.ok(large.width <= 8192 && large.width * large.height <= 2 ** 24 && Math.abs(large.width / large.height - (90 * 1280) / (60 * 720)) < 0.01, `${large.width} x ${large.height}`);

  // Whichever frames are asked for: each has the pose of its time, those in which it rests share one, and it is seen where it is.
  for (const { item, next } of motions(2000)) {
    const [first, end] = [0, 1 + next()].map((from) => Math.floor(150 * from + 60 * next()));
    const { poses, width, height } = overlayLayout(item, size, first, end);
    const frames = Array.from({ length: end - first }, (_, i) => first + i).filter((number) => frameStartUs(size, number) >= item.fromUs && frameStartUs(size, number) < item.untilUs);
    const [box, other, what] = [overlayBox(item, size), item.move && overlayBox(item.move, size), () => JSON.stringify({ item, first, end })];
    if (frames.length === 0 && (item.enter ?? item.leave ?? item.move) !== null) assert.equal(poses.length, 0, what());
    const around = boxAround(item, box, other, size.height);
    let at = 0;
    for (const number of poses.length > 0 ? frames : []) {
      while (at + 6 < poses.length && poses[at + 6] <= number) at += 6;
      const [, opacity, x, y, w, h] = poses.slice(at, at + 6);
      const pose = poseAt(item, frameStartUs(size, number), box, other, size.height);
      assert.equal(opacity, pose.opacity, what());
      if (isMoving(item)) {
        assert.deepEqual([x, y, w, h], [pose.x, pose.y, pose.width, pose.height], what());
        assert.ok(x > around.left - 1e-6 && y > around.top - 1e-6 && x + w < around.left + around.width + 1e-6 && y + h < around.top + around.height + 1e-6, what());
      } else assert.deepEqual([w, h], [width, height], what());
    }
  }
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

test('joined files need a number that there is, and a canvas that can be', () => {
  const files = { 1: 2 * S, 7: 5 * S };
  const canvas = { width: 640, height: 360, fps: 30 };
  const part = { file: 7, startUs: 0, endUs: S };
  const bad = [
    { parts: [{ startUs: 0, endUs: S }] }, { parts: [{ ...part, file: 2 }] }, { parts: [{ ...part, file: '7' }] }, { parts: [{ ...part, file: 1, startUs: 3 * S, endUs: 4 * S }] },
    { parts: [{ ...part, fit: 'stretch' }] }, { fit: 'whole' },
    ...[{ width: 0 }, { width: 640.5 }, { height: NaN }, { height: '360' }, { width: 1e6 }, { fps: 0 }, { fps: 500 }, { fps: NaN }].map((o) => ({ canvas: { ...canvas, ...o } })),
  ];
  for (const edit of bad) assert.throws(() => complete(edit, files), { name: 'RangeError', message: /^edit\..* is not possible$/ }, JSON.stringify(edit));
  assert.throws(() => complete({ parts: [part] }, S), /parts\[0\]\.file/); // where nothing is joined
  assert.deepEqual(complete({}, files).parts.map(({ file, startUs, endUs }) => [file, startUs, endUs]), [[1, 0, 2 * S], [7, 0, 5 * S]]);
  assert.equal(complete({ parts: [{ ...part, endUs: 9 * S }] }, files).parts[0].endUs, 5 * S); // each has its own length
  assert.equal(complete({ parts: [{ startUs: 0, endUs: S }] }, { 7: S }).parts[0].file, 7);
  const rate = (fps) => { const { fpsNum, fpsDen } = canvasOf(complete({ canvas: { ...canvas, fps } }, files)); return [fpsNum, fpsDen]; };
  assert.deepEqual([30, 29.97, 30000 / 1001, 23.976, 25, 12.5].map(rate), [[30, 1], [30000, 1001], [30000, 1001], [24000, 1001], [25, 1], [12500, 1000]]);
});

test('a picture of another shape is cut to that of the result, or shown whole between bars, by the card as by the filters', () => {
  const canvas = { width: 640, height: 360, fps: 30 };
  const size = { width: 640, height: 360 };
  const stream = { width: 360, height: 640, sarNum: 1, sarDen: 1, rotation: 0 };
  /** Where the corners and the middle of the result lie in the picture, in its pixels. */
  const laid = (edit, part, of = stream) => {
    const all = complete({ canvas, ...edit, parts: [{ startUs: 0, endUs: S, ...part }] }, S);
    const { ax, bx, cx, ay, by, cy } = placeOf(of, all, all.parts[0], size, of);
    return [[0, 0], [1, 1], [0.5, 0.5]].map(([x, y]) => [Math.round((ax * x + bx * y + cx) * of.width), Math.round((ay * x + by * y + cy) * of.height)]);
  };
  const filters = (edit, part, of = stream) => {
    const all = complete({ canvas, ...edit, parts: [{ startUs: 0, endUs: S, ...part }] }, S);
    return shapeFilters(of, all, all.parts[0], size).split(',').filter((f) => /^(crop|scale|pad|lutyuv)/.test(f)).map((f) => f.replace(/:flags.*/, ''));
  };
  // 360 x 640 becomes 202 x 360 (even), 218 or 220 from the left; on that side the result goes on beyond the picture.
  assert.deepEqual(filters({}, { fit: 'whole' }), ['scale=202:360', 'pad=640:360:218:0:black']);
  const [first, last] = laid({}, { fit: 'whole' });
  assert.deepEqual([first, last], [[Math.round((-218 * 360) / 202), 0], [Math.round((422 * 360) / 202), 640]]);
  assert.deepEqual(laid({}, { fit: 'fill' }), [[0, 218], [360, 420], [180, 319]]);
  // A picture of the same shape is the same either way, and so is what a zoom shows once it is inside of the bars.
  const alike = { ...stream, width: 1280, height: 720 };
  assert.deepEqual(filters({}, { fit: 'whole' }, alike), filters({}, { fit: 'fill' }, alike));
  assert.ok(!filters({}, { fit: 'whole', zoom: 4 }).some((f) => f.startsWith('pad')));
  // Far to the side there is nothing but the bar.
  const beside = { fit: 'whole', zoom: 4, center: { x: 0, y: 0.5 } };
  assert.ok(filters({}, beside).includes('lutyuv=y=16:u=128:v=128'));
  assert.ok(laid({}, beside).every(([x, y]) => x < 0 && y < 0));
  // Turned by a quarter the frame is turned with what is in it.
  const turned = complete({ canvas, rotate: 1, parts: [{ startUs: 0, endUs: S, fit: 'whole' }] }, S);
  assert.deepEqual(editedSize(canvasOf(turned, stream), turned), { width: 360, height: 640 });
  assert.match(shapeFilters(stream, turned, turned.parts[0], { width: 360, height: 640 }), /^transpose=clock,scale=360:202:.*,pad=360:640:0:218:black$/);
});

test('a blurred picture lies behind one of another shape, in the same place for the card and the filters', () => {
  const size = { width: 1080, height: 1920 };
  const stream = { width: 1920, height: 1080, sarNum: 1, sarDen: 1, rotation: 0 };
  const of = (part, edit = {}, from = stream) => {
    const all = complete({ aspect: 9 / 16, ...edit, parts: [{ startUs: 0, endUs: S, fit: 'blur', ...part }] }, S);
    return { filters: shapeFilters(from, all, all.parts[0], size), behind: placeBehind(from, all, all.parts[0], size), all };
  };
  /** What the filter is told. */
  const told = (filters) => Object.fromEntries(/behind=([^,]*)/.exec(filters)[1].split(':').map((one) => one.split('=')).map(([name, value]) => [name, Number(value)]));
  for (const [part, edit] of [[{}], [{ zoom: 1.5 }], [{ zoom: 4, center: { x: 0.5, y: 0 } }], [{ zoom: 2.5, center: { x: 0, y: 0.8 } }]]) {
    const { filters, behind: { columns, rows, place } } = of(part, edit);
    assert.deepEqual([columns, rows], [36, 20]);
    const { left, top, across, down, ...rest } = told(filters);
    assert.deepEqual([rest.columns, rest.rows, rest.light], [36, 20, 0.8]);
    for (const [is, wanted] of [[place.cx, left], [place.ax, across], [place.cy, top], [place.by, down]]) assert.ok(Math.abs(is - wanted) < 1e-5, `${JSON.stringify(part)}: ${is}, ${wanted}`);
    assert.ok(place.cx >= 0 && place.cy >= 0 && place.ax + place.cx < 1.001 && place.by + place.cy < 1.001);
  }
  // Over the bars alone, which lie where `whole` has them, and before all of it is tilted. Of the picture in the middle, or
  // of one of its own where not all of that is shown.
  const bars = of({ fit: 'whole' }).filters;
  assert.ok(of({}).filters.startsWith(`${bars},behind=x=0:y=656:w=1080:h=608:`) && bars.endsWith(',pad=1080:1920:0:656:black'), of({}).filters);
  assert.match(of({ tilt: 10 }).filters, /behind=[^,]*,rotate=[^,]*$/);
  assert.match(of({ zoom: 1.5 }).filters, /^split\[part\]\[all\];.*;\[frame\]\[picture\]behind=[^,]*:own=0$/);
  assert.match(of({ zoom: 4, center: { x: 0.5, y: 0 } }).filters, /behind=x=0:y=0:w=0:h=0:/); // nothing else is seen
  // Of what covers all, 3413 x 1920, the middle 1080 are seen.
  const { ax, by, cx, cy } = of({}).behind.place;
  assert.deepEqual([ax, by, cx, cy].map((v) => Number(v.toFixed(3))), [0.316, 1, 0.342, 0]);
  // As the decoded picture lies, whichever way it is turned.
  const turned = of({}, { rotate: 1 }, { ...stream, width: 1080, height: 1920 }).behind;
  assert.deepEqual([turned.columns, turned.rows], [20, 36]);
  // Never more columns or rows than the filter takes, however long and thin the picture is.
  assert.equal(BEHIND.most, Number(/#define BEHIND_MOST (\d+)/.exec(readFileSync(new URL('../native/pion_ffmpeg_web_behind.h', import.meta.url), 'utf8'))[1]));
  for (const [width, height, wanted] of [[3840, 16, [BEHIND.most, 20]], [16, 3840, [20, BEHIND.most]]]) {
    const { filters, behind } = of({}, { aspect: 1 }, { ...stream, width, height });
    assert.deepEqual([behind.columns, behind.rows, told(filters).columns, told(filters).rows], [...wanted, ...wanted]);
  }
  // With nothing beside the picture it is `whole` to the letter, and `whole` is not changed by it.
  for (const edit of [{ aspect: 16 / 9 }, { aspect: null }]) {
    assert.equal(of({}, edit).behind, null);
    assert.equal(of({}, edit).filters, of({ fit: 'whole' }, edit).filters);
    assert.equal(picturesStay(stream, of({}, edit).all), true);
  }
  assert.equal(of({ fit: 'whole' }).behind, null);
  for (const fit of ['whole', 'blur']) assert.equal(picturesStay(stream, of({ fit }).all), false); // or the file were copied as it is
});

/** Whether two pieces of a frame are the same, but for how numbers are rounded. */
const sameView = (is, wanted, said = '', within = 1e-9) => {
  for (const key of ['x', 'y', 'width']) assert.ok(Math.abs(is[key] - wanted[key]) < within, `${said} ${key}: ${JSON.stringify(is)}, not ${JSON.stringify(wanted)}`);
};
const WHOLE = { x: 0, y: 0, width: 1 };

test('a zoom takes 0.6 s to get to its piece, evenly to the eye, and as long to get back', () => {
  const zoom = { fromUs: S, untilUs: 4 * S, x: 0.5, y: 0.125, width: 0.25 };
  for (const none of [null, [], undefined]) sameView(viewAt(none, S), WHOLE);
  for (const zooms of [[zoom], complete({ zooms: [zoom] }, 9 * S).zooms]) {
    for (const [us, wanted] of [[0, WHOLE], [S - 1, WHOLE], [S, WHOLE], [1.6 * S, zoom], [2.5 * S, zoom], [3.4 * S, zoom], [4 * S, WHOLE], [9 * S, WHOLE]]) sameView(viewAt(zooms, us), wanted, `${us} us`);
    for (const us of [1.59 * S, 3.41 * S]) assert.ok(viewAt(zooms, us).width > 0.25, `${us} us`);
    // Halfway to 4 times it is 2 times as large, there and back; and whatever is on the piece moves on a straight line.
    for (const us of [1.3 * S, 3.7 * S]) sameView(viewAt(zooms, us), { x: 0.5 * (2 / 3), y: 0.125 * (2 / 3), width: 0.5 }, `${us} us`);
    for (let us = S; us < 1.6 * S; us += 10_000) {
      const { x, y, width } = viewAt(zooms, us);
      assert.ok(Math.abs(x / 0.5 - (1 - width) / 0.75) < 1e-9 && Math.abs(y / 0.125 - (1 - width) / 0.75) < 1e-9, `${us} us`);
    }
  }
  // What is too small or beyond the frame is taken as near as can be.
  sameView(viewAt([{ ...zoom, x: 0.95, y: -0.2, width: 0.1 }], 2 * S), { x: 0.75, y: 0, width: 0.25 });
});

test('a zoom of less than 1.8 s takes a third of its time to get there, stays for one and takes one to get back', () => {
  for (const [length, ease] of [[9 * S, 0.6 * S], [1.8 * S, 0.6 * S], [1.5 * S, 0.5 * S], [0.9 * S, 0.3 * S], [0.12 * S, 0.04 * S]]) {
    const zoom = { fromUs: S, untilUs: S + length, x: 0, y: 0, width: 0.25 };
    const at = (us) => viewAt([zoom], S + us);
    for (const us of [ease, length / 2, length - ease]) sameView(at(us), zoom, `${us} of ${length} us`);
    for (const us of [ease / 2, length - ease / 2]) sameView(at(us), { ...WHOLE, width: 0.5 }, `${us} of ${length} us`);
    for (const us of [0.95 * ease, length - 0.95 * ease]) assert.ok(at(us).width > 0.252, `${us} of ${length} us`);
  }
  // So does one that is to take longer than it can, and with no time to take it is there at once.
  const short = { fromUs: 0, untilUs: 0.9 * S, x: 0, y: 0, width: 0.25 };
  for (const us of [0.15 * S, 0.75 * S]) sameView(viewAt([{ ...short, easeUs: 2 * S }], us), { ...WHOLE, width: 0.5 });
  for (const us of [0, 0.9 * S - 1]) sameView(viewAt([{ ...short, easeUs: 0 }], us), short);
});

test('from a zoom that meets the next one it goes straight there, however the two were rounded', () => {
  for (const gap of [-400, 0, 400, 999]) {
    const [a, b] = [{ fromUs: 0, untilUs: 3 * S, x: 0, y: 0, width: 0.5 }, { fromUs: 3 * S + gap, untilUs: 6 * S, x: 0.5, y: 0.5, width: 0.5 }];
    const zooms = complete({ zooms: [b, a] }, 9 * S).zooms; // in whatever order
    assert.equal(zooms[0].untilUs, zooms[1].fromUs, `gap of ${gap}`);
    for (const us of [2.9 * S, 3 * S - 1, 3 * S]) sameView(viewAt(zooms, us), a, `gap of ${gap}, ${us} us`);
    sameView(viewAt(zooms, 3.3 * S), { x: 0.25, y: 0.25, width: 0.5 });
    sameView(viewAt(zooms, 4 * S), b);
    // As a page has them, which completes nothing, they are nowhere apart by what could be seen.
    for (let us = 2.9 * S; us < 4 * S; us += 100) sameView(viewAt([a, b], us), viewAt(zooms, us), `gap of ${gap}, ${us} us`, 0.002);
  }
  // On the way it is never farther off than at either end, and as fast at the end of the one as at the beginning of the other.
  for (const [a, b] of [[0.4, 0.3], [0.3, 0.9], [0.25, 0.25], [1, 0.5]]) {
    const zooms = complete({ zooms: [{ fromUs: 0, untilUs: 2 * S, x: 0, y: 0, width: a }, { fromUs: 2 * S, untilUs: 5 * S, x: 1 - b, y: 0.5 - b / 2, width: b }] }, 9 * S).zooms;
    const widths = Array.from({ length: 600 }, (_, i) => viewAt(zooms, 2 * S + i * 1000).width);
    assert.ok(widths.every((width) => width <= Math.max(a, b) + 1e-9 && width >= Math.min(a, b) - 1e-9), `from ${a} to ${b}: ${widths.filter((_, i) => i % 50 === 0)}`);
    const speed = (us) => (viewAt(zooms, us + 500).x - viewAt(zooms, us - 500).x) * 1000;
    for (const us of [2 * S, 2.6 * S]) assert.ok(Math.abs(speed(us)) < 0.01, `from ${a} to ${b}, at ${us} us: ${speed(us)} a second`);
  }
  // Two that are further apart have all of it between them.
  const apart = complete({ zooms: [{ fromUs: 0, untilUs: S, x: 0, y: 0, width: 0.5 }, { fromUs: S + 1000, untilUs: 2 * S, x: 0, y: 0, width: 0.5 }] }, 9 * S).zooms;
  sameView(viewAt(apart, S + 500), WHOLE);
});

test('zooms never lie on each other, however short they are and however they were rounded', () => {
  let [seed, refused] = [7, 0];
  const random = (most) => (seed = (seed * 48271) % 2147483647) % most;
  for (let n = 0; n < 3000; n++) {
    let at = 0;
    const zooms = Array.from({ length: 4 }, () => {
      const fromUs = Math.max(0, at + random(2400) - 1200);
      at = fromUs + 1 + random(random(2) ? 3000 : 900);
      return { fromUs, untilUs: at, x: 0, y: 0, width: 0.5 };
    });
    try {
      const all = complete({ zooms }, 9 * S).zooms;
      for (const [i, { fromUs, untilUs }] of all.entries()) assert.ok(fromUs < untilUs && (i === 0 || fromUs >= all[i - 1].untilUs), JSON.stringify([zooms, all]));
      const [last, before] = [Math.max(...zooms.map(({ untilUs }) => untilUs)), zooms.toSorted((a, b) => a.fromUs - b.fromUs)];
      assert.deepEqual([all[0].fromUs, all.at(-1).untilUs], [before[0].fromUs, last]);
    } catch (error) {
      if (error.name !== 'RangeError') throw error;
      refused++;
    }
  }
  assert.ok(refused > 100 && refused < 2900, `${refused} of 3000 were refused`);
});

test('nothing in a zoom jumps, nor does its speed, also where two meet', () => {
  const zooms = complete({
    zooms: [{ fromUs: S, untilUs: 4 * S, x: 0.1, y: 0.6, width: 0.4 }, { fromUs: 4 * S, untilUs: 6 * S, x: 0.7, y: 0.1, width: 0.3, easeUs: S }, { fromUs: 6 * S, untilUs: 8 * S, x: 0.2, y: 0, width: 0.3 }],
  }, 9 * S).zooms;
  const step = 1000;
  const at = (us) => { const { x, y, width } = viewAt(zooms, us); return [x, y, Math.log2(width)]; };
  let [last, speed] = [at(0), [0, 0, 0]];
  for (let us = step; us < 9 * S; us += step) {
    const now = at(us);
    const moved = now.map((v, i) => ((v - last[i]) * S) / step);
    // The fastest there is: 1.5 / easeUs of the whole way, and from none to that in half of it.
    for (const [i, v] of moved.entries()) {
      assert.ok(Math.abs(v) < 6, `${us} us: ${v} a second`);
      assert.ok(Math.abs(v - speed[i]) < 0.12, `${us} us: from ${speed[i]} to ${v} a second`);
    }
    [last, speed] = [now, moved];
  }
});

test('a zoom that cannot be is refused, and what it leaves out is filled in', () => {
  const zoom = { fromUs: 0, untilUs: 3 * S, x: 0, y: 0, width: 0.5 };
  const bad = [
    {}, 'all', [null], [7], [{}], [{ ...zoom, scale: 2 }], [{ ...zoom, x: NaN }], [{ ...zoom, y: '0' }], [{ ...zoom, width: undefined }], [{ ...zoom, width: Infinity }],
    [{ ...zoom, fromUs: -1 }], [{ ...zoom, untilUs: 0 }], [{ ...zoom, untilUs: Infinity }], [{ ...zoom, easeUs: -1 }], [{ ...zoom, easeUs: '0' }],
    [zoom, { ...zoom, fromUs: 2.9 * S, untilUs: 4 * S }], [zoom, zoom], Array(10_001).fill(zoom),
    // Nor does one go on from another that is over no sooner, however short they are.
    [{ ...zoom, untilUs: 500 }, { ...zoom, untilUs: 500 }], [{ ...zoom, untilUs: 500 }, { ...zoom, untilUs: 700 }], [zoom, { ...zoom, fromUs: 3 * S - 500, untilUs: 3 * S }],
    [zoom, { ...zoom, fromUs: 3 * S - 500, untilUs: 3 * S - 400 }, { ...zoom, fromUs: 3 * S - 300, untilUs: 4 * S }],
  ];
  for (const zooms of bad) assert.throws(() => complete({ zooms }, 10 * S), { name: 'RangeError', message: /^edit\.zooms.* is not possible$/ }, JSON.stringify(zooms).slice(0, 200));
  assert.deepEqual(complete({ zooms: [zoom] }, 10 * S).zooms, [{ ...zoom, easeUs: 0.6 * S }]);
  assert.deepEqual(complete({ zooms: [{ ...zoom, x: 2, y: -1, width: 0.1 }] }, 10 * S).zooms, [{ ...zoom, x: 0.75, y: 0, width: 0.25, easeUs: 0.6 * S }]);
  // An edit is the same as one without where nothing comes of them.
  const plain = complete({}, 10 * S);
  for (const zooms of [null, [], [{ ...zoom, width: 1 }], [{ ...zoom, width: 1 - 1e-7 }], [{ ...zoom, width: 7 }], [{ ...zoom, fromUs: 10 * S, untilUs: 11 * S }]]) {
    assert.deepEqual(complete({ zooms }, 10 * S), plain, JSON.stringify(zooms));
  }
  const stream = { width: 640, height: 360, sarNum: 1, sarDen: 1, rotation: 0 };
  assert.equal(picturesStay(stream, plain), true);
  assert.equal(picturesStay(stream, complete({ zooms: [zoom] }, 10 * S)), false);
});

test('a lone picture has the zoom at zero even when the whole edit rounds to zero frames', () => {
  const size = { fpsNum: 30, fpsDen: 1 };
  const box = { x: 0.5, y: 0.25, width: 0.5 };
  for (const fromUs of [0, 1]) {
    const zooms = [{ fromUs, untilUs: 7333, easeUs: 0, ...box }];
    const edit = complete({ zooms }, 7333);
    assert.deepEqual(jobViews(edit, size), fromUs === 0 ? [{ first: 0, end: 1, ...box }] : []);
    assert.equal(viewsOf(edit, size)(0) !== null, fromUs === 0);
    assert.deepEqual(jobViews(complete({ zooms }, S), size), []); // an ordinary edit still rounds
  }
});

test('a zoom begins and ends with the frames that a part with its times has, and moves by the time of each', () => {
  for (const size of [{ fpsNum: 30, fpsDen: 1 }, { fpsNum: 30000, fpsDen: 1001 }, { fpsNum: 60, fpsDen: 1 }, { fpsNum: 12, fpsDen: 1 }]) {
    for (const [fromUs, untilUs] of [[S, 2 * S], [1_016_066, 1_983_400], [1_016_067, 1_983_401], [0, 40_000], [S, S + 1]]) {
      const zoom = { fromUs, untilUs, x: 0.5, y: 0.25, width: 0.5, easeUs: 0 };
      const edit = complete({ zooms: [zoom] }, 9 * S);
      const [first, end] = [framesUntil(size, fromUs), framesUntil(size, untilUs)];
      const said = `${fromUs} to ${untilUs} at ${size.fpsNum}/${size.fpsDen}`;
      const viewOf = viewsOf(edit, size);
      for (let number = 0; number < 300; number++) assert.equal(viewOf(number) !== null, number >= first && number < end, `${said}, ${number}`);
      assert.deepEqual(jobViews(edit, size), end > first ? [{ first, end, x: 0.5, y: 0.25, width: 0.5 }] : [], said);
    }
  }
  // What a job that begins later counts from there, and one that ends sooner gets no more than it needs.
  const size = { fpsNum: 25, fpsDen: 1 };
  const edit = complete({ zooms: [{ fromUs: S, untilUs: 3 * S, x: 0.5, y: 0.5, width: 0.5, easeUs: 0.2 * S }] }, 9 * S);
  const all = jobViews(edit, size);
  // Frame 25 still shows all; then 4 that go there, 40 that stay, and 5 on the way back, of which none is all of it.
  assert.deepEqual(all.map(({ first, end }) => [first, end]), [[26, 27], [27, 28], [28, 29], [29, 30], [30, 71], [71, 72], [72, 73], [73, 74], [74, 75]]);
  const viewOf = viewsOf(edit, size);
  for (const { first, end, ...view } of all) for (let number = first; number < end; number++) assert.deepEqual(viewOf(number), view, `${number}`);
  for (const { first, end, ...view } of all) sameView(view, viewAt(edit.zooms, first * 40_000), `${first} to ${end}`);
  assert.deepEqual(jobViews(edit, size, 28, 40), [all[2], all[3], { ...all[4], end: 40 }].map(({ first, end, ...view }) => ({ first: first - 28, end: end - 28, ...view })));
  assert.deepEqual(jobViews(edit, size, 80), []);
  // One that goes on for days is not looked at frame by frame any further than the video goes.
  const long = jobViews(complete({ zooms: [{ fromUs: S, untilUs: 1e12, x: 0.5, y: 0.5, width: 0.5 }] }, 9 * S), size);
  assert.deepEqual([long[0].first, long.at(-1).end], [26, 9 * 25 + 1]);
  // Two that meet in the middle of a frame leave none between them, whichever has it.
  for (let us = S; us < S + 40_000; us += 1111) {
    const meeting = complete({ zooms: [{ fromUs: 0, untilUs: us, x: 0, y: 0, width: 0.5, easeUs: 0 }, { fromUs: us, untilUs: 2 * S, x: 0.5, y: 0, width: 0.5, easeUs: 0 }] }, 9 * S);
    const views = jobViews(meeting, size);
    assert.deepEqual([views.length, views[0].first, views[0].end, views[1].end], [2, 0, views[1].first, 50], `${us} us`);
  }
});

test('a frame that is turned or flipped has its zooms on the same piece of the picture', () => {
  const zoom = { fromUs: 0, untilUs: 3 * S, x: 0.6, y: 0.1, width: 0.3, easeUs: 0 };
  const stream = { width: 640, height: 360, sarNum: 1, sarDen: 1, rotation: 0 };
  /** Which piece of the file is seen, from where to where, across and down. */
  const seen = (edit) => {
    const all = complete(edit, 9 * S);
    const size = editedSize(stream, all);
    const { ax, bx, cx, ay, by, cy } = placeOf(stream, all, all.parts[0], size, stream, viewsOf(all, { ...size, fpsNum: 30, fpsDen: 1 })(30));
    const [xs, ys] = [[0, 1], [0, 1]].map((_, i) => [0, 1].flatMap((x) => [0, 1].map((y) => (i === 0 ? ax * x + bx * y + cx : ay * x + by * y + cy))));
    return [Math.min(...xs), Math.max(...xs), Math.min(...ys), Math.max(...ys)].map((v) => Number(v.toFixed(6)) + 0);
  };
  const plain = seen({ zooms: [zoom] });
  assert.deepEqual(plain, [0.6, 0.9, 0.1, 0.4]);
  for (const quarters of [-1, 1, 2, 3, 4]) assert.deepEqual(seen(turned({ zooms: [zoom] }, quarters)), plain, `${quarters}`);
  assert.deepEqual(seen(flipped({ zooms: [zoom] })), plain);
  assert.deepEqual(seen(turned(flipped(turned({ zooms: [zoom] })))), plain);
  assert.equal('zooms' in turned({}), false);
});

test('a piece is made out of the picture of the file, for the card where the filters have it, and all of a frame as ever', () => {
  const size = { width: 1080, height: 1920 };
  const stream = { width: 1920, height: 1080, sarNum: 1, sarDen: 1, rotation: 0 };
  const view = { x: 0.2, y: 0.5, width: 0.4 };
  const told = (filters, name) => {
    const found = new RegExp(`(?:^|[,\\]])${name}=([^,[]*)`).exec(filters);
    return found && Object.fromEntries(found[1].split(':').map((one) => one.split('=')).map(([key, value]) => [key, Number(value)]));
  };
  for (const part of [{ fit: 'fill' }, { fit: 'whole' }, { fit: 'blur' }, { fit: 'blur', zoom: 1.5 }, { fit: 'whole', tilt: 10 }, { fit: 'blur', tilt: -8, zoom: 1.2 }, { zoom: 2, center: { x: 0.9, y: 0.1 } }]) {
    const said = JSON.stringify(part);
    const all = complete({ aspect: 9 / 16, parts: [{ startUs: 0, endUs: S, ...part }], zooms: [{ fromUs: 0, untilUs: S, ...view }] }, S);
    const plain = complete({ aspect: 9 / 16, parts: [{ startUs: 0, endUs: S, ...part }] }, S);
    const [filters, before] = [shapeFilters(stream, all, all.parts[0], size, undefined, view), shapeFilters(stream, plain, plain.parts[0], size)];
    assert.equal(shapeFilters(stream, all, all.parts[0], size), before, said); // the frames of which all is seen
    assert.doesNotMatch(filters, /pad=|scale=\d+:\d+:flags=bicubic/, said);
    // As large as it was, with the picture where it was.
    const { w, h, left, top, across, down, seenx, seeny, seen, angle = 0 } = told(filters, 'view');
    const [, width, height] = /(?:^|[,\]])scale=(\d+):(\d+):flags=bicubic/.exec(before).map(Number);
    const pad = /pad=(\d+):(\d+):(\d+):(\d+):black/.exec(before)?.slice(1).map(Number) ?? [width, height, 0, 0];
    assert.deepEqual([across, down, w, h, left, top], [width, height, ...pad], said);
    assert.deepEqual({ x: seenx, y: seeny, width: seen }, view, said);
    assert.equal(angle !== 0, (part.tilt ?? 0) !== 0, said);
    // Where the middle of the frame, and what lies a quarter of it to the right, is in the picture: by the card's numbers and by the filter's.
    const cut = /crop=w=iw\*([\d.]+):h=ih\*([\d.]+):x=iw\*([\d.]+):y=ih\*([\d.]+)/.exec(filters)?.slice(1).map(Number) ?? [1, 1, 0, 0];
    const place = placeOf(stream, all, all.parts[0], size, stream, view);
    for (const [px, py] of [[0.5, 0.5], [0.75, 0.5], [0.5, 0.25]]) {
      const card = [place.ax * px + place.bx * py + place.cx, place.ay * px + place.by * py + place.cy];
      const [dx, dy] = [(view.x + px * view.width - 0.5) * size.width, (view.y + py * view.width - 0.5) * size.height];
      const [bx, by] = [w / 2 + Math.cos(angle) * dx + Math.sin(angle) * dy, h / 2 - Math.sin(angle) * dx + Math.cos(angle) * dy];
      const filter = [cut[2] + (cut[0] * (bx - left)) / across, cut[3] + (cut[1] * (by - top)) / down];
      assert.ok(Math.abs(card[0] - filter[0]) * stream.width < 1.5 && Math.abs(card[1] - filter[1]) * stream.height < 1.5, `${said} ${px}, ${py}: ${card} and ${filter}`);
    }
    // What lies behind is told the same.
    const [behind, was] = [told(filters, 'behind'), told(before, 'behind')];
    assert.equal(behind === null, was === null, said);
    if (behind !== null) {
      for (const key of Object.keys(was)) if (key !== 'own') assert.equal(behind[key], was[key], `${said} ${key}`);
      assert.deepEqual({ x: behind.seenx, y: behind.seeny, width: behind.seen }, view, said);
      const [near, far] = [placeBehind(stream, all, all.parts[0], size, view).place, placeBehind(stream, all, all.parts[0], size).place];
      for (const [x, y] of [[0, 0], [1, 0], [0.3, 1]]) {
        const [fx, fy] = [view.x + view.width * x, view.y + view.width * y];
        assert.ok(Math.abs(near.ax * x + near.bx * y + near.cx - (far.ax * fx + far.bx * fy + far.cx)) < 1e-9, said);
        assert.ok(Math.abs(near.ay * x + near.by * y + near.cy - (far.ay * fx + far.by * fy + far.cy)) < 1e-9, said);
      }
    }
  }
  // A job has the filters for both kinds of frames; one without zooms has what it had.
  const [zoomed] = jobParts(stream, complete({ zooms: [{ fromUs: 0, untilUs: S, ...view }] }, S), stream);
  const [plain] = jobParts(stream, complete({}, S), stream);
  assert.equal(zoomed.videoFilters, plain.videoFilters);
  assert.match(zoomed.viewFilters, /^view=/);
  assert.equal('viewFilters' in plain, false);
});

test('the curve that makes a picture larger changes little by little, and only once its own pixels are to be seen', () => {
  assert.deepEqual(cubicOf({ width: 1 }, 1), [0, 0.6]);
  assert.deepEqual(cubicOf({ width: 0.5 }, 2), [0, 0.6]); // 4K in 1080p at twice the size
  assert.deepEqual(cubicOf({ width: 1 }, 0.5), [0, 0.6]); // no zoom of ours made it larger
  assert.deepEqual(cubicOf({ width: 0.25 }, 1).map((v) => v.toFixed(6)), ['0.333333', '0.333333']);
  let last = cubicOf({ width: 1 }, 1.5);
  for (let width = 1; width > 0.25; width *= 0.99) {
    const now = cubicOf({ width }, 1.5);
    assert.ok(now.every((v, i) => Math.abs(v - last[i]) < 0.006), `${width}: ${last} and ${now}`);
    last = now;
  }
});

test('a picture on which a zoom moves comes again for each frame, and once while it stands still', () => {
  const closed = [];
  const picture = (ms) => ({ timestamp: ms * 1000, close: () => closed.push(ms) });
  const size = { fpsNum: 25, fpsDen: 1 };
  const all = complete({ parts: [{ startUs: 0, endUs: 2 * S }], zooms: [{ fromUs: 0.2 * S, untilUs: 1.2 * S, x: 0, y: 0, width: 0.5, easeUs: 0.12 * S }] }, 9 * S);
  const t = new Timeline({ parts: all.parts, edit: all, size, fromNumber: 0 });
  t.push(picture(0));
  t.push(picture(800));
  t.end();
  const out = [];
  for (let next; (next = t.take()) !== null; ) out.push([next.picture.timestamp / 1000, next.number, next.until, next.view === null ? 1 : Number(next.view.width.toFixed(3)), next.isNew]);
  assert.deepEqual(out, [
    [0, 0, 6, 1, true], [0, 6, 7, 0.836, false], [0, 7, 8, 0.598, false], [0, 8, 20, 0.5, false],
    [800, 20, 28, 0.5, true], [800, 28, 29, 0.598, false], [800, 29, 30, 0.836, false], [800, 30, 50, 1, false],
  ]);
  assert.deepEqual(closed, [0, 800]);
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

test('decoderFor asks once how the browser hands out full range, and goes by it', async (t) => {
  const makeFake = (format, left, right, { fullRange = true, isStuck = false, hasSoftware = true, expanded = false } = {}) => {
    const bars = expanded ? [0, 19, 242, 255] : [0, 32, 224, 255].map((v) => Math.round(left + (right - left) * v / 255));
    let probes = 0;
    class FakeDecoder {
      static async isConfigSupported({ hardwareAcceleration }) { return { supported: hasSoftware || hardwareAcceleration !== 'prefer-software' }; }
      constructor({ output }) { this.output = output; this.state = 'unconfigured'; }
      configure(cfg) { this.cfg = cfg; this.state = 'configured'; }
      decode() {
        probes++;
        if (isStuck) return;
        const { codedWidth: w, codedHeight: h } = this.cfg;
        const isRgb = /^(RGB|BGR)/.test(format);
        const stride = isRgb ? w * 4 : w;
        const size = isRgb ? stride * h : (w * h * 3) / 2;
        this.output({
          format,
          colorSpace: { matrix: 'bt709', fullRange },
          allocationSize: () => size,
          async copyTo(buf) {
            const out = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
            if (isRgb) {
              for (let y = 0; y < h; y++) {
                for (let x = 0; x < w; x++) {
                  const v = bars[Math.floor(4 * x / w)];
                  const p = y * stride + x * 4;
                  out[p] = out[p + 1] = out[p + 2] = v;
                  out[p + 3] = 255;
                }
              }
            } else {
              for (let y = 0; y < h; y++) {
                for (let x = 0; x < w; x++) out[y * stride + x] = bars[Math.floor(4 * x / w)];
              }
            }
            return [{ offset: 0, stride }];
          },
          close() {},
        });
      }
      flush() { return isStuck ? new Promise(() => {}) : Promise.resolve(); }
      close() { this.state = 'closed'; }
    }
    return { FakeDecoder, count: () => probes };
  };
  // Headers that x264 wrote: full range, the same with fields, and nothing of full range.
  const [full, fields, limited] = ['AULAH//hABxnQsAf2gFAFuwFuBAQCgAAAwACAAADAHgeMGVAAQAFaM4CvIA=', 'AWQAIP/hAB5nZAAgrNlAUAu/LgLcBAQFAAADAAEAAAMAPB8WLZYBAAVo/oM8sP34+AA=',
    'AULAH//hABxnQsAf2gFAFuwFqBAQCgAAAwACAAADAHgeMGVAAQAFaM4CvIA='].map((avcc) => ({ description: Uint8Array.from(Buffer.from(avcc, 'base64')) }));
  const configs = {
    h264: full,
    hevc: { description: Uint8Array.from({ length: 23 }, (_, i) => (i < 2 ? 1 : 0)) },
    vp9: { profile: 0, depth: 8 },
    av1: { description: new Uint8Array([0x81, 8, 0, 0]), depth: 8 },
  };
  // What decodes such a stream: 'FFmpeg', or the browser, `squashed` where `push` is told so and `software` where that has to do it.
  const by = async (codec, more = {}, header = configs[codec]) => {
    const stream = { codec, width: 288, height: 64, matrix: 1, fullRange: true, ...more };
    const config = await decoderFor(stream, header);
    if (config === null) return 'FFmpeg';
    assert.deepEqual([config.codedWidth, config.colorSpace.fullRange], [stream.width, stream.fullRange]);
    return ['browser', stream.isSquashed && 'squashed', config.hardwareAcceleration === 'prefer-software' && 'software'].filter(Boolean).join(', ');
  };
  const savedChunk = globalThis.EncodedVideoChunk;
  globalThis.EncodedVideoChunk = class { constructor(init) { Object.assign(this, init); } };
  try {
    // As Firefox does it on a Mac: BGRX in which black is 16 and white 235, called full.
    const squashing = makeFake('BGRX', 16, 235);
    globalThis.VideoDecoder = squashing.FakeDecoder;
    for (const codec of Object.keys(configs)) assert.equal(await by(codec, { fullRange: false }), 'browser', codec);
    assert.equal(squashing.count(), 0, 'nothing is asked for a film in limited range');
    assert.deepEqual([await by('h264'), await by('vp9'), await by('av1'), await by('hevc')], ['browser, squashed', 'browser, software', 'browser, software', 'FFmpeg']);
    // Not all H.264 comes squashed: what has fields or few rows does not, nor what says nothing of full range itself, only its container.
    assert.deepEqual([await by('h264', { width: 128 }), await by('h264', { width: 126 }), await by('h264', { height: 62 })], ['browser, squashed', 'FFmpeg', 'FFmpeg']);
    assert.deepEqual([await by('h264', {}, fields), await by('h264', {}, limited)], ['FFmpeg', 'FFmpeg']);
    assert.deepEqual([await by('h264', { width: 126, onlyBrowser: true }), await by('hevc', { onlyBrowser: true })], ['browser', 'browser']);
    assert.equal(squashing.count(), 1, 'it is asked once');

    // The iOS AVC decoder expands even full-range input. Its black and white still look right.
    globalThis.VideoDecoder = makeFake('NV12', 0, 255, { expanded: true }).FakeDecoder;
    assert.equal(await by('h264'), 'FFmpeg');

    // An AVC decoder can expand the samples with avcC yet give the right levels with the headers in the packet.
    const wrong = makeFake('NV12', 0, 255, { expanded: true });
    const right = makeFake('NV12', 0, 255);
    const packets = [];
    globalThis.VideoDecoder = class extends wrong.FakeDecoder {
      decode(chunk) {
        if (this.cfg.description) return super.decode(chunk);
        if (this.cfg.codedWidth === 128) return right.FakeDecoder.prototype.decode.call(this, chunk);
        packets.push(chunk);
      }
    };
    const avc = { codec: 'h264', width: 288, height: 64, matrix: 1, fullRange: true };
    const config = await decoderFor(avc, full);
    assert.ok(config);
    assert.equal(config.description, undefined);
    assert.deepEqual([await by('hevc'), await by('vp9'), await by('av1')], ['browser', 'browser', 'browser']);
    assert.deepEqual([await by('h264'), await by('h264', {}, fields), await by('h264', {}, limited)], ['browser', 'FFmpeg', 'FFmpeg']);
    const short = full.description.slice();
    short[4] = 0xfd;
    assert.equal(await by('h264', {}, { description: short }), 'FFmpeg');
    assert.deepEqual([wrong.count(), right.count()], [1, 1]);
    const decoder = new Decoder(config, {});
    try {
      const key = Uint8Array.of(0, 0, 0, 2, 0x65, 0x80);
      const delta = new Uint8Array(4 + 257); // its length starts with 00 00 01, also a start code
      delta.set([0, 0, 1, 1, 0x41]);
      for (const [ptsUs, data] of [key, delta, key].entries()) decoder.decode({ key: data === key, data, ptsUs, durationUs: 1 });
      assert.deepEqual(packets.map((p) => p.timestamp), [0, 1, 2]);
      for (const i of [0, 2]) {
        assert.equal(h264SpsInfo(packets[i].data)?.fullRange, true);
        assert.deepEqual([...packets[i].data.slice(-6)], [0, 0, 0, 1, 0x65, 0x80]);
      }
      assert.deepEqual([...packets[1].data.slice(0, 5)], [0, 0, 0, 1, 0x41]);
      assert.equal(packets[1].data.length, delta.length);
    } finally {
      decoder.close();
    }

    globalThis.VideoDecoder = class extends wrong.FakeDecoder {
      static async isConfigSupported({ description }) { return { supported: !!description }; }
    };
    assert.equal(await by('h264'), 'FFmpeg');

    // No decoder in software; and levels that are wrong in another way, or in YUV, which `push` cannot put right.
    globalThis.VideoDecoder = makeFake('BGRX', 16, 235, { hasSoftware: false }).FakeDecoder;
    assert.deepEqual([await by('vp9'), await by('av1', { onlyBrowser: true })], ['FFmpeg', 'browser']);
    for (const [format, left, right, more] of [['BGRX', 40, 200], ['I420', 16, 235], ['NV12', 0, 255, { fullRange: false }]]) {
      globalThis.VideoDecoder = makeFake(format, left, right, more).FakeDecoder;
      assert.deepEqual([await by('h264'), await by('vp9')], ['FFmpeg', 'browser, software'], format);
    }

    // Firefox on Windows, Chrome, and Safari, which makes limited range of it and says so.
    for (const [format, left, right, more] of [['BGRX', 0, 255], ['I420', 0, 255], ['NV12', 16, 235, { fullRange: false }]]) {
      const right_ = makeFake(format, left, right, more);
      globalThis.VideoDecoder = right_.FakeDecoder;
      for (const codec of Object.keys(configs)) assert.equal(await by(codec), 'browser', `${codec} by ${format}`);
      assert.equal(right_.count(), 1, format);
    }

    // One that never answers does not hold up the film, and is asked again for the next.
    const stuck = makeFake('BGRX', 16, 235, { isStuck: true });
    globalThis.VideoDecoder = stuck.FakeDecoder;
    t.mock.timers.enable({ apis: ['setTimeout'] });
    for (const times of [1, 2]) {
      const answer = by('h264');
      await new Promise(setImmediate);
      t.mock.timers.tick(3000);
      assert.deepEqual([await answer, stuck.count()], ['browser', times]);
    }
  } finally {
    delete globalThis.VideoDecoder;
    if (savedChunk === undefined) delete globalThis.EncodedVideoChunk;
    else globalThis.EncodedVideoChunk = savedChunk;
  }
});

/** What `push` tells FFmpeg of a picture that the browser gives in `format` and calls full range or not. */
async function told(format, fullRange, stream) {
  let said;
  const job = { frame: () => [{ offset: 0, stride: 0 }], push: (...given) => { said = given; } };
  await push({ heap: new Uint8Array(4) }, job, { format, visibleRect: { width: 1, height: 1 }, colorSpace: { matrix: 'bt709', fullRange }, copyTo: async () => {} }, 0, 40_000, { matrix: 1, ...stream });
  return said;
}

test('of RGB from the browser FFmpeg is told whether it was squashed, whatever the browser calls it', async () => {
  for (const fullRange of [true, false, null]) {
    assert.deepEqual(await told('BGRX', fullRange, {}), [0, 40_000, 1, true, 2, 2, false]);
    assert.deepEqual(await told('BGRX', fullRange, { fullRange: true, isSquashed: true }), [0, 40_000, 1, false, 2, 2, false]);
    for (const isSquashed of [true, false]) assert.equal((await told('NV12', fullRange, { isSquashed }))[3], fullRange ?? false);
  }
  // Of a picture without a format the browser itself makes RGB.
  assert.equal((await told(null, false, { isSquashed: true }))[3], true);
});

test('of RGB from the browser FFmpeg is told whether it has too little blue, which is tried once and only for RGB of studio range', async (t) => {
  // A decoder that makes `bytes` of the bluest blue, in `format`.
  const decoderOf = (format, bytes, isStuck = false) => {
    let asked = 0;
    globalThis.VideoDecoder = class {
      static async isConfigSupported() { return { supported: true }; }
      constructor({ output }) { this.output = output; }
      configure({ colorSpace }) { assert.equal(colorSpace.fullRange, false); }
      decode() {
        asked++;
        if (isStuck) return;
        const copyTo = async (to) => {
          for (let i = 0; i < to.length; i++) to[i] = bytes[i % 4];
          return [{ offset: 0, stride: 128 * 4 }];
        };
        this.output({ format, allocationSize: () => 128 * 64 * 4, copyTo, close() {} });
      }
      flush() { return isStuck ? new Promise(() => {}) : Promise.resolve(); }
      close() {}
    };
    return () => asked;
  };
  const isShort = async (...given) => (await told(...given)).at(-1);
  const savedChunk = globalThis.EncodedVideoChunk;
  globalThis.EncodedVideoChunk = class {};
  try {
    for (const [format, bytes, short] of [
      ['BGRX', [243, 0, 1, 255], true], ['RGBA', [1, 0, 243, 255], true], // Firefox
      ['BGRX', [255, 0, 1, 255], false], ['RGBX', [243, 0, 1, 255], false], ['BGRX', [243, 30, 1, 255], false], ['I420', [32, 32, 32, 32], false],
    ]) {
      const asked = decoderOf(format, bytes);
      for (const [given, stream] of [['NV12', {}], [null, {}], ['BGRX', { fullRange: true }], ['BGRX', { fullRange: true, isSquashed: true }]]) assert.equal(await isShort(given, false, stream), false);
      assert.equal(asked(), 0);
      for (const given of ['BGRX', 'BGRX', 'RGBA']) assert.equal(await isShort(given, false, {}), short, `${format} ${bytes}`);
      assert.equal(asked(), 1);
    }
    // One that does not answer holds up the first picture alone.
    const asked = decoderOf('BGRX', [243, 0, 1, 255], true);
    t.mock.timers.enable({ apis: ['setTimeout'] });
    const first = isShort('BGRX', false, {});
    await new Promise(setImmediate);
    t.mock.timers.tick(3000);
    assert.deepEqual([await first, await isShort('BGRX', false, {}), asked()], [false, false, 1]);
  } finally {
    delete globalThis.VideoDecoder;
    if (savedChunk === undefined) delete globalThis.EncodedVideoChunk;
    else globalThis.EncodedVideoChunk = savedChunk;
  }
});

test('the browser decodes a film where it can decode each of its ranges by itself, and all of it with one set of headers', async () => {
  globalThis.VideoDecoder = class { static async isConfigSupported() { return { supported: true }; } };
  try {
    const by = async (rangesStandAlone, more, ranges = { severalRanges: true, hidden: true }) => {
      const config = await decoderFor({ codec: 'vp9', width: 288, height: 64, ...more }, { profile: 0, depth: 8, ...ranges, rangesStandAlone });
      return config === null ? 'FFmpeg' : config.hidden ? 'browser' : 'browser, nothing hidden';
    };
    assert.deepEqual([await by(true), await by(false), await by(false, { onlyBrowser: true })], ['browser', 'FFmpeg', 'browser']);
    const one = { severalRanges: false, hidden: false };
    assert.deepEqual([await by(true, {}, one), await by(false, {}, one)], ['browser, nothing hidden', 'FFmpeg']);
  } finally {
    delete globalThis.VideoDecoder;
  }
});

test('only an open H.264 GOP needs a fresh decoder after a flush', async () => {
  const calls = [];
  Object.assign(globalThis, {
    EncodedVideoChunk: class { constructor(init) { Object.assign(this, init); } },
    VideoDecoder: class {
      configure({ codec }) { calls.push(codec); }
      decode({ type }) { calls.push(type); }
      async flush() { calls.push('flush'); }
      reset() { calls.push('reset'); }
      close() {}
    },
  });
  try {
    for (const codec of ['avc1.640028', 'hvc1.2.4.L123.B0', 'vp09.00.10.08']) {
      const decoder = new Decoder({ codec }, {});
      const key = { key: true, clean: false, ptsUs: 0, durationUs: 1, data: new Uint8Array(8) };
      decoder.decode(key);
      decoder.decode(key); // another key picture in the same part
      await decoder.flush();
      assert.equal(decoder.decode({ ...key, key: false }), false);
      decoder.decode(key);
      const reset = codec.startsWith('avc') ? ['reset', codec] : [];
      assert.deepEqual(calls.splice(0), [codec, 'key', 'key', 'flush', ...reset, 'key']);
      await decoder.flush();
      decoder.decode({ ...key, clean: true });
      assert.deepEqual(calls.splice(0), ['flush', 'key']);
      await decoder.flush();
      decoder.restart(); // preview has already thrown away the old references
      decoder.decode(key);
      assert.deepEqual(calls.splice(0), ['flush', 'reset', codec, 'key']);
      // Nobody waits for the flush where an edit list goes on elsewhere in the file. H.264 has to do so with an IDR picture.
      decoder.decode({ ...key, clean: true, anew: true });
      assert.deepEqual(calls.splice(0), ['flush', 'key']);
      const open = () => decoder.decode({ ...key, anew: true });
      if (codec.startsWith('avc')) assert.throws(open, { outside: 'decode' });
      else assert.equal(open(), true);
      assert.deepEqual(calls.splice(0), codec.startsWith('avc') ? [] : ['flush', 'key']);
      decoder.close();
    }
  } finally {
    delete globalThis.VideoDecoder;
    delete globalThis.EncodedVideoChunk;
  }
});

test('a decoder that starts in the middle does not get the pictures that need what was before', async () => {
  let given = [];
  Object.assign(globalThis, {
    EncodedVideoChunk: class { constructor(init) { Object.assign(this, init); } },
    VideoDecoder: class { configure() {} decode({ timestamp }) { given.push(timestamp); } async flush() {} reset() {} close() {} },
  });
  try {
    const from = (config, packets) => {
      given = [];
      const decoder = new Decoder(config, {});
      const taken = packets.map((packet) => (packet === 'flush' ? decoder.flush() : packet === 'restart' ? decoder.restart() : decoder.decode(packet)));
      assert.deepEqual(taken.filter((x) => x === true).length, given.length);
      return given;
    };
    // Its slice may come after what is none: here an SEI of 3 bytes. Each has its length before it, in `prefix` bytes.
    const hevc = (prefix) => ({ codec: 'hvc1.2.4.L123.B0', description: Uint8Array.from({ length: 23 }, (_, i) => (i === 0 ? 1 : i === 21 ? 0xfc | (prefix - 1) : 0)) });
    const packet = (type, ptsUs, prefix, key = type >= 16) => {
      const unit = (type, size) => [...Array(prefix - 1).fill(0), size, type << 1, ...Array(size - 1).fill(1)];
      return { key, ptsUs, durationUs: 1, data: new Uint8Array([...unit(39, 3), ...unit(type, 5)]) };
    };
    for (const prefix of [4, 2, 1]) {
      const [cra, idr, rasl, ref, radl, next] = [21, 19, 8, 9, 7, 1].map((type) => (ptsUs) => packet(type, ptsUs, prefix));
      const film = [cra(40), ref(20), rasl(10), rasl(30), next(60), next(50), cra(100), ref(80), rasl(70), rasl(90), next(110)];
      assert.deepEqual(from(hevc(prefix), film), [40, 60, 50, 100, 80, 70, 90, 110]); // those of the second it can decode
      assert.deepEqual(from(hevc(prefix), [...film.slice(0, 6), 'flush', ...film.slice(6)]), [40, 60, 50, 100, 110]);
      assert.deepEqual(from(hevc(prefix), [...film.slice(0, 6), 'restart', ...film.slice(5)]), [40, 60, 50, 100, 110]);
      assert.deepEqual(from(hevc(prefix), [...film.slice(0, 6), { ...cra(100), anew: true }, ...film.slice(7)]), [40, 60, 50, 100, 110]);
      assert.deepEqual(from(hevc(prefix), [idr(40), radl(20), radl(30), next(50)]), [40, 20, 30, 50]); // which need only that one
    }
    assert.deepEqual(from(hevc(4), [packet(21, 40, 4), { ...packet(8, 20, 4), data: new Uint8Array([0, 0, 0]) }]), [40, 20]); // cut short: for it to tell
    assert.deepEqual(from({ codec: 'avc1.64001f', description: new Uint8Array(7) }, [packet(21, 40, 4), packet(8, 20, 4)]), [40, 20]);
  } finally {
    delete globalThis.VideoDecoder;
    delete globalThis.EncodedVideoChunk;
  }
});

test('pictures come in the order they are shown in, also from a decoder that gives them in that of the file', async () => {
  const closed = [];
  let browser;
  // `next` says which of the packets it has comes out now, if one does.
  let next;
  const frame = (timestamp) => ({ timestamp, close: () => closed.push(timestamp) });
  Object.assign(globalThis, {
    EncodedVideoChunk: class { constructor(init) { Object.assign(this, init); } },
    VideoFrame: class { constructor({ timestamp: old }, { timestamp }) { Object.assign(this, frame(timestamp), { old }); } },
    VideoDecoder: class {
      has = [];
      constructor({ output }) { Object.assign(this, { output }); browser = this; }
      configure() {}
      give(isAll) { for (let i; (i = next(this.has, isAll)) >= 0;) this.output(frame(this.has.splice(i, 1)[0])); }
      decode({ timestamp }) { this.has.push(timestamp); this.give(false); }
      async flush() { this.give(true); }
      reset() { this.has = []; }
      close() { this.has = []; }
    },
  });
  // As Safari sorts them: a time below 0 is a very late one.
  const late = (us) => (us < 0 ? us + 2 ** 64 : us);
  const first = (has) => has.reduce((best, us, i) => (late(us) < late(has[best]) ? i : best), 0);
  const shown = (depth) => (has, isAll) => (has.length > (isAll ? 0 : depth) ? first(has) : -1);
  const filed = (behind) => (has, isAll) => (has.length > (isAll ? 0 : behind) ? 0 : -1);
  // A phone's with 60 pictures a second has two layers of time, and says for the higher one alone that 2 can come before an earlier one.
  const phone = { codec: 'hvc1.1.6.L90.90', description: new Uint8Array(Buffer.from('AQFgAAAAkAAAAAAAWvAA/P34+AAAEwOgAAEAHEABDAL//wFgAAADAJAAAAMAAAMAWgAAlZSsoEihAAEAK0IBAgFgAAADAJAAAAMAAAMAWgAAoAUCAWllFZZJMrwFoCAAAAMAIAAAB4GiAAEAB0QBwXK0YkA=', 'base64')) };
  const film = [0, 4, 2, 1, 3, 8, 6, 5, 7, 12, 10, 9, 11, 16, 14, 13, 15].map((n) => n * 10);
  try {
    assert.equal(hevcSpsInfo(phone.description).maxReorder, 2);
    const run = async (config, times, by, { lost = [], also = () => {} } = {}) => {
      next = by;
      closed.length = 0;
      const given = [];
      let came = 0;
      const decoder = new Decoder(config, { onPicture: ({ timestamp }) => given.push(timestamp) });
      const { output } = browser;
      browser.output = (picture) => lost.includes(picture.timestamp) || (came++, output(picture));
      const taken = times.filter((ptsUs, i) => {
        const isTaken = decoder.decode({ key: i === 0, ptsUs, durationUs: 10, data: new Uint8Array(8) });
        also({ given, came, isTaken });
        return isTaken;
      });
      await decoder.flush();
      assert.equal(closed.length, times[0] < 0 ? taken.length : 0); // the browser's, each of which has become one with its own time
      return { given, taken };
    };
    const inOrder = (times) => times.toSorted((a, b) => a - b);
    // None waits for longer than it has to, also for one that never comes.
    const lost = [10, 80, 150];
    const kept = (most) => ({ also: ({ given, came }) => assert.ok(came - given.length <= most, `${came} came, ${given}`) });
    for (const behind of [0, 1, 3, 9]) {
      assert.deepEqual((await run(phone, film, filed(behind), kept(2))).given, inOrder(film));
      assert.deepEqual((await run(phone, film, filed(behind), { lost, ...kept(3) })).given, inOrder(film).filter((us) => !lost.includes(us)));
    }
    // A decoder that keeps to the rules is not held up at all.
    for (const depth of [2, 4]) assert.deepEqual((await run(phone, film, shown(depth), kept(0))).given, inOrder(film));
    // Of a film whose beginning was cut off, what comes before it has times below 0.
    const avc = { codec: 'avc1.64001f', description: new Uint8Array(7) };
    const cut = film.map((us) => us - 75);
    for (const config of [phone, avc]) assert.deepEqual((await run(config, cut, shown(2))).given, inOrder(cut));
    assert.deepEqual((await run(phone, cut, filed(1))).given, inOrder(cut));
    // Where it was cut at a key picture, what is stored behind that and shown before it cannot be decoded.
    for (const config of [phone, avc]) assert.deepEqual((await run(config, [0, -20, -10, 40, 20, 10, 30], shown(2))).given, [0, 10, 20, 30, 40]);

    // An edit list that shows 0 to 80 and then 40 to 120: what it hides never comes, and none that was shown before the jump is lost.
    const list = [0, 50].flatMap((later) => film.slice(0, 13).map((us, i) => ({ ptsUs: us + later, key: i === 0, anew: later > 0 && i === 0, hidden: later > 0 ? us < 40 : us > 80 })));
    for (const by of [filed(0), filed(1), filed(3), shown(2), shown(4)]) {
      next = by;
      closed.length = 0;
      const given = [];
      const decoder = new Decoder({ ...phone, hidden: true }, { onPicture: ({ timestamp }) => given.push(timestamp) });
      for (const packet of list) assert.ok(decoder.decode({ ...packet, durationUs: 10, data: new Uint8Array(8) }));
      await decoder.flush();
      decoder.close();
      assert.deepEqual([given, closed.length], [Array.from({ length: 18 }, (_, n) => n * 10), list.length]);
    }

    // The bridge needs the original frames, still in presentation order, and their file times.
    next = filed(1);
    closed.length = 0;
    const originals = [];
    const bridge = new Decoder({ ...phone, hidden: true }, {
      onOriginal: (f, ptsUs) => {
        assert.equal(f.old, undefined);
        originals.push(ptsUs);
        f.close();
      },
    });
    for (const ptsUs of film) {
      bridge.decode({ key: ptsUs === 0, ptsUs, durationUs: 10, data: new Uint8Array(8), hidden: ptsUs === 40 });
    }
    await bridge.flush();
    bridge.close();
    assert.deepEqual(originals, inOrder(film).filter((us) => us !== 40));
    assert.equal(closed.length, film.length);

    // What waits is let go of with the rest, and the next part can be from anywhere.
    next = filed(0);
    closed.length = 0;
    const given = [];
    const decoder = new Decoder(phone, { onPicture: ({ timestamp }) => given.push(timestamp) });
    const send = (times) => times.forEach((ptsUs, i) => decoder.decode({ key: i === 0, ptsUs, durationUs: 10, data: new Uint8Array(8) }));
    send([400, 440, 420]);
    decoder.restart();
    assert.deepEqual([given, closed.toSorted()], [[400], [420, 440]]);
    send([0, 40, 20]);
    await decoder.flush();
    send([200, 240]);
    decoder.close();
    assert.deepEqual([given, closed.toSorted()], [[400, 0, 20, 40], [200, 240, 420, 440]]);
  } finally {
    for (const name of ['VideoDecoder', 'VideoFrame', 'EncodedVideoChunk']) delete globalThis[name];
  }
});

const MIB = 1 << 20;
/**
 * A film of 80 MiB as the workers read it, each four bytes of which say where they are in it. `held()`: how many MiB of it are in memory,
 * of all that was ever read. `reads(at)` looks whether the right bytes come. With `gone` set it cannot be read.
 */
const numberedFilm = (t) => {
  const given = [];
  const size = 80 * MIB;
  const it = { gone: false, held: () => given.reduce((sum, { byteLength }) => sum + byteLength, 0) / MIB };
  const bytes = ({ from, to }) => {
    if (it.gone) throw new Error('gone');
    const all = new Uint32Array((to - from) / 4);
    for (let i = 0; i < all.length; i++) all[i] = from / 4 + i;
    given.push(all.buffer);
    return all.buffer;
  };
  const { FileReaderSync: was } = globalThis;
  t.after(() => { globalThis.FileReaderSync = was; });
  globalThis.FileReaderSync = class { readAsArrayBuffer = bytes; };
  const slice = (from, to) => {
    const part = { from, to: Math.min(to, size) };
    return { ...part, arrayBuffer: () => new Promise((done) => { setImmediate(() => done(bytes(part))); }) };
  };
  const film = inputFile({ size, slice, arrayBuffer() {} });
  const piece = new Uint8Array(32 << 10);
  const reads = (at) => {
    assert.equal(film.read(piece, 0, piece.length, at), piece.length);
    const all = new Uint32Array(piece.buffer);
    assert.ok(all[0] === at / 4 && all.at(-1) === (at + piece.length) / 4 - 1, `what was read at ${at}`);
  };
  const readsOn = (from, to, then = () => {}) => { for (let at = from; at < to; at += piece.length) { reads(at); then(at); } };
  return Object.assign(it, { film, reads, readsOn });
};

test('of a film no more stays in memory than what is being read, and nothing once nobody asks for more', async (t) => {
  const { film, held, reads, readsOn } = numberedFilm(t);
  // Now here, now there, as for the sound and the pictures of a film that keeps them apart.
  for (let i = 0; i < 40; i++) {
    reads(i * MIB);
    reads((79 - i) * MIB);
    assert.ok(held() <= 8, `${held()} MiB of blocks read one by one`);
  }
  // From one end to the other, with a look back into the block before.
  readsOn(0, 70 * MIB, (at) => {
    if (at > 20 * MIB && at % (5 * MIB) === 0) reads(at - 2 * MIB);
    assert.ok(held() <= 32, `${held()} MiB at ${at / MIB}`);
  });
  assert.ok(held() > 16);

  const preview = Object.assign(new Preview(), { job: { rest: () => film.rest() } });
  preview.rest();
  assert.equal(held(), 0);
  reads(69 * MIB);
  assert.equal(held(), 1);
  preview.rest();
  assert.equal(held(), 0);

  // An export pipelines up to 3 async 8 MiB prefetches (<= 40 MiB total: prev + cur + 3 prefetches).
  film.enablePrefetch();
  const comes = () => new Promise(setImmediate);
  for (const [from, to] of [[0, 11], [11, 44], [44, 64]]) {
    readsOn(from * MIB, to * MIB, (at) => assert.ok(held() <= 40, `${held()} MiB at ${at / MIB} of an export`));
    await comes();
  }
  assert.ok(held() > 24 && held() <= 40);
  film.rest();
  assert.equal(held(), 0);
  readsOn(0, 8 * MIB);
  assert.equal(held(), 8);
  film.rest();
  await comes();
  assert.equal(held(), 0);

  // Compact mode caps prefetch depth to 1 slot (<= 24 MiB total).
  film.enablePrefetch(true);
  for (const [from, to] of [[0, 11], [11, 30]]) {
    readsOn(from * MIB, to * MIB, (at) => assert.ok(held() <= 24, `${held()} MiB in compact mode at ${at / MIB}`));
    await comes();
  }
  assert.ok(held() <= 24);
  film.rest();
  await comes();
  assert.equal(held(), 0);
});

test('a large request is given in full only to who reads on', (t) => {
  const { film } = numberedFilm(t);
  const large = new Uint8Array(512 << 10);
  const given = (at, len = large.length) => film.read(large, 0, len, at) >> 10;
  assert.deepEqual([0, 32, 96, 224, 480, 992].map((at) => given(at << 10)), [32, 64, 128, 256, 512, 512]);
  for (const at of [40, 3, 41, 4]) assert.equal(given(at * MIB), 32);
  // Small sequential header reads do not trap a subsequent large read below 32 KiB.
  assert.equal(film.read(large, 0, 4096, 10 * MIB), 4096);
  assert.equal(film.read(large, 0, 4096, 10 * MIB + 4096), 4096);
  assert.equal(given(10 * MIB + 8192), 32);
  assert.equal(given(10 * MIB + 8192 + (32 << 10)), 64);
});

test('multi-slot prefetch drops in-flight buffers on seek or rest and falls back cleanly on async read error', async (t) => {
  const it = numberedFilm(t);
  const { film, held, reads, readsOn } = it;
  const comes = () => new Promise(setImmediate);

  film.enablePrefetch();
  // Enter sequential mode (2..10 MiB) which launches 3 in-flight async prefetches (10..34 MiB).
  readsOn(0, 6 * MIB);
  assert.equal(held(), 8);
  // Seek far forward before those prefetches resolve; stale prefetches must be discarded when they arrive.
  reads(60 * MIB);
  assert.equal(held(), 1);
  await comes();
  assert.equal(held(), 1, 'stale prefetches must be released immediately on arrival');

  // Re-enter sequential mode, let prefetches settle, then verify mid-flight rejection falls back to sync read.
  readsOn(0, 6 * MIB);
  await comes();
  assert.ok(held() > 24 && held() <= 40);
  film.rest();
  assert.equal(held(), 0);

  // Trigger async rejection while sync reads still succeed.
  let rejectNext = true;
  const origSlice = film.blob.slice;
  film.blob.slice = (from, to) => {
    const part = origSlice(from, to);
    return {
      ...part,
      arrayBuffer: () => {
        if (rejectNext) {
          rejectNext = false;
          return Promise.reject(new Error('transient async read failure'));
        }
        return part.arrayBuffer();
      },
    };
  };
  readsOn(0, 12 * MIB);
  await comes();
  assert.equal(film.settle(), null, 'failed head slot must not stall settle()');
  readsOn(12 * MIB, 24 * MIB);
  await comes();
  assert.ok(held() <= 40);
  film.rest();
  await comes();
  assert.equal(held(), 0);
});

test('a film that cannot be read for a moment gives the right bytes after it, and nothing of it stays', (t) => {
  const it = numberedFilm(t);
  const { film, held, reads, readsOn } = it;
  const fails = (at) => {
    it.gone = true;
    assert.throws(() => reads(at), /gone/);
    it.gone = false;
  };
  readsOn(0, 18 * MIB); // up to the end of a large block
  fails(18 * MIB);
  readsOn(18 * MIB, 40 * MIB, (at) => assert.ok(held() <= 32, `${held()} MiB at ${at / MIB}`));
  fails(52 * MIB);
  film.rest();
  assert.equal(held(), 0);
  fails(52 * MIB);
  reads(52 * MIB);
  assert.equal(held(), 1);
});

test('a still on a shared worker lets playback start before decoding more or uploading a picture', async () => {
  for (const when of ['before', 'during', 'cancel']) {
    const steps = [];
    const control = new AbortController();
    let resolve;
    const gate = new Promise((done) => { resolve = done; });
    let starting = when === 'before';
    const preview = Object.assign(new Preview(), {
      cursor: { bestTs: 0, queued: [], eof: false, failure: null },
      job: { step() { steps.push('read'); return STEP.DONE; } },
      dec: { async flush() {
        starting = when !== 'before';
        preview.onPicture({ timestamp: 10, close() { steps.push('close'); } });
      } },
      painter: { load() { steps.push('upload'); } },
    });
    const still = preview.decodeForCard(10, control.signal, () => starting && gate);
    await new Promise(setImmediate);
    assert.deepEqual(steps, when === 'before' ? [] : ['read']);
    if (when === 'cancel') {
      control.abort();
      await assert.rejects(still, { name: 'AbortError' });
      assert.deepEqual(steps, ['read', 'close']);
    } else {
      starting = false;
      resolve();
      await still;
      assert.deepEqual(steps, ['read', 'upload', 'close']);
    }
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

test('PrivateOutput pre-allocates, trims on close, and degrades silently if truncate throws', async (t) => {
  const prevStorage = Object.getOwnPropertyDescriptor(globalThis.navigator, 'storage');
  const [prevHandle, prevWorker] = [globalThis.FileSystemFileHandle, globalThis.Worker];
  t.after(() => {
    if (prevStorage) Object.defineProperty(globalThis.navigator, 'storage', prevStorage);
    else delete globalThis.navigator.storage;
    if (prevHandle === undefined) delete globalThis.FileSystemFileHandle; else globalThis.FileSystemFileHandle = prevHandle;
    if (prevWorker === undefined) delete globalThis.Worker; else globalThis.Worker = prevWorker;
  });
  globalThis.FileSystemFileHandle = { prototype: { createSyncAccessHandle() {} } };
  globalThis.Worker = undefined;

  for (const throwTruncate of [false, true]) {
    const truncates = [];
    let [closed, flushed, data] = [false, false, new Uint8Array(0)];
    const access = {
      truncate(sz) {
        truncates.push(sz);
        if (throwTruncate) throw new DOMException('Quota exceeded', 'QuotaExceededError');
        const next = new Uint8Array(sz);
        next.set(data.subarray(0, Math.min(data.length, sz)));
        data = next;
      },
      write(buf, { at }) {
        if (at + buf.length > data.length) { const n = new Uint8Array(at + buf.length); n.set(data); data = n; }
        data.set(buf, at);
        return buf.length;
      },
      flush() { flushed = true; },
      close() { closed = true; },
      getSize() { return data.length; },
    };
    const root = { async *keys() {}, async getFileHandle() { return { createSyncAccessHandle: async () => access, getFile: async () => new Blob([data]) }; }, async removeEntry() {} };
    Object.defineProperty(globalThis.navigator, 'storage', { configurable: true, value: { getDirectory: async () => root } });
    const out = await openOutput(null, { name: `pion-ffmpeg-export-tr-${throwTruncate}.mp4`, bucket: false }, null, 'mp4', { reserveBytes: 1000 });
    out.write(new Uint8Array([1, 2, 3, 4, 5]), 0);
    const file = await out.close();
    assert.deepEqual(truncates, throwTruncate ? [1000] : [1000, 5]);
    assert.deepEqual(new Uint8Array(await file.arrayBuffer()), new Uint8Array([1, 2, 3, 4, 5]));
    assert.equal(flushed && closed, true);
  }
});

test('AsyncPrivateOutput pipelines writes with backpressure, propagates errors/abort, and falls back if nested Worker fails', async (t) => {
  const prevStorage = Object.getOwnPropertyDescriptor(globalThis.navigator, 'storage');
  const [prevHandle, prevWorker] = [globalThis.FileSystemFileHandle, globalThis.Worker];
  t.after(() => {
    if (prevStorage) Object.defineProperty(globalThis.navigator, 'storage', prevStorage);
    else delete globalThis.navigator.storage;
    if (prevHandle === undefined) delete globalThis.FileSystemFileHandle; else globalThis.FileSystemFileHandle = prevHandle;
    if (prevWorker === undefined) delete globalThis.Worker; else globalThis.Worker = prevWorker;
  });

  let [removed, syncFallback, stored] = [[], 0, new Uint8Array(0)];
  const putBytes = (view, at) => {
    if (at + view.length > stored.length) { const n = new Uint8Array(at + view.length); n.set(stored); stored = n; }
    stored.set(view, at);
  };
  const root = {
    async *keys() {},
    async getFileHandle() {
      return {
        createSyncAccessHandle: async () => (syncFallback++, { truncate() {}, write(b, { at }) { putBytes(b, at); return b.length; }, flush() {}, close() {}, getSize() { return stored.length; } }),
        getFile: async () => new Blob([stored]),
      };
    },
    async removeEntry(name) { removed.push(name); },
  };
  globalThis.FileSystemFileHandle = { prototype: { createSyncAccessHandle() {} } };
  Object.defineProperty(globalThis.navigator, 'storage', { configurable: true, value: { getDirectory: async () => root } });

  // 1. Happy path: 3 in-flight 8 MiB chunks trigger settle(), onWritten fires on `written` before close finishes.
  const [events, replies] = [[], []];
  let terminated = 0;
  let finishClose = null;
  class Loaded { constructor() { setImmediate(() => this.onmessage?.({ data: { id: 0, ok: true } })); } } // the script is there
  globalThis.Worker = class extends Loaded {
    postMessage(m) {
      events.push(m.op);
      if (m.op === 'write') replies.push(() => { putBytes(new Uint8Array(m.buf, 0, m.len), m.at); this.onmessage?.({ data: { id: m.id, ok: true, buf: m.buf } }); });
      else if (m.op === 'close') {
        setImmediate(() => {
          events.push('flushed');
          this.onmessage?.({ data: { id: m.id, written: true } });
          finishClose = () => { events.push('closed'); this.onmessage?.({ data: { id: m.id, ok: true } }); };
        });
      } else setImmediate(() => this.onmessage?.({ data: { id: m.id, ok: true } }));
    }
    terminate() { terminated++; }
  };
  const out = await openOutput(null, { name: 'pion-ffmpeg-export-async1.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  const chunk = new Uint8Array(8 * MIB).fill(42);
  out.write(chunk, 0);
  out.write(chunk, 8 * MIB);
  assert.equal(out.settle(), null);
  out.write(chunk, 16 * MIB);
  const stalled = out.settle();
  assert.ok(stalled instanceof Promise);
  while (replies.length) replies.shift()();
  await stalled;
  const closing = out.close(() => { events.push('onWritten'); });
  await new Promise((r) => setTimeout(r, 10));
  assert.deepEqual(events, ['open', 'write', 'write', 'write', 'close', 'flushed', 'onWritten'], 'onWritten must fire after flush even if access.close() hangs');
  finishClose();
  const closedFile = await closing;
  assert.equal(syncFallback === 0 && terminated === 1 && closedFile.size === 24 * MIB, true);
  assert.deepEqual(events, ['open', 'write', 'write', 'write', 'close', 'flushed', 'onWritten', 'closed']);

  // 2. Write error mid-export (InvalidStateError with wasClosed) propagates, skips onWritten, terminates worker.
  terminated = 0;
  globalThis.Worker = class extends Loaded {
    postMessage(m) {
      setImmediate(() => this.onmessage?.({
        data: m.op === 'write'
          ? { id: m.id, error: { name: 'InvalidStateError', message: 'closed', wasClosed: true }, buf: m.buf }
          : { id: m.id, ok: true },
      }));
    }
    terminate() { terminated++; }
  };
  const outFail = await openOutput(null, { name: 'pion-ffmpeg-export-async2.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  outFail.write(new Uint8Array(8 * MIB), 0);
  let [onWrittenFail, caught] = [false, null];
  try { await outFail.close(() => { onWrittenFail = true; }); } catch (e) { caught = e; }
  assert.equal(caught?.name === 'InvalidStateError' && outFail.wasClosed(caught) && !onWrittenFail && terminated === 1, true);

  // 3. Abort waits for the worker to finish an in-flight write (>500 ms) and release the lock before terminating.
  terminated = 0;
  const abortOps = [];
  globalThis.Worker = class extends Loaded {
    postMessage(m) {
      abortOps.push(m.op);
      const answer = () => {
        if (m.op === 'abort') abortOps.push('let go');
        this.onmessage?.({ data: { id: m.id, ok: true } });
      };
      if (m.op === 'abort') setTimeout(answer, 700);
      else setImmediate(answer);
    }
    terminate() { terminated++; abortOps.push('terminated'); }
  };
  const outAbort = await openOutput(null, { name: 'pion-ffmpeg-export-async3.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  outAbort.write(new Uint8Array(1024), 0);
  await outAbort.abort();
  assert.deepEqual([terminated, abortOps, removed], [1, ['open', 'abort', 'let go', 'terminated'], ['pion-ffmpeg-export-async3.mp4']]);

  // 4. Nested Worker constructor throws -> falls back transparently to sync PrivateOutput.
  stored = new Uint8Array(0);
  globalThis.Worker = class { constructor() { throw new DOMException('Nested workers disallowed', 'SecurityError'); } };
  const outFb = await openOutput(null, { name: 'pion-ffmpeg-export-async4.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  outFb.write(new Uint8Array([7, 6, 5]), 0);
  assert.equal((await outFb.close()).size, 3);
  assert.equal(syncFallback, 1);

  // 5. Its script never comes: after ten seconds it terminates without sending `open` and falls back to sync.
  stored = new Uint8Array(0);
  terminated = 0;
  globalThis.Worker = class { postMessage() { assert.fail('must not send open before script is ready'); } terminate() { terminated++; } };
  t.mock.timers.enable({ apis: ['setTimeout'] });
  const opening = openOutput(null, { name: 'pion-ffmpeg-export-async5.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  await new Promise(setImmediate);
  t.mock.timers.tick(9_999);
  await new Promise(setImmediate);
  assert.deepEqual([terminated, syncFallback], [0, 1]);
  t.mock.timers.tick(1);
  const outLate = await opening;
  t.mock.timers.reset();
  outLate.write(new Uint8Array([7, 6, 5, 4]), 0);
  assert.equal((await outLate.close()).size, 4);
  assert.deepEqual([terminated, syncFallback], [1, 2]);

  // 6. close() never returns, as after site data was cleared: onWritten still fires so the page starts its deadline.
  globalThis.Worker = class extends Loaded {
    postMessage(m) { setImmediate(() => this.onmessage?.({ data: m.op === 'close' ? { id: m.id, written: true } : { id: m.id, ok: true, buf: m.buf } })); }
    terminate() {}
  };
  const outStuck = await openOutput(null, { name: 'pion-ffmpeg-export-async6.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  outStuck.write(new Uint8Array(1024), 0);
  await new Promise((written) => { outStuck.close(written); });

  // 7. Worker crashes via onerror mid-export: abort() does not hang waiting for a dead worker.
  terminated = 0;
  let crashWorker = null;
  globalThis.Worker = class extends Loaded {
    constructor() { super(); crashWorker = this; }
    postMessage(m) { if (m.op === 'open') setImmediate(() => this.onmessage?.({ data: { id: m.id, ok: true } })); }
    terminate() { terminated++; }
  };
  const outDead = await openOutput(null, { name: 'pion-ffmpeg-export-async7.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB });
  crashWorker.onerror?.({ message: 'worker crashed' });
  await outDead.abort();
  assert.equal(terminated, 1);

  // 8. compact mode skips the nested Worker even when reserveBytes >= 16 MiB and keeps the 4 MiB sync write buffer
  //    (whereas non-compact sync fallback buffers up to 16 MiB before flushing).
  const writeLens = [];
  const compactRoot = {
    async *keys() {},
    async getFileHandle() {
      return {
        createSyncAccessHandle: async () => ({
          truncate() {},
          write(b, { at }) { writeLens.push(b.length); putBytes(b, at); return b.length; },
          flush() {},
          close() {},
          getSize() { return stored.length; },
        }),
        getFile: async () => new Blob([stored]),
      };
    },
    async removeEntry() {},
  };
  Object.defineProperty(globalThis.navigator, 'storage', { configurable: true, value: { getDirectory: async () => compactRoot } });
  let compactWorkers = 0;
  globalThis.Worker = class extends Loaded {
    constructor() { super(); compactWorkers++; }
    postMessage(m) { setImmediate(() => this.onmessage?.({ data: { id: m.id, ok: true, buf: m.buf } })); }
    terminate() {}
  };
  stored = new Uint8Array(0);
  const oneMib = new Uint8Array(MIB).fill(9);
  const outCompact = await openOutput(null, { name: 'pion-ffmpeg-export-compact.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB, compact: true });
  for (let i = 0; i < 5; i++) outCompact.write(oneMib, i * MIB);
  assert.equal(compactWorkers, 0, 'compact mode must not spawn nested opfs-writer Worker');
  assert.deepEqual(writeLens, [4 * MIB], 'compact mode must flush at 4 MiB buffer');
  assert.equal((await outCompact.close()).size, 5 * MIB);
  assert.deepEqual(writeLens, [4 * MIB, MIB]);

  writeLens.length = 0;
  stored = new Uint8Array(0);
  globalThis.Worker = undefined;
  const outSync = await openOutput(null, { name: 'pion-ffmpeg-export-sync16.mp4', bucket: false }, null, 'mp4', { reserveBytes: 32 * MIB, compact: false });
  for (let i = 0; i < 5; i++) outSync.write(oneMib, i * MIB);
  assert.deepEqual(writeLens, [], 'non-compact sync fallback must hold 5 MiB inside its 16 MiB buffer until close');
  assert.equal((await outSync.close()).size, 5 * MIB);
  assert.deepEqual(writeLens, [5 * MIB]);
});

test('the OPFS writer itself: every byte at its place, cut to size, written before close, errors & missing bucket marker told', async (t) => {
  const prevStorage = Object.getOwnPropertyDescriptor(globalThis.navigator, 'storage');
  const prevBuckets = Object.getOwnPropertyDescriptor(globalThis.navigator, 'storageBuckets');
  const [prevHandle, prevWorker] = [globalThis.FileSystemFileHandle, globalThis.Worker];
  t.after(() => {
    if (prevStorage) Object.defineProperty(globalThis.navigator, 'storage', prevStorage);
    else delete globalThis.navigator.storage;
    if (prevBuckets) Object.defineProperty(globalThis.navigator, 'storageBuckets', prevBuckets);
    else delete globalThis.navigator.storageBuckets;
    if (prevHandle === undefined) delete globalThis.FileSystemFileHandle; else globalThis.FileSystemFileHandle = prevHandle;
    if (prevWorker === undefined) delete globalThis.Worker; else globalThis.Worker = prevWorker;
  });
  const script = readFileSync(new URL('../src/opfs-writer.js', import.meta.url), 'utf8');
  let [log, data, room, bucketHasMarker, markerChecks] = [[], new Uint8Array(0), Infinity, true, 0];
  const sized = (n) => { const next = new Uint8Array(n); next.set(data.subarray(0, n)); data = next; };
  const access = {
    truncate(n) { log.push(`truncate ${n}`); sized(n); },
    write(bytes, { at }) {
      const n = Math.min(bytes.length, Math.max(0, room - at));
      if (at + n > data.length) sized(at + n);
      data.set(bytes.subarray(0, n), at);
      return n;
    },
    flush() { log.push('flush'); },
    close() { log.push('close'); },
    getSize: () => data.length,
  };
  const root = {
    async *keys() {},
    async getFileHandle(name, opts) {
      if (name.endsWith('.lock') && !opts?.create) {
        markerChecks++;
        if (!bucketHasMarker) throw new DOMException('Marker missing.', 'NotFoundError');
        return {};
      }
      return { createSyncAccessHandle: async () => access, getFile: async () => new Blob([data]) };
    },
    async removeEntry() { log.push('removed'); },
  };
  Object.defineProperty(globalThis.navigator, 'storage', { configurable: true, value: { getDirectory: async () => root } });
  Object.defineProperty(globalThis.navigator, 'storageBuckets', {
    configurable: true,
    value: {
      open: async () => ({
        getDirectory: async () => ({
          ...root,
          async getFileHandle(name, opts) {
            if (name.endsWith('.lock') && !opts?.create) {
              markerChecks++;
              // First check is in PrivateOutput.open (passes); second check is inside opfs-writer.js (loses marker).
              if (markerChecks >= 2 && !bucketHasMarker) throw new DOMException('Bucket cleared.', 'NotFoundError');
              return {};
            }
            return root.getFileHandle(name, opts);
          },
        }),
      }),
    },
  });
  globalThis.FileSystemFileHandle = { prototype: { createSyncAccessHandle() {} } };
  // Run the real opfs-writer.js script in-process with structuredClone transfer semantics.
  globalThis.Worker = class {
    constructor() {
      const self = {
        postMessage: (msg, move) => {
          if (msg.written) log.push('written');
          const copy = structuredClone(msg, { transfer: move ?? [] });
          setImmediate(() => this.onmessage?.({ data: copy }));
        },
      };
      new Function('self', script)(self);
      this.postMessage = (msg, move) => {
        const copy = structuredClone(msg, { transfer: move ?? [] });
        setImmediate(() => self.onmessage({ data: copy }));
      };
    }
    terminate() { log.push('terminated'); }
  };
  const open = (bucket = false) => openOutput(null, { name: 'pion-ffmpeg-export-writer.mp4', bucket }, null, 'mp4', { reserveBytes: 48 * MIB });
  const film = new Uint8Array(33 * MIB + 77);
  for (let i = 0; i < film.length; i += 4093) film[i] = i % 251 + 1;
  const put = async (out) => {
    for (let at = 0; at < film.length; at += 3 * MIB) { out.write(film.subarray(at, at + 3 * MIB), at); await out.settle(); }
    out.write(film.subarray(0, 900), 0); // the head of an MP4 comes last
  };
  const out = await open();
  await put(out);
  const file = await out.close(() => log.push('onWritten'));
  assert.deepEqual(log, ['truncate 50331648', `truncate ${film.length}`, 'flush', 'written', 'close', 'onWritten', 'terminated']);
  assert.ok(Buffer.from(await file.arrayBuffer()).equals(film));

  // A disk that is full in the midst of it: the export hears of it, and nothing is left.
  [log, data, room] = [[], new Uint8Array(0), 20 * MIB];
  const full = await open();
  await assert.rejects(async () => { await put(full); await full.close(() => log.push('onWritten')); }, { name: 'QuotaExceededError' });
  await full.abort();
  assert.deepEqual(log, ['truncate 50331648', 'terminated', 'removed']);

  // A bucket cleared between PrivateOutput.open and opfs-writer.js open fails as storage loss without falling back.
  [log, data, room, bucketHasMarker, markerChecks] = [[], new Uint8Array(0), Infinity, false, 0];
  await assert.rejects(() => open(true), (err) => err?.outside === 'storage');
  assert.equal(markerChecks, 2);
});

// A page with a clock that the test moves.
function playing(options = {}) {
  const gains = [];
  const context = {
    currentTime: 0, state: 'running', destination: {},
    async resume() {
      this.state = 'running';
    },
    async suspend() {
      this.state = 'suspended';
    },
    createBuffer: (_, length, rate) => ({ duration: length / rate, copyToChannel() {} }),
    createGain() {
      const events = [];
      const node = {
        connected: false,
        events,
        gain: {
          value: 1,
          cancelScheduledValues(t) {
            events.push(['cancel', t]);
          },
          cancelAndHoldAtTime(t) {
            events.push(['hold', t]);
          },
          setValueAtTime(v, t) {
            this.value = v;
            events.push(['set', v, t]);
          },
          linearRampToValueAtTime(v, t) {
            this.value = v;
            events.push(['ramp', v, t]);
          },
        },
        connect() {
          this.connected = true;
        },
        disconnect() {
          this.connected = false;
        },
      };
      gains.push(node);
      return node;
    },
  };
  const started = [];
  const stopped = [];
  const asked = [];
  globalThis.requestAnimationFrame = (f) => asked.push(f);
  globalThis.cancelAnimationFrame = () => {};
  globalThis.AudioBufferSourceNode = class {
    constructor(_, { buffer }) {
      this.buffer = buffer;
    }
    connect(target) {
      this.target = target;
    }
    stop(when) {
      stopped.push(when);
    }
    start(when, offset) {
      started.push({ when, offset });
    }
  };
  const makes = [];
  const shown = [];
  const playback = new Playback({
    context, fromUs: 0, align: (us) => Math.floor(us / 40000) * 40000, lengthUs: S, hasSound: () => true, tellPlayhead() {}, onPicture: (_, us) => shown.push(us),
    make: (how) => new Promise((resolve, reject) => makes.push({ ...how, resolve, reject })), ...options,
  });
  const soon = () => new Promise((resolve) => setTimeout(resolve));
  const give = (fromS, untilS, more) => makes.at(-1).onProgress({
    sound: [new Float32Array(Math.round((untilS - fromS) * 48000))], picturesUntilUs: untilS * S, soundUntilUs: untilS * S, ...more,
  });
  return { context, gains, started, stopped, asked, makes, shown, playback, give, soon };
}

test('playback retries decoding once per file and drawing once for the whole edit', async () => {
  const { makes, playback, soon } = playing();
  const fail = (file, outside = 'decode') => makes.at(-1).reject(Object.assign(new Error('failed'), { outside, file }));
  fail(0);
  await soon();
  fail(3, 'draw');
  await soon();
  fail(3);
  await soon();
  assert.deepEqual(makes.map((one) => one.without), [[], [0], [0, 'draw'], [0, 'draw', 3]]);
  fail(0);
  await assert.rejects(playback.done, /failed/);
  assert.equal(makes.length, 4);
});

test('sound on the first sample starts whole, sound one sample late skips just that sample', async () => {
  const { context, started, playback, give, soon } = playing();
  context.currentTime = 10240 / 48000;
  context.baseLatency = 1024 / 48000;
  give(0, 0.5);
  await soon();
  assert.deepEqual(started[0], { when: (10240 + 1536) / 48000, offset: 0 });
  context.currentTime = started[0].when + 0.5 + 1 / 48000;
  give(0.5, 1);
  assert.equal(started[1].when, context.currentTime);
  assert.ok(Math.abs(started[1].offset * 48000 - 1) < 1e-9);
  playback.stop();
});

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
  assert.deepEqual([playback.state, Math.round(playback.positionUs / 1e4)], ['playing', 47]);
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

test('a picture is not shown again, nor one before it, when FFmpeg goes on in the place of the browser', async () => {
  for (const outside of ['decode', 'draw']) {
    const { context, makes, shown, playback, give, soon } = playing();
    let closed = 0;
    const picture = { close: () => closed++ };
    const pictures = (...numbers) => numbers.forEach((n) => makes.at(-1).onProgress({ picture, atUs: n * 40000, picturesUntilUs: 0.4 * S, soundUntilUs: 0.4 * S }));
    give(0, 0.4, { picture, atUs: 0 });
    await soon();
    pictures(1, 2);
    context.currentTime = 0.12; // in the middle of the third
    playback.tick();
    assert.deepEqual(shown, [0, 80000]);
    context.currentTime = 0.095; // as if it had been shown a little early
    makes[0].reject(Object.assign(new Error('it died'), { outside }));
    await soon();
    assert.deepEqual([makes.length, makes[1].fromUs, makes[1].without], [2, 40000, [outside]]);
    closed = 0;
    give(0.04, 0.4);
    pictures(1, 2, 3);
    await soon();
    for (const at of [0.075, 0.1, 0.13, 0.17]) {
      context.currentTime = at + 0.07;
      playback.tick();
    }
    assert.deepEqual(shown, outside === 'draw' ? [0, 80000, 80000, 120000] : [0, 80000, 120000]);
    assert.equal(closed, outside === 'draw' ? 1 : 2);
    playback.stop();
  }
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
  const { context, makes, playback, soon } = playing({ hasSound: () => false });
  makes[0].onProgress({ picture: { close() {} }, atUs: 0, picturesUntilUs: 0.4 * S, soundUntilUs: Infinity });
  await soon();
  assert.equal(playback.state, 'playing');
  context.currentTime = 0.6;
  playback.tick();
  assert.deepEqual([playback.state, playback.positionUs], ['waiting', 0.4 * S]);
  playback.stop();
});

test('what is missing is played even where the page was busy until after the end', async (t) => {
  let ms = 5000;
  t.mock.method(performance, 'now', () => ms);
  for (const isHeard of [false, true]) {
    const { context, makes, shown, playback, soon } = playing({ hasSound: () => isHeard });
    const give = (atUs, fromS, untilS) => makes[0].onProgress({
      picture: { close() {} }, atUs, picturesUntilUs: untilS * S, ...(isHeard ? { sound: [new Float32Array(Math.round((untilS - fromS) * 48000))], soundUntilUs: untilS * S } : { soundUntilUs: Infinity }),
    });
    give(0, 0, 0.4);
    await soon();
    assert.equal(playback.state, 'playing');
    context.currentTime = 1.3;
    playback.tick();
    ms += 2001;
    playback.tick();
    assert.deepEqual([playback.state, Math.round(playback.positionUs / 1000)], ['waiting', 400]);
    give(0.9 * S, 0.4, 1);
    makes[0].resolve();
    await soon();
    assert.equal(playback.state, 'playing');
    context.currentTime += 1;
    playback.tick();
    assert.deepEqual([playback.state, shown], ['ended', [0, 0.9 * S]]);
  }
});

test('a picture is left out once the next one is late too, and never all of them', () => {
  const closed = [];
  const picture = (us) => ({ timestamp: us, close: () => closed.push(us) });
  const made = { pictures: { untilUs: 0 }, sound: { untilUs: 3 * S }, soundUntil: () => 3 * S };
  const playhead = { us: 0, moving: false };
  const pace = new Pace({ job: null, parts: [{ startUs: S, endUs: 5 * S, untilUs: 5 * S - 1000, speed: 2 }], fromUs: 0, playhead, made, hasRoom: () => true, lacksPictures: () => false, isOutside: true });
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
  // Of a part that ends, the last picture is not given up for one behind the end, nor for one that its file has just before that.
  playhead.us = 3 * S;
  for (const us of [5 * S, 5 * S - 333]) assert.equal(pace.pick([picture(4.96 * S), picture(us), picture(5.04 * S)], 'one', 0).timestamp, 4.96 * S);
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

test('one that only waits to take over gives no picture up, however little sound it has in hand', () => {
  for (const waits of [true, false]) {
    const asked = [];
    const job = { hurry: (_, { lostUs, skip }) => (asked.push([lostUs, skip]), 0) };
    const made = { pictures: { untilUs: 0 }, sound: { untilUs: 0.05 * S }, soundUntil: () => 0.05 * S };
    const pace = new Pace({ job, parts: [{ startUs: 0, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead: { us: 0, moving: true, waits }, made, hasRoom: () => true, lacksPictures: () => false, isOutside: false });
    pace.beforeStep();
    assert.deepEqual(asked, [waits ? [null, false] : [0, true]], 'FFmpeg goes on with a key picture that is near only where the clock runs');
    const pictures = [0, 0.04, 0.08].map((s) => ({ timestamp: s * S, close() {} }));
    pace.leaveOut(pictures, 'one');
    assert.deepEqual(pictures.map((p) => p.timestamp / S), waits ? [0, 0.04, 0.08] : [0.08]);
  }
});

test('while there is little sound it is read on for alone, but the decoder of the browser first gets enough to do', () => {
  for (const [inHandS, needsIt, isOutside, waiting, wanted] of [
    [0.3, false, true, 11, false], [0.3, false, true, 12, true], [0.3, false, false, 0, true], // FFmpeg decodes with the step itself
    [0.45, false, true, 12, false], [0.45, true, true, 0, true], // pictures are far enough ahead
  ]) {
    const made = { pictures: { untilUs: 0 }, soundUntil: () => inHandS * S };
    const pace = new Pace({ job: null, parts: [{ startUs: 0, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead: { us: 0, moving: false }, made, hasRoom: () => true, lacksPictures: () => false, needsOnlySound: () => needsIt, isOutside });
    assert.equal(pace.forSound(waiting), wanted, `${inHandS} s of sound in hand, ${waiting} pictures with the decoder`);
  }
});

test('on a phone the browser gets at most four pictures for playback and three for an export', () => {
  const playhead = { us: 0, moving: false };
  const made = { pictures: { untilUs: 0 }, soundUntil: () => 0.1 * S };
  const pace = new Pace({ parts: [{ startUs: 0, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead, made, needsOnlySound: () => false, isOutside: true });
  for (const [compact, watch, save] of [[true, 4, 3], [false, 12, 12]]) {
    const pump = new Pump(null, null, { compact, pace });
    assert.equal(pump.enough, watch);
    assert.equal(new Pump(null, null, { compact }).enough, save);
    assert.equal(pace.forSound(watch - 1, pump.enough), false);
    assert.equal(pace.forSound(watch, pump.enough), true);
  }
});

test('sound is read ahead even when FFmpeg owes the screen a picture', (t) => {
  t.mock.method(performance, 'now', () => 5000);
  const playhead = { us: 4.725 * S, moving: true };
  const made = { soundUntil: () => 4.928 * S };
  // A part lasts 5 s. The last 72 ms of sound have not reached the player. Waiting for a picture here can use up the 203 ms left.
  const pace = new Pace({ parts: [{ startUs: 0, endUs: 5 * S, speed: 1 }], fromUs: 0, playhead, made, needsOnlySound: () => false, isOutside: false });
  assert.equal(pace.forSound(0), true);
  playhead.us = 4.4 * S;
  assert.equal(pace.forSound(0), false);
});

test('reading on for sound still finds key pictures for a slow browser decoder, up to half a second ahead', (t) => {
  let ms = 4000;
  t.mock.method(performance, 'now', () => ms);
  const playhead = { us: 1.5 * S, moving: true };
  const made = { pictures: { untilUs: 0 }, soundUntil: () => playhead.us + 0.1 * S };
  const pace = new Pace({ job: null, parts: [{ startUs: 0, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead, made,
    hasRoom: () => true, lacksPictures: () => false, needsOnlySound: () => false, isOutside: true });
  for (let i = 0; i <= 32; i++) pace.read({ ptsUs: i * 40000, clean: i === 0 }, true);
  pace.decoded({ timestamp: 0.8 * S }); // 12 packets in hand, but even the latest is already late
  assert.equal(pace.forSound(12), false);
  assert.equal(pace.forSound(4, 4), true); // even when late, keep the smaller queue on a phone
  for (let i = 33; i < 50; i++) pace.read({ ptsUs: i * 40000, clean: false }, true);
  assert.equal(pace.forSound(29), false);
  pace.read({ ptsUs: 2 * S, clean: true }, true);
  assert.equal(pace.forSound(30), true);
  playhead.us += 0.2 * S;
  assert.equal(pace.forSound(30), false);
  ms += 2001; // no more work for a decoder that is stuck
  assert.equal(pace.forSound(30), true);
});

test('a picture that takes long once is not taken for what all take', () => {
  const asked = [];
  const job = { hurry: (_, { lostUs, nearUs, costUs }) => (asked.push([lostUs, costUs]), assert.equal(nearUs - lostUs, 0.5 * S), 0) };
  const made = { pictures: { untilUs: 0 }, soundUntil: () => S };
  const pace = new Pace({ job, parts: [{ startUs: 0, endUs: 9 * S, speed: 1 }], fromUs: 0, playhead: { us: 0, moving: true, waits: false }, made, hasRoom: () => true, lacksPictures: () => false, isOutside: false });
  for (const ms of [5, 5, 700, 5, 60, 60, 60, 900, 900, 900]) {
    pace.stepMs = ms;
    pace.gave();
    pace.beforeStep();
  }
  // Twice what one takes is how long it is until it can be seen, 0.4 s at most.
  assert.deepEqual(asked.map(([lostUs, costUs]) => [lostUs / 1000, costUs / 1000]), [[10, 5], [10, 5], [10, 5], [10, 5], [10, 5], [120, 60], [120, 60], [120, 60], [120, 60], [400, 400]]);
});

test('one that is to be taken over and has everything in hand plays on to its end', async () => {
  const { context, makes, playback, give, soon } = playing({ lengthUs: 4 * S });
  give(0, 4);
  makes[0].resolve();
  await soon();
  playback.yieldMaker();
  context.currentTime = playback.origin + 2; // the new one takes longer than the second that others have
  playback.tick();
  assert.deepEqual([playback.state, Math.round(playback.positionUs / 1e4)], ['playing', 200]);
  playback.stop();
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

test('playback fades in at origin without shifting A/V clock, leaves continuous chunks untouched, pins positionUs on pause, and suspends after drop while paused', async () => {
  const { context, gains, started, stopped, shown, playback, give, soon } = playing({ fromUs: 0.4 * S, lengthUs: 2 * S });
  // Start playing from 0.4 s (simulating a seek): two chained GainNodes (rise -> fall), fade-in begins at origin (+lead).
  give(0.4, 0.7, { picture: { close() {} }, atUs: 0.4 * S });
  await soon();
  assert.equal(playback.state, 'playing');
  assert.equal(gains.length, 2); // rise + fall
  const [rise0, fall0] = gains;
  const origin = playback.origin;
  assert.equal(started[0].when, origin);
  assert.equal(shown[0], 0.4 * S);
  const rampIn = rise0.events.find(([op]) => op === 'ramp');
  assert.ok(rampIn, 'expected fade-in ramp');
  assert.equal(rampIn[1], 1);
  assert.ok(Math.abs((rampIn[2] - origin) - 0.008) < 1e-6, `fade-in duration ${rampIn[2] - origin}`);
  // A/V offset at t = origin + 0.12 s is exact (0.4 + 0.12 = 0.52 s).
  context.currentTime = origin + 0.12;
  playback.tick();
  assert.ok(Math.abs(playback.positionUs - 0.52 * S) < 10, `positionUs ${playback.positionUs}`);

  // Continuous chunk arrival: NO new gain automation events at chunk boundaries.
  const eventsBeforeChunks = rise0.events.length + fall0.events.length;
  give(0.7, 1.0);
  give(1.0, 1.3);
  assert.equal(rise0.events.length + fall0.events.length, eventsBeforeChunks, 'continuous chunks must not trigger fades');

  // Pause: schedules fall ramp at tPause + lead, pins positionUs, and waits for currentTime >= end + tail before suspending.
  const tPause = origin + 0.2;
  context.currentTime = tPause;
  playback.pause();
  const posAtPause = playback.positionUs;
  assert.equal(playback.state, 'paused');
  assert.equal(context.state, 'running', 'context waits for currentTime >= end + tail before suspending');
  const pauseSet = fall0.events.at(-2);
  const rampPause = fall0.events.at(-1);
  assert.ok(Math.abs(pauseSet[2] - (tPause + 0.03)) < 1e-6, `pauseSet at ${pauseSet[2]}`);
  assert.equal(pauseSet[1], 1);
  assert.equal(rampPause[0], 'ramp');
  assert.equal(rampPause[1], 0);
  assert.ok(Math.abs((rampPause[2] - (tPause + 0.03)) - 0.008) < 1e-6);
  // While audio clock advances mid-fade, positionUs stays pinned and context stays running.
  context.currentTime = tPause + 0.034;
  await new Promise((r) => setTimeout(r, 12));
  assert.equal(playback.positionUs, posAtPause, 'positionUs must not drift during pause fade-out');
  assert.equal(context.state, 'running', 'must not suspend before currentTime reaches fade end');
  // Right after fade end, context stays running so the output buffer flushes the ramp to the speaker.
  context.currentTime = tPause + 0.04;
  await new Promise((r) => setTimeout(r, 12));
  assert.equal(context.state, 'running', 'must not suspend before speaker-flush tail completes');
  // Once audio clock passes fade end + tail, context suspends cleanly and positionUs is still pinned.
  context.currentTime = tPause + 0.28;
  await new Promise((r) => setTimeout(r, 12));
  assert.equal(context.state, 'suspended');
  assert.equal(playback.positionUs, posAtPause);

  // Resume: creates fresh rise + fall GainNodes, floors positionUs at sinceUs during the 30 ms lead window,
  // and fades in at tResume + lead.
  const tResume = tPause + 0.5;
  context.currentTime = tResume;
  playback.resume();
  await soon();
  assert.equal(playback.state, 'playing');
  assert.ok(Math.abs(playback.positionUs - posAtPause) < 50, `positionUs=${playback.positionUs} vs ${posAtPause}`);
  assert.equal(gains.length, 4);
  const [rise1, fall1] = gains.slice(2);
  const resumeSet = rise1.events.at(-2);
  const rampResume = rise1.events.at(-1);
  assert.ok(Math.abs(resumeSet[2] - (tResume + 0.03)) < 1e-6);
  assert.equal(resumeSet[1], 0);
  assert.equal(rampResume[0], 'ramp');
  assert.equal(rampResume[1], 1);
  assert.ok(Math.abs((rampResume[2] - (tResume + 0.03)) - 0.008) < 1e-6);

  // Stop / switch: fades out at tStop + lead and schedules source.stop(tStop + lead + 0.008),
  // and a new Playback started immediately on the same AudioContext is NOT suspended by the old timer.
  const stoppedBefore = stopped.length;
  const tStop = tResume + 0.1;
  context.currentTime = tStop;
  playback.stop();
  const stopTimes = stopped.slice(stoppedBefore);
  assert.ok(stopTimes.length >= 2, `expected re-queued sources stopped, got ${stopTimes.length}`);
  for (const when of stopTimes) assert.ok(Math.abs((when - (tStop + 0.03)) - 0.008) < 1e-6, `stop at ${when}`);
  const next = new Playback({
    context, fromUs: 0.8 * S, align: (us) => us, lengthUs: 2 * S, hasSound: () => true, tellPlayhead() {},
    make: () => new Promise(() => {}),
  });
  context.currentTime = tStop + 0.28;
  await new Promise((r) => setTimeout(r, 16));
  assert.equal(context.state, 'running', 'old fade-out timer must not suspend new Playback context');
  assert.equal(fall1.connected, false, 'old fall GainNode disconnected after fade-out');
  next.stop();

  // Pause followed immediately by a decode fallback (`drop()` inside the fade window): context MUST still suspend.
  const fb = playing({ lengthUs: 2 * S });
  fb.give(0, 0.5);
  await fb.soon();
  fb.context.currentTime = fb.playback.origin + 0.1;
  fb.playback.pause();
  assert.equal(fb.context.state, 'running');
  fb.makes[0].reject(Object.assign(new Error('decode'), { outside: 'decode' }));
  await fb.soon();
  fb.context.currentTime += 0.28;
  await new Promise((r) => setTimeout(r, 16));
  assert.equal(fb.context.state, 'suspended', 'drop() during pause fade-out must preserve pending suspend');
  fb.playback.stop();

  // While paused, late pictures arriving after the audio clock advances must NOT be shown past the paused position.
  const ps = playing({ lengthUs: 2 * S });
  ps.give(0, 0.8, { picture: { close() {} }, atUs: 0.45 * S });
  await ps.soon();
  ps.context.currentTime = ps.playback.origin + 0.49;
  ps.playback.pause();
  const pausedAt = ps.playback.positionUs;
  ps.context.currentTime += 0.3;
  ps.give(0.8, 1.2, { picture: { close() {} }, atUs: 0.6 * S });
  assert.ok(ps.shown.at(-1) <= pausedAt, `picture advanced past pause: shown ${ps.shown.at(-1)} > pausedAt ${pausedAt}`);
  ps.playback.stop();

  // Calling resume() while already playing must NOT reset state to 'waiting'.
  const rp = playing({ lengthUs: 2 * S });
  rp.give(0, 0.8, { picture: { close() {} }, atUs: 0 });
  await rp.soon();
  assert.equal(rp.playback.state, 'playing');
  rp.playback.resume();
  assert.equal(rp.playback.state, 'playing', 'resume() while playing must keep state playing');
  rp.playback.stop();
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
  // One with which a part begins says at once where the last of the part before ends: where a screen was recorded, the next one can be seconds away.
  t = timeline([{ startUs: 0, endUs: 0.4 * S }, { startUs: 5 * S, endUs: 9 * S }]);
  t.push(picture(0));
  t.endPart();
  t.push(picture(5000));
  assert.deepEqual(taken(t), [[0, 0, 10, 0]]);
  // And so does one a little behind the cut, where most of the picture that the cut falls into lies ahead of it. But not one that only leads up to the part.
  for (const ms of [5000, 5012]) {
    const { edit } = t;
    t = new Timeline({ parts: [edit.parts[0], { ...edit.parts[1], fromUs: 5.019 * S }], edit, size, fromNumber: 0 });
    t.push(picture(0));
    t.endPart();
    t.push(picture(4960));
    assert.deepEqual(taken(t), []);
    t.push(picture(ms));
    assert.deepEqual(taken(t), [[0, 0, 10, 0]], `${ms}`);
    t.push(picture(5018));
    t.push(picture(5040));
    assert.deepEqual(taken(t), [[5018, 10, 11, 1]], `${ms}`);
  }
  // In the file one stays until the next that is there, also where that is not of the part; and the first of all does so from the start on.
  for (const [ms, fromUs] of [[120, 0], [240, 0], [0, 0]]) {
    t = timeline([{ startUs: 0, endUs: 0.2 * S }]);
    t.push({ ...picture(ms), duration: 40_000 });
    t.end((us) => {
      assert.equal(us, ms * 1000);
      return 2 * S;
    });
    assert.deepEqual(t.take().times, { fromUs, untilUs: 2 * S }, `${ms}`);
  }
  // One that fades comes again for each frame, but for those that are over; and nothing is left open.
  t = timeline([{ startUs: 0, endUs: 0.4 * S }], { fadeInUs: 0.16 * S });
  t.push(picture(0));
  t.push(picture(320));
  const lights = [t.take(), t.take(2), t.take(2), t.take(2)].map(({ number, until, light, isNew }) => [number, until, Math.round(light * 100), isNew]);
  assert.deepEqual(lights, [[0, 1, 0, true], [2, 3, 50, false], [3, 4, 75, false], [4, 8, 100, false]]);
  closed.length = 0;
  t.close();
  assert.deepEqual(closed, [0, 320]);
  // And so does one in frames that are made of two pictures.
  const all = complete({ parts: [{ startUs: 0, endUs: 0.4 * S }] }, S);
  t = new Timeline({ parts: all.parts, edit: all, size, fromNumber: 0, isJoined: (number) => number >= 3 && number < 5 });
  for (const ms of [0, 40, 320]) t.push(picture(ms));
  assert.equal(t.isFull, true);
  t.end();
  assert.deepEqual(taken(t), [[0, 0, 1, 0], [40, 1, 3, 0], [40, 3, 4, 0], [40, 4, 5, 0], [40, 5, 8, 0], [320, 8, 10, 0]]);
});

test('of the pictures given up before a part none is shown in the place of another, and one that is still due stays', async () => {
  const closed = [];
  const picture = (ms) => ({ timestamp: ms * 1000, duration: 40_000, close: () => closed.push(ms) });
  const size = { fpsNum: 25, fpsDen: 1 };
  const all = complete({ parts: [{ startUs: 6 * S, endUs: 7 * S, speed: 4 }, { startUs: 3.96 * S, endUs: 6 * S, speed: 4 }] }, 10 * S);
  const taken = (t) => {
    const out = [];
    for (let next; (next = t.take()) !== null; ) out.push([next.picture.timestamp / 1000, next.number, next.until, next.part]);
    return out;
  };
  // The part begins at 3960. The decoder gave the picture of 3360, and went on with that of 4000.
  const shown = (leadMs, nextMs = 4000) => {
    const t = new Timeline({ parts: all.parts, edit: all, size, fromNumber: 0 });
    t.push(picture(6000));
    t.push(picture(6960));
    t.endPart();
    t.push(picture(3360));
    t.dropBefore(leadMs * 1000);
    t.push(picture(nextMs));
    t.end();
    return taken(t);
  };
  // The file has one of 3920, so that of 3360 was cut out: that of 4000, which is the part's own, stands in for the one of 3920.
  assert.deepEqual(shown(3920), [[6000, 0, 6, 0], [4000, 6, 19, 1]]);
  assert.deepEqual(closed.splice(0), [3360, 6960, 6000, 4000]); // each once
  // One behind the end of the part was cut out as well: the last picture of the part before stays.
  assert.deepEqual(shown(3920, 6040), [[6000, 0, 6, 0], [6960, 6, 19, 0]]);
  assert.deepEqual(closed.splice(0), [3360, 6040, 6000, 6960]);
  // It has none in between, as where a screen was recorded: that of 3360 is on screen at 3960.
  assert.deepEqual(shown(3360), [[6000, 0, 6, 0], [3360, 6, 7, 1], [4000, 7, 19, 1]]);

  // The same with a decoder that is late, or is given up at the end of the part. `early`: another file, which was read ahead of its part.
  const one = complete({ parts: [{ startUs: 3.96 * S, endUs: 5 * S, speed: 4 }] }, 10 * S);
  const played = async (mode, times, early) => {
    const made = { pictures: { untilUs: 0 }, sound: { untilUs: 0 }, soundUntil: () => 0 };
    const timeline = new Timeline({ parts: one.parts, edit: one, size, fromNumber: 0 });
    const parts = one.parts.map((part) => ({ ...part, input: 0 }));
    const pace = new Pace({ job: null, parts, fromUs: 0, playhead: { us: 2 * S, moving: true }, made, hasRoom: () => true, lacksPictures: () => false, needsOnlySound: () => false, isOutside: true });
    const packets = times.map((ms) => ({ ptsUs: ms * 1000, durationUs: 40_000, key: ms === 3360 || ms === 4000, clean: ms === 4000, data: new Uint8Array(4) }));
    const job = { step: () => (packets.length > 0 ? STEP.PACKET : STEP.DONE), packet: () => packets.shift(), after: () => 5 * S, pushEnd() {}, pass() {}, isFull: false };
    const pump = new Pump(null, job, { inputs: [{ decoder: {} }], fps: 25, move: async () => true, pace, timeline, parts });
    let restarts = 0;
    const dec = { // which gives the first picture at once, and keeps the others to itself
      waiting: 0,
      decode({ ptsUs }) {
        if (ptsUs === 3.36 * S) pump.pictures.push(picture(3360));
        dec.waiting++;
        return true;
      },
      restart() {
        restarts++;
        dec.waiting = 0;
      },
      flush: () => new Promise((resolve) => setTimeout(resolve, 20)),
      close() {},
    };
    pump.decs.set(0, dec);
    if (early) {
      pump.early = { read: packets.map(({ ptsUs }) => ptsUs), pictures: [picture(3360)], leave() {}, close() {} };
      dec.waiting = packets.length - 1;
    }
    pump.enterPart();
    await pump.run();
    assert.ok(restarts >= 1, `${mode}: went on without it`);
    const out = taken(timeline).map(([ms]) => ms);
    pump.close();
    return out;
  };
  for (const early of [false, true]) {
    assert.deepEqual(await played('lost', [3360, 3920], early), [], `given up at the end, ${early}`);
    assert.deepEqual(await played('lost', [3360, 4000], early), [3360], `still due at the end, ${early}`);
  }
  assert.deepEqual(await played('behind', [3360, 3920, 4000]), [], 'late');
  assert.deepEqual(await played('behind', [3360, 4000]), [3360], 'late, and still due');
});

const JOINED = { fpsNum: 25, fpsDen: 1, width: 320, height: 180 };
/** Two parts that meet at frame 30, the second with `enter` and whatever else is given. */
const meeting = (enter, second = {}, first = {}) => complete({ parts: [{ startUs: 0, endUs: 1.2 * S, ...first }, { startUs: 0.4 * S, endUs: 1.6 * S, enter, ...second }] }, 9 * S);
const DISSOLVE = { kind: 'dissolve', lengthUs: 0.4 * S };

test('a transition that cannot be is refused, and neither part fades there', () => {
  for (const enter of [{}, { kind: 'dissolve' }, { kind: 'none', lengthUs: S }, { ...DISSOLVE, lengthUs: 99_999 }, { ...DISSOLVE, lengthUs: 3_000_001 }, { ...DISSOLVE, lengthUs: '1' }, { kind: 'push', lengthUs: S, from: 'up' },
    { ...DISSOLVE, from: null }, { ...DISSOLVE, ease: 'in' }, false, 0, '', true, 'dissolve', [DISSOLVE]]) {
    assert.throws(() => meeting(enter), { name: 'RangeError', message: 'edit.parts[1].enter is not possible' }, JSON.stringify(enter));
  }
  assert.throws(() => complete({ parts: [{ startUs: 0, endUs: S, enter: DISSOLVE }] }, S), { name: 'RangeError', message: 'edit.parts[0].enter is not possible' });
  const fades = (edit) => edit.parts.map(({ fadeInUs, fadeOutUs }) => [fadeInUs, fadeOutUs]);
  const both = { fadeInUs: 1000, fadeOutUs: 2000 };
  assert.deepEqual(fades(meeting(DISSOLVE, both, both)), [[1000, 0], [0, 2000]]);
  assert.deepEqual(fades(meeting(null, both, both)), [[1000, 2000], [1000, 2000]]);
  assert.equal(meeting({ kind: 'wipe', lengthUs: S }).parts[1].enter.from, 'right');
  assert.equal(meeting({ ...DISSOLVE, from: undefined }).parts[1].enter.from, 'right');
  assert.equal(meeting(undefined).parts[1].enter, null);
});

test('a transition lies around its cut and takes at most half of a part', () => {
  const places = (edit, size = JOINED) => entersOf(edit, size).map(({ index, first, end }) => [index, first, end]);
  assert.deepEqual(places(meeting(DISSOLVE)), [[1, 25, 35]]);
  assert.deepEqual(places(meeting(null)), []);
  assert.deepEqual(places(meeting({ ...DISSOLVE, lengthUs: 3 * S })), [[1, 15, 45]]);
  assert.deepEqual(places(meeting({ ...DISSOLVE, lengthUs: 0.1 * S }), { fpsNum: 5, fpsDen: 1 }), [[1, 5, 7]]); // never less than two
  // The speed counts: at double speed there are 15 frames, of which it takes 7.
  assert.deepEqual(places(meeting({ ...DISSOLVE, lengthUs: 3 * S }, { speed: 2 })), [[1, 23, 37]]);
  const part = (frames, enter = DISSOLVE) => ({ startUs: 0, endUs: frames * 40_000, enter });
  const row = (...parts) => places(complete({ parts }, 9 * S));
  assert.deepEqual(row(part(30, null), part(5), part(6), part(30)), [[1, 28, 32], [2, 33, 37], [3, 38, 44]]);
  assert.deepEqual(row(part(30, null), part(1), part(30)), []);
  // Of an edit as the page has it, with nothing filled in.
  assert.deepEqual(entersOf({ parts: [{ startUs: 0, endUs: S }, { startUs: 0, endUs: S, enter: { kind: 'push', lengthUs: 0.4 * S } }] }, JOINED), [{ index: 1, first: 20, end: 30, kind: 'push', from: 'right' }]);
  assert.deepEqual(entersOf({}, JOINED), []);
});

test('each frame of a transition is one step on', () => {
  const steps = (kind, from, what) => Array.from({ length: 10 }, (_, k) => joinOf({ first: 25, end: 35, kind, from }, 25 + k, JOINED, 0.5)[what]);
  assert.deepEqual(steps('dissolve', 'right', 'share'), [23, 47, 70, 93, 116, 140, 163, 186, 209, 233]);
  assert.deepEqual(steps('black', 'right', 'share'), [51, 102, 154, 205, 256, 256, 205, 154, 102, 51]);
  assert.deepEqual(steps('white', 'right', 'colour'), Array(10).fill(0.5));
  assert.deepEqual(steps('black', 'right', 'colour'), Array(10).fill(0));
  assert.deepEqual(steps('push', 'left', 'edge'), [8, 28, 58, 96, 138, 182, 224, 262, 292, 312]);
  assert.deepEqual(steps('wipe', 'top', 'edge'), [4, 16, 32, 54, 78, 102, 126, 148, 164, 176]);
  assert.deepEqual(steps('dissolve', 'right', 'isLater'), [false, false, false, false, false, true, true, true, true, true]);
});

test('beside a transition stays the picture with which its parts begin and end', () => {
  // Pictures of 40 ms: the one that is there, and the frames that it is for.
  const beside = (edit, from, pictureUs = 40_000) => besideOf(edit, JOINED, from).map(({ first, end, part }) => {
    assert.deepEqual([part.endUs - part.startUs, part.untilUs - part.startUs, part.speed, part.fromUs - part.startUs], [(end - first) * 40_000, 1, 1, 0]);
    return [first, end, Math.floor(part.startUs / pictureUs)];
  });
  assert.deepEqual(beside(meeting(DISSOLVE)), [[25, 30, 10], [30, 35, 29]]);
  assert.deepEqual(beside(meeting(DISSOLVE), 27), [[27, 30, 10], [30, 35, 29]]);
  assert.deepEqual(beside(meeting(DISSOLVE), 32), [[32, 35, 29]]);
  assert.deepEqual(beside(meeting(DISSOLVE), 35), []);
  for (const kind of ['black', 'white']) assert.deepEqual(beside(meeting({ kind, lengthUs: 0.4 * S })), []);
  // At other speeds it is the last of those that the first frame has, and that of the last one.
  assert.deepEqual(beside(meeting(DISSOLVE, { startUs: 0.1 * S, speed: 2 }, { endUs: 0.6 * S, speed: 0.5 })), [[25, 30, 3], [30, 35, 14]]);
  // Never one of those that were cut out, however near they are: here 12 to 14, none, and nothing beyond what is played first or last.
  assert.deepEqual(beside(meeting(DISSOLVE, { startUs: 0.6 * S, endUs: 1.8 * S }, { endUs: 0.48 * S })).map(([, , n]) => n), [15, 11]);
  assert.deepEqual(beside(meeting(DISSOLVE, { startUs: 1.2 * S, endUs: 2.4 * S })).map(([, , n]) => n), [30, 29]);
  assert.deepEqual(beside(meeting(DISSOLVE, { startUs: 0, endUs: 1.2 * S }, { startUs: 7.8 * S, endUs: 9 * S })).map(([, , n]) => n), [0, 224]);
  // The times of files are rounded: the first picture of the part that comes may begin a little later than it, and the first that was cut out a little
  // before the end of the other. Neither shows that of what was cut out, as they do not by themselves.
  for (const off of [-400, 400]) {
    const edit = meeting(DISSOLVE, { startUs: 2 * S - off, endUs: 3.2 * S }, { endUs: 1.2 * S - off });
    const [comes, goes] = besideOf(edit, JOINED).map(({ part }) => part.startUs);
    assert.ok(comes >= 2 * S && comes < 2.04 * S && goes >= 1.16 * S && goes < 1.2 * S, `${off}: ${comes}, ${goes}`);
    assert.deepEqual([comes, goes], [30, 29].map((number) => shownAt(edit, JOINED, number * 40_000 + 1).us));
  }
  // The fades of a part do not darken it, those of the whole do.
  const { fadeOutUs, parts } = besideEdit(meeting(DISSOLVE, { fadeOutUs: S }, { fadeInUs: S }));
  assert.deepEqual([fadeOutUs, ...parts.map((part) => part.fadeInUs + part.fadeOutUs)], [0, 0, 0]);

  // A single frame has the same one.
  const single = (edit, number) => {
    const at = besideAt(edit, JOINED, number);
    return at && at.shown && [at.shown.part.startUs, Math.floor(at.shown.us / 40_000)];
  };
  assert.deepEqual([24, 25, 29, 30, 34, 35].map((number) => single(meeting(DISSOLVE), number)), [null, [0.4 * S, 10], [0.4 * S, 10], [0, 29], [0, 29], null]);
  const inOne = meeting(DISSOLVE, { startUs: 1.2 * S, endUs: 2.4 * S });
  assert.deepEqual([25, 29, 30, 34].map((number) => single(inOne, number)), [[1.2 * S, 30], [1.2 * S, 30], [0, 29], [0, 29]]);
  for (const kind of ['black', 'white']) for (const number of [26, 33]) assert.equal(besideAt(meeting({ kind, lengthUs: 0.4 * S }), JOINED, number).shown, null);
});

test('whatever a cut leaves out is seen on neither side of it and whatever it keeps is, wherever near its place the file has a picture', async () => {
  let seed = 5;
  const random = (most) => (seed = (seed * 48271) % 2147483647) % most;
  const pick = (all) => all[random(all.length)];
  // As the file says it: in whole milliseconds, or as a phone took it, up to half a frame beside its place.
  const inWhole = (round) => (us) => round(us / 1000) * 1000;
  const files = { nearest: inWhole(Math.round), down: inWhole(Math.floor), up: inWhole(Math.ceil), uneven: (us, n, halfUs) => Math.round(us + (((n * n * 37) % 601) / 300 - 1) * (halfUs - 1100)) };
  for (const film of [{ fpsNum: 24, fpsDen: 1 }, { fpsNum: 25, fpsDen: 1 }, { fpsNum: 30, fpsDen: 1 }, { fpsNum: 30000, fpsDen: 1001 }, { fpsNum: 60, fpsDen: 1 }]) for (const [how, says] of Object.entries(files)) {
    const fps = film.fpsNum / film.fpsDen;
    const begins = (n) => says(frameStartUs(film, n), n, 5e5 / fps);
    for (let i = 0; i < 60; i++) {
      // A page cuts between two pictures by the rate of the film, and may drag the other ends of a part anywhere.
      const parts = Array.from({ length: 6 }, () => {
        const [first, last] = [2 + random(200), 3 + random(20)];
        return { first, last: first + last, startUs: frameStartUs(film, first), endUs: frameStartUs(film, first + last + 1), speed: pick([0.5, 1, 1, 1.3, 2]) };
      });
      const rate = pick([24, 25, 30, 50, 60, 120]);
      const given = complete({ parts: parts.map(({ startUs, endUs, speed }) => ({ startUs, endUs, speed })), canvas: { width: 320, height: 180, fps: rate } }, 20 * S);
      const edit = await withPictures(given, () => ({ durationUs: 20 * S, video: 0, streams: [film] }), (_, us) => {
        const n = Math.round((us * fps) / S);
        const after = begins(n) >= us ? n : n + 1;
        return { before: begins(after - 1), after: begins(after) };
      });
      const size = { fpsNum: rate, fpsDen: 1, width: 320, height: 180 };
      const said = JSON.stringify([fps, how, rate, parts]);
      // Between two that go on in the file nothing is cut out, and the picture there has the time that it has.
      const goesOn = (k) => k > 0 && k < parts.length && parts[k - 1].endUs === parts[k].startUs;
      const isKept = (part, n) => n >= parts[part].first - goesOn(part) && n <= parts[part].last + goesOn(part + 1);
      // What plays and what an export shows.
      const timeline = new Timeline({ parts: jobParts(null, edit, size), edit, size, fromNumber: 0 });
      for (const [k, { first, last }] of parts.entries()) {
        for (let n = first - 2; n <= last + 2; n++) timeline.push({ n, timestamp: begins(n), close() {} });
        if (k < parts.length - 1) timeline.endPart();
      }
      timeline.end();
      const shown = [];
      for (let next; (next = timeline.take()) !== null; ) for (let number = next.number; number < next.until; number++) shown[number] = [next.part, next.picture.n];
      assert.deepEqual(shown.filter(([part, n]) => !isKept(part, n)), [], said);
      for (const [k, { first, last, startUs, endUs, speed }] of parts.entries()) for (let n = first; n <= last; n++) {
        const lengthUs = Math.min(endUs, begins(n + 1)) - Math.max(startUs, begins(n));
        if (lengthUs / speed < (1.1 * S) / rate) continue; // it may lie between two frames
        assert.ok(shown.some(([part, m]) => part === k && m === n), `${said}: ${n} is missing in ${k}`);
      }
      // A single frame has the same picture.
      const onScreen = (us, near) => {
        let n = Math.floor((us * fps) / S) + 2;
        while (begins(n) > us) n--;
        assert.ok(Math.abs(n - near) <= 1, said);
        return n;
      };
      for (const [number, [part, n]] of shown.entries()) {
        const at = shownAt(edit, size, frameStartUs(size, number) + 1);
        assert.deepEqual([at.number, edit.parts.indexOf(at.part), onScreen(at.us, n)], [number, part, n], `${said}: frame ${number}`);
      }
    }
  }
});

test('a cut takes the smaller piece of the picture out and leaves the next one in even in a burst', async () => {
  const info = { durationUs: 4 * S, video: 0, streams: [{ fpsNum: 25, fpsDen: 1 }] };
  const edit = complete({ parts: [{ startUs: S, endUs: 2 * S, speed: 0.25 }] }, 4 * S);
  const kept = async (left, right) => {
    const { fromUs, untilUs } = (await withPictures(edit, () => info, (_, us) => ({ before: us - left, after: us + right }))).parts[0];
    return [fromUs - S, 2 * S - untilUs];
  };
  // A still consults only a cut within reach, and sees the same picture as an export there.
  const seen = [];
  const at = (us) => atCut(edit, { part: edit.parts[0], us }, () => info, (_, cut) => {
    seen.push(cut);
    return cut === S ? { before: S - 7000, after: S + 3000 } : { before: 2 * S - 3000, after: 2 * S + 7000 };
  });
  assert.equal(at(1.5 * S), 1.5 * S);
  assert.equal(at(S + 1000), S + 3000);
  assert.equal(at(2 * S - 1001), 2 * S - 3001);
  assert.deepEqual(seen, [S, 2 * S]);
  // The pictures are only 10 ms apart. The film's average interval of 40 ms must never cut out two.
  assert.deepEqual(await kept(7000, 3000), [3000, 1000]);
  assert.deepEqual(await kept(3000, 7000), [1000, 3000]);
  assert.deepEqual(await kept(30_000, 21_000), [1000, 1000]);
  assert.deepEqual(await kept(21_000, 30_000), [1000, 1000]);
  assert.deepEqual(await kept(0, 6000), [1000, 1000]);
  assert.deepEqual(await kept(6000, 0), [1000, 1000]);
});

test('where nothing was cut out each picture has its own time, at the ends of a file and between parts that go on in it', async () => {
  const info = { durationUs: 4 * S, video: 0, streams: [{ fpsNum: 25, fpsDen: 1 }] };
  // How far beside the ends of each part a picture counts as at them.
  const near = async (edit, infos = () => info, lengths = 4 * S) => {
    const { parts, over } = await withPictures(complete(edit, lengths), infos, (part, us, half) => {
      const near = Math.ceil(half) - 1;
      return us === part.startUs ? { before: us - 100_000, after: us + near } : { before: us - near, after: us + 100_000 };
    });
    return [...parts, ...(over ?? [])].map(({ startUs, endUs, fromUs, untilUs }) => [fromUs - startUs, endUs - untilUs]);
  };
  const [none, half] = [1000, 19_999];
  assert.deepEqual(await near({}), [[none, none]]);
  assert.deepEqual(await near({ parts: [{ startUs: S, endUs: 3 * S }] }), [[half, half]]);
  assert.deepEqual(await near({ parts: [{ startUs: 0, endUs: S }, { startUs: S, endUs: 2 * S, speed: 0.5 }, { startUs: 3 * S, endUs: 4 * S }, { startUs: 0, endUs: S }] }), [[none, none], [none, half], [half, none], [none, half]]);
  assert.deepEqual(await near({ parts: [{ startUs: S, endUs: 2 * S }, { startUs: S, endUs: 2 * S }] }), [[half, half], [half, half]]);
  // Another film goes on with nothing, and what lies on the picture neither.
  const joined = { canvas: { width: 320, height: 180, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: S }, { file: 2, startUs: S, endUs: 2 * S }] };
  assert.deepEqual(await near(joined, undefined, { 1: 4 * S, 2: 4 * S }), [[none, half], [half, half]]);
  assert.deepEqual(await near({ over: [{ startUs: S, endUs: 2 * S, atUs: 0, box: { x: 0, y: 0, width: 0.5, height: 0.5 } }] }), [[none, none], [half, half]]);
  // A part shorter than that shows what is there in its middle; a film of more pictures a second has them nearer; and one of sound alone has none.
  assert.deepEqual(await near({ parts: [{ startUs: S, endUs: S + 30_000 }] }), [[14_999, 14_999]]);
  assert.deepEqual(await near({ parts: [{ startUs: S, endUs: 2 * S }] }, () => ({ ...info, streams: [{ fpsNum: 240, fpsDen: 1 }] })), [[2083, 2083]]);
  for (const fpsNum of [1000, 90_000]) {
    assert.deepEqual(await near({ parts: [{ startUs: S, endUs: 2 * S }] }, () => ({ ...info, streams: [{ fpsNum, fpsDen: 1 }] })), [[16_666, 16_666]]);
  }
  assert.deepEqual(await near({ parts: [{ startUs: S, endUs: 2 * S }] }, () => ({ ...info, streams: [{ fpsNum: 6, fpsDen: 1 }] })), [[49_999, 49_999]]);
  assert.deepEqual(await near({ parts: [{ startUs: S, endUs: 2 * S }] }, () => ({ ...info, streams: [{ fpsNum: 1, fpsDen: 1 }] })), [[16_666, 16_666]]); // which becomes one of 30
  assert.deepEqual(await withPictures(complete({ parts: [{ startUs: S, endUs: 2 * S }] }, 4 * S), () => ({ ...info, video: null })), complete({ parts: [{ startUs: S, endUs: 2 * S }] }, 4 * S));
  // Nothing known about the picture times. Keep the tolerance for rounding.
  const { parts: [unknown] } = await withPictures(complete({ parts: [{ startUs: S, endUs: 2 * S }] }, 4 * S), () => info, () => null);
  assert.deepEqual([unknown.fromUs, unknown.untilUs], [S + none, 2 * S - none]);
});

test('playing from the middle looks up just the parts it needs, once each', async () => {
  const parts = Array.from({ length: 30 }, (_, i) => ({ startUs: i * 2 * S, endUs: (i * 2 + 1) * S }));
  const edit = complete({ parts }, 60 * S);
  const info = () => ({ durationUs: 60 * S, video: 0, streams: [{ fpsNum: 25, fpsDen: 1 }] });
  const near = (part, us) => us === part.startUs ? { before: us - 32_000, after: us + 8000 } : { before: us - 8000, after: us + 32_000 };
  const all = await withPictures(edit, info, near);
  const asked = [];
  const at = picturesAsNeeded(edit, info, (part, us) => {
    asked.push(us / S);
    return near(part, us);
  });
  assert.deepEqual(asked, []);
  for (const i of [17, 17, 18, 17]) assert.deepEqual(at(edit.parts[i]), all.parts[i]);
  assert.deepEqual(asked, [34, 35, 36, 37]);
  const over = { startUs: S, endUs: 2 * S };
  assert.deepEqual(at(over), { ...over, fromUs: S + 8000, untilUs: 2 * S - 8000 });
  assert.deepEqual(asked, [34, 35, 36, 37, 1, 2]);
});

test('the cuts of each file are read together, the parts still play in their own order', async () => {
  const info = { durationUs: 4 * S, video: 0, streams: [{ fpsNum: 25, fpsDen: 1 }] };
  const parts = [1, 2, 1, 2].map((file, i) => ({ file, startUs: i * S, endUs: (i + 1) * S }));
  const edit = complete({ parts, canvas: { width: 320, height: 180, fps: 25 } }, { 1: 4 * S, 2: 4 * S });
  const reads = [];
  const now = await withPictures(edit, () => info, ({ file }, us) => {
    reads.push([file, us / S]);
    return { before: us - 32_000, after: us + 8000 };
  });
  assert.deepEqual(reads, [[1, 1], [1, 2], [1, 3], [2, 1], [2, 2], [2, 3]]);
  assert.deepEqual(now.parts.map(({ file, fromUs }) => [file, fromUs]), [[1, 1000], [2, S + 8000], [1, 2 * S + 8000], [2, 3 * S + 8000]]);
});

test('a part that is shorter than its file is exact has a picture too, and a job is told which ones', () => {
  const told = (startUs, endUs, fromUs) => jobParts(null, complete({ parts: [{ startUs, endUs }] }, 9 * S), JOINED, { fromUs }).map((part) => [part.startUs, part.fromUs, part.untilUs, part.endUs]);
  assert.deepEqual(told(S, 2 * S), [[S, S + 1000, 2 * S - 1000, 2 * S]]);
  assert.deepEqual(told(S, S + 2000), [[S, S + 1000, S + 1000, S + 2000]]);
  assert.deepEqual(told(S, S + 3), [[S, S + 1, S + 2, S + 3]]);
  assert.deepEqual(told(S, S + 1), [[S, S, S + 1, S + 1]]);
  // From its middle on it begins with what is on screen there, and up to its end none comes that was cut out.
  assert.deepEqual(told(S, 2 * S, 0.5 * S), [[1.5 * S, 1.5 * S, 2 * S - 1000, 2 * S]]);
  assert.deepEqual(told(S, 2 * S, 400), [[S + 400, S + 1000, 2 * S - 1000, 2 * S]]);
  assert.deepEqual(told(S, 2 * S, S - 400), [[2 * S - 400, 2 * S - 400, 2 * S - 1000, 2 * S]]);
});

test('a fade begins with the frame that its part begins with, also where the cut lies in the middle of one', () => {
  const size = { width: 64, height: 64, fpsNum: 30, fpsDen: 1 };
  const cut = Math.round((41 * S) / 60); // half a frame: the next part begins with frame 21
  const parts = [{ startUs: 0, endUs: cut, fadeOutUs: 0.2 * S }, { startUs: S, endUs: 2 * S, fadeInUs: 0.2 * S }];
  const edit = complete({ parts }, 9 * S);
  const lights = [14, 15, 16, 20, 21, 22, 27].map((number) => Math.round(fadedTo(edit, size, number) * 6));
  assert.deepEqual(lights, [6, 6, 5, 1, 0, 1, 6]);
  assert.deepEqual(videoFilters(edit, size).match(/fade=[^,]*?(?=:enable)/g), ['fade=t=out:st=0.5:d=0.2', 'fade=t=in:st=0.7:d=0.2']);
  assert.match(videoFilters(edit, size, { still: 21 }), /fade=t=in:st=0\.7:d=0\.2/); // a still by the same numbers
});

test('a fade ends with its part, whatever its length is rounded to, and one of less than half a frame is none', () => {
  for (const [fpsNum, fpsDen] of [[24, 1], [30000, 1001], [60, 1]]) {
    const size = { width: 64, height: 64, fpsNum, fpsDen };
    for (let quarters = 40; quarters < 80; quarters++) {
      const endUs = Math.round((quarters / 4) * 1e6 * (fpsDen / fpsNum));
      for (let long = 1; long < 20; long++) {
        if (long % 4 === 2) continue; // half a frame goes either way, by a millionth of a second
        const fadeOutUs = Math.round((long / 4) * 1e6 * (fpsDen / fpsNum));
        const edit = complete({ parts: [{ startUs: 0, endUs, fadeOutUs }, { startUs: 0, endUs }] }, 9 * S);
        const frames = Math.round(long / 4);
        const end = Math.round((quarters + 1e-6) / 4);
        const lights = Array.from({ length: end }, (_, i) => fadedTo(edit, size, i));
        const made = lights.filter((light) => light < 1).length;
        assert.equal(made, Math.max(0, frames - 1), `${quarters} quarters of a frame, ${long} of them fade`);
        if (frames > 0) assert.equal(Math.round(lights.at(-1) * frames), 1); // black would be the one after it
        assert.equal(fadedTo(edit, size, end), 1);
      }
    }
    const short = complete({ fadeInUs: (0.45e6 * fpsDen) / fpsNum }, S);
    assert.equal(fadedTo(short, size, 0), 1);
    assert.doesNotMatch(videoFilters(short, size), /fade/);
  }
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

test('build.sh check-patches validates version and headers and fails on mismatch', () => {
  const webDir = dirname(dirname(fileURLToPath(import.meta.url)));
  const buildSh = join(webDir, 'build.sh');
  execFileSync('sh', [buildSh, 'check-patches'], { stdio: 'pipe' });

  const badDir = mkdtempSync(join(tmpdir(), 'ffweb-bad-patch-'));
  try {
    writeFileSync(join(badDir, '0001-wrong-ver.patch'), [
      'FFmpeg-Version: 9.9.9',
      'Modified-Files: libavcodec/aacenc.c',
      'Modified-Date: 2026-12-25',
      'License: LGPL-2.1-or-later',
      'Reason: test version mismatch',
      '',
      '--- a/libavcodec/aacenc.c',
      '+++ b/libavcodec/aacenc.c',
    ].join('\n'));
    assert.throws(() => execFileSync('sh', [buildSh, 'check-patches', badDir], { stdio: 'pipe' }), /version mismatch/);
  } finally {
    rmSync(badDir, { recursive: true, force: true });
  }
});

test('a sound under the video that cannot be is refused, and what it leaves out is filled in', () => {
  assert.deepEqual(completeSound({}, 0, 3 * S), { startUs: 0, endUs: 3 * S, atUs: 0, volume: 1, fadeInUs: 0, fadeOutUs: 0, duck: false, denoise: false, speech: false });
  assert.equal(completeSound({ endUs: 99 * S }, 0, 3 * S).endUs, 3 * S);
  for (const sound of [
    { atUs: -1 }, { atUs: '0' }, { startUs: NaN }, { endUs: Infinity }, { endUs: 0 }, { startUs: 3 * S }, { volume: 13 }, { volume: null }, { fadeInUs: -1 }, { speed: 2 }, { speech: 'yes' }, { duck: true, speech: true },
  ]) assert.throws(() => completeSound(sound, 4, 3 * S), { name: 'RangeError', message: /^edit\.sounds\[4\].* is not possible$/ }, JSON.stringify(sound));
  assert.equal(completeSound({ volume: 12 }, 0, 3 * S).volume, 12);
  assert.equal(completeSound({ speech: true }, 0, 3 * S).speech, true);
});

// An FFmpeg whose jobs give `value` in pieces of `size` samples, and notes which are open.
const tones = (open = new Set()) => ({
  open,
  openJob({ value, size, sides = 1 }, _, { parts: [{ startUs, endUs }] }) {
    let left = Math.round(((endUs - startUs) * 48000) / S);
    let ready = false;
    const job = {
      step: () => (ready = true),
      pullSound() {
        if (left === 0) return false;
        if (!ready) return null;
        ready = false;
        const count = Math.min(size, left);
        left -= count;
        return Array.from({ length: sides }, (_, side) => new Float32Array(count).fill(value * (side + 1)));
      },
      close: () => assert.ok(open.delete(job)),
    };
    open.add(job);
    return job;
  },
});

const everything = (mix, silentUs = Infinity) => {
  const out = [];
  for (let piece; (piece = mix.next(silentUs)) !== null; ) out.push(piece);
  return [0, 1].map((side) => out.flatMap((piece) => [...piece[side]]));
};

test('sounds lie where they are put, to the sample, and their files are open no longer than needed', () => {
  const edit = complete({ parts: [{ startUs: 0, endUs: S }] }, S);
  const all = [
    { ...completeSound({ atUs: 0.25 * S }, 0, 0.5 * S), blob: { value: 0.25, size: 1111 } },
    { ...completeSound({ startUs: S, atUs: 0.5 * S }, 1, 9 * S), blob: { value: 0.125, size: 7000, sides: 2 } },
    { ...completeSound({ atUs: S }, 2, S), blob: null }, // begins as the video ends
  ];
  const sounds = heard(all, edit);
  assert.equal(sounds.length, 2);
  for (const fromUs of [0, 0.3 * S]) {
    const ff = tones();
    const mix = new Mix(ff, sounds, edit, fromUs);
    mix.take([new Float32Array(9600).fill(0.25)]);
    assert.deepEqual([mix.next(0)[0].length, mix.next(0), mix.untilUs], [4800, null, fromUs + 0.1 * S]); // it looks a little ahead
    mix.take(false);
    const [left, right] = everything(mix);
    assert.ok(mix.done && ff.open.size === 0);
    const begin = fromUs * 0.048 + 4800;
    for (const [i, value] of left.entries()) {
      const at = begin + i;
      const [first, second] = [at >= 12000 && at < 36000 ? 0.25 : 0, at >= 24000 ? 0.125 : 0];
      const own = i < 4800 ? 0.25 : 0;
      if (value !== own + first + second || right[i] !== own + first + 2 * second) assert.fail(`${value}, ${right[i]} at sample ${at}`);
    }
    assert.equal(left.length, 48000 - begin);
  }
});

test('where the sound of the video did not come it is silent, and what comes late for that is left out', () => {
  const edit = complete({ parts: [{ startUs: 0, endUs: S }] }, S);
  const mix = new Mix(tones(), [{ ...completeSound({}, 0, S), blob: { value: 0.25, size: 1024 } }], edit);
  assert.equal(mix.next(0.05 * S), null); // no whole piece
  assert.equal(everything(mix, 0.31 * S)[0].length, 0.3 * 48000);
  mix.take([new Float32Array(0.45 * 48000).fill(0.25)]);
  const [rest] = everything(mix, 0);
  assert.ok(rest.length === 4800 && rest.every((x, i) => x === (i < 240 ? 0.25 : 0.5))); // it had looked 5 ms ahead
  mix.take(false);
  const [end] = everything(mix);
  assert.deepEqual([end.length, end[0], end[2399], end[2400], end.at(-1), mix.own.length], [0.6 * 48000, 0.5, 0.5, 0.25, 0.25, 0]);
  const early = new Mix(tones(), [{ ...completeSound({}, 0, S), blob: { value: 0.25, size: 1024 } }], edit);
  early.next(S);
  early.close();
  assert.equal(early.sounds[0].ff.open.size, 0);
});

test('what is too loud together is turned down slowly, by as much as it takes, and is as loud as before soon after', () => {
  const edit = complete({ parts: [{ startUs: 0, endUs: 3 * S }] }, 3 * S);
  const laid = [{ ...completeSound({ atUs: S }, 0, S), blob: { value: 0.77, size: 1024, sides: 2 } }]; // 0.77 and 1.54
  const own = new Float32Array(3 * 48000).map((_, i) => 0.5 * Math.sin((2 * Math.PI * 440 * i) / 48000));
  const mixed = (cuts) => {
    const mix = new Mix(tones(), laid, edit);
    for (let at = 0; at < own.length; at += cuts) mix.take([own.slice(at, at + cuts)]);
    mix.take(false);
    return everything(mix);
  };
  const sides = mixed(1024);
  const plain = (side, i) => own[i] + (i >= 48000 && i < 96000 ? 0.77 * (side + 1) : 0);
  const loudest = 10 ** (-3 / 20);
  let [before, last, most, least] = [1, 0, 0, 1];
  for (let i = 0; i < own.length; i++) {
    most = Math.max(most, Math.abs(sides[0][i]), Math.abs(sides[1][i]));
    if (Math.abs(plain(1, i)) < 0.2) continue;
    const gain = sides[1][i] / plain(1, i);
    if (Math.abs(plain(0, i)) > 0.2) assert.ok(Math.abs(sides[0][i] / plain(0, i) - gain) < 1e-4, `the sides apart at ${i}`);
    // From all to nothing takes 5 ms, and back 200 ms.
    const step = (gain - before) / (i - last);
    assert.ok(step > -1 / 240 - 1e-5 && step < 1 / 9600 + 1e-5, `a step of ${step} at ${i}`);
    [before, last, least] = [gain, i, Math.min(least, gain)];
  }
  assert.ok(most <= loudest + 1e-6 && most > loudest - 0.01, `${most}`);
  assert.ok(Math.abs(least - loudest / 2.04) < 0.001, `${least}`);
  // Up to 5 ms before it, and from 200 ms after it, nothing has changed.
  for (const side of sides) for (let i = 0; i < own.length; i++) if ((i < 48000 - 240 || i >= 96000 + 9600) && side[i] !== own[i]) assert.fail(`${side[i]}, not ${own[i]}, at ${i}`);
  // Nor anywhere, where nothing is too loud.
  const quiet = new Mix(tones(), [{ ...laid[0], blob: { value: 0.125, size: 1024 } }], edit);
  quiet.take([own]);
  quiet.take(false);
  const [left] = everything(quiet);
  assert.ok(left.every((x, i) => x === Math.fround(own[i] + (i >= 48000 && i < 96000 ? 0.125 : 0))));
  // However the pieces come, it is the same.
  assert.deepEqual(mixed(7777), sides);
});

test('only what can be too loud goes through the mix: sounds under the video, and its own where that is made louder', () => {
  const edit = (more) => complete({ parts: [{ startUs: 0, endUs: S }, { startUs: S, endUs: 2 * S, ...more?.part }], ...more?.all }, 2 * S);
  const isMixed = (...how) => mixFor(tones(), ...how) !== null;
  const under = [completeSound({}, 0, S)];
  for (const one of [edit(), edit({ all: { volume: 0.5 } }), edit({ part: { volume: 0 } })]) {
    assert.deepEqual([isMixed([], one, true), isMixed([], one, false), isMixed(under, one, true), isMixed(under, one, false)], [false, false, true, true]);
    assert.equal(isMixed(under, one, true, S), false); // it is over by then
  }
  for (const one of [edit({ all: { volume: 1.01 } }), edit({ part: { volume: 2 } }), edit({ all: { volume: 12 } }), edit({ part: { volume: 12 } })]) {
    assert.deepEqual([isMixed([], one, true), isMixed([], one, false)], [true, false]);
  }
  const mix = mixFor(tones(), [], edit({ all: { volume: 12 } }), true);
  mix.take([new Float32Array(48000).fill(6.0)]);
  mix.take(false);
  assert.ok(everything(mix)[0].slice(0, 48000).every((x) => Math.abs(x - 10 ** (-3 / 20)) < 1e-6));
});

test('what is left of a sound is rounded as what is left of the video is', () => {
  // The last picture of these begins 4 us before the end, which is no sample any more.
  const edit = complete({ parts: [{ startUs: 0, endUs: 133471 }] }, S);
  const sound = completeSound({}, 0, S);
  assert.equal(mixFor(tones(), [sound], edit, false, 133467), null);
  for (let fromUs = 133300; fromUs < 133471; fromUs++) {
    for (const endUs of [133440, 133455, S]) {
      const mix = mixFor(tones(), [{ ...sound, endUs, blob: { value: 0.25, size: 1024 } }], edit, false, fromUs);
      if (mix === null) continue;
      assert.ok(!mix.done && mix.sounds[0].until > mix.sounds[0].at, `${fromUs} to ${endUs}`);
    }
  }
});

test('the fades of the video count for what lies under it, on top of its own', () => {
  const edit = complete({ parts: [{ startUs: 0, endUs: 4 * S }], fadeInUs: S, fadeOutUs: 2 * S }, 4 * S);
  assert.deepEqual(soundFilters(completeSound({ atUs: S, fadeInUs: 0.5 * S }, 0, 9 * S), edit, S).split(',').slice(2), ['afade=t=in:st=1:d=0.5', 'afade=t=in:st=0:d=1', 'afade=t=out:st=2:d=2']);
});

test('where nothing is heard from there on, the clock waits for the pictures', async () => {
  // Music for the first 0.3 s, and it plays from 0.4 s on.
  const { context, makes, playback, soon } = playing({ fromUs: 0.4 * S, hasSound: (us) => us < 0.3 * S });
  makes[0].onProgress({ picturesUntilUs: 0.72 * S, soundUntilUs: Infinity });
  await soon();
  assert.equal(playback.state, 'playing');
  context.currentTime = 0.6;
  playback.tick();
  assert.deepEqual([playback.state, playback.positionUs], ['waiting', 0.72 * S]);
  playback.stop();
});

test('a file that names a length says whether its end is there', async () => {
  const box = (type, size, body = size - 8) => [0, 0, size >> 8, size & 255, ...Buffer.from(type), ...Array(body).fill(0)];
  const is = (format, ...bytes) => isCutShort(new Blob([Uint8Array.from(bytes.flat())]), format);
  const [mkv, mp4] = ['matroska,webm', 'mov,mp4,m4a,3gp,3g2,mj2'];
  const header = [0x1a, 0x45, 0xdf, 0xa3, 0x83, 1, 2, 3, 0x18, 0x53, 0x80, 0x67];
  assert.equal(await is(mkv, header, [0x01, 0, 0, 0, 0, 0, 0, 4], [1, 2, 3, 4]), false);
  assert.equal(await is(mkv, header, [0x01, 0, 0, 0, 0, 0, 0, 5], [1, 2, 3, 4]), true);
  assert.equal(await is(mkv, header, [0x01, 255, 255, 255, 255, 255, 255, 255], [1, 2, 3, 4]), false); // not known
  assert.equal(await is(mkv, header), false);
  assert.equal(await is(mkv, [1, 2, 3]), false);
  assert.equal(await is(mp4, box('moov', 16), box('moof', 16), box('mdat', 300)), false);
  assert.equal(await is(mp4, box('moov', 16), box('moof', 16), box('mdat', 300, 200)), true);
  assert.equal(await is(mp4, box('moov', 16), box('mdat', 300, 200)), false); // the index says it better
  assert.equal(await is(mp4, box('moof', 16), box('mdat', 0, 200)), false); // up to the end
  assert.equal(await is(mp4, box('moof', 16), box('mdat', 4, 200)), false);
  // What stands behind the last fragment, and a list of all in front.
  const word = (n) => [n >>> 24, (n >> 16) & 255, (n >> 8) & 255, n & 255];
  const fragment = (n) => [...box('moof', 24, 0), ...word(16), ...Buffer.from('mfhd'), ...word(0), ...word(n), ...box('mdat', 40)];
  const list = (isLong, first, ...sizes) => {
    const inside = [isLong ? 1 : 0, 0, 0, 0, ...word(1), ...word(1000), ...(isLong ? [...word(0), ...word(0), ...word(0)] : word(0)), ...word(first), 0, 0, 0, sizes.length, ...sizes.flatMap((n) => [...word(n), ...word(1000), ...word(0)])];
    return [...word(inside.length + 8), ...Buffer.from('sidx'), ...inside];
  };
  assert.equal(await is(mp4, box('moov', 16), fragment(1), fragment(2)), false);
  assert.equal(await is(mp4, box('moov', 16), fragment(1), fragment(2).slice(0, -1)), true);
  assert.equal(await is(mp4, box('moov', 16), fragment(1), fragment(2).slice(0, 10)), true);
  assert.equal(await is(mp4, box('moov', 16), fragment(1), fragment(2), [1, 2, 0, 0, ...Buffer.from('SEFH'), 9, 9]), false); // a camera's own
  for (const isLong of [false, true]) {
    for (const first of [0, 5]) {
      const between = first === 0 ? [] : [box('free', 8).slice(0, 5)];
      assert.equal(await is(mp4, box('moov', 16), list(isLong, first, 64, 64), ...between, fragment(1), fragment(2)), false);
      if (first === 0) assert.equal(await is(mp4, box('moov', 16), list(isLong, first, 64, 64), fragment(1)), true);
    }
    assert.equal(await is(mp4, box('moov', 16), list(isLong, 0, 64, 64)), true);
    assert.equal(await is(mp4, box('moov', 16), list(isLong, 0, 64, 64).slice(0, 30)), true);
    assert.equal(await is(mp4, box('moov', 16), fragment(1), list(isLong, 0, 64)), true); // one list for each
  }
  // A long film has thousands of them: few reads tell.
  let reads = 0;
  class Counted extends Blob {
    slice(...where) {
      reads++;
      return super.slice(...where);
    }
  }
  const film = [box('moov', 16), ...Array.from({ length: 7200 }, (_, i) => fragment(i + 1))].map((bytes) => Uint8Array.from(bytes));
  for (const [end, isCut] of [[[], false], [[box('moof', 16, 2)], true]]) {
    reads = 0;
    assert.equal(await isCutShort(new Counted([...film, ...end.map((bytes) => Uint8Array.from(bytes))]), mp4), isCut);
    assert.ok(reads < 12, `${reads} reads`);
  }
  const lacks = (isOpen, ...bytes) => isIndexCutOff(new Blob([Uint8Array.from(bytes.flat())]), isOpen);
  assert.equal(await lacks(false, box('ftyp', 16), box('mdat', 300, 200)), true);
  assert.equal(await lacks(false, box('ftyp', 16), box('mdat', 300)), true);
  assert.equal(await lacks(false, box('ftyp', 16), box('mdat', 300), box('moov', 200)), false);
  assert.equal(await lacks(false, box('ftyp', 16)), false);
  assert.equal(await lacks(false, [...Buffer.from('once upon a time')]), false);
  const index = (...inside) => [...box('moov', 200, 0), ...inside.flat()];
  assert.equal(await lacks(true, index(box('mvhd', 16), box('trak', 100, 20))), true);
  assert.equal(await lacks(true, index(box('mvhd', 16), box('trak', 100))), true); // another one may have come
  assert.equal(await lacks(true, index(box('mvhd', 16), box('trak', 100), box('udta', 68, 20))), false);
  for (const isOpen of [false, true]) {
    assert.equal(await lacks(isOpen, box('ftyp', 16), box('mdat', 300), box('moov', 200, 100)), true); // a piece of it
    assert.equal(await lacks(isOpen, box('ftyp', 16), box('moov', 200), box('mdat', 300, 200)), false); // all of it, and not all of the rest
  }
  assert.equal(await is('mpegts', box('moof', 16), box('mdat', 300, 200)), false);
});

test('checking a 4K export can skip the software probe without changing the encoder configuration', async () => {
  const original = globalThis.VideoEncoder;
  const size = { width: 3840, height: 2160, fps: 30, bitRate: 24_900_000 };
  const tried = [];
  let hardware = true;
  let softwareOnly = false;
  globalThis.VideoEncoder = {
    isConfigSupported(config) {
      const pref = config.hardwareAcceleration;
      tried.push(pref);
      if (pref === 'prefer-hardware' && hardware === null) throw new TypeError('unsupported preference');
      return Promise.resolve({ supported: pref === 'prefer-hardware' ? hardware : !softwareOnly || pref === 'prefer-software' });
    },
  };
  try {
    resetBrokenEncoders();
    const first = await encoderFor(size);
    assert.deepEqual(tried.splice(0), ['prefer-hardware']);
    assert.equal(first.codec, 'avc1.640033');
    assert.equal('hardwareAcceleration' in first, false);
    const description = new Uint8Array([1, 0x64, 0, 0x33, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 1, 0x68]);
    const cut = await bridgeEncoderFor({ codec: 'h264', ...size }, { description }, size);
    assert.deepEqual(tried.splice(0), ['prefer-hardware']);
    assert.equal('hardwareAcceleration' in cut, false);
    for (hardware of [false, null]) {
      assert.deepEqual(await encoderFor(size), first);
      assert.deepEqual(tried.splice(0), ['prefer-hardware', undefined]);
    }
    hardware = false;
    softwareOnly = true;
    const last = await encoderFor(size);
    assert.equal(last.hardwareAcceleration, 'prefer-software');
    assert.deepEqual(tried, [...Array(3).fill(['prefer-hardware', undefined]).flat(), 'prefer-software']);
  } finally {
    globalThis.VideoEncoder = original;
    resetBrokenEncoders();
  }
});

test('bridgeEncoderFor stays within source H.264 profile, raw dimensions, quality Annex B', async () => {
  const seen = [];
  globalThis.VideoEncoder = {
    isConfigSupported: async (cfg) => {
      seen.push(cfg.codec);
      return { supported: cfg.codec.startsWith('avc1.4d00') || cfg.codec.startsWith('avc1.42e0') };
    },
  };
  try {
    const highAvcc = new Uint8Array([1, 0x64, 0x00, 0x28, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 1, 0x68]);
    const mainAvcc = new Uint8Array([1, 0x4d, 0x00, 0x1f, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 1, 0x68]);
    const baseAvcc = new Uint8Array([1, 0x42, 0xe0, 0x1e, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 1, 0x68]);
    const cHigh = await bridgeEncoderFor({ codec: 'h264', width: 1920, height: 1080 }, { description: highAvcc }, { fps: 30, bitRate: 6_000_000 });
    assert.equal(cHigh.codec, 'avc1.4d0028');
    assert.deepEqual([cHigh.width, cHigh.height, cHigh.latencyMode, cHigh.avc.format], [1920, 1080, 'quality', 'annexb']);
    assert.equal(cHigh.bitrate, 7_500_000);
    seen.length = 0;
    const cBase = await bridgeEncoderFor({ codec: 'h264', width: 640, height: 360 }, { description: baseAvcc }, { fps: 30, bitRate: 1_000_000 });
    assert.equal(cBase.codec, 'avc1.42e01e');
    assert.ok(seen.every((c) => c.startsWith('avc1.42e0')), `baseline source must not try higher profiles: ${seen}`);
    const cMain = await bridgeEncoderFor({ codec: 'h264', width: 1280, height: 720 }, { description: mainAvcc }, { fps: 30, bitRate: 2_000_000 });
    assert.equal(cMain.codec, 'avc1.4d001f');
    // Bitrate is clamped to the H.264 level MaxBR so hardware encoders (e.g. VideoToolbox) never reject Level 3.1/4.0 configs.
    const cHighBrL31 = await bridgeEncoderFor({ codec: 'h264', width: 1280, height: 720 }, { description: mainAvcc }, { fps: 30, bitRate: 60_000_000 });
    assert.equal(cHighBrL31.codec, 'avc1.4d001f');
    assert.equal(cHighBrL31.bitrate, 14_000_000);
    assert.equal(await bridgeEncoderFor({ codec: 'hevc', width: 1920, height: 1080 }, { description: highAvcc }, { fps: 30, bitRate: 6_000_000 }), null);
    assert.equal(await bridgeEncoderFor({ codec: 'h264', width: 640, height: 360 }, { description: new Uint8Array([0, 0, 0, 1, 0x67]) }, { fps: 30, bitRate: 1_000_000 }), null);
    // Multi-file configs cap profile at the minimum across joined files and raise level to the maximum.
    const cMulti = await bridgeEncoderFor({ codec: 'h264', width: 1280, height: 720 }, { description: highAvcc }, {
      fps: 30, bitRate: 4_000_000, configs: [{ description: highAvcc }, { description: baseAvcc }],
    });
    assert.equal(cMulti.codec, 'avc1.42e028');
  } finally {
    delete globalThis.VideoEncoder;
  }
});

test('picturesStay validates joined canvas dimensions and part fit', () => {
  const durs = { 1: 4 * S, 2: 6 * S };
  const edit = complete({
    canvas: { width: 1280, height: 720, fps: 30 },
    parts: [
      { file: 1, startUs: 0, endUs: S },
      { file: 1, startUs: S, endUs: 2 * S },
      { file: 2, startUs: 2 * S, endUs: 4 * S },
      { file: 1, startUs: 2 * S, endUs: 3 * S },
    ],
  }, durs);
  const stream = { width: 1280, height: 720, sarNum: 1, sarDen: 1, rotation: 0 };
  assert.equal(picturesStay(() => stream, edit), true);
  assert.equal(picturesStay(() => ({ ...stream, width: 640, height: 360 }), edit), false);
  for (const fit of ['whole', 'blur']) { // which changes nothing where the shape is the same, and has bars, or a blurred picture, where it is not
    const fitted = (more) => complete({ parts: [{ file: 1, startUs: 0, endUs: S, fit }], ...more }, durs);
    assert.equal(picturesStay(() => stream, fitted({})), true);
    assert.equal(picturesStay(() => stream, fitted({ aspect: 1 })), false);
  }
});

test('nextEncoder walks High -> Baseline -> prefer-software -> null', async () => {
  globalThis.VideoEncoder = {
    isConfigSupported: async (cfg) => ({ supported: cfg.codec.startsWith('avc1.') }),
  };
  try {
    const start = { codec: 'avc1.640028', width: 1280, height: 720, framerate: 30, bitrate: 4_000_000, latencyMode: 'quality', avc: { format: 'annexb' } };
    const step1 = await nextEncoder(start);
    assert.deepEqual([step1.codec, step1.hardwareAcceleration], ['avc1.42e028', undefined]);
    const step2 = await nextEncoder(step1);
    assert.deepEqual([step2.codec, step2.hardwareAcceleration], ['avc1.42e028', 'prefer-software']);
    const step3 = await nextEncoder(step2);
    assert.equal(step3, null);
    // Starting directly from Baseline jumps straight to prefer-software, then null.
    const fromBase = await nextEncoder({ ...start, codec: 'avc1.42e028' });
    assert.deepEqual([fromBase.codec, fromBase.hardwareAcceleration], ['avc1.42e028', 'prefer-software']);
    assert.equal(await nextEncoder(fromBase), null);
  } finally {
    delete globalThis.VideoEncoder;
  }
});

test('h264SpsInfo parses VUI colour range with VUI, without VUI, and across emulation prevention bytes', () => {
  const buildSps = ({ profile = 100, interlaced = false, vui = null, extendedSar = null }) => {
    const bits = [];
    const put = (val, n) => { for (let i = n - 1; i >= 0; i--) bits.push((val >>> i) & 1); };
    const putUe = (val) => {
      const code = val + 1;
      const len = Math.floor(Math.log2(code));
      for (let i = 0; i < len; i++) bits.push(0);
      put(code, len + 1);
    };
    put(profile, 8);
    put(0x00, 8);
    put(0x28, 8);
    putUe(0); // seq_parameter_set_id
    if (profile === 100) {
      putUe(1); // chroma_format_idc = 4:2:0
      putUe(0); putUe(0); put(0, 1); put(0, 1); // bit depths, qpprime, scaling_matrix=0
    }
    putUe(0); // log2_max_frame_num_minus4
    putUe(0); putUe(0); // poc_type=0, log2_max_pic_order_cnt_lsb_minus4=0
    putUe(2); put(0, 1); // max_num_ref_frames, gaps=0
    putUe(39); putUe(22); // 640x368
    put(interlaced ? 0 : 1, 1);
    if (interlaced) put(0, 1);
    put(1, 1); // direct_8x8_inference_flag
    put(0, 1); // frame_cropping_flag=0
    if (vui === null) {
      put(0, 1); // vui_parameters_present_flag=0
    } else {
      put(1, 1); // vui_parameters_present_flag=1
      if (extendedSar) {
        put(1, 1); put(255, 8); put(extendedSar[0], 16); put(extendedSar[1], 16);
      } else {
        put(0, 1); // aspect_ratio_info_present_flag=0
      }
      put(0, 1); // overscan_info_present_flag=0
      put(1, 1); // video_signal_type_present_flag=1
      put(5, 3); // video_format=unspecified
      put(vui.fullRange ? 1 : 0, 1);
      if (vui.primaries !== undefined) {
        put(1, 1); // colour_description_present_flag=1
        put(vui.primaries, 8); put(vui.transfer, 8); put(vui.matrix, 8);
      } else {
        put(0, 1);
      }
      put(0, 1); put(0, 1); put(0, 1); put(0, 1); put(0, 1); put(0, 1);
    }
    put(1, 1); // rbsp_stop_one_bit
    while (bits.length % 8 !== 0) bits.push(0);
    const rbsp = [];
    for (let i = 0; i < bits.length; i += 8) {
      let b = 0;
      for (let k = 0; k < 8; k++) b = (b << 1) | bits[i + k];
      rbsp.push(b);
    }
    const nal = [0x67];
    for (let i = 0, zeros = 0; i < rbsp.length; i++) {
      const b = rbsp[i];
      if (zeros === 2 && b <= 3) { nal.push(3); zeros = 0; }
      nal.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    return Uint8Array.from(nal);
  };
  const asAnnexB = (nal) => Uint8Array.from([0, 0, 0, 1, ...nal, 0, 0, 0, 1, 0x68, 0xee]);
  const asAvcc = (nal) => Uint8Array.from([1, nal[1], nal[2], nal[3], 0xff, 0xe1, nal.length >> 8, nal.length & 255, ...nal, 1, 0, 2, 0x68, 0xee]);

  // 1. With VUI (limited BT.709 and full BT.601), both Annex B and AVCC.
  const lim709 = buildSps({ vui: { fullRange: false, primaries: 1, transfer: 1, matrix: 1 } });
  const full601 = buildSps({ profile: 66, vui: { fullRange: true, primaries: 6, transfer: 6, matrix: 6 } });
  assert.deepEqual(h264SpsInfo(asAnnexB(lim709)), { interlaced: false, fullRange: false, primaries: 1, transfer: 1, matrix: 1, reorder: null });
  assert.deepEqual(h264SpsInfo(asAvcc(lim709)), { interlaced: false, fullRange: false, primaries: 1, transfer: 1, matrix: 1, reorder: null });
  assert.deepEqual(h264SpsInfo(asAnnexB(full601)), { interlaced: false, fullRange: true, primaries: 6, transfer: 6, matrix: 6, reorder: null });

  // 2. Without VUI (defaults to limited range, unspecified colour tags).
  const noVui = buildSps({ vui: null });
  assert.deepEqual(h264SpsInfo(asAnnexB(noVui)), { interlaced: false, fullRange: false, primaries: 2, transfer: 2, matrix: 2, reorder: null });

  // 3. With emulation prevention bytes (00 00 03) inside VUI Extended_SAR right before video_signal_type.
  const epbSps = buildSps({ extendedSar: [0x0000, 0x0001], vui: { fullRange: true, primaries: 1, transfer: 1, matrix: 1 } });
  let hasEpb = false;
  for (let i = 0; i + 2 < epbSps.length; i++) if (epbSps[i] === 0 && epbSps[i + 1] === 0 && epbSps[i + 2] === 3) hasEpb = true;
  assert.equal(hasEpb, true, 'test fixture must exercise 00 00 03 emulation prevention bytes');
  assert.deepEqual(h264SpsInfo(asAnnexB(epbSps)), { interlaced: false, fullRange: true, primaries: 1, transfer: 1, matrix: 1, reorder: null });

  // 4. Both mismatch directions in bridgeRangeMatches (limited vs full and full vs limited).
  assert.equal(bridgeRangeMatches({ fullRange: false }, false), true);
  assert.equal(bridgeRangeMatches({ fullRange: true }, false), false);
  assert.equal(bridgeRangeMatches({ fullRange: false }, true), false);
  assert.equal(bridgeRangeMatches({ fullRange: true }, true), true);
  assert.equal(bridgeRangeMatches(null, false), false);
});

// The headers of H.264 that encoders wrote for pictures of 640 x 360.
const HEADERS = {
  windows: { high: '6764001eac2cac0a02ff9610000003001000000303c0da08845380', main: '674d401e965605017fcb08000003000800000301e06d044229c0', baseline: '6742c01e95b0280bfe5840000003004000000f03682211b8' }, // Firefox
  linux: { high: '6764001eacd940a02ff9610000030001001e84800f162d96', main: '674d401eeca05017fcb08000000300800f4240078b16cb', baseline: '6742c01ed900a02ff9610000030001001e84800f162e48' }, // Firefox
  chrome: { high: '67640c1eac18d01405ff2cd40404181e1108d4', main: '674d4c1e8c680a02ff966a02020c0f08846a', baseline: '6742c01e8c680a02ff966a02020c0f08846a' },
  mac: { high: '2764001eac5230280bfe5c05a8101011856bdef808', main: '274d401ea9181405ff2e02d4080808c2b5ef7c04', baseline: '2742e01ea9181405ff2e02d4080808c2b5ef7c04' }, // Firefox
  safari: { high: '2764001eac5680a02ff950', main: '274d001eab405017fca8', baseline: '2742001eab405017fca8' },
};
const headerOf = (nal) => Uint8Array.from([0, 0, 0, 1, ...Buffer.from(nal, 'hex'), 0, 0, 0, 1, 0x68, 0xee]);

test('h264SpsInfo tells how many pictures may come ahead of others, where the header says it', () => {
  const said = Object.fromEntries(Object.entries(HEADERS).map(([by, all]) => [by, Object.values(all).map((nal) => h264SpsInfo(headerOf(nal)).reorder)]));
  assert.deepEqual(said, { windows: [1, 1, 0], linux: [2, 2, 0], chrome: [0, 0, 0], mac: [null, null, null], safari: [null, null, null] });
  // By x264, with all that can stand before it but the buffers of the slices; and with three B pictures of which none refers to another.
  assert.equal(h264SpsInfo(headerOf('6764001eacd940a02ff9701294000003000400000300c9898003d090007a12930c01e2c5b2c0')).reorder, 2);
  assert.equal(h264SpsInfo(headerOf('6764001eacd100a02ff97011000003000100000300328f162d12')).reorder, 1);

  const put = (bits, val, n) => { for (let i = n - 1; i >= 0; i--) bits.push(Number((BigInt(val) >> BigInt(i)) & 1n)); };
  const putUe = (bits, val) => put(bits, val + 1, 2 * Math.floor(Math.log2(val + 1)) + 1);
  const spsOf = ({ poc, chroma, timing, buffers, restriction }) => {
    const bits = [];
    put(bits, 0x4d001e, 24);
    putUe(bits, 0); putUe(bits, 0); // seq_parameter_set_id, log2_max_frame_num_minus4
    putUe(bits, poc);
    if (poc === 0) putUe(bits, 2);
    if (poc === 1) { put(bits, 0, 1); putUe(bits, 3); putUe(bits, 4); putUe(bits, 2); putUe(bits, 5); putUe(bits, 6); }
    putUe(bits, 4); put(bits, 0, 1); putUe(bits, 39); putUe(bits, 22); // references, gaps, size
    put(bits, 0b1101, 4); // frame_mbs_only, direct_8x8_inference, no cropping, VUI
    put(bits, 0b001, 3); put(bits, 0b10111, 5); put(bits, 0x060606, 24); // no shape, no overscan, colours: SMPTE 170M in full range
    put(bits, chroma ? 1 : 0, 1);
    if (chroma) { putUe(bits, 1); putUe(bits, 2); }
    put(bits, timing ? 1 : 0, 1);
    if (timing) { put(bits, 0xffffffff, 32); put(bits, 0x80000001, 32); put(bits, 1, 1); }
    for (const count of buffers) {
      put(bits, count > 0 ? 1 : 0, 1);
      if (count === 0) continue;
      putUe(bits, count - 1);
      put(bits, 0x34, 8);
      for (let i = 0; i < count; i++) { putUe(bits, 70000 + i); putUe(bits, 5); put(bits, i & 1, 1); }
      put(bits, 0b10111_10111_10111_11000, 20);
    }
    if (buffers.some((count) => count > 0)) put(bits, 1, 1);
    put(bits, 1, 1); // pic_struct_present_flag
    put(bits, restriction === null ? 0 : 1, 1);
    if (restriction !== null) { put(bits, 1, 1); for (const n of [2, 1, 11, 11, restriction, 4]) putUe(bits, n); }
    put(bits, 1, 1);
    while (bits.length % 8 !== 0) bits.push(0);
    const nal = [0x67];
    for (let i = 0, zeros = 0; i < bits.length; i += 8) {
      const b = parseInt(bits.slice(i, i + 8).join(''), 2);
      if (zeros === 2 && b <= 3) { nal.push(3); zeros = 0; }
      nal.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    return Buffer.from(nal).toString('hex');
  };
  const colours = { interlaced: false, fullRange: true, primaries: 6, transfer: 6, matrix: 6 };
  for (const poc of [0, 1, 2]) for (const chroma of [false, true]) for (const timing of [false, true]) for (const nal of [0, 1, 32]) for (const vcl of [0, 2]) for (const restriction of [null, 0, 1, 16]) {
    const header = { poc, chroma, timing, buffers: [nal, vcl], restriction };
    assert.deepEqual(h264SpsInfo(headerOf(spsOf(header))), { ...colours, reorder: poc === 2 ? 0 : restriction }, JSON.stringify(header));
  }
  // One that breaks off says no more than what is there, and never another number.
  const whole = spsOf({ poc: 0, chroma: true, timing: true, buffers: [2, 1], restriction: 3 });
  const answers = new Set();
  for (let n = 2; n < whole.length; n += 2) {
    const info = h264SpsInfo(headerOf(whole.slice(0, n)));
    if (info !== null) assert.deepEqual({ ...info, reorder: null }, { ...colours, reorder: null }, `${n / 2} bytes`);
    answers.add(info === null ? 'nothing' : info.reorder);
  }
  assert.deepEqual([...answers], ['nothing', null, 3]);
});

test('an encoder that says it puts pictures ahead of others gives way to Baseline before the first one of a film', async () => {
  const kept = ['VideoEncoder', 'VideoFrame', 'setInterval'].map((name) => [name, globalThis[name]]);
  const now = performance.now;
  const open = new Set(); // encoders and pictures that nobody closed
  let tried = [];
  let tick;
  let time = 0;
  const advance = (ms) => { time += ms; tick(); };
  let sent = [];
  let [gives, takes] = [null, /./];
  globalThis.VideoFrame = class {
    constructor(data, { codedWidth, codedHeight, timestamp }) {
      if (gives === 'no picture') throw new TypeError('As the test wants it.');
      if (data instanceof VideoFrame) assert.ok(open.has(data));
      else assert.equal(data.length, (codedWidth * codedHeight * 3) / 2);
      this.timestamp = timestamp;
      open.add(this);
    }
    close() { open.delete(this); }
  };
  globalThis.VideoEncoder = class {
    static async isConfigSupported({ codec, hardwareAcceleration = '' }) { return { supported: takes.test(`${codec} ${hardwareAcceleration}`) }; }
    encodeQueueSize = 0;
    state = 'unconfigured';
    constructor(to) { this.to = to; open.add(this); }
    configure(config) {
      tried.push(config);
      if (gives === 'no encoder') throw new TypeError('As the test wants it.');
      this.state = 'configured';
    }
    encode(frame) {
      assert.ok(open.has(frame));
      sent.push(frame.timestamp);
      this.encodeQueueSize++;
    }
    async flush() {
      if (gives === 'nothing') return new Promise(() => {});
      if (gives === 'takes four' || gives === 'slow' || gives === 'takes all' || gives === 'one out') {
        const left = Math.max(0, this.encodeQueueSize - 4);
        this.encodeQueueSize = gives === 'takes all' ? 0 : left;
        advance(100);
        advance(300);
        advance(2000); // time spent off the page must not count
        advance(300);
        if (gives === 'one out') {
          const bytes = headerOf(HEADERS.safari.high);
          this.to.output({ type: 'key', byteLength: bytes.length, copyTo: (to) => to.set(bytes) }, {});
          advance(750); // one queued, with output
        }
        if (gives === 'takes four' && left > 0) {
          advance(200);
          return new Promise(() => {});
        }
        this.encodeQueueSize = 0;
        advance(300);
        advance(800); // pictures accepted but still being encoded
        await Promise.resolve(); // let any timeout win the race with flush
        gives = HEADERS.safari.high;
      }
      this.encodeQueueSize = 0;
      if (gives === 'an error') return this.to.error(new Error('As the test wants it.'));
      const bytes = headerOf(gives);
      return this.to.output({ type: 'key', byteLength: bytes.length, copyTo: (to) => to.set(bytes) }, {});
    }
    close() { this.state = 'closed'; open.delete(this); }
  };
  const configOf = (codec, more = {}) => ({ codec, width: 1920, height: 1080, framerate: 30, bitrate: 8_000_000, latencyMode: 'quality', avc: { format: 'annexb' }, ...more });
  const [high, main] = [configOf('avc1.640028'), configOf('avc1.4d0028')];
  const asked = async (config, signal) => {
    const before = tried.length;
    const result = await inOrder(config, signal);
    assert.equal(open.size, 0, 'something was left open');
    return [result, tried.length - before];
  };
  const fresh = (what, all = /./) => { resetBrokenEncoders(); [gives, takes, tried] = [what, all, []]; };
  try {
    // Firefox on Windows says 1, on Linux 2: Baseline from the start, and a small picture says so once for all films.
    for (const by of ['windows', 'linux']) for (const [config, name] of [[high, 'high'], [main, 'main']]) {
      fresh(HEADERS[by][name]);
      assert.deepEqual(await asked(config), [{ ...config, codec: 'avc1.42e028' }, 1], `${by}, ${name}`);
      assert.deepEqual([tried[0].codec, tried[0].width, tried[0].height, tried[0].bitrate], [config.codec, 256, 256, 500_000]);
      const small = { ...config, codec: config.codec.replace('28', '1e'), width: 640, height: 100 };
      assert.deepEqual(await asked(small), [{ ...small, codec: 'avc1.42e01e' }, 0]);
      assert.equal(isBrokenEncoder(config), false);
      // A compact device discards its exporter after use. Reuse the probe, but check the next size independently.
      const engine = new Engine();
      engine.mergeEncoderMemory(readEncoderMemory());
      resetBrokenEncoders();
      seedEncoderMemory(structuredClone(engine.encoderMemory));
      assert.deepEqual(await asked(config), [{ ...config, codec: 'avc1.42e028' }, 0]);
      takes = /^avc1\.(?!42)/;
      assert.deepEqual(await asked(small), [small, 0]);
      assert.equal(isBrokenEncoder(config), false);
      engine.close();
      // Keep the original path if Baseline is unavailable, even if a second High encoder is supported.
      fresh(HEADERS[by][name], /^avc1\.(?!42)/);
      assert.deepEqual(await asked(config), [config, 1]);
      fresh(HEADERS[by][name], /prefer-software/);
      assert.deepEqual(await asked(config), [{ ...config, codec: 'avc1.42e028', hardwareAcceleration: 'prefer-software' }, 1]);
      fresh(HEADERS[by][name], / $/);
      assert.deepEqual(await asked({ ...config, hardwareAcceleration: 'prefer-software' }), [{ ...config, hardwareAcceleration: 'prefer-software' }, 1]);
    }
    // No more than the level of a small film allows.
    fresh(HEADERS.windows.high);
    await asked(configOf('avc1.64000a', { width: 98, height: 51, bitrate: 200_000 }));
    assert.deepEqual([tried[0].width, tried[0].height, tried[0].bitrate], [98, 64, 200_000]);
    // One that says it does not, or says nothing, stays the one it was.
    for (const by of ['chrome', 'mac', 'safari']) {
      fresh(HEADERS[by].high);
      assert.deepEqual([await asked(high), await asked(high)], [[high, 1], [high, 0]], by);
      const snap = readEncoderMemory();
      resetBrokenEncoders();
      seedEncoderMemory(snap);
      assert.deepEqual(await asked(high), [high, 0], by);
    }
    // So does one that fails, and the next film asks again.
    for (const how of ['an error', 'no encoder', 'no picture']) {
      fresh(how);
      const times = how === 'no picture' ? 0 : 1;
      assert.deepEqual([await asked(high), await asked(high)], [[high, times], [high, times]], how);
      gives = HEADERS.windows.high;
      assert.deepEqual(await asked(high), [{ ...high, codec: 'avc1.42e028' }, 1], how);
      assert.equal(isBrokenEncoder(high), false);
    }
    // HEVC and Baseline are not asked, nor is what is not there.
    fresh(HEADERS.windows.high);
    for (const config of [configOf('hvc1.1.6.L120.B0'), configOf('avc1.42e028'), null]) assert.deepEqual(await asked(config), [config, 0]);
    // Some encoders take four and wait for a flush. With one picture still queued the flush cannot run.
    performance.now = () => time;
    globalThis.setInterval = (work) => { tick = work; };
    for (const config of [high, main]) {
      fresh('takes four');
      sent = [];
      const baseline = { ...config, codec: 'avc1.42e028' };
      assert.deepEqual(await asked(config), [baseline, 1]);
      assert.deepEqual(sent, [0, 33333, 66667, 100000, 133333]);
      assert.equal(isBrokenEncoder(config), false);
      const known = readEncoderMemory();
      resetBrokenEncoders();
      seedEncoderMemory(known);
      assert.deepEqual(await asked(config), [baseline, 0]);
      // If Baseline cannot do this size, leave the normal fallback alone.
      takes = /^avc1[.](?!42)/;
      assert.deepEqual(await asked(config), [config, 0]);
    }
    for (const kind of ['slow', 'takes all', 'one out']) {
      fresh(kind);
      assert.deepEqual(await asked(high), [high, 1]);
      assert.equal(isBrokenEncoder(high), false);
    }
    // From one that gives nothing it goes on after four seconds, which take a fiftieth of that here, and nobody asks it again.
    fresh('nothing');
    const began = now.call(performance);
    performance.now = () => began + (now.call(performance) - began) * 50;
    globalThis.setInterval = (work, ms) => kept[2][1](work, ms / 50);
    assert.deepEqual(await asked(high), [{ ...high, codec: 'avc1.42e028' }, 1]);
    assert.equal(isBrokenEncoder(high), true);
    assert.equal((await encoderFor({ width: 1920, height: 1080, fps: 30, bitRate: 8e6 })).codec, 'avc1.42e028');
    assert.deepEqual(await asked(high), [{ ...high, codec: 'avc1.42e028' }, 0]);
    // Who cancels meanwhile hears so, and it says nothing about the encoder.
    for (const late of [false, true]) {
      fresh('nothing');
      const stop = new AbortController();
      const asking = asked(high, stop.signal);
      if (late) await new Promise((resolve) => setTimeout(resolve, 5));
      stop.abort(new Error('enough'));
      await assert.rejects(asking, /enough/);
      assert.equal(open.size, 0, 'something was left open');
      assert.equal(isBrokenEncoder(high), false);
    }
  } finally {
    resetBrokenEncoders();
    delete performance.now;
    for (const [name, was] of kept) if (was === undefined) delete globalThis[name]; else globalThis[name] = was;
  }
});

test('the pictures behind a cut never go from the decoder to the encoder of a browser as RGB', async () => {
  const names = ['VideoEncoder', 'VideoDecoder', 'VideoFrame', 'EncodedVideoChunk'];
  const before = names.map((name) => globalThis[name]);
  const key = Uint8Array.of(0, 0, 0, 1, 103, 100, 0, 40, 172, 236, 10, 2, 250, 106, 2, 2, 2, 4, 0, 0, 0, 1, 104, 238); // (a key picture's SPS in limited range)
  let format;
  globalThis.VideoFrame = class { close() {} };
  globalThis.EncodedVideoChunk = class {};
  globalThis.VideoEncoder = class {
    encodeQueueSize = 0;
    constructor({ output }) { this.output = output; }
    configure() {}
    encode() { this.output({ type: 'key', byteLength: key.length, copyTo: (to) => to.set(key) }, {}); }
    async flush() {}
    close() {}
  };
  globalThis.VideoDecoder = class {
    constructor({ output }) { this.output = output; }
    configure() {}
    decode() { this.output({ format, colorSpace: { fullRange: false }, close() {} }); }
    async flush() {}
    close() {}
  };
  try {
    // Firefox gives RGB, and by which matrix its encoder makes YUV of that depends on the system. A picture without a format lies on the graphics card.
    for (const [name, by] of [['BGRX', 'ffmpeg'], ['RGBA', 'ffmpeg'], ['I420', 'browser'], ['NV12', 'browser'], [null, 'browser']]) {
      format = name;
      const ff = {};
      for (const [matrix, height] of [[1, 1080], [1, 360], [6, 1080], [6, 360], [2, 1080], [2, 360], [1, 1080]]) {
        const stream = { width: 640, height, matrix, primaries: 1, transfer: 1, fullRange: false };
        assert.equal(await probeBridgeFullRange(ff, 'h264', { codec: 'avc1.640028', width: 640, height }, stream, {}), by, `${name}, matrix ${matrix}, ${height} lines`);
      }
    }
  } finally {
    names.forEach((name, i) => { if (before[i] === undefined) delete globalThis[name]; else globalThis[name] = before[i]; });
  }
});

test('hevcSpsInfo, normalizeBridgeChunk, and bridgeEncoderFor handle 8-bit SDR HEVC and HVCC-to-Annex-B bridges', async () => {
  const hvccLim = Uint8Array.from([1,33,96,0,0,0,176,0,0,0,0,0,60,240,0,252,253,248,248,0,0,15,3,160,0,1,0,23,64,1,12,1,255,255,33,96,0,0,3,0,176,0,0,3,0,0,3,0,60,60,9,161,0,1,0,30,66,1,1,33,96,0,0,3,0,176,0,0,3,0,0,3,0,60,160,8,8,9,22,115,228,145,34,111,229,193,162,0,1,0,8,68,1,192,37,47,5,50,64]);
  const hvccFull = Uint8Array.from([1,33,96,0,0,0,176,0,0,0,0,0,60,240,0,252,253,248,248,0,0,15,3,160,0,1,0,23,64,1,12,1,255,255,33,96,0,0,3,0,176,0,0,3,0,0,3,0,60,60,9,161,0,1,0,32,66,1,1,33,96,0,0,3,0,176,0,0,3,0,0,3,0,60,160,8,8,9,22,115,228,145,34,111,229,196,216,2,162,0,1,0,8,68,1,192,37,47,5,50,64]);
  const lim = hevcSpsInfo(hvccLim);
  const full = hevcSpsInfo(hvccFull);
  assert.deepEqual(lim, { profile: 1, level: 60, chromaFormat: 1, bitDepth: 8, maxDpb: 3, maxReorder: 0, interlaced: false, fullRange: false, primaries: 2, transfer: 2, matrix: 2 });
  assert.deepEqual(full, { profile: 1, level: 60, chromaFormat: 1, bitDepth: 8, maxDpb: 3, maxReorder: 0, interlaced: false, fullRange: true, primaries: 2, transfer: 2, matrix: 2 });

  // HEVC SPS with sub-layer profile/level flags and MSB=1 in both 32-bit sub-layer words must not return null (signed << 1 regression).
  const buildHevcSubLayerSps = () => {
    const bits = [];
    const put = (val, n) => { for (let i = n - 1; i >= 0; i--) bits.push((val >>> i) & 1); };
    const putUe = (val) => {
      const code = val + 1;
      const len = Math.floor(Math.log2(code)) + 1;
      for (let i = 0; i < len - 1; i++) bits.push(0);
      put(code, len);
    };
    put(0, 4); // sps_video_parameter_set_id
    put(2, 3); // sps_max_sub_layers_minus1 = 2
    put(1, 1); // sps_temporal_id_nesting_flag
    // general profile_tier_level
    put(0, 2); put(0, 1); put(1, 5); // space=0, tier=0, profile=Main(1)
    put(0x6000, 16); put(0x0000, 16); // general_profile_compatibility_flag
    put(1, 1); put(0, 1); put(0, 2); put(0, 22); put(0, 22); // progressive, !interlaced, 46 constraint bits
    put(93, 8); // general_level_idc = L3.1 (93)
    // sub_layer_profile_present_flag / sub_layer_level_present_flag for i = 0, 1
    put(1, 1); put(1, 1); // sub-layer 0: both present
    put(0, 1); put(0, 1); // sub-layer 1: neither present
    put(0, 2 * (8 - 2)); // reserved_zero_2bits[2..7]
    // sub_layer 0 profile (11 bytes = 24 + 32 + 32 bits, with MSB=1 in BOTH 32-bit chunks) + level (8 bits)
    put(0x010000, 24);
    put(0x8000, 16); put(0x0001, 16); // MSB=1 in first 32-bit word
    put(0x8000, 16); put(0x0002, 16); // MSB=1 in second 32-bit word
    put(60, 8); // sub_layer_level_idc[0]
    putUe(0); // sps_seq_parameter_set_id
    putUe(1); // chroma_format_idc = 4:2:0
    putUe(320); putUe(180); // width, height
    put(0, 1); // conformance_window_flag
    putUe(0); putUe(0); putUe(4); // bit_depth_luma_minus8, chroma, log2_max_pic_order_cnt_lsb_minus4
    put(0, 1); // sps_sub_layer_ordering_info_present_flag = 0
    putUe(3); putUe(1); putUe(0); // max_dec_pic_buffering_minus1=3 (maxDpb=4), max_num_reorder_pics=1, max_latency=0
    putUe(0); putUe(0); putUe(0); putUe(0); putUe(0); putUe(0); // coding block / transform sizes
    put(0, 1); // scaling_list_enabled_flag
    put(0, 1); put(0, 1); put(0, 1); // amp, sao, pcm
    putUe(0); // num_short_term_ref_pic_sets
    put(0, 1); put(0, 1); put(0, 1); // long_term, temporal_mvp, strong_intra
    put(1, 1); // vui_parameters_present_flag
    put(0, 1); put(0, 1); // aspect_ratio, overscan
    put(1, 1); put(5, 3); put(0, 1); put(1, 1); put(1, 8); put(1, 8); put(1, 8); // video_signal_type: limited BT.709
    put(0, 1); put(0, 1); put(0, 1); // chroma_loc_info, neutral_chroma, field_seq
    put(1, 1); // rbsp_stop_one_bit
    while (bits.length % 8 !== 0) bits.push(0);
    const rbsp = [];
    for (let i = 0; i < bits.length; i += 8) {
      let b = 0;
      for (let k = 0; k < 8; k++) b = (b << 1) | bits[i + k];
      rbsp.push(b);
    }
    const nal = [0x42, 0x01]; // HEVC SPS NAL header (type 33)
    let zeros = 0;
    for (const b of rbsp) {
      if (zeros === 2 && b <= 3) { nal.push(3); zeros = 0; }
      nal.push(b);
      zeros = b === 0 ? zeros + 1 : 0;
    }
    return Uint8Array.from([0, 0, 0, 1, ...nal]);
  };
  assert.deepEqual(hevcSpsInfo(buildHevcSubLayerSps()), {
    profile: 1, level: 93, chromaFormat: 1, bitDepth: 8, maxDpb: 4, maxReorder: 1,
    interlaced: false, fullRange: false, primaries: 1, transfer: 1, matrix: 1,
  });

  // Open-GOP HEVC: a non-keyframe cut on piece 0 gets a head bridge, so planCopy must re-query edgeCode=2 (clean IDR/BLA)
  // rather than planning copyStartUs on an Open-GOP CRA keyframe that copy_video rejects after a bridge.
  const prevVE = globalThis.VideoEncoder;
  const prevVF = globalThis.VideoFrame;
  const prevEVC = globalThis.EncodedVideoChunk;
  const cutCalls = [];
  const annexbLim = normalizeBridgeChunk('hevc', Uint8Array.from([0, 0, 0, 4, 38, 1, 0xaa, 0xbb]), true, hvccLim);
  globalThis.VideoFrame = class FakeVF { close() {} };
  globalThis.EncodedVideoChunk = class FakeEVC {};
  globalThis.VideoEncoder = class FakeVE {
    static async isConfigSupported(cfg) { return { supported: cfg.codec.startsWith('hvc1.1.6.') && cfg.hevc?.format === 'annexb' }; }
    constructor({ output }) { this._out = output; this.state = 'unconfigured'; this.encodeQueueSize = 0; }
    configure() { this.state = 'configured'; }
    encode() {
      this._out({ type: 'key', byteLength: annexbLim.byteLength, copyTo: (dst) => dst.set(annexbLim) }, {});
    }
    async flush() {}
    close() { this.state = 'closed'; }
  };
  try {
    const ffFake = {
      openReader() {
        return {
          cut(_idx, atUs, edgeCode) {
            cutCalls.push({ atUs, edgeCode });
            if (edgeCode === 0) return { answer: CUT.NO, nearest: [8_000_000, 10_000_000] };
            // edgeCode 1 allows CRA (2s); edgeCode 2 requires clean IDR/BLA (6s).
            if (edgeCode === 1) return { answer: CUT.NO, nearest: [0, 2_000_000] };
            return { answer: CUT.NO, nearest: [0, 6_000_000] };
          },
          bytes() { return null; },
          close() {},
        };
      },
    };
    const info = {
      video: 0, audio: null, durationUs: 12_000_000, missing: null,
      streams: [{ codec: 'hevc', width: 320, height: 180, pixelFormat: 'yuv420p', hdr: false, fullRange: false, fpsNum: 30, fpsDen: 1, bitRate: 1_000_000, sarNum: 1, sarDen: 1, primaries: 1, matrix: 1 }],
    };
    const edit = complete({ parts: [{ startUs: 500_000, endUs: 10_500_000 }] }, 12_000_000);
    const p = await planCopy(ffFake, {
      blob: { size: 1_500_000 }, info, config: { depth: 8, transfer: 1, description: hvccLim },
      edit, size: { width: 320, height: 180, fpsNum: 30, fpsDen: 1, bitRate: 2_000_000 }, sound: false, prefer: { decode: 'ffmpeg' },
    });
    assert.equal(p.possible, true);
    assert.equal(p.runs[0].copyStartUs, 6_000_000, 'piece 0 head bridge must end at clean IDR (edgeCode=2), not CRA (edgeCode=1)');
    assert.equal(p.runs[0].copyEndUs, 8_000_000);
    assert.ok(cutCalls.some((c) => c.atUs === 500_000 && c.edgeCode === 2), `expected edgeCode=2 query, saw ${JSON.stringify(cutCalls)}`);
  } finally {
    globalThis.VideoEncoder = prevVE;
    globalThis.VideoFrame = prevVF;
    globalThis.EncodedVideoChunk = prevEVC;
  }

  // HVCC length-prefixed keyframe + hvcC description normalizes cleanly to Annex B (VPS + SPS + PPS + IDR).
  const hvccKey = Uint8Array.from([0, 0, 0, 4, 38, 1, 0xaa, 0xbb]);
  const annexbKey = normalizeBridgeChunk('hevc', hvccKey, true, hvccLim);
  assert.deepEqual([...annexbKey.subarray(0, 4)], [0, 0, 0, 1]);
  assert.deepEqual(hevcSpsInfo(annexbKey), lim);
  assert.deepEqual([...annexbKey.subarray(annexbKey.length - 8)], [0, 0, 0, 1, 38, 1, 0xaa, 0xbb]);
  // HVCC non-keyframe converts length prefix to Annex B without prepending VPS/SPS/PPS.
  const hvccDelta = Uint8Array.from([0, 0, 0, 4, 2, 1, 0x11, 0x22]);
  assert.deepEqual([...normalizeBridgeChunk('hevc', hvccDelta, false, hvccLim)], [0, 0, 0, 1, 2, 1, 0x11, 0x22]);
  // HVCC 256..511 byte NALU starts with 00 00 01 <low-byte>, which must NOT be mistaken for a 3-byte Annex B start code!
  const hvcc470 = new Uint8Array(4 + 470);
  hvcc470[0] = 0; hvcc470[1] = 0; hvcc470[2] = 1; hvcc470[3] = 0xd6;
  hvcc470[4] = 2; hvcc470[5] = 1; hvcc470[6] = 0xe0;
  const norm470 = normalizeBridgeChunk('hevc', hvcc470, false, hvccLim);
  assert.equal(norm470.length, 4 + 470);
  assert.deepEqual([...norm470.subarray(0, 7)], [0, 0, 0, 1, 2, 1, 0xe0]);
  // Already Annex B passes through untouched.
  const alreadyAnnexB = Uint8Array.from([0, 0, 0, 1, 64, 1, 0, 0, 0, 1, 66, 1]);
  assert.equal(normalizeBridgeChunk('hevc', alreadyAnnexB, true, hvccLim), alreadyAnnexB);

  // bridgeEncoderFor supports 8-bit SDR HEVC (preferring annexb, falling back to hevc format) and rejects 10-bit / HDR.
  globalThis.VideoEncoder = {
    isConfigSupported: async (cfg) => ({
      supported: cfg.codec.startsWith('hvc1.1.6.') && cfg.hevc?.format === 'hevc',
    }),
  };
  try {
    const hevcStream = { codec: 'hevc', width: 1920, height: 1080, pixelFormat: 'yuv420p', hdr: false };
    const cfg = await bridgeEncoderFor(hevcStream, { depth: 8, transfer: 1, description: hvccLim }, { fps: 30, bitRate: 6_000_000 });
    assert.equal(cfg.codec, 'hvc1.1.6.L120.B0');
    assert.deepEqual([cfg.width, cfg.height, cfg.latencyMode, cfg.hevc.format], [1920, 1080, 'quality', 'hevc']);
    assert.equal(await bridgeEncoderFor(hevcStream, { depth: 10, transfer: 1, description: hvccLim }, { fps: 30, bitRate: 6_000_000 }), null);
    assert.equal(await bridgeEncoderFor(hevcStream, { depth: 8, transfer: 16, description: hvccLim }, { fps: 30, bitRate: 6_000_000 }), null);
    assert.equal(await bridgeEncoderFor({ ...hevcStream, pixelFormat: 'yuv420p10le' }, { depth: 8, transfer: 1, description: hvccLim }, { fps: 30, bitRate: 6_000_000 }), null);

    // Remembering a broken HEVC HW encoder collapses tier/level/constraints to profile so later exports skip straight to software, then null.
    rememberBrokenEncoder({ codec: 'hvc1.1.6.L90.B0', latencyMode: 'quality' });
    const swCfg = await bridgeEncoderFor(hevcStream, { depth: 8, transfer: 1, description: hvccLim }, { fps: 30, bitRate: 6_000_000 });
    assert.equal(swCfg?.hardwareAcceleration, 'prefer-software');
    rememberBrokenEncoder({ codec: 'hev1.1.6.H150.90', hardwareAcceleration: 'prefer-software', latencyMode: 'quality' });
    assert.equal(await bridgeEncoderFor(hevcStream, { depth: 8, transfer: 1, description: hvccLim }, { fps: 30, bitRate: 6_000_000 }), null);
  } finally {
    resetBrokenEncoders();
    delete globalThis.VideoEncoder;
  }
});

test('48000 samples a second become 16000 in their places, without what 16000 cannot hold, however they come in pieces', () => {
  const thinned = (hz, size, count = 4800) => {
    const thinner = new Thinner(new Float32Array(count / 3));
    const all = Float32Array.from({ length: count }, (_, i) => Math.sin((2 * Math.PI * hz * i) / 48_000));
    for (let at = 0; at < count; at += size) thinner.take(all.subarray(at, at + size));
    thinner.end();
    assert.equal(thinner.made, count / 3);
    return thinner.out;
  };
  const middle = (out) => out.subarray(50, -50);
  for (const hz of [100, 1000, 6000]) {
    const off = thinned(hz, 1024).map((v, i) => Math.abs(v - Math.sin((2 * Math.PI * hz * i) / 16_000)));
    assert.ok(Math.max(...middle(off)) < 0.01, `${hz} Hz: ${Math.max(...middle(off))}`);
  }
  for (const hz of [9000, 12_000, 15_000, 20_000]) assert.ok(Math.max(...middle(thinned(hz, 1024)).map(Math.abs)) < 0.01, `${hz} Hz`);
  for (const size of [1, 7, 100, 4800]) assert.deepEqual(thinned(1000, size), thinned(1000, 1024), `pieces of ${size}`);
});

test('reading samples ends when it is told to, and lets go of what it read from', async () => {
  const stop = new AbortController();
  let closed = 0;
  const until = performance.now() + 1000; // (long enough that it has to stop before its end)
  const job = { pullSound: () => performance.now() < until && null, step: () => {}, close: () => closed++ };
  const reads = samplesOf({ openJob: () => job }, { blob: null }, { startUs: 0, endUs: 1e6, signal: stop.signal, breathe: async () => stop.abort(new Error('enough')) });
  await assert.rejects(reads, /enough/);
  assert.equal(closed, 1);
});

test('StallWatch detects stalled encoders while ignoring slow progress and background gaps', () => {
  // Under 8 fed frames, does not stall until flushing.
  const w1 = new StallWatch();
  for (let i = 0; i < 7; i++) w1.fed(i + 1, i * 100);
  for (let t = 1000; t <= 10_000; t += 500) assert.equal(w1.tick(7, t), false);
  w1.flushing(7, 10_500);
  for (let t = 11_000; t <= 14_000; t += 500) assert.equal(w1.tick(7, t), false);
  assert.equal(w1.tick(7, 14_500), true);

  // Queue full (>= 8) with no output for 4s of active time -> stalled; queue drop resets clock.
  const w2 = new StallWatch();
  for (let i = 0; i < 9; i++) w2.fed(i + 1, 0);
  for (let t = 500; t <= 3500; t += 500) assert.equal(w2.tick(9, t), false);
  // Queue drops from 9 to 8 -> resets clock, then stalls 4s later while still >= 8.
  assert.equal(w2.tick(8, 4000), false);
  assert.equal(w2.stalled, false);
  for (let t = 4500; t <= 7500; t += 500) assert.equal(w2.tick(8, t), false);
  assert.equal(w2.tick(8, 8000), true);

  // Slow input (e.g. decoder seeking across a long GOP): fed 30, emitted 28, queue empty, 6s idle -> MUST NOT stall.
  const wSlow = new StallWatch();
  for (let i = 0; i < 30; i++) wSlow.fed(1, i * 10);
  for (let i = 0; i < 28; i++) wSlow.out(0, 300 + i * 10);
  for (let t = 1000; t <= 7000; t += 500) assert.equal(wSlow.tick(0, t), false);
  assert.equal(wSlow.stalled, false);

  // Broken encoder that drains encodeQueueSize to 0 without emitting (>= 30 unemitted) -> stalls at 4s.
  const wDrain = new StallWatch();
  for (let i = 0; i < 30; i++) wDrain.fed(0, 0);
  for (let t = 500; t <= 3500; t += 500) assert.equal(wDrain.tick(0, t), false);
  assert.equal(wDrain.tick(0, 4000), true);

  // Flushing hangs even after all frames were already emitted -> still stalls at 4s.
  const wFlushAll = new StallWatch();
  for (let i = 0; i < 4; i++) {
    wFlushAll.fed(1, i * 10);
    wFlushAll.out(0, i * 10 + 5);
  }
  wFlushAll.flushing(0, 100);
  for (let t = 600; t <= 3600; t += 500) assert.equal(wFlushAll.tick(0, t), false);
  assert.equal(wFlushAll.tick(0, 4100), true);

  // Background gap (> 1.5s between ticks, e.g. 20s) resets clock from scratch.
  const w3 = new StallWatch();
  for (let i = 0; i < 8; i++) w3.fed(i + 1, 0);
  for (let t = 500; t <= 3500; t += 500) assert.equal(w3.tick(8, t), false);
  assert.equal(w3.tick(8, 23_500), false);
  assert.equal(w3.stalled, false);
  for (let t = 24_000; t <= 27_000; t += 500) assert.equal(w3.tick(8, t), false);
  assert.equal(w3.tick(8, 27_500), true);
});

test('StallWatch lets an encoder look ahead, and still finds one that has stopped', () => {
  // As the pump feeds: the next one as soon as one is taken, so the queue always reads 8. `take(n, ms)`: n more taken, one each `ms`, ticks between.
  const fill = (options) => {
    const w = new StallWatch(options);
    let [now, next, fed] = [0, 500, 0];
    let isStalled = false;
    const until = (t, queue) => {
      for (; next <= t; next += 500) isStalled ||= w.tick(queue, next);
      now = t;
    };
    const take = (n, ms) => {
      for (let i = 0; i < n; i++) {
        until(now + ms, 8);
        w.fed(8, now);
        fed++;
      }
    };
    for (; fed < 8; fed++) w.fed(fed + 1, 0);
    return { w, take, until, at: () => now, isStalled: () => isStalled };
  };
  // Slow and far ahead: 50 taken in 8 s and none given.
  const slow = fill();
  slow.take(50, 160);
  assert.equal(slow.isStalled(), false);
  // From then on it takes none: found after 4 s, as before.
  slow.until(slow.at() + 3400, 8);
  assert.equal(slow.isStalled(), false);
  slow.until(slow.at() + 1200, 8);
  assert.equal(slow.isStalled(), true);

  // One that takes whatever it gets and gives nothing is found too, only later.
  const greedy = fill();
  greedy.take(100, 160);
  assert.equal(greedy.isStalled(), false);
  greedy.take(40, 160);
  assert.equal(greedy.isStalled(), true);

  // Once it gave one, taking more is no sign of life any longer.
  const gaveOne = fill();
  gaveOne.take(4, 160);
  gaveOne.w.out(8, gaveOne.at());
  gaveOne.take(40, 160);
  assert.equal(gaveOne.isStalled(), true);

  // It holds 50 all the time, and waits for a decoder that is on its way to a far picture: not stalled.
  const far = new StallWatch();
  for (let i = 0; i < 50; i++) far.fed(0, i * 10);
  for (let i = 0; i < 40; i++) {
    far.out(0, 500 + i * 10);
    far.fed(0, 505 + i * 10);
  }
  for (let t = 1000; t <= 9000; t += 500) assert.equal(far.tick(0, t), false);
  // 30 more without one of them given: stalled.
  for (let i = 0; i < 30; i++) far.fed(0, 9010);
  for (let t = 9500; t <= 12_500; t += 500) assert.equal(far.tick(0, t), false);
  assert.equal(far.tick(0, 13_000) || far.tick(0, 13_500), true);

  // The last ones are given when all of them are done: half a second for each on top of the 4 s.
  const last = new StallWatch();
  for (let i = 0; i < 50; i++) last.fed(0, i * 10);
  last.flushing(0, 1000);
  for (let t = 1500; t <= 29_500; t += 500) assert.equal(last.tick(0, t), false);
  assert.equal(last.tick(0, 30_000), true);
});

test('a video encoder that saves all its pictures for flush cannot hold up denoised sound', async () => {
  const { VideoEncoder, VideoFrame } = globalThis;
  const size = { width: 16, height: 16, fpsNum: 1, fpsDen: 1 };
  const planes = [{ offset: 0, stride: 16 }, { offset: 256, stride: 8 }, { offset: 320, stride: 8 }];
  const seconds = 12;
  const stream = { ...size, primaries: 1, matrix: 1 };
  const source = { stream, info: { video: 0, audio: 1, missing: null, streams: [stream, {}] }, denoisedBlob: {}, decoder: null, sound: true };
  let given = 0, written = 0, read = 0, mixed = 0, rounds = 0;
  const job = {
    step: () => STEP.DONE,
    pull() {
      assert.ok(mixed <= 48000, 'denoised sound ran ahead before the browser had all the pictures');
      return given < seconds ? { number: given++, planes, matrix: 1 } : false;
    },
    writePacket: () => written++,
    positionUs: () => written * S,
    pushSound: (piece) => { mixed += piece[0].length; },
    finish() {},
    close() {},
  };
  const wav = {
    pullSound() {
      if (read === seconds * 48000) return false;
      read += 4800;
      assert.ok(read - mixed <= 48000, 'kept more than a second of unmixed speech');
      return [new Float32Array(4800), new Float32Array(4800)];
    },
    close() {},
  };
  const ff = { heap: new Uint8Array(384), memoryBytes: 384, openJob: (file) => file === source.denoisedBlob ? wav : job };
  const output = { settle() { assert.ok(++rounds < 50, 'waiting for sound before flushing the pictures'); } };
  globalThis.VideoFrame = class {
    constructor(data, init) { this.timestamp = init.timestamp; }
    close() {}
  };
  globalThis.VideoEncoder = class {
    encodeQueueSize = 0;
    held = [];
    constructor({ output }) { this.output = output; }
    configure() {}
    encode({ timestamp }) { this.held.push(timestamp); }
    async flush() {
      for (const timestamp of this.held) this.output({ timestamp, byteLength: 1, copyTo() {} });
    }
    close() {}
  };
  try {
    const edit = complete({ denoise: true }, seconds * S);
    const options = { inputs: [source], ofPart: () => 0, joined: false, stream, output, edit, size };
    await transcode(ff, { ...options, encoder: {} });
    assert.equal(written, seconds);
    assert.equal(mixed, seconds * 48000);

    // FFmpeg encodes in step(). It must not get the whole WAV while still on the first picture.
    written = read = mixed = rounds = 0;
    job.step = () => {
      assert.ok(mixed <= (written + 1) * 48000, 'denoised sound ran ahead of the pictures');
      return ++written === seconds ? STEP.DONE : STEP.MORE;
    };
    await transcode(ff, { ...options, encoder: null });
    assert.equal(written, seconds);
    assert.equal(mixed, seconds * 48000);
  } finally {
    globalThis.VideoEncoder = VideoEncoder;
    globalThis.VideoFrame = VideoFrame;
  }
});

test('transcode switches encoder on stall and remembers working config across exports', async () => {
  const prevVE = globalThis.VideoEncoder;
  const prevVF = globalThis.VideoFrame;
  resetBrokenEncoders();

  class FakeVideoFrame {
    constructor(data, init) {
      this.timestamp = init.timestamp;
      this.duration = init.duration;
      this.closed = false;
    }
    close() { this.closed = true; }
  }

  const makeMockFf = (frameCount) => {
    const w = 320;
    const h = 180;
    const heap = new Uint8Array((w * h * 3) / 2);
    const planes = [
      { offset: 0, stride: w },
      { offset: w * h, stride: w / 2 },
      { offset: w * h + (w * h) / 4, stride: w / 2 },
    ];
    return {
      memoryBytes: 1024,
      heap,
      openJob() {
        let stepped = 0;
        let pulled = 0;
        const written = [];
        return {
          overlay() {},
          step() { return stepped++ === 0 ? STEP.MORE : STEP.DONE; },
          pull() {
            if (pulled < frameCount) return { number: pulled++, planes, matrix: 1 };
            return false;
          },
          writePacket(bytes, number, key) { written.push({ bytes, number, key }); },
          positionUs() { return (written.length / Math.max(1, frameCount)) * 1e6; },
          finish() {
            if (written.length !== frameCount) throw new Error(`expected ${frameCount}, got ${written.length}`);
          },
          close() {},
        };
      },
    };
  };

  const runWithRetry = async ({ frameCount, stallOpts }) => {
    const size = { width: 320, height: 180, fpsNum: 30, fpsDen: 1 };
    const edit = complete({ parts: [{ startUs: 0, endUs: 1e6 }] }, 1e6);
    const inputs = [{ blob: null, info: { video: 0, missing: null, streams: [{ width: 320, height: 180, primaries: 1, matrix: 1 }] }, stream: { width: 320, height: 180, primaries: 1, matrix: 1 }, decoder: null, sound: false, number: 1 }];
    let encoder = await encoderFor({ width: 320, height: 180, fps: 30, bitRate: 1_000_000 });
    let firstBroken = null;
    const tried = [];
    let stalledCount = 0;
    for (;;) {
      tried.push(encoder?.codec ?? 'ffmpeg');
      const ff = makeMockFf(frameCount);
      const output = { settle: () => null };
      try {
        const res = await transcode(ff, {
          inputs, ofPart: () => 0, joined: false, stream: inputs[0].stream, output, edit, size, encoder, sound: false, stall: stallOpts,
        });
        if (firstBroken !== null && encoder !== null) rememberGoodEncoder(firstBroken, encoder);
        return { res, tried, stalledCount };
      } catch (error) {
        if (error.outside === 'encode' && encoder !== null) {
          if (error.stalled) {
            stalledCount++;
            rememberBrokenEncoder(encoder);
            firstBroken ??= encoder;
          }
          encoder = await nextEncoder(encoder);
          continue;
        }
        throw error;
      }
    }
  };

  let mode = 'none';
  let clockMs = 0;
  let configured = [];
  let closedCount = 0;

  class FakeVideoEncoder {
    static async isConfigSupported(cfg) {
      return { supported: /^avc1\.(6400|4d00|42e0)/.test(cfg.codec) };
    }
    constructor({ output, error }) {
      this._output = output;
      this._error = error;
      this.state = 'unconfigured';
      this.encodeQueueSize = 0;
      this._fed = 0;
      this._timers = [];
    }
    configure(cfg) {
      this.cfg = cfg;
      this.state = 'configured';
      configured.push(cfg.codec);
    }
    _emit(ts, key) {
      if (this.state === 'closed') return;
      this.encodeQueueSize = Math.max(0, this.encodeQueueSize - 1);
      this._output({
        byteLength: 4,
        timestamp: ts,
        type: key ? 'key' : 'delta',
        copyTo: (dst) => dst.set([0, 0, 0, 1]),
      });
      this.ondequeue?.();
    }
    encode(frame, { keyFrame }) {
      const ts = frame.timestamp;
      this._fed++;
      this.encodeQueueSize++;
      const isHigh = this.cfg.codec.startsWith('avc1.6400');
      if (isHigh && mode === 'zero-output') return;
      if (isHigh && mode === 'half-stall') {
        if (this._fed <= 4) queueMicrotask(() => this._emit(ts, keyFrame));
        return;
      }
      if (isHigh && mode === 'flush-hang') return;
      if (mode === 'slow') {
        const t = setTimeout(() => this._emit(ts, keyFrame), 25);
        this._timers.push(t);
        return;
      }
      if (mode === 'background-gap') {
        const t = setTimeout(() => this._emit(ts, keyFrame), 45);
        this._timers.push(t);
        return;
      }
      queueMicrotask(() => this._emit(ts, keyFrame));
    }
    flush() {
      const isHigh = this.cfg.codec.startsWith('avc1.6400');
      if (isHigh && (mode === 'zero-output' || mode === 'half-stall' || mode === 'flush-hang')) {
        return new Promise(() => {}); // hangs forever
      }
      return new Promise((resolve) => {
        const check = () => {
          if (this.state === 'closed' || this.encodeQueueSize === 0) resolve();
          else setTimeout(check, 5);
        };
        check();
      });
    }
    close() {
      this.state = 'closed';
      closedCount++;
      for (const t of this._timers) clearTimeout(t);
      this._timers = [];
    }
  }

  globalThis.VideoEncoder = FakeVideoEncoder;
  globalThis.VideoFrame = FakeVideoFrame;
  try {
    // 1) Zero output -> stalls, closes broken High encoder, switches to Baseline + quality, succeeds.
    resetBrokenEncoders();
    configured = [];
    closedCount = 0;
    mode = 'zero-output';
    const r1 = await runWithRetry({ frameCount: 12, stallOpts: { tickMs: 15, limitMs: 60, gapMs: 200 } });
    assert.equal(r1.res.encodedBy, 'browser');
    assert.equal(r1.stalledCount, 1);
    assert.equal(r1.tried.length, 2);
    assert.match(r1.tried[0], /^avc1\.6400/);
    assert.match(r1.tried[1], /^avc1\.42e0/);
    assert.ok(closedCount >= 2, 'broken encoder must be closed');

    // 6) Second export remembers broken High and starts directly with Baseline + quality.
    const r6 = await runWithRetry({ frameCount: 12, stallOpts: { tickMs: 15, limitMs: 60, gapMs: 200 } });
    assert.equal(r6.stalledCount, 0);
    assert.equal(r6.tried.length, 1);
    assert.match(r6.tried[0], /^avc1\.42e0/);

    // 2) Emits half then stops -> stalls, switches to Baseline + quality, succeeds cleanly.
    resetBrokenEncoders();
    mode = 'half-stall';
    const r2 = await runWithRetry({ frameCount: 16, stallOpts: { tickMs: 15, limitMs: 60, gapMs: 200 } });
    assert.equal(r2.stalledCount, 1);
    assert.equal(r2.tried.length, 2);
    assert.match(r2.tried[1], /^avc1\.42e0/);

    // 3) Slow but steady output -> must NOT switch encoder.
    resetBrokenEncoders();
    mode = 'slow';
    const r3 = await runWithRetry({ frameCount: 12, stallOpts: { tickMs: 15, limitMs: 120, gapMs: 200 } });
    assert.equal(r3.stalledCount, 0);
    assert.equal(r3.tried.length, 1);
    assert.match(r3.tried[0], /^avc1\.6400/);

    // 4) Backgrounded for 20s then resumes -> gap resets stall timer, must NOT switch encoder.
    resetBrokenEncoders();
    mode = 'background-gap';
    clockMs = 0;
    let ticks = 0;
    const fakeNow = () => {
      ticks++;
      if (ticks === 4) clockMs += 20_000; // simulate 20s background sleep
      else clockMs += 20;
      return clockMs;
    };
    const r4 = await runWithRetry({ frameCount: 10, stallOpts: { tickMs: 15, limitMs: 120, gapMs: 1500, now: fakeNow } });
    assert.equal(r4.stalledCount, 0);
    assert.equal(r4.tried.length, 1);
    assert.match(r4.tried[0], /^avc1\.6400/);

    // 5) Fewer than 8 frames fed, flush() never returns -> stalls during flush and switches to Baseline.
    resetBrokenEncoders();
    mode = 'flush-hang';
    const r5 = await runWithRetry({ frameCount: 4, stallOpts: { tickMs: 15, limitMs: 60, gapMs: 200 } });
    assert.equal(r5.stalledCount, 1);
    assert.equal(r5.tried.length, 2);
    assert.match(r5.tried[0], /^avc1\.6400/);
    assert.match(r5.tried[1], /^avc1\.42e0/);
  } finally {
    resetBrokenEncoders();
    globalThis.VideoEncoder = prevVE;
    globalThis.VideoFrame = prevVF;
  }
});

test('copyPictures completes cleanly and closes its job in finally', async () => {
  let closed = 0;
  let finished = 0;
  const ff = {
    memoryBytes: 2048,
    openJob() {
      return {
        enablePrefetch() {},
        step() { return STEP.DONE; },
        positionUs() { return 0; }, // (asked for once the export has gone on for 100 ms, on a slow machine even here)
        settleInputs() { return null; },
        finish() { finished++; },
        videoFrames() { return { bridge: 0, copied: 30, muxed: 30 }; },
        close() { closed++; },
      };
    },
  };
  const info = { video: 0, audio: null, missing: null, durationUs: 1e6, streams: [{ width: 320, height: 180, fpsNum: 30, fpsDen: 1, primaries: 1, matrix: 1 }] };
  const edit = complete({ parts: [{ startUs: 0, endUs: 1e6 }] }, 1e6);
  const res = await copyPictures(ff, {
    blob: null, info, output: { settle: () => null }, edit,
    size: { width: 320, height: 180, fpsNum: 30, fpsDen: 1 },
    copy: COPY.ALL, sound: false,
  });
  assert.equal(finished, 1);
  assert.equal(closed, 1);
  assert.equal(res.lengthUs, 1e6);
});

test('snapAudioBitRate clamps to Windows Media Foundation AAC-LC tiers and extractAudioSpecificConfig unwraps Safari ESDS', () => {
  assert.deepEqual(
    [64_000, 96_000, 110_000, 128_000, 144_000, 160_000, 176_000, 192_000, 320_000, 0, NaN].map(snapAudioBitRate),
    [96_000, 96_000, 96_000, 128_000, 160_000, 160_000, 192_000, 192_000, 192_000, 160_000, 160_000],
  );
  // Chrome 2-byte ASC
  assert.deepEqual([...extractAudioSpecificConfig(new Uint8Array([0x11, 0x90]))], [0x11, 0x90]);
  // Safari 39-byte ESDS captured from Safari 27.2 AudioEncoder
  const safariEsds = Uint8Array.from(
    '038080802200000004808080144014001800000000000000000005808080021190068080800102'.match(/../g).map((h) => parseInt(h, 16)),
  );
  assert.deepEqual([...extractAudioSpecificConfig(safariEsds)], [0x11, 0x90]);
  // Missing description defaults to 48 kHz stereo AAC-LC ASC (0x11, 0x90); malformed non-null description returns null.
  assert.deepEqual([...extractAudioSpecificConfig(null)], [0x11, 0x90]);
  assert.equal(extractAudioSpecificConfig(new Uint8Array([0x03, 0x01])), null);
  assert.equal(extractAudioSpecificConfig(new Uint8Array(12).fill(0x55)), null);
});

// Builds a deterministic fake WebCodecs AudioEncoder / AudioDecoder pair with configurable priming and fault injection.
function fakeAudioWebCodecs({
  priming = 2112,
  primings = null,
  held = 0, // Samples the encoder keeps even on flush.
  deaf = 0, // of so many samples, the first it is given, nothing comes (Safari 27.3: 1024)
  description = new Uint8Array([0x11, 0x90]),
  supported = true,
  emitAdts = false,
  mode = 'ok', // 'ok' | 'no-first-packet' | 'stall-mid-stream' | 'error-throw' | 'error-async' | 'flush-hang'
  stallAfterPackets = 2,
} = {}) {
  let probeCall = 0;
  let totalEncodersCreated = 0;

  class FakeAudioData {
    constructor(init) {
      this.format = init.format;
      this.sampleRate = init.sampleRate;
      this.numberOfFrames = init.numberOfFrames;
      this.numberOfChannels = init.numberOfChannels;
      this.timestamp = init.timestamp;
      this._data = new Float32Array(init.data.buffer ? init.data.slice() : init.data);
      this.closed = false;
    }
    copyTo(dest, { planeIndex = 0 } = {}) {
      const start = planeIndex * this.numberOfFrames;
      dest.set(this._data.subarray(start, start + this.numberOfFrames));
    }
    close() {
      this.closed = true;
    }
  }

  class FakeEncodedAudioChunk {
    constructor(init) {
      this.type = init.type;
      this.timestamp = init.timestamp;
      this.duration = init.duration;
      this._bytes = new Uint8Array(init.data);
      this.byteLength = this._bytes.length;
    }
    copyTo(dest) {
      dest.set(this._bytes);
    }
  }

  // Stores encoded float PCM per chunk index in a side map so FakeAudioDecoder can recover the impulse peak.
  const payloadStore = new Map();
  let nextPayloadId = 1;

  class FakeAudioEncoder {
    static async isConfigSupported(cfg) {
      return { supported, config: cfg };
    }
    constructor({ output, error }) {
      totalEncodersCreated++;
      this._output = output;
      this._error = error;
      this.state = 'unconfigured';
      this.encodeQueueSize = 0;
      this.ondequeue = null;
      this._buf = [];
      this._emitted = 0;
      this._priming = primings ? primings[Math.min(probeCall++, primings.length - 1)] : priming;
      this._primed = false;
      this._given = 0;
      this._sentMeta = false;
    }
    configure(cfg) {
      this._cfg = cfg;
      this.state = 'configured';
    }
    _makePacket(samples) {
      const id = nextPayloadId++;
      payloadStore.set(id, samples);
      const raw = new Uint8Array(12);
      new DataView(raw.buffer).setUint32(0, 0x21000000 | (id & 0x00ffffff));
      if (emitAdts) {
        const adts = new Uint8Array(7 + raw.length);
        const len = adts.length;
        adts[0] = 0xff;
        adts[1] = 0xf1;
        adts[2] = 0x4c;
        adts[3] = 0x80 | ((len >> 11) & 3);
        adts[4] = (len >> 3) & 0xff;
        adts[5] = ((len & 7) << 5) | 0x1f;
        adts[6] = 0xfc;
        adts.set(raw, 7);
        return adts;
      }
      return raw;
    }
    _emitFrames(allowPartial) {
      while (this._buf.length >= AAC_FRAME_SAMPLES + held || (allowPartial && this._buf.length > held)) {
        if (mode === 'no-first-packet') {
          this.encodeQueueSize = 1;
          return;
        }
        if (mode === 'stall-mid-stream' && this._emitted >= stallAfterPackets) {
          this.encodeQueueSize = 1;
          return;
        }
        const slice = new Float32Array(AAC_FRAME_SAMPLES);
        const take = Math.min(AAC_FRAME_SAMPLES, this._buf.length - held);
        for (let i = 0; i < take; i++) slice[i] = this._buf[i];
        this._buf.splice(0, take);
        const bytes = this._makePacket(slice);
        // Deliberately inject Safari-like non-monotonic/jumping chunk timestamps to verify SoundEncoder ignores them.
        const bogusTs = this._emitted === 3 ? 100_000 : this._emitted * 21_333;
        const meta = !this._sentMeta
          ? { decoderConfig: { codec: 'mp4a.40.2', sampleRate: 48_000, numberOfChannels: 2, description } }
          : undefined;
        this._sentMeta = true;
        this._emitted++;
        this._output(new FakeEncodedAudioChunk({ type: 'key', timestamp: bogusTs, duration: 21_333, data: bytes }), meta);
      }
    }
    encode(ad) {
      if (mode === 'error-throw') throw new DOMException('hardware encoder init failed', 'EncodingError');
      if (mode === 'error-async') {
        this.state = 'closed';
        queueMicrotask(() => this._error(new DOMException('async encoder fault', 'EncodingError')));
        return;
      }
      if (!this._primed) {
        this._primed = true;
        for (let i = 0; i < this._priming; i++) this._buf.push(0);
      }
      const ch0 = new Float32Array(ad.numberOfFrames);
      ad.copyTo(ch0, { planeIndex: 0 });
      for (let i = 0; i < ch0.length; i++) this._buf.push(this._given++ < deaf ? 0 : ch0[i]);
      this._emitFrames(false);
    }
    async flush() {
      if (mode === 'flush-hang') return new Promise(() => {});
      if (mode === 'no-first-packet' || mode === 'stall-mid-stream') return new Promise(() => {});
      // Emit remaining buffered frames plus one extra trailing pad frame to exercise trailing-frame trimming.
      this._emitFrames(true);
      if (held) return;
      const extra = this._makePacket(new Float32Array(AAC_FRAME_SAMPLES));
      this._emitted++;
      this._output(new FakeEncodedAudioChunk({ type: 'key', timestamp: 999_999, duration: 21_333, data: extra }));
    }
    close() {
      this.state = 'closed';
    }
  }

  class FakeAudioDecoder {
    constructor({ output }) {
      this._output = output;
      this.state = 'unconfigured';
    }
    configure(cfg) {
      // Mirror Safari's InternalAudioDecoderCocoa, which rejects 39-byte ESDS and requires unwrapped 2-byte ASC.
      const desc = cfg?.description;
      if (desc) {
        const len = desc.byteLength ?? desc.length ?? 0;
        if (len > 8 || (len > 0 && new Uint8Array(desc.buffer ?? desc, desc.byteOffset ?? 0, len)[0] === 0x03)) {
          throw new DOMException('InternalAudioDecoderCocoa decoding failed', 'EncodingError');
        }
      }
      this.state = 'configured';
    }
    decode(chunk) {
      const bytes = new Uint8Array(chunk.byteLength);
      chunk.copyTo(bytes);
      const id = new DataView(bytes.buffer).getUint32(0) & 0x00ffffff;
      const samples = payloadStore.get(id) ?? new Float32Array(AAC_FRAME_SAMPLES);
      const planar = new Float32Array(AAC_FRAME_SAMPLES * 2);
      planar.set(samples, 0);
      planar.set(samples, AAC_FRAME_SAMPLES);
      this._output(new FakeAudioData({
        format: 'f32-planar', sampleRate: 48_000, numberOfFrames: AAC_FRAME_SAMPLES, numberOfChannels: 2, timestamp: chunk.timestamp, data: planar,
      }));
    }
    async flush() {}
    close() {
      this.state = 'closed';
    }
  }

  return {
    AudioEncoderCtor: FakeAudioEncoder,
    AudioDecoderCtor: FakeAudioDecoder,
    AudioDataCtor: FakeAudioData,
    EncodedAudioChunkCtor: FakeEncodedAudioChunk,
    getCreated: () => totalEncodersCreated,
  };
}

test('warmSoundEncoder calibrates priming dynamically with double-probe sanity check and caches per config', async () => {
  resetSoundEncoderCache();
  // Safari ESDS with 2112 priming -> accepted and unwrapped to 2-byte ASC, cached on second call.
  const safariEsds = Uint8Array.from(
    '038080802200000004808080144014001800000000000000000005808080021190068080800102'.match(/../g).map((h) => parseInt(h, 16)),
  );
  const env1 = fakeAudioWebCodecs({ priming: 2112, description: safariEsds });
  const r1 = await warmSoundEncoder({ ...env1, bitRate: 155_000 });
  assert.ok(r1 !== null);
  assert.equal(r1.priming, 2112);
  assert.equal(r1.bitRate, 160_000);
  assert.deepEqual([...r1.asc], [0x11, 0x90]);
  assert.equal(env1.getCreated(), 3); // three probes: 2048, 3072 and, in the very first frame, 256
  const r1Cached = await warmSoundEncoder({ ...env1, bitRate: 162_000 }); // snaps to same 160k cache key
  assert.equal(r1Cached, r1);
  assert.equal(env1.getCreated(), 3); // cache hit, no re-probe

  // Known runtime primings (Windows Media Foundation = 0, standard 2-frame = 2048) are detected dynamically, not hardcoded.
  for (const knownPriming of [0, 2048]) {
    const envKnown = fakeAudioWebCodecs({ priming: knownPriming });
    const rKnown = await warmSoundEncoder({ ...envKnown, useCache: false });
    assert.equal(rKnown?.priming, knownPriming);
    assert.equal(rKnown.tail, 0);
  }

  // Priming outside the known AAC-LC set {0, 2048, 2112} -> rejected (null -> falls back to FFmpeg AAC).
  for (const unknownPriming of [1024, 1600, 4096, 5000]) {
    const envUnknown = fakeAudioWebCodecs({ priming: unknownPriming });
    assert.equal(await warmSoundEncoder({ ...envUnknown, useCache: false }), null, `priming ${unknownPriming} must be rejected`);
  }

  // Non-`11 90` ASC (e.g. 44.1 kHz `12 10`, mono `11 88`, ESDS wrapping `12 10`, or malformed ESDS) -> rejected (null -> FFmpeg).
  const safariEsds441 = Uint8Array.from(
    '038080802200000004808080144014001800000000000000000005808080021210068080800102'.match(/../g).map((h) => parseInt(h, 16)),
  );
  for (const badDesc of [new Uint8Array([0x12, 0x10]), new Uint8Array([0x11, 0x88]), safariEsds441, new Uint8Array([0x03, 0x01])]) {
    const envBadAsc = fakeAudioWebCodecs({ priming: 2112, description: badDesc });
    assert.equal(await warmSoundEncoder({ ...envBadAsc, useCache: false }), null, `unexpected ASC ${[...badDesc]} must be rejected`);
  }

  // Mismatched two probes -> rejected (null -> falls back to FFmpeg AAC).
  const envMismatch = fakeAudioWebCodecs({ primings: [0, 2112] });
  assert.equal(await warmSoundEncoder({ ...envMismatch, useCache: false }), null);

  // ADTS-framed output -> rejected (MP4 muxer requires raw AAC frames).
  const envAdts = fakeAudioWebCodecs({ priming: 2112, emitAdts: true });
  assert.equal(await warmSoundEncoder({ ...envAdts, useCache: false }), null);

  // Unsupported config -> rejected.
  const envNo = fakeAudioWebCodecs({ supported: false });
  assert.equal(await warmSoundEncoder({ ...envNo, useCache: false }), null);

  // Aborting one caller's signal does not poison the shared cache.
  resetSoundEncoderCache();
  const ac = new AbortController();
  ac.abort(new DOMException('Cancelled.', 'AbortError'));
  await assert.rejects(() => warmSoundEncoder({ ...fakeAudioWebCodecs({ priming: 2112 }), signal: ac.signal }), { name: 'AbortError' });
  const afterAbort = await warmSoundEncoder(fakeAudioWebCodecs({ priming: 2112 }));
  assert.equal(afterAbort?.priming, 2112);
  resetSoundEncoderCache();
});

test('SoundEncoder stamps strict 1024-sample PTS grid, clamps trailing duration, and skips excess pad frames', async () => {
  const env = fakeAudioWebCodecs({ priming: 2112 });
  const packets = [];
  const enc = new SoundEncoder({
    config: { codec: 'mp4a.40.2', sampleRate: 48_000, numberOfChannels: 2, bitrate: 160_000 },
    priming: 2112,
    onPacket: (pkt) => packets.push(pkt),
    ...env,
  });
  // Feed 5000 mono samples (unity gain duplicated to stereo); priming=2112 -> total 7112 -> 7 valid frames (last pts = 6*1024 - 2112 = 4032, remaining = 968).
  await enc.encode([new Float32Array(2500).fill(0.25)]);
  await enc.encode([new Float32Array(2500).fill(0.25)]);
  await enc.flush();
  enc.close();

  assert.equal(packets.length, 7);
  assert.equal(packets[0].ptsSamples, -2112);
  for (let i = 0; i < 6; i++) {
    assert.equal(packets[i].ptsSamples, i * 1024 - 2112);
    assert.equal(packets[i].durSamples, 1024);
  }
  assert.equal(packets[6].ptsSamples, 6 * 1024 - 2112);
  assert.equal(packets[6].durSamples, 5000 - (6 * 1024 - 2112));
});

function heardFrom(env, info, packets) {
  const heard = new Float32Array(packets.length * AAC_FRAME_SAMPLES);
  let at = 0;
  const dec = new env.AudioDecoderCtor({ output: (data) => {
    data.copyTo(heard.subarray(at), { planeIndex: 0 });
    at += data.numberOfFrames;
    data.close();
  } });
  dec.configure({ description: info.asc });
  for (const { bytes } of packets) dec.decode(new env.EncodedAudioChunkCtor({ type: 'key', timestamp: 0, duration: 0, data: bytes }));
  dec.close();
  return heard;
}

test('the very first sound is in the file also where the encoder makes nothing of its first frame', async () => {
  // Which one does that is found out: Safari's, not Chrome's; with no priming nothing before the sound could be left out.
  for (const [how, lead] of [[{ priming: 2112, deaf: 1024 }, 1024], [{ priming: 2048, deaf: 1024 }, 1024], [{ priming: 2112 }, 0], [{ priming: 0, deaf: 1024 }, 0]]) {
    const env = fakeAudioWebCodecs(how);
    const info = await warmSoundEncoder({ ...env, useCache: false });
    assert.equal(info?.priming, how.priming);

    const packets = [];
    const enc = new SoundEncoder({ config: info.config, priming: info.priming, lead: info.lead, onPacket: (pkt) => packets.push(pkt), ...env });
    const sound = Float32Array.from({ length: 5000 }, (_, i) => 0.1 + i / 10_000);
    for (let at = 0; at < 5000; at += 700) await enc.encode([sound.subarray(at, at + 700)]);
    await enc.flush();
    enc.close();

    // As many packets as ever, at the same times,
    const count = Math.ceil((5000 + how.priming) / 1024);
    assert.deepEqual(packets.map((p) => p.ptsSamples), Array.from({ length: count }, (_, i) => i * 1024 - how.priming), JSON.stringify(how));
    // and what a player makes of them is the sound, each sample at its place.
    const heard = heardFrom(env, info, packets);
    const wrong = sound.findIndex((x, i) => heard[how.priming + i] !== x);
    assert.equal(wrong, how.priming === 0 ? 0 : -1, `the first sample that is not there, with ${JSON.stringify(how)}`);
    assert.equal(info.lead, lead, JSON.stringify(how));
  }
});

test('an encoder that keeps the end of its input still gives the last sample without a second export', async () => {
  // Android 17 gives ceil(n / 1024) + 1 packets for n samples, though its priming is two packets.
  const env = fakeAudioWebCodecs({ priming: 2048, held: 1024 });
  const info = await warmSoundEncoder({ ...env, useCache: false });
  assert.equal(info?.priming, 2048);
  for (const n of [1, 1023, 1024, 1025, 48_000, 48_128, 48_129, 49_151, 49_152, 49_153, 50_000, 96_000, 144_001, 480_000]) {
    const packets = [];
    const before = env.getCreated();
    const enc = new SoundEncoder({ ...info, ...env, onPacket: (pkt) => packets.push(pkt) });
    const sound = Float32Array.from({ length: n }, (_, i) => (i + 1) / n);
    try {
      for (let at = 0; at < n; at += 700) await enc.encode([sound.subarray(at, at + 700)]);
      await enc.flush(); // A short count here makes the worker start the export over.
    } finally {
      enc.close();
    }
    assert.equal(env.getCreated() - before, 1);
    assert.equal(packets.length, Math.ceil((n + info.priming) / AAC_FRAME_SAMPLES));
    for (const [i, { ptsSamples, durSamples }] of packets.entries()) {
      assert.equal(ptsSamples, i * AAC_FRAME_SAMPLES - info.priming);
      assert.equal(durSamples, Math.min(AAC_FRAME_SAMPLES, n - ptsSamples));
    }
    assert.deepEqual(heardFrom(env, info, packets).subarray(info.priming, info.priming + n), sound);
  }
});

test('SoundEncoder fails cleanly with outside=audio-encode on all four fault modes and preserves AbortError on cancel', async () => {
  const cfg = { codec: 'mp4a.40.2', sampleRate: 48_000, numberOfChannels: 2, bitrate: 160_000 };
  const chunk = [new Float32Array(4800), new Float32Array(4800)];

  // 1. Never emits first packet (caught by streaming first-packet watchdog before flush).
  {
    const env = fakeAudioWebCodecs({ mode: 'no-first-packet' });
    const enc = new SoundEncoder({ config: cfg, priming: 2112, onPacket: () => {}, queueCap: 1, firstPacketTimeoutMs: 40, stallTimeoutMs: 40, flushTimeoutMs: 500, ...env });
    try {
      await enc.encode(chunk);
      await assert.rejects(async () => {
        await enc.encode(chunk);
        await enc.encode(chunk);
      }, (err) => err.outside === 'audio-encode' && /no packets/.test(err.message));
    } finally {
      enc.close();
    }
  }

  // 2. Stalls mid-stream after emitting initial packets.
  {
    const env = fakeAudioWebCodecs({ mode: 'stall-mid-stream', stallAfterPackets: 2 });
    const packets = [];
    const enc = new SoundEncoder({ config: cfg, priming: 2112, onPacket: (p) => packets.push(p), queueCap: 1, firstPacketTimeoutMs: 40, stallTimeoutMs: 40, flushTimeoutMs: 200, ...env });
    try {
      await enc.encode(chunk);
      await assert.rejects(async () => {
        await enc.encode(chunk);
        await enc.flush();
      }, (err) => err.outside === 'audio-encode' && /stalled/.test(err.message));
      assert.ok(packets.length >= 1);
    } finally {
      enc.close();
    }
  }

  // 3a. Synchronous throw from encode().
  {
    const env = fakeAudioWebCodecs({ mode: 'error-throw' });
    const enc = new SoundEncoder({ config: cfg, priming: 2112, onPacket: () => {}, ...env });
    try {
      await assert.rejects(() => enc.encode(chunk), (err) => err.outside === 'audio-encode');
    } finally {
      enc.close();
    }
  }

  // 3b. Asynchronous error callback from AudioEncoder.
  {
    const env = fakeAudioWebCodecs({ mode: 'error-async' });
    const enc = new SoundEncoder({ config: cfg, priming: 2112, onPacket: () => {}, ...env });
    try {
      await enc.encode(chunk);
      await assert.rejects(() => enc.flush(), (err) => err.outside === 'audio-encode');
    } finally {
      enc.close();
    }
  }

  // 4. flush() hangs forever -> bounded by flushTimeoutMs.
  {
    const env = fakeAudioWebCodecs({ mode: 'flush-hang' });
    const enc = new SoundEncoder({ config: cfg, priming: 2112, onPacket: () => {}, flushTimeoutMs: 40, ...env });
    try {
      await enc.encode(chunk);
      await assert.rejects(() => enc.flush(), (err) => err.outside === 'audio-encode' && /flush timed out/.test(err.message));
    } finally {
      enc.close();
    }
  }

  // 5. Cancellation during hung flush returns AbortError (NOT audio-encode fallback).
  {
    const env = fakeAudioWebCodecs({ mode: 'flush-hang' });
    const ac = new AbortController();
    const enc = new SoundEncoder({ config: cfg, priming: 2112, onPacket: () => {}, signal: ac.signal, flushTimeoutMs: 5000, ...env });
    try {
      await enc.encode(chunk);
      setTimeout(() => ac.abort(new DOMException('Cancelled.', 'AbortError')), 25);
      await assert.rejects(() => enc.flush(), (err) => err.name === 'AbortError' && err.outside === undefined);
    } finally {
      enc.close();
    }
  }

  // 6. Idle encoder with a 5-second feeder pause (past the default 4s stall timeout) must NOT false-trigger stall fallback.
  {
    const base = fakeAudioWebCodecs({ priming: 2112 });
    // Simulate async queue drain where encodeQueueSize is briefly 1 on return from encode() and drops to 0 via ondequeue.
    class AsyncDequeueAudioEncoder extends base.AudioEncoderCtor {
      encode(ad) {
        this.encodeQueueSize = 1;
        super.encode(ad);
        queueMicrotask(() => {
          this.encodeQueueSize = 0;
          this.ondequeue?.();
        });
      }
    }
    const packets = [];
    const enc = new SoundEncoder({
      config: cfg,
      priming: 2112,
      onPacket: (p) => packets.push(p),
      AudioEncoderCtor: AsyncDequeueAudioEncoder,
      AudioDataCtor: base.AudioDataCtor,
    });
    try {
      await enc.encode(chunk);
      // Pause 5 seconds (exceeding default 4000 ms STALL_TIMEOUT_MS) while encoder queue is drained.
      await new Promise((r) => setTimeout(r, 5000));
      await enc.encode(chunk);
      await enc.flush();
      assert.equal(enc.failure, null);
      assert.ok(packets.length >= Math.ceil((chunk[0].length * 2 + 2112) / AAC_FRAME_SAMPLES));
    } finally {
      enc.close();
    }
  }
});

const PIECE = { startUs: 0, endUs: S, atUs: S, box: { x: 0.5, y: 0.1, width: 0.4, height: 0.4 } };
const lying = (over, edit = {}) => complete({ over, ...edit }, 10 * S);

test('a picture in the picture that cannot be is refused, and what it leaves out changes nothing', () => {
  const [{ box }, bare] = [PIECE, (({ box, ...rest }) => rest)(PIECE)];
  for (const [over, name] of [
    [{}, 'over'], ['all', 'over'], [[null], 'over[0]'], [[1], 'over[0]'], [[{}], 'over[0]'], [[bare], 'over[0].box'], [[{ ...PIECE, box: null }], 'over[0].box'],
    [[{ ...PIECE, startUs: NaN }], 'over[0]'], [[{ ...PIECE, endUs: 0 }], 'over[0]'], [[{ ...PIECE, startUs: 11 * S, endUs: 12 * S }], 'over[0]'],
    [[{ ...PIECE, atUs: -1 }], 'over[0].atUs'], [[{ ...PIECE, atUs: '1' }], 'over[0].atUs'], [[{ ...PIECE, atUs: Infinity }], 'over[0].atUs'], [[{ ...PIECE, atUs: undefined }], 'over[0].atUs'],
    ...[{ x: -0.1 }, { x: 0.7 }, { width: 0 }, { width: NaN }, { height: 1 }, { y: '0' }, { z: 1 }].map((off) => [[{ ...PIECE, box: { ...box, ...off } }], 'over[0].box']),
    ...[-0.1, 0.51, NaN, '0'].map((radius) => [[{ ...PIECE, radius }], 'over[0].radius']), ...[-0.1, 1.1, NaN, true].map((opacity) => [[{ ...PIECE, opacity }], 'over[0].opacity']),
    [[{ ...PIECE, speed: 0 }], 'over[0].speed'], [[{ ...PIECE, file: 1 }], 'over[0].file'], [[{ ...PIECE, zoom: 99 }], 'over[0].zoom'], [[{ ...PIECE, look: 'toString' }], 'over[0].look'],
    [[{ ...PIECE, fadeInUs: 1 }], 'over[0].fadeInUs'], [[{ ...PIECE, fit: 'whole' }], 'over[0].fit'],
    ...['fade', {}, { kind: 'type' }, { kind: 'dissolve', lengthUs: 1 }, { kind: 'pop', durUs: -1 }].flatMap((edge) => ['enter', 'leave'].map((at) => [[{ ...PIECE, [at]: edge }], `over[0].${at}`])),
    ...[true, {}, { ...box, x: 0.7 }, { ...box, height: 0 }, { ...box, easeUs: NaN }, { ...box, back: 'no' }].map((move) => [[{ ...PIECE, move }], 'over[0].move']),
    [[PIECE, { ...PIECE, atUs: 1.9 * S }], 'over'], [[{ ...PIECE, speed: 0.5 }, { ...PIECE, atUs: 2.5 * S }], 'over'],
  ]) assert.throws(() => lying(over), { name: 'RangeError', message: `edit.${name} is not possible` }, JSON.stringify(over));
  assert.equal(lying([]).over, null);
  assert.equal(lying(null).over, null);
  const [first, second] = lying([{ ...PIECE, atUs: 2 * S, endUs: 99 * S }, PIECE], { zoom: 2, look: 'warm' }).over;
  assert.deepEqual([first.atUs, second.atUs, second.endUs], [S, 2 * S, 10 * S]); // in their order, and no longer than the file
  assert.deepEqual([first.zoom, first.look, first.radius, first.opacity, first.speed], [1, 'none', 0, 1, 1]);
  assert.deepEqual([first.enter, first.leave, first.move], [null, null, null]);
  assert.deepEqual(lying([{ ...PIECE, enter: null, leave: { kind: 'none' }, move: null }]), lying([PIECE]));
  assert.deepEqual(lying([{ ...PIECE, enter: { kind: 'pop', durUs: 1e5 }, move: box }]).over[0].move, { ...box, easeUs: 600_000, go: true, back: true });
  const joined = (file) => complete({ canvas: { width: 320, height: 180, fps: 25 }, parts: [{ file: 1, startUs: 0, endUs: S }], over: [{ ...PIECE, file }] }, { 1: 2 * S, 7: 0.5 * S });
  assert.deepEqual([joined(7).over[0].file, joined(7).over[0].endUs], [7, 0.5 * S]);
  for (const file of [2, undefined, '7']) assert.throws(() => joined(file), { name: 'RangeError', message: 'edit.over[0].file is not possible' });
});

test('a picture in the picture has even places and sizes, all of it inside', () => {
  const size = { width: 1920, height: 1080 };
  assert.deepEqual(overBox({ x: 0, y: 0, width: 1, height: 1 }, size), { left: 0, top: 0, width: 1920, height: 1080 });
  assert.deepEqual(overBox({ x: 0.6, y: 0.1, width: 0.35, height: 0.5 }, { width: 320, height: 180 }), { left: 192, top: 18, width: 112, height: 90 });
  for (let i = 0; i < 500; i++) {
    const [x, y] = [(i * 0.37) % 1, (i * 0.73) % 1];
    const { left, top, width, height } = overBox({ x, y, width: Math.max(1e-6, (1 - x) * ((i % 7) / 6)), height: 1 - y }, { width: 322, height: 182 });
    assert.ok([left, top, width, height].every((n) => n % 2 === 0) && width >= 2 && height >= 2 && left >= 0 && top >= 0 && left + width <= 322 && top + height <= 182, `${i}`);
    assert.equal(top + height, 182);
  }
});

test('a picture in the picture lies on the frames that begin while it is there, and has their moments', () => {
  const size = { width: 320, height: 180, fpsNum: 25, fpsDen: 1 };
  const places = (over, edit, from) => oversOf(lying(over, edit), size, from).map(({ first, end, part }) => [first, end, part.startUs, part.endUs]);
  assert.deepEqual(places([PIECE]), [[25, 50, 0, S]]);
  assert.deepEqual(places([PIECE], {}, 30), [[30, 50, 0.2 * S, S]]);
  assert.deepEqual(places([PIECE], {}, 50), []);
  assert.deepEqual(places([{ ...PIECE, speed: 2 }]), [[25, 38, 0, 1.04 * S]]);
  assert.deepEqual(places([PIECE], { parts: [{ startUs: 0, endUs: 1.5 * S }] }), [[25, 38, 0, 0.52 * S]]); // cut off with the film
  assert.deepEqual(places([PIECE], { parts: [{ startUs: 0, endUs: 0.5 * S }] }), []);
  assert.deepEqual(places([PIECE, { ...PIECE, atUs: 2 * S }]), [[25, 50, 0, S], [50, 75, 0, S]]); // no frame has both, or none
  const edit = lying([{ ...PIECE, startUs: 4 * S, endUs: 5 * S, radius: 0.5, opacity: 0.5 }]);
  assert.equal(overAt(edit, size, 24), null);
  assert.equal(overAt(edit, size, 50), null);
  assert.deepEqual([25, 49].map((n) => Math.floor((overAt(edit, size, n).shown.us - 4 * S) / 40_000)), [0, 24]);
  assert.deepEqual(overAt(edit, size, 30).how, { box: { left: 160, top: 18, width: 128, height: 72 }, radius: 36, opacity: 0.5 });
  assert.equal(picturesStay({ width: 320, height: 180 }, lying([PIECE])), false);
});

test('one that comes, goes or moves is made in frames of one size, and lies in them where it is', () => {
  const size = { width: 1280, height: 720, fpsNum: 30, fpsDen: 1 };
  const picture = { width: 1920, height: 1080 };
  const stream = { ...picture, sarNum: 1, sarDen: 1, rotation: 0 };
  const near = (a, b, what) => assert.ok(Math.abs(a - b) < 1e-9, `${a} and ${b}: ${what()}`);
  let moved = 0;
  for (const { item, next } of motions(1500, true)) {
    const { x, y, width, height, fromUs, untilUs, ...motion } = item;
    const over = { startUs: 0, endUs: untilUs - fromUs, atUs: fromUs, box: { x, y, width, height }, radius: 0.5 * next(), tilt: next() < 0.5 ? 0 : 40 * next() - 20, ...motion };
    const [stretch] = oversOf(complete({ over: [over] }, 20 * S), size);
    if (stretch === undefined) continue; // no frame begins while it is there
    const { first, end, how, edit, size: made } = stretch;
    const [what, part, seen] = [() => JSON.stringify(over), edit.parts[0], viewsOf(edit, made)];
    const [box, other] = [overBox(over.box, size), over.move && overBox(over.move, size)];
    const views = jobViews(edit, made, first, end, stream);
    if (!isMoving(over)) assert.deepEqual([views, seen(first)], [[], null], what());
    else assert.deepEqual([views[0].first, ...views.map(({ end }) => end)], [...views.map(({ first }) => first), end - first + 1], what()); // from the first one on without a gap
    for (const number of new Set([first, end - 1, ...Array.from({ length: 5 }, () => first + Math.floor((end - first) * next()))])) {
      const pose = poseAt(item, Math.max(fromUs, Math.min(untilUs - 1, frameStartUs(size, number))), box, other, size.height);
      const lies = how(number);
      assert.equal(lies.opacity, pose.opacity, what());
      if (!isMoving(over)) {
        assert.deepEqual({ ...lies, radius: 0 }, { box, radius: 0, opacity: pose.opacity }, what());
        continue;
      }
      moved++;
      const { box: { left, top, ...patch }, place } = lies;
      assert.deepEqual([patch, seen(number)], [{ width: made.width, height: made.height }, place], what());
      assert.ok([left, top, patch.width, patch.height].every((n) => n >= 0 && n % 2 === 0) && left + patch.width <= size.width && top + patch.height <= size.height, what());
      for (const [a, b] of [[left + place.x, pose.x], [top + place.y, pose.y], [place.width, pose.width], [place.height, pose.height], [lies.radius, over.radius * Math.min(pose.width, pose.height)]]) near(a, b, what);
      // Whatever is seen of it lies in those frames.
      assert.ok(Math.max(0, pose.x) >= left && Math.max(0, pose.y) >= top && Math.min(size.width, pose.x + pose.width) <= left + patch.width && Math.min(size.height, pose.y + pose.height) <= top + patch.height, what());

      // The card and FFmpeg take it from the same place in the film, whose middle is its own, and as much of it as fills it.
      const { ax, bx, cx, ay, by, cy } = placeOf(stream, edit, part, made, picture, place);
      const [mx, my] = [(place.x + place.width / 2) / patch.width, (place.y + place.height / 2) / patch.height];
      near(ax * mx + bx * my + cx, 0.5, what);
      near(ay * mx + by * my + cy, 0.5, what);
      const each = Math.hypot(ax * picture.width, ay * picture.height) / patch.width;
      near(Math.hypot(bx * picture.width, by * picture.height) / patch.height, each, what);
      const [cos, sin] = [Math.cos, Math.sin].map((f) => Math.abs(f((over.tilt * Math.PI) / 180)));
      if (over.tilt === 0) near(each, Math.min(picture.width / place.width, picture.height / place.height), what);
      else assert.ok(each * (place.width * cos + place.height * sin) <= picture.width + 1e-6 && each * (place.width * sin + place.height * cos) <= picture.height + 1e-6, what());
      const view = views.find((one) => number - first >= one.first && number - first < one.end);
      const whole = shapeFilters(stream, edit, part, made, 'bicubic', place).match(/w=(\d+):h=(\d+)/).slice(1).map(Number);
      near((view.width * picture.width) / whole[0], each, what);
      near((view.height * picture.height) / whole[1], each, what);
      const [px, py] = [(whole[0] - patch.width) / 2 + place.x + place.width / 2 - whole[0] / 2, (whole[1] - patch.height) / 2 + place.y + place.height / 2 - whole[1] / 2];
      const [c, s] = [Math.cos, Math.sin].map((f) => f((over.tilt * Math.PI) / 180));
      near(view.x + ((whole[0] / 2 + c * px + s * py) / whole[0]) * view.width, 0.5, what);
      near(view.y + ((whole[1] / 2 + c * py - s * px) / whole[1]) * view.height, 0.5, what);
    }
  }
  assert.ok(moved > 4000, `${moved}`);
});

test('both READMEs show the example as it is, and the version that package.json names', () => {
  const read = (name) => readFileSync(new URL(`../${name}`, import.meta.url), 'utf8');
  const { name, version } = JSON.parse(read('package.json'));
  for (const readme of ['README.md', 'README.zh.md'].map(read)) {
    assert.equal(/^```html\n(.*?)^```$/ms.exec(readme)[1], read('example/index.html'));
    assert.ok(readme.includes(`/releases/download/ffmpeg_web-v${version}/${name}-${version}.tgz\n`));
    assert.deepEqual([...new Set(readme.match(/ffmpeg_web-v[\d.]+\d/g))], [`ffmpeg_web-v${version}`]);
    assert.ok(readme.includes(`ffmpeg-${/^FFMPEG_VERSION=(.*)$/m.exec(read('build.sh'))[1]}.tar.xz`));
  }
});

test('the reserve for each fresh encode covers both its first pictures and a sustained overshoot', () => {
  // Measure just the video packets made on each side of a smart cut, or under a brightness change.
  // These are real hardware AVC outputs, without sound, copied packets or MP4 headers to hide a shortfall.
  const encoder = { width: 640, height: 360, framerate: 30 };
  const samples = [
    // encoder, duration (us), target (bits/s), nearest key picture, source bytes, bytes written,
    // and, where both budgets are checked for an increase, expected estimate and reserve
    [encoder, 33_333, 9_008_300, 31_784, 34_766, 114_587, 120_332, 184_672], // one picture at the end
    [encoder, 300_000, 9_008_300, 54_798, 276_147, 714_951, 818_969, 954_672], // nine before the next key picture
    [encoder, 1_333_333, 9_008_300, 54_798, 1_207_119, 3_058_767, 1_935_623, 3_249_334], // rate control caught up late
    [encoder, 300_000, 559_873, 16_724, 23_281, 151_836],
    [encoder, 3_000_000, 691_200, 7335, 167_927, 1_124_172],
    [{ ...encoder, width: 1280, height: 720 }, 300_000, 2_764_800, 25_971, 83_678, 794_982],
    [encoder, 300_000, 9_456_165, null, null, 760_460], // same cut in MPEG-TS, no packet index
    [{ ...encoder, framerate: 60 }, 33_333, 8_510_445, 21_585, 36_932, 179_640],
    [{ ...encoder, width: 320, height: 176 }, 1_800_000, 900_154, 8_151, 164_015, 373_250, 265_415, 823_255],
    [{ ...encoder, width: 1920, height: 1080 }, 6_000_000, 6_220_800, 97_355, 2_353_441, 10_653_740],
    [{ width: 1920, height: 1080, framerate: 30 }, 6_000_000, 3_225_290, 35_467, 645_324, 8_635_643, 3_063_272, 23_367_563],
    [{ width: 3840, height: 2160, framerate: 30 }, 33_333, 15_349_046, 228_901, 134_090, 1_840_896, 434_132, 2_306_597],
    [{ width: 1920, height: 1080, framerate: 60 }, 433_333, 7_896_875, 124_853, 362_048, 2_472_996],
    [{ width: 1920, height: 1080, framerate: 30 }, 1_333_333, 1_040_689, 35_467, 157_120, 2_108_170],
    [{ ...encoder, width: 1280, height: 720 }, 533_333, 2_764_800, 16_797, 87_623, 1_614_004],
    [{ ...encoder, width: 1280, height: 720 }, 1_333_333, 2_764_800, 16_797, 211_061, 2_651_230],
    [{ ...encoder, width: 1920, height: 1080, codec: 'avc1.42c028' }, 533_333, 4_897_410, 32_517, 101_671, 721_913],
    [{ ...encoder, width: 1920, height: 1080, codec: 'avc1.42c028' }, 3_000_000, 4_825_696, 28_933, 587_080, 2_426_035],
    [{ ...encoder, width: 1920, height: 1080, codec: 'avc1.640028' }, 6_000_000, 3_834_026, 23_861, 866_813, 5_408_466],
    [{ ...encoder, width: 1280, height: 720 }, 2_000_000, 2_764_800, 16_797, 312_097, 4_668_452],
    [{ ...encoder, width: 1080, height: 1920 }, 1_333_333, 6_220_800, 61_041, 549_901, 6_320_591],
  ];
  for (const [config, spanUs, encBitRate, keyBytes, srcSpanBytes, made, expected, reserve] of samples) {
    const { bytes, reserveBytes } = estimateEncodedSpanBytes({ encoder: config, spanUs, encBitRate, keyBytes, srcSpanBytes });
    const what = `${config.width} at ${config.framerate} fps, ${spanUs} us: ${bytes} planned, ${reserveBytes} reserved, ${made} made`;
    assert.ok(reserveBytes >= bytes && reserveBytes >= made, what);
    if (expected !== undefined) assert.deepEqual([bytes, reserveBytes], [expected, reserve], what);
  }
  const plain = { encoder: { ...encoder, width: 1280, height: 720 }, encBitRate: 859_364, keyBytes: 3703, srcSpanBytes: 68_028 };
  assert.deepEqual(estimateEncodedSpanBytes({ ...plain, spanUs: 0 }), { bytes: 0, reserveBytes: 0 });
  assert.equal(estimateEncodedSpanBytes({ ...plain, spanUs: 6_000_000 }).bytes, 813_453, 'keep the old budget for a still scene');
  // Without an index, a quarter of a second at a low bitrate may not cover one key picture.
  const low = { encoder, spanUs: 200_000, encBitRate: 300_000 };
  assert.deepEqual(estimateEncodedSpanBytes({ ...low, keyBytes: 0 }), estimateEncodedSpanBytes({ ...low, keyBytes: 16_384 }));
  // Even a sliver can need one picture.
  const sliver = (spanUs) => estimateEncodedSpanBytes({ ...plain, spanUs }).reserveBytes;
  assert.equal(sliver(1000), sliver(33_333));
  // The same ten seconds of AVC Baseline made with different numbers of x264 threads.
  // A change to just the first picture must not make this patch cost more than redoing 40 s.
  const baseline = { codec: 'avc1.42c01f', width: 1280, height: 720, framerate: 25 };
  for (const [keyBytes, srcSpanBytes] of [[7564, 524_755], [14_307, 542_868]]) {
    const { bytes } = estimateEncodedSpanBytes({ encoder: baseline, spanUs: 10_000_000, encBitRate: 800_000, keyBytes, srcSpanBytes });
    assert.ok(bytes >= 1_000_000 && bytes < 2_400_000, `ten seconds of Baseline with a ${keyBytes} byte key picture: ${bytes}`);
  }
  const speech = { encoder: plain.encoder, spanUs: 6_000_000, encBitRate: 2_451_586, keyBytes: 47_807, srcSpanBytes: 712_829 };
  const { bytes: cut } = estimateEncodedSpanBytes({ ...speech, spanUs: 300_000, encBitRate: 1_100_241, keyBytes: 48_123, srcSpanBytes: 80_666 });
  assert.ok(cut >= 40_323 && cut < 200_000, `nine pictures of speech: ${cut} planned, 40323 made`);
  // With a slightly smaller key picture, a similar cut should still be affordable.
  const { bytes: other } = estimateEncodedSpanBytes({ ...speech, spanUs: 1_400_000, encBitRate: 1_100_241, keyBytes: 43_316, srcSpanBytes: 167_769 });
  assert.ok(other >= 190_502 && other < 500_000, `42 pictures of speech: ${other} planned, 190502 made`);
  const moving = estimateEncodedSpanBytes({ ...speech, srcSpanBytes: 1_500_000 });
  assert.ok(moving.reserveBytes > 3_000_000, 'keep room for movement even when the key picture is large');
  const { bytes } = estimateEncodedSpanBytes(speech);
  assert.ok(bytes >= 1_847_525 && bytes < 3_000_000, `six seconds of speech: ${bytes} planned, 1847525 made`);
  const large = estimateEncodedSpanBytes({ ...speech, srcSpanBytes: 12_000_000 });
  assert.ok(large.bytes >= 18_000_000 && large.reserveBytes >= large.bytes, 'a large source span still counts');
});

test('the file size stays close to real exports, even with ten cuts in 22 seconds', () => {
  // Seven recorded exports at 720p and 1080p, including 60 fps. The last two
  // rows are ten short excerpts each. Charging for a worst case on each side of a cut
  // used to turn 17.2 MB into 91.2 MB. The reserve may be large, the estimate must stay useful.
  // width, height, fps, target, copied pictures + sound + container, file size, previous estimate,
  // then [duration in us, bytes of the nearest key picture, source bytes] per new stretch.
  const edits = [
    [1920, 1080, 30_000 / 1001, 23_476_839, 19_653_809, 20_493_890, 21_166_540, [
      [274_017, 279_166, 819_646],
    ]],
    [1920, 1080, 30_000 / 1001, 16_802_344, 43_763_352, 46_047_053, 50_104_336, [
      [1_267_933, 221_638, 2_084_053], [1_001_000, 154_373, 1_734_992],
    ]],
    [1920, 1080, 24_000 / 1001, 23_532_919, 28_197_226, 55_190_055, 61_296_174, [
      [8_800_458, null, 19_824_073],
    ]],
    [1280, 720, 59.940059669107676, 6_028_914, 4_397_968, 5_098_459, 5_679_707, [
      [1_004_337, 123_651, 649_290], [38_713, 124_941, 34_013],
    ]],
    [1280, 720, 30, 2_838_673, 2_278_302, 2_542_089, 3_050_189, [
      [898_700, 118_808, 345_182], [34_633, 111_753, 134],
    ]],
    [1920, 1080, 30, 6_002_926, 7_274_527, 17_235_079, 22_513_147, [
      [1_296_667, 134_675, 1_083_663], [70_000, 121_939, 63_937], [2_200_000, 78_758, 839_320],
      [215_715, 120_962, 224_777], [50_952, 85_455, 8349], [258_571, 150_699, 291_805],
      [74_762, 47_977, 52_858], [34_762, 86_914, 36_370], [65_238, 86_914, 21_401],
      [2_200_000, 93_049, 998_431], [1_687_143, 108_915, 726_943], [79_523, 127_046, 56_679],
      [2_200_000, 176_205, 1_242_270], [1_972_857, 59_620, 782_100], [60_477, 67_691, 27_899],
      [749_048, 88_919, 566_141], [84_286, 87_365, 61_593],
    ]],
    [1920, 1080, 24, 2_635_529, 2_362_060, 5_972_625, 11_696_548, [
      [2_200_000, 5138, 673_347], [2_200_000, 5138, 836_942], [2_200_000, 211_372, 1_338_976],
      [2_200_000, 211_372, 874_052], [662_500, 211_372, 221_377], [815_278, 31_005, 383_756],
      [593_056, 27_564, 183_533], [2_200_000, 13_510, 399_659], [1_065_278, 13_510, 143_878],
      [9722, 13_510, 163], [1_009_723, 13_510, 9049],
    ]],
  ];
  const ratios = [];
  for (const [width, height, framerate, encBitRate, copied, made, previous, spans] of edits) {
    let estimate = copied, reserve = copied;
    for (const [spanUs, keyBytes, srcSpanBytes] of spans) {
      const size = estimateEncodedSpanBytes({ encoder: { width, height, framerate }, spanUs, encBitRate, keyBytes, srcSpanBytes });
      estimate += size.bytes;
      reserve += size.reserveBytes;
    }
    assert.equal(estimate, previous);
    assert.ok(estimate < 2 * made && reserve >= made, `${estimate} planned, ${reserve} reserved, ${made} made`);
    ratios.push(estimate / made);
  }
  const median = ratios.sort((a, b) => a - b)[Math.floor(ratios.length / 2)];
  assert.ok(median >= 1 && median <= 1.15, `median estimate/file size: ${median}`);
});

test('isHevcBridgeWorthwhile and planCopy skip slow HEVC bridges on short clips but keep long clips', async () => {
  // Pure cost-gate cases.
  assert.equal(isHevcBridgeWorthwhile({ encodedUs: 700_000, totalOutUs: 3_400_000, bridgeCount: 1, speedRatio: 1.5, bridgeDecode: 'browser' }), true);
  assert.equal(isHevcBridgeWorthwhile({ encodedUs: 700_000, totalOutUs: 3_400_000, bridgeCount: 1, speedRatio: 15, bridgeDecode: 'ffmpeg' }), false);
  assert.equal(isHevcBridgeWorthwhile({ encodedUs: 66_667, totalOutUs: 2_000_000, bridgeCount: 1, speedRatio: 15, bridgeDecode: 'ffmpeg' }), false);
  assert.equal(isHevcBridgeWorthwhile({ encodedUs: 2_000_000, totalOutUs: 60_000_000, bridgeCount: 1, speedRatio: 15, bridgeDecode: 'ffmpeg' }), true);
  assert.equal(isHevcBridgeWorthwhile({ encodedUs: 3_000_000, totalOutUs: 569_000_000, bridgeCount: 2, speedRatio: 30, bridgeDecode: 'ffmpeg' }), true);
  assert.equal(isHevcBridgeWorthwhile({ encodedUs: 0, totalOutUs: 2_000_000, bridgeCount: 0, speedRatio: 30, bridgeDecode: 'ffmpeg' }), true);

  // End-to-end planCopy with a simulated slow HEVC encoder (15 ms/frame + 40 ms cold start) vs fast H.264 (1 ms/frame + 30 ms cold start).
  const prevVE = globalThis.VideoEncoder;
  const prevVF = globalThis.VideoFrame;
  const prevEVC = globalThis.EncodedVideoChunk;
  const hvccLim = Uint8Array.from([1, 33, 96, 0, 0, 0, 176, 0, 0, 0, 0, 0, 60, 240, 0, 252, 253, 248, 248, 0, 0, 15, 3, 160, 0, 1, 0, 23, 64, 1, 12, 1, 255, 255, 33, 96, 0, 0, 3, 0, 176, 0, 0, 3, 0, 0, 3, 0, 60, 60, 9, 161, 0, 1, 0, 30, 66, 1, 1, 33, 96, 0, 0, 3, 0, 176, 0, 0, 3, 0, 0, 3, 0, 60, 160, 8, 8, 9, 22, 115, 228, 145, 34, 111, 229, 193, 162, 0, 1, 0, 8, 68, 1, 192, 37, 47, 5, 50, 64]);
  const annexbLim = normalizeBridgeChunk('hevc', Uint8Array.from([0, 0, 0, 4, 38, 1, 0xaa, 0xbb]), true, hvccLim);
  let hevcSpeedProbes = 0;
  globalThis.VideoFrame = class FakeVF { close() {} };
  globalThis.EncodedVideoChunk = class FakeEVC {};
  globalThis.VideoEncoder = class SlowHevcVE {
    static async isConfigSupported(cfg) {
      return { supported: (cfg.codec.startsWith('hvc1.1.6.') && cfg.hevc?.format === 'annexb') || cfg.codec.startsWith('avc1.') };
    }
    constructor({ output }) { this._out = output; this.state = 'unconfigured'; this.encodeQueueSize = 0; this._frames = []; }
    configure(cfg) { this._cfg = cfg; this.state = 'configured'; }
    encode(_vf, { keyFrame }) {
      this._frames.push(keyFrame);
      if (this._cfg.codec.startsWith('hvc1.') && this._frames.length === 8) hevcSpeedProbes++;
    }
    async flush() {
      const isHevc = this._cfg.codec.startsWith('hvc1.');
      const n = this._frames.length;
      if (n >= 8) {
        // Simulate cold-start latency followed by steady-state per-frame emission.
        await new Promise((r) => setTimeout(r, isHevc ? 40 : 30));
        this._out({ type: 'key', byteLength: annexbLim.byteLength, copyTo: (dst) => dst.set(annexbLim) }, {});
        await new Promise((r) => setTimeout(r, isHevc ? 15 * (n - 1) : 1 * (n - 1)));
        for (let i = 1; i < n; i++) {
          this._out({ type: this._frames[i] ? 'key' : 'delta', byteLength: annexbLim.byteLength, copyTo: (dst) => dst.set(annexbLim) }, {});
        }
      } else {
        for (const kf of this._frames) {
          this._out({ type: kf ? 'key' : 'delta', byteLength: annexbLim.byteLength, copyTo: (dst) => dst.set(annexbLim) }, {});
        }
      }
      this._frames = [];
    }
    close() { this.state = 'closed'; }
  };
  try {
    const ffFake = {
      openReader() {
        return {
          cut(_idx, atUs, edgeCode) {
            if (edgeCode === 0) return { answer: CUT.OK, nearest: [atUs, atUs] };
            return { answer: CUT.NO, nearest: [0, 2_000_000] };
          },
          bytes() { return null; },
          close() {},
        };
      },
    };
    const makeInfo = (durationUs) => ({
      video: 0, audio: null, durationUs, missing: null,
      streams: [{ codec: 'hevc', width: 320, height: 180, pixelFormat: 'yuv420p', hdr: false, fullRange: false, fpsNum: 30, fpsDen: 1, bitRate: 1_000_000, sarNum: 1, sarDen: 1, primaries: 1, matrix: 1 }],
    });
    // Short 4s clip (1.3s..4.0s, 0.7s bridge) rejected by slow HEVC bridge gate -> falls back to fast H.264 re-encode.
    const shortPlan = await planCopy(ffFake, {
      blob: { size: 500_000 }, info: makeInfo(4_000_000), config: { depth: 8, transfer: 1, description: hvccLim },
      edit: complete({ parts: [{ startUs: 1_300_000, endUs: 4_000_000 }] }, 4_000_000),
      size: { width: 320, height: 180, fpsNum: 30, fpsDen: 1, bitRate: 2_000_000 }, sound: false, prefer: { decode: 'ffmpeg' },
    });
    assert.equal(shortPlan.possible, false);
    assert.equal(shortPlan.because, 'slow-encoder');
    assert.equal(hevcSpeedProbes, 1);

    // Long 120s clip (1.3s..120s, same 0.7s bridge) reuses cached speed ratio and still smart-cuts.
    const longPlan = await planCopy(ffFake, {
      blob: { size: 15_000_000 }, info: makeInfo(120_000_000), config: { depth: 8, transfer: 1, description: hvccLim },
      edit: complete({ parts: [{ startUs: 1_300_000, endUs: 120_000_000 }] }, 120_000_000),
      size: { width: 320, height: 180, fpsNum: 30, fpsDen: 1, bitRate: 2_000_000 }, sound: false, prefer: { decode: 'ffmpeg' },
    });
    assert.equal(longPlan.possible, true);
    assert.equal(longPlan.smart, true);
    assert.equal(longPlan.encodedUs, 700_000);
    assert.equal(longPlan.encodedBytes, estimateEncodedSpanBytes({
      encoder: longPlan.smartEncoder, encBitRate: longPlan.smartEncoder.bitrate, spanUs: longPlan.encodedUs,
    }).bytes);
    assert.equal(hevcSpeedProbes, 1, 'speed probe result must be cached per engine');
  } finally {
    globalThis.VideoEncoder = prevVE;
    globalThis.VideoFrame = prevVF;
    globalThis.EncodedVideoChunk = prevEVC;
  }
});

test('copyPictures reports monotonic progress during slow bridge encoding before copy steps start', async () => {
  const prevVE = globalThis.VideoEncoder;
  const prevVF = globalThis.VideoFrame;
  const hvccLim = Uint8Array.from([1, 33, 96, 0, 0, 0, 176, 0, 0, 0, 0, 0, 60, 240, 0, 252, 253, 248, 248, 0, 0, 15, 3, 160, 0, 1, 0, 23, 64, 1, 12, 1, 255, 255, 33, 96, 0, 0, 3, 0, 176, 0, 0, 3, 0, 0, 3, 0, 60, 60, 9, 161, 0, 1, 0, 30, 66, 1, 1, 33, 96, 0, 0, 3, 0, 176, 0, 0, 3, 0, 0, 3, 0, 60, 160, 8, 8, 9, 22, 115, 228, 145, 34, 111, 229, 193, 162, 0, 1, 0, 8, 68, 1, 192, 37, 47, 5, 50, 64]);
  const annexbKey = normalizeBridgeChunk('hevc', Uint8Array.from([0, 0, 0, 4, 38, 1, 0xaa, 0xbb]), true, hvccLim);
  const annexbDelta = Uint8Array.from([0, 0, 0, 1, 2, 1, 0x11, 0x22]);
  globalThis.VideoFrame = class FakeVF {
    constructor(_data, init) { this.timestamp = init.timestamp; this.duration = init.duration; }
    close() {}
  };
  globalThis.VideoEncoder = class SlowBridgeVE {
    constructor({ output }) { this._out = output; this.state = 'unconfigured'; this.encodeQueueSize = 0; this._pending = []; this._n = 0; }
    configure() { this.state = 'configured'; }
    encode(vf, { keyFrame }) {
      const ts = vf.timestamp;
      const delay = ++this._n * 35;
      this.encodeQueueSize++;
      const p = new Promise((resolve) => setTimeout(() => {
        if (this.state === 'closed') return resolve();
        this.encodeQueueSize = Math.max(0, this.encodeQueueSize - 1);
        const bytes = keyFrame ? annexbKey : annexbDelta;
        this._out({ type: keyFrame ? 'key' : 'delta', timestamp: ts, byteLength: bytes.byteLength, copyTo: (dst) => dst.set(bytes) }, {});
        this.ondequeue?.();
        resolve();
      }, delay));
      this._pending.push(p);
    }
    async flush() { await Promise.all(this._pending); }
    close() { this.state = 'closed'; }
  };
  try {
    const w = 64;
    const h = 64;
    const heap = new Uint8Array((w * h * 3) >> 1);
    const planes = [{ offset: 0, stride: w }, { offset: w * h, stride: w >> 1 }, { offset: w * h + ((w * h) >> 2), stride: w >> 1 }];
    let stepStarted = false;
    let bridgeWritten = 0;
    const progressBeforeStep = [];
    const allProgress = [];
    const ff = {
      memoryBytes: 2048,
      heap,
      openReader() {
        let i = 0;
        const pts = [0, 500_000, 1_000_000, 1_033_333, 1_066_667, 1_100_000, 1_133_333, 1_166_667];
        return {
          seekVideo() {},
          readVideo() {
            if (i >= pts.length) return null;
            return { ptsUs: pts[i++], durationUs: 33_333, width: w, height: h, planes };
          },
          close() {},
        };
      },
      openJob() {
        return {
          enablePrefetch() {},
          setCopyWindow() {},
          writeBridgePacket() { bridgeWritten++; },
          step() { stepStarted = true; return STEP.DONE; },
          positionUs() { return stepStarted ? 4_000_000 : 0; },
          settleInputs() { return null; },
          finish() {},
          videoFrames() { return { bridge: bridgeWritten, copied: 90, muxed: bridgeWritten + 90 }; },
          close() {},
        };
      },
    };
    const info = {
      video: 0, audio: null, missing: null, durationUs: 5_000_000,
      streams: [{ codec: 'hevc', width: w, height: h, fpsNum: 30, fpsDen: 1, primaries: 1, matrix: 1, fullRange: false }],
    };
    const edit = complete({ parts: [{ startUs: 1_000_000, endUs: 5_000_000 }] }, 5_000_000);
    const smartRuns = [{
      input: 0, first: 0, last: 0, startUs: 1_000_000, endUs: 5_000_000, outStartUs: 0,
      copyStartUs: 1_200_000, copyEndUs: 5_000_000,
      headBridge: { startUs: 1_000_000, endUs: 1_200_000, outStartUs: 0 }, tailBridge: null,
    }];
    await copyPictures(ff, {
      blob: null, info, output: { settle: () => null }, edit,
      size: { width: w, height: h, fpsNum: 30, fpsDen: 1 },
      copy: COPY.PICTURES, sound: false, smartRuns,
      smartEncoder: { codec: 'hvc1.1.6.L90.B0', width: w, height: h, framerate: 30, bitrate: 500_000, latencyMode: 'quality' },
      smartBridgeDecode: 'ffmpeg',
      onProgress: (p) => {
        allProgress.push(p);
        if (!stepStarted) progressBeforeStep.push(p);
      },
    });
    assert.ok(progressBeforeStep.some((p) => p > 0 && p < 1), `expected progress ticks during bridge before copy loop, saw ${JSON.stringify(progressBeforeStep)}`);
    for (let i = 1; i < allProgress.length; i++) {
      assert.ok(allProgress[i] >= allProgress[i - 1], `progress must be monotonic: ${JSON.stringify(allProgress)}`);
    }
    assert.equal(allProgress.at(-1), 1);
  } finally {
    globalThis.VideoEncoder = prevVE;
    globalThis.VideoFrame = prevVF;
  }
});

const COVER = { startUs: S, endUs: 2 * S, x: 0.1, y: 0.2, width: 0.3, height: 0.4 };

test('a cover that cannot be is refused, and what it leaves out is filled in', () => {
  const full = { file: null, ...COVER, shape: 'box', look: 'blocks', strength: 2, colour: '#000000' };
  const covered = (given, durationUs = 9 * S) => complete({ covers: given }, durationUs).covers;
  assert.deepEqual(covered([COVER]), [full]);
  const other = { ...COVER, shape: 'round', look: 'plain', strength: 3, colour: '#FFaa00' };
  assert.deepEqual(covered([other, COVER]), [{ ...full, ...other, colour: '#ffaa00' }, full]); // in the order given: the last is on top
  assert.deepEqual(complete(complete({ covers: [other] }, 9 * S), 9 * S).covers, covered([other]));
  for (const none of [null, [], undefined]) assert.equal(complete(none === undefined ? {} : { covers: none }, 9 * S).covers, null);
  // To the end of the film it goes on, however its length was rounded.
  for (const endUs of [9 * S - 0.4, 9 * S, 20 * S, Infinity]) assert.equal(covered([{ ...COVER, endUs }])[0].endUs, Number.MAX_SAFE_INTEGER, `${endUs}`);
  assert.equal(covered([{ ...COVER, endUs: 9 * S - 1 }])[0].endUs, 9 * S - 1);

  for (const [given, what] of [
    [{}, ''], ['all', ''], [[null], '[0]'], [[COVER, 7], '[1]'], [[{ ...COVER, color: '#ffffff' }], '[0].color'], [Array(10_001).fill(COVER), ''], [[{ ...COVER, file: 1 }], '[0].file'],
    ...[{ startUs: -1 }, { startUs: NaN }, { startUs: '1' }, { startUs: 9 * S + 1, endUs: 10 * S }, { endUs: S }, { endUs: S - 1 }, { endUs: NaN }, { endUs: undefined }, { endUs: '9' }, { x: -0.01 }, { x: NaN },
      { x: '0' }, { width: 0 }, { width: 0.91 }, { width: undefined }, { width: '0.3' }, { y: 0.61 }, { y: Infinity }, { height: -0.1 }].map((wrong) => [[{ ...COVER, ...wrong }], '[0]']),
    [[{ ...COVER, shape: 'star' }], '[0].shape'], [[{ ...COVER, look: 'glass' }], '[0].look'], [[{ ...COVER, look: 0 }], '[0].look'],
    ...[0, 4, 1.5, '2'].map((strength) => [[{ ...COVER, strength }], '[0].strength']), ...['black', '#fff', '#00000g', 0, ['#000000']].map((colour) => [[{ ...COVER, colour }], '[0].colour']),
  ]) assert.throws(() => covered(given), { name: 'RangeError', message: `edit.covers${what} is not possible` }, JSON.stringify(given)?.slice(0, 200));

  // Of files that are joined each says which one it is of; where there is only one, that is clear.
  const files = { 1: 9 * S, 3: 4 * S };
  const of = (given, files) => complete({ parts: [{ file: 3, startUs: 0, endUs: 4 * S }], covers: given }, files).covers;
  assert.deepEqual(of([{ ...COVER, file: 3 }, { ...COVER, file: 1 }], files).map(({ file }) => file), [3, 1]);
  assert.equal(of([COVER], { 3: 4 * S })[0].file, 3);
  assert.equal(of([{ ...COVER, file: 3, endUs: 4 * S }], files)[0].endUs, Number.MAX_SAFE_INTEGER); // its own end, not that of another
  for (const file of [undefined, null, 2, '3']) assert.throws(() => of([{ ...COVER, file }], files), { message: 'edit.covers[0].file is not possible' });
});

test('a cover takes in each pixel of which it has a part, in blocks that begin at its corner, the larger the stronger it is', () => {
  const box = ({ x0, y0, x1, y1 }) => [x0, y0, x1, y1];
  assert.deepEqual(box(coverRect({ x: 0.101, y: 0.25, width: 0.1, height: 0.5 }, 100, 80)), [10, 20, 21, 60]);
  assert.deepEqual(box(coverRect({ x: 0.1 + 0.2, y: 0, width: 0.1, height: 1 }, 10, 10)), [3, 0, 4, 10]); // 0.30000000000000004
  assert.deepEqual(box(coverRect({ x: 0.95, y: 0, width: 0.2, height: 2 }, 100, 80)), [95, 0, 100, 80]); // what a page has in hand
  let seed = 7;
  const random = () => (seed = (seed * 48271) % 2147483647) / 2147483647;
  for (let i = 0; i < 400; i++) {
    const [width, height] = [64 + Math.floor(random() * 4000), 64 + Math.floor(random() * 2200)];
    const [w, h] = [Math.max(0.01, random() ** 2), Math.max(0.01, random() ** 2)];
    const cover = { x: random() * (1 - w), y: random() * (1 - h), width: w, height: h };
    const [rect, side] = [coverRect(cover, width, height), Math.min(width, height)];
    const own = Math.min(rect.width, rect.height);
    let last = null;
    for (const strength of [1, 2, 3]) {
      const what = `${JSON.stringify(cover)} in ${width}x${height}, ${strength}`;
      const { block, sigma } = coverStrength({ ...cover, strength }, width, height);
      assert.ok(last === null || (block > last.block && sigma > last.sigma), what);
      // A text of 22 lines of 1080 is gone, and so is a face that fills the cover.
      assert.ok(block > (side * 21.9) / 1080 && block > own / 5.1 && sigma > (side * 13.9) / 1080 && sigma > own / 7.1, what);
      const { xs, ys } = coverGrid({ ...cover, strength }, width, height);
      assert.deepEqual([xs[0], ys[0], xs.at(-1), ys.at(-1)], box(rect), what);
      const sizes = (at) => at.slice(1).map((edge, i) => edge - at[i]);
      // Only the last one along the longer side can be smaller, by half of it at most. A strip that is narrower than one has them as long.
      for (const [all, length] of [[sizes(xs), rect.width], [sizes(ys), rect.height]]) {
        const least = Math.min(length, block);
        assert.ok(all.every((size) => size >= least / 2 - 1 && size > 0) && all.slice(0, -1).every((size) => size >= least - 1), `${what}: ${all}`);
      }
      last = { block, sigma };
    }
  }
});

test('nothing of what a cover has is left in the picture as it is stored, however that is turned and whatever its pixels are like', () => {
  let seed = 11;
  const random = () => (seed = (seed * 48271) % 2147483647) / 2147483647;
  const pick = (of) => of[Math.floor(random() * of.length)];
  for (let i = 0; i < 600; i++) {
    const stream = { width: 16 + Math.floor(random() * 120), height: 16 + Math.floor(random() * 120), rotation: pick([0, 90, 180, 270]), ...pick([{ sarNum: 1, sarDen: 1 }, { sarNum: 4, sarDen: 3 }, { sarNum: 8, sarDen: 9 }, { sarNum: 0, sarDen: 1 }]) };
    const { width: cw, height: ch } = uprightSize(stream);
    const [w, h] = [Math.max(0.02, random()), Math.max(0.02, random())];
    const given = { ...COVER, x: pick([0, 1 - w, random() * (1 - w)]), y: pick([0, 1 - h, random() * (1 - h)]), width: w, height: h, shape: pick(['box', 'round']), look: pick(['blocks', 'blur', 'plain']), strength: pick([1, 2, 3]) };
    const [cover] = complete({ covers: [given] }, 9 * S).covers;
    const paint = paintFor(stream, cover, stream);
    const what = `${JSON.stringify(stream)} ${JSON.stringify(given)}: ${JSON.stringify(paint)}`;
    const [along, down] = [stream.width / (stream.rotation % 180 ? ch : cw), stream.height / (stream.rotation % 180 ? cw : ch)];
    // Where a corner of a pixel of the upright picture was before the picture was turned clockwise.
    const before = { 0: (x, y) => [x, y], 90: (x, y) => [y, cw - x], 180: (x, y) => [cw - x, ch - y], 270: (x, y) => [ch - y, x] }[stream.rotation];
    const isHidden = (x, y) => {
      const [u, v] = before(x, y);
      const [px, py] = [u * along, v * down];
      const isIn = px >= paint.left - 1e-6 && px <= paint.right + 1e-6 && py >= paint.top - 1e-6 && py <= paint.bottom + 1e-6;
      return isIn && (paint.round === null || ((px - paint.round.x) / paint.round.a) ** 2 + ((py - paint.round.y) / paint.round.b) ** 2 <= 1 + 1e-9);
    };
    const left = [];
    for (let y = 0; y < ch; y++) for (let x = 0; x < cw; x++) {
      if (coverContains(cover, cw, ch, x, y) && !(isHidden(x, y) && isHidden(x + 1, y) && isHidden(x, y + 1) && isHidden(x + 1, y + 1))) left.push(`${x},${y}`);
    }
    assert.deepEqual(left, [], what);
    // The colours of a film are stored by twos: no block has only one of the two.
    for (const [at, side] of [[paint.xs, stream.width], [paint.ys, stream.height]]) {
      assert.ok(at.every((edge, k) => (edge % 2 === 0 || edge === side) && (k === 0 || edge > at[k - 1])) && at[0] >= 0 && at.at(-1) <= side, what);
    }
    const cells = cellsOf(paint, cover, stream, 2);
    assert.ok(cells.every(Number.isFinite) && cells.length === 18 + paint.xs.length + paint.ys.length, what);
  }
});

test('a cover holds for whatever is on screen in any of its time', () => {
  const [early, late, other] = [{ ...COVER, startUs: S, endUs: 2 * S }, { ...COVER, startUs: 6 * S, endUs: 6.2 * S }, { ...COVER, startUs: 3 * S, endUs: 4 * S }];
  const edit = complete({ parts: [{ startUs: 0.5 * S, endUs: 1.9 * S }, { startUs: 6.1 * S, endUs: 8 * S }], covers: [early, late, other] }, 9 * S);
  for (const [fromUs, untilUs, n] of [[0, S, 0], [0, S + 1, 1], [2 * S - 1, 3 * S, 1], [2 * S, 3 * S, 0], [2 * S - 1, 3 * S + 1, 2], [0, 9 * S, 3]]) {
    assert.equal(coversAt(edit, edit.parts[0], { fromUs, untilUs }).length, n, `${fromUs} to ${untilUs}`);
  }
  assert.deepEqual(coversAt(complete({}, 9 * S), edit.parts[0], { fromUs: 0, untilUs: S }), []);
});

test('an edit with covers changes the pictures that they lie on, and copies the others', () => {
  const size = { width: 320, height: 180, fpsNum: 25, fpsDen: 1 };
  const stream = { width: 320, height: 180, sarNum: 1, sarDen: 1, rotation: 0, fpsNum: 25, fpsDen: 1, primaries: 1, matrix: 1, hdr: false, fullRange: false };
  assert.deepEqual(heldBy([{ startUs: 5, endUs: 9 }, { startUs: 0, endUs: 6 }, { startUs: S, endUs: 2 * S }, { startUs: 2.1 * S, endUs: 2.2 * S }, { startUs: S, endUs: 1.1 * S }]), [{ startUs: 0, endUs: 9 }, { startUs: S, endUs: 2.2 * S }]);
  assert.deepEqual(heldBy([]), []);
  const cover = (startUs, endUs, file) => ({ ...COVER, startUs, endUs, ...(file && { file }) });
  const one = (parts, covers) => complete({ parts, covers }, 20 * S);
  for (const [parts, covers, stays] of [
    [[{ startUs: 0, endUs: 20 * S }], [cover(5 * S, 6 * S)], false], [[{ startUs: 0, endUs: 5 * S }, { startUs: 6 * S, endUs: 20 * S }], [cover(5 * S, 6 * S)], true],
    [[{ startUs: 0, endUs: 5 * S + 1 }], [cover(5 * S, 6 * S)], false], [[{ startUs: 0, endUs: 5 * S }], null, true],
  ]) assert.equal(picturesStay(stream, one(parts, covers)), stays, JSON.stringify([parts, covers]));
  // What is covered of a file is told by the times there. It is changed wherever that is shown, and nothing else of the file is.
  const files = { 1: 20 * S, 2: 20 * S };
  const canvas = { width: 320, height: 180, fps: 25 };
  const parts = [{ file: 1, startUs: 4 * S, endUs: 8 * S }, { file: 2, startUs: 4 * S, endUs: 8 * S }, { file: 1, startUs: 0, endUs: 5.5 * S }, { file: 1, startUs: 5.9 * S, endUs: 9 * S }];
  const edit = complete({ canvas, parts, covers: [cover(5 * S, 6 * S, 1)] }, files);
  const covered = ({ file }) => (file === 1 ? [{ fromUs: 5 * S, untilUs: 6.04 * S }] : []);
  assert.deepEqual(dirtyIntervalsOf(edit, size, [], () => stream, covered), [
    { fromUs: S, untilUs: 2_040_000 }, { fromUs: 13 * S, untilUs: 13_640_000 },
  ]);
  // Without that, all of a file that has any.
  assert.deepEqual(dirtyIntervalsOf(edit, size, [], () => stream), [{ fromUs: 0, untilUs: 4 * S }, { fromUs: 8 * S, untilUs: 16_600_000 }]);
  assert.deepEqual(dirtyIntervalsOf(complete({ canvas, parts }, files), size, [], () => stream), []);
});

test('dirtyIntervalsOf marks overlays, PiP, transitions, zooms, fades, per-part changes and merges adjacent captions', () => {
  const size = { width: 320, height: 180, fpsNum: 25, fpsDen: 1 };
  const stream = { width: 320, height: 180, sarNum: 1, sarDen: 1, rotation: 0, fpsNum: 25, fpsDen: 1, primaries: 1, matrix: 1, hdr: false, fullRange: false };
  const streamOf = () => stream;

  // Dense captions separated by <= 1 frame (40 ms) merge into one span; distant ones stay separate.
  const base = complete({ parts: [{ startUs: 0, endUs: 20 * S }] }, 20 * S);
  const overlays = [
    completeOverlay({ fromUs: 1 * S, untilUs: 2 * S, width: 0.5, height: 0.1 }, 0),
    completeOverlay({ fromUs: 2 * S + 30_000, untilUs: 3.5 * S, width: 0.5, height: 0.1 }, 1),
    completeOverlay({ fromUs: 10 * S, untilUs: 12 * S, width: 0.5, height: 0.1 }, 2),
    completeOverlay({ fromUs: 15 * S, untilUs: 16 * S, x: 2, width: 0.5, height: 0.1 }, 3), // off-screen: ignored
  ];
  assert.deepEqual(dirtyIntervalsOf(base, size, overlays, streamOf), [
    { fromUs: 1 * S, untilUs: 3_520_000 }, // 3.5s snaps to frame 88 (3.52s @ 25fps) so frame 87 (3.48s) stays covered
    { fromUs: 10 * S, untilUs: 12 * S },
  ]);

  // Sub-frame overlay timestamps snap to exact affected frame boundaries (25 fps = 40 ms grid):
  // [8.49s, 10.49s) affects frames 213 (8.52s) .. 262 (10.48s) -> [8.52s, 10.52s);
  // [14.01s, 14.03s) falls strictly between frame 350 (14.00s) and 351 (14.04s) -> affects 0 frames.
  const subFrameOverlays = [
    completeOverlay({ fromUs: 8_490_000, untilUs: 10_490_000, width: 0.5, height: 0.1 }, 0),
    completeOverlay({ fromUs: 14_010_000, untilUs: 14_030_000, width: 0.5, height: 0.1 }, 1),
  ];
  assert.deepEqual(dirtyIntervalsOf(base, size, subFrameOverlays, streamOf), [
    { fromUs: 8_520_000, untilUs: 10_520_000 },
  ]);

  // Global fades, per-part fades, PiP, transitions, and per-part colour/zoom/tilt/fit/speed.
  const mixed = complete({
    canvas: { width: 320, height: 180, fps: 25 },
    fadeInUs: 0.4 * S,
    parts: [
      { file: 1, startUs: 0, endUs: 5 * S },
      { file: 2, startUs: 0, endUs: 5 * S, enter: { kind: 'dissolve', lengthUs: 0.4 * S } },
      { file: 1, startUs: 5 * S, endUs: 9 * S, speed: 2 }, // 2s output at [10s, 12s)
      { file: 1, startUs: 9 * S, endUs: 14 * S },
      { file: 1, startUs: 14 * S, endUs: 16 * S, look: 'mono' }, // 2s output at [17s, 19s)
    ],
    over: [{ file: 2, startUs: 0, endUs: 1 * S, atUs: 13 * S, box: { x: 0.6, y: 0.6, width: 0.3, height: 0.3 } }],
  }, { 1: 20 * S, 2: 20 * S });
  assert.deepEqual(dirtyIntervalsOf(mixed, size, [], streamOf), [
    { fromUs: 0, untilUs: 0.4 * S },
    { fromUs: 4.8 * S, untilUs: 5.2 * S },
    { fromUs: 10 * S, untilUs: 12 * S },
    { fromUs: 13 * S, untilUs: 14 * S },
    { fromUs: 17 * S, untilUs: 19 * S },
  ]);

  // Of zooms the frames in which less than all is seen. A zoom that sets out slowly is not one yet in its first frame.
  const near = (fromUs, untilUs, width, easeUs) => ({ fromUs, untilUs, x: 0, y: 0, width, easeUs });
  const zoomed = complete({ parts: [{ startUs: 0, endUs: 20 * S }], zooms: [
    near(2 * S, 4 * S, 0.5, 0),
    near(6 * S, 8 * S, 0.5, 0.6 * S), near(8 * S, 9 * S, 1, 0.3 * S), // it goes on to all of the picture, and has it at 8.3 s
    near(12 * S, 13 * S, 1, 0),
    near(19 * S, 25 * S, 0.5, 0), // beyond the end
  ] }, 20 * S);
  assert.deepEqual(dirtyIntervalsOf(zoomed, size, [], streamOf), [
    { fromUs: 2 * S, untilUs: 4 * S },
    { fromUs: 6_040_000, untilUs: 8_320_000 },
    { fromUs: 19 * S, untilUs: 20 * S },
  ]);
});

test('picture times keep every entry, even far out of order', () => {
  for (const times of [[40, 0, 80, 120], [-3, 5, 0, 0, 1, 6], [15, 14, 13, 12, 11, 10, 0, 0, -1, -2], []]) {
    const reader = new Reader({
      core: { _pion_ffmpeg_web_reader_times: () => times.length },
      check: (n) => n,
      take: () => Float64Array.from(times),
    }, 5n);
    assert.deepEqual(reader.pictureTimes(0), times.length ? Float64Array.from(times).sort() : null);
  }
});

test('a stretch without a picture of its own comes to nothing, and one that begins nobody knows when is not counted', () => {
  const asked = [];
  const reader = new Reader({ core: { _pion_ffmpeg_web_reader_bytes: (...args) => { asked.push(args); return 700n; } } }, 5n);
  assert.equal(reader.bytes(0, -80_000.4, 2000), 700);
  assert.deepEqual(asked, [[5n, 0, -80_000n, 2000n]]);
  assert.equal(reader.bytes(0, 2000, 2000), 0);
  assert.equal(reader.bytes(0, 2000, 1000), 0);
  assert.equal(reader.bytes(0, null, 2000), null);
  assert.equal(asked.length, 1);
});

test('copied pictures come to what the index of their file says, or else to all that this has between two cuts', () => {
  const file = (size, fpsNum, headers) => ({ blob: { size }, config: headers === undefined ? null : { description: new Uint8Array(headers) }, info: { video: 0, streams: [{ fpsNum, fpsDen: 1 }] } });
  const byFile = new Map([['told', file(90_000, 120, 40)], ['fast', file(9000, 120, 40)], ['slow', file(9000, 15)], ['faster', file(9000, 144)], ['uneven', file(9000, 1000)]]);
  const asked = [];
  const readers = new Map([
    ['told', { bytes: (...args) => { asked.push(args); return 700; } }],
    ['fast', { bytes: () => null }],
    ...['slow', 'faster', 'uneven'].map((name) => [name, { bytes: () => null }]),
  ]);
  const known = (decodedUs, place) => ({ decodedUs, place });
  const span = (run, name, start, end) => ({ run, file: name, startUs: 0, endUs: 2 * S, packets: packetsOf(start, end) });
  const counted = (spans, withHeaders = false, used = ['slow']) => copiedPictures({ joined: true, used: used.map((name) => byFile.get(name)), byFile }, readers, spans, withHeaders);
  // By the index, which has a row for each picture and its parameter sets in what it says.
  assert.deepEqual(counted([span(0, 'told', known(-80_000, 100), known(1_920_000, 5000))], true), { bytes: 700, places: [] });
  assert.deepEqual(asked, [[0, -80_000, 1_920_000]]);
  // Without one, with a row for each picture, of at least 60 a second: a film may have as many now and then, whatever its rate says.
  assert.deepEqual(counted([span(3, 'fast', known(null, 100), known(null, 5000))]), { bytes: 4900 + 240 * 30, places: [{ run: 3, from: 100, until: 5000 }] });
  assert.deepEqual(counted([span(3, 'slow', known(null, 100), known(null, 5000))]), { bytes: 4900 + 120 * 30, places: [{ run: 3, from: 100, until: 5000 }] });
  // Films have more than what an export is made with, 120, and 1000 is what FFmpeg says where the times have no rate.
  assert.equal(counted([span(3, 'faster', known(null, 100), known(null, 5000))]).bytes, 4900 + 288 * 30);
  assert.equal(counted([span(3, 'uneven', known(null, 100), known(null, 5000))]).bytes, 4900 + 120 * 30);
  // Each may be a key picture, and gets the parameter sets of its file where the export puts them there.
  assert.equal(counted([span(3, 'fast', known(null, 100), known(null, 5000))], true).bytes, 4900 + 240 * (30 + 20 + 40));
  assert.equal(counted([span(3, 'slow', known(null, 100), known(null, 5000))], true).bytes, 4900 + 120 * (30 + 20));
  // The head has the parameter sets of one of the files, whatever the pictures bring along.
  assert.equal(counted([span(3, 'slow', known(null, 100), known(null, 5000))], true, ['slow', 'fast', 'told']).bytes, 4900 + 120 * (30 + 20) + 40);
  // What a cut does not tell is taken as far as it may go, and so is a stretch that would end before it begins.
  assert.deepEqual(counted([span(1, 'slow', known(null, null), known(null, 5000))]).places, [{ run: 1, from: 0, until: 5000 }]);
  assert.deepEqual(counted([span(1, 'slow', known(null, 100), known(null, null))]).places, [{ run: 1, from: 100, until: 9000 }]);
  assert.deepEqual(counted([span(1, 'slow', known(null, 5000), known(null, 100))]), { bytes: 9000 + 120 * 30, places: [{ run: 1, from: 0, until: 9000 }] });
  // Several, in the order of the runs.
  assert.deepEqual(counted([
    span(0, 'slow', known(null, 0), known(null, 1000)), span(1, 'told', known(0, 0), known(S, 90)), span(2, 'fast', known(null, 10), known(null, 20)),
  ]), { bytes: 1000 + 120 * 30 + 700 + 10 + 240 * 30, places: [{ run: 0, from: 0, until: 1000 }, { run: 2, from: 10, until: 20 }] });
  assert.deepEqual(['none', 'copy', 'encode'].map((sound) => largestSize({ pictures: 5000, sound, soundBytes: 300, lengthUs: 2 * S })), [6536, 6836, 6536 + 42_000]);
  // 40 ms of 48 kHz AAC can take four packets with the encoder delay.
  assert.ok(largestSize({ pictures: 5000, sound: 'encode', lengthUs: 40_000 }) >= 6536 + 4 * 1024 * 160_000 / (48_000 * 8));
  const short = { pictures: 5000, sound: 'encode', lengthUs: 20_000, edit: { parts: [{ volume: 1 }] }, sounds: [] };
  const input = (sampleRate, channels) => [{ info: { audio: 0, streams: [{ sampleRate, channels }] } }];
  const stereo = input(16_000, 2);
  // One packet of sound and one of delay, at most 768 bytes per channel in each.
  assert.equal(largestSize({ ...short, inputs: stereo }), 6536 + 2 * 1280);
  assert.equal(largestSize({ ...short, inputs: input(8000, 1) }), 6536 + 2 * 768);
  assert.equal(largestSize({ ...short, inputs: [...stereo, ...stereo] }), largestSize(short));
  assert.equal(largestSize({ ...short, inputs: stereo, edit: { ...short.edit, denoise: true } }), largestSize(short));
  assert.equal(largestSize({ ...short, inputs: stereo, edit: { parts: [{ volume: 2 }] } }), largestSize(short));
});

test('a burst of AAC can take more space than the whole packets at the average rate', () => {
  const size = (pictures, sampleRate, lengthUs, edit) => largestSize({
    pictures, sound: 'encode', lengthUs, edit, sounds: [],
    inputs: [{ info: { audio: 0, streams: [{ sampleRate, channels: 2 }] } }],
  });
  // Measured sizes with a click across two cuts and a burst after denoising.
  const two = { parts: [{ startUs: 1_000_000, endUs: 1_100_000 }, { startUs: 2_165_806, endUs: 2_293_806 }], volume: 0.5 };
  assert.ok(size(3439, 44_100, 228_000, two) >= 11_426);
  assert.ok(size(11_335, 24_000, 700_000, { parts: [{}], volume: 0.5, denoise: true }) >= 28_281);
  assert.equal(size(0, 44_100, 2_000_000, { parts: [{}] }), 1536 + 42_000);
});

test('planPatch respects the 60% dirty cap, reports encodedUs, and refuses rotated/hdr/bad-codec streams', async () => {
  const prevVE = globalThis.VideoEncoder;
  const prevVF = globalThis.VideoFrame;
  const prevEVC = globalThis.EncodedVideoChunk;
  const spsNal = Uint8Array.from([0x67, 0x64, 0x00, 0x1e, 0xac, 0xd9, 0x40, 0xa0, 0x2f, 0x97, 0x01, 0x6a, 0x02, 0x02, 0x02, 0x80]);
  const avccLim = Uint8Array.from([1, spsNal[1], spsNal[2], spsNal[3], 0xff, 0xe1, 0, spsNal.length, ...spsNal, 1, 0, 4, 0x68, 0xee, 0x3c, 0x80]);
  const spsLim = Uint8Array.from([0, 0, 0, 1, ...spsNal, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80, 0, 0, 0, 1, 0x65, 0x88]);
  globalThis.VideoFrame = class FakeVF { constructor(_d, i) { this.timestamp = i.timestamp; } close() {} };
  globalThis.EncodedVideoChunk = class FakeEVC { constructor(i) { Object.assign(this, i); } };
  globalThis.VideoEncoder = class FakeVE {
    static async isConfigSupported(cfg) { return { supported: true, config: cfg }; }
    constructor({ output }) { this._out = output; this.state = 'unconfigured'; this.encodeQueueSize = 0; }
    configure() { this.state = 'configured'; }
    encode(vf) { this._out({ type: 'key', timestamp: vf.timestamp, byteLength: spsLim.byteLength, copyTo: (d) => d.set(spsLim) }, {}); }
    async flush() {}
    close() { this.state = 'closed'; }
  };
  try {
    // Films whose pictures are decoded two before they are shown, with a key picture every other second, and which have as many bytes in each.
    const EARLY = 80_000;
    const PER_SECOND = 62_500;
    const cutAt = (atUs, edgeCode) => {
      const gop = 2 * S, prev = Math.floor(atUs / gop) * gop, next = Math.ceil(atUs / gop) * gop;
      const nearest = edgeCode === 0 ? prev : next;
      return { answer: atUs % gop === 0 ? CUT.OK : CUT.NO, nearest: [prev, next], decodedUs: nearest - EARLY, place: (nearest / S) * PER_SECOND };
    };
    const counted = [];
    const ffFake = {
      openReader() {
        return {
          cut: (_idx, atUs, edgeCode) => cutAt(atUs, edgeCode),
          bytes(_idx, a, b) {
            counted.push([a, b]);
            return Math.max(0, Math.round(((b - a) * 2_000_000) / 8e6));
          },
          close() {},
        };
      },
    };
    const makeStream = (more = {}) => ({
      codec: 'h264', width: 320, height: 180, pixelFormat: 'yuv420p', hdr: false, fullRange: false,
      rotation: 0, fpsNum: 25, fpsDen: 1, bitRate: 2_000_000, sarNum: 1, sarDen: 1, primaries: 1, matrix: 1, ...more,
    });
    const makeGiven = (streamMore, editMore, overlays = []) => ({
      blob: { size: 5_000_000 },
      info: { video: 0, audio: null, durationUs: 20 * S, missing: null, streams: [makeStream(streamMore)] },
      config: { depth: 8, transfer: 1, description: avccLim },
      edit: complete({ parts: [{ startUs: 0, endUs: 20 * S }], ...editMore }, 20 * S),
      size: { width: 320, height: 180, fpsNum: 25, fpsDen: 1, bitRate: 2_000_000 },
      sound: false,
      overlays,
      prefer: { decode: 'ffmpeg' },
    });

    // Small 3s title overlay on 20s clip -> expands to [0, 4s) on 2s GOP -> possible, patch: true, encodedUs = 4s.
    const small = await planPatch(ffFake, makeGiven({}, {}, [completeOverlay({ fromUs: 0, untilUs: 3 * S, width: 0.4, height: 0.2 }, 0)]), { possible: false, because: 'overlays', sound: 'none' });
    assert.equal(small.possible, true);
    assert.equal(small.patch, true);
    assert.equal(small.encodedUs, 4 * S);
    assert.equal(small.bytes - small.encodedBytes, 4_000_000 + avccLim.length + 1536, 'only the copied 16 seconds, parameter sets and MP4 header');
    assert.equal(small.cleanWindows.length, 1);
    assert.deepEqual([small.cleanWindows[0].inStart, small.cleanWindows[0].inEnd], [4 * S, 20 * S]);
    assert.deepEqual(counted[0], [4 * S - EARLY, 20 * S - EARLY], 'what is copied is counted by when it is decoded');

    // Both plans must use the picked encoder and what the reader knows about
    // each stretch. Here the source dominates the estimate, the encoder the reserve.
    const indexed = {
      openReader: () => ({
        ...ffFake.openReader(),
        keyframeBytes: () => 45_678,
        bytes: (_idx, a, b) => Math.round(((b - a) * 320_000) / S),
      }),
    };
    const cut = { parts: [{ startUs: S, endUs: 19 * S }] };
    const clipped = await planCopy(indexed, makeGiven({}, cut));
    const hd = { width: 1920, height: 1080 };
    const wide = makeGiven(hd, cut);
    const fullHD = await planCopy(indexed, { ...wide, size: { ...wide.size, ...hd } });
    assert.equal(fullHD.smartEncoder.width, hd.width);
    const titled = await planPatch(indexed, makeGiven({}, {}, [0, 19].map((t) =>
      completeOverlay({ fromUs: t * S, untilUs: (t + 1) * S, width: 0.4, height: 0.2 }, 0))));
    for (const [plan, seconds] of [[clipped, 1], [fullHD, 1], [titled, 2]]) {
      assert.equal(plan.possible, true);
      assert.equal(plan.encodedUs, 2 * seconds * S);
      const { bytes, reserveBytes } = estimateEncodedSpanBytes({
        spanUs: seconds * S, encBitRate: plan.smartEncoder.bitrate, encoder: plan.smartEncoder, keyBytes: 45_678, srcSpanBytes: seconds * 320_000,
      });
      assert.equal(bytes, seconds * 480_000 + 45_678 + 4096);
      assert.ok(reserveBytes > bytes);
      assert.equal(plan.encodedBytes, 2 * bytes);
      assert.equal(plan.reserveBytes - plan.bytes, 2 * (reserveBytes - bytes));
    }

    // Low-bitrate 1080p stream caps bridge encoder target at 2*sourceBitRate + fullBitRate/4 instead of
    // fullBitRate (keeping both encoder target and plan.copy.bytes proportional to low-bitrate sources).
    const lowBrGiven = {
      blob: { size: 1_750_000 },
      info: { video: 0, audio: null, durationUs: 20 * S, missing: null, streams: [makeStream({ width: 1920, height: 1080, fpsNum: 30, fpsDen: 1, bitRate: 700_000 })] },
      config: { depth: 8, transfer: 1, description: avccLim },
      edit: complete({ parts: [{ startUs: 0, endUs: 20 * S }] }, 20 * S),
      size: { width: 1920, height: 1080, fpsNum: 30, fpsDen: 1, bitRate: 8_000_000 },
      sound: false,
      overlays: [completeOverlay({ fromUs: 0, untilUs: 9 * S, width: 0.4, height: 0.2 }, 0)],
      prefer: { decode: 'ffmpeg' },
    };
    const lowBrPlan = await planPatch(ffFake, lowBrGiven, { possible: false, because: 'overlays', sound: 'none' });
    assert.equal(lowBrPlan.possible, true);
    assert.equal(lowBrPlan.patch, true);
    const expectedFloor = Math.round(700_000 * 2 + 8_000_000 / 4);
    assert.equal(lowBrPlan.smartEncoder.bitrate, expectedFloor);
    const copiedEst = Math.round((10 * S * 2_000_000) / 8e6);
    const minHonest = copiedEst + Math.round((expectedFloor * 10 * S) / 8e6);
    assert.ok(lowBrPlan.bytes >= minHonest, `patch estimate ${lowBrPlan.bytes} must never undercut configured encoder bitrate (${minHonest})`);
    assert.ok(lowBrPlan.bytes < 8_500_000, `low-bitrate 1080p estimate should stay well below full 8 Mbps target, got ${lowBrPlan.bytes}`);

    // Sound-copy delegation to C (`ff.soundPlan`: null, or how many bytes it adds) and how large the file gets, in planPatch and planCopy.
    const soundCalls = [];
    const audioReader = (soundBytes, indexed = true) => ({
      soundPlan(readers, runs, whole, places) {
        soundCalls.push({ readers: readers.length, runs, whole, places });
        return soundBytes;
      },
      openReader() {
        return {
          cut: (_idx, atUs, edgeCode) => cutAt(atUs, edgeCode),
          bytes(idx, a, b) {
            if (!indexed) return null;
            return Math.max(0, Math.round(((b - a) * (idx === 1 ? 128_000 : 400_000)) / 8e6));
          },
          keyframeBytes() {
            return indexed ? 40_000 : null;
          },
          close() {},
        };
      },
    });
    const makeAudioGiven = (parts, audioStream = {}, editMore = {}) => ({
      blob: { size: 2_500_000 },
      info: {
        video: 0, audio: 1, durationUs: 40 * S, missing: null,
        streams: [
          makeStream({ width: 1280, height: 720, bitRate: 400_000 }),
          { kind: 'audio', codec: 'aac', sampleRate: 48_000, channels: 2, durationUs: 34 * S, bitRate: 128_000, ...audioStream },
        ],
      },
      config: { depth: 8, transfer: 1, description: avccLim },
      edit: complete({ parts, ...editMore }, 40 * S),
      size: { width: 1280, height: 720, fpsNum: 25, fpsDen: 1, bitRate: 800_000 },
      sound: true,
      overlays: [],
      prefer: { decode: 'ffmpeg' },
    });
    const tailPatch = await planPatch(
      audioReader(null),
      makeAudioGiven([{ startUs: 34 * S, endUs: 40 * S, brightness: 0.15 }, { startUs: 0, endUs: 34 * S }]),
      { possible: false, because: 'changed', sound: 'encode' },
    );
    assert.deepEqual([tailPatch.possible, tailPatch.patch, tailPatch.sound], [true, true, 'encode']);
    assert.deepEqual(soundCalls.at(-1), {
      readers: 1,
      runs: [{ readerIdx: 0, startUs: 34 * S, endUs: 40 * S }, { readerIdx: 0, startUs: 0, endUs: 34 * S }],
      whole: false,
      places: [],
    });
    const changedBase = { possible: false, because: 'changed', sound: 'encode' };
    const brightStart = (endUs) => makeAudioGiven([{ startUs: 0, endUs: 10 * S, brightness: 0.15 }, { startUs: 10 * S, endUs }]);
    const coveredPatch = await planPatch(audioReader(70_000), brightStart(34 * S), changedBase);
    assert.deepEqual([coveredPatch.possible, coveredPatch.patch, coveredPatch.sound], [true, true, 'copy']);
    const wholeFile = makeAudioGiven([{ startUs: 0, endUs: 40 * S }], { channels: 6, durationUs: 40 * S });
    const wholeCopy = await planCopy(audioReader(70_000), wholeFile);
    assert.deepEqual([wholeCopy.possible, wholeCopy.sound], [true, 'copy']);
    assert.equal(wholeCopy.encodedBytes, 0);
    assert.equal(wholeCopy.reserveBytes, wholeCopy.bytes);
    assert.deepEqual([soundCalls.at(-1).whole, soundCalls.at(-1).places], [true, []]);
    const unindexedPatch = await planPatch(audioReader(null, false), brightStart(40 * S), changedBase);
    assert.deepEqual([unindexedPatch.possible, unindexedPatch.patch, unindexedPatch.sound], [true, true, 'encode']);
    assert.ok(unindexedPatch.bytes >= Math.round((400_000 * 30 * S + 800_000 * 10 * S + 160_000 * 40 * S) / 8e6),
      `unindexed patch bytes ${unindexedPatch.bytes} must include copied + encoded video + encoded audio`);

    // What the sound adds is what C says, with an index and without one, and no more is made of it.
    for (const [name, plan] of [
      ['patched', (soundBytes, indexed) => planPatch(audioReader(soundBytes, indexed), brightStart(34 * S), changedBase)],
      ['whole', (soundBytes, indexed) => planCopy(audioReader(soundBytes, indexed), wholeFile)],
      ['cut', (soundBytes, indexed) => planCopy(audioReader(soundBytes, indexed), makeAudioGiven([{ startUs: 2 * S, endUs: 8 * S }]))],
    ]) {
      for (const indexed of [true, false]) {
        const [some, more] = [await plan(70_000, indexed), await plan(100_000, indexed)];
        assert.deepEqual([some.sound, more.sound, more.bytes - some.bytes], ['copy', 'copy', 30_000], `${name}, ${indexed ? 'indexed' : 'without an index'}`);
      }
    }

    // Without an index the pictures are all that the file has between two cuts. C hears of that, by the run, since the sound of that time lies in there too.
    const placesOf = async (plan, ...parts) => {
      const { bytes } = await plan(audioReader(70_000, false), makeAudioGiven(parts), changedBase);
      return { bytes, places: soundCalls.at(-1).places };
    };
    const [HEAD, ROWS] = [1536 + avccLim.length, 60 * 30];
    assert.deepEqual(await placesOf(planCopy, { startUs: 0, endUs: 40 * S }), { bytes: 2_500_000 + 40 * ROWS + 70_000 + HEAD, places: [{ run: 0, from: 0, until: 2_500_000 }] });
    assert.deepEqual(await placesOf(planCopy, { startUs: 6 * S, endUs: 8 * S }, { startUs: 2 * S, endUs: 4 * S }), {
      bytes: 4 * (PER_SECOND + ROWS) + 70_000 + HEAD,
      places: [{ run: 0, from: 6 * PER_SECOND, until: 8 * PER_SECOND }, { run: 1, from: 2 * PER_SECOND, until: 4 * PER_SECOND }],
    });
    // A run that is encoded whole has none, and the next one keeps its number.
    assert.deepEqual((await placesOf(planCopy, { startUs: 0.5 * S, endUs: 1.5 * S }, { startUs: 10.5 * S, endUs: 30.5 * S })).places, [{ run: 1, from: 12 * PER_SECOND, until: 30 * PER_SECOND }]);
    assert.deepEqual((await placesOf(planPatch, { startUs: 34 * S, endUs: 40 * S, brightness: 0.15 }, { startUs: 0, endUs: 34 * S })).places, [{ run: 1, from: 0, until: 34 * PER_SECOND }]);

    // Bug 1A guard: a COPY.PARTS audio-copy refusal thrown during advanceAudio inside encodeDirtySpan must keep
    // copying=true without videoCopyFailed=true so export retries COPY.PICTURES instead of falling back to full transcode;
    // by contrast, a video writeBridgePacket failure must still set videoCopyFailed=true.
    const runAudioFaultTest = async (failWhere, compact = false) => {
      let openCount = 0;
      const prefetchArgs = [];
      const w = 64, h = 64;
      const yPlane = w * h, uvPlane = (w * h) >> 2;
      const heap = new Uint8Array(yPlane + uvPlane * 2);
      const ffPatch = {
        memoryBytes: 1024,
        heap,
        openJob() {
          const isMain = openCount++ === 0;
          let pulled = 0;
          return {
            enablePrefetch(c) { prefetchArgs.push(c); },
            setCopyWindows() {},
            setPatchAudioLimit() {},
            settleInputs() { return null; },
            positionUs() { return 0; },
            writeBridgePacket() {
              if (failWhere === 'bridge') throw new FfmpegError(-10010, 'video: bridge mux failed');
            },
            step() {
              if (isMain) throw new FfmpegError(-10010, 'audio: stream ended before cut end');
              return pulled >= 30 ? STEP.DONE : STEP.MORE;
            },
            pull() {
              if (pulled >= 30) return false;
              const num = pulled++;
              return {
                number: num,
                planes: [
                  { offset: 0, stride: w },
                  { offset: yPlane, stride: w >> 1 },
                  { offset: yPlane + uvPlane, stride: w >> 1 },
                ],
              };
            },
            finish() {},
            close() {},
          };
        },
      };
      const fileObj = {
        blob: { size: 500_000 },
        info: {
          video: 0, audio: 1, durationUs: 4 * S, missing: null,
          streams: [
            makeStream({ width: w, height: h, fpsNum: 25, fpsDen: 1, bitRate: 400_000 }),
            { kind: 'audio', codec: 'aac', sampleRate: 48_000, channels: 2, durationUs: 4 * S, bitRate: 128_000 },
          ],
        },
        config: { depth: 8, transfer: 1, description: avccLim },
        prefer: { decode: 'ffmpeg' },
      };
      const editObj = complete({ parts: [{ startUs: 0, endUs: 2 * S, brightness: 0.15 }, { startUs: 2 * S, endUs: 4 * S }] }, 4 * S);
      const planObj = {
        inputs: [{ number: undefined, ...fileObj }],
        runs: [{ input: 0, first: 0, last: 1, startUs: 0, endUs: 4 * S, speed: 1, outStartUs: 0, outEndUs: 4 * S, windows: [{ cleanIdx: 0, runIdx: 0, inStart: 2 * S, inEnd: 4 * S, outStartUs: 2 * S, outEndUs: 4 * S }] }],
        cleanWindows: [{ cleanIdx: 0, runIdx: 0, inStart: 2 * S, inEnd: 4 * S, outStartUs: 2 * S, outEndUs: 4 * S }],
        dirtySpans: [{ outStartUs: 0, outEndUs: 2 * S, beforeCleanIdx: 0 }],
        smartEncoder: { codec: 'avc1.64001e', width: w, height: h, framerate: 25, bitrate: 400_000, latencyMode: 'quality', avc: { format: 'annexb' } },
        smartBridgeDecode: 'ffmpeg',
        patchColorSpace: { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: false },
      };
      const output = { settle() { return null; } };
      try {
        await patchExport(ffPatch, {
          file: fileObj, plan: planObj, output, edit: editObj,
          size: { width: w, height: h, fpsNum: 25, fpsDen: 1, bitRate: 400_000 },
          copy: COPY.PARTS, sound: true, compact,
        });
        assert.fail(`expected ${failWhere} fault to throw`);
      } catch (err) {
        return { err, prefetchArgs };
      }
    };
    const { err: audioErr, prefetchArgs: audioPrefetch } = await runAudioFaultTest('audio', false);
    assert.deepEqual(audioPrefetch, [false], 'patchExport must forward compact=false to job.enablePrefetch');
    assert.equal(audioErr.copying, true, `advanceAudio error should stay copying=true: ${audioErr}`);
    assert.ok(!audioErr.videoCopyFailed, `advanceAudio error must NOT set videoCopyFailed=true: ${audioErr}`);
    const { err: bridgeErr, prefetchArgs: bridgePrefetch } = await runAudioFaultTest('bridge', true);
    assert.deepEqual(bridgePrefetch, [true], 'patchExport must forward compact=true to job.enablePrefetch');
    assert.equal(bridgeErr.copying, true, `writeBridgePacket error should set copying=true: ${bridgeErr}`);
    assert.equal(bridgeErr.videoCopyFailed, true, `writeBridgePacket error must set videoCopyFailed=true: ${bridgeErr}`);

    // A zoom at [5s, 7s) lies within the groups [4s, 8s); the pictures around them stay. One of 13s of 20s is too much.
    const zoomOf = (fromUs, untilUs) => makeGiven({}, { zooms: [{ fromUs, untilUs, x: 0.2, y: 0.2, width: 0.5 }] });
    const changed = { possible: false, because: 'changed', sound: 'none' };
    const zoomed = await planPatch(ffFake, zoomOf(5 * S, 7 * S), changed);
    assert.deepEqual([zoomed.possible, zoomed.patch, zoomed.encodedUs], [true, true, 4 * S]);
    assert.deepEqual(zoomed.cleanWindows.map(({ inStart, inEnd }) => [inStart, inEnd]), [[0, 4 * S], [8 * S, 20 * S]]);
    assert.deepEqual(await planPatch(ffFake, zoomOf(0, 13 * S), changed), changed);

    // > 60% dirty (13s of 20s) -> refused with base refusal ('overlays') or 'too-much' when called standalone.
    const bigOv = [completeOverlay({ fromUs: 0, untilUs: 13 * S, width: 0.4, height: 0.2 }, 0)];
    const overCapWithBase = await planPatch(ffFake, makeGiven({}, {}, bigOv), { possible: false, because: 'overlays', sound: 'none' });
    assert.deepEqual(overCapWithBase, { possible: false, because: 'overlays', sound: 'none' });
    const overCapRaw = await planPatch(ffFake, makeGiven({}, {}, bigOv));
    assert.equal(overCapRaw.possible, false);
    assert.equal(overCapRaw.because, 'too-much');

    // Rotated, HDR, 10-bit/non-H264/HEVC, and unrecognized color-matrix streams report exact refusal reason when standalone,
    // and preserve `baseRefusal` (e.g. 'transition' from planCopy) when planPatch declines after planCopy already refused.
    const ov = [completeOverlay({ fromUs: 0, untilUs: 2 * S, width: 0.4, height: 0.2 }, 0)];
    assert.equal((await planPatch(ffFake, makeGiven({ rotation: 90 }, {}, ov))).because, 'rotated');
    assert.equal((await planPatch(ffFake, makeGiven({ mirrored: true }, {}, ov))).because, 'rotated');
    assert.equal((await planPatch(ffFake, makeGiven({ hdr: true }, {}, ov))).because, 'hdr');
    assert.equal((await planPatch(ffFake, makeGiven({ pixelFormat: 'yuv420p10le' }, {}, ov))).because, 'codec');
    assert.equal((await planPatch(ffFake, makeGiven({ codec: 'vp9' }, {}, ov))).because, 'codec');
    const transBase = { possible: false, because: 'transition', sound: 'encode' };
    assert.deepEqual(await planPatch(ffFake, makeGiven({ codec: 'vp9' }, {}, ov), transBase), transBase);
    assert.deepEqual(await planPatch(ffFake, makeGiven({ fullRange: true }, {}, ov), transBase), transBase);
    assert.deepEqual(await planPatch(ffFake, makeGiven({ hdr: true }, {}, ov), transBase), transBase);
    for (const badMatrix of [9, 7, 4, 8, 0]) {
      const res = await planPatch(ffFake, makeGiven({ matrix: badMatrix }, {}, ov));
      assert.equal(res.possible, false, `matrix ${badMatrix} must be refused`);
      assert.equal(res.because, 'changed', `matrix ${badMatrix} refusal reason`);
    }
  } finally {
    globalThis.VideoEncoder = prevVE;
    globalThis.VideoFrame = prevVF;
    globalThis.EncodedVideoChunk = prevEVC;
  }
});

test('BS.1770 loudness meter: dual-mono, stereo, gating, subnormal flush, fused peaks, and volume up to 12', () => {
  assert.equal(LOUDNESS_RATE, 48000);
  // 1 kHz sine at amplitude 0.5 (-6.02 dBFS): K-weighting cancels the -0.691 offset so stereo reads ~ -6.02 LUFS,
  // and mono measured as dual-mono (matching playback/export duplicating mono to both sides) reads the same.
  const makeSine = (sec, ch, amp, freq = 1000, rate = 48000) => {
    const frames = Math.round(sec * rate);
    const out = new Float32Array(frames * ch);
    for (let i = 0; i < frames; i++) {
      const v = amp * Math.sin((2 * Math.PI * freq * i) / rate);
      for (let c = 0; c < ch; c++) out[i * ch + c] = v;
    }
    return { samples: out, frames };
  };

  const mono = new LoudnessMeter(48000, 1);
  const sMono = makeSine(2, 1, 0.5);
  const pMono = new Float32Array(10);
  mono.pushFloat32(sMono.samples, sMono.frames, pMono, 0, 2 * S);
  const lMono = mono.integrated();
  assert.ok(lMono !== null && Math.abs(lMono - -6.02) < 0.08, `dual-mono 1 kHz LUFS: ${lMono}`);
  assert.ok(pMono.every((v) => v > 0.49 && v < 0.51), `mono fused peaks: ${[...pMono]}`);

  const stereo = new LoudnessMeter(48000, 2);
  const sStereo = makeSine(2, 2, 0.5);
  const pStereo = new Float32Array(10);
  stereo.pushFloat32(sStereo.samples, sStereo.frames, pStereo, 0, 2 * S);
  const lStereo = stereo.integrated();
  assert.ok(lStereo !== null && Math.abs(lStereo - lMono) < 0.02, `stereo vs dual-mono: ${lStereo} vs ${lMono}`);
  assert.ok(pStereo.every((v) => v > 0.49 && v < 0.51), `stereo fused peaks: ${[...pStereo]}`);

  // Float peaks above 1.0 (e.g. unnormalized 5.1 downmix) clamp peaks to 1.0 while loudness uses unclamped float.
  const hot = new LoudnessMeter(48000, 2);
  const sHot = makeSine(1, 2, 1.4);
  const pHot = new Float32Array(4);
  hot.pushFloat32(sHot.samples, sHot.frames, pHot, 0, S);
  assert.ok(pHot.every((v) => v === 1), `hot peaks must clamp to 1: ${[...pHot]}`);
  assert.ok(hot.integrated() > lStereo + 8, `unclamped loudness: ${hot.integrated()}`);
  assert.throws(() => new LoudnessMeter(48000, 6), RangeError);

  // Short (< 0.4 s) and pure silence return null.
  const shortM = new LoudnessMeter(48000, 2);
  const sShort = makeSine(0.35, 2, 0.5);
  shortM.pushFloat32(sShort.samples, sShort.frames);
  assert.equal(shortM.integrated(), null);
  const silentM = new LoudnessMeter(48000, 2);
  silentM.pushFloat32(new Float32Array(48000 * 2 * 2), 48000 * 2);
  assert.equal(silentM.integrated(), null);

  // Relative -10 LU gate: 4 s of quiet (-37 LUFS) + 1 s of loud (-6 LUFS) gates out the quiet prefix.
  const gated = new LoudnessMeter(48000, 1);
  const quiet = makeSine(4, 1, 0.015);
  const loud = makeSine(1, 1, 0.5);
  gated.pushFloat32(quiet.samples, quiet.frames);
  gated.pushFloat32(loud.samples, loud.frames);
  const lGated = gated.integrated();
  assert.ok(lGated !== null && Math.abs(lGated - lMono) < 0.8, `relative gate should ignore -30 dB quiet prefix: ${lGated} vs ${lMono}`);

  // Long silence after a loud burst flushes biquad states to exact zero (prevents x86 subnormal slowdown).
  const flushM = new LoudnessMeter(48000, 2);
  const burst = makeSine(1, 2, 0.5);
  flushM.pushFloat32(burst.samples, burst.frames);
  flushM.pushFloat32(new Float32Array(48000 * 2 * 2), 48000 * 2);
  for (const arr of [flushM.z1a, flushM.z1b, flushM.z2a, flushM.z2b]) {
    assert.deepEqual([...arr], [0, 0], 'biquad state must flush to zero after silence');
  }

  // Non-48k bilinear coefficients agree with 48k on 1 kHz sine.
  assert.equal(biquadCoeffs(48000).s1.length, 5);
  const m24 = new LoudnessMeter(24000, 1);
  const s24 = makeSine(2, 1, 0.5, 1000, 24000);
  m24.pushFloat32(s24.samples, s24.frames);
  assert.ok(Math.abs(m24.integrated() - lMono) < 0.15, `24 kHz vs 48 kHz: ${m24.integrated()} vs ${lMono}`);

  // Volume cap relaxed to 12 on edit, part, and completeSound; > 12 refused; picturesStay unaffected.
  assert.equal(complete({ volume: 12 }, 2 * S).volume, 12);
  assert.equal(complete({ parts: [{ startUs: 0, endUs: S, volume: 11.25 }] }, 2 * S).parts[0].volume, 11.25);
  assert.throws(() => complete({ volume: 12.01 }, 2 * S), RangeError);
  assert.throws(() => complete({ parts: [{ startUs: 0, endUs: S, volume: 12.5 }] }, 2 * S), RangeError);
  const st = { width: 1280, height: 720, rotation: 0, sarNum: 1, sarDen: 1, fpsNum: 30, fpsDen: 1 };
  assert.equal(picturesStay(st, complete({ volume: 12 }, 2 * S)), true);
  assert.deepEqual(dirtyIntervalsOf(complete({ volume: 12 }, 2 * S), { width: 1280, height: 720, fpsNum: 30, fpsDen: 1 }, [], () => st), []);
});

test('music ducking: validation, sample-identical when off, envelope timing, zero inter-word pumping, 20 random warm starts, and mute video', () => {
  // 1. Validation & default in completeSound.
  assert.equal(completeSound({}, 0, 5 * S).duck, false);
  assert.equal(completeSound({ duck: true }, 0, 5 * S).duck, true);
  assert.equal(completeSound({ duck: false }, 0, 5 * S).duck, false);
  for (const bad of [1, 0, 'true', null, {}]) {
    assert.throws(() => completeSound({ duck: bad }, 0, 5 * S), { name: 'RangeError', message: 'edit.sounds[0].duck is not possible' });
  }

  const SR = 48_000;
  const CH = 4800; // 100 ms chunks
  const makeTone = (seconds, freq, amp) => {
    const n = Math.round(seconds * SR);
    const l = new Float32Array(n);
    const r = new Float32Array(n);
    for (let i = 0; i < n; i++) {
      const v = amp * Math.sin((2 * Math.PI * freq * i) / SR);
      l[i] = v;
      r[i] = v;
    }
    return [l, r];
  };
  const fakeFf = (tracks) => ({
    openJob(blob) {
      const src = tracks.get(blob);
      let pos = 0;
      return {
        pullSound() {
          if (pos >= src[0].length) return false;
          const end = Math.min(pos + CH, src[0].length);
          const out = [src[0].subarray(pos, end), src[1].subarray(pos, end)];
          pos = end;
          return out;
        },
        step() {},
        close() {},
      };
    },
  });
  const drainMix = (mix, own, fromSample = 0, durationSamples = own[0].length - fromSample) => {
    const endSample = fromSample + durationSamples;
    if (own !== null) {
      for (let i = fromSample; i < endSample; i += CH) {
        const j = Math.min(i + CH, endSample);
        mix.take([own[0].subarray(i, j), own[1].subarray(i, j)]);
      }
    }
    mix.take(false);
    const outL = [];
    const outR = [];
    while (!mix.done) {
      const piece = mix.next(Infinity);
      if (piece === null) break;
      outL.push(piece[0]);
      outR.push(piece[1]);
    }
    const total = outL.reduce((s, a) => s + a.length, 0);
    const L = new Float32Array(total);
    const R = new Float32Array(total);
    let at = 0;
    for (let k = 0; k < outL.length; k++) {
      L.set(outL[k], at);
      R.set(outR[k], at);
      at += outL[k].length;
    }
    return [L, R];
  };

  // Build 12 s speech-like track:
  // 0.0-1.0s silence | 1.0-4.2s speech with 200ms/280ms inter-word gaps | 4.2-6.0s silence | 6.0-9.5s speech | 9.5-12.0s silence
  const DUR = 12;
  const N = DUR * SR;
  const speech = [new Float32Array(N), new Float32Array(N)];
  const words = [
    [1.0, 1.5], [1.7, 2.2], [2.48, 3.0], [3.2, 3.7], [3.95, 4.2],
    [6.0, 6.7], [6.95, 7.6], [7.88, 8.6], [8.85, 9.5],
  ];
  for (const [a, b] of words) {
    const s0 = Math.round(a * SR);
    const s1 = Math.round(b * SR);
    for (let i = s0; i < s1; i++) {
      const v = 0.25 * Math.sin((2 * Math.PI * 1100 * i) / SR);
      speech[0][i] = v;
      speech[1][i] = v;
    }
  }
  const bgm = makeTone(DUR, 300, 0.2);
  const bgm2 = makeTone(DUR, 500, 0.15);
  const tracks = new Map([['bgm', bgm], ['bgm2', bgm2]]);
  const edit = complete({ parts: [{ startUs: 0, endUs: DUR * S }] }, DUR * S);

  // 2. duck: false is sample-for-sample identical to omitted duck.
  const sndOmit = [{ ...completeSound({}, 0, DUR * S), blob: 'bgm', index: 0, cutShort: false }];
  const sndFalse = [{ ...completeSound({ duck: false }, 0, DUR * S), blob: 'bgm', index: 0, cutShort: false }];
  const outOmit = drainMix(mixFor(fakeFf(tracks), sndOmit, edit, true, 0), speech);
  const outFalse = drainMix(mixFor(fakeFf(tracks), sndFalse, edit, true, 0), speech);
  assert.equal(Buffer.compare(Buffer.from(outOmit[0].buffer), Buffer.from(outFalse[0].buffer)), 0);
  assert.equal(Buffer.compare(Buffer.from(outOmit[1].buffer), Buffer.from(outFalse[1].buffer)), 0);

  // 3. Duck envelope behavior: attack ~35ms to -12dB, zero pumping across 200-280ms word gaps, full release after 350ms hold + 400ms release.
  const duck = new Duck();
  const gains = duck.gains(speech);
  const gainDbAt = (sec) => 20 * Math.log10(gains[Math.round(sec * SR)]);
  assert.equal(gains[Math.round(0.5 * SR)], 1, 'silence before speech stays at 0 dB');
  assert.ok(gainDbAt(1.06) <= -11.5, `attack should reach ~-12 dB within 60ms: ${gainDbAt(1.06)} dB`);
  // During 200ms and 280ms inter-word gaps (1.5-1.7s, 2.2-2.48s, 3.0-3.2s, 3.7-3.95s): zero pumping!
  for (let t = 1.1; t <= 4.5; t += 0.02) {
    assert.ok(gainDbAt(t) <= -11.9, `must not pump between words at ${t.toFixed(2)}s: ${gainDbAt(t).toFixed(2)} dB`);
  }
  // After 4.2s speech ends: 20ms window + 350ms hold = 4.57s still ducked; +400ms release = 4.97s -> full 0 dB by 5.05s.
  assert.ok(gainDbAt(4.5) <= -11.9, `still held at 4.5s: ${gainDbAt(4.5)} dB`);
  assert.ok(gainDbAt(4.77) > -9 && gainDbAt(4.77) < -3, `mid-release at 4.77s: ${gainDbAt(4.77)} dB`);
  assert.ok(gainDbAt(5.05) >= -0.05, `fully released by 5.05s: ${gainDbAt(5.05)} dB`);
  // Quiet sound below -34 dBFS (-40 dBFS) never triggers ducking.
  const quiet = makeTone(2, 1000, 0.01); // -43 dBFS RMS
  const quietGains = new Duck().gains(quiet);
  assert.equal(quietGains[quietGains.length - 1], 1);

  // 4. Full Mix with duck: true vs duck: false (music isolated by subtracting speech; peak < LOUDEST so limiter idle).
  const sndDuck = [{ ...completeSound({ duck: true }, 0, DUR * S), blob: 'bgm', index: 0, cutShort: false }];
  const fullDuck = drainMix(mixFor(fakeFf(tracks), sndDuck, edit, true, 0), speech);
  // Also test mixed tracks: bgm (duck: true) + bgm2 (duck: false) — bgm2 must NOT be ducked and must not trigger ducking.
  const sndBoth = [
    { ...completeSound({ duck: true }, 0, DUR * S), blob: 'bgm', index: 0, cutShort: false },
    { ...completeSound({ duck: false }, 0, DUR * S), blob: 'bgm2', index: 1, cutShort: false },
  ];
  const fullBoth = drainMix(mixFor(fakeFf(tracks), sndBoth, edit, true, 0), speech);
  const rmsDb = (arr, s0, s1) => {
    let acc = 0;
    for (let i = s0; i < s1; i++) acc += arr[i] * arr[i];
    return 10 * Math.log10(acc / (s1 - s0) + 1e-12);
  };
  const bgmFullAt = (out, sec, durSec = 0.05) => {
    const s0 = Math.round(sec * SR);
    const s1 = Math.round((sec + durSec) * SR);
    const diff = new Float32Array(s1 - s0);
    for (let i = 0; i < diff.length; i++) diff[i] = out[0][s0 + i] - speech[0][s0 + i];
    return rmsDb(diff, 0, diff.length);
  };
  const baseDb = rmsDb(bgm[0], 0, SR);
  assert.ok(Math.abs(bgmFullAt(fullDuck, 0.4, 0.3) - baseDb) < 0.1, 'music full during intro silence');
  assert.ok(Math.abs((bgmFullAt(fullDuck, 2.0, 0.3) - baseDb) + 12) < 0.2, 'music ducked -12 dB during speech');
  assert.ok(Math.abs(bgmFullAt(fullDuck, 5.3, 0.3) - baseDb) < 0.1, 'music recovers during silent section');
  // Non-ducked track stays intact inside fullBoth: (fullBoth - fullDuck) == bgm2!
  let maxOtherErr = 0;
  for (let i = 0; i < N; i++) {
    const err = Math.abs((fullBoth[0][i] - fullDuck[0][i]) - bgm2[0][i]);
    if (err > maxOtherErr) maxOtherErr = err;
  }
  assert.ok(maxOtherErr < 1e-5, `non-ducked track must stay unaffected: maxErr=${maxOtherErr}`);

  // 5. 20 random start times: bracketing warmup (lo + hi = Duck.ducked()) converges in 1 s on normal speech,
  // matches full-from-0 Mix within <= 0.5 dB, and mid-speech starts never pop loud.
  const starts = [
    0.25, 0.95, 1.02, 1.15, 1.60, 2.05, 2.35, 3.10, 3.85, 4.15,
    4.35, 4.65, 4.85, 5.20, 5.95, 6.25, 7.10, 8.20, 9.65, 10.50,
  ];
  assert.equal(starts.length, 20);
  const warmBracket = (signal, fromSample) => {
    let chosen = null;
    for (const spanUs of DUCK_WARMUP_SPANS_US) {
      const warmStart = Math.max(0, fromSample - Math.round((spanUs * SR) / S));
      const lo = new Duck();
      const hi = warmStart > 0 ? Duck.ducked() : null;
      for (let i = warmStart; i < fromSample; i += CH) {
        const j = Math.min(i + CH, fromSample);
        const piece = [signal[0].subarray(i, j), signal[1].subarray(i, j)];
        lo.warm(piece);
        hi?.warm(piece);
      }
      chosen = lo;
      if (hi === null || lo.matches(hi)) break;
    }
    return chosen;
  };
  for (const sec of starts) {
    const fromUs = Math.round(sec * S);
    const fromSample = Math.round(sec * SR);
    const mix = mixFor(fakeFf(tracks), sndDuck, edit, true, fromUs);
    assert.equal(mix.needsWarmup, true);
    mix.setDuck(warmBracket(speech, fromSample));
    const segLen = Math.round(0.5 * SR);
    const part = drainMix(mix, speech, fromSample, segLen);
    // Compare music level in every 50 ms window against fullDuck at the exact same timeline offset.
    for (let w = 0; w < 8; w++) {
      const w0 = w * Math.round(0.05 * SR);
      const w1 = w0 + Math.round(0.05 * SR);
      const mPart = new Float32Array(w1 - w0);
      const mFull = new Float32Array(w1 - w0);
      for (let i = 0; i < mPart.length; i++) {
        mPart[i] = part[0][w0 + i] - speech[0][fromSample + w0 + i];
        mFull[i] = fullDuck[0][fromSample + w0 + i] - speech[0][fromSample + w0 + i];
      }
      const d = Math.abs(rmsDb(mPart, 0, mPart.length) - rmsDb(mFull, 0, mFull.length));
      assert.ok(d <= 0.5, `start=${sec}s win=${w}: diff ${d.toFixed(3)} dB > 0.5 dB`);
    }
    // Mid-speech starts must already be ducked in the very first 50 ms window (no loud pop).
    if (sec === 1.15 || sec === 2.05 || sec === 6.25 || sec === 7.10 || sec === 8.20) {
      const m0 = new Float32Array(Math.round(0.05 * SR));
      for (let i = 0; i < m0.length; i++) m0[i] = part[0][i] - speech[0][fromSample + i];
      const delta = rmsDb(m0, 0, m0.length) - baseDb;
      assert.ok(delta <= -11.5, `mid-speech start=${sec}s must not pop loud first: ${delta.toFixed(2)} dB`);
    }
  }

  // 6. Hysteresis anti-pumping + widening bracket: 1 s speech followed by 5 s fluctuating -35.5 +- 0.8 dBFS floor
  // stays solidly ducked without oscillating, and bracketing warmup widens past 1 s to match full-from-0 exactly.
  const hystLen = 6 * SR;
  const hyst = [new Float32Array(hystLen), new Float32Array(hystLen)];
  for (let i = 0; i < hystLen; i++) {
    const t = i / SR;
    const db = t < 1 ? -14 : -35.5 + 0.8 * Math.sin(2 * Math.PI * 1.3 * t);
    const v = 10 ** (db / 20) * Math.SQRT2 * Math.sin((2 * Math.PI * 1100 * i) / SR);
    hyst[0][i] = v;
    hyst[1][i] = v;
  }
  const hystGains = new Duck().gains(hyst);
  for (let t = 1.2; t <= 5.8; t += 0.05) {
    const gDb = 20 * Math.log10(hystGains[Math.round(t * SR)]);
    assert.ok(gDb <= -11.9, `hysteresis must not pump on -35.5+-0.8 dBFS at ${t.toFixed(2)}s: ${gDb.toFixed(2)} dB`);
  }
  // At t = 4.5 s, 1 s lookback (3.5..4.5 s) stays inside (-37, -34) dBFS so lo and hi disagree -> widening reaches speech.
  const at45 = Math.round(4.5 * SR);
  const lo1 = new Duck();
  const hi1 = Duck.ducked();
  lo1.warm([hyst[0].subarray(at45 - SR, at45), hyst[1].subarray(at45 - SR, at45)]);
  hi1.warm([hyst[0].subarray(at45 - SR, at45), hyst[1].subarray(at45 - SR, at45)]);
  assert.equal(lo1.matches(hi1), false, '1 s lookback on steady -35.5 dBFS must not claim convergence');
  const widened = warmBracket(hyst, at45);
  assert.equal(widened.active, true, 'widened bracketing warmup must recover ducked state');
  assert.ok(Math.abs(widened.attDb + 12) < 1e-4, `widened attDb=${widened.attDb}`);
  // Conversely, 1 s of continuous loud speech OR 1 s of silence must converge lo and hi on the very first span!
  for (const [label, sig] of [['loud', makeTone(1, 1100, 0.25)], ['silence', [new Float32Array(SR), new Float32Array(SR)]]]) {
    const lo = new Duck();
    const hi = Duck.ducked();
    lo.warm(sig);
    hi.warm(sig);
    assert.equal(lo.matches(hi), true, `1 s of ${label} must converge lo and hi immediately (lo.hold=${lo.hold} hi.hold=${hi.hold})`);
  }

  // 7. Video with no own sound: music with duck: true stays at full volume.
  const muteMix = mixFor(fakeFf(tracks), sndDuck, edit, false, 0);
  const muteOut = drainMix(muteMix, null, 0, 2 * SR);
  assert.ok(Math.abs(rmsDb(muteOut[0], 0, SR) - baseDb) < 0.05, 'no-sound video must keep music at full level');

  // 8. A sound with speech: true triggers ducking even when the video has no own sound, and respects atUs.
  const pipVoice = makeTone(2, 1100, 0.25);
  const tracksWithPip = new Map([['bgm', bgm], ['pip', pipVoice]]);
  const sndPip = [
    { ...completeSound({ atUs: 2 * S, speech: true }, 0, 2 * S), blob: 'pip', index: 0 },
    { ...completeSound({ duck: true }, 1, 10 * S), blob: 'bgm', index: 1 },
  ];
  const pipOnlyMix = mixFor(fakeFf(tracksWithPip), sndPip, edit, false, 0);
  const pipOnlyOut = drainMix(pipOnlyMix, null, 0, 6 * SR);
  // Before PiP starts (0.5..1.5 s): music is full.
  assert.ok(Math.abs(rmsDb(pipOnlyOut[0], 0.5 * SR, 1.5 * SR) - baseDb) < 0.05, 'music must stay full before speech:true track starts');
  // During PiP (2.5..3.5 s): subtract PiP voice and confirm music is ducked by ~12 dB.
  const musicDuringPip = new Float32Array(SR);
  for (let i = 0; i < SR; i++) musicDuringPip[i] = pipOnlyOut[0][2.5 * SR + i] - pipVoice[0][0.5 * SR + i];
  const pipDrop = rmsDb(musicDuringPip, 0, SR) - baseDb;
  assert.ok(pipDrop <= -11.8 && pipDrop >= -12.2, `speech:true track must duck music by 12 dB: ${pipDrop.toFixed(2)} dB`);
  // After PiP ends + hold + release (5.0..5.8 s): music recovers to full.
  assert.ok(Math.abs(rmsDb(pipOnlyOut[0], 5.0 * SR, 5.8 * SR) - baseDb) < 0.05, 'music must recover after speech:true track ends');
});

test('denoise edit validation, copy/mix gating, chunk planning, mono dedup, and WAV encoding', async () => {
  assert.equal(complete({}, 2 * S).denoise, false);
  assert.equal(complete({ denoise: true }, 2 * S).denoise, true);
  assert.throws(() => complete({ denoise: 1 }, 2 * S), RangeError);
  assert.throws(() => complete({ denoise: 'yes' }, 2 * S), RangeError);

  // edit.denoise forces sound re-encode while keeping video stream-copyable.
  const fileInfo = { info: { audio: 1, streams: [{ kind: 'video' }, { kind: 'audio', codec: 'aac' }] } };
  assert.equal(soundStays(fileInfo, complete({}, 2 * S)), true);
  assert.equal(soundStays(fileInfo, complete({ denoise: true }, 2 * S)), false);
  assert.equal(mixFor(null, [], complete({}, 2 * S), true), null);
  assert.notEqual(mixFor(null, [], complete({ denoise: true }, 2 * S), true), null);
  assert.equal(mixFor(null, [], complete({ denoise: true }, 2 * S), false), null);

  // Identical channel detection for dual-mono dedup.
  const a = new Float32Array([0, 0.25, -0.5, 0.75]);
  const b = new Float32Array([0, 0.25 + 1e-6, -0.5, 0.75]);
  const c = new Float32Array([0, 0.3, -0.5, 0.75]);
  assert.equal(isIdenticalChannels(a, b), true);
  assert.equal(isIdenticalChannels(a, c), false);

  // Chunk planning: short clip uses 1 worker, 30 s clip splits into 4 workers with 2 s warmup overlap.
  const shortChunks = planChunks(48000, 4);
  assert.equal(shortChunks.length, 1);
  assert.equal(shortChunks[0].warmupFrames, 0);
  assert.equal(shortChunks[0].keepSamples, 48000);

  const longSamples = 30 * 48000;
  const longChunks = planChunks(longSamples, 4);
  assert.equal(longChunks.length, 4);
  assert.equal(longChunks[0].warmupFrames, 0);
  assert.equal(longChunks[1].warmupFrames, WARMUP_FRAMES);
  assert.equal(longChunks[1].startSample, longChunks[1].keepStartSample - WARMUP_FRAMES * RNNOISE_FRAME);
  assert.equal(longChunks.reduce((sum, ch) => sum + ch.keepSamples, 0), longSamples);

  // PCM16 RIFF WAV encoding header + interleaved samples.
  const left = new Int16Array([1000, -2000, 3000]);
  const right = new Int16Array([-1000, 2000, -3000]);
  const wav = encodeWavInt16([left, right], 48000);
  assert.equal(wav.size, 44 + 3 * 2 * 2);
  const buf = await wav.arrayBuffer();
  const dv = new DataView(buf);
  assert.equal(String.fromCharCode(...new Uint8Array(buf, 0, 4)), 'RIFF');
  assert.equal(String.fromCharCode(...new Uint8Array(buf, 8, 4)), 'WAVE');
  assert.equal(dv.getUint16(22, true), 2);
  assert.equal(dv.getUint32(24, true), 48000);
  const pcm = new Int16Array(buf, 44);
  assert.deepEqual([...pcm], [1000, -1000, -2000, 2000, 3000, -3000]);

  // Reverse-2s warmup at t=0: continuous across sample 0, bounded to WARMUP_FRAMES.
  const ramp = Float32Array.from({ length: 1000 }, (_, i) => i / 1000);
  const prep = prependReverseWarmup(ramp, ramp.length, WARMUP_FRAMES);
  assert.equal(prep.warmupFrames, Math.ceil(1000 / RNNOISE_FRAME)); // 3 frames = 1440 samples
  const pLen = prep.warmupFrames * RNNOISE_FRAME;
  assert.equal(prep.samples.length, pLen + ramp.length);
  assert.equal(prep.samples[pLen - 1], ramp[0]);
  assert.equal(prep.samples[pLen - 2], ramp[1]);
  assert.equal(prep.samples[pLen], ramp[0]);
  assert.equal(prep.samples[pLen + 1], ramp[1]);

  // makeWavHeader + interleaveInt16 mono-to-stereo duplication.
  const hdr = makeWavHeader(2, 3, 48000);
  assert.equal(hdr.byteLength, 44);
  const dupStereo = new Int16Array(interleaveInt16([left], 3, 2).buffer);
  assert.deepEqual([...dupStereo], [1000, 1000, -2000, -2000, 3000, 3000]);

  // makeWavHeader 32-bit overflow (> ~6.2 h stereo PCM16): writes 0xFFFFFFFF so FFmpeg reads to EOF.
  const long7hSamples = 7 * 3600 * 48000; // 1,209,600,000 samples -> 4,838,400,000 bytes > 0xFFFFFFFF
  const overHdr = makeWavHeader(2, long7hSamples, 48000);
  const overDv = new DataView(overHdr.buffer, overHdr.byteOffset, overHdr.byteLength);
  assert.equal(overDv.getUint32(4, true), 0xFFFFFFFF);
  assert.equal(overDv.getUint32(40, true), 0xFFFFFFFF);
  // Boundary where dataBytes fits u32 (0xFFFFFFF0) but 36 + dataBytes overflows u32.
  const edgeHdr = makeWavHeader(2, 0x3FFFFFFC, 48000); // dataBytes = 0xFFFFFFF0
  const edgeDv = new DataView(edgeHdr.buffer, edgeHdr.byteOffset, edgeHdr.byteLength);
  assert.equal(edgeDv.getUint32(4, true), 0xFFFFFFFF);
  assert.equal(edgeDv.getUint32(40, true), 0xFFFFFFF0);

  // makeSilentWavBlob creates a valid zero-filled mono PCM16 WAV Blob and shares Blob parts (no N*1MiB copy).
  const origBlob = globalThis.Blob;
  let capturedParts = null;
  globalThis.Blob = class SpyBlob extends origBlob {
    constructor(parts, opts) {
      super(parts, opts);
      if (opts?.type === 'audio/wav') capturedParts = parts;
    }
  };
  let silentWav;
  try {
    silentWav = makeSilentWavBlob(25_000_000, 48000); // 25s = 2.4 MB > 2 * 1 MiB
  } finally {
    globalThis.Blob = origBlob;
  }
  assert.equal(silentWav.size, 44 + 25 * 48000 * 2);
  assert.ok(capturedParts && capturedParts.length >= 3, 'expected header + >=2 silence chunks');
  assert.ok(capturedParts.slice(1).every((p) => p instanceof origBlob), 'silence parts must be shared Blob instances, not copied TypedArrays');
  const sBuf = await silentWav.slice(0, 4096).arrayBuffer();
  assert.equal(String.fromCharCode(...new Uint8Array(sBuf, 0, 4)), 'RIFF');
  assert.equal(new DataView(sBuf).getUint16(22, true), 1);
  assert.equal(new Int16Array(sBuf, 44).every((v) => v === 0), true);

  // sweepPrivate lists dir.keys() BEFORE navigator.locks.query() so a concurrent tab acquiring a lock and
  // creating a file during the sweep cannot have its live file deleted.
  const files = new Set(['pion-ffmpeg-export-stale.wav']);
  const heldLocks = [];
  const removed = [];
  const fakeDir = {
    async *keys() {
      for (const name of [...files]) yield name;
    },
    async removeEntry(name) {
      removed.push(name);
      files.delete(name);
    },
  };
  const origNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  let queryCalls = 0;
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      locks: {
        async query() {
          queryCalls++;
          // Simulate another tab acquiring a lock and creating its file while query() is paused.
          const snap = [...heldLocks];
          await new Promise((r) => setTimeout(r, 10));
          heldLocks.push({ name: 'pion-ffmpeg-export-newlive.wav' });
          files.add('pion-ffmpeg-export-newlive.wav');
          return { held: snap };
        },
      },
    },
  });
  try {
    await sweepPrivate(fakeDir);
  } finally {
    if (origNav) Object.defineProperty(globalThis, 'navigator', origNav);
    else delete globalThis.navigator;
  }
  assert.equal(queryCalls, 1);
  assert.ok(removed.includes('pion-ffmpeg-export-stale.wav'), 'stale unlocked file should be swept');
  assert.ok(files.has('pion-ffmpeg-export-newlive.wav'), 'concurrently created live file must NOT be deleted by sweepPrivate');

  // completeSound accepts denoise boolean and rejects non-boolean denoise.
  assert.equal(completeSound({ denoise: true }, 0, 5_000_000).denoise, true);
  assert.equal(completeSound({}, 0, 5_000_000).denoise, false);
  assert.throws(() => completeSound({ denoise: 1 }, 0, 5_000_000), RangeError);
});

test('Playback takesOver crossfades at identical crossAt without suspending, supports chained abandon, pause/stop, starvation, and keeps waking false while waiting', async () => {
  const { context, gains, started, stopped, playback: p1, give: give1, soon } = playing({ fromUs: 0, lengthUs: 4 * S });
  let closedPics = 0;
  const pic = () => ({ close() { closedPics++; } });
  give1(0, 0.8, { picture: pic(), atUs: 0 });
  give1(0.8, 1.2, { picture: pic(), atUs: 0.30 * S });
  await soon();
  assert.equal(p1.state, 'playing');
  const origin1 = p1.origin;

  // Advance p1 to 0.10 s, yield p1's maker, and create p2 starting at 0.22 s taking over from p1.
  context.currentTime = origin1 + 0.10;
  p1.tick();
  p1.yieldMaker();
  let p2ReadyMs = null;
  let take2 = null;
  const shown2 = [];
  const p2 = new Playback({
    context, fromUs: 0.22 * S, align: (us) => us, lengthUs: 4 * S, hasSound: () => true,
    takesOver: p1,
    onReady: (ms) => { p2ReadyMs = ms; },
    onPicture: (p, atUs) => { shown2.push(atUs); p.close(); },
    tellPlayhead() {},
    make: ({ onProgress }) => { take2 = onProgress; return new Promise(() => {}); },
  });
  // While waiting for p1 to reach 0.22 s, p2 reports p1's positionUs and MUST NOT hold waking=true.
  assert.ok(Math.abs(p2.positionUs - 0.10 * S) < 1000);
  assert.equal(p2.waking, false, 'waking must stay false while waiting for prior');
  // Feed p2 enough to be ready (0.22 + 0.25 = 0.47 s) while p1 is still at 0.10 s (< 0.22 - lead).
  const chunk = (sec) => [new Float32Array(Math.round(sec * 48000)), new Float32Array(Math.round(sec * 48000))];
  take2({ sound: chunk(0.35), picture: pic(), atUs: 0.22 * S, picturesUntilUs: 0.60 * S, soundUntilUs: 0.57 * S });
  assert.equal(p2.ready, true);
  assert.equal(p2.moving, false, 'must wait for prior to approach fromUs');
  assert.equal(p2.waking, false, 'waking must stay false while waiting for prior to reach fromUs');
  assert.ok(p2ReadyMs !== null && p2ReadyMs >= 0);

  // At 0.20 s the fade could start 10 ms into the new sound. This is within its first AAC frame,
  // which can be faint after a seek. Wait until that frame has passed before starting the fade.
  context.currentTime = origin1 + 0.20;
  p2.tick();
  await soon();
  assert.equal(p2.moving, false);
  assert.equal(p2.waking, false);
  context.currentTime = origin1 + 0.23;
  p2.tick();
  await soon();
  assert.equal(p2.state, 'playing');
  assert.equal(p2.moving, true);
  assert.equal(p2.waking, false);
  assert.equal(context.state, 'running', 'handoff must NOT suspend AudioContext');
  // Verify p1 fall ramp and p2 rise ramp start at the EXACT same crossAt and last 8 ms.
  const fall1 = gains[1];
  const rise2 = gains[2];
  const fallSet = fall1.events.at(-2);
  const fallRamp = fall1.events.at(-1);
  const riseSet = rise2.events.at(-2);
  const riseRamp = rise2.events.at(-1);
  assert.equal(fallSet[2], riseSet[2], 'fall and rise must start at identical crossAt');
  assert.equal(fallRamp[2], riseRamp[2], 'fall and rise must end at identical crossAt + 8 ms');
  assert.ok(Math.abs((riseRamp[2] - riseSet[2]) - 0.008) < 1e-6);
  // Advance past crossAt + 8 ms -> p1 finishes 'stopped' without suspending context.
  context.currentTime = riseRamp[2] + 0.005;
  p1.tick();
  assert.equal(await p1.done, 'stopped');
  assert.equal(context.state, 'running');

  // Chained takeover: p3 waits on p2, then p3 is abandoned when p4 takes over from p2.
  p2.yieldMaker();
  const p3 = new Playback({
    context, fromUs: 0.50 * S, align: (us) => us, lengthUs: 4 * S, hasSound: () => true,
    takesOver: p2, tellPlayhead() {}, make: () => new Promise(() => {}),
  });
  p3.abandon();
  assert.equal(await p3.done, 'stopped');
  assert.equal(p2.moving, true, 'abandoning p3 must not touch p2');
  assert.equal(context.state, 'running');

  // Pause while waiting for handoff: p2 fades out and p4 pauses at p2's position.
  const p4 = new Playback({
    context, fromUs: 0.60 * S, align: (us) => us, lengthUs: 4 * S, hasSound: () => true,
    takesOver: p2, tellPlayhead() {}, make: () => new Promise(() => {}),
  });
  const p2PosBeforePause = p2.positionUs;
  p4.pause();
  assert.equal(await p2.done, 'stopped');
  assert.equal(p4.state, 'paused');
  assert.ok(Math.abs(p4.positionUs - p2PosBeforePause) < 1000);
  p4.stop();
  assert.equal(await p4.done, 'stopped');
  assert.ok(closedPics >= 2, `expected closed pictures >= 2, got ${closedPics}`);
});

test('Playback takesOver with high outputLatency (200 ms) shows every frame in order without drops or backward jumps, and preserves without across fallback restart', async () => {
  const fps = 30;
  const frameUs = Math.round(S / fps);
  const align = (us) => Math.round(Math.floor((us * fps) / S + 1e-6) * S / fps);
  let now = 1000;
  const timers = new Set();
  let frames = [];
  const origSetTimeout = globalThis.setTimeout;
  const origClearTimeout = globalThis.clearTimeout;
  const origRaf = globalThis.requestAnimationFrame;
  const origCancelRaf = globalThis.cancelAnimationFrame;
  const origPerf = Object.getOwnPropertyDescriptor(globalThis, 'performance');
  const origSource = globalThis.AudioBufferSourceNode;
  const origConst = globalThis.ConstantSourceNode;
  try {
    globalThis.setTimeout = (f, ms = 0, ...a) => { const t = { at: now + Math.max(0, ms), f, a }; timers.add(t); return t; };
    globalThis.clearTimeout = (t) => timers.delete(t);
    Object.defineProperty(globalThis, 'performance', { configurable: true, value: { now: () => now } });
    globalThis.requestAnimationFrame = (f) => { const x = { f }; frames.push(x); return x; };
    globalThis.cancelAnimationFrame = (x) => { frames = frames.filter((y) => y !== x); };
    const sounding = new Set();
    const context = {
      state: 'running', destination: {}, outputLatency: 0.2, baseLatency: 0.02,
      get currentTime() { return Math.floor((now - 1000) / 1000 / 0.01) * 0.01; },
      async resume() { this.state = 'running'; },
      async suspend() { this.state = 'suspended'; },
      createBuffer: (_, length, rate) => ({ duration: length / rate, copyToChannel() {} }),
      createGain: () => ({ gain: { value: 1, setValueAtTime() {}, linearRampToValueAtTime() {} }, connect() {}, disconnect() {} }),
    };
    class Source {
      constructor(_, o = {}) { this.d = o.buffer?.duration ?? Infinity; }
      connect() {}
      disconnect() {}
      start(when, off = 0) { this.end = when + this.d - off; sounding.add(this); }
      stop(when = 0) { this.end = Math.min(this.end, when); }
    }
    globalThis.AudioBufferSourceNode = Source;
    globalThis.ConstantSourceNode = Source;

    const shown = [];
    const makers = [];
    const make = (who, firstMs, speed) => ({ onProgress, fromUs, signal }) => new Promise((_, reject) => {
      const m = { who, head: fromUs, from: fromUs, at: now + firstMs, speed, on: true, tell: onProgress };
      makers.push(m);
      who.maker = m;
      signal.addEventListener('abort', () => { m.on = false; reject(new Error('cancelled')); });
    });
    const flush = async () => { for (let i = 0; i < 8; i++) await Promise.resolve(); };
    const step = async () => {
      now += 1;
      for (const t of [...timers]) if (t.at <= now && timers.delete(t)) t.f(...t.a);
      for (const s of [...sounding]) if (s.end <= context.currentTime) { sounding.delete(s); s.onended?.(); }
      await flush();
      for (const m of makers) {
        if (!m.on || now < m.at) continue;
        if (m.head >= Math.max(m.play ?? 0, m.from) + 0.5 * S || m.head >= 10 * S) continue;
        const until = Math.min(10 * S, m.head + 0.1 * S);
        const n = Math.round(((until - m.head) / S) * 48000);
        for (let us = align(m.head + frameUs - 1); us < until; us = align(us + frameUs + 2)) {
          m.tell({ picture: { close() {} }, atUs: us, picturesUntilUs: us + frameUs, soundUntilUs: m.head });
        }
        m.tell({ sound: [new Float32Array(n)], picturesUntilUs: until, soundUntilUs: until });
        m.head = until;
        m.at = now + 100 / m.speed;
      }
      await flush();
      if (now % 17 === 0) {
        const f = frames;
        frames = [];
        for (const { f: g } of f) g(now);
      }
      await flush();
    };

    const a = { name: 'old' };
    a.p = new Playback({
      context, fromUs: 0, align, lengthUs: 10 * S, hasSound: () => true,
      tellPlayhead: (us) => { if (a.maker) a.maker.play = us; },
      onPicture: (_, atUs) => shown.push({ name: 'old', atUs, ms: now }),
      make: make(a, 30, 8),
    });
    a.p.done.catch(() => {});
    for (let i = 0; i < 2000; i++) await step();
    const pressed = now;
    a.p.yieldMaker();
    const from = align(Math.min(10 * S, a.p.positionUs + 120_000, Math.max(a.p.positionUs, a.p.untilUs - 60_000)));
    const b = { name: 'new' };
    b.p = new Playback({
      context, fromUs: from, align, lengthUs: 10 * S, hasSound: () => true, takesOver: a.p,
      tellPlayhead: (us) => { if (b.maker) b.maker.play = us; },
      onPicture: (_, atUs) => shown.push({ name: 'new', atUs, ms: now }),
      make: make(b, 72, 100 / 24),
    });
    b.p.done.catch(() => {});
    for (let i = 0; i < 1500; i++) await step();

    const around = shown.filter((s) => s.ms > pressed - 300 && s.ms < pressed + 1200);
    assert.ok(around.some((s) => s.name === 'old') && around.some((s) => s.name === 'new'), 'expected frames from both old and new');
    let lost = 0;
    let back = 0;
    for (let i = 1; i < around.length; i++) {
      const k = Math.round(((around[i].atUs - around[i - 1].atUs) * fps) / S);
      if (k <= 0) back++;
      else lost += k - 1;
    }
    assert.equal(lost, 0, `expected 0 dropped frames at 200 ms outputLatency, got ${lost}`);
    assert.equal(back, 0, `expected 0 backward frames at 200 ms outputLatency, got ${back}`);
    assert.equal(await a.p.done, 'stopped');
    b.p.stop();
    await b.p.done;
  } finally {
    globalThis.setTimeout = origSetTimeout;
    globalThis.clearTimeout = origClearTimeout;
    globalThis.requestAnimationFrame = origRaf;
    globalThis.cancelAnimationFrame = origCancelRaf;
    if (origPerf) Object.defineProperty(globalThis, 'performance', origPerf);
    globalThis.AudioBufferSourceNode = origSource;
    globalThis.ConstantSourceNode = origConst;
  }

  // Fallback restart when pausing before fromUs preserves `without`.
  const { context, playback: p1, give: give1, soon } = playing({ fromUs: 0, lengthUs: 4 * S });
  give1(0, 0.8);
  await soon();
  context.currentTime = p1.origin + 0.1;
  p1.tick();
  p1.yieldMaker();
  const seenWithout = [];
  let firstReject = null;
  const p2 = new Playback({
    context, fromUs: 0.5 * S, align: (us) => us, lengthUs: 4 * S, hasSound: () => true,
    takesOver: p1, tellPlayhead() {},
    make: ({ without }) => {
      seenWithout.push([...without]);
      return new Promise((_, reject) => { if (!firstReject) firstReject = reject; });
    },
  });
  firstReject(Object.assign(new Error('decode'), { outside: 'decode' }));
  await soon();
  assert.deepEqual(seenWithout[1], ['decode']);
  p2.pause();
  await soon();
  assert.deepEqual(seenWithout.at(-1), ['decode'], 'fallback restart must preserve without');
  p2.stop();
  await p2.done;
});

test('Playback takesOver never flashes backward under uneven rAF and yieldMaker caps prior to 1 s ahead', async () => {
  const fps = 30;
  const frameUs = Math.round(S / fps);
  const align = (us) => Math.round(Math.floor((us * fps) / S + 1e-6) * S / fps);
  let seed = 1;
  const rnd = () => { seed = (seed * 48271) % 2147483647; return seed / 2147483647; };
  const some = (a, b) => a + rnd() * (b - a);
  const pick = (l) => l[Math.floor(rnd() * l.length)];
  const origSetTimeout = globalThis.setTimeout;
  const origClearTimeout = globalThis.clearTimeout;
  const origRaf = globalThis.requestAnimationFrame;
  const origCancelRaf = globalThis.cancelAnimationFrame;
  const origPerf = Object.getOwnPropertyDescriptor(globalThis, 'performance');
  const origSource = globalThis.AudioBufferSourceNode;
  const origConst = globalThis.ConstantSourceNode;
  try {
    let now = 1000;
    let timers = new Set();
    let frames = [];
    globalThis.setTimeout = (f, ms = 0, ...a) => { const t = { at: now + Math.max(0, ms), f, a }; timers.add(t); return t; };
    globalThis.clearTimeout = (t) => timers.delete(t);
    Object.defineProperty(globalThis, 'performance', { configurable: true, value: { now: () => now } });
    globalThis.requestAnimationFrame = (f) => { const x = { f }; frames.push(x); return x; };
    globalThis.cancelAnimationFrame = (x) => { frames = frames.filter((y) => y !== x); };
    const flush = async () => { for (let i = 0; i < 6; i++) await Promise.resolve(); };
    let back = 0;
    let twice = 0;
    let took = 0;
    const silence = new Map();
    for (let r = 0; r < 150; r++) {
      now = 1000;
      timers = new Set();
      frames = [];
      const latency = pick([0, 0.01, 0.05, 0.2]);
      const clockStep = pick([0.0027, 0.01, 0.0213]);
      const busy = pick([0, 0.1, 0.3]);
      const firstMs = some(40, 260);
      const sounding = new Set();
      const context = {
        state: 'running', destination: {}, outputLatency: latency, baseLatency: 0.01,
        get currentTime() { return Math.floor((now - 1000) / 1000 / clockStep) * clockStep; },
        async resume() { this.state = 'running'; },
        async suspend() { this.state = 'suspended'; },
        createBuffer: (_, length, rate) => ({ duration: length / rate, copyToChannel() {} }),
        createGain: () => ({ gain: { value: 1, setValueAtTime() {}, linearRampToValueAtTime() {} }, connect() {}, disconnect() {} }),
      };
      class Source {
        constructor(_, o = {}) { this.d = o.buffer?.duration ?? Infinity; }
        connect() {}
        disconnect() {}
        start(when, off = 0) { this.end = when + this.d - off; sounding.add(this); }
        stop(when = 0) { this.end = Math.min(this.end, when); }
      }
      globalThis.AudioBufferSourceNode = Source;
      globalThis.ConstantSourceNode = Source;
      const shown = [];
      const makers = [];
      const make = (who, ms, speed) => ({ onProgress, fromUs, signal }) => new Promise((_, reject) => {
        const m = { who, head: fromUs, from: fromUs, at: now + ms, speed, on: true, tell: onProgress };
        makers.push(m);
        who.maker = m;
        signal.addEventListener('abort', () => { m.on = false; reject(new Error('cancelled')); });
      });
      let nextFrame = now + 17;
      const clockAt = (t) => Math.floor((t - 1000) / 1000 / clockStep) * clockStep;
      const nextEventAt = (limit) => {
        let next = limit + 1;
        for (const t of timers) {
          const at = Math.max(now + 1, Math.ceil(t.at));
          if (at < next) next = at;
        }
        const limitTime = clockAt(limit);
        for (const s of sounding) {
          if (!(s.end <= limitTime)) continue;
          let at;
          if (s.end <= 0) {
            at = now + 1;
          } else {
            let k = Math.max(0, Math.ceil(s.end / clockStep - 1e-9));
            while (k > 0 && (k - 1) * clockStep >= s.end) k--;
            while (k * clockStep < s.end) k++;
            at = Math.max(now + 1, 1000 + Math.ceil(k * clockStep * 1000 - 1e-9));
            while (at > now + 1 && clockAt(at - 1) >= s.end) at--;
            while (at <= limit && clockAt(at) < s.end) at++;
          }
          if (at < next) next = at;
        }
        for (const m of makers) {
          if (!m.on || m.head >= Math.max(m.play ?? 0, m.from) + 0.5 * S || m.head >= 10 * S) continue;
          const at = Math.max(now + 1, Math.ceil(m.at));
          if (at < next) next = at;
        }
        const frameAt = Math.max(now + 1, Math.ceil(nextFrame));
        if (frameAt < next) next = frameAt;
        return next;
      };
      const step = async () => {
        for (const t of [...timers]) if (t.at <= now && timers.delete(t)) t.f(...t.a);
        for (const s of [...sounding]) if (s.end <= context.currentTime) { sounding.delete(s); s.onended?.(); }
        await flush();
        for (const m of makers) {
          if (!m.on || now < m.at || m.head >= Math.max(m.play ?? 0, m.from) + 0.5 * S || m.head >= 10 * S) continue;
          const until = Math.min(10 * S, m.head + 0.1 * S);
          const n = Math.round(((until - m.head) / S) * 48000);
          for (let us = align(m.head + frameUs - 1); us < until; us = align(us + frameUs + 2)) {
            m.tell({ picture: { close() {} }, atUs: us, picturesUntilUs: us + frameUs, soundUntilUs: m.head });
          }
          let samples = silence.get(n);
          if (!samples) {
            samples = new Float32Array(n);
            silence.set(n, samples);
          }
          m.tell({ sound: [samples], picturesUntilUs: until, soundUntilUs: until });
          m.head = until;
          m.at = now + 100 / m.speed;
        }
        await flush();
        if (now >= nextFrame) {
          const f = frames;
          frames = [];
          for (const { f: g } of f) g(now);
          nextFrame = now + (rnd() < busy ? some(30, 90) : 17);
        }
        await flush();
      };
      const runFor = async (ms, checkStop = null) => {
        const end = now + ms;
        const first = now + 1;
        let i = 0;
        while (now < end) {
          const next = now < first ? first : nextEventAt(end);
          const limit = Math.min(end, next);
          if (checkStop) {
            while (now < limit) {
              if (checkStop(i)) return;
              i++;
              now++;
            }
            if (next > end) return;
          } else {
            now = limit;
            if (next > end) return;
          }
          await step();
        }
      };
      const a = { name: 'old' };
      const b = { name: 'new' };
      a.p = new Playback({ context, fromUs: 0, align, lengthUs: 10 * S, hasSound: () => true, tellPlayhead: (us) => { if (a.maker) a.maker.play = us; }, onPicture: (_, atUs) => shown.push(['old', atUs, now]), make: make(a, 30, 8) });
      a.p.done.catch(() => {});
      // Preserve the original per-ms PRNG draws from `i < 1000 + Math.floor(some(0, 400))`.
      await runFor(1400, (i) => i >= 1000 + Math.floor(some(0, 400)));
      const pressed = now;
      a.p.yieldMaker();
      const ready = pick([60, 120, 200, 300]) * 1000;
      const from = align(Math.min(10 * S, a.p.positionUs + ready, Math.max(a.p.positionUs, a.p.untilUs - 60_000)));
      b.p = new Playback({ context, fromUs: from, align, lengthUs: 10 * S, hasSound: () => true, takesOver: a.p, tellPlayhead: (us) => { if (b.maker) b.maker.play = us; }, onPicture: (_, atUs) => shown.push(['new', atUs, now]), make: make(b, firstMs, 100 / 24) });
      b.p.done.catch(() => {});
      await runFor(1200);
      if (shown.some(([w]) => w === 'new')) took++;
      const around = shown.filter(([, , t]) => t > pressed - 200);
      for (let i = 1; i < around.length; i++) {
        const d = Math.round(((around[i][1] - around[i - 1][1]) * fps) / S);
        if (d < 0) back++;
        else if (d === 0) twice++;
      }
      b.p.stop();
      await flush();
    }
    assert.ok(took >= 140, `expected >= 140 takeovers, got ${took}`);
    assert.equal(back, 0, `expected 0 backward flashes under uneven rAF, got ${back}`);
    assert.equal(twice, 0, `expected 0 duplicate frames under uneven rAF, got ${twice}`);
  } finally {
    globalThis.setTimeout = origSetTimeout;
    globalThis.clearTimeout = origClearTimeout;
    globalThis.requestAnimationFrame = origRaf;
    globalThis.cancelAnimationFrame = origCancelRaf;
    if (origPerf) Object.defineProperty(globalThis, 'performance', origPerf);
    globalThis.AudioBufferSourceNode = origSource;
    globalThis.ConstantSourceNode = origConst;
  }

  // yieldMaker caps prior's untilUs to at most 1 s past positionUs even when many seconds of sound are buffered.
  const { context, playback: p1, give: give1, soon } = playing({ fromUs: 0, lengthUs: 10 * S });
  give1(0, 6);
  await soon();
  context.currentTime = p1.origin + 0.5;
  p1.tick();
  assert.equal(p1.untilUs, 6 * S);
  p1.yieldMaker();
  assert.ok(p1.untilUs <= 1.55 * S, `expected yieldMaker to cap untilUs <= 1.55 s, got ${p1.untilUs / S}`);
  p1.stop();
  await p1.done;
});

// From here on the whole engine plays, on the page of stage.mjs, where each sample that is heard is known.

const FILM_US = 20 * S;
/** The film without `holes`, `[fromUs, untilUs]` each in the file and in order. */
const without = (...holes) => {
  const ends = [0, ...holes.flat(), FILM_US];
  return { parts: Array.from({ length: holes.length + 1 }, (_, i) => ({ startUs: ends[2 * i], endUs: ends[2 * i + 1] })) };
};
const longOf = ({ parts }) => parts.reduce((sum, { startUs, endUs }) => sum + endUs - startUs, 0);
/** `runsDry`: the page is away for longer than there is sound in hand, which then ends as it is; `isRough`: whatever is said to the device comes too late. */
const onStage = ({ runsDry = false, isRough = false, ...options }, f) => async () => {
  const stage = await staged({ durationUs: FILM_US, ...options });
  try {
    await f(stage);
    assert.equal(stage.open, 0, 'every picture is closed');
    if (isRough) return;
    const sound = stage.heard();
    assert.deepEqual(stage.clicks(sound).filter(({ to }) => !runsDry || to > 0), [], 'the sound never comes or goes at once');
    assert.ok(sound.loud.every((gain) => gain < 1.001), 'nor is it louder than the file');
  } finally {
    stage.close();
  }
};
/** Where the pictures go back in the file, or leave out more than `mostUs`. */
const jumpsOf = (shown, mostUs) => shown.flatMap(({ fileUs, atMs }, i) => {
  const step = i === 0 ? 1 : fileUs - shown[i - 1].fileUs;
  return step > 0 && step <= mostUs ? [] : [{ atMs, fromUs: fileUs - step, untilUs: fileUs }];
});
const near = (one, other, by = 1.1e6 / 48000) => Math.abs(one - other) <= by; // a sample

test('what is cut out or put back before the playhead does not break what plays', onStage({}, async ({ play, run, placeOf, breaks, shown }) => {
  const edits = [[], [[S, 2_234_567]], [[S, 2_234_567], [3 * S, 3_500_001]], [[S, 2_234_567]], []].map((holes) => without(...holes));
  let on = play(edits[0], { fromUs: 5 * S });
  await run(1000);
  for (const [i, edit] of edits.entries()) {
    if (i === 0) continue;
    const before = on;
    on = play(edit, { takesOver: before, shiftUs: longOf(edit) - longOf(edits[i - 1]) });
    for (let n = 0; n < 70; n++) {
      const place = placeOf(on);
      if (before.state === 'playing') assert.ok(near(place, placeOf(before)), `${place}, not ${placeOf(before)}`);
      await run(10);
      assert.ok(placeOf(on) - place > -25 && placeOf(on) - place < 25_000, `from ${place} to ${placeOf(on)}`);
    }
    assert.deepEqual([before.state, on.state], ['stopped', 'playing']);
  }
  on.stop();
  await run(100);
  assert.deepEqual(breaks(), []);
  assert.deepEqual(jumpsOf(shown, 81_000), []);
  assert.ok(shown.length > 90, `${shown.length}`);
}));

test('of several cuts and undos before the playhead within a moment, each moves what plays by its own', onStage({}, async ({ play, run, placeOf, breaks, shown }) => {
  const edits = [[], [[S, 2_234_567]], [[S, 2_234_567], [3 * S, 3_500_001]], [[3 * S, 3_500_001]]].map((holes) => without(...holes));
  const all = [play(edits[0], { fromUs: 5 * S })];
  const places = [];
  await run(1000);
  for (const [i, edit] of edits.entries()) {
    if (i === 0) continue;
    const place = placeOf(all.at(-1));
    all.push(play(edit, { takesOver: all.at(-1), shiftUs: longOf(edit) - longOf(edits[i - 1]) }));
    assert.ok(near(placeOf(all.at(-1)), place));
    if (i > 1) places.push(place);
    await run(30);
  }
  await run(700);
  assert.ok(places.every((place, i) => near(placeOf(all[i + 1]), place)), 'one that never came to play stays where it was');
  assert.deepEqual(all.map(({ state }) => state), ['stopped', 'stopped', 'stopped', 'playing']);
  all.at(-1).stop();
  await run(100);
  assert.deepEqual([breaks(), jumpsOf(shown, 81_000)], [[], []]);
}));

test('one that is paused, stopped or late while it waits to take over stays at the place in the film', async () => {
  const cut = without([S, 2_234_567]);
  const shiftUs = longOf(cut) - FILM_US;
  // Paused before anything of it is there, and with all in hand but too early.
  for (const waitsMs of [20, 110]) {
    await onStage({}, async ({ play, run, placeOf, breaks, shown }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(1000);
      const on = play(cut, { takesOver: before, shiftUs });
      await run(waitsMs);
      const place = placeOf(before);
      on.pause();
      assert.deepEqual([before.state, on.state, near(placeOf(on), place)], ['stopped', 'paused', true]);
      await run(500);
      assert.ok(near(placeOf(on), place));
      on.resume();
      await run(700);
      assert.equal(on.state, 'playing');
      on.stop();
      await run(100);
      const [stop, ...others] = breaks(); // which ends once it is as loud as before
      assert.deepEqual(others, []);
      assert.ok(near(stop.untilUs, place, 8100) && near(stop.fromUs, place, 31_100), JSON.stringify([place, stop]));
      assert.deepEqual(jumpsOf(shown, 121_000), []);
    })();
  }
  // Not there before the old one has played all that it had.
  await onStage({ firstMs: 900 }, async ({ play, run, placeOf, breaks, shown }) => {
    const before = play(without(), { fromUs: 5 * S });
    await run(2000);
    const on = play(cut, { takesOver: before, shiftUs });
    await run(700);
    assert.deepEqual([before.state, on.state, near(placeOf(on), placeOf(before))], ['stopped', 'waiting', true]);
    await run(1000);
    assert.equal(on.state, 'playing');
    on.stop();
    await run(100);
    const [gap, ...others] = breaks();
    assert.deepEqual(others, []);
    assert.ok(gap.silentMs > 100 && near(gap.fromUs, gap.untilUs, 16_100), JSON.stringify(gap)); // which fades out, and the other one in
    assert.deepEqual(jumpsOf(shown, 81_000), []);
  })();
  await onStage({}, async ({ play, run, placeOf }) => {
    const before = play(without(), { fromUs: 5 * S });
    await run(1000);
    const on = play(cut, { takesOver: before, shiftUs });
    await run(20);
    const place = placeOf(before);
    on.stop();
    assert.deepEqual([before.state, on.state, near(placeOf(on), place)], ['stopped', 'stopped', true]);
    await run(100);
  })();
});

test('one that does not move is taken over at its place in the film too', onStage({}, async ({ play, run, placeOf, breaks }) => {
  const cut = without([S, 2_234_567]);
  const before = play(without(), { fromUs: 5 * S });
  await run(1000);
  before.pause();
  await run(300);
  const place = placeOf(before);
  const on = play(cut, { takesOver: before, shiftUs: longOf(cut) - FILM_US });
  assert.ok(near(placeOf(on), place), `${placeOf(on)}, not ${place}`); // within a picture too
  await run(500);
  assert.equal(on.state, 'playing');
  on.stop();
  await run(100);
  assert.equal(breaks().length, 1);
}));

test('the end comes where the new edit ends', onStage({}, async ({ play, run, breaks, heard, placeOf }) => {
  // What is behind the playhead is cut out up to the end, and something before it.
  const edit = { parts: [{ startUs: 0, endUs: S }, { startUs: 2_234_567, endUs: 7 * S }] };
  const before = play(without(), { fromUs: 5 * S });
  await run(1000);
  const on = play(edit, { takesOver: before, shiftUs: S - 2_234_567, sameUntilUs: longOf(edit) });
  await run(1500);
  assert.deepEqual([before.state, on.state, on.positionUs], ['stopped', 'ended', longOf(edit)]);
  assert.deepEqual(breaks(), []);
  const { last } = heard();
  assert.ok(near(last.reduce((a, b) => Math.max(a, b)) / 0.048, 7 * S, 50));
}));
/** What is heard of the file between two times of it, or whether any picture is from there. */
const isGiven = ({ heard, shown }, fromUs, untilUs) => {
  const { loud, first, last } = heard();
  const [from, until] = [fromUs, untilUs].map((us) => (us * 48000) / S);
  return loud.some((gain, i) => gain > 1e-3 && last[i] >= from + 1 && first[i] < until - 1) || shown.some(({ fileUs }) => fileUs >= fromUs && fileUs < untilUs - 1000);
};

test('the new end alone limits the sound and pictures of the old edit, even when the new one comes late', async () => {
  for (const shiftUs of [0, -1_234_567, 1_234_567]) {
    await onStage({ firstMs: 360 }, async (stage) => {
      const { play, run, shown, placeOf } = stage;
      const oldStartUs = Math.max(0, shiftUs);
      const before = play({ parts: [{ startUs: oldStartUs, endUs: FILM_US }] }, { fromUs: 5 * S - oldStartUs });
      await run(1000);
      const startUs = oldStartUs - shiftUs;
      const endUs = Math.round(placeOf(before)) + 160_000;
      const on = play({ parts: [{ startUs, endUs }] }, { takesOver: before, shiftUs });
      await run(1000);
      assert.equal(isGiven(stage, endUs, FILM_US), false);
      assert.ok(near(stage.heard().last.reduce((a, b) => Math.max(a, b)) / 0.048, endUs, 60));
      assert.deepEqual([before.state, on.state, on.positionUs], ['stopped', 'ended', endUs - startUs]);
      assert.ok(shown.at(-1).fileUs > endUs - 80_000);
    })();
  }
});

test('losing the drawing surface before the first picture cannot bring back the picture before a cut', async () => {
  let made = 0;
  await onStage({ fails: () => ++made === 2 ? 'draw' : null }, async ({ play, run, shown }) => {
    const before = play(without(), { fromUs: 5 * S });
    await run(1000);
    const fromUs = 5_671_000;
    const untilUs = fromUs + S;
    const on = play(without([fromUs, untilUs]), { takesOver: before, sameUntilUs: fromUs });
    await run(800);
    assert.deepEqual([made, on.state, on.without], [3, 'playing', ['draw']]);
    const first = shown.find(({ playback }) => playback === on);
    assert.ok(first.fileUs >= untilUs && first.fileUs < untilUs + 40_000, String(first.fileUs));
    on.stop();
    await run(100);
  })();
});

test('a pause after handoff also stops the pictures still on their way to a slow device', onStage({ latencyS: 0.3 }, async ({ play, run, shown }) => {
  const before = play(without(), { fromUs: 5 * S });
  await run(1000);
  const on = play(without([S, 2 * S]), { takesOver: before, shiftUs: -S });
  await run(600, () => on.moving);
  assert.ok(on.moving && on.before === before && before.pictures.length > 0);
  const n = shown.length;
  on.pause();
  await run(600);
  assert.deepEqual([shown.length, before.state, before.pictures.length, on.state], [n, 'stopped', 0, 'paused']);
  assert.equal(await before.done, 'stopped');
  on.resume();
  await run(600);
  assert.ok(shown.length > n && shown.slice(n).every(({ playback }) => playback === on));
  assert.deepEqual(jumpsOf(shown, S), []);
  on.stop();
  await run(100);
}));

test('a cut shortly behind the playhead comes without a gap, and nothing of what was cut out is heard or seen', async () => {
  for (const aheadMs of [200, 330, 900, 2400]) {
    await onStage({}, async (stage) => {
      const { play, run, placeOf, breaks, shown } = stage;
      const before = play(without(), { fromUs: 5 * S });
      await run(1000);
      const cutUs = Math.round(placeOf(before)) + aheadMs * 1000;
      const on = play(without([cutUs, cutUs + 1_200_001]), { takesOver: before, sameUntilUs: cutUs });
      await run(aheadMs + 500);
      assert.deepEqual([before.state, on.state], ['stopped', 'playing']);
      assert.ok(before.successor === null && on.before === null); // neither keeps the other alive
      on.stop();
      await run(100);
      const [cut, ...others] = breaks();
      assert.deepEqual([others, cut.ms, near(cut.fromUs, cutUs), near(cut.untilUs, cutUs + 1_200_001)], [[], 0, true, true], `${aheadMs}: ${JSON.stringify(cut)}`);
      assert.equal(isGiven(stage, cutUs, cutUs + 1_200_001), false);
      assert.equal(jumpsOf(shown, 81_000).length, 1);
    })();
  }
});

test('what plays ends at a cut that comes before the new one is ready, which goes on from there', async () => {
  for (const { aheadMs = 300, firstMs = 500, busyMs = 0, fromUs = 5 * S, holeUs = 1_200_001, ...device } of [
    {}, // it takes longer than ever
    { aheadMs: 60, firstMs: 80 }, // the cut is nearer than it can be there
    { firstMs: 80, busyMs: 700 }, // the page does something else
    { stepS: 0.09 }, // the device tells only now and then how far it is
    { aheadMs: 200, fromUs: 18 * S, holeUs: 100_001 }, // what plays has all of its film in hand
    { aheadMs: 200, firstMs: 900, fromUs: 18.2 * S, holeUs: 100_001 }, // and would be at the end of it by then
  ]) {
    let busy = 0;
    await onStage({ firstMs, ...device, runsDry: busyMs > 0, busyMs: () => { const ms = busy; busy = 0; return ms; } }, async (stage) => {
      const { play, run, placeOf, breaks, shown } = stage;
      const before = play(without(), { fromUs });
      await run(1400 + firstMs);
      const cutUs = Math.round(placeOf(before)) + aheadMs * 1000;
      const on = play(without([cutUs, cutUs + holeUs]), { takesOver: before, sameUntilUs: cutUs });
      busy = busyMs;
      await run(1000 + firstMs);
      assert.deepEqual([before.state, on.state], ['stopped', fromUs > 10 * S ? 'ended' : 'playing']);
      on.stop();
      await run(100);
      const [cut, ...others] = breaks(); // as it fades out before it, and in behind it
      const about = JSON.stringify([aheadMs, firstMs, busyMs, device, cutUs, cut, others]);
      assert.equal(others.length, 0, about);
      assert.ok(cut.silentMs > 0 && near(cut.fromUs, cutUs - 8000, 100) && near(cut.untilUs, cutUs + holeUs + 8000, 100), about);
      assert.equal(isGiven(stage, cutUs, cutUs + holeUs), false, about);
      assert.equal(jumpsOf(shown, busyMs > 0 ? S : 81_000).length, 1, about); // the cut: a page that does something else shows fewer
    })();
  }
});

test('one that is not ready before what plays ends is made only once', async () => {
  // It is made from where that ends, not from where it would have been once the new one is ready.
  for (const aheadMs of [60, 130, 200]) {
    for (const holes of [[], [[S, 2_234_567]]]) {
      await onStage({ firstMs: 500 }, async (stage) => {
        const { play, run } = stage;
        const before = play(without(), { fromUs: 5 * S });
        await run(1900);
        const cutUs = Math.round(before.positionUs) + aheadMs * 1000;
        const shiftUs = longOf(without(...holes)) - FILM_US;
        const on = play(without(...holes, [cutUs, cutUs + S]), { takesOver: before, shiftUs, sameUntilUs: cutUs + shiftUs });
        const sinceMs = stage.now;
        await run(2000, () => on.state === 'playing');
        assert.ok(stage.now - sinceMs < 600, `${aheadMs}: ${stage.now - sinceMs} ms`);
        on.stop();
        await run(100);
      })();
    }
  }
});

test('a cut too near even for a fade begins anew behind it, at once', onStage({}, async (stage) => {
  const { play, run, placeOf, breaks } = stage;
  const before = play(without(), { fromUs: 5 * S });
  await run(1000);
  const place = placeOf(before);
  const cutUs = Math.round(place) + 20_000;
  const on = play(without([cutUs, cutUs + 1_200_001]), { takesOver: before, sameUntilUs: cutUs, fromUs: 0 }); // which counts only where nothing plays
  const atS = stage.context.currentTime;
  assert.deepEqual([before.state, near(placeOf(on), place)], ['stopped', true]);
  await run(1000);
  assert.equal(on.state, 'playing');
  on.stop();
  await run(100);
  const [stop, cut, ...others] = breaks();
  assert.deepEqual([others, cut.ms, near(cut.fromUs, cutUs), near(cut.untilUs, cutUs + 1_200_001)], [[], 0, true, true]);
  assert.ok(stop.atS - atS < 0.031 && near(stop.untilUs, place + 8000, 100), JSON.stringify([place, stop]));
}));

test('of what is cut out right at the playhead, what is behind it comes at once', onStage({}, async (stage) => {
  const { play, run, placeOf, breaks } = stage;
  const before = play(without(), { fromUs: 5 * S });
  await run(1000);
  const [fromUs, untilUs] = [-100_000, 1_100_001].map((us) => Math.round(placeOf(before)) + us);
  const on = play(without([fromUs, untilUs]), { takesOver: before, sameUntilUs: fromUs });
  assert.deepEqual([before.state, on.positionUs], ['stopped', fromUs]);
  await run(500);
  on.stop();
  await run(100);
  const [cut, ...others] = breaks();
  assert.ok(others.length === 0 && near(cut.untilUs, untilUs + 8000, 100), JSON.stringify([untilUs, cut, others]));
  // This cut is between pictures. The one just before it was on the screen already.
  assert.ok(stage.shown.find(({ playback }) => playback === on).fileUs >= untilUs - 1000);
}));

test('of several cuts ahead the nearest ends what plays, whatever becomes of it', async () => {
  // The new one is there before that, or late; then what plays has all in hand up to the further one too.
  for (const { firstMs, nearMs = 400, farMs = 1500 } of [{ firstMs: 80 }, { firstMs: 900 }, { firstMs: 900, nearMs: 200, farMs: 450 }]) {
    await onStage({ firstMs }, async (stage) => {
      const { play, run, placeOf, breaks } = stage;
      const before = play(without(), { fromUs: 5 * S });
      await run(2000);
      const [nearUs, farUs] = [nearMs, farMs].map((ms) => Math.round(placeOf(before)) + ms * 1000);
      const far = without([farUs, farUs + S]);
      const one = play(far, { takesOver: before, sameUntilUs: farUs });
      await run(20);
      const two = play(without([nearUs, nearUs + 100_000], [farUs, farUs + S]), { takesOver: one, sameUntilUs: nearUs });
      await run(20);
      const on = play(far, { takesOver: two, sameUntilUs: nearUs }); // undone
      await run(2500);
      assert.deepEqual([before, one, two, on].map(({ state }) => state), ['stopped', 'stopped', 'stopped', 'playing']);
      on.stop();
      await run(100);
      const all = breaks();
      const cut = all.pop();
      assert.deepEqual([cut.ms, near(cut.fromUs, farUs), near(cut.untilUs, farUs + S)], [0, true, true]);
      if (firstMs === 80) return assert.deepEqual(all, []);
      assert.ok(all.length === 1 && near(all[0].fromUs, nearUs - 8000, 100) && near(all[0].untilUs, nearUs + 8000, 100), JSON.stringify([nearUs, all]));
    })();
  }
});

test('two cuts closer to each other than a fade is long end what plays once', async () => {
  for (const apartUs of [1000, 5000, 8000, 12_000]) {
    await onStage({ firstMs: 900 }, async ({ play, run, placeOf, breaks }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(2000);
      const farUs = Math.round(placeOf(before)) + 200_000;
      const nearUs = farUs - apartUs;
      const far = play(without([farUs, farUs + S]), { takesOver: before, sameUntilUs: farUs });
      await run(20);
      const on = play(without([nearUs, farUs + S]), { takesOver: far, sameUntilUs: nearUs });
      await run(1500);
      assert.deepEqual([before.state, on.state], ['stopped', 'playing']);
      on.stop();
      await run(100);
      const [gap, ...others] = breaks();
      assert.ok(others.length === 0 && near(gap.fromUs, nearUs - 8000, 100) && near(gap.untilUs, farUs + S + 8000, 100), JSON.stringify([nearUs, gap, others]));
    })();
  }
});

test('what is about to end goes on up to there when another cut comes that is further on', onStage({ firstMs: 900 }, async ({ play, run, placeOf, breaks }) => {
  const before = play(without(), { fromUs: 5 * S });
  await run(2000);
  const cutUs = Math.round(placeOf(before)) + 200_000;
  const one = play(without([cutUs, cutUs + S]), { takesOver: before, sameUntilUs: cutUs });
  await run(180);
  const on = play(without([cutUs, cutUs + S], [cutUs + 2 * S, cutUs + 3 * S]), { takesOver: one, sameUntilUs: cutUs + S });
  assert.equal(before.state, 'playing');
  await run(1500);
  on.stop();
  await run(100);
  const [gap, ...others] = breaks();
  assert.ok(others.length === 0 && near(gap.fromUs, cutUs - 8000, 100) && near(gap.untilUs, cutUs + S + 8000, 100), JSON.stringify([cutUs, gap, others]));
}));

test('one that takes over while the one before it still rises waits until it has', async () => {
  const edits = [[], [[S, 2_234_567]], [[S, 2_234_567], [3 * S, 3_500_001]]].map((holes) => without(...holes));
  for (let waitsMs = 0; waitsMs < 60; waitsMs += 6) {
    await onStage({ stepS: 0.09, firstMs: 10, speed: 20 }, async ({ play, run, breaks, shown }) => {
      const before = play(edits[0], { fromUs: 5 * S });
      await run(1000);
      const one = play(edits[1], { takesOver: before, shiftUs: longOf(edits[1]) - longOf(edits[0]) });
      await run(500, () => one.state === 'playing');
      await run(waitsMs);
      const on = play(edits[2], { takesOver: one, shiftUs: longOf(edits[2]) - longOf(edits[1]) });
      await run(700);
      assert.deepEqual([before, one, on].map(({ state }) => state), ['stopped', 'stopped', 'playing']);
      on.stop();
      await run(100);
      assert.deepEqual([breaks(), jumpsOf(shown, 121_000)], [[], []]);
    })();
  }
});

test('a new audio clock never waits for the fade on the old one', async () => {
  for (const takingOver of [false, true]) {
    await onStage({ isRough: true }, async ({ engine, play, run }) => {
      // The first clock is already ten seconds ahead, even when the second starts at zero.
      engine.sound = new class extends AudioContext {
        get currentTime() { return super.currentTime + 10; }
      }();
      const before = play(without());
      await run(500);
      assert.ok(before.positionUs > 200_000);
      if (!takingOver) before.stop();
      engine.sound = new AudioContext();
      const on = play(without(), takingOver ? { takesOver: before } : {});
      const at = on.positionUs;
      await run(500);
      assert.ok(on.positionUs > at + 200_000, 'the sound went on in the new context');
      assert.equal(before.state, 'stopped');
      on.stop();
      await run(250);
    })();
  }
});

test('at the playhead during a crossfade even a new start waits for the two ramps', onStage({ firstMs: 10, stepS: 0.09, speed: 20 }, async ({ play, run, heard }) => {
  const before = play(without(), { fromUs: 5 * S });
  await run(1000);
  const one = play(without(), { takesOver: before });
  await run(500, () => one.state === 'playing');
  // The third is ready in the very same step of the audio clock. Its fade and the second one's must match.
  const at = Math.round(one.positionUs);
  const on = play(without([at, at + S]), { takesOver: one, sameUntilUs: at });
  await run(500);
  assert.equal(on.state, 'playing');
  assert.ok(heard().loud.subarray(48000 / 2).every((gain) => Math.abs(gain - 1) < 1e-6));
  on.stop();
  await run(250);
}));

test('a cut shortly behind the playhead right after one took over fades out nothing that has not risen yet', async () => {
  for (let aheadMs = 32; aheadMs < 60; aheadMs += 2) {
    await onStage({}, async (stage) => {
      const { play, run, placeOf } = stage;
      const [film, cut] = [without(), without([S, 2_234_567])];
      const before = play(film, { fromUs: 5 * S });
      await run(1000);
      const one = play(cut, { takesOver: before, shiftUs: longOf(cut) - FILM_US });
      await run(500, () => one.state === 'playing');
      const cutUs = Math.round(one.positionUs) + aheadMs * 1000;
      const place = Math.round(placeOf(one)) + aheadMs * 1000;
      const on = play(without([S, 2_234_567], [place, place + S]), { takesOver: one, sameUntilUs: cutUs });
      await run(600);
      assert.equal(on.state, 'playing');
      on.stop();
      await run(100);
    })();
  }
});

test('nothing is lost where one takes over just as the other has no more', async () => {
  const cut = without([S, 2_234_567]);
  let gaps = 0;
  for (let firstMs = 400; firstMs < 520; firstMs += 8) {
    await onStage({ firstMs }, async ({ play, run, breaks, shown }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(1500);
      const on = play(cut, { takesOver: before, shiftUs: longOf(cut) - FILM_US });
      await run(1200);
      assert.equal(on.state, 'playing');
      on.stop();
      await run(100);
      const all = breaks();
      gaps += all.length;
      assert.ok(all.length === 0 || (all.length === 1 && near(all[0].fromUs, all[0].untilUs, 16_100)), `${firstMs}: ${JSON.stringify(all)}`);
      assert.deepEqual(jumpsOf(shown, 81_000), []);
    })();
  }
  assert.ok(gaps > 3 && gaps < 12, `${gaps}`); // so that it was tried with and without
});

test('one that the browser cannot make while it waits to take over is made anew from where it is to go on by then', async () => {
  const cut = without([S, 2_234_567]);
  const fails = ({ prefer, edit }) => (edit.parts.length > 1 && prefer.decode !== 'ffmpeg' ? 'decode' : null);
  await onStage({ fails }, async ({ play, run, breaks, shown }) => {
    const before = play(without(), { fromUs: 5 * S });
    await run(1000);
    const on = play(cut, { takesOver: before, shiftUs: longOf(cut) - FILM_US });
    await run(700);
    assert.deepEqual([before.state, on.state], ['stopped', 'playing']);
    on.stop();
    await run(100);
    assert.deepEqual([breaks(), jumpsOf(shown, 81_000)], [[], []]);
  })();
  // And once what played has no more.
  await onStage({ fails, firstMs: 900 }, async ({ play, run, breaks, shown }) => {
    const before = play(without(), { fromUs: 5 * S });
    await run(2000);
    const on = play(cut, { takesOver: before, shiftUs: longOf(cut) - FILM_US });
    await run(2500);
    assert.deepEqual([before.state, on.state], ['stopped', 'playing']);
    on.stop();
    await run(100);
    const [gap, ...others] = breaks();
    assert.ok(others.length === 0 && near(gap.fromUs, gap.untilUs, 16_100), JSON.stringify([gap, others]));
    assert.deepEqual(jumpsOf(shown, 81_000), []);
  })();
  // Before what plays ends at a cut, and behind that: then the picture that is on, the last one before the cut, does not come again.
  for (const firstMs of [80, 900]) {
    await onStage({ fails, firstMs }, async ({ play, run, breaks, shown, placeOf }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(1100 + firstMs);
      const cutUs = (Math.ceil(placeOf(before) / 40_000) + 3.5) * 40_000; // within a picture
      const on = play(without([cutUs, cutUs + S]), { takesOver: before, sameUntilUs: cutUs });
      await run(700 + 2 * firstMs);
      assert.deepEqual([before.state, on.state], ['stopped', 'playing']);
      on.stop();
      await run(100);
      const [gap, ...others] = breaks();
      assert.ok(others.length === 0 && near(gap.fromUs, cutUs, 8100) && near(gap.untilUs, cutUs + S, 8100), JSON.stringify([cutUs, gap, others]));
      assert.equal(jumpsOf(shown, 81_000).length, 1);
    })();
  }
});

test('pictures that are seen as late as their sound is heard come in order, and none once it is stopped', async () => {
  const edits = [[], [[S, 2_234_567]], [[S, 2_234_567], [3 * S, 3_500_001]]].map((holes) => without(...holes));
  for (const [latencyS, isStopped] of [[0.2, false], [0.2, true], [0.5, false], [0.5, true]]) {
    let busy = 0;
    await onStage({ latencyS, runsDry: !isStopped, busyMs: () => { const ms = busy; busy = 0; return ms; } }, async ({ play, run, shown }) => {
      let on = play(edits[0], { fromUs: 5 * S });
      await run(1500);
      // Each begins while those before it have pictures left.
      for (const [i, edit] of edits.entries()) {
        if (i === 0) continue;
        on = play(edit, { takesOver: on, shiftUs: longOf(edit) - longOf(edits[i - 1]) });
        await run(500, () => on.state === 'playing');
      }
      const before = shown.length;
      if (isStopped) {
        on.stop();
        await run(700);
        return assert.equal(shown.length, before);
      }
      busy = latencyS * 1000 + 100; // all of them have some that are due then
      await run(1200);
      on.stop();
      await run(300);
      assert.ok(shown.length > before + 3);
      assert.deepEqual(jumpsOf(shown, S), []);
    })();
  }
});

test('of pictures that were on before their time by the clock none comes twice, and none behind a cut is left out', async () => {
  // Between two steps of its clock it is guessed how far the device is.
  for (let waitsMs = 20; waitsMs < 120; waitsMs += 10) {
    await onStage({ stepS: 0.09 }, async ({ play, run, shown }) => {
      const cut = without([S, 2_234_567]);
      const before = play(without(), { fromUs: 5 * S });
      await run(1000);
      const on = play(cut, { takesOver: before, shiftUs: longOf(cut) - FILM_US });
      await run(waitsMs);
      on.pause();
      await run(100);
      on.resume();
      await run(700);
      on.stop();
      await run(100);
      assert.deepEqual(jumpsOf(shown, S), []);
    })();
    // One that says nothing of its long steps.
    await onStage({ stepS: 0.09, baseLatency: 0, isRough: true }, async ({ play, run, shown, placeOf }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(900 + waitsMs);
      const cutUs = Math.ceil((placeOf(before) + 39_000) / 40_000) * 40_000; // where a picture begins
      const on = play(without([cutUs, cutUs + S]), { takesOver: before, sameUntilUs: cutUs });
      await run(700);
      on.stop();
      await run(100);
      assert.equal(shown.find(({ playback }) => playback === on).fileUs, cutUs + S);
    })();
  }
});

test('a shorter edit ready during the last fade lets it end without raising the sound again', async () => {
  for (const endUs of [5_928_340, 5_932_340]) {
    await onStage({ latencyS: 0.02 }, async ({ play, run, heard, shown }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(960); // the first sound of the new edit could start 3 or 7 ms before the cut
      const on = play({ parts: [{ startUs: 0, endUs }] }, { takesOver: before, sameUntilUs: endUs });
      await run(600);
      assert.deepEqual([before.state, on.state, on.positionUs], ['stopped', 'ended', endUs]);
      assert.equal(shown.at(-1).fileUs, 5_920_000);
      const { last, loud } = heard();
      const end = loud.findLastIndex((gain) => gain > 0);
      assert.ok(near((last[end] + 1) / 0.048, endUs));
      assert.ok(loud[end - 383] > 0.99 && loud[end] < 0.003);
      for (let i = end - 383; i <= end; i++) assert.ok(loud[i] >= loud[i + 1], 'the last 8 ms get quieter');
    })();
  }
});

test('even the last few ms must play from the new edit if they differ', onStage({ latencyS: 0.02 }, async ({ play, run, heard }) => {
  const before = play(without(), { fromUs: 5 * S });
  await run(960);
  const cutUs = 5_928_340;
  const edit = { parts: [{ startUs: 0, endUs: cutUs }, { startUs: 13 * S, endUs: 13 * S + 4000 }] };
  const on = play(edit, { takesOver: before, sameUntilUs: cutUs });
  await run(600);
  assert.equal(on.state, 'ended');
  const { last, loud } = heard();
  const end = loud.findLastIndex((gain) => gain > 0);
  assert.ok(near((last[end] + 1) / 0.048, 13 * S + 4000));
}));

test('where the new edit ends just as the new one is ready, what plays shows all pictures up to there', async () => {
  const edit = { parts: [{ startUs: 0, endUs: S }, { startUs: 2_234_567, endUs: 7 * S }] };
  let times = 0;
  for (let firstMs = 280; firstMs < 400; firstMs += 8) {
    await onStage({ latencyS: 0.2, firstMs }, async ({ play, run, shown }) => {
      const before = play(without(), { fromUs: 5 * S });
      await run(1700 + firstMs);
      const on = play(edit, { takesOver: before, shiftUs: S - 2_234_567, sameUntilUs: longOf(edit) });
      await run(1500);
      assert.deepEqual([before.state, on.state], ['stopped', 'ended']);
      if (shown.every(({ playback }) => playback === before) && shown.at(-1).fileUs === 6_960_000) times++;
    })();
  }
  assert.ok(times > 1, `${times}`);
});

test('one that is to be taken over does not begin again', onStage({ firstMs: 500 }, async (stage) => {
  const { play, run } = stage;
  const before = play(without(), { fromUs: 18 * S });
  await run(2130); // all of its film is in hand
  const cutUs = Math.round(before.positionUs) + 150_000;
  const on = play(without([cutUs, cutUs + 200_000]), { takesOver: before, sameUntilUs: cutUs });
  await run(20);
  before.pause();
  before.resume();
  await run(1500);
  assert.deepEqual([before.state, on.state, isGiven(stage, cutUs, cutUs + 200_000)], ['stopped', 'ended', false]);
}));

test('where the new edit is to go on is told in numbers, and lies within it', async () => {
  await onStage({}, async ({ play, run }) => {
    const before = play(without(), {});
    await run(500);
    for (const [name, value] of [['shiftUs', NaN], ['shiftUs', Infinity], ['shiftUs', '1'], ['shiftUs', null], ['sameUntilUs', NaN], ['sameUntilUs', '1'], ['sameUntilUs', null]]) {
      assert.throws(() => play(without(), { takesOver: before, [name]: value }), (error) => error instanceof EngineError && error.reason === 'bad-edit' && error.message.includes(name), `${name} ${value}`);
    }
    assert.equal(before.state, 'playing');
    before.stop();
    await run(100);
  })();
  await onStage({}, async ({ play, run }) => {
    const before = play(without(), { fromUs: 5 * S });
    await run(1000);
    const on = play(without(), { takesOver: before, shiftUs: -before.untilUs - 20_000 }); // all that it has in hand would lie before the beginning
    await run(1500, () => {
      assert.ok(on.positionUs >= 0, `${on.positionUs}`);
      return false;
    });
    assert.equal(on.state, 'playing');
    on.stop();
    await run(300);
  })();
  for (const isPaused of [false, true]) {
    for (const [shiftUs, atUs, state] of [[-60 * S, 0, 'playing'], [60 * S, FILM_US, 'ended']]) {
      await onStage({}, async ({ play, run }) => {
        const before = play(without(), { fromUs: 5 * S + 15_000 });
        assert.equal(before.positionUs, 5 * S); // from its picture on
        await run(1000);
        if (isPaused) before.pause();
        const on = play(without(), { takesOver: before, shiftUs });
        assert.equal(on.positionUs, atUs);
        await run(30);
        assert.equal(on.positionUs, atUs);
        await run(2000);
        assert.equal(on.state, state);
        on.stop();
        await run(300);
      })();
    }
  }
});

/** Where in `edit` that goes on which `was` has at `atUs`, or what is left behind it, and up to where both have the same from there on. */
const followed = (was, edit, atUs) => {
  const place = fileAt(was.parts, atUs);
  const [old, now] = [was, edit].map(({ parts }) => parts.filter(({ endUs }) => endUs > place).map(({ startUs, endUs }) => ({ startUs: Math.max(startUs, place), endUs })));
  const hereUs = longOf(edit) - longOf({ parts: now });
  let sameUntilUs = hereUs;
  for (let i = 0; i < old.length || i < now.length; i++) {
    if (old[i]?.startUs !== now[i]?.startUs) return { hereUs, sameUntilUs };
    sameUntilUs += Math.min(old[i].endUs, now[i].endUs) - old[i].startUs;
    if (old[i].endUs !== now[i].endUs) return { hereUs, sameUntilUs };
  }
  return { hereUs, sameUntilUs: Infinity };
};

const cutOut = ({ parts }, fromUs, untilUs) => ({
  parts: parts.flatMap(({ startUs, endUs }) => [{ startUs, endUs: Math.min(endUs, fromUs) }, { startUs: Math.max(startUs, untilUs), endUs }]).filter(({ startUs, endUs }) => endUs > startUs),
});

/** What two edits have both. */
const both = (one, other) => ({
  parts: one.parts.flatMap((a) => other.parts.map((b) => ({ startUs: Math.max(a.startUs, b.startUs), endUs: Math.min(a.endUs, b.endUs) }))).filter(({ startUs, endUs }) => endUs > startUs),
});

/** Cuts and undoes near the playhead at random, and looks at all that is heard and seen meanwhile. */
const editAtRandom = async (seed) => {
  let last = seed * 7919 + 1;
  const rnd = () => (last = (last * 48271) % 2147483647) / 2147483647;
  const pick = (of) => of[Math.floor(rnd() * of.length)];
  for (let i = 0; i < 5; i++) rnd();
  const [isBusy, isPoor] = [rnd() < 0.4, rnd() < 0.2];
  const [fps, latencyS, stepS, firstMs, fromUs] = [[8, 25, 30, 50], [0, 0, 0.02, 0.2, 0.5], [128 / 48000, 0.01, 0.02, 0.09], [40, 80, 80, 150, 300], [5 * S, 5 * S, 15 * S]].map(pick);
  const frameMs = pick([() => 17, () => 8, () => 5 + Math.floor(rnd() * 40)]);
  const fails = ({ prefer }) => (isPoor && prefer.decode !== 'ffmpeg' && rnd() < 0.3 ? 'decode' : null);
  await onStage({ fps, latencyS, stepS, firstMs, frameMs, fails, runsDry: isBusy, busyMs: () => (isBusy && rnd() < 0.004 ? 20 + Math.floor(rnd() * 200) : 0) }, async (stage) => {
    const { play, run, heard, breaks, shown, placeOf } = stage;
    const [undone, made] = [[], [without()]];
    let on = play(made[0], { fromUs });
    const lateS = Math.max(0.03, 1.5 * stage.context.baseLatency) + 0.017 + stepS; // to fade out what plays takes that long
    const all = [{ edit: made[0], atS: 0, atMs: 0, playback: on }];
    await run(800);
    for (const end = stage.now + 3500; stage.now < end && !on.finished;) {
      const [was, place] = [made.at(-1), placeOf(on)];
      const what = pick(['cut', 'cut', 'cut', 'undo', 'redo', 'same']);
      if (what === 'cut') {
        const fromUs = Math.round(place + (rnd() < 0.5 ? -rnd() * 4 : rnd() * 2.5) * S);
        undone.length = 0;
        made.push(cutOut(was, fromUs, fromUs + Math.round((0.03 + rnd() ** 2 * 1.5) * S)));
      } else if (what === 'undo' && made.length > 1) undone.push(made.pop());
      else if (what === 'redo' && undone.length > 0) made.push(undone.pop());
      const edit = made.at(-1);
      const { hereUs, sameUntilUs } = followed(was, edit, on.positionUs);
      const one = { edit, atS: stage.context.currentTime, atMs: stage.now, stands: !on.moving && !on.takingOver?.moving };
      on = play(edit, { takesOver: on, shiftUs: hereUs - on.positionUs, sameUntilUs });
      all.push({ ...one, playback: on, isAnew: sameUntilUs - hereUs < lateS * S });
      await run(pick([10, 30, 60, 120, 250, 500, 900]) * (0.5 + rnd()));
    }
    await run(700);
    if (on.finished) assert.ok(near(on.positionUs, longOf(made.at(-1)), 1));
    on.stop();
    await run(400);

    const sound = heard();
    /** Whether an edit that was asked for by then, and which no other had replaced since `late` before, has the time `fileUs` of the file. */
    const isIn = (fileUs, at, by, late) => all.some(({ edit, [by]: from }, i) => from <= at && (all[i + 1]?.[by] ?? Infinity) + late > at && edit.parts.some(({ startUs, endUs }) => fileUs > startUs - 1000 && fileUs < endUs + 1000));
    for (let i = 0; i < sound.loud.length; i += 7) {
      if (sound.loud[i] < 1e-3) continue;
      assert.ok(sound.loud[i] < 1.01, `loud ${sound.loud[i]}`);
      for (const sample of [sound.first[i], sound.last[i]]) assert.ok(isIn((sample * S) / 48000, i / 48000, 'atS', lateS), `${i / 48000} s: ${sample / 48000} s of the file, which was cut out`);
    }
    for (const { atS, ms, fromUs, untilUs } of breaks(sound)) {
      // What lies between and is in every edit that was asked for meanwhile is lost, or heard twice: never more than a fade in, or out.
      const meanwhile = all.filter(({ atS: since }, i) => since <= atS + ms / 1000 && (all[i + 1]?.atS ?? Infinity) + lateS > atS);
      const [startUs, endUs] = [fromUs, untilUs].sort((a, b) => a - b);
      const us = longOf(meanwhile.reduce((left, { edit }) => both(left, edit), { parts: [{ startUs, endUs }] }));
      assert.ok(us < (fromUs < untilUs ? 16_500 : lateS * S), `${atS} s in ${us} us are ${fromUs < untilUs ? 'lost' : 'heard twice'}, and ${ms} ms without a sound`);
    }
    for (const [i, { playback, fileUs, atMs }] of shown.entries()) {
      assert.ok(isIn(fileUs, atMs, 'atMs', latencyS * 1000 + 60), `${atMs} ms: the picture at ${fileUs}, which was cut out`);
      if (i === 0) continue;
      const [before, by] = [shown[i - 1].playback, playback].map((one) => all.findIndex((other) => other.playback === one));
      assert.ok(by >= before, `${atMs} ms: a picture of ${by} after one of ${before}`);
      const isAgain = fileUs <= shown[i - 1].fileUs && isIn(shown[i - 1].fileUs, atMs, 'atMs', 0);
      assert.ok(!isAgain || (by > before && all.slice(before + 1, by + 1).some(({ stands, isAnew }) => stands || isAnew)), `${atMs} ms: ${fileUs} after ${shown[i - 1].fileUs}`);
    }
  })();
};

test('whatever is cut out and put back at random, nothing is lost, and nothing is heard or seen of what was cut out', async () => {
  // Each of these shows a mistake that no other test here does. After a change to what takes over EDITS_ROUNDS=2000 tries as many others, from EDITS_SEED on.
  const rounds = Number(process.env.EDITS_ROUNDS) || 0;
  const first = Number(process.env.EDITS_SEED) || 1;
  for (const seed of rounds > 0 ? Array.from({ length: rounds }, (_, i) => first + i) : [7, 8, 39, 77, 943, 1111, 1709, 2177]) {
    await editAtRandom(seed).catch((error) => {
      error.message = `seed ${seed}: ${error.message}`;
      throw error;
    });
  }
});

test('surfaceReadSize scales down only when geometrically safe and respects rotation and bars', () => {
  const s4k = { width: 3840, height: 2160, sarNum: 1, sarDen: 1, rotation: 0 };
  const s4kRot = { width: 3840, height: 2160, sarNum: 1, sarDen: 1, rotation: 90 };
  const plain = complete({}, 5 * S);
  // Plain 4K -> 720p and 1080p downscale directly to output size.
  assert.deepEqual(surfaceReadSize(s4k, plain, plain.parts[0], { width: 1280, height: 720 }), { width: 1280, height: 720 });
  assert.deepEqual(surfaceReadSize(s4k, plain, plain.parts[0], { width: 1920, height: 1080 }), { width: 1920, height: 1080 });
  // Same size or upscale returns null (no-op / never upscale).
  assert.equal(surfaceReadSize(s4k, plain, plain.parts[0], { width: 3840, height: 2160 }), null);
  assert.equal(surfaceReadSize({ width: 1280, height: 720, sarNum: 1, sarDen: 1, rotation: 0 }, plain, plain.parts[0], { width: 1920, height: 1080 }), null);
  // Colour looks and fades happen after scaling, so direct pre-downscale stays safe.
  const looked = complete({ look: 'warm', brightness: 0.15, fadeInUs: 5e5 }, 5 * S);
  assert.deepEqual(surfaceReadSize(s4k, looked, looked.parts[0], { width: 1280, height: 720 }), { width: 1280, height: 720 });
  // Rotated 90 deg (stream or edit.rotate): target swaps back into pre-transpose decoded orientation.
  assert.deepEqual(surfaceReadSize(s4kRot, plain, plain.parts[0], { width: 720, height: 1280 }), { width: 1280, height: 720 });
  const rotEdit = complete({ rotate: 1 }, 5 * S);
  assert.deepEqual(surfaceReadSize(s4k, rotEdit, rotEdit.parts[0], { width: 720, height: 1280 }), { width: 1280, height: 720 });
  // Letterboxed whole/blur fit (no crop): scales directly to `inner` dimensions.
  const whole = complete({ aspect: 9 / 16, parts: [{ startUs: 0, endUs: 5 * S, fit: 'whole' }] }, 5 * S);
  assert.deepEqual(surfaceReadSize(s4k, whole, whole.parts[0], { width: 720, height: 1280 }), { width: 720, height: 406 });
  const blurred = complete({ aspect: 9 / 16, parts: [{ startUs: 0, endUs: 5 * S, fit: 'blur' }] }, 5 * S);
  assert.deepEqual(surfaceReadSize(s4k, blurred, blurred.parts[0], { width: 720, height: 1280 }), { width: 720, height: 406 });
  // Any crop (fill aspect mismatch, zoom > 1), tilt, animated zoom, cover, or PiP motion must preserve full source pixels.
  const cropped = complete({ aspect: 1 }, 5 * S);
  assert.equal(surfaceReadSize(s4k, cropped, cropped.parts[0], { width: 720, height: 720 }), null);
  const zoomed = complete({ zoom: 1.5 }, 5 * S);
  assert.equal(surfaceReadSize(s4k, zoomed, zoomed.parts[0], { width: 1280, height: 720 }), null);
  const tilted = complete({ tilt: 5 }, 5 * S);
  assert.equal(surfaceReadSize(s4k, tilted, tilted.parts[0], { width: 1280, height: 720 }), null);
  const animZoom = complete({ zooms: [{ fromUs: 0, untilUs: 2 * S, x: 0.1, y: 0.1, width: 0.5 }] }, 5 * S);
  assert.equal(surfaceReadSize(s4k, animZoom, animZoom.parts[0], { width: 1280, height: 720 }), null);
  const covered = complete({ covers: [{ startUs: 0, endUs: 2 * S, x: 0.1, y: 0.1, width: 0.2, height: 0.2 }] }, 5 * S);
  assert.equal(surfaceReadSize(s4k, covered, covered.parts[0], { width: 1280, height: 720 }), null);
  assert.equal(surfaceReadSize(s4k, { ...plain, way: {} }, plain.parts[0], { width: 1280, height: 720 }), null);
});

test('bicubicDownscaleStrip low-pass filters moving period-2/3/4/5 stripes without aliasing flicker across integer and fractional ratios', () => {
  // Moving vertical stripes shifted by 1 source pixel per frame: 3x (4K->720p), 2x (4K->1080p), and fractional ratios.
  for (const [srcW, srcH, dstW, dstH, periods] of [
    [180, 36, 60, 12, [2, 3, 4, 5]],
    [144, 32, 72, 16, [2, 3]],
    [120, 30, 48, 12, [2, 3]],
  ]) {
    for (const period of periods) {
      const rows = [];
      for (let shift = 0; shift < 3; shift++) {
        const data = new Uint8Array(srcW * srcH * 4);
        for (let y = 0; y < srcH; y++) {
          for (let x = 0; x < srcW; x++) {
            const v = (x + shift) % period === 0 ? 216 : 16;
            const p = (y * srcW + x) * 4;
            data[p] = data[p + 1] = data[p + 2] = v;
            data[p + 3] = 255;
          }
        }
        const stride = dstW * 4 + 8;
        const heap = new Uint8Array(dstH * stride + 32).fill(0x5a);
        bicubicDownscaleStrip(data, srcW, srcH, 0, srcH, heap, { offset: 16, stride }, dstW, dstH, 0, dstH, {});
        const midY = dstH >> 1;
        const line = [];
        for (let x = 6; x < dstW - 6; x++) line.push(heap[16 + midY * stride + x * 4]);
        for (let y = 0; y < dstH; y++) {
          for (let b = dstW * 4; b < stride; b++) assert.equal(heap[16 + y * stride + b], 0x5a);
        }
        rows.push(line);
      }
      // Mean luma stays constant across 1-px shifts for all periods.
      const means = rows.map((r) => r.reduce((a, b) => a + b, 0) / r.length);
      assert.ok(Math.max(...means) - Math.min(...means) <= 2.0, `${srcW}x${srcH}->${dstW}x${dstH} p=${period} mean drift: ${means}`);
      // For periods below the Nyquist cutoff of the downscale ratio (e.g. p=2,3 at 3x; p=2 at 2x), fixed-pixel adjacent-frame diff stays tightly damped (no box-filter aliasing flicker).
      if (period <= srcW / dstW) {
        let adjDiff = 0;
        for (let f = 1; f < rows.length; f++) {
          let sum = 0;
          for (let i = 0; i < rows[f].length; i++) sum += Math.abs(rows[f][i] - rows[f - 1][i]);
          adjDiff = Math.max(adjDiff, sum / rows[f].length);
        }
        assert.ok(adjDiff <= 6.0, `${srcW}x${srcH}->${dstW}x${dstH} p=${period} adjacent-frame flicker too high: ${adjDiff.toFixed(2)}`);
      }
    }
  }
});

test('seedSoundCalibration and readSoundCalibration preserve calibrated configs and confirmed unavailable null across exporter restarts without recording cancel', async () => {
  resetSoundEncoderCache();
  assert.equal(await readSoundCalibration(), null);
  const entry = {
    config: { codec: 'mp4a.40.2', sampleRate: 48000, numberOfChannels: 2, bitrate: 160000 },
    priming: 2112,
    lead: 0,
    asc: new Uint8Array([0x11, 0x90]),
    sampleRate: 48000,
    channels: 2,
    bitRate: 160000,
  };
  seedSoundCalibration({ '48000:2:160000': entry });
  // Must resolve straight from seeded cache without touching AudioEncoder.
  const hit = await warmSoundEncoder({
    bitRate: 160000,
    sampleRate: 48000,
    channels: 2,
    AudioEncoderCtor: undefined,
    AudioDecoderCtor: undefined,
    AudioDataCtor: undefined,
    EncodedAudioChunkCtor: undefined,
  });
  assert.equal(hit.priming, 2112);
  assert.deepEqual([...hit.asc], [0x11, 0x90]);
  const exported = await readSoundCalibration();
  assert.equal(exported['48000:2:160000'].priming, 2112);
  assert.ok(exported['48000:2:160000'].asc instanceof Uint8Array);

  // Confirmed unavailable (`null`) must be preserved across restarts so next worker skips re-probing.
  resetSoundEncoderCache();
  let probes = 0;
  class FailingAudioEncoder {
    static async isConfigSupported() { probes++; return { supported: false }; }
  }
  const dummy = { AudioDecoderCtor: class {}, AudioDataCtor: class {}, EncodedAudioChunkCtor: class {} };
  assert.equal(await warmSoundEncoder({ bitRate: 160000, sampleRate: 48000, channels: 2, AudioEncoderCtor: FailingAudioEncoder, ...dummy }), null);
  const probesAfterFirst = probes;
  assert.ok(probesAfterFirst > 0);
  const failedSnap = await readSoundCalibration();
  assert.ok(failedSnap && Object.prototype.hasOwnProperty.call(failedSnap, '48000:2:160000') && failedSnap['48000:2:160000'] === null);
  resetSoundEncoderCache();
  seedSoundCalibration(failedSnap);
  assert.equal(await warmSoundEncoder({ bitRate: 160000, sampleRate: 48000, channels: 2, AudioEncoderCtor: FailingAudioEncoder, ...dummy }), null);
  assert.equal(probes, probesAfterFirst, 'seeded null calibration must skip re-probing AudioEncoder');

  // Cancelling a caller mid-probe must NOT record null while the probe is unsettled.
  resetSoundEncoderCache();
  const ac = new AbortController();
  class HangingAudioEncoder {
    static isConfigSupported() { return new Promise(() => {}); }
  }
  const pending = warmSoundEncoder({ bitRate: 160000, sampleRate: 48000, channels: 2, signal: ac.signal, probeTimeoutMs: 100, AudioEncoderCtor: HangingAudioEncoder, ...dummy });
  ac.abort(new Error('cancelled'));
  await assert.rejects(pending, /cancelled/);
  assert.equal(await readSoundCalibration(), null, 'cancelled in-flight probe must not be saved as null');
  resetSoundEncoderCache();
});

test('readEncoderMemory and seedEncoderMemory preserve broken/preferred encoder profiles across exporter restarts', async () => {
  resetBrokenEncoders();
  assert.equal(readEncoderMemory(), null);
  const broken = { codec: 'avc1.64001e', width: 640, height: 360, framerate: 25, bitrate: 1_000_000, latencyMode: 'quality' };
  const good = { codec: 'avc1.42e01e', width: 640, height: 360, framerate: 25, bitrate: 1_000_000, latencyMode: 'quality' };
  rememberBrokenEncoder(broken);
  rememberGoodEncoder(broken, good);
  const snap = readEncoderMemory();
  assert.ok(snap && snap.broken.includes('avc1.6400|no-preference|quality'));
  assert.equal(snap.preferred['avc1.6400|no-preference|quality'].profile, '42e0');

  resetBrokenEncoders();
  assert.equal(isBrokenEncoder(broken), false);
  seedEncoderMemory(snap);
  assert.equal(isBrokenEncoder(broken), true);

  const orig = globalThis.VideoEncoder;
  const tried = [];
  globalThis.VideoEncoder = {
    async isConfigSupported(cfg) {
      tried.push(cfg.codec);
      return { supported: true };
    },
  };
  try {
    const picked = await encoderFor({ width: 640, height: 360, fps: 25, bitRate: 1_000_000 });
    assert.equal(picked.codec, 'avc1.42e01e');
    assert.deepEqual(tried, ['avc1.42e01e']);
  } finally {
    globalThis.VideoEncoder = orig;
    resetBrokenEncoders();
  }
});

test('isConstrainedMemory ignores desktop viewports and scaled CSS screens while keeping mobile, low-RAM and coarse-pointer detection', () => {
  const desktop = (overrides = {}) => ({
    navigator: {
      deviceMemory: 16,
      maxTouchPoints: 0,
      userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36',
      userAgentData: { mobile: false },
    },
    matchMedia: (q) => ({ matches: q === '(pointer: fine)' || q === '(hover: hover)' }),
    innerWidth: 1280,
    innerHeight: 800,
    screen: { width: 800, height: 600 },
    ...overrides,
  });

  // Short or narrow desktop viewports (including the 500/501 boundary) must not trigger compact mode.
  for (const [innerWidth, innerHeight] of [[1280, 500], [1280, 501], [500, 800], [501, 800], [480, 480], [412, 915]]) {
    assert.equal(isConstrainedMemory(desktop({ innerWidth, innerHeight })), false, `desktop viewport ${innerWidth}x${innerHeight}`);
    assert.equal(isConstrainedMemory(desktop({
      innerWidth,
      innerHeight,
      navigator: { maxTouchPoints: 0, userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 Safari/605.1.15' },
      screen: { width: 1440, height: 900 },
    })), false, `Safari/Firefox desktop without deviceMemory ${innerWidth}x${innerHeight}`);
  }

  // High-DPI scaled desktop screens (CSS screen short side <= 500, e.g. 1366x768 @ 175% = 780x438, 1920x1080 @ 225% = 853x480)
  // must stay desktop when RAM, UA/Client Hint, and primary pointer are desktop.
  for (const screen of [
    { width: 780, height: 438 },
    { width: 853, height: 480 },
    { width: 500, height: 915 },
    { width: 915, height: 500 },
    { width: 412, height: 915 },
    { width: 0, height: 0 },
    null,
  ]) {
    assert.equal(isConstrainedMemory(desktop({ screen })), false, `scaled desktop screen ${JSON.stringify(screen)}`);
    assert.equal(isConstrainedMemory(desktop({
      navigator: { maxTouchPoints: 0, userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 Safari/605.1.15' },
      screen,
    })), false, `scaled Safari/Firefox desktop without deviceMemory ${JSON.stringify(screen)}`);
    assert.equal(isConstrainedMemory(desktop({
      matchMedia: (q) => ({ matches: q === '(pointer: none)' }),
      screen,
    })), false, `headless Linux (pointer: none) desktop ${JSON.stringify(screen)}`);
  }

  // Low-RAM devices (<= 4 GB) stay compact; > 4 GB stays desktop.
  assert.equal(isConstrainedMemory(desktop({ navigator: { deviceMemory: 4, maxTouchPoints: 0, userAgent: 'Mozilla/5.0' } })), true);
  assert.equal(isConstrainedMemory(desktop({ navigator: { deviceMemory: 2, maxTouchPoints: 0, userAgent: 'Mozilla/5.0' } })), true);
  assert.equal(isConstrainedMemory(desktop({ navigator: { deviceMemory: 8, maxTouchPoints: 0, userAgent: 'Mozilla/5.0' } })), false);

  // Mobile Client Hint and mobile/tablet UAs stay compact even on large screens and high RAM.
  assert.equal(isConstrainedMemory(desktop({
    navigator: { deviceMemory: 8, maxTouchPoints: 5, userAgent: 'Mozilla/5.0', userAgentData: { mobile: true } },
    screen: { width: 1024, height: 1366 },
  })), true);
  for (const ua of ['Android 15', 'iPhone OS 19', 'iPad', 'iPod', 'Mobile Safari']) {
    assert.equal(isConstrainedMemory(desktop({
      navigator: { deviceMemory: 8, maxTouchPoints: 5, userAgent: `Mozilla/5.0 (${ua})` },
      screen: { width: 1024, height: 1366 },
    })), true, `UA ${ua}`);
  }

  // iPadOS Safari defaults to a desktop Macintosh UA with multi-touch (> 1) and stays compact even with a fine pointer attached.
  assert.equal(isConstrainedMemory(desktop({
    navigator: { maxTouchPoints: 5, userAgent: 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 Safari/605.1.15' },
    screen: { width: 1024, height: 1366 },
  })), true);
  // A Windows/Linux touchscreen laptop with a fine primary pointer (mouse/trackpad) and high RAM stays desktop.
  assert.equal(isConstrainedMemory(desktop({
    navigator: { deviceMemory: 16, maxTouchPoints: 10, userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/159.0.0.0 Safari/537.36', userAgentData: { mobile: false } },
    screen: { width: 853, height: 480 },
  })), false);

  // Coarse primary pointer (phones, tablets, CDP touch emulation) stays compact.
  assert.equal(isConstrainedMemory(desktop({
    navigator: { maxTouchPoints: 1, userAgent: 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/159.0.0.0 Safari/537.36' },
    matchMedia: (q) => ({ matches: q === '(pointer: coarse)' }),
    screen: { width: 1024, height: 1366 },
  })), true);
});

// How browsers call themselves. The Firefox on an iPhone or an iPad is Safari.
const LIKE = 'AppleWebKit/605.1.15 (KHTML, like Gecko)';
const MAC_FIREFOX = 'Mozilla/5.0 (Macintosh; Intel Mac OS X 10.15; rv:162.0) Gecko/20100101 Firefox/162.0';
const FIREFOXES = [
  MAC_FIREFOX,
  'Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:162.0) Gecko/20100101 Firefox/162.0',
  'Mozilla/5.0 (X11; Linux x86_64; rv:162.0) Gecko/20100101 Firefox/162.0',
  'Mozilla/5.0 (Android 16; Mobile; rv:162.0) Gecko/162.0 Firefox/162.0',
];
const OTHERS = [
  `Mozilla/5.0 (iPhone; CPU iPhone OS 26_2 like Mac OS X) ${LIKE} FxiOS/162.0 Mobile/15E148 Safari/605.1.15`,
  `Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) ${LIKE} FxiOS/162.0 Safari/605.1.15`, // on an iPad
  `Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) ${LIKE} Version/27.0 Safari/605.1.15`,
  'Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36',
  'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/159.0.0.0 Safari/537.36 Edg/159.0.0.0',
  undefined,
];
const SHOWN = { codec: 'avc1.64001f', width: 1280, height: 720, sarNum: 1, sarDen: 1, rotation: 0, matrix: 1, primaries: 1, fullRange: false, hdr: false, fpsNum: 30, fpsDen: 1 };

/**
 * Runs `f(called, made)` as if in a worker of a browser with a graphics card, which only answers: what `does` says, and else what a card
 * says that has done all. `called` changes the name of the browser, and `made` are the pictures that were made and not closed yet, each
 * with its `source`.
 */
async function inBrowser(does, f) {
  const made = new Set();
  class ImageBitmap {
    constructor(source) {
      Object.assign(this, { source });
      made.add(this);
    }

    close() {
      made.delete(this);
    }
  }
  const gl = new Proxy({
    drawingBufferColorSpace: 'srgb', isContextLost: () => false, getExtension: () => null, getError: () => 'NO_ERROR',
    getParameter: (what) => (what === 'RENDERER' ? 'Apple M5 Pro' : 16_384), getSyncParameter: () => 'SIGNALED', ...does,
  }, { get: (own, name) => (name in own ? own[name] : /^[A-Z]/.test(name) ? name : () => ({})) });
  const own = {
    ImageBitmap,
    createImageBitmap: async (source) => new ImageBitmap(source.constructor.name),
    ImageData: class {
      constructor(width, height) {
        this.data = new Uint8ClampedArray(width * height * 4);
      }
    },
    VideoFrame: class VideoFrame {
      close() {}
    },
    OffscreenCanvas: class {
      constructor(width, height) {
        Object.assign(this, { width, height, source: 'the canvas of the card' });
      }

      getContext(kind) {
        if (kind === 'webgl2') return gl;
        return {
          canvas: this, drawImage() {}, getImageData: (x, y, width, height) => ({ data: new Uint8ClampedArray(width * height * 4) }),
          putImageData: ({ data }) => (this.source = `a canvas with ${data.at(-1)}`),
        };
      }

      transferToImageBitmap() {
        return new ImageBitmap(this.source);
      }
    },
  };
  const before = ['navigator', ...Object.keys(own)].map((name) => [name, Object.getOwnPropertyDescriptor(globalThis, name)]);
  const put = (name, value) => Object.defineProperty(globalThis, name, { configurable: true, writable: true, value });
  try {
    for (const [name, value] of Object.entries(own)) put(name, value);
    return await f((userAgent) => put('navigator', userAgent === null ? undefined : { userAgent }), made);
  } finally {
    releaseSharedCard();
    for (const [name, one] of before) {
      if (one) Object.defineProperty(globalThis, name, one);
      else delete globalThis[name];
    }
  }
}

/** What the page gets of `count` pictures that FFmpeg makes: `onPicture` hears of each, as `what`. */
async function playedByFilters(count, onPicture, signal) {
  const pictures = Array.from({ length: count }, (_, number) => ({ number, matrix: 1, planes: [{ offset: 0, stride: 16 }, { offset: 256, stride: 8 }, { offset: 320, stride: 8 }] }));
  const job = { pull: () => pictures.shift() ?? false, step: () => STEP.DONE, hurry: () => 0, close() {} };
  await play({ openJob: () => job, heap: new Uint8Array(384) }, {
    inputs: [{ blob: null, stream: SHOWN, decoder: null, sound: null }], ofPart: () => 0, joined: false, stream: SHOWN, edit: complete({}, 2 * S),
    size: { width: 16, height: 16, fpsNum: 30, fpsDen: 1 }, hasSound: false, fromNumber: 0, playhead: { us: 0 }, signal, tell: ({ picture }) => picture && onPicture(picture),
  });
}

test('what FFmpeg makes plays as ImageBitmaps in Firefox, where WebGPU takes no VideoFrame, and elsewhere as VideoFrames', () => inBrowser({}, async (called) => {
  for (const userAgent of [...FIREFOXES, ...OTHERS, null]) {
    called(userAgent);
    const got = [];
    await playedByFilters(2, (picture) => got.push(picture.constructor.name));
    assert.deepEqual(got, Array(2).fill(FIREFOXES.includes(userAgent) ? 'ImageBitmap' : 'VideoFrame'), userAgent);
  }
}));

test('after a stop no more pictures are made for a page that wants none', () => inBrowser({}, async (called) => {
  for (const userAgent of [MAC_FIREFOX, null]) {
    called(userAgent);
    const [stop, got] = [new AbortController(), []];
    await assert.rejects(playedByFilters(9, (picture) => {
      got.push(picture);
      if (got.length === 3) stop.abort(new Error('enough'));
    }, stop.signal), { message: 'enough' });
    assert.equal(got.length, 3);
  }
}));

test('a picture that is made as the stop comes is closed, and the page does not get it', () => inBrowser({}, async (called, made) => {
  called(MAC_FIREFOX);
  const [stop, got] = [new AbortController(), []];
  const make = createImageBitmap;
  globalThis.createImageBitmap = async (source) => {
    const picture = await make(source);
    if (made.size === 3) stop.abort(new Error('enough'));
    return picture;
  };
  await assert.rejects(playedByFilters(9, (picture) => got.push(picture), stop.signal), { message: 'enough' });
  assert.deepEqual([got.length, [...made]], [2, got]);
}));

test('only in Firefox on a Mac is a picture read back from the card, by a buffer and while the worker goes on', async () => {
  // What the card keeps until it is told not to, and the reads that it was asked for, each into the buffer that was bound then.
  const [kept, reads] = [new Set(), []];
  let [bound, isLost, error, fences] = [null, false, 'NO_ERROR', 'there'];
  const make = () => {
    const one = {};
    kept.add(one);
    return one;
  };
  const drop = (one) => kept.delete(one);
  const does = {
    createBuffer: make, deleteBuffer: drop, deleteSync: drop, isContextLost: () => isLost, getError: () => error,
    fenceSync: () => (fences === 'none' ? null : make()),
    getSyncParameter(fence) {
      if (fence === null) throw new TypeError('no fence');
      return fences === 'dumb' ? null : reads.every(({ isDone }) => isDone) ? 'SIGNALED' : 'UNSIGNALED';
    },
    bindBuffer: (_, buffer) => (bound = buffer),
    readPixels: (...args) => reads.push({ args, buffer: bound, isDone: false }),
    getBufferSubData: (_, from, data) => error === 'NO_ERROR' && data.fill(reads.findIndex(({ buffer }) => buffer === bound)),
  };
  await inBrowser(does, async (called, made) => {
    const edit = complete({}, S);
    const size = { width: 64, height: 36 };
    const open = (stream = SHOWN) => {
      const painter = new Painter(cardFor(stream));
      painter.load({ visibleRect: { width: 1280, height: 720 }, colorSpace: { matrix: 'bt709' }, format: null }, stream);
      kept.clear(); // what it has for good
      return { card: painter.card, paint: (as = size) => painter.paint(edit, edit.parts[0], as, 1) };
    };
    for (const userAgent of [...FIREFOXES.slice(1), ...OTHERS, null]) {
      called(userAgent);
      assert.equal(open().paint().source, 'the canvas of the card', userAgent);
    }
    called(MAC_FIREFOX);
    // The canvas for what is read back has not the colours of these.
    assert.equal(open({ ...SHOWN, primaries: 12 }).paint().source, 'the canvas of the card');
    assert.equal(reads.length, 0);
    made.clear();

    const { card, paint } = open();
    assert.equal(card.isBusy, false);
    const pictures = [paint(), paint(), paint()]; // each while the card still has the ones before to do
    assert.deepEqual(reads.map(({ args }) => args), Array(3).fill([0, 0, 64, 36, 'RGBA', 'UNSIGNED_BYTE', 0]));
    assert.equal(card.isBusy, true);
    await new Promise((resolve) => setTimeout(resolve, 20));
    assert.equal(made.size, 0, 'a picture that the card has not drawn yet');
    for (const read of reads) read.isDone = true;
    assert.deepEqual((await Promise.all(pictures)).map(({ source }) => source), ['a canvas with 0', 'a canvas with 1', 'a canvas with 2']);
    assert.deepEqual([card.isBusy, kept.size], [false, 0]);
    for (const { width, height } of [{ width: 64, height: 20 }, { width: 30, height: 20 }]) {
      const picture = paint({ width, height });
      reads.at(-1).isDone = true;
      await picture;
      assert.deepEqual([card.flat.canvas.width, card.flat.canvas.height, card.pixels.data.length], [width, height, width * height * 4]);
    }
    card.release();
    assert.deepEqual([card.flat, card.pixels], [null, null]);

    const [Numbers, { getContext, transferToImageBitmap }] = [ImageData, OffscreenCanvas.prototype];
    const fails = () => {
      throw new RangeError('no room');
    };
    // The next canvas for what is read back does as `does` says.
    const flat = (does) => (OffscreenCanvas.prototype.getContext = function (kind) {
      return does && { ...getContext.call(this, kind), ...does };
    });
    for (const [what, goesWrong, isBefore = false] of [
      ['no memory', () => (error = 'OUT_OF_MEMORY')],
      ['released', () => releaseSharedCard()],
      ['gone', () => (isLost = true)],
      ['no fence', () => (fences = 'none'), true],
      ['a fence that says nothing', () => (fences = 'dumb')],
      ['no canvas', () => flat(null)],
      ['no room for the numbers', () => (globalThis.ImageData = fails)],
      ['a canvas that takes none', () => flat({ putImageData: fails })],
      ['a canvas that has gone', () => flat({ isContextLost: () => true })],
      ['a canvas that gives none', () => (OffscreenCanvas.prototype.transferToImageBitmap = fails)],
    ]) {
      const { card, paint } = open();
      const isRight = async (picture) => {
        reads.at(-1).isDone = true;
        assert.equal((await picture).source, `a canvas with ${reads.length - 1}`, what);
      };
      await isRight(paint());
      made.clear();
      if (isBefore) goesWrong();
      const picture = paint({ width: 64, height: 20 });
      if (!isBefore) goesWrong();
      reads.at(-1).isDone = true;
      await assert.rejects(picture, { outside: 'draw' }, what); // so FFmpeg goes on in its place
      assert.deepEqual([card.isBusy, made.size, kept.size, card.flat, card.pixels], [false, 0, 0, null, null], what);
      [isLost, error, fences] = [false, 'NO_ERROR', 'there'];
      globalThis.ImageData = Numbers;
      Object.assign(OffscreenCanvas.prototype, { getContext, transferToImageBitmap });
      await isRight(open().paint()); // and once all is well the card is of use again
    }
  });
});

test('all pictures of a frame are asked of the card before one is waited for, and none stays open where one fails', async () => {
  const names = ['played', 'beside', 'above'];
  const run = async (failing, { how = { kind: 'dissolve' }, over = true } = {}) => {
    const [asked, open, said, hows] = [[], new Set(), [], []];
    let give;
    const all = new Promise((resolve) => (give = resolve));
    const picture = (name) => {
      open.add(name);
      return { name, close: () => open.delete(name) };
    };
    const paint = (name) => () => {
      asked.push(name);
      return all.then(() => {
        if (name === failing) throw new Error(name);
        return picture(name);
      });
    };
    const joined = (what) => (one, other, how) => {
      one.close();
      other.close();
      if (what === failing) throw new Error(what);
      hows.push(how);
      return picture(`${what} ${one.name} and ${other.name}`);
    };
    const [played, beside, above] = names.map(paint);
    const drawn = Sides.prototype.draw.call({
      pass() {}, take: () => ({ how, side: how && { paint: beside }, over: over ? { paint: above, how: { radius: 2 } } : null, light: 0.5 }), drawn: Sides.prototype.drawn,
      joiner: { join: joined('join'), cover: joined('cover') },
      goOn(number) {
        if (failing === 'next') throw new Error(failing); // the one after it cannot be had, or a stop came
        said.push(number);
      },
    }, 7, played);
    const askedAtOnce = [...asked];
    give();
    const { name } = await drawn.catch((error) => ({ name: error }));
    return { askedAtOnce, name: name.message ?? name, open: [...open], said, hows };
  };
  const whole = 'cover join played and beside and above';
  assert.deepEqual(await run(null), { askedAtOnce: names, name: whole, open: [whole], said: [7], hows: [{ kind: 'dissolve' }, { radius: 2, light: 0.5 }] });
  assert.deepEqual((await run(null, { how: null })).open, ['cover played and above']);
  assert.deepEqual((await run(null, { over: false })).open, ['join played and beside']);
  for (const failing of [...names, 'join', 'cover', 'next']) {
    const { hows, ...left } = await run(failing);
    assert.deepEqual(left, { askedAtOnce: names, name: failing, open: [], said: [] }, failing);
  }
});

test('Ffmpeg closes readers opened by both _pion_ffmpeg_reader_open and _pion_ffmpeg_web_reader_open_fast on OOM', () => {
  const closed = [];
  let oom = 0;
  const stubFs = {
    ErrnoError: class ErrnoError extends Error {
      constructor(errno) { super(String(errno)); this.errno = errno; }
    },
    mkdir() {},
    mount() {},
    createNode: () => ({ id: 1, mode: 0o40777 }),
    destroyNode() {},
  };
  const core = {
    FS: stubFs,
    _malloc: () => 0,
    _pion_ffmpeg_web_ran_out: () => {
      const was = oom;
      oom = 0;
      return was;
    },
    _pion_ffmpeg_reader_open: () => {
      oom = 1;
      return 11n;
    },
    _pion_ffmpeg_web_reader_open_fast: () => {
      oom = 1;
      return 22n;
    },
    _pion_ffmpeg_reader_close: (h) => {
      closed.push(h);
      return 0;
    },
  };
  new Ffmpeg(core);
  assert.equal(core._pion_ffmpeg_reader_open(0, 0, 0), BigInt(NO_MEMORY));
  assert.equal(core._pion_ffmpeg_web_reader_open_fast(0, 0, 0, 1), BigInt(NO_MEMORY));
  assert.deepEqual(closed, [11n, 22n]);
});

test('keepsPixels distinguishes unscaled exports from resampled exports', () => {
  const hd = { width: 1920, height: 1080, rotation: 0, sarNum: 1, sarDen: 1, fpsNum: 30, fpsDen: 1 };
  const hdSize = { width: 1920, height: 1080, fpsNum: 30, fpsDen: 1 };
  const sdSize = { width: 1280, height: 720, fpsNum: 30, fpsDen: 1 };
  const baseEdit = complete({ parts: [{ startUs: 0, endUs: 1e6 }] }, 1e6);
  assert.equal(keepsPixels(hd, baseEdit, baseEdit.parts[0], hdSize), true);
  assert.equal(keepsPixels(hd, baseEdit, baseEdit.parts[0], sdSize), false);

  const graded = complete({ parts: [{ startUs: 0, endUs: 1e6, brightness: 0.1, contrast: 1.2 }] }, 1e6);
  assert.equal(keepsPixels(hd, graded, graded.parts[0], hdSize), true);

  const turned90 = complete({ rotate: 1, parts: [{ startUs: 0, endUs: 1e6 }] }, 1e6);
  assert.equal(keepsPixels(hd, turned90, turned90.parts[0], { width: 1080, height: 1920, fpsNum: 30, fpsDen: 1 }), true);

  const tilted = complete({ parts: [{ startUs: 0, endUs: 1e6, tilt: 5 }] }, 1e6);
  assert.equal(keepsPixels(hd, tilted, tilted.parts[0], hdSize), false);

  const zoomed = complete({ parts: [{ startUs: 0, endUs: 1e6 }], zooms: [{ fromUs: 0, untilUs: 1e6, x: 0.1, y: 0.1, width: 0.5 }] }, 1e6);
  assert.equal(keepsPixels(hd, zoomed, zoomed.parts[0], hdSize), true);
  assert.equal(keepsPixels(hd, zoomed, zoomed.parts[0], sdSize), false);

  const blurred = complete({ canvas: { width: 1080, height: 1920, fps: 30 }, parts: [{ file: 1, startUs: 0, endUs: 1e6, fit: 'blur' }] }, { 1: 1e6 });
  assert.equal(keepsPixels(hd, blurred, blurred.parts[0], { width: 1080, height: 1920, fpsNum: 30, fpsDen: 1 }), false);

  const blurOnly = complete({ canvas: { width: 360, height: 640, fps: 10 }, parts: [{ file: 1, startUs: 0, endUs: 1e6, fit: 'blur', zoom: 4, center: { x: 0.5, y: 0 } }] }, { 1: 1e6 });
  assert.equal(keepsPixels(hd, blurOnly, blurOnly.parts[0], { width: 360, height: 640, fpsNum: 10, fpsDen: 1 }), false);

  const blackOnly = complete({ canvas: { width: 360, height: 640, fps: 10 }, parts: [{ file: 1, startUs: 0, endUs: 1e6, fit: 'whole', zoom: 4, center: { x: 0.5, y: 0 } }] }, { 1: 1e6 });
  assert.equal(keepsPixels(hd, blackOnly, blackOnly.parts[0], { width: 360, height: 640, fpsNum: 10, fpsDen: 1 }), true);
});
