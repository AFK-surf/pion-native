// The engine on a page without a browser: a clock that the test moves, an AudioContext of which every sample can be told that
// comes out of it, a screen, and in the place of the worker one that makes films out of nothing. Their sound and pictures say
// from where in the file they are, so a test knows what was heard and seen when. It puts all that into the place of what Node
// has, so one test at a time, and `close()` at its end.

import { frameStartUs } from '../src/edit.js';
import { Engine } from '../src/engine.js';

const S = 1e6;
const RATE = 48000;
const AHEAD_US = 0.5 * S; // as in ../src/pace.js
const FULL = 1 - 1e-6;

const partsOf = ({ parts }, durationUs) => (parts ?? [{}]).map(({ startUs = 0, endUs = durationUs }) => ({ startUs, endUs }));

/** From where in the file the time `us` of an edit is, whose parts are all as quick as the file. */
export function fileAt(parts, us) {
  for (const { startUs, endUs } of parts) {
    if (us < endUs - startUs) return startUs + us;
    us -= endUs - startUs;
  }
  return parts.at(-1).endUs + us;
}

/** An AudioParam, as far as `setValueAtTime`, `linearRampToValueAtTime` and `cancelScheduledValues` go. What is said too late counts from now on (`nowS()`). */
class Param {
  value = 1;
  events = [];
  constructor(nowS) {
    this.nowS = nowS;
  }
  setValueAtTime(value, atS) {
    this.put({ atS, value, isRamp: false });
  }
  linearRampToValueAtTime(value, atS) {
    this.put({ atS, value, isRamp: true });
  }
  cancelScheduledValues(fromS) {
    this.events = this.events.filter(({ atS }) => atS < fromS);
  }
  put({ atS, ...rest }) {
    const event = { atS: Math.max(atS, this.nowS()), ...rest };
    this.events.splice(this.events.findLastIndex(({ atS }) => atS <= event.atS) + 1, 0, event);
  }
  at(s) {
    const { events } = this;
    let next = 0;
    while (next < events.length && events[next].atS <= s) next++;
    if (next === 0) return this.value;
    const last = events[next - 1];
    const then = events[next];
    return then?.isRamp ? last.value + ((then.value - last.value) * (s - last.atS)) / (then.atS - last.atS) : last.value;
  }
}

/**
 * `latencyS`: how much later than it leaves the context sound is heard; `stepS`: by how much its clock goes on at once, and `baseLatency`
 * what it says of that; `firstMs`: how long a film takes until something of it is there, and how many times as quick as it plays the rest
 * is made (`speed`); `fails(letter)`: what the browser cannot do for this one, 'decode' or 'draw', which it says instead; `frameMs()`:
 * until the next frame of the screen; `busyMs()`: how long the page does something else now.
 */
export async function staged({ fps = 25, durationUs = 20 * S, latencyS = 0, stepS = 128 / RATE, baseLatency = Math.max(0.01, stepS), firstMs = 80, speed = 6, fails = () => null, frameMs = () => 17, busyMs = () => 0 } = {}) {
  let now = 1000; // of the page, in ms
  let ranMs = 0; // of the sound: it stands still while the context is suspended
  let context = null;
  let timers = new Set();
  let frames = [];
  let frameAt = now;
  let letters = []; // to the workers
  let films = []; // being made
  let sources = []; // all that was ever to be heard
  let sounding = new Set();
  let open = 0; // pictures that nobody has closed
  const shown = [];
  const ends = new Set(); // of all edits that were to be played, in the file
  const ranS = () => ranMs / 1000;

  class Source {
    untilS = Infinity;
    constructor(_, { buffer = null } = {}) {
      this.buffer = buffer;
    }
    connect(to) {
      this.to = to;
    }
    disconnect() {}
    start(whenS = 0, offsetS = 0) {
      const beginS = Math.max(whenS, ranS()); // what is to begin in the past begins at once
      Object.assign(this, { beginS, offsetS, overS: this.buffer === null ? Infinity : beginS + this.buffer.length / RATE - offsetS });
      sounding.add(this);
      if (this.buffer !== null) sources.push(this);
    }
    stop(whenS = 0) {
      if (ranS() < this.endS) this.untilS = Math.max(whenS, ranS()); // the last one said counts
    }
    get endS() {
      return Math.min(this.overS, this.untilS);
    }
  }

  const stand = {
    performance: { now: () => now },
    setTimeout: (f, ms = 0, ...values) => {
      const timer = { atMs: now + Math.max(0, ms), f, values };
      timers.add(timer);
      return timer;
    },
    clearTimeout: (timer) => timers.delete(timer),
    requestAnimationFrame: (f) => {
      const frame = { f };
      frames.push(frame);
      return frame;
    },
    cancelAnimationFrame: (frame) => {
      frames = frames.filter((other) => other !== frame);
    },
    AudioBufferSourceNode: Source,
    ConstantSourceNode: Source,
    AudioContext: class {
      state = 'running';
      destination = {};
      baseLatency = baseLatency;
      outputLatency = latencyS;
      constructor() {
        context = this;
      }
      get currentTime() {
        return Math.floor(ranS() / stepS + 1e-9) * stepS;
      }
      async resume() {
        this.state = 'running';
      }
      async suspend() {
        this.state = 'suspended';
      }
      async close() {
        this.state = 'closed';
      }
      createBuffer(_, length) {
        return { length, copyToChannel(samples) { this.samples = samples; } };
      }
      createGain() {
        return { gain: new Param(ranS), cutS: Infinity, connect(to) { this.to = to; }, disconnect() { this.cutS = ranS(); } };
      }
    },
    Worker: class {
      postMessage(message) {
        letters.push({ to: this, ...message });
      }
      terminate() {
        films = films.filter(({ to }) => to !== this);
      }
    },
  };
  const names = Object.keys(stand).map((name) => [name, Object.getOwnPropertyDescriptor(globalThis, name)]);
  for (const [name] of names) Object.defineProperty(globalThis, name, { configurable: true, writable: true, value: stand[name] });

  const video = { width: 160, height: 90, sarNum: 1, sarDen: 1, rotation: 0, fpsNum: fps, fpsDen: 1, codec: 'h264', bitRate: 0 };
  const info = { streams: [video, { codec: 'aac', sampleRate: RATE, channels: 2, bitRate: 0 }], video: 0, audio: 1, durationUs, format: 'mp4', bitRate: 1e6, missing: null };
  const say = ({ to, id }, what) => to.onmessage({ data: { id, ...what } });
  const read = (letter) => {
    const { to, id, op } = letter;
    if (op === 'play') {
      if (!(letter.fromNumber >= 0)) throw new Error(`a film from picture ${letter.fromNumber} on`);
      const parts = partsOf(letter.edit, durationUs);
      const fromUs = frameStartUs(letter.size, letter.fromNumber);
      films.push({ ...letter, outside: fails(letter), parts, fromUs, lengthUs: parts.reduce((sum, { startUs, endUs }) => sum + endUs - startUs, 0), untilUs: fromUs, number: letter.fromNumber, samples: 0, us: 0, atMs: now + firstMs });
    } else if (op === 'cancel') {
      films = films.filter((film) => film.to !== to || film.id !== letter.target);
    } else if (op === 'playhead') {
      const film = films.find(({ playback }) => playback === letter.playback);
      if (film !== undefined) film.us = letter.us;
    } else if (id !== undefined) {
      say(letter, { result: op === 'open' ? { info, decodable: { video: true, audio: true }, config: null } : {} });
    }
  };
  // Each sample is the number that it has in the file, from 1 on: what is 0 is silence.
  const soundOf = ({ parts, fromUs }, first, last) => {
    const samples = new Float32Array(last - first);
    let atUs = 0;
    for (const { startUs, endUs } of parts) {
      const begins = Math.ceil(((atUs - fromUs) * RATE) / S - 1e-6);
      const place = Math.round(((startUs + fromUs - atUs) * RATE) / S);
      atUs += endUs - startUs;
      const ends = Math.min(last, Math.ceil(((atUs - fromUs) * RATE) / S - 1e-6));
      for (let i = Math.max(first, begins); i < ends; i++) samples[i - first] = place + i + 1;
    }
    return samples;
  };
  const isDue = (film) => now >= film.atMs && film.untilUs < Math.max(film.us, film.fromUs) + AHEAD_US;
  const make = (film) => {
    const { outside } = film;
    if (outside !== null) {
      films = films.filter((other) => other !== film);
      return say(film, { error: { reason: 'failed', message: outside, outside } });
    }
    const untilUs = Math.min(film.lengthUs, film.untilUs + 0.1 * S);
    for (let atUs; (atUs = frameStartUs(film.size, film.number)) < untilUs; film.number++) {
      open++;
      const picture = { fileUs: fileAt(film.parts, atUs), close() { open--; } };
      say(film, { progress: { picture, atUs, picturesUntilUs: frameStartUs(film.size, film.number + 1), soundUntilUs: film.untilUs } });
    }
    const last = Math.round(((untilUs - film.fromUs) * RATE) / S);
    const samples = soundOf(film, film.samples, last);
    const isOver = untilUs === film.lengthUs;
    say(film, { progress: { sound: [samples, samples], picturesUntilUs: isOver ? Infinity : untilUs, soundUntilUs: isOver ? Infinity : untilUs } });
    Object.assign(film, { untilUs, samples: last, atMs: now + 100 / speed });
    if (!isOver) return;
    films = films.filter((other) => other !== film);
    say(film, { result: null });
  };

  /** Calls `f` with each of `all`, and then lets everything come to its end that waits for nothing else. */
  const each = async (all, f) => {
    for (const one of all) f(one);
    if (all.length > 0) await new Promise(setImmediate);
  };
  /** Lets `ms` go by, or fewer where `isDone()` comes true before. */
  const run = async (ms, isDone = () => false) => {
    const end = now + ms;
    await each([null], () => {}); // what the test has called
    while (now < end && !isDone()) {
      const gone = 1 + busyMs();
      now += gone;
      if (context?.state === 'running') ranMs += gone;
      await each([...timers].filter(({ atMs }) => atMs <= now).sort((a, b) => a.atMs - b.atMs), (timer) => timers.delete(timer) && timer.f(...timer.values));
      await each([...sounding].filter(({ endS }) => endS <= context.currentTime), (source) => sounding.delete(source) && source.onended?.());
      await each(letters.splice(0), read);
      await each(films.filter(isDue), make);
      if (now < frameAt) continue;
      frameAt = now + frameMs();
      await each(frames.splice(0), ({ f }) => f(now));
    }
  };

  const engine = new Engine();
  const opening = engine.open(new Blob(['film']));
  await run(5);
  const media = await opening;

  /** Like `media.play`; its pictures go to `shown`. */
  const play = (edit, options) => {
    const parts = partsOf(edit, durationUs);
    ends.add(Math.round((parts.at(-1).endUs * RATE) / S));
    const playback = media.play(edit, {
      ...options,
      onPicture: (picture, atUs) => {
        shown.push({ playback, atUs, fileUs: picture.fileUs, atMs: now });
        picture.close();
      },
    });
    return Object.assign(playback, { parts });
  };

  /** Of each sample that has left the context: how loud it is, all in all, and which ones of the file are in it (the first and the last). */
  const heard = () => {
    const length = Math.floor(ranS() * RATE);
    const [loud, first, last] = [new Float64Array(length), new Float64Array(length).fill(Infinity), new Float64Array(length)];
    for (const { to: rise, buffer: { samples }, beginS, offsetS, endS } of sources) {
      const fall = rise.to;
      const until = Math.min(length, Math.ceil(Math.min(endS, rise.cutS, fall.cutS) * RATE - 1e-6));
      for (let i = Math.ceil(beginS * RATE - 1e-6); i < until; i++) {
        const gain = rise.gain.at(i / RATE) * fall.gain.at(i / RATE);
        const sample = samples[Math.round((i / RATE - beginS + offsetS) * RATE)];
        if (gain <= 0 || !(sample > 0)) continue;
        loud[i] += gain;
        first[i] = Math.min(first[i], sample - 1);
        last[i] = Math.max(last[i], sample - 1);
      }
    }
    return { loud, first, last };
  };

  /**
   * Where what is heard does not go on with the next sample of the file, or is not all there, from its first whole sample to its last one:
   * `{ atS, ms, silentMs, fromUs, untilUs }`, how long it is so, how much of that is silent, and what of the file was last heard before and first
   * behind it.
   */
  const breaks = ({ loud, first, last } = heard()) => {
    const isWhole = (i) => Math.abs(loud[i] - 1) < 1 - FULL && last[i] - first[i] <= 1;
    const all = [];
    let before = 0;
    while (before < loud.length && !isWhole(before)) before++;
    for (let i = before + 1; i < loud.length; i++) {
      if (!isWhole(i)) continue;
      const [gone, steps] = [i - before - 1, first[i] - first[before]];
      if (gone > 0 || steps < 0 || steps > 2) {
        const silent = loud.subarray(before, i).filter((gain) => gain < 1e-3).length;
        const ms = (samples) => (samples * 1000) / RATE;
        all.push({ atS: before / RATE, ms: ms(gone), silentMs: ms(silent), fromUs: ((first[before] + 1) * S) / RATE, untilUs: (first[i] * S) / RATE });
      }
      before = i;
    }
    return all;
  };

  /** When what is heard gets louder or softer from one sample to the next, which is a click, but for where a film ends: `{ atS, from, to }`. */
  const clicks = ({ loud, last } = heard()) => {
    const all = [];
    for (let i = 1; i < loud.length; i++) {
      if (Math.abs(loud[i] - loud[i - 1]) > 0.02 && !(loud[i] === 0 && [0, 1, 2].some((more) => ends.has(last[i - 1] + more)))) all.push({ atS: i / RATE, from: loud[i - 1], to: loud[i] });
    }
    return all;
  };

  return {
    engine, media, run, play, heard, breaks, clicks, shown,
    get context() { return context; },
    get now() { return now; },
    get open() { return open; },
    /** From where in the file `playback` plays right now. */
    placeOf: (playback) => fileAt(playback.parts, playback.positionUs),
    close() {
      engine.close();
      for (const [name, was] of names) {
        if (was) Object.defineProperty(globalThis, name, was);
        else delete globalThis[name];
      }
    },
  };
}
