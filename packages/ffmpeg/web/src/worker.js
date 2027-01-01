// Runs FFmpeg away from the page. Messages in: { id, op, ... }; out: { id, result } or { id, error },
// and { id, progress } on the way. One worker answers what the page shows, one plays and one exports.

import { cardFor, hasSharedCard, releaseSharedCard } from './card.js';
import { copyPlanKey, isWholeFile, planCopy, usedSources } from './copy.js';
import { streamDenoise } from './denoise.js';
import { patchExport, planPatch } from './patch.js';
import { COPY, CUT_SHORT, EOF, FfmpegError, INVALID_DATA, NO_MEMORY, NO_PICTURE, NO_SOUND } from './ffmpeg.js';
import { loadFfmpeg } from './load.js';
import { LOUDNESS_RATE, LoudnessMeter } from './loudness.js';
import { openOutput } from './files.js';
import { atCut, besideAt, besideEdit, canvasOf, complete, editedSize, fadedTo, fitInside, joinOf, outputRate, overAt, picturesAsNeeded, shownAt, withPictures } from './edit.js';
import { decoderFor, inOrder, nextEncoder, readEncoderMemory, rememberBrokenEncoder, rememberGoodEncoder, seedEncoderMemory } from './codecs.js';
import { makeGif } from './gif.js';
import { allOf, canvasSpace, Joiner } from './join.js';
import { play } from './play.js';
import { Preview } from './preview.js';
import { samplesOf } from './samples.js';
import { readSoundCalibration, seedSoundCalibration, warmSoundEncoder } from './sound-encoder.js';
import { breathe, copyPictures, inputsOf, madeBy, outsideEncoder, transcode } from './transcode.js';
import { isCutShort, isIndexCutOff } from './whole.js';

const NO_STREAM = -10004;
const NO_DECODER = -10005;
const NO_INDEX = 'the file breaks off, and its index is not whole';
const HDR = [16, 18]; // FFmpeg's AVColorTransferCharacteristic: PQ, HLG

let loading = null;
const open = new Map(); // media -> what works on it: a Preview for each use
const MOST_JOINED = 4; // Previews of joined files at once: each may hold a decoder
let joinedOnes = []; // { media, use, reel }, the last used last
const laid = new Map(); // media, joined ones too -> `Laid`, while the last single picture of it has another one lying on it
const firsts = new Map(); // media -> a promise of when its first picture begins, once something of it is covered
const cuts = new Map(); // media -> sorted picture times, or the times on both sides of a cut
let looking = null; // at most one extra reader here, also between successive requests as a cut is dragged
const running = new Map(); // id -> { abort, medias }
const playheads = new Map(); // playback -> { us, moving, bell, ... }

// A still in flight when a phone lends this worker to playback can otherwise hold up the first pictures of the film.
// Wake it on the first tick or when playback ends, even on an error. The audio clock may be blocked until the next click.
function startFirst(head) {
  head.starting = new Promise((resolve) => {
    const timer = setTimeout(() => head.resumeStills(), 500);
    head.resumeStills = () => {
      clearTimeout(timer);
      head.starting = head.resumeStills = null;
      resolve();
    };
  });
}

function starting() {
  for (const head of playheads.values()) if (head.starting) return head.starting;
}
const GPU_IDLE_MS = 4000; // extra idle wait after REST_MS (1 s) before releasing the WebGL 2 context
const PLAY_GPU_IDLE_MS = 1000; // after playback stops, release player's WebGL 2 context once idle
let openingPreviews = 0;
const livePreviews = new Set();
let cardReleaseTimer = null;
let compactMode = false;

function cancelCardRelease() {
  if (cardReleaseTimer !== null) {
    clearTimeout(cardReleaseTimer);
    cardReleaseTimer = null;
  }
}

function allPreviewsResting() {
  if (openingPreviews > 0 || running.size > 0 || playheads.size > 0) return false;
  for (const p of livePreviews) {
    if (!p.isResting || p.asked > 0) return false;
  }
  return true;
}

function releaseIdleGpu({ clearLaid = false } = {}) {
  if (!allPreviewsResting()) return false;
  cancelCardRelease();
  if (clearLaid) {
    for (const media of [...laid.keys()]) layOn({ media }, null);
  }
  for (const p of livePreviews) p.releaseGpu();
  releaseSharedCard();
  return true;
}

function scheduleCardRelease(ms) {
  cancelCardRelease();
  if (!compactMode || !allPreviewsResting() || !hasSharedCard()) return;
  cardReleaseTimer = setTimeout(() => {
    cardReleaseTimer = null;
    releaseIdleGpu({ clearLaid: true });
  }, ms);
}

/** FFmpeg; another one when it could not be loaded or has crashed. */
async function ffmpeg() {
  for (;;) {
    const mine = (loading ??= loadFfmpeg());
    const ff = await mine.catch((error) => {
      if (loading === mine) loading = null;
      throw error;
    });
    if (ff.crash === null) return ff;
    if (loading === mine) loading = null;
  }
}

/** Does `work` once more when it only lost its FFmpeg to the crash of another call. */
async function outliving(work) {
  for (;;) {
    try {
      return await work();
    } catch (error) {
      if (!error.late) throw error;
    }
  }
}

/** What is in the file. The streams to use are found even when FFmpeg has no decoder for them. */
async function probe(ff, blob, signal) {
  let reader;
  try {
    reader = anyReader(ff, blob);
  } catch (error) {
    if (!error.cause && [INVALID_DATA, EOF, NO_STREAM].includes(error.code) && (await isIndexCutOff(blob, false))) throw new FfmpegError(CUT_SHORT, NO_INDEX);
    throw error;
  }
  try {
    const info = reader.info();
    if (info.format.includes('mp4') && (await isIndexCutOff(blob, true))) throw new FfmpegError(CUT_SHORT, NO_INDEX);
    const pick = (kind) => info.streams.find((s) => s.kind === kind && !s.attachedPicture)?.index ?? null;
    const decodable = { video: info.video !== null, audio: info.audio !== null }; // by FFmpeg
    info.video ??= pick('video');
    info.audio ??= pick('audio');
    const config = info.video === null ? null : reader.config(info.video);
    if (reader.config(info.video ?? info.audio ?? 0).lengthGuessed) info.durationUs = null;
    if (config) {
      const { matrix, fullRange, primaries, transfer } = config;
      const stream = info.streams[info.video];
      stream.onlyBrowser = !decodable.video; // nothing else can decode it
      // The pictures of HDR (HLG and PQ) are brought down to the range and the colours of others.
      Object.assign(stream, HDR.includes(transfer) ? { matrix, hdr: { primaries, transfer } } : { matrix, fullRange, primaries });
    }
    const isLengthSaid = info.durationUs !== null;
    info.durationUs ??= await lengthOf(ff, blob, signal);
    info.missing = await missingOf(reader, blob, info, isLengthSaid);
    if (info.missing?.fromUs === 0) throw new FfmpegError(CUT_SHORT, 'the file breaks off before the first picture or sound');
    if (info.missing?.fromUs) Object.assign(info, { durationUs: info.missing.fromUs, bitRate: 0 }); // the rate was worked out by the length
    const videoEdits = info.video === null ? [] : reader.videoEdits(info.video);
    // A Blob can go to each worker with the file without copying the table with every request.
    const times = info.video === null ? null : reader.pictureTimes(info.video);
    return { info, decodable, config, videoEdits, times: times && new Blob([times]) };
  } finally {
    reader.close();
  }
}

/**
 * What is not there of a file that breaks off, or null: `{ fromUs, lengthUs }`, from when on, or null where only reading
 * all of it would tell, and how long the whole was, or null. With an index the shorter of picture and sound counts.
 */
async function missingOf(reader, blob, info, isLengthSaid) {
  const configs = [info.video, info.audio].filter((index) => index !== null).map((index) => reader.config(index));
  const least = (name) => configs.reduce((us, config) => (config[name] === null ? us : Math.min(us, config[name])), Infinity);
  const fromUs = least('missingFromUs');
  const isShort = await isCutShort(blob, info.format);
  if (fromUs < Infinity) return fromUs < info.durationUs ? { fromUs, lengthUs: isShort ? null : info.durationUs } : null;
  if (!isShort) return null;
  // Between two fragments, or in the head of one: up to there all is whole. Nothing is there in the head of the first.
  if (info.format.includes('mp4')) {
    const untilUs = least('indexedUntilUs');
    return { fromUs: untilUs < Infinity ? Math.min(untilUs, info.durationUs) : 0, lengthUs: null };
  }
  return isLengthSaid ? { fromUs: null, lengthUs: info.durationUs } : { fromUs: info.durationUs, lengthUs: null };
}

function anyReader(ff, blob, probeVideo = 'sps') {
  // One stream without a decoder is not to hide that there is one for the other.
  for (const [video, audio] of [[true, true], [false, true], [true, false], [false, false]]) {
    try {
      return ff.openReader(blob, { video, audio, sampleRate: 48000, channels: 2, probeVideo });
    } catch (error) {
      if (error.code !== NO_DECODER && (error.code !== NO_STREAM || (video && audio) || (!video && !audio))) throw error;
    }
  }
}

/** When the last packet ends, for a file that does not say how long it is, as recordings of a browser. */
async function lengthOf(ff, blob, signal) {
  const reader = anyReader(ff, blob, false); // another one, since `probe` may have read the first packets
  let until = 0;
  try {
    for (let more = true; more; ) {
      const some = reader.scan();
      more = some.more;
      until = Math.max(until, some.untilUs ?? 0);
      await breathe();
      signal.throwIfAborted();
    }
  } finally {
    reader.close();
  }
  if (until === 0) throw new FfmpegError(INVALID_DATA, 'nothing in the file says a time');
  return until;
}

/** The files that a call is about: one, or those that are joined. */
const sourcesOf = (file) => file.files ?? [file];
/** Those of them that its edit takes something of: the others may be closed meanwhile. */
const takenBy = ({ file, edit }) => (file.files && edit?.parts ? file.files.filter(({ number }) => [...edit.parts, ...(edit.over ?? [])].some((part) => part.file === number)) : sourcesOf(file));
const durations = (file) => (file.files ? Object.fromEntries(file.files.map(({ number, info }) => [number, info.durationUs])) : file.info.durationUs);

function stopLooking() {
  if (!looking) return;
  const { timer, reader } = looking;
  looking = null;
  clearTimeout(timer);
  reader.close();
}

/** Keep one file open during playback, an export or a series of stills. Never share a seek with a decoder. */
function readTimes(ff, { media, blob }) {
  if (looking && (looking.media !== media || looking.ff !== ff)) stopLooking();
  looking ??= { ff, media, latest: [], reader: ff.openReader(blob, { video: false, audio: false, probeVideo: false }) };
  clearTimeout(looking.timer);
  if (!playheads.size) looking.timer = setTimeout(stopLooking, 1000);
  return looking;
}

function timesOf({ media, times }) {
  if (cuts.has(media)) return cuts.get(media);
  // Count all the sorted tables here, not just the one file a call is reading. Limit the packet caches too.
  let bytes = times?.size ?? 0;
  for (const saved of cuts.values()) bytes += saved.byteLength ?? 0;
  while (cuts.size && (cuts.size >= 8 || bytes > 8 * 1024 * 1024)) {
    const first = cuts.keys().next().value;
    bytes -= cuts.get(first).byteLength ?? 0;
    cuts.delete(first);
  }
  const found = times ? new Float64Array(new FileReaderSync().readAsArrayBuffer(times)) : new Map();
  cuts.set(media, found);
  return found;
}

/** At a still, a cut only matters within half a frame. During playback, look up only parts in use. */
function timing(ff, file, signal) {
  signal.throwIfAborted();
  const sources = new Map(sourcesOf(file).map((source) => [source.number, source]));
  const of = (part) => sources.get(file.files ? part.file : undefined);
  const nextTo = (part, atUs) => {
    signal.throwIfAborted();
    const source = of(part);
    const times = timesOf(source);
    if (times instanceof Float64Array) {
      const values = times;
      let lo = 0, hi = values.length;
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (values[mid] < atUs) lo = mid + 1;
        else hi = mid;
      }
      return { before: values[lo - 1] ?? null, after: values[lo] ?? null };
    }
    if (!times.has(atUs)) {
      const cursor = readTimes(ff, source);
      if (times.size >= 2048) times.delete(times.keys().next().value);
      try {
        times.set(atUs, cursor.reader.nextTo(source.info.video, atUs, cursor));
      } catch (error) {
        if (!(error instanceof FfmpegError) || error.cause || error.code === NO_MEMORY) throw error;
        times.set(atUs, null); // no packet times here: keep the allowance for rounding
      }
    }
    return times.get(atUs);
  };
  return { infoOf: (part) => of(part).info, nextTo };
}

async function picturesIn(ff, file, edit, signal) {
  const { infoOf, nextTo } = timing(ff, file, signal);
  try {
    let since = performance.now();
    return await withPictures(edit, infoOf, nextTo, async () => {
      if (performance.now() - since < 100) return;
      await breathe();
      signal.throwIfAborted();
      since = performance.now();
    });
  } finally {
    stopLooking();
  }
}

/** When the first picture of a file begins. */
function firstOf({ media, blob, info }) {
  if (!firsts.has(media)) {
    const first = outliving(async () => {
      const reader = (await ffmpeg()).openReader(blob, { video: false, audio: false, probeVideo: false });
      try {
        return info.video === null ? 0 : reader.firstAt(info.video);
      } finally {
        reader.close();
      }
    });
    firsts.set(media, first);
    first.catch(() => firsts.delete(media)); // the next call asks again
  }
  return firsts.get(media);
}

/**
 * `given` with everything that it leaves out. The first picture of a film is on screen from the start on, however late it begins, and is
 * the same picture wherever the film is cut: so a cover that is over before that goes on until then, and nobody else has to know.
 */
async function completed(file, given) {
  const edit = complete(given, durations(file));
  if (edit.covers === null) return edit;
  const untilUs = new Map();
  for (const source of takenBy({ file, edit })) {
    const number = file.files ? source.number : null;
    if (edit.covers.some((cover) => cover.file === number)) untilUs.set(number, (await firstOf(source)) + 1);
  }
  return { ...edit, covers: edit.covers.map((cover) => ({ ...cover, endUs: Math.max(cover.endUs, untilUs.get(cover.file) ?? 0) })) };
}

/** Of a file, or of those that are joined, the one that `shown` is of. */
const sourceOf = (file, shown) => sourcesOf(file).find((one) => file.files === undefined || one.number === shown.part.file);
/** The Preview for that use: among joined files a picture is another one than alone. */
const useOf = (use, edit) => (edit.canvas === null ? use : `${use} joined`);

const letGo = (opening) => opening?.then((p) => {
  livePreviews.delete(p);
  return p.close();
}, () => {});

/** Notes that a file is in use by those joined as `reel`, and lets go of the one that was not for longest. */
function noteJoined(media, use, reel) {
  joinedOnes = [...joinedOnes.filter((one) => one.media !== media || one.use !== use), { media, use, reel }];
  while (joinedOnes.length > MOST_JOINED) {
    const oldest = joinedOnes.shift();
    const m = open.get(oldest.media);
    letGo(m?.[oldest.use]);
    if (m) m[oldest.use] = undefined;
  }
}

/** Closes what shows a file by itself, once nobody looks at that any more and the file is among joined ones. */
function closeAlone(media) {
  const m = open.get(media);
  if (!joinedOnes.some((one) => one.media === media)) return;
  // With a canvas of its own a file is shown as joined ones are, so what lies on it then is not that of the file alone.
  if (laid.get(media)?.of.use === 'frames over') layOn({ media }, null);
  for (const use of ['frames', 'thumbs']) {
    const opening = m?.[use];
    opening?.then((p) => {
      if (!p.isResting || m[use] !== opening) return;
      m[use] = undefined;
      letGo(opening);
    }, () => {});
  }
}

/**
 * What a picture in the picture was put together from: whoever moves it asks for the same two again and again, and only
 * where it lies is new. `below` and `above` are `{ key, bitmap }` or null; `above` has `what` too, its key at any size.
 */
class Laid {
  below = null;
  above = null;
  joiner = null;

  /** `of`: `{ media, use }` of the Preview that lies on top; `medias`: of all files that it may be made of. */
  of = null;
  medias = [];

  keep(which, bitmap, about) {
    this[which]?.bitmap.close();
    this[which] = { ...about, bitmap };
  }

  /** Forgets the pictures, as when the graphics card, which may have held them, has gone. */
  clear() {
    for (const which of ['below', 'above']) {
      this[which]?.bitmap.close();
      this[which] = null;
    }
    this.joiner?.close();
    this.joiner = null;
  }
}

/** Notes what lies on the last single picture of `file`, or null; what lay there before is closed, once nobody asks for it. */
function layOn(file, of) {
  const before = laid.get(file.media);
  const lay = before?.of ?? null;
  if (of === null) {
    before?.clear();
    laid.delete(file.media);
  } else {
    if (before === undefined) laid.set(file.media, new Laid());
    // Every time: files may have been added to joined ones.
    Object.assign(laid.get(file.media), { of, medias: [file.media, ...sourcesOf(file).map(({ media }) => media)] });
  }
  if (lay !== null && !isLaid(lay)) closeResting(lay);
}

const isLaid = ({ media, use }) => [...laid.values()].some(({ of }) => of.media === media && of.use === use);

/** Closes that Preview, unless somebody still asks for its pictures. */
function closeResting({ media, use }) {
  const m = open.get(media);
  const opening = m?.[use];
  opening?.then((p) => {
    if (!p.isResting || m[use] !== opening || isLaid({ media, use })) return;
    m[use] = undefined;
    joinedOnes = joinedOnes.filter((one) => one.media !== media || one.use !== use);
    letGo(opening);
  }, () => {});
}

/**
 * The picture `atUs` into the edited video, no larger than the box. One job per file and use, so that a strip of small
 * pictures and the large one do not wait for each other.
 */
async function picture(file, use, { atUs, edit, maxWidth, maxHeight, near, quick = false, signal }) {
  const all = await completed(file, edit);
  signal.throwIfAborted();
  const sources = sourcesOf(file);
  const { info: { streams, video } } = sources[0];
  const canvas = canvasOf(all, streams[video]);
  const size = { ...fitInside(editedSize(canvas, all), maxWidth, maxHeight), ...outputRate(canvas) };
  const shown = shownAt(all, size, atUs);
  const of = (what) => single(file, { near, size, signal, ...what });
  const beside = use === 'frames' ? besideAt(all, size, shown.number) : null;
  const over = use === 'frames' ? overAt(all, size, shown.number) : null;
  const { infoOf, nextTo } = timing(await ffmpeg(), file, signal);
  for (const one of [shown, beside?.shown, over?.shown]) if (one) one.us = atCut(all, one, infoOf, nextTo);
  const top = over && { media: sourceOf(file, over.shown).media, use: useOf('frames over', over.edit) };
  if (use === 'frames') layOn(file, top);
  const space = canvasSpace(streams[video], all.canvas !== null);
  /** What is played there, with what a transition puts beside it. */
  const below = async () => {
    if (beside === null) return of({ use, edit: all, shown });
    // Both at once, each by a Preview of its own, or they would undo what the other has ready.
    const [played, other] = await allOf([
      of({ use, edit: all, shown }),
      beside.shown === null ? null : of({ use: 'frames beside', edit: besideEdit(all), shown: beside.shown }),
    ]);
    if (played === null || (beside.shown !== null && other === null)) {
      other?.close();
      return played;
    }
    return new Joiner(size, space).join(played, other, joinOf(beside.enter, shown.number, size, fadedTo(all, size, shown.number)));
  };
  if (over === null) return below();
  const how = { ...over.how, light: fadedTo(besideEdit(all), size, shown.number) };
  // Of what lies there only its size makes another picture, not the place, the corners and how much of it is seen; and of one on its
  // way where it lies in its own frame.
  const own = { ...over.shown.part, box: null, radius: null, opacity: null };
  const what = JSON.stringify([{ ...over.edit, parts: null, canvas: over.edit.canvas !== null, aspect: null, way: over.how.place ?? null }, { ...over.shown, part: own }]);
  const about = { below: { key: JSON.stringify([{ ...all, over: null }, size, shown]) }, above: { key: JSON.stringify([what, over.edit.canvas, over.edit.aspect, over.size]), what } };
  const above = () => of({ use: 'frames over', edit: over.edit, size: over.size, shown: over.shown });
  for (let isAgain = false; ; ) {
    const kept = laid.get(file.media);
    // `quick` takes what lies there at another size too, if only its shape is the same, to within the rounding to even pixels.
    const isLike = (one) => one?.what === what && Math.abs(one.bitmap.width * over.size.height - one.bitmap.height * over.size.width) <= 2 * (one.bitmap.width + one.bitmap.height + over.size.width + over.size.height);
    const isKept = (which) => kept?.[which]?.key === about[which].key || (quick && which === 'above' && isLike(kept?.above));
    const made = await allOf([isKept('below') ? undefined : below(), isKept('above') ? undefined : above()]);
    // Another call may have come meanwhile, with other pictures to keep, or the file may be closed.
    if (signal.aborted || laid.get(file.media) !== kept || kept === undefined || ['below', 'above'].some((which, i) => made[i] === undefined && !isKept(which))) {
      for (const one of made) one?.close();
      signal.throwIfAborted();
      if (laid.get(file.media) === undefined) layOn(file, top);
      continue;
    }
    if (made[0] === null || made[1] === null) { // nothing to lie on, or nothing that lies there
      made[1]?.close();
      return made[0] === undefined ? below() : made[0];
    }
    for (const [i, which] of ['below', 'above'].entries()) if (made[i]) kept.keep(which, made[i], about[which]);
    if (!kept.joiner || kept.joiner.width !== size.width || kept.joiner.height !== size.height || kept.joiner.colorSpace !== space) kept.joiner = new Joiner(size, space, () => kept.clear());
    try {
      return kept.joiner.cover(kept.below.bitmap, kept.above.bitmap, how, { keep: true });
    } catch (error) {
      kept.clear();
      if (isAgain) throw error; // the first time a picture or the canvas may have been of before the card went
      isAgain = true;
    }
  }
}

/** One picture of one file: `shown` as `shownAt` gives it, for that `use`. */
function single(file, { use, edit, size, shown, near, signal }) {
  const source = sourceOf(file, shown);
  const { media } = source;
  const [isBeside, isOver] = [use === 'frames beside', use === 'frames over'];
  const joined = edit.canvas !== null;
  use = useOf(use, edit);
  if (!open.has(media)) open.set(media, {});
  const m = open.get(media);
  return outliving(async () => {
    signal.throwIfAborted(); // the file may be closed by now
    if (joined) {
      noteJoined(media, use, file.media);
      closeAlone(media);
    }
    const letGoOf = () => {
      if (m[use] === opening) {
        m[use] = undefined;
        joinedOnes = joinedOnes.filter((one) => one.media !== media || one.use !== use);
      }
      letGo(opening);
    };
    cancelCardRelease();
    const opening = (m[use] ??= (openingPreviews++, ffmpeg().then(async (ff) => {
      const preview = await Preview.open(ff, source, { joined, prefer: file.prefer });
      livePreviews.add(preview);
      // Once nobody looks at a transition all that was for it goes, and so does what lies on a picture once none is shown
      // with it: until then somebody may make it smaller or larger, for which its picture is there.
      const ownRest = isBeside ? letGoOf : isOver ? () => closeResting({ media, use }) : () => closeAlone(media);
      return Object.assign(preview, {
        onRest: () => {
          ownRest();
          scheduleCardRelease(GPU_IDLE_MS);
        },
      });
    }).finally(() => {
      openingPreviews--;
    })));
    try {
      const preview = await opening;
      try {
        return await preview.picture({ edit, size, shown, near, signal, compact: compactMode, starting: compactMode ? starting : null });
      } finally {
        if (compactMode && playheads.size > 0) {
          preview.rest();
          preview.releaseGpu();
        }
      }
    } catch (error) {
      if (error === signal.reason) throw error;
      error.number ??= source.number;
      letGoOf(); // It may never work again. The next call begins anew.
      throw error;
    }
  });
}

function seedProbeCache(ff, probeCache) {
  if (!probeCache || typeof probeCache !== 'object') return;
  const cache = (ff._bridgeRangeCache ??= new Map());
  for (const [k, v] of Object.entries(probeCache)) {
    if (!cache.has(k)) cache.set(k, v);
  }
}

function readProbeCache(ff) {
  return ff?._bridgeRangeCache?.size ? Object.fromEntries(ff._bridgeRangeCache) : null;
}

const ops = {
  /** `draws`: `{ stream, prefer }` of what is likely to play, for which the graphics card is made ready. */
  async load({ draws }) {
    const ff = await ffmpeg();
    if (draws && draws.prefer.draw !== 'ffmpeg') cardFor(draws.stream, draws.prefer);
    return { version: ff.version(), license: ff.license() };
  },

  /** Runs the one-time AudioEncoder priming calibration in idle time without loading FFmpeg WASM. */
  async warmSound({ prefer = {}, signal } = {}) {
    if (prefer.encode === 'ffmpeg') return false;
    return (await warmSoundEncoder({ signal })) !== null;
  },

  async open({ blob, prefer, signal }) {
    const { info, decodable, config, videoEdits, times } = await outliving(async () => probe(await ffmpeg(), blob, signal));
    if (info.video !== null && !decodable.video && prefer.decode !== 'ffmpeg') {
      decodable.video = (await decoderFor(info.streams[info.video], config)) !== null;
    }
    return { info, decodable, config, videoEdits, times };
  },

  async close({ media }) {
    const m = open.get(media);
    open.delete(media);
    firsts.delete(media);
    cuts.delete(media);
    if (looking?.media === media) stopLooking();
    for (const call of running.values()) {
      if (call.medias.includes(media)) call.abort.abort(new DOMException('The file is closed.', 'AbortError'));
    }
    for (const [of, { medias }] of laid) if (medias.includes(media)) layOn({ media: of }, null);
    // Of joined ones, what was made of their files for them.
    const made = joinedOnes.filter((one) => one.reel === media).map((one) => [open.get(one.media), one.use]);
    joinedOnes = joinedOnes.filter((one) => one.media !== media && one.reel !== media);
    for (const [of, use] of made) {
      const opening = of?.[use];
      if (of) of[use] = undefined;
      await letGo(opening);
    }
    for (const p of Object.values(m ?? {})) {
      const preview = await p?.catch(() => null);
      if (preview) {
        livePreviews.delete(preview);
        await preview.close();
      }
    }
  },

  async frame({ file, ...what }) {
    if (compactMode && !file.files) {
      for (const [media, m] of open) {
        if (media === file.media) continue;
        const opening = m.frames;
        if (!opening) continue;
        const other = await opening.catch(() => null);
        if (other && other.asked === 0 && !other.isResting && m.frames === opening) {
          other.rest();
          other.releaseGpu();
        }
      }
    }
    const bitmap = await picture(file, 'frames', what);
    if (bitmap === null) throw new FfmpegError(NO_PICTURE, 'no picture could be decoded');
    return bitmap;
  },

  async thumbnails({ file, times, edit, maxWidth, maxHeight, signal, tell }) {
    try {
      for (const [index, atUs] of times.entries()) {
        signal.throwIfAborted();
        const bitmap = await picture(file, 'thumbs', { atUs, edit, maxWidth, maxHeight, near: true, signal });
        tell({ index, atUs, bitmap }, bitmap ? [bitmap] : []);
      }
    } finally {
      if (compactMode) {
        for (const { media } of sourcesOf(file)) {
          const m = open.get(media);
          for (const use of ['thumbs', 'thumbs joined']) {
            const opening = m?.[use];
            if (!opening) continue;
            const p = await opening.catch(() => null);
            if (p && p.asked === 0 && m[use] === opening) {
              p.rest();
              p.releaseGpu();
            }
          }
        }
      }
    }
  },

  /** The loudest sample of each of `count` equal stretches of the file (0..1), with BS.1770 loudness from the same pass. */
  peaks({ file: { blob, info }, count, signal, tell }) {
    return outliving(() => measureSound({ blob, info }, count, { signal, tell }));
  },

  /** Integrated loudness of the file in LUFS (ITU-R BS.1770-4), or null where silent / < 0.4 s. */
  loudness({ file: { blob, info }, blob: overrideBlob, signal }) {
    return outliving(async () => (await measureSound({ blob: overrideBlob ?? blob, info }, null, { signal })).loudness);
  },

  /** Streams the file's audio through RNNoise v0.1.1 Wasm in bounded 30 s chunks into OPFS (or memory fallback) as a 48 kHz WAV. */
  denoiseSound({ file: { blob, info }, target, compact = compactMode, signal, tell }) {
    return outliving(async () => {
      const ff = await ffmpeg();
      const srcChannels = info.audio === null ? 0 : (info.streams[info.audio]?.channels || 0);
      const wantedChannels = srcChannels === 1 ? 1 : 2;
      let job;
      try {
        job = ff.openJob(blob, null, {
          parts: [{ startUs: 0, endUs: info.durationUs, speed: 1 }],
          video: false, audio: true, decodeOutside: false, encodeOutside: true, cutShort: false,
          width: 0, height: 0, fpsNum: 0, fpsDen: 1, videoBitRate: 0, audioBitRate: 0,
          videoFilters: '', audioFilters: 'aresample=async=1:first_pts=0',
        });
      } catch (error) {
        throw error.code === NO_STREAM ? new FfmpegError(NO_SOUND, 'there is no sound that says what it is') : error;
      }
      let output;
      try {
        output = await openOutput(null, target, null, 'wav', { compact });
        const expectedSamples = Math.max(1, Math.round((Math.max(info.durationUs, 1) / 1e6) * LOUDNESS_RATE));
        await streamDenoise({
          nextPiece: () => {
            for (;;) {
              const piece = job.pullSound();
              if (piece === false) return null;
              if (piece !== null) return piece;
              job.step();
            }
          },
          numChannels: wantedChannels,
          output,
          expectedSamples,
          signal,
          onProgress: tell,
          breathe,
        });
        const wav = await finishOutput(output, tell);
        return { blob: wav, bytes: output.size, storedIn: output.kind };
      } catch (error) {
        if (output) await discardOutput(output, tell, error, signal);
        throw error;
      } finally {
        job.close();
      }
    });
  },

  /** A stretch of the sound, for what recognizes speech. */
  samples({ file: { blob }, startUs, endUs, cutShort, signal }) {
    return outliving(async () => samplesOf(await ffmpeg(), { blob, cutShort }, { startUs, endUs, signal, breathe }));
  },

  async plan({ file, edit, size, format, sound = true, sounds = [], overlays = [], copy: wanted, probeCache = null, encoderMemory = null, signal }) {
    seedEncoderMemory(encoderMemory);
    const { inputs } = await inputsFor(file, edit);
    const hasOutSound = format !== 'gif' && (sounds.length > 0 || (sound && sourcesOf(file).some((s) => s.info.audio !== null)));
    const all = await completed(file, edit);
    let outCache = null;
    const raw = wanted === 'never'
      ? { possible: false, because: 'never', sound: hasOutSound ? 'encode' : 'none' }
      : await outliving(async () => {
        const ff = await ffmpeg();
        seedProbeCache(ff, probeCache);
        const plan = await planCopy(ff, { ...file, edit: all, size, sound, sounds, overlays, signal });
        const finalPlan = plan.possible || format === 'gif' ? plan : await planPatch(ff, { ...file, edit: all, size, sound, sounds, overlays, signal }, plan);
        outCache = readProbeCache(ff);
        return finalPlan;
      });
    const { runs, inputs: copyInputs, smartDecoders, smartEncoder, smartBridgeDecode, cleanWindows, dirtySpans, patchColorSpace, ...copy } = raw;
    const encMem = readEncoderMemory();
    const cachedCopyPlan = raw.possible && wanted === 'auto' && format !== 'gif'
      ? {
        key: copyPlanKey({ file, edit: all, size, format, copy: wanted, sound, sounds, overlays, encoderMemory: encMem }),
        plan: { ...copy, runs, smartDecoders, smartEncoder, smartBridgeDecode, cleanWindows, dirtySpans, patchColorSpace },
      }
      : null;
    void copyInputs;
    return { ...madeBy(inputs, format === 'gif' ? null : await outsideEncoder(size, file.prefer)), copy, _copyPlan: cachedCopyPlan, _probeCache: outCache, _encoderMemory: encMem };
  },

  async play({ playback, without = [], file, prefer, edit, compact = compactMode, ...what }) {
    const playhead = { us: 0, moving: false };
    if (compact) startFirst(playhead);
    playheads.set(playback, playhead);
    try {
      const all = await completed(file, edit);
      const inputs = await inputsOf(sourcesOf(file), all, prefer);
      for (const one of inputs.inputs) if (without.includes(one.number)) one.decoder = null;
      // Thumbnails can have kept the preview worker busy. A fresh player can lend
      // its worker back too. Say so before the first picture: stop and the request
      // for a still can arrive together, before the reply to the cancelled play.
      if (compact && !livePreviews.size && !what.signal.aborted) {
        postMessage({ canShare: inputs.inputs.every((one) => one.decoder !== null) });
      }
      const ff = await ffmpeg();
      const { infoOf, nextTo } = timing(ff, file, what.signal);
      const cuts = picturesAsNeeded(all, infoOf, nextTo);
      await naming(inputs, async () => play(ff, { ...what, ...inputs, prefer, edit: all, playhead, compact, cuts }));
    } finally {
      playhead.resumeStills?.();
      playheads.delete(playback);
      if (!playheads.size) stopLooking();
    }
  },

  async export(what) {
    try {
      return await exported(what);
    } finally {
      for (const { image } of what.overlays ?? []) if (image instanceof ImageBitmap) image.close();
    }
  },
};

// A failed attempt must close its file too. Stop timing it before another attempt starts.
async function discardOutput(output, tell, error, signal) {
  const privateFile = output.kind === 'private';
  if (privateFile) tell({ closing: true });
  try {
    const lost = privateFile && output.wasClosed(error.cause ?? error);
    await output.abort();
    signal.throwIfAborted(); // cancellation can arrive while the worker removes a failed attempt
    if (lost) throw Object.assign(new DOMException('The temporary file was removed.', 'NotReadableError'), { outside: 'storage' });
  } finally {
    if (privateFile) tell({ closing: false });
  }
}

async function finishOutput(output, tell) {
  try {
    return await output.close(() => tell({ closing: true }));
  } catch (error) {
    if (reason(error) === 'file-gone') throw Object.assign(new Error(error.message, { cause: error }), { outside: 'storage' });
    throw error;
  }
}

async function exported({ file, edit: given, size, format, copy, sound, sounds = [], overlays = [], handle, target, sink, compact = false, cachedCopyPlan = null, probeCache = null, soundCalibration = null, encoderMemory = null, signal, tell }) {
  const ff = await ffmpeg();
  seedProbeCache(ff, probeCache);
  seedSoundCalibration(soundCalibration);
  seedEncoderMemory(encoderMemory);
  const started = performance.now();
  let edit = await completed(file, given);
  let fellBack = null;
  // First without encoding anything (whole file or multi-part cut, with H.264 GOP bridges when cuts are non-keyframe),
  // then with new sound (WebCodecs AudioEncoder with FFmpeg AAC fallback), and only then with new pictures.
  const isGif = format === 'gif';
  let copyPlan = null;
  if (copy === 'auto' && !isGif && cachedCopyPlan?.plan?.possible) {
    const wantKey = copyPlanKey({ file, edit, size, format, copy, sound, sounds, overlays, encoderMemory: readEncoderMemory() });
    if (cachedCopyPlan.key === wantKey) {
      const ref = usedSources(file, edit);
      if (ref && ref.used.length > 0) copyPlan = { ...cachedCopyPlan.plan, inputs: ref.used };
    }
  }
  if (copyPlan === null) {
    copyPlan = copy === 'auto' && !isGif ? await planCopy(ff, { ...file, edit, size, sound, sounds, overlays, signal }) : { possible: false, because: isGif ? 'gif' : 'never' };
    if (copy === 'auto' && !isGif && !copyPlan.possible) {
      copyPlan = await planPatch(ff, { ...file, edit, size, sound, sounds, overlays, signal }, copyPlan);
    }
  }
  const can = copyPlan.possible;
  const copyReason = can ? null : (copyPlan.because ?? 'changed');
  const lossless = can && copyPlan.sound === 'copy' ? [!copyPlan.smart && isWholeFile(file, edit) ? COPY.ALL : COPY.PARTS] : [];
  let audioInfo = file.prefer?.encode === 'ffmpeg' ? null : undefined;
  const getAudioInfo = async () => {
    if (audioInfo !== undefined) return audioInfo;
    audioInfo = await warmSoundEncoder({ signal });
    return audioInfo;
  };
  copyLoop: for (const what of can ? [...lossless, COPY.PICTURES] : []) {
    const copySources = copyPlan.inputs ?? sourcesOf(file);
    const copyHasOutSound = what === COPY.PICTURES && (sounds.length > 0 || (sound && copySources.some((s) => s.info.audio !== null)));
    let retryAudio = true;
    while (retryAudio) {
      retryAudio = false;
      signal.throwIfAborted();
      const useSoundEnc = copyHasOutSound ? await getAudioInfo() : null;
      const output = await openOutput(handle, target, sink, format, { reserveBytes: copyPlan.reserveBytes ?? 0, compact });
      try {
        const done = copyPlan.patch
          ? await patchExport(ff, {
            file, plan: copyPlan, output, edit, size, copy: what, sound, sounds,
            soundEncoder: useSoundEnc, overlays, compact, signal,
            onProgress: (progress) => tell({ progress, bytes: output.size, decodedBy: null, encodedBy: null }),
          })
          : await copyPictures(ff, {
            blob: file.blob, denoisedBlob: file.denoisedBlob ?? null, info: file.info, inputs: copyPlan.inputs ?? null, output, edit, size, copy: what, sound, sounds,
            soundEncoder: useSoundEnc,
            smartRuns: copyPlan.runs ?? null, smartDecoders: copyPlan.smartDecoders ?? null, smartEncoder: copyPlan.smartEncoder ?? null,
            smartBridgeDecode: copyPlan.smartBridgeDecode ?? 'browser',
            compact,
            signal,
            onProgress: (progress) => tell({ progress, bytes: output.size, decodedBy: null, encodedBy: null }),
          });
        const made = await finishOutput(output, tell);
        return { ...done, copied: true, patch: Boolean(copyPlan.patch), because: null, encodedUs: copyPlan.encodedUs, ms: performance.now() - started, bytes: output.size, storedIn: output.kind, file: made, fellBack, _probeCache: readProbeCache(ff), _soundCalibration: await readSoundCalibration(), _encoderMemory: readEncoderMemory() };
      } catch (error) {
        await discardOutput(output, tell, error, signal);
        if (error.outside === 'audio-encode' && audioInfo !== null) {
          fellBack = error.message;
          audioInfo = null;
          retryAudio = true;
          continue;
        }
        if (!error.copying) throw error;
        fellBack = error.message;
        if (error.videoCopyFailed) break copyLoop;
      }
    }
  }
  edit = await picturesIn(ff, file, edit, signal);
  const how = await inputsOf(sourcesOf(file), edit, file.prefer, { likeJoined: isGif }); // a GIF cannot say that its colours are others
  const { inputs } = how;
  let encoder = isGif || inputs[0].stream === null ? null : await inOrder(await outsideEncoder(size, file.prefer), signal);
  let preferDraw = file.prefer?.draw;
  let firstBroken = null;
  const transcodeHasOutSound = !isGif && (sounds.length > 0 || (sound && inputs.some((one) => one.info.audio !== null)));
  for (;;) {
    signal.throwIfAborted();
    const useSoundEnc = transcodeHasOutSound ? await getAudioInfo() : null;
    const output = await openOutput(handle, target, sink, format, { compact });
    try {
      const done = await naming(how, () => (isGif ? makeGif : transcode)(ff, {
        ...how, output, edit, size, prefer: { ...file.prefer, draw: preferDraw }, sound, sounds, soundEncoder: useSoundEnc, overlays, encoder, compact, signal,
        onProgress: (progress) => tell({ progress, bytes: output.size, ...madeBy(inputs, encoder) }),
      }));
      const made = await finishOutput(output, tell);
      if (firstBroken !== null && encoder !== null) rememberGoodEncoder(firstBroken, encoder);
      return { ...done, copied: false, patch: false, because: copyReason ?? (fellBack ? 'fallback' : null), encodedUs: done.lengthUs, ms: performance.now() - started, bytes: output.size, storedIn: output.kind, file: made, fellBack, _probeCache: readProbeCache(ff), _soundCalibration: await readSoundCalibration(), _encoderMemory: readEncoderMemory() };
    } catch (error) {
      await discardOutput(output, tell, error, signal);
      // The browser said it can and then could not: once more with FFmpeg in its place, for that file.
      const failed = error.input === undefined ? inputs : [inputs[error.input]];
      if (error.outside === 'draw' && preferDraw !== 'ffmpeg') preferDraw = 'ffmpeg';
      else if (error.outside === 'decode' && failed.some((one) => one.decoder !== null)) for (const one of failed) one.decoder = null;
      else if (error.outside === 'encode' && encoder !== null) {
        if (error.stalled) {
          rememberBrokenEncoder(encoder);
          firstBroken ??= encoder;
        }
        encoder = await nextEncoder(encoder);
      } else if (error.outside === 'audio-encode' && audioInfo !== null) audioInfo = null;
      else throw error;
      fellBack = error.message;
    }
  }
}

async function measureSound({ blob, info }, count, { signal, tell } = {}) {
  const out = count === null ? null : new Float32Array(count);
  const ff = await ffmpeg();
  // Match playback and export: mono duplicates to both sides (dual-mono), while 2+ channels downmix to float stereo
  // without integer attenuation so applying `-16 - loudness()` hits -16 LUFS on export.
  const srcChannels = info.audio === null ? 0 : (info.streams[info.audio]?.channels || 0);
  const wantedChannels = srcChannels === 1 ? 1 : 2;
  // What is sampled 44100 times a second is measured as it is: that is as right, and making 48000 of them takes longer than the decoding.
  const sampleRate = info.streams[info.audio]?.sampleRate === 44100 ? 44100 : LOUDNESS_RATE;
  let reader;
  try {
    reader = ff.openReader(blob, { video: false, sampleRate, channels: wantedChannels, float: true, probeVideo: false });
  } catch (error) {
    throw error.code === NO_STREAM ? new FfmpegError(NO_SOUND, 'there is no sound that says what it is') : error;
  }
  try {
    let meter = null;
    let told = performance.now();
    for (let f; (f = reader.readSound()) !== null; ) {
      const samples = new Float32Array(f.pcm.buffer, f.pcm.byteOffset, f.pcm.byteLength >> 2);
      if (meter === null || meter.channels !== f.channels || meter.sampleRate !== f.sampleRate) {
        meter = new LoudnessMeter(f.sampleRate, f.channels);
      }
      meter.pushFloat32(samples, f.samples, out, f.ptsUs, info.durationUs);
      if (performance.now() - told > 200) {
        if (out !== null && tell) tell({ peaks: out.slice(), untilUs: f.ptsUs });
        await breathe();
        signal.throwIfAborted();
        told = performance.now();
      }
    }
    return { peaks: out, loudness: meter === null ? null : meter.integrated() };
  } finally {
    reader.close();
  }
}

const inputsFor = (file, edit) => inputsOf(sourcesOf(file), complete(edit, durations(file)), file.prefer);

/** Does `work` on `inputs`; an error of one of them says its number. */
async function naming({ inputs }, work) {
  try {
    return await work();
  } catch (error) {
    if (error.input !== undefined) error.number ??= inputs[error.input]?.number;
    throw error;
  }
}

/** Why something failed, in a word that a page can turn into a sentence. */
function reason(error) {
  const cause = error.cause ?? error;
  if (error.name === 'AbortError') return 'cancelled';
  if (cause.name === 'QuotaExceededError') return 'no-space';
  if (cause.name === 'NotReadableError' || cause.name === 'NotFoundError') return 'file-gone';
  if (error.code === NO_DECODER) return 'no-decoder';
  if (error.code === NO_PICTURE) return 'no-picture';
  if (error.code === NO_SOUND) return 'no-sound';
  if (error.code === NO_MEMORY || (error instanceof RangeError && !error.message.startsWith('edit.'))) return 'out-of-memory';
  if (error.code === INVALID_DATA) return 'not-a-video';
  if (error.code === CUT_SHORT) return 'incomplete';
  return error instanceof RangeError ? 'bad-edit' : 'failed';
}

onmessage = async ({ data: { id, op, ...message } }) => {
  if (message.compact !== undefined) compactMode = Boolean(message.compact);
  if (op === 'cancel') {
    running.get(message.target)?.abort.abort(new DOMException('Cancelled.', 'AbortError'));
    return;
  }
  if (op === 'playhead') {
    const playhead = playheads.get(message.playback);
    if (playhead) Object.assign(playhead, { us: message.us, moving: message.moving, waits: message.waits });
    if (message.moving) playhead?.resumeStills?.();
    playhead?.bell?.ring();
    return;
  }
  if (op === 'rest') {
    if (!playheads.size) stopLooking();
    for (const media of [...laid.keys()]) layOn({ media }, null);
    for (const p of livePreviews) p.rest();
    for (const m of open.values()) for (const opening of Object.values(m)) opening?.then((p) => { if (!p.isResting) p.rest(); }, () => {});
    // A loan to playback keeps the canvas and shaders, not a second set of full-size textures.
    if (message.keepGpu && compactMode) {
      for (const p of livePreviews) p.releaseGpu();
    } else if (!message.keepGpu) releaseIdleGpu({ clearLaid: true });
    return;
  }
  if (op === 'frame' || op === 'play' || (op === 'thumbnails' && (message.times?.length ?? 0) > 0)) cancelCardRelease();
  const abort = new AbortController();
  if (op !== 'close') running.set(id, { abort, medias: message.file ? [message.file, ...takenBy(message)].map((one) => one.media) : [message.media] });
  try {
    const tell = (progress, move = []) => postMessage({ id, progress }, move);
    const result = await ops[op]({ ...message, signal: abort.signal, tell });
    const move = result instanceof ImageBitmap ? [result]
      : result instanceof Float32Array ? [result.buffer]
        : result?.peaks instanceof Float32Array ? [result.peaks.buffer]
          : Array.isArray(result?.channels) ? result.channels.map((c) => c.buffer) : [];
    // A browser decoder can be closed on rest. FFmpeg keeps its reference pictures
    // with the open job. Do not add a second decoder in the same heap in that case.
    const canShare = op === 'play' && !livePreviews.size ? undefined
      : compactMode && livePreviews.size > 0 && Array.from(livePreviews).every((p) => p.decoder !== null);
    postMessage({ id, result, canShare }, move);
  } catch (error) {
    const { number: file, atUs = null } = error; // `file`: of joined ones, the one that it is about
    const cache = op === 'export' || op === 'plan' ? {
      probeCache: readProbeCache(await loading?.catch(() => null)),
      soundCalibration: await readSoundCalibration(),
      encoderMemory: readEncoderMemory(),
    } : undefined;
    postMessage({ id, error: { reason: reason(error), code: error.code, outside: error.outside, file, atUs, sound: error.sound, message: `${file === undefined ? '' : `file ${file}: `}${error.message}${atUs === null ? '' : `, ${(atUs / 1e6).toFixed(1)} s into it`}${error.cause ? ` (${error.cause.message})` : ''}` }, cache });
  } finally {
    running.delete(id);
    if (op === 'play' && playheads.size === 0) scheduleCardRelease(PLAY_GPU_IDLE_MS);
    else if (op === 'close' && livePreviews.size === 0 && openingPreviews === 0) releaseIdleGpu({ clearLaid: true });
    else if (allPreviewsResting() && cardReleaseTimer === null && (livePreviews.size > 0 || hasSharedCard())) scheduleCardRelease(GPU_IDLE_MS);
  }
};
