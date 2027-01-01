// Exports that do not encode the pictures anew: whether an edit allows it, and how its parts go into the file.
// Supports both a single file and joined files sharing the same `files` + `parts[{ file, startUs, endUs, ... }]` model.

import { bridgeEncoderFor, bridgeRangeMatches, colorSpaceOf, correctRangeOf, decoderFor, encodeOne, encoderFor, encoderKey, inOrder, nextEncoder, rememberBrokenEncoder, rememberGoodEncoder, RGB, triedSize, videoSpsInfo, videoSpsInterlaced } from './codecs.js';
import { heldBy } from './cover.js';
import { AUDIO_BIT_RATE, coversOf, CUT_NEAR_US, editedSize, entering, lengthUs, OTHER_PRIMARIES, outputRate, picturesStay, REAL_RATE, SOUND_RATE } from './edit.js';
import { CUT, FfmpegError, NO_MEMORY } from './ffmpeg.js';
import { soundsToMix } from './mix.js';
import { AAC_FRAME_SAMPLES, ALLOWED_PRIMING_SAMPLES } from './sound-encoder.js';
import { STALL_TICK_MS, StallWatch } from './stall.js';
import { breathe } from './transcode.js';

// What browsers play and MP4 holds, with the pixel formats that decoders of browsers take.
export const PICTURES = { h264: /^yuvj?420p$/, hevc: /^yuvj?420p(10le)?$/, vp9: /^yuvj?420p(10le)?$/, av1: /^(|gray|yuvj?420p|yuv420p10le)$/ };

export const WHY = { [CUT.HIDDEN]: 'hidden', [CUT.LATE]: 'late-picture', [CUT.TIMES]: 'times' };
const no = (because, more) => ({ possible: false, because, ...more });

/** Normalizes single-file `{ blob, info, config }` or joined `{ files }` into an array of source entries. */
export function sourcesOf(given) {
  if (Array.isArray(given?.files)) return given.files;
  return [{ number: undefined, blob: given.blob, denoisedBlob: given.denoisedBlob ?? null, info: given.info, config: given.config }];
}

/** The distinct sources referenced by `edit.parts`, in order of first appearance, plus `byFile` and `inputOf` maps. */
export function usedSources(given, edit) {
  const sources = sourcesOf(given);
  const joined = Array.isArray(given?.files);
  const byFile = new Map(sources.map((s) => [joined ? s.number : undefined, s]));
  const used = [];
  const inputOf = new Map();
  for (const part of edit.parts) {
    const key = joined ? part.file : undefined;
    if (!inputOf.has(key)) {
      const src = byFile.get(key);
      if (!src) return null;
      inputOf.set(key, used.length);
      used.push(src);
    }
  }
  return { joined, used, byFile, inputOf };
}

/**
 * What is copied from the cut `start` to the cut `end`: by when it is decoded, `fromUs` and `untilUs`, since the index of a file tells that alone
 * (where pictures are reordered it is earlier than they are shown, by a different time in every film), and by where it lies in the file, `from`
 * and `until`, in bytes. What a cut does not tell is taken as far as it may go.
 */
export const packetsOf = (start, end) => ({
  fromUs: start.decodedUs, untilUs: end.decodedUs ?? Number.MAX_SAFE_INTEGER, from: start.place ?? 0, until: end.place ?? Infinity,
});
const ALL_PACKETS = { fromUs: -Number.MAX_SAFE_INTEGER, untilUs: Number.MAX_SAFE_INTEGER, from: 0, until: Infinity };

/**
 * From when until when the pictures begin on which something lies from `startUs` to `endUs` of their file, `{ fromUs, untilUs }`: the
 * second is when the next one does that is as it was, and the first of all is on screen from the start on. A cut there takes in or leaves out
 * whatever is nearer than `CUT_NEAR_US`, so neither is at a picture that has another one so shortly before it. What a file does not tell of
 * its pictures counts as covered.
 */
function spanOf(reader, index, { startUs, endUs }) {
  let fromUs = reader.nextTo(index, startUs + 1)?.before ?? 0;
  while (fromUs > 0) {
    const before = reader.nextTo(index, fromUs)?.before ?? null;
    if (before !== null && fromUs - before > CUT_NEAR_US) break;
    fromUs = before ?? 0;
  }
  let untilUs = Infinity;
  for (let atUs = endUs; atUs < Number.MAX_SAFE_INTEGER; atUs = untilUs + 1) {
    const { before, after } = reader.nextTo(index, atUs) ?? { before: null, after: null };
    untilUs = after ?? Infinity;
    if (before !== null && untilUs - before > CUT_NEAR_US) break;
  }
  return { fromUs, untilUs };
}

/** What the covers of `edit` change of each file, by its key in `readers`: `[{ fromUs, untilUs }]`, see `spanOf`. */
export async function coveredSpans(readers, { joined, byFile }, edit, signal) {
  const all = new Map();
  let told = performance.now();
  for (const [key, reader] of readers) {
    const index = byFile.get(key).info.video;
    const spans = [];
    for (const held of heldBy(coversOf(edit, edit.parts.find(({ file }) => !joined || file === key)))) {
      spans.push(spanOf(reader, index, held));
      if (performance.now() - told > 100) {
        await breathe();
        signal?.throwIfAborted();
        told = performance.now();
      }
    }
    all.set(key, spans);
  }
  return all;
}

/** The pieces of the file(s) that `parts` show, where adjacent parts from the same file merge into one; `first` and `last` number those. */
export function piecesOf(parts) {
  const out = [];
  for (const [i, { file, startUs, endUs }] of parts.entries()) {
    const before = out.at(-1);
    if (before && before.file === file && before.endUs === startUs) Object.assign(before, { endUs, last: i });
    else out.push({ ...(file !== undefined ? { file } : {}), startUs, endUs, first: i, last: i });
  }
  return out;
}

/** What of `info` and the edit alone forbids to copy the pictures, or null. `size` as for an export. */
export function whyNot(info, edit, size, fileBytes) {
  const stream = info.video === null ? null : info.streams[info.video];
  if (stream === null) return no('codec');
  const own = editedSize(stream, edit);
  // A page that asks for fewer bits than the file has wants a smaller file.
  const bitRate = stream.bitRate > 0 ? stream.bitRate : (fileBytes * 8e6) / info.durationUs;
  if (entering(edit)) return no('transition');
  if (edit.over !== null) return no('over');
  if (!picturesStay(stream, edit) || size.width < own.width || size.height < own.height || size.bitRate < bitRate) return no('changed');
  if (!PICTURES[stream.codec]?.test(stream.pixelFormat)) return no('codec');
  return stream.hdr ? no('hdr') : null;
}

/** Whether `config.description` holds 4-byte AVCC (`'avcc'`) or Annex B (`'annexb'`) H.264 parameter sets, or null. */
function h264Framing(description) {
  if (!description || description.length < 7) return null;
  if (description[0] === 1) return (description[4] & 3) === 3 ? 'avcc' : null;
  for (let i = 0; i + 4 < description.length; i++) {
    if (description[i] === 0 && description[i + 1] === 0 &&
        (description[i + 2] === 1 || (description[i + 2] === 0 && description[i + 3] === 1))) return 'annexb';
  }
  return null;
}

/** Whether `config.description` holds 4-byte HVCC (`'hvcc'`) or Annex B (`'annexb'`) HEVC parameter sets, or null. */
function hevcFraming(description) {
  if (!description || description.length < 7) return null;
  if (description[0] === 1) return description.length >= 23 && (description[21] & 3) === 3 ? 'hvcc' : null;
  for (let i = 0; i + 5 < description.length; i++) {
    if (description[i] === 0 && description[i + 1] === 0 &&
        (description[i + 2] === 1 || (description[i + 2] === 0 && description[i + 3] === 1))) return 'annexb';
  }
  return null;
}

export const smartFraming = (codec, description) => (codec === 'hevc' ? hevcFraming(description) : codec === 'h264' ? h264Framing(description) : null);

// The browser may also expand the range while decoding. Check the two patches of the test picture in the raw Y plane instead.
function keptStudioRange(ff, bytes, width, height) {
  const reader = ff.openReader(new Blob([bytes]), { audio: false });
  try {
    const frame = reader.readVideo();
    if (!frame || frame.width !== width || frame.height !== height) return false;
    const { offset, stride } = frame.planes[0];
    const middle = offset + (height >> 1) * stride;
    const y = ff.heap;
    return Math.abs(y[middle + (width >> 2)] - 16) <= 5 && Math.abs(y[middle + (3 * width >> 2)] - 235) <= 5;
  } finally {
    reader.close();
  }
}

/**
 * Probes whether the browser's `VideoEncoder` (and optionally `VideoDecoder`) preserves the source stream's
 * `video_full_range_flag` in SPS VUI on a tiny I420 frame (up to 256×256, clamped to the stream's dimensions).
 * Returns:
 * - `'browser'` when both `VideoEncoder` and `VideoDecoder` preserve the source range (Chrome);
 * - `'ffmpeg'` when `VideoEncoder` preserves range on I420 input but `VideoDecoder` alters range (e.g. Safari's
 *   `VideoDecoder` converting limited-range H.264/HEVC to full-range NV12) or gives RGB (Firefox, whose encoder makes
 *   YUV of it by BT.709 or by BT.601, depending on the system), or browser decode is unavailable/disabled;
 * - `false` when `VideoEncoder` itself cannot preserve the source range (caller falls back to full re-encode).
 */
export async function probeBridgeFullRange(ff, codec, encoderCfg, stream, decoderCfg, preferDecode, signal) {
  if (
    typeof VideoEncoder === 'undefined' ||
    typeof VideoFrame === 'undefined' ||
    typeof EncodedVideoChunk === 'undefined'
  ) return false;
  const sourceFullRange = Boolean(stream.fullRange);
  const cs = colorSpaceOf(stream) ?? { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: sourceFullRange };
  const cache = (ff._bridgeRangeCache ??= new Map());
  const [w, h] = triedSize(encoderCfg);
  const wantBrowserDec = preferDecode !== 'ffmpeg' && decoderCfg !== null && typeof VideoDecoder !== 'undefined';
  const encKey = `enc|${codec}|${encoderCfg.codec}|${encoderCfg.hardwareAcceleration ?? ''}|${encoderCfg.latencyMode ?? ''}|${w}x${h}|${cs.matrix}|${sourceFullRange ? 1 : 0}`;
  const decKey = `dec|${encKey}`;
  if (cache.has(encKey)) {
    if (!cache.get(encKey)) return false;
    if (cache.get(encKey) === 'mislabelled') {
      correctRangeOf(encoderCfg);
      return 'ffmpeg';
    }
    if (!wantBrowserDec) return 'ffmpeg';
    if (cache.has(decKey)) return cache.get(decKey) ? 'browser' : 'ffmpeg';
  }
  const yuv = new Uint8Array((w * h * 3) >> 1);
  for (let i = 0; i < w * h; i += w) {
    yuv.fill(16, i, i + w / 2);
    yuv.fill(235, i + w / 2, i + w);
  }
  yuv.fill(128, w * h);
  const cfg = {
    ...encoderCfg,
    width: w,
    height: h,
    bitrate: Math.min(encoderCfg.bitrate ?? 500_000, 500_000),
    framerate: 30,
  };
  let onAbort;
  const aborted = new Promise((_, reject) => {
    onAbort = () => reject(signal.reason);
    if (signal?.aborted) return reject(signal.reason);
    signal?.addEventListener('abort', onAbort, { once: true });
  });
  aborted.catch(() => {});
  let frame = null;
  let dec = null;
  let decoded = null;
  let decFailed = false;
  try {
    frame = new VideoFrame(yuv, {
      format: 'I420',
      codedWidth: w,
      codedHeight: h,
      timestamp: 0,
      duration: 33_333,
      colorSpace: cs,
    });
    const seed = await encodeOne(codec, cfg, frame, signal);
    frame.close();
    frame = null;
    signal?.throwIfAborted();
    if (seed === null) return false;
    const sps = videoSpsInfo(codec, seed.annexb);
    if (!bridgeRangeMatches(sps, sourceFullRange)) {
      // Earlier WebKit keeps the I420 samples but calls them full range. Use only FFmpeg's I420 with this encoder,
      // never the browser decoder's output, which can really be full range.
      if (!sourceFullRange && sps?.fullRange && keptStudioRange(ff, seed.annexb, w, h)) {
        cache.set(encKey, 'mislabelled');
        correctRangeOf(encoderCfg);
        return 'ffmpeg';
      }
      cache.set(encKey, false);
      return false;
    }
    cache.set(encKey, true);
    if (!wantBrowserDec) return 'ffmpeg';
    dec = new VideoDecoder({
      output: (vf) => {
        if (decoded === null) decoded = vf;
        else vf.close();
      },
      error: () => { decFailed = true; },
    });
    const decCfg = {
      codec: encoderCfg.codec,
      codedWidth: w,
      codedHeight: h,
      hardwareAcceleration: 'no-preference',
      colorSpace: cs,
    };
    if (seed.desc !== null) decCfg.description = seed.desc;
    dec.configure(decCfg);
    dec.decode(new EncodedVideoChunk({ type: 'key', timestamp: 0, duration: 33_333, data: seed.desc !== null ? seed.raw : seed.annexb }));
    await Promise.race([dec.flush(), aborted]);
    signal?.throwIfAborted();
    if (decFailed || decoded === null) {
      cache.set(decKey, false);
      return 'ffmpeg';
    }
    if (Boolean(decoded.colorSpace?.fullRange) !== sourceFullRange || RGB.test(decoded.format)) {
      cache.set(decKey, false);
      return 'ffmpeg';
    }
    const roundTrip = await encodeOne(codec, cfg, decoded, signal);
    signal?.throwIfAborted();
    if (roundTrip === null) {
      cache.set(decKey, false);
      return 'ffmpeg';
    }
    const decOk = bridgeRangeMatches(videoSpsInfo(codec, roundTrip.annexb), sourceFullRange);
    cache.set(decKey, decOk);
    return decOk ? 'browser' : 'ffmpeg';
  } catch (err) {
    if (signal?.aborted) throw signal.reason;
    if (err?.stalled) throw err;
    return cache.get(encKey) === true ? 'ffmpeg' : false;
  } finally {
    signal?.removeEventListener('abort', onAbort);
    frame?.close();
    decoded?.close();
    if (dec !== null && dec.state !== 'closed') dec.close();
  }
}

/**
 * Whether re-encoding HEVC bridge GOPs (`encodedUs` across `bridgeCount` bridges) is expected to beat a full
 * H.264 browser re-encode (`totalOutUs`) when the HEVC encoder is `speedRatio` times slower than H.264.
 * Hardware HEVC encoders (`speedRatio <= 3`) always pass; software HEVC encoders (e.g. WebKit, 10-40x slower
 * than hardware H.264) only smart-cut when the copied interior is long enough to more than pay for the bridges.
 */
export function isHevcBridgeWorthwhile({ encodedUs, totalOutUs, bridgeCount, speedRatio, bridgeDecode, startupUs }) {
  if (!(speedRatio > 3) || encodedUs <= 0 || bridgeCount <= 0) return true;
  const baseUs = Number.isFinite(startupUs) && startupUs > 0 ? startupUs : 150_000;
  const overheadUs = baseUs + (bridgeDecode === 'ffmpeg' ? 150_000 : 0);
  return (encodedUs + bridgeCount * overheadUs) * speedRatio < totalOutUs * 0.75;
}

/**
 * Measures how many times slower the browser's HEVC bridge encoder is than its H.264 full re-encode encoder
 * on small textured I420 frames (cached per engine and encoder family), separating cold-start first-frame
 * latency from steady-state per-frame encode time. Returns `{ ratio: 1, startupUs: 0 }` whenever HEVC is
 * fast (< 60 ms total, i.e. hardware-speed) or no browser H.264 encoder is available.
 */
export async function probeHevcBridgeSpeedRatio(ff, hevcCfg, stream, signal) {
  const FAST = { ratio: 1, startupUs: 0 };
  if (typeof VideoEncoder === 'undefined' || typeof VideoFrame === 'undefined') return FAST;
  const cache = (ff._bridgeRangeCache ??= new Map());
  const [w, h] = triedSize(hevcCfg);
  const probeArea = w * h;
  const scaleFor = ({ rawRatio, startupUs, area }) => {
    if (!(rawRatio > 3)) return { ratio: rawRatio, startupUs };
    const targetArea = Math.max(area, (hevcCfg.width ?? w) * (hevcCfg.height ?? h));
    const scale = targetArea > area ? Math.pow(area / targetArea, 0.3) : 1;
    return { ratio: Math.max(1, rawRatio * scale), startupUs };
  };
  const speedKey = `speed|${encoderKey(hevcCfg)}|${w}x${h}`;
  if (cache.has(speedKey)) return scaleFor(cache.get(speedKey));

  const h264Cfg = await encoderFor({ width: w, height: h, fps: 30, bitRate: 500_000 });
  if (!h264Cfg) {
    cache.set(speedKey, { rawRatio: 1, startupUs: 0, area: probeArea });
    return FAST;
  }
  const sourceFullRange = Boolean(stream.fullRange);
  const cs = colorSpaceOf(stream) ?? { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: sourceFullRange };
  const yuv = new Uint8Array((w * h * 3) >> 1);
  yuv.fill(128, w * h);
  const fillY = (k) => {
    for (let y = 0; y < h; y++) {
      const row = y * w;
      const base = (y * 5 + k * 23) & 255;
      for (let x = 0; x < w; x++) yuv[row + x] = 16 + ((((base + x * 7 + ((x ^ y) << 2)) & 0xff) * 219) >> 8);
    }
  };
  let onAbort;
  const aborted = new Promise((_, reject) => {
    onAbort = () => reject(signal.reason);
    if (signal?.aborted) return reject(signal.reason);
    signal?.addEventListener('abort', onAbort, { once: true });
  });
  aborted.catch(() => {});

  const timeEncode = async (baseCfg, count) => {
    let outCount = 0;
    let firstOut = null;
    let lastOut = null;
    let failed = false;
    const watch = new StallWatch();
    let stallTimer = null;
    let onStall;
    const stalled = new Promise((_, reject) => { onStall = reject; });
    stalled.catch(() => {});
    const enc = new VideoEncoder({
      output: () => {
        const now = performance.now();
        if (firstOut === null) firstOut = now;
        lastOut = now;
        outCount++;
        watch.out(enc.encodeQueueSize, now);
      },
      error: () => { failed = true; },
    });
    try {
      enc.configure({ ...baseCfg, width: w, height: h, bitrate: Math.min(baseCfg.bitrate ?? 500_000, 500_000), framerate: 30 });
      const t0 = performance.now();
      for (let i = 0; i < count; i++) {
        fillY(i);
        const vf = new VideoFrame(yuv, {
          format: 'I420', codedWidth: w, codedHeight: h, timestamp: i * 33_333, duration: 33_333, colorSpace: cs,
        });
        try {
          enc.encode(vf, { keyFrame: i === 0 });
          watch.fed(enc.encodeQueueSize, performance.now());
        } finally {
          vf.close();
        }
      }
      watch.flushing(enc.encodeQueueSize, performance.now());
      stallTimer = setInterval(() => {
        if (watch.tick(enc.encodeQueueSize, performance.now())) {
          clearInterval(stallTimer);
          stallTimer = null;
          onStall(Object.assign(new Error('bridge speed probe stalled'), { stalled: true }));
        }
      }, STALL_TICK_MS);
      await Promise.race([enc.flush(), aborted, stalled]);
      if (failed || outCount === 0) return null;
      const totalMs = Math.max(0.1, performance.now() - t0);
      const firstOutMs = Math.max(0, firstOut - t0);
      const spanMs = outCount > 1 ? Math.max(0, lastOut - firstOut) : 0;
      const perFrameMs = spanMs > 1 ? spanMs / (outCount - 1) : totalMs / outCount;
      return { totalMs, firstOutMs, perFrameMs };
    } finally {
      if (stallTimer !== null) clearInterval(stallTimer);
      if (enc.state !== 'closed') enc.close();
    }
  };

  try {
    const hevc = await timeEncode(hevcCfg, 8);
    signal?.throwIfAborted();
    if (hevc === null) return FAST;
    // Fast hardware HEVC finishes 8 tiny frames well under 60 ms; skip H.264 baseline and avoid cold-start noise.
    if (hevc.totalMs < 60) {
      cache.set(speedKey, { rawRatio: 1, startupUs: 0, area: probeArea });
      return FAST;
    }
    const h264 = await timeEncode(h264Cfg, 60);
    signal?.throwIfAborted();
    if (h264 === null) return FAST;
    const rawRatio = hevc.perFrameMs / Math.max(0.05, h264.perFrameMs);
    const startupUs = Math.min(1_500_000, Math.max(50_000, Math.round(hevc.firstOutMs * 1000)));
    const entry = { rawRatio, startupUs, area: probeArea };
    cache.set(speedKey, entry);
    return scaleFor(entry);
  } catch (err) {
    if (signal?.aborted) throw signal.reason;
    return FAST;
  } finally {
    signal?.removeEventListener('abort', onAbort);
  }
}

export const sameSar = (a, b) => (a.sarNum || 1) * (b.sarDen || 1) === (b.sarNum || 1) * (a.sarDen || 1);

// Allow for the encoder spending more than asked, also on a long span. A browser can
// disregard its target altogether, so a plan with new pictures cannot promise a limit.
export const ENCODED_VIDEO_HEADROOM = 1.25;
export const ENCODED_SRC_FLOOR_HEADROOM = 1.5;
const ENCODED_AUDIO_HEADROOM = 1.05;
export const ENCODED_SPAN_OVERHEAD = 4096;

const PICTURE_ROW = 30; // what the tables of an MP4 may take for a picture, as in native/pion_ffmpeg_web.c
const HEADERS_ROW = 20; // and what they and a join may add to parameter sets that are put before one
const MOST_PICTURES = 60; // a second: where that many come only now and then the rate of a film does not say so
const MP4_HEAD = 1536; // what an MP4 has besides its packets, a row for each and the parameter sets

/**
 * How many bytes at most an MP4 gets by the copied pictures of `spans`, `[{ run, file, startUs, endUs, packets }]` with `packets` as `packetsOf`
 * has them: by the index of their file, or else all that this has between the first of them and the first one behind them. The latter is told in
 * `places`, `[{ run, from, until }]`, since the sound of that time lies in there as well. The parameter sets of one file are in the head as well,
 * by x265 more than 2 KB, and `withHeaders` a key picture may get those of its file before it.
 */
export function copiedPictures({ joined, used, byFile }, readers, spans, withHeaders) {
  let bytes = Math.max(...used.map(({ config }) => config?.description?.length ?? 0));
  const places = [];
  for (const { run, file, startUs, endUs, packets } of spans) {
    const key = joined ? file : undefined;
    const { info, blob, config } = byFile.get(key);
    const told = readers.get(key).bytes(info.video, packets.fromUs, packets.untilUs);
    if (told !== null) {
      bytes += told;
      continue;
    }
    const isInOrder = packets.from <= packets.until;
    const from = isInOrder ? packets.from : 0;
    const until = isInOrder ? Math.min(packets.until, blob.size) : blob.size;
    const { fpsNum, fpsDen } = info.streams[info.video];
    const fps = fpsDen > 0 && fpsNum / fpsDen <= REAL_RATE ? fpsNum / fpsDen : 0;
    const count = Math.ceil(((endUs - startUs) * Math.max(fps, MOST_PICTURES)) / 1e6);
    bytes += until - from + count * (PICTURE_ROW + (withHeaders ? HEADERS_ROW + (config?.description?.length ?? 0) : 0));
    places.push({ run, from, until });
  }
  return { bytes, places };
}

// A single unmixed input can keep its sample rate when FFmpeg encodes the
// sound. Joined files, mixes and the browser encoder always use SOUND_RATE.
function encodedSoundBytes(us, inputs, edit, sounds) {
  const samples = us * SOUND_RATE / 1e6;
  const packets = Math.ceil((samples + Math.max(...ALLOWED_PRIMING_SAMPLES)) / AAC_FRAME_SAMPLES);
  // A sharp onset can spend more bits than the average for several AAC
  // packets. Allow half as much again for the first 200 ms. On a longer
  // cut the existing 5% allowance covers that burst.
  const burst = samples + 0.5 * Math.min(samples, SOUND_RATE / 5);
  const bytes = AUDIO_BIT_RATE / (8 * SOUND_RATE) * Math.max(samples * ENCODED_AUDIO_HEADROOM, packets * AAC_FRAME_SAMPLES, burst);
  const info = inputs?.length === 1 ? inputs[0].info : null;
  const audio = info?.streams[info.audio];
  const rate = audio?.sampleRate;
  if (!(rate > 0 && rate < SOUND_RATE) || soundsToMix(sounds, edit, true) !== null) return Math.ceil(bytes);

  // Count complete packets at that rate, plus one for FFmpeg's encoder delay.
  // Like aacenc, cap a packet at 6144 bits per channel, with at most stereo.
  const count = 1 + Math.ceil(us * rate / 1e6 / AAC_FRAME_SAMPLES);
  const perPacket = Math.min(AUDIO_BIT_RATE * AAC_FRAME_SAMPLES / rate, 6144 * Math.min(audio.channels, 2));
  return Math.ceil(Math.max(bytes, count * perPacket / 8));
}

/** How much space to allow for a file: with `pictures` bytes of these, and `sound` (`'copy' | 'encode' | 'none'`) of `lengthUs`, `soundBytes` of it if copied. */
export function largestSize({ pictures, sound, soundBytes, lengthUs: us, inputs, edit, sounds }) {
  const audio = sound === 'copy' ? soundBytes : sound === 'encode' ? encodedSoundBytes(us, inputs, edit, sounds) : 0;
  return pictures + audio + MP4_HEAD;
}

/**
 * Estimate the new pictures in one stretch between copies. Keep a separate allowance for
 * encoders that overshoot: using that for the expected size adds megabytes at every cut.
 */
export function estimateEncodedSpanBytes({ spanUs, encBitRate, encoder, keyBytes = null, srcSpanBytes = null }) {
  if (!(spanUs > 0)) return { bytes: 0, reserveBytes: 0 };
  const { width, height, framerate } = encoder;
  const pixels = width * height;
  const target = encBitRate / (8 * framerate);
  const kf = keyBytes > 0 ? keyBytes : Math.max(16_384, Math.round((encBitRate * 0.25) / 8));
  const overhead = kf + ENCODED_SPAN_OVERHEAD;
  const rateBytes = Math.round((encBitRate * ENCODED_VIDEO_HEADROOM * spanUs) / 8e6);
  const srcFloor = srcSpanBytes > 0 ? Math.round(srcSpanBytes * ENCODED_SRC_FLOOR_HEADROOM) : 0;

  // At a high target (one bit per pixel per frame) even a few pictures after a cut can
  // cost over twice their share. Count up to half a second, tapering off at lower rates.
  const bitsPerPixel = (8 * target) / pixels;
  const burst = Math.round((2.25 * Math.min(1, bitsPerPixel) * encBitRate * Math.min(spanUs, 500_000)) / 8e6);
  const bytes = overhead + Math.max(rateBytes, srcFloor, burst);

  // For a separate space budget, allow for a first picture up to two bits per pixel
  // even at a low rate, and sustained detail (0.4 bit per pixel, at least 8 KiB).
  // Rate control can take a second to catch up. Count only pictures in this span.
  const frames = Math.max(1, Math.round((spanUs * framerate) / 1e6));
  const peak = Math.sqrt(target * pixels);
  const first = Math.max(pixels / 4, 1.6 * peak);
  const steady = Math.max(8192, pixels / 20, target);
  const startup = Math.max(6 * peak, 1.5 * steady * Math.min(frames, framerate));
  const reserve = overhead + Math.ceil(Math.min(first * frames, steady * frames + startup));
  return { bytes, reserveBytes: Math.max(bytes, reserve) };
}

/** Whether edit settings allow copying the sound unchanged (no denoise, volume 1, speed 1, no fades). */
export function soundStays(infoOrFile, edit) {
  if (edit.denoise || edit.volume !== 1 || edit.fadeInUs > 0 || edit.fadeOutUs > 0) return false;
  if (!edit.parts.every((part) => part.volume === 1 && part.speed === 1 && part.fadeInUs === 0 && part.fadeOutUs === 0)) return false;
  if (!Array.isArray(infoOrFile?.files)) {
    const info = infoOrFile?.info ?? infoOrFile;
    return info?.audio !== null && info?.audio !== undefined;
  }
  const ref = usedSources(infoOrFile, edit);
  return Boolean(ref && ref.used.length > 0 && ref.used.every(({ info }) => info.audio !== null));
}

/**
 * Asks C whether copying the sound of `runs` across `readers` will succeed under `COPY_ALL` or `COPY_PARTS`: null, or how many bytes at most it adds
 * to the file, without what lies in `places` (see `copiedPictures`).
 */
export function planSoundCopy(ff, runs, used, readers, joined, whole, places) {
  if (typeof ff?.soundPlan !== 'function') return 0;
  const readerList = [];
  const readerIdxByKey = new Map();
  for (const src of used) {
    const key = joined ? src.number : undefined;
    readerIdxByKey.set(key, readerList.length);
    readerList.push(readers.get(key));
  }
  const cRuns = runs.map((run) => ({
    readerIdx: readerIdxByKey.get(joined ? run.file : undefined),
    startUs: run.startUs,
    endUs: run.endUs,
  }));
  return ff.soundPlan(readerList, cRuns, whole, places);
}

/** Deterministic cache key for a copy/patch plan so `export()` can reuse a matching `plan()` result. */
export function copyPlanKey({ file, edit, size, format, copy, sound, sounds = [], overlays = [], encoderMemory = null }) {
  const srcKey = (s) => ({
    number: s.number ?? null,
    media: s.media ?? null,
    size: s.blob?.size ?? 0,
    lm: s.blob?.lastModified ?? 0,
    denoised: Boolean(s.denoisedBlob),
    denoisedSize: s.denoisedBlob?.size ?? 0,
    sound: Boolean(s.sound),
  });
  const sources = Array.isArray(file?.files) ? file.files.map(srcKey) : [srcKey(file ?? {})];
  const soundList = sounds.map(({ blob, ...rest }) => ({ ...rest, blobSize: blob?.size ?? 0, blobLm: blob?.lastModified ?? 0 }));
  const overlayList = overlays.map((o) => Object.fromEntries(Object.entries(o).filter(([k]) => k !== 'image')));
  return JSON.stringify({
    sources,
    prefer: file?.prefer ?? null,
    edit,
    size,
    format,
    copy,
    sound: Boolean(sound),
    sounds: soundList,
    overlays: overlayList,
    broken: encoderMemory?.broken ?? [],
  });
}

/** Whether `edit` keeps a single entire file in one unbroken piece. */
export function isWholeFile(infoOrFile, edit) {
  if (edit.canvas !== null) return false;
  const pieces = piecesOf(edit.parts);
  if (pieces.length !== 1) return false;
  if (Array.isArray(infoOrFile?.files)) {
    const src = infoOrFile.files.find((f) => f.number === pieces[0].file);
    return src !== undefined && pieces[0].startUs === 0 && pieces[0].endUs >= src.info.durationUs;
  }
  const info = infoOrFile?.info ?? infoOrFile;
  return pieces[0].startUs === 0 && pieces[0].endUs >= info.durationUs;
}

/**
 * `{ possible: true, sound, bytes, reserveBytes, encodedUs, encodedBytes, smart?, runs?, inputs?, smartDecoders?, smartEncoder? }`, or the first reason why the
 * pictures of this edit have to be encoded anew (`sound`: `'copy' | 'encode' | 'none'`; `bytes`: estimated space to allow for the file). Accepts either a single file
 * `{ blob, info, config }` or joined `{ files: [{ number, blob, info, config }] }` sharing the same `edit.parts` list.
 */
export async function planCopy(ff, given) {
  const { prefer = {}, edit, size, sound = true, sounds = [], overlays = [], signal } = given;
  const ref = usedSources(given, edit);
  const hasOwnSound = Boolean(sound && ref?.used.some((src) => src.info.audio !== null));
  const hasOutSound = sounds.length > 0 || hasOwnSound;
  const noCopy = (because, more) => no(because, { sound: hasOutSound ? 'encode' : 'none', ...more });
  if (overlays.length > 0) return noCopy('overlays'); // overlaid images require re-encoding the pictures
  if (!ref || ref.used.length === 0) return noCopy('changed');
  const { joined, used, byFile, inputOf } = ref;
  const multi = used.length > 1;

  // Validate every referenced source individually (and canvas rate when specified).
  const streamOf = (part) => {
    const info = byFile.get(joined ? part.file : undefined)?.info;
    return info && info.video !== null ? info.streams[info.video] : null;
  };
  if (entering(edit)) return noCopy('transition');
  if (edit.over !== null) return noCopy('over');
  if (!picturesStay(streamOf, edit)) return noCopy('changed');
  for (const src of used) {
    const stream = src.info.video === null ? null : src.info.streams[src.info.video];
    if (stream === null) return noCopy('codec');
    if (src.config?.severalRanges) return noCopy('times');
    const own = editedSize(stream, edit);
    const bitRate = stream.bitRate > 0 ? stream.bitRate : (src.blob.size * 8e6) / src.info.durationUs;
    if (size.width < own.width || size.height < own.height || size.bitRate < bitRate) return noCopy('changed');
    if (!PICTURES[stream.codec]?.test(stream.pixelFormat)) return noCopy('codec');
    if (stream.hdr) return noCopy('hdr');
    if ((joined || edit.canvas !== null) && (OTHER_PRIMARIES.includes(stream.primaries) || stream.fullRange || (stream.matrix !== 1 && stream.matrix !== 2))) {
      return noCopy('changed');
    }
  }
  const s0 = used[0].info.streams[used[0].info.video];
  const rate0 = outputRate(s0);
  if (edit.canvas !== null && Math.abs(edit.canvas.fps - rate0.fpsNum / rate0.fpsDen) > 0.01) return noCopy('changed');

  // Multi-file copy requires compatible H.264 or 8-bit SDR HEVC streams (same codec, stored dimensions, rotation, SAR,
  // colour, and framing) so every copied keyframe can carry its own file's inline parameter sets inside one MP4 track.
  if (multi) {
    const f0 = smartFraming(s0.codec, used[0].config?.description);
    if ((s0.codec !== 'h264' && s0.codec !== 'hevc') || s0.pixelFormat !== 'yuv420p' || s0.fullRange || f0 === null) return noCopy('changed');
    const t0 = used[0].config?.transfer ?? 2;
    for (let i = 1; i < used.length; i++) {
      const s = used[i].info.streams[used[i].info.video];
      const f = smartFraming(s.codec, used[i].config?.description);
      const t = used[i].config?.transfer ?? 2;
      if (s.codec !== s0.codec || s.pixelFormat !== 'yuv420p' || s.fullRange || f !== f0) return noCopy('changed');
      if (s.width !== s0.width || s.height !== s0.height || s.rotation !== s0.rotation || s.mirrored !== s0.mirrored || !sameSar(s, s0)) return noCopy('changed');
      if (s.matrix !== s0.matrix || s.primaries !== s0.primaries || t !== t0) return noCopy('changed');
    }
  }

  const readers = new Map();
  try {
    for (const src of used) {
      readers.set(joined ? src.number : undefined, ff.openReader(src.blob, { video: false, audio: false, probeVideo: false }));
    }
    if (edit.covers !== null) {
      const spans = await coveredSpans(readers, ref, edit, signal);
      const isCovered = ({ file, startUs, endUs }) => spans.get(joined ? file : undefined).some(({ fromUs, untilUs }) => startUs < untilUs && endUs > fromUs);
      if (edit.parts.some(isCovered)) return noCopy('changed');
    }
    let told = performance.now();
    const pieces = piecesOf(edit.parts);
    let firstCutNo = null;
    const cuts = [];
    for (const [i, piece] of pieces.entries()) {
      const key = joined ? piece.file : undefined;
      const src = byFile.get(key);
      const reader = readers.get(key);
      const pair = {};
      for (const edge of ['start', 'end']) {
        const us = piece[`${edge}Us`];
        const edgeCode = edge === 'end' ? 0 : i === 0 && !multi ? 1 : 2;
        const cut = reader.cut(src.info.video, us, edgeCode);
        if (WHY[cut.answer]) return noCopy(WHY[cut.answer]);
        pair[edge] = cut;
        if (cut.answer === CUT.NO && firstCutNo === null) {
          const [before, after] = cut.nearest;
          const nearest = [
            before !== null && (edge === 'start' ? before >= 0 : before > piece.startUs) ? before : null,
            edge === 'start' ? (after !== null && after < piece.endUs ? after : null) : after !== null ? Math.min(after, src.info.durationUs) : null,
          ];
          firstCutNo = { part: edge === 'start' ? piece.first : piece.last, edge, us, nearest };
        }
        if (performance.now() - told > 100) {
          await breathe();
          signal?.throwIfAborted();
          told = performance.now();
        }
      }
      cuts.push(pair);
    }

    let smartRuns = null;
    let smartDecoders = null;
    let smartEncoder = null;
    let smartBridgeDecode = null;
    let encodedUs = 0;
    if (firstCutNo !== null || multi) {
      // Non-keyframe cuts or multi-file H.264/HEVC joins: copy interior GOPs verbatim with per-file inline parameter
      // sets, and bridge only non-keyframe cut boundaries via WebCodecs (using WASM FFmpeg bridge decoding when the
      // browser's VideoDecoder shifts colour range, e.g. Safari).
      // Interlaced streams cannot safely mix with progressive WebCodecs bridges (AVFoundation -11821).
      const framing0 = smartFraming(s0.codec, used[0].config?.description);
      if ((s0.codec !== 'h264' && s0.codec !== 'hevc') || s0.pixelFormat !== 'yuv420p' || s0.hdr || s0.fullRange ||
          framing0 === null || used.some((src) => videoSpsInterlaced(s0.codec, src.config?.description))) {
        return firstCutNo !== null ? noCopy('cut', { at: firstCutNo }) : noCopy('codec');
      }
      const runs = [];
      let copiedUs = 0;
      let outOffsetUs = 0;
      let hasBridges = false;
      const bridgedKeys = new Set();
      for (let i = 0; i < pieces.length; i++) {
        const piece = pieces[i];
        const key = joined ? piece.file : undefined;
        const input = inputOf.get(key);
        const { start, end } = cuts[i];
        // A non-keyframe cut on piece 0 gets a head bridge before the copied packets, so its copied
        // start is no longer the first picture of the output and must be a clean IDR/BLA break (not HEVC CRA).
        const startForCopy = i === 0 && !multi && start.answer === CUT.NO && s0.codec === 'hevc'
          ? readers.get(key).cut(byFile.get(key).info.video, piece.startUs, 2)
          : start;
        if (startForCopy !== start && WHY[startForCopy.answer] && startForCopy.answer !== CUT.HIDDEN) {
          return noCopy(WHY[startForCopy.answer]);
        }
        const copyStartUs = start.answer === CUT.OK
          ? piece.startUs
          : (startForCopy.nearest[1] !== null && startForCopy.nearest[1] > piece.startUs && startForCopy.nearest[1] < piece.endUs ? startForCopy.nearest[1] : null);
        const copyEndUs = copyStartUs === null
          ? null
          : end.answer === CUT.OK
            ? piece.endUs
            : (end.nearest[0] !== null && end.nearest[0] > copyStartUs && end.nearest[0] < piece.endUs ? end.nearest[0] : null);
        if (copyStartUs !== null && copyEndUs !== null && copyEndUs > copyStartUs) {
          copiedUs += copyEndUs - copyStartUs;
          const headBridge = copyStartUs > piece.startUs ? { startUs: piece.startUs, endUs: copyStartUs, outStartUs: outOffsetUs } : null;
          const tailBridge = copyEndUs < piece.endUs ? { startUs: copyEndUs, endUs: piece.endUs, outStartUs: outOffsetUs + (copyEndUs - piece.startUs) } : null;
          if (headBridge) encodedUs += headBridge.endUs - headBridge.startUs;
          if (tailBridge) encodedUs += tailBridge.endUs - tailBridge.startUs;
          if (headBridge || tailBridge) {
            hasBridges = true;
            bridgedKeys.add(key);
          }
          runs.push({
            ...(joined ? { file: piece.file } : {}),
            input,
            first: piece.first,
            last: piece.last,
            startUs: piece.startUs,
            endUs: piece.endUs,
            outStartUs: outOffsetUs,
            copyStartUs,
            copyEndUs,
            packets: packetsOf(startForCopy, end),
            headBridge,
            tailBridge,
          });
        } else {
          hasBridges = true;
          bridgedKeys.add(key);
          encodedUs += piece.endUs - piece.startUs;
          runs.push({
            ...(joined ? { file: piece.file } : {}),
            input,
            first: piece.first,
            last: piece.last,
            startUs: piece.startUs,
            endUs: piece.endUs,
            outStartUs: outOffsetUs,
            copyStartUs: piece.endUs,
            copyEndUs: piece.endUs,
            headBridge: { startUs: piece.startUs, endUs: piece.endUs, outStartUs: outOffsetUs },
            tailBridge: null,
          });
        }
        outOffsetUs += piece.endUs - piece.startUs;
      }
      if (copiedUs <= 0) return noCopy('cut', { at: firstCutNo });

      if (hasBridges) {
        if (prefer.encode === 'ffmpeg') return noCopy('cut', { at: firstCutNo });
        const keys = [...bridgedKeys];
        const maxBitRate = Math.max(...used.map((src) => {
          const st = src.info.streams[src.info.video];
          return st.bitRate > 0 ? st.bitRate : (src.blob.size * 8e6) / src.info.durationUs;
        }));
        const [decList, enc] = await Promise.all([
          prefer.decode === 'ffmpeg'
            ? Promise.resolve(keys.map(() => null))
            : Promise.all(keys.map((key) => {
              const src = byFile.get(key);
              return decoderFor(src.info.streams[src.info.video], src.config);
            })),
          bridgeEncoderFor(s0, used[0].config, {
            fps: rate0.fpsNum / rate0.fpsDen,
            bitRate: maxBitRate,
            configs: used.map((src) => src.config),
          }).then((config) => inOrder(config, signal)),
        ]);
        if (!enc) return noCopy('cut', { at: firstCutNo });
        const allBrowserDec = decList.every((d) => d !== null);
        let picked = null;
        let bridgeDecode = false;
        for (let cand = enc; cand !== null; ) {
          try {
            const mode = await probeBridgeFullRange(
              ff, s0.codec, cand, s0, allBrowserDec ? decList[0] : null, prefer.decode, signal,
            );
            if (mode) {
              picked = cand;
              bridgeDecode = mode;
              break;
            }
            break;
          } catch (err) {
            if (err?.stalled) {
              rememberBrokenEncoder(cand);
              cand = await nextEncoder(cand);
              continue;
            }
            throw err;
          }
        }
        if (!picked || !bridgeDecode) {
          return noCopy('cut', firstCutNo !== null ? { at: firstCutNo } : undefined);
        }
        if (bridgeDecode === 'ffmpeg' && keys.some((key) => byFile.get(key).info.streams[byFile.get(key).info.video].onlyBrowser)) {
          return noCopy('cut', firstCutNo !== null ? { at: firstCutNo } : undefined);
        }
        if (s0.codec === 'hevc') {
          const { ratio: speedRatio, startupUs } = await probeHevcBridgeSpeedRatio(ff, picked, s0, signal);
          const bridgeCount = runs.reduce((n, r) => n + (r.headBridge ? 1 : 0) + (r.tailBridge ? 1 : 0), 0);
          if (!isHevcBridgeWorthwhile({ encodedUs, totalOutUs: outOffsetUs, bridgeCount, speedRatio, bridgeDecode, startupUs })) {
            return noCopy('slow-encoder', firstCutNo !== null ? { at: firstCutNo } : undefined);
          }
        }
        if (picked !== enc) rememberGoodEncoder(enc, picked);
        smartBridgeDecode = bridgeDecode;
        smartDecoders = bridgeDecode === 'browser' ? new Map(keys.map((k, idx) => [k, decList[idx]])) : null;
        smartEncoder = picked;
      }
      smartRuns = runs;
    }

    const whole = smartRuns === null && !multi && isWholeFile(given, edit);
    const spans = smartRuns !== null
      ? smartRuns.map((r, run) => ({ run, file: r.file, startUs: r.copyStartUs, endUs: r.copyEndUs, packets: r.packets })).filter((s) => s.endUs > s.startUs)
      : pieces.map((piece, run) => ({ run, ...piece, packets: whole ? ALL_PACKETS : packetsOf(cuts[run].start, cuts[run].end) }));
    const copied = copiedPictures(ref, readers, spans, smartRuns !== null);
    const soundBytes = sound && sounds.length === 0 && soundStays(given, edit)
      ? planSoundCopy(ff, smartRuns ?? pieces, used, readers, joined, whole, copied.places) : null;
    const copySound = !hasOutSound ? 'none' : soundBytes !== null ? 'copy' : 'encode';
    let encVideoBytes = 0;
    let extraBytes = 0;
    if (encodedUs > 0 && smartRuns !== null) {
      const encBitRate = smartEncoder?.bitrate ?? 0;
      for (const run of smartRuns) {
        const key = joined ? run.file : undefined;
        const src = byFile.get(key);
        const reader = readers.get(key);
        for (const br of [run.headBridge, run.tailBridge]) {
          if (!br) continue;
          const spanUs = br.endUs - br.startUs;
          const kf = typeof reader.keyframeBytes === 'function' ? reader.keyframeBytes(src.info.video, br.startUs) : null;
          const srcBytes = reader.bytes(src.info.video, br.startUs, br.endUs);
          const estimate = estimateEncodedSpanBytes({
            spanUs, encBitRate, encoder: smartEncoder, keyBytes: kf, srcSpanBytes: srcBytes,
          });
          encVideoBytes += estimate.bytes;
          extraBytes += estimate.reserveBytes - estimate.bytes;
        }
      }
    }
    const bytes = largestSize({
      pictures: copied.bytes + encVideoBytes, sound: copySound, soundBytes, lengthUs: lengthUs(edit), inputs: used, edit, sounds,
    });
    const out = { possible: true, sound: copySound, bytes, reserveBytes: bytes + extraBytes, encodedUs, encodedBytes: encVideoBytes, inputs: used };
    if (smartRuns !== null) {
      Object.assign(out, { smart: true, runs: smartRuns, smartDecoders, smartEncoder, smartBridgeDecode });
    }
    return out;
  } catch (error) {
    // Damage in the file, which an export may still get past.
    if (error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY) return noCopy('times');
    throw error;
  } finally {
    for (const reader of readers.values()) reader.close();
  }
}
