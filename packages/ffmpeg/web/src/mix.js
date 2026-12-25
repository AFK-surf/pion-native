// Sounds laid under the edited video, and its own where that is made louder. What plays and an export go through here, so
// that both sound alike.

import { isRaised, lengthUs, SOUND_RATE, soundEndUs, soundFilters } from './edit.js';

const CHUNK = SOUND_RATE / 10;
// Together they can be louder than a file or a loudspeaker takes, which would crackle. Such a moment is made quieter as a
// whole: the volume is down before it comes, and up again after it, both slowly enough not to be heard as a click.
const LOUDEST = 10 ** (-3 / 20); // -3 dB, since AAC gives peaks back up to that much higher than it got them
const AHEAD = SOUND_RATE / 200; // from full volume to none, in samples
const BACK = SOUND_RATE / 5; // and from none to full
const samplesIn = (us) => Math.round((us * SOUND_RATE) / 1e6);

/** Those of `sounds` that are heard in the edited video from `fromUs` on. */
export const heard = (sounds, edit, fromUs = 0) => sounds.filter((s) => samplesIn(soundEndUs(s, edit) - fromUs) > samplesIn(Math.max(s.atUs, fromUs) - fromUs));

/** Adds `count` samples of `piece` to both sides of `out`; a single channel is heard on both, as browsers play it. */
function add(out, at, piece, from, count) {
  for (const [side, samples] of out.entries()) {
    const more = piece[side] ?? piece[0];
    for (let i = 0; i < count; i++) samples[at + i] += more[from + i];
  }
}

/** One of them. Its file is opened when its turn comes. */
class Sound {
  job = null;
  piece = null;
  used = 0; // of the piece
  over = false;

  constructor(ff, sound, edit, fromUs) {
    Object.assign(this, { ff, sound });
    const { startUs, atUs } = sound;
    const beginUs = Math.max(atUs, fromUs);
    const endUs = soundEndUs(sound, edit);
    this.at = samplesIn(beginUs - fromUs);
    this.until = samplesIn(endUs - fromUs);
    this.how = {
      parts: [{ startUs: startUs + beginUs - atUs, endUs: startUs + endUs - atUs, speed: 1 }], video: false, audio: true, decodeOutside: false, encodeOutside: true,
      cutShort: sound.cutShort, width: 0, height: 0, fpsNum: 0, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: soundFilters(sound, edit, beginUs),
    };
  }

  /** The next piece, or null at the end. */
  pull() {
    this.job ??= this.ff.openJob(this.sound.blob, null, this.how);
    for (;;) {
      const piece = this.job.pullSound();
      if (piece !== null) return piece || null;
      this.job.step();
    }
  }

  /** Adds it to `out`, whose first sample is number `from`. Each call goes on where the one before ended. */
  addTo(out, from) {
    const end = Math.min(this.until, from + out[0].length);
    try {
      for (let i = Math.max(this.at, from); i < end && !this.over; ) {
        if (this.piece === null || this.used === this.piece[0].length) {
          this.piece = this.pull();
          this.used = 0;
          this.over = this.piece === null;
          continue;
        }
        const count = Math.min(end - i, this.piece[0].length - this.used);
        add(out, i - from, this.piece, this.used, count);
        this.used += count;
        i += count;
      }
    } catch (error) {
      throw Object.assign(error, { sound: this.sound.index, input: undefined }); // no file of the video is at fault
    }
    if (this.over || end === this.until) this.close();
  }

  close() {
    this.over = true;
    this.piece = null;
    this.job?.close();
    this.job = null;
  }
}

/** Keeps what goes through it at `LOUDEST` at most. */
class Limiter {
  gain = 1; // of the last sample given

  /** Turns down the first `count` samples of `sides`, which hold the `AHEAD` that follow as well, but at the end of all. */
  turn(sides, count) {
    const [left, right] = sides;
    const gains = new Float32Array(left.length);
    let next = 1;
    for (let i = left.length - 1; i >= 0; i--) {
      const peak = Math.max(Math.abs(left[i]), Math.abs(right[i]));
      gains[i] = next = Math.min(1, next + 1 / AHEAD, peak > LOUDEST ? LOUDEST / peak : 1);
    }
    for (let i = 0; i < count; i++) {
      this.gain = Math.min(gains[i], this.gain + 1 / BACK);
      if (this.gain < 1) for (const side of sides) side[i] *= this.gain;
    }
  }
}

/** The video's own sound with the others, from `fromUs` in the edited video to its end. */
export class Mix {
  made = 0; // samples given
  came = 0; // samples of the video's own sound that came
  own = []; // those of its pieces that are not used up
  ended = false; // no more of its own sound comes
  mixed = [new Float32Array(0), new Float32Array(0)]; // beyond `made`, not given yet
  limiter = new Limiter();

  constructor(ff, sounds, edit, fromUs = 0) {
    this.fromUs = fromUs;
    this.total = samplesIn(lengthUs(edit) - fromUs);
    this.sounds = sounds.map((sound) => new Sound(ff, sound, edit, fromUs));
  }

  get untilUs() {
    return this.fromUs + (this.made * 1e6) / SOUND_RATE;
  }

  get done() {
    return this.made >= this.total;
  }

  /** Takes on what `job.pullSound` gave of the video's own sound; false: it is over. */
  take(piece) {
    if (piece === false) {
      this.ended = true;
      return;
    }
    this.own.push({ at: this.came, piece });
    this.came += piece[0].length;
  }

  /**
   * The next tenth of a second for two sides, or null where there is no more yet. Up to `silentUs` the video's own sound
   * is taken for silent where it did not come; what comes of it later for that time is left out.
   */
  next(silentUs) {
    const until = Math.min(this.total, Math.max(this.came, samplesIn(silentUs - this.fromUs)));
    const count = Math.min(CHUNK, this.total - this.made);
    const end = Math.min(this.total, this.made + count + AHEAD);
    if (count <= 0 || end > until) return null;
    const from = this.made + this.mixed[0].length;
    const out = this.mixed.map((side) => {
      const longer = new Float32Array(end - this.made);
      longer.set(side);
      return longer;
    });
    const added = out.map((side) => side.subarray(from - this.made));
    for (const { at, piece } of this.own) {
      const [first, last] = [Math.max(at, from), Math.min(at + piece[0].length, end)];
      if (first < last) add(added, first - from, piece, first - at, last - first);
    }
    this.own = this.own.filter(({ at, piece }) => at + piece[0].length > end);
    if (end > from) for (const sound of this.sounds) if (!sound.over) sound.addTo(added, from);
    this.mixed = out.map((side) => side.slice(count));
    this.limiter.turn(out, count);
    this.made += count;
    return out.map((side) => side.slice(0, count));
  }

  close() {
    for (const sound of this.sounds) sound.close();
  }
}

/**
 * The mix that the sound of `edit` has to go through from `fromUs` on, or null: with nothing laid under it and no volume
 * above 1 it cannot get too loud, and FFmpeg does it alone. `hasSound`: whether the video has some of its own.
 */
export function mixFor(ff, sounds, edit, hasSound, fromUs = 0) {
  const others = heard(sounds, edit, fromUs);
  return others.length > 0 || (hasSound && isRaised(edit)) ? new Mix(ff, others, edit, fromUs) : null;
}
