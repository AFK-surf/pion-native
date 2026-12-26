// Exports that do not encode the pictures anew: whether an edit allows it, and how its parts go into the file.
// Supports both a single file and joined files sharing the same `files` + `parts[{ file, startUs, endUs, ... }]` model.

import { bridgeEncoderFor, bridgeRangeMatches, decoderFor, h264SpsInfo, h264SpsInterlaced, nextEncoder, rememberBrokenEncoder, rememberGoodEncoder } from './codecs.js';
import { AUDIO_BIT_RATE, editedSize, entering, lengthUs, OTHER_PRIMARIES, outputRate, picturesStay } from './edit.js';
import { CUT, FfmpegError, NO_MEMORY } from './ffmpeg.js';
import { STALL_TICK_MS, StallWatch } from './stall.js';
import { breathe } from './transcode.js';

// What browsers play and MP4 holds, with the pixel formats that decoders of browsers take.
const PICTURES = { h264: /^yuvj?420p$/, hevc: /^yuvj?420p(10le)?$/, vp9: /^yuvj?420p(10le)?$/, av1: /^(|gray|yuvj?420p|yuv420p10le)$/ };
const SOUNDS = ['aac', 'mp3', 'opus'];

const WHY = { [CUT.HIDDEN]: 'hidden', [CUT.LATE]: 'late-picture', [CUT.TIMES]: 'times' };
const no = (because, more) => ({ possible: false, because, ...more });

/** Normalizes single-file `{ blob, info, config }` or joined `{ files }` into an array of source entries. */
function sourcesOf(given) {
  if (Array.isArray(given?.files)) return given.files;
  return [{ number: undefined, blob: given.blob, info: given.info, config: given.config }];
}

/** The distinct sources referenced by `edit.parts`, in order of first appearance, plus `byFile` and `inputOf` maps. */
function usedSources(given, edit) {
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

/**
 * Runs a tiny I420 round-trip (up to 256×256, clamped to the stream's dimensions) (`VideoEncoder -> VideoDecoder ->
 * VideoEncoder`) and checks whether the browser preserves the source stream's `video_full_range_flag` in SPS VUI. Catches both encoder-side range
 * shifts and decoder-side range shifts (e.g. Safari's `VideoDecoder` turning limited-range H.264 into full-range
 * NV12 so the re-encoded bridge shifts colours against copied limited-range GOPs). Definitive range outcomes are
 * cached per engine and config; transient codec errors are not cached.
 */
async function probeBridgeFullRange(ff, encoderCfg, sourceFullRange, signal) {
  if (
    typeof VideoEncoder === 'undefined' ||
    typeof VideoDecoder === 'undefined' ||
    typeof VideoFrame === 'undefined' ||
    typeof EncodedVideoChunk === 'undefined'
  ) return false;
  const cache = (ff._bridgeRangeCache ??= new Map());
  // Clamp probe size to the stream's dimensions (min 64, max 256) so small Level 1.0 streams
  // (e.g. 64×64 with MaxFS = 99 macroblocks) do not exceed their H.264 level during the probe.
  const w = Math.max(64, Math.min(256, (encoderCfg.width ?? 256) & ~1));
  const h = Math.max(64, Math.min(256, (encoderCfg.height ?? 256) & ~1));
  const key = `${encoderCfg.codec}|${encoderCfg.hardwareAcceleration ?? ''}|${encoderCfg.latencyMode ?? ''}|${w}x${h}|${sourceFullRange ? 1 : 0}`;
  if (cache.has(key)) return cache.get(key);
  const yuv = new Uint8Array((w * h * 3) >> 1).fill(128);
  const cfg = {
    ...encoderCfg,
    width: w,
    height: h,
    bitrate: Math.min(encoderCfg.bitrate ?? 500_000, 500_000),
    framerate: 30,
    avc: { format: 'annexb' },
  };
  let onAbort;
  const aborted = new Promise((_, reject) => {
    onAbort = () => reject(signal.reason);
    if (signal?.aborted) return reject(signal.reason);
    signal?.addEventListener('abort', onAbort, { once: true });
  });
  aborted.catch(() => {});
  const encodeOne = async (vf) => {
    let keyBytes = null;
    let failed = false;
    const watch = new StallWatch();
    let stallTimer = null;
    let onStall;
    const stalled = new Promise((_, reject) => { onStall = reject; });
    stalled.catch(() => {});
    const enc = new VideoEncoder({
      output: (chunk) => {
        if (keyBytes === null && chunk.type === 'key') {
          keyBytes = new Uint8Array(chunk.byteLength);
          chunk.copyTo(keyBytes);
        }
        watch.out(enc.encodeQueueSize, performance.now());
      },
      error: () => { failed = true; },
    });
    try {
      enc.configure(cfg);
      enc.encode(vf, { keyFrame: true });
      watch.fed(enc.encodeQueueSize, performance.now());
      watch.flushing(enc.encodeQueueSize, performance.now());
      stallTimer = setInterval(() => {
        if (watch.tick(enc.encodeQueueSize, performance.now())) {
          clearInterval(stallTimer);
          stallTimer = null;
          rememberBrokenEncoder(encoderCfg);
          onStall(Object.assign(new Error('bridge probe encoder stalled'), { stalled: true }));
        }
      }, STALL_TICK_MS);
      await Promise.race([enc.flush(), aborted, stalled]);
      return !failed ? keyBytes : null;
    } finally {
      if (stallTimer !== null) clearInterval(stallTimer);
      if (enc.state !== 'closed') enc.close();
    }
  };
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
      colorSpace: { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: Boolean(sourceFullRange) },
    });
    const seedBytes = await encodeOne(frame);
    frame.close();
    frame = null;
    signal?.throwIfAborted();
    if (seedBytes === null) return false;
    if (!bridgeRangeMatches(h264SpsInfo(seedBytes), sourceFullRange)) {
      cache.set(key, false);
      return false;
    }
    dec = new VideoDecoder({
      output: (vf) => {
        if (decoded === null) decoded = vf;
        else vf.close();
      },
      error: () => { decFailed = true; },
    });
    dec.configure({
      codec: encoderCfg.codec,
      codedWidth: w,
      codedHeight: h,
      hardwareAcceleration: 'no-preference',
      colorSpace: { matrix: 'bt709', primaries: 'bt709', transfer: 'bt709', fullRange: Boolean(sourceFullRange) },
    });
    dec.decode(new EncodedVideoChunk({ type: 'key', timestamp: 0, duration: 33_333, data: seedBytes }));
    await Promise.race([dec.flush(), aborted]);
    signal?.throwIfAborted();
    if (decFailed || decoded === null) return false;
    const roundTripBytes = await encodeOne(decoded);
    signal?.throwIfAborted();
    if (roundTripBytes === null) return false;
    const ok = bridgeRangeMatches(h264SpsInfo(roundTripBytes), sourceFullRange);
    cache.set(key, ok);
    return ok;
  } catch (err) {
    if (signal?.aborted) throw signal.reason;
    if (err?.stalled) throw err;
    return false;
  } finally {
    signal?.removeEventListener('abort', onAbort);
    frame?.close();
    decoded?.close();
    if (dec !== null && dec.state !== 'closed') dec.close();
  }
}

const sameSar = (a, b) => (a.sarNum || 1) * (b.sarDen || 1) === (b.sarNum || 1) * (a.sarDen || 1);

/** Whether the sound can go into the file as it is too: unchanged volume, speed 1, no fades, compatible codec. */
export function soundStays(infoOrFile, edit) {
  if (edit.volume !== 1 || edit.fadeInUs > 0 || edit.fadeOutUs > 0) return false;
  if (!edit.parts.every((part) => part.volume === 1 && part.speed === 1 && part.fadeInUs === 0 && part.fadeOutUs === 0)) return false;
  if (!Array.isArray(infoOrFile?.files)) {
    const info = infoOrFile?.info ?? infoOrFile;
    if (info.audio === null) return false;
    const codec = info.streams[info.audio].codec;
    return isWholeFile(infoOrFile, edit) ? SOUNDS.includes(codec) : codec === 'aac';
  }
  const ref = usedSources(infoOrFile, edit);
  if (!ref || ref.used.length === 0) return false;
  const first = ref.used[0].info;
  if (first.audio === null) return false;
  const a0 = first.streams[first.audio];
  if (ref.used.length === 1) return isWholeFile(infoOrFile, edit) ? SOUNDS.includes(a0.codec) : a0.codec === 'aac';
  // Joining multiple files losslessly uses AAC-LC smart-cut and requires matching sample rate & channels.
  if (a0.codec !== 'aac') return false;
  return ref.used.every(({ info }) => {
    if (info.audio === null) return false;
    const a = info.streams[info.audio];
    return a.codec === 'aac' && a.sampleRate === a0.sampleRate && a.channels === a0.channels;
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
 * `{ possible: true, sound, bytes?, smart?, runs?, inputs?, smartDecoders?, smartEncoder? }`, or the first reason why the
 * pictures of this edit have to be encoded anew (`sound`: `'copy' | 'encode' | 'none'`). Accepts either a single file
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

  // Multi-file copy requires compatible H.264 streams (same stored dimensions, rotation, SAR, color, and framing)
  // so every copied keyframe can carry its own file's inline SPS/PPS inside one MP4 video track.
  if (multi) {
    const f0 = h264Framing(used[0].config?.description);
    if (s0.codec !== 'h264' || s0.fullRange || f0 === null) return noCopy('changed');
    const t0 = used[0].config?.transfer ?? 2;
    for (let i = 1; i < used.length; i++) {
      const s = used[i].info.streams[used[i].info.video];
      const f = h264Framing(used[i].config?.description);
      const t = used[i].config?.transfer ?? 2;
      if (s.codec !== 'h264' || s.fullRange || f !== f0) return noCopy('changed');
      if (s.width !== s0.width || s.height !== s0.height || s.rotation !== s0.rotation || !sameSar(s, s0)) return noCopy('changed');
      if (s.matrix !== s0.matrix || s.primaries !== s0.primaries || t !== t0) return noCopy('changed');
    }
  }

  const readers = new Map();
  try {
    for (const src of used) {
      readers.set(joined ? src.number : undefined, ff.openReader(src.blob, { video: false, audio: false }));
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
    let encodedUs = 0;
    if (firstCutNo !== null || multi) {
      // Non-keyframe cuts or multi-file H.264 joins: copy interior GOPs verbatim with per-file inline SPS/PPS,
      // and bridge only non-keyframe cut boundaries via WebCodecs.
      // Interlaced H.264 (frame_mbs_only_flag == 0) cannot safely mix with progressive WebCodecs bridges (AVFoundation -11821).
      const framing0 = h264Framing(used[0].config?.description);
      if (s0.codec !== 'h264' || s0.hdr || s0.fullRange || framing0 === null ||
          used.some((src) => h264SpsInterlaced(src.config?.description))) {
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
        const copyStartUs = start.answer === CUT.OK
          ? piece.startUs
          : (start.nearest[1] !== null && start.nearest[1] > piece.startUs && start.nearest[1] < piece.endUs ? start.nearest[1] : null);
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
        if (prefer.decode === 'ffmpeg' || prefer.encode === 'ffmpeg') return noCopy('cut', { at: firstCutNo });
        const keys = [...bridgedKeys];
        const maxBitRate = Math.max(...used.map((src) => {
          const st = src.info.streams[src.info.video];
          return st.bitRate > 0 ? st.bitRate : (src.blob.size * 8e6) / src.info.durationUs;
        }));
        const [decList, enc] = await Promise.all([
          Promise.all(keys.map((key) => {
            const src = byFile.get(key);
            return decoderFor(src.info.streams[src.info.video], src.config);
          })),
          bridgeEncoderFor(s0, used[0].config, {
            fps: rate0.fpsNum / rate0.fpsDen,
            bitRate: maxBitRate,
            configs: used.map((src) => src.config),
          }),
        ]);
        if (decList.some((d) => !d) || !enc) return noCopy('cut', { at: firstCutNo });
        let picked = null;
        for (let cand = enc; cand !== null; ) {
          try {
            if (await probeBridgeFullRange(ff, cand, Boolean(s0.fullRange), signal)) {
              picked = cand;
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
        if (!picked) {
          return noCopy('cut', firstCutNo !== null ? { at: firstCutNo } : undefined);
        }
        if (picked !== enc) rememberGoodEncoder(enc, picked);
        smartDecoders = new Map(keys.map((k, idx) => [k, decList[idx]]));
        smartEncoder = picked;
      }
      smartRuns = runs;
    }

    // Exact byte estimate from the container index (MP4/MOV) when available.
    let bytes = null;
    const keepSound = sound && sounds.length === 0 && soundStays(given, edit);
    const copySound = !hasOutSound ? 'none' : keepSound ? 'copy' : 'encode';
    if (smartRuns === null && !multi && isWholeFile(given, edit) && copySound !== 'encode') {
      bytes = used[0].blob.size;
    } else {
      let videoBytes = 0;
      let audioBytes = 0;
      let indexed = true;
      for (const piece of pieces) {
        const key = joined ? piece.file : undefined;
        const src = byFile.get(key);
        const reader = readers.get(key);
        const vb = reader.bytes(src.info.video, piece.startUs, piece.endUs);
        if (vb === null) { indexed = false; break; }
        videoBytes += vb;
        if (src.info.audio !== null && copySound === 'copy') {
          const ab = reader.bytes(src.info.audio, piece.startUs, piece.endUs);
          if (ab === null) { indexed = false; break; }
          audioBytes += ab;
        }
      }
      if (indexed) {
        if (copySound === 'encode') {
          audioBytes = Math.round((AUDIO_BIT_RATE * lengthUs(edit)) / 8e6);
        }
        bytes = videoBytes + audioBytes + 1536;
      }
    }
    const out = bytes === null ? { possible: true, sound: copySound, encodedUs, inputs: used } : { possible: true, sound: copySound, bytes, encodedUs, inputs: used };
    if (smartRuns !== null) {
      Object.assign(out, { smart: true, runs: smartRuns, smartDecoders, smartEncoder });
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
