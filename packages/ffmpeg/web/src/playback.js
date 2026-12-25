// The page's side of playing: the sound goes to an AudioContext, whose clock says which picture is due.

import { SOUND_RATE } from './edit.js';

const READY_US = 250_000; // in hand before it starts, or goes on after it ran dry

/**
 * What `media.play` gives. `state` is `waiting` (for pictures and sound to be made), `playing`, `paused`,
 * `ended` or `stopped`; `done` resolves to one of the last two, or rejects with an EngineError.
 */
export class Playback {
  state = 'waiting';
  paused = false;
  moving = false; // the clock is meant to run
  over = false; // everything has arrived
  origin = null; // when `fromUs` was, by the clock of the context
  pictures = [];
  sounds = []; // not yet given to the context
  samples = 0;
  sources = new Set();
  abort = new AbortController();

  /**
   * `make({ signal, onProgress, fromUs })` starts what is in play.js, at a time that `align` gave;
   * `tellPlayhead(us)` keeps it going.
   */
  constructor({ context, fromUs, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState }) {
    Object.assign(this, { context, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState });
    this.done = new Promise((resolve, reject) => Object.assign(this, { resolve, reject }));
    this.start(fromUs);
  }

  start(fromUs, again = false) {
    Object.assign(this, { fromUs, origin: null, samples: 0, picturesUntilUs: fromUs, soundUntilUs: fromUs, scheduledUntilUs: fromUs });
    // A context may only be woken in a click, which this still is.
    if (!this.paused) this.wake();
    this.make({ signal: this.abort.signal, onProgress: (what) => this.take(what), fromUs, again }).then(
      () => {
        this.over = true;
        this.tick();
      },
      (error) => {
        if (this.finished) return;
        if (error.outside !== 'decode' || again) return this.finish('stopped', error);
        // The browser said it can decode this and then could not: FFmpeg goes on from here.
        const at = this.align(this.positionUs);
        this.halt();
        this.drop();
        if (!this.paused) this.say('waiting');
        this.start(at, true);
      },
    );
    this.watch();
  }

  /** `tick` runs with the frames of the screen, except while it is paused. */
  watch() {
    if (!this.paused) this.frame ??= requestAnimationFrame(this.tick);
  }

  get finished() {
    return this.state === 'ended' || this.state === 'stopped';
  }

  /** Where the playing is, in the edited video. */
  get positionUs() {
    if (this.state === 'ended') return this.lengthUs;
    return Math.max(this.fromUs, Math.min(this.stoppedAt ?? this.clock(), this.untilUs, this.lengthUs));
  }

  get untilUs() {
    return this.over ? this.lengthUs : Math.min(this.picturesUntilUs, this.soundUntilUs);
  }

  clock() {
    return this.origin === null ? this.fromUs : this.fromUs + (this.context.currentTime - this.origin) * 1e6;
  }

  pause() {
    this.paused = true;
    if (this.finished) return;
    this.halt();
    this.say('paused');
  }

  resume() {
    this.paused = false;
    if (this.finished) return;
    this.say('waiting');
    this.tick();
  }

  stop() {
    this.finish('stopped');
  }

  take({ picture, atUs, sound, picturesUntilUs, soundUntilUs }) {
    if (this.finished) return picture?.close();
    Object.assign(this, { picturesUntilUs, soundUntilUs });
    if (picture) this.pictures.push({ picture, atUs });
    if (sound) {
      this.sounds.push({ sound, at: this.samples });
      this.samples += sound[0].length;
    }
    if (!this.moving) this.tick();
  }

  // Runs with every frame of the screen, and as sounds end: a page in the background has no frames.
  tick = (frame) => {
    if (frame !== undefined) this.frame = null;
    if (this.finished) return;
    const latencyUs = (this.context.outputLatency || 0) * 1e6; // what is heard now left the context before
    if (this.moving) {
      if (this.clock() >= this.lengthUs + latencyUs) return this.finish('ended');
      if (this.untilUs <= this.clock() && !this.over) {
        this.halt();
        this.say('waiting');
      }
    } else if (!this.paused && (this.over || this.untilUs - this.positionUs >= READY_US)) {
      this.go();
    }
    if (this.moving) this.schedule();
    this.show(Math.max(this.fromUs, this.clock() - latencyUs));
    if (this.finished) return; // onPicture may stop it
    this.tellPlayhead(this.positionUs);
    this.watch();
  };

  halt() {
    if (!this.moving) return;
    this.moving = false;
    // Where the clock has to go on when it runs past this before it stands still.
    if (this.over) this.dryUs = Infinity;
    else this.dryUs = this.soundUntilUs === Infinity ? this.picturesUntilUs : this.scheduledUntilUs;
    this.context.suspend();
  }

  go() {
    const now = this.context.currentTime;
    if (this.origin === null) this.setOrigin(now + 0.01);
    else if (this.clock() > this.dryUs) this.setOrigin(now - (this.dryUs - this.fromUs) / 1e6);
    this.moving = true;
    this.wake();
  }

  // Not answered while there is no click or no device for the sound: it stays `waiting`. Closing it then rejects.
  wake() {
    this.context.resume().then(() => this.moving && this.say('playing'), () => {});
  }

  // On a sample, so that the pieces of sound join without a click.
  setOrigin(seconds) {
    this.origin = Math.ceil(seconds * SOUND_RATE) / SOUND_RATE;
  }

  schedule() {
    const { context } = this;
    for (const { sound, at } of this.sounds) {
      const when = this.origin + at / SOUND_RATE;
      const late = Math.max(0, context.currentTime - when);
      if (late * SOUND_RATE >= sound[0].length) continue;
      const buffer = context.createBuffer(sound.length, sound[0].length, SOUND_RATE);
      sound.forEach((samples, side) => buffer.copyToChannel(samples, side));
      const source = new AudioBufferSourceNode(context, { buffer });
      source.connect(context.destination);
      source.onended = () => {
        this.sources.delete(source);
        this.tick();
      };
      this.sources.add(source);
      source.start(when + late, late);
    }
    this.sounds = [];
    this.scheduledUntilUs = this.soundUntilUs;
  }

  show(us) {
    let due = null;
    while (this.pictures.length > 0 && this.pictures[0].atUs <= us + 1000) {
      due?.picture.close();
      due = this.pictures.shift();
    }
    if (due === null) return;
    if (this.onPicture) this.onPicture(due.picture, due.atUs); // who closes it
    else due.picture.close();
  }

  drop() {
    for (const { picture } of this.pictures) picture.close();
    for (const source of this.sources) {
      source.onended = null;
      source.stop();
    }
    this.pictures = [];
    this.sounds = [];
    this.sources.clear();
  }

  say(state) {
    if (state === this.state || this.finished) return;
    this.state = state;
    this.onState?.(state);
  }

  finish(state, error) {
    if (this.finished) return;
    this.stoppedAt = this.positionUs;
    this.moving = false;
    this.drop();
    this.context.suspend();
    if (this.frame) cancelAnimationFrame(this.frame);
    this.say(state);
    this.abort.abort();
    if (error) this.reject(error);
    else this.resolve(state);
  }
}
