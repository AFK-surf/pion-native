// The page's side of playing: the sound goes to an AudioContext, whose clock says which picture is due. That clock
// goes on while there is sound, however few pictures there are: a gap in the sound is heard, a picture left out hardly seen.
// Only where they would be ever later (`held`, see pace.js) does it wait for them.

import { SOUND_RATE } from './edit.js';

const READY_US = 250_000; // in hand before it starts, or goes on after it ran dry
// How long that much of the pictures is waited for once the first one is there: some devices never have it.
const PATIENCE_MS = 300;
// And the last one, which stays, once the clock is at the end.
const LAST_MS = 2000;
// The most that the clock of an AudioContext is taken to be behind between two of its steps.
const STEP_S = 0.1;
// Ramp at every start, resume, pause, stop, seek or switch so sound never steps abruptly into or out of silence.
const FADE_S = 0.008;
// What is asked now reaches the audio thread up to a device buffer later; scheduling ramps ahead avoids missed ramps.
const LEAD_S = 0.03;
// Poll the audio clock until the ramp has actually rendered past its end (capped so a stalled device still suspends).
const FADE_POLL_MS = 4;
const FADE_MAX_MS = 400;
// Keep the context running briefly after fade-out so the browser audio output buffer flushes the ramp to the speaker before suspend().
const SUSPEND_TAIL_S = 0.2;

const contextTokens = new WeakMap();
function bumpToken(context) {
  const next = (contextTokens.get(context) ?? 0) + 1;
  contextTokens.set(context, next);
  return next;
}

/**
 * What `media.play` gives. `state` is `waiting` (for pictures and sound to be made), `playing`, `paused`,
 * `ended` or `stopped`; `done` resolves to one of the last two, or rejects with an EngineError.
 */
export class Playback {
  state = 'waiting';
  paused = false;
  moving = false; // the clock is meant to run
  over = false; // everything has arrived
  shownUs = -1; // the time of the last picture shown
  leastUs = 0; // that of the earliest that may be shown yet
  held = false; // it waits for the pictures, which came too late
  origin = null; // when `fromUs` was, by the clock of the context
  goesAt = 0; // when it last began or went on, by that clock
  waking = false; // the context was asked to go on, and has not answered yet
  pictures = [];
  sounds = []; // not yet given to the context
  samples = 0;
  sources = new Set();
  output = null;
  pausedAt = null;
  abort = new AbortController();

  /**
   * `make({ signal, onProgress, fromUs, without })` starts what is in play.js, at a time that `align` gave, `without` what
   * the browser failed at: 'decode' or 'draw';
   * `tellPlayhead(us, moving)` keeps it going. `hasSound(fromUs)` says whether anything is heard from there on.
   */
  constructor({ context, fromUs, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState }) {
    Object.assign(this, { context, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState });
    this.done = new Promise((resolve, reject) => Object.assign(this, { resolve, reject }));
    this.start(fromUs);
  }

  start(fromUs, without = []) {
    Object.assign(this, { fromUs, sinceUs: fromUs, isHeard: this.hasSound(fromUs), origin: null, pausedAt: null, samples: 0, picturesUntilUs: fromUs, soundUntilUs: fromUs, begun: false, slowSince: null, endSince: null, held: false });
    // A context may only be woken in a click, which this still is.
    if (!this.paused) this.wake().catch(() => {}); // (closing it rejects)
    this.make({ signal: this.abort.signal, onProgress: (what) => this.take(what), fromUs, without }).then(
      () => {
        this.over = true;
        this.tick();
      },
      (error) => {
        if (this.finished) return;
        const { outside } = error;
        if ((outside !== 'decode' && outside !== 'draw') || without.includes(outside)) return this.finish('stopped', error);
        // The browser said it can do this and then could not: FFmpeg goes on from here.
        const at = this.align(this.positionUs);
        this.halt();
        this.drop();
        // The first picture is the one due now, or even one before it (`smoothClock` is ahead of `positionUs`), which the
        // page has by now. Only one drawn on a card that was lost may be gone, and is given again.
        this.leastUs = outside === 'draw' ? this.shownUs : this.shownUs + 1;
        if (!this.paused) this.say('waiting');
        this.start(at, [...without, outside]);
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
    return Math.max(this.sinceUs, Math.min(this.stoppedAt ?? this.clock(), this.untilUs, this.lengthUs));
  }

  /** How far the clock can go: to where there is sound, or in a video without any to where the pictures were taken on. */
  get untilUs() {
    if (this.over) return this.lengthUs;
    return this.isHeard ? this.soundUntilUs : this.picturesUntilUs;
  }

  get ready() {
    const due = this.positionUs + READY_US;
    if (this.over || Math.min(this.untilUs, this.picturesUntilUs) >= due) return true;
    if (this.untilUs < due || !this.begun || this.held) return false;
    this.slowSince ??= performance.now();
    return performance.now() - this.slowSince >= PATIENCE_MS;
  }

  clock() {
    if (this.pausedAt !== null) return this.pausedAt;
    return this.origin === null ? this.fromUs : this.fromUs + (this.context.currentTime - this.origin) * 1e6;
  }

  // `clock` between the steps of `currentTime`, which are as long as the buffers of the device: often longer than a
  // picture, and by it alone two would be due at once, one of them never seen. The time of the page fills them in.
  smoothClock() {
    const said = this.context.currentTime;
    if (!this.moving || said === this.wokeAt) return this.clock();
    this.wokeAt = null;
    const now = performance.now() / 1000;
    // Right after a step it is furthest ahead of the page's time. Only the last second or two count: sound can come late.
    if (now - this.leads.since > 1) this.leads = { since: now, last: this.leads.now, now: -Infinity };
    this.leads.now = Math.max(this.leads.now, said - now);
    return this.clock() + Math.min(now + Math.max(this.leads.now, this.leads.last) - said, STEP_S) * 1e6;
  }

  pause() {
    this.paused = true;
    if (this.finished) return;
    if (this.moving) this.halt();
    else this.fadeOut({ suspend: true });
    this.tellPlayhead(this.positionUs, false);
    this.say('paused');
  }

  resume() {
    const was = this.paused;
    this.paused = false;
    if (this.finished) return;
    this.wake().catch(() => {}); // this may be the click that lets the context sound
    if (!was) return;
    this.say('waiting');
    this.tick();
  }

  stop() {
    this.finish('stopped');
  }

  take({ picture, atUs, sound, picturesUntilUs, soundUntilUs, held = false }) {
    if (this.finished) return picture?.close();
    Object.assign(this, { picturesUntilUs, soundUntilUs, held });
    if (held && this.moving) {
      this.halt();
      this.say('waiting');
    }
    if (picture) {
      this.pictures.push({ picture, atUs });
      this.begun = true;
    }
    if (sound) {
      this.sounds.push({ sound, at: this.samples });
      this.samples += sound[0].length;
    }
    if (!this.moving) this.tick();
    else if (sound) this.schedule(); // at once: the page may be too busy to give every frame of the screen
  }

  // Runs with every frame of the screen, and as sounds end: a page in the background has no frames.
  tick = (frame) => {
    if (frame !== undefined) this.frame = null;
    if (this.finished) return;
    const latencyUs = (this.context.outputLatency || 0) * 1e6; // what is heard now left the context before
    if (this.moving) {
      if (this.clock() >= this.lengthUs + latencyUs) {
        if (this.endSince === null) {
          this.endSince = performance.now();
          setTimeout(this.tick, LAST_MS); // a page in the background has nothing else that ticks
        }
        if (this.over || this.picturesUntilUs === Infinity || performance.now() - this.endSince >= LAST_MS) {
          this.show(Infinity);
          return this.finish('ended');
        }
      } else if (this.untilUs <= this.clock() && !this.over) {
        this.halt();
        this.say('waiting');
      }
    } else if (!this.paused && this.ready) {
      this.go();
    }
    if (this.moving) this.schedule();
    this.show(Math.max(this.sinceUs, this.smoothClock() - latencyUs));
    if (this.finished) return; // onPicture may stop it
    this.tellPlayhead(this.positionUs, this.moving);
    this.watch();
  };

  halt() {
    if (!this.moving) return;
    const atUs = this.positionUs;
    this.pausedAt = atUs;
    this.moving = false;
    // Put unfinished chunks back so `go()` can re-schedule from exact `pausedAt` even if the main thread stalls.
    const playedSamples = Math.floor(((atUs - this.fromUs) / 1e6) * SOUND_RATE);
    const kept = [];
    for (const entry of this.sources) {
      if (entry.at + entry.length > playedSamples) kept.push({ buffer: entry.buffer, at: entry.at, length: entry.length });
    }
    kept.sort((a, b) => a.at - b.at);
    this.sounds.unshift(...kept);
    this.fadeOut({ suspend: true });
  }

  // The page is told how far the context is between its tasks (Firefox): after a busy moment `currentTime` is as old as that was long.
  // By the answer to `resume()` it has been told. Not answered while there is no click or no device for the sound: it stays `waiting`.
  go() {
    if (this.waking) return;
    this.waking = true;
    this.wake().then(
      () => {
        this.waking = false;
        if (this.paused || this.moving || this.finished || !this.ready) return;
        this.begin();
        this.say('playing');
        this.tick();
      },
      () => (this.waking = false),
    );
  }

  begin() {
    const now = this.context.currentTime;
    const at = now + this.lead;
    this.goesAt = at;
    this.sinceUs = this.pausedAt ?? this.fromUs;
    this.setOrigin(at - (this.sinceUs - this.fromUs) / 1e6);
    Object.assign(this, { moving: true, pausedAt: null, slowSince: null, wokeAt: now, leads: { since: 0, last: -Infinity, now: -Infinity } });
    this.schedule();
    // Schedule the rise ramp AFTER all sources are queued so a slow page cannot eat through `lead`.
    const from = Math.max(at, this.context.currentTime + this.lead);
    const { gain } = this.out().rise;
    gain.setValueAtTime(0, from);
    gain.linearRampToValueAtTime(1, from + FADE_S);
  }

  get lead() {
    return Math.max(LEAD_S, 1.5 * (this.context.baseLatency || 0));
  }

  wake() {
    bumpToken(this.context);
    return this.context.resume();
  }

  // Two single-use GainNodes per run: `rise` fades in once, `fall` fades out once, so nothing scheduled is ever cancelled.
  out() {
    if (this.output === null) {
      const rise = this.context.createGain();
      const fall = this.context.createGain();
      rise.gain.value = 0;
      rise.connect(fall);
      fall.connect(this.context.destination);
      this.output = { rise, fall };
    }
    return this.output;
  }

  fadeOut({ suspend = false } = {}) {
    const { output } = this;
    const entries = [...this.sources];
    this.sources.clear();
    this.output = null;
    const heard = output !== null && entries.length > 0;
    // One that never began still waits out the tail before suspending so a prior playback's fade-out is not cut short.
    if (this.context.state !== 'running' || !(heard || suspend)) {
      for (const { source } of entries) {
        source.onended = null;
        source.stop();
      }
      if (output) output.fall.disconnect();
      if (suspend && this.context.state !== 'closed') this.context.suspend().catch(() => {});
      return;
    }
    const now = this.context.currentTime;
    const from = now + this.lead;
    const end = from + FADE_S;
    const tailS = suspend ? Math.max(SUSPEND_TAIL_S, (this.context.outputLatency || 0) + 0.1) : 0;
    const doneAt = end + tailS;
    const maxMs = Math.max(FADE_MAX_MS, Math.round((doneAt - now) * 1000) + 200);
    if (output) {
      const { gain } = output.fall;
      gain.setValueAtTime(1, from);
      gain.linearRampToValueAtTime(0, end);
    }
    for (const { source } of entries) {
      source.onended = null;
      source.stop(end);
    }
    const token = contextTokens.get(this.context) ?? 0;
    const since = performance.now();
    let settled = false;
    let cue = null;
    const settle = (done = false) => {
      if (settled) return;
      if (!done && this.context.currentTime < doneAt && this.context.state === 'running' && performance.now() - since < maxMs) {
        setTimeout(settle, FADE_POLL_MS);
        return;
      }
      settled = true;
      if (cue) {
        cue.onended = null;
        cue.disconnect();
        cue = null;
      }
      output?.fall.disconnect();
      if (suspend && (contextTokens.get(this.context) ?? 0) === token && this.context.state === 'running') {
        this.context.suspend().catch(() => {});
      }
    };
    if (typeof ConstantSourceNode === 'function') {
      cue = new ConstantSourceNode(this.context, { offset: 0 });
      cue.connect(this.context.destination);
      cue.onended = () => settle(true);
      cue.start(now);
      cue.stop(doneAt);
    }
    setTimeout(settle, cue ? maxMs : FADE_POLL_MS);
  }

  // On a sample, so that the pieces of sound join without a click.
  setOrigin(seconds) {
    this.origin = Math.round(seconds * SOUND_RATE) / SOUND_RATE;
  }

  schedule() {
    const { context } = this;
    for (const item of this.sounds) {
      const { at } = item;
      const length = item.length ?? item.sound[0].length;
      const when = this.origin + at / SOUND_RATE;
      // Not from `currentTime` alone: the page learns late how far the context is (Firefox), and what starts in its past
      // begins immediately, shifting the chunk out of alignment and overlapping the next one.
      const late = Math.max(0, Math.max(this.goesAt, context.currentTime) - when);
      if (late * SOUND_RATE >= length) continue;
      let { buffer } = item;
      if (!buffer) {
        buffer = context.createBuffer(item.sound.length, length, SOUND_RATE);
        item.sound.forEach((samples, side) => buffer.copyToChannel(samples, side));
      }
      const source = new AudioBufferSourceNode(context, { buffer });
      source.connect(this.out().rise);
      const entry = { source, buffer, at, length };
      source.onended = () => {
        this.sources.delete(entry);
        this.tick();
      };
      this.sources.add(entry);
      source.start(when + late, late);
    }
    this.sounds = [];
  }

  show(us) {
    let due = null;
    while (this.pictures.length > 0 && this.pictures[0].atUs <= us + 1000) {
      due?.picture.close();
      due = this.pictures.shift();
    }
    if (due === null) return;
    if (due.atUs < this.leastUs) return due.picture.close();
    this.shownUs = due.atUs;
    if (this.onPicture) this.onPicture(due.picture, due.atUs); // who closes it
    else due.picture.close();
  }

  drop() {
    for (const { picture } of this.pictures) picture.close();
    this.pictures = [];
    this.sounds = [];
    this.fadeOut();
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
    for (const { picture } of this.pictures) picture.close();
    this.pictures = [];
    this.sounds = [];
    this.fadeOut({ suspend: true });
    if (this.frame) cancelAnimationFrame(this.frame);
    this.say(state);
    this.abort.abort();
    if (error) this.reject(error);
    else this.resolve(state);
  }
}
