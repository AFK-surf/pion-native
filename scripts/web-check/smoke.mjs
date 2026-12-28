// Cuts a film, puts a caption on it and makes it quieter in WebKit, exports three small ones, and looks at what comes out
// with FFmpeg: the length, the number of pictures, whether each is the one that belongs there, and whether the sound is there from
// the first moment on. It is the WebKit of macOS in a window of its own, not the Safari app.

import { execFile, spawn } from 'node:child_process';
import { openSync, readFileSync } from 'node:fs';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { promisify } from 'node:util';
import { gunzipSync } from 'node:zlib';

const run = promisify(execFile);
const here = fileURLToPath(new URL('.', import.meta.url));
const [W, H, FPS] = [640, 360, 25];
const LIMIT_MS = 60_000;

// Films whose pictures are stored in another order than they are shown, each lighter than the one before: what a decoder gives in
// a wrong place shows. FFmpeg has no encoder of its own that makes them.
const FILMS = {
  // In HEVC (x265), with 60 pictures a second in two layers of time. As in a phone's, only for both layers together it says how far the
  // two orders are apart.
  phone: [
    'H4sIAAAAAAAC/71TT0gUURh/M6O4hpWtq02wxAiuWKikpKeCxURW8FDBJiyCO7tvFgdn3G1mXCyw1k5CF9MMOrWJRUUURd4KSjx1ybrUwYMrBB0jiIxatu+bnXXf7pp06jHfvPf9eb/v3/sIId6YdS',
    'mhmnGdEJ7gDtStJ052EUJcMUNRCOEMncoW8GIb99TXEP55jc9lp35tHhdD6ynp4Z3PvaBz89x68+DWfDhE7/m3xU8rNSmQ7ue5zf7FqUjtiYUBvhMEB6r4zZbsleuNg6mFJn4JTUASW8kOtC04Ag8g',
    '+eeD028Donik9uwO1kHAWvUFRy/OLr9m0O5///ih/VyrcxklWx3DP8SlIQYu/Dw4vLE8M3N7bpGFy/T5zg9vlASXaUW4IAOXiSDcIxYu5cA9K4NbteGOsXAV0WVKo2sAuNlXwel3qTWmblWjejyeBL',
    'WmJ8coKVnCF+hIO+EIfsXFlVqV836y5+IB94llyONwHrHGbZ9CJRr4JXv72dVvGihksy0KtUzYvYpmWsUbiMs7d4VWnaoyHCSdlud+Ch8aCa7ZTMcY1YyCJqlShbW8AHw8IE9QTUEb/r2uTsSwfUnd',
    'BmXDbKF5nZcaSoxJo27S0KT8mb9hWhENjg2mZVImcGEsGe36Sykw8RAJwB4oWNQNycmopKmRqe7ent0aIeZy8L8KqGc4LgzHuXziX8nv7PY2vBchDX68fq6Oz+XQQEALAT8ozuLNx+nAXTDo7OP4Cm',
    '3aI8nflMZbg90vqx+4XC4J5fCrmVmCKzX93BvjRQQbti+mKpqdTX1CNhNOakieiGU4ffOtFEI2LbunhRK4nUp4oFSsHOmoSS3EI1J9vSiWEJYrWkRyO4V3bleTUn6nAf9Jb8u9kFG0LCMnTjICustM',
    'I1HuBWoCOuTwuIs49A7v/gf+cL6S0TjjF6fw9CS1cEp6dMXecTWzEwFTZMiJhMa+LpcKY/cH7rBWYfUFAAA=',
  ],
  // In H.264 (x264), and its first six pictures were cut off without encoding it anew: they are still there, with times below 0.
  trimmed: [
    'H4sIAAAAAAAC/2NgYFBIK6ksyCzOz2VgYGIA0UBslFiWbJhbYGLIwMDAkVaUmsrAwJiSm5JYAuTrp3a0MJj///d97f1G332todm7wi22nF49xcQ28Pvng7FZWfpH55z8l9qwoLuBqYor8SdQi4DjLJ',
    'XkB3VMB3n//9uq1SBnABTjdJznVNFaz+DpCOIwzksscapnyHCAcJKzQByQjKTjrAzvFU4CUYof7BkzmT+IMSjOB5sBchq347w2V0Ed7f9wU5aWwDQCOcuzYEYCTVkDMiUaZEoh0JQGqCkGEFNOuYoi',
    'm/IS2S2vkU35gGZK/L+V0xieNYJNmc+HYsp8XSS3zNeHmyLhONsQZgq7gD1bg6I92JAGBgYW1tz8/DKgmpzcsowUBhTA/AIYB+sZGBlACAEYUVWh8x0Y8AImoLkhJUWJ2UB2TEk22E5mTNOA9jLgtw',
    'ervQuAOArMVUlNKSkG0jKpOcUlCB2M6xgY+IwhepnO5KZkJgIZCrkp6H63ARnBEHoEzNHNSMkpgsmUZaakIqsMA/LzPRLzUnJSQWqYynMz89KADJGyXLChyM5USYHIyaQUpaYheYOntChHAcJmMi8u',
    'ScoBsq8XlxSnIKk5DsogOIIC5PEoBg8g7YFTBTqQ+P8fSFoBTXVmTGHg/v+QQTYdSK+56dT700BsgYKCBihiOIAE44OKhT4bGBnYMl4/6Nmk8/fHD5B+4eT8nKK85JwKoF2MEPsEChKLC6CWg7BIUk',
    'kRNOyFFCCYQaK4BBwvMEcKgZMEUC3Qu8jiILwgGaFWCCLGApXnYkDlw/Qx0UkeLC4DdHMympuh7mSIAcpVIQU3SNwY5E8g5kXCskDMTwJfBhJWyflI9oKKFNvSlBJQWjbNTQXTIKCInG6Bab0osaAg',
    'BzkNcGQCMwcAjk0j0pEFAAA=',
  ],
  // In HEVC (x265) again, 24 pictures with key pictures 0 and 12, and three edits: 13 to 17, 2 to 6 and 14 to 19. Pictures 9 to 11
  // are stored behind 12 and need some before it. Safari's decoder fails with them where the third edit goes back to 12, and so does
  // the command line of FFmpeg 9.0.
  joined: [
    'H4sIAAAAAAACA81VX2hTVxj/nXs7VkttY9vNVLvsVtrgBu006LYHC1knmIoDJ63dxtD8uTftxXuTmHMNnTC9oi8iG5s1glRHFM3D1PrS0k42zKQP6ouhsIljjCSDMtiLMoKyGWLOzb3NbXWyxx3ul3O+3/',
    'ed3/n+nEMAdIS1z2IyjaoABzbLNOpRY5s2AhyvigENwJr15Fpfa+rPn3oPl+Xey+95X/esSM+l7/9Q8AJo4Ui2c6Bw0r995JL3r1OzkxcyAFZyJLc1OaYkz5R0spYBILmu0qET8/7x38kXJhCeLm3ryphA',
    'G0ey3pNDn9/xOVvP3N65SNXMkdzN7qG9+68PWmRNILl08d5874BuYyv0DD/qGDeB9jfJlQ0f1x+f+9q9cGnPwcy721seXk03Te3wM8oWku/v3jX8ay2+JgfJu4v35t+qUTpIPtgz/MhlUbZyJHuEZfrRiD',
    'v3T9+x3dODejW+/FxyLDKh/5b6xMt9ySCQ/MXSoRPjsdzd4zr3jQktTJe2uXOL0CscyaaqCa9uvz1bY3RwpNBvZBxZpHSAFIz4PsgsEjDMiHBCX0I6OzO0l+b8D89O6DVSV4X0Zveuw/uvuzM3hJnJ88Wj',
    '3Vvu/3zu28yHxciNndUQC+li2ffdOxZbXUaNRhMAFDUxKmLJ4P+oXBkdBOyrDbLUa7nuxQsHB9Q1a/HAPgCfavuMM/ln2Tj9mZ3/5dwUAL+hbpFEjQLYJClUsxICcAtwWXtvAfXW+gEgmGs+qopyoMImqO',
    'LymngAbMDQnKH0jIpK3LIkZFGye+6WRSnqC0RERWI+/BpVjoTZI0ioBqk9/C6xausQ41LYll7jgbgiVNfcL1QLKgBpoBoVbT5/jyZCG/+lRKwgfvgqqfosj8YdgURIUOTgmOftzc9rkLNcZtmMJkLvE8Jq',
    '+ZUBux7gSenxY6CZT4HA6SWNpFxmDjzz4NnnSp5acR4Eb/QTssySahMCUvL0gOf7l1ICQ9gP33kBBC9vJT/Gp4Ksfw1hWVKMJByxAI2ZGTFpC2pxs42OI1akVDNabGXuNG6XgVNau26GrYFVmYoa44TgcD',
    'idTARzNgVANlTjdFb31pn8DViqW+dy/xN7/fPsHVSjIVuNSC0vaFSjB+2dh/E28CqAVTZheCv7HzD115bpq03dknbWL5swfZ1pa6NaKGqLpwtA3wFRY89tsyoZMxud9qelinI8EIsp9mtaL1fe9VNMpIsY',
    '3wYAAA==',
  ],
};

async function pictures(path, size = W * H * 3, ...how) {
  const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', path, '-an', '-fps_mode', 'passthrough', '-pix_fmt', 'rgb24', ...how, '-f', 'rawvideo', '-'], { encoding: 'buffer', maxBuffer: 1 << 28 });
  return Array.from({ length: stdout.length / size }, (_, i) => stdout.subarray(i * size, (i + 1) * size));
}

/** How light each picture is, of 255. */
const lights = async (path) => (await pictures(path, 1, '-vf', 'scale=1:1:flags=area', '-pix_fmt', 'gray')).map(([light]) => light);

/** How loud each hundredth of a second of its sound is. */
async function loudness(path) {
  const { stdout } = await run('ffmpeg', ['-v', 'error', '-i', path, '-vn', '-ac', '1', '-ar', '48000', '-f', 's16le', '-'], { encoding: 'buffer', maxBuffer: 1 << 28 });
  return Array.from({ length: Math.floor(stdout.length / 960) }, (_, i) => {
    let sum = 0;
    for (let k = 0; k < 480; k++) sum += (stdout.readInt16LE((i * 480 + k) * 2) / 32768) ** 2;
    return Math.sqrt(sum / 480);
  });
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
  for (const [name, text] of Object.entries(FILMS)) await writeFile(join(dir, `${name}-film.mp4`), gunzipSync(Buffer.from(text.join(''), 'base64')));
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
    const ms = Math.round((performance.now() - from) / 6);
    const [film, cut, captioned, quiet] = await Promise.all(['film', 'cut', 'captioned', 'quiet'].map((name) => pictures(join(dir, `${name}.mp4`))));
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
    // FFmpeg's `sine` is 1/8 high, the same all through. (The last 30 ms may fade.)
    const quieter = await long(join(dir, 'quiet.mp4'), 3, 75, quiet.length);
    const loud = await loudness(join(dir, 'quiet.mp4'));
    const off = loud.slice(0, 297).map((is, i) => [i, is / (0.5 / 8 / Math.SQRT2)]).filter(([, is]) => is < 0.8 || is > 1.2);
    if (loud.length < 297 || off.length > 0) quieter.push(`its sound is not as loud as it has to be at ${off.slice(0, 5).map(([i, is]) => `${i * 10} ms (${is.toFixed(2)} of that)`).join(', ')}, ${off.length} times 10 ms of ${loud.length}`);

    const joinedOf = [13, 14, 15, 16, 17, 2, 3, 4, 5, 6, 14, 15, 16, 17, 18, 19].map((n) => 5 + 10.5 * n);
    const [phone, trimmed, joined] = await Promise.all(Object.keys(FILMS).map(async (name) => {
      const [made, wanted] = await Promise.all([lights(join(dir, `${name}.mp4`)), name === 'joined' ? joinedOf : lights(join(dir, `${name}-film.mp4`))]);
      return made.length === wanted.length && made.every((light, i) => Math.abs(light - wanted[i]) <= 4) ? [] : [`its pictures are ${made.join(' ')} light, not ${wanted.join(' ')}`];
    }));

    // What is only cut or only partially touched (like a timed caption) is copied where unchanged,
    // re-encoding only the touched span and bridge pictures. So are all pictures where only the sound is another.
    const byWhom = (name) => {
      const { decodedBy, encodedBy, copied, soundBy, fellBack } = told[name];
      const how = `${copied ? 'copied' : `decoded by ${decodedBy}, encoded by ${encodedBy}`}${name === 'quiet' ? `, its sound by ${soundBy}` : ''}`;
      const isRight = !fellBack && (['cut', 'captioned', 'quiet'].includes(name) ? copied : decodedBy === 'browser' && encodedBy === 'browser') && (name !== 'quiet' || soundBy === 'browser');
      return [how, isRight ? [] : [`${how}, fell back at ${fellBack}`]];
    };
    return [
      ['cut', 'a film that is only cut', cuts],
      ['captioned', 'a film with a caption', captions],
      ['quiet', 'a film made quieter', quieter],
      ['phone', 'a film with layers of time', phone],
      ['trimmed', 'a film whose beginning was cut off', trimmed],
      ['joined', 'a film of several edits', joined],
    ].map(([key, name, wrong], n) => {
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
