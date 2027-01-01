// The engine as a page uses it. It knows nothing of what the page looks like; everything that takes
// time happens in workers. On a phone a single worker can take turns making stills and playing.
//
//   const engine = new Engine();
//   const media = await engine.open(file);
//   const edit = { parts: [{ startUs: 0, endUs: 2e6 }, { startUs: 5e6, endUs: 9e6, speed: 2 }], brightness: 0.1 };
//   const bitmap = await media.frame(1.5e6, { edit, maxWidth: 1280 });
//   media.play(edit, { fromUs: 1e6, onPicture });
//   const { file } = await media.export(edit, { shortSide: 720, onProgress: (p) => ..., signal });
//   const reel = engine.join({ 1: media, 2: another }); // does the same with several files, see `Engine.join`
//
// All times are microseconds. An edit is plain data; `NO_CHANGE` in edit.js lists what it may hold.

import {
  AUDIO_BIT_RATE, canvasOf, complete, completeOverlay, completeSound, editedSize, fitInside, fitShortSide, frameNumberAt, frameStartUs, framesUntil, gifSize, isSeen, lengthUs, MAX_OVERLAYS, MAX_SOUNDS, outputRate, SOUND_RATE, uprightSize, videoBitRate,
} from './edit.js';
import { coverContains, coverGrid, coverRect, coverStrength } from './cover.js';
import { MEMORY_LIMIT, reserve, storageReply, sweepPrivate } from './files.js';
import { heard } from './mix.js';
import { motionAt, motionDurs, wholeBox } from './motion.js';
import { Playback } from './playback.js';
import { mayBreakOff } from './whole.js';
import { viewAt } from './zoom.js';

// Which piece of the frame is seen when, what is covered, and where something lies that comes, goes or moves, for a page that
// shows that too: with these very numbers the pictures are made.
export { coverContains, coverGrid, coverRect, coverStrength, motionAt, motionDurs, viewAt, wholeBox };

const MAX_SAMPLES_US = 600e6; // 38 MB of samples

/** `reason`: cancelled, closed, busy, not-a-video, no-decoder, no-picture, no-sound, bad-edit, no-space, file-gone, incomplete, out-of-memory or failed. */
export class EngineError extends Error {
  constructor({ reason, code, message, outside, file, sound, atUs }) {
    super(message);
    this.name = 'EngineError';
    this.reason = reason;
    this.code = code; // FFmpeg's, where it was FFmpeg
    this.outside = outside; // 'decode', 'encode', 'draw' or 'storage', where it was the browser
    if (file !== undefined) this.file = file; // of joined ones, the number of the one that it is about
    this.sound = sound; // the number of the one among `sounds` that it was, where it was one
    this.atUs = atUs ?? null; // how far the file could be read, where reading it failed
  }
}

const cancelled = () => new EngineError({ reason: 'cancelled', message: 'Cancelled.' });
const closed = (what) => new EngineError({ reason: 'closed', message: `The ${what} is closed.` });
const checked = (work, about) => {
  try {
    return work();
  } catch (error) {
    throw error instanceof RangeError ? new EngineError({ reason: 'bad-edit', message: error.message, ...about }) : error;
  }
};

const STORAGE_MS = 30_000;
const lostOutput = () => new EngineError({ reason: 'file-gone', outside: 'storage', message: 'The exported file cannot be read.' });

// A File still reports its original size after its backing file has gone.
async function checkOutput({ file, bytes, storedIn }, signal) {
  if (!(bytes > 0) || file?.size !== bytes) throw lostOutput();
  if (storedIn !== 'private') return;
  try {
    const edges = [file.slice(0, 1), file.slice(-1)];
    const read = await storageReply(Promise.all(edges.map((part) => part.arrayBuffer())), STORAGE_MS, signal);
    if (read.every((part) => part.byteLength === 1)) return;
  } catch {
    if (signal?.aborted) throw cancelled();
  }
  throw lostOutput();
}

// A worker with calls that can be cancelled.
class Remote {
  waiting = new Map();
  last = 0;
  pinned = false;
  onCache = null;

  start() {
    this.pinned = true;
    this.spawn();
  }

  spawn() {
    if (this.worker !== undefined) return;
    this.canShare = false;
    this.worker = new Worker(new URL('./worker.js', import.meta.url), { type: 'module' });
    this.worker.onmessage = ({ data }) => {
      if (data.canShare !== undefined) this.canShare = data.canShare;
      if (data.cache) this.onCache?.(data.cache);
      const call = this.waiting.get(data.id);
      if (call === undefined) {
        // Pictures nobody waits for any more.
        for (const p of [data.result, data.progress?.bitmap, data.progress?.picture]) p?.close?.();
        return;
      }
      if (data.progress !== undefined) return call.onProgress?.(data.progress);
      if (data.error) call.reject(new EngineError(data.error));
      else call.resolve(data.result);
    };
    this.worker.onerror = (event) => this.stop({ reason: 'failed', message: event.message ?? 'The worker did not start.' });
  }

  /** `settle`: a cancelled call waits until the worker has cleaned up. */
  call(op, message, { onProgress: progress, signal, settle = false } = {}) {
    if (signal?.aborted) return Promise.reject(cancelled());
    if (this.worker === undefined) this.spawn();
    const id = ++this.last;
    return new Promise((resolve, reject) => {
      let patience;
      // Time the close and the reply, not the writes or the final flush to disk.
      // Progress reaching 1 can still be followed by more work or a retry.
      const onProgress = op === 'export' || op === 'denoiseSound' ? (info) => {
        if (info.closing === undefined) return progress?.(info);
        if (signal?.aborted) return; // cancellation has its own deadline
        if (info.closing) patience ??= setTimeout(() => this.stop(lostOutput()), STORAGE_MS);
        else {
          clearTimeout(patience);
          patience = undefined; // a different codec may now get another attempt
        }
      } : progress;
      const cancel = () => {
        clearTimeout(patience);
        this.worker.postMessage({ op: 'cancel', target: id });
        if (!settle) return this.waiting.get(id).reject(cancelled());
        // One picture is the longest it can be deaf; a worker that stays so is ended.
        patience = setTimeout(() => this.stop({ reason: 'cancelled', message: 'Cancelled.' }), 5000);
      };
      const ending = (end) => (value) => {
        this.waiting.delete(id);
        clearTimeout(patience);
        signal?.removeEventListener('abort', cancel);
        end(value);
      };
      this.waiting.set(id, { op, resolve: ending(resolve), reject: ending(reject), onProgress });
      this.worker.postMessage({ id, op, ...message });
      signal?.addEventListener('abort', cancel);
    });
  }

  /** Says something that has no answer. */
  tell(op, message) {
    this.worker?.postMessage({ op, ...message });
  }

  /** Terminates the worker when no call is in flight and it was not explicitly started (`pinned`). */
  stopIfIdle() {
    if (this.pinned || this.worker === undefined || this.waiting.size > 0) return false;
    this.worker.terminate();
    this.worker = undefined;
    return true;
  }

  stop(why) {
    this.worker?.terminate();
    this.worker = undefined;
    for (const call of [...this.waiting.values()]) call.reject(new EngineError(why));
  }
}

/**
 * Whether this browser environment has constrained tab+GPU memory (phones/tablets, low-RAM devices, or
 * coarse-pointer touch devices) and should keep only active workers resident instead of pre-warming all three workers.
 * Ignores viewport and CSS `screen` dimensions so resized or high-DPI-scaled desktop browsers keep warm workers.
 */
export function isConstrainedMemory(env = globalThis) {
  const nav = env?.navigator;
  if (nav !== undefined && nav !== null) {
    if (typeof nav.deviceMemory === 'number' && nav.deviceMemory <= 4) return true;
    if (nav.userAgentData?.mobile === true) return true;
    const ua = nav.userAgent ?? '';
    if (/Mobi|Android|iPhone|iPad|iPod/i.test(ua)) return true;
    // iPadOS Safari defaults to a desktop Macintosh UA; real Macs do not expose multi-touch.
    if (/Macintosh/i.test(ua) && typeof nav.maxTouchPoints === 'number' && nav.maxTouchPoints > 1) return true;
  }
  if (typeof env?.matchMedia === 'function' && env.matchMedia('(pointer: coarse)').matches) return true;
  return false;
}

// Keep the whole Remote together: its open files, the ids of cancelled calls and the
// handler that closes any of their pictures still on the way. Leave concurrent work alone.
function lendWorker(engine, from, to) {
  if (!engine.compact || to.pinned || from.pinned || !from.worker || !from.canShare) return;
  // The other worker may already be making thumbnails beside the borrowed one.
  if (to.worker && engine.borrowed !== from) return;
  // A still being made when the pointer comes up can finish where it began.
  for (const call of from.waiting.values()) if (call.op !== 'frame') return;
  [engine.screen, engine.player] = [engine.player, engine.screen];
}

export class Engine {
  screen = new Remote();
  player = new Remote();
  exporter = new Remote();
  last = 0;
  readyMs = 120;
  closed = false;
  denoisedPlaces = new Set();
  probeCache = {};
  soundCalibration = {};
  encoderMemory = { broken: [], preferred: {}, reorders: {} };
  playerIdleTimer = null;
  borrowed = null; // the player making stills after a stop, until it rests or plays again

  clearPlayerIdle() {
    if (this.playerIdleTimer !== null) {
      clearTimeout(this.playerIdleTimer);
      this.playerIdleTimer = null;
    }
  }

  restPlayer() {
    // The idle wait may end before the strip does. Until then, playback
    // can still take back the worker that is making stills.
    if (!this.player.worker || this.player.stopIfIdle()) this.borrowed = null;
  }

  mergeEncoderMemory(memory) {
    if (!memory) return;
    for (const key of memory.broken ?? []) if (!this.encoderMemory.broken.includes(key)) this.encoderMemory.broken.push(key);
    if (memory.preferred) Object.assign(this.encoderMemory.preferred, memory.preferred);
    if (memory.reorders) Object.assign(this.encoderMemory.reorders, memory.reorders);
  }

  mergeCache(cache) {
    if (!cache) return;
    if (cache.probeCache) Object.assign(this.probeCache, cache.probeCache);
    if (cache.soundCalibration) Object.assign(this.soundCalibration, cache.soundCalibration);
    this.mergeEncoderMemory(cache.encoderMemory);
  }

  /** `prefer`: `{ decode: 'ffmpeg', encode: 'ffmpeg' }` leaves the browser's codecs alone, `draw: 'ffmpeg'` the graphics card. */
  constructor({ prefer = {} } = {}) {
    this.prefer = prefer;
    this.compact = isConstrainedMemory();
    this.screen.onCache = this.player.onCache = this.exporter.onCache = (cache) => this.mergeCache(cache);
    sweepPrivate().catch(() => {});
  }

  /** Loads FFmpeg ahead of the first file: `{ version, license }`. */
  async load() {
    if (this.closed) throw closed('engine');
    if (!this.compact && this.prefer.encode !== 'ffmpeg') this.exporter.call('warmSound', { prefer: this.prefer, compact: this.compact }).catch(() => {});
    return this.screen.call('load', { compact: this.compact });
  }

  /**
   * Opens a video or sound file, a `File` or `Blob`. It is read piece by piece, never as a whole. One that
   * does not say how long it is may have to be gone through once, which `signal` cancels.
   */
  async open(blob, { signal } = {}) {
    if (this.closed) throw closed('engine');
    const { info, decodable, config, videoEdits, times } = await this.screen.call('open', { blob, prefer: this.prefer, compact: this.compact }, { signal });
    if (this.closed) throw closed('engine');
    if (!this.compact) {
      const draws = info.video === null ? null : { stream: info.streams[info.video], prefer: this.prefer };
      this.player.call('load', { draws, compact: this.compact }).catch(() => {}); // so that the first play starts at once; an error shows then
      if (this.prefer.encode !== 'ffmpeg') this.exporter.call('warmSound', { prefer: this.prefer, compact: this.compact }).catch(() => {});
    }
    return new Media(this, ++this.last, blob, info, decodable, config, times, videoEdits);
  }

  /**
   * Several open files as one: `{ 1: media, 2: another }`. What it gives is used like one of them, only that each part of an
   * edit says by its `file` which number it is from, and that `edit.canvas`, `{ width, height, fps }`, is what the size and
   * the frame rate of the result go by; without, that is the file of the first part. The files need not be alike: the
   * result is BT.709 with 48 kHz stereo sound, silent where a file has none. `add(3, media)` adds one more.
   */
  join(files) {
    if (this.closed) throw closed('engine');
    return new Reel(this, ++this.last, files);
  }

  /** Ends everything that runs. */
  close() {
    this.closed = true;
    this.clearPlayerIdle();
    this.playing?.stop();
    this.sound?.close();
    this.sound = undefined;
    for (const hold of this.denoisedPlaces) hold.place.letGo().catch(() => {});
    this.denoisedPlaces.clear();
    for (const remote of [this.screen, this.player, this.exporter]) remote.stop({ reason: 'cancelled', message: 'The engine is closed.' });
  }
}

/** Save this with the cuts. Change it only when video or audio times change. Before this export, it was 1. */
export const CLOCK = 2;

/** What an export can be. */
export const FORMATS = ['mp4', 'gif'];

// What only exports of one format have.
const ONLY = { mp4: ['shortSide', 'videoBitRate', 'copy'], gif: ['longSide', 'fps'] };

/** The format that the `options` of an export name, if they are ones that go with it. */
function formatOf(options) {
  const no = (message) => new EngineError({ reason: 'bad-edit', message });
  const { format = 'mp4', copy = 'auto' } = options;
  if (!FORMATS.includes(format)) throw no('format');
  for (const [other, names] of Object.entries(ONLY)) {
    const wrong = other === format ? undefined : names.find((name) => options[name] !== undefined);
    if (wrong !== undefined) throw no(`${wrong} is not for format '${format}'`);
  }
  if (copy !== 'auto' && copy !== 'never') throw no('copy');
  return format;
}

class Media {
  constructor(engine, id, blob, info, decodable, config, times, videoEdits) {
    Object.assign(this, { engine, blob, info, config, times });
    this.id = id;
    this.closing = null;
    this._loudness = undefined;
    this._peaksLoudness = null;
    this._loudnessPending = null;
    this._denoisedBlob = undefined;
    this._denoisedPlace = null;
    this._denoiseJob = null;
    this._denoisedLoudness = undefined;
    this._denoisedLoudnessPending = null;
    this._lastCopyPlan = null;
    const video = info.video === null ? null : info.streams[info.video];
    const audio = info.audio === null ? null : info.streams[info.audio];
    this.stream = video;
    this.durationUs = info.durationUs;
    /** Times of each MP4 video range on both clocks, including when its last picture left the old timeline. Empty for fewer than two ranges. */
    this.videoEdits = videoEdits;
    /** What is not there of a file that breaks off, or null: `{ fromUs, lengthUs }`, see README.md. */
    this.missing = info.missing;
    this.format = info.format;
    /** Of the whole file, in bits per second. */
    this.bitRate = info.bitRate > 0 ? info.bitRate : Math.round((blob.size * 8e6) / info.durationUs);
    /** As it is shown, upright: `{ width, height, fps, codec, bitRate }`, the last 0 where the file does not say it, or null; without `decodable` all that needs pictures fails. */
    this.video = video && {
      ...fitShortSide(uprightSize(video), 0), fps: outputRate(video).fpsNum / outputRate(video).fpsDen, codec: video.codec,
      bitRate: Math.max(0, video.bitRate), decodable: decodable.video,
    };
    /** `{ codec, sampleRate, channels }`, or null; `decodable` is false when the export will be silent. */
    this.audio = audio && { codec: audio.codec, sampleRate: audio.sampleRate, channels: audio.channels, decodable: decodable.audio };
  }

  /** Calls the worker for single pictures. It gets all there is to know of the file: it may be a new one. */
  ask(op, message, options) {
    this.check();
    const { engine } = this;
    if (op === 'frame' && engine.playing?.finished) {
      const { player } = engine;
      lendWorker(engine, player, engine.screen);
      if (engine.screen === player) engine.borrowed = player;
    }
    // A strip can outlast the press. Leave the borrowed worker free for the
    // next still and for playback when the finger comes up.
    const beside = op === 'thumbnails' && engine.borrowed === engine.screen;
    const remote = beside ? engine.player : engine.screen;
    const call = remote.call(op, { file: this.file, compact: engine.compact, ...message }, options);
    if (!beside) return call;
    return call.finally(() => {
      // The idle timer or an export may have found the strip still in progress.
      if (engine.player === remote && engine.playing?.finished && engine.playerIdleTimer === null) engine.restPlayer();
    });
  }

  get file() {
    const { id, blob, info, config, times } = this;
    return { media: id, blob, info, config, times, sound: this.audio?.decodable ?? false, prefer: this.engine.prefer };
  }

  fileFor(all) {
    return all.denoise && this._denoisedBlob ? { ...this.file, denoisedBlob: this._denoisedBlob } : this.file;
  }

  /** Acquires refcounts on OPFS denoised WAVs used by this edit so `media.close()` cannot delete them mid-play/export. */
  holdDenoised(all, extra = []) {
    const held = [];
    const seen = new Set();
    const take = (m) => {
      const hold = m?._denoisedPlace;
      if (!hold || seen.has(hold)) return;
      seen.add(hold);
      hold.acquire();
      held.push(hold);
    };
    if (all.denoise) take(this);
    for (const m of extra) take(m);
    let released = false;
    return () => {
      if (released) return;
      released = true;
      for (const hold of held) hold.release();
    };
  }

  denoiseTargets(all, extra = []) {
    const list = [];
    const seen = new Set();
    const push = (m) => {
      if (!m || seen.has(m) || !m.hasSound()) return;
      seen.add(m);
      list.push(m);
    };
    if (all.denoise && this.hasSound(all)) push(this);
    for (const m of extra) push(m);
    return list;
  }

  async ensureDenoised(all, { signal, onProgress, extra = [] } = {}) {
    await denoiseSequential(this.denoiseTargets(all, extra), { signal, onProgress });
  }

  /** `edit` as the workers get it. */
  given(edit) {
    return edit;
  }

  /** `edit` with everything it leaves out. */
  completed(edit) {
    return checked(() => complete(this.given(edit), this.durationUs));
  }

  /** Whether there is sound in what `all`, a complete edit, takes. */
  hasSound() {
    return this.audio?.decodable ?? false;
  }

  /** Whether `all`, a complete edit of it, needs `media` to be open. */
  uses(media) {
    return media === this;
  }

  check(needsPicture = false) {
    if (this.engine.closed) throw closed('engine');
    if (this.closing !== null) throw closed('file');
    if (needsPicture && !this.stream) throw new EngineError({ reason: 'no-picture', message: 'The file has no picture.' });
  }

  /** How long the edited video is. */
  lengthUs(edit = {}) {
    return lengthUs(this.completed(edit));
  }

  /**
   * The picture `atUs` into the edited video (without an edit: into the file), as an ImageBitmap no
   * larger than the box. A call overtakes the one before it, which then gives null.
   * `quick`, for while somebody drags the edge of a picture in the picture: that one is the last picture of it made
   * larger or smaller, not made anew from the film. Ask once without it when they let go.
   */
  async frame(atUs, { edit = {}, maxWidth = 1280, maxHeight = 1280, quick = false } = {}) {
    this.check(true);
    this.asked?.abort();
    const { signal } = (this.asked = new AbortController());
    try {
      return await this.ask('frame', { atUs, edit: this.given(edit), maxWidth, maxHeight, quick }, { signal });
    } catch (error) {
      if (signal.aborted) return null;
      throw error;
    }
  }

  /**
   * Small pictures for a timeline, one for each of `times`: `onPicture({ index, atUs, bitmap })` as they
   * come. Where FFmpeg has to decode, it is the key picture before that time.
   */
  async thumbnails(times, onPicture, { edit = {}, maxWidth = 320, maxHeight = 120, signal } = {}) {
    this.check(true);
    return this.ask('thumbnails', { times, edit: this.given(edit), maxWidth, maxHeight }, { onProgress: onPicture, signal });
  }

  /** The shape of the sound: the loudest of each of `count` equal stretches of the file, 0..1, as a Float32Array. */
  async peaks(count, { onProgress, signal } = {}) {
    this.check();
    if (!this.audio) throw new EngineError({ reason: 'no-sound', message: 'The file has no sound.' });
    const call = this.ask('peaks', { count }, { onProgress, signal });
    const measuring = call.then(({ loudness }) => {
      this._loudness = loudness;
      return loudness;
    });
    measuring.catch(() => {});
    this._peaksLoudness = measuring;
    try {
      return (await call).peaks;
    } finally {
      if (this._peaksLoudness === measuring) this._peaksLoudness = null;
    }
  }

  /** Denoises the file's speech track with RNNoise v0.1.1 Wasm (lazy-loaded), caching a 48 kHz WAV Blob on this Media. */
  async denoise({ onProgress, signal } = {}) {
    this.check();
    if (signal?.aborted) throw cancelled();
    if (!this.audio?.decodable) return null;
    if (this._denoisedBlob !== undefined && !this._denoisedPlace) return this._denoisedBlob;

    if (this._denoiseJob === null) {
      const job = { abort: new AbortController(), waiters: 0, listeners: new Set() };
      job.promise = (async () => {
        // Eviction may have taken the cached WAV while the source is still
        // open. Check it once for everyone waiting on this job.
        const hold = this._denoisedPlace;
        const { signal } = job.abort;
        if (hold) {
          let file;
          try {
            file = await storageReply(hold.place.file(), STORAGE_MS, signal);
            await checkOutput({ file, bytes: this._denoisedBlob.size, storedIn: 'private' }, signal);
          } catch {
            if (signal.aborted) throw cancelled();
            this._denoisedPlace = null;
            this._denoisedBlob = undefined;
            hold.release();
            file = null;
          }
          if (signal.aborted) throw cancelled();
          if (file) {
            this._denoisedBlob = file;
            this._lastCopyPlan = null;
            for (const fn of job.listeners) fn(1);
            return file;
          }
        }
        const place = await reserve('wav');
        let result;
        try {
          result = await this.ask(
            'denoiseSound',
            { target: place?.target },
            {
              signal,
              settle: true,
              onProgress: (p) => {
                for (const fn of job.listeners) fn(p);
              },
            },
          );
          if (result.storedIn === 'private') await checkOutput({ ...result, file: result.blob }, signal);
          if (signal.aborted) throw cancelled();
        } catch (error) {
          await place?.letGo();
          throw error;
        }
        if (result.storedIn === 'private' && place) {
          if (this.closing !== null || this.engine.closed) {
            await place.letGo();
            throw closed(this.engine.closed ? 'engine' : 'file');
          }
          const { engine } = this;
          const hold = {
            place,
            refs: 1,
            acquire() { this.refs++; },
            release() {
              if (--this.refs === 0) {
                engine.denoisedPlaces.delete(this);
                this.place.letGo().catch(() => {});
              }
            },
          };
          this._denoisedPlace = hold;
          engine.denoisedPlaces.add(hold);
        } else {
          await place?.letGo();
        }
        this._denoisedBlob = result.blob;
        this._lastCopyPlan = null;
        return result.blob;
      })().catch((error) => {
        if (this.engine.closed) throw closed('engine');
        if (this.closing !== null) throw closed('file');
        if (error.reason === 'no-sound') {
          this._denoisedBlob = null;
          return null;
        }
        throw error;
      }).finally(() => {
        if (this._denoiseJob === job) this._denoiseJob = null;
      });
      job.promise.catch(() => {});
      this._denoiseJob = job;
    }

    const job = this._denoiseJob;
    job.waiters++;
    if (onProgress) job.listeners.add(onProgress);
    let left = false;
    const leave = (aborted) => {
      if (left) return;
      left = true;
      if (onProgress) job.listeners.delete(onProgress);
      job.waiters--;
      if (aborted && job.waiters === 0) {
        if (this._denoiseJob === job) this._denoiseJob = null;
        job.abort.abort();
      }
    };
    if (!signal) {
      try {
        return await job.promise;
      } finally {
        leave(false);
      }
    }
    return new Promise((resolve, reject) => {
      const onAbort = () => {
        leave(true);
        reject(cancelled());
      };
      signal.addEventListener('abort', onAbort, { once: true });
      job.promise.then(
        (val) => {
          signal.removeEventListener('abort', onAbort);
          leave(false);
          resolve(val);
        },
        (err) => {
          signal.removeEventListener('abort', onAbort);
          leave(false);
          reject(err);
        },
      );
    });
  }

  /** Integrated loudness of the file in LUFS (ITU-R BS.1770-4), or null where there is no sound, less than 0.4 s, or silence. */
  async loudness({ denoise = false, signal } = {}) {
    this.check();
    if (signal?.aborted) throw cancelled();
    if (!this.audio?.decodable) return null;
    const waitShared = (pending) => {
      if (!signal) return pending;
      let onAbort;
      return new Promise((resolve, reject) => {
        onAbort = () => reject(cancelled());
        signal.addEventListener('abort', onAbort, { once: true });
        pending.then(resolve, reject);
      }).finally(() => signal.removeEventListener('abort', onAbort));
    };
    if (denoise) {
      if (this._denoisedLoudness !== undefined) return this._denoisedLoudness;
      if (this._denoisedLoudnessPending !== null) {
        try {
          return await waitShared(this._denoisedLoudnessPending);
        } catch (error) {
          if (signal?.aborted) throw error;
          this.check();
          if (this._denoisedLoudness !== undefined) return this._denoisedLoudness;
        }
      }
      const call = (async () => {
        const denoised = await this.denoise({ signal });
        if (denoised === null) {
          this._denoisedLoudness = null;
          return null;
        }
        const value = await this.ask('loudness', { blob: denoised }, { signal });
        this._denoisedLoudness = value;
        return value;
      })().catch((error) => {
        if (error.reason === 'no-sound') {
          this._denoisedLoudness = null;
          return null;
        }
        throw error;
      });
      call.catch(() => {});
      this._denoisedLoudnessPending = call;
      try {
        return await call;
      } finally {
        if (this._denoisedLoudnessPending === call) this._denoisedLoudnessPending = null;
      }
    }
    if (this._loudness !== undefined) return this._loudness;
    if (this._peaksLoudness !== null) {
      try {
        return await waitShared(this._peaksLoudness);
      } catch (error) {
        if (signal?.aborted) throw error;
        this.check();
        if (this._loudness !== undefined) return this._loudness;
      }
    }
    if (this._loudnessPending !== null) {
      try {
        return await waitShared(this._loudnessPending);
      } catch (error) {
        if (signal?.aborted) throw error;
        this.check();
        if (this._loudness !== undefined) return this._loudness;
      }
    }
    const call = this.ask('loudness', {}, { signal }).then((value) => {
      this._loudness = value;
      return value;
    }, (error) => {
      if (error.reason === 'no-sound') {
        this._loudness = null;
        return null;
      }
      throw error;
    });
    call.catch(() => {});
    this._loudnessPending = call;
    try {
      return await call;
    } finally {
      if (this._loudnessPending === call) this._loudnessPending = null;
    }
  }

  /**
   * The sound of the file from `startUs` to `endUs` as what recognizes speech takes it: a Float32Array, one channel, 16000
   * samples a second, silent where there is none. At most ten minutes at once.
   */
  async samples({ startUs = 0, endUs = this.durationUs, signal } = {}) {
    this.check();
    if (!this.audio?.decodable) throw new EngineError({ reason: this.audio ? 'no-decoder' : 'no-sound', message: 'The file has no sound that can be used.' });
    const [from, until] = [startUs, Math.min(endUs, this.durationUs)].map(Math.round);
    if (!(from >= 0 && until > from && until - from <= MAX_SAMPLES_US)) throw new EngineError({ reason: 'bad-edit', message: 'startUs to endUs is not possible' });
    return this.ask('samples', { startUs: from, endUs: until, cutShort: mayBreakOff(this) }, { signal });
  }

  /**
   * What `play`, `plan` and `export` get as `sounds`, for the workers: `[{ media, startUs, endUs, atUs, volume, fadeInUs, fadeOutUs, duck, speech, denoise }]`,
   * each a stretch of an opened file, heard from `atUs` on in the edited video beside its own sound.
   */
  under(sounds, edit) {
    const no = (reason, message, sound) => new EngineError({ reason, message, sound });
    if (!Array.isArray(sounds) || sounds.length > MAX_SOUNDS) throw no('bad-edit', 'edit.sounds is not possible');
    const all = this.completed(edit);
    return heard(sounds.map((given, index) => {
      const { media, ...sound } = given ?? {};
      if (!(media instanceof Media) || media.files !== undefined) throw no('bad-edit', `edit.sounds[${index}].media is not possible`, index);
      if (media.closing !== null) throw no('closed', 'The file is closed.', index);
      if (!media.audio?.decodable) throw no(media.audio ? 'no-decoder' : 'no-sound', 'The file has no sound that can be used.', index);
      const done = checked(() => completeSound(sound, index, media.durationUs), { sound: index });
      const blob = done.denoise && media._denoisedBlob ? media._denoisedBlob : media.blob;
      return { ...done, blob, index, cutShort: done.denoise && media._denoisedBlob ? false : mayBreakOff(media) };
    }), all);
  }

  /** Distinct `Media` entries from `sounds` that are heard in `edit` and have `denoise: true`. */
  denoiseSoundMedias(sounds, edit) {
    const list = [];
    const seen = new Set();
    const raw = sounds ?? [];
    for (const one of this.under(raw, edit)) {
      if (!one.denoise) continue;
      const media = raw[one.index]?.media;
      if (media && !seen.has(media)) {
        seen.add(media);
        list.push(media);
      }
    }
    return list;
  }

  /**
   * What `plan` and `export` get as `overlays`, for the worker: `[{ image, x, y, width, height, fromUs, untilUs }]`, each an ImageBitmap
   * or a Blob of an image file that lies on the edited video for a while, later ones on top. Those that are not seen are left out.
   */
  over(overlays, edit, size) {
    if (!Array.isArray(overlays) || overlays.length > MAX_OVERLAYS) throw new EngineError({ reason: 'bad-edit', message: 'edit.overlays is not possible' });
    if (overlays.length > 0 && !this.stream) throw new EngineError({ reason: 'no-picture', message: 'The file has no picture.' });
    const all = this.completed(edit);
    return overlays.map((given, index) => {
      const { image, ...overlay } = given ?? {};
      if (!(image instanceof Blob ? image.size > 0 : image instanceof ImageBitmap && image.width > 0)) throw new EngineError({ reason: 'bad-edit', message: `edit.overlays[${index}].image is not possible` });
      return { ...checked(() => completeOverlay(overlay, index)), image };
    }).filter((overlay) => isSeen(overlay, all, size));
  }

  /**
   * What an export would give, before it is started. `copy` says whether the pictures can go into it as they are:
   * `{ possible: true, bytes, reserveBytes, encodedUs, encodedBytes }`: a size estimate including `encodedBytes` for the
   * `encodedUs` of pictures made anew. `reserveBytes` allows more room for encoders that overshoot.
   * Neither is a hard limit. Or `{ possible: false, because }`; for `cut` also
   * `at: { part, edge, us, nearest: [before, after] }`, the first cut that needs new pictures. With `copy: 'never'`, for an
   * export that gets the same, the file is not read for that. Of a GIF nobody knows the `bytes` before: they are null.
   */
  async plan(edit = {}, options = {}) {
    this.check();
    const format = formatOf(options);
    const isGif = format === 'gif';
    const { overlays = [], copy = isGif ? 'never' : 'auto' } = options;
    const all = this.completed(edit);
    const others = isGif ? [] : this.under(options.sounds ?? [], edit);
    const size = this.sizeAs(format, edit, options);
    const places = this.over(overlays, edit, size).map(({ image, ...place }) => place); // the images themselves need not go to the worker
    const ownSound = this.hasSound(all);
    const hasSound = others.length > 0 || ownSound;
    const length = lengthUs(all);
    const { _copyPlan, _probeCache, _encoderMemory, ...how } = await this.ask('plan', { edit: this.given(edit), size, format, sound: ownSound, sounds: others, overlays: places, copy, probeCache: this.engine.probeCache, encoderMemory: this.engine.encoderMemory });
    this._lastCopyPlan = _copyPlan ?? null;
    if (_probeCache) Object.assign(this.engine.probeCache, _probeCache);
    this.engine.mergeEncoderMemory(_encoderMemory);
    const video = this.stream ? videoBitRate(size, how.encodedBy === 'browser') : 0;
    const bytes = isGif ? null : Math.round(((video + (hasSound ? AUDIO_BIT_RATE : 0)) * length) / 8e6);
    const { usage = 0, quota = 0 } = (await navigator.storage?.estimate?.().catch(() => null)) ?? {};
    const { width, height, fpsNum, fpsDen } = size;
    return { width, height, fpsNum, fpsDen, ...(isGif ? { fps: fpsNum / fpsDen } : {}), lengthUs: length, bytes, ...how, roomBytes: Math.max(MEMORY_LIMIT, quota - usage) };
  }

  /**
   * Plays the edited video from `fromUs` on, with its sound; it ends what played before. Call it in a
   * click: browsers let no page make a sound by itself. `onPicture(picture, atUs, { width, height })` gets
   * each picture when it is due, an ImageBitmap or a VideoFrame, and has to close it. Gives a `Playback`: `pause()`, `resume()`, `stop()`, `positionUs`, `state`, `done`. After a change, play again from `positionUs` or pass `takesOver: playback` to crossfade.
   * Add `shiftUs` to the old time to find the same content in the new edit, up to `sameUntilUs` in the new edit.
   */
  play(edit = {}, { takesOver, shiftUs = 0, sameUntilUs = Infinity, fromUs, maxWidth = 1280, maxHeight = 1280, sounds, onPicture, onState } = {}) {
    this.check();
    if (!Number.isFinite(shiftUs)) throw new EngineError({ reason: 'bad-edit', message: 'shiftUs' });
    if (typeof sameUntilUs !== 'number' || Number.isNaN(sameUntilUs)) throw new EngineError({ reason: 'bad-edit', message: 'sameUntilUs' });
    const others = this.under(sounds ?? [], edit);
    const { engine } = this;
    const all = this.completed(edit);
    const full = this.size(edit, 0);
    const size = { ...full, ...fitInside(full, maxWidth, maxHeight) };
    const length = lengthUs(all);
    const hasSound = this.hasSound(all);
    const last = Math.max(0, framesUntil(size, length) - 1);
    const numberAt = (us) => Math.min(last, frameNumberAt(size, us));
    const align = (us) => frameStartUs(size, numberAt(us));
    const hereUs = takesOver ? Math.max(0, Math.min(takesOver.positionUs + shiftUs, sameUntilUs, length)) : 0;
    let prior = null;
    let priorShiftUs = shiftUs;
    // Only on the same audio clock do the times of an earlier fade mean anything.
    const current = engine.playing?.context === engine.sound ? engine.playing : null;
    if (takesOver && takesOver === current && !takesOver.finished) {
      if (takesOver.moving) {
        prior = takesOver;
      } else if (takesOver.takingOver?.moving && !takesOver.takingOver.finished) {
        prior = takesOver.takingOver;
        priorShiftUs += takesOver.shiftUs;
        takesOver.abandon();
      }
    }
    if (prior && !prior.yieldMaker(sameUntilUs - priorShiftUs, length - priorShiftUs)) {
      prior.stop();
      prior = null;
      fromUs = undefined;
    } else if (!prior) {
      engine.playing?.stop();
    }
    // Decode from the estimated handoff, allowing 60 ms of overlap before the old buffer runs out.
    let startFromUs;
    if (prior) {
      const untilUs = Math.min(prior.untilUs, prior.lengthUs) + priorShiftUs;
      startFromUs = align(Math.min(hereUs + engine.readyMs * 1000, Math.max(hereUs, untilUs - 60_000)));
    } else {
      startFromUs = fromUs !== undefined ? align(fromUs) : hereUs;
    }
    engine.clearPlayerIdle();
    if (engine.compact) {
      const { screen } = engine;
      if (!prior) lendWorker(engine, screen, engine.player);
      engine.borrowed = null;
      screen.tell('rest', { keepGpu: engine.player === screen });
      engine.screen.stopIfIdle();
    } else {
      engine.screen.tell('rest', { keepGpu: true }); // the memory of single pictures is for what plays now
    }
    engine.sound ??= new AudioContext({ sampleRate: SOUND_RATE, latencyHint: 'playback' });
    const playback = ++engine.last;
    const pb = new Playback({
      context: engine.sound, fromUs: startFromUs, align, lengthUs: length, hasSound: (us) => hasSound || heard(others, all, us).length > 0, onState,
      takesOver: prior,
      loudAt: current?.loudAt,
      shiftUs: priorShiftUs,
      onReady: (ms) => { engine.readyMs = Math.max(60, Math.min(300, Math.round(ms))); },
      onPicture: onPicture && ((picture, atUs) => onPicture(picture, atUs, { width: size.width, height: size.height })),
      make: async ({ fromUs, without, ...how }) => {
        this.noCard ||= without.includes('draw'); // nor for what plays next
        const prefer = { ...engine.prefer };
        if (without.includes('decode')) prefer.decode = 'ffmpeg';
        if (this.noCard) prefer.draw = 'ffmpeg';
        const extra = this.denoiseSoundMedias(sounds, edit);
        if (all.denoise || extra.length > 0) await this.ensureDenoised(all, { signal: how.signal, extra });
        const readySounds = extra.length > 0 ? this.under(sounds ?? [], edit) : others;
        const releaseDenoised = this.holdDenoised(all, extra);
        try {
          return await engine.player.call('play', { playback, without, file: this.fileFor(all), edit: this.given(edit), size, hasSound, sounds: readySounds, fromNumber: numberAt(fromUs), prefer, compact: engine.compact }, how);
        } finally {
          releaseDenoised();
        }
      },
      tellPlayhead: (us, moving, waits = false) => engine.player.tell('playhead', { playback, us, moving, waits }),
    });
    engine.playing = pb;
    Object.assign(engine.playing, { media: this, edit: all });
    if (engine.compact) {
      const onPlayDone = () => {
        if (engine.closed || engine.playing !== pb) return;
        engine.clearPlayerIdle();
        engine.playerIdleTimer = setTimeout(() => {
          engine.playerIdleTimer = null;
          if (!engine.closed && engine.playing === pb && pb.finished) engine.restPlayer();
        }, 1400);
      };
      pb.done.then(onPlayDone, onPlayDone);
    }
    return engine.playing;
  }

  size(edit, shortSide, bitRate) {
    if (bitRate !== undefined && !(typeof bitRate === 'number' && bitRate >= 1e3 && bitRate <= 1e9)) throw new EngineError({ reason: 'bad-edit', message: 'videoBitRate' });
    if (!this.stream) return { width: 0, height: 0, fpsNum: 30, fpsDen: 1 };
    const all = this.completed(edit);
    const stream = canvasOf(all, this.stream);
    // A codec that FFmpeg does not know leaves no size either.
    if (!(stream.width > 0 && stream.height > 0)) throw new EngineError({ reason: 'no-decoder', message: 'The size of the picture is not known.' });
    return { ...fitShortSide(editedSize(stream, all), shortSide), ...outputRate(stream), ...(bitRate === undefined ? {} : { bitRate }) };
  }

  /** The size of an export with these `options`. */
  sizeAs(format, edit, { shortSide = 0, videoBitRate, longSide, fps }) {
    if (format === 'mp4') return this.size(edit, shortSide, videoBitRate);
    const full = this.size(edit, 0); // which knows whether the size is known
    if (full.width === 0) throw new EngineError({ reason: 'no-picture', message: 'The file has no picture.' });
    const all = this.completed(edit);
    return checked(() => gifSize(canvasOf(all, this.stream), all, { longSide, fps }));
  }

  /**
   * Makes the MP4. `shortSide` limits the size (720 for 720p, 0 for the file's own), `videoBitRate` is what the
   * encoder of the picture aims at, in bits per second as H.264, `handle` is a FileSystemFileHandle to write to. `onProgress({ progress, bytes, decodedBy, encodedBy })`, 0..1 and what is written so far.
   * Pictures that the edit leaves as they are go into the file without being encoded anew, where `plan` finds it
   * possible; `copy: 'never'` encodes them all the same.
   * With `format: 'gif'` it is a GIF instead, which shows for ever and has no sound; `sounds` are left out. `longSide` (480)
   * limits its size and `fps` (12) says how many pictures a second it has; the options before are not for it.
   * Gives `{ file, bytes, lengthUs, width, height, ms, copied, sound, soundBy, decodedBy, encodedBy, storedIn, fellBack, release }`,
   * `decodedBy` and `encodedBy` null for pictures that are `copied`, and `soundBy` (`'browser'`, `'ffmpeg'`, or null when sound is copied or absent).
   * `file` is good until a later export is done; `release()` removes it sooner. An export that fails or is
   * cancelled leaves nothing behind and takes nothing away. An engine makes one at a time.
   */
  async export(edit = {}, options = {}) {
    this.check();
    const format = formatOf(options);
    const isGif = format === 'gif';
    const { sounds, overlays, copy = isGif ? 'never' : 'auto', handle, onProgress, signal, sink } = options;
    const others = isGif ? [] : this.under(sounds ?? [], edit);
    const size = this.sizeAs(format, edit, options);
    const images = this.over(overlays ?? [], edit, size);
    const { engine } = this;
    if (engine.exporting) throw new EngineError({ reason: 'busy', message: 'Another export is not done yet.' });
    engine.exporting = true;
    engine.screen.tell('rest', engine.compact ? undefined : { keepGpu: true });
    try {
      return await this.exportAlone(edit, size, { format, sounds: others, rawSounds: isGif ? [] : (sounds ?? []), overlays: images, copy, handle, onProgress, signal, sink });
    } finally {
      engine.exporting = false;
      if (engine.compact) engine.exporter.stopIfIdle();
    }
  }

  async exportAlone(edit, size, { format, sounds, rawSounds = [], overlays, copy, handle, onProgress, signal, sink }) {
    const { engine } = this;
    const all = this.completed(edit);
    const place = handle || sink === 'memory' ? null : await reserve(format);
    let releaseDenoised = null;
    try {
      if (engine.closed) throw closed('engine'); // meanwhile, and nothing would end what begins now
      const extra = format !== 'gif' ? this.denoiseSoundMedias(rawSounds, edit) : [];
      const needDenoise = format !== 'gif' && (all.denoise || extra.length > 0);
      const denoiseShare = needDenoise && this.denoiseTargets(all, extra).some((m) => m._denoisedBlob === undefined) ? 0.25 : 0;
      let lastProgress = 0;
      const emitProgress = onProgress && ((info) => {
        const progress = Math.max(lastProgress, Math.min(1, info.progress ?? 0));
        lastProgress = progress;
        onProgress({ ...info, progress });
      });
      if (needDenoise) {
        await this.ensureDenoised(all, {
          signal,
          extra,
          onProgress: emitProgress && denoiseShare > 0
            ? (p) => emitProgress({ progress: p * denoiseShare, bytes: 0, decodedBy: null, encodedBy: null })
            : undefined,
        });
      }
      const readySounds = extra.length > 0 ? this.under(rawSounds, edit) : sounds;
      if (format !== 'gif') releaseDenoised = this.holdDenoised(all, extra);
      if (engine.compact) {
        engine.clearPlayerIdle();
        engine.borrowed = null;
        if (!engine.screen.stopIfIdle()) engine.screen.tell('rest');
        if (!engine.playing || engine.playing.finished) engine.player.stopIfIdle();
      } else {
        engine.screen.tell('rest', { keepGpu: true });
      }
      const rawResult = await engine.exporter.call('export', {
        file: this.fileFor(all), edit: this.given(edit), size, format, copy, sound: format !== 'gif' && this.hasSound(all), sounds: readySounds, overlays, handle, target: place?.target, sink, compact: engine.compact, cachedCopyPlan: this._lastCopyPlan, probeCache: engine.probeCache, soundCalibration: engine.soundCalibration, encoderMemory: engine.encoderMemory,
      }, {
        onProgress: emitProgress && denoiseShare > 0
          ? (info) => emitProgress({ ...info, progress: denoiseShare + (info.progress ?? 0) * (1 - denoiseShare) })
          : onProgress,
        signal,
        settle: true,
      });
      const { _probeCache, _soundCalibration, _encoderMemory, ...cleanResult } = rawResult;
      if (_probeCache) Object.assign(engine.probeCache, _probeCache);
      if (_soundCalibration) Object.assign(engine.soundCalibration, _soundCalibration);
      engine.mergeEncoderMemory(_encoderMemory);
      const temporary = cleanResult.storedIn === 'private';
      await checkOutput(cleanResult, signal);
      if (temporary && (signal?.aborted || engine.closed)) throw cancelled();
      if (!temporary) await place?.letGo();

      // Only a complete, readable file can replace the previous one. The browser may
      // clear storage during removal as well, so check again before handing it over.
      if (engine.exported) {
        await engine.exported();
        engine.exported = null;
        if (temporary) await checkOutput(cleanResult);
      }
      if (temporary) engine.exported = place.letGo;
      const release = temporary ? place.letGo : async () => {};
      return { ...cleanResult, width: size.width, height: size.height, release };
    } catch (error) {
      await place?.letGo();
      // The page may cancel while the worker's error is on its way or the file is being removed.
      if (signal?.aborted) throw cancelled();
      throw error;
    } finally {
      releaseDenoised?.();
    }
  }

  /** Ends what is made of the file, but not an export. */
  close() {
    this._lastCopyPlan = null;
    this.asked?.abort();
    const { playing } = this.engine;
    if (playing?.media.uses(this, playing.edit) || playing?.takingOver?.media.uses(this, playing.takingOver.edit)) playing.stop();
    // On a phone either worker may have kept previews of this file.
    const { screen, player, compact } = this.engine;
    this.closing ??= Promise.all((compact ? [screen, player] : [screen])
      .filter((r) => r.worker).map((r) => r.call('close', { media: this.id, compact }))).then(() => {});
    this._denoiseJob?.abort.abort();
    const hold = this._denoisedPlace;
    this._denoisedPlace = null;
    hold?.release();
    return this.closing;
  }
}

/** What `Engine.join` gives. */
class Reel extends Media {
  constructor(engine, id, files) {
    super(engine, id, null, NOTHING, {}, null);
    this.files = new Map(); // number -> media
    this.durationUs = {}; // of each
    for (const [number, media] of Object.entries(files)) this.add(Number(number), media);
    if (this.files.size === 0) throw new EngineError({ reason: 'bad-edit', message: 'There is nothing to join.' });
  }

  /** Adds an open file under a number that is not taken, or whose file was closed. */
  add(number, media) {
    this.check();
    const bad = (reason, message) => new EngineError({ reason, message: `file ${number}: ${message}`, file: number });
    if (!Number.isInteger(number) || number < 0 || (this.files.get(number)?.closing === null)) throw bad('bad-edit', 'not a number for another file');
    if (!(media instanceof Media) || media.files !== undefined || media.engine !== this.engine) throw bad('bad-edit', 'not a file that this engine opened');
    if (media.closing !== null) throw bad('closed', 'The file is closed.');
    if (!media.stream) throw bad('no-picture', 'The file has no picture.');
    this.files.set(number, media);
    this.durationUs[number] = media.durationUs;
    this.stream ??= media.stream;
    this._lastCopyPlan = null;
  }

  get file() {
    const files = [...this.files].filter(([, media]) => media.closing === null);
    return { media: this.id, files: files.map(([number, media]) => ({ number, ...media.file })), prefer: this.engine.prefer };
  }

  fileFor(all) {
    if (!all.denoise) return this.file;
    const files = [...this.files].filter(([, media]) => media.closing === null);
    return { media: this.id, files: files.map(([number, media]) => ({ number, ...media.fileFor(all) })), prefer: this.engine.prefer };
  }

  holdDenoised(all, extra = []) {
    const held = [];
    const seen = new Set();
    const take = (m) => {
      const hold = m?._denoisedPlace;
      if (!hold || seen.has(hold)) return;
      seen.add(hold);
      hold.acquire();
      held.push(hold);
    };
    if (all.denoise) {
      for (const { file } of all.parts) take(this.files.get(file));
    }
    for (const m of extra) take(m);
    let released = false;
    return () => {
      if (released) return;
      released = true;
      for (const hold of held) hold.release();
    };
  }

  denoiseTargets(all, extra = []) {
    const list = [];
    const seen = new Set();
    const push = (m) => {
      if (!m || seen.has(m) || !m.hasSound()) return;
      seen.add(m);
      list.push(m);
    };
    if (all.denoise) {
      for (const { file } of all.parts) push(this.files.get(file));
    }
    for (const m of extra) push(m);
    return list;
  }

  given(edit) {
    const { parts, over } = checked(() => complete(edit, this.durationUs));
    for (const { file } of [...parts, ...(over ?? [])]) {
      if (this.files.get(file).closing !== null) throw new EngineError({ reason: 'closed', message: `file ${file}: The file is closed.`, file });
    }
    if ((edit.canvas ?? null) !== null) return edit;
    const [{ file }] = parts;
    const { stream } = this.files.get(file);
    const { fpsNum, fpsDen } = outputRate(stream);
    return { ...edit, canvas: { ...fitShortSide(uprightSize(stream), 0), fps: fpsNum / fpsDen } };
  }

  hasSound({ parts }) {
    return parts.some(({ file }) => this.files.get(file).hasSound());
  }

  uses(media, { parts, over }) {
    return media === this || [...parts, ...(over ?? [])].some(({ file }) => this.files.get(file) === media);
  }

  /** Also for files that are closed, since their lengths are known. */
  lengthUs(edit = {}) {
    return lengthUs(checked(() => complete(edit, this.durationUs)));
  }

  peaks() {
    throw new EngineError({ reason: 'failed', message: 'Ask each file for its own.' });
  }

  loudness() {
    this.peaks();
  }

  denoise() {
    this.peaks();
  }

  samples() {
    this.peaks();
  }

  // To `close` it is to end what is made of the files together, but not an export; they stay open.
}

const NOTHING = { streams: [], video: null, audio: null, durationUs: 0, format: '', bitRate: 1, missing: null };

/** Denoises `list` of `Media` instances one at a time, reporting duration-weighted overall progress (0..1) via `onProgress`. */
async function denoiseSequential(list, { signal, onProgress } = {}) {
  const todo = list.filter((m) => m._denoisedBlob === undefined || m._denoisedPlace);
  if (todo.length === 0) {
    if (list.length > 0) onProgress?.(1);
    return;
  }
  const totalWeight = todo.reduce((sum, m) => sum + Math.max(1, m.durationUs || 0), 0);
  let doneWeight = 0;
  for (const m of todo) {
    const weight = Math.max(1, m.durationUs || 0);
    await m.denoise({
      signal,
      onProgress: onProgress ? (p) => onProgress(Math.min(1, (doneWeight + weight * p) / totalWeight)) : undefined,
    });
    doneWeight += weight;
  }
}
