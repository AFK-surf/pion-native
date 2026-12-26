// Cuts a film and puts a caption on it in WebKit, and looks at what comes out with FFmpeg: the length, the number of pictures,
// and whether each is the one that belongs there. It is the WebKit of macOS in a window of its own, not the Safari app.

import { execFile, spawn } from 'node:child_process';
import { openSync, readFileSync } from 'node:fs';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { promisify } from 'node:util';

const run = promisify(execFile);
const here = fileURLToPath(new URL('.', import.meta.url));
const [W, H, FPS] = [640, 360, 25];
const LIMIT_MS = 60_000;

async function pictures(path) {
  const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', path, '-an', '-fps_mode', 'passthrough', '-pix_fmt', 'rgb24', '-f', 'rawvideo', '-'], { encoding: 'buffer', maxBuffer: 1 << 28 });
  return Array.from({ length: stdout.length / (W * H * 3) }, (_, i) => stdout.subarray(i * W * H * 3, (i + 1) * W * H * 3));
}

async function seconds(path) {
  const { stdout } = await run('ffprobe', ['-v', 'error', '-show_entries', 'stream=codec_name,duration', '-of', 'json', path]);
  return JSON.parse(stdout).streams.map((s) => [s.codec_name, Number(s.duration)]);
}

/** The mean step between two pictures, where `inside(x, y)`. */
function apart(a, b, inside = () => true) {
  let [sum, n] = [0, 0];
  for (let y = 0; y < H; y++) {
    for (let x = 0; x < W; x++) {
      if (!inside(x, y)) continue;
      for (let c = 0; c < 3; c++) sum += Math.abs(a[(y * W + x) * 3 + c] - b[(y * W + x) * 3 + c]);
      n += 3;
    }
  }
  return sum / n;
}

async function long(path, want, wantPictures, made) {
  const wrong = [];
  const streams = await seconds(path);
  if (streams.map(([codec]) => codec).sort().join() !== 'aac,h264') wrong.push(`it holds ${streams.map(([codec]) => codec)}, not h264 and aac`);
  for (const [codec, is] of streams) if (Math.abs(is - want) > 0.05) wrong.push(`${codec} is ${is} s long, not ${want} s`);
  if (made !== wantPictures) wrong.push(`${made} pictures, not ${wantPictures}`);
  return wrong;
}

/** `open(url)` starts the browser. Gives a result for each check. */
export async function smoke(web, dir, open) {
  await mkdir(dir);
  const raw = join(dir, 'raw.mp4');
  await run('ffmpeg', ['-v', 'error', '-y', '-f', 'lavfi', '-i', `testsrc2=s=${W}x${H}:r=${FPS}:d=3`, '-f', 'lavfi', '-i', 'sine=d=3:r=48000', '-c:v', 'mpeg4', '-q:v', '2', '-c:a', 'aac', raw]);
  await writeFile(join(dir, 'smoke.html'), await readFile(join(here, 'smoke.html')));
  const { serve } = await import(pathToFileURL(join(web, 'serve.mjs')));
  const server = await serve(0, { '/check/': `${dir}/` });
  let child;
  let timer;
  let mail;
  const from = performance.now();
  try {
    const told = await new Promise((resolve, reject) => {
      timer = setTimeout(() => reject(new Error(`the page was not done after ${LIMIT_MS / 1000} s, and said: ${readFileSync(join(dir, '../webkit.log'), 'utf8').trim().split('\n').join(', ')}`)), LIMIT_MS);
      mail = createServer(async (request, response) => {
        const all = [];
        for await (const piece of request) all.push(piece);
        const name = request.url.slice(1);
        response.setHeader('access-control-allow-origin', '*');
        if (request.method !== 'POST' || !/^\w+\.(mp4|rgba|json)$/.test(name)) return response.end();
        await writeFile(join(dir, name), Buffer.concat(all));
        response.end();
        if (name === 'done.json') resolve(JSON.parse(Buffer.concat(all)));
      });
      mail.listen(0, '127.0.0.1', () => {
        child = open(`http://localhost:${server.address().port}/check/smoke.html?to=http://localhost:${mail.address().port}/`);
        child.on('error', reject);
        child.on('exit', (code) => reject(new Error(`the browser ended with ${code}`)));
      });
    });
    if (told.error) throw new Error(told.error);
    const ms = Math.round((performance.now() - from) / 2);
    const [film, cut, captioned] = await Promise.all(['film', 'cut', 'captioned'].map((name) => pictures(join(dir, `${name}.mp4`))));
    const caption = await readFile(join(dir, 'caption.rgba'));

    const cuts = await long(join(dir, 'cut.mp4'), 1.6, 40, cut.length);
    for (const [i, picture] of cut.entries()) {
      const want = (i < 20 ? 10 : 30) + i;
      const off = [want - 1, want, want + 1].map((k) => (film[k] ? apart(picture, film[k]) : Infinity));
      if (off[1] > 6 || off[1] > Math.min(...off)) cuts.push(`picture ${i} is not number ${want} of the film: ${off[1].toFixed(1)} off, its neighbours ${off[0].toFixed(1)} and ${off[2].toFixed(1)}`);
    }

    const inBox = (by) => (x, y) => x >= 160 + by && x < 480 - by && y >= 280 + by && y < 340 - by;
    const laid = Buffer.alloc(W * H * 3);
    for (let y = 0; y < 60; y++) for (let x = 0; x < 320; x++) for (let c = 0; c < 3; c++) laid[((y + 280) * W + x + 160) * 3 + c] = caption[(y * 320 + x) * 4 + c];
    const captions = await long(join(dir, 'captioned.mp4'), 3, 75, captioned.length);
    for (const [i, picture] of captioned.entries()) {
      if (!film[i]) break;
      const isOn = i >= FPS && i < 2 * FPS;
      const [box, rest] = [apart(picture, isOn ? laid : film[i], inBox(4)), apart(picture, film[i], (x, y) => !inBox(-4)(x, y))];
      if (box > 10) captions.push(`picture ${i}: ${isOn ? 'the caption' : 'where no caption is to be, it'} is ${box.toFixed(1)} off`);
      if (rest > 6) captions.push(`picture ${i}: beside the caption it is ${rest.toFixed(1)} off`);
    }
    const byWhom = (name) => {
      const { decodedBy, encodedBy, copied, fellBack } = told[name];
      const wrong = decodedBy !== 'browser' || (encodedBy !== 'browser' && !copied) || fellBack ? [`decoded by ${decodedBy}, encoded by ${encodedBy}, fell back at ${fellBack}`] : [];
      return [`decoded by the ${decodedBy}, ${copied ? 'copied' : `encoded by the ${encodedBy}`}`, wrong];
    };
    return [['cut', 'a film that is only cut', cuts], ['captioned', 'a film with a caption', captions]].map(([key, name, wrong], n) => {
      const [how, bad] = byWhom(key);
      const all = [...bad, ...wrong];
      return { n, name: `${name} (${how})`, ms, ...(all.length ? { is: 'failed', message: all.slice(0, 4).join('\n') + (all.length > 4 ? `\nand ${all.length - 4} more` : '') } : { is: 'passed' }) };
    });
  } finally {
    clearTimeout(timer);
    child?.removeAllListeners('exit');
    child?.kill();
    server.close();
    server.closeAllConnections();
    mail?.close();
    mail?.closeAllConnections();
  }
}

/** The window of WebKit, compiled here. */
export async function webkit(dir) {
  await run('swiftc', ['-O', join(here, 'webview.swift'), '-o', join(dir, 'webview')]);
  const log = openSync(join(dir, 'webkit.log'), 'a');
  return (url) => spawn(join(dir, 'webview'), [url], { stdio: ['ignore', log, log] });
}

export async function webkitVersion() {
  const read = async (...args) => (await run(...args)).stdout.trim();
  const [system, version] = await Promise.all([
    read('sw_vers', ['-productVersion']),
    read('plutil', ['-extract', 'CFBundleVersion', 'raw', '/System/Library/Frameworks/WebKit.framework/Resources/Info.plist']),
  ]);
  return `WebKit ${version} of macOS ${system}`;
}
