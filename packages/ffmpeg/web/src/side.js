// The second picture of each frame in a transition comes from a `Side`: a job and a decoder of its own, opened shortly
// before and closed behind its last frame. An export waits for each of its pictures. What plays never does, nor lets a
// side go before the sound or the first picture. What everything here keeps to:
// - which frames, which pictures and how much of each is said once, in `edit.js` (`entersOf`, `besideOf`, `joinOf`);
// - they are put together in two places only, `join_held` in C and `join.js`, by the same numbers, and before the images.

import { Painter } from './card.js';
import { FfmpegError, NO_PICTURE } from './ffmpeg.js';
import { besideEdit, besideOf, entersOf, fadedTo, framesUntil, frameStartUs, jobParts, joinOf, videoFilters } from './edit.js';
import { canvasSpace, Joiner } from './join.js';
import { framesOf, Timeline } from './timeline.js';
import { jobInputs, Pump } from './transcode.js';

/** The pictures of one stretch (see `besideOf`), in the numbers of the frames that they are for. */
class Side {
  wanted = -1; // the last frame that was asked for
  number = -1; // up to which frame the picture that came last is shown
  isFed = false;
  isClosed = false;
  isKept = false; // there is a picture for whoever cannot wait for the next one
  error = null;

  /** `keep`: takes on what the job gave last. With a `card` the pictures never go through the filters, and `paint` gives them. */
  constructor(ff, { first, end, part }, { input, index, joined, edit, size, scaler, signal, bell, card = null, giveWay = null, keep = null }) {
    const own = besideEdit(edit);
    Object.assign(this, { ff, first, end, index, bell, keep, size, edit: own, stream: input.stream });
    this.parts = jobParts(input.stream, { ...own, parts: [part] }, size, { scaler });
    this.isInside = input.decoder === null;
    this.job = ff.openJob(jobInputs([{ ...input, sound: false }]), null, {
      parts: this.parts, joined, video: true, audio: false, encodeOutside: true,
      width: size.width, height: size.height, fpsNum: size.fpsNum, fpsDen: size.fpsDen, videoBitRate: 0, audioBitRate: 0,
      videoFilters: videoFilters(own, size, { fromNumber: first }), audioFilters: '',
    });
    this.timeline = card && new Timeline({ parts: this.parts, edit: own, size, fromNumber: first });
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
      const f = this.job.pull();
      if (f === null) return false;
      if (f === false) throw new FfmpegError(NO_PICTURE, 'no picture could be decoded');
      this.number = f.number;
      if (this.number >= this.wanted) this.bell.ring();
      else if (this.keep) {
        this.keep(this.job);
        this.isKept = true;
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
        this.isKept = true;
      }
      if (this.number >= this.wanted) this.bell.ring();
    }
    return true;
  }

  /** The picture that came last as it is in frame `number`, which the card draws. */
  paint(number) {
    return this.painter.paint(this.edit, this.parts[0].of, this.size, fadedTo(this.edit, this.size, number));
  }

  /** Has the one of frame `number` made, and says whether it is there: then it is what the job gave last. */
  at(number) {
    if (this.error !== null) throw this.error;
    if (number > this.wanted) {
      this.wanted = number;
      // Where FFmpeg decodes, it leaves out by itself what would come too late.
      if (this.keep !== null && this.isInside) this.job.hurry(number > this.number + 1 ? frameStartUs(this.size, number) - frameStartUs(this.size, this.first) : null, false);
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
// At most the two of a cut.
const MOST_OPEN = 2;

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
    this.stretches = besideOf(edit, size, fromNumber);
    this.number = this.enters.length === 0 ? null : Math.max(this.enters[0].first, fromNumber); // the frame that is joined next
    this.joiner = played?.card ? new Joiner(size, canvasSpace(stream, joined)) : null;
  }

  /** Has the filters of `job` wait for the first of them. */
  begin(job) {
    this.job = job;
    if (this.number !== null) job.join(null, null, this.number);
  }

  /** Whether frame `number` is made of two pictures, or of one and a colour. */
  isJoined(number) {
    return this.enters.some(({ first, end }) => number >= first && number < end);
  }

  /** Has the picture for frame `number` made; whether it is there. */
  at(stretch, number) {
    if (stretch.isLost) return false;
    const index = this.ofPart(stretch.part);
    try {
      let side = this.open.get(stretch);
      if (side === undefined) {
        const { ff, inputs, joined, edit, size, signal, bell, played } = this;
        const { card = null, scaler, giveWay = null } = played ?? {};
        const keep = played !== null && card === null ? (job) => this.job.keep(job) : null;
        side = new Side(ff, stretch, { input: inputs[index], index, joined, edit, size, scaler, signal, bell, card, giveWay, keep });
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
    while (this.stretches.length > 0 && this.stretches[0].end <= number) this.leave(this.stretches.shift());
  }

  /** Opens what is needed soon, where the result is made or played up to `us`. */
  lookAhead(us) {
    const until = framesUntil(this.size, us + (this.played ? PLAY_AHEAD_US : AHEAD_US));
    for (const stretch of this.stretches.slice(0, MOST_OPEN)) {
      if (stretch.first <= until && !this.open.has(stretch) && this.open.size + this.closing.size < MOST_OPEN) this.at(stretch, stretch.first);
    }
  }

  /** `{ how, side }` for frame `number`, `how` as `joinOf` gives it: null where it is shown alone. `side` is null for a colour. Null while it is waited for. */
  take(number) {
    const taken = this.find(number);
    this.isWaiting = taken === null;
    return taken;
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
    const [stretch] = this.stretches;
    if (stretch !== undefined && this.isJoined(number + 1)) this.at(stretch, number + 1);
  }

  /** Joins the picture that waits in the filters of the job with the other one of its frame; false while that is not there. */
  join() {
    const { number, job } = this;
    const taken = this.take(number);
    if (taken === null) return false;
    const { how, side } = taken;
    const [enter, another] = this.enters;
    const next = number + 1 < enter.end ? number + 1 : (another?.first ?? null);
    // The job keeps the one before for as long as the frames follow each other.
    job.join(side?.isThere ? side.job : null, how, next);
    if (side !== null) side.isKept = this.played !== null;
    this.number = next;
    this.goOn(number);
    return true;
  }

  /** Frame `number` by the graphics card, of which `paint` draws what is played; null while the other picture is not there. */
  draw(number, paint) {
    this.pass(number);
    const taken = this.take(number);
    if (taken === null) return null;
    const { how, side } = taken;
    const picture = paint();
    if (how === null) return picture;
    let beside = null;
    try {
      beside = side?.paint(number) ?? null;
    } catch (error) {
      picture.close();
      throw error;
    }
    const joined = this.joiner.join(picture, beside, how);
    this.goOn(number);
    return joined;
  }

  async close() {
    for (const stretch of [...this.open.keys()]) this.leave(stretch);
    await Promise.all(this.closing);
  }
}
