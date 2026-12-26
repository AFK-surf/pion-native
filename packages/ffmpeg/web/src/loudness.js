// ITU-R BS.1770-4 integrated loudness (LUFS) with K-weighting and 400 ms / 100 ms gated blocks, fused with optional
// waveform peak binning so `peaks()` measures loudness in the same decode pass without a second read.

export const LOUDNESS_RATE = 48000;

const ABS_GATE = 10 ** ((-70 + 0.691) / 10);
// What a filter still holds of a sound long gone. Below this it is nothing: numbers near the smallest there are take a processor of Intel's ten times as long.
const NOTHING = 1e-20;
const still = (z) => (z > NOTHING || z < -NOTHING ? z : 0);

/**
 * Two-stage K-weighting biquad coefficients (`[b0, b1, b2, a1, a2]` each, normalized with `a0 = 1`) for `sampleRate`.
 * At 48 kHz these are the exact ITU-R BS.1770-4 Tables 1 & 2 constants; other rates use the bilinear transform matching
 * FFmpeg's `ebur128`.
 */
export function biquadCoeffs(sampleRate) {
  if (sampleRate === 48000) {
    return {
      s1: [1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585],
      s2: [1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621],
    };
  }
  const db = 3.999843853973347;
  const f1 = 1681.974450955533;
  const q1 = 0.7071752369554196;
  const k1 = Math.tan((Math.PI * f1) / sampleRate);
  const vh = 10 ** (db / 20);
  const vb = vh ** 0.4996667741545416;
  const a01 = 1 + k1 / q1 + k1 * k1;
  const s1 = [
    (vh + (vb * k1) / q1 + k1 * k1) / a01,
    (2 * (k1 * k1 - vh)) / a01,
    (vh - (vb * k1) / q1 + k1 * k1) / a01,
    (2 * (k1 * k1 - 1)) / a01,
    (1 - k1 / q1 + k1 * k1) / a01,
  ];
  const f2 = 38.13547087602444;
  const q2 = 0.5003270373238773;
  const k2 = Math.tan((Math.PI * f2) / sampleRate);
  const a02 = 1 + k2 / q2 + k2 * k2;
  const s2 = [1.0, -2.0, 1.0, (2 * (k2 * k2 - 1)) / a02, (1 - k2 / q2 + k2 * k2) / a02];
  return { s1, s2 };
}

/**
 * Streaming ITU-R BS.1770-4 integrated loudness meter over interleaved 32-bit float PCM.
 * Expects 1 channel (measured as dual-mono, matching playback/export duplicating mono to both sides) or 2 channels
 * (stereo or FFmpeg float stereo downmix of multichannel sources).
 */
export class LoudnessMeter {
  constructor(sampleRate, channels) {
    if (channels !== 1 && channels !== 2) throw new RangeError('loudness meter expects 1 or 2 channels');
    this.sampleRate = sampleRate;
    this.channels = channels;
    this.hop = Math.round(sampleRate / 10);
    const { s1, s2 } = biquadCoeffs(sampleRate);
    this.s1 = s1;
    this.s2 = s2;
    this.z1a = new Float64Array(channels);
    this.z1b = new Float64Array(channels);
    this.z2a = new Float64Array(channels);
    this.z2b = new Float64Array(channels);
    this.hopEnergy = 0;
    this.hopPos = 0;
    this.ring = new Float64Array(4);
    this.ringCount = 0;
    this.blocks = [];
  }

  /**
   * Feeds `frames` interleaved Float32 frames into the BS.1770 meter. When `peaksOut` is provided (a `Float32Array` of
   * length > 0 with `durationUs > 0`), also updates peak waveform bins (clamped to 0..1) in the same pass.
   */
  pushFloat32(samples, frames, peaksOut = null, ptsUs = 0, durationUs = 0) {
    const ch = this.channels;
    const [b0, b1, b2, a1, a2] = this.s1;
    const [c0, c1, c2, d1, d2] = this.s2;
    const { hop, ring, blocks } = this;
    const inv4Hop = 1 / (4 * hop);
    let { hopEnergy, hopPos, ringCount } = this;

    const doPeaks = peaksOut !== null && peaksOut.length > 0 && durationUs > 0;
    const count = doPeaks ? peaksOut.length : 0;
    const binScale = doPeaks ? count / durationUs : 0;
    const binStep = doPeaks ? (1e6 / this.sampleRate) * binScale : 0;
    let binPos = doPeaks ? ptsUs * binScale : 0;
    let curBin = -1;
    let curMax = 0;

    if (ch === 2) {
      let z1a0 = this.z1a[0];
      let z1b0 = this.z1b[0];
      let z2a0 = this.z2a[0];
      let z2b0 = this.z2b[0];
      let z1a1 = this.z1a[1];
      let z1b1 = this.z1b[1];
      let z2a1 = this.z2a[1];
      let z2b1 = this.z2b[1];
      for (let i = 0, base = 0; i < frames; i++, base += 2) {
        const x0 = samples[base];
        const x1 = samples[base + 1];
        if (doPeaks) {
          const bin = Math.floor(binPos);
          binPos += binStep;
          const a = x0 < 0 ? -x0 : x0;
          const b = x1 < 0 ? -x1 : x1;
          const pk = a > b ? a : b;
          if (bin === curBin) {
            if (pk > curMax) curMax = pk;
          } else {
            if (curBin >= 0 && curBin < count) {
              const v = curMax > 1 ? 1 : curMax;
              if (v > peaksOut[curBin]) peaksOut[curBin] = v;
            }
            curBin = bin;
            curMax = pk;
          }
        }
        const y10 = b0 * x0 + z1a0;
        z1a0 = b1 * x0 - a1 * y10 + z1b0;
        z1b0 = b2 * x0 - a2 * y10;
        const y20 = c0 * y10 + z2a0;
        z2a0 = c1 * y10 - d1 * y20 + z2b0;
        z2b0 = c2 * y10 - d2 * y20;

        const y11 = b0 * x1 + z1a1;
        z1a1 = b1 * x1 - a1 * y11 + z1b1;
        z1b1 = b2 * x1 - a2 * y11;
        const y21 = c0 * y11 + z2a1;
        z2a1 = c1 * y11 - d1 * y21 + z2b1;
        z2b1 = c2 * y11 - d2 * y21;

        hopEnergy += y20 * y20 + y21 * y21;
        if (++hopPos === hop) {
          ring[ringCount & 3] = hopEnergy;
          ringCount++;
          if (ringCount >= 4) {
            const z = (ring[0] + ring[1] + ring[2] + ring[3]) * inv4Hop;
            if (z > ABS_GATE) blocks.push(z);
          }
          hopEnergy = 0;
          hopPos = 0;
          z1a0 = still(z1a0);
          z1b0 = still(z1b0);
          z2a0 = still(z2a0);
          z2b0 = still(z2b0);
          z1a1 = still(z1a1);
          z1b1 = still(z1b1);
          z2a1 = still(z2a1);
          z2b1 = still(z2b1);
        }
      }
      this.z1a[0] = z1a0;
      this.z1b[0] = z1b0;
      this.z2a[0] = z2a0;
      this.z2b[0] = z2b0;
      this.z1a[1] = z1a1;
      this.z1b[1] = z1b1;
      this.z2a[1] = z2a1;
      this.z2b[1] = z2b1;
    } else {
      let z1a0 = this.z1a[0];
      let z1b0 = this.z1b[0];
      let z2a0 = this.z2a[0];
      let z2b0 = this.z2b[0];
      for (let i = 0; i < frames; i++) {
        const x0 = samples[i];
        if (doPeaks) {
          const bin = Math.floor(binPos);
          binPos += binStep;
          const pk = x0 < 0 ? -x0 : x0;
          if (bin === curBin) {
            if (pk > curMax) curMax = pk;
          } else {
            if (curBin >= 0 && curBin < count) {
              const v = curMax > 1 ? 1 : curMax;
              if (v > peaksOut[curBin]) peaksOut[curBin] = v;
            }
            curBin = bin;
            curMax = pk;
          }
        }
        const y10 = b0 * x0 + z1a0;
        z1a0 = b1 * x0 - a1 * y10 + z1b0;
        z1b0 = b2 * x0 - a2 * y10;
        const y20 = c0 * y10 + z2a0;
        z2a0 = c1 * y10 - d1 * y20 + z2b0;
        z2b0 = c2 * y10 - d2 * y20;

        hopEnergy += 2 * y20 * y20;
        if (++hopPos === hop) {
          ring[ringCount & 3] = hopEnergy;
          ringCount++;
          if (ringCount >= 4) {
            const z = (ring[0] + ring[1] + ring[2] + ring[3]) * inv4Hop;
            if (z > ABS_GATE) blocks.push(z);
          }
          hopEnergy = 0;
          hopPos = 0;
          z1a0 = still(z1a0);
          z1b0 = still(z1b0);
          z2a0 = still(z2a0);
          z2b0 = still(z2b0);
        }
      }
      this.z1a[0] = z1a0;
      this.z1b[0] = z1b0;
      this.z2a[0] = z2a0;
      this.z2b[0] = z2b0;
    }

    if (doPeaks && curBin >= 0 && curBin < count) {
      const v = curMax > 1 ? 1 : curMax;
      if (v > peaksOut[curBin]) peaksOut[curBin] = v;
    }
    this.hopEnergy = hopEnergy;
    this.hopPos = hopPos;
    this.ringCount = ringCount;
  }

  /** Integrated loudness in LUFS, or `null` if shorter than 400 ms or below the -70 LUFS absolute gate. */
  integrated() {
    const n = this.blocks.length;
    if (n === 0) return null;
    let sum = 0;
    for (let i = 0; i < n; i++) sum += this.blocks[i];
    const relGate = (sum / n) * 0.1;
    let rSum = 0;
    let rCount = 0;
    for (let i = 0; i < n; i++) {
      const z = this.blocks[i];
      if (z > relGate) {
        rSum += z;
        rCount++;
      }
    }
    if (rCount === 0) return null;
    return -0.691 + 10 * Math.log10(rSum / rCount);
  }
}
