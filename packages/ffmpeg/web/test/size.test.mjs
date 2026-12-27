// How much the sound of a copy comes to at most, as the engine says beforehand, where no index tells it: held against the packets that `ffprobe`
// finds. There is no browser here, the engine runs in Node. That a whole file never gets larger than was said, `copy.test.mjs` tries in one.

import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { after, before, test } from 'node:test';
import { promisify } from 'node:util';
import { engineInNode, Film } from './node.mjs';

const ROW = 14; // bytes that the tables of an MP4 take for a packet of sound
const PICTURES = ['-f', 'lavfi', '-i', 'testsrc2=s=160x90:r=25'];
const NOISE = ['-f', 'lavfi', '-i', 'anoisesrc=r=48000:a=0.8'];
const MPEG4 = ['-c:v', 'mpeg4', '-g', '25']; // a key picture each second
const run = promisify(execFile);
const ffmpeg = (...args) => run('ffmpeg', ['-v', 'error', '-y', ...args], { cwd: dir });
let dir, ff;

before(async () => {
  dir = await mkdtemp(join(tmpdir(), 'size-'));
  ff = await engineInNode();
});

after(() => rm(dir, { recursive: true, force: true }));

/** The film `name`, its packets of sound, and where its key pictures lie in the file. */
async function filmOf(name) {
  const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'packet=codec_type,size,pos,flags', '-of', 'json', name], { cwd: dir, maxBuffer: 1 << 26 });
  const { packets } = JSON.parse(stdout);
  const kind = (type) => packets.filter((packet) => packet.codec_type === type);
  return {
    blob: new Film(new Uint8Array(await readFile(join(dir, name)))),
    sound: kind('audio').map(({ size, pos }) => ({ bytes: Number(size), at: Number(pos) })),
    keys: kind('video').filter(({ flags }) => flags.startsWith('K')).map(({ pos }) => Number(pos)),
  };
}

/**
 * Asks what all the sound of `film` comes to beside the stretches of the file that were counted for their pictures, `[from, until]`, once for each
 * of `budgets`, the bytes that may be read for that (-1: as many as ever). Gives how far each answer is above what it comes to: it is never below.
 */
function above({ blob, sound }, stretches, { whole = false, budgets = [-1] } = {}) {
  const isCounted = ({ at }) => stretches.some(([from, until]) => at >= from && at < until);
  const comesTo = sound.reduce((sum, packet) => sum + ROW + (isCounted(packet) ? 0 : packet.bytes), 0);
  const reader = ff.openReader(blob, { video: false, audio: false });
  try {
    const all = [{ readerIdx: 0, startUs: 0, endUs: reader.info().durationUs }];
    const places = stretches.map(([from, until]) => ({ run: 0, from, until }));
    return budgets.map((budget) => {
      const said = ff.soundPlan([reader], all, whole, places, budget);
      assert.ok(said >= comesTo, `said to be ${said} at most, comes to ${comesTo}, with a budget of ${budget}`);
      return said - comesTo;
    });
  } finally {
    reader.close();
  }
}

test('sound that is quiet first and loud then never comes to more than is said, however little of it was read', async () => {
  const loud = ['-af', "pan=stereo|c0=c0|c1=0.6*c0,volume='if(lt(t,2),0,1)':eval=frame", '-c:a', 'aac', '-b:a', '320k'];
  await ffmpeg(...PICTURES, ...NOISE, '-t', '12', ...loud, ...MPEG4, 'quiet.mkv');
  const film = await filmOf('quiet.mkv');
  // The pictures from 2 to 10 s are made anew, and all of the sound is copied.
  const [from, until] = [film.keys[2], film.keys[10]];
  const [read, ...guessed] = above(film, [[film.keys[0], from], [until, film.blob.size]], { budgets: [-1, 0, 50_000, 200_000] });
  assert.ok(read < 6000, `${read} too many where all of it was read`);
  for (const more of guessed) assert.ok(more < until - from, `${more} too many, of ${until - from} that lie there`);
});

test('each packet of Opus may have a length of its own', async () => {
  const opus = [...NOISE, '-t', '3', '-ac', '1', '-strict', '-2', '-c:a', 'opus', '-b:a', '64k'];
  await Promise.all([ffmpeg(...opus, 'long.mka'), ffmpeg(...opus, '-opus_delay', '2.5', 'short.mka')]);
  await writeFile(join(dir, 'both.txt'), "file 'long.mka'\nfile 'short.mka'\n");
  await ffmpeg(...PICTURES, '-f', 'concat', '-i', 'both.txt', '-t', '6', ...MPEG4, '-c:a', 'copy', 'opus.mkv');
  const film = await filmOf('opus.mkv');
  assert.ok(film.sound.length > 1000, `only ${film.sound.length} packets`);
  above(film, [[0, film.blob.size]], { whole: true });
});

test('the first packet may be said to last until the second one, which comes late', async () => {
  // Pictures that are decoded before they are shown put off the sound, all but its first packet, where the file has no list of edits.
  await ffmpeg(...PICTURES, ...NOISE, '-t', '12', ...MPEG4, '-bf', '1', '-c:a', 'aac', 'edits.mp4');
  await ffmpeg('-i', 'edits.mp4', '-c', 'copy', '-movflags', '+empty_moov+frag_keyframe+default_base_moof+global_sidx', 'late.mp4');
  const film = await filmOf('late.mp4');
  above(film, [[0, film.blob.size]], { whole: true });
});

test('an index of which only some fragments have been read is not taken for all of it', async () => {
  // The first second stands in the head, the others in fragments, and a list says where these are: each is read once somebody comes to it.
  await ffmpeg(...PICTURES, ...NOISE, '-t', '12', ...MPEG4, '-c:a', 'aac', '-b:a', '192k', 'plain.mp4');
  await ffmpeg('-i', 'plain.mp4', '-c', 'copy', '-movflags', '+frag_keyframe+default_base_moof+global_sidx', 'fragments.mp4');
  const film = await filmOf('fragments.mp4');
  const { blob, keys } = film;
  above(film, [], { whole: true });
  above(film, [[keys[0], keys[2]], [keys[10], blob.size]], { budgets: [-1, 0] });
  const reader = ff.openReader(blob, { video: false, audio: false });
  try {
    const { streams } = reader.info();
    for (const { index } of streams) assert.equal(reader.bytes(index, 0, 12e6), null);
  } finally {
    reader.close();
  }
});
