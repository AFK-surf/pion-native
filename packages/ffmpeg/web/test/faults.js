// What goes wrong in browsers but not when a test wants it to. Most faults happen once, then all is well.

import { Ffmpeg, STEP } from '../src/ffmpeg.js';

const armed = new Map();
const take = (name) => {
  const fault = armed.get(name);
  armed.delete(name);
  return fault;
};
let release;

// What a test may ask for by `{ fault: 'counts' }`: pictures the browser decoded, copied into FFmpeg's memory and drawn on
// the graphics card, those of them that the worker read back from it, the most of these that it still had to draw, decoders and pictures
// of theirs that nobody closed yet, the most decoders at once, bytes read of files, pictures that an encoder gave ahead of others, the
// milliseconds spent in FFmpeg, and its memory.
const counts = { fault: 'counts', decoded: 0, submitted: 0, copied: 0, drawn: 0, readBack: 0, asked: 0, decoders: 0, mostDecoders: 0, held: 0, read: 0, swapped: 0, readers: 0, ffmpegMs: 0, memoryBytes: 0, asyncWriters: 0, syncWrites: 0 };
let memory = null;
// And `bitmaps`: those that the worker made, and neither closed nor gave away.
let bitmaps = [];
const noted = (bitmap) => (bitmaps = [...bitmaps.filter((one) => one.width > 0), bitmap], bitmap);
if (typeof OffscreenCanvas !== 'undefined') {
  const { transferToImageBitmap } = OffscreenCanvas.prototype;
  OffscreenCanvas.prototype.transferToImageBitmap = function () {
    return noted(transferToImageBitmap.call(this));
  };
  const make = createImageBitmap;
  globalThis.createImageBitmap = async (...args) => noted(await make(...args));
}

// Ahead of the worker's own handler, which does not see these.
let rangeKeys = 0;
let made = 0; // decoders since a fault was armed that is for one of them
let encoders = 0; // and encoders
const PLAN_FAULTS = ['sound-plan-budget', 'reorder', 'range', 'full-range-decode', 'encoder', 'unreadable', 'crash'];
addEventListener('message', (event) => {
  if (event.data.fault === undefined) {
    if (event.data.op === 'export' && event.data.cachedCopyPlan && PLAN_FAULTS.some((name) => armed.has(name))) {
      delete event.data.cachedCopyPlan;
    }
    return;
  }
  event.stopImmediatePropagation();
  if (event.data.fault === 'release') release();
  // The browser calls itself `as` from now on, by which the worker knows Firefox.
  else if (event.data.fault === 'named') Object.defineProperty(navigator, 'userAgent', { configurable: true, value: event.data.as });
  else if (event.data.fault === 'counts') postMessage({ ...counts, bitmaps: bitmaps.filter((one) => one.width > 0).length, memoryBytes: memory?.buffer.byteLength ?? 0 });
  else {
    if (event.data.fault === 'range') rangeKeys = 0;
    if (event.data.of !== undefined) made = encoders = 0;
    armed.set(event.data.fault, event.data);
  }
});

// `slow`: each copy of a picture keeps the worker busy for `ms`, as on a phone, until it is told otherwise.
// `hold`: the browser takes its time to copy a picture into FFmpeg's memory, until `release`.
if (typeof VideoFrame !== 'undefined') {
  const { copyTo } = VideoFrame.prototype;
  VideoFrame.prototype.copyTo = async function (...args) {
    counts.copied++;
    if (take('hold')) {
      const held = new Promise((resolve) => (release = resolve));
      postMessage({ fault: 'held' });
      await held;
      const done = await copyTo.apply(this, args);
      postMessage({ fault: 'copied' });
      return done;
    }
    const layout = await copyTo.apply(this, args);
    for (const until = performance.now() + (armed.get('slow')?.ms ?? 0); performance.now() < until; );
    return layout;
  };
}

// Safari can crash when a decoder's picture gets two new timestamps before encoding.
const layers = new WeakMap();

// `slow-out`: each picture that the worker makes of FFmpeg's memory keeps it busy for `ms`.
if (typeof VideoFrame !== 'undefined') {
  globalThis.VideoFrame = new Proxy(VideoFrame, {
    construct(...args) {
      for (const until = performance.now() + (armed.get('slow-out')?.ms ?? 0); performance.now() < until; );
      const picture = Reflect.construct(...args);
      const source = args[1][0];
      if (armed.has('layers') && source instanceof VideoFrame) layers.set(picture, (layers.get(source) ?? 0) + 1);
      return picture;
    },
  });
}

// `counts.decoders` and `counts.held`.
if (typeof VideoDecoder !== 'undefined') {
  const Real = VideoDecoder;
  const { close } = VideoFrame.prototype;
  const held = new Set();
  const note = () => (counts.held = held.size);
  VideoFrame.prototype.close = function () {
    held.delete(this);
    note();
    return close.call(this);
  };
  globalThis.VideoDecoder = class extends Real {
    constructor({ output, error }) {
      super({ output: (picture) => (held.add(picture), note(), output(picture)), error });
      counts.decoders++;
      counts.mostDecoders = Math.max(counts.mostDecoders, counts.decoders);
    }

    close() {
      counts.decoders--;
      return super.close();
    }
  };
}

// `gone`: the graphics card goes away as it draws the picture behind `after` others, which comes out black then.
if (typeof WebGL2RenderingContext !== 'undefined') {
  const { drawArrays } = WebGL2RenderingContext.prototype;
  WebGL2RenderingContext.prototype.drawArrays = function (...args) {
    const fault = armed.get('gone');
    if (fault !== undefined && fault.after-- <= 0) {
      take('gone');
      this.getExtension('WEBGL_lose_context').loseContext();
    } else {
      counts.drawn++;
    }
    return drawArrays.apply(this, args);
  };
}

// `counts.readBack`.
if (typeof WebGL2RenderingContext !== 'undefined') {
  const { getBufferSubData } = WebGL2RenderingContext.prototype;
  WebGL2RenderingContext.prototype.getBufferSubData = function (...args) {
    counts.readBack++;
    return getBufferSubData.apply(this, args);
  };
}

// `refuses`: a canvas takes no picture made of numbers, once there were `after` others.
if (typeof OffscreenCanvasRenderingContext2D !== 'undefined') {
  const { putImageData } = OffscreenCanvasRenderingContext2D.prototype;
  OffscreenCanvasRenderingContext2D.prototype.putImageData = function (...args) {
    const fault = armed.get('refuses');
    if (fault !== undefined && fault.after-- <= 0) {
      take('refuses');
      throw new RangeError('no room');
    }
    return putImageData.apply(this, args);
  };
}

// `no-room`: the graphics card has no memory for a picture that it is to draw into, which has nothing in it then.
// `gl-oom`: `{ on: 'upload' | 'draw' | 'readPixels' | 'readBack', after }`: injects `OUT_OF_MEMORY` without losing context.
// `gl-throw-upload`: `{ after }`: throws an `OperationError` on the `after`-th VideoFrame upload in `texImage2D`.
// `hardware-card`: masks software WebGL renderer caveats so `prefer: {}` tests default GPU routing on SwiftShader CI.
if (typeof OffscreenCanvas !== 'undefined') {
  const { getContext } = OffscreenCanvas.prototype;
  OffscreenCanvas.prototype.getContext = function (kind, opts) {
    if (armed.has('hardware-card') && kind === 'webgl2' && opts?.failIfMajorPerformanceCaveat) {
      return getContext.call(this, kind, { ...opts, failIfMajorPerformanceCaveat: false });
    }
    return getContext.call(this, kind, opts);
  };
}
if (typeof WebGL2RenderingContext !== 'undefined') {
  const { texImage2D, drawArrays, readPixels, getBufferSubData, getError, getParameter } = WebGL2RenderingContext.prototype;
  let isFull = false;
  const hitOom = (where) => {
    const fault = armed.get('gl-oom');
    if (fault === undefined || fault.on !== where || fault.after-- > 0) return false;
    take('gl-oom');
    isFull = true;
    return true;
  };
  Object.assign(WebGL2RenderingContext.prototype, {
    texImage2D(...args) {
      const src = args[args.length - 1];
      const isFrame = typeof VideoFrame !== 'undefined' && src instanceof VideoFrame;
      if (isFrame) {
        const up = armed.get('gl-throw-upload');
        if (up !== undefined && up.after-- <= 0) {
          take('gl-throw-upload');
          throw new DOMException('The picture could not be taken.', 'OperationError');
        }
        if (hitOom('upload')) return;
      }
      if (args[2] === this.RGBA8 && args[8] === null && take('no-room')) isFull = true;
      else texImage2D.apply(this, args);
    },
    drawArrays(...args) {
      if (hitOom('draw')) return;
      return drawArrays.apply(this, args);
    },
    readPixels(...args) {
      if (hitOom('readPixels')) return;
      return readPixels.apply(this, args);
    },
    getBufferSubData(...args) {
      if (hitOom('readBack')) return;
      return getBufferSubData.apply(this, args);
    },
    getError() {
      const error = isFull ? this.OUT_OF_MEMORY : getError.call(this);
      isFull = false;
      return error;
    },
    getParameter(p) {
      if (armed.has('hardware-card') && (p === this.RENDERER || p === 0x9246)) return 'Test GPU';
      return getParameter.call(this, p);
    },
  });
}

// `slow-card`: it takes `ms` for each picture.
if (typeof WebGL2RenderingContext !== 'undefined') {
  const { drawArrays, fenceSync, getSyncParameter } = WebGL2RenderingContext.prototype;
  const dues = new WeakMap();
  let free = 0; // when it has drawn all
  let waiting = [];
  Object.assign(WebGL2RenderingContext.prototype, {
    drawArrays(...args) {
      const now = performance.now();
      free = Math.max(free, now) + (armed.get('slow-card')?.ms ?? 0);
      waiting = [...waiting.filter((due) => due > now), free];
      counts.asked = Math.max(counts.asked, waiting.length);
      return drawArrays.apply(this, args);
    },
    fenceSync(...args) {
      const fence = fenceSync.apply(this, args);
      dues.set(fence, free);
      return fence;
    },
    getSyncParameter(fence, what) {
      return dues.get(fence) > performance.now() ? this.UNSIGNALED : getSyncParameter.call(this, fence, what);
    },
  });
}

// `lost`: the graphics card went away once the decoder gave `after` pictures: what was painted before is gone, and nothing
// says so.
if (typeof OffscreenCanvasRenderingContext2D !== 'undefined') {
  const { getImageData } = OffscreenCanvasRenderingContext2D.prototype;
  OffscreenCanvasRenderingContext2D.prototype.getImageData = function (...args) {
    if (counts.decoded >= armed.get('lost')?.after) {
      take('lost');
      this.clearRect(0, 0, this.canvas.width, this.canvas.height);
    }
    return getImageData.apply(this, args);
  };
}

// `blank`: the graphics card went away as a picture was put together of others.
if (typeof OffscreenCanvasRenderingContext2D !== 'undefined') {
  const { isContextLost } = OffscreenCanvasRenderingContext2D.prototype;
  OffscreenCanvasRenderingContext2D.prototype.isContextLost = function () {
    return take('blank') !== undefined || (isContextLost?.call(this) ?? false);
  };
}

// `crash`: the instance ends in the middle of a call, as it does when it runs out of stack or hits a trap.
const crashing = (imports) => Object.fromEntries(Object.entries(imports).map(([name, all]) => [name, Object.fromEntries(
  Object.entries(all).map(([key, f]) => [key, typeof f !== 'function' ? f : (...args) => {
    if (take('crash')) throw new WebAssembly.RuntimeError('unreachable');
    return f(...args);
  }]),
)]));
let inside = false;
const timed = (f) => (...args) => {
  if (inside) return f(...args); // from a function of the page that FFmpeg called
  inside = true;
  const began = performance.now();
  try {
    return f(...args);
  } finally {
    counts.ffmpegMs += performance.now() - began;
    inside = false;
  }
};
for (const name of ['instantiate', 'instantiateStreaming']) {
  const real = WebAssembly[name];
  WebAssembly[name] = async (source, imports) => {
    const { module, instance } = await real.call(WebAssembly, source, crashing(imports));
    memory = [...Object.values(instance.exports), ...Object.values(imports).flatMap((all) => Object.values(all))].find((one) => one instanceof WebAssembly.Memory);
    return { module, instance: { exports: Object.fromEntries(Object.entries(instance.exports).map(([key, f]) => [key, typeof f === 'function' ? timed(f) : f])) } };
  };
}

// `pictures`, for as long as the worker lives: the page is sent each picture that goes to the browser's encoder, as
// `{ fault: 'encoded' }`, also the small one with which `inOrder` tries it.
if (typeof VideoEncoder !== 'undefined') {
  const { encode } = VideoEncoder.prototype;
  VideoEncoder.prototype.encode = function (picture, options) {
    if (armed.has('layers') && layers.has(picture)) postMessage({ fault: 'layers', count: layers.get(picture) });
    if (armed.has('pictures')) {
      const copy = picture.clone();
      postMessage({ fault: 'encoded', picture: copy }, [copy]);
    }
    return encode.call(this, picture, options);
  };
}

const { openReader } = Ffmpeg.prototype;
Ffmpeg.prototype.openReader = function (...args) {
  counts.readers++;
  return openReader.apply(this, args);
};

// `slow-step`: each `job.step()` keeps the worker busy for `ms` (optionally once `part >= fromPart`, for `count` steps), as under heavy CPU load.
// With `decode` only steps that send a picture to FFmpeg's decoder take longer. Reading a packet ahead stays fast.
const { openJob } = Ffmpeg.prototype;
Ffmpeg.prototype.openJob = function (...args) {
  const job = openJob.call(this, ...args);
  if (armed.has('store')) {
    const { close } = job;
    job.close = () => {
      close.call(job);
      postMessage({ fault: 'closed-job' });
    };
  }
  if (!armed.has('slow-step')) return job;
  const { step } = job;
  let part = 0;
  let slowed = 0;
  job.step = (...given) => {
    const fault = armed.get('slow-step');
    const isSlow = fault && part >= (fault.fromPart ?? 0) && slowed < (fault.count ?? Infinity);
    const r = step.apply(job, given);
    if (r === STEP.PART) part++;
    if (isSlow && (!fault.decode || (r === STEP.MORE && this.cell(0) === 1))) {
      slowed++;
      for (const until = performance.now() + fault.ms; performance.now() < until; );
    }
    return r;
  };
  return job;
};

// `gif`, for as long as the worker lives: the page is sent each picture that is written into a GIF, as `{ fault: 'written' }`.
const { openGif } = Ffmpeg.prototype;
Ffmpeg.prototype.openGif = function (output, size) {
  const gif = openGif.call(this, output, size);
  if (!armed.has('gif')) return gif;
  const { push, colours } = gif;
  let isWritten = false; // the first time all pictures come, only their colours are counted
  gif.colours = () => (colours.call(gif), (isWritten = true));
  gif.push = (job) => {
    if (isWritten) {
      const planes = job.planes(3).map(({ offset, stride }, i) => ({ stride, data: this.heap.slice(offset, offset + stride * Math.ceil(size.height / (i ? 2 : 1))) }));
      postMessage({ fault: 'written', planes, matrix: this.cell(7) });
    }
    push.call(gif, job);
  };
  return gif;
};

// `sound-plan-budget`: overrides the byte budget passed to `pion_ffmpeg_web_sound_plan` (`bytes: 0` forces immediate
// tail-jump on unindexed containers so short test clips exercise the same path as long high-bitrate files).
const { soundPlan } = Ffmpeg.prototype;
Ffmpeg.prototype.soundPlan = function (readers, runs, whole = false, places = [], byteBudget = -1) {
  const fault = armed.get('sound-plan-budget');
  return soundPlan.call(this, readers, runs, whole, places, fault ? fault.bytes : byteBudget);
};

// `unreadable`: the file cannot be read, once.
const { readAsArrayBuffer } = FileReaderSync.prototype;
FileReaderSync.prototype.readAsArrayBuffer = function (blob) {
  if (take('unreadable')) throw new DOMException('Not now.', 'NotReadableError');
  counts.read += blob.size;
  return readAsArrayBuffer.call(this, blob);
};

// Where an export is kept. `write`: once more than `after` bytes would be written, only half of them are, and the
// call fails as `how` says: by the name of an exception, or 'short' where it only tells how much it wrote.
// `store`: there is no way to a new private file. `flush`, `finish`: a private or a chosen file fails as it is completed.
// All say `met` with the bytes that were written.
const refuse = (fault, written) => {
  postMessage({ fault: 'met', written });
  if (fault.how !== 'short') throw new DOMException('As the test wants it.', fault.how);
};
let written = 0;
const tooMuch = (bytes) => {
  const fault = armed.get('write');
  if (fault === undefined) return null;
  fault.written = (fault.written ?? 0) + bytes;
  if (fault.written <= fault.after) return null;
  written = fault.written - bytes + (bytes >> 1);
  return take('write');
};
if (typeof FileSystemSyncAccessHandle !== 'undefined') {
  // Record the order across the worker boundary and which directory supplied the file.
  const dirs = new WeakMap();
  const { getFileHandle, removeEntry } = FileSystemDirectoryHandle.prototype;
  FileSystemDirectoryHandle.prototype.removeEntry = function (...args) {
    if (!args[0].includes('.lock')) {
      if (take('no-cleanup')) return new Promise(() => {});
      if (take('hold-cleanup')) {
        const held = new Promise((resolve) => (release = resolve));
        postMessage({ fault: 'removing' });
        return held.then(() => removeEntry.apply(this, args));
      }
    }
    return removeEntry.apply(this, args);
  };
  FileSystemDirectoryHandle.prototype.getFileHandle = async function (name, options) {
    const handle = await getFileHandle.call(this, name, options);
    dirs.set(handle, this);
    const trace = armed.get('trace-file');
    if (trace) {
      if (options?.create) trace.root = this;
      else trace.fresh = trace.root !== this;
    }
    return handle;
  };
  const { write, flush, close } = FileSystemSyncAccessHandle.prototype;
  FileSystemSyncAccessHandle.prototype.close = function () {
    close.call(this);
    if (armed.has('trace-file')) postMessage({ fault: 'closed-file' });
  };
  FileSystemSyncAccessHandle.prototype.write = function (data, options) {
    counts.syncWrites++;
    if (take('lose-file')) close.call(this); // as when site data disappears during the write
    const fault = tooMuch(data.length);
    if (fault === null) return write.call(this, data, options);
    const done = write.call(this, data.subarray(0, data.length >> 1), options);
    refuse(fault, written);
    return done;
  };
  FileSystemSyncAccessHandle.prototype.flush = function () {
    const fault = take('flush');
    if (fault) refuse(fault, this.getSize());
    flush.call(this);
    if (armed.has('trace-file')) postMessage({ fault: 'flushed-file' });
  };
  const { createSyncAccessHandle, getFile } = FileSystemFileHandle.prototype;
  FileSystemFileHandle.prototype.getFile = async function () {
    const trace = take('trace-file');
    if (trace) postMessage({ fault: trace.fresh ? 'new-root' : 'old-root' });
    const fault = take('receipt');
    const file = await getFile.call(this);
    if (fault?.how === 'hang') return new Promise(() => {});
    if (fault?.how === 'empty') return new File([], this.name);
    if (fault?.how === 'short') return file.slice(0, -1);
    if (fault?.how === 'gone') await dirs.get(this).removeEntry(this.name);
    return file;
  };
  FileSystemFileHandle.prototype.createSyncAccessHandle = async function (...args) {
    const fault = take('store');
    if (fault) refuse(fault, 0);
    return createSyncAccessHandle.apply(this, args);
  };
}
if (typeof Worker !== 'undefined') {
  const RealWorker = Worker;
  globalThis.Worker = class extends RealWorker {
    constructor(url, options) {
      if (String(url).endsWith('/src/opfs-writer.js')) {
        counts.asyncWriters++;
        const hold = take('hold-nested-close');
        if (hold) {
          const next = new URL('../test/opfs-writer-fault.js', url);
          next.searchParams.set('holdCloseMs', String(hold.ms ?? 8000));
          postMessage({ fault: 'async-writer-opened', heldClose: true });
          super(next, options);
          return;
        }
      }
      super(url, options);
    }
  };
}
if (typeof FileSystemWritableFileStream !== 'undefined') {
  const { write } = FileSystemWritableFileStream.prototype;
  const { close } = WritableStream.prototype;
  FileSystemWritableFileStream.prototype.write = async function (chunk) {
    const fault = tooMuch(chunk.data.length);
    if (fault === null) return write.call(this, chunk);
    await write.call(this, { ...chunk, data: chunk.data.subarray(0, chunk.data.length >> 1) });
    return refuse(fault, written);
  };
  FileSystemWritableFileStream.prototype.close = async function () {
    const fault = take('finish');
    if (fault) refuse(fault, 0);
    return close.call(this);
  };
}

// `shallow`: the decoder gives its pictures in 8-bit RGB, whatever the file has, as Firefox does.
const shallow = (picture) => {
  const { codedWidth, codedHeight, timestamp, duration } = picture;
  picture.close();
  return new VideoFrame(new Uint8Array(codedWidth * codedHeight * 4).fill(128), { format: 'BGRX', codedWidth, codedHeight, timestamp, duration });
};

// `rgb`: the same with the pictures as they are, as Firefox gives plain video on a Mac.
const asRgb = (picture, level = (v) => v) => {
  const { displayWidth: codedWidth, displayHeight: codedHeight, timestamp, duration } = picture;
  const c = new OffscreenCanvas(codedWidth, codedHeight).getContext('2d', { willReadFrequently: true });
  c.drawImage(picture, 0, 0);
  picture.close();
  const { data } = c.getImageData(0, 0, codedWidth, codedHeight);
  for (let i = 0; i < data.length; i += 4) [data[i], data[i + 1], data[i + 2]] = [level(data[i + 2]), level(data[i + 1]), level(data[i])];
  return new VideoFrame(data, { format: 'BGRX', codedWidth, codedHeight, timestamp, duration });
};

// `squashed`: the same of a film in full range, whose light Firefox takes for full after a Mac has made studio range of it.
const squashed = (picture) => asRgb(picture, (v) => 16 + (v * 219) / 255);

// `misnamed`: the pictures as they are, but said to go by BT.709 whatever the file names, as Safari does.
const misnamed = (picture) => {
  const { visibleRect: { width: codedWidth, height: codedHeight }, timestamp, duration } = picture;
  const c = new OffscreenCanvas(codedWidth, codedHeight).getContext('2d', { willReadFrequently: true });
  c.drawImage(picture, 0, 0);
  picture.close();
  return i420(c.getImageData(0, 0, codedWidth, codedHeight).data, { codedWidth, codedHeight, timestamp, duration });
};

// Red, green and blue as BT.601 has them, called BT.709.
const i420 = (rgba, { codedWidth: w, codedHeight: h, timestamp, duration }) => {
  const out = new Uint8Array((w * h * 3) / 2);
  for (let y = 0, i = 0; y < h; y++) {
    for (let x = 0; x < w; x++, i += 4) {
      const [r, g, b] = [rgba[i], rgba[i + 1], rgba[i + 2]];
      out[y * w + x] = 16.5 + 0.2568 * r + 0.5041 * g + 0.0979 * b;
      if (((x | y) & 1) !== 0) continue;
      const at = w * h + (y >> 1) * (w >> 1) + (x >> 1);
      out[at] = 128.5 - 0.1482 * r - 0.291 * g + 0.4392 * b;
      out[at + ((w * h) >> 2)] = 128.5 + 0.4392 * r - 0.3678 * g - 0.0714 * b;
    }
  }
  const colorSpace = { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: false };
  return new VideoFrame(out, { format: 'I420', codedWidth: w, codedHeight: h, timestamp, duration, colorSpace });
};

// `surface`: the pictures as they are, but without a format, as a Mac gives those with 10 bits.
const surface = (picture) => Object.defineProperty(picture, 'format', { value: null });

// `full-range-decode`: the decoder turns limited-range video into a full-range YUV frame, as Safari's VideoDecoder does.
const fullRangeDecode = (picture) => {
  const { codedWidth: w, codedHeight: h, timestamp, duration } = picture;
  picture.close();
  const yuv = new Uint8Array((w * h * 3) >> 1).fill(128);
  return new VideoFrame(yuv, {
    format: 'I420',
    codedWidth: w,
    codedHeight: h,
    timestamp,
    duration,
    colorSpace: { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: true },
  });
};

// `reserved`: the decoder keeps that many pictures (`most`) to itself until more follow, as for B pictures.
// `slowly`: it takes `ms` for each picture, beside the worker.
// `few`: it stops taking packets while `most` of its pictures are not closed, beside the 16 it may need itself.
// `pool`: it holds decoded pictures back while `most` of its pictures are not closed, and `flush()` waits for them.
// `dies`: the decoder gives up after `after` pictures. `stuck`: it takes everything and gives nothing.
// `slowly` and `dies` can be for one decoder alone, the `of`-th that is made from then on.
if (typeof VideoDecoder !== 'undefined') {
  const Real = VideoDecoder;
  self.VideoDecoder = class extends Real {
    constructor({ output: give, error }) {
      const nth = ++made;
      let given = 0;
      const kept = [];
      const held = [];
      const flushing = [];
      let open = 0;
      const giveNow = (picture) => {
        if (!armed.has('pool')) return give(picture);
        held.push(picture);
        this.releasePool();
      };
      const output = (picture) => {
        kept.push(picture);
        while (kept.length > (armed.get('reserved')?.most ?? 0)) giveNow(kept.shift());
      };
      super({
        output: (picture) => {
          counts.decoded++;
          const { close } = picture;
          let isOpen = true;
          picture.close = () => {
            if (isOpen) {
              this.lent--;
              if (picture._pooled) {
                picture._pooled = false;
                open--;
              }
            }
            isOpen = false;
            close.call(picture);
            this.feed();
            this.releasePool();
          };
          if (++given <= (this.has('dies') ? armed.get('dies').after : Infinity)) return output(armed.has('shallow') ? shallow(picture) : armed.has('rgb') ? asRgb(picture) : armed.has('squashed') ? squashed(picture) : armed.has('misnamed') ? misnamed(picture) : armed.has('surface') ? surface(picture) : armed.has('full-range-decode') ? fullRangeDecode(picture) : picture);
          picture.close();
          if (this.state === 'closed') return;
          take('dies');
          this.close();
          error(new DOMException('Decoding error.', 'EncodingError'));
        },
        error,
      });
      this.has = (fault) => armed.has(fault) && (armed.get(fault).of ?? nth) === nth;
      this.releasePool = () => {
        if (this.poolBusy) return;
        this.poolBusy = true;
        const limit = armed.get('pool')?.most ?? Infinity;
        while (held.length > 0 && open < limit) {
          const p = held.shift();
          p._pooled = true;
          open++;
          give(p);
        }
        this.poolBusy = false;
        if (held.length === 0) flushing.splice(0).forEach((r) => r());
      };
      this.clearPool = () => {
        for (const p of held.splice(0)) p.close();
        flushing.splice(0).forEach((r) => r());
      };
      this.waitPool = () => (held.length > 0 ? new Promise((r) => flushing.push(r)) : Promise.resolve());
      this.giveAll = () => kept.splice(0).forEach(giveNow);
      this.todo = [];
      this.lent = 0; // packets and pictures of them that are not closed
    }

    feed() {
      while (armed.has('few') && this.todo.length > 0 && this.lent < armed.get('few').most + 16) {
        this.lent++;
        super.decode(this.todo.shift());
        if (this.todo.length === 0) this.rested?.();
      }
    }

    get decodeQueueSize() {
      return this.todo.length + super.decodeQueueSize;
    }

    work() {
      const { ms } = armed.get('slowly');
      this.nextAt = Math.max(this.nextAt ?? 0, performance.now()) + ms;
      this.timer = setTimeout(() => {
        super.decode(this.todo.shift());
        this.timer = null;
        if (this.todo.length > 0) this.work();
        else this.rested?.();
      }, this.nextAt - performance.now());
    }

    reset() {
      clearTimeout(this.timer);
      this.timer = null;
      this.todo = [];
      this.lent = 0;
      this.clearPool();
      super.reset();
    }

    close() {
      clearTimeout(this.timer);
      this.timer = null;
      this.clearPool();
      super.close();
    }

    decode(chunk) {
      counts.submitted++;
      if (armed.has('stuck')) {
        if (!armed.get('stuck').told) postMessage({ fault: 'stuck' });
        armed.get('stuck').told = true;
        return;
      }
      if (armed.has('few')) {
        this.todo.push(chunk);
        return this.feed();
      }
      if (!this.has('slowly')) return super.decode(chunk);
      this.todo.push(chunk);
      if (!this.timer) this.work();
    }

    async flush() {
      if (armed.has('stuck')) return new Promise(() => {});
      if (this.todo.length > 0) await new Promise((resolve) => (this.rested = resolve));
      await super.flush();
      this.giveAll();
      await this.waitPool();
    }
  };
}

/** Where the first Annex B H.264 SPS NAL unit of `bytes` begins and ends, or null. */
function annexbSpsAt(bytes) {
  let spsStart = -1;
  let spsEnd = -1;
  for (let i = 0; i + 3 < bytes.length; i++) {
    const sc = bytes[i] === 0 && bytes[i + 1] === 0
      ? (bytes[i + 2] === 1 ? 3 : (i + 3 < bytes.length && bytes[i + 2] === 0 && bytes[i + 3] === 1 ? 4 : 0))
      : 0;
    if (!sc) continue;
    const start = i + sc;
    let end = bytes.length;
    for (let j = start; j + 2 < bytes.length; j++) {
      if (bytes[j] === 0 && bytes[j + 1] === 0 &&
          (bytes[j + 2] === 1 || (j + 3 < bytes.length && bytes[j + 2] === 0 && bytes[j + 3] === 1))) {
        end = j;
        break;
      }
    }
    if (start < end && (bytes[start] & 0x1f) === 7) { spsStart = start; spsEnd = end; break; }
    i = end - 1;
  }
  return spsStart < 0 ? null : [spsStart, spsEnd];
}

/** `bytes` with `sps` in the place of the SPS that lies from `start` to `end`. */
function withSps(bytes, [start, end], sps) {
  const out = new Uint8Array(start + sps.length + (bytes.length - end));
  out.set(bytes.subarray(0, start), 0);
  out.set(sps, start);
  out.set(bytes.subarray(end), start + sps.length);
  return out;
}

/** Rewrites the first Annex B H.264 SPS NAL unit to carry `video_full_range_flag = fullRange ? 1 : 0`. */
function rewriteAnnexbSpsRange(bytes, fullRange) {
  const at = annexbSpsAt(bytes);
  if (at === null) return bytes;
  const nalu = bytes.subarray(...at);
  const rbsp = [];
  for (let i = 1, zeros = 0; i < nalu.length; i++) {
    const b = nalu[i];
    if (zeros === 2 && b === 3) { zeros = 0; continue; }
    rbsp.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  let bp = 0;
  const u = (n) => { let v = 0; for (let k = 0; k < n; k++, bp++) v = (v << 1) | ((rbsp[bp >> 3] >> (7 - (bp & 7))) & 1); return v; };
  const ue = () => { let z = 0; while (u(1) === 0) z++; return z === 0 ? 0 : ((1 << z) - 1) + u(z); };
  const se = () => { const v = ue(); return (v & 1) ? (v + 1) >> 1 : -(v >> 1); };
  const profile = u(8); u(16); ue();
  if ([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135].includes(profile)) {
    const cf = ue();
    if (cf === 3) u(1);
    ue(); ue(); u(1);
    if (u(1)) {
      const cnt = cf !== 3 ? 8 : 12;
      for (let i = 0; i < cnt; i++) if (u(1)) {
        const sz = i < 6 ? 16 : 64;
        for (let j = 0, last = 8, next = 8; j < sz; j++) { if (next !== 0) next = (last + se() + 256) & 255; last = next === 0 ? last : next; }
      }
    }
  }
  ue();
  const poc = ue();
  if (poc === 0) ue();
  else if (poc === 1) { u(1); se(); se(); const n = ue(); for (let i = 0; i < n; i++) se(); }
  ue(); u(1); ue(); ue();
  if (!u(1)) u(1);
  u(1);
  if (u(1)) { ue(); ue(); ue(); ue(); }
  const bits = [];
  for (let i = 0; i < bp; i++) bits.push((rbsp[i >> 3] >> (7 - (i & 7))) & 1);
  // vui_parameters_present=1, ar=0, overscan=0, video_signal_type=1, video_format=5(101), full_range, colour_desc=0, chroma=0, timing=0, hrd=0,0, pic_struct=0, restriction=0, stop=1
  bits.push(1, 0, 0, 1, 1, 0, 1, fullRange ? 1 : 0, 0, 0, 0, 0, 0, 0, 0, 1);
  while (bits.length % 8 !== 0) bits.push(0);
  const outRbsp = [];
  for (let i = 0; i < bits.length; i += 8) {
    let b = 0;
    for (let k = 0; k < 8; k++) b = (b << 1) | bits[i + k];
    outRbsp.push(b);
  }
  const newNal = [nalu[0]];
  for (let i = 0, zeros = 0; i < outRbsp.length; i++) {
    const b = outRbsp[i];
    if (zeros === 2 && b <= 3) { newNal.push(3); zeros = 0; }
    newNal.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  return withSps(bytes, at, newNal);
}

// What Firefox writes on Windows, in High: one picture may come ahead of others.
const SAYS_REORDER = Uint8Array.from('6764001eac2cac0a02ff9610000003001000000303c0da08845380'.match(/../g), (byte) => parseInt(byte, 16));

// `encoder`: it cannot be configured (`after` 0), or gives up after that many pictures. With `of` only the one of that number.
// `drop`: silently swallows the `at`-th encoded chunk without raising an error (simulates realtime VBV frame drops).
// For `drop` and `badts` give `width` to spoil the film without spending a fault on the small test pictures.
// `badts`: alters the `at`-th encoded chunk's timestamp (simulates timestamp mismatch).
// `range`: rewrites the `at`-th keyframe's Annex B SPS `video_full_range_flag` (simulates Safari full-range encoding).
// `onekey`: it makes no key picture but the first.
// `reorder`: an encoder that gives every other picture before the one ahead of it, as one with B pictures
// does. With `always` it does so in the Baseline profile too, which has none. With `says` its headers say so, as Firefox's do
// on Windows and Linux, and with `alone` the browser has no Baseline. With `width` only swaps at that width count.
if (typeof VideoEncoder !== 'undefined') {
  const Real = VideoEncoder;
  self.VideoEncoder = class extends Real {
    static async isConfigSupported(config) {
      if (armed.get('reorder')?.alone && config.codec.startsWith('avc1.42')) return { supported: false, config };
      return super.isConfigSupported(config);
    }

    constructor({ output, error }) {
      const nth = ++encoders;
      let held = null;
      let given = 0;
      super({
        output: (chunk, meta) => {
          given++;
          const encFault = armed.get('encoder');
          if (encFault !== undefined && given === encFault.after && (encFault.of ?? nth) === nth) {
            if (!encFault.always) take('encoder');
            this.close();
            return error(new DOMException('Encoding error.', 'EncodingError'));
          }
          if (this.state === 'closed') return;
          const drop = armed.get('drop');
          if (drop !== undefined && (drop.width ?? this.width) === this.width && given === drop.at) {
            if (!drop.always) take('drop');
            return;
          }
          const range = armed.get('range');
          if (range !== undefined && chunk.type === 'key') {
            rangeKeys++;
            if (range.always || rangeKeys === (range.at ?? 1)) {
              if (!range.always) take('range');
              const copy = new Uint8Array(chunk.byteLength);
              chunk.copyTo(copy);
              const patched = rewriteAnnexbSpsRange(copy, range.fullRange ?? true);
              return output(new EncodedVideoChunk({
                type: chunk.type, timestamp: chunk.timestamp, duration: chunk.duration, data: patched,
              }), meta);
            }
          }
          const badts = armed.get('badts');
          if (badts !== undefined && (badts.width ?? this.width) === this.width && (badts.every || given === badts.at)) {
            if (!badts.every && !badts.always) take('badts');
            const copy = new Uint8Array(chunk.byteLength);
            chunk.copyTo(copy);
            return output(new EncodedVideoChunk({
              type: chunk.type, timestamp: chunk.timestamp + (badts.delta ?? 1_000_000), duration: chunk.duration, data: copy,
            }), meta);
          }
          if (this.reorders && armed.get('reorder')?.says && chunk.type === 'key') {
            const copy = new Uint8Array(chunk.byteLength);
            chunk.copyTo(copy);
            return output(new EncodedVideoChunk({
              type: chunk.type, timestamp: chunk.timestamp, duration: chunk.duration, data: withSps(copy, annexbSpsAt(copy), SAYS_REORDER),
            }), meta);
          }
          if (!this.reorders || chunk.type === 'key') return output(chunk, meta);
          if (held === null) return void (held = chunk);
          if ((armed.get('reorder')?.width ?? this.width) === this.width) counts.swapped++;
          output(chunk);
          output(held);
          held = null;
        },
        error,
      });
      this.nth = nth;
    }

    encode(picture, options) {
      if (armed.get('range')?.expand) {
        // This encoder also expands the two patches of the I420 probe, from 16 and 235 to 0 and 255.
        const { codedWidth: w, codedHeight: h, timestamp } = picture;
        const data = new Uint8Array((w * h * 3) / 2).fill(128);
        for (let i = 0; i < w * h; i += w) {
          data.fill(0, i, i + w / 2);
          data.fill(255, i + w / 2, i + w);
        }
        const expanded = new VideoFrame(data, { format: 'I420', codedWidth: w, codedHeight: h, timestamp });
        try { return super.encode(expanded, options); }
        finally { expanded.close(); }
      }
      return super.encode(picture, armed.has('onekey') ? {} : options);
    }

    configure(config) {
      const encFault = armed.get('encoder');
      if (encFault !== undefined && encFault.after === 0 && (encFault.of ?? this.nth) === this.nth) {
        if (!encFault.always) take('encoder');
        throw new DOMException('Not now.', 'NotSupportedError');
      }
      this.width = config.width;
      const fault = armed.get('reorder');
      this.reorders = fault !== undefined && (fault.always || !config.codec.startsWith('avc1.42'));
      return super.configure(config);
    }
  };
}

// `audio-encoder`: injects WebCodecs AudioEncoder failures inside the worker (even on Linux where native AAC
// `isConfigSupported` returns false, by letting calibration succeed with a minimal fake encoder and then firing
// the fault on the actual export encode). Modes: 'error' | 'silent' | 'stall' | 'flush-hang' | 'unsupported'.
{
  const RealAudioEncoder = typeof AudioEncoder === 'undefined' ? null : AudioEncoder;
  const RealAudioDecoder = typeof AudioDecoder === 'undefined' ? null : AudioDecoder;
  const FakeAudioData = typeof AudioData === 'undefined' ? null : AudioData;

  const isRealSupported = async (cfg) => {
    if (!RealAudioEncoder) return { supported: false, config: cfg };
    return RealAudioEncoder.isConfigSupported(cfg);
  };

  // Minimal 2-byte ASC (48 kHz stereo AAC-LC) + deterministic fake chunk carrying PCM peak index for probe calibration.
  const FAKE_ASC = new Uint8Array([0x11, 0x90]);
  const FAKE_PRIMING = 2048;
  let nativeAacSupported = null;

  class FaultAudioEncoder {
    state = 'unconfigured';
    encodeQueueSize = 0;
    ondequeue = null;

    static async isConfigSupported(cfg) {
      const fault = armed.get('audio-encoder');
      if (fault?.mode === 'unsupported') return { supported: false, config: cfg };
      const real = await isRealSupported(cfg);
      if (cfg?.codec === 'mp4a.40.2') nativeAacSupported = Boolean(real?.supported);
      if (real?.supported) return real;
      if (fault && cfg?.codec === 'mp4a.40.2') return { supported: true, config: cfg };
      return real;
    }

    constructor({ output, error }) {
      this._output = output;
      this._error = error;
      this._real = null;
      this._useFake = false;
      this._fed = 0;
      this._emitted = 0;
      this._probePeak = -1;
      this._fault = null;
    }

    configure(cfg) {
      this.state = 'configured';
      const fault = armed.get('audio-encoder');
      this._useFake = false;
      this._fault = null;
      if (RealAudioEncoder && !(cfg?.codec === 'mp4a.40.2' && nativeAacSupported === false)) {
        try {
          this._real = new RealAudioEncoder({
            output: (chunk, meta) => this._onRealChunk(chunk, meta),
            error: (err) => this._error(err),
          });
          this._real.ondequeue = () => {
            this.encodeQueueSize = this._real?.encodeQueueSize ?? 0;
            this.ondequeue?.();
          };
          this._real.configure(cfg);
        } catch {
          this._real = null;
          this._useFake = true;
        }
      } else {
        this._useFake = true;
      }
      if (fault && fault.skipProbes > 0) {
        fault.skipProbes--;
      } else if (fault) {
        this._fault = fault.always ? fault : take('audio-encoder');
        if (this._fault.mode === 'error' && this._fault.after === 0) {
          this.state = 'closed';
          this._real?.close();
          this._real = null;
          throw new DOMException('AudioEncoder configure failed.', 'NotSupportedError');
        }
      }
    }

    _onRealChunk(chunk, meta) {
      this._emitted++;
      if (this._fault?.mode === 'silent') return;
      if (this._fault?.mode === 'stall' && this._emitted > (this._fault.after ?? 2)) return;
      if (this._fault?.mode === 'error' && this._emitted === (this._fault.after ?? 2)) {
        this.close();
        this._error(new DOMException('AudioEncoder async error.', 'EncodingError'));
        return;
      }
      this._output(chunk, meta);
    }

    encode(ad) {
      if (this.state !== 'configured') throw new DOMException('Not configured', 'InvalidStateError');
      if (this._real && !this._useFake) {
        if (this._fault?.mode === 'silent') {
          this.encodeQueueSize++;
          return;
        }
        this._real.encode(ad);
        this.encodeQueueSize = this._real.encodeQueueSize;
        return;
      }
      // Fake encoder path (used on Linux where native AAC is absent, only while `audio-encoder` fault is armed).
      const n = ad.numberOfFrames;
      const buf = new Float32Array(n);
      ad.copyTo(buf, { planeIndex: 0, format: 'f32-planar' });
      for (let i = 0; i < n; i++) {
        if (Math.abs(buf[i]) > 0.5 && this._probePeak < 0) this._probePeak = this._fed + i;
      }
      this._fed += n;
      if (this._fault?.mode === 'silent') {
        this.encodeQueueSize++;
        return;
      }
      if (this._fault?.mode === 'error' && this._emitted >= (this._fault.after ?? 1)) {
        queueMicrotask(() => {
          if (this.state !== 'closed') {
            this.close();
            this._error(new DOMException('AudioEncoder async error.', 'EncodingError'));
          }
        });
        return;
      }
      if (this._fault?.mode === 'stall' && this._emitted >= (this._fault.after ?? 2)) {
        this.encodeQueueSize++;
        return;
      }
      while ((this._emitted + 1) * 1024 <= this._fed + FAKE_PRIMING) {
        const idx = this._emitted++;
        const payload = new Uint8Array(8);
        new DataView(payload.buffer).setInt32(0, idx, true);
        new DataView(payload.buffer).setInt32(4, this._probePeak, true);
        const meta = idx === 0 ? { decoderConfig: { codec: 'mp4a.40.2', sampleRate: 48000, numberOfChannels: 2, description: FAKE_ASC } } : undefined;
        const ts = Math.round((idx * 1024 * 1e6) / 48000);
        queueMicrotask(() => {
          if (this.state === 'closed') return;
          this._output({
            type: 'key', timestamp: ts, duration: 21333, byteLength: payload.length,
            copyTo: (dst) => new Uint8Array(dst.buffer ?? dst, dst.byteOffset ?? 0, dst.byteLength).set(payload),
          }, meta);
        });
      }
    }

    async flush() {
      if (this._fault?.mode === 'flush-hang') return new Promise(() => {});
      if (this._real && !this._useFake) return this._real.flush();
      await new Promise((r) => setTimeout(r, 0));
    }

    close() {
      this.state = 'closed';
      if (this._real && this._real.state !== 'closed') this._real.close();
      this._real = null;
    }
  }

  // Pair fake decoder for calibration when FakeAudioEncoder was used on Linux.
  if (RealAudioDecoder && FakeAudioData) {
    self.AudioDecoder = class extends RealAudioDecoder {
      constructor({ output, error }) {
        super({ output, error });
        this._out = output;
        this._fake = false;
        this._frames = 0;
      }
      configure(cfg) {
        if (armed.has('audio-encoder') && cfg?.codec === 'mp4a.40.2' && nativeAacSupported === false) {
          this._fake = true;
          return;
        }
        return super.configure(cfg);
      }
      decode(chunk) {
        if (!this._fake) return super.decode(chunk);
        const bytes = new Uint8Array(chunk.byteLength);
        chunk.copyTo(bytes);
        const dv = new DataView(bytes.buffer);
        const idx = dv.getInt32(0, true);
        const peak = dv.getInt32(4, true);
        const pcm = new Float32Array(1024 * 2);
        const target = peak >= 0 ? peak + FAKE_PRIMING : -1;
        const start = idx * 1024;
        if (target >= start && target < start + 1024) {
          pcm[target - start] = 0.8;
          pcm[1024 + target - start] = 0.8;
        }
        this._frames++;
        queueMicrotask(() => {
          this._out(new FakeAudioData({
            format: 'f32-planar', sampleRate: 48000, numberOfFrames: 1024, numberOfChannels: 2,
            timestamp: chunk.timestamp, data: pcm,
          }));
        });
      }
      async flush() {
        if (!this._fake) return super.flush();
        await new Promise((r) => setTimeout(r, 0));
      }
    };
  }
  if (RealAudioEncoder) self.AudioEncoder = FaultAudioEncoder;
}
