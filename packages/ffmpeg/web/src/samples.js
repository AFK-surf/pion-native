// The sound of a file as what recognizes speech takes it: one channel, 16000 samples a second.

import { SOUND_RATE } from './edit.js';

export const SAMPLES_RATE = 16_000;
const STEP = SOUND_RATE / SAMPLES_RATE;
const HALF = 48; // taps on either side of a sample
// Lets through what lies below 7 kHz and nothing from 8 kHz on, which would come back as other tones.
const TAPS = Float32Array.from({ length: 2 * HALF + 1 }, (_, i) => {
  const t = i - HALF;
  const cut = 7500 / SOUND_RATE;
  const wave = t === 0 ? 2 * cut : Math.sin(2 * Math.PI * cut * t) / (Math.PI * t);
  return wave * (0.42 + 0.5 * Math.cos((Math.PI * t) / (HALF + 1)) + 0.08 * Math.cos((2 * Math.PI * t) / (HALF + 1)));
});

/** Takes one channel at 48 kHz, piece by piece, and fills `out` with every third of its samples, the first one first. */
export class Thinner {
  held = new Float32Array(HALF); // what lies before the first sample is silence
  made = 0;

  constructor(out) {
    this.out = out;
  }

  take(piece) {
    const all = new Float32Array(this.held.length + piece.length);
    all.set(this.held);
    all.set(piece, this.held.length);
    let at = 0;
    for (; at + TAPS.length <= all.length && this.made < this.out.length; at += STEP) {
      let sum = 0;
      for (let i = 0; i < TAPS.length; i++) sum += all[at + i] * TAPS[i];
      this.out[this.made++] = sum;
    }
    this.held = all.slice(at);
  }

  /** The rest: behind the last piece it is silent. */
  end() {
    this.take(new Float32Array(HALF + STEP));
  }
}

/** The sound of `blob` from `startUs` to `endUs`, silent where there is none. `breathe` lets messages in between. */
export async function samplesOf(ff, { blob, cutShort }, { startUs, endUs, signal, breathe }) {
  const out = new Float32Array(Math.round(((endUs - startUs) * SAMPLES_RATE) / 1e6));
  const thinner = new Thinner(out);
  const job = ff.openJob(blob, null, {
    parts: [{ startUs, endUs, speed: 1 }], video: false, audio: true, decodeOutside: false, encodeOutside: true, cutShort,
    width: 0, height: 0, fpsNum: 0, fpsDen: 1, videoBitRate: 0, audioBitRate: 0, videoFilters: '', audioFilters: 'aresample=async=1:first_pts=0',
  });
  try {
    let rested = performance.now();
    for (let piece; (piece = job.pullSound()) !== false && thinner.made < out.length; ) {
      if (piece === null) job.step();
      else thinner.take(piece.length === 1 ? piece[0] : piece[0].map((left, i) => (left + piece[1][i]) / 2));
      if (performance.now() - rested > 50) {
        await breathe();
        signal.throwIfAborted();
        rested = performance.now();
      }
    }
  } finally {
    job.close();
  }
  thinner.end();
  return out;
}
