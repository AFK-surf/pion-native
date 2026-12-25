// Whether the end of a file is missing, as after a download or a copy that broke off, by the lengths that it names itself.

const MOST_BOXES = 20_000;
const MOST_BEFORE = 1000; // boxes before the first fragment
const MOST_SEARCHED = 64 << 20; // bytes at the end, for the last fragment: where they are larger there are few of them
const MOOV = 0x6d6f6f76;
const MOOF = 0x6d6f6f66;
const MDAT = 0x6d646174;
const MFHD = 0x6d666864;
const SIDX = 0x73696478;
const TAGS = [0x75647461, 0x6d657461]; // udta, meta
const FIRST = [0x66747970, MDAT, MOOV, 0x77696465, 0x66726565]; // ftyp, mdat, moov, wide, free
// What stands among fragments: these and styp, emsg, prft, ssix, mfra, free, skip, uuid. Some cameras append data of their own.
const PIECES = [MOOF, MDAT, SIDX, 0x73747970, 0x656d7367, 0x70726674, 0x73736978, 0x6d667261, 0x66726565, 0x736b6970, 0x75756964];

const bytesAt = async (blob, at, length) => new DataView(await blob.slice(at, at + length).arrayBuffer());

/** A number of EBML at `at`: `{ value, next }`, where `value` is null when it stands for "not known"; or null. */
function ebmlNumber(view, at) {
  if (at >= view.byteLength) return null;
  const first = view.getUint8(at);
  const length = Math.clz32(first) - 23;
  if (length > 8 || at + length > view.byteLength) return null;
  let value = first & (0xff >> length);
  let isKnown = value !== 0xff >> length;
  for (let i = 1; i < length; i++) {
    const byte = view.getUint8(at + i);
    isKnown ||= byte !== 0xff;
    value = value * 256 + byte;
  }
  return { value: isKnown ? value : null, next: at + length };
}

/** Matroska and WebM are one element with all the rest in it. What was written while it was recorded does not say how long that is. */
async function endOfMatroska(blob) {
  const view = await bytesAt(blob, 0, 4096);
  if (view.byteLength < 5 || view.getUint32(0) !== 0x1a45dfa3) return 0;
  const header = ebmlNumber(view, 4);
  const at = header === null || header.value === null ? view.byteLength : header.next + header.value;
  if (at + 4 > view.byteLength || view.getUint32(at) !== 0x18538067) return 0;
  const segment = ebmlNumber(view, at + 4);
  return segment === null || segment.value === null ? 0 : segment.next + segment.value;
}

/** The boxes of MP4 and MOV in their order, up to one that says nothing about where it ends: `{ type, at, end }`. */
async function* boxesOf(blob, at = 0) {
  for (let n = 0; n < MOST_BOXES && at + 8 <= blob.size; n++) {
    const view = await bytesAt(blob, at, 16);
    let size = view.getUint32(0); // 0: up to the end, wherever that is
    if (size === 1) size = view.byteLength < 16 ? 0 : Number(view.getBigUint64(8));
    if (size < 8) return;
    yield { type: view.getUint32(4), at, end: at + size };
    at += size;
  }
}

/** Where the last fragment begins, of which the first one does at `first`: read from the end, since a long film has thousands. */
async function lastFragment(blob, first) {
  const least = Math.max(first, blob.size - MOST_SEARCHED);
  for (let end = blob.size, step = 1 << 18; end > least; step = Math.min(2 * step, 1 << 24)) {
    const from = Math.max(least, end - step);
    const view = await bytesAt(blob, from, end - from + 16);
    const bytes = new Uint8Array(view.buffer);
    // An `mfhd` of 16 bytes is the first in every `moof`: nothing else looks like that.
    for (let i = bytes.lastIndexOf(0x6d, Math.max(0, view.byteLength - 12)); i >= 4; i = bytes.lastIndexOf(0x6d, i - 1)) {
      if (view.getUint32(i) === MOOF && view.getUint32(i + 4) === 16 && view.getUint32(i + 8) === MFHD) return from + i - 4;
    }
    end = from;
  }
  return first;
}

/** Where the last of the pieces ends that a `sidx` lists, of which it says how large each one is. */
async function endOfListed(blob, { at, end }) {
  const view = await bytesAt(blob, at, Math.min(end - at, 40 + 12 * 0xffff));
  const isLong = view.byteLength > 8 && view.getUint8(8) > 0;
  let next = isLong ? 40 : 32;
  if (view.byteLength < next || view.getUint32(0) === 1) return end;
  let last = end + (isLong ? Number(view.getBigUint64(28)) : view.getUint32(24));
  for (let left = view.getUint16(next - 2); left > 0 && next + 12 <= view.byteLength; left--, next += 12) last += view.getUint32(next) & 0x7fffffff;
  return last;
}

/** Only MP4 in fragments: where there is one index for all, that says it better. */
async function endOfFragments(blob) {
  let first = null;
  let last = 0;
  let before = 0;
  for await (const box of boxesOf(blob)) {
    if (box.type === SIDX) last = Math.max(last, await endOfListed(blob, box));
    if (box.type === MOOF) first = box.at;
    if (first !== null || ++before === MOST_BEFORE) break;
  }
  if (first === null) return last;
  for await (const box of boxesOf(blob, await lastFragment(blob, first))) {
    if (!PIECES.includes(box.type)) break;
    last = Math.max(last, box.type === SIDX ? await endOfListed(blob, box) : box.end);
  }
  return last;
}

/** Whether reading to the end may bring less than the length says, by what is `missing`: then an export is not to end as if all were well. */
export const mayBreakOff = ({ missing }) => missing !== null && missing.fromUs === null;

/** Whether `blob`, in FFmpeg's `format`, says that it goes on behind its end. */
export async function isCutShort(blob, format) {
  const end = format.includes('matroska') ? await endOfMatroska(blob) : format.includes('mp4') ? await endOfFragments(blob) : 0;
  return end > blob.size;
}

/**
 * Whether the index of an MP4 or MOV, often at the end, is not there or not whole. FFmpeg opens some of the latter
 * (`isOpen`), with those streams that it still found. The tags come behind all streams: only they may lack something.
 */
export async function isIndexCutOff(blob, isOpen) {
  let isFirst = true;
  let hasData = false;
  for await (const { type, at, end } of boxesOf(blob)) {
    if (isFirst && !FIRST.includes(type)) return false;
    isFirst = false;
    if (type === MOOV) {
      if (end <= blob.size) return false;
      if (isOpen) for await (const part of boxesOf(blob, at + 8)) if (part.end > blob.size) return !TAGS.includes(part.type);
      return true;
    }
    if (end > blob.size) return !isOpen;
    hasData ||= type === MDAT;
  }
  return hasData && !isOpen; // it ends just before its index
}
