// The directories of Chromes whose test was stopped halfway are cleared away by the next one (`own.mjs`): those, and nothing
// else. And no such Chrome goes on by itself (`chrome.mjs`). This needs neither the engine nor Chrome.

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
import { lutimes, mkdir, mkdtemp, readFile, readdir, rm, symlink, utimes, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { setTimeout as wait } from 'node:timers/promises';
import { sweep } from './own.mjs';

const hoursAgo = (n) => new Date(Date.now() - n * 3_600_000);

/** A place for temporary things. `leaves(name)` puts into it what a Chrome leaves there, untouched for `hours`: its files, one
 *  of them `fresh` hours old, and whose it is said to be in `lock`. `named(letter)`: a name like that of a Chrome's, which no
 *  other run of this has, for what the command line of any process names stays. */
async function place(t) {
  const at = await mkdtemp(join(tmpdir(), 'ffmpeg-web-own-'));
  t.after(() => rm(at, { recursive: true, force: true }));
  const named = (letter) => `ffmpeg-web-${letter}${at.slice(-5)}`;
  const there = async () => (await readdir(at)).sort();
  async function leaves(name, { hours = 13, fresh = hours, lock } = {}) {
    const dir = join(at, name);
    await mkdir(join(dir, 'Default/Cache'), { recursive: true });
    for (const file of ['Default/Cache/data_0', 'Local State', 'Last Version']) await writeFile(join(dir, file), 'x');
    if (lock) await symlink(`some-computer.local-${lock}`, join(dir, 'SingletonLock'));
    const old = ['Default/Cache/data_0', 'Default/Cache', 'Default', 'Last Version', ...(lock ? ['SingletonLock'] : [])];
    for (const file of old) await lutimes(join(dir, file), hoursAgo(hours), hoursAgo(hours));
    await utimes(join(dir, 'Local State'), hoursAgo(fresh), hoursAgo(fresh));
    await utimes(dir, hoursAgo(hours), hoursAgo(hours));
    return dir;
  }
  return { at, named, there, leaves };
}

test('what tests that were stopped left is cleared away once it has lain for half a day, whole', async (t) => {
  const it = await place(t);
  const over = spawn(process.execPath, ['-e', '']);
  await once(over, 'exit');
  const [plain, crashed, empty] = ['0', 'A', 'z'].map(it.named);
  await it.leaves(plain);
  await it.leaves(crashed, { hours: 400, lock: over.pid }); // (its Chrome is gone without a word)
  await mkdir(join(it.at, empty)); // (the test was stopped before there was one)
  await utimes(join(it.at, empty), hoursAgo(13), hoursAgo(13));
  assert.deepEqual((await sweep(it.at)).sort(), [plain, crashed, empty]);
  assert.deepEqual(await it.there(), []);
});

test('what somebody has still, or may have, stays, and so does all that is called otherwise', async (t) => {
  const it = await place(t);
  const [young, inside, inUse, locked, file, link] = ['a', 'b', 'c', 'd', 'e', 'f'].map(it.named);
  await it.leaves(young, { hours: 11 });
  await it.leaves(inside, { fresh: 1 }); // (a Chrome that is there for long: one of its files is new)
  await it.leaves(locked, { lock: process.pid });
  // (one that says of no process whose it is, but there is one that was started with it)
  const dir = await it.leaves(inUse);
  const runs = spawn(process.execPath, ['-e', 'console.log(1); setInterval(() => {}, 1000);', '--', `--user-data-dir=${dir}`], {
    stdio: ['ignore', 'pipe', 'inherit'],
  });
  t.after(() => runs.kill());
  await once(runs.stdout, 'data');
  const five = it.at.slice(-5);
  const others = [`-sides-g${five}`, `-${five}`, `-h${five}1`, `-${five}.`].map((end) => `ffmpeg-web${end}`);
  for (const name of [...others, `my-${it.named('i')}`]) await it.leaves(name);
  // (neither a file of that name, nor what lies elsewhere behind a link of that name)
  await writeFile(join(it.at, file), 'x');
  await utimes(join(it.at, file), hoursAgo(13), hoursAgo(13));
  await symlink(await it.leaves('kept'), join(it.at, link));
  await lutimes(join(it.at, link), hoursAgo(13), hoursAgo(13));
  const all = await it.there();
  assert.deepEqual(await sweep(it.at), []);
  assert.deepEqual(await it.there(), all);
  // (and once nobody has them, those of a Chrome are cleared away as time goes on, but for the one of a process that runs)
  runs.kill();
  await once(runs, 'exit');
  const later = Date.now() + 12 * 3_600_000;
  assert.deepEqual((await sweep(it.at, { now: later })).sort(), [young, inside, inUse]);
  assert.deepEqual(await readdir(join(it.at, 'kept')), ['Default', 'Last Version', 'Local State']);
});

test('it takes no longer than it may, and several at once do not mind each other', async (t) => {
  const it = await place(t);
  for (const letter of ['a', 'b']) await it.leaves(it.named(letter));
  assert.deepEqual(await sweep(it.at, { ms: 0 }), []);
  assert.equal((await it.there()).length, 2); // (what is left is there for the next)
  const gone = (await Promise.all([sweep(it.at), sweep(it.at), sweep(it.at)])).flat();
  assert.deepEqual([[...new Set(gone)].length, await it.there()], [2, []]);
});

/** A test that starts Chrome in `it`, with `script` in Chrome's place, a program for Node that may `say` something. */
async function starts(t, it, script) {
  const note = join(it.at, 'said');
  const say = `const say = (what) => require('node:fs').writeFileSync(${JSON.stringify(note)}, String(what));`;
  await writeFile(join(it.at, 'chrome'), `#!${process.execPath}\n${say}\n${script}`, { mode: 0o755 });
  const { href } = new URL('chrome.mjs', import.meta.url);
  const program = `const { launch } = await import(${JSON.stringify(href)}); await launch().catch(() => {});`;
  const test = spawn(process.execPath, ['--input-type=module', '-e', program], {
    stdio: 'ignore', env: { ...process.env, CHROME: join(it.at, 'chrome'), TMPDIR: it.at },
  });
  t.after(() => test.kill('SIGKILL'));
  const said = async (what) => {
    for (let i = 0; i < 500; i++) {
      const text = await readFile(note, 'utf8').catch(() => '');
      if (what.test(text)) return text;
      await wait(20);
    }
    throw new Error(`it does not say ${what}`);
  };
  const ended = once(test, 'exit');
  const pid = Number(await said(/^\d+$/));
  t.after(() => {
    try {
      process.kill(pid, 'SIGKILL');
    } catch {} // it has ended
  });
  return { test, said, ended, runs: () => process.kill(pid, 0) };
}

test('the Chrome of a test that is killed ends by itself, for it hears that nobody is there any more', async (t) => {
  const it = await place(t);
  const left = it.named('a');
  await it.leaves(left);
  // (it was told to listen to its pipe, the two ends after the first three, and goes on until that breaks)
  const { test, said, runs } = await starts(t, it, `
if (!process.argv.includes('--remote-debugging-pipe')) process.exit(3);
require('node:fs').createReadStream(null, { fd: 3 }).on('end', () => process.exit(say('over'))).resume();
say(process.pid);
`);
  assert.ok(runs());
  // (it has a directory of its own, and what another test had left is gone)
  const has = (await it.there()).filter((name) => name.startsWith('ffmpeg-web-'));
  assert.equal(has.length, 1);
  assert.notEqual(has[0], left);
  test.kill('SIGKILL');
  await said(/^over$/);
});

test('a test ends though what its Chrome has started goes on, with all that this had open', { timeout: 20_000 }, async (t) => {
  const { ended, runs } = await starts(t, await place(t), `
const goesOn = ['-e', 'setInterval(() => {}, 1000)'];
say(require('node:child_process').spawn(process.execPath, goesOn, { stdio: [0, 1, 2, 3, 4] }).pid);
process.exit(1);
`);
  assert.deepEqual(await ended, [0, null]);
  assert.ok(runs());
});
