// node run.mjs <commit> <when it began> <web> <run> [<file>:<processes>..]: the tests of the engine that was built in <web>, side
// by side: all, or those of the files named, `patch:3` for one. Its last line is the result; web-check.sh says how to call it.

import { execFile, spawn } from 'node:child_process';
import { createWriteStream, existsSync, readFileSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { mkdir } from 'node:fs/promises';
import { availableParallelism, loadavg, totalmem } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';
import { smoke, webkit, webkitVersion } from './smoke.mjs';

const [commit, began, web, dir, ...named] = process.argv.slice(2);
const only = named.map((one) => one.split(':'));
const LIMIT_MS = 15 * 60_000;
const cores = availableParallelism();
const load = loadavg()[0];
const share = fileURLToPath(new URL('share.mjs', import.meta.url));

// How many processes share a file, each with a Chrome of its own: as many as keep all of them about equally long. All of them take
// up to 14 GB.
const many = cores >= 12 && totalmem() > 16 * 2 ** 30;
const PROCESSES = { engine: many ? 4 : 2, copy: many ? 2 : 1, sides: many ? 2 : 1, gif: many ? 2 : 1 };
for (const [file, processes = 1] of only) PROCESSES[file] = Number(processes);
const FILES = only.length > 0 ? only.map(([file]) => file) : readdirSync(join(web, 'test')).filter((name) => name.endsWith('.test.mjs')).map((name) => name.slice(0, -'.test.mjs'.length)).sort();

const active = new Set();
const stopController = new AbortController();
let stopping = false;
let webview;
// With the browser that it started. A pid that is no pid would mean the processes of somebody else.
const killGroup = (pid) => {
  if (!Number.isInteger(pid) || pid <= 1) return;
  try {
    process.kill(process.platform === 'win32' ? pid : -pid, 'SIGKILL');
  } catch {} // it has just ended
};
async function waitPgidGone(pid, limitMs = 5_000) {
  if (process.platform === 'win32' || !Number.isInteger(pid) || pid <= 1) return;
  const deadline = Date.now() + limitMs;
  while (Date.now() < deadline) {
    try {
      process.kill(-pid, 'SIGKILL');
    } catch {
      // ESRCH (gone) or EPERM (macOS zombie group) means no live member remains.
      return;
    }
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
  console.error(`web-check: worker process group ${pid} still existed after ${limitMs} ms`);
}
function closeStream(stream) {
  if (stream.closed || stream.destroyed || stream.errored) return Promise.resolve();
  return new Promise((resolve) => {
    const done = () => resolve();
    stream.once('close', done);
    stream.once('error', done);
    stream.end();
  });
}
async function shutdown(code) {
  if (stopping) return;
  stopping = true;
  stopController.abort();
  webview?.kill();
  for (const entry of active) {
    clearTimeout(entry.timer);
    killGroup(entry.pid);
  }
  await Promise.allSettled([...active].map((entry) => entry.settled));
  process.exit(code);
}
for (const [signal, code] of [['SIGINT', 130], ['SIGTERM', 143]]) {
  process.on(signal, () => {
    void shutdown(code);
  });
}

/** One process with tests of `file`. Gives what it wrote, and what went wrong outside of any test. */
async function part(file, id, env) {
  if (stopping) return { count: undefined, tests: [], trouble: null };
  const results = join(dir, `${id}.ndjson`);
  const log = join(dir, `${id}.log`);
  const child = spawn(process.execPath, ['--import', share, join('test', `${file}.test.mjs`)], {
    cwd: web, detached: true, stdio: ['ignore', 'pipe', 'pipe'], env: { ...process.env, BUILD_DIR: join(dir, 'build'), RESULTS: results, ...env },
  });
  const out = createWriteStream(log);
  let logError = null;
  out.on('error', (error) => {
    logError ??= error;
    // Drain pipes so a worker writing large output cannot block on a full pipe buffer after log failure.
    child.stdout.unpipe(out);
    child.stderr.unpipe(out);
    child.stdout.resume();
    child.stderr.resume();
  });
  child.stdout.pipe(out, { end: false });
  child.stderr.pipe(out, { end: false });
  let isLate = false;
  const timer = setTimeout(() => {
    isLate = true;
    killGroup(child.pid);
  }, LIMIT_MS);
  const closed = new Promise((resolve) => {
    let done = false;
    const finish = (code) => {
      if (done) return;
      done = true;
      resolve(code);
    };
    child.once('exit', () => {
      killGroup(child.pid);
    });
    child.once('close', finish);
    child.once('error', () => finish(1));
  });
  const settled = closed.then(async (code) => {
    clearTimeout(timer);
    killGroup(child.pid);
    await waitPgidGone(child.pid);
    await closeStream(out);
    if (!logError && out.errored) logError = out.errored;
    return code;
  });
  const entry = { pid: child.pid, timer, settled };
  active.add(entry);
  const code = await settled;
  active.delete(entry);
  if (stopping) return { count: undefined, tests: [], trouble: null };
  const lines = (existsSync(results) ? readFileSync(results, 'utf8') : '').split('\n').slice(0, -1).map((line) => JSON.parse(line)); // the last may be cut off
  const count = lines.find((line) => 'count' in line)?.count;
  const tests = lines.filter((line) => 'n' in line);
  const hasFailed = tests.some((test) => test.is === 'failed');
  const logText = () => {
    try {
      return existsSync(log) ? readFileSync(log, 'utf8') : '';
    } catch {
      return '';
    }
  };
  let trouble = null;
  if (isLate) trouble = `not done after ${LIMIT_MS / 60_000} minutes`;
  else if (count === undefined || (code !== 0 && !hasFailed)) {
    const excerpt = logText().split('\n').filter((line) => /error|not ok|cannot|chrome/i.test(line)).slice(0, 8).join('\n');
    trouble = `it ended with ${code}:${excerpt ? `\n${excerpt}` : ''}${logError ? `\nlog write failed: ${logError.message}` : ''}`;
  } else if (logError) {
    trouble = `log write failed: ${logError.message}`;
  }
  if ((code !== 0 || isLate) && env.SHARED_DIR && Number.isInteger(child.pid)) {
    const reason = isLate
      ? `worker ${id} did not finish after ${LIMIT_MS / 60_000} minutes`
      : [
          `worker ${id} ended with ${code}`,
          ...logText().split('\n').filter((line) => /error|not ok|cannot|chrome/i.test(line)).slice(0, 8),
        ].join('\n');
    for (const name of existsSync(env.SHARED_DIR) ? readdirSync(env.SHARED_DIR) : []) {
      if (!name.endsWith('.lock')) continue;
      const lock = join(env.SHARED_DIR, name);
      let owner = '';
      try {
        owner = readFileSync(lock, 'utf8').trim();
      } catch {
        continue;
      }
      if (owner !== String(child.pid)) continue;
      const base = join(env.SHARED_DIR, name.slice(0, -'.lock'.length));
      if (!existsSync(`${base}.ready`)) {
        try {
          writeFileSync(`${base}.failed`, `${reason.slice(0, 2000)}\n`, { flag: 'wx' });
        } catch (error) {
          if (error.code !== 'EEXIST') throw error;
        }
      }
      rmSync(`${base}.tmp-${child.pid}`, { recursive: true, force: true });
      rmSync(lock, { force: true });
    }
  }
  return { count, tests, trouble };
}

async function whole(file, processes) {
  const claims = join(dir, `claims-${file}`);
  const sharedDir = join(dir, `shared-${file}`);
  await Promise.all([mkdir(claims), mkdir(sharedDir)]);
  const from = Date.now();
  const parts = await Promise.all(Array.from({ length: processes }, (_, i) => part(file, `${file}-${i + 1}`, {
    CLAIMS: claims,
    SHARED_DIR: sharedDir,
    ...(processes > 1 && i % 2 === 1 ? { SHARE_ORDER: 'reverse' } : {}),
  })));
  const tests = new Map(parts.flatMap((p) => p.tests).map((test) => [test.n, test]));
  const count = Math.max(0, ...parts.map((p) => p.count ?? 0));
  const troubles = parts.flatMap((p) => (p.trouble ? [p.trouble] : []));
  // A test that is always skipped is in each part.
  const ran = parts.flatMap((p) => p.tests).filter((test) => test.is !== 'skipped').map((test) => test.n);
  if (new Set(ran).size < ran.length) troubles.push('some of its tests ran twice');
  if (parts.some((p) => p.count !== undefined && p.count !== count)) troubles.push('it does not have the same tests each time');
  const lost = Array.from({ length: count }, (_, n) => n).filter((n) => !tests.has(n));
  if (count === 0 && troubles.length === 0) troubles.push('it has no tests');
  if (lost.length > 0 && troubles.length === 0) troubles.push(`${lost.length} of its tests never ran`);
  return { file, count, tests: [...tests.values()], troubles, seconds: (Date.now() - from) / 1000 };
}

async function inWebKit() {
  const from = Date.now();
  const none = (error) => ({ file: 'WebKit', count: 5, tests: [], troubles: [error.message], seconds: (Date.now() - from) / 1000 });
  try {
    const open = await webkit(dir);
    const tests = await smoke(web, join(dir, 'smoke'), (url) => (webview = open(url)));
    return { file: 'WebKit', count: tests.length, tests, troubles: [], seconds: (Date.now() - from) / 1000 };
  } catch (error) {
    return none(error);
  }
}

const isMac = process.platform === 'darwin';
const files = await Promise.all([...FILES.map((file) => whole(file, PROCESSES[file] ?? 1)), ...(isMac ? [inWebKit()] : [])]);
if (stopping) await new Promise(() => {});

// Whether a red one is red by itself too tells what the tests beside it did to it (those of playing need a machine that keeps up)
// from a plain mistake. One mistake in a few shows only now and then, so it has to be green three times, and is never called green.
const AGAIN = 3;
for (const { file, tests } of files) {
  if (stopping) break;
  let red = tests.filter((test) => test.is === 'failed');
  if (file === 'WebKit' || red.length > 5) continue;
  for (let i = 1; i <= AGAIN && red.length > 0 && !stopping; i++) {
    const { tests: again, trouble } = await part(file, `${file}-again-${i}`, { ONLY: red.map((test) => test.n).join() });
    if (stopping) break;
    for (const test of red) test.again = (!trouble && again.find(({ n }) => n === test.n)?.is) || 'failed';
    red = red.filter((test) => test.again === 'passed');
  }
}
if (stopping) await new Promise(() => {});

const indent = (text) => text.split('\n').map((line) => `    ${line}`).join('\n');
const counts = files.map(({ file, count, tests, troubles, seconds }) => {
  const of = (is) => tests.filter((test) => test.is === is);
  const [passed, failed, skipped] = [of('passed'), of('failed'), of('skipped')];
  for (const test of failed) {
    console.log(`\n✖ ${file}: ${test.name}${test.at ? ` (${test.at})` : ''}${test.again === 'passed' ? `, but green ${AGAIN} times by itself` : test.again ? ', and by itself too' : ''}`);
    console.log(indent(test.message));
    if ('actual' in test) console.log(indent(`actual:   ${test.actual}\nexpected: ${test.expected}`));
  }
  for (const trouble of troubles) console.log(`\n✖ ${file}: ${trouble}`);
  for (const test of skipped) console.log(`\n﹣ ${file}: skipped: ${test.name}`);
  for (const test of file === 'WebKit' ? passed : []) console.log(`\n✔ ${file}: ${test.name}`);
  const timed = tests.filter((t) => typeof t.ms === 'number').sort((a, b) => b.ms - a.ms);
  if (timed.length > 0) {
    console.log(`\n${file} timings (slowest first):`);
    for (const t of timed) console.log(`  ${(t.ms / 1000).toFixed(1).padStart(5)} s  #${t.n} ${t.name}`);
  }
  const isGreen = failed.length === 0 && troubles.length === 0 && passed.length + skipped.length === count;
  const alone = failed.filter((test) => test.again === 'passed').length;
  const notes = [failed.length && `${failed.length} red${alone ? `, ${alone === failed.length ? 'but' : `${alone} of them`} green ${AGAIN} times alone` : ''}`, skipped.length && `${skipped.length} skipped`, count - tests.length > 0 && `${count - tests.length} not run`, count === 0 && 'not run'].filter(Boolean);
  const isRed = alone < failed.length || troubles.length > 0 || tests.length < count || count === 0;
  return { isGreen, isRed, seconds, text: `${file} ${passed.length}/${count}${notes.length ? ` (${notes.join(', ')})` : ''}` };
});

const first = async (program, flag) => (await promisify(execFile)(program, [flag], { signal: stopController.signal })).stdout.split('\n')[0].trim();
const [chrome, ffmpeg] = await Promise.all([first(process.env.CHROME, '--version'), first('ffmpeg', '-version')]);
if (stopping) await new Promise(() => {});
const isGreen = counts.every((count) => count.isGreen);
const verdict = isGreen ? 'GREEN' : counts.some((count) => count.isRed) ? 'RED' : 'UNSTEADY'; // all that was red is green by itself
console.log(`\n${counts.map(({ text, seconds }) => `${text.split(' ')[0]} ${Math.round(seconds)} s`).join(', ')}`);
console.log([
  `web-check ${commit}: ${verdict}: ${counts.map((count) => count.text).join(', ')}`,
  `${Math.round(Date.now() / 1000 - Number(began))} s`,
  chrome,
  // The tests make their files with it, and some red ones come from its version.
  ffmpeg.replace(/^ffmpeg version (\S+).*/, 'FFmpeg $1'),
  isMac ? await webkitVersion() : 'no WebKit here',
  ...(load > cores ? [`the machine was busy: load ${load.toFixed(0)} on ${cores} cores`] : []),
].join('; '));
process.exitCode = isGreen ? 0 : 1;
