// Which pictures are made at all as a video plays, when there is no time for each.

export const AHEAD_US = 500_000; // made before it is due
// While there is less sound than this in hand, nothing is done but making more of it.
const SHORT_US = 400_000;
// And with less than this no picture is waited for: those left of a part are given up, and FFmpeg goes on with the
// next key picture.
const HARDLY_US = 200_000;
// A decoder that is this late goes on with the next key picture, else it would be ever later.
const BEHIND_US = 500_000;
// Where no key picture has come for this long to go on with, the clock waits for one that is this late. Without that it
// would be ever later, and those of the end never be seen.
const TOO_LATE_US = 1_000_000;
const KEYS_APART_US = 2_000_000;
// But not for a decoder that has given nothing for so long.
const STUCK_MS = 2000;
// The most that a picture is begun ahead of when it is due, on devices that take long for one.
const MOST_EARLY_US = 400_000;
// So often is a picture made though it is late: else a device that is always late showed none. Two a second still look
// like something that moves, and take little from the sound.
const LATE_MS = 500;
// So many packets are enough for a decoder of the browser to have work: what it made of more would only take memory.
export const ENOUGH = 12;

/**
 * The sound comes first, and a picture is left out before it costs anything once the next one is due as well. `made`:
 * how far the `pictures` are, in the edited video, and `soundUntil()` the sound; `parts` those of the job, which begins at `fromUs`.
 * All of it only from when the clock runs, but for the pictures between the key picture and the first one of a part, of
 * which only the last is needed.
 */
export class Pace {
  kept = 0; // how many of the decoded pictures wait for the one behind them
  skipped = false; // pictures were left out since the last one for the filters
  part = 0;
  costMs = 0; // of a picture
  costs = []; // of the last few that FFmpeg decoded
  madeAt = 0; // when the last one was, by the clock of the worker
  owed = []; // when those that the decoder still has are due
  gaveAt = 0; // when it last gave one
  cleanUs = 0; // where the last key picture was with which it could go on
  held = false; // the clock is to wait for the decoder

  /** `passed(us)`: the picture that begins at `us` of its file is left out. */
  constructor({ job, parts, fromUs, playhead, made, hasRoom, lacksPictures, needsOnlySound, isOutside, passed = () => {} }) {
    Object.assign(this, { job, playhead, made, hasRoom, lacksPictures, needsOnlySound, isOutside, fromUs, passed });
    let at = fromUs;
    this.parts = parts.map(({ startUs, endUs, speed, untilUs = endUs }) => {
      const part = { startUs, untilUs, speed, atUs: at };
      at += (endUs - startUs) / speed;
      return part;
    });
    this.readUs = fromUs;
  }

  /** When a moment of the file is shown in the edited video. */
  at(us) {
    const { startUs, speed, atUs } = this.parts[this.part];
    return atUs + (us - startUs) / speed;
  }

  get speed() {
    return this.parts[this.part].speed;
  }

  get lateUs() {
    return this.playhead.us + Math.min(MOST_EARLY_US, this.costMs * 2000); // the filters give a picture when the next is in
  }

  /** What FFmpeg usually takes for a picture. One during which the device was busy with something else says nothing about the next. */
  get usualUs() {
    const ms = [...this.costs].sort((a, b) => a - b)[this.costs.length >> 1] ?? 0;
    return Math.min(MOST_EARLY_US, ms * 1000);
  }

  get soundInHandUs() {
    return this.made.soundUntil() - this.playhead.us;
  }

  /** Whether the input has to be read on for the sound, whatever there still is to do. */
  isShort() {
    return this.soundInHandUs < SHORT_US;
  }

  /** Whether the pictures that a decoder still has are to be given up, at the end of a part. */
  isLost() {
    return this.playhead.moving && !this.playhead.waits && this.soundInHandUs < HARDLY_US && this.isShort();
  }

  /**
   * How late the next picture of the decoder is by now; below 0 where it is not. Those before the part only lead up to
   * the first one that is shown, which is due where the part begins.
   */
  get behindUs() {
    return this.playhead.us - Math.max(this.parts[this.part].atUs, Math.min(...this.owed, Infinity));
  }

  isBehind() {
    return (this.playhead.moving || this.held) && this.behindUs > BEHIND_US;
  }

  get isStuck() {
    return performance.now() - this.gaveAt >= STUCK_MS;
  }

  /** Decides on `held`; the decoder has `waiting` more to do. */
  look(waiting, compact = false) {
    const isAtWork = waiting > 0 && !this.isStuck;
    // On a phone the packets given to the decoder may be far behind those already read for sound.
    // Look for a clean restart among them before asking the clock to wait. No extra pictures go to the decoder.
    if (compact && isAtWork && this.isOutside && this.isBehind()) {
      const keyUs = this.job.hurry(null, { nearUs: this.playhead.us + AHEAD_US - this.fromUs });
      if (keyUs > 0) this.cleanUs = this.fromUs + keyUs;
    }
    const throughUs = compact ? Math.max(this.readUs, this.playhead.us) : this.readUs;
    if (this.held) this.held = isAtWork && this.behindUs > 0;
    else this.held = isAtWork && this.playhead.moving && this.behindUs > TOO_LATE_US && throughUs - this.cleanUs > KEYS_APART_US;
  }

  /** Whether a picture has to come now, however late it is. */
  isDue() {
    return performance.now() - this.madeAt >= LATE_MS;
  }

  /** Whether reading on comes before any picture. */
  soundFirst() {
    return this.isShort() && !(this.playhead.moving && this.isDue() && this.soundInHandUs > HARDLY_US);
  }

  /**
   * Whether the next step reads on for the sound alone. The packets of the pictures that lie before it in the file wait then: as a picture
   * each takes several MB. But a decoder of the browser first gets what keeps it at work; `inHand` is what it has and what it gave.
   */
  forSound(inHand, enough = ENOUGH) {
    if (this.needsOnlySound()) return true;
    // While FFmpeg decodes, even one overdue picture can take the rest of the sound in hand. Read on for sound
    // and let the compressed pictures wait. The browser can decode in the meantime.
    if (!this.isOutside) return this.isShort();
    if (!this.soundFirst()) return false;
    // A slow decoder needs to reach the next key picture in time to start over, or find that there is none and
    // tell the clock to wait. Keep reading pictures up to the usual half second ahead, never the whole audio gap. On a phone keep to its smaller queue even then.
    if (enough === ENOUGH && this.readUs < this.playhead.us + AHEAD_US && !this.isStuck && this.isBehind()) return false;
    return inHand >= enough;
  }

  /** Closes the decoded `pictures` that are not to be made; see Pump.settle for `rest`. */
  leaveOut(pictures, rest) {
    const { atUs, untilUs } = this.parts[this.part];
    let late = this.held ? Math.max(atUs, this.playhead.us) : atUs;
    if (this.playhead.moving) late = rest !== null && this.isShort() && !this.playhead.waits ? Infinity : Math.max(atUs, this.lateUs);
    while (pictures.length > 1 && this.at(pictures[1].timestamp) <= late && pictures[1].timestamp < untilUs) {
      this.passed(pictures[0].timestamp);
      pictures.shift().close();
      const us = this.at(pictures[0].timestamp);
      this.made.pictures.untilUs = Math.max(this.made.pictures.untilUs, us);
      this.skipped ||= us > atUs;
    }
  }

  /**
   * The next of the decoded `pictures` for the filters, or null when none is to be taken on now; the decoder has
   * `waiting` more to do.
   */
  pick(pictures, rest, waiting) {
    this.kept = 0;
    this.leaveOut(pictures, rest);
    if (pictures.length === 0) return null;
    const us = this.at(pictures[0].timestamp);
    if (pictures.length === 1 && rest !== 'one') {
      // Ahead of the part: perhaps another one follows that begins by then. Late already: the decoder, which only
      // gets on while nothing is made, may soon have a better one. It gets as long as a picture takes, no longer: one
      // that is slower than the film would else never have a picture in time.
      const isEarly = us < this.parts[this.part].atUs;
      const patienceMs = this.held ? LATE_MS : this.playhead.moving ? Math.min(LATE_MS, this.costMs) : 0;
      const isLate = us <= this.playhead.us && waiting > 0 && performance.now() - this.madeAt < patienceMs;
      if (isEarly || isLate) {
        this.kept = 1;
        return null;
      }
    }
    // One that is soon due, or ends what is, does not wait for room: the sound can be far ahead of what was made while
    // the decoder holds several long pictures, which then count as missing.
    return us < this.playhead.us + AHEAD_US || this.lacksPictures() || this.hasRoom() ? pictures.shift() : null;
  }

  took(ms) {
    this.costMs = this.costMs === 0 ? ms : this.costMs * 0.7 + ms * 0.3;
  }

  decoded(picture) {
    const atUs = this.at(picture.timestamp);
    this.owed = this.owed.filter((us) => us > atUs); // one that is damaged never comes
    this.gaveAt = performance.now();
  }

  restarted() {
    this.owed = [];
  }

  /** `isTaken`: the decoder took it on. */
  read({ ptsUs, clean }, isTaken) {
    const us = this.at(ptsUs);
    this.readUs = Math.max(this.readUs, us);
    if (clean) this.cleanUs = us;
    if (isTaken) this.owed.push(us);
  }

  /** Whether the browser decodes from now on. */
  reads(isOutside) {
    if (isOutside && !this.isOutside) this.job.hurry(null);
    this.isOutside = isOutside;
  }

  nextPart() {
    this.part++;
    this.owed = [];
  }

  // Where FFmpeg decodes, it leaves them out by itself.
  beforeStep() {
    if (this.isOutside) return;
    const { playhead, fromUs } = this;
    this.stepAt = performance.now();
    const isLate = playhead.moving && !this.isDue();
    const isPlayed = playhead.moving && !playhead.waits;
    const costUs = this.usualUs, lostUs = playhead.us + Math.min(MOST_EARLY_US, costUs * 2);
    // One that comes too late to be seen is only of use on the way to the next key picture.
    const leftUs = this.job.hurry(isLate ? this.lateUs - fromUs : null, {
      lostUs: isPlayed ? lostUs - fromUs : null, nearUs: lostUs + AHEAD_US - fromUs, costUs, skip: this.isLost(),
    });
    if (leftUs === 0) return;
    this.skipped = true;
    this.made.pictures.untilUs = Math.max(this.made.pictures.untilUs, fromUs + leftUs);
  }

  afterStep() {
    if (!this.isOutside) this.stepMs = performance.now() - this.stepAt;
  }

  /** A picture came out of the filters. */
  gave() {
    this.madeAt = performance.now();
    if (!this.isOutside && this.stepMs > 0) {
      this.took(this.stepMs);
      this.costs = [...this.costs.slice(-4), this.stepMs];
    }
    this.stepMs = 0;
  }
}
