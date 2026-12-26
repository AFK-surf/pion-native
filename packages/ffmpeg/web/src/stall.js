// Pure stall detector for WebCodecs encoders (video or audio): tracks active running time without
// touching encoders or timers so it can be unit-tested deterministically and shared across codecs.

export const STALL_QUEUE = 8;
export const STALL_UNEMITTED = 30;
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
 *   3. `fedCount - outCount >= stallUnemitted` (catches encoders that drain `encodeQueueSize` without emitting).
 *   In all other states (e.g., slow decoder seeking while a normal encoder holds 2–3 reorder frames),
 *   the stall clock resets to 0.
 * - Counts only active page time: each `tick(queueSize, now)` adds `now - lastTick` when `<= gapMs`.
 *   A gap `> gapMs` (background tab, laptop sleep) resets the stall clock from scratch.
 * - Any output (`out`) or queue drop (`queueSize < lastQueue`) resets the stall clock to 0.
 * - Declares `stalled` once continuous active stall time reaches `limitMs`.
 */
export class StallWatch {
  constructor({ stallQueue = STALL_QUEUE, stallUnemitted = STALL_UNEMITTED, limitMs = STALL_LIMIT_MS, gapMs = STALL_GAP_MS } = {}) {
    this.stallQueue = stallQueue;
    this.stallUnemitted = stallUnemitted;
    this.limitMs = limitMs;
    this.gapMs = gapMs;
    this.fedCount = 0;
    this.outCount = 0;
    this.isFlushing = false;
    this.lastQueue = 0;
    this.lastTick = null;
    this.stalledMs = 0;
  }

  /** Record one item fed into the encoder. */
  fed(queueSize, now) {
    this.fedCount++;
    this.lastQueue = queueSize;
    if (this.lastTick === null) this.lastTick = now;
  }

  /** Record one item emitted by the encoder; always resets stall progress. */
  out(queueSize, now) {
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
      || (this.fedCount - this.outCount) >= this.stallUnemitted;
    if (!waiting) {
      this.stalledMs = 0;
      return false;
    }
    if (dt > 0) this.stalledMs += dt;
    return this.stalledMs >= this.limitMs;
  }

  /** Whether the encoder has reached the stall threshold. */
  get stalled() {
    return this.stalledMs >= this.limitMs;
  }
}
