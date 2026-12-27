// How an image or a picture in the picture comes, goes, and moves to another place: where it is at a time, and how much of it is
// seen. This file needs no other, so that a page shows a motion by the very numbers that the pictures are made by.

/** How long something takes to come (letter by letter: `TYPE_US`), to go, as a share of that, and to move, where nothing else is said. */
const ENTER_US = 350_000;
const TYPE_US = 600_000;
const LEAVE = 0.7;
const MOVE_US = 600_000;

const SLIDE = 0.06; // of the height of the frame: so far below its place something is as it begins to come
const SMALL = 0.6; // of its size is what pops up, at first
const LARGEST = 1.034; // and this it is at the most, see `easePopEnter`

/** The ways to come and to go. A page may also show the letters of a text one by one (`type`), which nothing here knows how to. */
const KINDS = ['fade', 'slide', 'pop'];

const within = (t) => Math.max(0, Math.min(1, t));

/** The curves, by the share of the time that has gone, 0..1: one that arrives slowly, one that sets out slowly, one that does both. */
export const easeEnter = (t) => 1 - (1 - within(t)) ** 3;
export const easeLeave = (t) => within(t) ** 3;
export const easeMove = (t) => {
  const x = within(t);
  return x * x * (3 - 2 * x);
};

/** How large something is as it pops up: by 3.4% too large for a moment, before it settles. */
export const easePopEnter = (t) => {
  const u = within(t) - 1;
  return SMALL + (1 - SMALL) * (1 + u * u * (1.55 + 2.55 * u));
};
/** And as it goes: only ever smaller. */
export const easePopLeave = (t) => 1 - (1 - SMALL) * easeLeave(t);

const kindOf = (edge) => edge?.kind ?? 'none';

/**
 * How long `item` is there (`dur`), and how much of that it takes to come, to go, and to get to its other place or back (`easeUs`),
 * each in whole microseconds. What has to do both, to begin and to end, takes half of the time at most to come, and rests at its
 * other place for a third of what is left at least. What does only one of the two may take all the time: so whatever is cut in two
 * while it rests, one half with the way it begins and one with the way it ends, looks as it did before.
 */
export function motionDurs({ fromUs = 0, untilUs = Infinity, enter, leave, move }) {
  const dur = Math.max(0, untilUs - fromUs);
  const { go = true, back = true, easeUs = MOVE_US } = move ?? { go: false, back: false };
  const longUs = enter?.durUs ?? (kindOf(enter) === 'type' ? TYPE_US : ENTER_US);
  const [comes, goes] = [kindOf(enter) !== 'none', kindOf(leave) !== 'none'];
  const least = (us, most) => Math.max(0, Math.round(Math.min(us, most)));
  const enterUs = comes ? least(longUs, goes || back ? dur / 2 : dur) : 0;
  const leaveUs = goes ? least(leave.durUs ?? longUs * LEAVE, dur - enterUs) : 0;
  const restUs = dur - enterUs - leaveUs;
  return { dur, enterUs, leaveUs, easeUs: least(easeUs, (comes || go) && (goes || back) ? restUs / 3 : restUs) };
}

/** From when until when `item` rests, at its other place if it has one, `{ fromUs, untilUs }`: all that time it is the same. */
export function restOf(item) {
  const { enterUs, leaveUs, easeUs } = motionDurs(item);
  const { go = true, back = true } = item.move ?? { go: false, back: false };
  return { fromUs: item.fromUs + enterUs + (go ? easeUs : 0), untilUs: item.untilUs - leaveUs - (back ? easeUs : 0) };
}

/** Whether `item` is ever anywhere but in the box that it is given, or as large as something else than that. */
export const isMoving = ({ enter, leave, move }) => (move ?? null) !== null || [enter, leave].some((edge) => !['none', 'fade', 'type'].includes(kindOf(edge)));

/** How far `item` is on the way to its other place, 0..1: it sets out once it has come, and is back before it goes. */
function awayAt({ fromUs, untilUs, move: { go = true, back = true } }, us, { enterUs, leaveUs, easeUs }) {
  const [gone, left] = [us - fromUs - enterUs, untilUs - leaveUs - us];
  if (go && gone < easeUs) return easeMove(gone / easeUs);
  if (back && left <= 0) return 0;
  return back && left < easeUs ? easeMove(left / easeUs) : 1;
}

/**
 * The pixels of a picture of `size` that a box covers which is given in shares of it, `{ left, top, width, height }`: from its
 * edges, each rounded to a whole one.
 */
export function wholeBox({ x, y, width, height }, size) {
  const [left, top] = [Math.round(x * size.width), Math.round(y * size.height)];
  return { left, top, width: Math.max(1, Math.round((x + width) * size.width) - left), height: Math.max(1, Math.round((y + height) * size.height) - top) };
}

/**
 * Where `item` is at `us`, any time while it is there, and how much of it is seen: `{ x, y, width, height, scale, opacity, reveal }`.
 * `box` and `other`, `{ left, top, width, height }`, are where it lies and where it moves to, or null; `tall` is the height of the
 * frame, all in the same measure. As long as it rests it lies in one of the two, to the last digit; on the way nothing is rounded.
 */
export function poseAt(item, us, box, other, tall) {
  const durs = motionDurs(item);
  const [goneUs, leftUs] = [us - item.fromUs, item.untilUs - us];
  let [opacity, scale, reveal, down] = [item.opacity ?? 1, 1, 1, 0];
  if (goneUs < durs.enterUs) {
    const [kind, t] = [kindOf(item.enter), goneUs / durs.enterUs];
    if (kind === 'fade' || kind === 'slide') opacity *= easeEnter(t);
    if (kind === 'slide') down = SLIDE * tall * (1 - easeEnter(t));
    if (kind === 'pop') [opacity, scale] = [opacity * within(2.5 * t), easePopEnter(t)];
    if (kind === 'type') reveal = within(t);
  } else if (leftUs < durs.leaveUs) {
    const [kind, t] = [kindOf(item.leave), 1 - leftUs / durs.leaveUs];
    opacity *= 1 - easeLeave(t);
    if (kind === 'slide') down = SLIDE * tall * easeLeave(t);
    if (kind === 'pop') scale = easePopLeave(t);
  }
  const to = other ?? box;
  const far = other === null ? 0 : awayAt(item, us, durs);
  if (scale === 1 && down === 0 && (far === 0 || far === 1)) {
    const { left, top, width, height } = far === 0 ? box : to;
    return { x: left, y: top, width, height, scale, opacity, reveal };
  }
  // Halfway it is as many times larger than it was as it still has to become, which is what looks even.
  const [width, height] = [scale * box.width * (to.width / box.width) ** far, scale * box.height * (to.height / box.height) ** far];
  const middle = (at, long) => box[at] + box[long] / 2 + (to[at] + to[long] / 2 - box[at] - box[long] / 2) * far;
  return { x: middle('left', 'width') - width / 2, y: middle('top', 'height') - height / 2 + down, width, height, scale, opacity, reveal };
}

/** How large anything is at the most between two such boxes, `{ width, height }`, however it comes and goes. */
export const sizeAtMost = (box, other) => ({ width: LARGEST * Math.max(box.width, other?.width ?? 0), height: LARGEST * Math.max(box.height, other?.height ?? 0) });

/** And how small `item` is at the least. */
export function sizeAtLeast({ enter, leave }, box, other) {
  const times = [enter, leave].some((edge) => kindOf(edge) === 'pop') ? SMALL : 1;
  return { width: times * Math.min(box.width, other?.width ?? Infinity), height: times * Math.min(box.height, other?.height ?? Infinity) };
}

/** The box between two such in which it is all the time. */
export function boxAround(item, box, other, tall) {
  const all = other === null ? [box] : [box, other]; // what lies between them on the way lies between their edges as well
  const more = kindOf(item.enter) === 'pop' ? (LARGEST - 1) / 2 : 0;
  const down = [item.enter, item.leave].some((edge) => kindOf(edge) === 'slide') ? SLIDE * tall : 0;
  const [left, top] = [Math.min(...all.map((one) => one.left - more * one.width)), Math.min(...all.map((one) => one.top - more * one.height))];
  const [right, bottom] = [Math.max(...all.map((one) => one.left + (1 + more) * one.width)), Math.max(...all.map((one) => one.top + (1 + more) * one.height))];
  return { left, top, width: right - left, height: bottom + down - top };
}

/**
 * Where an image is at `us` of the edited video on a picture of `size`, for a page that shows it above the pictures itself:
 * `{ visible, opacity, x, y, width, height, scale, reveal }`. `item` is one of `overlays`, but for the image, and may have an
 * `opacity`. The box is in pixels, between two of them on the way and on whole ones as soon as it rests; without `size` it is in
 * shares of the picture, as those of `item` are. `reveal` says how many of its letters a text shows that comes with `type`, 0..1.
 */
export function motionAt(item, us, size = null) {
  const { x = 0, y = 0, width = 1, height = 1, move = null, fromUs = 0, untilUs = Infinity } = item;
  const of = (box) => (size === null ? { ...box, left: box.x, top: box.y } : wholeBox(box, size));
  const [box, visible] = [{ x, y, width, height }, us >= fromUs && us < untilUs];
  const pose = poseAt({ ...item, fromUs, untilUs }, Math.max(fromUs, Math.min(us, untilUs)), of(box), move && of({ ...box, ...move }), size?.height ?? 1);
  return { visible, ...pose, ...(visible ? {} : { opacity: 0, reveal: 0 }) };
}

const isBox = ({ x, y, width, height }) => [x, y, width, height].every((value) => Number.isFinite(value) && Math.abs(value) <= 100) && width > 0 && height > 0;

/** `enter` or `leave` with what it leaves out, null for none, or undefined where it cannot be. */
function completeEdge(edge, usualUs) {
  if (edge === null || edge === undefined) return null;
  if (typeof edge !== 'object') return undefined;
  const { kind, durUs = usualUs, ...others } = edge;
  if (Object.keys(others).length > 0 || !Number.isFinite(durUs) || durUs < 0) return undefined;
  if (kind === 'none') return null;
  return KINDS.includes(kind) ? { kind, durUs: Math.round(durUs) } : undefined;
}

/**
 * `{ enter, leave, move }` of `given` with everything that they leave out, each null where there is none. `isPlace` says whether
 * something of its kind may lie in a box; for whatever cannot be, `bad` is called with the name of it and throws.
 */
export function completeMotion(given, bad, isPlace = isBox) {
  const enter = completeEdge(given.enter, ENTER_US);
  if (enter === undefined) bad('enter');
  const leave = completeEdge(given.leave, Math.round((enter?.durUs ?? ENTER_US) * LEAVE));
  if (leave === undefined) bad('leave');
  if ((given.move ?? null) === null) return { enter, leave, move: null };
  const { x, y, width, height, easeUs = MOVE_US, go = true, back = true, ...others } = typeof given.move === 'object' ? given.move : { is: given.move };
  if (Object.keys(others).length > 0 || !isPlace({ x, y, width, height }) || !Number.isFinite(easeUs) || easeUs < 0 || typeof go !== 'boolean' || typeof back !== 'boolean') bad('move');
  return { enter, leave, move: { x, y, width, height, easeUs: Math.round(easeUs), go, back } };
}
