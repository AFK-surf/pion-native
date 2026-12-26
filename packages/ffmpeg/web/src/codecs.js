// What the browser decodes and encodes by itself, and how WebCodecs wants it named.

const hex = (n) => n.toString(16).padStart(2, '0');

function avc(description) {
  if (description?.[0] === 1) {
    if (description.length < 7) return null;
    return { codec: `avc1.${hex(description[1])}${hex(description[2])}${hex(description[3])}`, description };
  }
  // MPEG-TS and AVI keep the stream as Annex B: the numbers are in its sequence parameter set.
  for (let i = 0; description && i + 6 < description.length; i++) {
    if (description[i] === 0 && description[i + 1] === 0 && description[i + 2] === 1 && (description[i + 3] & 31) === 7) {
      return { codec: `avc1.${hex(description[i + 4])}${hex(description[i + 5])}${hex(description[i + 6])}` };
    }
  }
  return null;
}

function hevc(d) {
  if (d?.[0] !== 1 || d.length < 23) return null;
  const space = ['', 'A', 'B', 'C'][d[1] >> 6];
  let flags = 0;
  for (let i = 0; i < 32; i++) flags = (flags << 1) | ((((d[2] << 24) | (d[3] << 16) | (d[4] << 8) | d[5]) >>> i) & 1);
  const limits = [...d.subarray(6, 12)];
  while (limits.length > 0 && limits.at(-1) === 0) limits.pop();
  const tail = limits.map((b) => `.${b.toString(16).toUpperCase()}`).join('');
  return { codec: `hvc1.${space}${d[1] & 31}.${(flags >>> 0).toString(16).toUpperCase()}.${d[1] & 32 ? 'H' : 'L'}${d[12]}${tail}`, description: d };
}

function av1({ description: d, depth }) {
  if (d?.[0] !== 0x81 || d.length < 4) return null;
  const bits = d[2] & 0x40 ? (d[2] & 0x20 ? 12 : 10) : depth > 0 ? depth : 8;
  return { codec: `av01.${d[1] >> 5}.${String(d[1] & 31).padStart(2, '0')}${d[2] & 0x80 ? 'H' : 'M'}.${String(bits).padStart(2, '0')}` };
}

function named(stream, config) {
  switch (stream.codec) {
    case 'h264': return avc(config.description);
    case 'hevc': return hevc(config.description);
    case 'av1': return av1(config);
    case 'vp8': return { codec: 'vp8' };
    case 'vp9': return { codec: `vp09.${String(Math.max(0, config.profile)).padStart(2, '0')}.51.${String(config.depth > 0 ? config.depth : 8).padStart(2, '0')}` };
    default: return null;
  }
}

// FFmpeg's numbers for colours, by WebCodecs' names.
const MATRICES = { 1: 'bt709', 5: 'bt470bg', 6: 'smpte170m' };
const PRIMARIES = { 5: 'bt470bg', 6: 'smpte170m', 12: 'smpte432' };

/** FFmpeg's number of the matrix that a stream goes by, here and in exports: where the file does not say it, by its height. */
export const matrixOf = ({ matrix, height }) => (matrix === 2 ? (height >= 720 ? 1 : 6) : matrix);

/**
 * What the colours of `stream` go by, as FFmpeg has it. A browser looks only into the packets, and takes what says nothing
 * there for BT.709, whatever the container names and however small it is. Undefined where that is left to the browser.
 */
function colorSpaceOf(stream) {
  const { hdr, primaries, fullRange } = stream;
  const name = MATRICES[matrixOf(stream)];
  if (hdr || name === undefined) return undefined;
  return { matrix: name, primaries: PRIMARIES[primaries] ?? 'bt709', transfer: 'bt709', fullRange: fullRange ?? false };
}

/** The configuration with which this browser decodes `stream`, or null. */
export async function decoderFor(stream, config) {
  if (typeof VideoDecoder === 'undefined') return null;
  const name = named(stream, config);
  if (name === null) return null;
  const full = { ...name, codedWidth: stream.width, codedHeight: stream.height };
  const colorSpace = colorSpaceOf(stream);
  if (colorSpace !== undefined) full.colorSpace = colorSpace;
  try {
    return (await VideoDecoder.isConfigSupported(full)).supported ? full : null;
  } catch {
    return null;
  }
}

// Level -> most macroblocks a second, most macroblocks a picture, H.264 MaxBR cap (bps, <= 50 Mbps).
const LEVELS = [
  [0x1e, 40500, 1620, 10_000_000], [0x1f, 108000, 3600, 14_000_000], [0x20, 216000, 5120, 20_000_000],
  [0x28, 245760, 8192, 20_000_000], [0x2a, 522240, 8704, 50_000_000],
  [0x32, 589824, 22080, 50_000_000], [0x33, 983040, 36864, 50_000_000], [0x34, 2073600, 36864, 50_000_000],
  [0x3c, 4177920, 139264, 50_000_000], [0x3e, 16711680, 139264, 50_000_000],
];

const encodes = async (config) => (await VideoEncoder.isConfigSupported(config).catch(() => null))?.supported ?? false;

const brokenEncoders = new Set();
const preferredEncoders = new Map();

/** Key identifying an H.264 encoder profile, acceleration, and latency configuration within this page. */
export function encoderKey(config) {
  if (!config?.codec) return '';
  const family = /^avc1\.[0-9a-f]{4}/i.test(config.codec) ? config.codec.slice(0, 9).toLowerCase() : config.codec.toLowerCase();
  return `${family}|${config.hardwareAcceleration ?? 'no-preference'}|${config.latencyMode ?? 'quality'}`;
}

/** Remember an encoder configuration that stalled or failed so later exports skip it immediately. */
export function rememberBrokenEncoder(config) {
  const key = encoderKey(config);
  if (key) brokenEncoders.add(key);
}

/** Remember which working encoder configuration succeeded after `broken` failed. */
export function rememberGoodEncoder(broken, good) {
  const key = encoderKey(broken);
  if (!key || !good?.codec) return;
  const m = /^avc1\.([0-9a-f]{4})/i.exec(good.codec);
  preferredEncoders.set(key, {
    profile: m ? m[1].toLowerCase() : null,
    hardwareAcceleration: good.hardwareAcceleration,
  });
}

export function isBrokenEncoder(config) {
  return brokenEncoders.has(encoderKey(config));
}

export function resetBrokenEncoders() {
  brokenEncoders.clear();
  preferredEncoders.clear();
}

/** `config` in the Baseline profile, whose pictures are encoded in the order they are shown; null when it is, or cannot be. */
export async function simplerEncoder(config) {
  const simpler = { ...config, codec: config.codec.replace(/^avc1\...../, 'avc1.42e0') };
  return simpler.codec !== config.codec && (await encodes(simpler)) ? simpler : null;
}

/**
 * Next H.264 WebCodecs encoder configuration to try after an encoder ordering, stall, or frame-integrity failure:
 * Baseline first, then `hardwareAcceleration: 'prefer-software'`, and null once exhausted (falling back to FFmpeg).
 */
export async function nextEncoder(config) {
  const simpler = await simplerEncoder(config);
  if (simpler !== null && !isBrokenEncoder(simpler)) return simpler;
  if (config.hardwareAcceleration === 'prefer-software') return null;
  const base = config.codec.replace(/^avc1\...../, 'avc1.42e0');
  for (const codec of base !== config.codec ? [base, config.codec] : [config.codec]) {
    const sw = { ...config, codec, hardwareAcceleration: 'prefer-software' };
    if (!isBrokenEncoder(sw) && (await encodes(sw))) return sw;
  }
  return null;
}

/** The H.264 configuration with which this browser encodes such pictures, or null. */
export async function encoderFor({ width, height, fps, bitRate }) {
  if (typeof VideoEncoder === 'undefined') return null;
  const blocks = Math.ceil(width / 16) * Math.ceil(height / 16);
  const level = LEVELS.find(([, rate, size]) => blocks * fps <= rate && blocks <= size)?.[0];
  if (level === undefined) return null;
  for (const profile of ['6400', '4d00', '42e0']) {
    const config = {
      codec: `avc1.${profile}${hex(level)}`, width, height, framerate: fps, bitrate: bitRate,
      latencyMode: 'quality', avc: { format: 'annexb' }, // FFmpeg's muxer makes the MP4 form of it
    };
    const key = encoderKey(config);
    if (brokenEncoders.has(key)) {
      const pref = preferredEncoders.get(key);
      if (pref?.profile) {
        const jumped = {
          ...config,
          codec: `avc1.${pref.profile}${hex(level)}`,
          ...(pref.hardwareAcceleration ? { hardwareAcceleration: pref.hardwareAcceleration } : {}),
        };
        if (!isBrokenEncoder(jumped) && (await encodes(jumped))) return jumped;
      }
      continue;
    }
    if (await encodes(config)) return config;
  }
  const sw = {
    codec: `avc1.42e0${hex(level)}`, width, height, framerate: fps, bitrate: bitRate,
    latencyMode: 'quality', hardwareAcceleration: 'prefer-software', avc: { format: 'annexb' },
  };
  if (!isBrokenEncoder(sw) && (await encodes(sw))) return sw;
  return null;
}

/**
 * H.264 WebCodecs encoder configuration for short non-keyframe smart-cut bridges matching `stream`:
 * raw stored dimensions, `latencyMode: 'quality'` (never drops frames to meet realtime VBV caps), inline Annex B
 * SPS+PPS before every IDR, and a profile that never exceeds the source's own profile.
 */
export async function bridgeEncoderFor(stream, config, { fps, bitRate, configs = null }) {
  if (typeof VideoEncoder === 'undefined' || stream.codec !== 'h264') return null;
  const list = configs && configs.length > 0 ? configs : [config];
  const parsed = list.map((c) => avc(c?.description));
  if (parsed.some((p) => p === null)) return null;
  const blocks = Math.ceil(stream.width / 16) * Math.ceil(stream.height / 16);
  const minLevel = LEVELS.find(([, rate, size]) => blocks * fps <= rate && blocks <= size)?.[0];
  if (minLevel === undefined) return null;
  let srcProfile = Infinity;
  let srcLevel = minLevel;
  for (const p of parsed) {
    srcProfile = Math.min(srcProfile, parseInt(p.codec.slice(5, 7), 16));
    const lv = parseInt(p.codec.slice(9, 11), 16);
    if (Number.isFinite(lv) && lv >= 0x0a) srcLevel = Math.max(srcLevel, lv);
  }
  const level = Math.max(minLevel, srcLevel);
  const candidates = [];
  if (parsed.length === 1 && srcLevel >= minLevel) candidates.push(parsed[0].codec);
  const fallbacks = srcProfile >= 0x64 ? ['6400', '4d00', '42e0'] : srcProfile >= 0x4d ? ['4d00', '42e0'] : ['42e0'];
  for (const profile of fallbacks) {
    const c = `avc1.${profile}${hex(level)}`;
    if (!candidates.includes(c)) candidates.push(c);
  }
  const levelCap = LEVELS.find(([lv]) => lv >= level)?.[3] ?? 50_000_000;
  const targetBitRate = Math.max(400_000, Math.min(levelCap, Math.round(bitRate * 1.25)));
  for (const codec of candidates) {
    const cfg = {
      codec, width: stream.width, height: stream.height, framerate: fps, bitrate: targetBitRate,
      latencyMode: 'quality', avc: { format: 'annexb' },
    };
    if (!isBrokenEncoder(cfg) && (await encodes(cfg))) return cfg;
  }
  return null;
}

const HIGH_PROFILES = new Set([100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135]);

/** Extracts all H.264 SPS NAL units (type 7) from AVCC extradata or an Annex B byte stream. */
function h264SpsNals(bytes) {
  const out = [];
  if (!bytes || bytes.length < 4) return out;
  if (bytes[0] === 1 && bytes.length >= 7) {
    let pos = 5;
    const nSps = bytes[pos++] & 0x1f;
    for (let i = 0; i < nSps && pos + 2 <= bytes.length; i++) {
      const n = (bytes[pos] << 8) | bytes[pos + 1];
      pos += 2;
      if (n <= 0 || pos + n > bytes.length) break;
      out.push(bytes.subarray(pos, pos + n));
      pos += n;
    }
    return out;
  }
  for (let i = 0; i + 3 < bytes.length; i++) {
    const sc = bytes[i] === 0 && bytes[i + 1] === 0
      ? (bytes[i + 2] === 1 ? 3 : (i + 3 < bytes.length && bytes[i + 2] === 0 && bytes[i + 3] === 1 ? 4 : 0))
      : 0;
    if (!sc) continue;
    const start = i + sc;
    let end = bytes.length;
    for (let j = start; j + 2 < bytes.length; j++) {
      if (bytes[j] === 0 && bytes[j + 1] === 0 &&
          (bytes[j + 2] === 1 || (j + 3 < bytes.length && bytes[j + 2] === 0 && bytes[j + 3] === 1))) {
        end = j;
        break;
      }
    }
    if (start < end && (bytes[start] & 0x1f) === 7) out.push(bytes.subarray(start, end));
    i = end - 1;
  }
  return out;
}

/** Parses one H.264 SPS NAL unit (without start code) for interlace and VUI colour range/tags. */
function parseSpsNal(nalu) {
  if (!nalu || nalu.length < 4 || (nalu[0] & 0x1f) !== 7) return null;
  const rbsp = [];
  for (let i = 1, zeros = 0; i < nalu.length; i++) {
    const b = nalu[i];
    if (zeros === 2 && b === 3) { zeros = 0; continue; }
    rbsp.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  let bit = 0;
  const totalBits = rbsp.length * 8;
  const u = (n) => {
    if (bit + n > totalBits) return -1;
    let v = 0;
    for (let k = 0; k < n; k++, bit++) v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1);
    return v;
  };
  const ue = () => {
    let lz = 0;
    for (;;) {
      const b = u(1);
      if (b < 0) return -1;
      if (b === 1) break;
      if (++lz > 31) return -1;
    }
    if (lz === 0) return 0;
    const suf = u(lz);
    return suf < 0 ? -1 : ((1 << lz) - 1) + suf;
  };
  const se = () => {
    const k = ue();
    return k < 0 ? null : (k & 1 ? (k + 1) >> 1 : -(k >> 1));
  };
  const profile = u(8);
  if (profile < 0 || u(16) < 0 || ue() < 0) return null;
  if (HIGH_PROFILES.has(profile)) {
    const cf = ue();
    if (cf < 0) return null;
    if (cf === 3 && u(1) < 0) return null;
    if (ue() < 0 || ue() < 0 || u(1) < 0) return null;
    const sm = u(1);
    if (sm < 0) return null;
    if (sm === 1) {
      const count = cf !== 3 ? 8 : 12;
      for (let i = 0; i < count; i++) {
        if (u(1) !== 1) continue;
        const sz = i < 6 ? 16 : 64;
        for (let j = 0, last = 8, next = 8; j < sz; j++) {
          if (next !== 0) {
            const d = se();
            if (d === null) return null;
            next = (last + d + 256) & 255;
          }
          last = next === 0 ? last : next;
        }
      }
    }
  }
  if (ue() < 0) return null; // log2_max_frame_num_minus4
  const poc = ue();
  if (poc < 0) return null;
  if (poc === 0) { if (ue() < 0) return null; }
  else if (poc === 1) {
    if (u(1) < 0 || se() === null || se() === null) return null;
    const n = ue();
    if (n < 0 || n > 256) return null;
    for (let i = 0; i < n; i++) if (se() === null) return null;
  }
  if (ue() < 0 || u(1) < 0 || ue() < 0 || ue() < 0) return null;
  const frameMbsOnly = u(1);
  if (frameMbsOnly < 0) return null;
  const interlaced = frameMbsOnly === 0;
  if (interlaced && u(1) < 0) return null; // mb_adaptive_frame_field_flag
  if (u(1) < 0) return null; // direct_8x8_inference_flag
  const cropping = u(1);
  if (cropping < 0) return null;
  if (cropping === 1 && (ue() < 0 || ue() < 0 || ue() < 0 || ue() < 0)) return null;
  const vuiPresent = u(1);
  if (vuiPresent < 0) return null;
  let fullRange = false;
  let primaries = 2;
  let transfer = 2;
  let matrix = 2;
  if (vuiPresent === 1) {
    const arPresent = u(1);
    if (arPresent < 0) return null;
    if (arPresent === 1) {
      const idc = u(8);
      if (idc < 0) return null;
      if (idc === 255 && (u(16) < 0 || u(16) < 0)) return null;
    }
    const overscan = u(1);
    if (overscan < 0) return null;
    if (overscan === 1 && u(1) < 0) return null;
    const sigPresent = u(1);
    if (sigPresent < 0) return null;
    if (sigPresent === 1) {
      if (u(3) < 0) return null; // video_format
      const vfr = u(1);
      if (vfr < 0) return null;
      fullRange = vfr === 1;
      const colPresent = u(1);
      if (colPresent < 0) return null;
      if (colPresent === 1) {
        primaries = u(8);
        transfer = u(8);
        matrix = u(8);
        if (primaries < 0 || transfer < 0 || matrix < 0) return null;
      }
    }
  }
  return { interlaced, fullRange, primaries, transfer, matrix };
}

/** Parses the first H.264 SPS in AVCC or Annex B `bytes` for interlace and VUI colour range/tags, or null. */
export function h264SpsInfo(bytes) {
  for (const nalu of h264SpsNals(bytes)) {
    const info = parseSpsNal(nalu);
    if (info !== null) return info;
  }
  return null;
}

/** Whether any H.264 SPS in AVCC or Annex B `bytes` signals interlaced coding (`frame_mbs_only_flag == 0`). */
export const h264SpsInterlaced = (bytes) => h264SpsNals(bytes).some((nalu) => parseSpsNal(nalu)?.interlaced === true);

/** Whether an encoded bridge keyframe's SPS `video_full_range_flag` matches the source stream's colour range. */
export const bridgeRangeMatches = (sps, sourceFullRange) => sps !== null && sps.fullRange === Boolean(sourceFullRange);

/**
 * What the browser threw or reported as it was to `where`, 'decode' or 'encode', marked with that in `outside`:
 * FFmpeg can do it in its place.
 */
export function browserError(where, error) {
  if (error.outside !== undefined) return error;
  return Object.assign(new Error(`${where}: ${error.message}`, { cause: error }), { outside: where });
}

/**
 * Whether `picture` is RGB that the browser made of what is in the file, as Firefox does with all. It throws where FFmpeg
 * has to decode instead. HDR in 8 bits: skies get bands, where FFmpeg keeps the 10 bits. Of others Firefox goes by BT.709
 * where the stream itself does not name another matrix, whatever the container says. That is right only for what is in
 * BT.709, by its name or, without one, from 720 lines on; in others red turns orange, and more so with each export.
 */
export function isMadeRgb({ format, visibleRect }, { hdr, matrix, onlyBrowser }) {
  if (!/^(RGB|BGR)/.test(format)) return false;
  if (!onlyBrowser && hdr) throw browserError('decode', new Error('HDR in 8-bit RGB'));
  if (!onlyBrowser && (matrix === 2 ? visibleRect.height < 720 : matrix !== 1)) throw browserError('decode', new Error('RGB of colours it may have guessed'));
  return true;
}

/** The browser's decoder, for the packets of a job. It throws, and gives to `onError`, only errors marked by `browserError`. */
export class Decoder {
  wantsKey = true; // it starts with a key picture, and seeking in some files does not

  constructor(config, { onPicture, onError, onMove }) {
    this.config = config;
    this.onError = (error) => onError(browserError('decode', error));
    this.decoder = this.ask(() => new VideoDecoder({ output: onPicture, error: this.onError }));
    this.decoder.ondequeue = onMove;
    try {
      this.ask(() => this.decoder.configure(config));
    } catch (error) {
      this.close();
      throw error;
    }
  }

  get waiting() {
    return this.decoder.decodeQueueSize;
  }

  ask(work) {
    try {
      return work();
    } catch (error) {
      throw browserError('decode', error);
    }
  }

  /** Whether it takes the packet on. */
  decode({ key, ptsUs, durationUs, data }) {
    if (this.wantsKey && !key) return false;
    this.wantsKey = false;
    this.ask(() => this.decoder.decode(new EncodedVideoChunk({ type: key ? 'key' : 'delta', timestamp: ptsUs, duration: durationUs, data })));
    return true;
  }

  /** Until all its pictures have come. */
  async flush() {
    this.wantsKey = true;
    await this.decoder.flush().catch((error) => {
      throw browserError('decode', error);
    });
  }

  /** Forgets everything; what waits for `flush` gets an error. */
  restart() {
    this.wantsKey = true;
    this.ask(() => {
      this.decoder.reset();
      this.decoder.configure(this.config);
    });
  }

  close() {
    if (this.decoder.state !== 'closed') this.decoder.close();
  }
}
