// Pure stall detector for WebCodecs encoders (video or audio): tracks active running time without
// touching encoders or timers so it can be unit-tested deterministically and shared across codecs.

export const STALL_QUEUE = 8;
export const STALL_UNEMITTED = 30;
export const STALL_AHEAD = 100;
export const STALL_HELD_MS = 500;
export const STALL_LIMIT_MS = 4000;
export const STALL_TICK_MS = 500;
export const STALL_GAP_MS = 1500;

/**
 * Pure state machine deciding whether an encoder has stopped producing output.
 *
 * Rules:
 * - Only counts stall time when the pipeline is actually waiting on the encoder (one of three cases):
 *   1. `flushing()` was called (catches hangs during `flush()` even if all items were already emitted);
 *   2. `queueSize >= stallQueue` (the pump paused feeding because the encoder queue is full);
 *   3. `fedCount - outCount >= stallUnemitted + usual` (catches encoders that drain `encodeQueueSize` without emitting), where
 *      `usual` is the most that were in it when it emitted one.
 *   In all other states (e.g., slow decoder seeking while a normal encoder holds 2–3 reorder frames),
 *   the stall clock resets to 0.
 * - Counts only active page time: each `tick(queueSize, now)` adds `now - lastTick` when `<= gapMs`.
 *   A gap `> gapMs` (background tab, laptop sleep) resets the stall clock from scratch.
 * - Any output (`out`) or queue drop (`queueSize < lastQueue`) resets the stall clock to 0.
 * - Declares `stalled` once continuous active stall time reaches `limitMs`.
 *
 * One that looks ahead is not stalled. x264, which Firefox has on Linux, holds some 45 pictures all the time, and of 4K it does a
 * handful a second. So, before the first output, each item fed resets the clock too, until the encoder took on more than
 * `stallAhead`: one is fed as soon as it took one, and so the queue is never seen to drop. And `flush()` may emit nothing before
 * all that it holds is done: `heldMs` for each is added to `limitMs` there.
 */
export class StallWatch {
  constructor({
    stallQueue = STALL_QUEUE, stallUnemitted = STALL_UNEMITTED, stallAhead = STALL_AHEAD, limitMs = STALL_LIMIT_MS, heldMs = STALL_HELD_MS,
    gapMs = STALL_GAP_MS,
  } = {}) {
    this.stallQueue = stallQueue;
    this.stallUnemitted = stallUnemitted;
    this.stallAhead = stallAhead;
    this.heldMs = heldMs;
    this.limitMs = limitMs;
    this.gapMs = gapMs;
    this.fedCount = 0;
    this.outCount = 0;
    this.usual = 0;
    this.isFlushing = false;
    this.lastQueue = 0;
    this.lastTick = null;
    this.stalledMs = 0;
  }

  /** Record one item fed into the encoder. */
  fed(queueSize, now) {
    this.fedCount++;
    if (this.outCount === 0 && this.fedCount - queueSize <= this.stallAhead) this.stalledMs = 0; // there was room for it
    this.lastQueue = queueSize;
    if (this.lastTick === null) this.lastTick = now;
  }

  /** Record one item emitted by the encoder; always resets stall progress. */
  out(queueSize, now) {
    this.usual = Math.max(this.usual, this.fedCount - this.outCount);
    this.outCount++;
    this.stalledMs = 0;
    this.lastQueue = queueSize;
    this.lastTick = now;
  }

  /** Mark that the encoder entered `flush()`; arms stall detection even when few items were fed. */
  flushing(queueSize, now) {
    this.isFlushing = true;
    this.lastQueue = queueSize;
    this.lastTick = now;
  }

  /** Advance active time to `now` with current `queueSize`; returns whether the encoder is stalled. */
  tick(queueSize, now) {
    if (this.lastTick === null) {
      this.lastTick = now;
      this.lastQueue = queueSize;
      return false;
    }
    const dt = now - this.lastTick;
    this.lastTick = now;
    if (dt > this.gapMs) {
      this.stalledMs = 0;
      this.lastQueue = queueSize;
      return false;
    }
    if (queueSize < this.lastQueue) {
      this.stalledMs = 0;
      this.lastQueue = queueSize;
      return false;
    }
    this.lastQueue = queueSize;
    const waiting = this.isFlushing
      || queueSize >= this.stallQueue
      || (this.fedCount - this.outCount) >= this.stallUnemitted + this.usual;
    if (!waiting) {
      this.stalledMs = 0;
      return false;
    }
    if (dt > 0) this.stalledMs += dt;
    return this.stalled;
  }

  /** Whether the encoder has reached the stall threshold. */
  get stalled() {
    const held = this.isFlushing ? this.fedCount - this.lastQueue - this.outCount : 0;
    return this.stalledMs >= this.limitMs + held * this.heldMs;
  }
}
