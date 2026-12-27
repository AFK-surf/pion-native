// Lets several processes share the tests of one file: each has its own Chrome and takes the next test that nobody has. Workers
// default to forward order; SHARE_ORDER=reverse registers tests in reverse order once the module's top-level statements finish.
//
//   CLAIMS=<directory> RESULTS=<file> [ONLY=3,8] [SHARE_ORDER=reverse] node --import ./share.mjs engine.test.mjs
//
// Stands in for `node:test` in the test file. Writes a line of JSON for each test it ran, and how many the file has.

import { appendFileSync, mkdirSync } from 'node:fs';
import { registerHooks } from 'node:module';
import { join } from 'node:path';
import * as real from 'node:test';
import { inspect } from 'node:util';

const LIMIT_MS = 240_000;
const only = process.env.ONLY?.split(',').map(Number);
const reverse = process.env.SHARE_ORDER === 'reverse' && !only;
let count = 0;
const pending = [];
let flushed = false;

const write = (line) => appendFileSync(process.env.RESULTS, `${JSON.stringify(line)}\n`);
const short = (value) => {
  const text = inspect(value, { depth: 4, breakLength: Infinity, maxArrayLength: 24, maxStringLength: 300 });
  return text.length > 600 ? `${text.slice(0, 600)} ...` : text;
};

function why(error) {
  if (!(error instanceof Error)) return { message: short(error) };
  const lines = error.message.split('\n').filter((line) => line.trim());
  const at = /([\w.-]+\.test\.mjs:\d+)/.exec(error.stack ?? '')?.[1];
  // What `assert` writes by itself is a title and the two values, or the expression that was false.
  const own = error.generatedMessage && 'actual' in error;
  const values = own && error.operator !== '==' ? { actual: short(error.actual), expected: short(error.expected) } : {};
  const message = own ? (error.operator === '==' ? lines.at(-1) : lines[0]) : lines.slice(0, 6).join('\n');
  return { message, at, ...(own || !('actual' in error) || typeof error.actual === 'boolean' ? values : { actual: short(error.actual), expected: short(error.expected) }) };
}

function claimed(n) {
  if (only) return only.includes(n);
  try {
    mkdirSync(join(process.env.CLAIMS, String(n)));
    return true;
  } catch (error) {
    if (error.code === 'EEXIST') return false;
    throw error;
  }
}

function register(n, name, options, body) {
  return real.test(name, options, async (t) => {
    if (!claimed(n)) return t.skip('another process has it');
    const from = performance.now();
    const done = (result) => write({ n, name, from: Math.round(from), ms: Math.round(performance.now() - from), ...result });
    let skipped = false;
    const skip = t.skip.bind(t);
    t.skip = (reason) => {
      skipped = true;
      skip(reason);
    };
    let timer;
    const late = new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error(`not done after ${LIMIT_MS / 1000} s`)), LIMIT_MS);
    });
    try {
      await Promise.race([body(t), late]);
      if (t.signal?.aborted) done({ is: 'failed', ...why(t.signal.reason ?? new Error('test aborted')) });
      else done({ is: skipped ? 'skipped' : 'passed' });
    } catch (error) {
      done({ is: 'failed', ...why(error) });
      throw error;
    } finally {
      clearTimeout(timer);
    }
  });
}

function flush() {
  if (flushed) return;
  flushed = true;
  for (let i = pending.length - 1; i >= 0; i--) register(...pending[i]);
  pending.length = 0;
}

function shared(name, options, body) {
  if (typeof options === 'function') [options, body] = [{}, options];
  if (options?.skip) return shared.skip(name);
  const n = count++;
  if (reverse && !flushed) {
    pending.push([n, name, options, body]);
    if (pending.length === 1) queueMicrotask(flush);
    return;
  }
  return register(n, name, options, body);
}

const unknown = (name) => () => {
  throw new Error(`share.mjs does not know ${name}`);
};
export * from 'node:test';
export const [describe, it, suite] = [unknown('describe'), unknown('it'), unknown('suite')];
shared.skip = (name) => write({ n: count++, name, ms: 0, is: 'skipped' });
export { shared as test, shared as default };

registerHooks({
  resolve: (specifier, context, next) =>
    specifier === 'node:test' && context.parentURL?.endsWith('.test.mjs') ? { url: import.meta.url, shortCircuit: true } : next(specifier, context),
});
process.on('exit', () => write({ count, from: Math.round(performance.now()) }));
