// Sounds laid under the edited video, and its own where that is made louder. What plays and an export go through here, so
// that both sound alike.

import { makeSilentWavBlob } from './denoise.js';
import { isRaised, lengthUs, SOUND_RATE, soundEndUs, soundFilters } from './edit.js';

const CHUNK = SOUND_RATE / 10;
// Together they can be louder than a file or a loudspeaker takes, which would crackle. Such a moment is made quieter as a
// whole: the volume is down before it comes, and up again after it, both slowly enough not to be heard as a click.
const LOUDEST = 10 ** (-3 / 20); // -3 dB, since AAC gives peaks back up to that much higher than it got them
const AHEAD = SOUND_RATE / 200; // from full volume to none, in samples
const BACK = SOUND_RATE / 5; // and from none to full
const samplesIn = (us) => Math.round((us * SOUND_RATE) / 1e6);

// Speech-triggered music ducking: 20 ms sliding-window RMS detector (-34 dBFS open / -37 dBFS close hysteresis),
// -12 dB attenuation, 35 ms attack, 350 ms hold (bridges inter-word pauses without pumping), 400 ms release.
// Hysteresis prevents pumping when background noise hovers around -35 dBFS. Because a signal staying strictly between
// -37 and -34 dBFS remembers its prior state, playback warmup runs two bracketing envelopes (un-ducked and
// already-ducked) over widening spans until they converge or reach t = 0.
export const DUCK_WARMUP_SPANS_US = [1_000_000, 4_000_000, 16_000_000, 64_000_000];
const DUCK_WIN = Math.round(SOUND_RATE * 0.02);
const DUCK_OPEN = DUCK_WIN * 10 ** (-34 / 10);
const DUCK_CLOSE = DUCK_WIN * 10 ** (-37 / 10);
const DUCK_DB = 12;
const DUCK_ATTACK = DUCK_DB / (SOUND_RATE * 0.035);
const DUCK_HOLD = Math.round(SOUND_RATE * 0.35);
const DUCK_RELEASE = DUCK_DB / (SOUND_RATE * 0.4);
const LN10_20 = Math.LN10 / 20;

/** Those of `sounds` that are heard in the edited video from `fromUs` on. */
export const heard = (sounds, edit, fromUs = 0) => sounds.filter((s) => samplesIn(soundEndUs(s, edit) - fromUs) > samplesIn(Math.max(s.atUs, fromUs) - fromUs));

/** Adds `count` samples of `piece` to both sides of `out`; a single channel is heard on both, as browsers play it. */
function add(out, at, piece, from, count, gains = null) {
  for (const [side, samples] of out.entries()) {
    const more = piece[side] ?? piece[0];
    if (gains === null) for (let i = 0; i < count; i++) samples[at + i] += more[from + i];
    else for (let i = 0; i < count; i++) samples[at + i] += more[from + i] * gains[at + i];
  }
}

/** Envelope follower on the video's own sound that lowers music tracks marked `duck: true` while speech is present. */
export class Duck {
  ring = new Float32Array(DUCK_WIN);
  pos = 0;
  sum = 0;
  active = false;
  hold = 0;
  attDb = 0;

  /** Upper-bound starting state for bracketing warmup (`hold` includes `DUCK_WIN` while the initial 20 ms window fills). */
  static ducked() {
    const duck = new Duck();
    duck.active = true;
    duck.hold = DUCK_HOLD + DUCK_WIN;
    duck.attDb = -DUCK_DB;
    return duck;
  }

  /** Whether two envelopes fed the same pre-roll have converged to the same ducking state. */
  matches(other) {
    return this.active === other.active && this.hold === other.hold && Math.abs(this.attDb - other.attDb) < 1e-4;
  }

  /** Copies the warmed envelope state from `other`. */
  copyFrom(other) {
    this.ring.set(other.ring);
    this.pos = other.pos;
    this.sum = other.sum;
    this.active = other.active;
    this.hold = other.hold;
    this.attDb = other.attDb;
  }

  /** Advances through `count` samples of `(left, right)`, writing linear gains into `out` when non-null. */
  step(left, right, count, out = null) {
    const { ring } = this;
    let { pos, sum, active, hold, attDb } = this;
    for (let i = 0; i < count; i++) {
      const l = left[i];
      const r = right[i];
      const lp = l * l;
      const rp = r * r;
      const p = lp > rp ? lp : rp;
      sum += p - ring[pos];
      ring[pos] = p;
      if (++pos === DUCK_WIN) pos = 0;
      if (sum < 0) sum = 0;
      if (sum >= DUCK_OPEN || (active && sum >= DUCK_CLOSE)) {
        active = true;
        hold = hold > DUCK_HOLD ? hold - 1 : DUCK_HOLD;
      } else if (hold > 0) {
        hold--;
      } else {
        active = false;
      }
      if (active) attDb = attDb > -DUCK_DB ? Math.max(-DUCK_DB, attDb - DUCK_ATTACK) : -DUCK_DB;
      else if (attDb < 0) attDb = Math.min(0, attDb + DUCK_RELEASE);
      if (out !== null) out[i] = attDb === 0 ? 1 : Math.exp(attDb * LN10_20);
    }
    // Re-sum the 960-slot ring once per chunk so floating-point cancellation never drifts on long files.
    let exact = 0;
    for (let i = 0; i < DUCK_WIN; i++) exact += ring[i];
    this.pos = pos;
    this.sum = exact;
    this.active = active;
    this.hold = hold;
    this.attDb = attDb;
  }

  /** Warms the envelope with `count` samples of the video's own sound preceding `fromUs`. */
  warm(piece, count = piece[0].length) {
    if (count > 0) this.step(piece[0], piece[1] ?? piece[0], count, null);
  }

  /** Advances the envelope through `count` silent samples (when warmup audio ends before `fromUs`). */
  warmSilence(count) {
    if (count <= 0) return;
    const zeros = new Float32Array(Math.min(count, CHUNK));
    for (let left = count; left > 0; ) {
      const n = Math.min(left, zeros.length);
      this.step(zeros, zeros, n, null);
      left -= n;
    }
  }

  /** Returns per-sample linear gains for `sides` (the video's own sound before any added tracks). */
  gains(sides) {
    const out = new Float32Array(sides[0].length);
    this.step(sides[0], sides[1] ?? sides[0], out.length, out);
    return out;
  }
}

/** One of them. Its file is opened when its turn comes. */
export class Sound {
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
  addTo(out, from, gains = null) {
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
        add(out, i - from, this.piece, this.used, count, gains);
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

  constructor(ff, sounds, edit, fromUs = 0) {
    this.fromUs = fromUs;
    this.total = samplesIn(lengthUs(edit) - fromUs);
    this.sounds = sounds.map((sound) => new Sound(ff, sound, edit, fromUs));
    this.duck = sounds.some((sound) => sound.duck) ? new Duck() : null;
    this.limiter = sounds.length > 0 || isRaised(edit) ? new Limiter() : null;
  }

  get needsWarmup() {
    return this.duck !== null;
  }

  /** Replaces the ducking envelope state with the converged warmup envelope. */
  setDuck(duck) {
    this.duck?.copyFrom(duck);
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
    const end = Math.min(this.total, this.made + count + (this.limiter !== null ? AHEAD : 0));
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
    if (end > from) {
      for (const sound of this.sounds) if (!sound.over && sound.sound.speech) sound.addTo(added, from, null);
      const gains = this.duck !== null ? this.duck.gains(added) : null;
      for (const sound of this.sounds) if (!sound.over && !sound.sound.speech) sound.addTo(added, from, sound.sound.duck ? gains : null);
    }
    this.mixed = out.map((side) => side.slice(count));
    this.limiter?.turn(out, count);
    this.made += count;
    return out.map((side) => side.slice(0, count));
  }

  close() {
    for (const sound of this.sounds) sound.close();
  }
}

/** Which extra sounds to mix. An empty list mixes just the film, null needs no mixer. */
export function soundsToMix(sounds, edit, hasSound, fromUs = 0) {
  const others = heard(sounds, edit, fromUs);
  return others.length > 0 || (hasSound && (isRaised(edit) || edit.denoise)) ? others : null;
}

/**
 * The mix that the sound of `edit` has to go through from `fromUs` on, or null: with nothing laid under it, no denoise,
 * and no volume above 1 it cannot get too loud, and FFmpeg does it alone. `hasSound`: whether the video has some of its own.
 */
export function mixFor(ff, sounds, edit, hasSound, fromUs = 0) {
  const others = soundsToMix(sounds, edit, hasSound, fromUs);
  return others === null ? null : new Mix(ff, others, edit, fromUs);
}

/**
 * Opens an audio-only FFmpeg job over denoised WAV blobs for `sources` so `play` and `export` apply the exact same
 * `parts`, speed, `keepPitch`, `volume`, and fades to the denoised track while video stays on its original stream.
 */
export function openDenoisedSound(ff, sources, parts, joined, edit, audioFiltersStr) {
  if (!edit.denoise || !sources.some((s) => s.denoisedBlob)) return null;
  const soundInputs = sources.map((s) => {
    if (s.denoisedBlob) return { blob: s.denoisedBlob, decodeOutside: false, sound: true, cutShort: false };
    if (s.info?.audio !== null) return { blob: s.blob, decodeOutside: false, sound: true, cutShort: false };
    // Silent input in a joined reel: supply a virtual zero-filled WAV so C streams silence in chunks instead of dumping it all at once.
    return { blob: makeSilentWavBlob(s.info?.durationUs ?? 0), decodeOutside: false, sound: true, cutShort: false };
  });
  const audioParts = parts.map((p) => ({
    startUs: p.startUs,
    endUs: p.endUs,
    speed: p.speed,
    keepPitch: p.keepPitch,
    input: p.input ?? 0,
    audioFilters: p.audioFilters ?? '',
    videoFilters: '',
    colourFilters: '',
    viewFilters: '',
  }));
  return ff.openJob(joined ? soundInputs : soundInputs[0].blob, null, {
    parts: audioParts,
    joined,
    video: false,
    audio: true,
    decodeOutside: false,
    encodeOutside: true,
    cutShort: false,
    width: 0,
    height: 0,
    fpsNum: 0,
    fpsDen: 1,
    videoBitRate: 0,
    audioBitRate: 0,
    videoFilters: '',
    audioFilters: audioFiltersStr,
  });
}

/** Pulls the next chunk of 48 kHz Float32 planar audio from an audio-only job (or `false` at EOF). */
export function pullOwnSound(soundJob) {
  for (;;) {
    const piece = soundJob.pullSound();
    if (piece !== null) return piece;
    soundJob.step();
  }
}
