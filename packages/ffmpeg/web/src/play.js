// The making of what plays: an export's pictures and sound, only that they go to the page and no file.

import { cardFor, Painter } from './card.js';
import { audioFilters, frameNumberAt, frameStartUs, jobParts, SOUND_RATE, videoFilters } from './edit.js';
import { AHEAD_US, APART_US, Pace } from './pace.js';
import { toPicture } from './preview.js';
import { Timeline } from './timeline.js';
import { Pump } from './transcode.js';

// The first picture is shown from the start on, however late it begins: it is waited for longer, with
// some 12 MB of sound at most. So is any that is due.
const FIRST_APART_US = 30_000_000;
const CHUNK = SOUND_RATE / 10;
const SCALER = 'bilinear'; // less work than an export's, and each picture is gone in a moment

/**
 * Makes everything from frame `fromNumber` of the edited video on, never far ahead of `playhead.us`,
 * which rings `playhead.bell` and says whether it is `moving`. `tell({ picture, atUs })`,
 * `tell({ sound: [samples of each channel] })`, `tell({})`, each with `picturesUntilUs`, `soundUntilUs` and `held`: whether
 * the clock is to stand still until the pictures have caught up.
 */
export async function play(ff, { blob, info, edit, size, prefer = {}, decoder, hasSound, fromNumber, playhead, signal, tell }) {
  const stream = info.video === null ? null : info.streams[info.video];
  const fromUs = frameStartUs(size, fromNumber);
  playhead.us = Math.max(playhead.us, fromUs);
  const parts = jobParts(stream, edit, size, { fromUs, scaler: SCALER });
  const card = decoder === null || prefer.draw === 'ffmpeg' ? null : cardFor(stream, prefer);
  const timeline = card && new Timeline({ parts, edit, size, fromNumber });
  let tables = null; // the job in which FFmpeg says what the colour filters do
  const openTables = () => (tables ??= ff.openJob(blob, null, {
    parts: [{ startUs: 0, endUs: 1, speed: 1 }], video: true, audio: false, decodeOutside: true, encodeOutside: true,
    width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: '',
  }));
  const painter = card && new Painter(card, stream, openTables);
  const job = ff.openJob(blob, null, {
    parts, video: stream !== null, audio: hasSound, decodeOutside: decoder !== null, encodeOutside: true,
    width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen, videoBitRate: 0, audioBitRate: 0,
    videoFilters: stream === null ? '' : videoFilters(edit, size, { fromNumber }), audioFilters: audioFilters(edit, fromUs),
  });
  const pictures = { untilUs: stream === null ? Infinity : fromUs, ended: stream === null, none: true, gap: false };
  const sound = { untilUs: hasSound ? fromUs : Infinity, ended: !hasSound, gap: false };
  let samples = 0; // told
  let waiting = [];
  let waitingFor = 0;

  // Up to where nothing more is to come of `one`. Once there is a gap, no more than usual is made ahead of it.
  const until = (one, other) => {
    if (one.ended) return Infinity;
    // Those that the clock waits for are late, not missing.
    if (one === pictures && pace?.held) one.gap = false;
    else if (!other.ended && other.untilUs - one.untilUs > (one.none ? FIRST_APART_US : APART_US)) one.gap = true;
    return one.gap ? Math.max(one.untilUs, other.untilUs) : one.untilUs;
  };
  const hasRoom = () => (pictures.ended && sound.ended) || Math.min(until(pictures, sound), until(sound, pictures)) < playhead.us + AHEAD_US;
  // A gap may only look like one: a picture is made once the next one is there, and decoders give theirs later still. So
  // where pictures are seconds apart, the one that is due needs what lies far behind it in the file.
  const lacksPictures = () => !pictures.ended && pictures.untilUs < playhead.us + AHEAD_US && sound.untilUs < playhead.us + FIRST_APART_US;
  const pace = stream === null ? null : new Pace({ job, parts, fromUs, playhead, made: { pictures, sound, soundUntil: () => until(sound, pictures) }, hasRoom, lacksPictures, isOutside: decoder !== null });
  const say = (what, move) => tell({ ...what, picturesUntilUs: until(pictures, sound), soundUntilUs: until(sound, pictures), held: (saidHeld = pace?.held ?? false) }, move);

  // The next picture, as `job.pull` gives those of the filters.
  const draw = () => {
    const next = timeline.take(playhead.moving ? frameNumberAt(size, playhead.us) : 0);
    if (next === null) return timeline.isDone ? false : null;
    const { picture, isNew, part, number, until, light } = next;
    if (isNew) {
      painter.load(picture);
      picture.close(); // the decoder has only a few
    }
    return { number, until, picture: painter.paint(edit, parts[part].of, size, light) };
  };
  let saidUs = fromUs;
  let saidHeld = false;
  const move = async () => {
    for (let n = 0; !pictures.ended; n++) {
      // One that stays or fades gives many. But a decoder has only so many pictures, and stops until some are drawn: where
      // the sound lies behind them in the file, it would never come. And only pictures farther ahead tell that it has a gap.
      const isEnough = Math.min(pictures.untilUs, until(sound, pictures)) >= playhead.us + AHEAD_US && !(timeline?.shown.length > 2);
      const f = isEnough ? null : timeline ? draw() : job.pull();
      if (f === null) {
        if (n > 0) pace.skipped = false;
        break;
      }
      if (f === false) {
        pictures.ended = true;
        break;
      }
      Object.assign(pictures, { untilUs: Math.max(pictures.untilUs, frameStartUs(size, f.until ?? f.number + 1)), none: false, gap: false });
      if (n > 0 && pace.skipped && !timeline) continue; // the same again, in the place of those left out
      const picture = f.picture ?? (await toPicture(ff, f, size, stream));
      say({ picture, atUs: frameStartUs(size, f.number) }, [picture]);
      saidUs = pictures.untilUs;
      pace.gave();
    }
    if (pictures.untilUs > saidUs || (pace?.held ?? false) !== saidHeld) {
      saidUs = pictures.untilUs;
      say({}); // pictures were left out, or are waited for
    }
    while (!sound.ended) {
      const channels = job.pullSound();
      if (channels === null) break;
      if (channels === false) sound.ended = true;
      else {
        waiting.push(channels);
        waitingFor += channels[0].length;
      }
      if (waitingFor === 0 || (waitingFor < CHUNK && !sound.ended)) continue;
      const joined = waiting[0].map((_, side) => {
        const all = new Float32Array(waitingFor);
        let at = 0;
        for (const part of waiting) {
          all.set(part[side], at);
          at += part[side].length;
        }
        return all;
      });
      samples += waitingFor;
      waiting = [];
      waitingFor = 0;
      Object.assign(sound, { untilUs: fromUs + (samples * 1e6) / SOUND_RATE, gap: false });
      say({ sound: joined }, joined.map((c) => c.buffer));
    }
    return hasRoom();
  };

  const pump = new Pump(ff, job, { decoder: stream === null ? null : decoder, stream, fps: size.fpsNum / size.fpsDen, signal, move, pace, timeline });
  playhead.bell = pump.bell;
  try {
    await pump.run();
    while (!pictures.ended || !sound.ended) await pump.settle();
  } finally {
    pump.close();
    painter?.close();
    tables?.close();
    job.close();
  }
}
