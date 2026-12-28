// The second picture of each frame in a transition, and the picture in the picture, come from a `Side`: a job and a decoder of
// its own, opened shortly before and closed behind its last frame. An export waits for each of its pictures. What plays never does, nor lets a
// side go before the sound or the first picture. What everything here keeps to:
// - which frames, which pictures and how much of each is said once, in `edit.js` (`entersOf`, `besideOf`, `joinOf`, `oversOf`);
// - they are put together in two places only, `join_held` and `cover_held` in C and `join.js`, by the same numbers: first a
//   transition, then the picture in the picture, then the images.

import { Painter } from './card.js';
import { FfmpegError, NO_PICTURE } from './ffmpeg.js';
import { besideEdit, besideOf, coversAt, entersOf, fadedTo, framesUntil, frameStartUs, jobCovers, jobParts, jobViews, joinOf, oversOf, videoFilters } from './edit.js';
import { allOf, canvasSpace, Joiner } from './join.js';
import { framesOf, Timeline } from './timeline.js';
import { jobInputs, Pump } from './transcode.js';

/** The pictures of one stretch (see `besideOf` and `oversOf`), in the numbers of the frames that they are for. */
class Side {
  wanted = -1; // the last frame that was asked for
  number = -1; // up to which frame the picture that came last is shown
  isFed = false;
  isClosed = false;
  isKept = false; // there is a picture for whoever cannot wait for the next one
  keptNumber = -1; // the frame that FFmpeg made it for
  error = null;

  /** `keep`: takes on what the job gave last. With a `card` the pictures never go through the filters, and `paint` gives them. */
  constructor(ff, { first, end, part, edit, size }, { input, index, joined, scaler, signal, bell, card = null, giveWay = null, keep = null }) {
    Object.assign(this, { ff, first, end, index, bell, keep, size, edit, stream: input.stream });
    this.parts = jobParts(input.stream, { ...edit, parts: [part] }, size, { scaler });
    this.isInside = input.decoder === null;
    this.job = ff.openJob(jobInputs([{ ...input, sound: false }]), null, {
      parts: this.parts, joined, video: true, audio: false, encodeOutside: true,
      width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen, videoBitRate: 0, audioBitRate: 0,
      videoFilters: videoFilters(edit, size, { fromNumber: first }), audioFilters: '', views: card === null ? jobViews(edit, size, first, end, input.stream) : [],
      covers: card === null ? jobCovers(input.stream, edit, this.parts) : [],
    });
    this.timeline = card && new Timeline({ parts: this.parts, edit, size, fromNumber: first });
    this.painter = card && new Painter(card);
    const frameOf = framesOf(this.parts, size);
    this.pump = new Pump(ff, this.job, {
      inputs: [input], fps: size.fpsNum / size.fpsDen, signal, parts: this.parts, timeline: this.timeline, giveWay,
      move: async () => !this.pull(),
      // What plays has no use for those before the one that it asks for.
      frameOf: keep === null && card === null ? frameOf : (i, us) => Math.max(frameOf(i, us), this.wanted - first),
    });
    this.running = this.pump.run().then(() => {
      this.isFed = true;
    }, (error) => {
      this.error = error;
    }).finally(bell.ring);
  }

  /** Whether the picture of the frame that was asked for is there. */
  pull() {
    return this.timeline === null ? this.pullFiltered() : this.pullDecoded();
  }

  pullFiltered() {
    while (this.number < this.wanted) {
      const f = this.job.pull(this.keep === null ? 0 : this.wanted - this.first);
      if (f === null) return false;
      if (f === false) throw new FfmpegError(NO_PICTURE, 'no picture could be decoded');
      this.number = f.number;
      if (this.number >= this.wanted) this.bell.ring();
      else if (this.keep && !f.isLeftOut) { // which is that of another frame once more
        this.keep(this.job);
        Object.assign(this, { isKept: true, keptNumber: f.number });
      }
    }
    return true;
  }

  pullDecoded() {
    const { painter, timeline } = this;
    while (this.number < this.wanted) {
      if (painter.card.isBusy) return false;
      const next = timeline.take(this.wanted);
      if (next === null && timeline.isDone) throw new FfmpegError(NO_PICTURE, 'no picture could be decoded');
      if (next === null) return false;
      this.number = next.until - 1;
      if (next.isNew) {
        painter.load(next.picture, this.stream);
        next.picture.close(); // the decoder has only a few
        this.covers = coversAt(this.edit, this.parts[0].of, next.times);
        this.isKept = true;
      }
      if (this.number >= this.wanted) this.bell.ring();
    }
    return true;
  }

  /** The picture that came last as it is in frame `number`, which the card draws. */
  paint(number) {
    return this.painter.paint(this.edit, this.parts[0].of, this.size, fadedTo(this.edit, this.size, number), { view: this.timeline.viewOf(number), covers: this.covers });
  }

  /** Has the one of frame `number` made, and says whether it is there: then it is what the job gave last. */
  at(number) {
    if (this.error !== null) throw this.error;
    if (number > this.wanted) {
      this.wanted = number;
      // Where FFmpeg decodes, it leaves out by itself what would come too late.
      if (this.keep !== null && this.isInside) this.job.hurry(number > this.number + 1 ? frameStartUs(this.size, number) - frameStartUs(this.size, this.first) : null);
      this.pump.bell.ring();
    }
    return this.isFed || this.timeline !== null ? this.pull() : this.number >= number;
  }

  async close() {
    if (this.isClosed) return;
    this.isClosed = true;
    // Whoever copies a picture into the memory of the job has to be done first.
    this.pump.fail(new Error('closed'));
    await this.running;
    try {
      this.pump.close();
      this.painter?.close();
    } finally {
      this.job.close();
    }
  }
}

// So long before a transition begins the job for its first pictures is opened: for an export, and for what plays, which
// cannot wait while a decoder comes from a key picture seconds before.
const AHEAD_US = 1_000_000;
const PLAY_AHEAD_US = 3_000_000;
// At most the two of a cut, and one that lies on them.
const MOST_OPEN = 3;

/**
 * All of them for a job. `inputs`, `ofPart` and `joined` are as `inputsOf` gives them; the `bell` rings when one has come.
 * `played`, of what plays: `{ card, scaler, giveWay, isPatient(number) }`, where `card` is null when FFmpeg makes the
 * pictures, `giveWay` lets everything else go first, and `isPatient` says whether there still is time to wait.
 */
export class Sides {
  open = new Map(); // stretch -> Side
  closing = new Set(); // what waits for those that are not needed any more
  isWaiting = false; // a frame has only one of its two pictures

  constructor(ff, { inputs, ofPart, joined, stream, edit, size, signal, bell, fromNumber = 0, played = null }) {
    Object.assign(this, { ff, inputs, ofPart, joined, edit, size, signal, bell, played });
    this.enters = entersOf(edit, size).filter(({ end }) => end > fromNumber);
    const beside = besideEdit(edit);
    this.whole = beside; // which has the fades of the whole alone
    this.stretches = besideOf(edit, size, fromNumber, played?.cuts).map((stretch) => ({ ...stretch, edit: beside, size }));
    this.overs = oversOf(edit, size, fromNumber, played?.cuts);
    this.number = this.nextFrom(fromNumber); // the frame that is joined next
    this.joiner = played?.card ? new Joiner(size, canvasSpace(stream, joined)) : null;
  }

  /** The first frame from `number` on that is made of more than one picture, or null. */
  nextFrom(number) {
    const next = [...this.enters, ...this.overs].reduce((least, { first, end }) => (end > number ? Math.min(least, Math.max(first, number)) : least), Infinity);
    return next === Infinity ? null : next;
  }

  /** Has the filters of `job` wait for the first of them. */
  begin(job) {
    this.job = job;
    if (this.number !== null) job.join(null, null, this.number);
  }

  /** Whether frame `number` is made of more than one picture, or of one and a colour. */
  isJoined(number) {
    return [this.enters, this.overs].some((all) => all.some(({ first, end }) => number >= first && number < end));
  }

  /** Has the picture for frame `number` made; whether it is there. */
  at(stretch, number) {
    if (stretch.isLost) return false;
    const index = this.ofPart(stretch.part);
    try {
      let side = this.open.get(stretch);
      if (side === undefined) {
        const { ff, inputs, joined, signal, bell, played } = this;
        const { card = null, scaler, giveWay = null } = played ?? {};
        const keep = played !== null && card === null ? (job) => (stretch.how ? this.job.keepAbove(job) : this.job.keep(job)) : null;
        if (stretch.resolve) stretch.part = stretch.resolve();
        side = new Side(ff, stretch, { input: inputs[index], index, joined, scaler, signal, bell, card, giveWay, keep });
        this.open.set(stretch, side);
      }
      return side.at(number);
    } catch (error) {
      // What the browser failed at is done again without it, as with what is played; else that goes on alone.
      if (this.played !== null && !error.outside && error !== this.signal?.reason) {
        stretch.isLost = true;
        return false;
      }
      error.input = index; // the job of the side has but one
      throw error;
    }
  }

  /** What goes wrong here is nobody's: all pictures of it are made by then. */
  leave(stretch) {
    const side = this.open.get(stretch);
    if (side === undefined) return;
    this.open.delete(stretch);
    const closed = side.close().catch(() => {}).finally(() => {
      this.closing.delete(closed);
      this.bell.ring();
    });
    this.closing.add(closed);
  }

  /** Lets go of what only frames before `number` needed. */
  pass(number) {
    while (this.enters.length > 0 && this.enters[0].end <= number) this.enters.shift();
    for (const all of [this.stretches, this.overs]) while (all.length > 0 && all[0].end <= number) this.leave(all.shift());
  }

  /** Opens what is needed soon, where the result is made or played up to `us`. */
  lookAhead(us) {
    const until = framesUntil(this.size, us + (this.played ? PLAY_AHEAD_US : AHEAD_US));
    const most = this.overs.length > 0 ? MOST_OPEN : MOST_OPEN - 1;
    for (const stretch of [...this.stretches.slice(0, 2), ...this.overs.slice(0, 2)].sort((a, b) => a.first - b.first)) {
      if (stretch.first <= until && !this.open.has(stretch) && this.open.size + this.closing.size < most) this.at(stretch, stretch.first);
    }
  }

  /**
   * `{ how, side, over, light }` for frame `number`, `how` as `joinOf` gives it: null where there is no transition. `side` is null
   * for a colour. `over` is what lies on it, or null, and that has as much `light` as a fade of the whole leaves. Null while one
   * of them is waited for.
   */
  take(number) {
    const [joined, over] = [this.find(number), this.findOver(number)]; // both, so that both are made meanwhile
    this.isWaiting = joined === null || over === undefined;
    return this.isWaiting ? null : { ...joined, over, light: over && fadedTo(this.whole, this.size, number) };
  }

  /** The picture that lies on frame `number`: null for none, undefined while it is waited for. */
  findOver(number) {
    const [stretch] = this.overs;
    if (stretch === undefined || number < stretch.first) return null;
    const isThere = this.at(stretch, number);
    if (!isThere && !stretch.isLost && (this.played === null || this.played.isPatient(number))) return undefined;
    const side = this.open.get(stretch) ?? null;
    if (!isThere && !side?.isKept) return null;
    // On its way each picture is made for one frame alone, and one that is kept has to lie where it did. The card makes the last one anew.
    const isMade = this.played?.card || isThere;
    return Object.assign(side, { isThere, how: stretch.how(isMade ? number : side.keptNumber) });
  }

  find(number) {
    const [enter] = this.enters;
    if (enter === undefined || number < enter.first) return { how: null, side: null };
    const how = joinOf(enter, number, this.size, fadedTo(this.edit, this.size, number));
    if (how.colour !== null) return { how, side: null };
    const [stretch] = this.stretches;
    const isThere = this.at(stretch, number);
    if (!isThere && !stretch.isLost && (this.played === null || this.played.isPatient(number))) return null;
    const side = this.open.get(stretch) ?? null;
    // Else the last one stays, or that of the part which is played is alone, until there is one.
    if (!isThere && !side?.isKept) return { how: null, side: null };
    return { how, side: Object.assign(side, { isThere }) };
  }

  /** After frame `number`: has the one for the next made. */
  goOn(number) {
    this.pass(number + 1);
    for (const [stretch] of [this.stretches, this.overs]) {
      if (stretch !== undefined && number + 1 >= stretch.first) this.at(stretch, number + 1);
    }
  }

  /** Joins the picture that waits in the filters of the job with the others of its frame; false while they are not there. */
  join() {
    const { number, job } = this;
    const taken = this.take(number);
    if (taken === null) return false;
    const { how, side, over, light } = taken;
    const next = this.nextFrom(number + 1);
    if (over !== null) job.cover(over.isThere ? over.job : null, { ...over.how, light });
    // The job keeps those before for as long as the frames follow each other.
    job.join(side?.isThere ? side.job : null, how, next);
    for (const one of [side, over]) {
      if (one === null) continue;
      one.isKept = this.played !== null;
      if (one.isThere) one.keptNumber = one.number;
    }
    this.number = next;
    this.goOn(number);
    return true;
  }

  /** The promise of frame `number` by the graphics card, of which `paint` draws what is played; null while another picture of it is not there. */
  draw(number, paint) {
    this.pass(number);
    const taken = this.take(number);
    return taken && this.drawn(number, paint, taken);
  }

  async drawn(number, paint, { how, side, over, light }) {
    // All are drawn before any is waited for.
    const [played, beside, above] = [paint, () => side?.paint(number) ?? null, () => over?.paint(number) ?? null].map(async (one) => one());
    const joined = how === null ? played : allOf([played, beside]).then((both) => this.joiner.join(...both, how));
    const picture = await (over === null ? joined : allOf([joined, above]).then((both) => this.joiner.cover(...both, { ...over.how, light })));
    try {
      this.goOn(number);
      return picture;
    } catch (error) {
      picture.close(); // nobody else knows of it
      throw error;
    }
  }

  async close() {
    for (const stretch of [...this.open.keys()]) this.leave(stretch);
    await Promise.all(this.closing);
    this.joiner?.close();
  }
}
