// Fast unit tests for share.mjs and run.mjs (forward + reverse claiming, native semantics, failure/cleanup, ONLY, skips, and lock-crash cleanup).

import assert from 'node:assert/strict';
import { execFileSync, spawn, spawnSync } from 'node:child_process';
import { existsSync, readFileSync, readdirSync } from 'node:fs';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';

const sharePath = fileURLToPath(new URL('share.mjs', import.meta.url));
const runPath = fileURLToPath(new URL('run.mjs', import.meta.url));

async function withDir(fn) {
  const dir = await mkdtemp(join(tmpdir(), 'share-test-'));
  try {
    await fn(dir);
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
}

function readNdjson(path) {
  if (!existsSync(path)) return [];
  return readFileSync(path, 'utf8').split('\n').filter(Boolean).map((line) => JSON.parse(line));
}

function childEnv(extra) {
  const env = { ...process.env, ...extra };
  delete env.NODE_TEST_CONTEXT;
  return env;
}

function runWorker(file, env) {
  return new Promise((resolve) => {
    const child = spawn(process.execPath, ['--import', sharePath, file], {
      stdio: ['ignore', 'pipe', 'pipe'],
      env: childEnv(env),
    });
    let stdout = '';
    let stderr = '';
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    child.on('close', (code) => resolve({ code, stdout, stderr, rows: readNdjson(env.RESULTS) }));
  });
}

function killGroup(pid) {
  if (!Number.isInteger(pid) || pid <= 1) return;
  try {
    process.kill(process.platform === 'win32' ? pid : -pid, 'SIGKILL');
  } catch {}
}

function directChildrenOf(parentPid) {
  if (process.platform === 'win32' || !Number.isInteger(parentPid) || parentPid <= 1) return [];
  try {
    const raw = execFileSync('ps', ['-axo', 'pid=,ppid='], { encoding: 'utf8' });
    const pids = [];
    for (const line of raw.split('\n')) {
      const m = line.trim().match(/^(\d+)\s+(\d+)$/);
      if (m && Number(m[2]) === parentPid) pids.push(Number(m[1]));
    }
    return pids;
  } catch {
    return [];
  }
}

async function waitGroupGone(pid, limitMs = 5_000) {
  if (process.platform === 'win32' || !Number.isInteger(pid) || pid <= 1) return;
  const deadline = Date.now() + limitMs;
  while (Date.now() < deadline) {
    try {
      process.kill(-pid, 'SIGKILL');
    } catch {
      return;
    }
    await new Promise((resolve) => setTimeout(resolve, 10));
  }
}

function collectOutDiagnostics(out) {
  if (!existsSync(out)) return '';
  const chunks = [];
  for (const name of readdirSync(out).sort()) {
    if (!/\.(log|ndjson)$/.test(name)) continue;
    try {
      const text = readFileSync(join(out, name), 'utf8');
      chunks.push(`--- ${name} ---\n${text.slice(-2_000)}`);
    } catch (error) {
      chunks.push(`--- ${name} (unreadable: ${error.message}) ---`);
    }
  }
  return chunks.join('\n');
}

function isAlive(pid) {
  if (!Number.isInteger(pid) || pid <= 1) return false;
  try {
    process.kill(pid, 0);
  } catch (error) {
    return error.code !== 'ESRCH';
  }
  if (process.platform === 'win32') return true;
  // On POSIX (notably macOS before launchd reaps an orphan), a zombie still answers kill(pid, 0).
  const res = spawnSync('ps', ['-o', 'state=', '-p', String(pid)], { encoding: 'utf8' });
  if (res.error) return true;
  const state = (res.stdout ?? '').trim();
  return state.length > 0 && !state.startsWith('Z');
}

async function waitForFile(path, child, timeoutMs = 5_000) {
  const deadline = Date.now() + timeoutMs;
  while (!existsSync(path)) {
    if (child && (child.exitCode !== null || child.signalCode !== null)) {
      throw new Error(`runner exited (${child.signalCode ?? child.exitCode}) before ${path} appeared`);
    }
    if (Date.now() >= deadline) throw new Error(`timed out waiting for ${path}`);
    await new Promise((resolve) => setTimeout(resolve, 15));
  }
}

async function runViaHarness(base, name, source, workers, { timeoutMs = 15_000, graceMs = 5_000, preloadExtra = '', onSpawn } = {}) {
  const web = join(base, `web-${name}`);
  const out = join(base, `out-${name}`);
  const bin = join(base, `bin-${name}`);
  await mkdir(join(web, 'test'), { recursive: true });
  await mkdir(out, { recursive: true });
  await mkdir(bin, { recursive: true });
  const fakeChrome = join(bin, 'fake-chrome');
  const fakeFfmpeg = join(bin, 'ffmpeg');
  const noDarwin = join(bin, 'no-darwin.mjs');
  await writeFile(fakeChrome, '#!/bin/sh\necho "FakeChrome 1.0"\n', { mode: 0o755 });
  await writeFile(fakeFfmpeg, '#!/bin/sh\necho "ffmpeg version 1.0"\n', { mode: 0o755 });
  // Only run.mjs loads this preload: split negative-PGID SIGKILL into an immediate leader kill and a 250 ms delayed
  // group kill (deduplicated per PGID) so tests deterministically catch any runner that exits without waiting.
  await writeFile(noDarwin, [
    "Object.defineProperty(process, 'platform', { value: 'linux' });",
    'const origKill = process.kill.bind(process);',
    'const pendingGroups = new Set();',
    'process.kill = (pid, signal) => {',
    "  if (signal !== 'SIGKILL' || typeof pid !== 'number' || pid >= -1) return origKill(pid, signal);",
    '  origKill(pid, 0);',
    '  if (!pendingGroups.has(pid)) {',
    '    pendingGroups.add(pid);',
    '    try { origKill(-pid, signal); } catch {}',
    '    const t = setTimeout(() => {',
    '      pendingGroups.delete(pid);',
    '      try { origKill(pid, signal); } catch {}',
    '    }, 250);',
    '    t.unref?.();',
    '  }',
    '  return true;',
    '};',
    preloadExtra,
  ].join('\n') + '\n');
  await writeFile(join(web, 'test', `${name}.test.mjs`), source);
  const res = await new Promise((resolve, reject) => {
    const child = spawn(
      process.execPath,
      ['--import', noDarwin, runPath, 'test', String(Math.floor(Date.now() / 1000)), web, out, `${name}:${workers}`],
      {
        env: childEnv({ CHROME: fakeChrome, PATH: `${bin}:${process.env.PATH ?? ''}` }),
        stdio: ['ignore', 'pipe', 'pipe'],
      },
    );
    let stdout = '';
    let stderr = '';
    let timedOut = false;
    let killTimer;
    let fallbackReap = Promise.resolve();
    const triggerTimeout = () => {
      if (timedOut) return;
      timedOut = true;
      clearTimeout(timer);
      child.kill('SIGTERM');
      killTimer = setTimeout(() => {
        // Snapshot detached worker process groups before force-killing run.mjs so workers cannot orphan.
        const workerPids = directChildrenOf(child.pid);
        try { child.kill('SIGKILL'); } catch {}
        for (const wpid of workerPids) killGroup(wpid);
        fallbackReap = Promise.all(workerPids.map((wpid) => waitGroupGone(wpid)));
      }, graceMs);
      killTimer.unref?.();
    };
    const timer = setTimeout(triggerTimeout, timeoutMs);
    onSpawn?.(child, out, triggerTimeout);
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    child.on('error', (err) => {
      clearTimeout(timer);
      clearTimeout(killTimer);
      reject(err);
    });
    child.on('close', async (status) => {
      clearTimeout(timer);
      clearTimeout(killTimer);
      await fallbackReap;
      if (timedOut) {
        const diag = collectOutDiagnostics(out);
        const detail = [
          `harness timeout: ${name}`,
          stdout && `--- stdout ---\n${stdout.slice(-2_000)}`,
          stderr && `--- stderr ---\n${stderr.slice(-2_000)}`,
          diag,
        ].filter(Boolean).join('\n');
        reject(new Error(detail));
      } else {
        resolve({ status, stdout, stderr });
      }
    });
  });
  const files = existsSync(out) ? readdirSync(out).filter((n) => n.endsWith('.ndjson')) : [];
  const parts = Object.fromEntries(files.map((f) => [f, readNdjson(join(out, f))]));
  return { code: res.status, stdout: res.stdout, stderr: res.stderr, out, parts };
}

async function runLimited(tasks, limit) {
  let next = 0;
  const results = await Promise.allSettled(Array.from({ length: Math.min(limit, tasks.length) }, async () => {
    while (next < tasks.length) {
      const i = next++;
      await tasks[i]();
    }
  }));
  const failed = results.find((r) => r.status === 'rejected');
  if (failed) throw failed.reason;
}

for (const workers of [2, 3, 4]) {
  test(`forward + reverse with ${workers} workers claims every test once and reverse starts at the tail`, async () => {
    await withDir(async (dir) => {
      const claims = join(dir, 'claims');
      const gate = join(dir, 'gate');
      await mkdir(claims);
      await mkdir(gate);
      const file = join(dir, 'pool.test.mjs');
      await writeFile(file, `
        import { existsSync, writeFileSync } from 'node:fs';
        import { join } from 'node:path';
        import { after, before, test } from 'node:test';
        const gate = ${JSON.stringify(gate)};
        const id = process.env.WORKER_ID;
        const waitFor = async (pred) => {
          const deadline = Date.now() + 5000;
          while (!pred()) {
            if (Date.now() >= deadline) throw new Error('barrier timeout');
            await new Promise((resolve) => setTimeout(resolve, 15));
          }
        };
        before(async () => {
          writeFileSync(join(gate, 'ready-' + id), 'ok');
          await waitFor(() => {
            for (let k = 0; k < ${workers}; k++) if (!existsSync(join(gate, 'ready-' + k))) return false;
            return true;
          });
        });
        after(() => {});
        for (let i = 0; i < 8; i++) {
          test('case-' + i, async () => {
            if (i === 0 || i === 7) writeFileSync(join(gate, 'started-' + i), id);
            await waitFor(() => existsSync(join(gate, 'started-0')) && existsSync(join(gate, 'started-7')));
          });
        }
      `);
      const parts = await Promise.all(Array.from({ length: workers }, (_, i) => runWorker(file, {
        CLAIMS: claims,
        RESULTS: join(dir, `w-${i}.ndjson`),
        WORKER_ID: String(i),
        ...(i % 2 === 1 ? { SHARE_ORDER: 'reverse' } : {}),
      })));
      for (const [i, part] of parts.entries()) {
        assert.equal(part.code, 0, `worker ${i} failed: ${part.stderr}\n${part.stdout}`);
        const count = part.rows.find((r) => 'count' in r)?.count;
        assert.equal(count, 8, `worker ${i} reported wrong count`);
      }
      const ran = parts.flatMap((p) => p.rows.filter((r) => 'n' in r));
      assert.equal(ran.length, 8, `expected 8 total runs, got ${ran.length}`);
      assert.deepEqual(ran.map((r) => r.n).sort((a, b) => a - b), [0, 1, 2, 3, 4, 5, 6, 7]);
      assert.ok(ran.every((r) => r.is === 'passed'));
      const forwardFirsts = parts.filter((_, i) => i % 2 === 0).map((p) => p.rows.find((r) => 'n' in r)?.n);
      const reverseFirsts = parts.filter((_, i) => i % 2 === 1).map((p) => p.rows.find((r) => 'n' in r)?.n);
      assert.ok(forwardFirsts.includes(0), `a forward worker should start at #0, got ${JSON.stringify(forwardFirsts)}`);
      assert.ok(reverseFirsts.includes(7), `a reverse worker should start at #7, got ${JSON.stringify(reverseFirsts)}`);
      for (const [i, part] of parts.entries()) {
        const seq = part.rows.filter((r) => 'n' in r).map((r) => r.n);
        for (let k = 1; k < seq.length; k++) {
          if (i % 2 === 0) assert.ok(seq[k] > seq[k - 1], `forward worker ${i} ran out of order: ${seq}`);
          else assert.ok(seq[k] < seq[k - 1], `reverse worker ${i} ran out of order: ${seq}`);
        }
      }
    });
  });
}

test('reverse mode matches native node:test for non-Error throws, hooks, timeout, abort, mock, subtests, and late registration', async () => {
  await withDir(async (dir) => {
    const forceTail = `
      import { existsSync, writeFileSync } from 'node:fs';
      import { join } from 'node:path';
      import { after, before, test } from 'node:test';
      const gate = join(process.env.SHARED_DIR ?? '.', 'gate');
      before(async () => {
        if (!process.env.CLAIMS || process.env.SHARE_ORDER === 'reverse') return;
        const deadline = Date.now() + 5000;
        while (!existsSync(gate)) {
          if (Date.now() >= deadline) throw new Error('gate timeout');
          await new Promise((resolve) => setTimeout(resolve, 15));
        }
      });
      after(() => { if (process.env.SHARE_ORDER === 'reverse') writeFileSync(gate, 'ok'); });
    `;
    const harnessCases = [
      ['nullThrow', "test('boom', () => { throw null; });", true],
      ['nullPromise', "test('boom', () => Promise.reject(null));", true],
      ['undefThrow', "test('boom', () => { throw undefined; });", true],
      ['hookNull', "test('cleanup', (t) => { t.after(() => { throw null; }); });", false],
      ['timeoutLate', "test('deadline', { timeout: 10 }, async () => { await new Promise((r) => setTimeout(r, 80)); });", true],
    ];
    const claims = join(dir, 'claims-native');
    const abortClaims = join(dir, 'claims-abort');
    await Promise.all([mkdir(claims), mkdir(abortClaims)]);
    const nativeFile = join(dir, 'native.test.mjs');
    const abortFile = join(dir, 'abort.test.mjs');
    await Promise.all([
      writeFile(nativeFile, `
        import assert from 'node:assert/strict';
        import { appendFileSync } from 'node:fs';
        import { after, before, test } from 'node:test';
        const trace = ${JSON.stringify(join(dir, 'native-trace.txt'))};
        const log = (s) => appendFileSync(trace, s + '\\n');
        before(() => log('before'));
        test('mock-and-subtest', async (t) => {
          const obj = { value: () => 1 };
          t.mock.method(obj, 'value', () => 2);
          assert.equal(obj.value(), 2);
          await t.test('nested', () => log('nested'));
          log('first');
        });
        await new Promise((r) => setImmediate(r));
        test('late', () => log('late'));
        after(() => log('after'));
      `),
      writeFile(abortFile, `
        import { test } from 'node:test';
        test('aborted', { signal: AbortSignal.abort() }, () => { throw new Error('must not run'); });
      `),
    ]);
    await runLimited([
      ...harnessCases.map(([name, body, expectBodyFail]) => async () => {
        const res = await runViaHarness(dir, name, forceTail + body, 2);
        assert.equal(res.code, 1, `${name}: expected non-zero exit, stdout=${res.stdout}\nstderr=${res.stderr}`);
        assert.match(res.stdout, /RED:/, `${name}: expected RED verdict, got ${res.stdout}`);
        if (expectBodyFail) {
          const allTests = Object.values(res.parts).flat().filter((r) => 'n' in r);
          assert.ok(allTests.some((r) => r.is === 'failed'), `${name}: expected failed row in ${JSON.stringify(res.parts)}`);
        } else {
          assert.match(res.stdout, new RegExp(`${name}: it ended with 1:`), `${name}: expected worker exit failure in ${res.stdout}`);
        }
      }),
      async () => {
        const nativeRes = await runWorker(nativeFile, {
          CLAIMS: claims,
          RESULTS: join(dir, 'native.ndjson'),
          SHARE_ORDER: 'reverse',
        });
        assert.equal(nativeRes.code, 0, nativeRes.stderr);
        assert.equal(nativeRes.rows.find((r) => 'count' in r)?.count, 2);
        assert.deepEqual(
          nativeRes.rows.filter((r) => 'n' in r).map((r) => [r.n, r.is]),
          [[0, 'passed'], [1, 'passed']],
        );
        assert.deepEqual(readFileSync(join(dir, 'native-trace.txt'), 'utf8').trim().split('\n'), [
          'before', 'nested', 'first', 'late', 'after',
        ]);
      },
      async () => {
        const abortRes = await runWorker(abortFile, {
          CLAIMS: abortClaims,
          RESULTS: join(dir, 'abort.ndjson'),
          SHARE_ORDER: 'reverse',
        });
        assert.equal(abortRes.code, 1, 'pre-aborted test must exit non-zero like native node:test');
        assert.equal(abortRes.rows.filter((r) => 'n' in r).length, 0);
      },
    ], 3);
  });
});

test('reverse mode continues after a failure, runs every after hook, writes failure details, and exits non-zero', async () => {
  await withDir(async (dir) => {
    const claims = join(dir, 'claims');
    const events = join(dir, 'events.txt');
    const results = join(dir, 'res.ndjson');
    await mkdir(claims);
    const file = join(dir, 'fail.test.mjs');
    await writeFile(file, `
      import assert from 'node:assert/strict';
      import { appendFileSync } from 'node:fs';
      import { after, afterEach, before, beforeEach, test } from 'node:test';
      const log = (s) => appendFileSync(${JSON.stringify(events)}, s + '\\n');
      before(() => log('before'));
      beforeEach((t) => log('beforeEach:' + t.name));
      afterEach((t) => log('afterEach:' + t.name));
      after(() => log('after-1'));
      after(() => log('after-2'));
      test('zero', () => { log('run:0'); });
      test('one-boom', () => { log('run:1'); assert.equal(1, 2); });
      test('two', () => { log('run:2'); });
    `);
    const res = await runWorker(file, { CLAIMS: claims, RESULTS: results, SHARE_ORDER: 'reverse' });
    assert.notEqual(res.code, 0, 'worker must exit non-zero when a test fails');
    assert.equal(res.rows.find((r) => 'count' in r)?.count, 3);
    const byN = new Map(res.rows.filter((r) => 'n' in r).map((r) => [r.n, r]));
    assert.deepEqual([...byN.keys()].sort((a, b) => a - b), [0, 1, 2]);
    assert.equal(byN.get(2)?.is, 'passed');
    assert.equal(byN.get(1)?.is, 'failed');
    assert.ok(byN.get(1)?.message, 'failed row must carry a message');
    assert.equal(byN.get(1)?.actual, '1');
    assert.equal(byN.get(1)?.expected, '2');
    assert.equal(byN.get(0)?.is, 'passed');
    const trace = readFileSync(events, 'utf8').trim().split('\n');
    assert.deepEqual(trace, [
      'before',
      'beforeEach:two', 'run:2', 'afterEach:two',
      'beforeEach:one-boom', 'run:1', 'afterEach:one-boom',
      'beforeEach:zero', 'run:0', 'afterEach:zero',
      'after-1', 'after-2',
    ]);
  });
});

test('reverse mode still runs after hooks when before throws', async () => {
  await withDir(async (dir) => {
    const claims = join(dir, 'claims');
    const events = join(dir, 'events.txt');
    await mkdir(claims);
    const file = join(dir, 'before-fail.test.mjs');
    await writeFile(file, `
      import { appendFileSync } from 'node:fs';
      import { after, before, test } from 'node:test';
      const log = (s) => appendFileSync(${JSON.stringify(events)}, s + '\\n');
      before(() => { log('before'); throw new Error('setup boom'); });
      after(() => log('after'));
      test('never', () => { log('ran'); });
    `);
    const res = await runWorker(file, { CLAIMS: claims, RESULTS: join(dir, 'res.ndjson'), SHARE_ORDER: 'reverse' });
    assert.notEqual(res.code, 0, 'worker must exit non-zero when before throws');
    assert.equal(res.rows.find((r) => 'count' in r)?.count, 1);
    assert.equal(res.rows.filter((r) => 'n' in r).length, 0);
    assert.deepEqual(readFileSync(events, 'utf8').trim().split('\n'), ['before', 'after']);
  });
});

test('ONLY runs only specified test indices even when SHARE_ORDER=reverse', async () => {
  await withDir(async (dir) => {
    const file = join(dir, 'only.test.mjs');
    await writeFile(file, `
      import { after, before, test } from 'node:test';
      before(() => {});
      after(() => {});
      for (let i = 0; i < 5; i++) test('t-' + i, () => {});
    `);
    const res = await runWorker(file, { RESULTS: join(dir, 'res.ndjson'), ONLY: '1,3', SHARE_ORDER: 'reverse' });
    assert.equal(res.code, 0, res.stderr);
    assert.equal(res.rows.find((r) => 'count' in r)?.count, 5);
    const ran = res.rows.filter((r) => 'n' in r);
    assert.deepEqual(ran.map((r) => [r.n, r.is]), [[1, 'passed'], [3, 'passed']]);
  });
});

test('test.skip, { skip: true }, { skip: reason }, and t.skip() keep exact counts in forward and reverse modes', async () => {
  await withDir(async (dir) => {
    const file = join(dir, 'skip.test.mjs');
    await writeFile(file, `
      import { test } from 'node:test';
      test('a', () => {});
      test.skip('b', () => {});
      test('c', { skip: true }, () => {});
      test('d', { skip: 'not here' }, () => {});
      test('e', (t) => { t.skip('runtime'); });
      test('f', () => {});
    `);
    for (const order of ['forward', 'reverse']) {
      const claims = join(dir, `claims-${order}`);
      await mkdir(claims);
      const res = await runWorker(file, {
        CLAIMS: claims,
        RESULTS: join(dir, `res-${order}.ndjson`),
        ...(order === 'reverse' ? { SHARE_ORDER: 'reverse' } : {}),
      });
      assert.equal(res.code, 0, `${order}: ${res.stderr}`);
      assert.equal(res.rows.find((r) => 'count' in r)?.count, 6, `${order}: count`);
      const byN = new Map(res.rows.filter((r) => 'n' in r).map((r) => [r.n, r.is]));
      assert.deepEqual([...byN.entries()].sort((a, b) => a[0] - b[0]), [
        [0, 'passed'],
        [1, 'skipped'],
        [2, 'skipped'],
        [3, 'skipped'],
        [4, 'skipped'],
        [5, 'passed'],
      ], `${order}: statuses`);
    }
  });
});

test('run.mjs reports exit code 71 to the waiting worker and cleans lock/tmp', async () => {
  await withDir(async (dir) => {
    const res = await runViaHarness(dir, 'lockcrash', `
      import { existsSync, linkSync, mkdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
      import { join } from 'node:path';
      import { test } from 'node:test';
      import { setTimeout as delay } from 'node:timers/promises';
      const shared = process.env.SHARED_DIR;
      const base = join(shared, 'base');
      const lock = base + '.lock';
      const ready = base + '.ready';
      const failed = base + '.failed';
      const waiting = join(shared, 'waiting');
      test('holder', async () => {
        const pidTmp = base + '.pid-' + process.pid;
        writeFileSync(pidTmp, process.pid + '\\n');
        linkSync(pidTmp, lock);
        rmSync(pidTmp, { force: true });
        mkdirSync(base + '.tmp-' + process.pid, { recursive: true });
        writeFileSync(join(base + '.tmp-' + process.pid, 'partial.mp4'), 'half');
        while (!existsSync(waiting)) await delay(20);
        process.exit(71);
      });
      test('follower', async () => {
        while (!existsSync(lock)) await delay(20);
        writeFileSync(waiting, '1');
        // run.mjs must publish the failure before releasing the lock.
        while (existsSync(lock)) await delay(20);
        if (existsSync(ready)) throw new Error('unexpected ready');
        throw new Error('shared fixture base failed: ' + readFileSync(failed, 'utf8'));
      });
    `, 2);
    assert.equal(res.code, 1, `expected non-zero exit: ${res.stdout}\n${res.stderr}`);
    const shared = join(res.out, 'shared-lockcrash');
    const files = readdirSync(shared);
    assert.ok(files.includes('base.failed'), `expected base.failed in ${files}`);
    assert.ok(!files.some((f) => f.endsWith('.lock')), `lock file leaked: ${files}`);
    assert.ok(!files.some((f) => f.includes('.tmp-')), `tmp dir leaked: ${files}`);
    const reason = readFileSync(join(shared, 'base.failed'), 'utf8').trim();
    const workers = ['lockcrash-1', 'lockcrash-2'];
    const holder = workers.find((id) => reason === `worker ${id} ended with 71`);
    assert.ok(holder, `unexpected failure reason: ${reason}`);
    // Only the original workers share the fixture. The harness timeout bounds their wait.
    const other = workers.find((id) => id !== holder);
    const follower = res.parts[`${other}.ndjson`].find((r) => r.name === 'follower');
    assert.equal(follower?.is, 'failed');
    assert.equal(follower.message, `shared fixture base failed: ${reason}`);
  });
});

test('run.mjs waits for workers and grandchildren to exit on SIGTERM so immediate rm never hits ENOTEMPTY', async () => {
  await withDir(async (dir) => {
    const pidsDir = join(dir, 'pids');
    await mkdir(pidsDir);
    const readyFile = join(dir, 'ready');
    const source = `
      import { spawn } from 'node:child_process';
      import { rmSync, writeFileSync } from 'node:fs';
      import { join } from 'node:path';
      import { test } from 'node:test';
      const pidsDir = ${JSON.stringify(pidsDir)};
      const readyFile = ${JSON.stringify(readyFile)};
      const shared = process.env.SHARED_DIR;
      const grandchildScript = [
        "const { rmSync, writeFileSync } = require('node:fs');",
        "const { join } = require('node:path');",
        "const shared = process.env.SHARED_DIR;",
        "const pidsDir = process.env.PIDS_DIR;",
        "const readyFile = process.env.READY_FILE;",
        "writeFileSync(join(pidsDir, 'grand-' + process.pid), String(process.pid));",
        "let i = 0;",
        "const tick = () => {",
        "  const f = join(shared, 'g-' + process.pid + '-' + (i++));",
        "  writeFileSync(f, 'x');",
        "  if (i === 1) writeFileSync(readyFile, 'ok');",
        "  rmSync(f, { force: true });",
        "};",
        "tick();",
        "setInterval(tick, 5);",
        "setTimeout(() => process.exit(0), 10000);",
      ].join('\\n');
      test('active-writer', async () => {
        writeFileSync(join(pidsDir, 'worker-' + process.pid), String(process.pid));
        const g = spawn(process.execPath, ['-e', grandchildScript], {
          stdio: 'ignore',
          env: { ...process.env, PIDS_DIR: pidsDir, READY_FILE: readyFile },
        });
        g.unref();
        let i = 0;
        const iv = setInterval(() => {
          const f = join(shared, 'w-' + process.pid + '-' + (i++));
          writeFileSync(f, 'x');
          rmSync(f, { force: true });
        }, 5);
        await new Promise((resolve) => setTimeout(resolve, 10_000));
        clearInterval(iv);
      });
    `;
    let harnessOut = '';
    let readyErr = null;
    const res = await runViaHarness(dir, 'sigterm-reap', source, 2, {
      timeoutMs: 60_000,
      onSpawn: (child, out) => {
        harnessOut = out;
        waitForFile(readyFile, child, 55_000).then(
          () => child.kill('SIGTERM'),
          (err) => {
            readyErr = err;
            child.kill('SIGTERM');
          },
        );
      },
    });
    if (readyErr) throw readyErr;
    assert.equal(res.code, 143, `expected SIGTERM exit 143, got ${res.code}, stderr=${res.stderr}`);
    const recorded = readdirSync(pidsDir).map((f) => Number(readFileSync(join(pidsDir, f), 'utf8').trim()));
    assert.ok(recorded.length >= 2, `expected worker and grandchild pids, got ${JSON.stringify(recorded)}`);
    for (const pid of recorded) {
      assert.equal(isAlive(pid), false, `descendant pid ${pid} survived run.mjs exit`);
    }
    await rm(harnessOut, { recursive: true, force: true });
  });
});

test('runViaHarness timeout cleanly reaps detached workers and grandchildren without ENOTEMPTY', async () => {
  await withDir(async (dir) => {
    const pidsDir = join(dir, 'pids');
    await mkdir(pidsDir);
    const readyFile = join(dir, 'ready');
    const source = `
      import { spawn } from 'node:child_process';
      import { rmSync, writeFileSync } from 'node:fs';
      import { join } from 'node:path';
      import { test } from 'node:test';
      const pidsDir = ${JSON.stringify(pidsDir)};
      const readyFile = ${JSON.stringify(readyFile)};
      const shared = process.env.SHARED_DIR;
      const grandchildScript = [
        "const { rmSync, writeFileSync } = require('node:fs');",
        "const { join } = require('node:path');",
        "const shared = process.env.SHARED_DIR;",
        "const pidsDir = process.env.PIDS_DIR;",
        "const readyFile = process.env.READY_FILE;",
        "writeFileSync(join(pidsDir, 'grand-' + process.pid), String(process.pid));",
        "let i = 0;",
        "const tick = () => {",
        "  const f = join(shared, 'tg-' + process.pid + '-' + (i++));",
        "  writeFileSync(f, 'x');",
        "  if (i === 1) writeFileSync(readyFile, 'ok');",
        "  rmSync(f, { force: true });",
        "};",
        "tick();",
        "setInterval(tick, 5);",
        "setTimeout(() => process.exit(0), 10000);",
      ].join('\\n');
      test('hangs', async () => {
        console.log('worker-diag-marker');
        writeFileSync(join(pidsDir, 'worker-' + process.pid), String(process.pid));
        const g = spawn(process.execPath, ['-e', grandchildScript], {
          stdio: 'ignore',
          env: { ...process.env, PIDS_DIR: pidsDir, READY_FILE: readyFile },
        });
        g.unref();
        let i = 0;
        const iv = setInterval(() => {
          const f = join(shared, 't-' + process.pid + '-' + (i++));
          writeFileSync(f, 'x');
          rmSync(f, { force: true });
        }, 5);
        await new Promise((resolve) => setTimeout(resolve, 10_000));
        clearInterval(iv);
      });
    `;
    let readyErr = null;
    await assert.rejects(
      runViaHarness(dir, 'timeout-reap', source, 2, {
        timeoutMs: 60_000,
        onSpawn: (child, _out, triggerTimeout) => {
          waitForFile(readyFile, child, 55_000).then(
            () => triggerTimeout(),
            (err) => {
              readyErr = err;
              triggerTimeout();
            },
          );
        },
      }),
      (err) => {
        assert.match(err.message, /harness timeout: timeout-reap/);
        assert.match(err.message, /worker-diag-marker/);
        return true;
      },
    );
    if (readyErr) throw readyErr;
    const recorded = readdirSync(pidsDir).map((f) => Number(readFileSync(join(pidsDir, f), 'utf8').trim()));
    assert.ok(recorded.length >= 2, `expected worker and grandchild pids, got ${JSON.stringify(recorded)}`);
    for (const pid of recorded) {
      assert.equal(isAlive(pid), false, `timed-out descendant pid ${pid} survived runViaHarness rejection`);
    }
  });
});

test('runViaHarness fallback SIGKILL reaps detached workers when run.mjs ignores SIGTERM', async () => {
  await withDir(async (dir) => {
    const pidsDir = join(dir, 'pids');
    await mkdir(pidsDir);
    const readyFile = join(dir, 'ready');
    const source = `
      import { spawn } from 'node:child_process';
      import { rmSync, writeFileSync } from 'node:fs';
      import { join } from 'node:path';
      import { test } from 'node:test';
      const pidsDir = ${JSON.stringify(pidsDir)};
      const readyFile = ${JSON.stringify(readyFile)};
      const shared = process.env.SHARED_DIR;
      const grandchildScript = [
        "const { rmSync, writeFileSync } = require('node:fs');",
        "const { join } = require('node:path');",
        "const shared = process.env.SHARED_DIR;",
        "const pidsDir = process.env.PIDS_DIR;",
        "const readyFile = process.env.READY_FILE;",
        "writeFileSync(join(pidsDir, 'grand-' + process.pid), String(process.pid));",
        "let i = 0;",
        "const tick = () => {",
        "  const f = join(shared, 'fg-' + process.pid + '-' + (i++));",
        "  writeFileSync(f, 'x');",
        "  if (i === 1) writeFileSync(readyFile, 'ok');",
        "  rmSync(f, { force: true });",
        "};",
        "tick();",
        "setInterval(tick, 5);",
        "setTimeout(() => process.exit(0), 10000);",
      ].join('\\n');
      test('hangs-under-stubborn-runner', async () => {
        writeFileSync(join(pidsDir, 'worker-' + process.pid), String(process.pid));
        const g = spawn(process.execPath, ['-e', grandchildScript], {
          stdio: 'ignore',
          env: { ...process.env, PIDS_DIR: pidsDir, READY_FILE: readyFile },
        });
        g.unref();
        await new Promise((resolve) => setTimeout(resolve, 10_000));
      });
    `;
    const ignoreSigterm = [
      'const origOn = process.on.bind(process);',
      "process.on = (ev, fn) => (ev === 'SIGTERM' ? origOn(ev, () => {}) : origOn(ev, fn));",
    ].join('\n');
    let readyErr = null;
    await assert.rejects(
      runViaHarness(dir, 'fallback-reap', source, 2, {
        timeoutMs: 60_000,
        graceMs: 250,
        preloadExtra: ignoreSigterm,
        onSpawn: (child, _out, triggerTimeout) => {
          waitForFile(readyFile, child, 55_000).then(
            () => triggerTimeout(),
            (err) => {
              readyErr = err;
              triggerTimeout();
            },
          );
        },
      }),
      /harness timeout: fallback-reap/,
    );
    if (readyErr) throw readyErr;
    const recorded = readdirSync(pidsDir).map((f) => Number(readFileSync(join(pidsDir, f), 'utf8').trim()));
    assert.ok(recorded.length >= 2, `expected worker and grandchild pids, got ${JSON.stringify(recorded)}`);
    for (const pid of recorded) {
      assert.equal(isAlive(pid), false, `fallback-killed descendant pid ${pid} survived runViaHarness rejection`);
    }
  });
});

test('run.mjs surfaces log write errors and does not hang when a worker emits 4 MiB', async () => {
  await withDir(async (dir) => {
    const outDir = join(dir, 'out-logerr');
    await mkdir(join(outDir, 'logerr-1.log'), { recursive: true });
    const source = `
      import { test } from 'node:test';
      test('noisy', () => {
        const chunk = 'x'.repeat(65536) + '\\n';
        for (let i = 0; i < 64; i++) process.stdout.write(chunk);
      });
    `;
    const res = await runViaHarness(dir, 'logerr', source, 1, { timeoutMs: 15_000 });
    assert.equal(res.code, 1, `expected non-zero exit on log write failure, stdout=${res.stdout}\nstderr=${res.stderr}`);
    assert.match(res.stdout, /RED:/, `expected RED verdict, got ${res.stdout}`);
    assert.match(res.stdout, /log write failed:.*EISDIR/, `expected EISDIR log failure in stdout, got ${res.stdout}`);
  });
});

test('run.mjs reaps lingering stdio-ignored grandchildren before normal exit', async () => {
  await withDir(async (dir) => {
    const pidsDir = join(dir, 'pids');
    await mkdir(pidsDir);
    const readyFile = join(dir, 'ready');
    const source = `
      import { spawn } from 'node:child_process';
      import { existsSync, rmSync, writeFileSync } from 'node:fs';
      import { join } from 'node:path';
      import { test } from 'node:test';
      const pidsDir = ${JSON.stringify(pidsDir)};
      const readyFile = ${JSON.stringify(readyFile)};
      const grandchildScript = [
        "const { rmSync, writeFileSync } = require('node:fs');",
        "const { join } = require('node:path');",
        "const shared = process.env.SHARED_DIR;",
        "const pidsDir = process.env.PIDS_DIR;",
        "const readyFile = process.env.READY_FILE;",
        "writeFileSync(join(pidsDir, 'grand-' + process.pid), String(process.pid));",
        "let i = 0;",
        "const tick = () => {",
        "  const f = join(shared, 'l-' + process.pid + '-' + (i++));",
        "  writeFileSync(f, 'x');",
        "  if (i === 1) writeFileSync(readyFile, 'ok');",
        "  rmSync(f, { force: true });",
        "};",
        "tick();",
        "setInterval(tick, 5);",
        "setTimeout(() => process.exit(0), 10000);",
      ].join('\\n');
      test('spawns-lingering-grandchild', async () => {
        const g = spawn(process.execPath, ['-e', grandchildScript], {
          stdio: 'ignore',
          env: { ...process.env, PIDS_DIR: pidsDir, READY_FILE: readyFile },
        });
        g.unref();
        const deadline = Date.now() + 5000;
        while (!existsSync(readyFile)) {
          if (Date.now() >= deadline) throw new Error('grandchild never started');
          await new Promise((resolve) => setTimeout(resolve, 15));
        }
      });
    `;
    const res = await runViaHarness(dir, 'normal-reap', source, 1);
    assert.equal(res.code, 0, `expected normal exit 0, stdout=${res.stdout}\nstderr=${res.stderr}`);
    const recorded = readdirSync(pidsDir).map((f) => Number(readFileSync(join(pidsDir, f), 'utf8').trim()));
    assert.equal(recorded.length, 1, `expected 1 grandchild pid, got ${JSON.stringify(recorded)}`);
    assert.equal(isAlive(recorded[0]), false, `lingering grandchild pid ${recorded[0]} survived normal run.mjs exit`);
  });
});
