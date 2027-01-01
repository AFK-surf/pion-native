// Single pictures of a file as an edit shows them. They go through the very filters of an export, in two steps: the
// picture as it is before its colours change is kept, for whoever drags a slider asks for it again and again.

import { cardFor, isFirefox, Painter } from './card.js';
import { STEP } from './ffmpeg.js';
import { browserError, Decoder } from './codecs.js';
import { colourFilter, coversAt, coversOf, fadedTo, fading, fitInside, jobCovers, outputRate, shapeFilters, uprightSize, videoFilters, viewsOf } from './edit.js';
import { Bell, breathe, clearScratch, inputsOf, packed, pictureOf, push } from './transcode.js';

const REST_MS = 1000; // after the last picture somebody has stopped looking for one, and the browser's decoder is let go
const CONTINUE_MAX_US = 1_000_000; // forward scrub within this window continues decoding instead of restarting from the keyframe

export class Preview {
  turn = Promise.resolve(); // until the last picture that was asked for is made or given up
  kept = null; // the last picture without its colours: `{ key, bytes, matrix }`, or `{ us }` where `painter` has it
  colours = null; // the job for the second step, once it is needed
  scratch = {}; // the canvas by which pictures without a format are read
  asked = 0; // pictures that are being made or wait for it
  isResting = false; // nothing was asked for lately
  onRest = () => {};
  cursor = null; // continuous decoder state for `painter`: `{ bestTs, queued, eof, failure, bell }`
  times = null; // from when until when the picture that `painter` has is on screen in its file, `{ fromUs, untilUs }`
  reader = null; // which says that of others, once somebody asks

  /** `source` is that of one file, as in `inputsOf`; `joined`: its pictures are to look as they do among others. */
  static async open(ff, source, { joined = false, prefer = {} } = {}) {
    return new Preview().start(ff, source, joined, prefer);
  }

  async start(ff, source, joined, prefer) {
    const { info } = source;
    const { inputs: [input], stream: like } = await inputsOf([source], { canvas: joined ? {} : null }, prefer);
    const { stream, decoder } = input;
    const { width, height } = fitInside(uprightSize(stream));
    const work = {
      parts: [{ startUs: 0, endUs: 1, speed: 1 }], joined, video: true, audio: false, encodeOutside: true,
      width, height, ...outputRate(stream), videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
    };
    const job = ff.openJob([{ blob: source.blob, decodeOutside: decoder !== null, sound: false }], null, work);
    const openColours = () => ff.openJob([{ blob: source.blob, decodeOutside: true, sound: false }], null, work);
    const withoutBrowser = () => this.start(ff, source, joined, { ...prefer, decode: 'ffmpeg' });
    const card = decoder === null || prefer.draw === 'ffmpeg' ? null : cardFor(stream, prefer);
    const painter = card && new Painter(card);
    return Object.assign(this, { ff, job, stream, like, info, blob: source.blob, decoder, painter, prefer, dec: null, openColours, withoutBrowser });
  }

  /** One picture, as an ImageBitmap: `edit` is complete, `size` that of the picture, and `shown` as `shownAt` gives it. */
  async picture(what) {
    clearTimeout(this.resting);
    this.isResting = false;
    this.asked++;
    const before = this.turn;
    let done;
    this.turn = new Promise((resolve) => {
      done = resolve;
    });
    await before;
    try {
      const first = what.starting?.();
      if (first) await first;
      what.signal?.throwIfAborted();
      if (this.job === null) throw Object.assign(new Error('An earlier picture failed.'), { late: true });
      return await this.make(what);
    } finally {
      done();
      if (--this.asked === 0 && this.job !== null) this.resting = setTimeout(() => this.rest(), REST_MS);
    }
  }

  /**
   * Lets go of what makes the next picture come sooner, unless one is being made: the browser's decoder, the pictures that
   * it gave ahead, which can be a hundred megabytes, and what was read of the film. The last picture stays, for other
   * colours of it.
   */
  rest() {
    if (this.asked > 0 || this.job === null) return;
    clearTimeout(this.resting);
    this.resetCursor();
    this.job.rest();
    this.colours?.rest();
    this.dec?.close();
    this.reader?.close();
    this.dec = this.reader = null;
    clearScratch(this.scratch);
    this.scratch = {};
    if (this.painter) this.painter.releaseLight(); // the canvas for HDR
    this.isResting = true;
    this.onRest();
  }

  /** Releases GPU textures held by `painter` during deep idle or before playback/export; re-decoded on next use. */
  releaseGpu() {
    if (this.asked > 0 || this.job === null || !this.painter) return;
    this.painter.rest();
    this.kept = null;
  }

  /** From when until when the picture is on screen in the file that is there `atUs`, see `Reader.stayAt`. */
  stayAt(atUs) {
    this.reader ??= this.ff.openReader(this.blob, { video: false, audio: false, probeVideo: false });
    return this.reader.stayAt(this.info.video, atUs);
  }

  async make(what) {
    const { edit: all, size, shown: { number, part, us }, near = false, signal } = what;
    const { ff, job, stream, like } = this;
    const view = viewsOf(all, size)(number);
    let painter = this.painter;
    if (painter?.card.released) {
      const card = cardFor(this.stream, this.prefer);
      painter = this.painter = card && new Painter(card);
      this.kept = null;
      this.resetCursor();
    }
    if (!painter) this.resetCursor();
    if (painter) {
      const draw = async () => {
        while (painter.card.isBusy) await painter.card.ready(); // others may have waited for it too
        signal?.throwIfAborted();
        const how = { fine: !near, view, covers: coversAt(all, part, this.times) };
        return this.drawn(() => painter.paint(all, part, size, fadedTo(all, size, number), how), what);
      };
      const c = this.cursor;
      const nextTs = c === null ? -Infinity : c.queued.length > 0 ? c.queued[0].timestamp : (c.eof ? Infinity : -Infinity);
      const samePicture = this.kept?.us === us || (c !== null && c.failure === null && c.bestTs <= us && us < nextTs);
      if (samePicture) return draw();
      this.kept = null;
      try {
        await this.decodeForCard(us, signal, what.starting);
      } catch (error) {
        this.resetCursor();
        signal?.throwIfAborted();
        if (error.outside === 'draw') return this.drawn(() => { throw error; }, what);
        if (error.outside !== 'decode') throw error;
        // The browser said it can and then could not.
        this.end();
        await this.withoutBrowser();
        return this.make(what);
      }
      signal?.throwIfAborted();
      if (what.compact) painter.releaseLight();
      this.kept = { us };
      return draw();
    }
    const shape = shapeFilters(stream, all, part, size, undefined, view);
    const colours = colourFilter(part);
    const plain = colours === null && !fading(all);
    const covers = coversOf(all, part);
    const key = JSON.stringify([us, near, size, shape, ...covers]);
    if (this.kept?.key === key) return this.colour(colours, videoFilters(all, size, { still: number }), size);
    this.kept = null;
    const isNear = near && this.decoder === null;
    // What stands in for the picture that is there then is covered for as long as that one stays.
    const untilUs = isNear && covers.length > 0 ? Math.min(this.stayAt(us).untilUs, Number.MAX_SAFE_INTEGER) : us + 1;
    job.restart([{ startUs: us, endUs: us + 1, untilUs, speed: 1, videoFilters: shape }], '', isNear);
    job.hide(jobCovers(stream, all, [{ input: 0, of: part }]));
    if (this.decoder === null) {
      await this.decodeInside(signal);
    } else {
      try {
        await this.decodeOutside(us, signal, async (picture) => {
          // The first of all is on screen from the start of its file on, and is no picture behind itself that the packets tell of.
          const fromUs = picture.timestamp > us ? 0 : picture.timestamp;
          await push(ff, job, picture, fromUs, us - fromUs + 1, stream, this.scratch);
          if (picture.timestamp > us) job.pass(job.after(picture.timestamp));
          job.pushEnd();
        });
      } catch (error) {
        signal?.throwIfAborted();
        if (error.outside !== 'decode') throw error;
        // The browser said it can and then could not.
        this.end();
        await this.withoutBrowser();
        return this.make(what);
      }
    }
    signal?.throwIfAborted();
    const f = job.pull();
    if (!f) return null;
    this.kept = { key, matrix: f.matrix, bytes: packed(ff.heap, f, size) };
    return plain ? toBitmap(ff, f, size, like) : this.colour(colours, videoFilters(all, size, { still: number }), size);
  }

  /** What `draw` gives; what the graphics card cannot do is left to FFmpeg from then on. */
  async drawn(draw, what) {
    try {
      return await draw();
    } catch (error) {
      if (error.outside !== 'draw') throw error;
      this.resetCursor();
      this.painter.close();
      this.painter = this.kept = null;
      return this.make(what);
    }
  }

  resetCursor() {
    if (this.cursor === null) return;
    for (const p of this.cursor.queued) p.close();
    this.cursor = null;
  }

  /** Decodes to `us` and loads the picture into `painter`, continuing without seeking on short forward scrubs. */
  async decodeForCard(us, signal, starting) {
    const { job, painter } = this;
    const bell = new Bell();
    let best = null;
    let flushedEarly = false;
    let abort;
    const aborted = new Promise((_, reject) => {
      abort = () => reject(signal.reason);
      signal?.addEventListener('abort', abort);
    });
    const orAbort = (work) => Promise.race([work, aborted]);
    aborted.catch(() => {});

    const canContinue = this.cursor !== null && this.cursor.failure === null && us >= this.cursor.bestTs && us - this.cursor.bestTs <= CONTINUE_MAX_US;
    if (!canContinue) {
      this.resetCursor();
      const endUs = Math.max(this.info.durationUs + 1_000_000, us + 1);
      job.restart([{ startUs: us, endUs, speed: 1, videoFilters: '' }], '', false);
      if (this.dec === null) {
        this.dec = new Decoder(this.decoder, {
          onPicture: (p) => this.onPicture(p), onError: (e) => this.onError(e), onMove: () => this.onMove(),
        });
      } else {
        this.dec.restart();
      }
      this.cursor = { bestTs: -Infinity, queued: [], eof: false, failure: null, bell };
    }
    const cursor = this.cursor;
    cursor.bell = bell;
    this.onPicture = (p) => {
      if (this.cursor === cursor) {
        cursor.queued.push(p);
        cursor.bell?.ring();
      } else {
        p.close();
      }
    };
    this.onError = (error) => {
      if (this.cursor === cursor) {
        cursor.failure ??= error;
        cursor.bell?.ring();
      }
    };
    this.onMove = () => {
      if (this.cursor === cursor) cursor.bell?.ring();
    };
    const check = () => {
      signal?.throwIfAborted();
      if (cursor.failure !== null) throw cursor.failure;
    };
    const drain = () => {
      while (cursor.queued.length > 0) {
        const p = cursor.queued[0];
        // The first of all is there before it begins, and the next one says for how long.
        const isFirst = best === null && cursor.bestTs === -Infinity;
        if (p.timestamp > us && !isFirst) return true;
        cursor.queued.shift();
        best?.close();
        best = p;
      }
      return false;
    };
    let passed = false;
    // Drain decoded pictures while flushing: a decoder with a small output pool stops producing (and never resolves
    // `flush()`) while earlier pictures stay open. Once `us` is passed, we stop waiting for the tail of the flush.
    const finish = async () => {
      let over = false;
      const flushed = this.dec.flush().then(
        () => { over = true; },
        (error) => { cursor.failure ??= error; over = true; bell.ring(); },
      );
      while (!(passed = drain()) && !over && cursor.failure === null) {
        await orAbort(Promise.race([flushed, bell.wait()]));
      }
      check();
      if (!over) flushedEarly = true;
      return over;
    };
    try {
      passed = drain();
      let pastPackets = 0;
      while (!passed && !cursor.eof) {
        while (this.dec.waiting > (pastPackets > 0 ? 4 : 8) && cursor.failure === null && !(passed = drain())) {
          await orAbort(bell.wait());
        }
        const first = starting?.();
        if (first) await orAbort(first);
        check();
        if (passed || (passed = drain())) break;
        const step = job.step();
        if (step === STEP.PACKET) {
          const pkt = job.packet();
          if (this.dec.decode(pkt) && !pkt.hidden && pkt.ptsUs > us) pastPackets++;
          if (pastPackets >= 32) {
            await finish();
            flushedEarly = true;
            break;
          }
        } else if (step === STEP.DONE) {
          cursor.eof = await finish();
          if (!cursor.eof) break;
        } else {
          check();
        }
      }
      const first = starting?.();
      if (first) await orAbort(first);
      check();
      if (best === null && cursor.bestTs === -Infinity) throw browserError('decode', new Error('no picture'));
      if (best !== null) {
        painter.load(best, this.stream);
        cursor.bestTs = best.timestamp;
      }
      // The next one is there, unless none of those behind it could be decoded.
      const untilUs = cursor.queued[0]?.timestamp ?? (cursor.eof ? Infinity : this.stayAt(us).untilUs);
      this.times = { fromUs: cursor.bestTs > us ? 0 : cursor.bestTs, untilUs };
      if (flushedEarly) this.resetCursor();
    } finally {
      signal?.removeEventListener('abort', abort);
      best?.close();
      if (this.cursor === cursor) cursor.bell = null;
    }
  }

  /** The second step: the kept picture with its colours, and as light as it is where the video fades. */
  async colour(colours, filters, size) {
    const { ff, like, kept } = this;
    const job = (this.colours ??= this.openColours());
    job.restart([{ startUs: 0, endUs: 1, speed: 1, videoFilters: colours ?? '' }], filters);
    let at = 0;
    for (const [i, { offset, stride }] of job.frame('yuv420p', size.width, size.height).entries()) {
      const [w, h] = i === 0 ? [size.width, size.height] : [size.width / 2, size.height / 2];
      for (let to = offset; to < offset + h * stride; to += stride, at += w) ff.heap.set(kept.bytes.subarray(at, at + w), to);
    }
    job.push(0, 1, kept.matrix, false, 2, 2);
    job.pushEnd();
    const f = job.pull();
    return f ? toBitmap(ff, f, size, like) : null;
  }

  async decodeInside(signal) {
    for (let told = performance.now(); this.job.step() !== STEP.DONE; ) {
      if (performance.now() - told < 8) continue;
      await breathe();
      signal?.throwIfAborted();
      told = performance.now();
    }
    this.job.pushEnd();
  }

  /** Decodes up to `us`, and gives `take` the picture that is on screen then. */
  async decodeOutside(us, signal, take) {
    const { job } = this;
    const bell = new Bell();
    let best = null; // the last picture that begins by then, else the first one
    let failure = null;
    this.onPicture = (p) => {
      if (best === null || (p.timestamp <= us && (best.timestamp > us || p.timestamp > best.timestamp))) {
        best?.close();
        best = p;
      } else {
        p.close();
      }
      bell.ring();
    };
    this.onError = (error) => {
      failure ??= error;
      bell.ring();
    };
    this.onMove = bell.ring;
    let abort;
    const aborted = new Promise((_, reject) => {
      abort = () => reject(signal.reason);
      signal?.addEventListener('abort', abort);
    });
    const orAbort = (work) => Promise.race([work, aborted]);
    const check = () => {
      signal?.throwIfAborted();
      if (failure !== null) throw failure;
    };
    aborted.catch(() => {});
    try {
      if (this.dec === null) {
        this.dec = new Decoder(this.decoder, { onPicture: (p) => this.onPicture(p), onError: (e) => this.onError(e), onMove: () => this.onMove() });
      } else {
        this.dec.restart();
      }
      for (let step = STEP.MORE; step !== STEP.DONE; ) {
        while (this.dec.waiting > 8 && failure === null) await orAbort(bell.wait());
        check();
        step = job.step();
        if (step === STEP.PACKET) this.dec.decode(job.packet());
      }
      await orAbort(this.dec.flush());
      check();
      if (best === null) throw browserError('decode', new Error('no picture')); // FFmpeg may see one
      await take(best);
    } finally {
      signal?.removeEventListener('abort', abort);
      best?.close();
      this.onPicture = (p) => p.close();
      this.onError = () => {};
      this.onMove = () => {};
    }
  }

  /** Waits for the picture that is being made; those that wait for it have to be aborted before. */
  async close() {
    await this.turn;
    this.end();
  }

  end() {
    clearTimeout(this.resting);
    this.resetCursor();
    this.dec?.close();
    this.job?.close();
    this.colours?.close();
    this.reader?.close();
    this.painter?.close();
    clearScratch(this.scratch);
    this.dec = this.job = this.colours = this.reader = this.kept = this.painter = null;
    this.scratch = {};
  }
}

async function toBitmap(ff, f, size, stream) {
  const picture = await toPicture(ff, f, size, stream);
  if (picture instanceof ImageBitmap) return picture;
  try {
    return await createImageBitmap(picture);
  } finally {
    picture.close();
  }
}

/** A VideoFrame, or an ImageBitmap where the browser has none. */
async function toPicture(ff, f, size, stream) {
  if (typeof VideoFrame !== 'undefined') return pictureOf(ff, f, size, stream, 0, 1);
  return createImageBitmap(new ImageData(rgbaOf(ff.heap, f, size), size.width, size.height));
}

/**
 * What plays: a VideoFrame, which takes nothing to make. But Firefox (162) refuses to put one on the card with WebGPU
 * (`copyExternalImageToTexture`), and in a page that shows its pictures that way they would stand still while the sound
 * goes on. There it is an ImageBitmap, like all that the card draws; 1920 x 1080 takes 2 ms more.
 */
export const toPlayed = (...given) => (isFirefox() ? toBitmap(...given) : toPicture(...given));

/** Studio range YUV as RGBA, for browsers that have no VideoFrame. */
export function rgbaOf(heap, { planes, matrix }, { width, height }) {
  const [r, g1, g2, b] = matrix === 1 ? [1.7927, 0.2132, 0.5329, 2.1124] : [1.596, 0.3918, 0.813, 2.0172];
  const out = new Uint8ClampedArray(width * height * 4);
  for (let y = 0, o = 0; y < height; y++) {
    const row = planes[0].offset + y * planes[0].stride;
    const [us, vs] = [1, 2].map((i) => planes[i].offset + (y >> 1) * planes[i].stride);
    for (let x = 0; x < width; x++, o += 4) {
      const l = 1.1644 * (heap[row + x] - 16);
      const u = heap[us + (x >> 1)] - 128;
      const v = heap[vs + (x >> 1)] - 128;
      out[o] = l + r * v;
      out[o + 1] = l - g1 * u - g2 * v;
      out[o + 2] = l + b * u;
      out[o + 3] = 255;
    }
  }
  return out;
}
