// The covers of an edit: what of a film nobody is to recognise, from when until when, and what lies there instead. This file
// needs no other, so that a page can show where a cover is with the very numbers by which the pictures are made.

const MOST_COVERS = 10_000;
const FIELDS = ['file', 'startUs', 'endUs', 'x', 'y', 'width', 'height', 'shape', 'look', 'strength', 'colour'];
export const SHAPES = ['box', 'round'];
export const COVER_LOOKS = ['blocks', 'blur', 'plain'];

// How large the blocks are at least, by `strength`, and how far the blur reaches (its standard deviation): so many pixels where
// the shorter side of the picture has 1080, and that part of the shorter side of the cover. By the first a small text is gone,
// by the second a face that fills the picture.
const [BLOCK, BLOCKS_ACROSS] = [[22, 32, 48], [5, 4, 3]];
const [BLUR, BLURS_ACROSS] = [[14, 24, 40], [7, 5, 3.5]];

// Around an ellipse so many pixels of the picture are covered as well: its colours lie up to so far from where they belong. A box
// has them too, see `decodedEdges`. native/pion_ffmpeg_web_hide.h counts with it.
const BEYOND = 2;

const within = (value, min, max) => Math.max(min, Math.min(max, value));

/**
 * The pixels of an upright picture of `width` x `height` on which `cover` lies, `{ x0, y0, x1, y1, width, height }`: all of which
 * it has any part.
 */
export function coverRect(cover, width, height) {
  const span = (from, length, side) => {
    const [start, share] = [from, length].map((value) => within(Number(value) || 0, 0, 1));
    const first = within(Math.floor(start * side + 1e-9), 0, side); // what was reckoned may be off by the last digits
    return [first, within(Math.ceil((start + share) * side - 1e-9), first, side)];
  };
  const [[x0, x1], [y0, y1]] = [span(cover.x, cover.width, width), span(cover.y, cover.height, height)];
  return { x0, y0, x1, y1, width: x1 - x0, height: y1 - y0 };
}

/** How large the blocks of `cover` are at least, `block`, and how far its blur reaches, `sigma`, in pixels of the upright picture. */
export function coverStrength(cover, width, height) {
  const rect = coverRect(cover, width, height);
  const [side, own] = [Math.min(width, height) / 1080, Math.min(rect.width, rect.height)];
  const i = within(Math.round(Number(cover.strength) || 2), 1, 3) - 1;
  return { block: Math.max(side * BLOCK[i], own / BLOCKS_ACROSS[i]), sigma: Math.max(side * BLUR[i], own / BLURS_ACROSS[i]) };
}

/** From `from` on `length` pixels in cells of `cell`: less than half of one is left to the one before it. */
function edgesOf(from, length, cell) {
  const whole = Math.floor(length / cell);
  const count = whole === 0 ? 1 : length - whole * cell < cell / 2 ? whole : whole + 1;
  return Array.from({ length: count + 1 }, (_, i) => (i === count ? from + length : from + Math.round(i * cell)));
}

/**
 * The blocks of `cover`: `xs` and `ys` are where they meet, the first and the last where the cover ends. They begin at its corner,
 * so that they move along with it, and the shorter side has a whole number of them.
 */
export function coverGrid(cover, width, height) {
  const rect = coverRect(cover, width, height);
  const { block } = coverStrength(cover, width, height);
  const own = Math.min(rect.width, rect.height);
  const count = Math.max(1, Math.floor(own / block));
  const cell = own > block ? own / count : block; // of a strip that is narrower, as long as they are elsewhere
  const edges = (from, length) => (length > own ? edgesOf(from, length, cell) : Array.from({ length: count + 1 }, (_, i) => from + Math.round((i * length) / count)));
  const [xs, ys] = own > 0 ? [edges(rect.x0, rect.width), edges(rect.y0, rect.height)] : [[rect.x0, rect.x1], [rect.y0, rect.y1]];
  return { originX: rect.x0, originY: rect.y0, cell, xs, ys };
}

/** Whether the pixel at `x`, `y` of the upright picture is covered: of a `round` one those within the ellipse in its box. */
export function coverContains(cover, width, height, x, y) {
  const rect = coverRect(cover, width, height);
  if (rect.width <= 0 || rect.height <= 0) return false;
  const [across, down] = [(x + 0.5 - rect.x0) / rect.width, (y + 0.5 - rect.y0) / rect.height];
  if (across < 0 || across > 1 || down < 0 || down > 1) return false;
  return cover.shape !== 'round' || (2 * across - 1) ** 2 + (2 * down - 1) ** 2 <= 1;
}

/**
 * `covers` with everything that they leave out, in the same order, or null where there are none. `fileOf(given)` is the number of
 * the file that something is of, or undefined where that cannot be, and `lastUs(file)` how long that one is. For whatever else
 * cannot be, `bad` is called with what it is and throws.
 */
export function completeCovers(covers, { fileOf, lastUs }, bad) {
  if (covers === null) return null;
  if (!Array.isArray(covers) || covers.length > MOST_COVERS) bad('covers');
  const out = covers.map((given, i) => {
    const where = `covers[${i}]`;
    if (typeof given !== 'object' || given === null) bad(where);
    for (const key of Object.keys(given)) if (!FIELDS.includes(key)) bad(`${where}.${key}`);
    const { x, y, width, height, shape = SHAPES[0], look = COVER_LOOKS[0], strength = 2, colour = '#000000' } = given;
    const file = fileOf(given);
    if (file === undefined) bad(`${where}.file`);
    if (![given.startUs, given.endUs, x, y, width, height].every((value) => typeof value === 'number')) bad(where);
    const [startUs, endUs, untilUs] = [Math.round(given.startUs), Math.round(given.endUs), lastUs(file)];
    if (!(startUs >= 0 && startUs <= untilUs && endUs > startUs)) bad(where);
    // What was reckoned may be off by the last digit.
    const isInside = (from, length) => from >= 0 && length > 0 && from + length <= 1 + 1e-6;
    if (!isInside(x, width) || !isInside(y, height)) bad(where);
    if (!SHAPES.includes(shape)) bad(`${where}.shape`);
    if (!COVER_LOOKS.includes(look)) bad(`${where}.look`);
    if (![1, 2, 3].includes(strength)) bad(`${where}.strength`);
    if (typeof colour !== 'string' || !/^#[0-9a-f]{6}$/i.test(colour)) bad(`${where}.colour`);
    // Whatever the length of the file was rounded by, nothing of it is behind its end.
    return { file, startUs, endUs: endUs >= untilUs ? Number.MAX_SAFE_INTEGER : endUs, x, y, width, height, shape, look, strength, colour: colour.toLowerCase() };
  });
  return out.length > 0 ? out : null;
}

/**
 * `paint` (see `paintOf`) of `cover` in pictures of `width` x `height` as the numbers that a job of FFmpeg's takes, for which the file
 * is its `input`: see pion_ffmpeg_web_job_hide in native/pion_ffmpeg_web.h.
 */
export const cellsOf = (paint, cover, { width, height }, input) => {
  const { x, y, a, b } = paint.round ?? { x: 0, y: 0, a: BEYOND, b: BEYOND }; // which a box has no use for
  return [
    input, cover.startUs, cover.endUs, COVER_LOOKS.indexOf(paint.look), Number(paint.round !== null), width, height, ...paint.colour.map((c) => c / 255),
    paint.columns, paint.rows, x, y, a, b, paint.xs.length, paint.ys.length, ...paint.xs, ...paint.ys,
  ];
};

/** How long a picture is taken to be on screen where nothing says it: rather one more is covered than one less. */
export const LONG_US = 100_000;

/** Whether `cover` holds for a picture that is on screen from `fromUs` to `untilUs` of its file: for any part of that, it does for all. */
export const holds = ({ startUs, endUs }, { fromUs, untilUs }) => startUs < untilUs && endUs > fromUs;

const APART_US = 200_000; // no copy is worth it for less

/** When any of `covers` holds, `[{ startUs, endUs }]` in order; what is shorter than `APART_US` between two of them counts too. */
export function heldBy(covers) {
  const all = [];
  for (const { startUs, endUs } of [...covers].sort((a, b) => a.startUs - b.startUs)) {
    const last = all.at(-1);
    if (last && startUs <= last.endUs + APART_US) last.endUs = Math.max(last.endUs, endUs);
    else all.push({ startUs, endUs });
  }
  return all;
}

/**
 * Where the edges `at` of an upright side of `side` pixels are in the decoded picture, which has `pixels` along it and begins at the
 * other end if it `isTurned`: all even, since pictures have their colours by twos. The outermost ones take in every pixel of which the
 * cover has any part and two more, since what makes RGB of a picture mixes the colours of neighbours.
 */
function decodedEdges(at, side, isTurned, pixels) {
  const edges = at.map((edge) => ((isTurned ? side - edge : edge) * pixels) / side);
  if (isTurned) edges.reverse();
  const first = Math.max(0, 2 * Math.floor(edges[0] / 2 + 1e-9) - 2);
  const last = Math.min(pixels, 2 * Math.ceil(edges.at(-1) / 2 - 1e-9) + 2);
  const inner = edges.slice(1, -1).map((edge) => 2 * Math.round(edge / 2)).filter((edge, i, all) => edge > first && edge < last && edge !== all[i - 1]);
  return [first, ...inner, last];
}

/**
 * What is done to a decoded picture of `picture.width` x `picture.height` for `cover`, in its own pixels: from `left` to `right` and
 * from `top` to `bottom` nothing stays of it. `xs` and `ys` are where the blocks meet. `columns` and `rows`: how many pixels the whole
 * picture has once it is so small that it is out of focus when it gets large again by a B-spline, for which `spread` says how far
 * that reaches, in pixels of the small one. `colour`: red, green and blue, 0..255. `round`: of an ellipse its middle and its two
 * radii, within which nothing stays; beyond them there is less and less of the cover for one pixel. `quarters` is how often the
 * picture is turned clockwise to be `upright`.
 */
export function paintOf(cover, { upright, quarters, spread }, picture) {
  const { width: cw, height: ch } = upright;
  const grid = coverGrid(cover, cw, ch);
  const { sigma } = coverStrength(cover, cw, ch);
  const isAside = quarters % 2 === 1; // its rows are the columns of the decoded one
  const [turnedX, turnedY] = [quarters >= 2, quarters === 1 || quarters === 2];
  const [xs, ys] = isAside
    ? [decodedEdges(grid.ys, ch, turnedX, picture.width), decodedEdges(grid.xs, cw, turnedY, picture.height)]
    : [decodedEdges(grid.xs, cw, turnedX, picture.width), decodedEdges(grid.ys, ch, turnedY, picture.height)];
  const small = (side) => within(Math.round((side * spread) / sigma), 2, 4096);
  const [columns, rows] = isAside ? [small(ch), small(cw)] : [small(cw), small(ch)];
  const { x0, y0, x1, y1 } = coverRect(cover, cw, ch);
  const along = (from, until, side, isTurned, pixels) => [(((isTurned ? 2 * side - from - until : from + until) / 2) * pixels) / side, (((until - from) / 2) * pixels) / side + BEYOND];
  const [[x, a], [y, b]] = isAside
    ? [along(y0, y1, ch, turnedX, picture.width), along(x0, x1, cw, turnedY, picture.height)]
    : [along(x0, x1, cw, turnedX, picture.width), along(y0, y1, ch, turnedY, picture.height)];
  return {
    look: cover.look, left: xs[0], top: ys[0], right: xs.at(-1), bottom: ys.at(-1), xs, ys, columns, rows,
    colour: [1, 3, 5].map((i) => Number.parseInt(cover.colour.slice(i, i + 2), 16)),
    round: cover.shape === 'round' ? { x, y, a, b } : null,
  };
}
