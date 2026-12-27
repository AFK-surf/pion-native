// Browser WebCodecs `AudioEncoder` wrapper for 48 kHz stereo AAC-LC (`mp4a.40.2`).
//
// Invariants (do not break without updating tests):
// 1. Bitrate is snapped to the four Windows Media Foundation AAC-LC tiers (96/128/160/192 kbps).
// 2. Priming delay is NEVER hard-coded: each runtime is calibrated once with two impulse probes at
//    distinct offsets (2048 and 3072 samples), validated to be identical values in {0, 2048, 2112},
//    and cached; any mismatch, unknown priming, error, or timeout falls back to FFmpeg's `aac`
//    (`twoloop`) encoder.
//    A third impulse, at sample 256, tells whether anything comes of the very first frame: Safari's
//    encoder (27.3) makes nothing of the first 1024 samples it is given, and what it encoded would
//    begin with 21 ms of silence. `lead` is then 1024: so much silence goes in before the sound, and
//    the packet that comes of it is left out. The others keep their number, times and priming.
// 3. `AudioSpecificConfig` is normalized to raw 2-byte ASC (unwrapping Safari's 39-byte ESDS).
// 4. Packet timestamps are derived strictly from 1024-sample AAC-LC frame counts in the 48 kHz
//    timebase (`idx * 1024 - priming`, from the first packet that is kept), never from
//    `EncodedAudioChunk.timestamp`, which avoids both microsecond rounding drift and Safari's
//    input-chunk timestamp jumps.
// 5. Queue depth is bounded (`queueCap`) so 10-minute / 1-hour exports run in constant memory.
// 6. All four encoder fault modes (never emits first packet, stalls mid-stream, throws / async
//    error callback, or `flush()` hangs) fail with `error.outside = 'audio-encode'` so callers
//    cleanly fall back to FFmpeg AAC while keeping picture stream-copy intact.

import { AUDIO_BIT_RATE, SOUND_RATE } from './edit.js';

export const AAC_FRAME_SAMPLES = 1024;
export const AAC_BITRATES = [96_000, 128_000, 160_000, 192_000];
export const ALLOWED_PRIMING_SAMPLES = new Set([0, 2048, 2112]);

const SAMPLE_RATES = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350];
const PROBE_TOTAL_SAMPLES = 12 * AAC_FRAME_SAMPLES; // 12288 samples = 256 ms
const PROBE_IMPULSES = [2048, 3072];
const PROBE_FIRST_FRAME = 256;
const PROBE_TIMEOUT_MS = 4000;
const FIRST_PACKET_TIMEOUT_MS = 4000;
const STALL_TIMEOUT_MS = 4000;
const FLUSH_TIMEOUT_MS = 6000;

const calibrationCache = new Map(); // key -> Promise<entry | null>
const settledCalibration = new Map(); // key -> entry | null (settled results only; never cancelled/in-flight)

/** Creates a browser audio-encode failure tagged so export loops fall back to FFmpeg AAC. */
export function soundEncodeError(cause) {
  const err = cause instanceof Error ? cause : new Error(String(cause));
  const out = new Error(`browser audio encode failed: ${err.message}`, { cause: err });
  out.outside = 'audio-encode';
  return out;
}

/** Snaps any requested AAC bitrate to the nearest Windows Media Foundation supported tier. */
export function snapAudioBitRate(bitRate = AUDIO_BIT_RATE) {
  if (!Number.isFinite(bitRate) || bitRate <= 0) return AUDIO_BIT_RATE;
  let best = AAC_BITRATES[0];
  let bestDiff = Math.abs(bitRate - best);
  for (let i = 1; i < AAC_BITRATES.length; i++) {
    const diff = Math.abs(bitRate - AAC_BITRATES[i]);
    if (diff <= bestDiff) {
      best = AAC_BITRATES[i];
      bestDiff = diff;
    }
  }
  return best;
}

/** Standard 2-byte MPEG-4 AudioSpecificConfig for AAC-LC (objectType=2). */
function defaultAsc(sampleRate = SOUND_RATE, channels = 2) {
  const srIdx = SAMPLE_RATES.indexOf(sampleRate);
  if (srIdx < 0 || channels < 1 || channels > 7) return new Uint8Array([0x11, 0x90]);
  return new Uint8Array([(2 << 3) | (srIdx >> 1), ((srIdx & 1) << 7) | (channels << 3)]);
}

/** Reads an MPEG-4 descriptor's variable-length size field (ISO/IEC 14496-1 §8.3.3). */
function readDescrSize(bytes, pos) {
  let len = 0;
  for (let i = 0; i < 4 && pos < bytes.length; i++) {
    const b = bytes[pos++];
    len = (len << 7) | (b & 0x7f);
    if ((b & 0x80) === 0) return { len, pos };
  }
  return null;
}

/**
 * Normalizes `decoderConfig.description` to a raw AudioSpecificConfig for FFmpeg's MP4 muxer and
 * WebCodecs `AudioDecoder`. Chrome supplies 2-byte ASC (`11 90`); Safari supplies a 39-byte MPEG-4
 * `ES_Descriptor` (`03 ... 04 ... 05 <len> 11 90 ...`), which both `movenc` and Safari's own
 * `AudioDecoder` reject unless unwrapped to the raw 2-byte ASC. Returns `null` when a non-null
 * description cannot be parsed as a valid ASC or ESDS.
 */
export function extractAudioSpecificConfig(description, sampleRate = SOUND_RATE, channels = 2) {
  if (description == null) return defaultAsc(sampleRate, channels);
  const bytes = description instanceof ArrayBuffer
    ? new Uint8Array(description)
    : ArrayBuffer.isView(description)
      ? new Uint8Array(description.buffer, description.byteOffset, description.byteLength)
      : null;
  if (!bytes || bytes.length < 2) return null;
  if (bytes[0] !== 0x03) {
    return bytes.length <= 8 ? bytes.slice() : null;
  }
  // Parse ES_Descriptor (0x03) -> DecoderConfigDescriptor (0x04) -> DecoderSpecificInfo (0x05).
  const es = readDescrSize(bytes, 1);
  if (!es) return null;
  let pos = es.pos + 2; // ES_ID (2 bytes)
  if (pos >= bytes.length) return null;
  const flags = bytes[pos++];
  if (flags & 0x80) pos += 2; // streamDependenceFlag -> dependsOn_ES_ID
  if (flags & 0x40) { // URL_Flag
    if (pos >= bytes.length) return null;
    pos += 1 + bytes[pos];
  }
  if (flags & 0x20) pos += 2; // OCRstreamFlag -> OCR_ES_Id
  const esEnd = Math.min(bytes.length, es.pos + es.len);
  while (pos + 2 <= esEnd) {
    const tag = bytes[pos++];
    const sz = readDescrSize(bytes, pos);
    if (!sz) break;
    pos = sz.pos;
    const subEnd = Math.min(esEnd, pos + sz.len);
    if (tag === 0x04) {
      let dpos = pos + 13; // objectTypeIndication(1) + streamType(1) + bufferSizeDB(3) + maxBitrate(4) + avgBitrate(4)
      while (dpos + 2 <= subEnd) {
        const dtag = bytes[dpos++];
        const dsz = readDescrSize(bytes, dpos);
        if (!dsz) break;
        dpos = dsz.pos;
        if (dtag === 0x05 && dsz.len >= 2 && dsz.len <= 8 && dpos + dsz.len <= subEnd) {
          return bytes.slice(dpos, dpos + dsz.len);
        }
        dpos += dsz.len;
      }
    }
    pos = subEnd;
  }
  return null;
}

/** C muxer (`pion_ffmpeg_web.c`) hardcodes 2-byte `0x11 0x90` (AAC-LC, 48 kHz, stereo). */
function isExpectedAsc(asc) {
  return asc !== null && asc.length >= 2 && asc[0] === 0x11 && asc[1] === 0x90;
}

/** Rejects ADTS-framed packets (we require raw AAC-LC payloads for MP4 muxing). */
function looksLikeAdts(bytes) {
  if (bytes.length < 7 || bytes[0] !== 0xff || (bytes[1] & 0xf6) !== 0xf0) return false;
  const frameLen = ((bytes[3] & 3) << 11) | (bytes[4] << 3) | (bytes[5] >> 5);
  return frameLen === bytes.length;
}

function raceWithTimeout(promise, ms, message) {
  let timer;
  return Promise.race([
    promise,
    new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error(message)), ms);
    }),
  ]).finally(() => clearTimeout(timer));
}

async function measureImpulseOnce(cfg, impulseAt, {
  sampleRate, channels, probeTimeoutMs, AudioEncoderCtor, AudioDecoderCtor, AudioDataCtor, EncodedAudioChunkCtor,
}) {
  const chunks = [];
  let metaDecoderConfig = null;
  let encErr = null;
  const enc = new AudioEncoderCtor({
    output: (chunk, meta) => {
      if (meta?.decoderConfig && !metaDecoderConfig) metaDecoderConfig = meta.decoderConfig;
      const bytes = new Uint8Array(chunk.byteLength);
      chunk.copyTo(bytes);
      chunks.push({ type: chunk.type, timestamp: chunk.timestamp, duration: chunk.duration, bytes });
    },
    error: (e) => { encErr = e; },
  });
  try {
    enc.configure(cfg);
    const planar = new Float32Array(PROBE_TOTAL_SAMPLES * channels);
    for (let ch = 0; ch < channels; ch++) planar[ch * PROBE_TOTAL_SAMPLES + impulseAt] = 0.9;
    const ad = new AudioDataCtor({
      format: 'f32-planar',
      sampleRate,
      numberOfFrames: PROBE_TOTAL_SAMPLES,
      numberOfChannels: channels,
      timestamp: 0,
      data: planar,
    });
    try {
      enc.encode(ad);
    } finally {
      ad.close();
    }
    await raceWithTimeout(enc.flush(), probeTimeoutMs, 'audio encoder probe flush timed out');
  } finally {
    if (enc.state !== 'closed') enc.close();
  }
  if (encErr) throw encErr;
  if (chunks.length < Math.floor(PROBE_TOTAL_SAMPLES / AAC_FRAME_SAMPLES)) return null;
  for (const c of chunks) {
    if (c.bytes.length === 0 || looksLikeAdts(c.bytes)) return null;
  }

  const asc = extractAudioSpecificConfig(metaDecoderConfig?.description, sampleRate, channels);
  if (!isExpectedAsc(asc)) return null;
  const decoded = [];
  let decErr = null;
  const dec = new AudioDecoderCtor({
    output: (audioData) => {
      try {
        const ch0 = new Float32Array(audioData.numberOfFrames);
        audioData.copyTo(ch0, { planeIndex: 0, format: 'f32-planar' });
        decoded.push(ch0);
      } finally {
        audioData.close();
      }
    },
    error: (e) => { decErr = e; },
  });
  try {
    // Always pass the unwrapped 2-byte ASC (not Safari's raw 39-byte ESDS, which Safari's own AudioDecoder rejects).
    const decCfg = {
      codec: metaDecoderConfig?.codec ?? 'mp4a.40.2',
      sampleRate: metaDecoderConfig?.sampleRate ?? sampleRate,
      numberOfChannels: metaDecoderConfig?.numberOfChannels ?? channels,
      description: asc,
    };
    dec.configure(decCfg);
    for (let i = 0; i < chunks.length; i++) {
      const c = chunks[i];
      dec.decode(new EncodedAudioChunkCtor({
        type: c.type ?? 'key',
        timestamp: Math.round((i * AAC_FRAME_SAMPLES * 1e6) / sampleRate),
        duration: Math.round((AAC_FRAME_SAMPLES * 1e6) / sampleRate),
        data: c.bytes,
      }));
    }
    await raceWithTimeout(dec.flush(), probeTimeoutMs, 'audio decoder probe flush timed out');
  } finally {
    if (dec.state !== 'closed') dec.close();
  }
  if (decErr) throw decErr;

  let totalDecoded = 0;
  for (const part of decoded) totalDecoded += part.length;
  if (totalDecoded < PROBE_TOTAL_SAMPLES) return null;
  let peakVal = 0;
  let peakIdx = -1;
  let offset = 0;
  for (const part of decoded) {
    for (let i = 0; i < part.length; i++) {
      const v = Math.abs(part[i]);
      if (v > peakVal) {
        peakVal = v;
        peakIdx = offset + i;
      }
    }
    offset += part.length;
  }
  if (peakVal < 0.25 || peakIdx < 0) return null;
  const priming = peakIdx - impulseAt;
  return { priming, asc, short: chunks.length * AAC_FRAME_SAMPLES < PROBE_TOTAL_SAMPLES + priming };
}

async function calibrate({
  bitRate, sampleRate, channels, probeTimeoutMs, AudioEncoderCtor, AudioDecoderCtor, AudioDataCtor, EncodedAudioChunkCtor,
}) {
  if (!AudioEncoderCtor || !AudioDecoderCtor || !AudioDataCtor || !EncodedAudioChunkCtor) return null;
  const snapped = snapAudioBitRate(bitRate);
  const candidates = [
    { codec: 'mp4a.40.2', sampleRate, numberOfChannels: channels, bitrate: snapped, aac: { format: 'aac' } },
    { codec: 'mp4a.40.2', sampleRate, numberOfChannels: channels, bitrate: snapped },
  ];
  let chosen = null;
  for (const cfg of candidates) {
    try {
      const res = await raceWithTimeout(AudioEncoderCtor.isConfigSupported(cfg), probeTimeoutMs, 'isConfigSupported timed out');
      if (res?.supported) {
        chosen = { ...cfg, ...(res.config ?? {}), codec: 'mp4a.40.2', sampleRate, numberOfChannels: channels, bitrate: snapped };
        if (cfg.aac) chosen.aac = { format: 'aac' };
        break;
      }
    } catch {
      // Try next candidate.
    }
  }
  if (!chosen) return null;

  try {
    const first = await measureImpulseOnce(chosen, PROBE_IMPULSES[0], {
      sampleRate, channels, probeTimeoutMs, AudioEncoderCtor, AudioDecoderCtor, AudioDataCtor, EncodedAudioChunkCtor,
    });
    if (!first || !isExpectedAsc(first.asc) || !ALLOWED_PRIMING_SAMPLES.has(first.priming)) return null;
    const second = await measureImpulseOnce(chosen, PROBE_IMPULSES[1], {
      sampleRate, channels, probeTimeoutMs, AudioEncoderCtor, AudioDecoderCtor, AudioDataCtor, EncodedAudioChunkCtor,
    });
    if (!second || !isExpectedAsc(second.asc) || second.priming !== first.priming) return null;
    // (with less priming than a frame there is no packet before the sound that could be left out)
    let lead = 0;
    if (first.priming >= AAC_FRAME_SAMPLES) {
      const early = await measureImpulseOnce(chosen, PROBE_FIRST_FRAME, {
        sampleRate, channels, probeTimeoutMs, AudioEncoderCtor, AudioDecoderCtor, AudioDataCtor, EncodedAudioChunkCtor,
      });
      if (early?.priming !== first.priming) lead = AAC_FRAME_SAMPLES;
    }
    // Android's AAC encoder can keep the last packet even on flush. Give it two frames of silence to finish on.
    const tail = first.short || second.short ? 2 * AAC_FRAME_SAMPLES : 0;
    return { config: chosen, priming: first.priming, lead, tail, asc: first.asc, sampleRate, channels, bitRate: snapped };
  } catch {
    return null;
  }
}

/**
 * Probes and calibrates the browser's `AudioEncoder` once per `(sampleRate, channels, snappedBitRate)`
 * and caches the result. Intended to be kicked off in idle time right after the engine loads so the
 * first export pays zero calibration wait; if an export starts while calibration is still running,
 * it awaits the same promise. Aborting `signal` only cancels the caller's await without poisoning cache.
 */
export function warmSoundEncoder({
  bitRate = AUDIO_BIT_RATE,
  sampleRate = SOUND_RATE,
  channels = 2,
  signal,
  probeTimeoutMs = PROBE_TIMEOUT_MS,
  AudioEncoderCtor = globalThis.AudioEncoder,
  AudioDecoderCtor = globalThis.AudioDecoder,
  AudioDataCtor = globalThis.AudioData,
  EncodedAudioChunkCtor = globalThis.EncodedAudioChunk,
  useCache = true,
} = {}) {
  const snapped = snapAudioBitRate(bitRate);
  const key = `${sampleRate}:${channels}:${snapped}`;
  let pending = useCache ? calibrationCache.get(key) : undefined;
  if (!pending) {
    pending = calibrate({
      bitRate: snapped, sampleRate, channels, probeTimeoutMs, AudioEncoderCtor, AudioDecoderCtor, AudioDataCtor, EncodedAudioChunkCtor,
    });
    if (useCache) {
      calibrationCache.set(key, pending);
      pending.then((value) => {
        if (calibrationCache.get(key) === pending) settledCalibration.set(key, value ?? null);
      }, () => {});
    }
  }
  if (!signal) return pending;
  if (signal.aborted) return Promise.reject(signal.reason);
  return new Promise((resolve, reject) => {
    const onAbort = () => reject(signal.reason);
    signal.addEventListener('abort', onAbort, { once: true });
    pending.then(
      (value) => {
        signal.removeEventListener('abort', onAbort);
        resolve(value);
      },
      (error) => {
        signal.removeEventListener('abort', onAbort);
        reject(error);
      },
    );
  });
}

/** Clears the per-worker calibration cache (for tests). */
export function resetSoundEncoderCache() {
  calibrationCache.clear();
  settledCalibration.clear();
}

/** Seeds the per-worker calibration cache (including confirmed unavailable `null` results) across exporter restarts. */
export function seedSoundCalibration(entries) {
  if (!entries || typeof entries !== 'object') return;
  for (const [key, value] of Object.entries(entries)) {
    if (calibrationCache.has(key)) continue;
    if (value === null) {
      settledCalibration.set(key, null);
      calibrationCache.set(key, Promise.resolve(null));
    } else if (value && typeof value === 'object') {
      const normalized = {
        ...value,
        asc: value.asc instanceof Uint8Array ? value.asc : new Uint8Array(value.asc),
      };
      settledCalibration.set(key, normalized);
      calibrationCache.set(key, Promise.resolve(normalized));
    }
  }
}

/** Returns settled calibration entries (both calibrated configs and confirmed unavailable `null` entries) for cloning back. */
export async function readSoundCalibration() {
  const out = {};
  for (const [key, value] of settledCalibration) {
    out[key] = value === null
      ? null
      : { ...value, asc: value.asc instanceof Uint8Array ? value.asc : new Uint8Array(value.asc) };
  }
  return Object.keys(out).length > 0 ? out : null;
}

/**
 * Streams 48 kHz planar float32 audio (`[left]` or `[left, right]`) through one WebCodecs
 * `AudioEncoder` and invokes `onPacket({ bytes, ptsSamples, durSamples })` with raw AAC-LC packets
 * stamped strictly on the 48 kHz sample grid (`idx * 1024 - priming`). `lead` samples of silence go in
 * before the first of them and `tail` after the last. Neither changes the length of the sound.
 */
export class SoundEncoder {
  enc = null;
  closed = false;
  failure = null;
  fedSamples = 0;
  emittedPackets = 0;
  flushing = false;
  pendingLast = null;
  firstTimer = null;
  stallTimer = null;
  wake = null;
  failReject = null;

  constructor({
    config,
    priming,
    lead = 0,
    tail = 0,
    sampleRate = SOUND_RATE,
    channels = 2,
    onPacket,
    signal,
    queueCap = 8,
    firstPacketTimeoutMs = FIRST_PACKET_TIMEOUT_MS,
    stallTimeoutMs = STALL_TIMEOUT_MS,
    flushTimeoutMs = FLUSH_TIMEOUT_MS,
    AudioEncoderCtor = globalThis.AudioEncoder,
    AudioDataCtor = globalThis.AudioData,
  }) {
    if (!ALLOWED_PRIMING_SAMPLES.has(priming)) {
      throw soundEncodeError(new Error(`unsupported priming delay: ${priming}`));
    }
    Object.assign(this, {
      config, priming, lead, tail, sampleRate, channels, onPacket, signal, queueCap,
      firstPacketTimeoutMs, stallTimeoutMs, flushTimeoutMs, AudioDataCtor,
    });
    this.failed = new Promise((_, reject) => {
      this.failReject = reject;
    });
    this.failed.catch(() => {});
    this.onAbort = () => {
      this.clearTimers();
      this.ring();
    };
    signal?.addEventListener('abort', this.onAbort);
    try {
      this.enc = new AudioEncoderCtor({
        output: (chunk) => this.handleChunk(chunk),
        error: (err) => this.fail(soundEncodeError(err)),
      });
      this.enc.ondequeue = () => {
        if ((this.enc?.encodeQueueSize ?? 0) === 0 && this.stallTimer !== null) {
          const backlogSamples = this.fedSamples + this.lead + this.priming - this.emittedPackets * AAC_FRAME_SAMPLES;
          if (backlogSamples <= 16 * AAC_FRAME_SAMPLES) {
            clearTimeout(this.stallTimer);
            this.stallTimer = null;
          }
        }
        this.ring();
      };
      this.enc.configure(config);
    } catch (err) {
      this.close();
      throw soundEncodeError(err);
    }
  }

  ring() {
    const w = this.wake;
    this.wake = null;
    w?.();
  }

  clearTimers() {
    if (this.firstTimer !== null) {
      clearTimeout(this.firstTimer);
      this.firstTimer = null;
    }
    if (this.stallTimer !== null) {
      clearTimeout(this.stallTimer);
      this.stallTimer = null;
    }
  }

  fail(error) {
    if (this.failure !== null) return;
    this.failure = error;
    this.clearTimers();
    this.failReject(error);
    this.ring();
  }

  check() {
    this.signal?.throwIfAborted();
    if (this.failure !== null) throw this.failure;
  }

  armTimers() {
    if (this.closed || this.failure !== null || this.signal?.aborted) return;
    if (this.emittedPackets === 0) {
      const stalledAtStart = (this.enc?.encodeQueueSize ?? 0) >= this.queueCap || this.fedSamples >= this.priming + 4 * AAC_FRAME_SAMPLES;
      if (this.firstTimer === null && this.fedSamples > 0 && stalledAtStart) {
        this.firstTimer = setTimeout(() => {
          this.fail(soundEncodeError(new Error('audio encoder produced no packets')));
        }, this.firstPacketTimeoutMs);
      }
      return;
    }
    const backlogSamples = this.fedSamples + this.lead + this.priming - this.emittedPackets * AAC_FRAME_SAMPLES;
    const busy = (this.enc?.encodeQueueSize ?? 0) > 0 || backlogSamples > 16 * AAC_FRAME_SAMPLES;
    if (!busy) {
      if (this.stallTimer !== null) {
        clearTimeout(this.stallTimer);
        this.stallTimer = null;
      }
      return;
    }
    if (this.stallTimer === null) {
      this.stallTimer = setTimeout(() => {
        this.fail(soundEncodeError(new Error('audio encoder stalled mid-stream')));
      }, this.stallTimeoutMs);
    }
  }

  handleChunk(chunk) {
    if (this.closed || this.failure !== null || this.signal?.aborted) return;
    const bytes = new Uint8Array(chunk.byteLength);
    chunk.copyTo(bytes);
    if (bytes.length === 0) {
      this.fail(soundEncodeError(new Error('audio encoder produced an empty packet')));
      return;
    }
    if (this.firstTimer !== null) {
      clearTimeout(this.firstTimer);
      this.firstTimer = null;
    }
    if (this.stallTimer !== null) {
      clearTimeout(this.stallTimer);
      this.stallTimer = null;
    }
    const ptsSamples = this.emittedPackets * AAC_FRAME_SAMPLES - this.lead - this.priming;
    this.emittedPackets++;
    if (ptsSamples < -this.priming || (this.flushing && ptsSamples >= this.fedSamples)) {
      this.ring();
      return;
    }
    const next = { bytes, ptsSamples, durSamples: AAC_FRAME_SAMPLES };
    if (this.pendingLast !== null) {
      try {
        this.onPacket(this.pendingLast);
      } catch (err) {
        this.fail(err);
        return;
      }
    }
    this.pendingLast = next;
    this.armTimers();
    this.ring();
  }

  /** Encodes one planar PCM chunk (`[left]` or `[left, right]` Float32Array at 48 kHz). */
  async encode(sides) {
    this.check();
    const left = sides[0];
    const n = left.length;
    if (n === 0) return;
    const right = sides[1] ?? left; // mono duplicates at unity gain, matching Mix.add
    while (this.enc.encodeQueueSize >= this.queueCap) {
      this.armTimers();
      this.check();
      await new Promise((resolve) => {
        this.wake = resolve;
      });
      this.check();
    }
    const lead = this.fedSamples === 0 ? this.lead : 0; // silence, in one with the first sound
    const frames = lead + n;
    const planar = new Float32Array(frames * this.channels);
    planar.set(left, lead);
    if (this.channels >= 2) planar.set(right, frames + lead);
    const tsUs = Math.round(((this.fedSamples + this.lead - lead) * 1e6) / this.sampleRate);
    let ad = null;
    try {
      ad = new this.AudioDataCtor({
        format: 'f32-planar',
        sampleRate: this.sampleRate,
        numberOfFrames: frames,
        numberOfChannels: this.channels,
        timestamp: tsUs,
        data: planar,
      });
      this.enc.encode(ad);
    } catch (err) {
      const wrapped = this.failure ?? soundEncodeError(err);
      this.fail(wrapped);
      throw wrapped;
    } finally {
      ad?.close();
    }
    if (!this.flushing) this.fedSamples += n;
    this.armTimers();
  }

  /** Flushes remaining packets, trims final packet duration to exact `fedSamples`, and checks completeness. */
  async flush() {
    this.check();
    if (this.fedSamples === 0) return;
    this.flushing = true; // even packets that arrive during encode() stop at the original sample count
    if (this.tail) {
      await this.encode([new Float32Array(this.tail)]);
      this.check();
    }
    this.clearTimers();
    let flushTimer = null;
    let onAbort = null;
    try {
      const racers = [
        this.enc.flush().catch((err) => {
          throw this.failure ?? soundEncodeError(err);
        }),
        this.failed,
        new Promise((_, reject) => {
          flushTimer = setTimeout(() => {
            const err = soundEncodeError(new Error('audio encoder flush timed out'));
            this.fail(err);
            reject(err);
          }, this.flushTimeoutMs);
        }),
      ];
      if (this.signal) {
        racers.push(new Promise((_, reject) => {
          if (this.signal.aborted) return reject(this.signal.reason);
          onAbort = () => reject(this.signal.reason);
          this.signal.addEventListener('abort', onAbort, { once: true });
        }));
      }
      await Promise.race(racers);
    } finally {
      if (flushTimer !== null) clearTimeout(flushTimer);
      if (onAbort && this.signal) this.signal.removeEventListener('abort', onAbort);
    }
    this.check();
    if (this.emittedPackets * AAC_FRAME_SAMPLES < this.fedSamples + this.lead + this.priming) {
      const err = soundEncodeError(new Error(
        `audio encoder packet count too short: got ${this.emittedPackets} frames (${this.emittedPackets * AAC_FRAME_SAMPLES} samples) for ${this.fedSamples} + ${this.lead} + ${this.priming} samples`,
      ));
      this.fail(err);
      throw err;
    }
    if (this.pendingLast !== null) {
      const last = this.pendingLast;
      this.pendingLast = null;
      if (last.ptsSamples < this.fedSamples) {
        const remaining = this.fedSamples - last.ptsSamples;
        this.onPacket({ ...last, durSamples: Math.max(1, Math.min(AAC_FRAME_SAMPLES, remaining)) });
      }
    }
  }

  close() {
    if (this.closed) return;
    this.closed = true;
    this.clearTimers();
    this.signal?.removeEventListener('abort', this.onAbort);
    this.pendingLast = null;
    this.ring();
    if (this.enc !== null && this.enc.state !== 'closed') {
      try {
        this.enc.close();
      } catch {
        // Ignore close errors during teardown.
      }
    }
  }
}
