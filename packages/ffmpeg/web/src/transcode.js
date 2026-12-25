// One export: FFmpeg takes the container apart, runs the filters, does the sound and writes the MP4;
// the pictures are decoded and encoded by the browser where it can, else by FFmpeg.

import { COPY, FfmpegError, NO_MEMORY, NO_PICTURE, NO_SOUND, STEP } from './ffmpeg.js';
import { browserError, isMadeRgb, Decoder, decoderFor, encoderFor } from './codecs.js';
import { AUDIO_BIT_RATE, audioFilters, jobParts, lengthUs, videoBitRate, videoFilters } from './edit.js';

// WebCodecs' names for pixel formats, and FFmpeg's.
const FORMATS = {
  I420: 'yuv420p', I420P10: 'yuv420p10le', I420P12: 'yuv420p12le', I422: 'yuv422p', I422P10: 'yuv422p10le',
  I444: 'yuv444p', I444P10: 'yuv444p10le', NV12: 'nv12', RGBA: 'rgba', RGBX: 'rgb0', BGRA: 'bgra', BGRX: 'bgr0',
};
// FFmpeg's AVColorSpace; 2 is "not known".
const MATRICES = { rgb: 0, bt709: 1, bt470bg: 5, smpte170m: 6, 'bt2020-ncl': 9 };

// FFmpeg's AVColorPrimaries, of those WebCodecs has names for.
const PRIMARIES = { 1: 'bt709', 5: 'bt470bg', 6: 'smpte170m', 9: 'bt2020', 12: 'smpte432' };

const SRGB = { primaries: 1, transfer: 1 };
const UNKNOWN = { primaries: 2, transfer: 2 };

// Lets messages (a cancel) in between long stretches of work; timers would wait 4 ms each.
const channel = new MessageChannel();
const breathing = [];
channel.port1.onmessage = () => breathing.shift()();
export const breathe = () =>
  new Promise((resolve) => {
    breathing.push(resolve);
    channel.port2.postMessage(0);
  });

/** Wakes the loop when a decoder or encoder has moved on. */
export class Bell {
  ring = () => {
    this.rung = true;
    this.wake?.();
  };

  async wait() {
    if (!this.rung) {
      await new Promise((resolve) => {
        this.wake = resolve;
      });
    }
    this.rung = false;
    this.wake = null;
  }
}

/** Reads a format-less hardware surface (e.g. 10-bit HLG CVPixelBuffer) via GPU 2D canvas instead of slow CPU copyTo. */
function readViaCanvas(ff, [plane], picture, scratch) {
  if (!scratch || typeof OffscreenCanvas !== 'function') return false;
  const { width, height } = picture.visibleRect;
  try {
    if (!scratch.ctx || scratch.ctx.isContextLost?.() || scratch.canvas.width !== width || scratch.canvas.height !== height) {
      scratch.canvas = new OffscreenCanvas(width, height);
      scratch.ctx = scratch.canvas.getContext('2d', { willReadFrequently: false });
      if (scratch.ctx) scratch.ctx.globalCompositeOperation = 'copy';
    }
    if (!scratch.ctx || scratch.ctx.isContextLost?.()) {
      scratch.ctx = null;
      scratch.canvas = null;
      return false;
    }
    // Canvas 2D draws a VideoFrame's visibleRect onto (0, 0, width, height); passing visibleRect.x/y would double-offset.
    scratch.ctx.drawImage(picture, 0, 0, width, height);
    const { data } = scratch.ctx.getImageData(0, 0, width, height);
    if (scratch.ctx.isContextLost?.()) {
      scratch.ctx = null;
      scratch.canvas = null;
      return false;
    }
    const rowBytes = width * 4;
    if (plane.stride === rowBytes) ff.heap.set(data, plane.offset);
    else for (let r = 0; r < height; r++) ff.heap.set(data.subarray(r * rowBytes, (r + 1) * rowBytes), plane.offset + r * plane.stride);
    return true;
  } catch {
    scratch.ctx = null;
    scratch.canvas = null;
    return false;
  }
}

/**
 * Tells whether the graphics card went away. Pictures without a format that wait in its memory are black or white from
 * then on, and neither a copy of them nor `isContextLost` says so. But what was painted there does not come back either.
 */
class Mark {
  constructor() {
    if (typeof OffscreenCanvas !== 'function') return;
    this.ctx = new OffscreenCanvas(256, 256).getContext('2d', { willReadFrequently: false }); // smaller ones may stay off the card
    if (!this.ctx) return;
    this.ctx.fillStyle = '#5a3cc8';
    this.ctx.fillRect(0, 0, 256, 256);
    const painted = this.read();
    if (this.read() === painted) this.painted = painted; // some browsers add noise, against being recognised by it
  }

  read = () => this.ctx.getImageData(128, 128, 1, 1).data.join();

  check() {
    if (this.painted !== undefined && this.read() !== this.painted) throw browserError('decode', new Error('the graphics card went away'));
  }
}

/** Gives a picture of the browser's decoder to the filters of `job`; `hdr`, `matrix` and `onlyBrowser` are those of its stream. */
export async function push(ff, job, picture, ptsUs, durationUs, { hdr, matrix, onlyBrowser }, scratch = null) {
  const { width, height } = picture.visibleRect;
  const isRgb = isMadeRgb(picture, { hdr, matrix, onlyBrowser }); // throws where FFmpeg is to decode
  const format = FORMATS[picture.format] ? picture.format : 'RGBA'; // a surface with no format of its own
  const layout = job.frame(FORMATS[format], width, height);
  if (format === picture.format || !readViaCanvas(ff, layout, picture, scratch)) {
    const options = { layout, rect: picture.visibleRect };
    if (format !== picture.format) options.format = format;
    // Another job may make the memory grow meanwhile, which leaves the copy in the old one.
    for (let heap = null; heap !== ff.heap; ) {
      heap = ff.heap;
      await picture.copyTo(heap, options).catch((error) => {
        if (heap === ff.heap) throw browserError('decode', error);
      });
    }
  }
  const { matrix: named, fullRange } = picture.colorSpace;
  // As RGBA the browser gives it in sRGB, whatever it was.
  const { primaries, transfer } = format === 'RGBA' && hdr ? SRGB : (hdr ?? UNKNOWN);
  // Browsers guess where a file does not say it, each in its way, and Safari says BT.709 even where the file names another
  // one. So it is as the file has it, as when FFmpeg decodes; the browser is asked only where that is not known.
  const said = matrix < 1 || (named === 'rgb' && !isRgb) ? (MATRICES[named] ?? 2) : matrix;
  job.push(ptsUs, durationUs, said, fullRange ?? false, primaries, transfer);
}

/** The planes of a yuv420p picture in `heap`, one after the other with nothing between their rows. */
export function packed(heap, { planes }, { width, height }) {
  const out = new Uint8Array((width * height * 3) / 2);
  let at = 0;
  for (const [i, { offset, stride }] of planes.entries()) {
    const [w, h] = i === 0 ? [width, height] : [width / 2, height / 2];
    for (let from = offset; from < offset + h * stride; from += stride, at += w) out.set(heap.subarray(from, from + w), at);
  }
  return out;
}

/** What the browser is told of the colours of FFmpeg's pictures, by FFmpeg's numbers. */
export const spaceOf = (matrix, primaries) => ({
  matrix: matrix === 1 ? 'bt709' : 'smpte170m', primaries: PRIMARIES[primaries] ?? 'bt709', transfer: 'bt709', fullRange: false,
});

/**
 * What the filters gave, as a picture of the browser. FFmpeg's planes lie anywhere in its memory; Safari's encoder
 * takes wrong colours from such a layout, so they are packed. Its primaries are those of `stream`, as in the file.
 */
export function pictureOf(ff, f, size, stream, timestamp, duration) {
  const bytes = packed(ff.heap, f, size);
  return new VideoFrame(bytes, {
    format: 'I420', codedWidth: size.width, codedHeight: size.height, timestamp, duration, transfer: [bytes.buffer],
    colorSpace: spaceOf(f.matrix, stream.primaries),
  });
}

/**
 * How an export would go: whether the browser decodes and encodes the pictures.
 * `size` is `{ width, height, fpsNum, fpsDen, bitRate }`, the last where the page names one; `prefer` turns either off with `'ffmpeg'`.
 */
export async function plan(info, config, size, prefer = {}) {
  const stream = info.video === null ? null : info.streams[info.video];
  if (stream === null) return { decoder: null, encoder: null };
  return {
    decoder: prefer.decode === 'ffmpeg' ? null : await decoderFor(stream, config),
    encoder: prefer.encode === 'ffmpeg' ? null : await encoderFor({
      width: size.width, height: size.height, fps: size.fpsNum / size.fpsDen, bitRate: videoBitRate(size, true),
    }),
  };
}

/**
 * Takes a job through its input: demuxes, and has the browser decode where there is a `decoder`. `move` is
 * called whenever something may have come out of the filters; it takes that on and says whether there is
 * room for more. Whatever it waits for rings the `bell`.
 *
 * What plays also gives a `pace` (see pace.js), since it cannot wait for its pictures, and where the graphics card
 * makes them the `timeline` that takes them in the place of the filters, and the `card`. What does not gives the `parts`
 * of the job.
 */
export class Pump {
  bell = new Bell();
  pictures = []; // decoded, not yet in the filters
  failure = null;
  dec = null;
  part = 0;
  kept = 0; // how many of the pictures wait for the one behind them
  scratch = {};

  constructor(ff, job, { decoder, stream, fps, signal, move, pace = null, timeline = null, card = null, parts = [] }) {
    Object.assign(this, { ff, job, decoder, stream, fps, signal, move, pace, timeline, card, parts });
    signal?.addEventListener('abort', this.bell.ring);
  }

  /** Ends the work with an error of the browser's. The first one counts: others may only follow from it. */
  fail = (error) => {
    this.failure ??= error;
    this.bell.ring();
  };

  check() {
    this.signal?.throwIfAborted();
    if (this.failure) throw this.failure;
  }

  /**
   * The next picture for the filters, or null. Of those between the key picture and the part only the last can be
   * shown, so the others are closed before they are copied, which can take longer than all else; and one of them waits
   * for the next, unless it is the last `one`.
   */
  next(rest) {
    const { pictures } = this;
    const startUs = this.parts[this.part]?.startUs ?? -Infinity;
    while (pictures.length > 1 && pictures[1].timestamp <= startUs) pictures.shift().close();
    this.kept = pictures.length === 1 && pictures[0].timestamp < startUs && rest !== 'one' ? 1 : 0;
    return this.kept === 0 ? (pictures.shift() ?? null) : null;
  }

  /**
   * Moves everything on that is ready; waits while there is no room for more. `rest`: nothing more is read before this
   * is done, and the decoder is giving its `last` pictures, or gave the last `one`.
   */
  async settle(rest = null) {
    const { pace } = this;
    for (;;) {
      this.check();
      pace?.look(this.dec?.waiting ?? 0);
      if (rest === null && pace?.soundFirst()) {
        await this.move();
        pace.leaveOut(this.pictures, rest);
        if (pace.soundFirst()) return;
      }
      if (this.card?.isBusy) {
        // Those that are late by the time it can go on are left out, and the sound comes first as ever.
        pace.leaveOut(this.pictures, rest);
        this.card.ready().then(this.bell.ring);
        await this.move();
        await this.bell.wait();
        continue;
      }
      const picture = pace ? pace.pick(this.pictures, rest, this.dec?.waiting ?? 0) : this.next(rest);
      if (picture !== null) {
        const began = performance.now();
        if (this.timeline) this.timeline.push(picture);
        else {
          try {
            await push(this.ff, this.job, picture, picture.timestamp, picture.duration ?? 1e6 / this.fps, this.stream, this.scratch);
          } finally {
            picture.close();
          }
        }
        this.check();
        if (pace) {
          await this.move();
          pace.took(performance.now() - began);
          await breathe(); // how far the clock is, and what the decoder has by now
        }
        continue;
      }
      let room = await this.move();
      // A decoder that has nothing left to do gives no more by itself.
      if (!room && (this.dec?.waiting ?? 0) === 0) room = pace?.lacksPictures() ?? false;
      if (room && this.pictures.length <= (rest === 'one' ? 0 : (pace ?? this).kept) && (this.dec?.waiting ?? 0) < 12) return;
      await this.bell.wait();
    }
  }

  /** Until the input is used up and all of it is in the filters. `tick` is called about ten times a second. */
  async run(tick) {
    if (this.decoder !== null) {
      this.dec = new Decoder(this.decoder, {
        onPicture: (picture) => {
          if (this.failure || this.signal?.aborted) return picture.close();
          this.pictures.push(picture);
          this.pace?.decoded(picture);
          this.bell.ring();
        },
        onError: this.fail,
        onMove: this.bell.ring,
      });
    }
    let told = 0;
    for (let step = STEP.MORE; step !== STEP.DONE; ) {
      const now = performance.now();
      if (now - told > 100) {
        told = now;
        tick?.();
        await breathe();
      }
      await this.settle();
      this.pace?.beforeStep();
      step = this.job.step();
      this.pace?.afterStep(step);
      if (step === STEP.PACKET) {
        const packet = this.job.packet();
        if (packet.clean && this.dec.waiting > 0 && this.pace?.isBehind()) {
          this.dec.restart();
          this.pace.restarted();
        }
        const isTaken = this.dec.decode(packet);
        this.pace?.read(packet, isTaken);
      } else if (step === STEP.PART) {
        if (this.dec !== null) await this.finishDecoding();
        this.timeline?.endPart();
        this.pace?.nextPart();
        this.part++;
      }
    }
    if (this.dec !== null) {
      await this.finishDecoding();
      this.timeline?.end();
      this.job.pushEnd();
    }
  }

  // Waits for the last pictures of a part; they go into the filters as they come.
  async finishDecoding() {
    if (this.pace) await this.move(); // which says how much sound there is
    let done = false;
    const flushed = this.dec.flush().then(() => {
      done = true;
      this.bell.ring();
    }, (error) => done || this.fail(error));
    while (!done) {
      if (this.pace?.isLost()) {
        done = true; // before the flush fails for it
        this.dec.restart();
        break;
      }
      await this.settle('last');
      if (!done) await this.bell.wait();
    }
    await flushed;
    await this.settle('one');
  }

  close() {
    this.signal?.removeEventListener('abort', this.bell.ring);
    for (const picture of this.pictures) picture.close();
    this.timeline?.close();
    this.dec?.close();
    this.scratch.ctx = null;
    this.scratch.canvas = null;
  }
}

/**
 * Runs an export whose pictures go into `output` as they are, with the sound too where `copy` is COPY.ALL or COPY.PARTS. Gives
 * what `transcode` gives. Where FFmpeg finds on the way that it cannot be, the error has `copying`.
 */
export async function copyPictures(ff, { blob, output, info, edit, size, copy, sound, signal, onProgress }) {
  const stream = info.video === null ? null : info.streams[info.video];
  const total = lengthUs(edit);
  // That nothing can be written, or read, or that there is no memory: this would be so in any other way too.
  const copying = (work) => {
    try {
      return work();
    } catch (error) {
      throw error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY ? Object.assign(error, { copying: true }) : error;
    }
  };
  const parts = jobParts(stream, edit, size);
  const copyParts = copy === COPY.ALL ? [{ ...parts[0], endUs: parts.at(-1).endUs }] : parts;
  const job = copying(() => ff.openJob(blob, output, {
    parts: copyParts, copy, video: true, audio: sound,
    decodeOutside: false, encodeOutside: false, width: 0, height: 0, fpsNum: 0, fpsDen: 0, videoBitRate: 0, audioBitRate: AUDIO_BIT_RATE,
    videoFilters: '', audioFilters: audioFilters(edit),
  }));
  let abort;
  const aborted = new Promise((_, reject) => {
    abort = () => reject(signal.reason);
    signal?.addEventListener('abort', abort);
  });
  aborted.catch(() => {});
  try {
    let peak = ff.memoryBytes;
    let told = performance.now();
    while (copying(() => job.step()) !== STEP.DONE) {
      const written = output.settle();
      if (written) await Promise.race([written, aborted]);
      await breathe();
      signal?.throwIfAborted();
      if (performance.now() - told > 100) {
        peak = Math.max(peak, ff.memoryBytes);
        onProgress?.(Math.min(1, job.positionUs() / total));
        told = performance.now();
      }
    }
    copying(() => job.finish());
    onProgress?.(1);
    return { memoryBytes: Math.max(peak, ff.memoryBytes), decodedBy: null, encodedBy: null, lengthUs: total };
  } finally {
    signal?.removeEventListener('abort', abort);
    job.close();
  }
}

/** Runs the export into `output`. Returns what was done; throws the signal's reason when it is aborted. */
export async function transcode(ff, { blob, output, info, edit, size, decoder, encoder, sound = true, signal, onProgress }) {
  const stream = info.video === null ? null : info.streams[info.video];
  const total = lengthUs(edit);
  const fps = size.fpsNum / size.fpsDen;
  const parts = jobParts(stream, edit, size);
  const job = ff.openJob(blob, output, {
    parts, video: stream !== null, audio: sound && info.audio !== null,
    decodeOutside: decoder !== null, encodeOutside: encoder !== null,
    width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen,
    videoBitRate: videoBitRate(size, encoder !== null), audioBitRate: AUDIO_BIT_RATE,
    videoFilters: stream === null ? '' : videoFilters(edit, size),
    audioFilters: audioFilters(edit),
  });

  const packets = []; // encoded, not yet in the file
  let numberDue = 0; // no picture before this one can still go into the file
  let keyAt = -Infinity;
  let ended = stream === null || encoder === null;
  let enc = null;

  const encoding = (work) => {
    try {
      return work();
    } catch (error) {
      throw pump.failure ?? browserError('encode', error); // why the encoder is closed, if it is
    }
  };
  const give = (f) => {
    const keyFrame = f.number - keyAt >= fps * 2;
    if (keyFrame) keyAt = f.number;
    encoding(() => {
      const picture = pictureOf(ff, f, size, stream, Math.round((f.number * 1e6) / fps), Math.round(1e6 / fps));
      try {
        enc.encode(picture, { keyFrame });
      } finally {
        picture.close();
      }
    });
  };
  const move = async () => {
    while (packets.length > 0) {
      const { bytes, number, key } = packets.shift();
      job.writePacket(bytes, number, key);
    }
    while (!ended && enc.encodeQueueSize < 8) {
      const f = job.pull();
      if (f === null) break;
      if (f === false) ended = true;
      else give(f);
    }
    const written = output.settle();
    if (written) await Promise.race([written, aborted]);
    return (enc?.encodeQueueSize ?? 0) < 8;
  };
  let abort;
  const aborted = new Promise((_, reject) => {
    abort = () => reject(signal.reason);
    signal?.addEventListener('abort', abort);
  });
  aborted.catch(() => {});
  const mark = stream === null || decoder === null ? null : new Mark();
  const pump = new Pump(ff, job, { decoder: stream === null ? null : decoder, stream, fps, signal, move, parts });

  try {
    if (encoder !== null && stream !== null) {
      enc = encoding(() => new VideoEncoder({
        output: (chunk) => {
          const bytes = new Uint8Array(chunk.byteLength);
          chunk.copyTo(bytes);
          const number = Math.round((chunk.timestamp * fps) / 1e6);
          if (number < numberDue) return pump.fail(Object.assign(browserError('encode', new Error('pictures out of order')), { disorder: true }));
          numberDue = number + 1;
          packets.push({ bytes, number, key: chunk.type === 'key' });
          pump.bell.ring();
        },
        error: (error) => pump.fail(browserError('encode', error)),
      }));
      enc.ondequeue = pump.bell.ring;
      encoding(() => enc.configure(encoder));
    }
    let peak = ff.memoryBytes;
    await pump.run(() => {
      peak = Math.max(peak, ff.memoryBytes);
      onProgress?.(Math.min(1, job.positionUs() / total));
    });
    mark?.check(); // once is enough: every picture has been read by now
    while (!ended) await pump.settle();
    if (enc !== null) {
      await Promise.race([enc.flush(), aborted]).catch((error) => {
        throw signal?.aborted ? signal.reason : (pump.failure ?? browserError('encode', error));
      });
      await pump.settle();
    }
    pump.check();
    if (stream !== null && job.positionUs() === 0) {
      const error = new FfmpegError(NO_PICTURE, 'no picture could be decoded');
      throw decoder === null ? error : browserError('decode', error); // FFmpeg may see more
    }
    if (stream === null && job.positionUs() === 0) throw new FfmpegError(NO_SOUND, 'no sound could be decoded');
    job.finish();
    onProgress?.(1);
    return {
      memoryBytes: Math.max(peak, ff.memoryBytes), decodedBy: decoder ? 'browser' : 'ffmpeg', encodedBy: encoder ? 'browser' : 'ffmpeg', lengthUs: total,
    };
  } finally {
    signal?.removeEventListener('abort', abort);
    pump.close();
    if (enc !== null && enc.state !== 'closed') enc.close();
    job.close();
  }
}
