// The making of what plays: an export's pictures and sound, only that they go to the page and no file.

import { cardFor, Painter } from './card.js';
import { audioFilters, besideOf, coversAt, frameNumberAt, frameStartUs, isSameView, jobCovers, jobParts, jobViews, layered, oversOf, SOUND_RATE, videoFilters, viewsOf } from './edit.js';
import { CrashError, STEP } from './ffmpeg.js';
import { Duck, DUCK_WARMUP_SPANS_US, heard, mixFor, openDenoisedSound, pullOwnSound, Sound } from './mix.js';
import { AHEAD_US, Pace } from './pace.js';
import { toPlayed } from './preview.js';
import { Sides } from './side.js';
import { Timeline } from './timeline.js';
import { breathe, jobInputs, Pump } from './transcode.js';

// Pictures can lie seconds apart, or end before the sound. Where they are so far behind it in their file they count as missing, else
// the page would wait for them with ever more sound in its hands: phones write a second of the one and then a second of the other.
// (Where the file has no sound, the job gives silence, see `read_for_job` in C.)
const APART_US = 3_000_000;
// The first picture is shown from the start on, however late it begins: it is waited for longer, with
// some 12 MB of sound at most. So is any that is due.
const FIRST_APART_US = 30_000_000;
// The second picture of a transition is waited for until so shortly before it is due, and where the clock stands still for
// so long at most. Then the last one stays; before the first the other picture is alone.
const LAST_CALL_US = 150_000;
const STILL_MS = 2000;
const CHUNK = SOUND_RATE / 10;
const SCALER = 'bilinear'; // less work than an export's, and each picture is gone in a moment

/**
 * Warms `mix`'s ducking envelope on the video's own sound and any `speech: true` tracks right before `fromUs`.
 * Runs two bracketing envelopes (un-ducked and already-ducked) over widening spans until both converge to the exact
 * same state at `fromUs` (proving earlier audio cannot affect it) or the span reaches the start of the edit.
 */
function warmDuck(ff, { inputs, ofPart, joined, edit, size, hasSound, sounds, fromUs, mix, signal }) {
  // Keep video enabled with `decodeOutside: true` (ignoring video packets) when inputs have video so joined reels
  // pass validation and MKV Cues / TS video indexes seek directly instead of scanning linearly from file start.
  const useDenoised = edit.denoise && inputs.some((one) => one.denoisedBlob);
  const hasVideo = !useDenoised && inputs.some((one) => one.stream !== null);
  const warmInputs = useDenoised ? null : inputs.map(({ blob, stream, sound }) => ({ blob, decodeOutside: hasVideo && stream !== null, sound }));
  const speech = sounds.filter((one) => one.speech).map((one) => ({ ...one, cutShort: false }));
  if (!hasSound && speech.length === 0) return;
  let chosen = null;
  for (const spanUs of DUCK_WARMUP_SPANS_US) {
    const warmFromUs = Math.max(0, fromUs - spanUs);
    const need = Math.round(((fromUs - warmFromUs) * SOUND_RATE) / 1e6);
    if (need <= 0) return;
    const warmParts = hasSound ? jobParts(() => null, edit, size, { fromUs: warmFromUs, scaler: SCALER, input: ofPart }) : [];
    const warmSpeech = heard(speech, edit, warmFromUs)
      .filter((one) => one.atUs < fromUs)
      .map((one) => new Sound(ff, one, edit, warmFromUs));
    const lo = new Duck();
    const hi = warmFromUs > 0 ? Duck.ducked() : null;
    let warmJob = null;
    let fed = 0;
    let faulted = false;
    try {
      if (hasSound && warmParts.length > 0) {
        warmJob = useDenoised
          ? openDenoisedSound(ff, inputs, warmParts, joined, edit, audioFilters(edit, warmFromUs))
          : ff.openJob(warmInputs, null, {
              parts: warmParts, joined, video: hasVideo, audio: true, encodeOutside: true,
              width: hasVideo ? size.width : 0, height: hasVideo ? size.height : 0, fpsNum: hasVideo ? size.fpsNum : 0, fpsDen: hasVideo ? size.fpsDen : 1,
              videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: audioFilters(edit, warmFromUs),
            });
        let ended = false;
        while (fed < need) {
          signal?.throwIfAborted();
          const piece = warmJob.pullSound();
          if (piece === false) break;
          if (piece === null) {
            if (ended) break;
            if (warmJob.step(true) === STEP.DONE) ended = true; // or a hole in the sound had it read all pictures first
            continue;
          }
          const take = Math.min(piece[0].length, need - fed);
          if (warmSpeech.length > 0) {
            const buf = [piece[0].slice(0, take), (piece[1] ?? piece[0]).slice(0, take)];
            for (const sp of warmSpeech) if (!sp.over) sp.addTo(buf, fed, null);
            lo.warm(buf, take);
            hi?.warm(buf, take);
          } else {
            lo.warm(piece, take);
            hi?.warm(piece, take);
          }
          fed += take;
        }
      }
      if (fed < need && warmSpeech.length > 0) {
        while (fed < need) {
          signal?.throwIfAborted();
          const take = Math.min(CHUNK, need - fed);
          const buf = [new Float32Array(take), new Float32Array(take)];
          for (const sp of warmSpeech) if (!sp.over) sp.addTo(buf, fed, null);
          lo.warm(buf, take);
          hi?.warm(buf, take);
          fed += take;
        }
      }
    } catch (error) {
      // Damaged or truncated audio right before `fromUs` must not abort playback: pad remaining warmup with silence.
      if (error?.name === 'AbortError' || error instanceof CrashError) throw error;
      faulted = true;
    } finally {
      warmJob?.close();
      for (const sp of warmSpeech) sp.close();
    }
    if (fed < need) {
      lo.warmSilence(need - fed);
      hi?.warmSilence(need - fed);
    }
    chosen = lo;
    if (hi === null || faulted || lo.matches(hi)) break;
  }
  if (chosen !== null) mix.setDuck(chosen);
}

/**
 * Makes everything from frame `fromNumber` of the edited video on, never far ahead of `playhead.us`,
 * which rings `playhead.bell` and says whether it is `moving`. `tell({ picture, atUs })`,
 * `tell({ sound: [samples of each channel] })`, `tell({})`, each with `picturesUntilUs`, `soundUntilUs` and `held`: whether
 * the clock is to stand still until the pictures have caught up.
 */
export async function play(ff, { inputs, ofPart, joined, stream, edit, size, prefer = {}, hasSound, sounds = [], fromNumber, playhead, compact = false, cuts = null, signal, tell }) {
  const fromUs = frameStartUs(size, fromNumber);
  playhead.us = Math.max(playhead.us, fromUs);
  const streamOf = (part) => inputs[ofPart(part)].stream;
  const parts = jobParts(streamOf, edit, size, { fromUs, scaler: SCALER, input: ofPart });
  // The sound, filters and clock go by the edit. Only the picture limits of a part depend on packet times.
  let ready = -1;
  const prepare = (i) => {
    if (!cuts || i <= ready || stream === null) return;
    const part = parts[i];
    const own = cuts(part.of);
    ready = i;
    if (own.fromUs === undefined) return;
    const fromUs = Math.max(part.startUs, own.fromUs);
    if (fromUs === part.fromUs && own.untilUs === part.untilUs) return;
    part.fromUs = fromUs;
    part.untilUs = own.untilUs;
    if (i > 0) {
      job.cut(i, part);
      pace.parts[i].untilUs = part.untilUs;
    }
  };
  prepare(0);
  const isOutside = inputs[parts[0].input].decoder !== null;
  // All of it or nothing: what the card cannot do of one file goes through the filters, and so does the rest. Of a transition
  // that began before `fromNumber`, one file may be there only beside what is played, and so may one that lies on it.
  const beside = stream === null ? [] : [...besideOf(edit, size, fromNumber), ...oversOf(edit, size, fromNumber)].map(({ part }) => ofPart(part));
  const used = [...new Set([...parts.map((part) => part.input), ...beside])].map((i) => inputs[i]);
  const isDrawn = prefer.draw !== 'ffmpeg' && used.every((one) => one.decoder !== null && cardFor(one.stream, prefer) !== null);
  const card = isDrawn ? cardFor(used[0].stream, prefer) : null;
  const isJoined = (number) => sides?.isJoined(number) ?? false;
  const timeline = card && new Timeline({ parts, edit, size, fromNumber, isJoined });
  const painter = card && new Painter(card);
  let sides = null; // of the transitions, once `pump` is there to be rung
  const ownSoundJob = hasSound ? openDenoisedSound(ff, inputs, parts, joined, edit, audioFilters(edit, fromUs)) : null;
  let job;
  try {
    job = ff.openJob(jobInputs(inputs), null, {
      parts, joined, video: stream !== null, audio: hasSound && ownSoundJob === null, encodeOutside: true,
      width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen, videoBitRate: 0, audioBitRate: 0,
      videoFilters: stream === null ? '' : videoFilters(edit, size, { fromNumber }), audioFilters: audioFilters(edit, fromUs),
      views: stream === null || card !== null ? [] : jobViews(edit, size, fromNumber),
      covers: stream === null || card !== null ? [] : jobCovers(streamOf, edit, parts),
    });
  } catch (error) {
    ownSoundJob?.close();
    throw error;
  }
  const pictures = { untilUs: stream === null ? Infinity : fromUs, ended: stream === null, none: true, areMissing: false };
  const mix = mixFor(ff, sounds.map((one) => ({ ...one, cutShort: false })), edit, hasSound, fromUs); // what is there of them, as of the video
  if (!hasSound) mix?.take(false);
  const sound = { untilUs: hasSound || mix ? fromUs : Infinity, ended: mix ? mix.done : !hasSound };
  // Nothing in the file is waited for: what is left are sounds laid under the video, which are there at any time.
  const isFree = () => sound.ended || (mix?.ended ?? false);
  let samples = 0; // told
  let waiting = [];
  let waitingFor = 0;

  // Up to where nothing more is to come of them. Once some are missing, no more sound than usual is made ahead of them.
  const picturesUntil = () => {
    if (pictures.ended) return Infinity;
    if (pace?.held) pictures.areMissing = false; // those that the clock waits for are only late
    else if (!isFree() && sound.untilUs - pictures.untilUs > (pictures.none ? FIRST_APART_US : APART_US / pace.speed)) pictures.areMissing = true;
    return pictures.areMissing ? Math.max(pictures.untilUs, sound.untilUs) : pictures.untilUs;
  };
  const soundUntil = () => (isFree() ? Infinity : sound.untilUs);
  // While a picture waits for its second one, only sound is made.
  const needsSound = () => !isFree() && sound.untilUs < playhead.us + AHEAD_US;
  const hasRoom = () => (sides?.isWaiting ? needsSound() : (pictures.ended && isFree()) || Math.min(picturesUntil(), soundUntil()) < playhead.us + AHEAD_US);
  const needsOnlySound = () => needsSound() && (sides?.isWaiting || picturesUntil() >= playhead.us + AHEAD_US);
  // They may only seem to be missing: a picture is made once the next one is there, and decoders give theirs later still. So
  // where pictures are seconds apart, the one that is due needs what lies far behind it in the file.
  const lacksPictures = () => !pictures.ended && !sides?.isWaiting && pictures.untilUs < playhead.us + AHEAD_US && sound.untilUs < playhead.us + FIRST_APART_US;
  const pace = stream === null ? null : new Pace({ job, parts, fromUs, playhead, made: { pictures, soundUntil }, hasRoom, lacksPictures, needsOnlySound, isOutside, passed: (us) => (timeline ?? job).pass(us) });
  const say = (what, move) => tell({ ...what, picturesUntilUs: picturesUntil(), soundUntilUs: sound.ended ? Infinity : sound.untilUs, held: (saidHeld = pace?.held ?? false) }, move);

  const due = () => (playhead.moving ? frameNumberAt(size, playhead.us) : 0); // no frame before it is of use
  // The next picture, as `job.pull` gives those of the filters, only that `picture` may be the promise of one.
  const draw = () => {
    if (card.isBusy) return null;
    const next = halfDone ?? timeline.take(due());
    if (next === null) return timeline.isDone ? false : null;
    const { picture, isNew, part, number, until, light, view, times } = next;
    if (isNew && halfDone === null) {
      painter.load(picture, inputs[parts[part].input].stream);
      picture.close(); // the decoder has only a few
    }
    const paint = () => painter.paint(edit, parts[part].of, size, light, { view, covers: coversAt(edit, parts[part].of, times) });
    const drawn = sides === null ? paint() : sides.draw(number, paint);
    halfDone = drawn === null ? next : null;
    return drawn && { number, until, picture: drawn };
  };
  let halfDone = null; // what `timeline` gave, while the second picture is not there
  const pull = () => {
    for (;;) {
      const f = job.pull(Math.max(0, due() - fromNumber));
      if (f !== null || sides === null || !job.waits || !sides.join()) return f;
    }
  };
  const hasSpeech = hasSound || sounds.some((one) => one.speech);
  let warmed = !(hasSpeech && mix?.needsWarmup && fromUs > 0);
  let queuedOwn = [];
  let queuedSamples = 0;
  const viewOf = viewsOf(edit, size);
  let saidUs = fromUs;
  let saidHeld = false;
  const move = async () => {
    sides?.lookAhead(playhead.us);
    let shown = null; // the last frame that the page got from here
    for (let n = 0; !pictures.ended && !signal?.aborted; n++) {
      // One that stays or fades gives many. But a decoder has only so many pictures, and stops until some are drawn.
      const isEnough = pictures.untilUs >= playhead.us + AHEAD_US && !(timeline?.shown.length > 2);
      const f = isEnough ? null : timeline ? draw() : pull();
      if (f === null) {
        if (n > 0) pace.skipped = false;
        break;
      }
      if (f === false) {
        pictures.ended = true;
        break;
      }
      Object.assign(pictures, { untilUs: Math.max(pictures.untilUs, frameStartUs(size, f.until ?? f.number + 1)), none: false, areMissing: false });
      // In the place of pictures that were left out comes the one before again, and only a zoom shows another piece of it.
      if (f.isLeftOut || (shown !== null && pace.skipped && !timeline && isSameView(viewOf(shown), viewOf(f.number)))) continue;
      shown = f.number;
      const picture = await (f.picture ?? toPlayed(ff, f, size, stream));
      if (signal?.aborted) {
        picture.close(); // nobody wants it any more
        throw signal.reason;
      }
      say({ picture, atUs: frameStartUs(size, f.number) }, [picture]);
      saidUs = pictures.untilUs;
      pace.gave();
    }
    if (pictures.untilUs > saidUs || (pace?.held ?? false) !== saidHeld) {
      saidUs = pictures.untilUs;
      say({}); // pictures were left out, or are waited for
    }
    if (!warmed) {
      if (hasSound && ownSoundJob === null) {
        for (let own = null; (own = job.pullSound()) !== null; ) {
          queuedOwn.push(own);
          if (own === false) break;
          queuedSamples += own[0].length;
        }
      }
      // Run warmup once the first picture is out or while the browser VideoDecoder is busy decoding the first GOP.
      // Or once so much sound came without one that the pictures have a hole here: there the sound goes on alone.
      if (!pictures.none || pictures.ended || (pump.dec?.waiting ?? 0) >= 8 || queuedSamples * 1e6 > FIRST_APART_US * SOUND_RATE) {
        warmDuck(ff, { inputs, ofPart, joined, edit, size, hasSound, sounds, fromUs, mix, signal });
        warmed = true;
        for (const own of queuedOwn) mix.take(own);
        queuedOwn = [];
      }
    }
    while (warmed && mix && !sound.ended) {
      if (ownSoundJob !== null) {
        if (mix.untilUs >= playhead.us + AHEAD_US) break;
        const need = Math.min(mix.total, mix.made + CHUNK + SOUND_RATE / 200);
        while (!mix.ended && mix.came < need) {
          mix.take(pullOwnSound(ownSoundJob));
        }
      } else {
        for (let own = null; !mix.ended && (own = job.pullSound()) !== null; ) mix.take(own);
      }
      const joined = mix.next(mix.ended ? playhead.us + AHEAD_US + 1e5 : 0);
      if (joined === null) break;
      Object.assign(sound, { untilUs: mix.untilUs, ended: mix.done });
      say({ sound: joined }, joined.map((c) => c.buffer));
    }
    while (!mix && !sound.ended) {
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
      sound.untilUs = fromUs + (samples * 1e6) / SOUND_RATE;
      say({ sound: joined }, joined.map((c) => c.buffer));
    }
    return hasRoom();
  };

  // The sound, and what is played alone, come before the second pictures of a transition that is yet to come.
  const giveWay = async () => {
    await breathe();
    for (let n = 0; n < 10 && (playhead.moving || !sides.isWaiting) && pace.isShort(); n++) await new Promise((resolve) => setTimeout(resolve, 5));
  };
  let stands = { number: -1, since: 0 };
  const isPatient = (number) => {
    if (playhead.moving && !playhead.waits) return frameStartUs(size, number) > playhead.us + LAST_CALL_US;
    if (stands.number !== number) {
      stands = { number, since: performance.now() };
      setTimeout(pump.bell.ring, STILL_MS + 1); // nothing else may ring by then
    }
    return performance.now() - stands.since < STILL_MS;
  };

  const pump = new Pump(ff, job, { inputs, parts, fps: size.fpsNum / size.fpsDen, signal, move, pace, timeline, card, compact, prepare });
  playhead.bell = pump.bell;
  try {
    if (stream !== null && layered(edit)) {
      sides = new Sides(ff, { inputs, ofPart, joined, stream, edit, size, signal, bell: pump.bell, fromNumber, played: { card, cuts, scaler: SCALER, giveWay, isPatient } });
      if (card === null) sides.begin(job);
    }
    await pump.run();
    if (!warmed) {
      warmDuck(ff, { inputs, ofPart, joined, edit, size, hasSound, sounds, fromUs, mix, signal });
      warmed = true;
      for (const own of queuedOwn) mix.take(own);
      queuedOwn = [];
      await move();
    }
    while (!pictures.ended || !sound.ended) {
      await pump.settle();
      if (pictures.ended && !sound.ended) await pump.bell.wait(); // which the clock rings
    }
  } finally {
    pump.close();
    await sides?.close();
    painter?.close();
    mix?.close();
    ownSoundJob?.close();
    job.close();
  }
}
