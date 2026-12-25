// The engine as a page uses it. It knows nothing of what the page looks like; everything that takes
// time happens in workers: one for single pictures, one for playing and one for the export.
//
//   const engine = new Engine();
//   const media = await engine.open(file);
//   const edit = { parts: [{ startUs: 0, endUs: 2e6 }, { startUs: 5e6, endUs: 9e6, speed: 2 }], brightness: 0.1 };
//   const bitmap = await media.frame(1.5e6, { edit, maxWidth: 1280 });
//   media.play(edit, { fromUs: 1e6, onPicture });
//   const { file } = await media.export(edit, { shortSide: 720, onProgress: (p) => ..., signal });
//
// All times are microseconds. An edit is plain data; `NO_CHANGE` in edit.js lists what it may hold.

import {
  AUDIO_BIT_RATE, complete, editedSize, fitInside, fitShortSide, frameNumberAt, frameStartUs, framesUntil, lengthUs, outputRate, SOUND_RATE, uprightSize, videoBitRate,
} from './edit.js';
import { MEMORY_LIMIT, reserve } from './files.js';
import { Playback } from './playback.js';

/** `reason`: cancelled, closed, busy, not-a-video, no-decoder, no-picture, no-sound, bad-edit, no-space, file-gone, out-of-memory or failed. */
export class EngineError extends Error {
  constructor({ reason, code, message, outside }) {
    super(message);
    this.name = 'EngineError';
    this.reason = reason;
    this.code = code; // FFmpeg's, where it was FFmpeg
    this.outside = outside; // 'decode', 'encode' or 'draw', where it was the browser
  }
}

const cancelled = () => new EngineError({ reason: 'cancelled', message: 'Cancelled.' });
const closed = (what) => new EngineError({ reason: 'closed', message: `The ${what} is closed.` });
const checked = (work) => {
  try {
    return work();
  } catch (error) {
    throw error instanceof RangeError ? new EngineError({ reason: 'bad-edit', message: error.message }) : error;
  }
};

// A worker with calls that can be cancelled.
class Remote {
  waiting = new Map();
  last = 0;

  start() {
    this.worker = new Worker(new URL('./worker.js', import.meta.url), { type: 'module' });
    this.worker.onmessage = ({ data }) => {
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
  call(op, message, { onProgress, signal, settle = false, transfer = [] } = {}) {
    if (signal?.aborted) return Promise.reject(cancelled());
    if (this.worker === undefined) this.start();
    const id = ++this.last;
    return new Promise((resolve, reject) => {
      let patience;
      const cancel = () => {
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
      this.waiting.set(id, { resolve: ending(resolve), reject: ending(reject), onProgress });
      this.worker.postMessage({ id, op, ...message }, transfer);
      signal?.addEventListener('abort', cancel);
    });
  }

  /** Says something that has no answer. */
  tell(op, message) {
    this.worker?.postMessage({ op, ...message });
  }

  stop(why) {
    this.worker?.terminate();
    this.worker = undefined;
    for (const call of [...this.waiting.values()]) call.reject(new EngineError(why));
  }
}

export class Engine {
  screen = new Remote();
  player = new Remote();
  exporter = new Remote();
  last = 0;
  closed = false;

  /** `prefer`: `{ decode: 'ffmpeg', encode: 'ffmpeg' }` leaves the browser's codecs alone, `draw: 'ffmpeg'` the graphics card. */
  constructor({ prefer = {} } = {}) {
    this.prefer = prefer;
  }

  /** Loads FFmpeg ahead of the first file: `{ version, license }`. */
  async load() {
    if (this.closed) throw closed('engine');
    return this.screen.call('load');
  }

  /**
   * Opens a video or sound file, a `File` or `Blob`. It is read piece by piece, never as a whole. One that
   * does not say how long it is may have to be gone through once, which `signal` cancels.
   */
  async open(blob, { signal } = {}) {
    if (this.closed) throw closed('engine');
    const { info, decodable, config } = await this.screen.call('open', { blob, prefer: this.prefer }, { signal });
    if (this.closed) throw closed('engine');
    const draws = info.video === null ? null : { stream: info.streams[info.video], prefer: this.prefer };
    this.player.call('load', { draws }).catch(() => {}); // so that the first play starts at once; an error shows then
    return new Media(this, ++this.last, blob, info, decodable, config);
  }

  ensureWorklet(context) {
    if (!context.audioWorklet || typeof AudioWorkletNode === 'undefined' || context.sampleRate !== SOUND_RATE || this.prefer.sound === 'buffer') return null;
    if (this.worklet !== undefined) return this.worklet;
    const loading = context.audioWorklet
      .addModule(new URL('./audio-worklet.js', import.meta.url))
      .then(() => {
        if (this.closed || this.sound !== context) return null;
        const node = new AudioWorkletNode(context, 'pion-ffmpeg-sound', {
          numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
        });
        node.connect(context.destination);
        if (this.worklet === loading) this.worklet = node;
        return node;
      })
      .catch(() => {
        if (this.worklet === loading) this.worklet = null;
        return null;
      });
    this.worklet = loading;
    return loading;
  }

  /** Ends everything that runs. */
  close() {
    this.closed = true;
    this.playing?.stop();
    const w = this.worklet;
    this.worklet = undefined;
    if (w && typeof w.then === 'function') w.then((n) => n?.disconnect(), () => {});
    else w?.disconnect?.();
    this.sound?.close();
    this.sound = undefined;
    for (const remote of [this.screen, this.player, this.exporter]) remote.stop({ reason: 'cancelled', message: 'The engine is closed.' });
  }
}

class Media {
  constructor(engine, id, blob, info, decodable, config) {
    Object.assign(this, { engine, blob, info, config });
    this.id = id;
    this.closing = null;
    const video = info.video === null ? null : info.streams[info.video];
    const audio = info.audio === null ? null : info.streams[info.audio];
    this.stream = video;
    this.durationUs = info.durationUs;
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
    return this.engine.screen.call(op, { file: this.file, ...message }, options);
  }

  get file() {
    const { id, blob, info, config } = this;
    return { media: id, blob, info, config, prefer: this.engine.prefer };
  }

  check(needsPicture = false) {
    if (this.engine.closed) throw closed('engine');
    if (this.closing !== null) throw closed('file');
    if (needsPicture && !this.stream) throw new EngineError({ reason: 'no-picture', message: 'The file has no picture.' });
  }

  /** How long the edited video is. */
  lengthUs(edit = {}) {
    return checked(() => lengthUs(complete(edit, this.durationUs)));
  }

  /**
   * The picture `atUs` into the edited video (without an edit: into the file), as an ImageBitmap no
   * larger than the box. A call overtakes the one before it, which then gives null.
   */
  async frame(atUs, { edit = {}, maxWidth = 1280, maxHeight = 1280 } = {}) {
    this.check(true);
    this.asked?.abort();
    const { signal } = (this.asked = new AbortController());
    try {
      return await this.ask('frame', { atUs, edit, maxWidth, maxHeight }, { signal });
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
    return this.ask('thumbnails', { times, edit, maxWidth, maxHeight }, { onProgress: onPicture, signal });
  }

  /** The shape of the sound: the loudest of each of `count` equal stretches of the file, 0..1, as a Float32Array. */
  async peaks(count, { onProgress, signal } = {}) {
    this.check();
    if (!this.audio) throw new EngineError({ reason: 'no-sound', message: 'The file has no sound.' });
    return this.ask('peaks', { count }, { onProgress, signal });
  }

  /** What an export would give, before it is started. */
  async plan(edit = {}, { shortSide = 0, videoBitRate: bitRate } = {}) {
    const size = this.size(edit, shortSide, bitRate);
    const length = this.lengthUs(edit);
    const how = await this.ask('plan', { size });
    const video = this.stream ? videoBitRate(size, how.encodedBy === 'browser') : 0;
    const bytes = Math.round(((video + (this.audio?.decodable ? AUDIO_BIT_RATE : 0)) * length) / 8e6);
    const { usage = 0, quota = 0 } = (await navigator.storage?.estimate?.().catch(() => null)) ?? {};
    const { width, height, fpsNum, fpsDen } = size;
    return { width, height, fpsNum, fpsDen, lengthUs: length, bytes, ...how, roomBytes: Math.max(MEMORY_LIMIT, quota - usage) };
  }

  /**
   * Plays the edited video from `fromUs` on, with its sound; it ends what played before. Call it in a
   * click: browsers let no page make a sound by itself. `onPicture(picture, atUs, { width, height })` gets
   * each picture when it is due, an ImageBitmap or a VideoFrame (which may be at the file's full size when untouched), and has to close it. Gives a `Playback`: `pause()`, `resume()`, `stop()`, `positionUs`, `state`, `done`. To play an edit that has changed, play again from `positionUs`.
   */
  play(edit = {}, { fromUs = 0, maxWidth = 1280, maxHeight = 1280, onPicture, onState } = {}) {
    this.check();
    const { engine } = this;
    const all = checked(() => complete(edit, this.durationUs));
    const full = this.size(edit, 0);
    const size = { ...full, ...fitInside(full, maxWidth, maxHeight) };
    const length = lengthUs(all);
    const hasSound = this.audio?.decodable ?? false;
    const last = Math.max(0, framesUntil(size, length) - 1);
    const numberAt = (us) => Math.min(last, frameNumberAt(size, us));
    const align = (us) => frameStartUs(size, numberAt(us));
    engine.playing?.stop();
    engine.sound ??= new AudioContext({ sampleRate: SOUND_RATE, latencyHint: 'playback' });
    const playback = ++engine.last;
    engine.playing = new Playback({
      context: engine.sound, worklet: hasSound ? engine.ensureWorklet(engine.sound) : null, fromUs: align(fromUs), align, lengthUs: length, hasSound, onState,
      onPicture: onPicture && ((picture, atUs) => onPicture(picture, atUs, { width: size.width, height: size.height })),
      make: ({ fromUs, without, soundPort, soundGen, ...how }) => {
        this.noCard ||= without.includes('draw'); // nor for what plays next
        const prefer = { ...engine.prefer };
        if (without.includes('decode')) prefer.decode = 'ffmpeg';
        if (this.noCard) prefer.draw = 'ffmpeg';
        const transfer = soundPort ? [soundPort] : [];
        return engine.player.call('play', { playback, file: this.file, edit, size, hasSound, fromNumber: numberAt(fromUs), prefer, soundPort, soundGen }, { ...how, transfer });
      },
      tellPlayhead: (us, moving, directClosed) => engine.player.tell('playhead', { playback, us, moving, directClosed }),
    });
    engine.playing.media = this;
    return engine.playing;
  }

  size(edit, shortSide, bitRate) {
    if (bitRate !== undefined && !(typeof bitRate === 'number' && bitRate >= 1e3 && bitRate <= 1e9)) throw new EngineError({ reason: 'bad-edit', message: 'videoBitRate' });
    if (!this.stream) return { width: 0, height: 0, fpsNum: 30, fpsDen: 1 };
    const all = checked(() => complete(edit, this.durationUs));
    // A codec that FFmpeg does not know leaves no size either.
    if (!(this.stream.width > 0 && this.stream.height > 0)) throw new EngineError({ reason: 'no-decoder', message: 'The size of the picture is not known.' });
    return { ...fitShortSide(editedSize(this.stream, all), shortSide), ...outputRate(this.stream), ...(bitRate === undefined ? {} : { bitRate }) };
  }

  /**
   * Makes the MP4. `shortSide` limits the size (720 for 720p, 0 for the file's own), `videoBitRate` is what the
   * encoder of the picture aims at, in bits per second as H.264, `handle` is a FileSystemFileHandle to write to. `onProgress({ progress, decodedBy, encodedBy })`, 0..1.
   * Gives `{ file, bytes, lengthUs, width, height, ms, decodedBy, encodedBy, storedIn, fellBack, release }`.
   * `file` is good until a later export is done; `release()` removes it sooner. An export that fails or is
   * cancelled leaves nothing behind and takes nothing away. An engine makes one at a time.
   */
  async export(edit = {}, { shortSide = 0, videoBitRate, handle, onProgress, signal, sink } = {}) {
    this.check();
    const size = this.size(edit, shortSide, videoBitRate);
    const { engine } = this;
    if (engine.exporting) throw new EngineError({ reason: 'busy', message: 'Another export is not done yet.' });
    engine.exporting = true;
    try {
      return await this.exportAlone(edit, size, { handle, onProgress, signal, sink });
    } finally {
      engine.exporting = false;
    }
  }

  async exportAlone(edit, size, { handle, onProgress, signal, sink }) {
    const { engine } = this;
    const place = handle || sink === 'memory' ? null : await reserve();
    let result;
    try {
      if (engine.closed) throw closed('engine'); // meanwhile, and nothing would end what begins now
      result = await engine.exporter.call('export', {
        file: this.file, edit, size, sound: this.audio?.decodable ?? false, handle, name: place?.name, sink,
      }, { onProgress, signal, settle: true });
    } catch (error) {
      await place?.letGo();
      throw error;
    }
    if (result.storedIn !== 'private') await place?.letGo();
    const release = async () => {
      if (result.storedIn === 'private') await place.letGo();
    };
    const before = engine.exported;
    engine.exported = release;
    await before?.();
    return { ...result, width: size.width, height: size.height, release };
  }

  /** Ends what is made of the file, but not an export. */
  close() {
    this.asked?.abort();
    if (this.engine.playing?.media === this) this.engine.playing.stop();
    const { screen } = this.engine;
    this.closing ??= screen.worker === undefined ? Promise.resolve() : screen.call('close', { media: this.id });
    return this.closing;
  }
}
