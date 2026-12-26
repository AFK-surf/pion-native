// Runs FFmpeg away from the page. Messages in: { id, op, ... }; out: { id, result } or { id, error },
// and { id, progress } on the way. One worker answers what the page shows, one plays and one exports.

import { cardFor } from './card.js';
import { isWholeFile, planCopy, soundStays } from './copy.js';
import { COPY, CUT_SHORT, EOF, FfmpegError, INVALID_DATA, NO_MEMORY, NO_PICTURE, NO_SOUND } from './ffmpeg.js';
import { loadFfmpeg } from './load.js';
import { openOutput } from './files.js';
import { besideAt, besideEdit, canvasOf, complete, editedSize, fadedTo, fitInside, joinOf, outputRate, overAt, shownAt } from './edit.js';
import { decoderFor, nextEncoder, rememberBrokenEncoder, rememberGoodEncoder } from './codecs.js';
import { makeGif } from './gif.js';
import { canvasSpace, Joiner } from './join.js';
import { play } from './play.js';
import { Preview } from './preview.js';
import { samplesOf } from './samples.js';
import { warmSoundEncoder } from './sound-encoder.js';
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
const running = new Map(); // id -> { abort, medias }
const playheads = new Map(); // playback -> { us, moving, bell }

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
    return { info, decodable, config };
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

function anyReader(ff, blob) {
  // One stream without a decoder is not to hide that there is one for the other.
  for (const [video, audio] of [[true, true], [false, true], [true, false], [false, false]]) {
    try {
      return ff.openReader(blob, { video, audio, sampleRate: 48000, channels: 2 });
    } catch (error) {
      if (error.code !== NO_DECODER && (error.code !== NO_STREAM || (video && audio) || (!video && !audio))) throw error;
    }
  }
}

/** When the last packet ends, for a file that does not say how long it is, as recordings of a browser. */
async function lengthOf(ff, blob, signal) {
  const reader = anyReader(ff, blob); // another one, since `probe` may have read the first packets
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

const letGo = (opening) => opening?.then((p) => p.close(), () => {});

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
 * The picture `atUs` into the edited video, no larger than the box. One job per file and use, so that a strip of small
 * pictures and the large one do not wait for each other.
 */
async function picture(file, use, { atUs, edit, maxWidth, maxHeight, near, signal }) {
  const all = complete(edit, durations(file));
  const sources = sourcesOf(file);
  const { info: { streams, video } } = sources[0];
  const canvas = canvasOf(all, streams[video]);
  const size = { ...fitInside(editedSize(canvas, all), maxWidth, maxHeight), ...outputRate(canvas) };
  const shown = shownAt(all, size, atUs);
  const of = (what) => single(file, { near, size, signal, ...what });
  const beside = use === 'frames' ? besideAt(all, size, shown.number, ({ file: number }) => sources.find((one) => file.files === undefined || one.number === number).info.durationUs) : null;
  const over = use === 'frames' ? overAt(all, size, shown.number) : null;
  if (beside === null && over === null) return of({ use, edit: all, shown });
  // All at once, each by a Preview of its own, or they would undo what the others have ready.
  const made = await Promise.allSettled([
    of({ use, edit: all, shown }),
    beside === null || beside.shown === null ? null : of({ use: 'frames beside', edit: besideEdit(all), shown: beside.shown }),
    over && of({ use: 'frames over', edit: over.edit, size: over.size, shown: over.shown }),
  ]);
  const failed = made.find(({ status }) => status === 'rejected');
  const [played, other, above] = made.map(({ value = null }) => value);
  if (failed !== undefined || played === null) {
    for (const one of [played, other, above]) one?.close();
    if (failed !== undefined) throw failed.reason;
    return null;
  }
  const joiner = new Joiner(size, canvasSpace(streams[video], all.canvas !== null));
  let done = played;
  try {
    if (beside !== null && (beside.shown === null || other !== null)) {
      done = joiner.join(done, other, joinOf(beside.enter, shown.number, size, fadedTo(all, size, shown.number)));
    }
  } catch (error) {
    above?.close();
    throw error;
  }
  return above === null ? done : joiner.cover(done, above, { ...over.how, light: fadedTo(besideEdit(all), size, shown.number) });
}

/** One picture of one file: `shown` as `shownAt` gives it, for that `use`. */
function single(file, { use, edit, size, shown, near, signal }) {
  const source = sourcesOf(file).find((one) => file.files === undefined || one.number === shown.part.file);
  const { media } = source;
  const isBeside = use === 'frames beside' || use === 'frames over';
  const joined = edit.canvas !== null;
  if (joined) use += ' joined';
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
    const opening = (m[use] ??= ffmpeg().then(async (ff) => {
      const preview = await Preview.open(ff, source, { joined, prefer: file.prefer });
      // Once nobody looks at a transition, or at what lies on a picture, all that was for it goes.
      return Object.assign(preview, { onRest: isBeside ? letGoOf : () => closeAlone(media) });
    }));
    try {
      return await (await opening).picture({ edit, size, shown, near, signal });
    } catch (error) {
      if (error === signal.reason) throw error;
      error.number ??= source.number;
      letGoOf(); // It may never work again. The next call begins anew.
      throw error;
    }
  });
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
    const { info, decodable, config } = await outliving(async () => probe(await ffmpeg(), blob, signal));
    if (info.video !== null && !decodable.video && prefer.decode !== 'ffmpeg') {
      decodable.video = (await decoderFor(info.streams[info.video], config)) !== null;
    }
    return { info, decodable, config };
  },

  async close({ media }) {
    const m = open.get(media);
    open.delete(media);
    for (const call of running.values()) {
      if (call.medias.includes(media)) call.abort.abort(new DOMException('The file is closed.', 'AbortError'));
    }
    // Of joined ones, what was made of their files for them.
    const made = joinedOnes.filter((one) => one.reel === media).map((one) => [open.get(one.media), one.use]);
    joinedOnes = joinedOnes.filter((one) => one.media !== media && one.reel !== media);
    for (const [of, use] of made) {
      const opening = of?.[use];
      if (of) of[use] = undefined;
      await letGo(opening);
    }
    for (const p of Object.values(m ?? {})) await (await p?.catch(() => null))?.close();
  },

  async frame({ file, ...what }) {
    const bitmap = await picture(file, 'frames', what);
    if (bitmap === null) throw new FfmpegError(NO_PICTURE, 'no picture could be decoded');
    return bitmap;
  },

  async thumbnails({ file, times, edit, maxWidth, maxHeight, signal, tell }) {
    for (const [index, atUs] of times.entries()) {
      signal.throwIfAborted();
      const bitmap = await picture(file, 'thumbs', { atUs, edit, maxWidth, maxHeight, near: true, signal });
      tell({ index, atUs, bitmap }, bitmap ? [bitmap] : []);
    }
  },

  /** The loudest sample of each of `count` equal stretches of the file, 0..1. */
  peaks({ file: { blob, info }, count, signal, tell }) {
    return outliving(async () => {
      const out = new Float32Array(count);
      const ff = await ffmpeg();
      let reader;
      try {
        reader = ff.openReader(blob, { video: false, sampleRate: 8000, channels: 1 });
      } catch (error) {
        throw error.code === NO_STREAM ? new FfmpegError(NO_SOUND, 'there is no sound that says what it is') : error;
      }
      try {
        let told = performance.now();
        for (let f; (f = reader.readSound()) !== null; ) {
          const samples = new Int16Array(f.pcm.buffer, 0, f.pcm.length >> 1);
          for (let i = 0; i < samples.length; i++) {
            const at = Math.floor(((f.ptsUs + i * 125) / info.durationUs) * count);
            if (at >= 0 && at < count) out[at] = Math.max(out[at], Math.abs(samples[i]) / 32768);
          }
          if (performance.now() - told > 200) {
            tell({ peaks: out.slice(), untilUs: f.ptsUs });
            await breathe();
            signal.throwIfAborted();
            told = performance.now();
          }
        }
        return out;
      } finally {
        reader.close();
      }
    });
  },

  /** A stretch of the sound, for what recognizes speech. */
  samples({ file: { blob }, startUs, endUs, cutShort, signal }) {
    return outliving(async () => samplesOf(await ffmpeg(), { blob, cutShort }, { startUs, endUs, signal, breathe }));
  },

  async plan({ file, edit, size, format, sound = true, sounds = [], overlays = [], copy: wanted, signal }) {
    const { inputs } = await inputsFor(file, edit);
    const hasOutSound = format !== 'gif' && (sounds.length > 0 || (sound && sourcesOf(file).some((s) => s.info.audio !== null)));
    const raw = wanted === 'never'
      ? { possible: false, because: 'never', sound: hasOutSound ? 'encode' : 'none' }
      : await outliving(async () => planCopy(await ffmpeg(), { ...file, edit: complete(edit, durations(file)), size, sound, sounds, overlays, signal }));
    const { runs, inputs: copyInputs, smartDecoders, smartEncoder, ...copy } = raw;
    return { ...madeBy(inputs, format === 'gif' ? null : await outsideEncoder(size, file.prefer)), copy };
  },

  async play({ playback, file, prefer, edit, ...what }) {
    const playhead = { us: 0, moving: false };
    playheads.set(playback, playhead);
    try {
      const all = complete(edit, durations(file));
      const inputs = await inputsOf(sourcesOf(file), all, prefer);
      await naming(inputs, async () => play(await ffmpeg(), { ...what, ...inputs, prefer, edit: all, playhead }));
    } finally {
      playheads.delete(playback);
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

async function exported({ file, edit: given, size, format, copy, sound, sounds = [], overlays = [], handle, name, sink, signal, tell }) {
  const ff = await ffmpeg();
  const started = performance.now();
  const edit = complete(given, durations(file));
  let fellBack = null;
  // First without encoding anything (whole file or multi-part cut, with H.264 GOP bridges when cuts are non-keyframe),
  // then with new sound (WebCodecs AudioEncoder with FFmpeg AAC fallback), and only then with new pictures.
  const copyPlan = copy === 'auto' ? await planCopy(ff, { ...file, edit, size, sound, sounds, overlays, signal }) : { possible: false };
  const can = copyPlan.possible;
  const lossless = can && sound && sounds.length === 0 && soundStays(file, edit) ? [!copyPlan.smart && isWholeFile(file, edit) ? COPY.ALL : COPY.PARTS] : [];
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
      const output = await openOutput(handle, name, sink, format);
      try {
        const done = await copyPictures(ff, {
          blob: file.blob, info: file.info, inputs: copyPlan.inputs ?? null, output, edit, size, copy: what, sound, sounds,
          soundEncoder: useSoundEnc,
          smartRuns: copyPlan.runs ?? null, smartDecoders: copyPlan.smartDecoders ?? null, smartEncoder: copyPlan.smartEncoder ?? null,
          signal,
          onProgress: (progress) => tell({ progress, bytes: output.size, decodedBy: null, encodedBy: null }),
        });
        const made = await output.close();
        return { ...done, copied: true, encodedUs: copyPlan.encodedUs, ms: performance.now() - started, bytes: output.size, storedIn: output.kind, file: made, fellBack };
      } catch (error) {
        await output.abort();
        signal.throwIfAborted();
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
  const isGif = format === 'gif';
  const how = await inputsOf(sourcesOf(file), edit, file.prefer, { likeJoined: isGif }); // a GIF cannot say that its colours are others
  const { inputs } = how;
  let encoder = isGif || inputs[0].stream === null ? null : await outsideEncoder(size, file.prefer);
  let firstBroken = null;
  const transcodeHasOutSound = !isGif && (sounds.length > 0 || (sound && inputs.some((one) => one.info.audio !== null)));
  for (;;) {
    signal.throwIfAborted();
    const useSoundEnc = transcodeHasOutSound ? await getAudioInfo() : null;
    const output = await openOutput(handle, name, sink, format);
    try {
      const done = await naming(how, () => (isGif ? makeGif : transcode)(ff, {
        ...how, output, edit, size, sound, sounds, soundEncoder: useSoundEnc, overlays, encoder, signal,
        onProgress: (progress) => tell({ progress, bytes: output.size, ...madeBy(inputs, encoder) }),
      }));
      const made = await output.close();
      if (firstBroken !== null && encoder !== null) rememberGoodEncoder(firstBroken, encoder);
      return { ...done, copied: false, encodedUs: done.lengthUs, ms: performance.now() - started, bytes: output.size, storedIn: output.kind, file: made, fellBack };
    } catch (error) {
      await output.abort();
      signal.throwIfAborted();
      // The browser said it can and then could not: once more with FFmpeg in its place, for that file.
      const failed = error.input === undefined ? inputs : [inputs[error.input]];
      if (error.outside === 'decode' && failed.some((one) => one.decoder !== null)) for (const one of failed) one.decoder = null;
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
  if (op === 'cancel') {
    running.get(message.target)?.abort.abort(new DOMException('Cancelled.', 'AbortError'));
    return;
  }
  if (op === 'playhead') {
    const playhead = playheads.get(message.playback);
    if (playhead) Object.assign(playhead, { us: message.us, moving: message.moving });
    playhead?.bell?.ring();
    return;
  }
  if (op === 'rest') {
    for (const m of open.values()) for (const opening of Object.values(m)) opening?.then((p) => p.rest(), () => {});
    return;
  }
  const abort = new AbortController();
  if (op !== 'close') running.set(id, { abort, medias: message.file ? [message.file, ...takenBy(message)].map((one) => one.media) : [message.media] });
  try {
    const tell = (progress, move = []) => postMessage({ id, progress }, move);
    const result = await ops[op]({ ...message, signal: abort.signal, tell });
    postMessage({ id, result }, result instanceof ImageBitmap ? [result] : result instanceof Float32Array ? [result.buffer] : []);
  } catch (error) {
    const { number: file, atUs = null } = error; // `file`: of joined ones, the one that it is about
    postMessage({ id, error: { reason: reason(error), code: error.code, outside: error.outside, file, atUs, sound: error.sound, message: `${file === undefined ? '' : `file ${file}: `}${error.message}${atUs === null ? '' : `, ${(atUs / 1e6).toFixed(1)} s into it`}${error.cause ? ` (${error.cause.message})` : ''}` } });
  } finally {
    running.delete(id);
  }
};
