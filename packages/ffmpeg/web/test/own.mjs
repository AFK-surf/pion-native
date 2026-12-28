// The directory that a test's Chrome has to itself, in the place for temporary things. A test clears it away as it ends. One
// that is stopped halfway does not get to that, and what it leaves is a hundred megabytes and more: the disks of computers that
// test all day were full of it. So the next test does.

import { execFileSync } from 'node:child_process';
import { lstat, mkdtemp, readdir, readlink, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

// (`mkdtemp` adds six letters or digits. The directories that tests keep their films in have one more word in their names, and
// stay: they are small, and nothing tells whether somebody has one still)
const NAME = /^ffmpeg-web-[A-Za-z0-9]{6}$/;
const LEFT = 12 * 3_600_000;

let swept;
/** A new one. The first of a process clears away before that what others left: there is no Chrome yet, so it is in the way of
 *  nothing that is measured. */
export async function own() {
  await (swept ??= sweep().then((gone) => {
    if (gone.length > 0) console.error(`cleared away what tests that were stopped had left: ${gone.length} directories`);
  }).catch(() => {}));
  return mkdtemp(join(tmpdir(), 'ffmpeg-web-'));
}

/** Whether a Chrome has it still: that says so in a link to `<computer>-<process>`. */
async function has(dir) {
  const pid = Number(/-(\d+)$/.exec(await readlink(join(dir, 'SingletonLock')).catch(() => ''))?.[1]);
  if (!pid) return false;
  try {
    return process.kill(pid, 0);
  } catch (error) {
    return error.code !== 'ESRCH';
  }
}

/** When it was last written to: itself, or what lies right in it. (Each Chrome that ran had done so within the last half hour,
 *  wherever one was looked at, also those that had been left alone for days.) */
async function written(dir) {
  const all = await Promise.all((await readdir(dir)).map((name) => lstat(join(dir, name)).catch(() => null)));
  return Math.max((await lstat(dir)).mtimeMs, ...all.map((it) => it?.mtimeMs ?? 0));
}

/** Clears away those in `from` that are this user's, that nobody has written to for half a day, and that nobody has: no Chrome
 *  that runs, nor any process that was started with one. For `ms` at most, since what is left then is there for the next. Gives
 *  the names of those that are gone. */
export async function sweep(from = tmpdir(), { ms = 3000, now = Date.now() } = {}) {
  const till = Date.now() + ms;
  const gone = [];
  let runs;
  const names = (await readdir(from)).filter((name) => NAME.test(name));
  for (const name of names.sort(() => Math.random() - 0.5)) { // (tests that begin together are not all after the same one)
    if (Date.now() >= till) break;
    const dir = join(from, name);
    try {
      const it = await lstat(dir);
      if (!it.isDirectory() || it.uid !== process.getuid() || now - it.mtimeMs < LEFT) continue;
      if (now - await written(dir) < LEFT || await has(dir)) continue;
      runs ??= execFileSync('ps', ['-axww', '-o', 'command='], { encoding: 'utf8', maxBuffer: 1 << 28 });
      if (runs.includes(name)) continue;
      await rm(dir, { recursive: true, force: true, maxRetries: 5 });
      gone.push(name);
    } catch {} // another test has just cleared it away, or it is not to be had: it stays
  }
  return gone;
}
