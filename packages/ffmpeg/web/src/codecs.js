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
export const PRIMARIES = { 1: 'bt709', 5: 'bt470bg', 6: 'smpte170m', 9: 'bt2020', 12: 'smpte432' };

/** What the browser is told of the colours of FFmpeg's pictures, by FFmpeg's numbers. */
export const spaceOf = (matrix, primaries) => ({
  matrix: matrix === 1 ? 'bt709' : 'smpte170m', primaries: PRIMARIES[primaries] ?? 'bt709', transfer: 'bt709', fullRange: false,
});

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

// Level -> most macroblocks a second, most macroblocks a picture.
const LEVELS = [
  [0x1e, 40500, 1620], [0x1f, 108000, 3600], [0x20, 216000, 5120], [0x28, 245760, 8192], [0x2a, 522240, 8704],
  [0x32, 589824, 22080], [0x33, 983040, 36864], [0x34, 2073600, 36864], [0x3c, 4177920, 139264], [0x3e, 16711680, 139264],
];

const encodes = async (config) => (await VideoEncoder.isConfigSupported(config).catch(() => null))?.supported ?? false;

/** `config` in the Baseline profile, whose pictures are encoded in the order they are shown; null when it is, or cannot be. */
export async function simplerEncoder(config) {
  const simpler = { ...config, codec: config.codec.replace(/^avc1\...../, 'avc1.42e0') };
  return simpler.codec !== config.codec && (await encodes(simpler)) ? simpler : null;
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
    if (await encodes(config)) return config;
  }
  return null;
}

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
