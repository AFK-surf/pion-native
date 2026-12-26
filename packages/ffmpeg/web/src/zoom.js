// The zooms of an edit: from when until when the picture is seen from nearer by, and which piece of it. This file needs no
// other, so that a page can show where a zoom is with the very numbers by which the pictures are made.

/** So long it takes to get to a piece, and back again, unless the zoom says it. */
const EASE_US = 600_000;
/** Two zooms that are less than this apart go from the piece of the one straight to that of the other. */
const APART_US = 1000;
const LEAST_WIDTH = 0.25; // 4 times as large
const MOST_ZOOMS = 10_000;
const FIELDS = ['fromUs', 'untilUs', 'x', 'y', 'width', 'easeUs'];
const ALL = { x: 0, y: 0, width: 1 };

const within = (value, min, max) => Math.max(min, Math.min(max, value));

/** The piece of a zoom as near as it can be: neither smaller than that, nor with anything from beyond the frame. */
export function pieceOf({ x, y, width }) {
  const w = within(width, LEAST_WIDTH, 1);
  return { x: within(x, 0, 1 - w), y: within(y, 0, 1 - w), width: w };
}

/**
 * On the way from piece `a` to `b`, after `t` of the time: it sets out and arrives slowly, and halfway it is as many times
 * larger as it is yet to become, which is what looks even. All that is in the picture moves on straight lines.
 */
function between(a, b, t) {
  const e = t * t * (3 - 2 * t);
  const width = a.width * (b.width / a.width) ** e;
  const way = Math.abs(a.width - b.width) > 1e-6 ? (a.width - width) / (a.width - b.width) : e;
  return pieceOf({ x: a.x + (b.x - a.x) * way, y: a.y + (b.y - a.y) * way, width });
}

/** Whether zoom `b` takes over from `a`, the one before it. */
export const meet = (a, b) => a !== undefined && b !== undefined && Math.abs(b.fromUs - a.untilUs) < APART_US;

/** Whether less than the whole frame is seen; what was reckoned may be off by the last digits. */
export const isNearer = ({ width }) => width < 1 - 1e-6;

/**
 * What is seen at `us` of the edited video: the piece of the frame that begins at `x` and `y` and is `width` wide, and `width`
 * high, all in shares of the frame. `zooms` are those of an edit, in the order of their times, or null.
 */
export function viewAt(zooms, us) {
  const i = zooms?.findLastIndex(({ fromUs }) => fromUs <= us) ?? -1;
  if (i < 0) return { ...ALL };
  const [before, zoom, after] = [zooms[i - 1], zooms[i], zooms[i + 1]];
  const goesOn = meet(zoom, after); // and what lies between the two is the first one's
  if (us >= zoom.untilUs && !goesOn) return { ...ALL };
  const piece = pieceOf(zoom);
  // It is there for a third of its time at least.
  const easeUs = Math.min(Math.max(0, zoom.easeUs ?? EASE_US), (zoom.untilUs - zoom.fromUs) / 3);
  const [goneUs, leftUs] = [us - zoom.fromUs, zoom.untilUs - us];
  if (goneUs < easeUs) return between(meet(before, zoom) ? pieceOf(before) : ALL, piece, goneUs / easeUs);
  if (leftUs < easeUs && !goesOn) return between(ALL, piece, leftUs / easeUs);
  return piece;
}

/**
 * `zooms` with everything that they leave out, in the order of their times, or null where there are none. A piece may be too
 * small or reach beyond the frame, see `viewAt`; for whatever else cannot be, `bad` is called with what it is and throws.
 */
export function completeZooms(zooms, bad) {
  if (zooms === null) return null;
  if (!Array.isArray(zooms) || zooms.length > MOST_ZOOMS) bad('zooms');
  const out = zooms.map((given, i) => {
    if (typeof given !== 'object' || given === null) bad(`zooms[${i}]`);
    for (const key of Object.keys(given)) if (!FIELDS.includes(key)) bad(`zooms[${i}].${key}`);
    const zoom = { easeUs: EASE_US, ...given };
    for (const key of FIELDS) if (!Number.isFinite(zoom[key]) || (key.endsWith('Us') && zoom[key] < 0)) bad(`zooms[${i}].${key}`);
    for (const key of ['fromUs', 'untilUs', 'easeUs']) zoom[key] = Math.round(zoom[key]);
    if (zoom.untilUs <= zoom.fromUs) bad(`zooms[${i}]`);
    return { ...zoom, ...pieceOf(zoom) };
  }).sort((a, b) => a.fromUs - b.fromUs);
  out.forEach((zoom, i) => {
    const before = out[i - 1];
    if (before === undefined) return;
    // Two that meet may lie on each other by what their times were rounded by, but the later one has to go on from there.
    const goesOn = zoom.fromUs > before.fromUs && zoom.untilUs > before.untilUs;
    if (zoom.fromUs < before.untilUs && !(goesOn && meet(before, zoom))) bad('zooms');
    if (meet(before, zoom)) zoom.fromUs = before.untilUs; // in one moment, and so in one frame
  });
  return out.length > 0 ? out : null;
}
