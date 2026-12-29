// Fast unit tests for share.mjs and run.mjs (forward + reverse claiming, native semantics, failure/cleanup, ONLY, skips, and lock-crash cleanup).

import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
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

async function runViaHarness(base, name, source, workers) {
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
  await writeFile(noDarwin, "Object.defineProperty(process, 'platform', { value: 'linux' });\n");
  await writeFile(join(web, 'test', `${name}.test.mjs`), source);
  const res = await new Promise((resolve, reject) => {
    const child = spawn(
      process.execPath,
      ['--import', noDarwin, runPath, 'test', String(Math.floor(Date.now() / 1000)), web, out, `${name}:${workers}`],
      { env: childEnv({ CHROME: fakeChrome, PATH: `${bin}:${process.env.PATH ?? ''}` }), stdio: ['ignore', 'pipe', 'pipe'] },
    );
    let stdout = '';
    let stderr = '';
    let timedOut = false;
    const timer = setTimeout(() => {
      timedOut = true;
      child.kill('SIGKILL');
    }, 15_000);
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    child.on('error', (err) => {
      clearTimeout(timer);
      reject(err);
    });
    child.on('close', (status) => {
      clearTimeout(timer);
      if (timedOut) reject(new Error(`harness timeout: ${name}`));
      else resolve({ status, stdout, stderr });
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
