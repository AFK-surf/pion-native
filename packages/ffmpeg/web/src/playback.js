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
  shownUs = -Infinity; // the time of the last picture shown
  mostUs = Infinity; // how far it goes at most, once another is to take over
  leastUs = 0; // that of the earliest that may be shown yet
  successor = null; // Playback that took over from this one
  before = null; // and the one that this one took over from, which shows its last pictures as long as they are heard
  held = false; // it waits for the pictures, which came too late
  origin = null; // when `fromUs` was, by the clock of the context
  goesAt = 0; // when it last began or went on, by that clock
  loudAt = 0; // and when its sound had risen, or will have
  waking = false; // the context was asked to go on, and has not answered yet
  pictures = [];
  sounds = []; // not yet given to the context
  samples = 0;
  sources = new Set();
  output = null;
  pausedAt = null;
  takingOver = null; // prior Playback still playing while this one prepares to take over
  shiftUs = 0; // how much later in this edit is what that one plays at a time
  endUs = Infinity; // once it yields: from when on it has no more, or its successor is another film, and nothing may be heard or seen of it
  yielding = false; // make() was aborted for a successor; keep playing buffered audio/pictures
  handOffAt = null; // AudioContext time when crossfade to successor begins
  handOffEndUs = null; // edited-video timestamp from which successor owns pictures
  showsFromUs = null; // floor for show() after takeover so high outputLatency shows frames by ear
  handoffTimer = null;
  startedAt = 0;
  readyReported = false;
  without = [];
  abort = new AbortController();

  /**
   * `make({ signal, onProgress, fromUs, without })` starts what is in play.js, at a time that `align` gave, `without` what
   * the browser failed at: 'draw', 'decode', or the number of a file it could not decode.
   * `tellPlayhead(us, moving)` keeps it going. `hasSound(fromUs)` says whether anything is heard from there on.
   */
  constructor({ context, fromUs, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState, takesOver = null, shiftUs = 0, loudAt = 0, onReady = null }) {
    Object.assign(this, { context, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState, takingOver: takesOver, shiftUs, loudAt, onReady });
    this.done = new Promise((resolve, reject) => Object.assign(this, { resolve, reject }));
    // At a cut between two pictures we begin at the cut itself, never showing the one before it again.
    if (!takesOver) this.leastUs = fromUs;
    this.start(fromUs);
  }

  /** Has all made from the picture on that there is at `atUs`, and plays from right there. */
  start(atUs, without = []) {
    const fromUs = this.align(atUs);
    Object.assign(this, { fromUs, without, sinceUs: atUs, showsFromUs: null, isHeard: this.hasSound(fromUs), origin: null, pausedAt: atUs, samples: 0, picturesUntilUs: fromUs, soundUntilUs: fromUs, begun: false, slowSince: null, endSince: null, held: false, startedAt: performance.now(), readyReported: false });
    // A context may only be woken in a click, which this still is. When taking over from a moving playback, the context is already running.
    if (!this.paused && !this.takingOver) this.wake().catch(() => {}); // (closing it rejects)
    const { signal } = this.abort;
    this.make({ signal, onProgress: (what) => this.take(what), fromUs, without }).then(
      () => {
        if (this.yielding || signal !== this.abort.signal) return;
        this.over = true;
        this.tick();
      },
      (error) => {
        if (this.finished || this.yielding || signal !== this.abort.signal) return;
        const { outside } = error;
        // FFmpeg can take over for this file alone. Another file (AV1) may need the browser.
        const failed = outside === 'decode' ? error.file ?? outside : outside;
        if ((outside !== 'decode' && outside !== 'draw') || without.includes(failed)) return this.finish('stopped', error);
        const at = this.positionUs;
        this.halt();
        this.drop();
        // The first picture is the one due now, or even one before it (`smoothClock` is ahead of `positionUs`), which the
        // page has by now. Only one drawn on a card that was lost may be gone, and is given again.
        this.leastUs = outside === 'draw' ? Math.max(this.leastUs, this.shownUs) : this.unseenUs;
        if (!this.paused) this.say('waiting');
        this.start(at, [...without, failed]);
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
    if (this.takingOver) return this.placeOf(this.takingOver);
    return Math.max(this.sinceUs, Math.min(this.stoppedAt ?? this.clock(), this.untilUs, this.lengthUs));
  }

  /** Where `prior`, which this one takes over from, is in this edit. */
  placeOf(prior) {
    return Math.max(0, Math.min(prior.positionUs + this.shiftUs, this.lengthUs));
  }

  /** From when on nobody has seen a picture yet, neither of this one nor of the one before it. */
  get unseenUs() {
    return Math.min(this.endUs, Math.max(this.leastUs, this.shownUs + 1));
  }

  /** When it comes to `us`, by the clock of the context. */
  timeAt(us) {
    return this.origin + (us - this.fromUs) / 1e6;
  }

  /** How far the clock can go: to where there is sound, or in a video without any to where the pictures were taken on. */
  get untilUs() {
    if (this.over) return Math.min(this.endUs, this.lengthUs); // all of it is in hand: it plays on, and so does the clock
    return Math.min(this.endUs, this.mostUs, this.isHeard ? this.soundUntilUs : this.picturesUntilUs);
  }

  get ready() {
    const base = this.takingOver ? Math.max(this.fromUs, this.positionUs) : this.positionUs;
    const due = base + READY_US;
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
    this.endBefore();
    if (this.handoffTimer) {
      clearTimeout(this.handoffTimer);
      this.handoffTimer = null;
    }
    if (this.takingOver) {
      this.fallBackFrom(this.takingOver, { stopAtEnd: false });
      this.tellPlayhead(this.pausedAt, false);
      this.say('paused');
      return;
    }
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
    if (this.handOffEndUs !== null) {
      this.show(Math.min(Math.max(this.sinceUs, this.smoothClock() - latencyUs), this.handOffEndUs - 1001));
      if (this.finished) return;
      if (this.context.currentTime >= this.handOffAt + FADE_S && (this.pictures.length === 0 || this.clock() - latencyUs >= this.handOffEndUs)) return this.finishHandOff();
      this.watch();
      return;
    }
    if (this.takingOver) {
      const prior = this.takingOver;
      if (prior.finished || !prior.moving) {
        if (!this.fallBackFrom(prior)) return;
      } else {
        if (this.ready) {
          if (!this.readyReported) {
            this.readyReported = true;
            this.onReady?.(performance.now() - this.startedAt);
          }
          // Right after a seek the first frame of sound may lack its previous frame's overlap (1024
          // samples of AAC). Let it pass if there is room. Keep the fade itself within the device lead.
          const reachT = Math.min(prior.timeAt(this.fromUs - this.shiftUs) + LEAD_S, prior.timeAt(prior.untilUs) - FADE_S);
          const now = this.context.currentTime;
          if (now + this.lead >= reachT) {
            if (!this.paused) this.go();
          } else if (!this.handoffTimer) {
            const waitMs = Math.max(1, Math.ceil((reachT - (now + this.lead)) * 1000));
            this.handoffTimer = setTimeout(() => {
              this.handoffTimer = null;
              this.tick();
            }, waitMs);
          }
        }
        this.tellPlayhead(Math.max(this.fromUs, this.positionUs), this.positionUs >= this.fromUs, true);
        this.watch();
        return;
      }
    }
    if (this.moving) {
      const isCut = this.endUs < this.lengthUs;
      // After a busy moment of the page the clock may be past the end, though it was to stop where the pictures or the sound did.
      const isAllThere = this.untilUs >= this.lengthUs;
      if (this.clock() >= this.lengthUs + latencyUs && isAllThere) {
        if (this.endSince === null) {
          this.endSince = performance.now();
          setTimeout(this.tick, LAST_MS); // a page in the background has nothing else that ticks
        }
        if (this.over || this.picturesUntilUs === Infinity || performance.now() - this.endSince >= LAST_MS) {
          this.show(Infinity);
          return this.finish('ended');
        }
      } else if (this.untilUs <= this.clock() && (isCut || !this.over)) {
        this.halt();
        this.say('waiting');
      }
    } else if (!this.paused && !this.yielding && this.ready) {
      if (!this.readyReported) {
        this.readyReported = true;
        this.onReady?.(performance.now() - this.startedAt);
      }
      this.go();
    }
    if (this.moving) this.schedule();
    this.show(Math.max(this.showsFromUs ?? this.sinceUs, this.smoothClock() - latencyUs));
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
        if (!this.begin()) return;
        this.say('playing');
        this.tick();
      },
      () => (this.waking = false),
    );
  }

  begin() {
    if (this.handoffTimer) {
      clearTimeout(this.handoffTimer);
      this.handoffTimer = null;
    }
    const prior = this.takingOver;
    if (prior) {
      if (prior.finished || !prior.moving) {
        if (!this.fallBackFrom(prior)) return false;
      } else {
        this.takingOver = null;
        const now = this.context.currentTime;
        const T = Math.ceil(Math.max(now + this.lead, prior.loudAt, prior.timeAt(this.fromUs - this.shiftUs)) * SOUND_RATE) / SOUND_RATE;
        // From where that one is then, or from where it has ended by then: nothing is left out.
        const atUs = Math.max(this.fromUs, Math.min(prior.fromUs + (T - prior.origin) * 1e6, prior.untilUs) + this.shiftUs);
        // If the old edit can play to the new end and is already fading there, let it finish.
        // Starting the new sound in that fade would raise it again and cut it off mid-rise.
        const endUs = this.lengthUs - this.shiftUs;
        const endsAt = prior.timeAt(endUs);
        if (atUs >= this.lengthUs || (prior.untilUs >= endUs && endsAt <= T + FADE_S)) {
          prior.handOff(Math.max(T, endsAt), endUs);
          this.finish('ended');
          return false;
        }
        this.goesAt = T;
        this.sinceUs = Math.min(atUs, this.placeOf(prior));
        this.setOrigin(T - (atUs - this.fromUs) / 1e6);
        Object.assign(this, { moving: true, pausedAt: null, slowSince: null, wokeAt: now, leads: { since: 0, last: -Infinity, now: -Infinity } });
        this.schedule();
        const crossAt = Math.ceil(Math.max(T, this.context.currentTime + this.lead) * SOUND_RATE) / SOUND_RATE;
        const crossUs = this.fromUs + (crossAt - this.origin) * 1e6;
        // Hand off pictures right after what prior has already shown (clamped to [fromUs, crossUs]) so outputLatency > FADE_S never drops frames.
        const picCutUs = Math.max(this.fromUs, Math.min(crossUs, prior.unseenUs + this.shiftUs));
        this.leastUs = Math.max(this.leastUs, picCutUs);
        this.showsFromUs = 0;
        const { gain } = this.out().rise;
        gain.setValueAtTime(0, crossAt);
        gain.linearRampToValueAtTime(1, crossAt + FADE_S);
        this.loudAt = crossAt + FADE_S;
        prior.handOff(crossAt, picCutUs - this.shiftUs);
        prior.successor = this;
        this.before = prior;
        return true;
      }
    }
    const now = this.context.currentTime;
    // A cut during a crossfade can start this one afresh. Finish the fade before starting another.
    const at = Math.max(now + this.lead, this.loudAt);
    this.sinceUs = this.pausedAt ?? this.fromUs;
    this.setOrigin(at - (this.sinceUs - this.fromUs) / 1e6);
    // Start on the same sample as the first buffer. Only a resume may start inside one.
    this.goesAt = this.sinceUs === this.fromUs ? this.origin : at;
    Object.assign(this, { moving: true, pausedAt: null, slowSince: null, wokeAt: now, leads: { since: 0, last: -Infinity, now: -Infinity } });
    this.schedule();
    // Schedule the rise ramp AFTER all sources are queued so a slow page cannot eat through `lead`.
    const from = Math.max(at, this.context.currentTime + this.lead);
    const { gain } = this.out().rise;
    gain.setValueAtTime(0, from);
    gain.linearRampToValueAtTime(1, from + FADE_S);
    this.loudAt = from + FADE_S;
    return true;
  }

  /** Stops waiting on `prior` and continues (or restarts if `at < fromUs`) from where that is. Returns `true` if `this` can proceed without waiting for a new `make()`. */
  fallBackFrom(prior, { stopAtEnd = true } = {}) {
    this.takingOver = null;
    const at = this.placeOf(prior);
    if (!prior.finished) prior.finish('stopped');
    if (stopAtEnd && at >= this.lengthUs) {
      this.finish('ended');
      return false;
    }
    this.leastUs = Math.max(this.leastUs, at, prior.unseenUs + this.shiftUs); // its pictures may be ahead of `positionUs` (`smoothClock`)
    const restarted = at < this.fromUs - 1000;
    if (restarted) {
      this.drop();
      this.abort.abort();
      this.abort = new AbortController();
      this.start(at, this.without);
    }
    this.pausedAt = at;
    this.sinceUs = at;
    return !restarted;
  }

  /**
   * Stops producing new media so a successor can use the worker while this playback finishes its buffer. From `sameUntilUs` on
   * that is another film. Returns `false` if this one cannot even be faded out by then.
   */
  yieldMaker(sameUntilUs = Infinity, nextEndUs = this.lengthUs) {
    if (this.finished) return false;
    if (!this.yielding) {
      this.yielding = true;
      this.mostUs = this.positionUs + 1_000_000; // sound can be there for seconds more where no picture is: the new one would run after it
      this.abort.abort();
    }
    const endUs = Math.min(sameUntilUs, nextEndUs, this.untilUs);
    // If a cut at the end is undone, that end can fall inside a crossfade too.
    if (endUs >= this.endUs || (endUs >= this.lengthUs && nextEndUs <= this.lengthUs)) return true;
    const endsAt = this.timeAt(endUs);
    if (endsAt - FADE_S < Math.max(this.context.currentTime + this.lead, this.loudAt)) return false;
    // Said now, by the clock of the sound: the page may be busy when it is time.
    const { gain } = this.out().rise;
    if (this.endUs < Infinity) gain.cancelScheduledValues(this.timeAt(this.endUs) - FADE_S); // that end, which was further on
    gain.setValueAtTime(1, endsAt - FADE_S);
    gain.linearRampToValueAtTime(0, endsAt);
    this.endUs = endUs;
    this.keepPictures(endUs - 1000);
    return true;
  }

  /** Closes the pictures from `untilUs` on. */
  keepPictures(untilUs) {
    const kept = [];
    for (const item of this.pictures) {
      if (item.atUs < untilUs) kept.push(item);
      else item.picture.close();
    }
    this.pictures = kept;
  }

  /** Crossfades out at `crossAt` without suspending the context and hands pictures >= `crossUs` to the successor. */
  handOff(crossAt, crossUs) {
    if (this.finished) return;
    this.handOffAt = crossAt;
    this.handOffEndUs = crossUs;
    this.keepPictures(crossUs);
    this.sounds = [];
    this.fadeOutAt(crossAt, () => this.tick());
  }

  finishHandOff() {
    if (this.finished) return;
    this.endBefore();
    this.stoppedAt = this.handOffEndUs ?? this.positionUs;
    this.moving = false;
    for (const { picture } of this.pictures) picture.close();
    this.pictures = [];
    this.sounds = [];
    if (this.frame) cancelAnimationFrame(this.frame);
    this.say('stopped');
    this.abort.abort();
    this.resolve('stopped');
  }

  /** Whoever ends, ends with the one before it: else the pictures that this has left would come later, over those of another. */
  endBefore() {
    this.before?.finishHandOff();
    this.before = null;
    if (this.successor) this.successor.before = null;
    this.successor = null;
  }

  /** Drops an unstarted successor without touching the playback it was waiting to take over from. */
  abandon() {
    if (this.finished) return;
    if (this.handoffTimer) {
      clearTimeout(this.handoffTimer);
      this.handoffTimer = null;
    }
    this.stoppedAt = this.positionUs;
    this.sinceUs = Math.min(this.sinceUs, this.stoppedAt);
    this.takingOver = null;
    this.moving = false;
    for (const { picture } of this.pictures) picture.close();
    this.pictures = [];
    this.sounds = [];
    if (this.frame) cancelAnimationFrame(this.frame);
    this.say('stopped');
    this.abort.abort();
    this.resolve('stopped');
  }

  fadeOutAt(from, onDone) {
    const { output } = this;
    const entries = [...this.sources];
    this.sources.clear();
    this.output = null;
    const end = from + FADE_S;
    if (this.context.state !== 'running') {
      for (const { source } of entries) {
        source.onended = null;
        source.stop();
      }
      output?.fall.disconnect();
      onDone?.();
      return;
    }
    const now = this.context.currentTime;
    if (output) {
      const { gain } = output.fall;
      gain.setValueAtTime(1, from);
      gain.linearRampToValueAtTime(0, end);
    }
    for (const { source } of entries) {
      source.onended = null;
      source.stop(end);
    }
    const maxMs = Math.max(FADE_MAX_MS, Math.round((end - now) * 1000) + 200);
    const since = performance.now();
    let settled = false;
    let cue = null;
    const settle = (done = false) => {
      if (settled) return;
      if (!done && this.context.currentTime < end && this.context.state === 'running' && performance.now() - since < maxMs) {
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
      onDone?.();
    };
    if (typeof ConstantSourceNode === 'function') {
      cue = new ConstantSourceNode(this.context, { offset: 0 });
      cue.connect(this.context.destination);
      cue.onended = () => settle(true);
      cue.start(now);
      cue.stop(end);
    }
    setTimeout(settle, cue ? maxMs : FADE_POLL_MS);
  }

  get lead() {
    return Math.max(LEAD_S, 1.5 * (this.context.baseLatency || 0));
  }

  wake() {
    bumpToken(this.context);
    return this.context.resume();
  }

  // Two GainNodes per run: `rise` fades in once, `fall` fades out once, so neither gets in the way of the other. Only where another
  // film ends a run, which `rise` does, that may come to be earlier than was said (`yieldMaker`).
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
    const from = Math.max(now + this.lead, this.loudAt);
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
    if (due.atUs < this.leastUs || this.isPast(due.atUs)) return due.picture.close();
    this.shownUs = due.atUs;
    if (this.onPicture) this.onPicture(due.picture, due.atUs); // who closes it
    else due.picture.close();
  }

  /** Whether one that took over, from this one or later on, has shown a picture as late as this. */
  isPast(atUs) {
    const { successor } = this;
    if (successor === null) return false;
    const thereUs = atUs + successor.shiftUs;
    return thereUs <= successor.shownUs || successor.isPast(thereUs);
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
    if (this.handoffTimer) {
      clearTimeout(this.handoffTimer);
      this.handoffTimer = null;
    }
    this.endBefore();
    const prior = this.takingOver;
    this.takingOver = null;
    this.stoppedAt = prior ? this.placeOf(prior) : this.positionUs;
    this.sinceUs = Math.min(this.sinceUs, this.stoppedAt); // of one that never began: it was to begin further on
    this.moving = false;
    for (const { picture } of this.pictures) picture.close();
    this.pictures = [];
    this.sounds = [];
    if (prior) prior.finish('stopped');
    else this.fadeOut({ suspend: true });
    if (this.frame) cancelAnimationFrame(this.frame);
    this.say(state);
    this.abort.abort();
    if (error) this.reject(error);
    else this.resolve(state);
  }
}
