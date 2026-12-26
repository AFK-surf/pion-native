// When each decoded picture is shown, for those that never go through FFmpeg's filters: what a job (push_video and
// show_before in native/pion_ffmpeg_web.c) and the `fps` filter do with their times, and only that.

import { fadedTo, framesUntil, isSameView, viewsOf } from './edit.js';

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
  shown = []; // { picture, part, number }: on screen from that frame on, up to the one of the next
  before = null; // may be on screen where the part begins: the last that begins by then, else the first of all
  begun = false; // the part has a picture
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
    if (this.begun && us >= untilUs) {
      picture.close();
      return this.showBefore();
    }
    if (us < fromUs || !this.begun || (us === fromUs && fromUs > startUs)) {
      this.begun = true;
      this.before?.close();
      this.before = picture;
      return;
    }
    if (us === fromUs) {
      this.before?.close();
      this.before = null;
    }
    this.showBefore();
    this.show(picture, this.atUs + sped(us - startUs, speed));
  }

  showBefore() {
    if (this.before === null) return;
    const picture = this.before;
    this.before = null;
    this.show(picture, this.atUs);
  }

  // Of those that begin in one frame the last is shown.
  show(picture, us) {
    const last = this.shown.at(-1);
    const number = last === undefined && this.next === null ? this.fromNumber : this.numberAt(us);
    if (last !== undefined && number <= last.number && last.drawn === undefined) {
      last.picture.close();
      Object.assign(last, { picture, part: this.part });
    } else {
      this.shown.push({ picture, part: this.part, number: Math.max(number, this.next ?? 0) });
    }
  }

  endPart() {
    this.showBefore();
    const { startUs, endUs, speed } = this.parts[this.part];
    this.atUs += sped(endUs - startUs, speed);
    this.begun = false;
    this.part++;
  }

  end() {
    this.endPart();
    this.over = true;
  }

  /**
   * The next picture to draw: `{ picture, isNew, part, number, until, light, view }`, on screen from frame `number` up to
   * `until`; null while that is not known, or at the end (`over` and nothing left in `shown`). One comes more than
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
      return { picture: first.picture, isNew, part: first.part, number, until: end, light, view };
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
    this.before?.close();
    for (const { picture } of this.shown) picture.close();
    this.before = null;
    this.shown = [];
  }
}
