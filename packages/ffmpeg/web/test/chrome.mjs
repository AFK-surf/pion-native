// A headless Chrome over its DevTools protocol, with nothing to install: Node 22 or later.
// CHROME names the browser.

import { spawn } from 'node:child_process';
import { rm } from 'node:fs/promises';
import { own } from './own.mjs';

export async function launch({ args = [] } = {}) {
  const profile = await own();
  // (nothing is said over its pipe, the last two of `stdio`, which is there to break: Chrome ends once nobody is at the other
  // end. So none goes on for days whose test was killed)
  const chrome = spawn(process.env.CHROME ?? 'google-chrome', [
    '--headless=new', '--remote-debugging-port=0', '--remote-debugging-pipe', `--user-data-dir=${profile}`, '--no-first-run',
    '--no-default-browser-check', '--autoplay-policy=no-user-gesture-required', '--mute-audio', ...args, 'about:blank',
  ], { stdio: ['ignore', 'ignore', 'pipe', 'pipe', 'pipe'] });
  const ended = new Promise((resolve) => chrome.on('exit', resolve)); // (listened for from the start: it may end of itself)
  const clean = () => {
    // (what Chrome started of its own, its updater say, holds on to them, and would keep this from ending)
    for (const end of chrome.stdio) end?.destroy();
    return rm(profile, { recursive: true, force: true, maxRetries: 5 });
  };
  let slow;
  let socket;
  try {
    const url = await new Promise((resolve, reject) => {
      let text = '';
      chrome.stderr.on('data', (data) => {
        text += data;
        const found = /DevTools listening on (ws:\S+)/.exec(text);
        if (found) resolve(found[1]);
      });
      chrome.on('exit', (code) => reject(new Error(`Chrome ended with ${code}:\n${text}`)));
      chrome.on('error', reject);
      // (seen on a very busy computer: it is there, and never gets as far as that)
      slow = setTimeout(() => reject(new Error(`Chrome did not start in a minute:\n${text}`)), 60_000);
    }).finally(() => clearTimeout(slow));
    socket = new WebSocket(url);
    await new Promise((resolve, reject) => Object.assign(socket, { onopen: resolve, onerror: () => reject(new Error('Chrome said where it listens, and is not there.')) }));
  } catch (error) {
    // (one that never came to be has no pid, and does not end either)
    if (chrome.pid) {
      chrome.kill('SIGKILL');
      await ended;
    }
    await clean().catch(() => {});
    throw error;
  }
  const calls = new Map();
  const listeners = new Set();
  let last = 0;
  socket.onmessage = ({ data }) => {
    const message = JSON.parse(data);
    if (message.id === undefined) return listeners.forEach((listen) => listen(message));
    if (!calls.has(message.id)) return;
    const { resolve, reject } = calls.get(message.id);
    calls.delete(message.id);
    message.error ? reject(new Error(message.error.message)) : resolve(message.result);
  };
  // It can go before it answers.
  let lose;
  const lost = new Promise((_, reject) => { lose = reject; });
  lost.catch(() => {});
  socket.onclose = () => {
    lose(new Error('Chrome is gone.'));
    calls.forEach(({ reject }) => reject(new Error('Chrome is gone.')));
    calls.clear();
  };
  const send = (method, params = {}, sessionId) =>
    new Promise((resolve, reject) => {
      if (socket.readyState !== WebSocket.OPEN) return reject(new Error('Chrome is gone.'));
      calls.set(++last, { resolve, reject });
      socket.send(JSON.stringify({ id: last, method, params, sessionId }));
    });

  return {
    pid: chrome.pid,
    version: async () => (await send('Browser.getVersion')).product,
    async page(target, { width = 1280, height = 800, scale = 1, mobile = false } = {}) {
      const { targetId } = await send('Target.createTarget', { url: 'about:blank' });
      const { sessionId } = await send('Target.attachToTarget', { targetId, flatten: true });
      const page = {
        logs: [],
        send: (method, params) => send(method, params, sessionId),
        on: (method, f) => listeners.add((m) => m.sessionId === sessionId && m.method === method && f(m.params)),
        size: async (w, h, deviceScaleFactor = scale, phone = mobile) => {
          await page.send('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor, mobile: phone });
          await page.send('Emulation.setTouchEmulationEnabled', { enabled: phone });
        },
        /** Runs `f(...values)` in the page and returns what it resolves to. */
        async run(f, ...values) {
          const expression = `(${f})(${values.map((v) => JSON.stringify(v)).join(',')})`;
          const r = await Promise.race([page.send('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true, userGesture: true }), crashed]);
          if (r.exceptionDetails) throw new Error(r.exceptionDetails.exception?.description ?? r.exceptionDetails.text);
          return r.result.value;
        },
        async until(f, ...values) {
          const end = Date.now() + 60_000;
          for (;;) {
            const value = await page.run(f, ...values);
            if (value) return value;
            if (Date.now() > end) throw new Error(`timed out: ${f}\n${page.logs.join('\n')}`);
            await new Promise((resolve) => setTimeout(resolve, 50));
          }
        },
        async shot() {
          const { data } = await page.send('Page.captureScreenshot', { format: 'png' });
          return Buffer.from(data, 'base64');
        },
        mouse: (type, x, y, more = {}) =>
          page.send('Input.dispatchMouseEvent', { type, x, y, button: 'left', buttons: type === 'mouseReleased' ? 0 : 1, clickCount: 1, ...more }),
      };
      // Nothing answers any more then.
      const crashed = new Promise((_, reject) => page.on('Inspector.targetCrashed', () => reject(new Error('The page crashed.'))));
      crashed.catch(() => {});
      // What the workers say belongs to the page.
      page.on('Target.attachedToTarget', ({ sessionId: worker }) => {
        listeners.add((m) => m.sessionId === worker && m.method === 'Runtime.consoleAPICalled' && page.logs.push(m.params.args.map((a) => a.value ?? a.description).join(' ')));
        send('Runtime.enable', {}, worker).catch(() => {});
      });
      await page.send('Target.setAutoAttach', { autoAttach: true, waitForDebuggerOnStart: false, flatten: true });
      page.on('Runtime.consoleAPICalled', (p) => page.logs.push(p.args.map((a) => a.value ?? a.description).join(' ')));
      page.on('Runtime.exceptionThrown', (p) => page.logs.push(p.exceptionDetails.exception?.description ?? p.exceptionDetails.text));
      await Promise.all([page.send('Runtime.enable'), page.send('Page.enable'), page.size(width, height)]);
      const loaded = new Promise((resolve) => page.on('Page.loadEventFired', resolve));
      await page.send('Page.navigate', { url: target });
      await Promise.race([loaded, crashed, lost]);
      return page;
    },
    async close() {
      // (asked to go, and ended where it has not after ten seconds)
      const late = setTimeout(() => chrome.kill('SIGKILL'), 10_000);
      send('Browser.close').catch(() => chrome.kill());
      await ended;
      clearTimeout(late);
      await clean();
    },
  };
}
