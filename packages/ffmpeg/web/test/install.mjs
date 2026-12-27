// Does what the first pages of README.md say, word for word, in an empty folder and with a real browser: installs the
// package, opens the example, picks a film, plays it, cuts it, exports it and plays what came out.
//
//   node test/install.mjs <film.mp4>… [--package <ffmpeg-web.tgz>] [--browser chrome|safari] [--with none,vite,vite-build]
//
// --with: the ways to serve the page, one after the other in the same folder, as somebody reads on. Several films are for one
// way each, in that order, and ways that are left get the last one. Without --package it is the one of README.md, from
// GitHub. Needs npm, and Chrome (CHROME names it) or Safari with "Allow remote automation" (`safaridriver --enable`).

import { execFile, spawn } from 'node:child_process';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { createServer } from 'node:net';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { parseArgs } from 'node:util';
import { launch } from './chrome.mjs';

const { values: options, positionals: films } = parseArgs({
  allowPositionals: true,
  options: { package: { type: 'string' }, browser: { type: 'string', default: 'chrome' }, with: { type: 'string', default: 'none' } },
});
const sleep = (ms) => new Promise((done) => setTimeout(done, ms));
const withTimeout = (promise, ms, fallback = false) => {
  let timer;
  return Promise.race([
    promise,
    new Promise((done) => { timer = setTimeout(() => done(fallback), ms); }),
  ]).finally(() => clearTimeout(timer));
};
const DEFAULT_NPM_ENV = {
  npm_config_audit: 'false',
  npm_config_fund: 'false',
  npm_config_update_notifier: 'false',
  npm_config_prefer_offline: 'true',
  npm_config_package_lock: 'false',
};
const isUnknownWebDriverError = (error) => error?.webdriverError === 'unknown error';
const isHostedSafariJob = () =>
  process.env.GITHUB_ACTIONS === 'true' &&
  process.env.RUNNER_ENVIRONMENT === 'github-hosted' &&
  process.env.GITHUB_JOB === 'readme-safari' &&
  process.env.CI === 'true';
const freePort = () => new Promise((done) => {
  const server = createServer().listen(0, '127.0.0.1', () => {
    const { port } = server.address();
    server.close(() => done(port));
  });
});

async function until(what, ask, ms = 60_000) {
  for (const end = Date.now() + ms; ; await sleep(100)) {
    const answer = await ask();
    if (answer) return answer;
    if (Date.now() > end) throw new Error(`${what}: not after ${ms / 1000} s`);
  }
}

const children = new Set();
/** A command as somebody types it, in a group of its own, since npx and sh start others. */
function start(command, cwd, env = {}) {
  const childEnv = { ...process.env, ...env };
  const definedKeys = new Set(Object.keys(childEnv).map((key) => key.toLowerCase()));
  for (const [key, value] of Object.entries(DEFAULT_NPM_ENV)) {
    if (!definedKeys.has(key)) childEnv[key] = value;
  }
  const child = spawn('sh', ['-ec', command], {
    cwd,
    env: childEnv,
    stdio: ['ignore', 'inherit', 'inherit'],
    detached: true,
  });
  children.add(child);
  child.ended = new Promise((done) => child.on('exit', (code) => (children.delete(child), done(code))));
  return child;
}
const signalGroup = ({ pid }, signal) => {
  if (!Number.isInteger(pid) || pid <= 1) return;
  // Gone by itself: macOS says EPERM of a group whose last process has ended and is not waited for yet.
  try { process.kill(-pid, signal); } catch (error) { if (!['ESRCH', 'EPERM'].includes(error.code)) throw error; }
};
async function stopAndWait(child, ms = 5_000) {
  if (!children.has(child)) {
    await child.ended;
    return;
  }
  signalGroup(child, 'SIGTERM');
  if (!await withTimeout(child.ended.then(() => true), ms, false)) {
    signalGroup(child, 'SIGKILL');
    await withTimeout(child.ended.then(() => true), 2_000, false);
  }
}
async function run(command, cwd, env) {
  const code = await start(command, cwd, env).ended;
  if (code !== 0) throw new Error(`${command}: ended with ${code}`);
}

const quitSafari = () => new Promise((done) => {
  execFile('osascript', ['-e', 'tell application "Safari" to quit'], { timeout: 5_000, killSignal: 'SIGKILL' }, (error, _stdout, stderr) => {
    if (error) console.error('Failed to quit Safari:', error.killed ? 'timed out after 5 s' : (stderr?.trim() || error.message));
    done();
  });
});

/** Safari by WebDriver, with as much of a page as chrome.mjs gives that is needed here. */
async function safari(tries = 3, signal) {
  if (signal?.aborted) throw signal.reason ?? new Error('aborted');
  const port = await freePort();
  const driver = start(`exec safaridriver -p ${port}`);
  const ask = async (method, path, body, { timeoutMs = 70_000, useSignal = true } = {}) => {
    const timeout = AbortSignal.timeout(timeoutMs);
    const reqSignal = signal && useSignal ? AbortSignal.any([signal, timeout]) : timeout;
    const response = await fetch(`http://localhost:${port}${path}`, {
      method,
      body: body && JSON.stringify(body),
      headers: { 'content-type': 'application/json' },
      signal: reqSignal,
    });
    const raw = await response.text();
    let data;
    try {
      data = raw ? JSON.parse(raw) : null;
    } catch {
      throw new Error(`HTTP ${response.status}: ${raw.slice(0, 200)}`);
    }
    const value = data && typeof data === 'object' ? data.value : undefined;
    if (!response.ok) {
      if (value && typeof value === 'object' && typeof value.error === 'string') {
        const error = new Error(`${value.error}: ${value.message ?? ''}`);
        error.webdriverError = value.error;
        throw error;
      }
      throw new Error(`HTTP ${response.status}: ${raw.slice(0, 200)}`);
    }
    if (!data || typeof data !== 'object') {
      throw new Error(`HTTP ${response.status}: ${raw.slice(0, 200)}`);
    }
    return value;
  };
  try {
    await until('safaridriver', () => {
      if (signal?.aborted) throw signal.reason ?? new Error('aborted');
      return ask('GET', '/status', undefined, { timeoutMs: 5_000 }).catch((error) => {
        if (signal?.aborted) throw error;
        return null;
      });
    }, 20_000);
  } catch (error) {
    await stopAndWait(driver);
    throw error;
  }
  let session;
  try {
    session = await ask('POST', '/session', { capabilities: { alwaysMatch: { browserName: 'safari' } } }, { timeoutMs: 30_000 });
  } catch (error) { // the first start on a new machine may take Safari longer than its driver waits
    if (signal?.aborted) {
      await stopAndWait(driver);
      throw error;
    }
    console.error('Safari did not start:', error);
    await stopAndWait(driver);
    if (tries > 1) return safari(tries - 1, signal);
    throw error;
  }
  const { sessionId, capabilities } = session;
  const at = `/session/${sessionId}`;
  const close = async () => {
    try {
      await ask('DELETE', at, undefined, { timeoutMs: 5_000, useSignal: false });
    } catch (error) {
      console.error('Safari session close failed:', error);
    } finally {
      await stopAndWait(driver);
      if (isHostedSafariJob()) await quitSafari();
    }
  };
  try {
    await ask('POST', `${at}/timeouts`, { script: 60_000 });
  } catch (error) {
    await close();
    throw error;
  }
  const element = async (id) => {
    const find = async () => Object.values(await ask('POST', `${at}/element`, { using: 'css selector', value: `#${id}` }))[0];
    try {
      return await find();
    } catch (error) {
      if (!isUnknownWebDriverError(error) || signal?.aborted) throw error;
      await sleep(200);
      if (signal?.aborted) throw error;
      return find();
    }
  };
  const choose = async (id, path) => ask('POST', `${at}/element/${await element(id)}/value`, { text: path });
  const runTimed = async (timeoutMs, f, ...values) => {
    const { value, error } = await ask('POST', `${at}/execute/async`, {
      script: `const done = arguments[arguments.length - 1]; Promise.resolve().then(() => (${f})(...[...arguments].slice(0, -1))).then((value) => done({ value }), (error) => done({ error: String(error) }));`, args: values,
    }, { timeoutMs });
    if (error) throw new Error(error);
    return value;
  };
  const run = (f, ...values) => runTimed(70_000, f, ...values);
  let driverCanRead;
  const encoded = new Map();
  return {
    version: `Safari ${capabilities.browserVersion}`,
    open: (url) => ask('POST', `${at}/url`, { url }),
    // A file chosen in Safari's dialog can be read; one that a driver chose may be kept from every page by Safari's sandbox.
    // Where a page without this package cannot read it either, the same bytes are given as a file made in the page.
    pick: async (id, path) => {
      if (driverCanRead === undefined && isHostedSafariJob()) {
        driverCanRead = false;
        console.log('hosted Safari runner: skipping driver file probe; giving file as bytes');
      } else if (driverCanRead === undefined) {
        const probeToken = `${Date.now()}-${Math.random().toString(36).slice(2)}`;
        await run((token) => {
          const input = Object.assign(document.createElement('input'), { type: 'file', id: 'probe' });
          input.dataset.probeToken = token;
          document.body.append(input);
        }, probeToken);
        const probeEl = await element('probe');
        const setProbe = () => ask('POST', `${at}/element/${probeEl}/value`, { text: path });
        let refused;
        let chosen = false;
        try {
          await setProbe();
          chosen = true;
        } catch (error) {
          if (!isUnknownWebDriverError(error) || signal?.aborted) throw error;
          await sleep(200);
          if (signal?.aborted) throw error;
          try {
            await setProbe();
            chosen = true;
          } catch (retryError) {
            if (!isUnknownWebDriverError(retryError) || signal?.aborted) throw retryError;
            const alive = await runTimed(5_000, (token) => {
              const probe = document.getElementById('probe');
              if (!(probe instanceof HTMLInputElement && probe.type === 'file' && probe.dataset.probeToken === token)) return false;
              probe.remove();
              return true;
            }, probeToken).catch(() => false);
            if (alive !== true) throw retryError;
            refused = retryError.message;
          }
        }
        if (chosen) {
          refused = await run(async (token) => {
            const probe = document.getElementById('probe');
            const isProbe = () => probe instanceof HTMLInputElement && probe.type === 'file' && probe.dataset.probeToken === token;
            if (!isProbe()) throw new Error('probe element missing or replaced');
            try {
              const files = probe.files;
              return files?.length
                ? await files[0].slice(0, 16).arrayBuffer().then(() => '', String)
                : 'no file was attached by the driver';
            } finally {
              if (isProbe()) probe.remove();
            }
          }, probeToken);
        }
        driverCanRead = !refused;
        console.log(refused ? `the driver's file cannot be read by any page (${refused}): given as bytes` : "the driver's file can be read");
      }
      if (driverCanRead) return choose(id, path);
      let text = encoded.get(path);
      if (text === undefined) {
        text = (await readFile(path)).toString('base64');
        encoded.set(path, text);
      }
      await run(async (name, data) => {
        // Safari's driver may say that the page is there while its script is still on its way: then nobody hears of the file.
        if (document.readyState !== 'complete') await new Promise((done) => addEventListener('load', done, { once: true }));
        const input = document.getElementById(name), files = new DataTransfer();
        files.items.add(new File([Uint8Array.from(atob(data), (c) => c.charCodeAt(0))], 'film.mp4', { type: 'video/mp4' }));
        input.files = files.files;
        input.dispatchEvent(new Event('change', { bubbles: true }));
      }, id, text);
    },
    click: async (id) => ask('POST', `${at}/element/${await element(id)}/click`, {}),
    run,
    runQuick: (f, ...values) => runTimed(5_000, f, ...values),
    close,
  };
}

async function chrome() {
  const browser = await launch();
  let page;
  return {
    version: await browser.version(),
    open: async (url) => (page = await browser.page(url)),
    pick: async (id, path) => {
      const { root } = await page.send('DOM.getDocument');
      const { nodeId } = await page.send('DOM.querySelector', { nodeId: root.nodeId, selector: `#${id}` });
      await page.send('DOM.setFileInputFiles', { nodeId, files: [path] });
    },
    click: async (id) => {
      const [x, y] = await page.run((name) => {
        const { left, top, width, height } = document.getElementById(name).getBoundingClientRect();
        return [left + width / 2, top + height / 2];
      }, id);
      await page.mouse('mousePressed', x, y);
      await page.mouse('mouseReleased', x, y);
    },
    run: (f, ...values) => page.run(f, ...values),
    close: () => browser.close(),
  };
}

const said = () => document.getElementById('say').textContent;
/** What is on the canvas, as a number for the picture and whether it is more than one colour. */
const seen = () => {
  const screen = document.getElementById('screen');
  if (screen.width === 300 && screen.height === 150) return { sum: 0, colours: 0 }; // nothing drawn yet: Safari refuses to copy it
  const small = Object.assign(document.createElement('canvas'), { width: 64, height: 36 }).getContext('2d');
  small.drawImage(screen, 0, 0, 64, 36);
  const pixels = small.getImageData(0, 0, 64, 36).data;
  return { sum: pixels.reduce((hash, x) => (hash * 31 + x) >>> 0, 7), colours: new Set(new Uint32Array(pixels.buffer)).size };
};
const seconds = (text) => Number(/^([\d.]+) seconds$/.exec(text)?.[1] ?? NaN);

/** Opens the page, picks the film and does with it what the page can do. */
async function walk(way, url, film, from) {
  await until(url, () => fetch(url).then(({ ok }) => ok, () => false));
  await browser.open(url);
  await until('the page script', () => browser.run(() => typeof document.getElementById('pick')?.onchange === 'function'), 15_000);
  await browser.run(() => {
    const diag = (window.__installDiag = { changeCount: 0, errors: [], rejections: [] });
    window.addEventListener('error', (event) => {
      if (diag.errors.length < 10) diag.errors.push(event.message || String(event.error ?? 'error'));
    });
    window.addEventListener('unhandledrejection', (event) => {
      if (diag.rejections.length < 10) diag.rejections.push(event.reason?.message || String(event.reason ?? 'rejection'));
    });
    document.getElementById('pick')?.addEventListener('change', () => { diag.changeCount += 1; });
  });
  await browser.pick('pick', resolve(film));
  const length = seconds(await until('the length of the film', async () => {
    const text = await browser.run(said);
    if (/seconds$/.test(text)) return text;
    if (text !== 'Choose a video.') throw new Error(`the page says: ${text}`);
  }));
  await until('a picture', async () => (await browser.run(seen)).colours > 20);
  console.log(`a picture after ${((performance.now() - from) / 1000).toFixed(1)} s, of a film of ${length} s`);

  await browser.click('play');
  const played = new Set();
  await until('pictures that move', async () => played.add((await browser.run(seen)).sum).size > 5, 10_000);
  await browser.click('cut');
  const left = await until('the cut', async () => {
    const now = seconds(await browser.run(said));
    return now < length && now;
  });
  if (Math.abs(left - (length * 2) / 3) > 0.11) throw new Error(`${left} s are left of ${length} s`);
  await browser.click('save');
  await until('the export', () => browser.run(() => document.querySelector('#say a[download]') !== null));
  const made = await browser.run(async () => {
    const video = Object.assign(document.createElement('video'), { muted: true, src: document.querySelector('#say a').href });
    const { size } = await (await fetch(video.src)).blob();
    await video.play();
    await new Promise((done, fail) => Object.assign(video, { onended: done, onerror: () => fail(video.error.message) }));
    return { size, seconds: video.duration, at: video.currentTime, width: video.videoWidth, height: video.videoHeight };
  });
  if (Math.abs(made.seconds - left) > 0.15 || made.at < made.seconds - 0.1 || !(made.width > 0)) throw new Error(`what was exported: ${JSON.stringify(made)}`);
  console.log(`${browser.version}, with ${way}: installed, shown, played, cut from ${length} s to ${left} s, exported and played to its end: ${JSON.stringify(made)}`);
}

const dir = await mkdtemp(join(tmpdir(), 'ffmpeg-web-install-'));
let browser;
let startingBrowser;
const startAbort = new AbortController();
try {
  const readme = await readFile(new URL('../README.md', import.meta.url), 'utf8');
  const blocks = [...readme.matchAll(/^```(\w+)\n(.*?)^```$/gms)].map(([, language, text]) => ({ language, text }));
  const block = (language, part) => blocks.find((one) => one.language === language && one.text.includes(part)).text;
  let quick = block('sh', 'serve.mjs .');
  if (options.package) quick = quick.replace(/https:\S+\.tgz/, resolve(options.package));
  const folder = join(dir, /^mkdir (\S+)/m.exec(quick)[1]);
  let from = performance.now();
  // With a cache of its own, which goes with the folder: npm's would keep one more of our packages for every build that is tried.
  const installOurs = () => run(quick.replace(/^node .*$/m, ''), dir, { npm_config_cache: join(dir, 'npm') });
  if (options.browser === 'safari') {
    const quickRun = installOurs();
    quickRun.catch(() => startAbort.abort());
    startingBrowser = safari(3, startAbort.signal);
    [browser] = await Promise.all([startingBrowser, quickRun]);
  } else {
    await installOurs();
    browser = await chrome();
  }
  const [install, dev] = block('sh', 'npx vite').trim().split('\n').map((line) => line.replace(/ *#.*/, ''));
  let isInstalled = false;
  for (const [i, way] of options.with.split(',').entries()) {
    const port = await freePort();
    if (way !== 'none' && !isInstalled) {
      const page = await readFile(join(folder, 'index.html'), 'utf8');
      await writeFile(join(folder, 'index.html'), page.replace('./node_modules/ffmpeg-web/src/engine.js', 'ffmpeg-web'));
      // On a Mac Vite brings `fsevents`. Its archive holds the finished binary and no sources, but the registry says
      // `install: node-gyp rebuild` of it. npm starts that, it fails, and npm leaves the package out, since it is optional.
      // It took 15 to 21 s of this test on GitHub's Macs. None of Vite's other packages has a script to install.
      // npm also reads 51 MB of what the registry says of 33 packages that may stand beside Vite (`playwright`, `@types/node`)
      // and installs none of them. The test in Chrome lets it, which would show if one did not go with ours.
      await run(install, folder, process.platform === 'darwin' ? { npm_config_ignore_scripts: 'true', npm_config_legacy_peer_deps: 'true' } : {});
      isInstalled = true;
    }
    if (way === 'vite-build') await run('npx vite build', folder);
    const server = way === 'none' ? start(/^node .*$/m.exec(quick)[0], folder, { PORT: String(port) })
      : start(`${way === 'vite' ? dev : 'npx vite preview'} --port ${port} --strictPort`, folder);
    await walk(way, `http://localhost:${port}/`, films[i] ?? films.at(-1), from);
    await stopAndWait(server);
    from = performance.now();
  }
} catch (error) {
  console.error(error); // before anything below can fail as well
  const diagnose = () => {
    const screen = document.getElementById('screen');
    const pick = document.getElementById('pick');
    const diag = window.__installDiag;
    return {
      address: location.href,
      readyState: document.readyState,
      says: document.getElementById('say')?.textContent ?? null,
      canvas: screen ? [screen.width, screen.height] : null,
      pickFiles: pick?.files?.length ?? null,
      pickOnchange: typeof pick?.onchange,
      changeCount: diag?.changeCount ?? null,
      errors: diag?.errors ?? [],
      rejections: diag?.rejections ?? [],
    };
  };
  console.error(browser?.version, 'when it failed:', await (browser?.runQuick ? browser.runQuick(diagnose) : browser?.run(diagnose))?.catch(String));
  throw error;
} finally {
  startAbort.abort();
  if (!browser && startingBrowser) {
    browser = await startingBrowser.catch(() => null);
  }
  await browser?.close().catch((error) => console.error('Browser close failed:', error));
  const left = [...children];
  await Promise.all(left.map((child) => stopAndWait(child)));
  await rm(dir, { recursive: true, force: true, maxRetries: 5 });
}
