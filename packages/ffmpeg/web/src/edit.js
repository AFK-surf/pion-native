// An edit, and what it means: the FFmpeg filters that make it, the size and length of the result.

/**
 * What an edit may hold, with the values that change nothing. An edit is plain data: it survives JSON.
 * `parts` are the pieces of the file to keep, in the order to play them, each with a speed of its own,
 * whose sound keeps its pitch unless `keepPitch` is false; null is the whole file. Times are microseconds.
 * A part may hold any of PART_SETTINGS too, which there stand in for those of the edit, and a `fadeInUs` and
 * `fadeOutUs` of its own, in the time of the edited video, which come on top of those of the edit.
 */
export const NO_CHANGE = {
  parts: null, // [{ startUs, endUs, speed, keepPitch, ... }]
  rotate: 0, // clockwise quarter turns
  flip: false, // left and right, after `rotate`
  aspect: null, // width / height of the result, 0.1..10; null is that of the turned picture
  zoom: 1, // 1..8, into the largest part of the picture that has this shape
  center: { x: 0.5, y: 0.5 }, // of what is shown, 0..1 in the turned and flipped picture; as near as it gets
  tilt: 0, // degrees clockwise, -45..45; zooms in as far as the corners need it
  volume: 1, // 0..4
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
const PART_FIELDS = ['startUs', 'endUs', 'speed', 'keepPitch', 'fadeInUs', 'fadeOutUs', ...PART_SETTINGS];

export const SPEEDS = { min: 1 / 16, max: 16 };
export const MAX_PARTS = 10_000;

const RANGES = { zoom: [1, 8], tilt: [-45, 45], volume: [0, 4], fadeInUs: [0, Infinity], fadeOutUs: [0, Infinity], brightness: [-1, 1], contrast: [0, 2], saturation: [0, 2], warmth: [-1, 1] };

/** `edit` with everything it and its parts leave out, for a file of `durationUs`. Throws a RangeError that names what cannot be. */
export function complete(edit, durationUs) {
  const bad = (what) => {
    throw new RangeError(`edit.${what} is not possible`);
  };
  const isIn = (value, min, max) => Number.isFinite(value) && value >= min && value <= max;
  const out = { ...NO_CHANGE, ...edit };
  for (const key of Object.keys(out)) if (!(key in NO_CHANGE)) bad(key);
  if (!Number.isInteger(out.rotate)) bad('rotate');
  out.rotate = ((out.rotate % 4) + 4) % 4;
  if (typeof out.flip !== 'boolean') bad('flip');
  if (out.aspect !== null && !isIn(out.aspect, 0.1, 10)) bad('aspect');
  const check = (o, where) => {
    for (const [key, [min, max]] of Object.entries(RANGES)) if (!isIn(o[key], min, max)) bad(where + key);
    if (!isIn(o.center?.x, 0, 1) || !isIn(o.center.y, 0, 1)) bad(`${where}center`);
    if (!Object.hasOwn(LOOKS, o.look)) bad(`${where}look`);
  };
  check(out, '');
  out.parts ??= [{ startUs: 0, endUs: durationUs }];
  if (!Array.isArray(out.parts) || out.parts.length === 0 || out.parts.length > MAX_PARTS) bad('parts');
  out.parts = out.parts.map((given, i) => {
    if (typeof given !== 'object' || given === null) bad(`parts[${i}]`);
    for (const key of Object.keys(given)) if (!PART_FIELDS.includes(key)) bad(`parts[${i}].${key}`);
    const { startUs, endUs, speed = 1, keepPitch = true, fadeInUs = 0, fadeOutUs = 0 } = given;
    const part = { startUs: Math.round(startUs), endUs: Math.round(Math.min(endUs, durationUs)), speed, keepPitch, fadeInUs, fadeOutUs };
    for (const key of PART_SETTINGS) part[key] = given[key] ?? out[key];
    check(part, `parts[${i}].`);
    if (!isIn(startUs, 0, durationUs) || !isIn(endUs, 0, Infinity) || part.endUs <= part.startUs) bad(`parts[${i}]`);
    if (!isIn(speed, SPEEDS.min, SPEEDS.max)) bad(`parts[${i}].speed`);
    if (typeof keepPitch !== 'boolean') bad(`parts[${i}].keepPitch`);
    if (partLengthUs(part) < 1) bad(`parts[${i}]`);
    return part;
  });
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
 * The piece of the turned picture that `part` shows, in its pixels: `width` and `height` of the tilted frame,
 * and the upright `box` around it.
 */
function shownPiece(stream, edit, part) {
  const all = turnedSize(stream, edit);
  const aspect = edit.aspect ?? all.width / all.height;
  const [cos, sin] = [Math.cos, Math.sin].map((f) => f((Math.abs(part.tilt) * Math.PI) / 180));
  let height = Math.min(all.width / (aspect * cos + sin), all.height / (aspect * sin + cos)) / part.zoom;
  if (part.tilt !== 0) height *= 0.995; // nothing from beyond the edge in the corners
  const width = height * aspect;
  const box = { width: Math.min(all.width, width * cos + height * sin), height: Math.min(all.height, width * sin + height * cos) };
  const start = (center, whole, piece) => Math.min(whole - piece, Math.max(0, center * whole - piece / 2));
  return { width, height, all, box: { ...box, x: start(part.center.x, all.width, box.width), y: start(part.center.y, all.height, box.height) } };
}

/** Whether an edit leaves every picture as it is, and only takes parts of the file. */
export function picturesStay(stream, edit) {
  if (edit.rotate !== 0 || edit.flip || fading(edit)) return false;
  return edit.parts.every((part) => {
    if (part.speed !== 1 || part.tilt !== 0 || colourFilter(part) !== null) return false;
    const { all, box } = shownPiece(stream, edit, part);
    return box.width >= all.width - 0.5 && box.height >= all.height - 0.5;
  });
}

/** `edit` with what it shows turned clockwise by `quarters`, whatever else it does. */
export function turned(edit, quarters = 1) {
  const { rotate = 0, flip = false, center = NO_CHANGE.center } = edit;
  const moved = ({ x, y }) => {
    for (let i = ((quarters % 4) + 4) % 4; i > 0; i--) [x, y] = [1 - y, x];
    return { x, y };
  };
  return { ...edit, rotate: rotate + (flip ? -quarters : quarters), center: moved(center), ...inParts(edit, { center: moved }) };
}

/** `edit` with what it shows flipped left to right. */
export function flipped(edit) {
  const { flip = false, tilt = 0, center = NO_CHANGE.center } = edit;
  const moved = ({ x, y }) => ({ x: 1 - x, y });
  const back = (degrees) => -degrees || 0;
  return { ...edit, flip: !flip, tilt: back(tilt), center: moved(center), ...inParts(edit, { center: moved, tilt: back }) };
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

/** The number of the frame that is on screen at `us`, and when a frame begins. */
export const frameNumberAt = ({ fpsNum, fpsDen }, us) => Math.floor((Math.max(0, us) * fpsNum) / (1e6 * fpsDen) + 1e-3);
export const frameStartUs = ({ fpsNum, fpsDen }, number) => Math.round((number * 1e6 * fpsDen) / fpsNum);

/** `size` made to fit into a box, never larger than it is. */
export function fitInside({ width, height }, maxWidth = Infinity, maxHeight = Infinity) {
  const scale = Math.min(1, maxWidth / width, maxHeight / height);
  return { width: even(width * scale), height: even(height * scale) };
}

// As the job counts it: whole microseconds, speeds in millionths.
const partLengthUs = ({ startUs, endUs, speed }) => Math.round(((endUs - startUs) * 1e6) / Math.round(speed * 1e6));
export const lengthUs = (edit) => edit.parts.reduce((sum, part) => sum + partLengthUs(part), 0);

/** `f(part, fromUs, untilUs)` for each part of `edit`, with its times in the edited video. */
function eachPart(edit, f) {
  let at = 0;
  return edit.parts.map((part) => f(part, at, (at += partLengthUs(part))));
}

/** The frames before `us` in the edited video, of which a picture there is the next one: the `fps` filter rounds. */
export const framesUntil = ({ fpsNum, fpsDen }, us) => Math.round((us * fpsNum) / (1e6 * fpsDen));

/**
 * The frame of an export that is on screen `atUs`: its `number`, the `part` it is from and which moment of the
 * file, `us`, is on screen in it. It is the last picture that the `fps` filter rounds to that frame.
 */
export function shownAt(edit, size, atUs) {
  const last = Math.max(0, framesUntil(size, lengthUs(edit)) - 1);
  const number = Math.min(last, frameNumberAt(size, atUs));
  const until = Math.ceil(((number + 0.5) * 1e6 * size.fpsDen) / size.fpsNum) - 1;
  const parts = eachPart(edit, (part, fromUs) => ({ part, fromUs }));
  const { part, fromUs } = parts.findLast((p) => p.fromUs <= until);
  // The latest that is no later than `until` once it has the speed of the part.
  const us = Math.ceil(part.startUs + (until - fromUs + 0.5) * part.speed) - 1;
  return { number, part, us: Math.max(part.startUs, Math.min(part.endUs - 1, us)) };
}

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
 * an export.
 */
const partVideoFilters = (stream, edit, part, size, scaler) =>
  [shapeFilters(stream, edit, part, size, scaler), colourFilter(part)].filter((f) => f !== null).join(',');

/** What makes a part's pictures as large as the result and shows the right piece of them, as 8-bit yuv420p. */
export function shapeFilters(stream, edit, part, { width, height }, scaler = 'bicubic') {
  const f = [];
  if (turns[stream.rotation]) f.push(turns[stream.rotation]);
  if (turns[edit.rotate * 90]) f.push(turns[edit.rotate * 90]);
  if (edit.flip) f.push('hflip');
  const piece = shownPiece(stream, edit, part);
  const { all, box } = piece;
  if (box.width < all.width - 0.5 || box.height < all.height - 0.5) {
    // In fractions, since the pixels of the file need not be square.
    f.push(`crop=w=iw*${n(box.width / all.width)}:h=ih*${n(box.height / all.height)}:x=iw*${n(box.x / all.width)}:y=ih*${n(box.y / all.height)}`);
  }
  const scale = part.tilt === 0 ? { width, height } : { width: even((box.width * width) / piece.width), height: even((box.height * height) / piece.height) };
  f.push(`scale=${scale.width}:${scale.height}:flags=${scaler}:out_range=tv`);
  if (stream.hdr) f.push('scale=out_primaries=bt709:out_transfer=bt709'); // by itself, since it takes less time once it is smaller
  f.push('setsar=1', 'format=yuv420p');
  if (part.tilt !== 0) f.push(`rotate=a=${n((part.tilt * Math.PI) / 180)}:ow=${width}:oh=${height}`);
  return f.join(',');
}

/**
 * The same as numbers, for a picture that is drawn on the graphics card: where in the decoded picture of `width` x
 * `height` each point of the result is. `at(x, y)`, both 0..1 from the top left, are `[ax * x + bx * y + cx,
 * ay * x + by * y + cy]`, 0..1 as well. It cuts at the whole pixels at which the `crop` filter does.
 */
export function placeOf(stream, edit, part, size, { width, height }) {
  const quarters = ((turns[stream.rotation] ? stream.rotation / 90 : 0) + edit.rotate) % 4;
  const [w, h] = quarters % 2 === 0 ? [width, height] : [height, width]; // as it is turned
  const piece = shownPiece(stream, edit, part);
  const { all, box } = piece;
  let [cw, ch, x, y] = [w, h, 0, 0];
  if (box.width < all.width - 0.5 || box.height < all.height - 0.5) {
    const whole = (part, of) => Math.round(Number(n(part / of[0])) * of[1]) & ~1;
    [cw, ch] = [whole(box.width, [all.width, w]), whole(box.height, [all.height, h])];
    x = Math.min(w - cw, whole(box.x, [all.width, w]));
    y = Math.min(h - ch, whole(box.y, [all.height, h]));
  }
  const tilt = (part.tilt * Math.PI) / 180;
  const [cos, sin] = [Math.cos(tilt), Math.sin(tilt)];
  // How large the piece is made before it is tilted.
  const scaled = part.tilt === 0 ? size : { width: even((box.width * size.width) / piece.width), height: even((box.height * size.height) / piece.height) };
  let [ax, bx] = [(cos * size.width * cw) / scaled.width / w, (sin * size.height * cw) / scaled.width / w];
  let [ay, by] = [(-sin * size.width * ch) / scaled.height / h, (cos * size.height * ch) / scaled.height / h];
  let [cx, cy] = [(x + cw / 2) / w - (ax + bx) / 2, (y + ch / 2) / h - (ay + by) / 2];
  if (edit.flip) [ax, bx, cx] = [-ax, -bx, 1 - cx];
  for (let i = 0; i < quarters; i++) [ax, bx, cx, ay, by, cy] = [ay, by, cy, -ax, -bx, 1 - cx];
  return { ax, bx, cx, ay, by, cy };
}

/** Whether anything fades in `edit`. */
export const fading = (edit) => [edit, ...edit.parts].some(({ fadeInUs, fadeOutUs }) => fadeInUs > 0 || fadeOutUs > 0);

/**
 * The filters of the joined parts, which make them frames of the edited video. `still`: of a single one, its
 * number; `fromNumber`: of a stretch that does not begin with the video, the number of its first frame.
 */
export function videoFilters(edit, size, { still = null, fromNumber = 0 } = {}) {
  const { fpsNum, fpsDen } = size;
  const f = [still === null ? `fps=fps=${fpsNum}/${fpsDen}:start_time=0` : `setpts=PTS+${n(frameStartUs(size, still) / 1e6)}/TB`];
  if (fromNumber > 0) f.push(`setpts=PTS+${fromNumber}`);
  const seconds = (number) => n(((number - 0.5) * fpsDen) / fpsNum);
  // The clock of an export goes in frames, and `fade` takes its times by that. A still has a finer one.
  const onFrame = still === null ? undefined : (s) => (Math.round((Number(n(s)) * fpsNum) / fpsDen) * fpsDen) / fpsNum;
  eachPart(edit, (part, fromUs, untilUs) => {
    const [first, end] = [framesUntil(size, fromUs), framesUntil(size, untilUs)];
    if (first === end) return;
    const only = `:enable=gte(t\\,${seconds(first)})*lt(t\\,${seconds(end)})`;
    f.push(...fades('fade', part, fromUs / 1e6, untilUs / 1e6, onFrame).map((fade) => fade + only));
  });
  f.push(...fades('fade', edit, 0, lengthUs(edit) / 1e6, onFrame));
  return f.join(',');
}

/**
 * How much light the fades leave in frame `number` of the edited video, 0..1: the product of the factors of the `fade`
 * filters in `videoFilters`, each as FFmpeg works it out, whole frames and 16 bits.
 */
export function fadedTo(edit, size, number) {
  if (!fading(edit)) return 1;
  const frames = (us) => Math.round((Number(n(us / 1e6)) * size.fpsNum) / size.fpsDen);
  const factor = (into, startUs, lengthUs) => {
    const [from, length] = [frames(startUs), frames(lengthUs)];
    const on = length > 0 ? Math.floor(((number - from) * 65535) / length) : number > from ? 65535 : 0;
    const clipped = Math.min(65535, Math.max(0, on));
    return (into ? clipped : 65535 - clipped) / 65535;
  };
  const both = ({ fadeInUs, fadeOutUs }, fromUs, untilUs) => {
    const [into, out] = [fadeInUs, fadeOutUs].map((us) => Math.min(us, untilUs - fromUs));
    return (into > 0 ? factor(true, fromUs, into) : 1) * (out > 0 ? factor(false, untilUs - out, out) : 1);
  };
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
  f.push(...fades('afade', edit, 0, lengthUs(edit) / 1e6));
  return f.join(',');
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
    const goesOn = before.endUs === part.startUs && before.speed === part.speed && before.keepPitch === part.keepPitch;
    if (goesOn && settings[i] === settings[i - 1] && !hasFade(before) && !hasFade(part)) return null;
    if (!goesOn || part.speed !== 1) return 0; // the wave itself jumps
    return Math.min(before.fadeOutUs > 0 ? 0 : before.volume, part.fadeInUs > 0 ? 0 : part.volume);
  });
  return parts.map((part, i) => {
    const length = partLengthUs(part) / 1e6;
    const ramp = Math.min(RAMP_US / 1e6, length / 2);
    const f = fades('afade', part, 0, length);
    const [into, out] = [meeting[i] ?? null, meeting[i + 1] ?? null];
    if (into !== null && into < part.volume && part.fadeInUs === 0) f.push(`afade=t=in:d=${n(ramp)}:silence=${n(into / part.volume)}`);
    if (out !== null && out < part.volume && part.fadeOutUs === 0) f.push(`afade=t=out:st=${n(length - ramp)}:d=${n(ramp)}:silence=${n(out / part.volume)}`);
    if (own && part.volume !== 1) f.push(`volume=${n(part.volume)}`);
    return f.join(',');
  });
}

/** The parts as a job takes them, each with its filters and the one of the edit that it is `of`; `fromUs`: those left from there on in the edited video. */
export function jobParts(stream, edit, size, { fromUs = 0, scaler } = {}) {
  const sound = partAudioFilters(edit);
  let left = fromUs;
  return edit.parts.flatMap((part, i) => {
    const skip = Math.min(left, partLengthUs(part));
    left -= skip;
    const { endUs, speed, keepPitch } = part;
    const startUs = Math.round(part.startUs + skip * speed);
    if (startUs >= endUs) return [];
    const shift = skip > 0 && sound[i] !== '' ? n(skip / 1e6) : null;
    return [{
      startUs, endUs, speed, keepPitch, videoFilters: stream === null ? '' : partVideoFilters(stream, edit, part, size, scaler),
      of: part,
      audioFilters: shift === null ? sound[i] : `asetpts=PTS+${shift}/TB,${sound[i]},asetpts=PTS-${shift}/TB`,
    }];
  });
}

/** `name` filters for the fades of an edit or a part that lies between these seconds, whose own ones go through `on`. */
function fades(name, { fadeInUs, fadeOutUs }, from, until, on = (s) => s) {
  const f = [];
  const longest = until - from;
  const [into, out] = [Math.min(fadeInUs / 1e6, longest), Math.min(fadeOutUs / 1e6, longest)];
  if (into > 0) f.push(`${name}=t=in:st=${n(on(from))}:d=${n(on(into) || 1e-6)}`);
  if (out > 0) f.push(`${name}=t=out:st=${n(on(until - out))}:d=${n(on(out) || 1e-6)}`);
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
