// Exports that do not encode the pictures anew: whether an edit allows it, and how its parts go into the file.

import { AUDIO_BIT_RATE, editedSize, isRaised, lengthUs, picturesStay } from './edit.js';
import { CUT, FfmpegError, NO_MEMORY } from './ffmpeg.js';
import { breathe } from './transcode.js';

// What browsers play and MP4 holds, with the pixel formats that decoders of browsers take.
const PICTURES = { h264: /^yuvj?420p$/, hevc: /^yuvj?420p(10le)?$/, vp9: /^yuvj?420p(10le)?$/, av1: /^(|gray|yuvj?420p|yuv420p10le)$/ };
const SOUNDS = ['aac', 'mp3', 'opus'];

const WHY = { [CUT.HIDDEN]: 'hidden', [CUT.LATE]: 'late-picture', [CUT.TIMES]: 'times' };
const no = (because, more) => ({ possible: false, because, ...more });

/** The pieces of the file that `parts` show, where parts that follow each other in it are one; `first` and `last` number those. */
export function piecesOf(parts) {
  const out = [];
  for (const [i, { startUs, endUs }] of parts.entries()) {
    const before = out.at(-1);
    if (before?.endUs === startUs) Object.assign(before, { endUs, last: i });
    else out.push({ startUs, endUs, first: i, last: i });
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
  if (!picturesStay(stream, edit) || size.width < own.width || size.height < own.height || size.bitRate < bitRate) return no('changed');
  if (!PICTURES[stream.codec]?.test(stream.pixelFormat)) return no('codec');
  return stream.hdr ? no('hdr') : null;
}

/** Whether the sound can go into the file as it is too: unchanged volume, speed 1, no fades, MP4-compatible codec. */
export function soundStays(info, edit) {
  if (info.audio === null || !SOUNDS.includes(info.streams[info.audio].codec)) return false;
  if (edit.volume !== 1 || edit.fadeInUs > 0 || edit.fadeOutUs > 0) return false;
  return edit.parts.every((part) => part.volume === 1 && part.speed === 1 && part.fadeInUs === 0 && part.fadeOutUs === 0);
}

/** Whether `edit` keeps the entire file in one unbroken piece. */
export function isWholeFile(info, edit) {
  const pieces = piecesOf(edit.parts);
  return pieces.length === 1 && pieces[0].startUs === 0 && pieces[0].endUs >= info.durationUs;
}

/**
 * `{ possible: true, bytes? }`, or the first reason why the pictures of this edit have to be encoded anew. For `cut`
 * it says `at` which end of which part, and the nearest places before and after where a cut would do, null where none is near.
 */
export async function planCopy(ff, { blob, info, edit, size, sounds = [], overlays = [], signal }) {
  if (sounds.length > 0) return no('sounds'); // they are mixed with the video's own, which copying does not do
  if (overlays.length > 0) return no('overlays'); // nor can it lay an image on pictures
  if (edit.canvas !== null) return no('changed'); // so it is for joined files, which have no `blob` here
  if (info.audio !== null && isRaised(edit)) return no('volume'); // nor does it keep a louder one from clipping
  const against = whyNot(info, edit, size, blob.size);
  if (against !== null) return against;
  const reader = ff.openReader(blob, { video: false, audio: false });
  try {
    let told = performance.now();
    const pieces = piecesOf(edit.parts);
    for (const [i, piece] of pieces.entries()) {
      for (const edge of ['start', 'end']) {
        const us = piece[`${edge}Us`];
        const cut = reader.cut(info.video, us, edge === 'end' ? 0 : i === 0 ? 1 : 2);
        if (WHY[cut.answer]) return no(WHY[cut.answer]);
        if (cut.answer === CUT.NO) {
          const [before, after] = cut.nearest;
          const nearest = [
            before !== null && (edge === 'start' ? before >= 0 : before > piece.startUs) ? before : null,
            edge === 'start' ? (after !== null && after < piece.endUs ? after : null) : after !== null ? Math.min(after, info.durationUs) : null,
          ];
          return no('cut', { at: { part: edge === 'start' ? piece.first : piece.last, edge, us, nearest } });
        }
        if (performance.now() - told > 100) {
          await breathe();
          signal?.throwIfAborted();
          told = performance.now();
        }
      }
    }
    // Exact byte estimate from the container index (MP4/MOV) when available.
    let bytes = null;
    if (isWholeFile(info, edit) && (info.audio === null || soundStays(info, edit))) {
      bytes = blob.size;
    } else {
      let videoBytes = 0;
      let audioBytes = 0;
      const keepSound = soundStays(info, edit);
      let indexed = true;
      for (const piece of pieces) {
        const vb = reader.bytes(info.video, piece.startUs, piece.endUs);
        if (vb === null) { indexed = false; break; }
        videoBytes += vb;
        if (info.audio !== null && keepSound) {
          const ab = reader.bytes(info.audio, piece.startUs, piece.endUs);
          if (ab === null) { indexed = false; break; }
          audioBytes += ab;
        }
      }
      if (indexed) {
        if (info.audio !== null && !keepSound) {
          audioBytes = Math.round((AUDIO_BIT_RATE * lengthUs(edit)) / 8e6);
        }
        bytes = videoBytes + audioBytes + 1536;
      }
    }
    return bytes === null ? { possible: true } : { possible: true, bytes };
  } catch (error) {
    // Damage in the file, which an export may still get past.
    if (error instanceof FfmpegError && !error.cause && error.code !== NO_MEMORY) return no('times');
    throw error;
  } finally {
    reader.close();
  }
}
