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

/**
 * What `media.play` gives. `state` is `waiting` (for pictures and sound to be made), `playing`, `paused`,
 * `ended` or `stopped`; `done` resolves to one of the last two, or rejects with an EngineError.
 */
export class Playback {
  state = 'waiting';
  paused = false;
  moving = false; // the clock is meant to run
  over = false; // everything has arrived
  held = false; // it waits for the pictures, which came too late
  origin = null; // when `fromUs` was, by the clock of the context
  pictures = [];
  sounds = []; // not yet given to the context
  samples = 0;
  sources = new Set();
  abort = new AbortController();
  soundGen = 0;
  workletNode = null;
  startId = 0;
  pendingDirectClosed = 0;
  shownDirectPending = false;
  lastToldAt = 0;
  lastToldMoving = null;
  dryCheck = false;

  /**
   * `make({ signal, onProgress, fromUs, without, soundPort, soundGen })` starts what is in play.js, at a time that `align` gave, `without` what
   * the browser failed at: 'decode' or 'draw';
   * `tellPlayhead(us, moving, directClosed)` keeps it going.
   */
  constructor({ context, worklet = null, fromUs, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState }) {
    Object.assign(this, { context, worklet, align, lengthUs, hasSound, make, tellPlayhead, onPicture, onState });
    this.done = new Promise((resolve, reject) => Object.assign(this, { resolve, reject }));
    this.start(fromUs);
  }

  start(fromUs, without = []) {
    const myStart = ++this.startId;
    Object.assign(this, {
      fromUs, origin: null, samples: 0, picturesUntilUs: fromUs, soundUntilUs: fromUs, scheduledUntilUs: fromUs,
      begun: false, slowSince: null, endSince: null, held: false, pendingDirectClosed: 0, shownDirectPending: false,
      lastToldAt: 0, lastToldMoving: null, dryCheck: false,
    });
    // A context may only be woken in a click, which this still is.
    if (!this.paused) this.wake();
    const launch = (node) => {
      if (this.finished || myStart !== this.startId) return;
      this.workletNode = node ?? null;
      let soundPort = null;
      let soundGen = 0;
      if (this.workletNode && this.hasSound) {
        const ch = new MessageChannel();
        soundGen = ++this.soundGen;
        this.workletNode.port.postMessage({ op: 'attach', port: ch.port2, gen: soundGen }, [ch.port2]);
        soundPort = ch.port1;
      }
      this.make({ signal: this.abort.signal, onProgress: (what) => this.take(what), fromUs, without, soundPort, soundGen }).then(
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
          if (!this.paused) this.say('waiting');
          this.start(at, [...without, outside]);
        },
      );
      this.watch();
    };
    if (this.hasSound && this.worklet && typeof this.worklet.then === 'function') {
      this.worklet.then((node) => {
        this.worklet = node ?? null;
        launch(this.worklet);
      }, () => {
        this.worklet = null;
        launch(null);
      });
    } else {
      launch(this.hasSound ? this.worklet : null);
    }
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

  /** How far the clock can go: to where there is sound, or in a video without any to where the pictures were taken on. */
  get untilUs() {
    if (this.over) return this.lengthUs;
    return this.hasSound ? this.soundUntilUs : this.picturesUntilUs;
  }

  get ready() {
    const due = this.positionUs + READY_US;
    if (this.over || (!this.held && (this.hasSound ? this.soundUntilUs >= due : true) && (this.picturesUntilUs >= due || this.pictures.length >= 3))) return true;
    if (this.untilUs < due || !this.begun || this.held) return false;
    this.slowSince ??= performance.now();
    return performance.now() - this.slowSince >= PATIENCE_MS;
  }

  clock() {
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
    this.halt();
    this.flushPlayhead(true);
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

  take({ picture, atUs, direct = false, sound, picturesUntilUs, soundUntilUs, held = false }) {
    if (this.finished) return picture?.close();
    Object.assign(this, { picturesUntilUs, soundUntilUs, held });
    if (held && this.moving) {
      this.halt();
      this.say('waiting');
    }
    if (picture) {
      this.pictures.push({ picture, atUs, direct });
      this.begun = true;
    }
    if (sound) {
      this.sounds.push({ sound, at: this.samples });
      this.samples += sound[0].length;
    }
    if (!this.moving) this.tick();
    else if (sound) this.schedule(); // at once: the page may be too busy to give every frame of the screen
  }

  flushPlayhead(force = false) {
    const now = performance.now();
    if (!force && this.pendingDirectClosed < 3 && this.moving === this.lastToldMoving && now - this.lastToldAt < 50) return;
    const closed = this.pendingDirectClosed;
    this.pendingDirectClosed = 0;
    this.lastToldAt = now;
    this.lastToldMoving = this.moving;
    this.tellPlayhead(this.positionUs, this.moving, closed);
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
        if (this.workletNode && !this.dryCheck) {
          this.dryCheck = true;
          setTimeout(this.tick, 0);
        } else {
          this.dryCheck = false;
          this.halt();
          this.say('waiting');
        }
      } else {
        this.dryCheck = false;
      }
    } else if (!this.paused && this.ready) {
      this.go();
    }
    if (this.moving) this.schedule();
    this.show(Math.max(this.fromUs, this.smoothClock() - latencyUs));
    if (this.finished) return; // onPicture may stop it
    this.flushPlayhead();
    this.watch();
  };

  halt() {
    if (!this.moving) return;
    this.moving = false;
    // Where the clock has to go on when it runs past this before it stands still.
    if (this.over || this.untilUs === Infinity) this.dryUs = Infinity;
    else this.dryUs = this.hasSound ? (this.workletNode ? this.soundUntilUs : this.scheduledUntilUs) : this.picturesUntilUs;
    if (this.workletNode && this.hasSound) this.workletNode.port.postMessage({ op: 'halt', gen: this.soundGen });
    this.context.suspend();
  }

  go() {
    const now = this.context.currentTime;
    if (this.origin === null) this.setOrigin(now + 0.01);
    else if (this.clock() > this.dryUs) this.setOrigin(now - (this.dryUs - this.fromUs) / 1e6);
    Object.assign(this, { moving: true, slowSince: null, wokeAt: now, leads: { since: 0, last: -Infinity, now: -Infinity } });
    if (this.workletNode && this.hasSound) {
      this.workletNode.port.postMessage({ op: 'go', gen: this.soundGen, originFrame: Math.round(this.origin * SOUND_RATE) });
    }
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
      if (due !== null) {
        due.picture.close();
        if (due.direct) this.pendingDirectClosed++;
      }
      due = this.pictures.shift();
    }
    if (due === null) return;
    if (this.onPicture) {
      if (this.shownDirectPending) this.pendingDirectClosed++;
      this.shownDirectPending = Boolean(due.direct);
      this.onPicture(due.picture, due.atUs); // who closes it
    } else {
      due.picture.close();
      if (due.direct) this.pendingDirectClosed++;
    }
  }

  drop() {
    for (const { picture, direct } of this.pictures) {
      picture.close();
      if (direct) this.pendingDirectClosed++;
    }
    if (this.shownDirectPending) {
      this.pendingDirectClosed++;
      this.shownDirectPending = false;
    }
    for (const source of this.sources) {
      source.onended = null;
      source.stop();
    }
    this.workletNode?.port.postMessage({ op: 'reset', gen: this.soundGen });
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
