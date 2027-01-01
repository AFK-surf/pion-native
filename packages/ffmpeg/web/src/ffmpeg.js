// The Wasm bridge as JavaScript objects: `Reader` has the methods, options and errors of the Pion package,
// and `Job` is the transcoder of the browser build.

import { FROM, LATER_US } from './edit.js';
import { inputFile, mountFiles } from './files.js';

const NAME_CAP = 64;
const UNKNOWN = -(1n << 63n);
const KINDS = ['other', 'video', 'audio', 'subtitle'];
export const EOF = -541478725;
export const INVALID_DATA = -1094995529;
export const NO_PICTURE = -10101; // the engine's own, beyond those of the bridge
export const NO_SOUND = -10102;
export const FRAME_COUNT = -10103;
export const NO_MEMORY = -10009;
export const JOIN_OPEN = -10038;
export const CUT_SHORT = -10061;
const IO_ERROR = -29;
const READER_CELLS = 32; // of numbers for a reader; the core checks that it takes no more
const MOST_WAITING = 2; // pictures, of 12 MB each where the file is 4K
export const COPY = { NONE: 0, PICTURES: 1, ALL: 2, PARTS: 3, SMART_VIDEO: 4 };
const ENCODE_DRAWN = 4; // bit in JCFG_ENCODE: caller draws video frames on GPU outside FFmpeg filters
export const CUT = { OK: 0, NO: 1, HIDDEN: 2, LATE: 3, TIMES: 4 };

export class FfmpegError extends Error {
  constructor(code, message, cause) {
    super(message, cause ? { cause } : undefined);
    this.name = 'FfmpegError';
    this.code = code;
  }
}

/**
 * FFmpeg ended in the middle of a call, or had before this one (`late`). Its memory may be in any state, so
 * nothing more can be done with this instance; a new one is as good as ever.
 */
export class CrashError extends Error {
  constructor(cause, late, ranOut = false) {
    super('FFmpeg stopped', { cause });
    this.name = 'CrashError';
    this.late = late;
    if (ranOut) this.code = NO_MEMORY;
  }
}

export class Ffmpeg {
  crash = null; // what ended it

  constructor(core) {
    this.core = core;
    const ranOut = core._pion_ffmpeg_web_ran_out;
    for (const [name, call] of Object.entries(core)) {
      if (name[0] !== '_' || typeof call !== 'function') continue;
      const letsGo = /_(free|close)$/.test(name); // of what went with the instance
      const works = /_(reader|job|gif)_/.test(name) && !letsGo;
      const closeName = name === '_pion_ffmpeg_web_reader_open_fast'
        ? '_pion_ffmpeg_reader_close'
        : name.endsWith('_open')
          ? name.replace(/open$/, 'close')
          : null;
      core[name] = (...args) => {
        if (this.crash !== null && letsGo) return 0;
        if (this.crash !== null) throw new CrashError(this.crash, true);
        try {
          if (!works) return call(...args);
          ranOut();
          const value = call(...args);
          if (!ranOut()) return value;
          // Even if it says that all went well, something may be missing. What it opened nobody will close.
          if (closeName && value > 0) core[closeName](value);
          return typeof value === 'bigint' ? BigInt(NO_MEMORY) : NO_MEMORY;
        } catch (error) {
          this.crash = error;
          throw new CrashError(error, false, works && ranOut() !== 0);
        }
      };
    }
    this.files = mountFiles(core.FS);
    // Cells for the out parameters of a call: 16 numbers, a pointer and two names.
    this.cells = core._malloc(16 * 8 + 8 + 2 * NAME_CAP);
  }

  get heap() {
    return this.core.HEAPU8; // a new one whenever the memory grew
  }

  get memoryBytes() {
    return this.core.HEAPU8.length;
  }

  version() {
    return this.text(this.core._pion_ffmpeg_version());
  }

  license() {
    return this.text(this.core._pion_ffmpeg_license());
  }

  text(p) {
    const heap = this.heap;
    return new TextDecoder().decode(heap.slice(p, heap.indexOf(0, p)));
  }

  cell(i) {
    return Number(this.core.HEAP64[(this.cells >> 3) + i]);
  }

  /** `cell`, or null where the bridge says that it does not know. */
  known(i) {
    const v = this.core.HEAP64[(this.cells >> 3) + i];
    return v === UNKNOWN ? null : Number(v);
  }

  /** `value` when it is no failure and all went well with the `files` it worked on. */
  check(value, files = []) {
    const failures = files.map((file) => file.takeFailure());
    const which = failures.findIndex(Boolean);
    const cause = failures[which];
    if (value >= 0 && !cause) return value;
    // FFmpeg may take a file that can no longer be read for one that ends there.
    const code = value >= 0 ? IO_ERROR : Number(value);
    let message;
    if (code === FRAME_COUNT) {
      message = 'output video frame count did not match input';
    } else if (code === JOIN_OPEN && this.core._pion_ffmpeg_web_last_why && this.core._pion_ffmpeg_web_last_why(this.cells, 160) > 0) {
      message = this.text(this.cells);
    } else {
      this.core._pion_ffmpeg_strerror(code, this.cells, 256n);
      message = this.text(this.cells);
    }
    const error = new FfmpegError(code, message, cause);
    if (files[which]?.input !== undefined) error.input = files[which].input;
    throw error;
  }

  /** Calls `f(pointer, length)` with a copy of `bytes`, NUL-terminated beyond its length. */
  withBytes(bytes, f) {
    const p = this.core._malloc(bytes.length + 1);
    if (p === 0) throw new FfmpegError(NO_MEMORY, 'memory allocation failed');
    this.heap.set(bytes, p);
    this.heap[p + bytes.length] = 0;
    try {
      return f(p, BigInt(bytes.length));
    } finally {
      this.core._free(p);
    }
  }

  withNumbers(numbers, f) {
    return this.withBytes(new Uint8Array(BigInt64Array.from(numbers, (n) => (typeof n === 'bigint' ? n : BigInt(Math.round(n)))).buffer), f);
  }

  /** The buffer that the pointer cell names, copied and freed. */
  take(cell, size) {
    const p = this.core.HEAP32[cell >> 2] >>> 0; // beyond 2 GiB it would be negative
    const out = this.heap.slice(p, p + size);
    this.core._pion_ffmpeg_free(p);
    return out;
  }

  openReader(blob, options = {}) {
    const o = { video: true, audio: true, width: 0, height: 0, sampleRate: 0, channels: 0, threads: 1, upright: false, float: false, probeVideo: true, ...options };
    const file = this.files.add(inputFile(blob));
    try {
      // The options after these stay off. `upright` is for tests: here edit.js turns the pictures.
      const cfg = new Array(READER_CELLS).fill(0);
      [o.video, o.audio, o.width, o.height, o.sampleRate, o.channels, o.threads, o.upright].forEach((v, i) => { cfg[i] = Number(v); });
      cfg[11] = Number(o.float);
      const h = this.withBytes(encode(file.path), (p, n) =>
        this.withNumbers(cfg, (c) => this.check(
          o.probeVideo === false
            ? this.core._pion_ffmpeg_web_reader_open_fast(p, n, c, 0)
            : o.probeVideo === 'sps'
              ? this.core._pion_ffmpeg_web_reader_open_fast(p, n, c, 1)
              : this.core._pion_ffmpeg_reader_open(p, n, c),
          [file],
        )));
      return new Reader(this, h, file);
    } catch (error) {
      file.remove();
      throw error;
    }
  }

  /**
   * `inputs`: `{ blob, decodeOutside, sound, cutShort }` of each file, the last if it is known to lack its end; `joined`: they need not be alike, see job_open in
   * native/pion_ffmpeg_web.h. An error of one of them says which in `input`. A single file may be given as its Blob, with
   * the rest in `o`. `o.views`: the pieces that are seen, see `jobViews`; `o.covers`: what is covered, see `jobCovers`.
   */
  openJob(from, output, o) {
    const inputs = from instanceof Blob ? [{ blob: from, decodeOutside: o.decodeOutside, sound: o.audio, cutShort: o.cutShort }] : from;
    const opened = inputs.map(({ blob }, input) => Object.assign(this.files.add(inputFile(blob)), { input }));
    const target = output && this.files.add(output); // none: a preview
    const files = target ? [...opened, target] : opened;
    const [first, ...others] = opened.map((file) => file.path);
    const work = jobWork([first, target?.path ?? '', o.videoFilters, o.audioFilters, ...others], o.parts);
    const encodeOutside = Number(o.encodeOutside) | (o.encodeOutside && o.drawOutside ? ENCODE_DRAWN : 0);
    const cfg = [
      Number(inputs[0].decodeOutside), encodeOutside, Number(o.video), Number(o.audio),
      o.width, o.height, o.fpsNum, o.fpsDen, o.videoBitRate, o.audioBitRate, o.threads ?? 1, o.copy ?? COPY.NONE, o.joined ? inputs.length : 0,
      Number(o.mix ?? false), Number(inputs[0].cutShort ?? false),
      Number(o.encodeAudio ?? false), o.audioPadding ?? 0,
      ...(o.joined ? inputs.map(({ decodeOutside, sound, cutShort = false }) => Number(decodeOutside) + 2 * Number(sound) + 4 * Number(cutShort)) : []),
    ];
    let job = null;
    try {
      const h = this.withBytes(work.texts, (t, n) =>
        this.withNumbers(work.cells, (p) =>
          this.withNumbers(cfg, (c) => this.check(this.core._pion_ffmpeg_web_job_open(t, n, p, o.parts.length, c), files))));
      job = new Job(this, h, files);
      if (o.views?.length > 0) job.see(o.views);
      job.hide(o.covers ?? []);
      return job;
    } catch (error) {
      if (job !== null) this.core._pion_ffmpeg_web_job_close(job.handle);
      for (const file of files) file.remove();
      error.input ??= o.parts[0].input ?? 0;
      throw error;
    }
  }

  /**
   * How many bytes at most a file gets by the sound of `runs`, `[{ readerIdx, startUs, endUs }]` across `readers`, if that is copied, with what is
   * encoded all the same where a run begins, meets the next one or ends; null: it cannot be copied. `places`, `[{ run, from, until }]` in the order
   * of the runs, are stretches of the file of a run that the caller has counted whole: what lies in one of them is not counted again.
   */
  soundPlan(readers, runs, whole = false, places = [], byteBudget = -1) {
    if (readers.length === 0 || runs.length === 0) return null;
    const handles = readers.map((r) => r.handle);
    const cells = runs.flatMap(({ readerIdx, startUs, endUs }) => [readerIdx, Math.round(startUs), Math.round(endUs)]);
    const stretches = places.flatMap(({ run, from, until }) => [run, from, until]);
    return this.withNumbers(handles, (rp) =>
      this.withNumbers(cells, (cp) =>
        this.withNumbers(stretches, (pp) =>
          this.check(this.core._pion_ffmpeg_web_sound_plan(rp, readers.length, cp, runs.length, Number(whole), BigInt(Math.round(byteBudget)), pp, places.length, this.cells))))) === 1
      ? this.cell(0) : null;
  }

  /** A GIF of `size` that goes into `output`, see native/pion_ffmpeg_web.h. */
  openGif(output, { width, height }) {
    const file = this.files.add(output);
    try {
      const h = this.withBytes(encode(file.path), (p, n) => this.check(this.core._pion_ffmpeg_web_gif_open(p, n, width, height), [file]));
      return new Gif(this, h, file);
    } catch (error) {
      file.remove();
      throw error;
    }
  }
}

const encode = (s) => new TextEncoder().encode(s);

/** The strings and numbers of a job: `first`, then every filter that parts have of their own, once. */
function jobWork(first, parts) {
  const filters = new Map();
  const named = (text = '') => {
    if (!filters.has(text)) filters.set(text, filters.size);
    return filters.get(text);
  };
  const cells = parts.flatMap((p) => [
    p.startUs, p.endUs, p.speed * 1e6, Number(p.keepPitch ?? true), named(p.videoFilters), named(p.audioFilters), p.input ?? 0, named(p.colourFilters), p.fromUs ?? p.startUs, p.untilUs ?? p.endUs,
    named(p.viewFilters),
  ]);
  return { cells, texts: encode([...first, ...filters.keys()].map((s) => `${s}\0`).join('')) };
}

export class Reader {
  constructor(ff, handle, file) {
    Object.assign(this, { ff, handle, file });
  }

  info() {
    const { ff, handle } = this;
    const c = ff.core;
    const names = ff.cells + 136;
    const count = ff.check(c._pion_ffmpeg_reader_info(handle, ff.cells, names));
    const out = {
      format: ff.text(names),
      durationUs: ff.known(0),
      bitRate: ff.cell(1),
      video: ff.cell(2) < 0 ? null : ff.cell(2),
      audio: ff.cell(3) < 0 ? null : ff.cell(3),
      streams: [],
    };
    for (let i = 0; i < count; i++) {
      ff.check(c._pion_ffmpeg_reader_stream(handle, i, ff.cells, names, names + NAME_CAP));
      const mirrored = ff.cell(15) === 1; // left and right changed first, then turned by `rotation`
      out.streams.push({
        index: i, kind: KINDS[ff.cell(0)] ?? 'other', codec: ff.text(names), pixelFormat: ff.text(names + NAME_CAP),
        width: ff.cell(1), height: ff.cell(2), fpsNum: ff.cell(3), fpsDen: ff.cell(4), sarNum: ff.cell(5), sarDen: ff.cell(6),
        // Nothing here mirrors a picture: what is left out changes which way round it has to be turned to be upright.
        rotation: mirrored ? (360 - ff.cell(7)) % 360 : ff.cell(7), mirrored, sampleRate: ff.cell(8), channels: ff.cell(9), durationUs: ff.known(10), bitRate: ff.cell(11),
        attachedPicture: ff.cell(12) === 1, isDefault: ff.cell(13) === 1,
      });
    }
    if (out.format.includes('mp4')) {
      // As in probe(), a video only the browser can play may have no selected stream.
      const video = out.streams[out.video] ?? out.streams.find(s => s.kind === 'video' && !s.attachedPicture);
      const clock = video && this.videoClock(video.index);
      if (clock?.fpsNum) Object.assign(video, { fpsNum: clock.fpsNum, fpsDen: clock.fpsDen });
    }
    return out;
  }

  /** Video edits of an MP4, including where earlier releases placed them. */
  videoEdits(index) {
    return this.videoClock(index)?.ranges ?? [];
  }

  // The old origin and export rate come from the same probe, once per video.
  videoClock(index) {
    if (this.clock?.index === index) return this.clock;
    const { ff } = this;
    const n = ff.core._pion_ffmpeg_web_reader_edits(this.handle, index, ff.cells, ff.cells + 8);
    const data = n > 0 && ff.take(ff.cells, n * 32);
    ff.check(n, [this.file]);
    if (!n) return null;
    const t = new Float64Array(data.buffer);
    const ranges = [];
    for (let i = 0; i < t.length; i += 4) {
      ranges.push({ startUs: t[i], previousFirstUs: t[i + 1], firstUs: t[i + 2], previousUntilUs: Number.isNaN(t[i + 3]) ? null : t[i + 3] });
    }
    this.clock = { index, ranges, fpsNum: ff.cell(1), fpsDen: ff.cell(2) };
    return this.clock;
  }

  /** What a decoder outside FFmpeg has to know about a stream. */
  config(index) {
    const { ff } = this;
    const at = ff.cells + 128;
    const n = Number(ff.check(ff.core._pion_ffmpeg_web_reader_config(this.handle, index, at, ff.cells)));
    const [profile, level, depth, primaries, transfer, guessed, matrix, full] = [0, 1, 2, 3, 4, 5, 6, 7].map((i) => ff.cell(i));
    return { profile, level, depth, primaries, transfer, lengthGuessed: guessed === 1, matrix, fullRange: full === 1, missingFromUs: ff.known(8), indexedUntilUs: ff.known(9), severalRanges: ff.cell(10) === 1, hidden: ff.cell(11) === 1, rangesStandAlone: ff.cell(12) === 1, description: n > 0 ? ff.take(at, n) : null };
  }

  /**
   * When the next packets end, from the start of the file; some at a time: `{ untilUs, more }`, where
   * `untilUs` is null when none of them says a time.
   */
  scan() {
    const { ff } = this;
    const more = ff.check(ff.core._pion_ffmpeg_web_reader_scan(this.handle, ff.cells), [this.file]) === 1;
    return { untilUs: ff.known(0), more };
  }

  /**
   * Whether stream `index` can be cut `atUs` without encoding; `edge`: 0 end, 1 first start, 2 later start. `decodedUs` is when the first picture
   * is decoded of what begins there, or, where it cannot be cut, at the nearest place that would do (the later one for a start, the earlier one for
   * an end); null: nothing begins there. `place` is where in the file that picture lies: what is decoded before it lies before that, all else from
   * there on; null: nothing begins there, or the container does not tell.
   */
  cut(index, atUs, edge) {
    const { ff } = this;
    const answer = ff.check(ff.core._pion_ffmpeg_web_reader_cut(this.handle, index, BigInt(Math.round(atUs)), edge, ff.cells), [this.file]);
    return { answer, nearest: [ff.known(0), ff.known(1)], decodedUs: ff.known(2), place: ff.known(3) };
  }

  /** The presentation times already in the file's index, in order, or null if only the packets can tell. */
  pictureTimes(index) {
    const { ff } = this;
    const n = ff.check(ff.core._pion_ffmpeg_web_reader_times(this.handle, index, ff.cells));
    if (!n) return null;
    const times = new Float64Array(ff.take(ff.cells, n * 8).buffer);
    // Usually just the B pictures need to move back past a reference picture.
    // Bound the work even when the index is in no particular order.
    let moved = 0;
    for (let i = 1; i < n; i++) {
      const us = times[i];
      if (us >= times[i - 1]) continue;
      let j = i;
      while (j && times[j - 1] > us) {
        times[j] = times[j - 1];
        j--;
      }
      times[j] = us;
      moved += i - j;
      if (moved > n) return times.sort();
    }
    return times;
  }

  /**
   * When the last picture of video stream `index` before `atUs` is shown, and the first one from then on (null: there is none):
   * `{ before, after }`, or null where that cannot be told from what lies near. The first of all is the first key picture: nobody can make
   * those that a film has before it.
   */
  nextTo(index, atUs, cursor = null) {
    const { ff } = this;
    const at = (ff.cells >> 3) + 3;
    const n = cursor?.latest?.length ?? -1;
    if (cursor) {
      if (n > 0) ff.core.HEAP64.set(cursor.latest, at);
      cursor.latest = null; // seek again on failure
    }
    const isKnown = ff.check(ff.core._pion_ffmpeg_web_reader_next_to(this.handle, index, BigInt(Math.round(atUs)), n, ff.cells), [this.file]) === 1;
    if (cursor && isKnown && ff.cell(2)) cursor.latest = ff.core.HEAP64.slice(at, at + ff.cell(2));
    return isKnown ? { before: ff.known(0), after: ff.known(1) } : null;
  }

  /**
   * From when until when that picture of video stream `index` is on screen in the file which is there `atUs`, `{ fromUs, untilUs }`. The
   * first of all is from the start on, however late it begins. Where that cannot be told, there may be one for all of the time.
   */
  stayAt(index, atUs) {
    let near = this.nextTo(index, atUs + 1);
    const fromUs = near?.before ?? 0;
    if (near !== null && near.before === null && near.after !== null) near = this.nextTo(index, near.after + 1);
    return { fromUs, untilUs: near?.after ?? Infinity };
  }

  /** When the first picture of video stream `index` begins, or 0 where that cannot be told. */
  firstAt(index) {
    const near = this.nextTo(index, 1);
    return near === null || near.before !== null ? 0 : (near.after ?? 0);
  }

  /**
   * How many bytes at most an MP4 gets by what is decoded of stream `index` in `[startUs, endUs)`, or null where the file has no index of all its
   * packets. A stretch so short that its start and its end meet the same picture has none of its own: 0. Where it begins may not be known (null, a
   * packet without a time).
   */
  bytes(index, startUs, endUs) {
    if (startUs === null || endUs === null) return null;
    if (endUs <= startUs) return 0;
    const { ff } = this;
    const n = Number(ff.core._pion_ffmpeg_web_reader_bytes(this.handle, index, BigInt(Math.round(startUs)), BigInt(Math.round(endUs))));
    return n < 0 ? null : n;
  }

  /** Byte size of a keyframe of stream `index` near `atUs` from the container index, or null if unindexed. */
  keyframeBytes(index, atUs) {
    const { ff } = this;
    const n = Number(ff.core._pion_ffmpeg_web_reader_keyframe_bytes(this.handle, index, BigInt(Math.max(0, Math.round(atUs)))));
    return n < 0 ? null : n;
  }

  /** The next sound (`pcm`), or null at the end; packets that are damaged are left out. */
  readSound() {
    const { ff } = this;
    const at = ff.cells + 128;
    const n = Number(ff.check(ff.core._pion_ffmpeg_web_reader_sound(this.handle, at, ff.cells), [this.file]));
    if (n === 0) return null;
    return { ptsUs: ff.cell(1), durationUs: ff.cell(2), sampleRate: ff.cell(5), channels: ff.cell(6), samples: ff.cell(7), pcm: ff.take(at, n) };
  }

  /** Seeks the video stream to a keyframe at or before `atUs` and flushes its decoder. */
  seekVideo(atUs) {
    const { ff } = this;
    ff.check(ff.core._pion_ffmpeg_web_reader_seek_video(this.handle, BigInt(Math.max(0, Math.round(atUs)))), [this.file]);
  }

  /**
   * Decodes the next raw yuv420p video frame in stored orientation without filtering or colour conversion.
   * Stops and flushes when reaching a clean keyframe at/past `cutEndUs` or decode time past `stopUs`.
   * Returns `{ planes, width, height, ptsUs, durationUs }` (planes point into `ff.heap` until next call) or null at end.
   */
  readVideo(cutEndUs = -1, stopUs = -1) {
    const { ff } = this;
    const cut = cutEndUs < 0 ? -1n : BigInt(Math.round(cutEndUs));
    const stop = stopUs < 0 ? -1n : BigInt(Math.round(stopUs));
    const rc = ff.check(ff.core._pion_ffmpeg_web_reader_video(this.handle, cut, stop, ff.cells), [this.file]);
    if (rc === 0) return null;
    const planes = [];
    for (let i = 0; i < 3; i++) planes.push({ offset: ff.cell(i * 2), stride: ff.cell(i * 2 + 1) });
    return { planes, width: ff.cell(6), height: ff.cell(7), ptsUs: ff.cell(8), durationUs: ff.cell(9) };
  }

  close() {
    this.ff.check(this.ff.core._pion_ffmpeg_reader_close(this.handle));
    this.file.remove();
  }
}

export const STEP = { DONE: 0, MORE: 1, PACKET: 2, PART: 3, PATCH: 4, PAUSED: 5 };

class Job {
  sees = false; // only a piece of some frames
  hides = false; // something of its files

  constructor(ff, handle, files) {
    Object.assign(this, { ff, handle, files });
  }

  check(value) {
    return this.ff.check(value, this.files);
  }

  /** Starts a preview over; `near`: the key picture before will do. */
  restart(parts, videoFilters, near = false) {
    const { ff } = this;
    const { texts, cells } = jobWork([videoFilters], parts);
    ff.withBytes(texts, (t, n) =>
      ff.withNumbers(cells, (p) =>
        this.check(ff.core._pion_ffmpeg_web_job_restart(this.handle, t, n, p, parts.length, Number(near)))));
  }

  /** Of the frames that `views` tells of only a piece is seen, or they are those of a picture in the picture on its way, see `jobViews`. */
  see(views) {
    const { ff } = this;
    const nowhere = { x: 0, y: 0, width: 0, height: 0 };
    const numbers = new Float64Array(views.flatMap(({ first, end, x, y, width, height = 0, on = nowhere }) => [first, end, x, y, width, height, on.x, on.y, on.width, on.height]));
    ff.withBytes(new Uint8Array(numbers.buffer), (p) => this.check(ff.core._pion_ffmpeg_web_job_views(this.handle, p, views.length, BigInt(LATER_US))));
    this.sees = true;
  }

  /** Has the pictures covered as soon as they are decoded, `covers` as `jobCovers` gives them; before the first step, or after `restart`. */
  hide(covers) {
    if (covers.length === 0 && !this.hides) return;
    const { ff } = this;
    const numbers = new Float64Array(covers);
    ff.withBytes(new Uint8Array(numbers.buffer), (p) => this.check(ff.core._pion_ffmpeg_web_job_hide(this.handle, p, numbers.length)));
    this.hides = covers.length > 0;
  }

  /** The picture behind the last one that was pushed begins at `us` of its file, and is not pushed itself. */
  pass(us) {
    if (this.hides) this.check(this.ff.core._pion_ffmpeg_web_job_pass(this.handle, BigInt(Math.round(Math.min(us, Number.MAX_SAFE_INTEGER)))));
  }

  /** When the picture begins that the file has after the one of `us`, the last of the part that was read: Infinity if it has none. */
  after(us) {
    const nextUs = Number(this.ff.core._pion_ffmpeg_web_job_after(this.handle, BigInt(Math.round(us))));
    return nextUs > Number.MAX_SAFE_INTEGER ? Infinity : nextUs;
  }

  /** Narrow the picture limits of a part that has yet to be entered. */
  cut(index, { fromUs, untilUs }) {
    this.check(this.ff.core._pion_ffmpeg_web_job_cut(this.handle, index, BigInt(fromUs), BigInt(untilUs)));
  }

  /** Whether `pull` comes before any other picture: those that wait for it are as large as the file has them. */
  get isFull() {
    return this.sees && this.check(this.ff.core._pion_ffmpeg_web_job_waiting(this.handle)) > MOST_WAITING;
  }

  /**
   * An error has in `atUs` how far the file could be read, or null. `forSound`, for what plays: only sound is wanted, and the packets of
   * the pictures that lie before it in the file come with later steps.
   */
  step(forSound = false) {
    const { ff } = this;
    const value = ff.core._pion_ffmpeg_web_job_step(this.handle, Number(forSound), ff.cells);
    const atUs = ff.known(6);
    try {
      return this.check(value);
    } catch (error) {
      throw Object.assign(error.code === CUT_SHORT ? new FfmpegError(CUT_SHORT, 'the rest of the file is missing') : error, { atUs });
    }
  }

  /**
   * During playback FFmpeg can leave pictures out before filtering when the next is due by `lateUs` (null disables this).
   * If decoding at `costUs` per picture would miss the deadline `lostUs`, look for a keyframe by `nearUs`. Allow time
   * to decode the next part before a cut and stop decoding overdue pictures at the end of the edit.
   * With `skip`, give up pictures up to the next keyframe once the part's sound is ready. An external decoder uses
   * it to report a skip, so the next picture stays at its own time. With `nearUs` it can ask for a queued keyframe.
   * Returns its time, or for FFmpeg the end of the skipped interval, or 0.
   */
  hurry(lateUs, { lostUs = null, nearUs = null, costUs = 0, skip = false } = {}) {
    const [late, lost, near, cost] = [lateUs, lostUs, nearUs, costUs].map((us) => (us === null ? -(2n ** 63n) : BigInt(Math.round(us))));
    return this.check(Number(this.ff.core._pion_ffmpeg_web_job_hurry(this.handle, late, lost, near, cost, Number(skip))));
  }

  /** The packet that `step` announced. */
  packet() {
    const { ff } = this;
    const [p, size] = [ff.cell(0), ff.cell(1)];
    return { data: ff.heap.slice(p, p + size), ptsUs: ff.cell(2), durationUs: ff.cell(3), key: ff.cell(4) === 1, clean: ff.cell(5) === 1, hidden: ff.cell(7) === 1, anew: ff.cell(8) === 1 };
  }

  /** Room for a picture of the outside decoder: the offset and stride of each plane in `ff.heap`. */
  frame(format, width, height) {
    const { ff } = this;
    ff.withBytes(encode(format), (p, n) => this.check(ff.core._pion_ffmpeg_web_job_frame(this.handle, p, n, width, height, ff.cells)));
    return this.planes(4);
  }

  planes(most) {
    const out = [];
    for (let i = 0; i < most && this.ff.cell(i * 2) !== 0; i++) out.push({ offset: this.ff.cell(i * 2), stride: this.ff.cell(i * 2 + 1) });
    return out;
  }

  push(ptsUs, durationUs, matrix, full, primaries, transfer, shortOfBlue = false) {
    const [pts, dur] = [BigInt(Math.round(ptsUs)), BigInt(Math.max(0, Math.round(durationUs)))];
    this.check(this.ff.core._pion_ffmpeg_web_job_push(this.handle, pts, dur, matrix, Number(full), primaries, transfer, Number(shortOfBlue)));
  }

  pushEnd() {
    this.check(this.ff.core._pion_ffmpeg_web_job_push_end(this.handle));
  }

  /**
   * The next filtered picture; null when more input is needed, `false` at the end. `due`: what plays has no use for the frames
   * before that one, counted from the first of the job, where they are made one by one. `isLeftOut`: this one was not, and has the
   * picture of the one before, with a piece that is over by now.
   */
  pull(due = 0) {
    const { ff } = this;
    const rc = ff.core._pion_ffmpeg_web_job_pull(this.handle, BigInt(due), ff.cells);
    if (rc === EOF) return false;
    if (this.check(rc) === 0) return null;
    return { planes: this.planes(3), number: ff.cell(6), matrix: ff.cell(7), isLeftOut: ff.cell(8) === 1 };
  }

  /** The next filtered sound of a preview or of an export with `mix`, one Float32Array per channel (1 or 2) at 48 kHz; null and `false` as `pull`. */
  pullSound() {
    const { ff } = this;
    const rc = ff.core._pion_ffmpeg_web_job_pull_sound(this.handle, ff.cells);
    if (rc === EOF) return false;
    if (this.check(rc) === 0) return null;
    return [0, 1].slice(0, ff.cell(3)).map((i) => new Float32Array(ff.heap.slice(ff.cell(i), ff.cell(i) + ff.cell(2) * 4).buffer));
  }

  /** With `mix`: the next sound for the file, a Float32Array for each side at 48 kHz. */
  pushSound([left, right]) {
    const { ff } = this;
    const both = new Float32Array(left.length * 2);
    both.set(left);
    both.set(right, left.length);
    ff.withBytes(new Uint8Array(both.buffer), (p) => this.check(ff.core._pion_ffmpeg_web_job_push_sound(this.handle, p, left.length)));
  }

  /** Lays an image on the pictures, whose `data` are RGBA as those of an `ImageData`, where its `poses` say (see `overlayLayout`). */
  overlay({ data, width, height, poses, fromUs, untilUs }) {
    const { ff } = this;
    const numbers = new Uint8Array(Float64Array.from(poses).buffer);
    ff.withBytes(data, (p) => ff.withBytes(numbers, (q) =>
      this.check(ff.core._pion_ffmpeg_web_job_overlay(this.handle, p, width, height, q, poses.length / 6, BigInt(fromUs), BigInt(untilUs)))));
  }

  /**
   * Puts the picture that `waits` together with the one that `side`, another job, gave last (null: a colour, none, or the one kept), as `how`
   * of `joinOf` says, or lets it go on as it is; the filters then wait with that of frame `next` (null: with none).
   */
  join(side, how, next) {
    const { ff } = this;
    const { kind, isLater, share, edge, from, colour } = how ?? { kind: null, isLater: false, share: 0, edge: 0, from: 'right', colour: null };
    const cells = [
      next ?? Number.MAX_SAFE_INTEGER, kind === null ? 0 : { dissolve: 1, black: 2, white: 2, push: 3, wipe: 4 }[kind], Number(isLater), share, edge,
      FROM.indexOf(from), 16 + Math.round(219 * (colour ?? 0)),
    ];
    return this.check(ff.withNumbers(cells, (p) => ff.core._pion_ffmpeg_web_job_join(this.handle, side === null ? 0n : side.handle, p))) === 1;
  }

  /** Keeps the picture that `side`, another job, gave last for the next `join` without one. */
  keep(side) {
    this.check(this.ff.core._pion_ffmpeg_web_job_join(this.handle, side.handle, 0));
  }

  /**
   * Has the next `join` lay the picture that `side`, another job, gave last (null: the one before) on what it makes: on `box` of
   * it, or only the part of that which is `place`, with corners of `radius` pixels, `opacity` of it and as light as `light` says, both 0..1.
   */
  cover(side, { box: { left, top, width, height }, place = null, radius, opacity, light }) {
    const { ff } = this;
    const at = place === null ? [0, 0, 0, 0] : [place.x, place.y, place.width, place.height].map((value) => Math.round(value * 65536));
    const cells = [left, top, width, height, Math.round(radius * 256), Math.round(opacity * 255), Math.round(light * 65536), ...at];
    this.check(ff.withNumbers(cells, (p) => ff.core._pion_ffmpeg_web_job_cover(this.handle, side === null ? 0n : side.handle, p)));
  }

  /** `keep` for `cover`. */
  keepAbove(side) {
    this.check(this.ff.core._pion_ffmpeg_web_job_cover(this.handle, side.handle, 0));
  }

  /** Whether a picture waits for `join`: more input gives no further ones. */
  get waits() {
    return this.check(this.ff.core._pion_ffmpeg_web_job_join(this.handle, 0n, 0)) === 1;
  }

  writePacket(bytes, number, key) {
    const { ff } = this;
    ff.withBytes(bytes, (p, n) => this.check(ff.core._pion_ffmpeg_web_job_packet(this.handle, p, n, BigInt(number), Number(key))));
  }

  /** Writes one raw AAC-LC audio packet encoded outside FFmpeg, stamped in 48 kHz samples. */
  writeAudioPacket(bytes, ptsSamples, durSamples) {
    const { ff } = this;
    ff.withBytes(bytes, (p, n) => this.check(ff.core._pion_ffmpeg_web_job_audio_packet(this.handle, p, n, BigInt(Math.round(ptsSamples)), Math.round(durSamples))));
  }

  /** Restricts verbatim video copying of the current (or upcoming) run to `[copyStartUs, copyEndUs)` in input time. */
  setCopyWindow(copyStartUs, copyEndUs) {
    const [start, end] = [BigInt(Math.round(copyStartUs)), BigInt(Math.round(copyEndUs))];
    this.check(this.ff.core._pion_ffmpeg_web_job_copy_window(this.handle, start, end));
  }

  /** Restricts verbatim video copying of the current (or upcoming) run to sorted disjoint `[startUs, endUs]` windows. */
  setCopyWindows(windows) {
    const { ff } = this;
    const pairs = windows.flatMap(([startUs, endUs]) => [Math.round(startUs), Math.round(endUs)]);
    if (pairs.length === 0) {
      this.check(ff.core._pion_ffmpeg_web_job_copy_windows(this.handle, 0, 0));
      return;
    }
    ff.withNumbers(pairs, (p) => this.check(ff.core._pion_ffmpeg_web_job_copy_windows(this.handle, p, windows.length)));
  }

  /** Next copy window index (1..count-1) announced by `STEP.PATCH`, or `-1` for a trailing dirty span. */
  patchWindow() {
    return this.ff.cell(0);
  }

  /** Bounds audio advancement during a dirty span to `limitUs` (output us) while gating clean video; `< 0` clears. */
  setPatchAudioLimit(limitUs) {
    const lim = limitUs < 0 ? -1n : BigInt(Math.round(limitUs));
    this.check(this.ff.core._pion_ffmpeg_web_job_patch_audio_limit(this.handle, lim));
  }

  /** Writes one H.264 Annex B bridge packet into a smart-video copy job at output `ptsUs` with duration `durUs`. */
  writeBridgePacket(bytes, ptsUs, durUs, key) {
    const { ff } = this;
    const [pts, dur] = [BigInt(Math.round(ptsUs)), BigInt(Math.max(0, Math.round(durUs)))];
    ff.withBytes(bytes, (p, n) => this.check(ff.core._pion_ffmpeg_web_job_bridge_packet(this.handle, p, n, pts, dur, Number(key))));
  }

  /** Video packet accounting for the job: `{ bridge, copied, muxed }`. */
  videoFrames() {
    const { ff } = this;
    this.check(ff.core._pion_ffmpeg_web_job_video_frames(this.handle, ff.cells));
    return { bridge: ff.cell(0), copied: ff.cell(1), muxed: ff.cell(2) };
  }

  /** Whether this copy job kept the input's sound without re-encoding it. */
  soundCopied() {
    return this.check(this.ff.core._pion_ffmpeg_web_job_sound_copied(this.handle)) === 1;
  }

  positionUs() {
    return Number(this.check(this.ff.core._pion_ffmpeg_web_job_position(this.handle)));
  }

  finish() {
    this.check(this.ff.core._pion_ffmpeg_web_job_finish(this.handle));
  }

  enablePrefetch(compact = false) {
    for (const f of this.files) f.file?.enablePrefetch?.(compact);
  }

  /** For whoever keeps a job that has nothing to do for now: it forgets what it read of its files. */
  rest() {
    for (const f of this.files) f.file?.rest?.();
  }

  settleInputs() {
    for (const f of this.files) {
      const p = f.file?.settle?.();
      if (p) return p;
    }
    return null;
  }

  close() {
    this.check(this.ff.core._pion_ffmpeg_web_job_close(this.handle));
    for (const file of this.files) file.remove();
  }
}

class Gif {
  constructor(ff, handle, file) {
    Object.assign(this, { ff, handle, file });
  }

  check(value) {
    this.ff.check(value, [this.file]);
  }

  /** The picture that `job` gave last. All of them come, then `colours` is called, and all come once more. */
  push(job) {
    this.check(this.ff.core._pion_ffmpeg_web_gif_push(this.handle, job.handle));
  }

  colours() {
    this.check(this.ff.core._pion_ffmpeg_web_gif_colours(this.handle));
  }

  finish(lengthUs) {
    this.check(this.ff.core._pion_ffmpeg_web_gif_finish(this.handle, BigInt(lengthUs)));
  }

  close() {
    this.check(this.ff.core._pion_ffmpeg_web_gif_close(this.handle));
    this.file.remove();
  }
}
