// An edit, and what it means: the FFmpeg filters that make it, the size and length of the result.

import { cellsOf, completeCovers, holds, paintOf } from './cover.js';
import { boxAround, completeMotion, isMoving, poseAt, restOf, sizeAtLeast, sizeAtMost, wholeBox } from './motion.js';
import { completeZooms, isNearer, meet, pieceOf, viewAt } from './zoom.js';

export { viewAt };
export { coverContains, coverGrid, coverRect, coverStrength } from './cover.js';

/** The view for which all of a frame is seen. */
const ALL_SEEN = { x: 0, y: 0, width: 1 };

/**
 * What an edit may hold, with the values that change nothing. An edit is plain data: it survives JSON.
 * `parts` are the pieces of the file to keep, in the order to play them, each with a speed of its own,
 * whose sound keeps its pitch unless `keepPitch` is false; null is the whole file. Times are microseconds.
 * A part may hold any of PART_SETTINGS too, which there stand in for those of the edit, and a `fadeInUs` and
 * `fadeOutUs` of its own, in the time of the edited video, which come on top of those of the edit. Its `fit` says how a
 * picture of another shape than the result gets into it: `fill` cuts off what is beyond, `whole` shows all of it between
 * black bars, which count as part of the picture for `zoom`, `center` and `tilt`, and `blur` is `whole` with the same picture,
 * larger, out of focus and darker, in the place of the bars. Where files are joined, `file` is the number of the one that it is
 * from. `enter` is how it takes over from the part before, null for a cut: `{ kind, lengthUs, from }`, one of ENTERS, 0.1 to 3 s,
 * and for `push` and `wipe` the side that it comes from, one of FROM. Neither part fades there by itself (`fadeOutUs`, `fadeInUs`).
 * `over` are pictures in the picture, one after the other: `{ file, startUs, endUs, speed, atUs, box, radius, opacity }`. From
 * `atUs` of the edited video on that piece of a file lies on `box` of the result, `{ x, y, width, height }` in shares of it, whose
 * shape it is cut to around its middle; `radius` of its corners is in shares of the shorter side of the box. It may hold any
 * of PART_SETTINGS too; one that it leaves out changes nothing, whatever the edit has. How it comes and goes say `enter` and
 * `leave`, `{ kind, durUs }`, and to which other box it moves meanwhile `move`, `{ x, y, width, height, easeUs, go, back }`: see motion.js.
 * `zooms` are where the frame is seen from nearer by, one after the other: `{ fromUs, untilUs, x, y, width, easeUs }`. From `fromUs`
 * until `untilUs` of the edited video only that piece of it is seen, as large as all of it, which begins at `x` and `y` and is
 * `width` wide, and `width` high, in shares of the frame, 0.25..1. It takes `easeUs` (0.6 s) to get there and as long to get back,
 * both within those times and each a third of them at most; where one zoom ends as the next begins, it goes straight from piece to
 * piece. `viewAt` says what is seen when. All that `over` holds stays where it is, as do images and captions.
 * `covers` are what nobody is to recognise: `{ file, startUs, endUs, x, y, width, height, shape, look, strength, colour }`. They belong
 * to a file, not to the edited video: from `startUs` until `endUs` of it that piece of its upright picture, in shares of that, is
 * covered wherever it is seen, before anything else is done to the picture: so what is seen of it in a zoom is covered too. A
 * picture that is on screen for any part of that time is covered for all of its own. Its `shape` is a `box` or `round`, the ellipse in it, its
 * `look` one of COVER_LOOKS: `blocks`, each the mean of what is there, `blur`, or `plain`, all of it `colour`. `strength` is 1, 2 or 3.
 * Where some lie on each other, the last one is on top. `coverRect` and the others there say which pixels are covered, and by which blocks.
 */
export const NO_CHANGE = {
  parts: null, // [{ startUs, endUs, speed, keepPitch, ... }]
  over: null, // [{ file, startUs, endUs, speed, atUs, box, radius, opacity, ... }]
  zooms: null, // [{ fromUs, untilUs, x, y, width, easeUs }]
  covers: null, // [{ file, startUs, endUs, x, y, width, height, shape, look, strength, colour }]
  canvas: null, // { width, height, fps } that the result has in the place of the file's, before `rotate` and `aspect`
  rotate: 0, // clockwise quarter turns
  flip: false, // left and right, after `rotate`
  aspect: null, // width / height of the result, 0.1..10; null is that of the turned picture
  zoom: 1, // 1..8, into the largest part of the picture that has this shape
  center: { x: 0.5, y: 0.5 }, // of what is shown, 0..1 in the turned and flipped picture; as near as it gets
  tilt: 0, // degrees clockwise, -45..45; zooms in as far as the corners need it
  volume: 1, // 0..12
  denoise: false, // speech denoising via RNNoise v0.1.1 Wasm before volume/loudness/ducking
  fadeInUs: 0,
  fadeOutUs: 0,
  look: 'none', // one of LOOKS, below the four that follow
  brightness: 0, // -1..1
  contrast: 1, // 0..2
  saturation: 1, // 0..2
  warmth: 0, // -1..1
};

/**
 * The looks. The light goes through `low + (high - low) * (x - curve * sin(2 pi x) / 2 pi)`: a `curve` above 0
 * is an S, more contrast. `warmth` counts as the one of an edit.
 */
export const LOOKS = {
  none: { low: 0, high: 1, curve: 0, saturation: 1, warmth: 0 },
  film: { low: 0.03, high: 0.97, curve: 0.3, saturation: 0.85, warmth: 0.15 },
  warm: { low: 0, high: 1, curve: 0.1, saturation: 1.1, warmth: 0.5 },
  cool: { low: 0, high: 1, curve: 0.1, saturation: 0.95, warmth: -0.5 },
  fade: { low: 0.12, high: 0.94, curve: -0.1, saturation: 0.65, warmth: 0.1 },
  mono: { low: 0, high: 1, curve: 0.2, saturation: 0, warmth: 0 },
};

export const PART_SETTINGS = ['look', 'brightness', 'contrast', 'saturation', 'warmth', 'volume', 'zoom', 'center', 'tilt'];
const PART_FIELDS = ['startUs', 'endUs', 'speed', 'keepPitch', 'file', 'fit', 'fadeInUs', 'fadeOutUs', 'enter', ...PART_SETTINGS];

const OVER_FIELDS = ['startUs', 'endUs', 'speed', 'file', 'atUs', 'box', 'radius', 'opacity', 'enter', 'leave', 'move', ...PART_SETTINGS];
const FITS = ['fill', 'whole', 'blur'];
export const ENTERS = ['dissolve', 'black', 'white', 'push', 'wipe'];
export const FROM = ['right', 'left', 'top', 'bottom'];
const ENTER_US = { min: 100_000, max: 3_000_000 };
const NO_TURN = { sarNum: 1, sarDen: 1, rotation: 0 };

export const SPEEDS = { min: 1 / 16, max: 16 };
export const MAX_PARTS = 10_000;

const RANGES = { zoom: [1, 8], tilt: [-45, 45], volume: [0, 12], fadeInUs: [0, Infinity], fadeOutUs: [0, Infinity], brightness: [-1, 1], contrast: [0, 2], saturation: [0, 2], warmth: [-1, 1] };

/** `enter` of part `index` with the side that it leaves out, or undefined where it cannot be. */
function completeEnter(enter, index) {
  if (enter === null) return null;
  if (typeof enter !== 'object' || index === 0) return undefined;
  const { kind, lengthUs, from = FROM[0], ...others } = enter;
  const isLong = Number.isFinite(lengthUs) && lengthUs >= ENTER_US.min && lengthUs <= ENTER_US.max;
  return ENTERS.includes(kind) && FROM.includes(from) && isLong && Object.keys(others).length === 0 ? { kind, lengthUs, from } : undefined;
}

/**
 * `edit` with everything it and its parts leave out, for a file of `durationUs`, or for joined ones, of which each number
 * has its own. Throws a RangeError that names what cannot be.
 */
export function complete(edit, durationUs) {
  const files = typeof durationUs === 'object' ? durationUs : null;
  const numbers = files && Object.keys(files).map(Number).sort((a, b) => a - b);
  const bad = (what) => {
    throw new RangeError(`edit.${what} is not possible`);
  };
  const isIn = (value, min, max) => Number.isFinite(value) && value >= min && value <= max;
  const out = { ...NO_CHANGE, ...edit };
  for (const key of Object.keys(out)) if (!(key in NO_CHANGE)) bad(key);
  if (!Number.isInteger(out.rotate)) bad('rotate');
  out.rotate = ((out.rotate % 4) + 4) % 4;
  if (typeof out.flip !== 'boolean') bad('flip');
  if (typeof out.denoise !== 'boolean') bad('denoise');
  if (out.aspect !== null && !isIn(out.aspect, 0.1, 10)) bad('aspect');
  if (out.canvas !== null) {
    const { width, height, fps } = out.canvas;
    if (!Number.isInteger(width) || !Number.isInteger(height) || width < 2 || height < 2 || !sizeOk(width, height) || !isIn(fps, 5, 120)) bad('canvas');
  }
  const check = (o, where) => {
    for (const [key, [min, max]] of Object.entries(RANGES)) if (!isIn(o[key], min, max)) bad(where + key);
    if (!isIn(o.center?.x, 0, 1) || !isIn(o.center.y, 0, 1)) bad(`${where}center`);
    if (!Object.hasOwn(LOOKS, o.look)) bad(`${where}look`);
  };
  check(out, '');
  out.parts ??= files ? numbers.map((file) => ({ file, startUs: 0, endUs: files[file] })) : [{ startUs: 0, endUs: durationUs }];
  if (!Array.isArray(out.parts) || out.parts.length === 0 || out.parts.length > MAX_PARTS) bad('parts');
  out.parts = out.parts.map((given, i) => {
    if (typeof given !== 'object' || given === null) bad(`parts[${i}]`);
    for (const key of Object.keys(given)) if (!PART_FIELDS.includes(key)) bad(`parts[${i}].${key}`);
    const { startUs, endUs, speed = 1, keepPitch = true, fadeInUs = 0, fadeOutUs = 0, fit = 'fill' } = given;
    const file = given.file ?? (numbers?.length === 1 ? numbers[0] : null);
    if (files ? !numbers.includes(file) : file !== null) bad(`parts[${i}].file`);
    if (!FITS.includes(fit)) bad(`parts[${i}].fit`);
    const lastUs = files ? files[file] : durationUs;
    const enter = completeEnter(given.enter ?? null, i);
    if (enter === undefined) bad(`parts[${i}].enter`);
    const part = { startUs: Math.round(startUs), endUs: Math.round(Math.min(endUs, lastUs)), speed, keepPitch, file, fit, fadeInUs, fadeOutUs, enter };
    for (const key of PART_SETTINGS) part[key] = given[key] ?? out[key];
    check(part, `parts[${i}].`);
    if (!isIn(startUs, 0, lastUs) || !isIn(endUs, 0, Infinity) || part.endUs <= part.startUs) bad(`parts[${i}]`);
    if (!isIn(speed, SPEEDS.min, SPEEDS.max)) bad(`parts[${i}].speed`);
    if (typeof keepPitch !== 'boolean') bad(`parts[${i}].keepPitch`);
    if (partLengthUs(part) < 1) bad(`parts[${i}]`);
    return part;
  });
  out.parts.forEach((part, i) => {
    if (part.enter) out.parts[i - 1].fadeOutUs = part.fadeInUs = 0;
  });
  if (out.over !== null) {
    if (!Array.isArray(out.over) || out.over.length > MAX_PARTS) bad('over');
    out.over = out.over.map((given, i) => {
      const where = `over[${i}]`;
      if (typeof given !== 'object' || given === null) bad(where);
      for (const key of Object.keys(given)) if (!OVER_FIELDS.includes(key)) bad(`${where}.${key}`);
      const { startUs, endUs, speed = 1, atUs, radius = 0, opacity = 1 } = given;
      const { x, y, width, height, ...others } = given.box ?? {};
      const file = given.file ?? (numbers?.length === 1 ? numbers[0] : null);
      if (files ? !numbers.includes(file) : file !== null) bad(`${where}.file`);
      const lastUs = files ? files[file] : durationUs;
      const over = { startUs: Math.round(startUs), endUs: Math.round(Math.min(endUs, lastUs)), speed, file, atUs: Math.round(atUs), box: { x, y, width, height }, radius, opacity };
      for (const key of PART_SETTINGS) over[key] = given[key] ?? NO_CHANGE[key];
      check({ ...over, fadeInUs: 0, fadeOutUs: 0 }, `${where}.`);
      if (!isIn(startUs, 0, lastUs) || !isIn(endUs, 0, Infinity) || over.endUs <= over.startUs) bad(where);
      if (!isIn(speed, SPEEDS.min, SPEEDS.max)) bad(`${where}.speed`);
      if (!isIn(atUs, 0, Number.MAX_SAFE_INTEGER)) bad(`${where}.atUs`);
      // What was reckoned may be off by the last digit.
      const isInside = (from, length) => isIn(from, 0, 1) && isIn(length, 0, 1) && length > 0 && from + length <= 1 + 1e-6;
      const isPlace = (place) => isInside(place.x, place.width) && isInside(place.y, place.height);
      if (!isPlace({ x, y, width, height }) || Object.keys(others).length > 0) bad(`${where}.box`);
      if (!isIn(radius, 0, 0.5)) bad(`${where}.radius`);
      if (!isIn(opacity, 0, 1)) bad(`${where}.opacity`);
      if (partLengthUs(over) < 1) bad(where);
      return { ...over, ...completeMotion(given, (what) => bad(`${where}.${what}`), isPlace) };
    }).sort((a, b) => a.atUs - b.atUs);
    out.over.forEach((over, i) => {
      if (i > 0 && over.atUs < out.over[i - 1].atUs + partLengthUs(out.over[i - 1])) bad('over');
    });
    if (out.over.length === 0) out.over = null;
  }
  out.zooms = completeZooms(out.zooms, bad);
  // They change nothing where all that begin before the video is over show the whole frame.
  const allUs = lengthUs(out);
  if (!out.zooms?.some((zoom) => isNearer(zoom) && zoom.fromUs < allUs)) out.zooms = null;
  const fileOf = (given) => {
    const file = given.file ?? (numbers?.length === 1 ? numbers[0] : null);
    return (files ? numbers.includes(file) : file === null) ? file : undefined;
  };
  out.covers = completeCovers(out.covers, { fileOf, lastUs: (file) => (files ? files[file] : durationUs) }, bad);
  return out;
}

const even = (n) => Math.max(2, Math.round(n / 2) * 2);

// The largest picture there may be, as in native/pion_ffmpeg.h.
const sizeOk = (a, b) => a > 0 && b > 0 && a <= 65535 && b <= 65535 && a * b <= 2 ** 28;

/**
 * The picture as it is shown, before any edit: turned upright, with square pixels. The side that is too short for
 * that gets longer; where the picture would be too large then, the other one gets shorter. The same numbers as
 * `upright` gives in the bridge (`shown_as`). At an angle that is no quarter it stays as it lies.
 */
export function uprightSize({ width: w, height: h, sarNum, sarDen, rotation }) {
  if (sarNum > 0 && sarDen > 0) {
    const [most, least] = [Math.max(sarNum, sarDen), Math.min(sarNum, sarDen)];
    const [side, other] = sarNum < sarDen ? [h, w] : [w, h];
    const [longer, shorter] = [Math.round((side * most) / least), Math.round((other * least) / most)];
    const [a, b] = sizeOk(longer, other) ? [longer, other] : sizeOk(side, shorter) ? [side, shorter] : [side, other];
    [w, h] = sarNum < sarDen ? [b, a] : [a, b];
  }
  return rotation % 180 === 90 ? { width: h, height: w } : { width: w, height: h };
}

/**
 * What the size and the frame rate of the result go by, as a stream has them: the canvas, or `stream` where the edit has
 * none. A rate such as 29.97 stands for that of television, 30000/1001.
 */
export function canvasOf(edit, stream) {
  if (edit.canvas === null) return stream;
  const { width, height, fps } = edit.canvas;
  return { width, height, ...fractionOf(fps), ...NO_TURN };
}

function fractionOf(fps) {
  const near = Math.round(fps);
  const isWhole = Math.abs(fps - near) < 1e-6;
  const isSlowed = !isWhole && Math.abs(fps - near / 1.001) < 0.005;
  const [fpsNum, fpsDen] = isWhole ? [near, 1] : isSlowed ? [near * 1000, 1001] : [Math.round(fps * 1000), 1000];
  return { fpsNum, fpsDen };
}

const turnedSize = (stream, edit) => {
  const { width, height } = uprightSize(stream);
  return edit.rotate % 2 === 0 ? { width, height } : { width: height, height: width };
};

/** The largest size of the edited picture. Zoom and tilt do not change it. */
export function editedSize(stream, edit) {
  const { width, height } = turnedSize(stream, edit);
  const aspect = edit.aspect ?? width / height;
  return { width: even(Math.min(width, height * aspect)), height: even(Math.min(height, width / aspect)) };
}

/**
 * What `blur` has in the place of the bars: the picture, large enough to cover all, blurred by a Gaussian of so much of the
 * longer side of that (its standard deviation) and with so much of its light.
 */
export const BEHIND = { blur: 0.04, light: 0.8, most: 4096 };
/**
 * It is blurred by nothing but making it small and large again, both by a cubic B-spline, which is close to a Gaussian: each
 * has a variance of 1/3 of a pixel of the small picture. The one before it, by whole pixels to so many times that, adds little.
 */
export const BEFORE_SMALL = 4;
const SPREAD = Math.sqrt(2 / 3 + 1 / 12 / BEFORE_SMALL ** 2);

/** What is done to a decoded picture of `stream`, of `picture.width` x `picture.height`, for `cover`: see `paintOf`. */
export const paintFor = (stream, cover, picture) => paintOf(cover, { upright: uprightSize(stream), quarters: turns[stream.rotation] ? stream.rotation / 90 : 0, spread: SPREAD }, picture);

/** The covers of the file that `part` is of. */
export const coversOf = ({ covers }, part) => covers?.filter(({ file }) => file === part.file) ?? [];

/**
 * The covers of the files that `parts` (see `jobParts`) are of, for a job that makes their pictures (`Job.hide`): numbers, one after
 * the other. `stream` is that of all, or tells that of a part.
 */
export function jobCovers(stream, edit, parts) {
  if (edit.covers === null) return [];
  const streamOf = typeof stream === 'function' ? stream : () => stream;
  return [...new Map(parts.map(({ input, of }) => [input, of]))].flatMap(([input, part]) =>
    coversOf(edit, part).flatMap((cover) => cellsOf(paintFor(streamOf(part), cover, streamOf(part)), cover, streamOf(part), input)));
}

/** Those that lie on a picture that `part` shows, on screen in its file at `times`, `{ fromUs, untilUs }`. */
export const coversAt = (edit, part, times) => (edit.covers === null ? [] : coversOf(edit, part).filter((cover) => holds(cover, times)));

/**
 * The piece of the turned picture that `part` shows, in its pixels: `width` and `height` of the tilted frame,
 * and the upright `box` around it. `all` is the picture, with black bars where the part shows it whole, in which it lies
 * at `left` and `top` and is as large as `picture`.
 */
function shownPiece(stream, edit, part) {
  const picture = turnedSize(stream, edit);
  const canvas = turnedSize(canvasOf(edit, stream), edit);
  const aspect = edit.aspect ?? canvas.width / canvas.height;
  const isWhole = part.fit !== 'fill';
  const all = isWhole ? { width: Math.max(picture.width, picture.height * aspect), height: Math.max(picture.height, picture.width / aspect) } : picture;
  const [left, top] = [(all.width - picture.width) / 2, (all.height - picture.height) / 2];
  const [cos, sin] = [Math.cos, Math.sin].map((f) => f((Math.abs(part.tilt) * Math.PI) / 180));
  let height = Math.min(all.width / (aspect * cos + sin), all.height / (aspect * sin + cos)) / part.zoom;
  if (part.tilt !== 0) height *= 0.995; // nothing from beyond the edge in the corners
  const width = height * aspect;
  const box = { width: Math.min(all.width, width * cos + height * sin), height: Math.min(all.height, width * sin + height * cos) };
  const start = (center, whole, piece) => Math.min(whole - piece, Math.max(0, center * whole - piece / 2));
  return { width, height, all, picture, left, top, box: { ...box, x: start(part.center.x, all.width, box.width), y: start(part.center.y, all.height, box.height) } };
}

/** Whether one part leaves its pictures unaltered but for what covers them (no speed, tilt, colour, bars, crop, canvas size change). */
export function partPicturesStay(stream, edit, part) {
  if (!stream || part.speed !== 1 || part.tilt !== 0 || colourFilter(part) !== null) return false;
  if (edit.canvas !== null) {
    const own = uprightSize(stream);
    if (edit.canvas.width !== own.width || edit.canvas.height !== own.height) return false;
  }
  const { picture, all, box } = shownPiece(stream, edit, part);
  if (all.width >= picture.width + 0.5 || all.height >= picture.height + 0.5) return false; // there are bars, or what is in their place
  return box.width >= all.width - 0.5 && box.height >= all.height - 0.5;
}

/**
 * Whether an edit leaves every picture as it is, and only takes parts of the file(s). What is on screen as a part starts may have
 * begun before that, and be covered for that reason: only the file says so (see `coveredSpans` in copy.js).
 */
export function picturesStay(stream, edit) {
  const streamOf = typeof stream === 'function' ? stream : () => stream;
  if (edit.rotate !== 0 || edit.flip || edit.zooms !== null || fading(edit) || layered(edit)) return false;
  return edit.parts.every((part) => partPicturesStay(streamOf(part), edit, part) && coversAt(edit, part, { fromUs: part.startUs, untilUs: part.endUs }).length === 0);
}

/** `edit` with what it shows turned clockwise by `quarters`, whatever else it does. */
export function turned(edit, quarters = 1) {
  const { rotate = 0, flip = false, center = NO_CHANGE.center } = edit;
  const moved = ({ x, y }) => {
    for (let i = ((quarters % 4) + 4) % 4; i > 0; i--) [x, y] = [1 - y, x];
    return { x, y };
  };
  return { ...edit, rotate: rotate + (flip ? -quarters : quarters), center: moved(center), ...inParts(edit, { center: moved }), ...inZooms(edit, moved) };
}

/** `edit` with what it shows flipped left to right. */
export function flipped(edit) {
  const { flip = false, tilt = 0, center = NO_CHANGE.center } = edit;
  const moved = ({ x, y }) => ({ x: 1 - x, y });
  const back = (degrees) => -degrees || 0;
  return { ...edit, flip: !flip, tilt: back(tilt), center: moved(center), ...inParts(edit, { center: moved, tilt: back }), ...inZooms(edit, moved) };
}

/** The parts of `edit` with the settings they have of their own changed; nothing where it has no parts. */
function inParts({ parts }, changes) {
  if (!parts) return {};
  return {
    parts: parts.map((part) => {
      const own = Object.entries(changes).filter(([key]) => (part[key] ?? null) !== null);
      return { ...part, ...Object.fromEntries(own.map(([key, change]) => [key, change(part[key])])) };
    }),
  };
}

/** The zooms of `edit` with what they show, whose middle is `moved`; nothing where it has none. */
function inZooms({ zooms }, moved) {
  if (!zooms) return {};
  return {
    zooms: zooms.map((zoom) => {
      const { x, y, width } = pieceOf(zoom);
      const middle = moved({ x: x + width / 2, y: y + width / 2 });
      return { ...zoom, x: middle.x - width / 2, y: middle.y - width / 2, width };
    }),
  };
}

/** `size` made no larger than `shortSide` (0: as it is), with even sides. */
export function fitShortSide({ width, height }, shortSide) {
  const scale = shortSide > 0 ? Math.min(1, shortSide / Math.min(width, height)) : 1;
  return { width: even(width * scale), height: even(height * scale) };
}

/** The frame rate of the result: the source's, unless it says nothing useful (phones, screen recordings). */
export function outputRate(stream) {
  const fps = stream.fpsDen > 0 ? stream.fpsNum / stream.fpsDen : 0;
  return fps >= 5 && fps <= 120 ? { fpsNum: stream.fpsNum, fpsDen: stream.fpsDen } : { fpsNum: 30, fpsDen: 1 };
}

const MOST_TICKS = 65535; // that MPEG-4 Part 2 can divide a second into

/**
 * The rate of `size` as FFmpeg's own encoder can write it, or the nearest that it can: the average of a film from a phone, whose pictures
 * come at uneven times, may well be 3712500/148211. Nothing drifts by that where all that goes by a rate goes by this one, since the
 * frames are filled by time.
 */
export function mpeg4Rate({ fpsNum, fpsDen }) {
  const fps = fpsNum / fpsDen;
  let best = { fpsNum, fpsDen, off: fpsNum <= MOST_TICKS ? 0 : Infinity };
  for (let den = 1; best.off > 0 && Math.round(fps * den) <= MOST_TICKS; den++) {
    const num = Math.round(fps * den);
    const off = Math.abs(num / den - fps);
    if (off < best.off) best = { fpsNum: num, fpsDen: den, off };
  }
  return { fpsNum: best.fpsNum, fpsDen: best.fpsDen };
}

/** The number of the frame that is on screen at `us`, and when a frame begins. */
export const frameNumberAt = ({ fpsNum, fpsDen }, us) => Math.floor((Math.max(0, us) * fpsNum) / (1e6 * fpsDen) + 1e-3);
export const frameStartUs = ({ fpsNum, fpsDen }, number) => Math.round((number * 1e6 * fpsDen) / fpsNum);

/** `size` made to fit into a box, never larger than it is. */
export function fitInside({ width, height }, maxWidth = Infinity, maxHeight = Infinity) {
  const scale = Math.min(1, maxWidth / width, maxHeight / height);
  return { width: even(width * scale), height: even(height * scale) };
}

/** Of a GIF: its longer side, and its pictures a second, of which browsers show no more than 50. */
const GIF_SIDE = { usual: 480, min: 16, max: 1080 };
const GIF_FPS = { usual: 12, min: 1, max: 50 };

/** The size and the frame rate of a GIF of `edit`, never larger than the edited picture of `stream`. */
export function gifSize(stream, edit, { longSide = GIF_SIDE.usual, fps = GIF_FPS.usual } = {}) {
  const check = (name, value, { min, max }) => {
    if (!(typeof value === 'number' && value >= min && value <= max)) throw new RangeError(`${name} is not possible: ${value}`);
  };
  check('longSide', longSide, GIF_SIDE);
  check('fps', fps, GIF_FPS);
  return { ...fitInside(editedSize(stream, edit), longSide, longSide), ...fractionOf(fps) };
}

// As the job counts it: whole microseconds, speeds in millionths.
const partLengthUs = ({ startUs, endUs, speed }) => Math.round(((endUs - startUs) * 1e6) / Math.round(speed * 1e6));
export const lengthUs = (edit) => edit.parts.reduce((sum, part) => sum + partLengthUs(part), 0);

/** `f(part, fromUs, untilUs)` for each part of `edit`, with its times in the edited video. */
function eachPart(edit, f) {
  let at = 0;
  return edit.parts.map((part) => f(part, at, (at += partLengthUs(part))));
}

// Where a file has twice as many pictures as the result, every other one begins right in the middle between two frames, but
// for what its time was rounded by: up to half a millisecond in Matroska. All of them are taken for later than they are by
// more than that, so that they go the same way, and the same number of pictures is left out each time.
export const LATER_US = 600;

/** The frames before `us` in the edited video, of which a picture there is the next one: the `fps` filter rounds. */
export const framesUntil = ({ fpsNum, fpsDen }, us) => Math.round(((us + LATER_US) * fpsNum) / (1e6 * fpsDen));

/**
 * `size` with a rate at which `edit` has a picture at all: a video too short for one gets one of a rate at which its begin,
 * `LATER_US` late, is still frame 0 and its end is frame 1, however short it is.
 */
export function withPicture(size, edit) {
  const us = lengthUs(edit);
  return framesUntil(size, us) > 0 ? size : { ...size, fpsNum: 1e6, fpsDen: us + 2 * LATER_US };
}

/** The frames of a result with the rate of `size` that begin at one time or later and before another one, `{ first, end }`. */
export function framesOn(size, { fromUs, untilUs }) {
  const firstFrom = (us) => {
    let number = Math.max(0, framesUntil(size, us));
    while (number > 0 && frameStartUs(size, number - 1) >= us) number--;
    while (frameStartUs(size, number) < us) number++;
    return number;
  };
  return { first: firstFrom(fromUs), end: firstFrom(untilUs) };
}

/** When `item` (see `poseAt`) is asked where it is in frame `number`: as that begins, or the first or last moment that it is there. */
const askedAt = (item, size, number) => Math.max(item.fromUs, Math.min(item.untilUs - 1, frameStartUs(size, number)));

/**
 * The frames from `first` to `end` as what has a motion takes them, `[{ first, end, us }]`: each by itself while `item` comes, goes
 * or is on its way, and all those at once in which it rests. `us`: when it is asked where it is then.
 */
function posesIn(item, size, first, end) {
  const rest = framesOn(size, restOf(item));
  const out = [];
  for (let number = first; number < end; number = out.at(-1).end) {
    const isResting = number >= rest.first && number < rest.end;
    out.push({ first: number, end: isResting ? Math.min(end, rest.end) : number + 1, us: askedAt(item, size, number) });
  }
  return out;
}

/** Each zoom of `edit` in frames of a result with the rate of `size`, `{ first, end }`: those that a part with its times would have. */
function zoomFrames(edit, size) {
  const { zooms } = edit;
  // When the entire edit rounds to zero frames, its one picture shows the zoom at time zero.
  const at = framesUntil(size, lengthUs(edit)) === 0 ? (us) => Number(us > 0) : (us) => framesUntil(size, us);
  return zooms.map((zoom, i) => ({ first: at(zoom.fromUs), end: at(meet(zoom, zooms[i + 1]) ? zooms[i + 1].fromUs : zoom.untilUs) }));
}

/**
 * `viewsOf(edit, size)(number)`: what is seen of frame `number` of the edited video, a piece as `viewAt` gives it, or null for all of
 * it. Of an edit that makes a picture in the picture on its way (see `wayOf`): where that lies in its own frame then, in pixels.
 */
export function viewsOf(edit, size) {
  const { zooms, way } = edit;
  if (way) return (number) => placedAt(way, askedAt(way.item, size, number)).place;
  if (zooms === null) return () => null;
  const frames = zoomFrames(edit, size);
  return (number) => {
    let [i, after] = [-1, frames.length]; // the last one that has begun
    while (after - i > 1) {
      const middle = (i + after) >> 1;
      if (frames[middle].first <= number) i = middle;
      else after = middle;
    }
    if (i < 0 || number >= frames[i].end) return null;
    const { fromUs, untilUs } = zooms[i];
    const view = viewAt(zooms.slice(Math.max(0, i - 1), i + 2), Math.max(fromUs, Math.min(untilUs - 1, frameStartUs(size, number))));
    return isNearer(view) ? view : null;
  };
}

/** Whether what is seen of two frames is the same piece, or all of both. */
export const isSameView = (a, b) => a === b || (a !== null && b !== null && a.x === b.x && a.y === b.y && a.width === b.width && a.height === b.height);

/**
 * The same as a job takes it, which counts its frames from `fromNumber` on: `{ first, end, x, y, width }` of each stretch of frames
 * of which only a piece is seen, and the same one. A zoom may go on for as long as it likes, the video ends where it ends.
 * Of a picture in the picture on its way, of `stream`, all that `laidOn` gives: the last frame goes on once more, or what comes in the
 * last half of it, and is rounded to the one behind it, would be made for nobody.
 */
export function jobViews(edit, size, fromNumber = 0, untilNumber = framesUntil(size, lengthUs(edit)) + 1, stream = null) {
  if (edit.way) {
    const poses = posesIn(edit.way.item, size, fromNumber, untilNumber);
    return poses.map(({ first, end, us }, i) => (
      { first: first - fromNumber, end: end - fromNumber + Number(i === poses.length - 1), ...laidOn(stream, edit, edit.parts[0], size, placedAt(edit.way, us).place) }));
  }
  if (edit.zooms === null) return [];
  const viewOf = viewsOf(edit, size);
  const out = [];
  for (const { first, end } of zoomFrames(edit, size)) {
    for (let number = Math.max(first, fromNumber); number < Math.min(end, untilNumber); number++) {
      const view = viewOf(number);
      if (view === null) continue;
      const last = out.at(-1);
      if (last?.end === number - fromNumber && isSameView(last, view)) last.end++;
      else out.push({ first: number - fromNumber, end: number - fromNumber + 1, ...view });
    }
  }
  return out;
}

/** How many frames something lasts, to the nearest; whole microseconds, so that a half is one however it was reckoned. */
const framesIn = ({ fpsNum, fpsDen }, us) => Math.round((Math.round(us) * fpsNum) / (1e6 * fpsDen));

/**
 * The frame of an export that is on screen `atUs`: its `number`, the `part` it is from and which moment of the
 * file, `us`, is on screen in it. It is the last picture that the `fps` filter rounds to that frame.
 */
export function shownAt(edit, size, atUs) {
  const last = Math.max(0, framesUntil(size, lengthUs(edit)) - 1);
  const number = Math.min(last, frameNumberAt(size, atUs));
  const parts = eachPart(edit, (part, fromUs) => ({ part, fromUs }));
  const { part, fromUs } = parts.findLast((p) => p.fromUs <= lastOf(size, number));
  return { number, part, us: shownIn(part, fromUs, size, number) };
}

/** The last moment of the edited video that is rounded to frame `number`. */
const lastOf = (size, number) => Math.ceil(((number + 0.5) * 1e6 * size.fpsDen) / size.fpsNum) - 1 - LATER_US;

export const REAL_RATE = 240; // and what is above that says nothing: FFmpeg makes 1000 of pictures that come at uneven times
export const CUT_NEAR_US = 1000; // a cut is meant for a picture that is this near, as in native/pion_ffmpeg_web.c

/**
 * Which pictures of its file a part shows, by when they begin there: the first is the last that has begun by `fromUs`, and none begins at
 * `untilUs` or later. Files round the times of their pictures, many to whole milliseconds, so one that was cut out may begin just before
 * the end of a part, and the first of a part just behind its start: a cut is meant for the picture that is near it, on both sides.
 * Where a part is too short for that, its middle counts, so that each has a picture.
 */
function picturesOf({ startUs, endUs, fromUs, untilUs }) {
  const nearUs = Math.min(CUT_NEAR_US, Math.floor((endUs - startUs) / 2));
  return { fromUs: fromUs ?? startUs + nearUs, untilUs: untilUs ?? endUs - nearUs };
}

const goesOn = (a, b) => a && b && a.file === b.file && a.endUs === b.startUs;

/** How near a cut the next or previous picture may take the place of the one cut through. */
export function cutWindow({ fpsNum, fpsDen }, lengthUs) {
  const fps = fpsDen > 0 ? fpsNum / fpsDen : 0;
  return Math.min(50_000, 5e5 / (fps >= 5 && fps <= REAL_RATE ? fps : 30), lengthUs / 2);
}

/**
 * Where a cut falls inside a picture, leave the smaller piece out if it is shorter than half a frame.
 * Use the picture's own times: a phone may take several within half a frame. Nothing was cut out at
 * the ends of the file or between two parts that go on in it. For a single frame only a cut near it matters.
 */
function atCuts(part, before, after, infoOf, nextTo, us) {
  const { streams, video, durationUs } = infoOf(part);
  if (video === null) return part;
  const { startUs, endUs } = part;
  const half = cutWindow(streams[video], endUs - startUs);
  const bounds = picturesOf(part);
  const close = (cut) => half > CUT_NEAR_US && (us === undefined || Math.abs(us - cut) <= half);
  if (startUs > 0 && !goesOn(before, part) && close(startUs)) {
    const near = nextTo(part, startUs, half);
    if (near?.before != null && near.after !== null) {
      const right = near.after - startUs;
      if (right < half && right < startUs - near.before) bounds.fromUs = Math.max(bounds.fromUs, near.after);
    }
  }
  if (endUs < durationUs && !goesOn(part, after) && close(endUs)) {
    const near = nextTo(part, endUs, half);
    if (near?.before != null && near.after !== null) {
      const left = endUs - near.before;
      if (left < half && left < near.after - endUs) bounds.untilUs = Math.min(bounds.untilUs, near.before);
    }
  }
  return { ...part, ...bounds };
}

/** Playback needs just the part it starts in. Look up others as the decoder or a transition gets to them. */
export function picturesAsNeeded(edit, infoOf, nextTo) {
  const index = new Map(edit.parts.map((part, i) => [part, i]));
  const known = new Map();
  return (part) => {
    if (!known.has(part)) {
      const i = index.get(part);
      // An overlay stands alone, even if it begins where a part ends.
      const before = i === undefined ? null : edit.parts[i - 1];
      const after = i === undefined ? null : edit.parts[i + 1];
      known.set(part, atCuts(part, before, after, infoOf, nextTo));
    }
    return known.get(part);
  };
}

/** Which pictures of each part a job may show. Ask for the cuts of each file together, so it opens only once. */
export async function withPictures(edit, infoOf, nextTo, rest) {
  const parts = edit.parts.slice();
  const over = edit.over && edit.over.slice();
  const byFile = new Map();
  for (const list of [parts, over ?? []]) {
    for (const [i, { file }] of list.entries()) {
      if (!byFile.has(file)) byFile.set(file, []);
      byFile.get(file).push([list, i]);
    }
  }
  for (const group of byFile.values()) {
    for (const [list, i] of group) {
      const beside = list === parts ? edit.parts : []; // a picture on top stands alone
      list[i] = atCuts(list[i], beside[i - 1], beside[i + 1], infoOf, nextTo);
      if (rest) await rest();
    }
  }
  return { ...edit, parts, over };
}

/** The same for just one picture, including one beside what is played or lying on it. */
export function atCut(edit, { part, us }, infoOf, nextTo) {
  const i = edit.parts.indexOf(part); // -1 for a picture lying on the others, which stands alone
  const { fromUs, untilUs } = atCuts(part, edit.parts[i - 1], i < 0 ? null : edit.parts[i + 1], infoOf, nextTo, us);
  return fromUs === undefined ? us : Math.min(untilUs - 1, Math.max(fromUs, us));
}

/** Which moment of its file `part`, which begins at `atUs`, shows in frame `number`: the last that is rounded to that once it has its speed. */
function shownIn(part, atUs, size, number) {
  const { fromUs, untilUs } = picturesOf(part);
  return Math.min(untilUs - 1, Math.max(fromUs, Math.ceil(part.startUs + (lastOf(size, number) - atUs + 0.5) * part.speed) - 1));
}

/** Whether a part of `edit` takes over from the one before by anything but a cut. */
export const entering = (edit) => edit.parts.some((part) => part.enter);

/**
 * The transitions of `edit` as they are, in frames of a result with the rate of `size`: `{ index, first, end, kind, from }` of
 * each, with the `index` of the part that comes and the numbers of its first frame and of the one behind it. The cut is right in
 * the middle. On neither side does one take more than half of its part, so that two never meet; where a part has only one
 * frame, there is none.
 */
export function entersOf(edit, size) {
  const parts = edit.parts ?? [];
  const cuts = [0];
  parts.reduce((atUs, part) => {
    const untilUs = atUs + partLengthUs({ ...part, speed: part.speed ?? 1 });
    cuts.push(framesUntil(size, untilUs));
    return untilUs;
  }, 0);
  return parts.flatMap(({ enter }, index) => {
    if (!enter || index === 0) return [];
    const [before, cut, after] = cuts.slice(index - 1);
    const half = Math.min(Math.max(1, framesIn(size, enter.lengthUs / 2)), Math.floor((cut - before) / 2), Math.floor((after - cut) / 2));
    return half < 1 ? [] : [{ index, first: cut - half, end: cut + half, kind: enter.kind, from: enter.from ?? FROM[0] }];
  });
}

/**
 * How frame `number` is put together, which lies in `enter` (of `entersOf`): of a picture of the part that goes and one of the
 * part that comes. `isLater`: the one that is played there is the latter. `share`, 0..256: how much there is of the one that
 * comes, or of the grey that all goes through, `colour`: 0 is black, and white is `light`, as light as the film is there. `edge`: how many columns or rows, always even, the one that comes has of the
 * frame by then, from its side on.
 */
export function joinOf({ first, end, kind, from }, number, { width, height }, light) {
  const [k, frames] = [number - first, end - first];
  const t = (k + 1) / (frames + 1);
  const isLater = 2 * k >= frames;
  const out = { kind, from, isLater, share: 0, edge: 0, colour: null };
  if (kind === 'dissolve') return { ...out, share: Math.round(t * 256) };
  // All of the colour is there in the two frames beside the cut, or it would flash through.
  if (kind === 'black' || kind === 'white') return { ...out, share: Math.round(((isLater ? frames - k : k + 1) / frames) * 512), colour: kind === 'white' ? light : 0 };
  const side = from === 'left' || from === 'right' ? width : height;
  return { ...out, edge: Math.round((t * t * (3 - 2 * t) * side) / 2) * 2 };
}

/**
 * What stays on screen in a transition beside the part that is played, `[{ first, end, part, us }]`: up to the cut the picture with which the
 * part that comes begins, and then the one with which the other has ended; `us` is the moment in the file. Never what the file has beyond
 * the end of a part: whoever cut that out may not want it to be seen. So it goes by what the part itself shows in its first or last
 * frame, not by what is there at the moment of the cut: times are rounded in files, and the last picture that was cut out
 * may still be there for a part of a millisecond.
 */
function staysOf(edit, size, { index, first, end, kind }) {
  if (kind === 'black' || kind === 'white') return [];
  const at = eachPart(edit, (part, fromUs) => ({ part, fromUs }));
  const cut = (first + end) / 2;
  const stays = (from, until, { part, fromUs }, number) => ({ first: from, end: until, part, at: (own) => shownIn(own, fromUs, size, number) });
  return [stays(first, cut, at[index], cut), stays(cut, end, at[index - 1], cut - 1)];
}

/** `edit` for the pictures that stay beside what is played: the fades of a part do not darken them. */
export const besideEdit = (edit) => ({ ...edit, parts: edit.parts.map((part) => ({ ...part, fadeInUs: 0, fadeOutUs: 0 })) });

/**
 * What the transitions need beside what is played there: `{ first, end, part }` of each stretch of frames from `fromNumber` on, with a part
 * that is as long and ends behind its first picture, which therefore stays.
 */
export function besideOf(edit, size, fromNumber = 0, pictures = null) {
  return entersOf(edit, size).flatMap((enter) => staysOf(edit, size, enter)).flatMap(({ first, end, part, at }) => {
    const begin = Math.max(first, fromNumber);
    if (begin >= end) return [];
    const held = (us) => ({ ...part, startUs: us, endUs: us + frameStartUs(size, end) - frameStartUs(size, begin), fromUs: us, untilUs: us + 1, speed: 1 });
    if (pictures) return [{ first: begin, end, part, resolve: () => held(at(pictures(part))) }];
    return [{ first: begin, end, part: held(at(part)) }];
  });
}

/**
 * Of a single frame, the same as `shownAt` gives of what is played: `{ enter, shown }`, where `shown` is null if it is a colour
 * that comes in, or null where frame `number` is in no transition.
 */
export function besideAt(edit, size, number) {
  const enter = entersOf(edit, size).find(({ first, end }) => number >= first && number < end);
  if (enter === undefined) return null;
  const one = staysOf(edit, size, enter).find(({ end }) => number < end);
  return { enter, shown: one === undefined ? null : { number, part: one.part, us: one.at(one.part) } };
}

/** The pixels of a result of `size` that `box` of a picture in the picture covers, `{ left, top, width, height }`, all even. */
export function overBox({ x, y, width, height }, size) {
  const span = (from, length, side) => {
    const all = side - (side % 2);
    const start = Math.min(all - 2, 2 * Math.round((from * all) / 2));
    return [start, Math.max(2, Math.min(all, 2 * Math.round(((from + length) * all) / 2)) - start)];
  };
  const [[left, w], [top, h]] = [span(x, width, size.width), span(y, height, size.height)];
  return { left, top, width: w, height: h };
}

/** A picture in the picture as `poseAt` takes it. */
const itemOf = (over) => ({ fromUs: over.atUs, untilUs: over.atUs + partLengthUs(over), enter: over.enter, leave: over.leave, move: over.move, opacity: over.opacity });

/**
 * How the pictures of `over` are made that comes, goes or moves in a result of `size`, else than by fading alone. Between two pixels
 * nothing can be made as large as its box, nor may a job change the size of what it gives. So its frames are all as large as `patch`,
 * a piece of the result around where it is that begins at an even column and row (see `placedAt`) and into which it fits at its
 * largest, wherever it lies between them. How it comes and goes makes no difference to that, or the halves of one that is cut in two
 * would not be made alike. `box` and `other` are its places while it rests.
 */
function wayOf(over, size) {
  const item = itemOf(over);
  const [box, other] = [overBox(over.box, size), over.move && overBox(over.move, size)];
  const most = sizeAtMost(box, other);
  const patch = (side) => Math.min(size[side] - (size[side] % 2), 2 * Math.ceil(most[side] / 2) + 2);
  return { item, box, other, within: { width: size.width, height: size.height }, patch: { width: patch('width'), height: patch('height') } };
}

/**
 * Where what goes such a way is at `us`: `left` and `top` of its patch in the result, `place`, `{ x, y, width, height }`, in which it
 * lies in there, and its `opacity`.
 */
function placedAt({ item, box, other, within, patch }, us) {
  const { x, y, width, height, opacity } = poseAt(item, us, box, other, within.height);
  const from = (at, side) => Math.max(0, Math.min(within[side] - (within[side] % 2) - patch[side], 2 * Math.floor(at / 2)));
  const [left, top] = [from(x, 'width'), from(y, 'height')];
  return { left, top, place: { x: x - left, y: y - top, width, height }, opacity };
}

/** What makes the pictures of `over` as large as their `box`, or on their `way`: an edit with that one part. */
const overEdit = (edit, over, box, way) => ({
  ...NO_CHANGE,
  canvas: edit.canvas && { ...edit.canvas, width: box.width, height: box.height }, // all colours are the same then
  aspect: edit.canvas ? null : box.width / box.height,
  parts: [{ ...over, keepPitch: true, fit: 'fill', fadeInUs: 0, fadeOutUs: 0, enter: null, leave: null, move: null }],
  covers: edit.covers, // they are the file's
  ...(way === null ? {} : { way }),
});

/** `overHow(over, size, way)(number)`: how the pictures of `over` lie on frame `number`, see `oversOf`. */
function overHow(over, size, way) {
  const round = ({ width, height }) => over.radius * Math.min(width, height);
  if (way === null) {
    const [item, box] = [itemOf(over), overBox(over.box, size)];
    return (number) => ({ box, radius: round(box), opacity: poseAt(item, askedAt(item, size, number), box, null, size.height).opacity });
  }
  return (number) => {
    const { left, top, place, opacity } = placedAt(way, askedAt(way.item, size, number));
    return { box: { left, top, ...way.patch }, place, radius: round(place), opacity };
  };
}

/**
 * The pictures in the picture, in frames of a result of `size` from `fromNumber` on: `{ first, end, over, part, edit, size, how }`
 * of each, with a part that is as long, and the edit and the size that make its pictures. `how(number)` they lie on a frame:
 * `{ box, radius, opacity }`, in pixels, and for one on its way `place`, the part of `box` that it has there (see `placedAt`).
 */
export function oversOf(edit, size, fromNumber = 0, pictures = null) {
  if (edit.over === null) return [];
  const last = framesUntil(size, lengthUs(edit));
  return edit.over.flatMap((over) => {
    // With just the one picture kept at EOF, show what is over it at time zero.
    if (last === 0 && over.atUs > 0) return [];
    const first = Math.max(fromNumber, framesUntil(size, over.atUs));
    const end = last === 0 ? 1 : Math.min(last, framesUntil(size, over.atUs + partLengthUs(over)));
    if (first >= end) return [];
    const way = isMoving(over) ? wayOf(over, size) : null;
    const box = way?.patch ?? overBox(over.box, size);
    const own = overEdit(edit, over, box, way);
    const [startUs, endUs] = [first, end].map((number) => Math.round(over.startUs + (frameStartUs(size, number) - over.atUs) * over.speed));
    // Rounded to frames, it may begin a little earlier or end later: there the first and the last picture stay.
    const placed = ({ fromUs, untilUs }) => ({
      ...own.parts[0], startUs, endUs: Math.max(startUs + 1, endUs), fromUs: Math.max(startUs, fromUs), untilUs: Math.min(untilUs, endUs),
    });
    const here = pictures ? { part: over, resolve: () => placed(picturesOf(pictures(over))) } : { part: placed(picturesOf(over)) };
    return [{ first, end, over, ...here, edit: own, size: { ...size, width: box.width, height: box.height }, how: overHow(over, size, way) }];
  });
}

/** Of a single frame, as `shownAt` gives of what is played: `{ edit, size, how, shown }`, or null where nothing lies on it. */
export function overAt(edit, size, number) {
  const stretch = oversOf(edit, size, number).find(({ first }) => first === number);
  if (stretch === undefined) return null;
  const { over, edit: own, size: ownSize, how } = stretch;
  return { edit: own, size: ownSize, how: how(number), shown: { number, part: own.parts[0], us: shownIn(over, over.atUs, size, number) } };
}

/** Whether any frame of `edit` may be made of more than one picture. */
export const layered = (edit) => entering(edit) || edit.over !== null;

const isPlainColour = (part) => part.look === 'none' && part.contrast === 1 && part.brightness === 0 && part.saturation === 1 && part.warmth === 0;

/** The filter of the look and the four colour numbers on top of it, or null where nothing changes. */
export function colourFilter(part) {
  if (isPlainColour(part)) return null;
  const { low, high, curve, saturation, warmth } = LOOKS[part.look];
  // The scale filter hands on 8-bit studio range: 16..235, colours around 128.
  const x = 'clip((val-16)/219\\,0\\,1)';
  const bent = curve === 0 ? x : `(${x}-${n(curve / (2 * Math.PI))}*sin(2*PI*${x}))`;
  const y = `((${n(low)}+${n(high - low)}*${bent}-0.5)*${n(part.contrast)}+${n(0.5 + part.brightness * 0.25)})*219+16`;
  const shift = (warmth + part.warmth) * 0.08 * 224;
  const much = saturation * part.saturation * part.contrast;
  const chroma = (by) => `clip((val-128)*${n(much)}+${n(128 + by)}\\,16\\,240)`;
  // The filter works its table out for 65536 values, whatever the depth, which takes longer than a picture does.
  const byte = (x) => `if(gt(val\\,255)\\,0\\,${x})`;
  return `lutyuv=y=${byte(`clip(${y}\\,16\\,235)`)}:u=${byte(chroma(-shift))}:v=${byte(chroma(shift))}`;
}

/** What `colourFilter` makes of each 8-bit value of Y, U and V (768 bytes), or null where nothing changes. */
export function colourTables(part) {
  if (isPlainColour(part)) return null;
  const { low, high, curve, saturation, warmth } = LOOKS[part.look];
  const r6 = (x) => Number(x.toFixed(6));
  const clip = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v);
  const [cLow, cSpan, cCurve] = [r6(low), r6(high - low), r6(curve / (2 * Math.PI))];
  const [cContrast, cBright] = [r6(part.contrast), r6(0.5 + part.brightness * 0.25)];
  const shift = (warmth + part.warmth) * 0.08 * 224;
  const [cMuch, cU, cV] = [r6(saturation * part.saturation * part.contrast), r6(128 - shift), r6(128 + shift)];
  const out = new Uint8Array(768);
  for (let val = 0; val < 256; val++) {
    const x = clip((val - 16) / 219, 0, 1);
    const bent = curve === 0 ? x : x - cCurve * Math.sin(2 * Math.PI * x);
    const y = ((cLow + cSpan * bent - 0.5) * cContrast + cBright) * 219 + 16;
    out[val] = clip(y, 16, 235) | 0;
    out[256 + val] = clip((val - 128) * cMuch + cU, 16, 240) | 0;
    out[512 + val] = clip((val - 128) * cMuch + cV, 16, 240) | 0;
  }
  return out;
}

const turns = { 90: 'transpose=clock', 180: 'hflip,vflip', 270: 'transpose=cclock' };
const n = (x) => String(Number(x.toFixed(6)));

/**
 * The filters that the pictures of one part go through, each by itself: those that shape it and that of its
 * colours. `scaler`: FFmpeg's name of the way to another size, the one thing in which what plays may differ from
 * an export. `viewFilters`, where the edit has zooms, are those for the frames of which only a piece is seen: a job tells them
 * for each frame which one. And so it does for all frames of a picture in the picture that is on its way.
 */
function partVideoFilters(stream, edit, part, size, scaler) {
  const colours = colourFilter(part);
  const isJoined = edit.canvas !== null;
  const all = (view) => [shapeFilters(stream, edit, part, size, scaler, view), ...(isJoined || colours === null ? [] : [colours])].join(',');
  const seen = edit.way ? { x: 0, y: 0, width: size.width, height: size.height } : edit.zooms && ALL_SEEN;
  return { videoFilters: all(edit.way ? seen : null), ...(seen === null ? {} : { viewFilters: all(seen) }), ...(isJoined && colours !== null ? { colourFilters: colours } : {}) };
}

// Joined pictures all become BT.709; the bridge changes them (see colour_video). FFmpeg's numbers of the primaries
// that are changed for that: those of BT.601's America (6) count as BT.709's, as in browsers.
export const OTHER_PRIMARIES = [5, 9, 11, 12];

/**
 * How the picture of `part` gets into a result of `width` x `height`: `x`, `y`, `w` and `h` of the turned `picture` are cut
 * out and made as large as `inner`, which lies at `left` and `top` in black of the size of `scale`; a tilted part is cut
 * out of that. `isBlack`: nothing but the bars is to be seen. `behind`: what is there in the place of black, or null.
 */
function layoutOf(stream, edit, part, { width, height }) {
  const piece = shownPiece(stream, edit, part);
  const { picture, box } = piece;
  // Without the bars: from where to where of the picture.
  const cut = (start, length, before, whole) => {
    const from = Math.min(whole, Math.max(0, start - before));
    return [from, Math.min(whole, Math.max(0, start + length - before)) - from];
  };
  const [x, w] = cut(box.x, box.width, piece.left, picture.width);
  const [y, h] = cut(box.y, box.height, piece.top, picture.height);
  const isBlack = w < 1 || h < 1;
  const isCut = !isBlack && (w < picture.width - 0.5 || h < picture.height - 0.5);
  const scale = part.tilt === 0 ? { width, height } : { width: even((box.width * width) / piece.width), height: even((box.height * height) / piece.height) };
  const hasBars = !isBlack && (w < box.width - 0.5 || h < box.height - 0.5);
  const behind = part.fit === 'blur' && (isBlack || hasBars) ? behindOf(piece) : null;
  if (!hasBars) return { picture, x, y, w, h, isBlack, isCut, scale, hasBars, inner: scale, left: 0, top: 0, behind };
  const inner = { width: Math.min(scale.width, even((w * scale.width) / box.width)), height: Math.min(scale.height, even((h * scale.height) / box.height)) };
  const at = (start, before, all, side, room) => Math.min(room, Math.round((Math.max(0, before - start) * side) / all / 2) * 2);
  return {
    picture, x, y, w, h, isBlack, isCut, scale, hasBars, inner, behind,
    left: at(box.x, piece.left, box.width, scale.width, scale.width - inner.width),
    top: at(box.y, piece.top, box.height, scale.height, scale.height - inner.height),
  };
}

/**
 * The picture that lies behind the one shown: `columns` and `rows` of the small one that it is made of, and what of it is
 * seen, `x`, `y`, `w` and `h` of the box and `across` and `down` of the tilted frame, in shares of its sides.
 */
function behindOf({ width, height, all, picture, box }) {
  const cover = Math.max(all.width / picture.width, all.height / picture.height);
  const [w, h] = [picture.width * cover, picture.height * cover];
  const small = (side) => Math.min(BEHIND.most, Math.max(2, Math.round((side * SPREAD) / (BEHIND.blur * Math.max(all.width, all.height)))));
  return {
    columns: small(w), rows: small(h),
    x: (box.x + (w - all.width) / 2) / w, y: (box.y + (h - all.height) / 2) / h, w: box.width / w, h: box.height / h,
    across: width / w, down: height / h, aspect: w / h,
  };
}

const optionsOf = (options) => Object.entries(options).map(([name, value]) => `${name}=${value}`).join(':');

/**
 * What the bridge's own filters are told of the piece of the frame that is seen, `view`: nothing where that is all of it. Of a
 * tilted part they make the box that `rotate` turns afterwards, for which they need to know the angle and the frame.
 */
const seenOptions = (view, part, size) => (view === null ? {} : {
  seenx: view.x, seeny: view.y, seen: view.width, ...(part.tilt === 0 ? {} : { angle: angleOf(part), framew: size.width, frameh: size.height }),
});

/**
 * The bridge's own filter (`pion_ffmpeg_web_behind.h`), which paints what lies behind over the bars around `x`, `y`, `w` and
 * `h` of the frame. `own`: out of the picture in there; else out of a second input.
 */
const behindFilter = ({ columns, rows, x, y, w, h, light = BEHIND.light }, front, own, seen) => `behind=${optionsOf({
  x: front.x, y: front.y, w: front.w, h: front.h, columns, rows, left: n(x), top: n(y), across: n(w), down: n(h), light, own: Number(own), ...seen,
})}`;

/** What is there where nothing but black lies behind: the smallest that there is, without any light. */
const BLACK = { columns: 2, rows: 2, x: 0, y: 0, w: 1, h: 1, light: 0 };

const angleOf = (part) => n((part.tilt * Math.PI) / 180);

/**
 * What of the turned `picture` is where in the frame of a picture in the picture that lies on `place` of it: `x` and `y`, the point
 * in the middle of the frame, and `each`, how many pixels go into one, around which all is tilted. It is cut to the shape
 * that it has there. What is beyond `place` nobody sees.
 */
function takenFrom(stream, edit, part, { width, height }, place) {
  const { picture, box, ...piece } = shownPiece(stream, { ...edit, aspect: place.width / place.height }, part);
  const each = piece.width / place.width;
  const [cos, sin] = [Math.cos, Math.sin].map((f) => f((part.tilt * Math.PI) / 180));
  const [across, down] = [each * (width / 2 - place.x) - piece.width / 2, each * (height / 2 - place.y) - piece.height / 2];
  return { picture, each, cos, sin, x: box.x + box.width / 2 + cos * across + sin * down, y: box.y + box.height / 2 + cos * down - sin * across };
}

/** The frame that is made of it before it is tilted: the part of that which `rotate` keeps is as large as `size`. */
const beforeTilt = (part, { width, height }) => {
  if (part.tilt === 0) return { width, height };
  const [cos, sin] = [Math.cos, Math.sin].map((f) => Math.abs(f((part.tilt * Math.PI) / 180)));
  return { width: 2 * Math.ceil((width * cos + height * sin) / 2) + 2, height: 2 * Math.ceil((width * sin + height * cos) / 2) + 2 };
};

/**
 * The same for the bridge's own filter `view`: which piece of the turned picture all of the frame shows, `{ x, y, width, height }` in
 * shares of it, which may reach beyond it, and `on`, the pixels of the frame that are needed.
 */
function laidOn(stream, edit, part, size, place) {
  const { picture, each, x, y } = takenFrom(stream, edit, part, size, place);
  const { width, height } = beforeTilt(part, size);
  return {
    x: (x - (each * width) / 2) / picture.width, y: (y - (each * height) / 2) / picture.height, width: (each * width) / picture.width, height: (each * height) / picture.height,
    on: part.tilt === 0 ? place : { x: 0, y: 0, width, height },
  };
}

/** What makes the frames of a picture in the picture that is on its way, in the places of FFmpeg's `crop` and `scale`. */
function wayFilter(stream, edit, part, size, scaler, place) {
  const least = sizeAtLeast(edit.way.item, edit.way.box, edit.way.other);
  const { picture, each } = takenFrom(stream, edit, part, size, { x: 0, y: 0, ...least });
  const { on, ...piece } = laidOn(stream, edit, part, size, place);
  // The memory of the filter goes by how small the whole picture ever is.
  const [across, down] = [picture.width, picture.height].map((side) => Math.max(2, 2 * Math.floor(side / each / 2)));
  return `view=${optionsOf({
    w: beforeTilt(part, size).width, h: beforeTilt(part, size).height, across, down, tent: Number(scaler === 'bilinear'),
    fromx: piece.x, fromy: piece.y, fromw: piece.width, fromh: piece.height, onx: on.x, ony: on.y, onw: on.width, onh: on.height,
  })}`;
}

/**
 * What makes a part's pictures as large as the result and shows the right piece of them, as 8-bit yuv420p. `view`: the piece of
 * that frame which alone is seen, as large as all of it, or where a picture in the picture is on its way (see `viewsOf`). Both are
 * made of the picture of the file, by the bridge's own filter `view` (`pion_ffmpeg_web_view.h`): FFmpeg's cut and place by whole
 * pixels, on which nothing moves evenly.
 */
export function shapeFilters(stream, edit, part, size, scaler = 'bicubic', view = null) {
  const turn = [];
  if (turns[stream.rotation]) turn.push(turns[stream.rotation]);
  if (turns[edit.rotate * 90]) turn.push(turns[edit.rotate * 90]);
  if (edit.flip) turn.push('hflip');
  const joined = edit.canvas !== null;
  const toSdr = stream.hdr ? `scale=out_primaries=bt709:out_transfer=bt709${joined ? ':out_color_matrix=bt709' : ''}` : null;
  const tilt = part.tilt === 0 ? [] : [`rotate=a=${angleOf(part)}:ow=${size.width}:oh=${size.height}`];
  if (edit.way) return [...turn, wayFilter(stream, edit, part, size, scaler, view), 'scale=out_range=tv', ...(toSdr === null ? [] : [toSdr]), 'setsar=1', 'format=yuv420p', ...tilt].join(',');
  const { picture, x, y, w, h, isBlack, isCut, scale, hasBars, inner, left, top, behind } = layoutOf(stream, edit, part, size);
  const seen = seenOptions(view, part, size);
  const isNear = view !== null && !isBlack;
  // Half a pixel of HDR on black is not half as light once it is SDR. So the picture goes on beyond its edges until then.
  const beyond = isNear && hasBars && toSdr !== null ? { beyond: 1 } : {};
  const f = [];
  if (isCut) {
    // In fractions, since the pixels of the file need not be square.
    f.push(`crop=w=iw*${n(w / picture.width)}:h=ih*${n(h / picture.height)}:x=iw*${n(x / picture.width)}:y=ih*${n(y / picture.height)}`);
  }
  if (isNear) {
    f.push(`view=${optionsOf({ w: scale.width, h: scale.height, left, top, across: inner.width, down: inner.height, tent: Number(scaler === 'bilinear'), ...beyond, ...seen })}`);
    f.push('scale=out_range=tv');
  } else {
    f.push(`scale=${inner.width}:${inner.height}:flags=${scaler}:out_range=tv`);
  }
  // By itself, since it takes less time once it is smaller.
  if (toSdr !== null) f.push(toSdr);
  f.push('setsar=1', 'format=yuv420p');
  if (isBlack) f.push('lutyuv=y=16:u=128:v=128');
  if (hasBars && !isNear) f.push(`pad=${scale.width}:${scale.height}:${left}:${top}:black`);
  const front = isBlack ? { x: 0, y: 0, w: 0, h: 0 } : { x: left, y: top, w: inner.width, h: inner.height };
  if (behind === null) return [...turn, ...f, ...(beyond.beyond ? [behindFilter(BLACK, front, true, { ...beyond, ...seen })] : []), ...tilt].join(',');
  if (!isCut && !isBlack && view === null) return [...turn, ...f, behindFilter(behind, front, true, seen), ...tilt].join(',');
  // Of all of the picture, where not all of it is shown.
  const sides = [[behind.columns, picture.width], [behind.rows, picture.height]].map(([small, side]) => Math.min(small * BEFORE_SMALL, Math.ceil(side)));
  const all = [`scale=${sides[0]}:${sides[1]}:flags=area:out_range=tv`, ...(toSdr === null ? [] : [toSdr]), 'format=yuv420p'];
  return `${[...turn, 'split[part][all]'].join(',')};[part]${f.join(',')}[frame];[all]${all.join(',')}[picture];[frame][picture]${[behindFilter(behind, front, false, { ...beyond, ...seen }), ...tilt].join(',')}`;
}

const quartersOf = (stream, edit) => ((turns[stream.rotation] ? stream.rotation / 90 : 0) + edit.rotate) % 4;

/**
 * Target `{ width, height }` for reading a format-less hardware surface (e.g. 10-bit HLG/PQ) directly at scaled
 * resolution before FFmpeg filters, or `null` when full source resolution must be preserved (covers, zooms,
 * PiP motion, tilt, crop, or when the target is not strictly smaller than the source).
 */
export function surfaceReadSize(stream, edit, part, size) {
  if (!stream || !edit || !part || !size) return null;
  if (edit.way || edit.zooms !== null || part.tilt !== 0 || coversOf(edit, part).length > 0) return null;
  const { isBlack, isCut, inner } = layoutOf(stream, edit, part, size);
  if (isBlack || isCut) return null;
  const quarters = quartersOf(stream, edit);
  const [width, height] = quarters % 2 === 0 ? [inner.width, inner.height] : [inner.height, inner.width];
  if (!(width > 0 && height > 0 && width <= stream.width && height <= stream.height && (width < stream.width || height < stream.height))) return null;
  return { width, height };
}

/**
 * Whether `part` passes decoded pixels straight through without scaling, tilting, or blurred bars
 * (at most cropping or rotating by 90-degree turns), so FFmpeg filters preserve 4:2:0 chroma without resampling.
 * `zooms` do not change this: frames before and after a zoom remain at source pixel dimensions.
 */
export function keepsPixels(stream, edit, part, size) {
  if (edit.way || part.tilt !== 0) return false;
  const { picture, w, h, isBlack, inner, behind } = layoutOf(stream, edit, part, size);
  if (isBlack) return true;
  if (behind !== null) return false;
  const [width, height] = quartersOf(stream, edit) % 2 === 0 ? [stream.width, stream.height] : [stream.height, stream.width];
  return Math.abs((w * width) / picture.width - inner.width) < 1 && Math.abs((h * height) / picture.height - inner.height) < 1;
}

/** What says where in the turned and flipped picture a point is, changed so that it says where in the decoded one. */
function unturned([ax, bx, cx, ay, by, cy], edit, quarters) {
  if (edit.flip) [ax, bx, cx] = [-ax, -bx, 1 - cx];
  for (let i = 0; i < quarters; i++) [ax, bx, cx, ay, by, cy] = [ay, by, cy, -ax, -bx, 1 - cx];
  return { ax, bx, cx, ay, by, cy };
}

/** From where to where of the decoded picture `[left, top, right, bottom]` of the turned and flipped one is. */
function unturnedPiece([left, top, right, bottom], edit, quarters) {
  if (edit.flip) [left, right] = [1 - right, 1 - left];
  for (let i = 0; i < quarters; i++) [left, top, right, bottom] = [top, 1 - right, bottom, 1 - left];
  return [left, top, right, bottom];
}

/** What says where the points of a frame are, for the one that has only its piece `view`, or all of it where that is null. */
function seenIn(place, view) {
  if (view === null) return place;
  const { ax, bx, cx, ay, by, cy } = place;
  const { x, y, width } = view;
  return { ax: ax * width, bx: bx * width, cx: cx + ax * x + bx * y, ay: ay * width, by: by * width, cy: cy + ay * x + by * y };
}

/**
 * The same as numbers, for a picture that is drawn on the graphics card: where in the decoded picture of `width` x
 * `height` each point of the result is. `at(x, y)`, both 0..1 from the top left, are `[ax * x + bx * y + cx,
 * ay * x + by * y + cy]`, 0..1 as well, and black beyond `piece`, its left, top, right and bottom. It cuts at the whole
 * pixels at which the `crop` filter does, but for a picture in the picture that is on its way.
 */
export function placeOf(stream, edit, part, size, { width, height }, view = null) {
  const quarters = quartersOf(stream, edit);
  if (edit.way) {
    const { picture, each, cos, sin, x, y } = takenFrom(stream, edit, part, size, view);
    const [ax, bx, ay, by] = [[cos, size.width, picture.width], [sin, size.height, picture.width], [-sin, size.width, picture.height], [cos, size.height, picture.height]].map(([much, side, of]) => (much * side * each) / of);
    return { ...unturned([ax, bx, x / picture.width - (ax + bx) / 2, ay, by, y / picture.height - (ay + by) / 2], edit, quarters), piece: [0, 0, 1, 1] };
  }
  const [w, h] = quarters % 2 === 0 ? [width, height] : [height, width]; // as it is turned
  const shown = layoutOf(stream, edit, part, size);
  if (shown.isBlack) return { ax: 0, bx: 0, cx: -1, ay: 0, by: 0, cy: -1, piece: [0, 0, 1, 1] };
  let [cw, ch, x, y] = [w, h, 0, 0];
  if (shown.isCut) {
    const { picture } = shown;
    const whole = (part, of) => Math.round(Number(n(part / of[0])) * of[1]) & ~1;
    [cw, ch] = [whole(shown.w, [picture.width, w]), whole(shown.h, [picture.height, h])];
    x = Math.min(w - cw, whole(shown.x, [picture.width, w]));
    y = Math.min(h - ch, whole(shown.y, [picture.height, h]));
  }
  const tilt = (part.tilt * Math.PI) / 180;
  const [cos, sin] = [Math.cos(tilt), Math.sin(tilt)];
  const { scale, inner, left, top } = shown;
  const [ax, bx] = [(cos * size.width * cw) / inner.width / w, (sin * size.height * cw) / inner.width / w];
  const [ay, by] = [(-sin * size.width * ch) / inner.height / h, (cos * size.height * ch) / inner.height / h];
  // The middle of the one is that of the other.
  const cx = (x + ((scale.width / 2 - left) * cw) / inner.width) / w - (ax + bx) / 2;
  const cy = (y + ((scale.height / 2 - top) * ch) / inner.height) / h - (ay + by) / 2;
  return { ...seenIn(unturned([ax, bx, cx, ay, by, cy], edit, quarters), view), piece: unturnedPiece([x / w, y / h, (x + cw) / w, (y + ch) / h], edit, quarters) };
}

/**
 * For the card too, what lies behind the picture, or null where nothing does: `columns` and `rows` of the small picture it is
 * made of, which lies as the decoded one does, and `place`, where in that each point of the result is, as `placeOf` says it.
 */
export function placeBehind(stream, edit, part, size, view = null) {
  const { behind } = layoutOf(stream, edit, part, size);
  if (behind === null) return null;
  const { columns, rows, x, y, w, h, across, down, aspect } = behind;
  const tilt = (part.tilt * Math.PI) / 180;
  const [cos, sin] = [Math.cos(tilt), Math.sin(tilt)];
  const [ax, bx, ay, by] = [cos * across, (sin * down) / aspect, -sin * across * aspect, cos * down];
  const quarters = quartersOf(stream, edit);
  const place = seenIn(unturned([ax, bx, x + w / 2 - (ax + bx) / 2, ay, by, y + h / 2 - (ay + by) / 2], edit, quarters), view);
  return quarters % 2 === 0 ? { columns, rows, place } : { columns: rows, rows: columns, place };
}

/**
 * The cubic curve, as its two numbers, by which the pixels are weighed that go into one of a frame of which only `view` is seen.
 * As long as the picture is no larger than without the zoom, nor its pixels than those of the result, it is that of `bicubic`, 0
 * and 0.6, which leaves a light seam along each edge. That would be seen once it is some pixels wide: so by the time all is twice
 * as large, it has become Mitchell's, 1/3 and 1/3. `pixels`: how many of the picture go into one of the result without the zoom.
 */
export function cubicOf({ width }, pixels) {
  const much = Math.min(1, Math.max(0, -Math.log2(width * Math.max(1, pixels))));
  return [much / 3, 0.6 + much * (1 / 3 - 0.6)];
}

/**
 * The fades of the picture, of an edit or a part that lies between these times: `[{ into, first, frames }]`. A cut and its
 * fade are on the same frame, at either end, and one of less than half a frame is none.
 */
function pictureFades(size, { fadeInUs, fadeOutUs }, fromUs, untilUs) {
  const [into, out] = [fadeInUs, fadeOutUs].map((us) => framesIn(size, Math.min(us, untilUs - fromUs)));
  return [
    { into: true, first: framesUntil(size, fromUs), frames: into },
    { into: false, first: framesUntil(size, untilUs) - out, frames: out },
  ].filter(({ frames }) => frames > 0);
}

/** Whether anything fades in `edit`. */
export const fading = (edit) => [edit, ...edit.parts].some(({ fadeInUs, fadeOutUs }) => fadeInUs > 0 || fadeOutUs > 0);

/**
 * The filters of the joined parts, which make them frames of the edited video. `still`: of a single one, its
 * number; `fromNumber`: of a stretch that does not begin with the video, the number of its first frame.
 */
export function videoFilters(edit, size, { still = null, fromNumber = 0 } = {}) {
  const { fpsNum, fpsDen } = size;
  // Keep the last picture if even the end of the whole edit rounds to frame zero.
  const eof = still === null && framesUntil(size, lengthUs(edit)) === 0 ? ':eof_action=pass' : '';
  const f = [still === null ? `setpts=PTS+${LATER_US},fps=fps=${fpsNum}/${fpsDen}:start_time=0${eof}` : `setpts=PTS+${n(frameStartUs(size, still) / 1e6)}/TB`];
  if (fromNumber > 0) f.push(`setpts=PTS+${fromNumber}`);
  const seconds = (number) => n(((number - 0.5) * fpsDen) / fpsNum);
  // In whole frames, whatever the clock: that of an export goes in frames, that of a still is finer.
  const fadesOf = (what, fromUs, untilUs) => pictureFades(size, what, fromUs, untilUs)
    .map(({ into, first, frames }) => `fade=t=${into ? 'in' : 'out'}:st=${n((first * fpsDen) / fpsNum)}:d=${n((frames * fpsDen) / fpsNum)}`);
  eachPart(edit, (part, fromUs, untilUs) => {
    const [first, end] = [framesUntil(size, fromUs), framesUntil(size, untilUs)];
    if (first === end) return;
    const only = `:enable=gte(t\\,${seconds(first)})*lt(t\\,${seconds(end)})`;
    f.push(...fadesOf(part, fromUs, untilUs).map((fade) => fade + only));
  });
  f.push(...fadesOf(edit, 0, lengthUs(edit)));
  return f.join(',');
}

/**
 * How much light the fades leave in frame `number` of the edited video, 0..1: the product of the factors of the `fade`
 * filters in `videoFilters`, each as FFmpeg works it out, whole frames and 16 bits.
 */
export function fadedTo(edit, size, number) {
  if (!fading(edit)) return 1;
  const both = (what, fromUs, untilUs) => pictureFades(size, what, fromUs, untilUs).reduce((light, { into, first, frames }) => {
    const on = Math.min(65535, Math.max(0, Math.floor(((number - first) * 65535) / frames)));
    return (light * (into ? on : 65535 - on)) / 65535;
  }, 1);
  let light = both(edit, 0, lengthUs(edit));
  eachPart(edit, (part, fromUs, untilUs) => {
    if (number >= framesUntil(size, fromUs) && number < framesUntil(size, untilUs)) light *= both(part, fromUs, untilUs);
  });
  return light;
}

const ownVolumes = (edit) => edit.parts.some((part) => part.volume !== edit.volume);

/** The filters of the joined sound; parts with a volume of their own already have it. */
export function audioFilters(edit, fromUs = 0) {
  // Fills gaps with silence, so that the sound keeps in step with the picture.
  const f = ['aresample=async=1:first_pts=0'];
  if (fromUs > 0) f.push(`asetpts=PTS+${n(fromUs / 1e6)}/TB`);
  if (edit.volume !== 1 && !ownVolumes(edit)) f.push(`volume=${n(edit.volume)}`);
  f.push(...soundFades(edit, 0, lengthUs(edit) / 1e6));
  return f.join(',');
}

/** Whether some of the video's own sound is made louder than it is in the file, and so may be too loud. */
export const isRaised = (edit) => edit.parts.some((part) => part.volume > 1);

/** The most sounds that can lie under a video. */
export const MAX_SOUNDS = 100;

const SOUND = { startUs: 0, atUs: 0, volume: 1, fadeInUs: 0, fadeOutUs: 0, duck: false, denoise: false, speech: false };

/**
 * Number `i` of the sounds laid under the edited video, with everything that `sound` leaves out: `startUs` to `endUs` of a
 * file of `durationUs`, heard from `atUs` on in the edited video. Throws as `complete` does.
 */
export function completeSound(sound, i, durationUs) {
  const bad = (what) => {
    throw new RangeError(`edit.sounds[${i}]${what} is not possible`);
  };
  for (const key of Object.keys(sound)) if (key !== 'endUs' && !(key in SOUND)) bad(`.${key}`);
  const all = { ...SOUND, endUs: durationUs, ...sound };
  if (typeof all.duck !== 'boolean') bad('.duck');
  if (typeof all.denoise !== 'boolean') bad('.denoise');
  if (typeof all.speech !== 'boolean') bad('.speech');
  if (all.duck && all.speech) bad('.speech');
  for (const [key, value] of Object.entries(all)) if (key !== 'duck' && key !== 'denoise' && key !== 'speech' && (!Number.isFinite(value) || value < 0)) bad(`.${key}`);
  if (all.volume > RANGES.volume[1]) bad('.volume');
  for (const key of ['startUs', 'endUs', 'atUs']) all[key] = Math.round(all[key]);
  all.endUs = Math.min(all.endUs, Math.round(durationUs));
  if (all.endUs <= all.startUs) bad('');
  return all;
}

/** Where a sound ends in the edited video: with it at the latest. */
export const soundEndUs = ({ startUs, endUs, atUs }, edit) => Math.min(lengthUs(edit), atUs + endUs - startUs);

/** The filters of a sound that is laid under the video and heard from `fromUs` on. The fades of the video count for it too. */
export function soundFilters(sound, edit, fromUs) {
  const f = ['aresample=async=1:first_pts=0', `asetpts=PTS+${n(fromUs / 1e6)}/TB`];
  if (sound.volume !== 1) f.push(`volume=${n(sound.volume)}`);
  f.push(...soundFades(sound, sound.atUs / 1e6, soundEndUs(sound, edit) / 1e6), ...soundFades(edit, 0, lengthUs(edit) / 1e6));
  return f.join(',');
}

/** The most images that can lie on a video: hours of captions, each of which is one. */
export const MAX_OVERLAYS = 10_000;

/**
 * Number `i` of the images laid on the edited video, but for the image: where it lies, in shares of the picture (it may
 * reach beyond it), from when until when, and how it comes, goes and moves (`completeMotion`). Throws as `complete` does.
 */
export function completeOverlay({ enter, leave, move, ...overlay }, i) {
  const bad = (what) => {
    throw new RangeError(`edit.overlays[${i}]${what} is not possible`);
  };
  const all = { x: 0, y: 0, width: 1, height: 1, fromUs: 0, untilUs: Number.MAX_SAFE_INTEGER };
  for (const key of Object.keys(overlay)) if (!(key in all)) bad(`.${key}`);
  Object.assign(all, overlay);
  for (const [key, value] of Object.entries(all)) if (!Number.isFinite(value) || Math.abs(value) > (key.endsWith('Us') ? Number.MAX_SAFE_INTEGER : 100)) bad(`.${key}`);
  for (const key of ['fromUs', 'untilUs']) all[key] = Math.round(all[key]);
  if (all.width <= 0 || all.height <= 0 || all.fromUs < 0 || all.untilUs <= all.fromUs) bad('');
  return { ...all, ...completeMotion({ enter, leave, move }, (what) => bad(`.${what}`)) };
}

/** The pixels of a picture of `size` that an overlay covers while it rests. An image that has as many is laid on as it is. */
export const overlayBox = wholeBox;
const otherBox = ({ move = null }, size) => move && wholeBox(move, size);

/** Whether anything of an overlay is seen: it can lie beside the picture, or begin when the video is over. */
export function isSeen(overlay, edit, size) {
  const { left, top, width, height } = boxAround(overlay, overlayBox(overlay, size), otherBox(overlay, size), size.height);
  return overlay.fromUs < lengthUs(edit) && left < size.width && top < size.height && left + width > 0 && top + height > 0;
}

/** An image that moves is drawn with no more pixels than a phone lets a canvas have, and no longer side: beyond that it is made larger. */
const MOST_DRAWN = { pixels: 2 ** 24, side: 8192 };

/**
 * How the image of `overlay` is laid on the frames from `first` to `end` of a result of `size`: `{ width, height, image, poses }`.
 * It is to be drawn once, as large as `image`, `{ left, top, width, height }`, on a canvas of `width` x `height`, and `poses` has six
 * numbers for each place of that: from which frame on it lies there, how much of it is seen, 0..1, and where, `x`, `y`, `width`
 * and `height`. One that keeps its place has only what is seen of it; of one that moves all is drawn, as large as it ever rests.
 */
export function overlayLayout(overlay, size, first, end) {
  const [box, other] = [overlayBox(overlay, size), otherBox(overlay, size)];
  const [x, y] = [Math.max(0, box.left), Math.max(0, box.top)];
  let [width, height] = [Math.min(size.width, box.left + box.width) - x, Math.min(size.height, box.top + box.height) - y];
  let image = { left: box.left - x, top: box.top - y, width: box.width, height: box.height };
  const { enter, leave, move } = overlay;
  if (!enter && !leave && !move) return { width, height, image, poses: [0, 1, x, y, width, height] };
  const moves = isMoving(overlay);
  const place = [x, y, width, height];
  if (moves) {
    const most = [Math.max(box.width, other?.width ?? 0), Math.max(box.height, other?.height ?? 0)];
    const less = Math.min(1, MOST_DRAWN.side / Math.max(...most), Math.sqrt(MOST_DRAWN.pixels / (most[0] * most[1])));
    [width, height] = most.map((side) => Math.max(1, Math.floor(side * less)));
    image = { left: 0, top: 0, width, height };
  }
  const frames = framesOn(size, overlay);
  // The first one holds from the very beginning on: from when on it is seen, the job knows by itself.
  const poses = posesIn(overlay, size, Math.max(first, frames.first), Math.min(end, frames.end)).flatMap(({ first: number, us }, i) => {
    const pose = poseAt(overlay, us, box, other, size.height);
    return [i === 0 ? 0 : number, pose.opacity, ...(moves ? [pose.x, pose.y, pose.width, pose.height] : place)];
  });
  return { width, height, image, poses };
}

const RAMP_US = 5000;

/**
 * The filters that only the sound of a part goes through, for each part, whose beginning is their 0. Where parts meet
 * that do not follow each other in the file, or that have other settings, a short ramp on both sides keeps the
 * change from being heard as a click.
 */
function partAudioFilters(edit) {
  const own = ownVolumes(edit);
  const { parts } = edit;
  const settings = parts.map((part) => JSON.stringify(PART_SETTINGS.map((key) => part[key])));
  const hasFade = (part) => part.fadeInUs > 0 || part.fadeOutUs > 0;
  // How loud it is where part `i` begins, for both sides, of their volume; null: they simply go on.
  const meeting = parts.map((part, i) => {
    const before = parts[i - 1];
    if (before === undefined) return null;
    const goesOn = before.file === part.file && before.endUs === part.startUs && before.speed === part.speed && before.keepPitch === part.keepPitch;
    if (goesOn && settings[i] === settings[i - 1] && !hasFade(before) && !hasFade(part)) return null;
    if (!goesOn || part.speed !== 1) return 0; // the wave itself jumps
    return Math.min(before.fadeOutUs > 0 ? 0 : before.volume, part.fadeInUs > 0 ? 0 : part.volume);
  });
  return parts.map((part, i) => {
    const length = partLengthUs(part) / 1e6;
    const ramp = Math.min(RAMP_US / 1e6, length / 2);
    const f = soundFades(part, 0, length);
    const [into, out] = [meeting[i] ?? null, meeting[i + 1] ?? null];
    if (into !== null && into < part.volume && part.fadeInUs === 0) f.push(`afade=t=in:d=${n(ramp)}:silence=${n(into / part.volume)}`);
    if (out !== null && out < part.volume && part.fadeOutUs === 0) f.push(`afade=t=out:st=${n(length - ramp)}:d=${n(ramp)}:silence=${n(out / part.volume)}`);
    if (own && part.volume !== 1) f.push(`volume=${n(part.volume)}`);
    return f.join(',');
  });
}

/**
 * The parts as a job takes them, each with its filters and the one of the edit that it is `of`; `fromUs`: those left from
 * there on in the edited video. Of joined files `stream` is a function that gives that of a part, and `input` which of
 * the inputs of the job it is.
 */
export function jobParts(stream, edit, size, { fromUs = 0, scaler, input = () => 0 } = {}) {
  const streamOf = typeof stream === 'function' ? stream : () => stream;
  const sound = partAudioFilters(edit);
  let left = fromUs;
  return edit.parts.flatMap((part, i) => {
    const skip = Math.min(left, partLengthUs(part));
    left -= skip;
    const { endUs, speed, keepPitch } = part;
    const startUs = Math.round(part.startUs + skip * speed);
    if (startUs >= endUs) return [];
    const own = picturesOf(part);
    const shift = skip > 0 && sound[i] !== '' ? n(skip / 1e6) : null;
    return [{
      startUs, endUs, speed, keepPitch, fromUs: Math.max(startUs, own.fromUs), untilUs: own.untilUs, input: input(part), ...(streamOf(part) === null ? { videoFilters: '' } : partVideoFilters(streamOf(part), edit, part, size, scaler)),
      of: part,
      audioFilters: shift === null ? sound[i] : `asetpts=PTS+${shift}/TB,${sound[i]},asetpts=PTS-${shift}/TB`,
    }];
  });
}

/** The filters for the fades of the sound of an edit or a part that lies between these seconds. */
function soundFades({ fadeInUs, fadeOutUs }, from, until) {
  const f = [];
  const longest = until - from;
  const [into, out] = [Math.min(fadeInUs / 1e6, longest), Math.min(fadeOutUs / 1e6, longest)];
  if (into > 0) f.push(`afade=t=in:st=${n(from)}:d=${n(into)}`);
  if (out > 0) f.push(`afade=t=out:st=${n(until - out)}:d=${n(out)}`);
  return f;
}

/**
 * Bits per second for the picture: `bitRate` where the page wants that, else what looks good, about a tenth of a bit
 * per pixel. Both are for H.264; `outside`: whether it is that, by the browser.
 */
export function videoBitRate({ width, height, fpsNum, fpsDen, bitRate }, outside) {
  const more = outside ? 1 : 2; // which FFmpeg's own MPEG-4 encoder needs for the same looks
  if (bitRate !== undefined) return Math.round(bitRate * more);
  return Math.round(Math.max(400_000, width * height * Math.min(60, fpsNum / fpsDen) * 0.1 * more));
}

export const AUDIO_BIT_RATE = 160_000;
export const SOUND_RATE = 48_000; // of what is played
