// What the browser decodes and encodes by itself, and how WebCodecs wants it named.

import { STALL_TICK_MS, StallWatch } from './stall.js';

const hex = (n) => n.toString(16).padStart(2, '0');

function avc(description) {
  if (description?.[0] === 1) {
    if (description.length < 7) return null;
    return { codec: `avc1.${hex(description[1])}${hex(description[2])}${hex(description[3])}`, description };
  }
  // MPEG-TS and AVI keep the stream as Annex B: the numbers are in its sequence parameter set.
  for (let i = 0; description && i + 6 < description.length; i++) {
    if (description[i] === 0 && description[i + 1] === 0 && description[i + 2] === 1 && (description[i + 3] & 31) === 7) {
      return { codec: `avc1.${hex(description[i + 4])}${hex(description[i + 5])}${hex(description[i + 6])}` };
    }
  }
  return null;
}

function hevc(d) {
  if (d?.[0] !== 1 || d.length < 23) return null;
  const space = ['', 'A', 'B', 'C'][d[1] >> 6];
  let flags = 0;
  for (let i = 0; i < 32; i++) flags = (flags << 1) | ((((d[2] << 24) | (d[3] << 16) | (d[4] << 8) | d[5]) >>> i) & 1);
  const limits = [...d.subarray(6, 12)];
  while (limits.length > 0 && limits.at(-1) === 0) limits.pop();
  const tail = limits.map((b) => `.${b.toString(16).toUpperCase()}`).join('');
  return { codec: `hvc1.${space}${d[1] & 31}.${(flags >>> 0).toString(16).toUpperCase()}.${d[1] & 32 ? 'H' : 'L'}${d[12]}${tail}`, description: d };
}

function av1({ description: d, depth }) {
  if (d?.[0] !== 0x81 || d.length < 4) return null;
  const bits = d[2] & 0x40 ? (d[2] & 0x20 ? 12 : 10) : depth > 0 ? depth : 8;
  return { codec: `av01.${d[1] >> 5}.${String(d[1] & 31).padStart(2, '0')}${d[2] & 0x80 ? 'H' : 'M'}.${String(bits).padStart(2, '0')}` };
}

function named(stream, config) {
  switch (stream.codec) {
    case 'h264': return avc(config.description);
    case 'hevc': return hevc(config.description);
    case 'av1': return av1(config);
    case 'vp8': return { codec: 'vp8' };
    case 'vp9': return { codec: `vp09.${String(Math.max(0, config.profile)).padStart(2, '0')}.51.${String(config.depth > 0 ? config.depth : 8).padStart(2, '0')}` };
    default: return null;
  }
}

// FFmpeg's numbers for colours, by WebCodecs' names.
const MATRICES = { 1: 'bt709', 5: 'bt470bg', 6: 'smpte170m' };
const PRIMARIES = { 5: 'bt470bg', 6: 'smpte170m', 12: 'smpte432' };

/** FFmpeg's number of the matrix that a stream goes by, here and in exports: where the file does not say it, by its height. */
export const matrixOf = ({ matrix, height }) => (matrix === 2 ? (height >= 720 ? 1 : 6) : matrix);

/**
 * What the colours of `stream` go by, as FFmpeg has it. A browser looks only into the packets, and takes what says nothing
 * there for BT.709, whatever the container names and however small it is. Undefined where that is left to the browser.
 */
export function colorSpaceOf(stream) {
  const { hdr, primaries, fullRange } = stream;
  const name = MATRICES[matrixOf(stream)];
  if (hdr || name === undefined) return undefined;
  return { matrix: name, primaries: PRIMARIES[primaries] ?? 'bt709', transfer: 'bt709', fullRange: fullRange ?? false };
}

const fromBase64 = (s) => Uint8Array.from(atob(s), (c) => c.charCodeAt(0));

// 128 x 64 (Macs decode pictures of 48 rows without their hardware) in full-range BT.709 H.264: four equal bars.
// Black and white alone stay black and white even if the decoder expands the whole range again.
const FULL_RANGE_PROBE = {
  width: 128,
  height: 64,
  codec: 'avc1.42c00a',
  avcc: 'AULACv/hABpnQsAK2QIJpuAgICgAAAMACAAAAwCgeJEyQAEABWjLgOyy',
  idr: 'AAAANmWIhAz///w9FAAFkXycmKAALIkn4f/4eigADLx5OTFAAFhKTrrrrrrrrrrrrrrrrrrrrrrrrw==',
};
// As large, in studio range: the bluest blue of BT.709 all over (32, 240, 118), which is (1, 0, 255) as RGB.
const BLUE_PROBE = {
  width: 128,
  height: 64,
  codec: 'avc1.42c02a',
  avcc: 'AULAKv/hABhnQsAq3CCaagICAoAAAAMAgAAACgeMGcABAAVozgssgA==',
  idr: 'AAAAKWWIhD8RigACMrHAAESSOAAbvvvvvvvrrrrrrrrrrrrrrrrrrrrrrrrw',
};
const PROBE_MS = 3000; // a decoder that is stuck must not hold up the film as well
const fullRangeProbes = new WeakMap();
const annexProbes = new WeakMap();
const blueProbes = new WeakMap();
const annexHeaders = new WeakMap();

/**
 * What `read` makes of a picture of our own as this browser's `VideoDecoder` hands it out; `failed` where that takes no such picture
 * or does not give it, and null when it did not answer in time.
 */
async function probed({ width, height, codec, avcc, idr }, failed, read, { fullRange, annex = false }) {
  if (typeof VideoDecoder !== 'function' || typeof EncodedVideoChunk === 'undefined') return failed;
  const config = {
    codec, description: fromBase64(avcc), codedWidth: width, codedHeight: height,
    colorSpace: { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange },
  };
  let data = fromBase64(idr);
  if (annex) {
    data = normalizeBridgeChunk('h264', data, true, config.description);
    delete config.description;
  }
  let frame = null;
  let decoder = null;
  let timer;
  try {
    if (!(await VideoDecoder.isConfigSupported(config)).supported) return failed;
    let isLate = false;
    await new Promise((resolve, reject) => {
      timer = setTimeout(() => resolve((isLate = true)), PROBE_MS);
      decoder = new VideoDecoder({
        output: (f) => {
          if (frame === null) frame = f;
          else f.close();
        },
        error: reject,
      });
      decoder.configure(config);
      decoder.decode(new EncodedVideoChunk({ type: 'key', timestamp: 0, duration: 100_000, data }));
      decoder.flush().then(resolve, reject);
    });
    if (frame === null) return isLate ? null : failed;
    return await read(frame, width, height);
  } catch {
    return failed;
  } finally {
    clearTimeout(timer);
    frame?.close();
    if (decoder !== null && decoder.state !== 'closed') decoder.close();
  }
}

/**
 * How this browser's `VideoDecoder` hands out full range (0-255): `right`; `squashed`, as RGB that was made of studio range (16-235) as if
 * that were full, which Firefox on macOS does with what the hardware decodes; or `wrong` in another way. Null when it did not answer in time.
 */
const probeFullRange = (annex = false) => probed(FULL_RANGE_PROBE, annex ? 'wrong' : 'right', async (frame, width, height) => {
  const xs = [1, 3, 5, 7].map((part) => (width * part) >> 3);
  const y = height >> 1;
  const full = [0, 32, 224, 255], studio = [16, 43, 208, 235];
  const isNear = (levels, wanted) => levels.every((value, i) => Math.abs(value - wanted[i]) <= 7);
  const isRgb = RGB.test(frame.format);
  if (isRgb || /^(I420|NV12|I422|I444)/.test(frame.format)) {
    const data = new Uint8Array(frame.allocationSize());
    const [plane] = await frame.copyTo(data);
    // Of RGB green, which is the second in RGBA, RGBX, BGRA and BGRX alike.
    const levels = xs.map((x) => data[plane.offset + y * plane.stride + (isRgb ? x * 4 + 1 : x)]);
    if (!isRgb && !frame.colorSpace?.fullRange) return isNear(levels, studio) ? 'right' : 'wrong';
    return isNear(levels, full) ? 'right' : isRgb && isNear(levels, studio) ? 'squashed' : 'wrong';
  }
  const ctx = new OffscreenCanvas(width, height).getContext('2d', { willReadFrequently: true });
  ctx.drawImage(frame, 0, 0);
  return isNear(xs.map((x) => ctx.getImageData(x, y, 1, 1).data[1]), full) ? 'right' : 'wrong';
}, { fullRange: true, annex });

/** What `probeFullRange` says, asked once for each `VideoDecoder` class. */
async function fullRangeLevels(annex = false) {
  const probes = annex ? annexProbes : fullRangeProbes;
  let probe = probes.get(VideoDecoder);
  if (probe === undefined) {
    probe = probeFullRange(annex);
    probes.set(VideoDecoder, probe);
  }
  const levels = await probe;
  if (levels === null) probes.delete(VideoDecoder); // too late: the next film asks again
  return levels ?? (annex ? 'wrong' : 'right');
}

/**
 * Whether the RGB that this browser's `VideoDecoder` hands out has too little blue, 243 where it should be 255. libyuv makes it so of BT.709,
 * with 2 for 2.112, and Firefox (162) has all its RGB from there. Asked once for each `VideoDecoder` class, when the first RGB comes. One that
 * does not answer in time is not asked again, or every picture would wait for it.
 */
export async function isShortOfBlue() {
  if (typeof VideoDecoder !== 'function') return false;
  if (!blueProbes.has(VideoDecoder)) {
    blueProbes.set(VideoDecoder, probed(BLUE_PROBE, false, async (frame, width, height) => {
      if (!RGB.test(frame.format)) return false;
      const data = new Uint8Array(frame.allocationSize());
      const [{ offset, stride }] = await frame.copyTo(data);
      const at = offset + (height >> 1) * stride + (width >> 1) * 4;
      const [first, green, third] = data.subarray(at, at + 3);
      const [red, blue] = frame.format.startsWith('RGB') ? [first, third] : [third, first];
      return Math.max(red, green) <= 8 && Math.abs(blue - 243) <= 5;
    }, { fullRange: false }));
  }
  return (await blueProbes.get(VideoDecoder)) ?? false;
}

/**
 * The configuration with which this browser decodes `stream`, or null. In `stream.isSquashed` it notes for `push` that pictures of full
 * range come squashed.
 */
export async function decoderFor(stream, config) {
  // The browser would fail where an edit list goes on with a picture that it cannot start with, or a clip that needs headers
  // of its own begins, and an export would start again with FFmpeg after having made all before it.
  if (config?.rangesStandAlone === false && !stream.onlyBrowser) return null;
  if (typeof VideoDecoder === 'undefined') return null;
  const name = named(stream, config);
  if (name === null) return null;
  const full = { ...name, codedWidth: stream.width, codedHeight: stream.height };
  if (config?.severalRanges || config?.hidden) full.hidden = true;
  const colorSpace = colorSpaceOf(stream);
  if (colorSpace !== undefined) full.colorSpace = colorSpace;
  const isSupported = async (one) => (await VideoDecoder.isConfigSupported(one).catch(() => null))?.supported ?? false;
  if (!(await isSupported(full))) return null;
  if (!stream.fullRange) return full;
  const levels = await fullRangeLevels();
  // Squashing loses next to nothing, so FFmpeg's filters take such RGB for what it is, which is several times as quick as if FFmpeg
  // decoded. But that is known only of what is decoded like the probe: progressive H.264, no smaller, that says full range itself.
  const sps = stream.codec === 'h264' ? h264SpsInfo(config.description) : null;
  stream.isSquashed = levels === 'squashed' && sps !== null && sps.fullRange && !sps.interlaced
    && stream.width >= FULL_RANGE_PROBE.width && stream.height >= FULL_RANGE_PROBE.height;
  if (levels === 'right' || stream.isSquashed) return full;
  // Some decoders on iOS expand full range again with avcC, but leave it alone with the same headers in-band.
  if (levels === 'wrong' && await fullRangeLevels(true) === 'right') {
    // Only AVC with a description showed the error. In particular, the same devices decode full-range HEVC correctly.
    if (stream.codec !== 'h264') return full;
    if (!sps?.fullRange || sps.interlaced) return stream.onlyBrowser ? full : null;
    if (!full.description) return full;
    if ((full.description[4] & 3) === 3) {
      const { description, ...annex } = full;
      if (await isSupported(annex)) {
        annexHeaders.set(annex, description);
        return annex;
      }
    }
  }
  // VP9 and AV1 have a decoder in software as well, which leaves them as they are.
  const soft = { ...full, hardwareAcceleration: 'prefer-software' };
  if ((stream.codec === 'vp9' || stream.codec === 'av1') && (await isSupported(soft))) return soft;
  return stream.onlyBrowser ? full : null;
}

// Level -> most macroblocks a second, most macroblocks a picture, H.264 MaxBR cap (bps, <= 50 Mbps).
const LEVELS = [
  [0x1e, 40500, 1620, 10_000_000], [0x1f, 108000, 3600, 14_000_000], [0x20, 216000, 5120, 20_000_000],
  [0x28, 245760, 8192, 20_000_000], [0x2a, 522240, 8704, 50_000_000],
  [0x32, 589824, 22080, 50_000_000], [0x33, 983040, 36864, 50_000_000], [0x34, 2073600, 36864, 50_000_000],
  [0x3c, 4177920, 139264, 50_000_000], [0x3e, 16711680, 139264, 50_000_000],
];

async function supported(config) {
  try {
    return (await VideoEncoder.isConfigSupported(config)).supported;
  } catch {
    return false;
  }
}

// Asking Chrome about both kinds at once can allocate a software encoder just for
// the question (over 1 GB at 4K). Ask about hardware first. The encoder itself
// still gets the original configuration, as does any explicit software retry.
async function encodes(config) {
  if (config.hardwareAcceleration === undefined && await supported({ ...config, hardwareAcceleration: 'prefer-hardware' })) return true;
  return supported(config);
}

const brokenEncoders = new Set();
const preferredEncoders = new Map();
const ORDER_WAIT_MS = 500; // time with only the fifth test picture left in the queue
// The header's reorder count, null where it says nothing, or 'waiting' when the last test picture never got in.
const reorders = new Map();

/** Key identifying an H.264/HEVC encoder profile, acceleration, and latency configuration within this page. */
export function encoderKey(config) {
  if (!config?.codec) return '';
  const hevc = /^(?:hvc1|hev1)\.(\d+)/i.exec(config.codec);
  const family = /^avc1\.[0-9a-f]{4}/i.test(config.codec)
    ? config.codec.slice(0, 9).toLowerCase()
    : hevc
      ? `hvc1.${hevc[1]}`
      : config.codec.toLowerCase();
  return `${family}|${config.hardwareAcceleration ?? 'no-preference'}|${config.latencyMode ?? 'quality'}`;
}

/** Remember an encoder configuration that stalled or failed so later exports skip it immediately. */
export function rememberBrokenEncoder(config) {
  const key = encoderKey(config);
  if (key) brokenEncoders.add(key);
}

/** Remember which working encoder configuration succeeded after `broken` failed. */
export function rememberGoodEncoder(broken, good) {
  const key = encoderKey(broken);
  if (!key || !good?.codec) return;
  const m = /^avc1\.([0-9a-f]{4})/i.exec(good.codec);
  preferredEncoders.set(key, {
    profile: m ? m[1].toLowerCase() : null,
    hardwareAcceleration: good.hardwareAcceleration,
  });
}

export function isBrokenEncoder(config) {
  return brokenEncoders.has(encoderKey(config));
}

export function resetBrokenEncoders() {
  brokenEncoders.clear();
  preferredEncoders.clear();
  reorders.clear();
}

/** Snapshot of learned broken/preferred WebCodecs encoder profiles for carrying across worker restarts. */
export function readEncoderMemory() {
  if (!brokenEncoders.size && !preferredEncoders.size && !reorders.size) return null;
  return {
    broken: [...brokenEncoders],
    preferred: Object.fromEntries(preferredEncoders),
    reorders: Object.fromEntries(reorders),
  };
}

/** Seeds learned broken/preferred WebCodecs encoder profiles into a freshly spawned worker. */
export function seedEncoderMemory(memory) {
  if (!memory) return;
  if (Array.isArray(memory.broken)) for (const key of memory.broken) brokenEncoders.add(key);
  for (const [key, n] of Object.entries(memory.reorders ?? {})) reorders.set(key, n);
  if (memory.preferred && typeof memory.preferred === 'object') {
    for (const [key, value] of Object.entries(memory.preferred)) {
      if (value && typeof value === 'object') preferredEncoders.set(key, value);
    }
  }
}

/** `config` in the Baseline profile, whose pictures are encoded in the order they are shown; null when it is, or cannot be. */
export async function simplerEncoder(config) {
  const simpler = { ...config, codec: config.codec.replace(/^avc1\...../, 'avc1.42e0') };
  return simpler.codec !== config.codec && (await encodes(simpler)) ? simpler : null;
}

/**
 * Next H.264 WebCodecs encoder configuration to try after an encoder ordering, stall, or frame-integrity failure:
 * Baseline first, then `hardwareAcceleration: 'prefer-software'`, and null once exhausted (falling back to FFmpeg).
 */
export async function nextEncoder(config) {
  const simpler = await simplerEncoder(config);
  if (simpler !== null && !isBrokenEncoder(simpler)) return simpler;
  if (config.hardwareAcceleration === 'prefer-software') return null;
  const base = config.codec.replace(/^avc1\...../, 'avc1.42e0');
  for (const codec of base !== config.codec ? [base, config.codec] : [config.codec]) {
    const sw = { ...config, codec, hardwareAcceleration: 'prefer-software' };
    if (!isBrokenEncoder(sw) && (await encodes(sw))) return sw;
  }
  return null;
}

/** The size at which `config` is tried: small, but no larger than its own, which is all that a low level allows. */
export const triedSize = ({ width = 256, height = 256 }) => [width, height].map((n) => Math.max(64, Math.min(256, n & ~1)));

/**
 * The key picture that the browser's encoder makes of `frame`, as `{ raw, desc, annexb }`, or null where it fails.
 * The order test submits the same small picture five times. Only the first key picture is used.
 * Rejects with `waiting` when the encoder takes four but leaves the fifth queued with no output, with `stalled`
 * when the ordinary stall watch expires, or with the reason of `signal`.
 */
export async function encodeOne(codec, config, frame, signal, probeOrder = false) {
  let raw = null;
  let desc = null;
  let failed = false;
  const watch = new StallWatch();
  const encoder = new VideoEncoder({
    output: (chunk, meta) => {
      if (meta?.decoderConfig?.description && desc === null) desc = new Uint8Array(meta.decoderConfig.description);
      if (raw === null && chunk.type === 'key') {
        raw = new Uint8Array(chunk.byteLength);
        chunk.copyTo(raw);
      }
      watch.out(encoder.encodeQueueSize, performance.now());
    },
    error: () => { failed = true; },
  });
  let timer;
  let onAbort;
  const over = new Promise((_, reject) => {
    onAbort = () => reject(signal.reason);
    timer = setInterval(() => {
      const queued = encoder.encodeQueueSize;
      if (watch.tick(queued, performance.now())) reject(Object.assign(new Error('the encoder gives nothing'), { stalled: true }));
      // Some encoders take four pictures but give none until flush. With the fifth still waiting,
      // flush cannot start either. Prefer Baseline in that case without marking this encoder broken.
      if (probeOrder && watch.outCount === 0 && queued === 1 && watch.stalledMs >= ORDER_WAIT_MS) {
        reject(Object.assign(new Error('the last test picture is waiting'), { waiting: true }));
      }
    }, probeOrder ? ORDER_WAIT_MS / 5 : STALL_TICK_MS);
  });
  over.catch(() => {});
  signal?.addEventListener('abort', onAbort);
  try {
    signal?.throwIfAborted();
    encoder.configure(config);
    encoder.encode(frame, { keyFrame: true });
    watch.fed(encoder.encodeQueueSize, performance.now());
    for (let i = 1; probeOrder && i < 5; i++) {
      const next = new VideoFrame(frame, { timestamp: Math.round((i * 1e6) / (config.framerate ?? 30)) });
      try {
        encoder.encode(next);
        watch.fed(encoder.encodeQueueSize, performance.now());
      } finally {
        next.close();
      }
    }
    watch.flushing(encoder.encodeQueueSize, performance.now());
    await Promise.race([encoder.flush(), over]);
    return failed || raw === null ? null : { raw, desc, annexb: normalizeBridgeChunk(codec, raw, true, desc) };
  } finally {
    clearInterval(timer);
    signal?.removeEventListener('abort', onAbort);
    if (encoder.state !== 'closed') encoder.close();
  }
}

/**
 * The encoder for what is written as it comes: `config`, or what comes next where its headers say that it puts pictures
 * ahead of others, as Firefox's does on Windows and Linux in all profiles but Baseline. A short run of small pictures also
 * checks that it can keep accepting pictures until the flush. Where the browser has nothing else it stays `config`,
 * and the first late picture ends it as ever.
 */
export async function inOrder(config, signal) {
  if (!/^avc1\.(?!42)/i.test(config?.codec)) return config;
  const key = encoderKey(config);
  if (!reorders.has(key) && !isBrokenEncoder(config)) {
    const [width, height] = triedSize(config);
    let frame = null;
    try {
      frame = new VideoFrame(new Uint8Array((width * height * 3) >> 1).fill(128), { format: 'I420', codedWidth: width, codedHeight: height, timestamp: 0 });
      const made = await encodeOne('h264', { ...config, width, height, bitrate: Math.min(config.bitrate, 500_000) }, frame, signal, true);
      if (made !== null) reorders.set(key, h264SpsInfo(made.annexb)?.reorder ?? null);
    } catch (error) {
      if (signal?.aborted) throw signal.reason;
      if (error?.waiting) reorders.set(key, 'waiting');
      if (error?.stalled) rememberBrokenEncoder(config);
    } finally {
      frame?.close();
    }
  }
  const isBroken = isBrokenEncoder(config);
  const count = reorders.get(key);
  if (!isBroken && count !== 'waiting' && !(count > 0)) return config;
  const next = await nextEncoder(config);
  // A second High encoder can reorder too. When Baseline is unavailable, leave the usual fallback in place.
  if (!isBroken && !/^avc1\.42/i.test(next?.codec)) return config;
  if (isBroken) rememberGoodEncoder(config, next);
  return next ?? config;
}

/** The H.264 configuration with which this browser encodes such pictures, or null. */
export async function encoderFor({ width, height, fps, bitRate }) {
  if (typeof VideoEncoder === 'undefined') return null;
  const blocks = Math.ceil(width / 16) * Math.ceil(height / 16);
  const level = LEVELS.find(([, rate, size]) => blocks * fps <= rate && blocks <= size)?.[0];
  if (level === undefined) return null;
  for (const profile of ['6400', '4d00', '42e0']) {
    const config = {
      codec: `avc1.${profile}${hex(level)}`, width, height, framerate: fps, bitrate: bitRate,
      latencyMode: 'quality', avc: { format: 'annexb' }, // FFmpeg's muxer makes the MP4 form of it
    };
    const key = encoderKey(config);
    if (brokenEncoders.has(key)) {
      const pref = preferredEncoders.get(key);
      if (pref?.profile) {
        const jumped = {
          ...config,
          codec: `avc1.${pref.profile}${hex(level)}`,
          ...(pref.hardwareAcceleration ? { hardwareAcceleration: pref.hardwareAcceleration } : {}),
        };
        if (!isBrokenEncoder(jumped) && (await encodes(jumped))) return jumped;
      }
      continue;
    }
    if (await encodes(config)) return config;
  }
  const sw = {
    codec: `avc1.42e0${hex(level)}`, width, height, framerate: fps, bitrate: bitRate,
    latencyMode: 'quality', hardwareAcceleration: 'prefer-software', avc: { format: 'annexb' },
  };
  if (!isBrokenEncoder(sw) && (await encodes(sw))) return sw;
  return null;
}

// HEVC level_idc (level * 30) -> MaxLumaSr (samples/s), MaxLumaPs (samples), Main tier MaxBR cap (bps).
const HEVC_LEVELS = [
  [90, 16_588_800, 552_960, 6_000_000],
  [93, 33_177_600, 983_040, 10_000_000],
  [120, 66_846_720, 2_228_224, 12_000_000],
  [123, 133_693_440, 2_228_224, 20_000_000],
  [150, 267_386_880, 8_912_896, 25_000_000],
  [153, 534_773_760, 8_912_896, 40_000_000],
  [156, 1_069_547_520, 8_912_896, 60_000_000],
  [180, 1_069_547_520, 35_651_584, 60_000_000],
  [183, 2_139_095_040, 35_651_584, 120_000_000],
];

/**
 * H.264 or HEVC WebCodecs encoder configuration for short non-keyframe smart-cut bridges matching `stream`:
 * raw stored dimensions, `latencyMode: 'quality'` (never drops frames to meet realtime VBV caps), inline parameter
 * sets (or HVCC + description normalized to Annex B), and a profile that never exceeds the source's own profile.
 */
export async function bridgeEncoderFor(stream, config, { fps, bitRate, minBitRate = 0, configs = null }) {
  if (typeof VideoEncoder === 'undefined') return null;
  const list = configs && configs.length > 0 ? configs : [config];
  if (stream.codec === 'hevc') {
    if (stream.hdr || (stream.pixelFormat !== 'yuv420p' && stream.pixelFormat !== 'yuvj420p')) return null;
    if (list.some((c) => (c?.depth > 0 && c.depth !== 8) || c?.transfer === 16 || c?.transfer === 18)) return null;
    const pixels = stream.width * stream.height;
    const minEntry = HEVC_LEVELS.find(([, sr, ps]) => pixels * fps <= sr && pixels <= ps);
    if (!minEntry) return null;
    const minLevel = minEntry[0];
    let srcLevel = 0;
    const parsed = list.map((c) => hevc(c?.description));
    for (const c of list) {
      const sps = hevcSpsInfo(c?.description);
      if (sps === null || sps.interlaced || sps.bitDepth !== 8 || sps.chromaFormat !== 1) return null;
      if (sps.level >= 30) srcLevel = Math.max(srcLevel, sps.level);
    }
    const level = Math.max(minLevel, srcLevel);
    const levelCap = HEVC_LEVELS.find(([lv]) => lv >= level)?.[3] ?? 60_000_000;
    const targetBitRate = Math.max(400_000, Math.min(levelCap, Math.max(Math.round(bitRate * 1.25), Math.round(minBitRate))));
    const candidates = [];
    if (parsed.length === 1 && parsed[0] !== null && srcLevel >= minLevel) candidates.push(parsed[0].codec);
    for (const c of [`hvc1.1.6.L${level}.B0`, `hvc1.1.6.L${level}.90`, `hvc1.1.6.H${level}.B0`]) {
      if (!candidates.includes(c)) candidates.push(c);
    }
    for (const codec of candidates) {
      for (const fmt of ['annexb', 'hevc']) {
        const cfg = {
          codec, width: stream.width, height: stream.height, framerate: fps, bitrate: targetBitRate,
          latencyMode: 'quality', hevc: { format: fmt },
        };
        if (!isBrokenEncoder(cfg) && (await encodes(cfg))) return cfg;
      }
    }
    for (const codec of candidates) {
      for (const fmt of ['annexb', 'hevc']) {
        const sw = {
          codec, width: stream.width, height: stream.height, framerate: fps, bitrate: targetBitRate,
          latencyMode: 'quality', hardwareAcceleration: 'prefer-software', hevc: { format: fmt },
        };
        if (!isBrokenEncoder(sw) && (await encodes(sw))) return sw;
      }
    }
    return null;
  }
  if (stream.codec !== 'h264') return null;
  const parsed = list.map((c) => avc(c?.description));
  if (parsed.some((p) => p === null)) return null;
  const blocks = Math.ceil(stream.width / 16) * Math.ceil(stream.height / 16);
  const minLevel = LEVELS.find(([, rate, size]) => blocks * fps <= rate && blocks <= size)?.[0];
  if (minLevel === undefined) return null;
  let srcProfile = Infinity;
  let srcLevel = 0;
  for (const p of parsed) {
    srcProfile = Math.min(srcProfile, parseInt(p.codec.slice(5, 7), 16));
    const lv = parseInt(p.codec.slice(9, 11), 16);
    if (Number.isFinite(lv) && lv >= 0x0a) srcLevel = Math.max(srcLevel, lv);
  }
  const level = Math.max(minLevel, srcLevel);
  const candidates = [];
  if (parsed.length === 1 && srcLevel >= minLevel) candidates.push(parsed[0].codec);
  const fallbacks = srcProfile >= 0x64 ? ['6400', '4d00', '42e0'] : srcProfile >= 0x4d ? ['4d00', '42e0'] : ['42e0'];
  for (const profile of fallbacks) {
    const c = `avc1.${profile}${hex(level)}`;
    if (!candidates.includes(c)) candidates.push(c);
  }
  const levelCap = LEVELS.find(([lv]) => lv >= level)?.[3] ?? 50_000_000;
  const targetBitRate = Math.max(400_000, Math.min(levelCap, Math.max(Math.round(bitRate * 1.25), Math.round(minBitRate))));
  for (const codec of candidates) {
    const cfg = {
      codec, width: stream.width, height: stream.height, framerate: fps, bitrate: targetBitRate,
      latencyMode: 'quality', avc: { format: 'annexb' },
    };
    if (!isBrokenEncoder(cfg) && (await encodes(cfg))) return cfg;
  }
  const sw = {
    codec: `avc1.42e0${hex(level)}`, width: stream.width, height: stream.height, framerate: fps, bitrate: targetBitRate,
    latencyMode: 'quality', hardwareAcceleration: 'prefer-software', avc: { format: 'annexb' },
  };
  if (!isBrokenEncoder(sw) && (await encodes(sw))) return sw;
  return null;
}

const HIGH_PROFILES = new Set([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135]);

/** Extracts all H.264 SPS NAL units (type 7) from AVCC extradata or an Annex B byte stream. */
function h264SpsNals(bytes) {
  const out = [];
  if (!bytes || bytes.length < 4) return out;
  if (bytes[0] === 1 && bytes.length >= 7) {
    let pos = 5;
    const nSps = bytes[pos++] & 0x1f;
    for (let i = 0; i < nSps && pos + 2 <= bytes.length; i++) {
      const n = (bytes[pos] << 8) | bytes[pos + 1];
      pos += 2;
      if (n <= 0 || pos + n > bytes.length) break;
      out.push(bytes.subarray(pos, pos + n));
      pos += n;
    }
    return out;
  }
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
    if (start < end && (bytes[start] & 0x1f) === 7) out.push(bytes.subarray(start, end));
    i = end - 1;
  }
  return out;
}

/** Parses one H.264 SPS NAL unit (without start code) for interlace, VUI colour range/tags and the order of pictures. */
function parseSpsNal(nalu) {
  if (!nalu || nalu.length < 4 || (nalu[0] & 0x1f) !== 7) return null;
  const rbsp = [];
  for (let i = 1, zeros = 0; i < nalu.length; i++) {
    const b = nalu[i];
    if (zeros === 2 && b === 3) { zeros = 0; continue; }
    rbsp.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  let bit = 0;
  const totalBits = rbsp.length * 8;
  const u = (n) => {
    if (bit + n > totalBits) return ((bit = totalBits), -1); // and so does all behind it
    let v = 0;
    for (let k = 0; k < n; k++, bit++) v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1);
    return v;
  };
  const ue = () => {
    let lz = 0;
    for (;;) {
      const b = u(1);
      if (b < 0) return -1;
      if (b === 1) break;
      if (++lz > 31) return -1;
    }
    if (lz === 0) return 0;
    const suf = u(lz);
    return suf < 0 ? -1 : ((1 << lz) - 1) + suf;
  };
  const se = () => {
    const k = ue();
    return k < 0 ? null : (k & 1 ? (k + 1) >> 1 : -(k >> 1));
  };
  const profile = u(8);
  if (profile < 0 || u(16) < 0 || ue() < 0) return null;
  if (HIGH_PROFILES.has(profile)) {
    const cf = ue();
    if (cf < 0) return null;
    if (cf === 3 && u(1) < 0) return null;
    if (ue() < 0 || ue() < 0 || u(1) < 0) return null;
    const sm = u(1);
    if (sm < 0) return null;
    if (sm === 1) {
      const count = cf !== 3 ? 8 : 12;
      for (let i = 0; i < count; i++) {
        if (u(1) !== 1) continue;
        const sz = i < 6 ? 16 : 64;
        for (let j = 0, last = 8, next = 8; j < sz; j++) {
          if (next !== 0) {
            const d = se();
            if (d === null) return null;
            next = (last + d + 256) & 255;
          }
          last = next === 0 ? last : next;
        }
      }
    }
  }
  if (ue() < 0) return null; // log2_max_frame_num_minus4
  const poc = ue(); // pic_order_cnt_type: with 2 no picture may come ahead of another
  if (poc < 0) return null;
  if (poc === 0) { if (ue() < 0) return null; }
  else if (poc === 1) {
    if (u(1) < 0 || se() === null || se() === null) return null;
    const n = ue();
    if (n < 0 || n > 256) return null;
    for (let i = 0; i < n; i++) if (se() === null) return null;
  }
  if (ue() < 0 || u(1) < 0 || ue() < 0 || ue() < 0) return null;
  const frameMbsOnly = u(1);
  if (frameMbsOnly < 0) return null;
  const interlaced = frameMbsOnly === 0;
  if (interlaced && u(1) < 0) return null; // mb_adaptive_frame_field_flag
  if (u(1) < 0) return null; // direct_8x8_inference_flag
  const cropping = u(1);
  if (cropping < 0) return null;
  if (cropping === 1 && (ue() < 0 || ue() < 0 || ue() < 0 || ue() < 0)) return null;
  const vuiPresent = u(1);
  if (vuiPresent < 0) return null;
  let fullRange = false;
  let primaries = 2;
  let transfer = 2;
  let matrix = 2;
  let reorder = poc === 2 ? 0 : null;
  if (vuiPresent === 1) {
    const arPresent = u(1);
    if (arPresent < 0) return null;
    if (arPresent === 1) {
      const idc = u(8);
      if (idc < 0) return null;
      if (idc === 255 && (u(16) < 0 || u(16) < 0)) return null;
    }
    const overscan = u(1);
    if (overscan < 0) return null;
    if (overscan === 1 && u(1) < 0) return null;
    const sigPresent = u(1);
    if (sigPresent < 0) return null;
    if (sigPresent === 1) {
      if (u(3) < 0) return null; // video_format
      const vfr = u(1);
      if (vfr < 0) return null;
      fullRange = vfr === 1;
      const colPresent = u(1);
      if (colPresent < 0) return null;
      if (colPresent === 1) {
        primaries = u(8);
        transfer = u(8);
        matrix = u(8);
        if (primaries < 0 || transfer < 0 || matrix < 0) return null;
      }
    }
    // What follows says only `reorder`: where it breaks off, all above still holds.
    const hrd = () => {
      const count = ue() + 1;
      u(8);
      for (let i = 0; i < count && bit < totalBits; i++) { ue(); ue(); u(1); }
      u(20);
      return true;
    };
    if (u(1) === 1) { ue(); ue(); } // chroma_loc_info
    if (u(1) === 1) { u(32); u(32); u(1); } // timing_info
    const hasNal = u(1) === 1 && hrd();
    const hasVcl = u(1) === 1 && hrd();
    if (hasNal || hasVcl) u(1); // low_delay_hrd_flag
    u(1); // pic_struct_present_flag
    if (u(1) === 1) { // bitstream_restriction
      u(1);
      for (let i = 0; i < 4; i++) ue();
      const most = ue(); // max_num_reorder_frames
      if (most >= 0) reorder ??= most;
    }
  }
  return { interlaced, fullRange, primaries, transfer, matrix, reorder };
}

/**
 * Parses the first H.264 SPS in AVCC or Annex B `bytes` for interlace and VUI colour range/tags, or null. `reorder` is how
 * many pictures may come ahead of one that is shown before them, null where it does not say.
 */
export function h264SpsInfo(bytes) {
  for (const nalu of h264SpsNals(bytes)) {
    const info = parseSpsNal(nalu);
    if (info !== null) return info;
  }
  return null;
}

/** Whether any H.264 SPS in AVCC or Annex B `bytes` signals interlaced coding (`frame_mbs_only_flag == 0`). */
export const h264SpsInterlaced = (bytes) => h264SpsNals(bytes).some((nalu) => parseSpsNal(nalu)?.interlaced === true);

/** Extracts all HEVC NAL units of `wantedTypes` (or all if null) from `hvcC` extradata or an Annex B byte stream. */
function hevcNalsFrom(bytes, wantedTypes = null) {
  const out = [];
  if (!bytes || bytes.length < 4) return out;
  if (bytes[0] === 1 && bytes.length >= 23) {
    const numArrays = bytes[22];
    let pos = 23;
    for (let a = 0; a < numArrays && pos + 3 <= bytes.length; a++) {
      const nt = bytes[pos++] & 0x3f;
      const cnt = (bytes[pos] << 8) | bytes[pos + 1];
      pos += 2;
      for (let i = 0; i < cnt && pos + 2 <= bytes.length; i++) {
        const n = (bytes[pos] << 8) | bytes[pos + 1];
        pos += 2;
        if (n <= 0 || pos + n > bytes.length) return out;
        if (wantedTypes === null || wantedTypes.has(nt)) out.push(bytes.subarray(pos, pos + n));
        pos += n;
      }
    }
    return out;
  }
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
    while (end > start && bytes[end - 1] === 0) end--;
    if (start + 1 < end) {
      const nt = (bytes[start] >> 1) & 0x3f;
      if (wantedTypes === null || wantedTypes.has(nt)) out.push(bytes.subarray(start, end));
    }
    i = end - 1;
  }
  return out;
}

const HEVC_SPS_SET = new Set([33]);
const HEVC_PS_SET = new Set([32, 33, 34]);

/** Parses one HEVC SPS NAL unit (type 33, without start code) for profile/level, interlace, reorder, and VUI colour range/tags. */
function parseHevcSpsNal(nalu) {
  if (!nalu || nalu.length < 15 || ((nalu[0] >> 1) & 0x3f) !== 33) return null;
  const rbsp = [];
  for (let i = 2, zeros = 0; i < nalu.length; i++) {
    const b = nalu[i];
    if (zeros === 2 && b === 3) { zeros = 0; continue; }
    rbsp.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  let bit = 0;
  const totalBits = rbsp.length * 8;
  const u = (n) => {
    if (bit + n > totalBits) return -1;
    let v = 0;
    for (let k = 0; k < n; k++, bit++) v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1);
    return v;
  };
  const ue = () => {
    let lz = 0;
    for (;;) {
      const b = u(1);
      if (b < 0) return -1;
      if (b === 1) break;
      if (++lz > 31) return -1;
    }
    if (lz === 0) return 0;
    const suf = u(lz);
    return suf < 0 ? -1 : ((1 << lz) - 1) + suf;
  };
  const se = () => {
    const k = ue();
    return k < 0 ? null : (k & 1 ? (k + 1) >> 1 : -(k >> 1));
  };
  if (u(4) < 0) return null; // sps_video_parameter_set_id
  const maxSubM1 = u(3);
  if (maxSubM1 < 0 || maxSubM1 > 6 || u(1) < 0) return null;
  // profile_tier_level(1, maxSubM1)
  if (u(2) < 0 || u(1) < 0) return null;
  const profile = u(5);
  if (profile < 0 || u(16) < 0 || u(16) < 0) return null;
  const prog = u(1);
  const intl = u(1);
  if (prog < 0 || intl < 0 || u(2) < 0 || u(22) < 0 || u(22) < 0) return null;
  const level = u(8);
  if (level < 0) return null;
  const slProf = [];
  const slLvl = [];
  for (let i = 0; i < maxSubM1; i++) {
    const p = u(1);
    const l = u(1);
    if (p < 0 || l < 0) return null;
    slProf.push(p);
    slLvl.push(l);
  }
  if (maxSubM1 > 0 && u(2 * (8 - maxSubM1)) < 0) return null;
  for (let i = 0; i < maxSubM1; i++) {
    if (slProf[i] && (u(24) < 0 || u(16) < 0 || u(16) < 0 || u(16) < 0 || u(16) < 0)) return null;
    if (slLvl[i] && u(8) < 0) return null;
  }
  if (ue() < 0) return null; // sps_seq_parameter_set_id
  const chromaFormat = ue();
  if (chromaFormat < 0) return null;
  if (chromaFormat === 3 && u(1) < 0) return null;
  if (ue() < 0 || ue() < 0) return null; // width, height
  const confWin = u(1);
  if (confWin < 0) return null;
  if (confWin === 1 && (ue() < 0 || ue() < 0 || ue() < 0 || ue() < 0)) return null;
  const bdLumaM8 = ue();
  const bdChromaM8 = ue();
  const log2PocM4 = ue();
  if (bdLumaM8 < 0 || bdChromaM8 < 0 || log2PocM4 < 0 || log2PocM4 > 12) return null;
  const subOrd = u(1);
  if (subOrd < 0) return null;
  let maxDpb = 1;
  let maxReorder = 0;
  for (let i = subOrd ? 0 : maxSubM1; i <= maxSubM1; i++) {
    const dpbM1 = ue();
    const reord = ue();
    const lat = ue();
    if (dpbM1 < 0 || reord < 0 || lat < 0) return null;
    maxDpb = Math.max(maxDpb, dpbM1 + 1);
    maxReorder = Math.max(maxReorder, reord);
  }
  if (ue() < 0 || ue() < 0 || ue() < 0 || ue() < 0 || ue() < 0 || ue() < 0) return null;
  const slEnabled = u(1);
  if (slEnabled < 0) return null;
  if (slEnabled === 1) {
    const slPresent = u(1);
    if (slPresent < 0) return null;
    if (slPresent === 1) {
      for (let sz = 0; sz < 4; sz++) {
        const nMat = sz === 3 ? 2 : 6;
        for (let m = 0; m < nMat; m++) {
          const mode = u(1);
          if (mode < 0) return null;
          if (mode === 0) {
            if (ue() < 0) return null;
          } else {
            const coef = Math.min(64, 1 << (4 + (sz << 1)));
            if (sz > 1 && se() === null) return null;
            for (let k = 0; k < coef; k++) if (se() === null) return null;
          }
        }
      }
    }
  }
  if (u(1) < 0 || u(1) < 0) return null; // amp, sao
  const pcm = u(1);
  if (pcm < 0) return null;
  if (pcm === 1 && (u(4) < 0 || u(4) < 0 || ue() < 0 || ue() < 0 || u(1) < 0)) return null;
  const numStRps = ue();
  if (numStRps < 0 || numStRps > 64) return null;
  const numDelta = [];
  for (let idx = 0; idx < numStRps; idx++) {
    const inter = idx === 0 ? 0 : u(1);
    if (inter < 0) return null;
    if (inter === 1) {
      if (u(1) < 0 || ue() < 0) return null;
      const prevN = numDelta[idx - 1];
      let cnt = 0;
      for (let j = 0; j <= prevN; j++) {
        const used = u(1);
        if (used < 0) return null;
        const useD = used === 1 ? 1 : u(1);
        if (useD < 0) return null;
        if (useD === 1) cnt++;
      }
      numDelta.push(cnt);
    } else {
      const nNeg = ue();
      const nPos = ue();
      if (nNeg < 0 || nPos < 0 || nNeg + nPos > 32) return null;
      for (let j = 0; j < nNeg; j++) if (ue() < 0 || u(1) < 0) return null;
      for (let j = 0; j < nPos; j++) if (ue() < 0 || u(1) < 0) return null;
      numDelta.push(nNeg + nPos);
    }
  }
  const ltrp = u(1);
  if (ltrp < 0) return null;
  if (ltrp === 1) {
    const nLt = ue();
    if (nLt < 0 || nLt > 32) return null;
    for (let i = 0; i < nLt; i++) if (u(log2PocM4 + 4) < 0 || u(1) < 0) return null;
  }
  if (u(1) < 0 || u(1) < 0) return null; // temporal_mvp, strong_intra
  const vuiPresent = u(1);
  if (vuiPresent < 0) return null;
  let fullRange = false;
  let primaries = 2;
  let transfer = 2;
  let matrix = 2;
  let fieldSeq = false;
  if (vuiPresent === 1) {
    const arPresent = u(1);
    if (arPresent < 0) return null;
    if (arPresent === 1) {
      const idc = u(8);
      if (idc < 0) return null;
      if (idc === 255 && (u(16) < 0 || u(16) < 0)) return null;
    }
    const overscan = u(1);
    if (overscan < 0) return null;
    if (overscan === 1 && u(1) < 0) return null;
    const sigPresent = u(1);
    if (sigPresent < 0) return null;
    if (sigPresent === 1) {
      if (u(3) < 0) return null;
      const vfr = u(1);
      if (vfr < 0) return null;
      fullRange = vfr === 1;
      const colPresent = u(1);
      if (colPresent < 0) return null;
      if (colPresent === 1) {
        primaries = u(8);
        transfer = u(8);
        matrix = u(8);
        if (primaries < 0 || transfer < 0 || matrix < 0) return null;
      }
    }
    const chromaLoc = u(1);
    if (chromaLoc < 0) return null;
    if (chromaLoc === 1 && (ue() < 0 || ue() < 0)) return null;
    if (u(1) < 0) return null; // neutral_chroma_indication_flag
    const fs = u(1);
    if (fs < 0) return null;
    fieldSeq = fs === 1;
  }
  return {
    profile, level, chromaFormat, bitDepth: Math.max(bdLumaM8, bdChromaM8) + 8, maxDpb, maxReorder,
    interlaced: fieldSeq || (intl === 1 && prog === 0), fullRange, primaries, transfer, matrix,
  };
}

/** Parses the first HEVC SPS in `hvcC` or Annex B `bytes`, or null. */
export function hevcSpsInfo(bytes) {
  for (const nalu of hevcNalsFrom(bytes, HEVC_SPS_SET)) {
    const info = parseHevcSpsNal(nalu);
    if (info !== null) return info;
  }
  return null;
}

/** Whether any HEVC SPS in `hvcC` or Annex B `bytes` signals interlaced / field coding. */
export const hevcSpsInterlaced = (bytes) => hevcNalsFrom(bytes, HEVC_SPS_SET).some((nalu) => parseHevcSpsNal(nalu)?.interlaced === true);

/** Parses SPS metadata for either H.264 or HEVC (`hvcC`/`avcC` or Annex B). */
export const videoSpsInfo = (codec, bytes) => (codec === 'hevc' ? hevcSpsInfo(bytes) : h264SpsInfo(bytes));

/** Whether any SPS for `codec` (`'h264'` or `'hevc'`) signals interlaced coding. */
export const videoSpsInterlaced = (codec, bytes) => (codec === 'hevc' ? hevcSpsInterlaced(bytes) : h264SpsInterlaced(bytes));

/**
 * Normalizes a WebCodecs encoded chunk (`bytes`) to Annex B with inline parameter sets on keyframes.
 * Handles browsers (notably Safari HEVC) that emit 4-byte length-prefixed HVCC/AVCC chunks plus out-of-band
 * `meta.decoderConfig.description` even when `format: 'annexb'` was requested.
 */
export function normalizeBridgeChunk(codec, bytes, isKey, description = null) {
  if (!bytes || bytes.length < 4) return bytes;
  // 4-byte Annex B start code is unambiguous (no valid H.264/HEVC NALU is 1 byte).
  if (bytes[0] === 0 && bytes[1] === 0 && bytes[2] === 0 && bytes[3] === 1) return bytes;
  const starts3ByteSc = bytes[0] === 0 && bytes[1] === 0 && bytes[2] === 1;
  // Parse 4-byte length-prefixed NALUs BEFORE treating 00 00 01 as a 3-byte Annex B start code:
  // a 256..511 byte HVCC/AVCC NALU starts with 00 00 01 <low-byte>, which otherwise collides with 00 00 01!
  const nals = [];
  let pos = 0;
  let hasPs = false;
  let validLenPrefixed = true;
  while (pos + 4 <= bytes.length) {
    const len = ((bytes[pos] << 24) | (bytes[pos + 1] << 16) | (bytes[pos + 2] << 8) | bytes[pos + 3]) >>> 0;
    pos += 4;
    if (len === 0 || pos + len > bytes.length) { validLenPrefixed = false; break; }
    const nalu = bytes.subarray(pos, pos + len);
    if ((nalu[0] & 0x80) !== 0 || (codec === 'hevc' && nalu.length < 2)) { validLenPrefixed = false; break; }
    const nt = codec === 'hevc' ? (nalu[0] >> 1) & 0x3f : nalu[0] & 0x1f;
    if (codec === 'hevc' ? nt === 33 : nt === 7) hasPs = true;
    nals.push(nalu);
    pos += len;
  }
  if (!validLenPrefixed || pos !== bytes.length || nals.length === 0) return bytes;
  if (starts3ByteSc && description === null && (bytes[3] & 0x80) === 0) return bytes;
  const prefix = [];
  if (isKey && !hasPs && description) {
    const desc = description instanceof Uint8Array ? description : new Uint8Array(description);
    if (codec === 'hevc') {
      prefix.push(...hevcNalsFrom(desc, HEVC_PS_SET));
    } else if (desc[0] === 1 && desc.length >= 7) {
      let p = 5;
      const nSps = desc[p++] & 0x1f;
      for (let i = 0; i < nSps && p + 2 <= desc.length; i++) {
        const n = (desc[p] << 8) | desc[p + 1];
        p += 2;
        if (n > 0 && p + n <= desc.length) prefix.push(desc.subarray(p, p + n));
        p += n;
      }
      if (p < desc.length) {
        const nPps = desc[p++];
        for (let i = 0; i < nPps && p + 2 <= desc.length; i++) {
          const n = (desc[p] << 8) | desc[p + 1];
          p += 2;
          if (n > 0 && p + n <= desc.length) prefix.push(desc.subarray(p, p + n));
          p += n;
        }
      }
    }
  }
  const all = [...prefix, ...nals];
  let total = 0;
  for (const n of all) total += 4 + n.length;
  const out = new Uint8Array(total);
  let at = 0;
  for (const n of all) {
    out[at] = 0; out[at + 1] = 0; out[at + 2] = 0; out[at + 3] = 1;
    out.set(n, at + 4);
    at += 4 + n.length;
  }
  return out;
}

// Only the settings tested on I420 may have their full-range flag corrected. A retry with a different encoder must pass on its own.
const markedFull = new WeakSet();
export const correctRangeOf = (config) => markedFull.add(config);

/** Whether the cut can keep the source range, after any correction by the muxer. */
export const bridgeRangeMatches = (sps, sourceFullRange, config) => sps !== null && (
  sps.fullRange === Boolean(sourceFullRange) || (!sourceFullRange && sps.fullRange && markedFull.has(config))
);

/**
 * What the browser threw or reported as it was to `where`, 'decode' or 'encode', marked with that in `outside`:
 * FFmpeg can do it in its place.
 */
export function browserError(where, error) {
  if (error.outside !== undefined) return error;
  return Object.assign(new Error(`${where}: ${error.message}`, { cause: error }), { outside: where });
}

/** The formats of pictures of which the browser made RGB, as Firefox does with all. */
export const RGB = /^(RGB|BGR)/;

/**
 * Whether `picture` is RGB that the browser made of what is in the file, as Firefox does with all. It throws where FFmpeg
 * has to decode instead. HDR in 8 bits: skies get bands, where FFmpeg keeps the 10 bits. Of others Firefox goes by BT.709
 * where the stream itself does not name another matrix, whatever the container says. That is right only for what is in
 * BT.709, by its name or, without one, from 720 lines on; in others red turns orange, and more so with each export.
 */
export function isMadeRgb({ format, visibleRect }, { hdr, matrix, onlyBrowser }) {
  if (!RGB.test(format)) return false;
  if (!onlyBrowser && hdr) throw browserError('decode', new Error('HDR in 8-bit RGB'));
  if (!onlyBrowser && (matrix === 2 ? visibleRect.height < 720 : matrix !== 1)) throw browserError('decode', new Error('RGB of colours it may have guessed'));
  return true;
}

/**
 * Whether a packet is a picture of HEVC that refers to ones before the key picture it comes after (RASL), which is shown later. They
 * follow nearly every key picture of a phone's video, and nobody who starts there can decode them: Chrome leaves them out by itself,
 * and Safari's decoder fails.
 */
function needsEarlier({ codec, description }, data) {
  if (!codec.startsWith('hvc1')) return false;
  const prefix = (description[21] & 3) + 1;
  for (let at = 0; at + prefix < data.length; ) {
    let size = 0;
    for (let i = 0; i < prefix; i++) size = size * 256 + data[at++];
    const type = (data[at] >> 1) & 63;
    if (type < 32) return type === 8 || type === 9; // (what is not a slice, as SEI, can come before)
    at += size;
  }
  return false;
}

/**
 * The pictures of HEVC, from one key picture on, in the order they are shown in. A decoder is to give them so, but Safari's gives those
 * of a film with layers of time, as phones make with 60 pictures a second, in the order of the file. `depth`: how many can come before
 * one that is shown earlier, as the stream says.
 */
class InOrder {
  sent = []; // when those are shown that have not come
  held = []; // those that have, but not all that are shown before them
  isAll = false; // nothing more is sent

  constructor(depth, give) {
    Object.assign(this, { depth, give });
  }

  add(picture) {
    const { timestamp } = picture;
    // One that was sent before it and is shown before it would have come by now, in either order: the decoder has lost it.
    const at = this.sent.indexOf(timestamp);
    this.sent = this.sent.filter((us, i) => us > timestamp || (at >= 0 && i > at));
    const next = this.held.findIndex((one) => one.timestamp > timestamp);
    this.held.splice(next < 0 ? this.held.length : next, 0, picture);
    this.move();
  }

  move() {
    const isNext = ({ timestamp }) => (this.isAll || this.held.length + this.sent.length > this.depth) && this.sent.every((us) => us >= timestamp);
    while (this.held.length > 0 && isNext(this.held[0])) this.give(this.held.shift());
  }

  /** Nothing more is sent; `isDone`: nor does anything more come. */
  end(isDone) {
    this.isAll = true;
    if (isDone) this.sent = [];
    this.move();
  }

  close() {
    for (const picture of this.held.splice(0)) picture.close();
  }
}

// Longer than any picture that is stored behind a key picture is shown before it.
const LEAD_US = 60_000_000;

/** The browser's decoder, for the packets of a job. It throws, and gives to `onError`, only errors marked by `browserError`. */
export class Decoder {
  wantsKey = true; // it starts with a key picture, and seeking in some files does not
  wasFlushed = false;
  startUs = 0; // when that is shown
  aheadUs = 0; // what is added to the times for the browser
  order = null;

  constructor(config, { onPicture, onOriginal, onError, onMove }) {
    this.config = config;
    this.avcc = annexHeaders.get(config);
    // A bridge sets the output time itself. Give it the decoder's original frame:
    // encoding a frame with two changes of timestamp can crash Safari.
    this.onPicture = (picture) => {
      const timestamp = picture.timestamp - this.aheadUs;
      if (onOriginal) return onOriginal(picture, timestamp);
      if (!this.aheadUs) return onPicture(picture);
      const own = new VideoFrame(picture, { timestamp });
      picture.close();
      onPicture(own);
    };
    this.onError = (error) => onError(browserError('decode', error));
    this.depth = config.codec.startsWith('hvc1') ? (hevcSpsInfo(config.description)?.maxReorder ?? 0) : null;
    this.decoder = this.ask(() => new VideoDecoder({ output: (picture) => this.came(picture), error: this.onError }));
    this.decoder.ondequeue = onMove;
    try {
      this.ask(() => this.decoder.configure(config));
    } catch (error) {
      this.close();
      throw error;
    }
  }

  get waiting() {
    return this.decoder.decodeQueueSize;
  }

  ask(work) {
    try {
      return work();
    } catch (error) {
      throw browserError('decode', error);
    }
  }

  /** Whether it takes the packet on. `anew`: an edit list goes on elsewhere in the file with this one. */
  decode({ key, clean, ptsUs, durationUs, data, hidden = false, anew = false }) {
    if (this.wantsKey) {
      if (!key) return false;
      // Safari can keep old references through flush(). Starting again at a non-IDR picture of
      // H.264 can then pick a reference with the same frame number from a previous part of the edit.
      if (this.wasFlushed && !clean && this.config.codec.startsWith('avc')) this.restart();
      this.begin(ptsUs);
    } else if (anew) {
      this.goOn(ptsUs, clean);
    } else if (ptsUs < this.startUs && (ptsUs + this.aheadUs < (this.aheadUs ? 1 : 0) || needsEarlier(this.config, data))) return false;
    if (this.avcc) data = normalizeBridgeChunk('h264', data, key, this.avcc);
    // The same time may be both visible and hidden on either side of an edit.
    // Reserve zero for references the browser must decode but never show.
    if (hidden && !this.aheadUs) throw browserError('decode', new Error('hidden picture missing from the index'));
    const timestamp = hidden ? 0 : ptsUs + this.aheadUs;
    if (!hidden) this.order?.sent.push(timestamp);
    this.ask(() => this.decoder.decode(new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp, duration: durationUs, data })));
    return true;
  }

  /**
   * A film whose beginning was cut off without encoding it anew still has the pictures from the key picture up to there, with times
   * below 0. Safari's decoder takes these for the last of all, and gives the others in the order of the file for it.
   */
  begin(startUs) {
    this.wantsKey = false;
    this.startUs = startUs;
    this.aheadUs = startUs < 0 ? LEAD_US - startUs : this.config.hidden ? LEAD_US : 0;
    this.order?.close();
    this.order = this.depth === null ? null : new InOrder(this.depth, this.onPicture);
  }

  /**
   * All pictures of the range before come first, and none behind this one can take them for its references. Nobody has to wait
   * for that. The times go on from one range to the next, and with them the order.
   */
  goOn(startUs, clean) {
    if (!clean && this.config.codec.startsWith('avc')) throw browserError('decode', new Error('a range without an IDR picture'));
    this.startUs = startUs;
    this.decoder.flush().catch(() => {}); // `onError` gets what went wrong
  }

  came(picture) {
    if (this.aheadUs && picture.timestamp === 0) return picture.close();
    if (this.order === null) this.onPicture(picture);
    else this.order.add(picture);
  }

  /** Until all its pictures have come. */
  async flush() {
    if (!this.wantsKey) this.wasFlushed = true;
    this.wantsKey = true;
    const { order } = this;
    order?.end(false);
    await this.decoder.flush().catch((error) => {
      throw browserError('decode', error);
    });
    order?.end(true);
  }

  /** Forgets everything; what waits for `flush` gets an error. */
  restart() {
    this.wasFlushed = false;
    this.wantsKey = true;
    this.order?.close();
    this.ask(() => {
      this.decoder.reset();
      this.decoder.configure(this.config);
    });
  }

  close() {
    this.order?.close();
    if (this.decoder.state !== 'closed') this.decoder.close();
  }
}
