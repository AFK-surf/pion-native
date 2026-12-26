// Partial re-encode ("only-touched"): re-encodes only modified spans (overlays, PiP, transitions, zooms, covers, fades,
// per-part colour/zoom/tilt/fit/speed) and copies all untouched GOPs verbatim with identical colour tags.

import { bridgeEncoderFor, bridgeRangeMatches, browserError, colorSpaceOf, decoderFor, nextEncoder, normalizeBridgeChunk, rememberBrokenEncoder, rememberGoodEncoder, videoSpsInfo, videoSpsInterlaced } from './codecs.js';
import { coveredSpans, ENCODED_AUDIO_HEADROOM, estimateEncodedSpanBytes, isHevcBridgeWorthwhile, PICTURES, planSoundCopy, probeBridgeFullRange, probeHevcBridgeSpeedRatio, sameSar, smartFraming, soundStays, sourcesOf, UNINDEXED_COPY_HEADROOM, usedSources, WHY } from './copy.js';
import { heldBy } from './cover.js';
import { AUDIO_BIT_RATE, audioFilters, coversOf, editedSize, entersOf, frameStartUs, framesUntil, isSeen, jobParts, jobViews, lengthUs, OTHER_PRIMARIES, outputRate, oversOf, partPicturesStay, videoBitRate, videoFilters } from './edit.js';
import { COPY, CUT, CUT_SHORT, FfmpegError, FRAME_COUNT, NO_MEMORY, STEP } from './ffmpeg.js';
import { mixFor, openDenoisedSound } from './mix.js';
import { Sides } from './side.js';
import { STALL_QUEUE, STALL_TICK_MS, StallWatch } from './stall.js';
import { abortOf, breathe, inputsOf, layOver, openAudioPipe, openExport, packed, pumpOf, runExport } from './transcode.js';
import { mayBreakOff } from './whole.js';

const MAX_DIRTY_SHARE = 0.6;
const MIN_INTERIOR_CLEAN_US = 200_000;
const INTERLEAVE_STEP_US = 1_000_000;
const PATCHABLE_REASONS = new Set(['overlays', 'transition', 'over', 'changed']);

const partLengthUs = ({ startUs, endUs, speed }) => Math.round(((endUs - startUs) * 1e6) / Math.round(speed * 1e6));
const framesIn = ({ fpsNum, fpsDen }, us) => Math.round((Math.round(us) * fpsNum) / (1e6 * fpsDen));

const untilOf = (size, end, totalUs) => (end >= framesUntil(size, totalUs) ? totalUs : Math.min(totalUs, frameStartUs(size, end)));

function pushFadeIntervals(out, size, { fadeInUs, fadeOutUs }, fromUs, untilUs, totalUs) {
  const span = Math.max(0, untilUs - fromUs);
  if (fadeInUs > 0) {
    const first = framesUntil(size, fromUs);
    const n = framesIn(size, Math.min(fadeInUs, span));
    if (n > 0) out.push({ fromUs: Math.max(0, frameStartUs(size, first)), untilUs: untilOf(size, first + n, totalUs) });
  }
  if (fadeOutUs > 0) {
    const end = framesUntil(size, untilUs);
    const n = framesIn(size, Math.min(fadeOutUs, span));
    if (n > 0) out.push({ fromUs: Math.max(0, frameStartUs(size, end - n)), untilUs: untilOf(size, end, totalUs) });
  }
}

/**
 * Sorted, merged output-timeline intervals `[{ fromUs, untilUs }]` whose video pictures are modified by
 * `edit` or `overlays` (overlays, PiP, transitions, zooms, covers, global/part fades, per-part colour/zoom/tilt/fit/speed).
 * `coveredOf(part)`: which pictures of its file are covered, by the time there, `[{ fromUs, untilUs }]`; without it, all or none.
 */
export function dirtyIntervalsOf(edit, size, overlays, streamOf, coveredOf = (part) => (coversOf(edit, part).length > 0 ? [{ fromUs: 0, untilUs: Infinity }] : [])) {
  const totalUs = lengthUs(edit);
  if (totalUs <= 0) return [];
  const raw = [];
  const frameUs = Math.round((1e6 * size.fpsDen) / size.fpsNum);

  const lastFrame = framesUntil(size, totalUs);
  for (const ov of overlays ?? []) {
    if (!isSeen(ov, edit, size)) continue;
    const rawFrom = Math.max(0, ov.fromUs ?? 0);
    const rawUntil = Math.min(totalUs, ov.untilUs ?? totalUs);
    if (rawUntil <= rawFrom) continue;
    let first = Math.max(0, framesUntil(size, rawFrom));
    while (first > 0 && frameStartUs(size, first - 1) >= rawFrom) first--;
    while (first < lastFrame && frameStartUs(size, first) < rawFrom) first++;
    let end = Math.min(lastFrame, Math.max(first, framesUntil(size, rawUntil)));
    while (end > first && frameStartUs(size, end - 1) >= rawUntil) end--;
    while (end < lastFrame && frameStartUs(size, end) < rawUntil) end++;
    if (end <= first) continue;
    const fromUs = Math.max(0, frameStartUs(size, first));
    const untilUs = untilOf(size, end, totalUs);
    if (untilUs > fromUs) raw.push({ fromUs, untilUs });
  }

  for (const { first, end } of [...oversOf(edit, size), ...entersOf(edit, size), ...jobViews(edit, size)]) {
    const fromUs = Math.max(0, frameStartUs(size, first));
    const untilUs = untilOf(size, end, totalUs);
    if (untilUs > fromUs) raw.push({ fromUs, untilUs });
  }

  pushFadeIntervals(raw, size, edit, 0, totalUs, totalUs);

  let atUs = 0;
  for (const part of edit.parts) {
    const pFromUs = atUs;
    const pUntilUs = (atUs += partLengthUs(part));
    if (!partPicturesStay(streamOf(part), edit, part)) {
      if (pUntilUs > pFromUs) raw.push({ fromUs: pFromUs, untilUs: pUntilUs });
    } else {
      pushFadeIntervals(raw, size, part, pFromUs, pUntilUs, totalUs);
      for (const { fromUs, untilUs } of coveredOf(part)) {
        const [from, until] = [Math.max(fromUs, part.startUs), Math.min(untilUs, part.endUs)];
        if (until > from) raw.push({ fromUs: pFromUs + from - part.startUs, untilUs: pFromUs + until - part.startUs });
      }
    }
  }

  if (raw.length === 0) return [];
  raw.sort((a, b) => a.fromUs - b.fromUs || a.untilUs - b.untilUs);
  const merged = [{ ...raw[0] }];
  for (let i = 1; i < raw.length; i++) {
    const cur = raw[i];
    const prev = merged.at(-1);
    if (cur.fromUs <= prev.untilUs + frameUs) {
      if (cur.untilUs > prev.untilUs) prev.untilUs = cur.untilUs;
    } else {
      merged.push({ ...cur });
    }
  }
  return merged;
}

/** Subtracts sorted disjoint `dirty` intervals from `[startUs, endUs)`. */
function subtractDirty(startUs, endUs, dirty) {
  const clean = [];
  let cursor = startUs;
  for (const d of dirty) {
    if (d.untilUs <= cursor) continue;
    if (d.fromUs >= endUs) break;
    if (d.fromUs > cursor) clean.push([cursor, Math.min(endUs, d.fromUs)]);
    cursor = Math.max(cursor, d.untilUs);
    if (cursor >= endUs) break;
  }
  if (cursor < endUs) clean.push([cursor, endUs]);
  return clean;
}

/** Groups `edit.parts` into C-level runs matching `goes_on(j, i)` in `pion_ffmpeg_web.c`. */
function runsOf(edit, joined, inputOf) {
  const runs = [];
  let outAt = 0;
  for (let i = 0; i < edit.parts.length; i++) {
    const part = edit.parts[i];
    const len = partLengthUs(part);
    const outStartUs = outAt;
    const outEndUs = (outAt += len);
    const key = joined ? part.file : undefined;
    const input = inputOf.get(key);
    const prev = runs.at(-1);
    if (prev && prev.input === input && prev.endUs === part.startUs && prev.speed === part.speed) {
      prev.endUs = part.endUs;
      prev.outEndUs = outEndUs;
      prev.last = i;
    } else {
      runs.push({
        ...(joined ? { file: part.file } : {}),
        input,
        first: i,
        last: i,
        startUs: part.startUs,
        endUs: part.endUs,
        speed: part.speed,
        outStartUs,
        outEndUs,
      });
    }
  }
  return runs;
}

/**
 * Plans a partial-re-encode ("only-touched") copy export when `planCopy` declined due to overlays, PiP,
 * transitions, zooms, fades, or per-part filters. Returns `{ possible: true, patch: true, ... }` or a refusal
 * `{ possible: false, because, sound }`.
 */
export async function planPatch(ff, given, baseRefusal = null) {
  if (ff === null) return baseRefusal ?? { possible: false, because: 'changed', sound: 'none' };
  const { prefer = {}, edit, size, sound = true, sounds = [], overlays = [], signal } = given;
  const ref = usedSources(given, edit);
  const hasOwnSound = Boolean(sound && ref?.used.some((src) => src.info.audio !== null));
  const hasOutSound = sounds.length > 0 || hasOwnSound;
  const no = (because) => baseRefusal ?? { possible: false, because, sound: hasOutSound ? 'encode' : 'none' };
  if (baseRefusal && !PATCHABLE_REASONS.has(baseRefusal.because)) return baseRefusal;
  if (!ref || ref.used.length === 0) return no('changed');
  if (prefer.encode === 'ffmpeg') return baseRefusal ?? no('changed');
  if (edit.rotate !== 0 || edit.flip) return no('changed');

  const { joined, used, byFile, inputOf } = ref;
  const multi = used.length > 1;
  const streamOf = (part) => {
    const info = byFile.get(joined ? part.file : undefined)?.info;
    return info && info.video !== null ? info.streams[info.video] : null;
  };

  for (const src of used) {
    const stream = src.info.video === null ? null : src.info.streams[src.info.video];
    if (stream === null) return no('codec');
    if (stream.hdr) return no('hdr');
    if (stream.rotation !== 0 || stream.mirrored) return no('rotated'); // (what is laid on would be turned with it)
    if ((stream.codec !== 'h264' && stream.codec !== 'hevc') || stream.pixelFormat !== 'yuv420p') return no('codec');
    if (stream.fullRange) return no('changed');
    if (colorSpaceOf(stream) === undefined) return no('changed');
    if (smartFraming(stream.codec, src.config?.description) === null || videoSpsInterlaced(stream.codec, src.config?.description)) {
      return no('codec');
    }
    const own = editedSize(stream, edit);
    const bitRate = stream.bitRate > 0 ? stream.bitRate : (src.blob.size * 8e6) / src.info.durationUs;
    if (size.width < own.width || size.height < own.height || size.bitRate < bitRate) return no('changed');
    if ((joined || edit.canvas !== null) && (OTHER_PRIMARIES.includes(stream.primaries) || (stream.matrix !== 1 && stream.matrix !== 2))) {
      return no('changed');
    }
  }

  const s0 = used[0].info.streams[used[0].info.video];
  const rate0 = outputRate(s0);
  if (edit.canvas !== null) {
    if (edit.canvas.width !== s0.width || edit.canvas.height !== s0.height) return no('changed');
    if (Math.abs(edit.canvas.fps - rate0.fpsNum / rate0.fpsDen) > 0.01) return no('changed');
  }
  if (multi) {
    const f0 = smartFraming(s0.codec, used[0].config?.description);
    const t0 = used[0].config?.transfer ?? 2;
    for (let i = 1; i < used.length; i++) {
      const s = used[i].info.streams[used[i].info.video];
      const f = smartFraming(s.codec, used[i].config?.description);
      const t = used[i].config?.transfer ?? 2;
      if (s.codec !== s0.codec || f !== f0) return no('changed');
      if (s.width !== s0.width || s.height !== s0.height || !sameSar(s, s0)) return no('changed');
      if (s.matrix !== s0.matrix || s.primaries !== s0.primaries || t !== t0) return no('changed');
    }
  }

  const totalOutUs = lengthUs(edit);
  if (totalOutUs <= 0) return baseRefusal ?? no('changed');
  // At least what covers hold for is covered; the pictures at both ends of that are known once the files are open.
  let dirty = dirtyIntervalsOf(edit, size, overlays, streamOf, (part) => heldBy(coversOf(edit, part)).map(({ startUs, endUs }) => ({ fromUs: startUs, untilUs: endUs })));
  if (dirty.length === 0 && edit.covers === null) return baseRefusal ?? no('changed');
  const rawDirtyUs = dirty.reduce((sum, d) => sum + (d.untilUs - d.fromUs), 0);
  if (rawDirtyUs > totalOutUs * MAX_DIRTY_SHARE) return baseRefusal ?? no('too-much');

  const readers = new Map();
  try {
    for (const src of used) {
      readers.set(joined ? src.number : undefined, ff.openReader(src.blob, { video: false, audio: false }));
    }
    if (edit.covers !== null) {
      const spans = await coveredSpans(readers, ref, edit, signal);
      dirty = dirtyIntervalsOf(edit, size, overlays, streamOf, ({ file }) => spans.get(joined ? file : undefined));
      if (dirty.length === 0) return baseRefusal ?? no('changed');
    }
    const runs = runsOf(edit, joined, inputOf);
    const cleanWindows = [];
    let told = performance.now();

    for (let rIdx = 0; rIdx < runs.length; rIdx++) {
      const run = runs[rIdx];
      run.windows = [];
      if (run.speed !== 1) continue;
      const key = joined ? run.file : undefined;
      const src = byFile.get(key);
      const reader = readers.get(key);
      const videoIdx = src.info.video;
      const candidates = subtractDirty(run.outStartUs, run.outEndUs, dirty);
      for (const [cOutStart, cOutEnd] of candidates) {
        const inStart = run.startUs + (cOutStart - run.outStartUs);
        const inEnd = run.startUs + (cOutEnd - run.outStartUs);
        const isOutputStart = rIdx === 0 && !multi && cOutStart === 0;
        const startCut = reader.cut(videoIdx, inStart, isOutputStart ? 1 : 2);
        if (WHY[startCut.answer]) return no(WHY[startCut.answer]);
        let copyStart = startCut.answer === CUT.OK
          ? inStart
          : (startCut.nearest[1] !== null && startCut.nearest[1] > inStart && startCut.nearest[1] < inEnd ? startCut.nearest[1] : null);
        // When piece 0 starts after a dirty head, copied start is no longer output start and cannot use HEVC CRA.
        if (copyStart !== null && isOutputStart && copyStart > inStart && s0.codec === 'hevc') {
          const cleanCut = reader.cut(videoIdx, inStart, 2);
          if (WHY[cleanCut.answer] && cleanCut.answer !== CUT.HIDDEN) return no(WHY[cleanCut.answer]);
          copyStart = cleanCut.answer === CUT.OK
            ? inStart
            : (cleanCut.nearest[1] !== null && cleanCut.nearest[1] > inStart && cleanCut.nearest[1] < inEnd ? cleanCut.nearest[1] : null);
        }
        const endCut = copyStart === null ? null : reader.cut(videoIdx, inEnd, 0);
        if (endCut !== null && WHY[endCut.answer]) return no(WHY[endCut.answer]);
        const copyEnd = copyStart === null
          ? null
          : endCut.answer === CUT.OK
            ? inEnd
            : (endCut.nearest[0] !== null && endCut.nearest[0] > copyStart && endCut.nearest[0] < inEnd ? endCut.nearest[0] : null);
        if (copyStart !== null && copyEnd !== null && copyEnd > copyStart) {
          const isEdge = copyStart === run.startUs || copyEnd === run.endUs;
          if (isEdge || copyEnd - copyStart >= MIN_INTERIOR_CLEAN_US) {
            const win = {
              cleanIdx: cleanWindows.length,
              runIdx: rIdx,
              inStart: copyStart,
              inEnd: copyEnd,
              outStartUs: run.outStartUs + (copyStart - run.startUs),
              outEndUs: run.outStartUs + (copyEnd - run.startUs),
            };
            run.windows.push(win);
            cleanWindows.push(win);
          }
        }
        if (performance.now() - told > 100) {
          await breathe();
          signal?.throwIfAborted();
          told = performance.now();
        }
      }
    }

    const copiedUs = cleanWindows.reduce((sum, w) => sum + (w.outEndUs - w.outStartUs), 0);
    const encodedUs = Math.max(0, totalOutUs - copiedUs);
    if (copiedUs <= 0) return baseRefusal ?? no('too-much');
    if (encodedUs > totalOutUs * MAX_DIRTY_SHARE) return baseRefusal ?? no('too-much');

    // Build contiguous dirty spans on the output timeline between clean windows.
    const dirtySpans = [];
    let cursorUs = 0;
    for (let k = 0; k < cleanWindows.length; k++) {
      const w = cleanWindows[k];
      if (w.outStartUs > cursorUs) {
        dirtySpans.push({ outStartUs: cursorUs, outEndUs: w.outStartUs, beforeCleanIdx: k });
      }
      cursorUs = w.outEndUs;
    }
    if (cursorUs < totalOutUs) {
      dirtySpans.push({ outStartUs: cursorUs, outEndUs: totalOutUs, beforeCleanIdx: cleanWindows.length });
    }
    if (dirtySpans.length === 0) return baseRefusal ?? no('changed');

    const sourceBitRate = Math.max(...used.map((src) => {
      const st = src.info.streams[src.info.video];
      return st.bitRate > 0 ? st.bitRate : (src.blob.size * 8e6) / src.info.durationUs;
    }));
    const fullBitRate = videoBitRate(size, true);
    // Cap the partial re-encode bitrate floor so low-bitrate clips (e.g. screen recordings) neither inflate
    // the encoder target nor over-report plan.copy.bytes far above the actual output size.
    const patchFloor = Math.min(fullBitRate, Math.round(sourceBitRate * 2 + fullBitRate / 4));
    const enc = await bridgeEncoderFor(s0, used[0].config, {
      fps: rate0.fpsNum / rate0.fpsDen,
      bitRate: sourceBitRate,
      minBitRate: patchFloor,
      configs: used.map((src) => src.config),
    });
    if (!enc) return no('codec');
    const dec0 = prefer.decode === 'ffmpeg' ? null : await decoderFor(s0, used[0].config);
    let picked = null;
    let bridgeDecode = false;
    for (let cand = enc; cand !== null; ) {
      try {
        const mode = await probeBridgeFullRange(ff, s0.codec, cand, s0, dec0, prefer.decode, signal);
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
    if (!picked || !bridgeDecode) return no('codec');
    if (bridgeDecode === 'ffmpeg' && used.some((src) => src.info.streams[src.info.video].onlyBrowser)) {
      return no('codec');
    }
    if (s0.codec === 'hevc') {
      const { ratio: speedRatio, startupUs } = await probeHevcBridgeSpeedRatio(ff, picked, s0, signal);
      if (!isHevcBridgeWorthwhile({ encodedUs, totalOutUs, bridgeCount: dirtySpans.length, speedRatio, bridgeDecode, startupUs })) {
        return no('slow-encoder');
      }
    }
    if (picked !== enc) rememberGoodEncoder(enc, picked);

    const keepSound = sound && sounds.length === 0 && soundStays(given, edit) && planSoundCopy(ff, runs, used, readers, joined, false);
    const copySound = !hasOutSound ? 'none' : keepSound ? 'copy' : 'encode';
    let bytes = null;
    let videoBytes = 0;
    let audioBytes = 0;
    let indexed = true;
    for (const w of cleanWindows) {
      const run = runs[w.runIdx];
      const key = joined ? run.file : undefined;
      const src = byFile.get(key);
      const vb = readers.get(key).bytes(src.info.video, w.inStart, w.inEnd);
      if (vb === null || vb < 0) { indexed = false; break; }
      videoBytes += vb;
    }
    const encBitRate = picked.bitrate ?? Math.max(Math.round(sourceBitRate * 1.25), patchFloor);
    let encVideoBytes = 0;
    for (const span of dirtySpans) {
      const spanUs = span.outEndUs - span.outStartUs;
      let spanKf = null;
      let spanSrcBytes = 0;
      let spanSrcOk = true;
      for (const run of runs) {
        const oStart = Math.max(span.outStartUs, run.outStartUs);
        const oEnd = Math.min(span.outEndUs, run.outEndUs);
        if (oEnd <= oStart) continue;
        const key = joined ? run.file : undefined;
        const src = byFile.get(key);
        const reader = readers.get(key);
        const inStart = run.startUs + Math.round((oStart - run.outStartUs) * run.speed);
        const inEnd = Math.min(run.endUs, run.startUs + Math.round((oEnd - run.outStartUs) * run.speed));
        const kf = typeof reader.keyframeBytes === 'function' ? reader.keyframeBytes(src.info.video, inStart) : null;
        if (kf !== null && kf > 0) spanKf = spanKf === null ? kf : Math.max(spanKf, kf);
        if (spanSrcOk && inEnd > inStart) {
          const sb = reader.bytes(src.info.video, inStart, inEnd);
          if (sb === null || sb < 0) spanSrcOk = false;
          else spanSrcBytes += Math.round(sb / Math.max(1, run.speed));
        }
      }
      encVideoBytes += estimateEncodedSpanBytes({
        spanUs,
        encBitRate,
        keyBytes: spanKf,
        srcSpanBytes: spanSrcOk && spanSrcBytes > 0 ? spanSrcBytes : null,
      });
    }
    if (indexed) {
      videoBytes += encVideoBytes;
      if (copySound === 'copy') {
        for (const run of runs) {
          const key = joined ? run.file : undefined;
          const src = byFile.get(key);
          if (src.info.audio !== null) {
            const ab = readers.get(key).bytes(src.info.audio, run.startUs, run.endUs);
            if (ab === null || ab < 0) { indexed = false; break; }
            audioBytes += ab;
          }
        }
      } else if (copySound === 'encode') {
        audioBytes = Math.round((AUDIO_BIT_RATE * ENCODED_AUDIO_HEADROOM * totalOutUs) / 8e6);
      }
      if (indexed) bytes = videoBytes + audioBytes + 1536;
    }
    if (!indexed) {
      let estCopiedVideo = 0;
      let estCopiedAudio = 0;
      for (const w of cleanWindows) {
        const run = runs[w.runIdx];
        const key = joined ? run.file : undefined;
        const src = byFile.get(key);
        const vst = src.info.streams[src.info.video];
        const vRate = vst.bitRate > 0 ? vst.bitRate : (src.blob.size * 8e6) / src.info.durationUs;
        estCopiedVideo += Math.round((vRate * UNINDEXED_COPY_HEADROOM * (w.inEnd - w.inStart)) / 8e6);
      }
      if (copySound === 'copy') {
        for (const run of runs) {
          const key = joined ? run.file : undefined;
          const src = byFile.get(key);
          if (src.info.audio !== null) {
            const vst = src.info.streams[src.info.video];
            const ast = src.info.streams[src.info.audio];
            const aRate = ast.bitRate > 0 ? ast.bitRate : (vst.bitRate > 0 ? AUDIO_BIT_RATE : 0);
            estCopiedAudio += Math.round((aRate * (run.endUs - run.startUs)) / 8e6);
          }
        }
      } else if (copySound === 'encode') {
        estCopiedAudio = Math.round((AUDIO_BIT_RATE * ENCODED_AUDIO_HEADROOM * totalOutUs) / 8e6);
      }
      bytes = estCopiedVideo + encVideoBytes + estCopiedAudio + 1536;
    }

    const srcCs = colorSpaceOf(s0);
    return {
      possible: true,
      patch: true,
      smart: true,
      sound: copySound,
      ...(bytes !== null ? { bytes } : {}),
      encodedUs,
      inputs: used,
      runs,
      cleanWindows,
      dirtySpans,
      smartEncoder: picked,
      smartBridgeDecode: bridgeDecode,
      patchColorSpace: srcCs,
    };
  } catch (error) {
    if (error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY) return no('times');
    throw error;
  } finally {
    for (const reader of readers.values()) reader.close();
  }
}

/** Slices `jobParts` to `[spanStartUs, spanEndUs)` on the output timeline, adding a tiny pad so the last frame is never lost to rounding. */
function sliceSpanParts(inputs, ofPart, edit, size, spanStartUs, spanEndUs) {
  const all = jobParts((part) => inputs[ofPart(part)].stream, edit, size, { fromUs: spanStartUs, input: ofPart });
  const padUs = Math.round((0.5 * 1e6 * size.fpsDen) / size.fpsNum);
  let remaining = Math.max(1, spanEndUs - spanStartUs + padUs);
  const out = [];
  for (const p of all) {
    if (remaining <= 0) break;
    const len = partLengthUs(p);
    if (len <= remaining) {
      out.push(p);
      remaining -= len;
    } else {
      const endUs = Math.min(p.endUs, Math.max(p.startUs + 1, Math.round(p.startUs + remaining * p.speed)));
      out.push({ ...p, endUs, ...(p.untilUs !== undefined ? { untilUs: Math.min(p.untilUs, endUs) } : {}) });
      remaining = 0;
    }
  }
  return out;
}

/**
 * Renders and encodes one contiguous dirty span `[span.outStartUs, span.outEndUs)` via FFmpeg filters + Sides +
 * overlays + WebCodecs, streaming each encoded packet directly to `onPacket` with bounded queue backpressure so
 * worker memory stays constant regardless of dirty-span length.
 */
async function encodeDirtySpan(ff, { allSources, edit, size, overlays, span, codec, encoderCfg, colorSpace, sourceFullRange = false, bridgeDecode, prefer, signal, onPacket, onSpanProgress }) {
  const firstFrame = framesUntil(size, span.outStartUs);
  const expectedCount = framesUntil(size, span.outEndUs - span.outStartUs);
  const endFrame = firstFrame + expectedCount;
  if (expectedCount <= 0) return 0;

  let job = null;
  let pump = null;
  let sides = null;
  let enc = null;
  let stallTimer = null;
  const { aborted, letGo } = abortOf(signal);
  try {
    const spanPrefer = { ...prefer, decode: bridgeDecode === 'ffmpeg' ? 'ffmpeg' : prefer?.decode };
    const how = await inputsOf(allSources, edit, spanPrefer);
    const { inputs, ofPart, joined, stream } = how;
    const parts = sliceSpanParts(inputs, ofPart, edit, size, span.outStartUs, span.outEndUs);
    if (parts.length === 0) {
      throw Object.assign(browserError('encode', new Error('patch span produced no parts')), { copying: true, videoCopyFailed: true });
    }

    const fps = size.fpsNum / size.fpsDen;
    const encodeMode = colorSpace.matrix === 'bt709' ? 3 : 2;
    ({ job } = openExport(ff, { inputs, ofPart, joined, stream, edit, size }, null, {
      parts,
      audio: false,
      encodeOutside: encodeMode,
      videoFilters: videoFilters(edit, size, { fromNumber: firstFrame }),
      views: jobViews(edit, size, firstFrame, endFrame),
    }));

    const relevantOverlays = (overlays ?? []).filter((ov) => (ov.untilUs ?? Infinity) > span.outStartUs && (ov.fromUs ?? 0) < span.outEndUs);
    const pending = [];
    let fedCount = 0;
    let encodedCount = 0;
    let writtenCount = 0;
    let ended = false;
    let keyAt = -Infinity;
    let onStall = null;
    const stalled = new Promise((_, reject) => { onStall = reject; });
    stalled.catch(() => {});
    const watch = new StallWatch();

    const stampOf = (k) => {
      const ptsUs = Math.round(span.outStartUs + (k * (span.outEndUs - span.outStartUs)) / expectedCount);
      const nextUs = Math.round(span.outStartUs + ((k + 1) * (span.outEndUs - span.outStartUs)) / expectedCount);
      return { ptsUs, durUs: Math.max(1, nextUs - ptsUs) };
    };

    await layOver(job, relevantOverlays, size, signal);
    const drainPending = async () => {
      pump.check();
      while (pending.length > 0) {
        pump.check();
        const pkt = pending.shift();
        await onPacket(pkt);
        writtenCount++;
      }
    };
    const give = (f) => {
      if (f.number < firstFrame || f.number >= endFrame) return;
      const k = f.number - firstFrame;
      if (k !== fedCount) return; // guard against duplicate/skipped filter frame
      const { ptsUs, durUs } = stampOf(k);
      const keyFrame = k === 0 || f.number - keyAt >= fps * 2;
      if (keyFrame) keyAt = f.number;
      const bytes = packed(ff.heap, f, size);
      const vf = new VideoFrame(bytes, {
        format: 'I420',
        codedWidth: size.width,
        codedHeight: size.height,
        timestamp: ptsUs,
        duration: durUs,
        transfer: [bytes.buffer],
        colorSpace,
      });
      try {
        enc.encode(vf, { keyFrame });
        fedCount++;
        watch.fed(enc.encodeQueueSize, performance.now());
        if (fedCount >= expectedCount) ended = true;
      } finally {
        vf.close();
      }
    };
    const move = async () => {
      await drainPending();
      while (!ended && !pump.failure && enc.encodeQueueSize < STALL_QUEUE && pending.length < STALL_QUEUE) {
        const f = job.pull();
        if (f === null && sides !== null && job.waits && sides.join()) continue;
        if (f === null) break;
        if (f === false) ended = true;
        else give(f);
      }
      if (sides !== null) {
        const pos = Math.min(Math.max(span.outStartUs, job.positionUs()), Math.max(0, span.outEndUs - 1_000_001));
        sides.lookAhead(pos);
      }
      await drainPending();
      return enc.encodeQueueSize < STALL_QUEUE && pending.length < STALL_QUEUE && !(sides !== null && job.waits);
    };
    pump = pumpOf(ff, job, { inputs, parts, size, signal, move });
    if (stream !== null && (entersOf(edit, size).some((e) => e.end > firstFrame && e.first < endFrame) || oversOf(edit, size).some((o) => o.end > firstFrame && o.first < endFrame))) {
      sides = new Sides(ff, { inputs, ofPart, joined, stream, edit, size, signal, bell: pump.bell, fromNumber: firstFrame });
      sides.enters = sides.enters.filter((e) => e.first < endFrame);
      sides.stretches = sides.stretches.filter((s) => s.first < endFrame);
      sides.overs = sides.overs.filter((o) => o.first < endFrame);
      sides.number = sides.nextFrom(firstFrame);
      sides.begin(job);
    }

    let lastDesc = null;
    try {
      enc = new VideoEncoder({
        output: (chunk, meta) => {
          if (pump.failure) return;
          if (meta?.decoderConfig?.description) lastDesc = new Uint8Array(meta.decoderConfig.description);
          const raw = new Uint8Array(chunk.byteLength);
          chunk.copyTo(raw);
          const isKey = chunk.type === 'key';
          const annexb = normalizeBridgeChunk(codec, raw, isKey, isKey ? lastDesc : null);
          const k = encodedCount;
          if (k >= expectedCount) {
            return pump.fail(Object.assign(
              browserError('encode', new Error(`patch encoder emitted extra frame ${k} >= ${expectedCount}`)),
              { copying: true, videoCopyFailed: true },
            ));
          }
          const { ptsUs, durUs } = stampOf(k);
          if (Math.abs(chunk.timestamp - ptsUs) > 2) {
            const msg = `patch pictures out of order or timestamp mismatch at frame ${k}: got ${chunk.timestamp}, expected ${ptsUs}`;
            return pump.fail(Object.assign(
              browserError('encode', new Error(msg)),
              { disorder: true, copying: true, videoCopyFailed: true },
            ));
          }
          if (isKey) {
            const sps = videoSpsInfo(codec, annexb);
            if ((k === 0 && sps === null) || (sps !== null && !bridgeRangeMatches(sps, sourceFullRange))) {
              const got = sps === null ? 'unknown' : (sps.fullRange ? 'full' : 'limited');
              const want = sourceFullRange ? 'full' : 'limited';
              const msg = `patch: colour range mismatch at keyframe ${k} (encoder ${got}, source ${want})`;
              console.warn(`[ffmpeg/web] ${msg}; falling back to full re-encode`);
              return pump.fail(Object.assign(browserError('encode', new Error(msg)), { copying: true, videoCopyFailed: true }));
            }
          }
          encodedCount++;
          pending.push({ bytes: annexb, ptsUs, durUs, key: isKey });
          watch.out(enc.encodeQueueSize, performance.now());
          onSpanProgress?.(((encodedCount / expectedCount) * (span.outEndUs - span.outStartUs)));
          pump.bell.ring();
        },
        error: (err) => pump.fail(Object.assign(browserError('encode', err), { copying: true, videoCopyFailed: true })),
      });
      enc.ondequeue = pump.bell.ring;
      enc.configure(encoderCfg);
    } catch (err) {
      throw Object.assign(browserError('encode', err), { copying: true, videoCopyFailed: true });
    }
    stallTimer = setInterval(() => {
      if (enc !== null && watch.tick(enc.encodeQueueSize, performance.now())) {
        clearInterval(stallTimer);
        stallTimer = null;
        rememberBrokenEncoder(encoderCfg);
        const err = Object.assign(browserError('encode', new Error('patch encoder stalled')), { stalled: true, copying: true, videoCopyFailed: true });
        pump.fail(err);
        onStall(err);
      }
    }, STALL_TICK_MS);

    await runExport(pump, {
      tick: () => {},
      isDone: () => ended && !(sides !== null && job.waits),
      flush: async () => {
        watch.flushing(enc.encodeQueueSize, performance.now());
        await Promise.race([enc.flush(), aborted, stalled]).catch((err) => {
          if (signal?.aborted) throw signal.reason;
          throw Object.assign(pump.failure ?? browserError('encode', err), { copying: true, videoCopyFailed: true });
        });
        await drainPending();
        pump.check();
      },
      hasPictures: () => fedCount > 0,
    });

    if (fedCount !== expectedCount || encodedCount !== expectedCount || writtenCount !== expectedCount || pending.length !== 0) {
      throw Object.assign(
        browserError('encode', new Error(`patch span frame mismatch: expected ${expectedCount}, fed ${fedCount}, encoded ${encodedCount}, written ${writtenCount}`)),
        { copying: true, videoCopyFailed: true },
      );
    }
    return writtenCount;
  } catch (error) {
    if (!signal?.aborted && error?.name !== 'AbortError' && !error?.fromAudio) {
      if (
        error?.outside === 'decode' ||
        error?.outside === 'encode' ||
        (error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY && error.code !== CUT_SHORT)
      ) {
        error.copying = true;
        error.videoCopyFailed = true;
      }
    }
    throw error;
  } finally {
    if (stallTimer !== null) clearInterval(stallTimer);
    letGo();
    pump?.close();
    if (enc !== null && enc.state !== 'closed') enc.close();
    await sides?.close();
    job?.close();
  }
}

/**
 * Executes a planned partial-re-encode ("only-touched") export: copies untouched GOP windows verbatim
 * through `job.setCopyWindows` and writes re-encoded dirty spans at `STEP.PATCH` / `STEP.PART` / `STEP.DONE`,
 * while running audio independently via lossless AAC smart-cut (`COPY.PARTS`) or `#272` (`COPY.PICTURES`).
 */
export async function patchExport(ff, { file, plan, output, edit, size, copy, sound = true, sounds = [], soundEncoder = null, overlays = [], signal, onProgress }) {
  const allSources = sourcesOf(file);
  const sources = plan.inputs;
  const joined = Array.isArray(file?.files);
  const inputOf = new Map(sources.map((s, i) => [joined ? s.number : undefined, i]));
  const streamOf = (part) => {
    const src = sources[inputOf.get(joined ? part.file : undefined)];
    return src.info.video === null ? null : src.info.streams[src.info.video];
  };
  const s0 = sources[0].info.streams[sources[0].info.video];
  const total = lengthUs(edit);
  const copying = (work) => {
    try {
      return work();
    } catch (error) {
      if (error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY && error.code !== CUT_SHORT) {
        error.copying = true;
        if (error.code === FRAME_COUNT) error.videoCopyFailed = true;
      }
      throw error;
    }
  };

  const hasOwnSound = sound && sources.some((s) => s.info.audio !== null);
  const mix = copy === COPY.PICTURES ? mixFor(ff, sounds, edit, hasOwnSound) : null;
  const hasOutSound = copy === COPY.PICTURES ? (hasOwnSound || mix !== null) : hasOwnSound;
  const audioInfo = copy === COPY.PICTURES && hasOutSound ? soundEncoder : null;
  const parts = jobParts(streamOf, edit, size, { input: (part) => inputOf.get(joined ? part.file : undefined) });
  const copyFlags = copy | COPY.SMART_VIDEO;
  const from = sources.length > 1
    ? sources.map((s) => ({ blob: s.blob, decodeOutside: true, sound: sound && s.info.audio !== null, cutShort: mayBreakOff(s.info) }))
    : sources[0].blob;
  let job, ownSoundJob = null;
  try {
    ownSoundJob = copy === COPY.PICTURES && hasOwnSound ? openDenoisedSound(ff, sources, parts, sources.length > 1, edit, audioFilters(edit)) : null;
    job = copying(() => ff.openJob(from, output, {
      parts, copy: copyFlags, joined: sources.length > 1, video: true, audio: hasOwnSound && ownSoundJob === null,
      mix: mix !== null, encodeAudio: audioInfo !== null, audioPadding: audioInfo?.priming ?? 0,
      cutShort: mayBreakOff(sources[0].info),
      decodeOutside: false, encodeOutside: false, width: 0, height: 0, fpsNum: 0, fpsDen: 0, videoBitRate: 0,
      audioBitRate: audioInfo?.bitRate ?? AUDIO_BIT_RATE,
      videoFilters: '', audioFilters: audioFilters(edit),
    }));
  } catch (error) {
    ownSoundJob?.close();
    mix?.close();
    throw error;
  }
  job.enablePrefetch();

  const { aborted, letGo } = abortOf(signal);
  let audioPipe = null;
  const checkCopy = () => {
    signal?.throwIfAborted();
    audioPipe?.soundEncoder?.check();
  };
  const raceStop = (promise) => {
    const racers = [promise, aborted];
    if (audioPipe?.soundEncoder) racers.push(audioPipe.soundEncoder.failed);
    return Promise.race(racers);
  };

  const { runs, dirtySpans, smartEncoder, smartBridgeDecode, patchColorSpace } = plan;
  const dirtyTotalUs = dirtySpans.reduce((sum, s) => sum + (s.outEndUs - s.outStartUs), 0);
  const copyTotalUs = Math.max(0, total - dirtyTotalUs);
  const dirtyDone = new Float64Array(dirtySpans.length);
  let flushedDirtyUs = 0;
  let maxProgress = 0;
  let peak = ff.memoryBytes;
  let told = performance.now();
  const DIRTY_WEIGHT = 20;
  const reportProgress = () => {
    const now = performance.now();
    if (now - told <= 100) return;
    let dDone = 0;
    for (let i = 0; i < dirtyDone.length; i++) dDone += dirtyDone[i];
    const copyDone = Math.max(0, Math.min(copyTotalUs, job.positionUs() - flushedDirtyUs));
    const denom = dirtyTotalUs * DIRTY_WEIGHT + copyTotalUs;
    const p = denom > 0 ? Math.min(0.999, (dDone * DIRTY_WEIGHT + copyDone) / denom) : 0;
    maxProgress = Math.max(maxProgress, p);
    peak = Math.max(peak, ff.memoryBytes);
    onProgress?.(maxProgress);
    told = now;
  };

  let runIdx = 0;
  let copyDone = false;
  let nextDirtyIdx = 0;
  let expectedBridgePackets = 0;

  const configureRun = (rIdx) => {
    const run = runs[rIdx];
    const pairs = run.windows.map((w) => [w.inStart, w.inEnd]);
    copying(() => job.setCopyWindows(pairs));
  };

  /** Advances audio up to `limitUs` (output us) while strictly gating any upcoming clean copy window's video. */
  const advanceAudio = async (limitUs) => {
    if (!hasOutSound) return;
    if (!hasOwnSound || ownSoundJob !== null) {
      if (audioPipe !== null) {
        await audioPipe.drain(copying, limitUs);
        const written = output.settle();
        if (written) await raceStop(written);
      }
      return;
    }
    if (copyDone) return;
    try {
      copying(() => job.setPatchAudioLimit(limitUs));
      for (;;) {
        const step = copying(() => job.step());
        if (audioPipe !== null) await audioPipe.drain(copying);
        const written = output.settle();
        if (written) await raceStop(written);
        const ready = job.settleInputs();
        if (ready) await raceStop(ready);
        checkCopy();
        if (step === STEP.PAUSED) break;
        if (step === STEP.PART) {
          runIdx++;
          if (runIdx < runs.length) {
            configureRun(runIdx);
            continue;
          }
          break;
        }
        if (step === STEP.DONE) {
          copyDone = true;
          break;
        }
        await breathe();
      }
    } catch (error) {
      // A COPY.PARTS audio-copy refusal during dirty-span interleaving must retry COPY.PICTURES,
      // not be misclassified as a video copy failure by encodeDirtySpan's catch handler.
      if (error?.copying && !error.videoCopyFailed) error.fromAudio = true;
      throw error;
    }
  };

  const flushDirtyBefore = async (cleanIdx) => {
    while (nextDirtyIdx < dirtySpans.length && dirtySpans[nextDirtyIdx].beforeCleanIdx <= cleanIdx) {
      const idx = nextDirtyIdx++;
      const span = dirtySpans[idx];
      let lastAudioSyncUs = span.outStartUs;
      await encodeDirtySpan(ff, {
        allSources, edit, size, overlays, span,
        codec: s0.codec,
        encoderCfg: smartEncoder,
        colorSpace: patchColorSpace,
        sourceFullRange: Boolean(s0.fullRange),
        bridgeDecode: smartBridgeDecode,
        prefer: file.prefer,
        signal,
        onPacket: async (pkt) => {
          copying(() => job.writeBridgePacket(pkt.bytes, pkt.ptsUs, pkt.durUs, pkt.key));
          expectedBridgePackets++;
          const written = output.settle();
          if (written) await raceStop(written);
          if (pkt.ptsUs >= lastAudioSyncUs + INTERLEAVE_STEP_US) {
            lastAudioSyncUs = pkt.ptsUs;
            await advanceAudio(pkt.ptsUs);
          }
        },
        onSpanProgress: (us) => {
          dirtyDone[idx] = Math.max(dirtyDone[idx], Math.min(span.outEndUs - span.outStartUs, us));
          reportProgress();
        },
      });
      await advanceAudio(span.outEndUs);
      if (!copyDone && hasOwnSound && ownSoundJob === null) copying(() => job.setPatchAudioLimit(-1));
      dirtyDone[idx] = span.outEndUs - span.outStartUs;
      flushedDirtyUs += dirtyDone[idx];
      reportProgress();
    }
  };

  try {
    if (mix !== null || audioInfo !== null) {
      audioPipe = openAudioPipe(job, { mix, ownSoundJob, soundEncoderInfo: audioInfo, total, hasOwnSound, signal, check: checkCopy });
    }
    configureRun(0);
    if (nextDirtyIdx < dirtySpans.length && dirtySpans[nextDirtyIdx].outStartUs === 0) {
      await flushDirtyBefore(dirtySpans[nextDirtyIdx].beforeCleanIdx);
    }
    while (!copyDone) {
      const step = copying(() => job.step());
      const winIdx = step === STEP.PATCH ? job.patchWindow() : 0;
      if (audioPipe !== null) await audioPipe.drain(copying);
      const written = output.settle();
      if (written) await raceStop(written);
      const ready = job.settleInputs();
      if (ready) await raceStop(ready);
      await breathe();
      checkCopy();
      reportProgress();
      if (step === STEP.PATCH) {
        if (winIdx === -1) {
          const lastWin = runs[runIdx]?.windows.at(-1);
          if (!lastWin) {
            throw Object.assign(browserError('encode', new Error(`unexpected trailing patch on run ${runIdx}`)), { copying: true, videoCopyFailed: true });
          }
          await flushDirtyBefore(lastWin.cleanIdx + 1);
        } else {
          const win = runs[runIdx]?.windows[winIdx];
          if (!win) {
            throw Object.assign(browserError('encode', new Error(`unexpected patch window ${winIdx} on run ${runIdx}`)), { copying: true, videoCopyFailed: true });
          }
          await flushDirtyBefore(win.cleanIdx);
        }
        continue;
      }
      if (step === STEP.PART) {
        runIdx++;
        if (runIdx < runs.length) {
          configureRun(runIdx);
          if (nextDirtyIdx < dirtySpans.length && dirtySpans[nextDirtyIdx].outStartUs <= runs[runIdx].outStartUs) {
            await flushDirtyBefore(dirtySpans[nextDirtyIdx].beforeCleanIdx);
          }
        }
        continue;
      }
      if (step === STEP.DONE) {
        copyDone = true;
        break;
      }
    }
    await flushDirtyBefore(plan.cleanWindows.length);
    if (audioPipe !== null) {
      await audioPipe.finish(copying);
      const written = output.settle();
      if (written) await raceStop(written);
    }
    copying(() => job.finish());
    const counts = copying(() => job.videoFrames());
    const expectedTotal = expectedBridgePackets + counts.copied;
    if (counts.bridge !== expectedBridgePackets || counts.muxed !== expectedTotal || counts.muxed <= 0) {
      const msg = `patch export frame count mismatch: expected ${expectedTotal} (${expectedBridgePackets} patch + ${counts.copied} copied), muxed ${counts.muxed} (${counts.bridge} patch)`;
      console.warn(`[ffmpeg/web] ${msg}; falling back to full re-encode`);
      throw Object.assign(browserError('encode', new Error(msg)), { copying: true, videoCopyFailed: true });
    }
    onProgress?.(1);
    const copiedSound = typeof job.soundCopied === 'function' ? job.soundCopied() : copy !== COPY.PICTURES;
    const soundKind = !hasOutSound ? 'none' : copiedSound ? 'copy' : 'encode';
    return {
      memoryBytes: Math.max(peak, ff.memoryBytes), decodedBy: null, encodedBy: null, lengthUs: total,
      sound: soundKind,
      soundBy: soundKind === 'encode' ? (audioInfo !== null ? 'browser' : 'ffmpeg') : null,
    };
  } finally {
    letGo();
    audioPipe?.close();
    ownSoundJob?.close();
    mix?.close();
    job.close();
  }
}
