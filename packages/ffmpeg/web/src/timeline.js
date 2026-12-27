// When each decoded picture is shown, for those that never go through FFmpeg's filters: what a job (push_video and
// show_before in native/pion_ffmpeg_web.c) and the `fps` filter do with their times, and only that.

import { LONG_US } from './cover.js';
import { CUT_NEAR_US, fadedTo, framesUntil, isSameView, viewsOf } from './edit.js';

const sped = (us, speed) => Math.round((us * 1e6) / Math.round(speed * 1e6));

/** `(part, us)`: the frame of the edited video that a picture of the part with that index begins in, at `us` of its file. */
export function framesOf(parts, size) {
  let atUs = 0;
  const begins = parts.map(({ startUs, endUs, speed }) => {
    const at = atUs;
    atUs += sped(endUs - startUs, speed);
    return at;
  });
  return (part, us) => framesUntil(size, begins[part] + sped(us - parts[part].startUs, parts[part].speed));
}

/**
 * Takes the pictures of each of `parts` in the order they are shown, which are its own from then on, and says which one
 * is on screen in which frame. `fromNumber` is the first frame, where the first part begins.
 */
export class Timeline {
  shown = []; // { picture, part, number, times }: on screen from that frame on, up to the one of the next
  before = null; // may be on screen where the part begins: the last that begins by then, else the first of all
  times = null; // of the picture that came last, `{ fromUs, untilUs }` in its file: the next one says until when
  begun = false; // the part has a picture
  shows = false; // and one of them is in `shown`, or was
  part = 0;
  atUs = 0; // where the part begins, counted from the first frame
  over = false;
  next = null; // the frame that `take` gives next, once a picture gave more than one

  /** `isJoined(number)`: that frame is made of two pictures, and so given by itself. */
  constructor({ parts, edit, size, fromNumber, isJoined = () => false }) {
    Object.assign(this, { parts, edit, size, fromNumber, isJoined, viewOf: viewsOf(edit, size) });
  }

  numberAt(us) {
    return this.fromNumber + framesUntil(this.size, us);
  }

  push(picture) {
    const { startUs, endUs, speed, fromUs = startUs, untilUs = endUs } = this.parts[this.part];
    const us = picture.timestamp;
    this.pass(us);
    if (this.begun && us >= untilUs) {
      picture.close();
      return this.showBefore();
    }
    const times = (this.times = { fromUs: us, untilUs: us + (picture.duration || LONG_US) });
    if (us < fromUs || !this.begun || (us === fromUs && fromUs > startUs)) {
      this.begun = true;
      this.before?.picture.close();
      this.before = { picture, times };
      if (us >= startUs - CUT_NEAR_US && us <= fromUs + CUT_NEAR_US) this.showBefore(); // one that begins by `fromUs` as well takes its place
      return;
    }
    if (us === fromUs) {
      this.before?.picture.close();
      this.before = null;
    }
    this.showBefore();
    // Where the one that is on screen as the part begins was given up, the first of the part's own stands in for it.
    this.show({ picture, times }, this.shows ? this.atUs + sped(us - startUs, speed) : this.atUs);
    this.shows = true;
  }

  showBefore() {
    if (this.before === null) return;
    const { before } = this;
    const { startUs, fromUs = startUs } = this.parts[this.part];
    this.before = null;
    if (before.times.fromUs > fromUs) before.times.fromUs = 0; // the first of all, which is on screen from the start of its file on
    this.show(before, this.atUs);
    this.shows = true;
  }

  /** Pictures were given up. `leadUs`: when the one begins that is on screen as the part begins; none from before it is shown in its place. */
  dropBefore(leadUs) {
    if (this.before !== null && this.before.times.fromUs < leadUs) {
      this.before.picture.close();
      this.before = null;
    }
    this.begun = true;
  }

  // Of those that begin in one frame the last is shown.
  show(one, us) {
    const last = this.shown.at(-1);
    const number = last === undefined && this.next === null ? this.fromNumber : this.numberAt(us);
    if (last !== undefined && number <= last.number && last.drawn === undefined) {
      last.picture.close();
      Object.assign(last, one, { part: this.part });
    } else {
      this.shown.push({ ...one, part: this.part, number: Math.max(number, this.next ?? 0) });
    }
  }

  /** The next picture of the file begins at `us`, and does not come itself. */
  pass(us) {
    if (this.times !== null) this.times.untilUs = Math.max(us, this.times.fromUs + 1);
    this.times = null;
  }

  /** `after(us)`: when the picture begins that the file has after the one of `us`, the last that came; else that is on screen for as long as it says. */
  endPart(after = null) {
    if (this.times !== null && after !== null) this.pass(after(this.times.fromUs));
    this.times = null;
    this.showBefore();
    const { startUs, endUs, speed } = this.parts[this.part];
    this.atUs += sped(endUs - startUs, speed);
    this.begun = this.shows = false;
    this.part++;
  }

  end(after) {
    this.endPart(after);
    this.over = true;
  }

  /**
   * The next picture to draw: `{ picture, isNew, part, number, until, light, view, times }`, on screen from frame `number` up to
   * `until`, and in its file at `times`; null while that is not known, or at the end (`over` and nothing left in `shown`). One comes more than
   * once where it fades or a zoom moves. `dueNumber`: of such a picture, what was to be seen before that frame is left out.
   * It may be used until the next call.
   */
  take(dueNumber = 0) {
    for (;;) {
      const [first, second] = this.shown;
      if (first === undefined || (second === undefined && !this.over)) return null;
      const until = second?.number ?? this.numberAt(this.atUs);
      let number = Math.max(first.number, first.drawn ?? 0);
      if (number >= until) {
        first.picture.close();
        this.shown.shift();
        continue;
      }
      number = Math.max(number, Math.min(dueNumber, until - 1));
      const [light, view] = [fadedTo(this.edit, this.size, number), this.viewOf(number)];
      const isAlike = (other) => !this.isJoined(other) && fadedTo(this.edit, this.size, other) === light && isSameView(this.viewOf(other), view);
      let end = number + 1;
      while (end < until && !this.isJoined(number) && isAlike(end)) end++;
      const isNew = first.drawn === undefined;
      first.drawn = this.next = end;
      return { picture: first.picture, isNew, part: first.part, number, until: end, light, view, times: first.times };
    }
  }

  /** Enough of them wait for `take`, for whoever has no other bound: a decoder has only so many. */
  get isFull() {
    return this.shown.length > 2;
  }

  /** All of them were given. */
  get isDone() {
    return this.over && this.shown.length === 0;
  }

  close() {
    this.before?.picture.close();
    for (const { picture } of this.shown) picture.close();
    this.before = null;
    this.shown = [];
  }
}
