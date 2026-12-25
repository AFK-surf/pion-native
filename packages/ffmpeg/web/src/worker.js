// Runs FFmpeg away from the page. Messages in: { id, op, ... }; out: { id, result } or { id, error },
// and { id, progress } on the way. One worker answers what the page shows, one plays and one exports.

import { cardFor } from './card.js';
import { isWholeFile, planCopy, soundStays } from './copy.js';
import { COPY, FfmpegError, INVALID_DATA, loadFfmpeg, NO_MEMORY, NO_PICTURE, NO_SOUND } from './ffmpeg.js';
import { openOutput } from './files.js';
import { complete } from './edit.js';
import { decoderFor, simplerEncoder } from './codecs.js';
import { play } from './play.js';
import { Preview } from './preview.js';
import { breathe, copyPictures, plan, transcode } from './transcode.js';

const NO_STREAM = -10004;
const NO_DECODER = -10005;
const HDR = [16, 18]; // FFmpeg's AVColorTransferCharacteristic: PQ, HLG

let loading = null;
const open = new Map(); // media -> what works on it: { frames, thumbs }
const running = new Map(); // id -> { abort, media }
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
  const reader = anyReader(ff, blob);
  try {
    const info = reader.info();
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
    info.durationUs ??= await lengthOf(ff, blob, signal);
    return { info, decodable, config };
  } finally {
    reader.close();
  }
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

/** One job per use, so that a strip of small pictures and the large one do not wait for each other. */
async function picture({ media, blob, info, config, prefer }, use, what) {
  if (!open.has(media)) open.set(media, {});
  const m = open.get(media);
  return outliving(async () => {
    what.signal.throwIfAborted(); // the file may be closed by now
    const opening = (m[use] ??= ffmpeg().then((ff) => Preview.open(ff, blob, info, config, prefer)));
    try {
      return await (await opening).picture(what);
    } catch (error) {
      if (error === what.signal.reason) throw error;
      // It may never work again. The next call begins anew.
      if (m[use] === opening) m[use] = undefined;
      opening.then((p) => p.close(), () => {});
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
      if (call.media === media) call.abort.abort(new DOMException('The file is closed.', 'AbortError'));
    }
    for (const p of [m?.frames, m?.thumbs]) await (await p?.catch(() => null))?.close();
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

  async plan({ file: { blob, info, config, prefer }, edit, size, signal }) {
    const how = await plan(info, config, size, prefer);
    const copy = await outliving(async () => planCopy(await ffmpeg(), { blob, info, edit: complete(edit, info.durationUs), size, signal }));
    return { decodedBy: how.decoder ? 'browser' : 'ffmpeg', encodedBy: how.encoder ? 'browser' : 'ffmpeg', copy };
  },

  async play({ playback, file: { blob, info, config }, prefer, edit, ...what }) {
    const playhead = { us: 0, moving: false };
    playheads.set(playback, playhead);
    try {
      const decoder = info.video === null || prefer.decode === 'ffmpeg' ? null : await decoderFor(info.streams[info.video], config);
      await play(await ffmpeg(), { ...what, prefer, blob, info, edit: complete(edit, info.durationUs), decoder, playhead });
    } finally {
      playheads.delete(playback);
    }
  },

  async export({ file: { blob, info, config, prefer }, edit: given, size, copy, sound, handle, name, sink, signal, tell }) {
    const ff = await ffmpeg();
    const started = performance.now();
    const edit = complete(given, info.durationUs);
    let fellBack = null;
    // First without encoding anything (whole file or multi-part cut), then with new sound, and only then with new pictures.
    const can = copy === 'auto' && (await planCopy(ff, { blob, info, edit, size, signal })).possible;
    const lossless = sound && soundStays(info, edit) ? [isWholeFile(info, edit) ? COPY.ALL : COPY.PARTS] : [];
    for (const what of can ? [...lossless, COPY.PICTURES] : []) {
      signal.throwIfAborted();
      const output = await openOutput(handle, name, sink);
      try {
        const done = await copyPictures(ff, {
          blob, output, info, edit, size, copy: what, sound, signal,
          onProgress: (progress) => tell({ progress, decodedBy: null, encodedBy: null }),
        });
        const file = await output.close();
        return { ...done, copied: true, ms: performance.now() - started, bytes: output.size, storedIn: output.kind, file, fellBack };
      } catch (error) {
        await output.abort();
        signal.throwIfAborted();
        if (!error.copying) throw error;
        fellBack = error.message;
      }
    }
    let how = await plan(info, config, size, prefer);
    for (;;) {
      signal.throwIfAborted();
      const output = await openOutput(handle, name, sink);
      try {
        const done = await transcode(ff, {
          blob, output, info, edit, size, sound, ...how, signal,
          onProgress: (progress) => tell({
            progress, decodedBy: how.decoder ? 'browser' : 'ffmpeg', encodedBy: how.encoder ? 'browser' : 'ffmpeg',
          }),
        });
        const file = await output.close();
        return { ...done, copied: false, ms: performance.now() - started, bytes: output.size, storedIn: output.kind, file, fellBack };
      } catch (error) {
        await output.abort();
        signal.throwIfAborted();
        // The browser said it can and then could not: once more with FFmpeg in its place.
        if (error.outside === 'decode' && how.decoder !== null) how = { ...how, decoder: null };
        else if (error.outside === 'encode' && how.encoder !== null) how = { ...how, encoder: error.disorder ? await simplerEncoder(how.encoder) : null };
        else throw error;
        fellBack = error.message;
      }
    }
  },
};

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
  const abort = new AbortController();
  if (op !== 'close') running.set(id, { abort, media: message.media ?? message.file?.media });
  try {
    const tell = (progress, move = []) => postMessage({ id, progress }, move);
    const result = await ops[op]({ ...message, signal: abort.signal, tell });
    postMessage({ id, result }, result instanceof ImageBitmap ? [result] : []);
  } catch (error) {
    postMessage({ id, error: { reason: reason(error), code: error.code, outside: error.outside, message: `${error.message}${error.cause ? ` (${error.cause.message})` : ''}` } });
  } finally {
    running.delete(id);
  }
};
